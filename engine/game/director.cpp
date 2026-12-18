#include "game/director.h"

#include "ai/nav.h"
#include "audio/audio.h"
#include "core/log.h"
#include "game/gameplay.h"
#include "input/input.h"
#include "physics/physics.h"
#include "ui/ui.h"
#include "world/props.h"
#include "world/world.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>

namespace kairn::director {
namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

// ---------------- math ----------------

float smooth(float k) {
    k = std::clamp(k, 0.f, 1.f);
    return k * k * (3 - 2 * k);
}

enum class Ease { Linear, In, Out, InOut };

float ease(Ease e, float u) {
    u = std::clamp(u, 0.f, 1.f);
    switch (e) {
    case Ease::Linear: return u;
    case Ease::In: return u * u;
    case Ease::Out: return 1 - (1 - u) * (1 - u);
    case Ease::InOut: return smooth(u);
    }
    return u;
}

float3 lerp3(float3 a, float3 b, float k) { return a + (b - a) * k; }

quat nlerp(quat a, quat b, float k) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) b = {-b.x, -b.y, -b.z, -b.w};
    return normalize(quat{a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, a.z + (b.z - a.z) * k, a.w + (b.w - a.w) * k});
}

Pose mix(const Pose& a, const Pose& b, float k) {
    Pose p{lerp3(a.pos, b.pos, k), nlerp(a.rot, b.rot, k), a.fov + (b.fov - a.fov) * k};
    // Focus eases between distances (autofocus, 0, can't be eased: the new one takes over halfway). The aperture
    // eases as its opening (1 / f-number), so "none" (0) opens or closes smoothly.
    if (a.focus > 0 && b.focus > 0) p.focus = std::exp(std::log(a.focus) + (std::log(b.focus) - std::log(a.focus)) * k);
    else p.focus = k < 0.5f ? a.focus : b.focus;
    float oa = a.aperture > 0 ? 1 / a.aperture : 0, ob = b.aperture > 0 ? 1 / b.aperture : 0, o = oa + (ob - oa) * k;
    p.aperture = o > 1e-4f ? 1 / o : 0;
    return p;
}

quat lookRot(float3 d, float roll) {
    float l = length(d);
    if (l < 1e-5f) return quatFromEuler({0, 0, roll});
    d = d * (1.f / l);
    float pitch = std::asin(std::clamp(d.y, -1.f, 1.f)) * kRadToDeg;
    float yaw = std::atan2(-d.x, -d.z) * kRadToDeg; // yaw 0 looks down -Z
    return quatFromEuler({pitch, yaw, roll});
}

// A place and a heading that positions in a file are relative to (the cutscene's anchor, a tracked entity).
struct Frame {
    float3 origin;
    float yaw = 0;
    float3 point(float3 p) const { return origin + quatFromEuler({0, yaw, 0}).rotate(p); }
    float3 dir(float3 d) const { return quatFromEuler({0, yaw, 0}).rotate(d); }
};

Frame frameOf(flecs::entity e) {
    if (!e || !e.has<Transform>()) return {};
    const Transform& t = e.get<Transform>();
    return {t.pos, eulerFromQuat(t.rot).y};
}

// A point, or a Catmull-Rom spline through points travelled at an even speed.
struct Path {
    std::vector<float3> pts;
    std::vector<float> param, dist; // arc-length table: spline parameter -> distance along

    bool empty() const { return pts.empty(); }

    float3 eval(float s) const {
        int n = (int)pts.size();
        if (n == 1) return pts[0];
        int i = std::clamp((int)std::floor(s), 0, n - 2);
        float t = std::clamp(s - i, 0.f, 1.f);
        float3 p0 = pts[std::max(i - 1, 0)], p1 = pts[i], p2 = pts[i + 1], p3 = pts[std::min(i + 2, n - 1)];
        float t2 = t * t, t3 = t2 * t;
        return (p1 * 2.f + (p2 - p0) * t + (p0 * 2.f - p1 * 5.f + p2 * 4.f - p3) * t2 + (-p0 + p1 * 3.f - p2 * 3.f + p3) * t3) *
               0.5f;
    }
    void build() {
        param.clear(), dist.clear();
        if (pts.size() < 2) return;
        const int steps = 24;
        float total = 0;
        float3 prev = pts[0];
        param.push_back(0), dist.push_back(0);
        for (int i = 0; i + 1 < (int)pts.size(); ++i)
            for (int k = 1; k <= steps; ++k) {
                float s = i + (float)k / steps;
                float3 p = eval(s);
                total += length(p - prev);
                prev = p;
                param.push_back(s), dist.push_back(total);
            }
    }
    float paramAt(float u) const {
        if (dist.empty() || dist.back() <= 0) return u * (float)(pts.size() - 1);
        float want = std::clamp(u, 0.f, 1.f) * dist.back();
        auto it = std::lower_bound(dist.begin(), dist.end(), want);
        size_t j = std::clamp<size_t>(it - dist.begin(), 1, dist.size() - 1);
        float span = dist[j] - dist[j - 1];
        float k = span > 0 ? (want - dist[j - 1]) / span : 0;
        return param[j - 1] + (param[j] - param[j - 1]) * k;
    }
    float3 at(float u) const { return pts.size() == 1 ? pts[0] : eval(paramAt(u)); }
    float3 direction(float u) const {
        if (pts.size() < 2) return {0, 0, -1};
        float a = std::clamp(u - 0.01f, 0.f, 1.f), b = std::clamp(u + 0.01f, 0.f, 1.f);
        float3 d = at(b) - at(a);
        return length(d) > 1e-5f ? d : pts.back() - pts.front();
    }
};

// ---------------- parsing ----------------

bool isVec3(const json& v) {
    return v.is_array() && v.size() == 3 && v[0].is_number() && v[1].is_number() && v[2].is_number();
}
float3 vec3(const json& v) { return {v[0].get<float>(), v[1].get<float>(), v[2].get<float>()}; }

std::string parsePath(const json& v, const std::string& where, Path& out) {
    out.pts.clear();
    if (isVec3(v)) out.pts.push_back(vec3(v));
    else if (v.is_array() && !v.empty() && std::all_of(v.begin(), v.end(), isVec3))
        for (const json& p : v) out.pts.push_back(vec3(p));
    else return std::format("{} must be [x, y, z] or a list of them (a path), got {}", where, v.dump());
    out.build();
    return "";
}

std::string validKeys(const json& j, std::initializer_list<const char*> keys, const std::string& where) {
    for (auto& [k, v] : j.items())
        if (std::find_if(keys.begin(), keys.end(), [&](const char* s) { return k == s; }) == keys.end()) {
            std::string list;
            for (const char* s : keys) list += std::string(list.empty() ? "" : ", ") + s;
            return std::format("{}: unknown field '{}' (valid: {})", where, k, list);
        }
    return "";
}

struct Shot {
    float at = 0, dur = 0, blend = 0, shake = 0, roll = 0;
    Ease ease = Ease::InOut;
    Path pos;
    std::string track; // positions are relative to this entity (live)
    Path target;
    std::string lookAt;
    std::optional<float3> lookOffset;
    bool hasRot = false;
    float3 rotA, rotB;
    float fovA = 0, fovB = 0; // 0: the camera's own
    float focusA = -1, focusB = -1; // m; -1: the camera's own
    std::string focusOn;            // entity to keep in focus (its aim point)
    float apertureA = -1, apertureB = -1; // f-number; -1: the camera's own
};

std::string parseShot(const json& j, const std::string& where, Shot& s) {
    if (!j.is_object()) return where + " must be an object {at, pos, target | look_at | rot, fov, ...}";
    if (auto e = validKeys(j,
                           {"at", "for", "pos", "target", "look_at", "look_offset", "rot", "fov", "roll", "ease", "blend",
                            "shake", "track", "note", "focus", "aperture"},
                           where);
        !e.empty())
        return e;
    auto num = [&](const char* k, float& out) -> std::string {
        if (!j.contains(k)) return "";
        if (!j[k].is_number()) return std::format("{}.{} must be a number, got {}", where, k, j[k].dump());
        out = j[k].get<float>();
        return "";
    };
    for (auto [k, out] : {std::pair{"at", &s.at}, {"for", &s.dur}, {"blend", &s.blend}, {"shake", &s.shake},
                          {"roll", &s.roll}})
        if (auto e = num(k, *out); !e.empty()) return e;
    if (!j.contains("pos")) return where + ": needs pos ([x, y, z] or a path of points)";
    if (auto e = parsePath(j["pos"], where + ".pos", s.pos); !e.empty()) return e;
    int aims = j.contains("target") + j.contains("look_at") + j.contains("rot");
    if (aims > 1) return where + ": give one of target, look_at or rot";
    if (j.contains("target"))
        if (auto e = parsePath(j["target"], where + ".target", s.target); !e.empty()) return e;
    if (j.contains("look_at")) {
        if (!j["look_at"].is_string()) return where + ".look_at must be an entity name";
        s.lookAt = j["look_at"].get<std::string>();
    }
    if (j.contains("look_offset")) {
        if (!isVec3(j["look_offset"])) return where + ".look_offset must be [x, y, z]";
        s.lookOffset = vec3(j["look_offset"]);
    }
    if (j.contains("rot")) {
        const json& r = j["rot"];
        if (isVec3(r)) s.rotA = s.rotB = vec3(r);
        else if (r.is_array() && r.size() == 2 && isVec3(r[0]) && isVec3(r[1])) s.rotA = vec3(r[0]), s.rotB = vec3(r[1]);
        else return std::format("{}.rot must be [pitch, yaw, roll] or [[from], [to]], got {}", where, r.dump());
        s.hasRot = true;
    }
    if (aims == 0 && s.pos.pts.size() < 2)
        return where + ": a fixed camera needs target, look_at or rot (only a path can look along itself)";
    if (j.contains("fov")) {
        const json& f = j["fov"];
        if (f.is_number()) s.fovA = s.fovB = f.get<float>();
        else if (f.is_array() && f.size() == 2 && f[0].is_number() && f[1].is_number())
            s.fovA = f[0].get<float>(), s.fovB = f[1].get<float>();
        else return std::format("{}.fov must be degrees or [from, to], got {}", where, f.dump());
        if (s.fovA <= 1 || s.fovB <= 1 || s.fovA > 170 || s.fovB > 170) return where + ".fov must be 1-170 degrees";
    }
    if (j.contains("focus")) {
        const json& f = j["focus"];
        if (f.is_string()) s.focusOn = f.get<std::string>();
        else if (f.is_number()) s.focusA = s.focusB = f.get<float>();
        else if (f.is_array() && f.size() == 2 && f[0].is_number() && f[1].is_number())
            s.focusA = f[0].get<float>(), s.focusB = f[1].get<float>();
        else
            return std::format("{}.focus must be metres, [from, to], 0 (autofocus) or an entity name to keep in focus, got {}",
                               where, f.dump());
        if (s.focusOn.empty() && (s.focusA < 0 || s.focusB < 0)) return where + ".focus must be 0 (autofocus) or more metres";
        if (s.focusOn.empty() && (s.focusA == 0) != (s.focusB == 0)) return where + ".focus can't ease to or from 0 (autofocus)";
    }
    if (j.contains("aperture")) {
        const json& a = j["aperture"];
        if (a.is_number()) s.apertureA = s.apertureB = a.get<float>();
        else if (a.is_array() && a.size() == 2 && a[0].is_number() && a[1].is_number())
            s.apertureA = a[0].get<float>(), s.apertureB = a[1].get<float>();
        else return std::format("{}.aperture must be an f-number or [from, to], got {}", where, a.dump());
        for (float v : {s.apertureA, s.apertureB})
            if (v != 0 && (v < 0.7f || v > 64))
                return std::format("{}.aperture is an f-number: 0.7-64 (1.4 shallow, 8 deep), or 0 for none; got {}", where, v);
    }
    if (j.contains("ease")) {
        std::string e = j["ease"].is_string() ? j["ease"].get<std::string>() : "";
        if (e == "linear") s.ease = Ease::Linear;
        else if (e == "in") s.ease = Ease::In;
        else if (e == "out") s.ease = Ease::Out;
        else if (e == "in_out") s.ease = Ease::InOut;
        else return std::format("{}.ease must be linear, in, out or in_out, got {}", where, j["ease"].dump());
    }
    if (j.contains("track")) {
        if (!j["track"].is_string()) return where + ".track must be an entity name";
        s.track = j["track"].get<std::string>();
    }
    return "";
}

// What a camera looks at on an entity: the head of a character, the middle of a car.
float3 aimPoint(flecs::entity e, const std::optional<float3>& offset) {
    float3 p = e.get<Transform>().pos;
    if (offset) return p + *offset;
    if (e.has<Character>()) return p + float3{0, e.has<Ragdolled>() ? 0.3f : 1.55f, 0};
    if (e.has<Vehicle>()) return p + float3{0, 0.8f, 0};
    return p;
}

Pose evalShot(World& world, const Shot& s, const Frame& anchor, float u, const Pose& base) {
    float baseFov = base.fov;
    Frame f = anchor;
    if (!s.track.empty())
        if (flecs::entity e = world.find(s.track); e && e.has<Transform>()) f = frameOf(e);
    u = ease(s.ease, u);
    Pose p;
    p.pos = f.point(s.pos.at(u));
    flecs::entity look = s.lookAt.empty() ? flecs::entity{} : world.find(s.lookAt);
    if (look && look.has<Transform>()) p.rot = lookRot(aimPoint(look, s.lookOffset) - p.pos, s.roll);
    else if (!s.target.empty()) p.rot = lookRot(f.point(s.target.at(u)) - p.pos, s.roll);
    else if (s.hasRot) {
        float3 r = lerp3(s.rotA, s.rotB, u);
        p.rot = quatFromEuler({r.x, r.y + f.yaw, r.z + s.roll});
    } else p.rot = lookRot(f.dir(s.pos.direction(u)), s.roll);
    p.fov = s.fovA > 0 ? s.fovA + (s.fovB - s.fovA) * u : baseFov;
    p.focus = base.focus;
    if (!s.focusOn.empty()) {
        if (flecs::entity e = world.find(s.focusOn); e && e.has<Transform>()) {
            float3 fwd = p.rot.rotate({0, 0, -1});
            p.focus = std::max(0.2f, dot(aimPoint(e, {}) - p.pos, fwd));
        }
    } else if (s.focusA > 0) p.focus = std::exp(std::log(s.focusA) + (std::log(s.focusB) - std::log(s.focusA)) * u);
    else if (s.focusA == 0) p.focus = 0;
    p.aperture = base.aperture;
    if (s.apertureA >= 0) {
        float oa = s.apertureA > 0 ? 1 / s.apertureA : 0, ob = s.apertureB > 0 ? 1 / s.apertureB : 0, o = oa + (ob - oa) * u;
        p.aperture = o > 1e-4f ? 1 / o : 0;
    }
    return p;
}

// ---------------- cutscene files ----------------

struct Ev {
    float at = 0, dur = 0;
    std::string kind, target, where;
    json j;
    bool done = false;
};

struct Cutscene {
    std::string name;
    float length = 0, endBlend = 0;
    bool letterbox = true, hud = false, skippable = true, align = true, keepFade = false;
    std::string anchor;
    std::vector<std::string> actors;
    std::vector<Shot> shots;
    std::vector<Ev> events;
};

const std::vector<std::pair<const char*, std::vector<const char*>>> kEventKinds = {
    {"walk", {"to", "speed"}},
    {"run", {"to", "speed"}},
    {"face", {"to"}},
    {"look", {"to", "weight"}},
    {"anim", {"clip", "loop", "speed", "fade", "locomotion", "graph", "params", "trigger"}},
    {"set", {"props"}},
    {"spawn", {"props", "keep"}},
    {"destroy", {}},
    {"say", {"who", "for"}},
    {"sound", {"pos", "entity", "volume", "pitch", "range", "loop", "bus", "delay"}},
    {"shake", {"for", "freq"}},
    {"fade", {"for", "color"}},
    {"letterbox", {"for"}},
    {"call", {"args"}},
};

std::string parseEvent(const json& j, const std::string& where, Ev& ev) {
    if (!j.is_object() || !j.contains("at") || !j["at"].is_number())
        return where + " must be an object with \"at\" (seconds) and one action (walk, say, fade, ...)";
    ev.at = j["at"].get<float>();
    ev.where = where;
    ev.j = j;
    std::vector<const char*> found;
    for (auto& [k, extra] : kEventKinds)
        if (j.contains(k)) found.push_back(k);
    if (found.size() != 1) {
        std::string kinds;
        for (auto& [k, extra] : kEventKinds) kinds += std::string(kinds.empty() ? "" : ", ") + k;
        return std::format("{}: needs exactly one action of: {}{}", where, kinds,
                           found.size() > 1 ? std::format(" (has '{}' and '{}')", found[0], found[1]) : "");
    }
    ev.kind = found[0];
    for (auto& [k, extra] : kEventKinds)
        if (ev.kind == k)
            for (auto& [key, v] : j.items())
                if (key != "at" && key != k && key != "note" &&
                    std::find_if(extra.begin(), extra.end(), [&](const char* s) { return key == s; }) == extra.end()) {
                    std::string list = "at, " + ev.kind;
                    for (const char* s : extra) list += std::string(", ") + s;
                    return std::format("{}: unknown field '{}' for a {} event (valid: {})", where, key, ev.kind, list);
                }
    const json& a = j[ev.kind];
    auto needName = [&]() -> std::string {
        if (!a.is_string() || a.get<std::string>().empty())
            return std::format("{}.{} must be an entity name", where, ev.kind);
        ev.target = a.get<std::string>();
        return "";
    };
    if (ev.j.contains("for")) {
        if (!ev.j["for"].is_number()) return where + ".for must be seconds";
        ev.dur = ev.j["for"].get<float>();
    }
    if (ev.kind == "walk" || ev.kind == "run" || ev.kind == "face") {
        if (auto e = needName(); !e.empty()) return e;
        if (!j.contains("to") || !(isVec3(j["to"]) || j["to"].is_string()))
            return std::format("{}: {} needs \"to\": [x, y, z]{}", where, ev.kind, ev.kind == "face" ? " or an entity" : "");
        if (ev.kind != "face" && j["to"].is_string()) return where + ".to must be [x, y, z]";
    } else if (ev.kind == "look") {
        if (auto e = needName(); !e.empty()) return e;
        if (!j.contains("to") || !(isVec3(j["to"]) || j["to"].is_string() || j["to"].is_null()))
            return where + ": look needs \"to\": [x, y, z], an entity, or null (look ahead again)";
        if (j.contains("weight") && !j["weight"].is_number()) return where + ".weight must be 0-1";
    } else if (ev.kind == "anim" || ev.kind == "destroy") {
        if (auto e = needName(); !e.empty()) return e;
        if (ev.kind == "anim" && !j.contains("clip") && !j.contains("locomotion") && !j.contains("graph") &&
            !j.contains("params") && !j.contains("trigger"))
            return where + ": anim needs \"clip\", \"locomotion\": true (back to walking), \"graph\", or graph "
                           "\"params\" / a \"trigger\"";
        if (j.contains("params") && !j["params"].is_object()) return where + ".params must be {\"name\": value}";
        if (j.contains("trigger") && !j["trigger"].is_string()) return where + ".trigger must be a trigger's name";
    } else if (ev.kind == "set" || ev.kind == "spawn") {
        if (auto e = needName(); !e.empty()) return e;
        if (!j.contains("props") || !j["props"].is_object()) return std::format("{}: {} needs \"props\": {{...}}", where, ev.kind);
    } else if (ev.kind == "say") {
        if (!a.is_string()) return where + ".say must be the line's text";
        if (!j.contains("for")) ev.dur = std::clamp(1.2f + 0.065f * (float)a.get<std::string>().size(), 2.f, 8.f);
    } else if (ev.kind == "sound") {
        if (!a.is_string()) return where + ".sound must be a clip (\"#gunshot\", \"sounds/x.wav\")";
    } else if (ev.kind == "shake") {
        if (!a.is_number()) return where + ".shake must be an amount 0-1";
        if (!j.contains("for")) ev.dur = 0.5f;
    } else if (ev.kind == "fade") {
        if (!(a.is_number() || a == "in" || a == "out")) return where + ".fade must be \"out\", \"in\" or 0-1";
        if (!j.contains("for")) ev.dur = 1.f;
        if (j.contains("color") && !isVec3(j["color"])) return where + ".color must be [r, g, b] 0-1";
    } else if (ev.kind == "letterbox") {
        if (!(a.is_number() || a.is_boolean())) return where + ".letterbox must be true, false or 0-1";
        if (!j.contains("for")) ev.dur = 0.6f;
    } else if (ev.kind == "call") {
        if (!a.is_string()) return where + ".call must be the name of a global Luau function";
    }
    return "";
}

fs::path g_project;

std::string cutscenePath(const std::string& name) { return "cutscenes/" + name + ".json"; }

std::string load(const std::string& name, Cutscene& cs) {
    if (name.empty() || name.find("..") != std::string::npos) return "cutscene: bad name '" + name + "'";
    std::string rel = cutscenePath(name);
    std::ifstream in(g_project / rel);
    if (!in) {
        std::string have;
        for (const std::string& n : list()) have += std::string(have.empty() ? "" : ", ") + n;
        return std::format("{} not found (cutscenes: {})", rel, have.empty() ? "none" : have);
    }
    json j;
    try {
        j = json::parse(in, nullptr, true, /*ignore_comments=*/true);
    } catch (const std::exception& e) {
        return std::format("{}: {}", rel, e.what());
    }
    if (!j.is_object()) return rel + ": must be an object {shots, events, ...}";
    if (auto e = validKeys(j,
                           {"length", "letterbox", "hud", "skippable", "anchor", "actors", "shots", "events", "end_blend",
                            "align", "keep_fade", "note"},
                           rel);
        !e.empty())
        return e;
    cs = {};
    cs.name = name;
    auto num = [&](const char* k, float& out) -> std::string {
        if (j.contains(k) && !j[k].is_number()) return std::format("{}: {} must be a number", rel, k);
        if (j.contains(k)) out = j[k].get<float>();
        return "";
    };
    auto flag = [&](const char* k, bool& out) -> std::string {
        if (j.contains(k) && !j[k].is_boolean()) return std::format("{}: {} must be true or false", rel, k);
        if (j.contains(k)) out = j[k].get<bool>();
        return "";
    };
    for (auto e : {num("length", cs.length), num("end_blend", cs.endBlend), flag("letterbox", cs.letterbox),
                   flag("hud", cs.hud), flag("skippable", cs.skippable), flag("align", cs.align),
                   flag("keep_fade", cs.keepFade)})
        if (!e.empty()) return e;
    if (j.contains("anchor")) {
        if (!j["anchor"].is_string()) return rel + ": anchor must be an entity name";
        cs.anchor = j["anchor"].get<std::string>();
    }
    if (j.contains("actors")) {
        if (!j["actors"].is_array()) return rel + ": actors must be a list of entity names";
        for (const json& a : j["actors"])
            if (a.is_string()) cs.actors.push_back(a.get<std::string>());
            else return rel + ": actors must be a list of entity names";
    }
    if (j.contains("shots")) {
        if (!j["shots"].is_array()) return rel + ": shots must be a list";
        for (size_t i = 0; i < j["shots"].size(); ++i) {
            Shot s;
            if (auto e = parseShot(j["shots"][i], std::format("{} shots[{}]", rel, i), s); !e.empty()) return e;
            cs.shots.push_back(std::move(s));
        }
    }
    if (j.contains("events")) {
        if (!j["events"].is_array()) return rel + ": events must be a list";
        for (size_t i = 0; i < j["events"].size(); ++i) {
            Ev ev;
            if (auto e = parseEvent(j["events"][i], std::format("{} events[{}]", rel, i), ev); !e.empty()) return e;
            cs.events.push_back(std::move(ev));
        }
    }
    std::stable_sort(cs.shots.begin(), cs.shots.end(), [](const Shot& a, const Shot& b) { return a.at < b.at; });
    std::stable_sort(cs.events.begin(), cs.events.end(), [](const Ev& a, const Ev& b) { return a.at < b.at; });
    float end = 0;
    for (const Shot& s : cs.shots) end = std::max(end, s.at + std::max(s.dur, 3.f));
    for (const Ev& e : cs.events) end = std::max(end, e.at + e.dur);
    if (cs.length <= 0) cs.length = std::max(end, 0.1f);
    for (size_t i = 0; i < cs.shots.size(); ++i) {
        Shot& s = cs.shots[i];
        float next = i + 1 < cs.shots.size() ? cs.shots[i + 1].at : cs.length;
        if (s.dur <= 0) s.dur = std::max(next - s.at, 0.001f);
    }
    return "";
}

// ---------------- state ----------------

struct ShakeFx {
    float amount, dur, freq, age = 0, seed;
};

struct Walk {
    uint64_t id;
    float3 goal;
    float speed;
};

struct Running {
    Cutscene cs;
    Frame anchor;
    float t = 0;
    int shot = -1;
    std::vector<uint64_t> spawned, directed;
    std::vector<Walk> walks; // the player's (NPCs walk on the navmesh)
};

struct ScriptShot {
    Shot s;
    float t = 0;
};

struct G {
    std::vector<ShakeFx> shakes;
    std::optional<ScriptShot> shot;
    std::optional<Running> run;
    int source = 0; // what drives the view: 0 the game camera, 1 a script shot, 2 a cutscene
    float nextBlend = 0;
    bool cutPending = false;
    Pose lastOut, from, base;
    bool haveLast = false;
    float blendT = 0, blendDur = 0;
    bool wrote = false;
    float3 writtenPos;
    quat writtenRot;
    float fade = 0, fadeTarget = 0, fadeRate = 0;
    float3 fadeColor{0, 0, 0};
    float bars = 0, barsTarget = 0, barsRate = 0;
    std::string who, line;
    float lineLeft = 0;
    std::string hint;
    float time = 0, seed = 0;
    std::vector<Event> events;
    float ms = 0;
    std::string lastName;
};
G g;

float noise(float t, float phase) {
    return std::sin(t + phase) * 0.5f + std::sin(t * 2.31f + phase * 1.7f + 1.3f) * 0.3f +
           std::sin(t * 4.17f + phase * 2.9f + 0.4f) * 0.2f;
}

Pose applyShake(Pose p, float handheld, float dt) {
    float3 rot{0, 0, 0}, off{0, 0, 0};
    auto add = [&](float amp, float freq, float seed) {
        float t = g.time * freq * 6.2831853f;
        rot += float3{noise(t, seed) * 4.f, noise(t, seed + 11.f) * 4.f, noise(t, seed + 23.f) * 2.5f} * amp;
        off += float3{noise(t, seed + 37.f), noise(t, seed + 41.f), noise(t, seed + 53.f)} * (amp * 0.04f);
    };
    for (ShakeFx& s : g.shakes) {
        s.age += dt;
        float k = 1.f - std::clamp(s.age / std::max(s.dur, 0.01f), 0.f, 1.f);
        add(s.amount * k * k, s.freq, s.seed);
    }
    std::erase_if(g.shakes, [](const ShakeFx& s) { return s.age >= s.dur; });
    if (handheld > 0) add(handheld, 0.35f, 7.f);
    p.rot = p.rot * quatFromEuler(rot);
    p.pos = p.pos + p.rot.rotate(off);
    return p;
}

void tag(World& world, Running& r, flecs::entity e) {
    if (!e || e.has<Directed>()) return;
    e.add<Directed>();
    r.directed.push_back(e.id());
}

json anchored(const Running& r, json props) {
    if (r.cs.anchor.empty()) return props;
    if (props.contains("pos") && isVec3(props["pos"])) {
        float3 p = r.anchor.point(vec3(props["pos"]));
        props["pos"] = {p.x, p.y, p.z};
    }
    if (props.contains("rot") && isVec3(props["rot"])) props["rot"][1] = props["rot"][1].get<float>() + r.anchor.yaw;
    return props;
}

float3 anchoredPoint(const Running& r, float3 p) { return r.cs.anchor.empty() ? p : r.anchor.point(p); }

void teleport(World& world, flecs::entity e, float3 p) {
    if (auto err = applyProps(world, e, {{"pos", {p.x, p.y, p.z}}}); !err.empty())
        log::warn("cutscene", "teleport {}: {}", e.name().c_str(), err);
}

// One event. `instant`: seeking or skipping, so walks arrive at once and passing effects are left out.
void fire(World& world, Physics& physics, Running& r, Ev& ev, bool instant) {
    ev.done = true;
    const json& j = ev.j;
    flecs::entity e = ev.target.empty() ? flecs::entity{} : world.find(ev.target);
    auto missing = [&]() {
        log::warn("cutscene", "{}: no entity '{}' (at {:.1f} s)", ev.where, ev.target, ev.at);
    };
    if (ev.kind == "walk" || ev.kind == "run") {
        if (!e) return missing();
        tag(world, r, e);
        float3 goal = anchoredPoint(r, vec3(j["to"]));
        const Character* ch = e.try_get<Character>();
        float speed = j.contains("speed") ? j["speed"].get<float>() : ev.kind == "run" ? (ch ? ch->speed : 4.5f) : 1.5f;
        if (instant) {
            teleport(world, e, goal);
            return;
        }
        if (ch && ch->player) {
            std::erase_if(r.walks, [&](const Walk& w) { return w.id == e.id(); });
            r.walks.push_back({e.id(), goal, speed});
        } else if (auto err = nav::moveTo(world, e.id(), goal, speed); !err.empty())
            log::warn("cutscene", "{}: {}", ev.where, err);
    } else if (ev.kind == "face") {
        if (!e) return missing();
        tag(world, r, e);
        float3 to;
        if (j["to"].is_string()) {
            flecs::entity o = world.find(j["to"].get<std::string>());
            if (!o) return log::warn("cutscene", "{}: no entity '{}' to face", ev.where, j["to"].get<std::string>());
            to = o.get<Transform>().pos;
        } else to = anchoredPoint(r, vec3(j["to"]));
        float3 d = to - e.get<Transform>().pos;
        float yaw = std::atan2(-d.x, -d.z) * kRadToDeg;
        applyProps(world, e, {{"rot", {0, yaw, 0}}});
        if (e.has<Character>()) {
            CharacterControl c;
            c.yaw = yaw;
            physics.control(e.id(), c);
        }
    } else if (ev.kind == "look") {
        if (!e) return missing();
        tag(world, r, e);
        Animator* an = e.try_get_mut<Animator>();
        if (!an) return log::warn("cutscene", "{}: '{}' has no animation prop to turn its head", ev.where, ev.target);
        AnimIk& ik = an->ik;
        if (j["to"].is_null()) ik.lookTarget = 0;
        else {
            ik.lookEntity = 0;
            if (j["to"].is_string()) {
                flecs::entity o = world.find(j["to"].get<std::string>());
                if (!o) return log::warn("cutscene", "{}: no entity '{}' to look at", ev.where, j["to"].get<std::string>());
                ik.lookEntity = o.id();
                ik.lookPos = o.get<Transform>().pos;
            } else ik.lookPos = anchoredPoint(r, vec3(j["to"]));
            ik.lookTarget = std::clamp(j.value("weight", 1.f), 0.f, 1.f);
        }
        if (instant) ik.lookWeight = ik.lookTarget;
    } else if (ev.kind == "anim") {
        if (!e) return missing();
        tag(world, r, e);
        json a = j;
        a.erase("at"), a.erase("anim"), a.erase("note"), a.erase("params"), a.erase("trigger");
        if (a.value("locomotion", false)) a = "locomotion";
        if (j.contains("clip") || j.contains("locomotion") || j.contains("graph"))
            if (auto err = applyProps(world, e, {{"animation", a}}); !err.empty()) log::warn("cutscene", "{}: {}", ev.where, err);
        if (Animator* an = e.try_get_mut<Animator>()) {
            if (j.contains("params"))
                for (auto& [k, v] : j["params"].items())
                    an->params[k] = v.is_boolean() ? (v.get<bool>() ? 1.f : 0.f) : v.is_number() ? v.get<float>() : 0.f;
            if (j.contains("trigger") && !instant) an->triggers[j["trigger"].get<std::string>()] = 0.5f;
        }
    } else if (ev.kind == "set") {
        if (!e) return missing();
        if (auto err = applyProps(world, e, anchored(r, j["props"])); !err.empty())
            log::warn("cutscene", "{}: {}", ev.where, err);
    } else if (ev.kind == "spawn") {
        bool existed = (bool)e;
        flecs::entity s = world.spawn(ev.target);
        if (auto err = applyProps(world, s, anchored(r, j["props"])); !err.empty())
            log::warn("cutscene", "{}: {}", ev.where, err);
        if (!existed && !j.value("keep", false)) r.spawned.push_back(s.id());
    } else if (ev.kind == "destroy") {
        if (e) e.destruct();
    } else if (ev.kind == "say") {
        float left = ev.at + ev.dur - r.t;
        if (left > 0) say(j.value("who", ""), j["say"].get<std::string>(), left);
    } else if (ev.kind == "sound") {
        if (instant) return;
        json opts = j;
        opts.erase("at"), opts.erase("sound"), opts.erase("note");
        if (opts.contains("pos") && isVec3(opts["pos"])) {
            float3 p = anchoredPoint(r, vec3(opts["pos"]));
            opts["pos"] = {p.x, p.y, p.z};
        }
        uint32_t id = 0;
        if (auto err = audio::play(j["sound"].get<std::string>(), opts, id); !err.empty())
            log::warn("cutscene", "{}: {}", ev.where, err);
    } else if (ev.kind == "shake") {
        if (!instant) shake(j["shake"].get<float>(), ev.dur, j.value("freq", 12.f));
    } else if (ev.kind == "fade") {
        const json& f = j["fade"];
        float to = f.is_number() ? f.get<float>() : f == "out" ? 1.f : 0.f;
        float3 color = j.contains("color") ? vec3(j["color"]) : g.fadeColor;
        fade(to, instant ? 0.f : ev.dur, color);
    } else if (ev.kind == "letterbox") {
        const json& l = j["letterbox"];
        letterbox(l.is_boolean() ? (l.get<bool>() ? 1.f : 0.f) : l.get<float>(), instant ? 0.f : ev.dur);
    } else if (ev.kind == "call") {
        g.events.push_back({"call", r.cs.name, j["call"].get<std::string>(), j.value("args", json::object())});
    }
}

void fireUntil(World& world, Physics& physics, Running& r, float t, bool instant) {
    for (Ev& ev : r.cs.events)
        if (!ev.done && ev.at <= t) fire(world, physics, r, ev, instant);
}

void stepWalks(World& world, Physics& physics, Running& r) {
    std::erase_if(r.walks, [&](const Walk& w) {
        flecs::entity e(world.ecs(), w.id);
        if (!e.is_alive() || !e.has<Transform>()) return true;
        const Character* ch = e.try_get<Character>();
        float3 d = w.goal - e.get<Transform>().pos;
        d.y = 0;
        float dist = length(d);
        if (dist < 0.25f) {
            physics.control(w.id, {});
            return true;
        }
        float walk = ch ? ch->speed : 4.5f;
        CharacterControl c;
        float k = std::min(1.f, w.speed / walk) * std::min(1.f, dist / 0.6f + 0.25f);
        c.move = {d.x / dist * k, d.z / dist * k};
        c.sprint = w.speed > walk + 0.1f;
        physics.control(w.id, c);
        return false;
    });
}

void end(World& world, Physics& physics, Gameplay& game, bool skipped) {
    if (!g.run) return;
    Running& r = *g.run;
    if (skipped) {
        fireUntil(world, physics, r, 1e9f, true);
        for (const Walk& w : r.walks)
            if (flecs::entity e(world.ecs(), w.id); e.is_alive()) teleport(world, e, w.goal);
        g.fade = 1; // hide the jump
        g.fadeTarget = 0;
        g.fadeRate = 1.f / 0.6f;
    }
    for (const Walk& w : r.walks) physics.control(w.id, {});
    for (uint64_t id : r.spawned)
        if (flecs::entity e(world.ecs(), id); e.is_alive()) e.destruct();
    for (uint64_t id : r.directed)
        if (flecs::entity e(world.ecs(), id); e.is_alive()) {
            e.remove<Directed>();
            if (Animator* an = e.try_get_mut<Animator>()) an->ik.lookTarget = 0; // heads turned by look events
        }
    if (r.cs.align && g.haveLast) {
        float3 eu = eulerFromQuat(g.lastOut.rot);
        game.alignRig(world, eu.y, eu.x);
    }
    if (r.cs.letterbox || g.barsTarget > 0) letterbox(0, 0.6f);
    if (!r.cs.keepFade && g.fadeTarget > 0) fade(0, 0.6f, g.fadeColor);
    g.who.clear(), g.line.clear(), g.lineLeft = 0;
    g.nextBlend = r.cs.endBlend;
    g.events.push_back({"end", r.cs.name, "", {{"skipped", skipped}, {"t", r.t}}});
    log::info("cutscene", "{} {} at {:.1f} s", r.cs.name, skipped ? "skipped" : "ended", r.t);
    g.run.reset();
}

Gameplay* g_game = nullptr; // for stop() from scripts

std::string keyName(const std::string& control) {
    std::string n = control.substr(control.find(':') + 1);
    if (control.rfind("pad:", 0) == 0) {
        for (char& c : n) c = (char)std::toupper((unsigned char)c);
        return n;
    }
    if (!n.empty()) n[0] = (char)std::toupper((unsigned char)n[0]);
    return n;
}

} // namespace

void init(const fs::path& projectDir) { g_project = projectDir; }

void shake(float amount, float duration, float freq) {
    if (amount <= 0 || duration <= 0) return;
    g.seed += 17.3f;
    g.shakes.push_back({std::clamp(amount, 0.f, 2.f), duration, std::clamp(freq, 0.1f, 40.f), 0, g.seed});
    if (g.shakes.size() > 16) g.shakes.erase(g.shakes.begin());
}

std::string shot(World&, const json& spec) {
    Shot s;
    if (auto e = parseShot(spec, "camera.shot", s); !e.empty()) return e;
    if (g.source == 1) { // shot to shot: blend or cut here (the source doesn't change)
        if (s.blend > 0 && g.haveLast) g.from = g.lastOut, g.blendT = 0, g.blendDur = s.blend;
        else g.cutPending = true, g.blendDur = 0;
    } else g.nextBlend = s.blend;
    g.shot = ScriptShot{std::move(s), 0};
    return "";
}

void release(float blend) {
    if (!g.shot) return;
    g.shot.reset();
    if (g.source == 1) g.nextBlend = blend;
}

void fade(float to, float seconds, float3 color) {
    g.fadeTarget = std::clamp(to, 0.f, 1.f);
    g.fadeColor = color;
    if (seconds <= 0) g.fade = g.fadeTarget, g.fadeRate = 0;
    else g.fadeRate = std::abs(g.fadeTarget - g.fade) / seconds;
}

void letterbox(float to, float seconds) {
    g.barsTarget = std::clamp(to, 0.f, 1.f);
    if (seconds <= 0) g.bars = g.barsTarget, g.barsRate = 0;
    else g.barsRate = std::abs(g.barsTarget - g.bars) / seconds;
}

void say(const std::string& who, const std::string& text, float seconds) {
    g.who = text.empty() ? "" : who;
    g.line = text;
    g.lineLeft = text.empty() ? 0 : (seconds > 0 ? seconds : std::clamp(1.2f + 0.065f * (float)text.size(), 2.f, 8.f));
}

std::string play(World& world, Physics& physics, const std::string& name, const json& opts) {
    Cutscene cs;
    if (auto e = load(name, cs); !e.empty()) return e;
    float start = 0;
    if (opts.is_object() && opts.contains("start")) {
        if (!opts["start"].is_number()) return "cutscene.play: start must be seconds";
        start = std::clamp(opts["start"].get<float>(), 0.f, cs.length);
    }
    Frame anchor;
    if (!cs.anchor.empty()) {
        flecs::entity a = world.find(cs.anchor);
        if (!a || !a.has<Transform>()) return std::format("{}: anchor '{}' is not in the world", cutscenePath(name), cs.anchor);
        anchor = frameOf(a);
    }
    if (g.run && g_game) end(world, physics, *g_game, false);
    bool wasRunning = g.source == 2;
    g.run = Running{std::move(cs), anchor};
    Running& r = *g.run;
    for (const std::string& a : r.cs.actors)
        if (flecs::entity e = world.find(a)) tag(world, r, e);
    // The player stands still (nav or the cutscene's walks move them).
    world.ecs().each([&](flecs::entity e, const Character& c) {
        if (c.player) physics.control(e.id(), {});
    });
    r.t = start;
    if (start > 0) fireUntil(world, physics, r, start, true);
    if (r.cs.letterbox) letterbox(1, start > 0 ? 0.f : 0.6f);
    if (!r.cs.shots.empty()) {
        if (wasRunning) g.cutPending = true;
        else g.nextBlend = r.cs.shots.front().at <= start ? r.cs.shots.front().blend : 0;
    }
    g.lastName = name;
    g.events.push_back({"start", name, "", {{"length", r.cs.length}}});
    log::info("cutscene", "{} playing ({:.1f} s, {} shots, {} events)", name, r.cs.length, r.cs.shots.size(),
              r.cs.events.size());
    return "";
}

void stop(World& world, Physics& physics, bool skipped) {
    if (g.run && g_game) end(world, physics, *g_game, skipped);
}

bool active() { return g.run.has_value(); }

std::vector<std::string> list() {
    std::vector<std::string> out;
    std::error_code ec;
    for (auto& f : fs::directory_iterator(g_project / "cutscenes", ec))
        if (f.path().extension() == ".json") out.push_back(f.path().stem().string());
    std::sort(out.begin(), out.end());
    return out;
}

std::string preview(World& world, const std::string& name, float t, Pose& out) {
    Cutscene cs;
    if (auto e = load(name, cs); !e.empty()) return e;
    if (cs.shots.empty()) return cutscenePath(name) + " has no shots (the game camera stays on)";
    Frame anchor;
    if (!cs.anchor.empty()) {
        flecs::entity a = world.find(cs.anchor);
        if (!a) return std::format("{}: anchor '{}' is not in the world", cutscenePath(name), cs.anchor);
        anchor = frameOf(a);
    }
    Pose basePose;
    if (flecs::entity cam = world.activeCamera()) {
        const Camera& c = cam.get<Camera>();
        basePose.fov = c.fov, basePose.focus = c.focus, basePose.aperture = c.aperture;
    }
    t = std::clamp(t, 0.f, cs.length);
    size_t i = 0;
    while (i + 1 < cs.shots.size() && cs.shots[i + 1].at <= t) ++i;
    auto at = [&](const Shot& s) { return evalShot(world, s, anchor, (t - s.at) / s.dur, basePose); };
    out = at(cs.shots[i]);
    const Shot& s = cs.shots[i];
    if (i > 0 && s.blend > 0 && t - s.at < s.blend) out = mix(at(cs.shots[i - 1]), out, smooth((t - s.at) / s.blend));
    return "";
}

void update(World& world, Physics& physics, Input& input, Gameplay& game, float dt) {
    g_game = &game;
    g.time += dt;
    if (!g.run) return;
    auto t0 = std::chrono::steady_clock::now();
    Running& r = *g.run;
    if (r.cs.skippable && r.t > 0.4f && input.pressed("skip")) {
        end(world, physics, game, true);
        return;
    }
    r.t += dt;
    fireUntil(world, physics, r, r.t, false);
    stepWalks(world, physics, r);
    if (r.t >= r.cs.length) end(world, physics, game, false);
    if (g.run) {
        if (g.hint.empty()) {
            std::string key, pad;
            for (const json& b : input.bindings("skip")) {
                std::string s = b.is_string() ? b.get<std::string>() : "";
                if (s.rfind("key:", 0) == 0 && key.empty()) key = keyName(s);
                if (s.rfind("pad:", 0) == 0 && pad.empty()) pad = keyName(s);
            }
            g.hint = key.empty() && pad.empty() ? "" : "Skip: " + key + (pad.empty() || key.empty() ? "" : " / ") + pad;
        }
    }
    g.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void updateView(World& world, Gameplay& game, float dt) {
    world.cameraCut = false;
    world.viewFov = 0;
    world.viewFocus = world.viewAperture = -1;
    // Overlay: fade, bars, subtitle.
    auto toward = [&](float& v, float target, float rate) {
        if (rate <= 0) v = target;
        else v = v < target ? std::min(target, v + rate * dt) : std::max(target, v - rate * dt);
    };
    toward(g.fade, g.fadeTarget, g.fadeRate);
    toward(g.bars, g.barsTarget, g.barsRate);
    if (g.lineLeft > 0 && (g.lineLeft -= dt) <= 0) g.who.clear(), g.line.clear();
    ui::Overlay o;
    o.bars = g.bars;
    o.fade = g.fade;
    o.fadeColor = g.fadeColor;
    o.who = g.who;
    o.line = g.line;
    o.hint = g.run && g.run->cs.skippable ? g.hint : "";
    o.hideHud = g.run && !g.run->cs.hud;
    ui::overlay(o);

    flecs::entity cam = world.activeCamera();
    if (!cam || game.freeCamera) {
        g.wrote = false;
        return;
    }
    Transform ct = cam.get<Transform>();
    const Camera& camc = cam.get<Camera>();
    Pose base{ct.pos, ct.rot, camc.fov, camc.focus, camc.aperture};
    // Nothing else moved the camera since we did (a fixed camera): start from where it was before our effects.
    if (g.wrote && ct.pos == g.writtenPos && ct.rot == g.writtenRot) base.pos = g.base.pos, base.rot = g.base.rot;
    g.base = base;

    int source = g.run && !g.run->cs.shots.empty() ? 2 : g.shot ? 1 : 0;
    Pose target = base;
    float handheld = 0;
    if (source == 2) {
        Running& r = *g.run;
        size_t i = 0;
        while (i + 1 < r.cs.shots.size() && r.cs.shots[i + 1].at <= r.t) ++i;
        const Shot& s = r.cs.shots[i];
        if ((int)i != r.shot) {
            if (r.shot >= 0 && s.blend <= 0) world.cameraCut = true;
            r.shot = (int)i;
        }
        auto at = [&](const Shot& sh) { return evalShot(world, sh, r.anchor, (r.t - sh.at) / sh.dur, base); };
        target = at(s);
        handheld = s.shake;
        if (i > 0 && s.blend > 0 && r.t - s.at < s.blend) {
            float k = smooth((r.t - s.at) / s.blend);
            target = mix(at(r.cs.shots[i - 1]), target, k);
            handheld += (r.cs.shots[i - 1].shake - handheld) * (1 - k);
        }
    } else if (source == 1) {
        g.shot->t += dt;
        const Shot& s = g.shot->s;
        target = evalShot(world, s, {}, s.dur > 0 ? g.shot->t / s.dur : 0.f, base);
        handheld = s.shake;
    }
    if (source != g.source) {
        if (g.nextBlend > 0 && g.haveLast) g.from = g.lastOut, g.blendT = 0, g.blendDur = g.nextBlend;
        else g.blendDur = 0, world.cameraCut = true;
        g.source = source;
        g.nextBlend = 0;
    }
    if (g.cutPending) world.cameraCut = true, g.cutPending = false;
    Pose out = target;
    bool blending = g.blendDur > 0 && g.blendT < g.blendDur;
    if (blending) {
        g.blendT += dt;
        out = mix(g.from, target, smooth(g.blendT / g.blendDur));
    }
    g.lastOut = out;
    g.haveLast = true;
    if (source == 0 && !blending && g.shakes.empty()) {
        if (g.wrote) { // put a fixed camera back where it was
            ct.pos = base.pos, ct.rot = base.rot;
            cam.set<Transform>(ct);
        }
        g.wrote = false;
        return;
    }
    Pose shown = applyShake(out, handheld, dt);
    ct.pos = shown.pos;
    ct.rot = shown.rot;
    cam.set<Transform>(ct);
    if (source != 0 || blending) {
        world.viewFov = out.fov;
        world.viewFocus = out.focus;
        world.viewAperture = out.aperture;
    }
    g.wrote = true;
    g.writtenPos = ct.pos;
    g.writtenRot = ct.rot;
}

void clear(World& world) {
    if (g.run)
        for (uint64_t id : g.run->directed)
            if (flecs::entity e(world.ecs(), id); e.is_alive()) e.remove<Directed>();
    float time = g.time;
    g = G{};
    g.time = time;
    ui::overlay({});
    world.viewFov = 0;
    world.viewFocus = world.viewAperture = -1;
}

std::vector<Event> takeEvents() { return std::exchange(g.events, {}); }

json state(World& world) {
    json j = json::object();
    if (g.run) {
        const Running& r = *g.run;
        j["cutscene"] = {{"name", r.cs.name},
                         {"t", std::round(r.t * 100) / 100},
                         {"length", r.cs.length},
                         {"shot", r.shot + 1},
                         {"shots", r.cs.shots.size()},
                         {"skippable", r.cs.skippable}};
    }
    j["mode"] = g.source == 2 ? "cutscene" : g.source == 1 ? "shot" : "game";
    j["fade"] = std::round(g.fade * 100) / 100;
    j["letterbox"] = std::round(g.bars * 100) / 100;
    j["shaking"] = !g.shakes.empty();
    if (!g.line.empty()) j["subtitle"] = g.who.empty() ? g.line : g.who + ": " + g.line;
    if (flecs::entity cam = world.activeCamera()) {
        const Transform& t = cam.get<Transform>();
        float3 e = eulerFromQuat(t.rot);
        auto r1 = [](float v) { return std::round(v * 10) / 10; };
        j["view"] = {{"pos", {r1(t.pos.x), r1(t.pos.y), r1(t.pos.z)}},
                     {"rot", {r1(e.x), r1(e.y), r1(e.z)}},
                     {"fov", r1(world.viewFov > 0 ? world.viewFov : cam.get<Camera>().fov)}};
    }
    return j;
}

std::string status() {
    if (g.run) {
        const Running& r = *g.run;
        return std::format("cutscene {} {:.1f}/{:.1f} s, shot {}/{} | {:.2f} ms", r.cs.name, r.t, r.cs.length, r.shot + 1,
                           r.cs.shots.size(), g.ms);
    }
    if (g.shot) return "camera: script shot";
    return "";
}

float lastCutsceneMs() { return g.ms; }

} // namespace kairn::director
