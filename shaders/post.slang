// HDR post-processing, in frame order:
//   fsLuminance  HDR -> 256x128 log2 luminance (mips are generated; the last one is the scene average)
//   fsExposure   1x1: adapts exposure toward the metered value (or a fixed EV100)
//   fsBloomDown  13-tap downsample chain (first step uses a Karis average against fireflies)
//   fsBloomUp    tent upsample, adding each level back
//   fsTonemap    exposure correction, bloom, night vision, AgX, sRGB, dither -> display
//   fsTaa        temporal upscaling + anti-aliasing (runs first, right after the scene)
#include "common.slang"

struct PassConstants
{
    float4 params;  // bloom/luminance: x,y source texel size, z 1 = first bloom step
                    // taa: x,y jitter (input pixels), z minimum blend weight (1 = reset), w 1 = ignore motion
                    // (a capture's history is of the same still frame)
    float4 params2; // taa: input width, height, output width, height
};

ConstantBuffer<PassConstants> pass; // buffer 1
Texture2D source;                   // texture 6
Texture2D source2;                  // texture 7
Texture2D<float> exposureNew;       // texture 8 (exposure written this frame)
Texture2D source3;                  // texture 9 (taa: motion vectors)
Texture2D<float> depthTex;          // texture 10 (taa: scene depth, reverse-Z)

[shader("vertex")]
FullscreenOut vsFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0);
}

// Exposure maps scene luminance to the HDR target: hdr = luminance * exposure. EV100 <-> exposure:
float exposureFromEv(float ev) { return 1.0 / (1.2 * exp2(ev)); }
float evFromExposure(float e) { return log2(1.0 / (1.2 * max(e, 1e-12))); }

[shader("fragment")]
float4 fsLuminance(FullscreenOut i) : SV_Target
{
    float2 t = pass.params.xy;
    float3 c = source.SampleLevel(linearClamp, i.uv + t * float2(-0.25, -0.25), 0).rgb
             + source.SampleLevel(linearClamp, i.uv + t * float2(0.25, -0.25), 0).rgb
             + source.SampleLevel(linearClamp, i.uv + t * float2(-0.25, 0.25), 0).rgb
             + source.SampleLevel(linearClamp, i.uv + t * float2(0.25, 0.25), 0).rgb;
    float lum = luminance(c * 0.25) / preExposure();
    // Center-weighted metering: the middle of the frame counts more.
    float2 d = i.uv - 0.5;
    float w = 1.0 - 0.5 * saturate(dot(d, d) * 3.0);
    return float4(log2(max(lum, 1e-5)) * w, w, 0.0, 1.0);
}

[shader("fragment")]
float fsExposure(FullscreenOut i) : SV_Target
{
    float2 avg = source.SampleLevel(linearClamp, float2(0.5, 0.5), 16.0).rg; // last mip: weighted mean
    float avgLog = avg.x / max(avg.y, 1e-4);
    float target;
    if (frame.exposureParams.z > 0.5)
        // Reflected-light meter (K = 12.5), plus 0.8 stops so the average lands near 18% grey rather than 10%.
        target = clamp(avgLog + log2(100.0 / 12.5) - 0.8, -3.0, 17.0);
    else
        target = frame.exposureParams.y;
    target -= frame.exposureParams.x; // compensation: + stops = brighter
    float prev = evFromExposure(preExposure());
    float ev = target;
    if (frame.post.y < 0.5)
    {
        float speed = target > prev ? 3.0 : 1.5; // eyes adapt to brightness faster than to darkness
        ev = prev + (target - prev) * (1.0 - exp(-frame.exposureParams.w * speed));
    }
    return exposureFromEv(ev);
}

float3 karis(float3 c) { return c / (1.0 + luminance(c)); }

[shader("fragment")]
float4 fsBloomDown(FullscreenOut i) : SV_Target
{
    float2 t = pass.params.xy;
    float2 uv = i.uv;
    float3 a = source.SampleLevel(linearClamp, uv + t * float2(-2, -2), 0).rgb;
    float3 b = source.SampleLevel(linearClamp, uv + t * float2(0, -2), 0).rgb;
    float3 c = source.SampleLevel(linearClamp, uv + t * float2(2, -2), 0).rgb;
    float3 d = source.SampleLevel(linearClamp, uv + t * float2(-2, 0), 0).rgb;
    float3 e = source.SampleLevel(linearClamp, uv, 0).rgb;
    float3 f = source.SampleLevel(linearClamp, uv + t * float2(2, 0), 0).rgb;
    float3 g = source.SampleLevel(linearClamp, uv + t * float2(-2, 2), 0).rgb;
    float3 h = source.SampleLevel(linearClamp, uv + t * float2(0, 2), 0).rgb;
    float3 k = source.SampleLevel(linearClamp, uv + t * float2(2, 2), 0).rgb;
    float3 l = source.SampleLevel(linearClamp, uv + t * float2(-1, -1), 0).rgb;
    float3 m = source.SampleLevel(linearClamp, uv + t * float2(1, -1), 0).rgb;
    float3 n = source.SampleLevel(linearClamp, uv + t * float2(-1, 1), 0).rgb;
    float3 o = source.SampleLevel(linearClamp, uv + t * float2(1, 1), 0).rgb;
    if (pass.params.z > 0.5)
    {
        // Karis average per 2x2 group so a single blazing pixel cannot flicker the whole bloom.
        float3 g0 = (l + m + n + o) * 0.25, g1 = (a + b + d + e) * 0.25, g2 = (b + c + e + f) * 0.25;
        float3 g3 = (d + e + g + h) * 0.25, g4 = (e + f + h + k) * 0.25;
        float w0 = 1.0 / (1.0 + luminance(g0)), w1 = 1.0 / (1.0 + luminance(g1)), w2 = 1.0 / (1.0 + luminance(g2));
        float w3 = 1.0 / (1.0 + luminance(g3)), w4 = 1.0 / (1.0 + luminance(g4));
        float3 sum = g0 * 0.5 * w0 + (g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) * 0.125;
        return float4(sum / (0.5 * w0 + 0.125 * (w1 + w2 + w3 + w4)), 1.0);
    }
    float3 sum = e * 0.125 + (a + c + g + k) * 0.03125 + (b + d + f + h) * 0.0625 + (l + m + n + o) * 0.125;
    return float4(sum, 1.0);
}

[shader("fragment")]
float4 fsBloomUp(FullscreenOut i) : SV_Target
{
    float2 t = pass.params.xy; // texel size of the smaller level being upsampled (source)
    float2 uv = i.uv;
    float3 s = source.SampleLevel(linearClamp, uv, 0).rgb * 4.0;
    s += (source.SampleLevel(linearClamp, uv + t * float2(-1, 0), 0).rgb + source.SampleLevel(linearClamp, uv + t * float2(1, 0), 0).rgb
        + source.SampleLevel(linearClamp, uv + t * float2(0, -1), 0).rgb + source.SampleLevel(linearClamp, uv + t * float2(0, 1), 0).rgb) * 2.0;
    s += source.SampleLevel(linearClamp, uv + t * float2(-1, -1), 0).rgb + source.SampleLevel(linearClamp, uv + t * float2(1, -1), 0).rgb
       + source.SampleLevel(linearClamp, uv + t * float2(-1, 1), 0).rgb + source.SampleLevel(linearClamp, uv + t * float2(1, 1), 0).rgb;
    return float4(s / 16.0 + source2.SampleLevel(linearClamp, uv, 0).rgb, 1.0);
}

// --- TAAU: temporal upscaling + anti-aliasing ----------------------------------------------------
// Each output pixel gathers the 3x3 nearest jittered input samples (Gaussian weights by distance), reprojects
// the history with the closest-depth motion vector, clips it to the local color range in YCoCg, and blends.
// Colors are filtered in a compressed space (c / (1 + luma)) so bright pixels can't dominate.

float3 compress(float3 c) { return c / (1.0 + luminance(c)); }
float3 uncompress(float3 c) { return c / max(1.0 - luminance(c), 1e-4); }
float3 rgbToYCoCg(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }
float3 yCoCgToRgb(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }

// 5-tap Catmull-Rom (bilinear taps arranged to cover the 4x4 footprint), sharper than bilinear history.
float3 sampleCatmullRom(Texture2D tex, float2 uv, float2 size)
{
    float2 pos = uv * size;
    float2 t1 = floor(pos - 0.5) + 0.5;
    float2 f = pos - t1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 t12 = (t1 + w2 / w12) / size;
    float2 t0 = (t1 - 1.0) / size, t3 = (t1 + 2.0) / size;
    float3 r = tex.SampleLevel(linearClamp, float2(t12.x, t0.y), 0).rgb * (w12.x * w0.y)
             + tex.SampleLevel(linearClamp, float2(t0.x, t12.y), 0).rgb * (w0.x * w12.y)
             + tex.SampleLevel(linearClamp, t12, 0).rgb * (w12.x * w12.y)
             + tex.SampleLevel(linearClamp, float2(t3.x, t12.y), 0).rgb * (w3.x * w12.y)
             + tex.SampleLevel(linearClamp, float2(t12.x, t3.y), 0).rgb * (w12.x * w3.y);
    float wsum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(r / wsum, 0.0);
}

[shader("fragment")]
float4 fsTaa(FullscreenOut i) : SV_Target
{
    float2 inSize = pass.params2.xy, outSize = pass.params2.zw;
    float2 jitter = pass.params.xy;
    // The input sample at pixel center k + 0.5 shows the unjittered image at k + 0.5 - jitter.
    float2 p = i.uv * inSize;
    int2 base = int2(floor(p + jitter));
    int2 maxPx = int2(inSize) - 1;

    float3 sum = 0.0, m1 = 0.0, m2 = 0.0;
    float wsum = 0.0, wmax = 0.0, nearest = -1.0;
    int2 nearestPx = clamp(base, 0, maxPx);
    for (int dy = -1; dy <= 1; dy++)
    {
        for (int dx = -1; dx <= 1; dx++)
        {
            int2 q = clamp(base + int2(dx, dy), 0, maxPx);
            float3 c = compress(source.Load(int3(q, 0)).rgb);
            float2 d = (float2(q) + 0.5 - jitter) - p;
            float w = exp(-2.29 * dot(d, d)); // Gaussian fit of Blackman-Harris (radius ~1.5 px)
            sum += c * w;
            wsum += w;
            wmax = max(wmax, w);
            float3 y = rgbToYCoCg(c);
            m1 += y;
            m2 += y * y;
            float z = depthTex.Load(int3(q, 0));
            if (z > nearest) { nearest = z; nearestPx = q; }
        }
    }
    float3 current = sum / max(wsum, 1e-5);

    // Reproject with the motion of the nearest surface (keeps edges of moving objects clean).
    float2 prevUv = i.uv + source3.Load(int3(nearestPx, 0)).xy * (1.0 - pass.params.w);
    float3 mean = m1 / 9.0;
    float3 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
    float3 history = rgbToYCoCg(compress(sampleCatmullRom(source2, prevUv, outSize)));
    history = clamp(history, mean - 1.25 * sigma, mean + 1.25 * sigma);

    // Trust new samples more when one lands close to this output pixel.
    float alpha = max(pass.params.z, lerp(0.03, 0.15, wmax));
    if (any(prevUv < 0.0) || any(prevUv > 1.0))
        alpha = 1.0;
    float3 result = lerp(yCoCgToRgb(history), current, alpha);
    return float4(uncompress(result), 1.0);
}

// --- AgX (Troy Sobotka), polynomial fit by Benjamin Wrensch --------------------------------------

float3 agxContrast(float3 x)
{
    float3 x2 = x * x, x4 = x2 * x2;
    return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}

float3 agx(float3 c)
{
    // Matrices written row by row as in the reference (column-major GLSL), hence mul(c, M).
    const float3x3 inset = float3x3(0.842479062253094, 0.0423282422610123, 0.0423756549057051,
                                    0.0784335999999992, 0.878468636469772, 0.0784336,
                                    0.0792237451477643, 0.0791661274605434, 0.879142973793104);
    const float3x3 outset = float3x3(1.19687900512017, -0.0528968517574562, -0.0529716355144438,
                                     -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
                                     -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    const float minEv = -12.47393, maxEv = 4.026069;
    c = mul(c, inset);
    c = clamp(log2(max(c, 1e-10)), minEv, maxEv);
    c = (c - minEv) / (maxEv - minEv);
    c = agxContrast(c);
    // Look: a touch more punch and saturation than the neutral base.
    float luma = luminance(c);
    c = pow(max(c, 0.0), 1.12);
    c = luma + 1.12 * (c - luma);
    c = mul(c, outset);
    return pow(max(c, 0.0), 2.2); // back to linear
}

[shader("fragment")]
float4 fsTonemap(FullscreenOut i) : SV_Target
{
    if (frame.debug.y > 0.5) // raw debug view: already display values
        return float4(linearToSrgb(saturate(source.SampleLevel(linearClamp, i.uv, 0).rgb)), 1.0);

    float exposure = exposureNew.Load(int3(0, 0, 0));
    float correction = exposure / preExposure();
    float3 c = source.SampleLevel(linearClamp, i.uv, 0).rgb * correction;
    float3 bloom = source2.SampleLevel(linearClamp, i.uv, 0).rgb * correction / max(frame.post.w, 1.0);
    c = lerp(c, bloom, frame.post.x);

    // Night vision: in the dark, eyes lose color and shift blue (Purkinje effect). Pixels well above the adapted
    // level (lamps, lit windows) are seen by cones and keep their color.
    float ev = log2(1.0 / (1.2 * exposure));
    float scotopic = smoothstep(3.0, -2.0, ev) * 0.7 * (1.0 - smoothstep(0.4, 1.2, luminance(c)));
    c = lerp(c, luminance(c) * float3(0.62, 0.78, 1.0), scotopic);

    c = agx(c);
    c = linearToSrgb(saturate(c));
    // Dither away banding in skies and fog.
    c += (hash12(i.pos.xy + frac(frame.post.z * 0.618) * 97.0) - 0.5) / 255.0;
    return float4(c, 1.0);
}
