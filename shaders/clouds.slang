// Cloud passes (the density and lighting are in clouds_common.slang):
//   fsCloudShadow   256x256 top-down map of sunlight through the layer, around the camera (cloudShadowAt in common)
//   fsClouds        the clouds seen from the camera at quarter resolution, a new jittered march every frame
//   fsCloudResolve  accumulation over frames (clouds are far away: reprojected by view direction)
// The sky pass (atmosphere.slang fsSky) puts the result over the sky.
// Bindings: common.slang, clouds_common.slang (textures 6-7, sampler 2), then buffer 1 and textures 8-9.
#include "common.slang"
#include "clouds_common.slang"

struct CloudPassConstants
{
    float4 size;   // xy target size, zw 1 / size
    float4 params; // x frame index, y 1 = no history
};
ConstantBuffer<CloudPassConstants> cloudPass; // buffer 1
Texture2D cloudTrace;   // texture 8: this frame's march (pre-exposed rgb, a transmittance)
Texture2D cloudHistory; // texture 9: last frame's accumulated clouds

[shader("vertex")]
FullscreenOut vsCloudFullscreen(uint vid : SV_VertexID)
{
    return fullscreen(vid, 0.0);
}

float cloudNoise(uint2 px, uint f)
{
    uint h = px.x * 1973u + px.y * 9277u + f * 26699u;
    h = (h ^ (h >> 13)) * 0x5bd1e995u;
    return float(h & 0xffffu) / 65536.0;
}

[shader("fragment")]
float4 fsCloudShadow(FullscreenOut i) : SV_Target
{
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    if (L.y <= 0.0)
        return float4(1.0);
    float2 xz = frame.cloudShadow.xy + i.uv * frame.cloudShadow.z;
    float base = frame.clouds.x, top = base + frame.clouds.y, mid = base + frame.clouds.y * 0.5;
    float ly = max(L.y, 0.03);
    float3 p0 = float3(xz.x, mid, xz.y) + L * ((base - mid) / ly);
    float len = (top - base) / ly;
    const int STEPS = 10;
    float od = 0.0;
    for (int k = 0; k < STEPS; k++)
        od += cloudDensity(p0 + L * (len * (k + 0.5) / STEPS), false);
    od *= CLOUD_SIGMA * len / STEPS;
    // Soften: light scattered forward through thin cloud still reaches the ground.
    return float4(lerp(exp(-od), exp(-od * 0.25), 0.25), 0.0, 0.0, 1.0);
}

float3 viewDir(float2 uv)
{
    float4 p = mul(frame.invViewProj, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0, 1.0));
    return normalize(p.xyz / p.w - frame.cameraPos.xyz);
}

[shader("fragment")]
float4 fsClouds(FullscreenOut i) : SV_Target
{
    float3 dir = viewDir(i.uv);
    if (dir.y < -0.05 && frame.cameraPos.y < frame.clouds.x)
        return float4(0.0, 0.0, 0.0, 1.0);
    float jitter = cloudNoise(uint2(i.pos.xy), uint(cloudPass.params.x));
    float4 c = marchClouds(frame.cameraPos.xyz, dir, 40000.0, 40, 5, jitter, true);
    return float4(min(c.rgb * preExposure(), MAX_HDR), c.a);
}

[shader("fragment")]
float4 fsCloudResolve(FullscreenOut i) : SV_Target
{
    float4 cur = cloudTrace.SampleLevel(linearClamp, i.uv, 0);
    if (cloudPass.params.y > 0.5)
        return cur;
    float3 dir = viewDir(i.uv);
    float4 prev = mul(frame.prevViewProj, float4(dir, 0.0)); // far away: only rotation moves them
    if (prev.w <= 0.0)
        return cur;
    float2 puv = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5);
    if (any(puv < 0.0) || any(puv > 1.0))
        return cur;
    float4 hist = cloudHistory.SampleLevel(linearClamp, puv, 0);
    return lerp(hist, cur, 0.15);
}
