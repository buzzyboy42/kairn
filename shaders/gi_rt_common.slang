// Hardware ray tracing helpers shared by the GI probe tracer (gi_rt.slang) and reflections (reflect_rt.slang).
// Include after gi_trace_common.slang: it declares the scene, in the next buffer slot.

RaytracingAccelerationStructure giScene;

float3x3 to3x3(float3x4 m)
{
    return float3x3(m[0].xyz, m[1].xyz, m[2].xyz);
}

// 1 if nothing blocks the main light from p (N: surface normal; 0 when facing away).
float sunVisibility(float3 p, float3 N)
{
    int li = int(frame.mainLight.x);
    float3 L = frame.lightDir[li].xyz;
    if (dot(N, L) <= 0.0)
        return 0.0;
    RayDesc r;
    r.Origin = p + N * 0.05;
    r.Direction = L;
    r.TMin = 0.0;
    r.TMax = 2000.0;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(giScene, RAY_FLAG_NONE, 0xff, r);
    q.Proceed();
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 0.0 : 1.0;
}
