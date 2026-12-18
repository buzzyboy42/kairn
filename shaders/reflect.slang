// Reflections without ray tracing hardware (screen space), and the resolve and composite every mode uses.
// See reflect_common.slang for the overall scheme. Bindings: common.slang, then reflect_common.slang.
#include "common.slang"
#include "reflect_common.slang"

// Marches the depth buffer along the ray: steps grow quadratically (fine near the surface), then a binary search
// refines the crossing. Returns how much to trust the hit (fades near the screen edges and the march's end).
float traceScreen(float3 origin, float3 dir, float jitter, out float2 hitUv)
{
    const int STEPS = 28;
    float maxT = refl.params.z;
    hitUv = 0.0;
    float tPrev = 0.0;
    for (int i = 1; i <= STEPS; i++)
    {
        float k = (float(i) - jitter) / float(STEPS);
        float t = maxT * k * k;
        float3 p = origin + dir * t;
        float4 c = mul(frame.viewProj, float4(p, 1.0));
        if (c.w <= 0.01)
            return 0.0; // behind the camera
        float3 ndc = c.xyz / c.w;
        float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        if (any(uv < 0.0) || any(uv > 1.0))
            return 0.0;
        float d = sceneDepth.Load(int3(int2(uv * refl.size.zw), 0));
        if (d > 0.0 && ndc.z < d) // the ray went behind the depth buffer
        {
            float sceneZ = c.w * ndc.z / d;
            float thickness = max(0.25, (t - tPrev) * 1.5);
            if (c.w - sceneZ > thickness)
            {
                tPrev = t;
                continue; // passed behind a thin object: keep going
            }
            float lo = tPrev, hi = t;
            for (int b = 0; b < 5; b++)
            {
                float mid = 0.5 * (lo + hi);
                float4 cm = mul(frame.viewProj, float4(origin + dir * mid, 1.0));
                float3 nm = cm.xyz / cm.w;
                float2 um = float2(nm.x * 0.5 + 0.5, 0.5 - nm.y * 0.5);
                float dm = sceneDepth.Load(int3(int2(saturate(um) * (refl.size.zw - 1.0)), 0));
                if (dm > 0.0 && nm.z < dm) { hi = mid; uv = um; }
                else lo = mid;
            }
            hitUv = uv;
            float2 edge = min(uv, 1.0 - uv);
            return saturate(min(edge.x, edge.y) * 12.0) * saturate((1.0 - k) * 6.0);
        }
        tPrev = t;
    }
    return 0.0;
}

[shader("fragment")]
float4 fsTraceScreen(FullscreenOut i) : SV_Target
{
    ReflPixel p;
    if (!reflPixel(i.pos.xy, p))
        return float4(0.0, 0.0, 0.0, -1.0);
    float jitter = reflRandom(uint2(i.pos.xy) + 7u, uint(refl.params.x) + 13u).x;
    float2 uv;
    float trust = traceScreen(reflOrigin(p), p.R, jitter, uv);
    // Off screen nothing is known: the sky, dimmed where the GI probes say it is hidden.
    float3 L = reflSky(p.R, p.roughness) * p.specOcc * preExposure();
    if (trust > 0.0)
        L = lerp(L, sceneColor.SampleLevel(linearClamp, uv, 0).rgb, trust);
    return float4(min(L, MAX_HDR), 1.0);
}

// Back to the scene's resolution: a depth- and normal-aware blur of the half-resolution samples (wider for rougher
// surfaces), then accumulation with last frame's result, clamped to what this frame's samples allow.
[shader("fragment")]
float4 fsResolve(FullscreenOut i) : SV_Target
{
    int2 px = int2(i.pos.xy);
    if (reflWeight.Load(int3(px, 0)).a < 0.5)
        return float4(0.0);
    float4 surf = reflSurface.Load(int3(px, 0));
    float3 N = octDecode(surf.xy);
    float rough = surf.z;
    float d0 = sceneDepth.Load(int3(px, 0));
    int2 hp = px / 2;
    int radius = rough < 0.1 ? 1 : 2;
    float sigma = lerp(0.7, 1.7, saturate(rough * 2.5));
    float normalPower = lerp(64.0, 8.0, saturate(rough * 2.5));
    float3 sum = 0.0, cmin = 1e9, cmax = -1e9;
    float wsum = 0.0;
    int2 traceMax = int2(refl.size.xy) - 1;
    for (int dy = -radius; dy <= radius; dy++)
    {
        for (int dx = -radius; dx <= radius; dx++)
        {
            int2 h = clamp(hp + int2(dx, dy), int2(0), traceMax);
            float4 s = reflTrace.Load(int3(h, 0));
            if (s.a < 0.0)
                continue;
            int2 q = min(h * 2 + int2(refl.offset.xy), int2(refl.size.zw) - 1);
            float dq = sceneDepth.Load(int3(q, 0));
            float wd = saturate(1.0 - abs(1.0 - d0 / max(dq, 1e-12)) * 40.0);
            float wn = pow(saturate(dot(N, octDecode(reflSurface.Load(int3(q, 0)).xy))), normalPower);
            float2 off = float2(q - px) * 0.5;
            float w = wd * wn * exp(-dot(off, off) / (2.0 * sigma * sigma));
            if (w < 1e-4)
                continue;
            sum += s.rgb * w;
            wsum += w;
            cmin = min(cmin, s.rgb);
            cmax = max(cmax, s.rgb);
        }
    }

    float2 uv = (float2(px) + 0.5) / refl.size.zw;
    float2 prevUv = uv + sceneMotion.Load(int3(px, 0)).xy;
    float4 hist = reflHistory.SampleLevel(linearClamp, prevUv, 0);
    bool valid = refl.params.y < 0.5 && all(prevUv > 0.0) && all(prevUv < 1.0) && hist.a > 0.5;
    if (wsum <= 1e-4)
        return valid ? hist : float4(0.0);
    float3 cur = sum / wsum;
    if (!valid)
        return float4(cur, 1.0);
    // Clamp the history into this frame's range (a little wider for rough surfaces, which are noisier).
    float3 pad = (cmax - cmin) * (0.1 + rough);
    float3 h = clamp(hist.rgb, cmin - pad, cmax + pad);
    float n = min(hist.a, lerp(6.0, 24.0, saturate(rough * 2.5)));
    return float4(lerp(h, cur, 1.0 / (n + 1.0)), n + 1.0);
}

// Adds weight x reflection to the lit scene (additive blending into the HDR target).
[shader("fragment")]
float4 fsComposite(FullscreenOut i) : SV_Target
{
    int2 px = int2(i.pos.xy);
    float4 w = reflWeight.Load(int3(px, 0));
    if (w.a < 0.5)
        return float4(0.0);
    float3 r = reflResolved.Load(int3(px, 0)).rgb;
    return float4(min(r * w.rgb * w.rgb, MAX_HDR), 0.0);
}
