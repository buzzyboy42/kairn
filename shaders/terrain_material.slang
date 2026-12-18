// Terrain surface layers and the noise they use. Functions only (no bindings), shared by mesh.slang (the visible
// terrain) and the GI tracers (light bouncing off it), so both see the same colors.
// Layout must match TerrainConstants in engine/render/frame_constants.h.
struct TerrainConstants
{
    float4 grid;   // xy world x/z of sample (0, 0), z spacing, w samples per side
    float4 params; // x quads per patch side, y snow line, z cos(rock slope), w shadow cascade
    float4 grass, dry, rock, dirt, snow;
    float4 morph[12]; // x start, y end distance of the morph to the next coarser LOD
};

float valueNoise(float2 p)
{
    float2 i = floor(p), f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(hash12(i), hash12(i + float2(1, 0)), u.x), lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), u.x), u.y);
}

float band(float lo, float hi, float x) { return smoothstep(lo, hi, x); }

struct TerrainLayers
{
    float3 albedo;
    float rock, snow, fine;
};

// Procedural layers: grass (lush to dry), dirt patches, rock on steep slopes, snow above the snow line, gravel on
// road shoulders (`shoulder` 1 at road edges).
TerrainLayers terrainLayers(TerrainConstants terrain, float3 wp, float3 geomN, float shoulder)
{
    float big = valueNoise(wp.xz * 0.012) * 0.65 + valueNoise(wp.xz * 0.05) * 0.35;
    float mid = valueNoise(wp.xz * 0.21 + 3.7);
    float fine = valueNoise(wp.xz * 1.7) * 0.6 + valueNoise(wp.xz * 5.3) * 0.4;
    float3 col = lerp(terrain.grass.rgb, terrain.dry.rgb, band(0.42, 0.72, big + (mid - 0.5) * 0.25));
    float dirt = band(0.66, 0.74, valueNoise(wp.xz * 0.035 + 17.0) + (mid - 0.5) * 0.3);
    col = lerp(col, terrain.dirt.rgb, dirt * 0.85);
    float cosRock = terrain.params.z;
    float rockMask = 1.0 - band(cosRock - 0.05, cosRock + 0.07, geomN.y + (mid - 0.5) * 0.08);
    float strata = valueNoise(float2(wp.y * 0.45 + mid * 1.5, (wp.x + wp.z) * 0.015));
    float3 rock = terrain.rock.rgb * (0.85 + 0.3 * strata) * lerp(float3(1.0), float3(1.08, 1.0, 0.9), big);
    col = lerp(col, rock, rockMask);
    float snow = band(terrain.params.y - 15.0, terrain.params.y + 15.0, wp.y + (big - 0.5) * 40.0) *
                 band(cosRock - 0.2, cosRock + 0.05, geomN.y);
    col = lerp(col, terrain.snow.rgb, snow);
    float gravel = saturate(shoulder * 1.6 - 0.3 + (fine - 0.5) * 0.6) * (1.0 - snow);
    col = lerp(col, lerp(terrain.dirt.rgb, float3(0.17, 0.155, 0.14), 0.6), gravel);
    rockMask *= 1.0 - gravel;
    col *= 0.82 + 0.36 * fine;
    TerrainLayers l;
    l.albedo = col;
    l.rock = rockMask;
    l.snow = snow;
    l.fine = fine;
    return l;
}
