// Rain: streaks in a box that follows the camera, generated from the instance id (no buffers). Each drop falls with
// the wind and wraps around the box, so the camera never outruns the rain. Drawn after the scene with its depth (so
// walls hide drops behind them), alpha blended into the HDR image. Lit by the sky (and lightning).
// Drops under cover (below the highest surface in a top-down depth map around the camera) are hidden.
// Bindings: common.slang, then buffer 1 and texture 6 (vertex stage).
#include "common.slang"

struct RainConstants
{
    float4 box;    // x box size (m), y streak length (s of fall), z opacity, w drop count
    float4 params; // x time (s), y fall speed (m/s), z occlusion map size (texels), w drop width (m)
    float4x4 occViewProj; // top-down projection of the occlusion map (depth = height, higher = larger)
};
ConstantBuffer<RainConstants> rain; // buffer 1
Texture2D<float> rainOcclusion;     // texture 6: highest cover around the camera

// True when something is above p (a roof, an awning, a tree).
bool underCover(float3 p)
{
    float4 q = mul(rain.occViewProj, float4(p, 1.0));
    float2 uv = float2(q.x * 0.5 + 0.5, 0.5 - q.y * 0.5);
    if (any(uv < 0.0) || any(uv >= 1.0))
        return false;
    // (The size comes in the constants: GetDimensions isn't reliable in the vertex stage.)
    float cover = rainOcclusion.Load(int3(int2(uv * rain.params.z), 0));
    return cover > q.z + 1e-4; // the cover is higher than the drop
}

struct RainOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0; // x along the streak, y across
    float fade : TEXCOORD1;
};

float3 hash3u(uint n)
{
    uint3 v = uint3(n, n * 16807u + 1u, n * 48271u + 7u);
    v = (v ^ (v >> 16)) * 0x7feb352du;
    v = (v ^ (v >> 15)) * 0x846ca68bu;
    v = v ^ (v >> 16);
    return float3(v & 0xffffu) / 65536.0;
}

[shader("vertex")]
RainOut vsRain(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
    static const float2 corners[6] = { float2(0, -1), float2(1, -1), float2(0, 1), float2(0, 1), float2(1, -1), float2(1, 1) };
    float B = rain.box.x;
    float3 seed = hash3u(iid);
    float speed = rain.params.y * (0.85 + 0.3 * seed.y);
    float3 vel = float3(frame.volFog.z, -speed, frame.volFog.w);
    float3 origin = frame.cameraPos.xyz - B * 0.5;
    float3 p = frac((seed * B + vel * rain.params.x - origin) / B) * B + origin;
    float3 tail = p - vel * rain.box.y;
    float4 a = mul(frame.viewProj, float4(p, 1.0));
    float4 b = mul(frame.viewProj, float4(tail, 1.0));
    RainOut o;
    float2 c = corners[vid];
    o.uv = c;
    o.fade = saturate(1.0 - length(p - frame.cameraPos.xyz) / (B * 0.5)) * saturate(length(p - frame.cameraPos.xyz) - 0.5);
    if (a.w <= 0.05 || b.w <= 0.05 || underCover(p))
    {
        o.pos = float4(0.0, 0.0, -1.0, 1.0); // behind the camera: off
        return o;
    }
    float2 sa = a.xy / a.w, sb = b.xy / b.w;
    float2 dirS = (sb - sa) * frame.viewport.xy;
    float len = length(dirS);
    float2 along = len > 1e-3 ? dirS / len : float2(0.0, 1.0);
    // Width: the drop's size on screen (streaks near the camera are thick), at least about 2 px.
    float pxPerMeter = length(frame.viewProj[1].xyz) * frame.viewport.y * 0.5 / a.w;
    float halfPx = max(0.9, rain.params.w * 0.5 * pxPerMeter);
    float2 side = float2(-along.y, along.x) * frame.viewport.zw * 2.0 * halfPx;
    float4 e = lerp(a, b, c.x);
    o.pos = e + float4(side * c.y * e.w, 0.0, 0.0);
    return o;
}

[shader("fragment")]
float4 fsRain(RainOut i) : SV_Target
{
    float across = 1.0 - abs(i.uv.y);
    float ends = sin(saturate(i.uv.x) * PI);
    float3 sky = skyIrradiance.SampleLevel(latLongSampler, float2(0.0, 0.0), 0).rgb / PI;
    sky += frame.weather.w * 1500.0 * float3(0.75, 0.8, 1.0);
    float alpha = rain.box.z * across * ends * i.fade;
    return float4(min(sky * 1.4 * preExposure(), MAX_HDR), alpha);
}
