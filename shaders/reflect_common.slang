// Reflections: what the tracers (reflect.slang screen-space, reflect_rt.slang hardware ray tracing), the resolve and
// the composite share. Include right after common.slang: buffer 1 and textures 6-13 are the reflection inputs.
// Layout must match ReflConstants in engine/render/frame_constants.h.
//
// The scene pass writes, for smooth surfaces, the surface (octahedral normal, roughness, specular occlusion) and the
// weight a reflection is added with (EnvBRDF x occlusion x haze, sqrt-encoded). Rays are traced at half resolution:
// each trace pixel takes one scene pixel of its 2x2 block (a different one each frame) and one GGX-sampled direction.
// The resolve filters them back to the scene's resolution (by depth, normal and distance) and accumulates over
// frames; the composite adds weight x reflection to the lit scene, before temporal upscaling.

struct ReflConstants
{
    float4 size;   // xy trace size, zw scene (internal) size
    float4 params; // x frame index, y 1 = no history, z screen-space march length (m), w unused
    float4 offset; // xy this frame's scene pixel within each 2x2 block
};

ConstantBuffer<ReflConstants> refl; // buffer 1
Texture2D<float> sceneDepth;        // texture 6 (reverse-Z, jittered like this frame)
Texture2D reflSurface;              // texture 7: oct normal, roughness, specular occlusion
Texture2D reflWeight;               // texture 8: sqrt(weight) rgb, a 1 = reflective
Texture2D sceneColor;               // texture 9: the lit scene (pre-exposed), before reflections are added
Texture2D reflTrace;                // texture 10: rgb radiance (pre-exposed), a hit distance (< 0: no sample)
Texture2D reflHistory;              // texture 11: last frame's resolved reflections, a = frames accumulated
Texture2D sceneMotion;              // texture 12: last frame's uv minus this frame's
Texture2D reflResolved;             // texture 13: this frame's resolved reflections (composite input)

[shader("vertex")]
FullscreenOut vsReflFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0);
}

uint pcgHash(uint v)
{
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float2 reflRandom(uint2 px, uint frameIndex)
{
    uint h = pcgHash(px.x + pcgHash(px.y + pcgHash(frameIndex)));
    uint h2 = pcgHash(h);
    return float2(float(h & 0xffffu), float(h2 & 0xffffu)) / 65536.0;
}

// A reflection direction drawn from the GGX distribution of visible normals (Heitz 2018), with the longest part of
// the tail trimmed (less noise for a slightly tighter lobe).
float3 sampleReflection(float3 N, float3 V, float roughness, float2 u)
{
    float a = roughness * roughness;
    float3 mirror = reflect(-V, N);
    if (a < 0.003)
        return mirror;
    float3 T = normalize(abs(N.y) < 0.999 ? cross(float3(0.0, 1.0, 0.0), N) : cross(float3(1.0, 0.0, 0.0), N));
    float3 B = cross(N, T);
    float3 Vt = float3(dot(V, T), dot(V, B), max(dot(V, N), 1e-4));
    float3 Vh = normalize(float3(a * Vt.x, a * Vt.y, Vt.z));
    float lensq = Vh.x * Vh.x + Vh.y * Vh.y;
    float3 T1 = lensq > 1e-7 ? float3(-Vh.y, Vh.x, 0.0) * rsqrt(lensq) : float3(1.0, 0.0, 0.0);
    float3 T2 = cross(Vh, T1);
    float r = sqrt(u.x * 0.8);
    float phi = 2.0 * PI * u.y;
    float t1 = r * cos(phi);
    float t2 = r * sin(phi);
    float s = 0.5 * (1.0 + Vh.z);
    t2 = (1.0 - s) * sqrt(max(1.0 - t1 * t1, 0.0)) + s * t2;
    float3 Nh = t1 * T1 + t2 * T2 + sqrt(max(1.0 - t1 * t1 - t2 * t2, 0.0)) * Vh;
    float3 Ht = normalize(float3(a * Nh.x, a * Nh.y, max(Nh.z, 1e-6)));
    float3 H = Ht.x * T + Ht.y * B + Ht.z * N;
    float3 R = reflect(-V, H);
    return dot(R, N) > 0.0 ? R : mirror;
}

// The scene pixel a trace pixel works on this frame, with its surface and a sampled reflection direction.
struct ReflPixel
{
    int2 q;       // scene pixel
    float2 uv;
    float3 P, N, V, R;
    float roughness, specOcc;
};

bool reflPixel(float2 fragPos, out ReflPixel p)
{
    p = (ReflPixel)0;
    int2 hp = int2(fragPos);
    p.q = min(hp * 2 + int2(refl.offset.xy), int2(refl.size.zw) - 1);
    if (reflWeight.Load(int3(p.q, 0)).a < 0.5)
        return false;
    float d = sceneDepth.Load(int3(p.q, 0));
    if (d <= 0.0)
        return false;
    p.uv = (float2(p.q) + 0.5) / refl.size.zw;
    p.P = worldFromDepth(p.uv, d);
    float4 s = reflSurface.Load(int3(p.q, 0));
    p.N = octDecode(s.xy);
    p.roughness = s.z;
    p.specOcc = s.w;
    p.V = normalize(frame.cameraPos.xyz - p.P);
    p.R = sampleReflection(p.N, p.V, p.roughness, reflRandom(uint2(hp), uint(refl.params.x)));
    return true;
}

// Ray origin pushed off the surface; depth-buffer positions lose precision with distance.
float3 reflOrigin(ReflPixel p)
{
    return p.P + p.N * (0.03 + 0.002 * distance(p.P, frame.cameraPos.xyz));
}

// The sky in a reflection direction (physical units), blurred a little for rough surfaces.
float3 reflSky(float3 R, float roughness)
{
    return skyPanorama.SampleLevel(latLongSampler, latLongUv(R), sqrt(roughness) * 4.0).rgb * frame.atmoParams.w;
}

// Where a world point lands on screen this frame; false if off screen or hidden behind something nearer.
bool reflOnScreen(float3 wp, out float2 uv)
{
    float4 c = mul(frame.viewProj, float4(wp, 1.0));
    uv = 0.0;
    if (c.w <= 0.01)
        return false;
    float3 ndc = c.xyz / c.w;
    uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0))
        return false;
    float d = sceneDepth.Load(int3(int2(uv * refl.size.zw), 0));
    if (d <= 0.0)
        return false;
    // View depth of the scene there (reverse-Z: view depth is proportional to 1 / depth).
    float sceneZ = c.w * ndc.z / d;
    return abs(sceneZ - c.w) < 0.04 * c.w + 0.15;
}
