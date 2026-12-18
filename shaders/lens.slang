// Lens effects (engine/render/lens.cpp, docs/lighting.md "Depth of field and motion blur"), after the temporal upscale,
// on the HDR image at output resolution, in frame order:
//   fsFocus         1x1: the focus distance (manual, or what the screen centre sees), eased over time
//   fsDofDown       DOF resolution (half the output, at most 540 rows): colour + signed circle of confusion (CoC, in
//                   DOF pixels; < 0 nearer than focus)
//   fsDofTiles      1/8 of that: the largest CoC in each tile (the gather looks at its 3x3 tiles: how far to reach)
//   fsDofBlur       DOF resolution: a golden-angle spiral gather; near samples spread over what is behind them
//   fsDofFilter     DOF resolution: a small tent that smooths the gather
//   fsDofComposite  output: the sharp image, or the blurred one where it is out of focus
//   fsMbTilesX      tile columns x render rows: the longest blur vector along each row of a tile
//   fsMbTiles       one texel per tile: the longest of those down the tile (tile size = the longest blur)
//   fsMbNeighbor    the longest of each tile and its 8 neighbours
//   fsMbGather      DOF resolution: samples along that vector, weighted by depth and each sample's own motion
//                   (McGuire 2012); alpha is how far the result is blurred (output px)
//   fsMbComposite   output: the sharp image where nothing is blurred, else the gathered one
#include "common.slang"

struct LensConstants
{
    float4 dof;  // x CoC scale (aperture * focal length / sensor height * output height), y focal length (m),
                 // z largest CoC (output px), w manual focus distance (m; 0 = auto)
    float4 view; // x near plane (m), yz output width/height, w focus ease (1 = jump)
    float4 mb;   // xy input (render) width/height, z shutter (fraction of a frame), w longest blur radius (output px)
    float4 misc; // x motion blur tile size (output px), y frame index, zw depth of field resolution
};

ConstantBuffer<LensConstants> lens; // buffer 1
Texture2D source;                   // texture 6
Texture2D source2;                  // texture 7
Texture2D<float> focusTex;          // texture 8 (this frame's focus distance)
Texture2D motionTex;                // texture 9 (motion vectors: previous uv - current uv, at render resolution)
Texture2D<float> depthTex;          // texture 10 (scene depth, reverse-Z, render resolution)

[shader("vertex")]
FullscreenOut vsFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0);
}

int2 inPixel(float2 uv) { return int2(clamp(uv, 0.0, 0.99999) * lens.mb.xy); }

// Distance along the view axis (m). Reverse-Z with an infinite far plane: depth = near / distance (sky: 0).
float viewDepthAt(float2 uv)
{
    float z = depthTex.Load(int3(inPixel(uv), 0));
    return lens.view.x / max(z, 1e-7);
}

// Signed CoC radius in output pixels for a surface `d` metres away with focus at `s` (thin lens; > 0 behind the focus).
float cocPx(float d, float s)
{
    float c = lens.dof.x / max(s - lens.dof.y, 1e-3) * (1.0 - s / d);
    return clamp(c, -lens.dof.z, lens.dof.z);
}

float ign(float2 p) { return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715)))); }

// --- depth of field ----------------------------------------------------------------------------------------------

[shader("fragment")]
float4 fsFocus(FullscreenOut i) : SV_Target
{
    float target = lens.dof.w;
    if (target <= 0.0) {
        // Autofocus: the median of five points around the screen centre (one stray edge doesn't pull it).
        float d[5];
        d[0] = viewDepthAt(float2(0.5, 0.5));
        d[1] = viewDepthAt(float2(0.48, 0.5));
        d[2] = viewDepthAt(float2(0.52, 0.5));
        d[3] = viewDepthAt(float2(0.5, 0.47));
        d[4] = viewDepthAt(float2(0.5, 0.53));
        for (int a = 0; a < 5; ++a)
            for (int b = a + 1; b < 5; ++b)
                if (d[b] < d[a]) { float t = d[a]; d[a] = d[b]; d[b] = t; }
        target = d[2];
    }
    target = clamp(target, max(lens.dof.y * 1.5, 0.1), 10000.0);
    float prev = source.Load(int3(0, 0, 0)).r;
    float f = prev > 0.0 ? exp(lerp(log(prev), log(target), lens.view.w)) : target;
    return float4(f, 0, 0, 0);
}

[shader("fragment")]
float4 fsDofDown(FullscreenOut i) : SV_Target
{
    float s = focusTex.Load(int3(0, 0, 0));
    float2 t = 0.25 / lens.misc.zw;
    float3 c = 0;
    float sum = 0, nearest = 0;
    for (int k = 0; k < 4; ++k) {
        float2 uv = i.uv + t * float2((k & 1) != 0 ? 1.0 : -1.0, (k & 2) != 0 ? 1.0 : -1.0);
        c += source.SampleLevel(linearClamp, uv, 0).rgb;
        float coc = cocPx(viewDepthAt(uv), s);
        sum += coc;
        nearest = min(nearest, coc);
    }
    // A near edge keeps its CoC (so it spreads over what is behind it); elsewhere the average.
    float coc = nearest < -1.0 ? nearest : sum * 0.25;
    return float4(min(c * 0.25, MAX_HDR), coc * (lens.misc.w / lens.view.z));
}

[shader("fragment")]
float4 fsDofTiles(FullscreenOut i) : SV_Target
{
    int2 tile = int2(i.pos.xy);
    int2 size = int2(lens.misc.zw);
    float m = 0;
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
            m = max(m, abs(source.Load(int3(min(tile * 8 + int2(x, y), size - 1), 0)).a));
    return float4(m, 0, 0, 0);
}

static const float GOLDEN_ANGLE = 2.39996323;

[shader("fragment")]
float4 fsDofBlur(FullscreenOut i) : SV_Target
{
    int2 px = int2(i.pos.xy);
    float4 center = source.Load(int3(px, 0));
    float centerSize = abs(center.a);
    int2 tiles = int2(ceil(lens.misc.zw / 8.0));
    float reach = 0;
    for (int ty = -1; ty <= 1; ++ty)
        for (int tx = -1; tx <= 1; ++tx)
            reach = max(reach, source2.Load(int3(clamp(px / 8 + int2(tx, ty), int2(0, 0), tiles - 1), 0)).r);
    if (reach < 0.5) return float4(center.rgb, centerSize);
    float2 texel = 1.0 / lens.misc.zw;
    // About 18 samples whatever the reach (the spiral's step grows with it); the composite smooths what is left.
    float step = max(0.5, reach * reach / 36.0);
    float3 acc = center.rgb;
    float sizeAcc = centerSize, tot = 1;
    float radius = step;
    float ang = ign(float2(px) + lens.misc.y * 5.588238) * 2.0 * PI;
    for (int k = 0; k < 64 && radius < reach; ++k) {
        float4 s = source.SampleLevel(linearClamp, i.uv + float2(cos(ang), sin(ang)) * radius * texel, 0);
        float size = abs(s.a);
        if (s.a > center.a) size = min(size, centerSize * 2.0); // behind this pixel: can't blur over it
        float m = smoothstep(radius - 0.5, radius + 0.5, size);
        acc += lerp(acc / tot, s.rgb, m);
        sizeAcc += lerp(sizeAcc / tot, size, m);
        tot += 1;
        ang += GOLDEN_ANGLE;
        radius += step / radius;
    }
    return float4(acc / tot, sizeAcc / tot);
}

// A tent over the gather's result (four bilinear taps) hides the sparse spiral's grain.
[shader("fragment")]
float4 fsDofFilter(FullscreenOut i) : SV_Target
{
    float2 h = 0.75 / lens.misc.zw;
    return 0.25 * (source.SampleLevel(linearClamp, i.uv + float2(-h.x, -h.y), 0) +
                   source.SampleLevel(linearClamp, i.uv + float2(h.x, -h.y), 0) +
                   source.SampleLevel(linearClamp, i.uv + float2(-h.x, h.y), 0) +
                   source.SampleLevel(linearClamp, i.uv + float2(h.x, h.y), 0));
}

[shader("fragment")]
float4 fsDofComposite(FullscreenOut i) : SV_Target
{
    float3 sharp = source.Load(int3(int2(i.pos.xy), 0)).rgb;
    float s = focusTex.Load(int3(0, 0, 0));
    float coc = abs(cocPx(viewDepthAt(i.uv), s));
    float toOut = lens.view.z / lens.misc.w;
    float4 blur = source2.SampleLevel(linearClamp, i.uv, 0);
    float k = smoothstep(0.5, 2.0, max(coc, blur.a * toOut));
    return float4(lerp(sharp, blur.rgb, k), 1.0);
}

// --- motion blur -------------------------------------------------------------------------------------------------

// The blur's half-length in output pixels for a motion vector (uv per frame), capped at the longest blur.
float2 blurVec(float2 motionUv)
{
    float2 v = motionUv * lens.view.yz * (lens.mb.z * 0.5);
    float l = length(v);
    return l > lens.mb.w ? v * (lens.mb.w / l) : v;
}

// Two passes (along rows, then down columns): many short loops run far faster on the GPU than one long one each.
[shader("fragment")]
float4 fsMbTilesX(FullscreenOut i) : SV_Target
{
    float span = lens.misc.x * lens.mb.x / lens.view.y; // render pixels per tile
    int x0 = int(floor(i.pos.x) * span), x1 = min(int((floor(i.pos.x) + 1.0) * span), int(lens.mb.x));
    int y = int(i.pos.y);
    float2 best = 0;
    float bestLen = 0;
    for (int x = x0; x < x1; ++x) {
        float2 v = blurVec(motionTex.Load(int3(x, y, 0)).xy);
        float l = dot(v, v);
        if (l > bestLen) { bestLen = l; best = v; }
    }
    return float4(best, 0, 0);
}

[shader("fragment")]
float4 fsMbTiles(FullscreenOut i) : SV_Target
{
    float span = lens.misc.x * lens.mb.y / lens.view.z;
    int y0 = int(floor(i.pos.y) * span), y1 = min(int((floor(i.pos.y) + 1.0) * span), int(lens.mb.y));
    int x = int(i.pos.x);
    float2 best = 0;
    float bestLen = 0;
    for (int y = y0; y < y1; ++y) {
        float2 v = source.Load(int3(x, y, 0)).xy;
        float l = dot(v, v);
        if (l > bestLen) { bestLen = l; best = v; }
    }
    return float4(best, 0, 0);
}

[shader("fragment")]
float4 fsMbNeighbor(FullscreenOut i) : SV_Target
{
    int2 tile = int2(i.pos.xy);
    int2 size = int2(ceil(lens.view.yz / lens.misc.x));
    float2 best = 0;
    float bestLen = 0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            float2 v = source.Load(int3(clamp(tile + int2(x, y), int2(0, 0), size - 1), 0)).xy;
            float l = dot(v, v);
            if (l > bestLen) { bestLen = l; best = v; }
        }
    return float4(best, 0, 0);
}

// 1 when a is in front of (or level with) b, fading to 0 as it falls a few percent behind.
float inFront(float a, float b) { return saturate(1.0 + (b - a) / (0.03 * min(a, b) + 0.05)); }
float cone(float dist, float len) { return saturate(1.0 - dist / len); }
float cylinder(float dist, float len) { return 1.0 - smoothstep(0.95 * len, 1.05 * len, dist); }

[shader("fragment")]
float4 fsMbGather(FullscreenOut i) : SV_Target
{
    float2 outPx = i.uv * lens.view.yz;
    float3 cX = source.SampleLevel(linearClamp, i.uv, 0).rgb;
    float2 vN = source2.Load(int3(int2(outPx / lens.misc.x), 0)).xy;
    float lenN = length(vN);
    if (lenN < 0.5) return float4(cX, 0.0);
    float lenX = max(length(blurVec(motionTex.Load(int3(inPixel(i.uv), 0)).xy)), 0.5);
    float zX = viewDepthAt(i.uv);
    const int N = 12;
    float jitter = ign(floor(i.pos.xy) + lens.misc.y * 5.588238) - 0.5;
    float wsum = 1.0 / lenX;
    float3 sum = cX * wsum;
    float spread = lenX * wsum; // how far the samples that land here were blurred, weighted like them
    for (int k = 0; k < N; ++k) {
        float t = lerp(-1.0, 1.0, (k + 1.0 + jitter) / (N + 1.0));
        float2 off = vN * t;
        float2 uvY = i.uv + off / lens.view.yz;
        float dist = length(off);
        float lenY = max(length(blurVec(motionTex.Load(int3(inPixel(uvY), 0)).xy)), 0.5);
        float zY = viewDepthAt(uvY);
        float f = inFront(zY, zX); // Y is in front: its own blur reaches over X
        float b = inFront(zX, zY); // Y is behind: X's blur shows it
        float wf = f * cone(dist, lenY), wb = b * cone(dist, lenX);
        float w = wf + wb + cylinder(dist, lenY) * cylinder(dist, lenX) * 2.0;
        sum += source.SampleLevel(linearClamp, uvY, 0).rgb * w;
        wsum += w;
        spread += wf * lenY + (w - wf) * lenX;
    }
    return float4(sum / wsum, spread / wsum);
}

[shader("fragment")]
float4 fsMbComposite(FullscreenOut i) : SV_Target
{
    float3 sharp = source.Load(int3(int2(i.pos.xy), 0)).rgb;
    float4 blur = source2.SampleLevel(linearClamp, i.uv, 0);
    return float4(lerp(sharp, blur.rgb, smoothstep(0.5, 1.5, blur.a)), 1.0);
}
