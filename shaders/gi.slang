// GI probe updates and the software tracer (for GPUs without ray tracing). See gi_common.slang for the probe layout.
//
// Each update draws one quad per probe over its atlas tile and blends the new result in with hysteresis (constant
// blending, k = 1 - hysteresis; probes on their first update are drawn separately with k = 1). Border texels compute the interior texel they mirror,
// so bilinear sampling across the octahedral seam is seamless without a copy pass.
//
// Bindings: common.slang, gi_common.slang, gi_trace_common.slang, then buffer 7 boxes (software tracer) and
// texture 11 the ray results (x = ray, y = probe entry; rgb scaled radiance, a distance, negative = backface).
#include "common.slang"
#include "gi_common.slang"
#include "gi_trace_common.slang"

// Software scene: boxes (buildings, rocks, trees as their bounds) and the terrain heightfield.
struct GiBox
{
    float4 r0, r1, r2; // world -> box space (the box is [-1, 1]^3), rows of a 3x4 matrix
    uint4 info;        // x instance (giInstances), y albedo (RGBA8)
};
StructuredBuffer<GiBox> giBoxes; // buffer 7
Texture2D giTrace;               // texture 11

// --- Probe updates ---------------------------------------------------------------------------------------------

struct TileOut
{
    float4 pos : SV_Position;
    nointerpolation uint row : TEXCOORD0;
};

static const float2 kTileCorners[6] = { float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1) };

TileOut tileVertex(uint vid, uint iid, int tileSize, float2 atlasSize)
{
    uint row = iid + uint(gi.params3.x);
    uint4 e = giEntries[row];
    int2 tile = giTile(int(e.x), giStorageFromIndex(e.y));
    float2 px = float2(tile * tileSize) + kTileCorners[vid] * float(tileSize);
    TileOut o;
    o.pos = float4(px.x / atlasSize.x * 2.0 - 1.0, 1.0 - px.y / atlasSize.y * 2.0, 0.0, 1.0);
    o.row = row;
    return o;
}

[shader("vertex")]
TileOut vsTileIrradiance(uint vid : SV_VertexID, uint iid : SV_InstanceID) { return tileVertex(vid, iid, GI_IRR_TILE, gi.atlas.xy); }
[shader("vertex")]
TileOut vsTileDistance(uint vid : SV_VertexID, uint iid : SV_InstanceID) { return tileVertex(vid, iid, GI_DIST_TILE, gi.atlas.zw); }

// Tile texel t (0..n+1) -> the interior texel (0..n-1) it shows. Borders mirror across the octahedral edges.
int2 giBorderMap(int2 t, int n)
{
    int2 i = t - 1;
    bool bx = t.x == 0 || t.x == n + 1, by = t.y == 0 || t.y == n + 1;
    if (bx && by)
        return int2(t.x == 0 ? n - 1 : 0, t.y == 0 ? n - 1 : 0);
    if (bx)
        return int2(t.x == 0 ? 0 : n - 1, n - 1 - i.y);
    if (by)
        return int2(n - 1 - i.x, t.y == 0 ? 0 : n - 1);
    return i;
}

float3 giTexelDir(TileOut i, int tileSize, int inner)
{
    uint4 e = giEntries[i.row];
    int2 tile = giTile(int(e.x), giStorageFromIndex(e.y));
    int2 t = clamp(int2(i.pos.xy) - tile * tileSize, int2(0), int2(tileSize - 1));
    return octDecode((float2(giBorderMap(t, inner)) + 0.5) / float(inner) * 2.0 - 1.0);
}

[shader("fragment")]
float4 fsUpdateIrradiance(TileOut i) : SV_Target
{
    float3 n = giTexelDir(i, GI_IRR_TILE, GI_IRR_IN);
    float3 sum = 0.0;
    float wsum = 0.0, back = 0.0;
    uint rays = uint(gi.params.x);
    for (uint r = 0; r < rays; r++)
    {
        float4 v = giTrace.Load(int3(r, i.row, 0));
        if (v.a < 0.0)
        {
            back += 1.0; // backfaces carry no light; many of them mean the probe is inside something
            continue;
        }
        float w = dot(n, giRayDir(r));
        if (w <= 0.0)
            continue;
        sum += v.rgb * w;
        wsum += w;
    }
    // Cosine-weighted mean radiance times pi = irradiance (still in storage scale).
    float usable = back / float(rays) > gi.params2.z ? 0.0 : 1.0;
    return float4(wsum > 1e-4 ? sum * (PI / wsum) : float3(0.0), usable);
}

[shader("fragment")]
float4 fsUpdateDistance(TileOut i) : SV_Target
{
    float3 n = giTexelDir(i, GI_DIST_TILE, GI_DIST_IN);
    float maxDist = gi.cascadeB[giEntries[i.row].x].w;
    float2 sum = 0.0;
    float wsum = 0.0;
    uint rays = uint(gi.params.x);
    for (uint r = 0; r < rays; r++)
    {
        float c = dot(n, giRayDir(r));
        if (c <= 0.0)
            continue;
        float d = min(abs(giTrace.Load(int3(r, i.row, 0)).a), maxDist);
        float c2 = c * c, c4 = c2 * c2, c8 = c4 * c4, c16 = c8 * c8, c32 = c16 * c16;
        float w = c32 * c16 * c2; // cos^50: a narrow lobe, so distances stay sharp
        sum += float2(d, d * d) * w;
        wsum += w;
    }
    return float4(wsum > 1e-6 ? sum / wsum : float2(maxDist, maxDist * maxDist), 0.0, 0.0);
}

// Probes that just entered the volume: not usable until traced (drawn over irradiance tiles with k = 1).
[shader("fragment")]
float4 fsResetProbe(TileOut i) : SV_Target
{
    return float4(0.0, 0.0, 0.0, 0.0);
}

// --- Software tracer -------------------------------------------------------------------------------------------

float terrainHeightAt(float2 xz)
{
    float n = terrain.grid.w;
    float2 s = clamp((xz - terrain.grid.xy) / terrain.grid.z, 0.0, n - 1.0);
    int2 i = min(int2(s), int2(int(n) - 2));
    float2 f = s - float2(i);
    float h00 = terrainHeight.Load(int3(i, 0));
    float h10 = terrainHeight.Load(int3(i + int2(1, 0), 0));
    float h01 = terrainHeight.Load(int3(i + int2(0, 1), 0));
    float h11 = terrainHeight.Load(int3(i + int2(1, 1), 0));
    return lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
}

struct SoftHit
{
    float t;
    int box;       // -1 terrain, -2 nothing
    float3 N;      // world normal (boxes); terrain normals come from its texture
    bool inside;   // the ray started inside a box
};

SoftHit traceSoftware(float3 o, float3 d, float tMax)
{
    SoftHit h;
    h.t = tMax;
    h.box = -2;
    h.N = float3(0, 1, 0);
    h.inside = false;
    uint count = uint(gi.params2.w);
    for (uint b = 0; b < count; b++)
    {
        GiBox bx = giBoxes[b];
        float3 lo = float3(dot(bx.r0, float4(o, 1.0)), dot(bx.r1, float4(o, 1.0)), dot(bx.r2, float4(o, 1.0)));
        float3 ld = float3(dot(bx.r0.xyz, d), dot(bx.r1.xyz, d), dot(bx.r2.xyz, d));
        float3 inv = 1.0 / select(abs(ld) < 1e-8, float3(1e-8), ld);
        float3 t0 = (-1.0 - lo) * inv, t1 = (1.0 - lo) * inv;
        float3 tn = min(t0, t1), tf = max(t0, t1);
        float tNear = max(tn.x, max(tn.y, tn.z)), tFar = min(tf.x, min(tf.y, tf.z));
        if (tFar < max(tNear, 0.0))
            continue;
        bool inside = tNear <= 0.0;
        float t = inside ? tFar : tNear;
        if (t >= h.t)
            continue;
        h.t = t;
        h.box = int(b);
        h.inside = inside;
        float3 axis = inside ? select(tf == tFar, sign(ld), float3(0.0)) : select(tn == tNear, -sign(ld), float3(0.0));
        h.N = normalize(axis.x * bx.r0.xyz + axis.y * bx.r1.xyz + axis.z * bx.r2.xyz);
    }
    if (terrain.grid.w > 1.0)
    {
        float t = 0.0, prev = 0.0;
        float limit = min(h.t, 800.0);
        for (int k = 0; k < 96 && t < limit; k++)
        {
            float step = clamp(t * 0.04, 0.5, 12.0);
            prev = t;
            t = min(t + step, limit);
            float3 p = o + d * t;
            if (p.y < terrainHeightAt(p.xz))
            {
                float a = prev, b = t;
                for (int j = 0; j < 6; j++)
                {
                    float m = (a + b) * 0.5;
                    float3 q = o + d * m;
                    if (q.y < terrainHeightAt(q.xz))
                        b = m;
                    else
                        a = m;
                }
                h.t = b;
                h.box = -1;
                h.inside = false;
                break;
            }
        }
    }
    return h;
}

[shader("fragment")]
float4 fsTraceSoftware(FullscreenOut i) : SV_Target
{
    uint2 px = uint2(i.pos.xy);
    uint4 e = giEntries[px.y];
    float3 origin = giProbePos(e);
    float3 dir = giRayDir(px.x);
    SoftHit s = traceSoftware(origin, dir, 2000.0);
    if (s.box == -2)
        return giResult(giMiss(dir), 1e4);
    if (s.inside)
        return giResult(float3(0.0), -s.t * 0.2);
    float3 hitPos = origin + dir * s.t;
    GiHit h;
    if (s.box == -1)
    {
        h = giSurface(0u, 0u, float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1), hitPos, dir); // instance 0 is the terrain
    }
    else
    {
        GiBox bx = giBoxes[s.box];
        GiInstance inst = giInstances[bx.info.x];
        h.N = s.N;
        h.albedo = min(unpackRgba8(bx.info.y), 0.9);
        h.emissive = inst.emissive.rgb * frame.fog.z;
        h.backface = false;
    }
    if (h.backface)
        return giResult(float3(0.0), -s.t * 0.2);
    float3 p = hitPos + h.N * 0.05;
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float vis = dot(h.N, L) > 0.0 && traceSoftware(p, L, 600.0).box == -2 ? 1.0 : 0.0;
    return giResult(giShade(p, dir, h, vis), s.t);
}
