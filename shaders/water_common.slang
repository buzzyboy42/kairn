// Water helpers shared by the scene shaders (mesh.slang: caustics and light loss under water) and water.slang.
// No bindings: everything comes from the frame constants (waterInfo, waterRect, waterParams, waterColor, waterTiles).
// Include after common.slang and terrain_material.slang (valueNoise).

// The body of water whose extent covers xz (nearest body first), or -1.
int waterBodyAt(float2 xz)
{
    int n = int(frame.waterInfo.x);
    for (int i = 0; i < n; i++)
    {
        float4 r = frame.waterRect[i];
        if (all(abs(xz - r.xy) <= r.zw))
            return i;
    }
    return -1;
}

// Extinction per meter of water (1/m): red goes first, then green. `clarity` is about where you stop seeing the
// bottom (5% of the light left).
float3 waterExtinction(int body)
{
    return (3.0 / frame.waterParams[body].y) * float3(1.45, 0.8, 0.75);
}

// Caustics: light focused by the waves onto what is under them. A product of two drifting ridged-noise layers
// (bright lines where both ridges meet), averaging about 1 so they move light around rather than add it.
float waterCaustics(float2 xz, float depth, float wind)
{
    float t = frame.waterInfo.w;
    float scale = 0.6 / (1.0 + wind * 0.08); // calmer water: finer pattern
    float2 p = xz * scale;
    float2 warp = float2(valueNoise(p * 0.7 + t * 0.11), valueNoise(p * 0.7 - t * 0.09 + 5.1)) * 1.6;
    float a = 1.0 - abs(valueNoise(p + warp + float2(t * 0.21, t * 0.13)) * 2.0 - 1.0);
    float b = 1.0 - abs(valueNoise(p * 1.37 - warp + float2(-t * 0.17, t * 0.23) + 9.3) * 2.0 - 1.0);
    float c = pow(a * b, 4.0) * 6.0;
    float sharp = exp(-depth * 0.18);              // deeper: blurrier, weaker
    float fadeIn = smoothstep(0.0, 0.4, depth);    // none right at the waterline
    return lerp(1.0, 0.45 + c, sharp * fadeIn * saturate(wind * 0.5 + 0.2));
}

// What a point under water receives: (sun multiplier, sky multiplier). Light loses colour on the way down;
// the sun also gets caustics. (1, 1) above water.
float2 waterLightAt(float3 p, out float3 tint)
{
    tint = 1.0;
    int b = waterBodyAt(p.xz);
    if (b < 0)
        return float2(1.0, 1.0);
    float depth = frame.waterParams[b].x - p.y;
    if (depth <= 0.0)
        return float2(1.0, 1.0);
    tint = exp(-waterExtinction(b) * depth);
    return float2(waterCaustics(p.xz, depth, frame.waterColor[b].w), 1.0);
}
