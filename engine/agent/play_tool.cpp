// MCP `play`: run the game for a while with scripted input and report what happened.
// Runs in fixed 1/60 s steps inside one main-thread call, so results are repeatable and faster than real time.
#include "agent/play_tool.h"

#include "app/engine.h"
#include "core/log.h"

#include <format>

using json = nlohmann::json;

namespace kairn {
namespace {

constexpr float kStep = 1.f / 60.f;
constexpr float kMaxSeconds = 60.f;

std::string num(float v) {
    std::string s = std::format("{:.2f}", v);
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    return s == "-0" ? "0" : s;
}

struct Segment {
    float duration;
    std::unordered_map<std::string, float> values;
};

struct Line {
    double t;
    int order; // samples before events at the same time
    std::string text;
};

std::string describe(Engine& eng, flecs::entity e) {
    const Transform& t = e.get<Transform>();
    std::string s = std::format("{} [{}, {}, {}]", e.name().c_str(), num(t.pos.x), num(t.pos.y), num(t.pos.z));
    if (e.has<Character>()) {
        CharacterState cs = eng.physics->character(e.id());
        if (!cs.exists) return s + " (character not simulated yet)";
        float sp = std::sqrt(cs.velocity.x * cs.velocity.x + cs.velocity.z * cs.velocity.z);
        s += std::format(" {} m/s{} facing {}", num(sp), cs.swimming ? " swimming"
                         : cs.grounded ? (cs.water > 0.05f ? std::format(" wading ({} m deep)", num(cs.water)) : std::string())
                                       : std::format(" airborne (vy {})", num(cs.velocity.y)),
                         num(std::fmod(eulerFromQuat(t.rot).y + 360.f, 360.f)));
    } else if (auto v = eng.physics->velocity(e.id())) {
        s += std::format(" {} m/s", num(length(*v)));
    }
    return s;
}

} // namespace

ToolResult playTool(Engine& eng, const json& args) {
    // Parse everything before touching the engine.
    std::vector<Segment> segments;
    float total = 0;
    if (args.contains("input")) {
        const json& in = args["input"];
        if (!in.is_array()) return {"'input' must be an array of segments, e.g. [{\"for\": 2, \"move_y\": 1}]", true};
        for (size_t i = 0; i < in.size(); ++i) {
            const json& seg = in[i];
            if (!seg.is_object()) return {std::format("input[{}] must be an object like {{\"for\": 1, \"move_y\": 1}}", i), true};
            Segment s{0.1f, {}};
            for (auto& [k, v] : seg.items()) {
                if (k == "for") {
                    if (!v.is_number() || v.get<float>() <= 0) return {std::format("input[{}].for must be seconds > 0", i), true};
                    s.duration = v.get<float>();
                } else if (v.is_number()) s.values[k] = v.get<float>();
                else if (v.is_boolean()) s.values[k] = v.get<bool>() ? 1.f : 0.f;
                else return {std::format("input[{}].{} must be a number (action value) or true", i, k), true};
            }
            total += s.duration;
            segments.push_back(std::move(s));
        }
    }
    bool hasRun = !(args.size() == 1 && args.contains("pause")); // `pause` alone only sets the state
    float extra = args.contains("seconds") ? args["seconds"].get<float>() : (segments.empty() ? 1.f : 0.f);
    if (extra < 0) return {"'seconds' must be >= 0", true};
    total += extra;
    if (total > kMaxSeconds) return {std::format("too long: {} s (max {} s per call)", num(total), kMaxSeconds), true};
    float sample = args.value("sample", 0.5f);
    std::vector<std::string> watch;
    if (args.contains("watch")) {
        if (!args["watch"].is_array()) return {"'watch' must be an array of entity names", true};
        for (auto& w : args["watch"])
            if (w.is_string()) watch.push_back(w.get<std::string>());
    }
    std::optional<bool> pause;
    if (args.contains("pause")) {
        if (!args["pause"].is_boolean()) return {"'pause' must be true or false", true};
        pause = args["pause"].get<bool>();
    }
    bool reset = args.value("reset", false);

    auto r = eng.mainQueue.call<ToolResult>([&]() -> ToolResult {
        if (!hasRun) {
            if (pause) eng.paused = *pause;
            return {std::format("game {} at t={}", eng.paused ? "paused" : "running", num((float)eng.clock.time))};
        }
        if (reset) eng.resetGame();

        std::vector<flecs::entity> watched;
        if (watch.empty()) {
            eng.world.ecs().each([&](flecs::entity e, const Character& c) {
                if (c.player) watched.push_back(e);
            });
        } else {
            for (auto& n : watch) {
                flecs::entity e = eng.world.find(n);
                if (!e) return {"no entity named '" + n + "' to watch (see `query`)", true};
                watched.push_back(e);
            }
        }

        std::vector<Line> lines;
        double t0 = eng.clock.time;
        uint64_t events0 = eng.eventsTotal, log0 = log::lastSeq();
        auto sampleAll = [&](double t) {
            for (flecs::entity e : watched)
                if (e.is_alive()) lines.push_back({t, 0, describe(eng, e)});
        };
        sampleAll(0);

        int steps = (int)std::lround(total / kStep);
        int sampleEvery = sample > 0 ? std::max(1, (int)std::lround(sample / kStep)) : 0;
        size_t seg = 0;
        float segEnd = segments.empty() ? 0 : segments[0].duration;
        for (int i = 0; i < steps; ++i) {
            float t = i * kStep;
            while (seg < segments.size() && t >= segEnd - 1e-4f && ++seg < segments.size()) segEnd += segments[seg].duration;
            eng.input.inject(seg < segments.size() ? segments[seg].values : std::unordered_map<std::string, float>{});
            if (i == steps - 1) eng.renderer->markMotion(eng.world); // a later `look` shows this step's motion blur
            eng.simulate(kStep);
            if (sampleEvery && (i + 1) % sampleEvery == 0 && i + 1 < steps) sampleAll((i + 1) * kStep);
        }
        eng.input.clearInjected();
        sampleAll(steps * kStep);

        // Gameplay events and script output / problems from this run.
        uint64_t newEvents = std::min<uint64_t>(eng.eventsTotal - events0, eng.events.size());
        for (size_t i = eng.events.size() - newEvents; i < eng.events.size(); ++i)
            lines.push_back({eng.events[i].time - t0, 1, eng.events[i].text});
        log::Filter f;
        f.sinceSeq = log0;
        f.limit = 40;
        for (const log::Entry& e : log::query(f)) {
            if (e.system != "script" && e.level < log::Level::Warn) continue;
            lines.push_back({(double)steps * kStep, 2,
                             std::format("[{}] {}: {}{}", log::levelTag(e.level), e.system, e.msg,
                                         e.where.empty() ? "" : " @ " + e.where)});
        }
        std::stable_sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) {
            return a.t != b.t ? a.t < b.t : a.order < b.order;
        });

        std::string out;
        for (auto& l : lines) out += std::format("t={} {}\n", num((float)l.t), l.text);
        if (pause) eng.paused = *pause;
        out += std::format("ran {} s ({} steps){}", num(steps * kStep), steps, eng.paused ? " | game paused" : "");
        if (watched.empty() && watch.empty()) out += " | no player character to watch (pass watch: [names])";
        return {out};
    }, std::chrono::seconds(30));
    if (!r) return {"engine main thread did not respond within 30 s", true};
    return *r;
}

} // namespace kairn
