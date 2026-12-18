// PBR mesh shader (glTF metallic-roughness) lit by the sun or moon (with cascaded shadows) and the sky.
// Layouts must match Vertex (engine/assets/model.h) and DrawConstants (engine/render/frame_constants.h).
// Output is HDR, multiplied by the exposure ("pre-exposed") so it fits in fp16.
#include "common.slang"
#include "terrain_material.slang"
#include "water_common.slang"

struct Vertex
{
    float3 pos;
    float3 normal;
    float2 uv;
    float4 tangent; // w = handedness; 0 = no tangent supplied
};

struct DrawConstants
{
    float4x4 model;
    float4x4 prevModel;    // last frame's model matrix (motion vectors)
    float4x4 normalMatrix; // inverse-transpose of model
    float4 baseColor;
    float4 emissive;       // rgb
    float4 material;       // x metallic, y roughness, z alpha cutoff (0 = opaque), w occlusion strength
    float4 extra;          // x normal scale, y shadow cascade (shadow pass), z LOD, w 1 = wireframe overlay
    float4 skin;           // x first joint matrix this frame, y last frame's, z 1 = skinned (buffers 6-7)
};

StructuredBuffer<DrawConstants> draws; // buffer 1: one entry per instance (draws are instanced)
StructuredBuffer<Vertex> vertices;   // buffer 2

Texture2D baseColorTex;              // texture 6 (sRGB)
Texture2D metalRoughTex;             // texture 7 (G roughness, B metallic)
Texture2D normalTex;                 // texture 8
Texture2D emissiveTex;               // texture 9 (sRGB)
Texture2D occlusionTex;              // texture 10 (R)
Texture2D<float> shadowAtlas;        // texture 11: 2x2 cascade tiles, reverse-Z depth
SamplerState materialSampler;        // sampler 2
SamplerComparisonState shadowSampler; // sampler 3 (greater-equal: lit when nearer the light than the occluder)

// Terrain (TerrainConstants is in terrain_material.slang).
StructuredBuffer<float4> patches;         // buffer 3: (x, z, size, lod) per instance
ConstantBuffer<TerrainConstants> terrain; // buffer 4
Texture2D<float> terrainHeight;           // texture 12 (R32F, absolute y)
Texture2D terrainNormal;                  // texture 13 (RGB = normal * 0.5 + 0.5)

// Probe GI: buffer 5 constants, textures 14-15 (gi_common.slang).
#include "gi_common.slang"
Texture2D cloudShadowTex; // texture 16: sunlight through the clouds (clouds.slang fsCloudShadow)

// Skinning (animated models): per-vertex joints and weights (x joints 0|1<<16, y joints 2|3<<16, z unorm8 x 4
// weights), and this frame's joint matrices (model space x inverse bind) for every animated entity.
StructuredBuffer<uint4> skinVertices;   // buffer 6 (parallel to vertices)
StructuredBuffer<float4x4> jointMatrices; // buffer 7

// The blended joint matrix for a vertex; first = this entity's first matrix in jointMatrices.
float4x4 skinMatrix(uint vid, uint first)
{
    uint4 sv = skinVertices[vid];
    float4 w = float4(sv.z & 0xffu, (sv.z >> 8) & 0xffu, (sv.z >> 16) & 0xffu, sv.z >> 24) / 255.0;
    uint4 j = uint4(sv.x & 0xffffu, sv.x >> 16, sv.y & 0xffffu, sv.y >> 16) + first;
    float4x4 m = jointMatrices[j.x] * w.x;
    if (w.y > 0.0) m += jointMatrices[j.y] * w.y;
    if (w.z > 0.0) m += jointMatrices[j.z] * w.z;
    if (w.w > 0.0) m += jointMatrices[j.w] * w.w;
    return m;
}

// Applies skinning (when the draw is skinned and the vertex has weights) to a model-space vertex.
void skinVertex(uint vid, DrawConstants draw, inout Vertex v, out float3 prevPos)
{
    prevPos = v.pos;
    if (draw.skin.z < 0.5)
        return;
    if (skinVertices[vid].z == 0u) // rigid part of a skinned model
        return;
    float4x4 m = skinMatrix(vid, uint(draw.skin.x));
    float4x4 pm = skinMatrix(vid, uint(draw.skin.y));
    prevPos = mul(pm, float4(v.pos, 1.0)).xyz;
    v.pos = mul(m, float4(v.pos, 1.0)).xyz;
    v.normal = mul(m, float4(v.normal, 0.0)).xyz; // joints are rotations (+ uniform scale): fine for normals
    v.tangent.xyz = mul(m, float4(v.tangent.xyz, 0.0)).xyz;
}

struct VSOut
{
    float4 pos : SV_Position;
    float3 worldPos : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    float4 tangent : TEXCOORD3;
    float4 curClip : TEXCOORD4;  // unjittered, for motion vectors
    float4 prevClip : TEXCOORD5;
    nointerpolation uint instance : TEXCOORD6;
};

// The scene pass also writes what the reflection passes (reflect.slang) need: the surface (octahedral normal,
// roughness, specular occlusion) and the weight a traced reflection is added with (sqrt-encoded; 0 = none).
struct SceneOut
{
    float4 color : SV_Target0;
    float2 motion : SV_Target1;
    float4 reflSurface : SV_Target2;
    float4 reflWeight : SV_Target3;
};

SceneOut sceneOut(float2 motion)
{
    SceneOut o;
    o.color = float4(0.0, 0.0, 0.0, 1.0);
    o.motion = motion;
    o.reflSurface = float4(0.0);
    o.reflWeight = float4(0.0);
    return o;
}

[shader("vertex")]
VSOut vsMain(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    DrawConstants draw = draws[iid];
    Vertex v = vertices[vid];
    float3 prevPos;
    skinVertex(vid, draw, v, prevPos);
    float4 world = mul(draw.model, float4(v.pos, 1.0));
    float4 prevWorld = mul(draw.prevModel, float4(prevPos, 1.0));
    if (draw.emissive.w > 0.5 && draw.emissive.w < 2.5)
    {
        // Roads: pulled toward the camera a little more with distance, so coarse terrain LODs never cover them.
        float3 toCam = frame.cameraPos.xyz - world.xyz;
        float d = length(toCam);
        float3 pull = toCam / max(d, 1e-3) * min(0.03 + 0.002 * d, d * 0.05);
        world.xyz += pull;
        prevWorld.xyz += pull;
    }
    VSOut o;
    o.pos = mul(frame.viewProj, world);
    o.worldPos = world.xyz;
    o.normal = mul(draw.normalMatrix, float4(v.normal, 0.0)).xyz;
    o.uv = v.uv;
    o.tangent = float4(mul(draw.model, float4(v.tangent.xyz, 0.0)).xyz, v.tangent.w);
    o.curClip = mul(frame.viewProjNoJitter, world);
    o.prevClip = mul(frame.prevViewProj, prevWorld);
    o.instance = iid;
    return o;
}

// --- Shadow pass ---------------------------------------------------------------------------------

struct ShadowOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation uint instance : TEXCOORD1;
};

[shader("vertex")]
ShadowOut vsShadow(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    DrawConstants draw = draws[iid];
    Vertex v = vertices[vid];
    float3 prevPos;
    skinVertex(vid, draw, v, prevPos);
    ShadowOut o;
    o.pos = mul(frame.cascadeViewProj[int(draw.extra.y)], mul(draw.model, float4(v.pos, 1.0)));
    o.uv = v.uv;
    o.instance = iid;
    return o;
}

// Alpha-tested casters (foliage, fences). Opaque casters use no fragment stage at all.
[shader("fragment")]
void fsShadowCutout(ShadowOut i)
{
    DrawConstants draw = draws[i.instance];
    if (baseColorTex.Sample(materialSampler, i.uv).a * draw.baseColor.a < draw.material.z)
        discard;
}

// --- Lighting ------------------------------------------------------------------------------------

float D_GGX(float NoH, float a)
{
    float a2 = a * a;
    float d = NoH * NoH * (a2 - 1.0) + 1.0;
    return a2 / (PI * d * d);
}

// Height-correlated Smith visibility (includes the 1 / (4 NoL NoV) term).
float V_SmithGGX(float NoV, float NoL, float a)
{
    float a2 = a * a;
    float gv = NoL * sqrt(NoV * NoV * (1.0 - a2) + a2);
    float gl = NoV * sqrt(NoL * NoL * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-5);
}

float3 F_Schlick(float3 f0, float VoH)
{
    return f0 + (1.0 - f0) * pow(1.0 - VoH, 5.0);
}

// Karis' analytic approximation of the split-sum environment BRDF.
float3 EnvBRDFApprox(float3 specColor, float roughness, float NoV)
{
    const float4 c0 = float4(-1, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1, 0.0425, 1.04, -0.04);
    float4 r = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    float2 ab = float2(-1.04, 1.04) * a004 + r.zw;
    return specColor * ab.x + ab.y;
}

static const float2 POISSON[16] = {
    float2(-0.94201624, -0.39906216), float2(0.94558609, -0.76890725), float2(-0.09418410, -0.92938870),
    float2(0.34495938, 0.29387760),   float2(-0.91588581, 0.45771432), float2(-0.81544232, -0.87912464),
    float2(-0.38277543, 0.27676845),  float2(0.97484398, 0.75648379),  float2(0.44323325, -0.97511554),
    float2(0.53742981, -0.47373420),  float2(-0.26496911, -0.41893023), float2(0.79197514, 0.19090188),
    float2(-0.24188840, 0.99706507),  float2(-0.81409955, 0.91437590), float2(0.19984126, 0.78641367),
    float2(0.14383161, -0.14100790),
};

float sampleCascade(int c, float3 worldPos)
{
    float4 p = mul(frame.cascadeViewProj[c], float4(worldPos, 1.0));
    float2 uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || p.z > 1.0)
        return 1.0;
    float atlas = frame.shadowParams.x, tile = frame.shadowParams.y;
    float2 origin = float2(c & 1, c >> 1) * tile;
    float2 center = (origin + uv * tile) / atlas;
    float2 lo = (origin + 1.5) / atlas, hi = (origin + tile - 1.5) / atlas;
    float radius = 1.6 / atlas;
    float lit = 0.0;
    for (int k = 0; k < 16; k++)
        lit += shadowAtlas.SampleCmpLevelZero(shadowSampler, clamp(center + POISSON[k] * radius, lo, hi), p.z);
    return lit / 16.0;
}

int cascadeIndex(float3 worldPos)
{
    float depth = dot(worldPos - frame.cameraPos.xyz, frame.cameraForward.xyz);
    if (frame.mainLight.z < 0.5 || depth > frame.cascadeSplits[3])
        return 4;
    int c = 0;
    while (c < 3 && depth > frame.cascadeSplits[c])
        c++;
    return c;
}

float shadowFactor(float3 worldPos, float3 geomN, float3 L)
{
    int c = cascadeIndex(worldPos);
    if (c > 3)
        return 1.0;
    float depth = dot(worldPos - frame.cameraPos.xyz, frame.cameraForward.xyz);
    // Normal offset grows at grazing angles, where acne appears.
    float NoL = saturate(dot(geomN, L));
    float slope = sqrt(1.0 - NoL * NoL);
    float s = sampleCascade(c, worldPos + geomN * (frame.cascadeTexel[c] * frame.shadowParams.z * (0.5 + slope)));
    // Blend into the next cascade over the last 15% of this one (and fade out at the shadow distance).
    float start = c == 0 ? 0.0 : frame.cascadeSplits[c - 1];
    float blendStart = frame.cascadeSplits[c] - (frame.cascadeSplits[c] - start) * 0.15;
    if (depth > blendStart)
    {
        float t = saturate((depth - blendStart) / (frame.cascadeSplits[c] - blendStart));
        float next = c < 3
            ? sampleCascade(c + 1, worldPos + geomN * (frame.cascadeTexel[c + 1] * frame.shadowParams.z * (0.5 + slope)))
            : 1.0;
        s = lerp(s, next, t);
    }
    return s;
}

// Haze between the camera and the surface.
float3 applyAerialPerspective(float3 color, float3 worldPos)
{
    float3 toP = worldPos - frame.cameraPos.xyz;
    float dist = length(toP);
    return applyAerialPerspective(color, toP / max(dist, 1e-4), dist);
}

struct Surface
{
    float3 worldPos;
    float3 geomN;     // geometric normal (shadow offsets, horizon)
    float3 N;         // shading normal
    float3 base;      // albedo (linear)
    float metallic;
    float roughness;
    float ao;
    float3 emission;  // already in scene units
    float lod;        // for the LOD debug view
};

// Rain makes surfaces that face the sky wet: darker (water fills the pores) and smoother, with puddles on flat
// ground that are nearly mirrors (so traced reflections pick them up). skyVisible: 0 under a roof (from the GI
// probes), so covered ground stays dry.
void applyWetness(inout Surface s, float skyVisible)
{
    float w = frame.weather.z * skyVisible;
    if (w <= 0.001 || frame.debug.y > 0.5)
        return;
    float up = smoothstep(0.35, 0.85, s.geomN.y);
    float wet = w * lerp(0.35, 1.0, up); // walls only darken a little (rain runs down them)
    float porosity = (1.0 - s.metallic) * saturate((s.roughness - 0.2) * 2.0);
    s.base *= lerp(1.0, 0.45, wet * porosity);
    s.roughness = lerp(s.roughness, s.roughness * 0.55, wet); // a film of water: glossier, not a mirror
    // Puddles: low spots of a noise field, only on near-flat ground, growing as it gets wetter.
    float n = valueNoise(s.worldPos.xz * 0.35) * 0.65 + valueNoise(s.worldPos.xz * 1.7) * 0.35;
    float puddle = smoothstep(0.64 - 0.08 * w, 0.72 - 0.08 * w, 1.0 - n) * smoothstep(0.9, 0.97, s.geomN.y) * w;
    s.roughness = lerp(s.roughness, 0.03, puddle);
    s.base = lerp(s.base, s.base * 0.6, puddle);
    s.N = normalize(lerp(s.N, s.geomN, max(wet * 0.5, puddle)));
}

// Sun/moon with shadows + sky light + aerial perspective; returns pre-exposed HDR (or a raw debug view) and fills
// the reflection targets.
float4 shadeSurface(Surface s, inout SceneOut o)
{
    int dbg = debugView();
    // Sky light first: the probes also say how much open sky a point sees (wetness needs it).
    float3 skyE = skyIrradiance.SampleLevel(latLongSampler, latLongUv(s.N), 0).rgb * frame.atmoParams.w;
    float3 Vpre = normalize(frame.cameraPos.xyz - s.worldPos);
    float covered;
    float3 irradiance = giIrradiance(s.worldPos, s.N, Vpre, skyE, covered);
    float specOcc = lerp(1.0, saturate(luminance(irradiance) / max(luminance(skyE), 1e-6)), covered);
    // Under water: light arrives through it (tinted with depth, the sun focused into caustics), and nothing is wet.
    float3 waterTint;
    float2 waterLight = waterLightAt(s.worldPos, waterTint);
    bool submerged = any(waterTint < 0.999);
    irradiance *= waterTint;
    if (!submerged)
        applyWetness(s, smoothstep(0.25, 0.6, specOcc));
    float3 N = s.N, geomN = s.geomN;
    float3 baseColor = dbg == 4 ? float3(0.5) : s.base; // lighting only
    float metallic = s.metallic, roughness = s.roughness;
    float3 V = normalize(frame.cameraPos.xyz - s.worldPos);
    float NoV = max(dot(N, V), 1e-4);
    float3 f0 = lerp(float3(0.04), baseColor, metallic);
    float3 diffuseColor = baseColor * (1.0 - metallic);
    float a = roughness * roughness;

    // Direct light: the sun, or the moon at night, through the atmosphere and the shadow maps.
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    float3 E = lightAt(li, heightKmAt(s.worldPos));
    float NoL = saturate(dot(N, L));
    float3 color = 0.0;
    if (NoL > 0.0 && max(E.r, max(E.g, E.b)) > 0.0)
    {
        float3 H = normalize(V + L);
        float NoH = saturate(dot(N, H));
        float VoH = saturate(dot(V, H));
        float3 F = F_Schlick(f0, VoH);
        float3 specular = D_GGX(NoH, a) * V_SmithGGX(NoV, NoL, a) * F;
        float3 diffuse = diffuseColor * (1.0 - F) / PI;
        color = (diffuse + specular) * E * NoL * shadowFactor(s.worldPos, geomN, L) * cloudShadowAt(cloudShadowTex, s.worldPos) *
                waterTint * waterLight.x;
    }

    // Indirect light. Diffuse: the GI probes (sky light that gets through plus light bounced off the world), or the
    // sky irradiance map outside the probe volume. Reflections: the mipped sky panorama, dimmed where the probes
    // see less light than the open sky would give (streets between buildings don't mirror the bright sky).
    float ao = s.ao;
    float3 R = reflect(-V, N);
    float3 reflected = skyPanorama.SampleLevel(latLongSampler, latLongUv(R), sqrt(roughness) * 6.0).rgb * frame.atmoParams.w;
    float horizon = saturate(1.0 + dot(R, geomN)); // reflections pointing into the surface see nothing
    reflected *= horizon * horizon * specOcc * waterTint;
    // Smooth surfaces get a traced reflection later (reflect.slang): the sky panorama fades out here and the weight
    // the reflection pass multiplies its result by is written instead (with haze and fog folded in).
    float3 envBrdf = EnvBRDFApprox(f0, roughness, NoV) * ao;
    bool traced = frame.reflect.x > 0.5 && frame.debug.y < 0.5 && dbg != 8;
    float fade = traced ? 1.0 - smoothstep(frame.reflect.y, frame.reflect.z, roughness) : 0.0;
    color += diffuseColor * irradiance / PI * ao + envBrdf * reflected * (1.0 - fade);
    if (dbg == 8) // indirect diffuse only, on grey
        color = 0.5 * irradiance / PI * ao;
    if (fade > 0.0)
    {
        float3 w = envBrdf * (horizon * horizon * fade) * aerialTransmittance(s.worldPos);
        o.reflWeight = float4(sqrt(saturate(w)), 1.0);
        o.reflSurface = float4(octEncode(N), roughness, specOcc);
    }
    color += s.emission;
    if (dbg == 9) // reflections: the composite adds them, in color, over the scene in dim grey
        color = luminance(color) * 0.25;
    color = applyAerialPerspective(color, s.worldPos);
    float4 result = float4(min(color * preExposure(), MAX_HDR), 1.0);

    // Raw debug views: values are written as display colors (the tonemap pass passes them through).
    if (dbg == 1)
        result.rgb = baseColor;
    else if (dbg == 2)
        result.rgb = srgbToLinear(N * 0.5 + 0.5);
    else if (dbg == 3)
        result.rgb = srgbToLinear(float3(roughness, metallic, ao)); // R roughness, G metallic, B occlusion
    else if (dbg == 5)
    {
        static const float3 tints[5] = { float3(1, 0.3, 0.3), float3(0.3, 1, 0.3), float3(0.35, 0.5, 1), float3(1, 1, 0.3), float3(0.6, 0.6, 0.6) };
        float lit = NoL > 0.0 ? shadowFactor(s.worldPos, geomN, L) * NoL : 0.0;
        result.rgb = srgbToLinear(tints[cascadeIndex(s.worldPos)] * (0.2 + 0.8 * lit));
    }
    else if (dbg == 6)
    {
        static const float3 lodTints[4] = { float3(0.3, 0.9, 0.3), float3(0.95, 0.9, 0.3), float3(1, 0.55, 0.2), float3(1, 0.25, 0.25) };
        result.rgb = srgbToLinear(lodTints[clamp(int(s.lod), 0, 3)] * (0.35 + 0.65 * saturate(dot(N, normalize(float3(0.4, 1, 0.3))))));
    }
    return result;
}

// --- Procedural materials for generated geometry (MaterialData::shading, in draw.emissive.w) ------------------
// Roads: uv.x = meters from the centre line, uv.y = meters along, tangent.w = junction (0..1: markings fade out);
// extra.x = half width. Facades: uv = (window column, floor) in cells. Roofs: uv in meters.

// Anti-aliased 1D stripe: 1 inside [lo, hi].
float stripe(float x, float lo, float hi)
{
    float w = max(fwidth(x), 1e-4);
    return saturate((x - lo) / w + 0.5) * saturate((hi - x) / w + 0.5);
}

struct Procedural
{
    float3 base;
    float roughness, metallic;
    float3 emission;
};

Procedural proceduralMaterial(uint mode, float2 uv, float3 wp, float3 N, float junction, DrawConstants draw)
{
    Procedural p;
    p.base = draw.baseColor.rgb;
    p.roughness = draw.material.y;
    p.metallic = 0.0;
    p.emission = float3(0.0, 0.0, 0.0);
    float grain = valueNoise(wp.xz * 3.1) * 0.5 + valueNoise(wp.xz * 0.35) * 0.5;
    if (mode == 1) // asphalt
    {
        float x = uv.x;
        float halfW = draw.extra.x;
        float keep = 1.0 - saturate(junction); // overlapping roads at a junction shade identically (no z-fight)
        // Resolve aggregate only where the footprint is small enough to avoid shimmer.
        float detail = 1.0 - smoothstep(0.014, 0.075, length(fwidth(wp.xz)));
        float grit = (valueNoise(wp.xz * 39.0) - 0.5) * detail;
        float patch = valueNoise(wp.xz * 0.087 + grain * 0.24);
        float wear = valueNoise(float2(abs(x) * 6.7, uv.y * 0.21));
        float lane = abs(abs(abs(x) - halfW * 0.5) - 0.81);
        float tracks = keep * (1.0 - smoothstep(0.07, 0.54, lane)) * (0.58 + wear * 0.42);
        float shoulder = keep * smoothstep(halfW - 0.8, halfW, abs(x));
        p.base = float3(0.056, 0.055, 0.052) * (0.61 + 0.49 * grain + 0.28 * patch + 0.64 * grit);
        p.base *= 1.0 - 0.23 * tracks + 0.31 * shoulder;
        p.roughness = 0.82 + grit * 0.2 - tracks * 0.19 + 0.07 * shoulder;
        float edge = stripe(abs(x), halfW - 0.45, halfW - 0.30);
        float dash = stripe(abs(x), 0.0, 0.07) * stripe(frac(uv.y / 9.0), 0.0, 0.333);
        float paint = max(edge, dash) * saturate(0.66 + 0.38 * valueNoise(wp.xz * 8.0) + grit * 0.52) * keep;
        p.base = lerp(p.base, float3(0.62, 0.62, 0.6), paint);
        p.roughness = lerp(p.roughness, 0.6, paint);
    }
    else if (mode == 2) // dirt road
    {
        float x = uv.x;
        float track = (1.0 - smoothstep(0.15, 0.45, abs(abs(x) - 0.85))) * (1.0 - saturate(junction));
        p.base = float3(0.16, 0.12, 0.085) * (0.75 + 0.5 * grain) * (1.0 - 0.18 * track);
        p.roughness = 0.95;
    }
    else if (mode == 3) // facade: windows on a wall
    {
        float2 cell = floor(uv), f = frac(uv);
        float seed = hash12(float2(draw.model[0][3], draw.model[2][3]) * 0.173 + abs(N.xz) * 7.0);
        bool ground = uv.y < 1.0;
        float2 lo = ground ? float2(0.12, 0.06) : float2(0.24, 0.28);
        float2 hi = ground ? float2(0.88, 0.78) : float2(0.76, 0.82);
        float hasWin = uv.x >= 0.0 && uv.y >= 0.0 ? 1.0 : 0.0; // u < 0: blank wall; v < 0: plinth below ground
        float win = stripe(f.x, lo.x, hi.x) * stripe(f.y, lo.y, hi.y) * hasWin;
        float frame = (stripe(f.x, lo.x - 0.04, hi.x + 0.04) * stripe(f.y, lo.y - 0.04, hi.y + 0.03)) * hasWin - win;
        float floorBand = stripe(f.y, 0.0, 0.05) * hasWin; // slab line between floors
        if (uv.y < 0.0)
            p.base *= 0.6; // plinth
        p.base *= 0.85 + 0.25 * grain;
        p.base *= 1.0 - 0.25 * floorBand;
        p.base = lerp(p.base, p.base * 0.55, saturate(frame));
        p.roughness = lerp(0.85, 0.07, win);
        p.base = lerp(p.base, float3(0.025, 0.03, 0.035), win);
        // Lit rooms at night (emission only shows in the dark).
        float r = hash12(cell + seed * 113.0);
        if (r < 0.35)
        {
            float h = hash12(cell.yx + seed);
            float3 tint = lerp(float3(1.0, 0.62, 0.32), float3(1.0, 0.85, 0.65), hash12(cell * 1.7 + seed));
            p.emission = win * tint * (0.01 + 0.02 * h); // 10-30 cd/m²
        }
    }
    else if (mode == 4) // flat roof: gravel / tar
    {
        p.base = p.base * (0.7 + 0.5 * valueNoise(wp.xz * 6.0));
        p.roughness = 0.95;
    }
    else if (mode == 5) // tiled roof
    {
        float row = stripe(frac(uv.y / 0.32), 0.0, 0.12);
        float col = stripe(frac(uv.x / 0.25 + floor(uv.y / 0.32) * 0.5), 0.0, 0.06);
        p.base *= (0.8 + 0.35 * hash12(floor(float2(uv.x / 0.25, uv.y / 0.32)))) * (1.0 - 0.35 * max(row, col));
        p.roughness = 0.8;
    }
    return p;
}

// Opaque meshes use fsMain, which never discards: Apple GPUs then remove hidden fragments before shading them
// (any discard in a pipeline turns that off for every draw using it). Alpha-tested materials use fsMainCutout.
SceneOut shadeMesh(VSOut i, bool frontFacing, float4 base);

[shader("fragment")]
SceneOut fsMain(VSOut i, bool frontFacing : SV_IsFrontFace)
{
    DrawConstants draw = draws[i.instance];
    return shadeMesh(i, frontFacing, baseColorTex.Sample(materialSampler, i.uv) * draw.baseColor);
}

[shader("fragment")]
SceneOut fsMainCutout(VSOut i, bool frontFacing : SV_IsFrontFace)
{
    DrawConstants draw = draws[i.instance];
    float4 base = baseColorTex.Sample(materialSampler, i.uv) * draw.baseColor;
    if (base.a < draw.material.z)
        discard;
    return shadeMesh(i, frontFacing, base);
}

SceneOut shadeMesh(VSOut i, bool frontFacing, float4 base)
{
    DrawConstants draw = draws[i.instance];
    SceneOut o = sceneOut(motionVector(i.curClip, i.prevClip));
    if (draw.extra.w > 0.5) // wireframe overlay
        return o;

    float2 mr = metalRoughTex.Sample(materialSampler, i.uv).bg; // (metallic, roughness)
    float metallic = saturate(draw.material.x * mr.x);
    float roughness = clamp(draw.material.y * mr.y, 0.045, 1.0);

    // Normal: tangent frame from the mesh, or derived from screen-space derivatives.
    float3 geomN = normalize(i.normal);
    if (!frontFacing)
        geomN = -geomN;
    float3 N = geomN;
    // Tangent-space XY; Z rebuilt (cooked normal maps are two-channel BC5, docs/shipping.md).
    float2 nxy = normalTex.Sample(materialSampler, i.uv).xy * 2.0 - 1.0;
    float3 tn = float3(nxy, sqrt(saturate(1.0 - dot(nxy, nxy))));
    tn.xy *= draw.extra.x;
    float3 T, B;
    if (i.tangent.w != 0.0)
    {
        T = normalize(i.tangent.xyz - N * dot(N, i.tangent.xyz));
        B = cross(N, T) * i.tangent.w;
    }
    else
    {
        float3 dp1 = ddx(i.worldPos), dp2 = ddy(i.worldPos);
        float2 duv1 = ddx(i.uv), duv2 = ddy(i.uv);
        float3 dp2perp = cross(dp2, N), dp1perp = cross(N, dp1);
        T = dp2perp * duv1.x + dp1perp * duv2.x;
        B = dp2perp * duv1.y + dp1perp * duv2.y;
        float invmax = rsqrt(max(max(dot(T, T), dot(B, B)), 1e-20));
        T *= invmax;
        B *= invmax;
    }
    N = normalize(tn.x * T + tn.y * B + tn.z * N);

    Surface sf;
    sf.worldPos = i.worldPos;
    sf.geomN = geomN;
    sf.N = N;
    sf.base = base.rgb;
    sf.metallic = metallic;
    sf.roughness = roughness;
    sf.ao = lerp(1.0, occlusionTex.Sample(materialSampler, i.uv).r, draw.material.w);
    sf.emission = draw.emissive.rgb * emissiveTex.Sample(materialSampler, i.uv).rgb * frame.fog.z;
    sf.lod = draw.extra.z;
    uint mode = uint(draw.emissive.w + 0.5);
    if (mode != 0)
    {
        Procedural pm = proceduralMaterial(mode, i.uv, i.worldPos, geomN, i.tangent.w, draw);
        sf.base = pm.base;
        sf.roughness = clamp(pm.roughness, 0.045, 1.0);
        sf.metallic = pm.metallic;
        // Lit windows: physical cd/m² but held at ~1.5 after exposure, so night auto exposure doesn't clip them to
        // white (a camera or eye sees them bright and warm, not blank).
        float3 e = pm.emission * frame.fog.z;
        float exposed = luminance(e) * preExposure();
        sf.emission += e * min(1.0, 1.5 / max(exposed, 1e-6));
        sf.N = geomN;
    }
    o.color = shadeSurface(sf, o);
    return o;
}

// Clears one shadow tile (with the viewport) to far depth, when other tiles are kept from an earlier frame.
[shader("vertex")]
float4 vsClearDepth(uint vid : SV_VertexID) : SV_Position
{
    float2 uv = float2((vid << 1) & 2, vid & 2);
    return float4(uv * 2.0 - 1.0, 0.0, 1.0); // reverse-Z: 0 is infinitely far
}

// --- Terrain (CDLOD) -----------------------------------------------------------------------------
// One instanced draw: each instance is a patch of params.x^2 quads generated from the vertex id (no vertex buffer).
// Vertices morph toward the next coarser grid with distance, so neighbouring LODs meet without cracks.

static const uint2 kQuadCorners[6] = { uint2(0, 0), uint2(0, 1), uint2(1, 0), uint2(1, 0), uint2(0, 1), uint2(1, 1) };

// Bilinear height, the same surface as TerrainData::heightAt (and the physics heightfield).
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

float3 terrainVertex(uint vid, uint iid, out float lod)
{
    float4 p = patches[iid];
    uint G = uint(terrain.params.x);
    uint quad = vid / 6;
    float2 g = float2(quad % G, quad / G) + float2(kQuadCorners[vid % 6]);
    float cell = p.z / float(G);
    float2 xz = p.xy + g * cell;
    float dist = distance(frame.cameraPos.xyz, float3(xz.x, terrainHeightAt(xz), xz.y));
    float4 m = terrain.morph[int(p.w)];
    float k = saturate((dist - m.x) / max(m.y - m.x, 1e-3));
    g -= frac(g * 0.5) * 2.0 * k; // odd vertices slide onto their even neighbours
    xz = p.xy + g * cell;
    lod = p.w + k;
    return float3(xz.x, terrainHeightAt(xz), xz.y);
}

struct TerrainVOut
{
    float4 pos : SV_Position;
    float3 worldPos : TEXCOORD0;
    float4 curClip : TEXCOORD1;
    float4 prevClip : TEXCOORD2;
    float lod : TEXCOORD3;
};

[shader("vertex")]
TerrainVOut vsTerrain(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    TerrainVOut o;
    float3 wp = terrainVertex(vid, iid, o.lod);
    o.pos = mul(frame.viewProj, float4(wp, 1.0));
    o.worldPos = wp;
    o.curClip = mul(frame.viewProjNoJitter, float4(wp, 1.0));
    o.prevClip = mul(frame.prevViewProj, float4(wp, 1.0));
    return o;
}

[shader("vertex")]
float4 vsTerrainShadow(uint vid : SV_VertexID, uint iid : SV_InstanceID) : SV_Position
{
    float lod;
    float3 wp = terrainVertex(vid, iid, lod);
    return mul(frame.cascadeViewProj[int(terrain.params.w)], float4(wp, 1.0));
}


[shader("fragment")]
SceneOut fsTerrain(TerrainVOut i)
{
    SceneOut o = sceneOut(motionVector(i.curClip, i.prevClip));
    float3 wp = i.worldPos;
    float2 uv = ((wp.xz - terrain.grid.xy) / terrain.grid.z + 0.5) / terrain.grid.w;
    float4 nrmRoad = terrainNormal.SampleLevel(linearClamp, uv, 0);
    float3 geomN = normalize(nrmRoad.xyz * 2.0 - 1.0);
    float shoulder = nrmRoad.a; // 1 at road edges, fading out a few meters away

    TerrainLayers layers = terrainLayers(terrain, wp, geomN, shoulder);
    float3 col = layers.albedo;
    float rockMask = layers.rock, snow = layers.snow;

    // Small-scale bump from the fine noise, fading out with distance (hides the 1 m sample grid up close).
    float dist = distance(wp, frame.cameraPos.xyz);
    float bumpAmt = (1.0 - band(20.0, 80.0, dist)) * lerp(0.35, 0.7, rockMask) * (1.0 - snow * 0.7);
    float e = 0.15;
    float b0 = valueNoise(wp.xz * 2.1), bx = valueNoise((wp.xz + float2(e, 0)) * 2.1), bz = valueNoise((wp.xz + float2(0, e)) * 2.1);
    float3 N = normalize(geomN + float3(b0 - bx, 0, b0 - bz) * (bumpAmt / e) * 0.25);

    Surface sf;
    sf.worldPos = wp;
    sf.geomN = geomN;
    sf.N = N;
    sf.base = col;
    sf.metallic = 0.0;
    sf.roughness = lerp(lerp(0.95, 0.8, rockMask), 0.55, snow);
    sf.ao = 1.0;
    sf.emission = 0.0;
    sf.lod = i.lod;
    o.color = shadeSurface(sf, o);
    return o;
}

[shader("fragment")]
SceneOut fsTerrainWire(TerrainVOut i)
{
    return sceneOut(motionVector(i.curClip, i.prevClip));
}
