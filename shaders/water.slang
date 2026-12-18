// Water surfaces (the `water` prop; docs/water.md). Drawn after the opaque scene into the same targets:
//   1. fsWaterCopy: the scene so far (colour and depth) is copied, to look through the surface.
//   2. vsWater/fsWater: a camera-centred grid per body, displaced by the FFT waves (engine/water/water.cpp), lit
//      like everything else (sun with shadows, GI, haze) plus refraction, absorption, foam; the reflection is
//      traced afterwards by the reflection passes (reflSurface/reflWeight, like any smooth surface).
//   3. fsUnderwater: when the camera is under the surface, everything is seen through the water.
#include "mesh.slang"

static const int WAVE_N = 64; // texels per cascade side (water.h kN)

Texture3D<float4> waveTex;      // texture 17: slice 2c (dx, height, dz, jacobian) and 2c+1 (dh/dx, dh/dz) of cascade c
Texture2D sceneColorTex;        // texture 18: the scene before water (pre-exposed HDR)
Texture2D<float> sceneDepthTex; // texture 19: its depth (reverse-Z, 0 = sky)

struct WaterDraw
{
    float4 grid;   // x body index, y quads per side, z radius (m), w outer ring multiplier (oceans reach the horizon)
    float4 origin; // xy grid centre (world x/z), z quads per patch side
};
ConstantBuffer<WaterDraw> waterDraw; // buffer 8
StructuredBuffer<float4> waterPatches; // buffer 9: per instance, xy the patch's first quad in the grid (visible ones only)

// Wrapping bilinear fetch from one slice (vertex shaders have no samplers bound).
float4 waveFetch(int slice, float2 xz, float tile)
{
    float2 t = xz / tile * WAVE_N - 0.5;
    float2 f = floor(t);
    float2 w = t - f;
    int2 i0 = (int2(f) % WAVE_N + WAVE_N) % WAVE_N;
    int2 i1 = (i0 + 1) % WAVE_N;
    float4 a = waveTex.Load(int4(i0.x, i0.y, slice, 0));
    float4 b = waveTex.Load(int4(i1.x, i0.y, slice, 0));
    float4 c = waveTex.Load(int4(i0.x, i1.y, slice, 0));
    float4 d = waveTex.Load(int4(i1.x, i1.y, slice, 0));
    return lerp(lerp(a, b, w.x), lerp(c, d, w.x), w.y);
}

// Filtered lookup (fragment stage; sampler 2 is linear + repeat while water draws).
float4 waveSample(int slice, float2 xz, float tile)
{
    return waveTex.SampleLevel(materialSampler, float3(xz / tile, (float(slice) + 0.5) / 6.0), 0);
}

// Sun shadow on the water: one cascade, 4 taps (the surface hides the detail).
float waterShadow(float3 wp)
{
    int c = cascadeIndex(wp);
    if (c > 3)
        return 1.0;
    float4 p = mul(frame.cascadeViewProj[c], float4(wp + float3(0, frame.cascadeTexel[c], 0), 1.0));
    float2 uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || p.z > 1.0)
        return 1.0;
    float atlas = frame.shadowParams.x, tile = frame.shadowParams.y;
    float2 origin = float2(c & 1, c >> 1) * tile;
    float2 center = (origin + uv * tile) / atlas;
    float2 lo = (origin + 1.5) / atlas, hi = (origin + tile - 1.5) / atlas;
    float r = 1.2 / atlas, lit = 0.0;
    for (int k = 0; k < 4; k++)
        lit += shadowAtlas.SampleCmpLevelZero(shadowSampler, clamp(center + POISSON[k * 4] * r, lo, hi), p.z);
    return lit * 0.25;
}

// How much of cascade c is kept at this distance: a cascade's detail fades before it would alias (no mips).
float cascadeFade(int body, int c, float dist)
{
    float tile = frame.waterTiles[body][c];
    return 1.0 - smoothstep(tile * 5.0, tile * 18.0, dist);
}

struct WaterVOut
{
    float4 pos : SV_Position;
    float3 worldPos : TEXCOORD0;
    float2 gridXZ : TEXCOORD1;   // where the waves were looked up (before the sideways displacement)
    float4 curClip : TEXCOORD2;
    float4 prevClip : TEXCOORD3;
};

// Indexed and instanced: vid is a vertex of one (P+1)^2 patch, iid picks the patch.
[shader("vertex")]
WaterVOut vsWater(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    int b = int(waterDraw.grid.x);
    float G = waterDraw.grid.y;
    uint P1 = uint(waterDraw.origin.z) + 1;
    float2 g = waterPatches[iid].xy + float2(vid % P1, vid / P1);
    float2 u = g / G * 2.0 - 1.0;
    float2 a = abs(u);
    // Dense near the centre, coarser outward; the outermost ring stretches to the horizon on an ocean.
    float2 off = sign(u) * waterDraw.grid.z * (0.12 * a + 0.88 * a * a);
    if (any(a > 0.999))
        off *= waterDraw.grid.w;
    float4 rect = frame.waterRect[b];
    float2 xz = clamp(waterDraw.origin.xy + off, rect.xy - rect.zw, rect.xy + rect.zw);
    float level = frame.waterParams[b].x;
    float dist = distance(frame.cameraPos.xyz, float3(xz.x, level, xz.y));
    float3 d = 0.0;
    for (int c = 0; c < 3; c++)
    {
        float k = cascadeFade(b, c, dist);
        if (k > 0.0)
            d += waveFetch(2 * c, xz, frame.waterTiles[b][c]).xyz * k;
    }
    // Waves die down where the body ends (its edge is usually under the shore anyway).
    float2 edge = rect.zw - abs(xz - rect.xy);
    d *= saturate(min(edge.x, edge.y) / 6.0);
    float3 wp = float3(xz.x + d.x, level + d.y, xz.y + d.z);
    WaterVOut o;
    o.pos = mul(frame.viewProj, float4(wp, 1.0));
    o.worldPos = wp;
    o.gridXZ = xz;
    o.curClip = mul(frame.viewProjNoJitter, float4(wp, 1.0));
    o.prevClip = mul(frame.prevViewProj, float4(wp, 1.0));
    return o;
}

float3 waterSceneAt(float2 uv) { return sceneColorTex.SampleLevel(linearClamp, uv, 0).rgb / preExposure(); }

[shader("fragment")]
SceneOut fsWater(WaterVOut i)
{
    SceneOut o = sceneOut(motionVector(i.curClip, i.prevClip));
    int b = int(waterDraw.grid.x);
    int dbg = debugView();
    float3 wp = i.worldPos;
    float3 toCam = frame.cameraPos.xyz - wp;
    float dist = length(toCam);
    float3 V = toCam / max(dist, 1e-4);
    float wind = frame.waterColor[b].w;
    float3 body = frame.waterColor[b].rgb;

    // Surface slope and folding from the cascades still visible at this distance.
    float2 slope = 0.0;
    float fold = 0.0;   // how far the surface is folded over (whitecaps), from the jacobian
    float lost = 0.0;   // slope variance of the faded cascades: it becomes roughness
    float2 edge = frame.waterRect[b].zw - abs(i.gridXZ - frame.waterRect[b].xy);
    float calm = saturate(min(edge.x, edge.y) / 6.0);
    for (int c = 0; c < 3; c++)
    {
        float k = cascadeFade(b, c, dist);
        if (k > 0.0)
        {
            slope += waveSample(2 * c + 1, i.gridXZ, frame.waterTiles[b][c]).xy * k;
            fold += (1.0 - waveSample(2 * c, i.gridXZ, frame.waterTiles[b][c]).w) * k;
        }
        lost += (1.0 - k) * (0.02 + 0.03 * c);
    }
    slope *= calm;
    float roughness = clamp(0.02 + lost * saturate(wind / 8.0) + 0.01 * saturate(dist / 400.0), 0.02, 0.2);
    float3 N = normalize(float3(-slope.x, 1.0, -slope.y));
    float3 up = float3(0, 1, 0);
    bool below = frame.cameraPos.y < wp.y;

    // Light: the sun (or moon) through the shadow maps and clouds; sky light from the probes.
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float3 E = lightAt(li, heightKmAt(wp));
    float sunVis = waterShadow(wp) * cloudShadowAt(cloudShadowTex, wp);
    // Open water sees the open sky: the sky irradiance map stands in for the GI probes (much cheaper).
    float3 skyLight = skyIrradiance.SampleLevel(latLongSampler, latLongUv(up), 0).rgb * frame.atmoParams.w;
    // Light scattered back out of the water body (its colour) and lighting foam.
    float3 ambient = (E * saturate(L.y) * sunVis + skyLight) / PI;

    // What is behind the surface (screen space): bent by the waves, absorbed along the path through the water.
    float2 uv = i.pos.xy * frame.viewport.zw;
    float waterZ = i.pos.z;
    float sceneZ = sceneDepthTex.Load(int3(int2(i.pos.xy), 0));
    float3 scenePos = sceneZ > 0.0 ? worldFromDepth(uv, sceneZ) : wp - V * 1e4;
    float thick = distance(wp, scenePos);
    float2 bend = float2(N.x, -N.z) * 0.06 * saturate(thick / 3.0) / (1.0 + dist * 0.02);
    float2 ruv = saturate(uv + bend);
    float rz = sceneDepthTex.SampleLevel(linearClamp, ruv, 0);
    if (rz > waterZ) // the bent sample is in front of the water: don't show it through the surface
    {
        ruv = uv;
        rz = sceneZ;
    }
    float3 rpos = rz > 0.0 ? worldFromDepth(ruv, rz) : wp - V * 1e4;
    float path = below ? 0.0 : distance(wp, rpos); // from below, the camera-side water is done by fsUnderwater
    float3 ext = waterExtinction(b);
    float3 T = exp(-ext * path);
    float3 behind = waterSceneAt(ruv) * T;
    float3 inscatter = body * ambient * (1.0 - T);
    float depthBelow = wp.y - scenePos.y; // water depth here (sky behind = very deep)

    // Foam: whitecaps where the waves fold, and a broken band where the water is shallow at the shore.
    float n = valueNoise(i.gridXZ * 1.7 + frame.waterInfo.w * 0.3) * 0.6 + valueNoise(i.gridXZ * 5.3 - frame.waterInfo.w * 0.5) * 0.4;
    float fn = valueNoise(i.gridXZ * 0.9 + frame.waterInfo.w * 0.2) * 0.5 + valueNoise(i.gridXZ * 3.1) * 0.3 + n * 0.2;
    float caps = saturate((fold - 0.75) * 2.0) * smoothstep(4.0, 10.0, wind) * smoothstep(0.45, 0.75, fn);
    float shore = (1.0 - smoothstep(0.0, 0.35 + 0.25 * n, depthBelow)) * smoothstep(0.03, 0.12, depthBelow) * smoothstep(0.3, 0.6, n);
    float foam = below ? 0.0 : saturate(caps + shore * saturate(0.3 + wind * 0.15));

    float3 color;
    float NoV = saturate(dot(N, V));
    float envBrdf = EnvBRDFApprox(float3(0.02), roughness, NoV).x;
    if (!below)
    {
        // Sun glint.
        float3 spec = 0.0;
        float NoL = saturate(dot(N, L));
        if (NoL > 0.0)
        {
            float3 H = normalize(V + L);
            float a = roughness * roughness;
            spec = D_GGX(saturate(dot(N, H)), a) * V_SmithGGX(max(NoV, 1e-4), NoL, a) * F_Schlick(float3(0.02), saturate(dot(V, H))) *
                   E * NoL * sunVis;
        }
        float3 R = reflect(-V, N);
        R.y = abs(R.y); // waves pointing the reflection down still see the sky, not the ground
        bool traced = frame.reflect.x > 0.5 && frame.debug.y < 0.5 && dbg != 8;
        float3 sky = traced ? 0.0 : skyPanorama.SampleLevel(latLongSampler, latLongUv(R), sqrt(roughness) * 6.0).rgb * frame.atmoParams.w;
        float3 own = lerp((1.0 - envBrdf) * inscatter + envBrdf * sky + spec, float3(0.85) * ambient, foam);
        color = applyAerialPerspective(own, wp) + (1.0 - envBrdf) * (1.0 - foam) * behind;
        if (traced)
        {
            float3 w = envBrdf * (1.0 - foam) * aerialTransmittance(wp);
            o.reflWeight = float4(sqrt(saturate(w)), 1.0);
            o.reflSurface = float4(octEncode(N), roughness, 1.0);
        }
    }
    else
    {
        // From below: the world above through Snell's window, total internal reflection (the dark water) outside it.
        float3 Nd = -N;
        float cosI = saturate(dot(Nd, V));
        float sinT2 = 1.77 * (1.0 - cosI * cosI); // (1.33)^2 sin^2
        float window = 1.0 - smoothstep(0.9, 1.0, sinT2);
        float F = 0.02 + 0.98 * pow(1.0 - cosI, 5.0);
        float3 above = waterSceneAt(saturate(uv + float2(N.x, -N.z) * 0.08));
        color = lerp(body * ambient, above * (1.0 - F), window);
    }

    if (dbg == 9)
        color = luminance(color) * 0.25;
    o.color = float4(min(color * preExposure(), MAX_HDR), 1.0);
    if (dbg == 2)
        o.color.rgb = srgbToLinear(N * 0.5 + 0.5);
    else if (dbg == 1)
        o.color.rgb = body;
    return o;
}

[shader("vertex")]
FullscreenOut vsWaterFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0);
}

Texture2D sceneHdrTex;          // texture 20: the scene (fsWaterCopy reads it)
Texture2D<float> sceneDepthIn;  // texture 21: its depth buffer

struct CopyOut
{
    float4 color : SV_Target0;
    float depth : SV_Target1;
};

[shader("fragment")]
CopyOut fsWaterCopy(FullscreenOut i)
{
    int2 p = int2(i.pos.xy);
    CopyOut o;
    o.color = sceneHdrTex.Load(int3(p, 0));
    o.depth = sceneDepthIn.Load(int3(p, 0));
    return o;
}

// Camera under water: what lies along each view ray is dimmed and tinted by the water in front of it.
// Premultiplied blend: result = src + dst * (1 - src.a).
[shader("fragment")]
float4 fsUnderwater(FullscreenOut i) : SV_Target
{
    int b = int(frame.waterInfo.y);
    float z = sceneDepthIn.Load(int3(int2(i.pos.xy), 0));
    float3 p = z > 0.0 ? worldFromDepth(i.uv, z) : frame.cameraPos.xyz + normalize(worldFromDepth(i.uv, 1e-6) - frame.cameraPos.xyz) * 1e4;
    float d = distance(frame.cameraPos.xyz, p);
    float3 T = exp(-waterExtinction(b) * d);
    float t = dot(T, float3(0.3, 0.4, 0.3));
    // The light down here: the sun and sky, dimmed by the water above the camera.
    float depth = max(frame.waterInfo.z, 0.0);
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float3 E = lightAt(li, heightKmAt(frame.cameraPos.xyz));
    float3 skyE = skyIrradiance.SampleLevel(latLongSampler, latLongUv(float3(0, 1, 0)), 0).rgb * frame.atmoParams.w;
    float3 light = (E * saturate(L.y) + skyE) / PI * exp(-waterExtinction(b) * depth);
    float3 scatter = frame.waterColor[b].rgb * light;
    // Per-channel loss on the inscatter (red fades first), alpha from the average.
    return float4(min(scatter * (1.0 - T) * preExposure(), MAX_HDR), 1.0 - t);
}
