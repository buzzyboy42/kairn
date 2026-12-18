// Probe global illumination (DDGI: Majercik et al. 2019, "Dynamic Diffuse Global Illumination with Ray-Traced
// Irradiance Fields"). Light probes on a grid around the camera, in up to 3 nested cascades, trace rays every few
// frames and store what they see as irradiance (diffuse light arriving from each direction) and as distances
// (so light does not leak through walls). Surfaces blend the 8 probes around them.
//
// Include after the file's own bindings: it declares one constant buffer and two textures.
// Layout must match GiConstants in engine/render/frame_constants.h.
//
// Storage: each cascade is a toroidal grid (probe (x, y, z) of the world grid lives at (x, y, z) mod dims), so moving
// the camera only refreshes the slab of probes that entered. Atlases hold one tile per probe: column x + y * X,
// row z + cascade * Z. Irradiance tiles are 8x8 texels (6x6 octahedral + a 1 texel border), distance tiles 10x10
// (8x8 + border). Irradiance alpha says whether the probe is usable: 0 until it has been traced, and it fades to 0
// for probes inside geometry (they see mostly backfaces).

struct GiConstants
{
    float4 cascadeA[3];   // xyz world position of the cascade's first probe, w probe spacing (m)
    float4 cascadeB[3];   // xyz grid coordinate of that probe, w distance clamp (m)
    float4 dims;          // xyz probes per axis, w cascades
    float4 atlas;         // xy irradiance atlas size, zw distance atlas size (texels)
    float4 params;        // x rays per probe, y storage scale (stored = physical * y), z normal bias, w view bias (probe spacings)
    float4 params2;       // x 1 = sample probes, y hysteresis, z backface fraction that switches a probe off, w box count
    float4 params3;       // x first row of this draw (probe updates)
    float4x4 rayRotation; // random rotation of the ray set, new every update
};

ConstantBuffer<GiConstants> gi;
Texture2D giIrradianceTex; // RGBA16F: rgb irradiance (storage scale), a usable
Texture2D giDistanceTex;   // RG16F: mean distance, mean squared distance

static const int GI_IRR_TILE = 8, GI_IRR_IN = 6;
static const int GI_DIST_TILE = 10, GI_DIST_IN = 8;

// octEncode / octDecode (+Y pole) are in common.slang.

int3 giDims() { return int3(gi.dims.xyz); }

int3 giStorage(int3 g)
{
    int3 d = giDims();
    return ((g % d) + d) % d;
}

int2 giTile(int c, int3 s)
{
    int3 d = giDims();
    return int2(s.x + s.y * d.x, s.z + c * d.z);
}

float2 giAtlasUv(int2 tile, int tileSize, int inner, float2 atlasSize, float3 dir)
{
    float2 o = octEncode(dir) * 0.5 + 0.5;
    float2 px = float2(tile * tileSize) + 1.0 + o * float(inner);
    return px / atlasSize;
}

// Irradiance (lux) from one cascade; wsum = 0 if no usable probe surrounds p.
float3 giSampleCascade(int c, float3 p, float3 N, float3 V, out float wsum)
{
    float s = gi.cascadeA[c].w;
    float3 biased = p + (N * gi.params.z + V * gi.params.w) * s;
    int3 d = giDims();
    float3 local = (biased - gi.cascadeA[c].xyz) / s;
    int3 base = clamp(int3(floor(local)), int3(0), d - 2);
    float3 a = saturate(local - float3(base));
    float3 sum = 0.0;
    wsum = 0.0;
    for (int i = 0; i < 8; i++)
    {
        int3 off = int3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        int3 gl = base + off;
        int2 tile = giTile(c, giStorage(int3(gi.cascadeB[c].xyz) + gl));
        float4 irr = giIrradianceTex.SampleLevel(linearClamp, giAtlasUv(tile, GI_IRR_TILE, GI_IRR_IN, gi.atlas.xy, N), 0);
        if (irr.a < 0.05)
            continue; // not traced yet, or inside geometry
        float3 probe = gi.cascadeA[c].xyz + float3(gl) * s;
        float3 tri = lerp(1.0 - a, a, float3(off));
        // Smooth backface term: probes behind the surface count less.
        float3 toProbe = normalize(probe - p);
        float wrap = (dot(toProbe, N) + 1.0) * 0.5;
        float w = wrap * wrap + 0.2;
        // Visibility: Chebyshev test against the distances the probe saw in this direction. Only in the finest
        // cascade (near the camera, where light leaking through a wall would show); it is the costliest part.
        if (c == 0)
        {
            float3 fromProbe = biased - probe;
            float dist = length(fromProbe);
            float2 m = giDistanceTex.SampleLevel(linearClamp, giAtlasUv(tile, GI_DIST_TILE, GI_DIST_IN, gi.atlas.zw, fromProbe / max(dist, 1e-4)), 0).xy;
            if (dist > m.x)
            {
                float variance = abs(m.x * m.x - m.y);
                float diff = dist - m.x;
                float cheb = variance / (variance + diff * diff);
                w *= max(cheb * cheb * cheb, 0.0);
            }
        }
        w = max(w, 1e-6);
        const float crush = 0.2;
        if (w < crush)
            w *= w * w / (crush * crush);
        w *= tri.x * tri.y * irr.a * tri.z;
        sum += irr.rgb * w;
        wsum += w;
    }
    return wsum > 1e-5 ? sum / (wsum * gi.params.y) : float3(0.0);
}

// Irradiance (lux) at p for normal N (V toward the viewer): the finest cascade that holds p, blended into the next
// near its edges, and `fallback` outside them all. `covered` says how much came from probes (0..1).
float3 giIrradiance(float3 p, float3 N, float3 V, float3 fallback, out float covered)
{
    covered = 0.0;
    if (gi.params2.x < 0.5)
        return fallback;
    float remaining = 1.0;
    float3 E = 0.0;
    int3 d = giDims();
    for (int c = 0; c < int(gi.dims.w) && remaining > 0.01; c++)
    {
        float s = gi.cascadeA[c].w;
        float3 local = (p - gi.cascadeA[c].xyz) / s;
        float3 edge = min(local, float3(d - 1) - local);
        float e = min(edge.x, min(edge.y, edge.z));
        if (e <= 0.0)
            continue;
        float blend = saturate(e - 0.5); // fade in over the outer probe spacing
        float wsum;
        float3 Ec = giSampleCascade(c, p, N, V, wsum);
        if (wsum <= 1e-5)
            continue;
        E += Ec * blend * remaining;
        covered += blend * remaining;
        remaining *= 1.0 - blend;
    }
    return E + fallback * remaining;
}
