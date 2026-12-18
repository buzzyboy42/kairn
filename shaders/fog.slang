// Volumetric height fog near the camera: light shafts where the sun gets through (shadow maps and the cloud shadow),
// thin wisps from 3D noise drifting with the wind. Beyond frame.volFog.x meters, fog stays analytic (applyFog in
// common.slang, which skips the part handled here).
//   fsFogTrace      half resolution: march from the camera to the surface (or the range), jittered each frame
//   fsFogResolve    scene resolution: depth-aware upsample + accumulation over frames; target 0 is the HDR scene
//                   (premultiplied blending: color * transmittance + in-scattered light), target 1 the history
// Bindings: common.slang, clouds_common.slang (textures 6-7, sampler 2), then buffer 1, textures 8-14, sampler 3.
#include "common.slang"
#include "clouds_common.slang"

struct FogConstants
{
    float4 size;   // xy trace size, zw scene size
    float4 params; // x frame index, y 1 = no history
    float4 offset; // xy this frame's scene pixel in each 2x2 block
};
ConstantBuffer<FogConstants> fogPass; // buffer 1
Texture2D<float> sceneDepth;          // texture 8
Texture2D<float> shadowAtlas;         // texture 9 (2x2 cascade tiles, reverse-Z)
Texture2D cloudShadowTex;             // texture 10
Texture2D fogTrace;                   // texture 11: rgb in-scattered (pre-exposed), a transmittance
Texture2D fogHistory;                 // texture 12
Texture2D sceneMotion;                // texture 13
Texture2D fogResolved;                // texture 14 (unused: kept so the slots stay put)
SamplerComparisonState shadowSampler; // sampler 3

[shader("vertex")]
FullscreenOut vsFogFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0);
}

float fogNoise(uint2 px, uint f)
{
    uint h = px.x * 7919u + px.y * 104729u + f * 31337u;
    h = (h ^ (h >> 15)) * 0x2c1b3c6du;
    h = (h ^ (h >> 12)) * 0x297a2d39u;
    return float(h & 0xffffu) / 65536.0;
}

// Sun shadow from the cascades: one filtered tap (the march averages many).
float sunShadow(float3 p)
{
    if (frame.mainLight.z < 0.5)
        return 1.0;
    float depth = dot(p - frame.cameraPos.xyz, frame.cameraForward.xyz);
    if (depth > frame.cascadeSplits[3])
        return 1.0;
    int c = 0;
    while (c < 3 && depth > frame.cascadeSplits[c])
        c++;
    float4 q = mul(frame.cascadeViewProj[c], float4(p, 1.0));
    float2 uv = float2(q.x * 0.5 + 0.5, 0.5 - q.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || q.z > 1.0)
        return 1.0;
    float atlas = frame.shadowParams.x, tile = frame.shadowParams.y;
    float2 origin = float2(c & 1, c >> 1) * tile;
    return shadowAtlas.SampleCmpLevelZero(shadowSampler, (origin + uv * tile) / atlas, q.z);
}

float fogDensity(float3 p)
{
    float d = frame.fog.x * exp(-frame.fog.y * p.y);
    if (frame.volFog.y > 0.0)
    {
        float t = frame.cameraPos.w;
        float3 q = (p - float3(frame.volFog.z, 0.0, frame.volFog.w) * t) / 45.0;
        float3 n = cloudDetailTex.SampleLevel(cloudSampler, q, 0).rgb;
        d *= lerp(1.0, saturate((n.r * 0.6 + n.g * 0.4) * 2.2 - 0.35), frame.volFog.y);
    }
    return d;
}

[shader("fragment")]
float4 fsFogTrace(FullscreenOut i) : SV_Target
{
    int2 hp = int2(i.pos.xy);
    int2 q = min(hp * 2 + int2(fogPass.offset.xy), int2(fogPass.size.zw) - 1);
    float2 uv = (float2(q) + 0.5) / fogPass.size.zw;
    float d = sceneDepth.Load(int3(q, 0));
    float3 far = d > 0.0 ? worldFromDepth(uv, d) : worldFromDepth(uv, 1e-7);
    float3 toFar = far - frame.cameraPos.xyz;
    float dist = d > 0.0 ? length(toFar) : 1e9;
    float3 dir = normalize(toFar);
    float range = min(dist, frame.volFog.x);

    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    // The sun's color barely changes over the march: take it at the camera.
    float3 sunL = lightAt(li, cameraHeightKm()) * henyeyGreenstein(0.5, dot(dir, L));
    float3 skyLight = skyIrradiance.SampleLevel(latLongSampler, float2(0.0, 0.0), 0).rgb / (2.0 * PI) * frame.atmoParams.w;
    const int STEPS = 14;
    // Interleaved gradient noise stepped by the golden ratio each frame: every pixel visits the whole step evenly
    // within a few frames, so thin shafts converge without the flicker of random jitter.
    float ign = frac(52.9829189 * frac(dot(float2(hp), float2(0.06711056, 0.00583715))));
    float jitter = frac(ign + float(uint(fogPass.params.x) % 64u) * 0.61803399);
    float3 S = 0.0;
    float T = 1.0;
    float tPrev = 0.0;
    for (int k = 0; k < STEPS; k++)
    {
        float f = (float(k) + jitter) / float(STEPS);
        float t = range * f * f; // denser near the camera
        float f2 = (float(k) + 1.0) / float(STEPS);
        float dt = range * f2 * f2 - tPrev;
        tPrev = range * f2 * f2;
        float3 p = frame.cameraPos.xyz + dir * t;
        float sigma = fogDensity(p);
        if (sigma <= 1e-7)
            continue;
        float3 Lin = sunL * (sunShadow(p) * cloudShadowAt(cloudShadowTex, p)) + skyLight;
        float stepT = exp(-sigma * dt);
        S += T * Lin * (1.0 - stepT);
        T *= stepT;
    }
    return float4(min(S * preExposure(), MAX_HDR), T);
}

struct FogResolveOut
{
    float4 scene : SV_Target0;   // premultiplied over the HDR scene
    float4 history : SV_Target1; // rgb in-scattered, a transmittance
};

[shader("fragment")]
FogResolveOut fsFogResolve(FullscreenOut i)
{
    int2 px = int2(i.pos.xy);
    float d0 = sceneDepth.Load(int3(px, 0));
    int2 traceMax = int2(fogPass.size.xy) - 1;
    // The 2x2 nearest ray results (half resolution), weighted by distance and depth similarity.
    int2 base = (px - int2(fogPass.offset.xy)) >> 1;
    float4 sum = 0.0, cmin = 1e9, cmax = -1e9;
    float wsum = 0.0;
    for (int k = 0; k < 4; k++)
    {
        int2 h = clamp(base + int2(k & 1, k >> 1), int2(0), traceMax);
        int2 q = min(h * 2 + int2(fogPass.offset.xy), int2(fogPass.size.zw) - 1);
        float dq = sceneDepth.Load(int3(q, 0));
        float wd = (d0 <= 0.0 && dq <= 0.0) ? 1.0 : saturate(1.0 - abs(1.0 - d0 / max(dq, 1e-12)) * 20.0);
        float2 off = float2(q - px) * 0.5;
        float w = max(wd, 1e-3) * exp(-dot(off, off));
        float4 s = fogTrace.Load(int3(h, 0));
        sum += s * w;
        wsum += w;
        cmin = min(cmin, s);
        cmax = max(cmax, s);
    }
    float4 f = sum / wsum;
    float2 uv = (float2(px) + 0.5) / fogPass.size.zw;
    float2 prevUv = uv + sceneMotion.Load(int3(px, 0)).xy;
    if (fogPass.params.y < 0.5 && all(prevUv >= 0.0) && all(prevUv <= 1.0))
    {
        // Widen the clamp a little: four samples are a tight box for noisy, jittered rays.
        float4 pad = (cmax - cmin) * 0.25 + float4(0.0, 0.0, 0.0, 0.01);
        float4 hist = clamp(fogHistory.SampleLevel(linearClamp, prevUv, 0), cmin - pad, cmax + pad);
        f = lerp(hist, f, 0.08);
    }
    FogResolveOut o;
    o.history = f;
    o.scene = float4(f.rgb, 1.0 - f.a);
    return o;
}
