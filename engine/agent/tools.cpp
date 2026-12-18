// MCP tools. Rules: terse text output, small defaults, never block the main thread
// without a timeout. Every tool body that touches engine state runs via mainQueue.
#include "agent/tools.h"

#include "agent/mcp_server.h"
#include "agent/play_tool.h"
#include "agent/world_tools.h"
#include "ai/nav.h"
#include "audio/audio.h"
#include "ui/ui.h"
#include "save/save.h"
#include "ai/senses.h"
#include "anim/ragdoll.h"
#include "combat/combat.h"
#include "game/director.h"
#include "ai/population.h"
#include "net/net.h"
#include "vehicle/vehicles.h"
#include "anim/animation.h"
#include "app/engine.h"
#include "core/log.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <sstream>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace kairn {
namespace {

constexpr auto kMainThreadTimeout = std::chrono::seconds(10);

ToolResult busy() {
    return {"engine main thread did not respond within 10 s (frame stalled?). Try `status` again shortly.", true};
}

std::string formatEntry(const log::Entry& e) {
    std::string s = std::format("#{} {:.1f}s [{}] {}: {}", e.seq, e.time, log::levelTag(e.level), e.system, e.msg);
    if (!e.where.empty()) s += " @ " + e.where;
    return s;
}

std::string base64(const std::vector<uint8_t>& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += t[v & 63];
    }
    if (i + 1 == in.size()) {
        uint32_t v = in[i] << 16;
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == in.size()) {
        uint32_t v = (in[i] << 16) | (in[i + 1] << 8);
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += '=';
    }
    return out;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// ---------------- status ----------------
ToolResult statusTool(Engine& eng) {
    auto r = eng.mainQueue.call<std::string>([&eng] {
        const auto& di = eng.device->info();
        float fps = eng.stats.frameMs > 0 ? 1000.f / eng.stats.frameMs : 0;
        std::string s = std::format("Kairn {} | project {} | frame {} | {:.1f} ms ({:.0f} fps) cpu {:.2f} ms + render prep "
                                    "{:.2f} ms, gpu {:.2f} ms | last 10 s: worst frame {:.0f} ms, {} hitch{} (>25 ms)\n",
                                    KAIRN_VERSION, eng.projectName, eng.clock.frame, eng.stats.frameMs, fps,
                                    eng.stats.cpuMs, eng.renderer->stats().prepareMs, eng.device->lastGpuMs(),
                                    std::max(eng.stats.worstMs10s, eng.stats.frameMs), eng.stats.hitches10s,
                                    eng.stats.hitches10s == 1 ? "" : "es");
        s += std::format("gpu {} ({}, ray tracing {}) | window {}x{} px{}\n", di.gpuName, di.backend,
                         di.rayTracing ? "yes" : "no", eng.stats.pixelW, eng.stats.pixelH,
                         eng.stats.minimized ? " (minimized: not drawing, gpu time is stale)" : "");
        const RenderStats& rs = eng.renderer->stats();
        const View& v = eng.renderer->lastView();
        s += std::format("render {} draws ({} calls), {} tris, {} culled + {} tiny, LODs {}/{}/{}/{}, {} shadow draws ({} "
                         "calls) | gpu memory {:.0f} MB\n",
                         rs.draws, rs.batches, rs.triangles, rs.culled, rs.tiny, rs.lodHistogram[0], rs.lodHistogram[1],
                         rs.lodHistogram[2], rs.lodHistogram[3], rs.shadowDraws, rs.shadowBatches,
                         eng.device->allocatedBytes() / 1048576.0);
        {
            auto st = eng.renderer->settingsJson();
            s += std::format("quality {}{}\n", eng.renderer->upscalerStatus(),
                             st["view"] != "lit" ? " | window view " + st["view"].get<std::string>() : "");
            s += eng.renderer->giStatus() + "\n";
            s += eng.renderer->reflStatus() + "\n";
            s += eng.renderer->weatherStatus(eng.world.env) + "\n";
            if (std::string w = eng.renderer->waterStatus(); !w.empty()) s += w + "\n";
            s += audio::status() + "\n";
            if (std::string u = ui::status(); !u.empty()) s += u + "\n";
            if (std::string sv = save::status(); !sv.empty()) s += sv + "\n";
            if (const auto& rs = ragdoll::stats(); rs.active || rs.plans)
                s += std::format("ragdoll {} limp ({} bodies), {} getting up, {} body plans | {:.2f} ms\n", rs.active,
                                 rs.bodies, rs.rising, rs.plans, rs.ms);
            if (const auto& cs = combat::stats(); cs.armed || cs.withHealth || cs.shots)
                s += std::format("combat {} armed, {} with health ({} dead), {} shots fired, {} effects, {} noises | {:.2f} ms\n",
                                 cs.armed, cs.withHealth, cs.dead, cs.shots, cs.effects, senses::count(), cs.ms);
            if (std::string d = director::status(); !d.empty()) s += d + "\n";
        }
        {
            const Environment& env = eng.world.env;
            float el, az;
            env.solarAngles(el, az);
            int hh = (int)env.time, mm = (int)((env.time - hh) * 60);
            s += std::format("sky {:02}:{:02}{} | sun elevation {:.1f}, azimuth {:.0f}{} | light {}{} | exposure {}\n", hh, mm,
                             env.timeScale != 0 ? std::format(" (x{:g})", env.timeScale) : "", el, az,
                             env.sunPinned ? " (pinned)" : "", rs.mainLight == 0 ? "sun" : "moon",
                             rs.shadows ? std::format(", shadows to {:g} m", env.shadowDistance) : ", no shadows",
                             env.autoExposure ? std::format("auto{:+g}", env.exposure)
                                              : std::format("EV100 {:g}{:+g}", env.ev100, env.exposure));
        }
        s += std::format("camera '{}' at [{:.2f}, {:.2f}, {:.2f}] | assets {}\n", v.camera, v.pos.x, v.pos.y, v.pos.z,
                         eng.assets->summary());
        s += std::format("world {} entities | scene {} | script {} | shaders {}\n", eng.world.entityCount(),
                         eng.scene.status(), eng.scripts->status(), eng.renderer->shaderStatus());
        PhysicsStats ps = eng.physics->stats();
        if (eng.streaming.active(eng.world)) s += "streaming " + eng.streaming.status(eng.world) + "\n";
        if (eng.world.terrainDesc || eng.world.terrain)
            s += std::format("terrain {} | {} patches drawn ({:.0f}k tris) | collision {} tiles\n", eng.terrainStatus,
                             rs.terrainPatches, rs.terrainTriangles / 1000.0, ps.terrainTiles);
        if (!eng.roadStatus.empty()) s += std::format("roads {} ({} mesh pieces)\n", eng.roadStatus, eng.roadPieces);
        if (eng.editor && eng.editor->active()) s += eng.editor->statusLine() + " (the person is editing by hand)\n";
        s += std::format("game {} | physics {} bodies ({} dynamic, {} awake), {} character{}{}{}, {:.2f} ms | camera {} | "
                         "input mouse {}{}\n",
                         eng.paused ? "paused" : "running", ps.bodies, ps.dynamic, ps.awake, ps.characters,
                         ps.characters == 1 ? "" : "s",
                         ps.vehicles ? std::format(", {} vehicle{}", ps.vehicles, ps.vehicles == 1 ? "" : "s") : "",
                         ps.inWater || ps.swimming ? std::format(" ({} in water, {} swimming)", ps.inWater, ps.swimming) : "",
                         ps.ms, eng.game.cameraStatus(eng.world),
                         eng.mouseCaptured ? "captured" : "free", eng.input.gamepadConnected() ? ", gamepad" : "");
        if (const nav::Stats& ns = nav::stats(); ns.tiles || ns.agents) {
            std::string bs = eng.scripts->brainStatus();
            s += std::format("ai {}navmesh {} tiles ({} building, {}k polys, {:.0f} ms/tile) | {} agents, {} walking, "
                             "{} stuck, {:.2f} ms\n",
                             bs.empty() ? "" : bs + " | ", ns.tiles, ns.building, ns.polys / 1000.0, ns.buildMs,
                             ns.agents, ns.moving, ns.stuck, ns.ms);
            if (const population::Stats& ps = population::stats(); (ps.target || ps.alive) && !eng.world.netClient)
                s.insert(s.size() - 1,
                         std::format(" | population {}/{} ({} full, {} simplified{}), {:.2f} ms", ps.alive, ps.target,
                                     ps.full, ps.simplified,
                                     ps.virtualOut + ps.indoors
                                         ? std::format("; {} virtual outdoors, {} indoors", ps.virtualOut, ps.indoors)
                                         : std::string(),
                                     ps.ms));
        }
        s += net::status();
        if (const vehicles::TrafficStats& ts = vehicles::trafficStats(); (ts.target || ts.cars) && !eng.world.netClient)
            s += std::format("traffic {}/{} cars ({} full, {} simplified; {} virtual), {} waiting at junctions, {:.2f} ms | "
                             "lanes {} ({:.1f} km of road), {} junctions\n",
                             ts.cars, ts.target, ts.full, ts.simplified, ts.virtualCars, ts.waiting, ts.ms, ts.lanes,
                             ts.laneKm, ts.junctions);
        if (uint32_t n = vehicles::pursuitCount())
            s += std::format("pursuit {} car{} chasing\n", n, n == 1 ? "" : "s");
        if (const AnimationStats& as = animation::stats(); as.animated)
            s += std::format("animation {} animated entit{} ({} joints, {} IK chains), {:.2f} ms\n", as.animated,
                             as.animated == 1 ? "y" : "ies", as.joints, as.ik, as.ms);

        log::Filter f;
        f.minLevel = log::Level::Warn;
        f.sinceSeq = eng.statusSeq;
        f.limit = 8;
        auto entries = log::query(f);
        eng.statusSeq = log::lastSeq();
        if (entries.empty()) {
            s += "no new warnings or errors";
        } else {
            size_t errors = std::count_if(entries.begin(), entries.end(),
                                          [](auto& e) { return e.level == log::Level::Error; });
            s += std::format("new since last status: {} error(s), {} warning(s){}\n", errors, entries.size() - errors,
                             entries.size() == f.limit ? " (showing newest 8; use logs for more)" : "");
            for (auto& e : entries) s += "  " + formatEntry(e) + "\n";
        }
        return s;
    }, kMainThreadTimeout);
    return r ? ToolResult{*r} : busy();
}

// ---------------- look ----------------
ToolResult lookTool(Engine& eng, const json& args) {
    int w = std::clamp(args.value("width", 768), 64, 2048);
    int defaultH = eng.stats.pixelW ? (int)((float)w * eng.stats.pixelH / eng.stats.pixelW) : w * 9 / 16;
    int h = std::clamp(args.value("height", defaultH), 64, 2048);
    int quality = std::clamp(args.value("quality", 80), 30, 95);

    std::optional<DebugView> view;
    if (args.contains("view")) {
        view = args["view"].is_string() ? parseDebugView(args["view"].get<std::string>()) : std::nullopt;
        if (!view) {
            std::string valid;
            for (int i = 0; i < (int)DebugView::Count; ++i) valid += std::string(i ? ", " : "") + debugViewName((DebugView)i);
            return {"'view' must be one of: " + valid, true};
        }
    }
    CaptureCamera cam;
    bool hasCam = false;
    if (args.contains("camera")) {
        const json& c = args["camera"];
        auto vec = [&](const char* k, std::optional<float3>& out) -> std::string {
            if (!c.contains(k)) return "";
            const json& v = c[k];
            if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
                return std::format("camera.{} must be [x, y, z], got {}", k, v.dump());
            out = float3{v[0].get<float>(), v[1].get<float>(), v[2].get<float>()};
            return "";
        };
        if (!c.is_object()) return {"'camera' must be an object {pos, rot | target, fov}", true};
        for (auto& [k, v] : c.items())
            if (k != "pos" && k != "rot" && k != "target" && k != "fov" && k != "focus" && k != "aperture")
                return {"unknown camera field '" + k + "' (valid: pos, rot, target, fov, focus, aperture)", true};
        for (auto [k, out] : {std::pair{"pos", &cam.pos}, {"rot", &cam.rot}, {"target", &cam.target}})
            if (std::string e = vec(k, *out); !e.empty()) return {e, true};
        if (cam.rot && cam.target) return {"give camera.rot or camera.target, not both", true};
        if (c.contains("fov")) {
            if (!c["fov"].is_number()) return {"camera.fov must be a number (degrees)", true};
            cam.fov = c["fov"].get<float>();
        }
        for (auto [k, out] : {std::pair{"focus", &cam.focus}, {"aperture", &cam.aperture}})
            if (c.contains(k)) {
                if (!c[k].is_number() || c[k].get<float>() < 0)
                    return {std::format("camera.{} must be a number >= 0 ({})", k,
                                        std::string(k) == "focus" ? "metres, 0 = autofocus" : "f-number, 0 = none"), true};
                *out = c[k].get<float>();
            }
        hasCam = true;
    }

    // A cutscene's camera at one or more times (a storyboard: the frames tiled left to right, top to bottom).
    std::vector<float> times;
    std::string cutsceneName;
    int cols = 0;
    if (args.contains("cutscene")) {
        const json& c = args["cutscene"];
        if (hasCam) return {"give camera or cutscene, not both", true};
        if (!c.is_object() || !c.contains("name") || !c["name"].is_string())
            return {"'cutscene' must be {name, at: seconds | [seconds...], cols?}", true};
        cutsceneName = c["name"].get<std::string>();
        const json& at = c.contains("at") ? c["at"] : json(0);
        if (at.is_number()) times.push_back(at.get<float>());
        else if (at.is_array() && !at.empty() && at.size() <= 16 && std::all_of(at.begin(), at.end(), [](const json& v) { return v.is_number(); }))
            for (const json& v : at) times.push_back(v.get<float>());
        else return {"cutscene.at must be seconds or a list of 1-16 times", true};
        cols = std::clamp(c.value("cols", std::min((int)times.size(), 4)), 1, 16);
    }
    std::vector<CaptureCamera> shots;
    for (float t : times) {
        auto pose = eng.mainQueue.call<std::pair<std::string, director::Pose>>([&eng, cutsceneName, t] {
            std::pair<std::string, director::Pose> r;
            r.first = director::preview(eng.world, cutsceneName, t, r.second);
            return r;
        }, kMainThreadTimeout);
        if (!pose) return busy();
        if (!pose->first.empty()) return {pose->first, true};
        CaptureCamera cc;
        cc.pos = pose->second.pos;
        cc.rot = eulerFromQuat(pose->second.rot);
        cc.fov = pose->second.fov;
        cc.focus = pose->second.focus;
        cc.aperture = pose->second.aperture;
        shots.push_back(cc);
    }
    if (shots.size() == 1) cam = shots[0], hasCam = true;

    bool profile = args.value("profile", false);
    bool withUi = args.value("ui", true);
    if (shots.size() > 1) { // storyboard
        int rows = ((int)shots.size() + cols - 1) / cols;
        int tw = std::max(64, w / cols), th = std::max(36, tw * h / w);
        std::vector<uint8_t> sheet((size_t)tw * cols * th * rows * 3, 24);
        for (size_t i = 0; i < shots.size(); ++i) {
            CaptureCamera cc = shots[i];
            auto rgb = eng.mainQueue.call<std::vector<uint8_t>>([&eng, tw, th, cc, view] {
                std::vector<uint8_t> px;
                if (!eng.renderer->capture(eng.world, (float)eng.clock.time, (uint32_t)tw, (uint32_t)th, px, &cc, view,
                                           false, nullptr))
                    px.clear();
                return px;
            }, kMainThreadTimeout);
            if (!rgb) return busy();
            if (rgb->size() != (size_t)tw * th * 3) return {"capture failed (see logs)", true};
            int ox = (int)(i % cols) * tw, oy = (int)(i / cols) * th;
            for (int y = 0; y < th; ++y)
                std::memcpy(&sheet[(((size_t)(oy + y) * tw * cols) + ox) * 3], &(*rgb)[(size_t)y * tw * 3], (size_t)tw * 3);
            // A thin dark line between frames.
            for (int y = 0; y < th; ++y) std::memset(&sheet[(((size_t)(oy + y) * tw * cols) + ox) * 3], 0, 3);
            std::memset(&sheet[((size_t)oy * tw * cols + ox) * 3], 0, (size_t)tw * 3);
        }
        std::vector<uint8_t> jpg;
        stbi_write_jpg_to_func(
            [](void* ctx, void* data, int size) {
                auto* v = (std::vector<uint8_t>*)ctx;
                v->insert(v->end(), (uint8_t*)data, (uint8_t*)data + size);
            },
            &jpg, tw * cols, th * rows, 3, sheet.data(), quality);
        ToolResult out;
        out.imageBase64 = base64(jpg);
        std::string list;
        for (size_t i = 0; i < times.size(); ++i) list += std::format("{}{:g}", i ? ", " : "", times[i]);
        out.text = std::format("storyboard {} at {} s ({} x {}, frames left to right, top to bottom; camera only: actors "
                               "and fades are as they are now)",
                               cutsceneName, list, cols, rows);
        return out;
    }
    struct Shot { bool ok; std::vector<uint8_t> rgb; uint64_t frame; float gpuMs = 0; std::string profile; };
    auto r = eng.mainQueue.call<Shot>([&eng, w, h, cam, hasCam, view, profile, withUi] {
        Shot s{false, {}, eng.clock.frame};
        s.ok = eng.renderer->capture(eng.world, (float)eng.clock.time, (uint32_t)w, (uint32_t)h, s.rgb,
                                     hasCam ? &cam : nullptr, view, profile, withUi ? ui::frame() : nullptr);
        s.gpuMs = eng.renderer->lastCaptureGpuMs();
        if (profile) {
            const RenderStats& rs = eng.renderer->lastCaptureStats();
            s.profile = "\ngpu passes:";
            for (auto& [name, ms] : eng.renderer->lastCaptureProfile()) s.profile += std::format(" {} {:.2f}", name, ms);
            s.profile += std::format(" ms\nscene {} draws ({} calls), {:.2f}M tris; shadows {} draws ({} calls); "
                                     "terrain {} patches",
                                     rs.draws, rs.batches, rs.triangles / 1e6, rs.shadowDraws, rs.shadowBatches,
                                     rs.terrainPatches);
        }
        return s;
    }, kMainThreadTimeout);
    if (!r) return busy();
    if (!r->ok) return {"capture failed (see logs)", true};

    std::vector<uint8_t> jpg;
    stbi_write_jpg_to_func(
        [](void* ctx, void* data, int size) {
            auto* v = (std::vector<uint8_t>*)ctx;
            v->insert(v->end(), (uint8_t*)data, (uint8_t*)data + size);
        },
        &jpg, w, h, 3, r->rgb.data(), quality);
    ToolResult out;
    out.imageBase64 = base64(jpg);
    out.text = std::format("{}x{} frame {} gpu {:.1f} ms{}{}", w, h, r->frame, r->gpuMs,
                           view ? std::string(" view ") + debugViewName(*view) : "", r->profile);
    return out;
}

// ---------------- logs ----------------
ToolResult logsTool(const json& args) {
    log::Filter f;
    f.minLevel = log::parseLevel(args.value("level", "info"), log::Level::Info);
    f.sinceSeq = args.value("since", (uint64_t)0);
    f.contains = args.value("grep", "");
    f.limit = (size_t)std::clamp(args.value("limit", 30), 1, 200);
    auto entries = log::query(f);
    if (entries.empty()) return {"no matching log entries (latest #" + std::to_string(log::lastSeq()) + ")"};
    std::string s;
    for (auto& e : entries) s += formatEntry(e) + "\n";
    return {s};
}

// ---------------- run ----------------
ToolResult runTool(Engine& eng, const json& args) {
    std::string code = args.value("code", "");
    if (code.empty()) return {"missing `code`", true};
    auto r = eng.mainQueue.call<ScriptHost::RunResult>([&eng, code] { return eng.scripts->run(code); },
                                                        kMainThreadTimeout);
    if (!r) return busy();
    return {r->output, !r->ok};
}

// ---------------- docs ----------------
ToolResult docsTool(Engine& eng, const json& args) {
    fs::path dir = eng.engineRoot / "docs";
    std::vector<fs::path> files;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == ".md") files.push_back(e.path());
    std::sort(files.begin(), files.end());

    std::string query = lower(args.value("query", ""));
    if (query.empty()) {
        std::string s = "topics (call docs with query=<topic> for the whole page, or keywords to search):\n";
        for (auto& f : files) {
            std::string text = readFile(f);
            std::string first = text.substr(0, text.find('\n'));
            if (first.rfind("# ", 0) == 0) first = first.substr(2);
            s += "  " + f.stem().string() + " — " + first + "\n";
        }
        return {s};
    }
    for (auto& f : files)
        if (lower(f.stem().string()) == query) return {readFile(f)};

    // Keyword search over "## " sections; every word must match.
    std::vector<std::string> words;
    std::istringstream ws(query);
    for (std::string w; ws >> w;) words.push_back(w);
    std::string out;
    int hits = 0;
    for (auto& f : files) {
        std::string text = readFile(f);
        size_t pos = 0;
        while (pos < text.size() && hits < 4) {
            size_t next = text.find("\n## ", pos + 1);
            std::string section = text.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
            std::string ls = lower(section);
            if (std::all_of(words.begin(), words.end(), [&](auto& w) { return ls.find(w) != std::string::npos; })) {
                out += "[" + f.stem().string() + "]\n" + section + "\n\n";
                ++hits;
            }
            if (next == std::string::npos) break;
            pos = next + 1;
        }
    }
    if (out.empty()) return {"no docs match '" + query + "'. Call docs with no query to list topics."};
    return {out};
}

} // namespace

std::string agentInstructions() {
    return "Kairn engine, live. Files are the source of truth. `query` finds entities; `edit` changes them and saves "
           "the scene file (undo: true reverts). Edit .luau scripts and shaders/*.slang with your file tools; the engine "
           "hot-reloads them. `look` shows the frame (any camera, debug views), `status` reports results and new errors, "
           "`run` executes live Luau, `logs` gives detail, `play` test-plays with scripted input. Open worlds: terrain and "
           "streaming cells (docs 'world'); edit writes an entity's cell file. Read `docs` (topic 'scripting') before "
           "writing engine Luau.";
}

void registerTools(McpServer& s, Engine& eng) {
    s.addTool({"status",
               "Engine summary: frame timing, GPU, entity count, script/shader state, and warnings/errors that are new "
               "since the previous status call.",
               {{"type", "object"}, {"properties", json::object()}},
               [&eng](const json&) { return statusTool(eng); }});

    s.addTool({"look",
               "Render the scene off-screen and return a JPEG. Defaults: width 768, height from window aspect, the "
               "scene camera, lit view. `camera` overrides the viewpoint for this shot only.",
               {{"type", "object"},
                {"properties",
                 {{"width", {{"type", "integer"}, {"description", "64-2048, default 768"}}},
                  {"height", {{"type", "integer"}, {"description", "64-2048, default matches window aspect"}}},
                  {"quality", {{"type", "integer"}, {"description", "JPEG quality 30-95, default 80"}}},
                  {"camera", {{"type", "object"},
                              {"description", "{pos [x,y,z], rot [pitch,yaw,roll] or target [x,y,z], fov degrees}"}}},
                  {"ui", {{"type", "boolean"}, {"description", "draw the game UI (HUD, menus) over the shot, default true"}}},
                  {"cutscene", {{"type", "object"},
                                {"description", "{name, at: seconds | [seconds...], cols}: the camera of "
                                                "cutscenes/<name>.json at those times without playing it; several "
                                                "times tile into one storyboard image"}}},
                  {"profile", {{"type", "boolean"},
                               {"description", "add GPU time per render pass (sky, shadows, scene, upscale, exposure, "
                                               "bloom, tonemap) and draw counts"}}},
                  {"view", {{"type", "string"},
                            {"enum", {"lit", "albedo", "normals", "material", "lighting", "shadows", "lod", "wireframe"}},
                            {"description", "debug view; material = R roughness G metallic B occlusion; shadows tints "
                                            "cascades red/green/blue/yellow"}}}}}},
               [&eng](const json& a) { return lookTool(eng, a); }});

    s.addTool({"query",
               "Find entities. No args: every entity as 'name source what [pos]'. One exact name: its full props. "
               "env=true: the environment.",
               {{"type", "object"},
                {"properties",
                 {{"name", {{"type", "string"}, {"description", "name or glob, e.g. lamp_*"}}},
                  {"near", {{"type", "array"}, {"items", {{"type", "number"}}},
                            {"description", "[x, y, z, radius]: within radius meters, nearest first"}}},
                  {"has", {{"type", "string"}, {"enum", {"model", "primitive", "camera", "material"}}}},
                  {"limit", {{"type", "integer"}, {"description", "default 50"}}},
                  {"env", {{"type", "boolean"}}}}}},
               [&eng](const json& a) { return queryTool(eng, a); }});

    s.addTool({"edit",
               "Change entities, env, terrain or streaming atomically (all ops or none). Saves to the scene file or the "
               "entity's cell file and reloads; script-spawned entities change live only. props use the scene format "
               "(docs scene, docs world); set merges (null removes a field). undo=true reverts the last edit, redo=true "
               "re-applies it. The in-engine editor (Tab) shares this undo history.",
               {{"type", "object"},
                {"properties",
                 {{"ops", {{"type", "array"},
                           {"items", {{"type", "object"}}},
                           {"description", "[{op: set|spawn|destroy|copy|env|terrain|roads|streaming, name, props, as (copy: new name), "
                                            "cell (true = cell at props.pos, or [cx, cz])}]"}}},
                  {"live", {{"type", "boolean"}, {"description", "change the running world only, don't save"}}},
                  {"undo", {{"type", "boolean"}}},
                  {"redo", {{"type", "boolean"}}}}}},
               [&eng](const json& a) { return editTool(eng, a); }});

    s.addTool({"play",
               "Run the game in fixed 1/60 s steps with scripted input; returns a timeline (player position/speed "
               "every `sample` s, jumps, landings, impacts, script output). Actions: move_x move_y (-1..1, relative to "
               "the camera), look_x look_y (deg/s), jump sprint crouch interact camera aim fire reload next_weapon prev_weapon "
               "weapon_1..9, or any action a script binds. No args: run 1 s.",
               {{"type", "object"},
                {"properties",
                 {{"input", {{"type", "array"},
                             {"items", {{"type", "object"}}},
                             {"description", "segments in order: [{for: seconds (default 0.1), <action>: value}], e.g. "
                                             "[{for: 2, move_y: 1}, {jump: 1}, {for: 1, move_x: 1, sprint: 1}]"}}},
                  {"seconds", {{"type", "number"}, {"description", "extra time with no input after the segments"}}},
                  {"watch", {{"type", "array"}, {"items", {{"type", "string"}}},
                             {"description", "entities to sample (default: player characters)"}}},
                  {"sample", {{"type", "number"}, {"description", "seconds between samples, default 0.5, 0 = start/end"}}},
                  {"reset", {{"type", "boolean"}, {"description", "restart first: scene re-applied, script-spawned "
                                                                  "entities removed, main script reloaded"}}},
                  {"look", {{"type", "boolean"}, {"description", "append a screenshot of the end state"}}},
                  {"pause", {{"type", "boolean"}, {"description", "pause/resume real-time play (alone: just set it)"}}}}}},
               [&eng](const json& a) {
                   ToolResult r = playTool(eng, a);
                   if (!r.isError && a.value("look", false)) {
                       ToolResult shot = lookTool(eng, json::object());
                       r.imageBase64 = shot.imageBase64;
                   }
                   return r;
               }});

    s.addTool({"logs",
               "Engine log lines, newest last: '#seq time [level] system: message @ file:line'.",
               {{"type", "object"},
                {"properties",
                 {{"level", {{"type", "string"}, {"enum", {"trace", "info", "warn", "error"}},
                             {"description", "minimum level, default info"}}},
                  {"since", {{"type", "integer"}, {"description", "only entries after this #seq"}}},
                  {"grep", {{"type", "string"}, {"description", "case-insensitive substring filter"}}},
                  {"limit", {{"type", "integer"}, {"description", "newest N, default 30"}}}}}},
               [](const json& a) { return logsTool(a); }});

    s.addTool({"run",
               "Execute Luau in the running engine (2 s budget). Returns printed output and return values. A bare "
               "expression returns its value, e.g. world.list().",
               {{"type", "object"},
                {"properties", {{"code", {{"type", "string"}, {"description", "Luau source"}}}}},
                {"required", {"code"}}},
               [&eng](const json& a) { return runTool(eng, a); }});

    s.addTool({"docs",
               "Engine documentation. No query: list topics. query=<topic>: whole page. Otherwise keyword search.",
               {{"type", "object"}, {"properties", {{"query", {{"type", "string"}}}}}},
               [&eng](const json& a) { return docsTool(eng, a); }});
}

} // namespace kairn
