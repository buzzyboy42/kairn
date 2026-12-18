#pragma once
// Local poses and clip sampling, shared by the animation runtime (animation.cpp) and animation graphs (graph.cpp).
#include "assets/model.h"
#include "core/math.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace kairn::anim {

struct Pose {
    std::vector<float3> t, s;
    std::vector<quat> r;
    void rest(const SkinData& sk) {
        size_t n = sk.joints.size();
        t.resize(n), r.resize(n), s.resize(n);
        for (size_t j = 0; j < n; ++j) t[j] = sk.joints[j].t, r[j] = sk.joints[j].r, s[j] = sk.joints[j].s;
    }
};

inline float dotq(quat a, quat b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }

// Normalized lerp along the shorter arc (close enough to slerp between nearby keys and for blending).
inline quat nlerp(quat a, quat b, float f) {
    if (dotq(a, b) < 0) b = {-b.x, -b.y, -b.z, -b.w};
    return normalize(quat{a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f, a.z + (b.z - a.z) * f, a.w + (b.w - a.w) * f});
}

inline float3 lerp3(float3 a, float3 b, float f) { return a + (b - a) * f; }

// Writes the clip's channels at `time` into the pose (joints without channels keep their values).
inline void sampleClip(const AnimClip& clip, float time, Pose& p) {
    for (const AnimChannel& c : clip.channels) {
        if (c.joint >= p.t.size()) continue;
        size_t n = c.times.size();
        size_t k = std::upper_bound(c.times.begin(), c.times.end(), time) - c.times.begin();
        float4 v;
        if (k == 0) v = c.values[0];
        else if (k >= n) v = c.values[n - 1];
        else if (c.step) v = c.values[k - 1];
        else {
            float t0 = c.times[k - 1], t1 = c.times[k];
            float f = t1 > t0 ? (time - t0) / (t1 - t0) : 0.f;
            const float4 &a = c.values[k - 1], &b = c.values[k];
            if (c.path == AnimChannel::Rotation) {
                quat q = nlerp({a.x, a.y, a.z, a.w}, {b.x, b.y, b.z, b.w}, f);
                v = {q.x, q.y, q.z, q.w};
            } else v = {a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f, a.z + (b.z - a.z) * f, 0};
        }
        if (c.path == AnimChannel::Translation) p.t[c.joint] = {v.x, v.y, v.z};
        else if (c.path == AnimChannel::Rotation) p.r[c.joint] = normalize(quat{v.x, v.y, v.z, v.w});
        else p.s[c.joint] = {v.x, v.y, v.z};
    }
}

// a = a * (1 - f) + b * f
inline void blendInto(Pose& a, const Pose& b, float f) {
    if (f <= 0) return;
    for (size_t j = 0; j < a.t.size(); ++j) {
        a.t[j] = lerp3(a.t[j], b.t[j], f);
        a.s[j] = lerp3(a.s[j], b.s[j], f);
        a.r[j] = nlerp(a.r[j], b.r[j], f);
    }
}

// A clip's pose at `time` (rest pose for joints it doesn't animate).
inline void clipPose(const SkinData& sk, int clip, float time, Pose& p) {
    p.rest(sk);
    if (clip >= 0) sampleClip(sk.clips[clip], time, p);
}

inline float wrapTime(float t, float duration, bool loop) {
    if (duration <= 0) return 0;
    if (loop) {
        t = std::fmod(t, duration);
        return t < 0 ? t + duration : t;
    }
    return std::clamp(t, 0.f, duration);
}

} // namespace kairn::anim
