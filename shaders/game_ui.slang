// Game UI (RmlUi documents, engine/ui): drawn onto the display image after tonemapping, before the editor.
// Vertices and indices are pulled from structured buffers (no vertex layout): draw(count) runs one vertex per index.
// Colors and textures are premultiplied alpha. CSS gradients (linear, radial, conic, repeating) are a fragment path.

struct GameUiConstants
{
    float4 m0, m1, m2, m3; // columns of (projection * transform): context pixels -> clip space
    float4 grad;           // gradient p.xy, v.xy (see UiGradient in render/ui_frame.h)
    int4 info;             // gradient function, stop count (0 = no gradient), first vertex, first index
    float4 stopPos[4];     // 16 stop positions
    float4 stopColor[16];
};

StructuredBuffer<uint> vertices;          // buffer 0: UiVertex as 5 words: x, y, color RGBA8, u, v
StructuredBuffer<uint> indices;           // buffer 1
ConstantBuffer<GameUiConstants> ui;       // buffer 2
Texture2D tex;                            // texture 0
SamplerState samp;                        // sampler 0

struct GameUiOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR0;
};

[shader("vertex")]
GameUiOut vsGameUi(uint vid : SV_VertexID)
{
    uint i = (indices[ui.info.w + vid] + ui.info.z) * 5;
    float2 p = float2(asfloat(vertices[i]), asfloat(vertices[i + 1]));
    uint c = vertices[i + 2];
    GameUiOut o;
    o.pos = ui.m0 * p.x + ui.m1 * p.y + ui.m3;
    o.uv = float2(asfloat(vertices[i + 3]), asfloat(vertices[i + 4]));
    o.color = float4(c & 255, (c >> 8) & 255, (c >> 16) & 255, c >> 24) / 255.0;
    return o;
}

float stopPosition(int i) { return ui.stopPos[i >> 2][i & 3]; }

[shader("fragment")]
float4 fsGameUi(GameUiOut i) : SV_Target
{
    int stops = ui.info.y;
    if (stops == 0) return i.color * tex.Sample(samp, i.uv);

    int func = ui.info.x;
    float2 p = ui.grad.xy, v = ui.grad.zw;
    float t = 0.0;
    if (func == 0 || func == 3) {
        t = dot(v, i.uv - p) / max(dot(v, v), 1e-6);
    } else if (func == 1 || func == 4) {
        t = length(v * (i.uv - p));
    } else {
        float2 d = i.uv - p;
        float2 r = float2(v.x * d.x + v.y * d.y, -v.y * d.x + v.x * d.y);
        t = 0.5 + atan2(-r.x, r.y) / (2.0 * 3.14159265);
    }
    if (func >= 3) {
        float t0 = stopPosition(0), t1 = stopPosition(stops - 1);
        float span = max(t1 - t0, 1e-6);
        t = t0 + (t - t0) - span * floor((t - t0) / span);
    }
    float4 color = ui.stopColor[0];
    for (int s = 1; s < stops; ++s)
        color = lerp(color, ui.stopColor[s], smoothstep(stopPosition(s - 1), stopPosition(s), t));
    return i.color * color;
}
