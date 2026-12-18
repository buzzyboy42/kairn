// GI probe rays with hardware ray tracing (inline ray queries). One texel per ray: x = ray, y = probe entry.
// Bindings: common.slang, gi_common.slang, gi_trace_common.slang, then the scene (buffer 7, gi_rt_common.slang).
#include "common.slang"
#include "gi_common.slang"
#include "gi_trace_common.slang"
#include "gi_rt_common.slang"

[shader("fragment")]
float4 fsTrace(FullscreenOut i) : SV_Target
{
    uint2 px = uint2(i.pos.xy);
    uint4 e = giEntries[px.y];
    float3 origin = giProbePos(e);
    float3 dir = giRayDir(px.x);
    RayDesc r;
    r.Origin = origin;
    r.Direction = dir;
    r.TMin = 0.0;
    r.TMax = 4000.0;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(giScene, RAY_FLAG_NONE, 0xff, r);
    q.Proceed();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
        return giResult(giMiss(dir), 1e4);
    float t = q.CommittedRayT();
    float3 hitPos = origin + dir * t;
    GiHit h = giSurface(q.CommittedInstanceID(), q.CommittedPrimitiveIndex(), to3x3(q.CommittedObjectToWorld3x4()), hitPos, dir);
    if (h.backface)
        return giResult(float3(0.0), -t * 0.2);
    float3 p = hitPos + h.N * 0.02;
    return giResult(giShade(p, dir, h, sunVisibility(p, h.N)), t);
}
