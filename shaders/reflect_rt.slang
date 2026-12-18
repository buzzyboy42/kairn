// Reflection rays with hardware ray tracing: they see the whole GI scene, on screen or not. A hit that is visible on
// screen takes its color from the lit scene (full material detail); other hits are shaded like GI probe hits (the
// triangle's average color, the sun with a shadow ray, and the probes' light). The resolve and composite are in
// reflect.slang.
// Bindings: common.slang, reflect_common.slang (buffer 1, textures 6-13), gi_common.slang (buffer 2, textures
// 14-15), gi_trace_common.slang (buffers 3-7, textures 16-18), gi_rt_common.slang (the scene, buffer 8).
#include "common.slang"
#include "reflect_common.slang"
#include "gi_common.slang"
#include "gi_trace_common.slang"
#include "gi_rt_common.slang"

[shader("fragment")]
float4 fsTraceHardware(FullscreenOut i) : SV_Target
{
    ReflPixel p;
    if (!reflPixel(i.pos.xy, p))
        return float4(0.0, 0.0, 0.0, -1.0);
    RayDesc r;
    r.Origin = reflOrigin(p);
    r.Direction = p.R;
    r.TMin = 0.0;
    r.TMax = 3000.0;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(giScene, RAY_FLAG_NONE, 0xff, r);
    q.Proceed();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return float4(min(reflSky(p.R, p.roughness) * preExposure(), MAX_HDR), 1e4);

    float t = q.CommittedRayT();
    float3 hitPos = r.Origin + p.R * t;
    GiHit h = giSurface(q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), to3x3(q.CommittedObjectToWorld3x4()), hitPos, p.R);
    if (h.backface)
        return float4(0.0, 0.0, 0.0, t);
    float2 uv;
    float3 L;
    if (dot(h.N, frame.cameraPos.xyz - hitPos) > 0.0 && reflOnScreen(hitPos, uv))
    {
        L = sceneColor.SampleLevel(linearClamp, uv, 0).rgb; // already lit, hazed and pre-exposed
    }
    else
    {
        float3 hp = hitPos + h.N * 0.02;
        L = giShade(hp, p.R, h, sunVisibility(hp, h.N));
        L = applyAerialPerspective(L, p.R, t) * preExposure();
    }
    return float4(min(L, MAX_HDR), t);
}
