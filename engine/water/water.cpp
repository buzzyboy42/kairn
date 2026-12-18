// Water bodies and their waves (docs/water.md).
//
// Each simulated body has three cascades of kN x kN FFT waves. A cascade covers its own band of wavenumbers, so the
// bands add up to one spectrum without double counting: the longest tile holds the swell, the shortest the ripples.
// Per frame, for every cascade, four complex spectra are evolved and inverse transformed; each packs two real
// fields (a real field's spectrum is Hermitian, so IFFT(A + iB) = a + ib): height and dx, dz and dh/dx, dh/dz and
// d(dx)/dx, d(dz)/dz and d(dx)/dz. Choppy waves move points sideways by `choppy` x (dx, dz); where that folds the
// surface over (jacobian < ~0.3) the shader paints whitecaps.
#include "water/water.h"

#include "core/jobs.h"
#include "world/world.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <memory>
#include <random>
#include <unordered_map>

namespace kairn::water {
namespace {
using cf = std::complex<float>;
constexpr float kG = 9.81f;
constexpr float kPi = 3.14159265f;
constexpr float kOceanHalf = 1.0e6f;
constexpr float kSimRange = 1500.f; // m from the focus to a body's edge: simulated (else drawn and sampled flat)

uint16_t toHalf(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = (int32_t)((x >> 23) & 0xff) - 127 + 15;
    uint32_t mant = x & 0x7fffffu;
    if (exp <= 0) return (uint16_t)sign; // tiny: zero
    if (exp >= 31) return (uint16_t)(sign | 0x7bffu); // huge: max finite
    return (uint16_t)(sign | (((uint32_t)exp << 10) + ((mant + 0x1000u) >> 13))); // rounding may carry into exp
}

// In-place inverse FFT of kN points (e^{+i}), no normalization.
struct Fft {
    int rev[kN];
    cf tw[kN / 2];
    Fft() {
        int bits = 0;
        while ((1 << bits) < kN) ++bits;
        for (int i = 0; i < kN; ++i) {
            int r = 0;
            for (int b = 0; b < bits; ++b) r |= ((i >> b) & 1) << (bits - 1 - b);
            rev[i] = r;
        }
        for (int i = 0; i < kN / 2; ++i) tw[i] = std::polar(1.f, 2.f * kPi * i / kN);
    }
    void operator()(cf* a) const {
        for (int i = 0; i < kN; ++i)
            if (i < rev[i]) std::swap(a[i], a[rev[i]]);
        for (int len = 2; len <= kN; len <<= 1) {
            int step = kN / len;
            for (int i = 0; i < kN; i += len)
                for (int j = 0; j < len / 2; ++j) {
                    cf u = a[i + j], v = a[i + j + len / 2] * tw[j * step];
                    a[i + j] = u + v;
                    a[i + j + len / 2] = u - v;
                }
        }
    }
};
const Fft& fft() {
    static Fft f;
    return f;
}

struct Cascade {
    float length = 1;
    std::vector<cf> h0, h0mc;          // h0(k), conj(h0(-k))
    std::vector<float> omega, kx, kz, kinv;
    std::vector<cf> f[4];              // this frame's spectra, transformed in place
    std::vector<float4> disp;          // (dx, h, dz, jacobian) for CPU sampling
    std::vector<float2> slope;         // (dh/dx, dh/dz) of the displaced surface
};

struct Sim {
    Water params;
    uint32_t revision = 0;
    Cascade c[kCascades];
    std::vector<uint16_t> gpu;
    uint32_t serial = 0;
    float amplitude = 0;
    bool calm = false;

    void init(const Water& w, float2 size, uint32_t seed);
    void step(double time);
    float sampleHeight(float x, float z, float level) const;
    float3 sampleNormal(float x, float z) const;
};

// JONSWAP spectral density S(omega) for wind speed U (m/s) over a fetch F (m).
float jonswap(float omega, float U, float F) {
    float wp = 22.f * std::pow(kG * kG / (U * F), 1.f / 3.f);
    float alpha = 0.076f * std::pow(U * U / (F * kG), 0.22f);
    float sigma = omega <= wp ? 0.07f : 0.09f;
    float r = std::exp(-(omega - wp) * (omega - wp) / (2.f * sigma * sigma * wp * wp));
    return alpha * kG * kG / std::pow(omega, 5.f) * std::exp(-1.25f * std::pow(wp / omega, 4.f)) * std::pow(3.3f, r);
}

void Sim::init(const Water& w, float2 size, uint32_t seed) {
    params = w;
    calm = w.wind < 0.05f;
    float U = std::max(w.wind, 0.5f);
    float F = size.x > 0 ? std::clamp(std::max(size.x, size.y), 30.f, 200000.f) : 150000.f;
    // Peak wavelength sets the tile sizes: the longest tile holds a dozen peak waves.
    float wp = 22.f * std::pow(kG * kG / (U * F), 1.f / 3.f);
    float lambdaP = 2.f * kPi * kG / (wp * wp);
    float L0 = std::clamp(lambdaP * 12.f, 40.f, 500.f);
    float lengths[kCascades] = {L0, L0 / 6.7f, L0 / 6.7f / 6.7f};
    // Band edges: each cascade keeps wavenumbers below half its Nyquist; the next one starts there.
    float edges[kCascades + 1];
    edges[0] = 0;
    for (int i = 0; i < kCascades; ++i) edges[i + 1] = kPi * kN / lengths[i] * (i == kCascades - 1 ? 0.9f : 0.5f);
    // Directional spreading cos^2s(d/2), normalized numerically.
    constexpr float s = 6.f;
    float norm = 0;
    for (int i = 0; i < 256; ++i) norm += std::pow(std::cos((-kPi + 2 * kPi * (i + 0.5f) / 256) * 0.5f), 2 * s);
    norm *= 2 * kPi / 256;
    float dirRad = w.direction * kPi / 180.f;
    float windAngle = std::atan2(-std::cos(dirRad), std::sin(dirRad)); // direction 0 = -z, 90 = +x
    std::mt19937 rng(seed);
    std::normal_distribution<float> gauss(0.f, 1.f);
    for (int ci = 0; ci < kCascades; ++ci) {
        Cascade& c = this->c[ci];
        c.length = lengths[ci];
        size_t n = (size_t)kN * kN;
        c.h0.assign(n, {});
        c.h0mc.assign(n, {});
        c.omega.assign(n, 0);
        c.kx.assign(n, 0);
        c.kz.assign(n, 0);
        c.kinv.assign(n, 0);
        for (auto& f : c.f) f.assign(n, {});
        c.disp.assign(n, {});
        c.slope.assign(n, {});
        float dk = 2.f * kPi / c.length;
        std::vector<cf> h0(n);
        for (int j = 0; j < kN; ++j)
            for (int i = 0; i < kN; ++i) {
                int m = i < kN / 2 ? i : i - kN, l = j < kN / 2 ? j : j - kN; // FFT order
                float kx = m * dk, kz = l * dk, k = std::sqrt(kx * kx + kz * kz);
                size_t idx = (size_t)j * kN + i;
                c.kx[idx] = kx;
                c.kz[idx] = kz;
                c.kinv[idx] = k > 0 ? 1.f / k : 0.f;
                c.omega[idx] = std::sqrt(kG * k);
                cf g{gauss(rng), gauss(rng)};
                if (calm || k < edges[ci] || k >= edges[ci + 1] || k == 0) continue;
                float omega = c.omega[idx];
                float dOmegaDk = kG / (2.f * omega);
                float d = std::atan2(kz, kx) - windAngle;
                d = std::remainder(d, 2.f * kPi);
                float spread = std::pow(std::cos(d * 0.5f), 2 * s) / norm;
                float S = jonswap(omega, U, F) * spread * dOmegaDk / k; // per unit area of k-space
                h0[idx] = g * std::sqrt(S * dk * dk * 0.5f);
            }
        for (int j = 0; j < kN; ++j)
            for (int i = 0; i < kN; ++i) {
                size_t idx = (size_t)j * kN + i, neg = (size_t)((kN - j) % kN) * kN + (kN - i) % kN;
                c.h0[idx] = h0[idx];
                c.h0mc[idx] = std::conj(h0[neg]);
            }
    }
    gpu.assign((size_t)kN * kN * 2 * kCascades * 4, 0);
    ++serial;
}

void Sim::step(double time) {
    if (calm) return;
    const Fft& F = fft();
    float lambda = params.choppy;
    float t = (float)std::fmod(time, 10000.0);
    // Rows: evolve the spectra and transform each row.
    jobs::parallelFor(
        (size_t)kCascades * kN,
        [&](size_t item) {
            Cascade& c = this->c[item / kN];
            size_t j = item % kN;
            for (size_t i = 0; i < (size_t)kN; ++i) {
                size_t idx = j * kN + i;
                float wt = c.omega[idx] * t;
                cf e{std::cos(wt), std::sin(wt)};
                cf h = c.h0[idx] * e + c.h0mc[idx] * std::conj(e);
                float kx = c.kx[idx], kz = c.kz[idx], ki = c.kinv[idx];
                const cf I{0, 1};
                cf dx = -I * (kx * ki) * h, dz = -I * (kz * ki) * h;
                cf dhdx = I * kx * h, dhdz = I * kz * h;
                cf dxdx = (kx * kx * ki) * h, dzdz = (kz * kz * ki) * h, dxdz = (kx * kz * ki) * h;
                c.f[0][idx] = h + I * dx;
                c.f[1][idx] = dz + I * dhdx;
                c.f[2][idx] = dhdz + I * dxdx;
                c.f[3][idx] = dzdz + I * dxdz;
            }
            for (auto& f : c.f) F(&f[j * kN]);
        },
        8);
    // Columns: transform, then unpack the fields and write the texels.
    std::vector<float> amp(kCascades * kN, 0.f);
    jobs::parallelFor(
        (size_t)kCascades * kN,
        [&](size_t item) {
            int ci = (int)(item / kN);
            Cascade& c = this->c[ci];
            size_t i = item % kN;
            cf col[4][kN];
            for (int k = 0; k < 4; ++k) {
                for (int j = 0; j < kN; ++j) col[k][j] = c.f[k][(size_t)j * kN + i];
                F(col[k]);
            }
            float top = 0;
            for (int j = 0; j < kN; ++j) {
                size_t idx = (size_t)j * kN + i;
                float h = col[0][j].real(), dx = col[0][j].imag();
                float dz = col[1][j].real(), dhdx = col[1][j].imag();
                float dhdz = col[2][j].real(), dxdx = col[2][j].imag();
                float dzdz = col[3][j].real(), dxdz = col[3][j].imag();
                float jx = 1 + lambda * dxdx, jz = 1 + lambda * dzdz, jxz = lambda * dxdz;
                float jac = jx * jz - jxz * jxz;
                float sx = dhdx / std::max(jx, 0.2f), sz = dhdz / std::max(jz, 0.2f);
                c.disp[idx] = {lambda * dx, h, lambda * dz, jac};
                c.slope[idx] = {sx, sz};
                top = std::max(top, h);
                uint16_t* d = &gpu[(((size_t)(2 * ci) * kN + j) * kN + i) * 4];
                d[0] = toHalf(lambda * dx), d[1] = toHalf(h), d[2] = toHalf(lambda * dz), d[3] = toHalf(jac);
                uint16_t* sl = &gpu[(((size_t)(2 * ci + 1) * kN + j) * kN + i) * 4];
                sl[0] = toHalf(sx), sl[1] = toHalf(sz), sl[2] = 0, sl[3] = 0;
            }
            amp[item] = top;
        },
        8);
    // Crest height bound (cascades add up; their tallest points rarely coincide, so this overestimates).
    amplitude = 0;
    for (int ci = 0; ci < kCascades; ++ci)
        amplitude += *std::max_element(amp.begin() + ci * kN, amp.begin() + (ci + 1) * kN);
    ++serial;
}

// Bilinear taps of a wrapping kN x kN grid covering `length` m.
struct Taps {
    size_t idx[4];
    float w[4];
};
Taps taps(float x, float z, float length) {
    float u = x / length * kN - 0.5f, v = z / length * kN - 0.5f;
    float fu = std::floor(u), fv = std::floor(v);
    float tu = u - fu, tv = v - fv;
    int i0 = ((int)fu % kN + kN) % kN, j0 = ((int)fv % kN + kN) % kN;
    int i1 = (i0 + 1) % kN, j1 = (j0 + 1) % kN;
    return {{(size_t)j0 * kN + i0, (size_t)j0 * kN + i1, (size_t)j1 * kN + i0, (size_t)j1 * kN + i1},
            {(1 - tu) * (1 - tv), tu * (1 - tv), (1 - tu) * tv, tu * tv}};
}
float4 sample(const std::vector<float4>& v, const Taps& t) {
    float4 r;
    for (int k = 0; k < 4; ++k) {
        const float4& a = v[t.idx[k]];
        r.x += a.x * t.w[k], r.y += a.y * t.w[k], r.z += a.z * t.w[k], r.w += a.w * t.w[k];
    }
    return r;
}
float2 sample(const std::vector<float2>& v, const Taps& t) {
    float2 r;
    for (int k = 0; k < 4; ++k) r = r + v[t.idx[k]] * t.w[k];
    return r;
}

float Sim::sampleHeight(float x, float z, float level) const {
    if (calm) return level;
    // The surface point above (x, z) started somewhere else and was moved sideways: undo that (two iterations).
    float px = x, pz = z;
    for (int it = 0; it < 2; ++it) {
        float ox = 0, oz = 0;
        for (const Cascade& cc : c) {
            float4 d = sample(cc.disp, taps(px, pz, cc.length));
            ox += d.x, oz += d.z;
        }
        px = x - ox, pz = z - oz;
    }
    float h = level;
    for (const Cascade& cc : c) h += sample(cc.disp, taps(px, pz, cc.length)).y;
    return h;
}

float3 Sim::sampleNormal(float x, float z) const {
    if (calm) return {0, 1, 0};
    float sx = 0, sz = 0;
    for (const Cascade& cc : c) {
        float2 s = sample(cc.slope, taps(x, z, cc.length));
        sx += s.x, sz += s.y;
    }
    return normalize(float3{-sx, 1, -sz});
}

struct Info { // every water body in the world (simulated or not)
    uint64_t entity;
    float level;
    float2 center, half;
    float clarity;
};

std::unordered_map<uint64_t, std::unique_ptr<Sim>> g_sims;
std::vector<Info> g_all;
uint64_t g_extentsHash = 0, g_extentsRevision = 0;
std::vector<Body> g_bodies;
Stats g_stats;

} // namespace

void update(World& world, float3 focus, double time) {
    auto t0 = std::chrono::steady_clock::now();
    g_all.clear();
    struct Cand {
        flecs::entity e;
        Water w;
        float3 pos;
        float dist;
    };
    std::vector<Cand> cands;
    world.ecs().each([&](flecs::entity e, const Water& w, const Transform& t) {
        bool ocean = w.size.x <= 0;
        float2 half = ocean ? float2{kOceanHalf, kOceanHalf} : w.size * 0.5f;
        g_all.push_back({e.id(), t.pos.y, {t.pos.x, t.pos.z}, half, w.clarity});
        float dx = std::max(0.f, std::abs(focus.x - t.pos.x) - half.x);
        float dz = std::max(0.f, std::abs(focus.z - t.pos.z) - half.y);
        cands.push_back({e, w, t.pos, std::sqrt(dx * dx + dz * dz)});
    });
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.dist < b.dist; });
    if (cands.size() > (size_t)kMaxBodies) cands.resize(kMaxBodies);

    g_bodies.clear();
    std::unordered_map<uint64_t, bool> keep;
    for (const Cand& c : cands) {
        auto& sim = g_sims[c.e.id()];
        if (!sim || sim->revision != c.w.revision) {
            if (!sim) sim = std::make_unique<Sim>();
            sim->init(c.w, c.w.size, (uint32_t)(c.e.id() * 2654435761u));
            sim->revision = c.w.revision;
        }
        keep[c.e.id()] = true;
        if (c.dist < kSimRange) sim->step(time);
        Body b;
        b.entity = c.e.id();
        b.level = c.pos.y;
        b.ocean = c.w.size.x <= 0;
        b.center = {c.pos.x, c.pos.z};
        b.half = b.ocean ? float2{kOceanHalf, kOceanHalf} : c.w.size * 0.5f;
        b.wind = c.w.wind;
        b.choppy = c.w.choppy;
        b.clarity = c.w.clarity;
        b.color = c.w.color;
        for (int i = 0; i < kCascades; ++i) b.lengths[i] = sim->c[i].length;
        b.amplitude = sim->amplitude;
        b.gpu = &sim->gpu;
        b.serial = sim->serial;
        b.revision = c.w.revision;
        g_bodies.push_back(b);
    }
    for (auto it = g_sims.begin(); it != g_sims.end();) it = keep.count(it->first) ? std::next(it) : g_sims.erase(it);

    uint64_t h = 1469598103934665603ull;
    auto mix = [&](float f) {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        h = (h ^ u) * 1099511628211ull;
    };
    for (const Info& b : g_all) mix(b.level), mix(b.center.x), mix(b.center.y), mix(b.half.x), mix(b.half.y);
    if (h != g_extentsHash) g_extentsHash = h, ++g_extentsRevision;
    g_stats.bodies = (uint32_t)g_all.size();
    g_stats.simulated = 0;
    for (const Cand& c : cands) g_stats.simulated += c.dist < kSimRange && c.w.wind >= 0.05f;
    g_stats.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

std::optional<Sample> surface(float x, float z) {
    for (const Info& b : g_all) {
        if (std::abs(x - b.center.x) > b.half.x || std::abs(z - b.center.y) > b.half.y) continue;
        Sample s;
        s.body = b.entity;
        s.clarity = b.clarity;
        s.height = b.level;
        if (auto it = g_sims.find(b.entity); it != g_sims.end()) {
            s.height = it->second->sampleHeight(x, z, b.level);
            s.normal = it->second->sampleNormal(x, z);
        }
        return s;
    }
    return std::nullopt;
}

const std::vector<Body>& bodies() { return g_bodies; }
std::vector<Extent> extents() {
    std::vector<Extent> out;
    for (const Info& b : g_all) out.push_back({b.center, b.half, b.level});
    return out;
}
uint64_t extentsRevision() { return g_extentsRevision; }
const Stats& stats() { return g_stats; }
void shutdown() {
    g_sims.clear();
    g_all.clear();
    g_bodies.clear();
    g_extentsHash = 0;
    ++g_extentsRevision;
}

} // namespace kairn::water
