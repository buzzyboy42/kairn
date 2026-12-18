#include "audio/audio.h"

#include "audio/synth.h"
#include "core/jobs.h"
#include "core/log.h"
#include "physics/physics.h"
#include "water/water.h"
#include "world/world.h"

#include "miniaudio.h"

#include <cstdint>
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpedantic"
#endif
#include <phonon.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace kairn::audio {
namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

constexpr int kBlock = 512;           // frames per mix block (10.7 ms); Steam Audio's frame size
constexpr int kMaxBuses = 32;
constexpr int kMaxReal = 40;          // 3D voices mixed at once; quieter ones go virtual (keep time, not mixed)
constexpr float kStreamAbove = 12.f;  // s: files longer than this stream from disk instead of decoding up front
constexpr size_t kRingFrames = kRate * 2;
constexpr float kSpeedOfSound = 343.f;
constexpr int kProbeDirs = 48;

float dbOf(float lin) { return lin > 1e-6f ? 20.f * std::log10(lin) : -120.f; }
float smoothstep(float a, float b, float x) {
    float t = std::clamp((x - a) / (b - a), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

// ---------------- clips and streams ----------------

// A file or generated sound, loaded on a job thread.
struct ClipEntry {
    std::string name;
    std::atomic<int> state{0}; // 0 loading, 1 ready, 2 error
    std::vector<std::shared_ptr<const Clip>> variants;
    bool stream = false;       // long file: each voice streams it
    fs::path path;
    std::string error;
};

// A file decoded a little ahead on the main thread into a ring the audio thread drains.
struct Stream {
    ma_decoder dec{};
    bool open = false, loop = false;
    std::atomic<bool> eof{false};
    std::vector<float> ring = std::vector<float>(kRingFrames * 2);
    std::atomic<uint64_t> wr{0}, rd{0};

    ~Stream() {
        if (open) ma_decoder_uninit(&dec);
    }
    bool openFile(const fs::path& p, std::string& err) {
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 2, kRate);
        if (ma_decoder_init_file(p.string().c_str(), &cfg, &dec) != MA_SUCCESS) {
            err = "cannot decode " + p.string();
            return false;
        }
        open = true;
        fill();
        return true;
    }
    void fill() { // main thread
        if (!open || eof) return;
        uint64_t space = kRingFrames - (wr - rd);
        float tmp[1024 * 2];
        int emptyReads = 0;
        while (space > 0) {
            ma_uint64 want = std::min<uint64_t>(space, 1024), got = 0;
            ma_decoder_read_pcm_frames(&dec, tmp, want, &got);
            for (ma_uint64 i = 0; i < got; ++i) {
                size_t at = (size_t)((wr + i) % kRingFrames) * 2;
                ring[at] = tmp[i * 2];
                ring[at + 1] = tmp[i * 2 + 1];
            }
            wr += got;
            space -= got;
            if (got < want) { // the end of the file
                if (!loop || ma_decoder_seek_to_pcm_frame(&dec, 0) != MA_SUCCESS || (got == 0 && ++emptyReads > 1)) {
                    eof = true;
                    break;
                }
                if (got > 0) emptyReads = 0;
            }
        }
    }
    // Audio thread: stereo frames; returns how many it had.
    int read(float* out, int frames) {
        uint64_t have = wr - rd;
        int n = (int)std::min<uint64_t>(have, (uint64_t)frames);
        for (int i = 0; i < n; ++i) {
            size_t at = (size_t)((rd + i) % kRingFrames) * 2;
            out[i * 2] = ring[at];
            out[i * 2 + 1] = ring[at + 1];
        }
        rd += n;
        return n;
    }
};

// ---------------- voices ----------------

// What the main thread tells the mixer about a voice, copied under the lock once a frame.
struct Params {
    float gain = 0;              // linear, everything but the bus
    float pitch = 1;
    bool audible = true;         // false: virtual
    IPLVector3 dir{0, 0, -1};    // listener space: +x right, +y up, -z ahead
    float occlusion = 1;         // 1 = clear line to the listener
    float air[3] = {1, 1, 1};    // air absorption per band (low, mid, high)
    float send = 0;              // reverb send
    float blend = 1;             // 0 = centred, 1 = fully placed (very close sources blend toward centre)
    float rpm = 800, load = 0;   // the engine synth
    float stopFade = -1;         // > 0: fade out over this many seconds, then end (0: at once)
    float fadeIn = 0;            // s to fade in from silence (music)
};

enum class Kind { Script, Prop, Zone, Engine, Step, Event, Weather, Music };

struct Voice {
    uint32_t id = 0;
    std::string name;
    Kind kind = Kind::Script;
    std::shared_ptr<ClipEntry> entry;       // until ready
    std::shared_ptr<const Clip> clip;
    std::unique_ptr<Stream> stream;
    std::unique_ptr<EngineSynth> synth;
    bool loop = false, spatial = false, live = false;
    int bus = 0;
    float delay = 0;

    Params cur;                // audio thread reads (under the lock)
    std::atomic<bool> done{false};

    // audio thread
    double pos = 0;
    float gainNow = 0, fade = 1, delayLeft = 0;
    IPLDirectEffect direct = nullptr;
    IPLBinauralEffect binaural = nullptr;
    IPLPanningEffect panning = nullptr;

    // main thread
    Params next;
    uint64_t entity = 0;       // follows this entity
    std::string follow;        // ... by name (scripts)
    float3 pos3, lastPos3, vel;
    bool posInit = false;
    float volume = 1, pitch = 1, range = 40;
    float occ = 1;             // smoothed occlusion
    float occAge = 1e9f;       // s since the last occlusion rays
    float pitchS = 1;          // smoothed doppler pitch
    bool stopping = false;
    float age = 0;
};

// ---------------- buses ----------------

struct BusMain {
    std::string name;
    int parent = -1;
    float volume = 1, target = 1, fadeRate = 0; // fadeRate: volume units per second (0 = jump)
};
struct BusAudio {
    int parent = -1;
    bool world = true;      // under the "world" mix: paused with the game, muffled under water
    float gain = 1, gainNow = 1;
    float chain = 1;        // this bus's volume times its parents' (the reverb send follows it)
    std::array<float, kBlock * 2> buf{};
    std::atomic<float> peak{0}, rms{0};
};

// ---------------- state ----------------

struct G {
    bool ready = false;
    std::string error;
    fs::path projectDir;
    ma_device device{};
    bool deviceOpen = false;

    // Steam Audio
    IPLContext ctx = nullptr;
    IPLHRTF hrtf = nullptr;
    IPLAudioSettings ias{kRate, kBlock};
    IPLReflectionEffect reverb = nullptr;
    bool steam = false;

    // settings (main thread; mirrored into the audio side at sync)
    struct Settings {
        bool hrtf = true, reverb = true, occlusion = true, weather = true, footsteps = true, mute = false;
        float volume = 1, doppler = 1;
    } set;

    std::mutex mu; // guards everything the audio thread reads below
    // --- audio side (under mu) ---
    std::vector<Voice*> mix;
    std::array<BusAudio, kMaxBuses> busA;
    std::vector<int> busOrder;             // children before parents
    int busCount = 0;
    bool aHrtf = true, aReverb = true, aMute = false, aPaused = false;
    float aVolume = 1, aCutoff = 20000, aWet = 0.1f;
    float aRt[3] = {0.3f, 0.25f, 0.2f};
    // capture
    std::vector<float> cap;
    size_t capWant = 0, capHave = 0;
    // audio thread only
    std::array<float, kBlock * 2> fifo{};
    int fifoPos = kBlock;
    float muteNow = 1, worldGainNow = 1, lp1L = 0, lp1R = 0, lp2L = 0, lp2R = 0;
    std::array<float, 512> revDelay{};
    int revDelayPos = 0;
    std::atomic<float> dspLoad{0}, masterPeak{0};

    // --- main thread ---
    std::array<BusMain, kMaxBuses> busM;
    int busMCount = 0;
    bool busesDirty = true;
    std::vector<std::unique_ptr<Voice>> voices;
    uint32_t nextId = 1;
    std::unordered_map<std::string, std::shared_ptr<ClipEntry>> clips;
    std::unordered_map<std::string, std::string> clipErrorsLogged;
    double time = 0;
    float3 lisPos, lisFwd{0, 0, -1}, lisUp{0, 1, 0}, lisVel, lisLast;
    bool lisInit = false;
    uint64_t lisIgnore = 0;           // the entity the camera follows (its capsule never blocks sound)
    float under = 0;                  // 0-1: the listener is under water
    // surroundings, from rays around the listener
    std::array<float, kProbeDirs> probe{};
    std::array<float3, kProbeDirs> probeDir{};
    int probeNext = 0;
    float enclosure = 0, roof = 0, rt = 0.2f, wet = 0.05f;
    // what the world makes
    struct PropRec { uint32_t revision = ~0u; Voice* v = nullptr; bool played = false; };
    std::unordered_map<uint64_t, PropRec> props;
    struct EngineRec { Voice* v = nullptr; float lastActive = -1e9f; };
    std::unordered_map<uint64_t, EngineRec> engines;
    struct StepRec { float3 last; float acc = 0, phase = 0, swim = 0; bool init = false; };
    std::unordered_map<uint64_t, StepRec> steps;
    struct WaterRec { float y = 0; bool above = true; };
    std::unordered_map<uint64_t, WaterRec> splash;
    std::unordered_map<uint64_t, double> lastHit;
    int hitsThisFrame = 0;
    Voice* rain = nullptr;
    Voice* wind = nullptr;
    Voice* underVoice = nullptr;
    Voice* musicVoice = nullptr;
    uint32_t lightningSeen = 0;
    uint32_t rng = 12345;
    bool paused = false;
    // capture (main side)
    fs::path capPath;
    bool capPending = false;
    // stats
    int statVoices = 0, statSpatial = 0, statVirtual = 0, statOccluded = 0;
    float mainMs = 0;
};
G* g = nullptr;

float frand() {
    g->rng ^= g->rng << 13;
    g->rng ^= g->rng >> 17;
    g->rng ^= g->rng << 5;
    return (g->rng >> 8) * (1.f / 16777216.f);
}

int findBus(const std::string& name) {
    for (int i = 0; i < g->busMCount; ++i)
        if (g->busM[i].name == name) return i;
    return -1;
}
int addBus(const std::string& name, int parent) {
    if (g->busMCount >= kMaxBuses) return -1;
    int i = g->busMCount++;
    g->busM[i] = BusMain{name, parent, 1, 1, 0};
    g->busesDirty = true;
    return i;
}
std::string busList() {
    std::string s;
    for (int i = 0; i < g->busMCount; ++i) s += (i ? ", " : "") + g->busM[i].name;
    return s;
}

// ---------------- clip loading ----------------

std::shared_ptr<ClipEntry> getClip(const std::string& name) {
    if (auto it = g->clips.find(name); it != g->clips.end()) return it->second;
    auto e = std::make_shared<ClipEntry>();
    e->name = name;
    g->clips[name] = e;
    if (name.starts_with("#")) {
        e->variants = generated(name.substr(1));
        if (e->variants.empty()) {
            e->error = std::format("unknown generated sound '{}' (valid: {})", name, generatedNames());
            e->state = 2;
        } else {
            e->state = 1;
        }
        return e;
    }
    e->path = fs::path(name).is_absolute() ? fs::path(name) : g->projectDir / name;
    jobs::submit([e] {
        ma_decoder dec;
        ma_decoder_config probeCfg = ma_decoder_config_init(ma_format_f32, 0, kRate);
        if (!fs::exists(e->path)) {
            e->error = std::format("{}: file not found (paths are relative to the project folder; formats: wav, flac, "
                                   "mp3, ogg)", e->name);
            e->state = 2;
            return;
        }
        if (ma_decoder_init_file(e->path.string().c_str(), &probeCfg, &dec) != MA_SUCCESS) {
            e->error = std::format("{}: cannot decode (supported: wav, flac, mp3, ogg)", e->name);
            e->state = 2;
            return;
        }
        ma_uint64 len = 0;
        ma_decoder_get_length_in_pcm_frames(&dec, &len);
        int ch = std::min<int>(2, (int)dec.outputChannels);
        ma_decoder_uninit(&dec);
        if (len > (ma_uint64)(kStreamAbove * kRate)) {
            e->stream = true;
            e->state = 1;
            return;
        }
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, (ma_uint32)ch, kRate);
        if (ma_decoder_init_file(e->path.string().c_str(), &cfg, &dec) != MA_SUCCESS) {
            e->error = std::format("{}: cannot decode", e->name);
            e->state = 2;
            return;
        }
        auto c = std::make_shared<Clip>();
        c->channels = ch;
        std::vector<float> tmp(4096 * ch);
        for (;;) {
            ma_uint64 got = 0;
            ma_decoder_read_pcm_frames(&dec, tmp.data(), 4096, &got);
            c->pcm.insert(c->pcm.end(), tmp.begin(), tmp.begin() + (size_t)got * ch);
            if (got < 4096) break;
        }
        ma_decoder_uninit(&dec);
        c->frames = c->pcm.size() / ch;
        if (c->frames == 0) {
            e->error = std::format("{}: no audio in the file", e->name);
            e->state = 2;
            return;
        }
        e->variants.push_back(c);
        e->state = 1;
    });
    return e;
}

// ---------------- the mixer (audio thread) ----------------

// Fills `out` (ch = 1 or 2) from the voice's source. Returns false once a one-shot has ended.
bool readSource(Voice& v, float* out, int frames, int ch, float pitch) {
    if (v.synth) {
        v.synth->render(out, frames, v.cur.rpm, v.cur.load);
        if (ch == 2)
            for (int i = frames - 1; i >= 0; --i) out[i * 2] = out[i * 2 + 1] = out[i];
        return true;
    }
    if (v.stream) {
        float tmp[kBlock * 2];
        int got = v.stream->read(tmp, frames);
        for (int i = got; i < frames; ++i) tmp[i * 2] = tmp[i * 2 + 1] = 0;
        for (int i = 0; i < frames; ++i) {
            if (ch == 1) out[i] = (tmp[i * 2] + tmp[i * 2 + 1]) * 0.5f;
            else out[i * 2] = tmp[i * 2], out[i * 2 + 1] = tmp[i * 2 + 1];
        }
        return !(got < frames && v.stream->eof);
    }
    if (!v.clip) return false;
    const Clip& c = *v.clip;
    const size_t n = c.frames;
    const int cc = c.channels;
    bool alive = true;
    for (int i = 0; i < frames; ++i) {
        if (v.pos >= (double)n) {
            if (v.loop) {
                v.pos = std::fmod(v.pos, (double)n);
            } else {
                for (int k = i * ch; k < frames * ch; ++k) out[k] = 0;
                return false;
            }
        }
        size_t i0 = (size_t)v.pos, i1 = i0 + 1;
        if (i1 >= n) i1 = v.loop ? 0 : i0;
        float f = (float)(v.pos - (double)i0);
        float l = c.pcm[i0 * cc] + (c.pcm[i1 * cc] - c.pcm[i0 * cc]) * f;
        float r = cc == 2 ? c.pcm[i0 * cc + 1] + (c.pcm[i1 * cc + 1] - c.pcm[i0 * cc + 1]) * f : l;
        if (ch == 1) out[i] = cc == 2 ? (l + r) * 0.5f : l;
        else out[i * 2] = l, out[i * 2 + 1] = r;
        v.pos += pitch;
    }
    return alive;
}

// Skips time for a virtual voice.
void advance(Voice& v, int frames) {
    if (v.synth || v.stream) {
        float tmp[kBlock * 2];
        readSource(v, tmp, frames, v.stream ? 2 : 1, 1);
        return;
    }
    if (!v.clip) return;
    v.pos += frames * v.cur.pitch;
    if (v.pos >= (double)v.clip->frames) {
        if (v.loop) v.pos = std::fmod(v.pos, (double)v.clip->frames);
        else v.done = true;
    }
}

void renderBlock(float* out) {
    auto t0 = std::chrono::steady_clock::now();
    std::unique_lock lock(g->mu);
    for (int b = 0; b < g->busCount; ++b) g->busA[b].buf.fill(0);
    float revIn[kBlock] = {};
    float bufA[kBlock], bufB[kBlock], st[kBlock * 2], L[kBlock], R[kBlock];
    const float blockSec = (float)kBlock / kRate;
    bool worldSilent = g->aPaused && g->worldGainNow <= 0.f;

    for (Voice* v : g->mix) {
        if (v->done) continue;
        BusAudio& bus = g->busA[std::clamp(v->bus, 0, g->busCount - 1)];
        if (bus.world && worldSilent) continue; // paused: hold
        if (v->delayLeft > 0) {
            v->delayLeft -= blockSec;
            continue;
        }
        const Params& p = v->cur;
        if (p.stopFade == 0) {
            v->done = true;
            continue;
        }
        if (p.stopFade > 0) {
            v->fade -= blockSec / p.stopFade;
            if (v->fade <= 0) {
                v->done = true;
                continue;
            }
        } else if (v->fade < 1) {
            v->fade = std::min(1.f, v->fade + blockSec / std::max(p.fadeIn, 0.001f));
        }
        float g1 = p.gain * v->fade, g0 = v->gainNow;
        if (!p.audible || (g0 < 1e-5f && g1 < 1e-5f)) {
            v->gainNow = 0;
            advance(*v, kBlock);
            continue;
        }
        float pitch = std::clamp(p.pitch, 0.05f, 4.f);
        if (v->spatial) {
            bool alive = readSource(*v, bufA, kBlock, 1, pitch);
            for (int i = 0; i < kBlock; ++i) bufA[i] *= g0 + (g1 - g0) * (float)i / kBlock;
            float* inData[1] = {bufA};
            float* outData[1] = {bufB};
            IPLAudioBuffer in{1, kBlock, inData}, mono{1, kBlock, outData};
            if (g->steam && v->direct) {
                IPLDirectEffectParams dp{};
                dp.flags = (IPLDirectEffectFlags)(IPL_DIRECTEFFECTFLAGS_APPLYAIRABSORPTION | IPL_DIRECTEFFECTFLAGS_APPLYOCCLUSION |
                                                  IPL_DIRECTEFFECTFLAGS_APPLYTRANSMISSION);
                dp.transmissionType = IPL_TRANSMISSIONTYPE_FREQDEPENDENT;
                dp.distanceAttenuation = 1;
                for (int k = 0; k < 3; ++k) dp.airAbsorption[k] = p.air[k];
                dp.directivity = 1;
                dp.occlusion = p.occlusion;
                dp.transmission[0] = 0.35f, dp.transmission[1] = 0.12f, dp.transmission[2] = 0.035f; // walls pass the lows
                iplDirectEffectApply(v->direct, &dp, &in, &mono);
            } else {
                std::memcpy(bufB, bufA, sizeof bufA);
                float occ = 0.25f + 0.75f * p.occlusion;
                for (float& s : bufB) s *= occ;
            }
            if (g->aReverb && p.send > 0) {
                float send = p.send * bus.chain;
                for (int i = 0; i < kBlock; ++i) revIn[i] += bufB[i] * send;
            }
            float* lr[2] = {L, R};
            IPLAudioBuffer stereo{2, kBlock, lr};
            if (g->steam && g->aHrtf && v->binaural) {
                IPLBinauralEffectParams bp{};
                bp.direction = p.dir;
                bp.interpolation = IPL_HRTFINTERPOLATION_BILINEAR;
                bp.spatialBlend = p.blend;
                bp.hrtf = g->hrtf;
                iplBinauralEffectApply(v->binaural, &bp, &mono, &stereo);
            } else if (g->steam && v->panning) {
                IPLPanningEffectParams pp{p.dir};
                iplPanningEffectApply(v->panning, &pp, &mono, &stereo);
                float c = 1.f - p.blend;
                if (c > 0)
                    for (int i = 0; i < kBlock; ++i) {
                        float m = bufB[i] * 0.7071f;
                        L[i] = L[i] * p.blend + m * c, R[i] = R[i] * p.blend + m * c;
                    }
            } else { // equal-power pan
                float pan = std::clamp(p.dir.x, -1.f, 1.f) * p.blend, a = (pan + 1) * 0.25f * 3.14159265f;
                float gl = std::cos(a), gr = std::sin(a);
                for (int i = 0; i < kBlock; ++i) L[i] = bufB[i] * gl, R[i] = bufB[i] * gr;
            }
            for (int i = 0; i < kBlock; ++i) bus.buf[i * 2] += L[i], bus.buf[i * 2 + 1] += R[i];
            if (!alive) v->done = true;
        } else {
            bool alive = readSource(*v, st, kBlock, 2, pitch);
            for (int i = 0; i < kBlock; ++i) {
                float gg = g0 + (g1 - g0) * (float)i / kBlock;
                bus.buf[i * 2] += st[i * 2] * gg, bus.buf[i * 2 + 1] += st[i * 2 + 1] * gg;
            }
            if (!alive) v->done = true;
        }
        v->gainNow = g1;
    }

    // Listener reverb (Steam Audio parametric), into the sfx bus's parent chain via the world mix.
    float world[kBlock * 2] = {};
    if (g->steam && g->reverb && g->aReverb) {
        float revOut[kBlock];
        float* inD[1] = {revIn};
        float* outD[1] = {revOut};
        IPLAudioBuffer in{1, kBlock, inD}, o{1, kBlock, outD};
        IPLReflectionEffectParams rp{};
        rp.type = IPL_REFLECTIONEFFECTTYPE_PARAMETRIC;
        for (int k = 0; k < 3; ++k) rp.reverbTimes[k] = g->aRt[k];
        rp.numChannels = 1;
        rp.irSize = kRate * 2;
        iplReflectionEffectApply(g->reverb, &rp, &in, &o, nullptr); // every block, so the tail rings on after a send
        for (int i = 0; i < kBlock; ++i) { // decorrelate: the right side hears it 9 ms later
            float d = g->revDelay[(size_t)g->revDelayPos];
            g->revDelay[(size_t)g->revDelayPos] = revOut[i];
            g->revDelayPos = (g->revDelayPos + 1) % 432;
            world[i * 2] += revOut[i], world[i * 2 + 1] += d;
        }
    }

    // Buses, children first; top-level buses go to the world mix or straight to master.
    float direct[kBlock * 2] = {};
    for (int b : g->busOrder) {
        BusAudio& bus = g->busA[b];
        float g0 = bus.gainNow, g1 = bus.gain;
        float pk = 0, sq = 0;
        for (int i = 0; i < kBlock; ++i) {
            float gg = g0 + (g1 - g0) * (float)i / kBlock;
            float l = bus.buf[i * 2] * gg, r = bus.buf[i * 2 + 1] * gg;
            bus.buf[i * 2] = l, bus.buf[i * 2 + 1] = r;
            pk = std::max(pk, std::max(std::abs(l), std::abs(r)));
            sq += l * l + r * r;
        }
        bus.gainNow = g1;
        bus.peak = std::max(pk, bus.peak.load() * 0.9f);
        bus.rms = std::sqrt(sq / (kBlock * 2));
        if (bus.parent > 0) {
            BusAudio& par = g->busA[bus.parent];
            for (int i = 0; i < kBlock * 2; ++i) par.buf[i] += bus.buf[i];
        } else if (b != 0) {
            float* dst = bus.world ? world : direct;
            for (int i = 0; i < kBlock * 2; ++i) dst[i] += bus.buf[i];
        }
    }

    // The world mix: paused with the game, muffled under water.
    float wTarget = g->aPaused ? 0.f : 1.f, w0 = g->worldGainNow;
    float a = 1.f - std::exp(-2.f * 3.14159265f * std::min(g->aCutoff, 20000.f) / kRate);
    bool filt = g->aCutoff < 19000;
    for (int i = 0; i < kBlock; ++i) {
        float gg = w0 + (wTarget - w0) * (float)i / kBlock;
        float l = world[i * 2], r = world[i * 2 + 1];
        if (filt) {
            g->lp1L += a * (l - g->lp1L), g->lp2L += a * (g->lp1L - g->lp2L);
            g->lp1R += a * (r - g->lp1R), g->lp2R += a * (g->lp1R - g->lp2R);
            l = g->lp2L, r = g->lp2R;
        } else {
            g->lp1L = g->lp2L = l, g->lp1R = g->lp2R = r;
        }
        direct[i * 2] += l * gg, direct[i * 2 + 1] += r * gg;
    }
    g->worldGainNow = wTarget;

    // Master: volume, master bus gain, a soft limiter.
    BusAudio& m = g->busA[0];
    float mg0 = m.gainNow, mg1 = m.gain * g->aVolume;
    float pk = 0;
    for (int i = 0; i < kBlock * 2; ++i) {
        float gg = mg0 + (mg1 - mg0) * (float)(i / 2) / kBlock;
        float x = direct[i] * gg, ax = std::abs(x);
        if (ax > 0.8f) x = std::copysign(0.8f + 0.2f * std::tanh((ax - 0.8f) / 0.2f), x);
        out[i] = x;
        pk = std::max(pk, std::abs(x));
    }
    m.gainNow = mg1;
    m.peak = std::max(pk, m.peak.load() * 0.9f);
    g->masterPeak = m.peak.load();

    if (g->capWant > g->capHave) {
        size_t n = std::min<size_t>(kBlock, g->capWant - g->capHave);
        std::memcpy(g->cap.data() + g->capHave * 2, out, n * 2 * sizeof(float));
        g->capHave += n;
    }
    // Muted: the speakers get silence (faded over the block), captures still get the mix.
    if (g->aMute || g->muteNow < 1.f) {
        float m0 = g->muteNow, m1 = g->aMute ? 0.f : 1.f;
        for (int i = 0; i < kBlock * 2; ++i) out[i] *= m0 + (m1 - m0) * (float)(i / 2) / kBlock;
        g->muteNow = m1;
    }
    lock.unlock();
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    g->dspLoad = g->dspLoad * 0.95f + (ms / (blockSec * 1000.f)) * 0.05f;
}

void dataCallback(ma_device*, void* output, const void*, ma_uint32 frames) {
    float* out = (float*)output;
    while (frames > 0) {
        if (g->fifoPos >= kBlock) {
            renderBlock(g->fifo.data());
            g->fifoPos = 0;
        }
        int n = std::min<int>((int)frames, kBlock - g->fifoPos);
        std::memcpy(out, g->fifo.data() + g->fifoPos * 2, (size_t)n * 2 * sizeof(float));
        out += n * 2;
        g->fifoPos += n;
        frames -= (ma_uint32)n;
    }
}

// ---------------- voices (main thread) ----------------

Voice* newVoice(Kind kind, const std::string& clip, int bus, bool spatial, bool loop, std::string& err) {
    auto e = getClip(clip);
    if (e->state == 2) {
        err = e->error;
        return nullptr;
    }
    auto v = std::make_unique<Voice>();
    v->id = g->nextId++;
    v->name = clip;
    v->kind = kind;
    v->entry = e;
    v->bus = bus;
    v->spatial = spatial;
    v->loop = loop;
    Voice* raw = v.get();
    g->voices.push_back(std::move(v));
    return raw;
}

Voice* synthVoice(int bus) {
    auto v = std::make_unique<Voice>();
    v->id = g->nextId++;
    v->name = "#engine";
    v->kind = Kind::Engine;
    v->synth = std::make_unique<EngineSynth>();
    v->bus = bus;
    v->spatial = true;
    v->loop = true;
    Voice* raw = v.get();
    g->voices.push_back(std::move(v));
    return raw;
}

// Pending voice whose clip finished loading: pick its source and make its effects. False = it failed.
bool makeLive(Voice& v) {
    if (v.entry && !v.synth) {
        int st = v.entry->state.load();
        if (st == 0) return true; // still loading
        if (st == 2) {
            if (!g->clipErrorsLogged.count(v.entry->name)) {
                g->clipErrorsLogged[v.entry->name] = v.entry->error;
                log::error("audio", "{}", v.entry->error);
            }
            v.done = true;
            return false;
        }
        if (v.entry->stream) {
            v.stream = std::make_unique<Stream>();
            v.stream->loop = v.loop;
            std::string err;
            if (!v.stream->openFile(v.entry->path, err)) {
                log::error("audio", "{}", err);
                v.done = true;
                return false;
            }
        } else {
            v.clip = v.entry->variants[(size_t)(frand() * v.entry->variants.size()) % v.entry->variants.size()];
        }
    }
    if (v.spatial && g->steam) {
        IPLDirectEffectSettings ds{1};
        iplDirectEffectCreate(g->ctx, &g->ias, &ds, &v.direct);
        IPLBinauralEffectSettings bs{g->hrtf};
        iplBinauralEffectCreate(g->ctx, &g->ias, &bs, &v.binaural);
        IPLPanningEffectSettings ps{};
        ps.speakerLayout.type = IPL_SPEAKERLAYOUTTYPE_STEREO;
        iplPanningEffectCreate(g->ctx, &g->ias, &ps, &v.panning);
    }
    v.delayLeft = v.delay;
    v.live = true;
    return true;
}

void freeVoice(Voice& v) {
    if (v.direct) iplDirectEffectRelease(&v.direct);
    if (v.binaural) iplBinauralEffectRelease(&v.binaural);
    if (v.panning) iplPanningEffectRelease(&v.panning);
}

void stopVoice(Voice* v, float fade) {
    if (!v || v->stopping) return;
    v->stopping = true;
    v->next.stopFade = std::max(fade, 0.f);
    if (!v->live) v->done = true;
}

Voice* findVoice(uint32_t id) {
    for (auto& v : g->voices)
        if (v->id == id && !v->done && !v->stopping) return v.get();
    return nullptr;
}

// Distance gain: full within range/20 m, then inverse distance, faded to silence at `range`.
float distGain(float d, float range) {
    float ref = std::max(1.f, range * 0.05f);
    return ref / std::max(d, ref) * (1.f - smoothstep(range * 0.6f, range, d));
}

// Is the straight line from a to b blocked? Characters never block (their capsules); `skip` is the source.
bool blocked(const Physics& ph, World& w, float3 a, float3 b, uint64_t skip) {
    float3 d = b - a;
    float len = length(d);
    if (len < 0.3f) return false;
    d = d * (1.f / len);
    float3 o = a;
    float left = len;
    for (int k = 0; k < 4; ++k) {
        auto hit = ph.raycast(o, d, left - 0.2f, skip);
        if (!hit) return false;
        bool pass = hit->entity == g->lisIgnore;
        if (!pass && hit->entity && hit->entity != kTerrainBodyId) {
            flecs::entity e(w.ecs(), hit->entity);
            pass = e.is_alive() && e.has<Character>();
        }
        if (!pass) return true;
        o = hit->pos + d * 0.05f;
        left -= hit->dist + 0.05f;
        if (left <= 0.2f) return false;
    }
    return false;
}

// ---------------- the listener's surroundings ----------------

void probeSurroundings(World& w, const Physics& ph, float dt) {
    for (int k = 0; k < 4; ++k) {
        int i = g->probeNext;
        g->probeNext = (g->probeNext + 1) % kProbeDirs;
        auto hit = ph.raycast(g->lisPos, g->probeDir[i], 60.f, g->lisIgnore);
        g->probe[i] = hit ? hit->dist : 1e9f;
    }
    int side = 0, sideHit = 0, up = 0, upHit = 0, hits = 0;
    float sum = 0;
    for (int i = 0; i < kProbeDirs; ++i) {
        float3 d = g->probeDir[i];
        bool hit = g->probe[i] < 1e8f;
        if (hit) hits++, sum += std::min(g->probe[i], 60.f);
        if (d.y > -0.25f) side++, sideHit += hit && g->probe[i] < 40.f;
        if (d.y > 0.5f) up++, upHit += hit && g->probe[i] < 25.f;
    }
    float enc = side ? (float)sideHit / side : 0, roof = up ? (float)upHit / up : 0;
    float mean = hits ? sum / hits : 60.f;
    // Sabine with volume / surface ~ mean free path / 3 (a sphere), scaled by how enclosed it is.
    float rt = 0.161f * (mean / 3.f) / 0.16f * std::pow(enc, 1.5f);
    float k = std::min(1.f, dt * 2.f);
    g->enclosure += (enc - g->enclosure) * k;
    g->roof += (roof - g->roof) * k;
    g->rt += (std::clamp(rt, 0.15f, 4.f) - g->rt) * k;
    g->wet = 0.08f + 0.7f * g->enclosure;
    (void)w;
}

// ---------------- what the world makes ----------------

void syncProps(World& w) {
    std::unordered_set<uint64_t> seen;
    w.ecs().each([&](flecs::entity e, const Transform& t, const Sound& s) {
        uint64_t id = e.id();
        seen.insert(id);
        auto& rec = g->props[id];
        bool zone = s.zone.x > 0;
        if (rec.revision != s.revision) {
            stopVoice(rec.v, 0.2f);
            rec = G::PropRec{};
            rec.revision = s.revision;
        }
        if (rec.v && rec.v->done) rec.v = nullptr;
        float gain = 0;
        bool near;
        if (zone) {
            float3 h = s.zone * 0.5f, q = g->lisPos - t.pos;
            float3 out{std::max(std::abs(q.x) - h.x, 0.f), std::max(std::abs(q.y) - h.y, 0.f), std::max(std::abs(q.z) - h.z, 0.f)};
            float outside = length(out);
            gain = s.volume * (1.f - smoothstep(0, std::max(s.fade, 0.01f), outside));
            near = outside < s.fade * 1.1f;
        } else {
            near = length(t.pos - g->lisPos) < s.range * 1.1f;
        }
        bool want = s.play && !s.clip.empty() && (near || (!s.loop && !rec.played));
        if (!s.loop && rec.played) want = false;
        if (want && !rec.v) {
            int bus = findBus(!s.bus.empty() ? s.bus : zone ? "ambience" : "sfx");
            if (bus < 0) {
                log::error("audio", "entity '{}': sound.bus '{}' does not exist (buses: {}); make it with audio.bus",
                           e.name().c_str(), s.bus, busList());
                bus = findBus("sfx");
            }
            std::string err;
            rec.v = newVoice(zone ? Kind::Zone : Kind::Prop, s.clip, bus, !zone, s.loop, err);
            if (!rec.v) {
                if (!g->clipErrorsLogged.count(s.clip)) {
                    g->clipErrorsLogged[s.clip] = err;
                    log::error("audio", "entity '{}': {}", e.name().c_str(), err);
                }
                rec.played = true;
                return;
            }
            rec.v->entity = id;
            rec.played = true;
        } else if (rec.v && (!s.play || (!near && s.loop))) {
            stopVoice(rec.v, 0.4f);
            rec.v = nullptr;
        }
        if (Voice* v = rec.v) {
            v->volume = zone ? gain : s.volume;
            v->pitch = s.pitch;
            v->range = s.range;
        }
    });
    for (auto it = g->props.begin(); it != g->props.end();) {
        if (!seen.count(it->first)) {
            stopVoice(it->second.v, 0.3f);
            it = g->props.erase(it);
        } else {
            ++it;
        }
    }
}

void syncEngines(World& w, const Physics& ph) {
    std::unordered_set<uint64_t> driven, seen;
    w.ecs().each([&](flecs::entity, const Driving& d) { driven.insert(d.vehicle); });
    int bus = findBus("vehicles");
    w.ecs().each([&](flecs::entity e, const Transform& t, const Vehicle& veh) {
        uint64_t id = e.id();
        seen.insert(id);
        auto& rec = g->engines[id];
        if (rec.v && rec.v->done) rec.v = nullptr;
        float d = length(t.pos - g->lisPos);
        constexpr float kRange = 150.f;
        if (veh.sound.empty() || d > kRange * 1.1f) {
            stopVoice(rec.v, 0.3f);
            rec.v = nullptr;
            return;
        }
        VehicleState st = ph.vehicle(id);
        if (!st.exists) return;
        if (driven.count(id) || std::abs(st.speed) > 0.5f || std::abs(st.throttle) > 0.01f) rec.lastActive = (float)g->time;
        bool running = st.flooded < 0.3f && (driven.count(id) || g->time - rec.lastActive < 20.0);
        if (!running) {
            stopVoice(rec.v, 0.6f);
            rec.v = nullptr;
            return;
        }
        if (!rec.v) {
            if (veh.sound == "#engine") {
                rec.v = synthVoice(bus);
            } else {
                std::string err;
                rec.v = newVoice(Kind::Engine, veh.sound, bus, true, true, err);
                if (!rec.v) {
                    if (!g->clipErrorsLogged.count(veh.sound)) {
                        g->clipErrorsLogged[veh.sound] = err;
                        log::error("audio", "entity '{}': vehicle.sound: {}", e.name().c_str(), err);
                    }
                    return;
                }
            }
            rec.v->entity = id;
            rec.v->range = kRange;
        }
        Voice* v = rec.v;
        float load = std::clamp(std::abs(st.throttle), 0.f, 1.f);
        v->next.rpm = std::max(st.rpm, 700.f);
        v->next.load = load;
        v->volume = 0.3f + 0.25f * load; // a car 5 m away under full throttle peaks around -8 dB
        v->pitch = v->synth ? 1.f : std::clamp(st.rpm / std::max(veh.soundRpm, 100.f), 0.3f, 3.f);
    });
    for (auto it = g->engines.begin(); it != g->engines.end();) {
        if (!seen.count(it->first)) {
            stopVoice(it->second.v, 0.3f);
            it = g->engines.erase(it);
        } else {
            ++it;
        }
    }
}

std::string surfaceUnder(World& w, const Physics& ph, float3 feet, uint64_t self) {
    auto hit = ph.raycast(feet + float3{0, 0.4f, 0}, {0, -1, 0}, 1.2f, self);
    if (!hit) return "#step_grass";
    if (hit->entity == kTerrainBodyId) return hit->normal.y < 0.75f ? "#step_hard" : "#step_grass"; // steep: bare rock
    flecs::entity e(w.ecs(), hit->entity);
    if (e.is_alive() && e.has<RoadPiece>()) return "#step_asphalt";
    return "#step_hard";
}

void oneShot(const std::string& clip, const std::string& bus, float3 pos, float volume, float pitch, float range,
             uint64_t entity = 0, Kind kind = Kind::Event) {
    std::string err;
    Voice* v = newVoice(kind, clip, findBus(bus), true, false, err);
    if (!v) return;
    v->pos3 = v->lastPos3 = pos;
    v->posInit = true;
    v->entity = entity;
    v->volume = volume;
    v->pitch = pitch;
    v->range = range;
}

void syncSteps(World& w, const Physics& ph, float dt) {
    if (!g->set.footsteps) return;
    std::unordered_set<uint64_t> seen;
    w.ecs().each([&](flecs::entity e, const Transform& t, const Character& c) {
        if (!c.footsteps || e.has<Driving>()) return;
        uint64_t id = e.id();
        if (length(t.pos - g->lisPos) > 32.f) return;
        seen.insert(id);
        auto& r = g->steps[id];
        CharacterState cs = ph.character(id);
        if (!cs.exists) return;
        float3 v = cs.velocity;
        float speed = std::sqrt(v.x * v.x + v.z * v.z);
        if (!r.init) {
            r.init = true;
            r.last = t.pos;
            if (const Animator* a = e.try_get<Animator>()) r.phase = a->phase;
        }
        float moved = std::sqrt((t.pos.x - r.last.x) * (t.pos.x - r.last.x) + (t.pos.z - r.last.z) * (t.pos.z - r.last.z));
        r.last = t.pos;
        if (cs.swimming) {
            if (speed > 0.3f) {
                r.swim += dt;
                if (r.swim > 1.1f) {
                    r.swim = 0;
                    oneShot("#swim", "footsteps", t.pos + float3{0, c.height * 0.7f, 0}, 0.5f, 0.9f + 0.2f * frand(), 30, id);
                }
            }
            return;
        }
        bool step = false;
        const Animator* a = e.try_get<Animator>();
        if (a && a->target == -1) { // locomotion: a step as each foot comes down (twice a cycle)
            float p0 = r.phase, p1 = a->phase;
            r.phase = p1;
            if (cs.grounded && a->moveSpeed > 0.3f) {
                float d = p1 - p0;
                if (d < 0) d += 1;
                step = d < 0.5f && (std::floor(p1 * 2.f) != std::floor(p0 * 2.f) || (p1 < p0));
            }
        } else if (cs.grounded && speed > 0.3f) {
            r.acc += moved;
            float stride = std::clamp(0.55f + 0.23f * speed, 0.6f, 1.8f);
            if (r.acc > stride) {
                r.acc = 0;
                step = true;
            }
        }
        if (!step) return;
        std::string clip = cs.water > 0.08f ? "#step_water" : surfaceUnder(w, ph, t.pos, id);
        float vol = 0.55f * (0.55f + 0.45f * std::min(1.f, speed / 4.5f));
        oneShot(clip, "footsteps", t.pos + float3{0, 0.05f, 0}, vol, 0.92f + 0.16f * frand(), 28, id, Kind::Step);
    });
    for (auto it = g->steps.begin(); it != g->steps.end();)
        it = seen.count(it->first) ? std::next(it) : g->steps.erase(it);
}

// Things falling or driving into water.
void syncSplashes(World& w, float dt) {
    if (water::bodies().empty()) {
        g->splash.clear();
        return;
    }
    std::unordered_set<uint64_t> seen;
    auto check = [&](flecs::entity e, float3 p, float size) {
        if (length(p - g->lisPos) > 90.f) return;
        auto s = water::surface(p.x, p.z);
        if (!s) return;
        uint64_t id = e.id();
        seen.insert(id);
        auto& r = g->splash[id];
        bool above = p.y > s->height;
        float vy = dt > 0 ? (p.y - r.y) / dt : 0;
        if (r.y != 0 && r.above && !above && vy < -1.5f) {
            float vol = std::clamp((-vy - 1.f) / 6.f, 0.15f, 1.f) * std::clamp(size, 0.3f, 1.5f) * 0.6f;
            oneShot(size > 1.2f ? "#splash" : "#step_water", "sfx", {p.x, s->height, p.z}, vol, size > 1.2f ? 0.9f : 1.1f,
                    size > 1.2f ? 120.f : 50.f);
        }
        r.y = p.y;
        r.above = above;
    };
    w.ecs().each([&](flecs::entity e, const Transform& t, const Body& b) {
        if (b.type != BodyType::Dynamic) return;
        float size = std::max(b.size.x, std::max(b.size.y, b.size.z));
        check(e, t.pos, (size > 0 ? size : 1.f) * std::max(t.scale.x, t.scale.y)); // size 0: from the mesh
    });
    w.ecs().each([&](flecs::entity e, const Transform& t, const Vehicle&) { check(e, t.pos, 2.f); });
    w.ecs().each([&](flecs::entity e, const Transform& t, const Character&) { check(e, t.pos, 0.8f); });
    for (auto it = g->splash.begin(); it != g->splash.end();)
        it = seen.count(it->first) ? std::next(it) : g->splash.erase(it);
}

Voice* loopVoice(Voice*& v, const char* clip, const char* bus, float gain) {
    if (v && v->done) v = nullptr;
    if (gain <= 0.001f) {
        stopVoice(v, 1.f);
        v = nullptr;
        return nullptr;
    }
    if (!v) {
        std::string err;
        v = newVoice(Kind::Weather, clip, findBus(bus), false, true, err);
        if (!v) return nullptr;
    }
    v->volume = gain;
    return v;
}

void syncWeather(World& w) {
    const Environment& env = w.env;
    bool on = g->set.weather;
    float rain = on ? std::pow(env.rain, 0.7f) * (1.f - 0.55f * g->roof) * 0.9f : 0.f;
    float windSpeed = length(float3{env.wind.x, 0, env.wind.y});
    float wind = on ? std::clamp(windSpeed / 16.f, 0.f, 1.f) * 0.55f * (1.f - 0.6f * g->enclosure) * (1.f - g->under) : 0.f;
    loopVoice(g->rain, "#rain", "weather", rain * (1.f - g->under));
    loopVoice(g->wind, "#wind", "weather", wind);
    loopVoice(g->underVoice, "#underwater", "ambience", g->under * 0.8f);
    if (env.lightningCount != g->lightningSeen) {
        if (on && g->lightningSeen != 0) {
            std::string err;
            if (Voice* v = newVoice(Kind::Weather, "#thunder", findBus("weather"), false, false, err)) {
                v->delay = 0.6f + 4.5f * frand(); // the flash first, then the sound from a few km away
                v->volume = 0.45f + 0.5f * frand();
                v->pitch = 0.85f + 0.25f * frand();
            }
        }
        g->lightningSeen = env.lightningCount;
    }
}

// ---------------- per-voice parameters ----------------

void voiceParams(World& w, const Physics& ph, float dt) {
    float3 right = normalize(cross(g->lisFwd, g->lisUp));
    int rays = 0, spatial = 0, occluded = 0;
    std::vector<std::pair<float, Voice*>> ranked;
    for (auto& up : g->voices) {
        Voice& v = *up;
        if (v.done) continue;
        v.age += dt;
        if (!v.live && !makeLive(v)) continue;
        if (!v.live) continue;
        Params& p = v.next;
        // where it is
        if (v.entity) {
            flecs::entity e(w.ecs(), v.entity);
            if (!e.is_alive()) {
                if (v.kind != Kind::Event) stopVoice(&v, 0.1f);
                v.entity = 0;
            } else if (const Transform* t = e.try_get<Transform>()) {
                v.pos3 = t->pos;
                if (v.kind == Kind::Engine) v.pos3 = t->pos + t->rot.rotate({0, 0.5f, -1.2f}); // under the bonnet
            }
        } else if (!v.follow.empty()) {
            flecs::entity e = w.ecs().lookup(v.follow.c_str());
            if (e && e.is_alive())
                if (const Transform* t = e.try_get<Transform>()) v.pos3 = t->pos;
        }
        if (!v.posInit) v.lastPos3 = v.pos3, v.posInit = true;
        float3 sv = dt > 0 ? (v.pos3 - v.lastPos3) * (1.f / dt) : float3{};
        if (length(sv) > 120.f) sv = {}; // teleported
        v.vel = v.vel + (sv - v.vel) * std::min(1.f, dt * 8.f);
        v.lastPos3 = v.pos3;

        float gain = v.volume;
        float pitch = v.pitch;
        if (v.spatial) {
            float3 rel = v.pos3 - g->lisPos;
            float d = length(rel);
            gain *= distGain(d, v.range);
            float3 u = d > 1e-3f ? rel * (1.f / d) : g->lisFwd;
            p.dir = {dot(u, right), dot(u, g->lisUp), -dot(u, g->lisFwd)};
            p.blend = smoothstep(0.2f, 1.5f, d);
            const float coef[3] = {0.0002f, 0.0017f, 0.0182f}; // Steam Audio's default air absorption, per meter
            for (int k = 0; k < 3; ++k) p.air[k] = std::exp(-coef[k] * d);
            if (g->set.doppler > 0) {
                float vl = dot(g->lisVel, u) * g->set.doppler, vs = dot(v.vel, u) * g->set.doppler;
                float f = std::clamp((kSpeedOfSound + vl) / std::max(kSpeedOfSound + vs, 50.f), 0.5f, 2.f);
                v.pitchS += (f - v.pitchS) * std::min(1.f, dt * 10.f);
                pitch *= v.pitchS;
            }
            p.send = g->wet * std::sqrt(std::max(1.f, v.range * 0.05f) / std::max(d, 1.f)) * v.volume;
            ranked.push_back({gain, &v});
        } else {
            p.send = 0;
        }
        p.gain = gain;
        p.pitch = pitch;
    }
    // Loudest 3D voices are mixed; the rest go virtual. Occlusion rays for the mixed ones, oldest first.
    std::sort(ranked.begin(), ranked.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::vector<Voice*> needRays;
    for (size_t i = 0; i < ranked.size(); ++i) {
        Voice& v = *ranked[i].second;
        bool real = i < (size_t)kMaxReal && ranked[i].first > 2e-4f;
        v.next.audible = real;
        v.occAge += dt;
        if (real) spatial++, needRays.push_back(&v);
    }
    std::sort(needRays.begin(), needRays.end(), [](Voice* a, Voice* b) { return a->occAge > b->occAge; });
    for (Voice* v : needRays) {
        if (!g->set.occlusion) {
            v->occ = 1;
            continue;
        }
        if (rays < 24 && v->occAge > 0.08f && v->kind != Kind::Step) {
            // three lines to the source: its centre and half a meter either side, so walls fade sound in and out
            float3 to = v->pos3 + float3{0, v->kind == Kind::Event ? 0.3f : 0.f, 0};
            float3 side = normalize(cross(to - g->lisPos, {0, 1, 0})) * 0.5f;
            uint64_t skip = v->entity;
            int clear = !blocked(ph, w, g->lisPos, to, skip);
            clear += !blocked(ph, w, g->lisPos, to + side, skip);
            clear += !blocked(ph, w, g->lisPos, to - side, skip);
            rays += 3;
            float target = clear / 3.f;
            v->occ = v->occAge > 1e8f ? target : v->occ + (target - v->occ) * std::min(1.f, v->occAge * 6.f);
            v->occAge = 0;
        } else if (v->kind == Kind::Step && v->occAge > 1e8f) {
            v->occ = blocked(ph, w, g->lisPos, v->pos3 + float3{0, 0.3f, 0}, v->entity) ? 0.f : 1.f;
            v->occAge = 0;
            rays++;
        }
        v->next.occlusion = v->occ;
        occluded += v->occ < 0.5f;
    }
    g->statSpatial = spatial;
    g->statVirtual = (int)ranked.size() - spatial;
    g->statOccluded = occluded;
}

// Copies everything the mixer reads, if it is not mixing right now (else next frame).
void sync() {
    std::unique_lock lock(g->mu, std::try_to_lock);
    if (!lock.owns_lock()) return;
    if (g->busesDirty) {
        g->busCount = g->busMCount;
        g->busOrder.clear();
        std::vector<std::pair<int, int>> depth;
        for (int i = 0; i < g->busCount; ++i) {
            int d = 0, top = i;
            for (int p = g->busM[i].parent; p > 0; p = g->busM[p].parent) d++, top = p;
            g->busA[i].parent = g->busM[i].parent;
            const std::string& tn = g->busM[top].name;
            g->busA[i].world = !(tn == "music" || tn == "ui");
            depth.push_back({-d, i});
        }
        std::sort(depth.begin(), depth.end());
        for (auto [_, i] : depth) g->busOrder.push_back(i);
        g->busesDirty = false;
    }
    for (int i = 0; i < g->busCount; ++i) {
        g->busA[i].gain = g->busM[i].volume;
        float c = 1;
        for (int b = i; b > 0; b = g->busM[b].parent) c *= g->busM[b].volume;
        g->busA[i].chain = c;
    }
    g->aPaused = g->paused;
    g->aHrtf = g->set.hrtf;
    g->aReverb = g->set.reverb;
    g->aMute = g->set.mute;
    g->aVolume = g->set.volume;
    g->aCutoff = 20000.f * std::pow(600.f / 20000.f, g->under);
    g->aWet = g->wet;
    float rt = g->rt;
    g->aRt[0] = rt * 1.15f, g->aRt[1] = rt, g->aRt[2] = rt * 0.7f;
    // voices: new ones join, finished ones leave
    g->mix.clear();
    for (auto& v : g->voices) {
        if (!v->live || v->done) continue;
        v->cur = v->next;
        g->mix.push_back(v.get());
    }
    lock.unlock();
}

void writeWav(const fs::path& p, const std::vector<float>& lr) {
    std::ofstream f(p, std::ios::binary);
    auto u32 = [&](uint32_t v) { f.write((const char*)&v, 4); };
    auto u16 = [&](uint16_t v) { f.write((const char*)&v, 2); };
    uint32_t bytes = (uint32_t)(lr.size() * 2);
    f.write("RIFF", 4);
    u32(36 + bytes);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(2);
    u32(kRate);
    u32(kRate * 4);
    u16(4);
    u16(16);
    f.write("data", 4);
    u32(bytes);
    for (float s : lr) {
        int16_t v = (int16_t)std::lround(std::clamp(s, -1.f, 1.f) * 32767.f);
        f.write((const char*)&v, 2);
    }
}

} // namespace

// ---------------- public ----------------

void init(const fs::path& projectDir, const json& cfg) {
    g = new G();
    g->projectDir = projectDir;
    addBus("master", -1);
    for (auto [name, parent] : {std::pair{"sfx", "master"}, {"vehicles", "sfx"}, {"footsteps", "sfx"},
                                {"ambience", "master"}, {"weather", "ambience"}, {"music", "master"}, {"ui", "master"}})
        addBus(name, findBus(parent));
    for (int i = 0; i < kProbeDirs; ++i) { // Fibonacci sphere
        float y = 1.f - 2.f * (i + 0.5f) / kProbeDirs, r = std::sqrt(1 - y * y), a = i * 2.39996323f;
        g->probeDir[i] = {r * std::cos(a), y, r * std::sin(a)};
        g->probe[i] = 1e9f;
    }

    IPLContextSettings cs{};
    cs.version = STEAMAUDIO_VERSION;
    if (iplContextCreate(&cs, &g->ctx) == IPL_STATUS_SUCCESS) {
        IPLHRTFSettings hs{};
        hs.type = IPL_HRTFTYPE_DEFAULT;
        hs.volume = 1;
        IPLReflectionEffectSettings rs{};
        rs.type = IPL_REFLECTIONEFFECTTYPE_PARAMETRIC;
        rs.irSize = kRate * 2;
        rs.numChannels = 1;
        g->steam = iplHRTFCreate(g->ctx, &g->ias, &hs, &g->hrtf) == IPL_STATUS_SUCCESS &&
                   iplReflectionEffectCreate(g->ctx, &g->ias, &rs, &g->reverb) == IPL_STATUS_SUCCESS;
    }
    if (!g->steam) log::warn("audio", "Steam Audio did not start: plain stereo panning, no HRTF, occlusion or reverb");

    if (cfg.is_object()) {
        json out;
        json s = cfg;
        if (s.contains("buses")) {
            for (auto& [name, b] : s["buses"].items()) {
                json o = b.is_number() ? json{{"volume", b}} : b;
                if (std::string err = bus(name, &o, out); !err.empty())
                    log::error("audio", "project.json audio.buses.{}: {}", name, err);
            }
            s.erase("buses");
        }
        if (!s.empty())
            if (std::string err = settings(&s, out); !err.empty()) log::error("audio", "project.json audio: {}", err);
    }

    ma_device_config dc = ma_device_config_init(ma_device_type_playback);
    dc.playback.format = ma_format_f32;
    dc.playback.channels = 2;
    dc.sampleRate = kRate;
    dc.periodSizeInFrames = kBlock;
    dc.dataCallback = dataCallback;
    if (ma_device_init(nullptr, &dc, &g->device) != MA_SUCCESS) {
        g->error = "no audio output device";
        log::warn("audio", "no audio output device: running silent");
    } else {
        g->deviceOpen = true;
        sync();
        if (ma_device_start(&g->device) != MA_SUCCESS) {
            g->error = "the audio device would not start";
            log::warn("audio", "the audio device would not start: running silent");
        } else {
            log::info("audio", "{} at {} Hz, {}", g->device.playback.name, kRate,
                      g->steam ? std::format("Steam Audio {}.{}.{}", STEAMAUDIO_VERSION_MAJOR, STEAMAUDIO_VERSION_MINOR,
                                             STEAMAUDIO_VERSION_PATCH)
                               : std::string("plain panning"));
        }
    }
    g->ready = true;
}

void shutdown() {
    if (!g) return;
    if (g->deviceOpen) ma_device_uninit(&g->device);
    for (auto& v : g->voices) freeVoice(*v);
    g->voices.clear();
    if (g->reverb) iplReflectionEffectRelease(&g->reverb);
    if (g->hrtf) iplHRTFRelease(&g->hrtf);
    if (g->ctx) iplContextRelease(&g->ctx);
    delete g;
    g = nullptr;
}

void update(World& w, const Physics& ph, float dt, bool paused) {
    if (!g || !g->ready) return;
    auto t0 = std::chrono::steady_clock::now();
    g->time += dt;
    g->hitsThisFrame = 0;
    if (flecs::entity cam = w.activeCamera()) {
        if (const Transform* t = cam.try_get<Transform>()) {
            g->lisPos = t->pos;
            g->lisFwd = normalize(t->rot.rotate({0, 0, -1}));
            g->lisUp = normalize(t->rot.rotate({0, 1, 0}));
        }
        g->lisIgnore = 0;
        if (const Camera* c = cam.try_get<Camera>(); c && !c->follow.empty())
            if (flecs::entity f = w.ecs().lookup(c->follow.c_str())) g->lisIgnore = f.id();
    }
    if (!g->lisInit) g->lisLast = g->lisPos, g->lisInit = true;
    float3 lv = dt > 0 ? (g->lisPos - g->lisLast) * (1.f / dt) : float3{};
    if (length(lv) > 120.f) lv = {};
    g->lisVel = g->lisVel + (lv - g->lisVel) * std::min(1.f, dt * 8.f);
    g->lisLast = g->lisPos;
    auto ws = water::surface(g->lisPos.x, g->lisPos.z);
    float underTarget = ws && ws->height > g->lisPos.y ? 1.f : 0.f;
    g->under += (underTarget - g->under) * std::min(1.f, dt * 12.f);

    if (!paused) {
        probeSurroundings(w, ph, dt);
        syncProps(w);
        syncEngines(w, ph);
        syncSteps(w, ph, dt);
        syncSplashes(w, dt);
        syncWeather(w);
    }
    for (int i = 0; i < g->busMCount; ++i) { // bus fades (audio.bus with fade)
        BusMain& b = g->busM[i];
        if (b.volume == b.target) continue;
        float step = b.fadeRate > 0 ? b.fadeRate * dt : 1e9f;
        b.volume = b.volume < b.target ? std::min(b.target, b.volume + step) : std::max(b.target, b.volume - step);
    }
    for (auto& v : g->voices)
        if (v->stream) v->stream->fill();
    voiceParams(w, ph, paused ? 0.f : dt);
    g->paused = paused;
    sync();
    // finished voices: the mixer no longer has them once sync ran (they were left out of its list)
    std::vector<std::unique_ptr<Voice>> dead;
    {
        std::unique_lock lock(g->mu, std::try_to_lock);
        if (lock.owns_lock()) {
            for (auto it = g->voices.begin(); it != g->voices.end();) {
                bool gone = (*it)->done && std::find(g->mix.begin(), g->mix.end(), it->get()) == g->mix.end();
                if (gone) {
                    Voice* raw = it->get();
                    for (auto& [_, r] : g->props) if (r.v == raw) r.v = nullptr;
                    for (auto& [_, r] : g->engines) if (r.v == raw) r.v = nullptr;
                    if (g->rain == raw) g->rain = nullptr;
                    if (g->wind == raw) g->wind = nullptr;
                    if (g->underVoice == raw) g->underVoice = nullptr;
                    if (g->musicVoice == raw) g->musicVoice = nullptr;
                    dead.push_back(std::move(*it));
                    it = g->voices.erase(it);
                } else {
                    ++it;
                }
            }
            if (g->capPending && g->capHave >= g->capWant) {
                std::vector<float> data = std::move(g->cap);
                g->cap.clear();
                g->capWant = g->capHave = 0;
                g->capPending = false;
                lock.unlock();
                std::error_code ec;
                fs::create_directories(g->capPath.parent_path(), ec);
                writeWav(g->capPath, data);
                log::info("audio", "captured {:.1f} s to {}", data.size() / 2.0 / kRate, g->capPath.string());
            }
        }
    }
    for (auto& v : dead) freeVoice(*v);
    int n = 0;
    for (auto& v : g->voices) n += v->live && !v->done;
    g->statVoices = n;
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    g->mainMs = g->mainMs * 0.95f + ms * 0.05f;
}

void contact(World& w, uint64_t a, uint64_t b, float3 pos, float speed) {
    if (!g || !g->ready || speed < 1.2f || g->hitsThisFrame >= 6) return;
    if (length(pos - g->lisPos) > 80.f) return;
    auto alive = [&](uint64_t id) -> flecs::entity {
        if (!id || id == kTerrainBodyId) return flecs::entity{};
        flecs::entity e(w.ecs(), id);
        return e.is_alive() ? e : flecs::entity{};
    };
    flecs::entity ea = alive(a), eb = alive(b);
    if ((ea && ea.has<Character>()) || (eb && eb.has<Character>())) return; // feet and bumps are footsteps
    uint64_t key = a * 31 + b;
    if (auto it = g->lastHit.find(key); it != g->lastHit.end() && g->time - it->second < 0.25) return;
    g->lastHit[key] = g->time;
    if (g->lastHit.size() > 512) g->lastHit.clear();
    bool car = (ea && ea.has<Vehicle>()) || (eb && eb.has<Vehicle>());
    float vol = std::clamp((speed - 1.f) / (car ? 12.f : 7.f), 0.08f, 1.f);
    if (car && speed > 3.f) oneShot("#crash", "sfx", pos, vol * 0.7f, 0.9f + 0.2f * frand(), 150);
    else oneShot("#impact", "sfx", pos, vol * 0.6f, 0.85f + 0.3f * frand(), 60);
    g->hitsThisFrame++;
}

void landed(World& w, uint64_t entity, float speed) {
    if (!g || !g->ready) return;
    flecs::entity e(w.ecs(), entity);
    if (!e.is_alive()) return;
    const Transform* t = e.try_get<Transform>();
    if (!t || length(t->pos - g->lisPos) > 40.f) return;
    float vol = std::clamp(speed / 9.f, 0.15f, 1.f);
    oneShot("#land", "footsteps", t->pos, vol * 0.8f, 0.95f + 0.1f * frand(), 30, entity);
}

std::string status() {
    if (!g) return "audio off";
    std::string out = g->error.empty() ? std::format("audio {} kHz {}", kRate / 1000, !g->steam ? "plain panning" : g->set.hrtf ? "hrtf" : "speakers")
                                       : "audio silent (" + g->error + ")";
    out += std::format(" | {} voices ({} 3D mixed, {} virtual, {} occluded) | dsp {:.1f}% of the audio thread, {:.2f} ms main",
                       g->statVoices, g->statSpatial, g->statVirtual, g->statOccluded, g->dspLoad.load() * 100.f, g->mainMs);
    out += std::format(" | reverb {:.2f} s (enclosed {:.0f}%) | peak {:.0f} dB", g->rt, g->enclosure * 100.f,
                       dbOf(g->masterPeak.load()));
    if (g->under > 0.5f) out += ", under water";
    if (g->set.mute) out += ", muted";
    if (g->capPending) out += std::format(", capturing to {}", g->capPath.filename().string());
    return out;
}

std::string play(const std::string& clip, const json& opts, uint32_t& id) {
    id = 0;
    if (!g || !g->ready) return "audio is not running";
    if (!opts.is_null() && !opts.is_object()) return "audio.play options must be a table, got " + opts.dump();
    std::string busName = "sfx";
    bool spatial = false, loop = false;
    float3 pos;
    std::string follow;
    float volume = 1, pitch = 1, range = 40, delay = 0;
    if (opts.is_object()) {
        for (auto& [k, v] : opts.items()) {
            auto num = [&](float lo, float hi) {
                if (!v.is_number() || v.get<float>() < lo || v.get<float>() > hi)
                    throw std::format("audio.play {} must be a number between {} and {}, got {}", k, lo, hi, v.dump());
                return v.get<float>();
            };
            try {
                if (k == "pos") {
                    if (!v.is_array() || v.size() != 3) return "audio.play pos must be {x, y, z}, got " + v.dump();
                    pos = {v[0].get<float>(), v[1].get<float>(), v[2].get<float>()};
                    spatial = true;
                } else if (k == "entity") {
                    if (!v.is_string()) return "audio.play entity must be an entity name, got " + v.dump();
                    follow = v.get<std::string>();
                    spatial = true;
                } else if (k == "volume") volume = num(0, 16);
                else if (k == "pitch") pitch = num(0.05f, 4);
                else if (k == "range") range = num(1, 5000);
                else if (k == "delay") delay = num(0, 600);
                else if (k == "loop") {
                    if (!v.is_boolean()) return "audio.play loop must be true or false, got " + v.dump();
                    loop = v.get<bool>();
                } else if (k == "bus") {
                    if (!v.is_string()) return "audio.play bus must be a bus name, got " + v.dump();
                    busName = v.get<std::string>();
                } else {
                    return std::format("unknown audio.play option '{}' (valid: pos, entity, volume, pitch, range, loop, bus, "
                                       "delay)", k);
                }
            } catch (const std::string& e) {
                return e;
            }
        }
    }
    int bus = findBus(busName);
    if (bus < 0) return std::format("audio.play: no bus '{}' (buses: {}); make one with audio.bus(name, {{}})", busName, busList());
    std::string err;
    Voice* v = newVoice(Kind::Script, clip, bus, spatial, loop, err);
    if (!v) return err;
    v->pos3 = pos;
    v->follow = follow;
    v->volume = volume;
    v->pitch = pitch;
    v->range = range;
    v->delay = delay;
    id = v->id;
    return "";
}

bool stop(uint32_t id, float fade) {
    if (!g) return false;
    Voice* v = findVoice(id);
    if (!v) return false;
    stopVoice(v, fade);
    return true;
}

std::string set(uint32_t id, const json& opts) {
    if (!g) return "audio is not running";
    Voice* v = findVoice(id);
    if (!v) return std::format("audio.set: no sound {} playing (it ended or was stopped)", id);
    if (!opts.is_object()) return "audio.set options must be a table, got " + opts.dump();
    for (auto& [k, val] : opts.items()) {
        if (k == "volume" && val.is_number()) v->volume = std::clamp(val.get<float>(), 0.f, 16.f);
        else if (k == "pitch" && val.is_number()) v->pitch = std::clamp(val.get<float>(), 0.05f, 4.f);
        else if (k == "range" && val.is_number()) v->range = std::max(1.f, val.get<float>());
        else if (k == "pos" && val.is_array() && val.size() == 3) {
            if (!v->spatial) return "audio.set pos: this sound was started without pos or entity (2D)";
            v->pos3 = {val[0].get<float>(), val[1].get<float>(), val[2].get<float>()};
            v->follow.clear();
        } else {
            return std::format("audio.set {} = {} is not valid (volume, pitch, range: numbers; pos: {{x, y, z}})", k, val.dump());
        }
    }
    return "";
}

std::string music(const std::string& path, const json& opts) {
    if (!g || !g->ready) return "audio is not running";
    float fade = 2, volume = 1;
    bool loop = true;
    if (opts.is_object()) {
        for (auto& [k, v] : opts.items()) {
            if (k == "fade" && v.is_number()) fade = std::max(0.f, v.get<float>());
            else if (k == "volume" && v.is_number()) volume = std::clamp(v.get<float>(), 0.f, 4.f);
            else if (k == "loop" && v.is_boolean()) loop = v.get<bool>();
            else return std::format("audio.music {} = {} is not valid (fade, volume: numbers; loop: true/false)", k, v.dump());
        }
    }
    if (g->musicVoice) {
        stopVoice(g->musicVoice, std::max(fade, 0.05f));
        g->musicVoice = nullptr;
    }
    if (path.empty()) return "";
    std::string err;
    Voice* v = newVoice(Kind::Music, path, findBus("music"), false, loop, err);
    if (!v) return err;
    v->volume = volume;
    v->fade = fade > 0 ? 0.f : 1.f;
    v->next.fadeIn = fade;
    g->musicVoice = v;
    return "";
}

std::string bus(const std::string& name, const json* opts, json& out) {
    if (!g) return "audio is not running";
    int i = findBus(name);
    if (opts && opts->is_object()) {
        int parent = findBus("master");
        if (opts->contains("parent")) {
            const json& p = (*opts)["parent"];
            parent = p.is_string() ? findBus(p.get<std::string>()) : -1;
            if (parent < 0) return std::format("audio.bus parent must be an existing bus (buses: {}), got {}", busList(), p.dump());
            if (i >= 0 && parent != g->busM[i].parent) {
                if (i == 0) return "audio.bus: master has no parent";
                for (int q = parent; q >= 0; q = g->busM[q].parent)
                    if (q == i) return std::format("audio.bus: '{}' cannot be inside its own child", name);
                g->busM[i].parent = parent;
                g->busesDirty = true;
            }
        }
        if (i < 0) {
            if (name.empty()) return "audio.bus needs a name";
            i = addBus(name, parent);
            if (i < 0) return std::format("audio.bus: at most {} buses", kMaxBuses);
        }
        for (auto& [k, v] : opts->items()) {
            if (k == "parent") continue;
            if (k == "volume") {
                if (!v.is_number() || v.get<float>() < 0 || v.get<float>() > 4)
                    return "audio.bus volume must be a number between 0 and 4, got " + v.dump();
                g->busM[i].target = v.get<float>();
            } else if (k == "fade") {
                if (!v.is_number() || v.get<float>() < 0) return "audio.bus fade must be seconds >= 0, got " + v.dump();
            } else {
                return std::format("unknown audio.bus option '{}' (valid: volume, fade, parent)", k);
            }
        }
        float fade = opts->contains("fade") && (*opts)["fade"].is_number() ? (*opts)["fade"].get<float>() : 0.f;
        BusMain& b = g->busM[i];
        b.fadeRate = fade > 0 ? std::abs(b.target - b.volume) / fade : 0;
        if (fade <= 0) b.volume = b.target;
    } else if (i < 0) {
        return std::format("audio.bus: no bus '{}' (buses: {}); pass options to make one", name, busList());
    }
    const BusMain& b = g->busM[i];
    out = {{"volume", std::round(b.target * 1000) / 1000}, {"peak_db", std::round(dbOf(g->busA[i].peak.load()))},
           {"parent", b.parent >= 0 ? json(g->busM[b.parent].name) : json(nullptr)}};
    return "";
}

std::string settings(const json* opts, json& out) {
    if (!g) return "audio is not running";
    if (opts && opts->is_object()) {
        auto s = g->set;
        for (auto& [k, v] : opts->items()) {
            auto flag = [&](bool& f) {
                if (!v.is_boolean()) throw std::format("audio {} must be true or false, got {}", k, v.dump());
                f = v.get<bool>();
            };
            try {
                if (k == "output") {
                    if (v != "hrtf" && v != "speakers")
                        return "audio output must be \"hrtf\" (headphones: direction from the head's filtering) or "
                               "\"speakers\" (stereo panning), got " + v.dump();
                    s.hrtf = v == "hrtf";
                } else if (k == "volume") {
                    if (!v.is_number() || v.get<float>() < 0 || v.get<float>() > 4)
                        return "audio volume must be a number between 0 and 4, got " + v.dump();
                    s.volume = v.get<float>();
                } else if (k == "doppler") {
                    if (!v.is_number() || v.get<float>() < 0 || v.get<float>() > 4)
                        return "audio doppler must be a number between 0 (off) and 4, got " + v.dump();
                    s.doppler = v.get<float>();
                } else if (k == "reverb") flag(s.reverb);
                else if (k == "occlusion") flag(s.occlusion);
                else if (k == "weather") flag(s.weather);
                else if (k == "footsteps") flag(s.footsteps);
                else if (k == "mute") flag(s.mute);
                else
                    return std::format("unknown audio setting '{}' (valid: output, volume, doppler, reverb, occlusion, weather, "
                                       "footsteps, mute)", k);
            } catch (const std::string& e) {
                return e;
            }
        }
        g->set = s;
    }
    const auto& s = g->set;
    out = {{"output", s.hrtf ? "hrtf" : "speakers"}, {"volume", s.volume}, {"doppler", s.doppler}, {"reverb", s.reverb},
           {"occlusion", s.occlusion}, {"weather", s.weather}, {"footsteps", s.footsteps}, {"mute", s.mute}};
    return "";
}

json state() {
    json j;
    if (!g) return j;
    auto r = [](float v) { return std::round(v * 100) / 100; };
    j["device"] = g->error.empty() ? json(g->deviceOpen ? std::string(g->device.playback.name) : "none") : json(g->error);
    j["listener"] = {r(g->lisPos.x), r(g->lisPos.y), r(g->lisPos.z)};
    j["reverb"] = {{"time", r(g->rt)}, {"enclosed", r(g->enclosure)}, {"roof", r(g->roof)}};
    j["under_water"] = g->under > 0.5f;
    j["peak_db"] = std::round(dbOf(g->masterPeak.load()));
    json buses = json::object();
    for (int i = 0; i < g->busMCount; ++i)
        buses[g->busM[i].name] = {{"volume", r(g->busM[i].target)}, {"peak_db", std::round(dbOf(g->busA[i].peak.load()))}};
    j["buses"] = buses;
    // the loudest voices, with why they sound the way they do
    std::vector<Voice*> vs;
    for (auto& v : g->voices)
        if (v->live && !v->done) vs.push_back(v.get());
    std::sort(vs.begin(), vs.end(), [](Voice* a, Voice* b) { return a->next.gain > b->next.gain; });
    json list = json::array();
    for (size_t i = 0; i < vs.size() && i < 16; ++i) {
        Voice* v = vs[i];
        json o = {{"id", v->id}, {"clip", v->name}, {"bus", g->busM[std::clamp(v->bus, 0, g->busMCount - 1)].name},
                  {"gain", std::round(v->next.gain * 1000) / 1000}};
        if (v->spatial) {
            o["distance"] = r(length(v->pos3 - g->lisPos));
            o["occlusion"] = r(v->occ);
            if (!v->next.audible) o["virtual"] = true;
            if (std::abs(v->pitchS - 1) > 0.005f) o["doppler"] = r(v->pitchS);
        }
        if (v->synth) o["rpm"] = std::round(v->next.rpm);
        list.push_back(o);
    }
    j["voices"] = list;
    return j;
}

std::string capture(float seconds, const std::string& path) {
    if (!g || !g->ready) return "audio is not running";
    if (!g->deviceOpen || !g->error.empty()) return "audio.capture needs an audio device (the mix only runs with one)";
    if (seconds <= 0 || seconds > 120) return std::format("audio.capture seconds must be 0-120, got {}", seconds);
    if (path.empty() || !path.ends_with(".wav")) return "audio.capture path must end in .wav, got '" + path + "'";
    if (g->capPending) return "audio.capture: a capture is already running (see status)";
    std::unique_lock lock(g->mu, std::try_to_lock);
    if (!lock.owns_lock()) {
        lock = std::unique_lock(g->mu); // the mixer holds it for well under a block
    }
    g->cap.assign((size_t)(seconds * kRate) * 2, 0.f);
    g->capWant = (size_t)(seconds * kRate);
    g->capHave = 0;
    g->capPath = fs::path(path).is_absolute() ? fs::path(path) : g->projectDir / path;
    g->capPending = true;
    return "";
}

} // namespace kairn::audio
