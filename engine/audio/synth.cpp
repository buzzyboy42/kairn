#include "audio/synth.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <mutex>

namespace kairn::audio {
namespace {

constexpr float kPi = 3.14159265358979f;

struct Rng {
    uint32_t s;
    explicit Rng(uint32_t seed) : s(seed * 2654435761u + 0x6d2b79f5u) {}
    uint32_t next() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
    float uni() { return (next() >> 8) * (1.f / 16777216.f); } // 0-1
    float bi() { return uni() * 2.f - 1.f; }                     // -1..1
    float range(float a, float b) { return a + (b - a) * uni(); }
};

// One-pole low pass (cutoff in Hz).
struct OnePole {
    float a = 1, y = 0;
    explicit OnePole(float fc = 1000) { set(fc); }
    void set(float fc) { a = 1.f - std::exp(-2.f * kPi * std::max(fc, 1.f) / kRate); }
    float lp(float x) { return y += a * (x - y); }
    float hp(float x) { return x - lp(x); }
};

// RBJ biquad band pass (constant 0 dB peak).
struct BandPass {
    float b0, b2, a1, a2, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    BandPass(float fc, float q) {
        float w = 2.f * kPi * fc / kRate, al = std::sin(w) / (2.f * q), n = 1.f + al;
        b0 = al / n;
        b2 = -al / n;
        a1 = -2.f * std::cos(w) / n;
        a2 = (1.f - al) / n;
    }
    float run(float x) {
        float y = b0 * x + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return y;
    }
};

using Buf = std::vector<float>;
Buf make(float seconds) { return Buf((size_t)(seconds * kRate), 0.f); }

void normalize(Buf& b, float peak) {
    float m = 1e-9f;
    for (float v : b) m = std::max(m, std::abs(v));
    for (float& v : b) v *= peak / m;
}

// Fades the start and end (ms) so one-shots never click.
void edges(Buf& b, float inMs, float outMs) {
    size_t ni = std::min(b.size(), (size_t)(inMs * kRate / 1000)), no = std::min(b.size(), (size_t)(outMs * kRate / 1000));
    for (size_t i = 0; i < ni; ++i) b[i] *= (float)i / ni;
    for (size_t i = 0; i < no; ++i) b[b.size() - 1 - i] *= (float)i / no;
}

// Makes a loop seamless: the last `xf` seconds are blended into the start, then cut off.
void loopable(Buf& b, float xf) {
    size_t n = (size_t)(xf * kRate);
    if (b.size() <= 2 * n) return;
    size_t len = b.size() - n;
    for (size_t i = 0; i < n; ++i) {
        float t = (float)i / n; // equal power
        b[i] = b[i] * std::sin(t * kPi * 0.5f) + b[len + i] * std::cos(t * kPi * 0.5f);
    }
    b.resize(len);
}

// A decaying noise burst through a band pass, added at `at` seconds.
void burst(Buf& b, Rng& r, float at, float dur, float decay, float fc, float q, float gain) {
    BandPass bp(fc, q);
    size_t s = (size_t)(at * kRate), n = (size_t)(dur * kRate);
    for (size_t i = 0; i < n && s + i < b.size(); ++i) {
        float t = (float)i / kRate;
        b[s + i] += bp.run(r.bi()) * gain * std::exp(-t / decay) * std::min(1.f, t * 2000.f);
    }
}

// A decaying sine (a thump or a ring), optionally gliding in pitch.
void ring(Buf& b, float at, float dur, float f0, float f1, float decay, float gain) {
    size_t s = (size_t)(at * kRate), n = (size_t)(dur * kRate);
    float ph = 0;
    for (size_t i = 0; i < n && s + i < b.size(); ++i) {
        float t = (float)i / kRate, f = f0 + (f1 - f0) * std::min(1.f, t / dur);
        ph += 2.f * kPi * f / kRate;
        b[s + i] += std::sin(ph) * gain * std::exp(-t / decay) * std::min(1.f, t * 1500.f);
    }
}

// Sparse crackles (grit, grass stalks): short clicks through a band pass.
void crackle(Buf& b, Rng& r, float at, float dur, float rate, float fc, float gain) {
    BandPass bp(fc, 1.2f);
    size_t s = (size_t)(at * kRate), n = (size_t)(dur * kRate);
    float p = rate / kRate;
    for (size_t i = 0; i < n && s + i < b.size(); ++i) {
        float t = (float)i / n, x = r.uni() < p ? r.bi() * (1.f - t) : 0.f;
        b[s + i] += bp.run(x) * gain;
    }
}

// Rising bubble chirps.
void bubbles(Buf& b, Rng& r, float at, float span, int count, float gain) {
    for (int k = 0; k < count; ++k) {
        float f = r.range(500, 1400);
        ring(b, at + r.uni() * span, 0.05f, f, f * r.range(1.4f, 2.0f), 0.012f, gain * r.range(0.4f, 1.f));
    }
}

Buf stepGrass(Rng& r) {
    Buf b = make(0.22f);
    for (int part = 0; part < 2; ++part) { // heel, then toe
        float at = part * r.range(0.045f, 0.07f), g = part ? 0.7f : 1.f;
        burst(b, r, at, 0.14f, 0.03f, r.range(2200, 3400), 0.7f, 0.9f * g);
        crackle(b, r, at, 0.12f, 900, r.range(3000, 5000), 2.5f * g);
        ring(b, at, 0.05f, 95, 70, 0.012f, 0.25f * g);
    }
    edges(b, 0.5f, 20);
    normalize(b, 0.5f);
    return b;
}

Buf stepAsphalt(Rng& r) {
    Buf b = make(0.18f);
    for (int part = 0; part < 2; ++part) {
        float at = part * r.range(0.04f, 0.06f), g = part ? 0.6f : 1.f;
        burst(b, r, at, 0.06f, 0.008f, r.range(1500, 2300), 0.9f, 1.2f * g);
        crackle(b, r, at, 0.08f, 2500, r.range(4000, 6000), 2.f * g);
        ring(b, at, 0.04f, 120, 90, 0.008f, 0.35f * g);
    }
    edges(b, 0.3f, 15);
    normalize(b, 0.5f);
    return b;
}

Buf stepHard(Rng& r) { // wood, stone, concrete floors
    Buf b = make(0.2f);
    for (int part = 0; part < 2; ++part) {
        float at = part * r.range(0.035f, 0.05f), g = part ? 0.55f : 1.f;
        burst(b, r, at, 0.03f, 0.003f, 3500, 0.6f, 1.4f * g);
        float f = r.range(260, 420);
        ring(b, at, 0.12f, f, f * 0.97f, 0.03f, 0.45f * g);
        ring(b, at, 0.05f, 110, 80, 0.01f, 0.4f * g);
    }
    edges(b, 0.2f, 20);
    normalize(b, 0.5f);
    return b;
}

Buf stepWater(Rng& r) {
    Buf b = make(0.35f);
    burst(b, r, 0, 0.3f, 0.07f, r.range(900, 1500), 0.6f, 1.f);
    burst(b, r, 0.02f, 0.25f, 0.05f, 3500, 0.8f, 0.5f);
    bubbles(b, r, 0.03f, 0.2f, 5, 0.25f);
    edges(b, 1, 30);
    normalize(b, 0.5f);
    return b;
}

Buf swimStroke(Rng& r) {
    Buf b = make(0.7f);
    burst(b, r, 0, 0.6f, 0.15f, r.range(700, 1100), 0.5f, 0.8f);
    burst(b, r, 0.1f, 0.5f, 0.12f, 2500, 0.7f, 0.4f);
    bubbles(b, r, 0.05f, 0.45f, 8, 0.2f);
    edges(b, 20, 60);
    normalize(b, 0.45f);
    return b;
}

Buf land(Rng& r) {
    Buf b = make(0.3f);
    ring(b, 0, 0.25f, 75, 45, 0.06f, 1.f);
    burst(b, r, 0, 0.2f, 0.04f, 700, 0.5f, 0.8f);
    crackle(b, r, 0, 0.1f, 1500, 3500, 1.2f);
    edges(b, 0.5f, 30);
    normalize(b, 0.6f);
    return b;
}

Buf impact(Rng& r) { // a box or crate hitting something
    Buf b = make(0.45f);
    ring(b, 0, 0.3f, r.range(80, 110), 60, 0.07f, 1.f);
    float f = r.range(180, 300);
    ring(b, 0, 0.3f, f, f, 0.05f, 0.4f);
    ring(b, 0, 0.2f, f * 2.37f, f * 2.37f, 0.03f, 0.2f);
    burst(b, r, 0, 0.15f, 0.02f, 1600, 0.6f, 0.9f);
    edges(b, 0.3f, 40);
    normalize(b, 0.7f);
    return b;
}

Buf crash(Rng& r) { // metal: car bodywork
    Buf b = make(1.4f);
    const float partials[] = {410, 670, 1130, 1790, 2630, 3700, 5100};
    for (float p : partials) {
        float f = p * r.range(0.9f, 1.1f);
        ring(b, 0, 1.3f, f, f * 0.995f, r.range(0.08f, 0.35f), r.range(0.15f, 0.35f));
    }
    ring(b, 0, 0.3f, 70, 45, 0.08f, 1.2f);
    burst(b, r, 0, 0.4f, 0.06f, 2000, 0.4f, 1.5f);
    crackle(b, r, 0.02f, 0.6f, 120, 6500, 3.f); // bits and glass
    edges(b, 0.3f, 100);
    normalize(b, 0.8f);
    return b;
}

Buf gunshot(Rng& r) { // a handgun: a sharp crack, a short boom, and the tail ringing off the surroundings
    Buf b = make(0.9f);
    burst(b, r, 0, 0.012f, 0.004f, 3500, 0.3f, 3.f);              // the crack (muzzle blast)
    burst(b, r, 0, 0.18f, 0.035f, 900, 0.5f, 1.6f);               // the body of the blast
    ring(b, 0, 0.25f, 110, 55, 0.05f, 1.1f);                      // low boom
    burst(b, r, 0.02f, 0.85f, 0.22f, 1400, 0.35f, 0.25f);         // tail
    edges(b, 0.1f, 150);
    normalize(b, 0.95f);
    return b;
}

Buf rifleShot(Rng& r) { // a rifle: harder crack, more boom, longer tail
    Buf b = make(1.3f);
    burst(b, r, 0, 0.01f, 0.003f, 4500, 0.3f, 3.5f);
    burst(b, r, 0, 0.22f, 0.04f, 700, 0.5f, 1.8f);
    ring(b, 0, 0.35f, 90, 40, 0.07f, 1.4f);
    burst(b, r, 0.03f, 1.2f, 0.3f, 1100, 0.35f, 0.3f);
    edges(b, 0.1f, 200);
    normalize(b, 0.95f);
    return b;
}

Buf bulletHit(Rng& r) { // a bullet striking something hard
    Buf b = make(0.25f);
    burst(b, r, 0, 0.02f, 0.006f, 2500, 0.5f, 2.f);
    crackle(b, r, 0.005f, 0.12f, 300, 5000, 1.f);
    edges(b, 0.1f, 40);
    normalize(b, 0.7f);
    return b;
}

Buf splash(Rng& r) { // something big going into water
    Buf b = make(1.6f);
    burst(b, r, 0, 1.2f, 0.25f, 900, 0.4f, 1.f);
    burst(b, r, 0.01f, 0.8f, 0.15f, 3000, 0.6f, 0.6f);
    ring(b, 0, 0.3f, 90, 50, 0.1f, 0.5f);
    bubbles(b, r, 0.1f, 1.2f, 30, 0.25f);
    edges(b, 3, 200);
    normalize(b, 0.8f);
    return b;
}

Buf rain(Rng& r) {
    Buf b = make(6.25f);
    OnePole lo(5500), hi(350), lo2(900);
    for (float& v : b) {
        float n = r.bi();
        v = hi.hp(lo.lp(n)) * 0.6f + lo2.lp(r.bi()) * 0.35f; // hiss + a low patter bed
    }
    for (int k = 0; k < 2200; ++k) { // individual drops
        float f = r.range(1800, 6000);
        ring(b, r.uni() * 6.2f, 0.02f, f, f * 0.8f, 0.0025f, r.range(0.05f, 0.35f));
    }
    loopable(b, 0.25f);
    normalize(b, 0.5f);
    return b;
}

Buf wind(Rng& r) {
    Buf b = make(8.5f);
    OnePole lp(400), lp2(300);
    float len = 8.f, ph1 = r.uni(), ph2 = r.uni(), brown = 0;
    for (size_t i = 0; i < b.size(); ++i) {
        float t = (float)i / kRate;
        // gusts: whole cycles over the loop so it repeats seamlessly
        float g = 0.55f + 0.3f * std::sin(2 * kPi * (t / len * 2 + ph1)) + 0.15f * std::sin(2 * kPi * (t / len * 5 + ph2));
        lp.set(250 + 700 * g * g);
        brown = std::clamp(brown * 0.995f + r.bi() * 0.05f, -1.f, 1.f);
        b[i] = (lp.lp(r.bi()) * 1.4f + lp2.lp(brown) * 0.6f) * g;
    }
    loopable(b, 0.5f);
    normalize(b, 0.45f);
    return b;
}

Buf thunder(Rng& r) {
    Buf b = make(7.5f);
    burst(b, r, 0, 0.25f, 0.05f, 2500, 0.4f, 1.f); // the crack
    crackle(b, r, 0, 0.5f, 400, 1500, 2.f);
    OnePole lp(160), lp2(70);
    float brown = 0;
    for (size_t i = 0; i < b.size(); ++i) {
        float t = (float)i / kRate;
        float env = std::min(1.f, t / 0.25f) * std::exp(-t / 1.9f) * (0.75f + 0.25f * std::sin(t * 3.1f + 1.7f * std::sin(t * 1.3f)));
        brown = std::clamp(brown * 0.998f + r.bi() * 0.04f, -1.f, 1.f);
        b[i] += (lp.lp(r.bi()) * 3.f + lp2.lp(brown) * 2.f) * env;
    }
    edges(b, 2, 600);
    normalize(b, 0.9f);
    return b;
}

Buf lapping(Rng& r) { // small waves at a shore
    Buf b = make(10.5f);
    OnePole lo(500);
    for (float& v : b) v = lo.lp(r.bi()) * 0.25f;
    for (float t = 0.2f; t < 10.f; t += r.range(1.2f, 2.6f)) {
        BandPass bp(r.range(500, 900), 0.5f);
        float dur = r.range(0.8f, 1.4f), g = r.range(0.5f, 1.f);
        size_t s = (size_t)(t * kRate), n = (size_t)(dur * kRate);
        for (size_t i = 0; i < n && s + i < b.size(); ++i) {
            float u = (float)i / n, env = std::sin(kPi * std::pow(u, 0.6f)) * (1 - u);
            b[s + i] += bp.run(r.bi()) * env * g * 1.6f;
        }
        bubbles(b, r, t + 0.2f, 0.6f, 3, 0.06f);
    }
    loopable(b, 0.5f);
    normalize(b, 0.4f);
    return b;
}

Buf underwater(Rng& r) {
    Buf b = make(6.5f);
    OnePole lp(220), lp2(60);
    float brown = 0;
    for (float& v : b) {
        brown = std::clamp(brown * 0.997f + r.bi() * 0.03f, -1.f, 1.f);
        v = lp.lp(r.bi()) * 1.2f + lp2.lp(brown) * 1.5f;
    }
    bubbles(b, r, 0.3f, 5.5f, 14, 0.06f);
    loopable(b, 0.5f);
    normalize(b, 0.4f);
    return b;
}

Buf tone(Rng&) { // test signal: 1 kHz, 1 s
    Buf b = make(1.f);
    for (size_t i = 0; i < b.size(); ++i) b[i] = 0.06f * std::sin(2 * kPi * 1000.f * i / kRate); // quiet: test tones end up in ears
    edges(b, 5, 5);
    return b;
}

struct Recipe {
    Buf (*fn)(Rng&);
    int variants;
};
const std::map<std::string, Recipe>& recipes() {
    static const std::map<std::string, Recipe> m = {
        {"step_grass", {stepGrass, 5}}, {"step_asphalt", {stepAsphalt, 5}}, {"step_hard", {stepHard, 5}},
        {"step_water", {stepWater, 4}}, {"swim", {swimStroke, 3}},          {"land", {land, 2}},
        {"impact", {impact, 4}},         {"crash", {crash, 3}},              {"splash", {splash, 2}},
        {"rain", {rain, 1}},             {"wind", {wind, 1}},                {"thunder", {thunder, 3}},
        {"lapping", {lapping, 1}},       {"underwater", {underwater, 1}},    {"tone", {tone, 1}},
        {"gunshot", {gunshot, 4}},       {"rifle_shot", {rifleShot, 3}},     {"bullet_hit", {bulletHit, 4}},
    };
    return m;
}

} // namespace

std::vector<std::shared_ptr<const Clip>> generated(const std::string& name) {
    static std::mutex mu;
    static std::map<std::string, std::vector<std::shared_ptr<const Clip>>> cache;
    std::lock_guard lock(mu);
    if (auto it = cache.find(name); it != cache.end()) return it->second;
    auto r = recipes().find(name);
    if (r == recipes().end()) return {};
    std::vector<std::shared_ptr<const Clip>> out;
    uint32_t seed = (uint32_t)std::hash<std::string>{}(name);
    for (int v = 0; v < r->second.variants; ++v) {
        Rng rng(seed + (uint32_t)v * 7919u);
        auto c = std::make_shared<Clip>();
        c->pcm = r->second.fn(rng);
        // nothing below ~30 Hz: inaudible, but it eats headroom and pushes speaker cones around
        OnePole h1(30), h2(30);
        for (float& x : c->pcm) x = h2.hp(h1.hp(x));
        c->frames = c->pcm.size();
        out.push_back(c);
    }
    cache[name] = out;
    return out;
}

std::string generatedNames() {
    std::string s;
    for (auto& [k, _] : recipes()) s += (s.empty() ? "" : ", ") + k;
    return s + ", engine (vehicles)";
}

void EngineSynth::render(float* out, int frames, float rpm, float load) {
    static constexpr float kCyl[4] = {1.0f, 0.86f, 0.95f, 0.8f}; // uneven cylinders: the lope of a real engine
    float lpC = 0, lpC2 = 0;
    for (int i = 0; i < frames; ++i) {
        // smooth the targets (rpm follows within ~50 ms, load ~80 ms)
        rpmS += (rpm - rpmS) * 0.0005f;
        loadS += (load - loadS) * 0.0003f;
        if ((i & 63) == 0) { // filter coefficients every 64 samples
            float fc = 350.f + 2400.f * loadS + rpmS * 0.25f;
            lpC = 1.f - std::exp(-2.f * kPi * fc / kRate);
            lpC2 = 1.f - std::exp(-2.f * kPi * (fc * 1.8f) / kRate);
        }
        float fFire = std::max(rpmS, 300.f) / 60.f * 2.f; // firings per second
        phase += fFire / kRate;
        if (phase >= 1.0) {
            phase -= 1.0;
            ++firing;
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            float jitter = ((rng >> 8) * (1.f / 16777216.f)) * 0.2f - 0.1f;
            amp = (0.45f + 0.55f * loadS) * kCyl[firing & 3] * (1.f + jitter);
        }
        float t = (float)(phase / fFire); // seconds since this firing
        float fRes = 70.f + rpmS * 0.022f;  // exhaust resonance rises a little with rpm
        float pulse = std::sin(2.f * kPi * fRes * t) * std::exp(-t * (55.f + rpmS * 0.012f));
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        float noise = ((rng >> 8) * (1.f / 16777216.f)) * 2.f - 1.f;
        float x = amp * (pulse + noise * std::exp(-t * 120.f) * (0.25f + 0.6f * loadS));
        x += 0.18f * std::sin(2.f * kPi * (float)phase); // body hum at the firing rate
        lp += lpC * (x - lp);
        lp2 += lpC2 * (lp - lp2);
        hp += 0.004f * (lp2 - hp); // remove DC
        float y = (lp2 - hp) * 1.6f;
        out[i] = std::tanh(y) * 0.55f;
    }
}

} // namespace kairn::audio
