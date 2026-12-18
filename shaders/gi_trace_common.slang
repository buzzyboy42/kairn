// What both GI tracers (hardware: gi_rt.slang, software: gi.slang) share: the probes being updated, the scene's
// surfaces as the rays see them, and how a hit is lit. Include after common.slang and gi_common.slang.
// Layouts must match engine/render/gi.h.
#include "terrain_material.slang"

// One probe per entry: x cascade, y storage index (x + y * X + z * X * Y), z flags (1 = first update: replace).
StructuredBuffer<uint4> giEntries;          // buffer 2

// Per instance (the TLAS user id indexes this): a.x first triangle record, a.y flags, a.z tint (RGBA8).
struct GiInstance
{
    uint4 a;
    float4 emissive; // rgb luminance (cd/m^2) added at hits
};
static const uint GI_TERRAIN = 1, GI_TWO_SIDED = 2, GI_TINT_REPLACE = 4, GI_TINT_MULTIPLY = 8;
StructuredBuffer<GiInstance> giInstances;   // buffer 3
// Per triangle: x normal (octahedral, 2 x snorm16, object space), y albedo (RGBA8, linear).
StructuredBuffer<uint2> giTriangles;        // buffer 4
ConstantBuffer<TerrainConstants> terrain;   // buffer 5
Texture2D<float> terrainHeight;             // texture 8
Texture2D terrainNormal;                    // texture 9
StructuredBuffer<float4> giRayDirs;         // buffer 6: this update's ray directions (rotated spherical Fibonacci)
Texture2D cloudShadowTex;                   // texture 10: sunlight through the clouds (clouds.slang)

[shader("vertex")]
FullscreenOut vsGiFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0);
}

float3 sphericalFibonacci(float i, float n)
{
    const float PHI = 1.6180339887;
    float phi = 2.0 * PI * frac(i * (PHI - 1.0));
    float cosTheta = 1.0 - (2.0 * i + 1.0) / n;
    float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
    return float3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
}

float3 giRayDir(uint ray)
{
    return giRayDirs[ray].xyz;
}

int3 giStorageFromIndex(uint i)
{
    int3 d = giDims();
    return int3(int(i) % d.x, (int(i) / d.x) % d.y, int(i) / (d.x * d.y));
}

// World position of the probe an entry updates.
float3 giProbePos(uint4 e)
{
    int c = int(e.x);
    int3 d = giDims();
    int3 s = giStorageFromIndex(e.y);
    int3 o = int3(gi.cascadeB[c].xyz);
    int3 g = o + (((s - o) % d) + d) % d;
    return float3(g) * gi.cascadeA[c].w;
}

float3 unpackRgba8(uint v)
{
    return float3(v & 255u, (v >> 8) & 255u, (v >> 16) & 255u) / 255.0;
}

float3 decodeNormal(uint v)
{
    float2 e = float2(float(int(v << 16) >> 16), float(int(v) >> 16)) / 32767.0;
    return octDecode(clamp(e, -1.0, 1.0));
}

struct GiHit
{
    float3 N;       // facing the ray's origin
    float3 albedo;
    float3 emissive;
    bool backface;  // hit the inside of a closed (one-sided) surface
};

// Surface at a triangle hit: world normal, albedo, emission.
GiHit giSurface(uint instance, uint primitive, float3x3 objectToWorld, float3 hitPos, float3 dir)
{
    GiInstance inst = giInstances[instance];
    GiHit h;
    h.emissive = inst.emissive.rgb * frame.fog.z;
    if ((inst.a.y & GI_TERRAIN) != 0)
    {
        float2 uv = ((hitPos.xz - terrain.grid.xy) / terrain.grid.z + 0.5) / terrain.grid.w;
        float4 nr = terrainNormal.SampleLevel(linearClamp, uv, 0);
        h.N = normalize(nr.xyz * 2.0 - 1.0);
        h.albedo = terrainLayers(terrain, hitPos, h.N, nr.a).albedo;
    }
    else
    {
        uint2 t = giTriangles[inst.a.x + primitive];
        h.N = normalize(mul(objectToWorld, decodeNormal(t.x)));
        h.albedo = unpackRgba8(t.y);
        float3 tint = unpackRgba8(inst.a.z);
        if ((inst.a.y & GI_TINT_REPLACE) != 0)
            h.albedo = tint;
        else if ((inst.a.y & GI_TINT_MULTIPLY) != 0)
            h.albedo *= tint;
    }
    h.backface = dot(h.N, dir) > 0.0;
    if (h.backface && (inst.a.y & GI_TWO_SIDED) != 0)
    {
        h.N = -h.N;
        h.backface = false;
    }
    h.albedo = min(h.albedo, 0.9); // energy conservation in the bounce feedback
    return h;
}

// Light leaving a hit toward the probe: the main light (sunVisible: 0..1 from a shadow ray), indirect light from the
// probes themselves (last update: this is what makes light bounce more than once) and emission.
float3 giShade(float3 hitPos, float3 dir, GiHit h, float sunVisible)
{
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float3 E = lightAt(li, heightKmAt(hitPos)) * saturate(dot(h.N, L)) * sunVisible * cloudShadowAt(cloudShadowTex, hitPos);
    float3 skyE = skyIrradiance.SampleLevel(latLongSampler, latLongUv(h.N), 0).rgb * frame.atmoParams.w;
    float covered;
    float3 indirect = giIrradiance(hitPos, h.N, -dir, skyE, covered);
    return h.albedo / PI * (E + indirect) + h.emissive;
}

float3 giMiss(float3 dir)
{
    return skyRadiance(dir) * frame.atmoParams.w;
}

// Packs a ray result: radiance (scaled for fp16) and the hit distance (negative for backfaces, a large value for
// misses).
float4 giResult(float3 radiance, float dist)
{
    return float4(min(radiance * gi.params.y, MAX_HDR), dist);
}
