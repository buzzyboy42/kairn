#pragma once
// Kairn math. Conventions (match glTF):
//   right-handed, +Y up, cameras look down -Z, matrices column-major (m[col][row]), column vectors (M * v).
//   Euler angles are degrees: pitch about X, yaw about Y, roll about Z, applied roll → pitch → yaw.
//   Projection: reverse-Z with an infinite far plane; depth 1 at the near plane, 0 at infinity.
#include <algorithm>
#include <cmath>

namespace kairn {

constexpr float kPi = 3.14159265358979f;
constexpr float kDegToRad = kPi / 180.f;
constexpr float kRadToDeg = 180.f / kPi;

struct float2 {
    float x = 0, y = 0;
    float2 operator+(float2 b) const { return {x + b.x, y + b.y}; }
    float2 operator-(float2 b) const { return {x - b.x, y - b.y}; }
    float2 operator*(float s) const { return {x * s, y * s}; }
    bool operator==(const float2&) const = default;
};
inline float length(float2 a) { return std::sqrt(a.x * a.x + a.y * a.y); }

struct float3 {
    float x = 0, y = 0, z = 0;
    float3 operator+(float3 b) const { return {x + b.x, y + b.y, z + b.z}; }
    float3 operator-(float3 b) const { return {x - b.x, y - b.y, z - b.z}; }
    float3 operator*(float s) const { return {x * s, y * s, z * s}; }
    float3 operator*(float3 b) const { return {x * b.x, y * b.y, z * b.z}; }
    float3 operator-() const { return {-x, -y, -z}; }
    float3& operator+=(float3 b) { x += b.x; y += b.y; z += b.z; return *this; }
    bool operator==(const float3&) const = default;
};
inline float dot(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float3 cross(float3 a, float3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float length(float3 a) { return std::sqrt(dot(a, a)); }
inline float3 normalize(float3 a) { float l = length(a); return l > 1e-20f ? a * (1.f / l) : float3{0, 0, 0}; }
inline float3 min(float3 a, float3 b) { return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }
inline float3 max(float3 a, float3 b) { return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }

struct float4 {
    float x = 0, y = 0, z = 0, w = 0;
    float3 xyz() const { return {x, y, z}; }
};

struct quat {
    float x = 0, y = 0, z = 0, w = 1;
    quat operator*(quat b) const {
        return {w * b.x + x * b.w + y * b.z - z * b.y, w * b.y - x * b.z + y * b.w + z * b.x,
                w * b.z + x * b.y - y * b.x + z * b.w, w * b.w - x * b.x - y * b.y - z * b.z};
    }
    float3 rotate(float3 v) const {
        float3 u{x, y, z};
        float3 t = cross(u, v) * 2.f;
        return v + t * w + cross(u, t);
    }
    bool operator==(const quat&) const = default;
};
inline quat normalize(quat q) {
    float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return l > 0 ? quat{q.x / l, q.y / l, q.z / l, q.w / l} : quat{};
}
inline quat axisAngle(float3 axis, float radians) {
    float s = std::sin(radians * 0.5f);
    axis = normalize(axis);
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(radians * 0.5f)};
}
// Degrees {pitch, yaw, roll} → quaternion (yaw * pitch * roll).
inline quat quatFromEuler(float3 deg) {
    return axisAngle({0, 1, 0}, deg.y * kDegToRad) * axisAngle({1, 0, 0}, deg.x * kDegToRad) *
           axisAngle({0, 0, 1}, deg.z * kDegToRad);
}
// Inverse of quatFromEuler. Returns degrees {pitch, yaw, roll}.
inline float3 eulerFromQuat(quat q) {
    // Rotation matrix elements for the Y-X-Z (yaw, pitch, roll) order.
    float m12 = 2 * (q.y * q.z - q.w * q.x);  // row 1, col 2
    float pitch = std::asin(std::clamp(-m12, -1.f, 1.f));
    float m02 = 2 * (q.x * q.z + q.w * q.y), m22 = 1 - 2 * (q.x * q.x + q.y * q.y);
    float m10 = 2 * (q.x * q.y + q.w * q.z), m11 = 1 - 2 * (q.x * q.x + q.z * q.z);
    float yaw, roll;
    if (std::abs(m12) < 0.9999f) {
        yaw = std::atan2(m02, m22);
        roll = std::atan2(m10, m11);
    } else { // gimbal lock: fold roll into yaw
        float m00 = 1 - 2 * (q.y * q.y + q.z * q.z), m20 = 2 * (q.x * q.z - q.w * q.y);
        yaw = std::atan2(-m20, m00);
        roll = 0;
    }
    return {pitch * kRadToDeg, yaw * kRadToDeg, roll * kRadToDeg};
}

struct float4x4 {
    float m[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}; // m[col][row]

    float4x4 operator*(const float4x4& b) const {
        float4x4 r;
        for (int c = 0; c < 4; ++c)
            for (int rr = 0; rr < 4; ++rr)
                r.m[c][rr] = m[0][rr] * b.m[c][0] + m[1][rr] * b.m[c][1] + m[2][rr] * b.m[c][2] + m[3][rr] * b.m[c][3];
        return r;
    }
    float4 operator*(float4 v) const {
        return {m[0][0] * v.x + m[1][0] * v.y + m[2][0] * v.z + m[3][0] * v.w,
                m[0][1] * v.x + m[1][1] * v.y + m[2][1] * v.z + m[3][1] * v.w,
                m[0][2] * v.x + m[1][2] * v.y + m[2][2] * v.z + m[3][2] * v.w,
                m[0][3] * v.x + m[1][3] * v.y + m[2][3] * v.z + m[3][3] * v.w};
    }
    float3 transformPoint(float3 p) const { return (*this * float4{p.x, p.y, p.z, 1}).xyz(); }
    float3 transformDir(float3 d) const { return (*this * float4{d.x, d.y, d.z, 0}).xyz(); }
    float3 translation() const { return {m[3][0], m[3][1], m[3][2]}; }
    // Largest axis scale (for bounding spheres).
    float maxScale() const {
        auto len = [&](int c) { return std::sqrt(m[c][0] * m[c][0] + m[c][1] * m[c][1] + m[c][2] * m[c][2]); };
        return std::max(len(0), std::max(len(1), len(2)));
    }
};

inline float4x4 trs(float3 t, quat r, float3 s) {
    float4x4 o;
    float xx = r.x * r.x, yy = r.y * r.y, zz = r.z * r.z;
    float xy = r.x * r.y, xz = r.x * r.z, yz = r.y * r.z, wx = r.w * r.x, wy = r.w * r.y, wz = r.w * r.z;
    o.m[0][0] = (1 - 2 * (yy + zz)) * s.x; o.m[0][1] = 2 * (xy + wz) * s.x;       o.m[0][2] = 2 * (xz - wy) * s.x;
    o.m[1][0] = 2 * (xy - wz) * s.y;       o.m[1][1] = (1 - 2 * (xx + zz)) * s.y; o.m[1][2] = 2 * (yz + wx) * s.y;
    o.m[2][0] = 2 * (xz + wy) * s.z;       o.m[2][1] = 2 * (yz - wx) * s.z;       o.m[2][2] = (1 - 2 * (xx + yy)) * s.z;
    o.m[3][0] = t.x; o.m[3][1] = t.y; o.m[3][2] = t.z;
    return o;
}

// General inverse (cofactor expansion).
inline float4x4 inverse(const float4x4& a) {
    const float* s = &a.m[0][0];
    float inv[16];
    inv[0] = s[5]*s[10]*s[15] - s[5]*s[11]*s[14] - s[9]*s[6]*s[15] + s[9]*s[7]*s[14] + s[13]*s[6]*s[11] - s[13]*s[7]*s[10];
    inv[4] = -s[4]*s[10]*s[15] + s[4]*s[11]*s[14] + s[8]*s[6]*s[15] - s[8]*s[7]*s[14] - s[12]*s[6]*s[11] + s[12]*s[7]*s[10];
    inv[8] = s[4]*s[9]*s[15] - s[4]*s[11]*s[13] - s[8]*s[5]*s[15] + s[8]*s[7]*s[13] + s[12]*s[5]*s[11] - s[12]*s[7]*s[9];
    inv[12] = -s[4]*s[9]*s[14] + s[4]*s[10]*s[13] + s[8]*s[5]*s[14] - s[8]*s[6]*s[13] - s[12]*s[5]*s[10] + s[12]*s[6]*s[9];
    inv[1] = -s[1]*s[10]*s[15] + s[1]*s[11]*s[14] + s[9]*s[2]*s[15] - s[9]*s[3]*s[14] - s[13]*s[2]*s[11] + s[13]*s[3]*s[10];
    inv[5] = s[0]*s[10]*s[15] - s[0]*s[11]*s[14] - s[8]*s[2]*s[15] + s[8]*s[3]*s[14] + s[12]*s[2]*s[11] - s[12]*s[3]*s[10];
    inv[9] = -s[0]*s[9]*s[15] + s[0]*s[11]*s[13] + s[8]*s[1]*s[15] - s[8]*s[3]*s[13] - s[12]*s[1]*s[11] + s[12]*s[3]*s[9];
    inv[13] = s[0]*s[9]*s[14] - s[0]*s[10]*s[13] - s[8]*s[1]*s[14] + s[8]*s[2]*s[13] + s[12]*s[1]*s[10] - s[12]*s[2]*s[9];
    inv[2] = s[1]*s[6]*s[15] - s[1]*s[7]*s[14] - s[5]*s[2]*s[15] + s[5]*s[3]*s[14] + s[13]*s[2]*s[7] - s[13]*s[3]*s[6];
    inv[6] = -s[0]*s[6]*s[15] + s[0]*s[7]*s[14] + s[4]*s[2]*s[15] - s[4]*s[3]*s[14] - s[12]*s[2]*s[7] + s[12]*s[3]*s[6];
    inv[10] = s[0]*s[5]*s[15] - s[0]*s[7]*s[13] - s[4]*s[1]*s[15] + s[4]*s[3]*s[13] + s[12]*s[1]*s[7] - s[12]*s[3]*s[5];
    inv[14] = -s[0]*s[5]*s[14] + s[0]*s[6]*s[13] + s[4]*s[1]*s[14] - s[4]*s[2]*s[13] - s[12]*s[1]*s[6] + s[12]*s[2]*s[5];
    inv[3] = -s[1]*s[6]*s[11] + s[1]*s[7]*s[10] + s[5]*s[2]*s[11] - s[5]*s[3]*s[10] - s[9]*s[2]*s[7] + s[9]*s[3]*s[6];
    inv[7] = s[0]*s[6]*s[11] - s[0]*s[7]*s[10] - s[4]*s[2]*s[11] + s[4]*s[3]*s[10] + s[8]*s[2]*s[7] - s[8]*s[3]*s[6];
    inv[11] = -s[0]*s[5]*s[11] + s[0]*s[7]*s[9] + s[4]*s[1]*s[11] - s[4]*s[3]*s[9] - s[8]*s[1]*s[7] + s[8]*s[3]*s[5];
    inv[15] = s[0]*s[5]*s[10] - s[0]*s[6]*s[9] - s[4]*s[1]*s[10] + s[4]*s[2]*s[9] + s[8]*s[1]*s[6] - s[8]*s[2]*s[5];
    float det = s[0] * inv[0] + s[1] * inv[4] + s[2] * inv[8] + s[3] * inv[12];
    float4x4 r;
    float* d = &r.m[0][0];
    float id = std::abs(det) > 1e-30f ? 1.f / det : 0.f;
    for (int i = 0; i < 16; ++i) d[i] = inv[i] * id;
    return r;
}

// Matrix parts: translation, a column (basis vector), rotation (scale, mirroring and shear removed).
inline float3 matPos(const float4x4& m) { return {m.m[3][0], m.m[3][1], m.m[3][2]}; }
inline float3 matCol(const float4x4& m, int c) { return {m.m[c][0], m.m[c][1], m.m[c][2]}; }
inline quat conj(quat q) { return {-q.x, -q.y, -q.z, q.w}; }

inline quat quatFromBasis(float3 x, float3 y, float3 z) { // columns of a rotation matrix
    float tr = x.x + y.y + z.z;
    quat q;
    if (tr > 0) {
        float s = 0.5f / std::sqrt(tr + 1);
        q = {(y.z - z.y) * s, (z.x - x.z) * s, (x.y - y.x) * s, 0.25f / s};
    } else if (x.x > y.y && x.x > z.z) {
        float s = 2 * std::sqrt(std::max(1e-12f, 1 + x.x - y.y - z.z));
        q = {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    } else if (y.y > z.z) {
        float s = 2 * std::sqrt(std::max(1e-12f, 1 + y.y - x.x - z.z));
        q = {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    } else {
        float s = 2 * std::sqrt(std::max(1e-12f, 1 + z.z - x.x - y.y));
        q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
    }
    return normalize(q);
}

// Rotation of a matrix with scale (and any mirroring or shear) taken out.
inline quat matRot(const float4x4& m) {
    float3 x = normalize(matCol(m, 0));
    float3 y = matCol(m, 1);
    y = normalize(y - x * dot(x, y));
    return quatFromBasis(x, y, cross(x, y));
}

inline float4x4 transpose(const float4x4& a) {
    float4x4 r;
    for (int c = 0; c < 4; ++c)
        for (int rr = 0; rr < 4; ++rr) r.m[c][rr] = a.m[rr][c];
    return r;
}

// Reverse-Z, infinite far plane, right-handed, NDC depth in [0,1].
inline float4x4 perspectiveReverseZ(float fovYRadians, float aspect, float zNear) {
    float f = 1.f / std::tan(fovYRadians * 0.5f);
    float4x4 p;
    p.m[0][0] = f / aspect;
    p.m[1][1] = f;
    p.m[2][2] = 0;
    p.m[2][3] = -1;   // w = -z_view
    p.m[3][2] = zNear; // z = near
    p.m[3][3] = 0;
    return p;
}

} // namespace kairn
