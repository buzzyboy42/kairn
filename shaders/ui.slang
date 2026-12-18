// Dear ImGui overlay (the editor, debug panels), drawn onto the display image after tonemapping.
// Vertices and indices are pulled from structured buffers, so there is no vertex layout or index buffer:
// draw(count) runs one vertex per index.

struct UiConstants
{
    float2 scale;      // points -> clip space
    float2 translate;
    uint vertexOffset; // added to every index (ImDrawCmd::VtxOffset)
    uint indexOffset;  // first index of this draw command
    uint2 pad;
};

StructuredBuffer<uint> vertices; // buffer 0: ImDrawVert as 5 words: pos.xy, uv.xy (floats), color RGBA8
StructuredBuffer<uint> indices;  // buffer 1: 32-bit indices
ConstantBuffer<UiConstants> ui;  // buffer 2
Texture2D tex;                   // texture 0 (font atlas or an image)
SamplerState samp;               // sampler 0

struct UiOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR0;
};

[shader("vertex")]
UiOut vsUi(uint vid : SV_VertexID)
{
    uint i = (indices[ui.indexOffset + vid] + ui.vertexOffset) * 5;
    float2 p = float2(asfloat(vertices[i]), asfloat(vertices[i + 1]));
    uint c = vertices[i + 4];
    UiOut o;
    o.pos = float4(p * ui.scale + ui.translate, 0.0, 1.0);
    o.uv = float2(asfloat(vertices[i + 2]), asfloat(vertices[i + 3]));
    o.color = float4(c & 255, (c >> 8) & 255, (c >> 16) & 255, c >> 24) / 255.0;
    return o;
}

[shader("fragment")]
float4 fsUi(UiOut i) : SV_Target
{
    return i.color * tex.Sample(samp, i.uv);
}
