// Physically based sky: atmosphere LUTs, sky lighting maps and the sky itself.
// Passes in frame order (see Renderer::encodeFrame):
//   fsTransmittance 256x64   transmittance to space            (only when the atmosphere changes)
//   fsMultiScatter  32x32    multiple-scattering contribution  (only when the atmosphere changes)
//   fsSkyView       192x108  sky radiance around the camera, including the planet's ground
//   fsPanorama      256x128  lat-long sky for reflections (mips are generated afterwards)
//   fsIrradiance    32x16    cosine-weighted sky irradiance for diffuse lighting
//   fsSky                    the visible sky with sun, moon and stars, drawn behind the scene
#include "common.slang"
#include "clouds_common.slang" // textures 6-7, sampler 2
Texture2D cloudTex;            // texture 8: the clouds from the camera (clouds.slang), for fsSky

// Lightning lights the sky from above (and through the panorama, the sky light on everything).
float3 lightningRadiance(float3 dir)
{
    return frame.weather.w * float3(0.75, 0.8, 1.0) * 1500.0 * saturate(dir.y * 2.0 + 0.6);
}

[shader("vertex")]
FullscreenOut vsFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0); // depth 0 = infinitely far (reverse-Z)
}

[shader("fragment")]
float4 fsTransmittance(FullscreenOut i) : SV_Target
{
    float viewHeight, cosZenith;
    transmittanceParams(i.uv, viewHeight, cosZenith);
    float3 ro = float3(0.0, viewHeight, 0.0);
    float3 rd = float3(sqrt(saturate(1.0 - cosZenith * cosZenith)), cosZenith, 0.0);
    float tMax = max(raySphere(ro, rd, topRadius()), 0.0);
    const int N = 40;
    float dt = tMax / N;
    float3 opticalDepth = 0.0;
    for (int s = 0; s < N; s++)
    {
        float3 p = ro + rd * ((s + 0.5) * dt);
        opticalDepth += sampleMedium(length(p) - bottomRadius()).extinction * dt;
    }
    return float4(exp(-opticalDepth), 1.0);
}

// Second-order scattering towards `ro` along `rd` for a unit sun, and the transfer factor f_ms.
void integrateMultiScatter(float3 ro, float3 rd, float3 sunDir, out float3 L, out float3 fms)
{
    float R = bottomRadius();
    float tGround = raySphere(ro, rd, R);
    float tTop = raySphere(ro, rd, topRadius());
    bool hitGround = tGround >= 0.0;
    float tMax = hitGround ? tGround : max(tTop, 0.0);
    const int N = 20;
    float dt = tMax / N;
    float3 T = 1.0;
    L = 0.0;
    fms = 0.0;
    const float uniformPhase = 1.0 / (4.0 * PI);
    for (int s = 0; s < N; s++)
    {
        float3 p = ro + rd * ((s + 0.3) * dt);
        float h = length(p);
        Medium m = sampleMedium(h - R);
        float3 stepT = exp(-m.extinction * dt);
        float3 ext = max(m.extinction, 1e-6);
        float3 sunT = transmittanceToSpace(h, dot(p / h, sunDir));
        float3 S = sunT * m.scattering * uniformPhase;
        fms += T * (m.scattering - m.scattering * stepT) / ext;
        L += T * (S - S * stepT) / ext;
        T *= stepT;
    }
    if (hitGround)
    {
        float3 p = ro + rd * tMax;
        float3 up = normalize(p);
        float cosSun = dot(up, sunDir);
        L += T * transmittanceToSpace(length(p), cosSun) * saturate(cosSun) * frame.atmoRadii.z / PI;
    }
}

[shader("fragment")]
float4 fsMultiScatter(FullscreenOut i) : SV_Target
{
    float cosSun = i.uv.x * 2.0 - 1.0;
    float h = bottomRadius() + saturate(i.uv.y) * (topRadius() - bottomRadius());
    h = clamp(h, bottomRadius() + 0.0005, topRadius() - 0.0005);
    float3 ro = float3(0.0, h, 0.0);
    float3 sunDir = float3(sqrt(saturate(1.0 - cosSun * cosSun)), cosSun, 0.0);
    float3 lum = 0.0, fms = 0.0;
    const int SQRT_N = 8;
    for (int a = 0; a < SQRT_N; a++)
    {
        for (int b = 0; b < SQRT_N; b++)
        {
            float cosTheta = 1.0 - 2.0 * (a + 0.5) / SQRT_N;
            float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
            float phi = 2.0 * PI * (b + 0.5) / SQRT_N;
            float3 dir = float3(sinTheta * cos(phi), cosTheta, sinTheta * sin(phi));
            float3 L, f;
            integrateMultiScatter(ro, dir, sunDir, L, f);
            lum += L;
            fms += f;
        }
    }
    const float n = SQRT_N * SQRT_N;
    lum /= n;
    fms /= n;
    return float4(lum / max(1.0 - fms, 1e-4), 1.0);
}

// Luminance scattered toward `ro` along `rd` from both lights, plus the lit planet ground if the ray hits it.
float3 integrateSky(float3 ro, float3 rd, out float3 T)
{
    float R = bottomRadius();
    float tGround = raySphere(ro, rd, R);
    float tTop = raySphere(ro, rd, topRadius());
    bool hitGround = tGround >= 0.0;
    float tMax = hitGround ? tGround : max(tTop, 0.0);
    T = 1.0;
    float3 L = 0.0;
    const int N = 32;
    float g = frame.atmoRadii.w;
    float tPrev = 0.0;
    for (int s = 0; s < N; s++)
    {
        // Quadratic step distribution: dense near the camera.
        float t0 = float(s) / N, t1 = float(s + 1) / N;
        t0 = t0 * t0 * tMax;
        t1 = t1 * t1 * tMax;
        float dt = t1 - t0;
        float t = t0 + dt * 0.3;
        float3 p = ro + rd * t;
        float h = length(p);
        float3 up = p / h;
        Medium m = sampleMedium(h - R);
        float3 stepT = exp(-m.extinction * dt);
        float3 S = 0.0;
        for (int j = 0; j < 2; j++)
        {
            float3 E = frame.lightIlluminance[j].rgb;
            if (max(E.r, max(E.g, E.b)) <= 0.0)
                continue;
            float3 Lj = frame.lightDir[j].xyz;
            float cosSun = dot(up, Lj);
            float cosTheta = dot(rd, Lj);
            float3 sunT = transmittanceToSpace(h, cosSun);
            float3 single = sunT * (m.rayleighS * rayleighPhase(cosTheta) + m.mieS * miePhase(g, cosTheta));
            S += E * (single + multiScattering(h, cosSun) * m.scattering);
        }
        float3 ext = max(m.extinction, 1e-6);
        L += T * (S - S * stepT) / ext;
        T *= stepT;
    }
    if (hitGround)
    {
        float3 p = ro + rd * tMax;
        float3 up = normalize(p);
        float3 ground = 0.0;
        for (int j = 0; j < 2; j++)
        {
            float cosSun = dot(up, frame.lightDir[j].xyz);
            ground += frame.lightIlluminance[j].rgb * transmittanceToSpace(length(p), cosSun) * saturate(cosSun);
        }
        // Rough sky contribution on the ground: a third of the direct light, plus the night sky.
        L += T * frame.atmoRadii.z / PI * ground * 1.33;
    }
    // Airglow and starlight keep moonless nights from being pitch black.
    L += frame.atmoParams.z * float3(0.55, 0.7, 1.0) * (hitGround ? 0.3 : 1.0);
    return L;
}

[shader("fragment")]
float4 fsSkyView(FullscreenOut i) : SV_Target
{
    float h = cameraHeightKm();
    float3 T;
    float3 L = integrateSky(float3(0.0, h, 0.0), skyViewDir(i.uv, h), T);
    return float4(L, 1.0);
}

// The sky for reflections and sky light, with the clouds (a coarse march) and lightning.
[shader("fragment")]
float4 fsPanorama(FullscreenOut i) : SV_Target
{
    float3 dir = latLongDir(i.uv);
    float3 L = skyRadiance(dir);
    if (frame.cloudShadow.w > 0.5 && dir.y > -0.05)
    {
        float4 c = marchClouds(frame.cameraPos.xyz, dir, 40000.0, 16, 3, 0.5, false);
        L = L * c.a + c.rgb;
    }
    return float4(L + lightningRadiance(dir), 1.0);
}

[shader("fragment")]
float4 fsIrradiance(FullscreenOut i) : SV_Target
{
    // Integrate mip 3 of the 256x128 panorama (32x16 texels) against the cosine lobe around n.
    float3 n = latLongDir(i.uv);
    const int W = 32, H = 16;
    float3 E = 0.0;
    for (int y = 0; y < H; y++)
    {
        float theta = (y + 0.5) / H * PI;
        float dOmega = (2.0 * PI / W) * (PI / H) * sin(theta);
        for (int x = 0; x < W; x++)
        {
            float3 d = latLongDir(float2((x + 0.5) / W, (y + 0.5) / H));
            float c = dot(n, d);
            if (c > 0.0)
                E += skyPanorama.Load(int3(x, y, 3)).rgb * c * dOmega;
        }
    }
    return float4(E, 1.0);
}

// --- The visible sky ---------------------------------------------------------------------------

float3 starField(float3 dir)
{
    // Stars live on a cube-face grid; ~1.5% of cells hold one, a few of them bright.
    float3 a = abs(dir);
    float2 uv;
    float face;
    if (a.x >= a.y && a.x >= a.z) { uv = dir.yz / a.x; face = dir.x > 0.0 ? 0.0 : 1.0; }
    else if (a.y >= a.z)          { uv = dir.xz / a.y; face = dir.y > 0.0 ? 2.0 : 3.0; }
    else                          { uv = dir.xy / a.z; face = dir.z > 0.0 ? 4.0 : 5.0; }
    const float CELLS = 260.0;
    float2 g = (uv * 0.5 + 0.5) * CELLS;
    float px = max(max(fwidth(g.x), fwidth(g.y)), 1e-4);
    float2 c = floor(g);
    float3 rnd = hash33(float3(c, face * 17.0 + 3.0));
    if (rnd.x > 0.015)
        return 0.0;
    float2 center = c + 0.2 + rnd.yz * 0.6;
    float d = length(g - center) / px; // in pixels
    float m = rnd.x / 0.015;
    float brightness = 0.03 * exp2(m * m * m * 7.0); // 0.03 .. 4 cd/m^2 peak; bright stars are rare
    float3 tint = lerp(float3(1.0, 0.82, 0.65), float3(0.75, 0.85, 1.0), rnd.y);
    return tint * brightness * exp(-d * d * 1.5);
}

float3 lightDisk(int j, float3 dir, float3 viewT)
{
    float3 Lj = frame.lightDir[j].xyz;
    float r = frame.lightDir[j].w;
    float cosA = dot(dir, Lj);
    float cosR = cos(r);
    if (cosA < cos(r * 1.5))
        return 0.0;
    float x = saturate(acos(clamp(cosA, -1.0, 1.0)) / r);
    float edge = 1.0 - smoothstep(0.9, 1.0, x);
    float3 radiance = frame.lightIlluminance[j].rgb / (PI * r * r);
    if (j == 0)
    {
        float mu = sqrt(saturate(1.0 - x * x));
        radiance *= 1.0 - 0.6 * (1.0 - mu); // limb darkening
    }
    else
    {
        // A little mottling (maria) on the moon.
        float3 local = (dir - Lj * cosA) / max(r, 1e-5);
        float m = hash12(floor(local.xy * 2.5 + 7.0)) * 0.25 + hash12(floor(local.yz * 6.0 + 3.0)) * 0.1;
        radiance *= 0.85 - m;
    }
    return radiance * viewT * edge;
}

struct SkyOut // the scene pass's targets (mesh.slang SceneOut); the sky has no traced reflection
{
    float4 color : SV_Target0;
    float2 motion : SV_Target1;
    float4 reflSurface : SV_Target2;
    float4 reflWeight : SV_Target3;
};

[shader("fragment")]
SkyOut fsSky(FullscreenOut i)
{
    float2 ndc = float2(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0);
    float4 nearPoint = mul(frame.invViewProj, float4(ndc, 1.0, 1.0));
    float3 dir = normalize(nearPoint.xyz / nearPoint.w - frame.cameraPos.xyz);
    SkyOut o;
    o.reflSurface = float4(0.0);
    o.reflWeight = float4(0.0);
    // The sky is infinitely far: only camera rotation moves it (w = 0 drops translation).
    o.motion = motionVector(mul(frame.viewProjNoJitter, float4(dir, 0.0)), mul(frame.prevViewProj, float4(dir, 0.0)));
    if (frame.debug.y > 0.5)
    {
        o.color = float4(0.02, 0.025, 0.035, 1.0);
        return o;
    }

    float3 L = skyRadiance(dir);
    float3 viewT = transmittanceToSpace(cameraHeightKm(), dir.y);
    L += lightDisk(0, dir, viewT) + lightDisk(1, dir, viewT);
    L += starField(dir) * viewT;
    if (frame.cloudShadow.w > 0.5)
    {
        float4 c = cloudTex.SampleLevel(linearClamp, i.uv, 0); // pre-exposed
        L = L * c.a + c.rgb / max(preExposure(), 1e-12);
    }
    L += lightningRadiance(dir);
    L = applyFog(L, dir, 30000.0);
    if (frame.debug.x == 9.0) // reflections view: dim grey
        L = luminance(L) * 0.25;
    o.color = float4(min(L * preExposure(), MAX_HDR), 1.0);
    return o;
}
