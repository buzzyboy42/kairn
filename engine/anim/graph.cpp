// Animation graphs (see graph.h): file loading and validation, conditions, and evaluation in the pose jobs.
#include "anim/graph.h"

#include "anim/pose.h"
#include "assets/model.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <mutex>
#include <set>

namespace kairn::anim {
namespace fs = std::filesystem;
using ojson = nlohmann::ordered_json; // keeps the order of states as written (the first is the default start)

namespace {

fs::path g_project;

bool builtin(const std::string& p) {
    for (const char* b : kBuiltinParams)
        if (p == b) return true;
    return false;
}

std::string knownParams(const Graph& g) {
    std::string s;
    for (const char* b : kBuiltinParams) s += std::string(s.empty() ? "" : ", ") + b;
    std::vector<std::string> names;
    for (auto& [k, _] : g.kinds) names.push_back(k);
    std::sort(names.begin(), names.end());
    for (auto& n : names) s += ", " + n;
    return s;
}

// ---------- conditions ----------

struct Tok {
    enum Kind { Ident, Num, Op, End } kind = End;
    std::string text;
    float num = 0;
};

std::vector<Tok> tokenize(const std::string& s, std::string& err) {
    std::vector<Tok> out;
    size_t i = 0;
    while (i < s.size()) {
        char c = s[i];
        if (std::isspace((unsigned char)c)) { ++i; continue; }
        if (std::isalpha((unsigned char)c) || c == '_') {
            size_t j = i;
            while (j < s.size() && (std::isalnum((unsigned char)s[j]) || s[j] == '_')) ++j;
            out.push_back({Tok::Ident, s.substr(i, j - i)});
            i = j;
        } else if (std::isdigit((unsigned char)c) || c == '.' || (c == '-' && i + 1 < s.size() && (std::isdigit((unsigned char)s[i + 1]) || s[i + 1] == '.'))) {
            size_t j = i + 1;
            while (j < s.size() && (std::isdigit((unsigned char)s[j]) || s[j] == '.')) ++j;
            Tok t{Tok::Num, s.substr(i, j - i)};
            try { t.num = std::stof(t.text); } catch (...) { err = "bad number '" + t.text + "'"; return {}; }
            out.push_back(t);
            i = j;
        } else if (c == '<' || c == '>' || c == '=' || c == '!') {
            std::string op(1, c);
            if (i + 1 < s.size() && s[i + 1] == '=') op += '=';
            if (op == "=" || op == "!") { err = "unknown operator '" + op + "' (use ==, !=, <, <=, >, >=, not)"; return {}; }
            out.push_back({Tok::Op, op});
            i += op.size();
        } else {
            err = std::format("unexpected '{}'", c);
            return {};
        }
    }
    out.push_back({Tok::End});
    return out;
}

// cond := and ("or" and)* ; and := term ("and" term)* ; term := "not" ident | ident [op (number | true | false)]
std::string parseCond(const std::string& text, const Graph& g, Cond& cond, std::vector<std::string>& triggers) {
    std::string err;
    std::vector<Tok> t = tokenize(text, err);
    if (!err.empty()) return err;
    size_t i = 0;
    auto known = [&](const std::string& p) -> std::string {
        if (builtin(p) || g.kinds.count(p)) return "";
        return std::format("unknown parameter '{}' (known: {}; declare it in \"params\")", p, knownParams(g));
    };
    cond.any.clear();
    cond.any.emplace_back();
    while (true) {
        Cond::Term term;
        if (t[i].kind == Tok::Ident && t[i].text == "not") {
            ++i;
            term.op = Cond::Term::Not;
        }
        if (t[i].kind != Tok::Ident || t[i].text == "and" || t[i].text == "or")
            return "expected a parameter name" + (t[i].kind == Tok::End ? std::string(" at the end") : " before '" + t[i].text + "'");
        term.param = t[i++].text;
        if (auto e = known(term.param); !e.empty()) return e;
        if (g.kinds.count(term.param) && g.kinds.at(term.param) == 2) triggers.push_back(term.param);
        if (t[i].kind == Tok::Op) {
            if (term.op == Cond::Term::Not) return "'not " + term.param + "' can't be compared; write 'not' alone or a comparison";
            std::string op = t[i++].text;
            term.op = op == "<" ? Cond::Term::Lt : op == "<=" ? Cond::Term::Le : op == ">" ? Cond::Term::Gt
                    : op == ">=" ? Cond::Term::Ge : op == "==" ? Cond::Term::Eq : Cond::Term::Ne;
            if (t[i].kind == Tok::Num) term.value = t[i++].num;
            else if (t[i].kind == Tok::Ident && (t[i].text == "true" || t[i].text == "false")) term.value = t[i++].text == "true";
            else return "expected a number after '" + op + "'";
        }
        cond.any.back().push_back(term);
        if (t[i].kind == Tok::End) break;
        if (t[i].kind == Tok::Ident && t[i].text == "and") { ++i; continue; }
        if (t[i].kind == Tok::Ident && t[i].text == "or") { ++i; cond.any.emplace_back(); continue; }
        return "expected 'and', 'or' or the end before '" + t[i].text + "'";
    }
    return "";
}

// ---------- loading ----------

std::string fields(const ojson& o, const std::string& where, std::initializer_list<const char*> valid) {
    for (auto& [k, v] : o.items()) {
        bool ok = k == "note";
        for (const char* f : valid) ok = ok || k == f;
        if (!ok) {
            std::string list;
            for (const char* f : valid) list += std::string(list.empty() ? "" : ", ") + f;
            return std::format("{}: unknown field '{}' (valid: {})", where, k, list);
        }
    }
    return "";
}

std::string parseState(const ojson& j, const std::string& where, Graph& g, GState& st) {
    if (!j.is_object()) return where + " must be an object: {\"clip\": ...}, {\"blend\": ..., \"clips\": [...]} or {}";
    if (auto e = fields(j, where, {"clip", "loop", "speed", "blend", "clips", "sync", "match_speed", "root_motion"}); !e.empty())
        return e;
    if (j.contains("clip")) {
        if (!j["clip"].is_string()) return where + ".clip must be a clip name";
        st.clip = j["clip"].get<std::string>();
    }
    if (j.contains("blend")) {
        if (!st.clip.empty()) return where + ": a state plays a \"clip\" or a \"blend\", not both";
        const ojson& b = j["blend"];
        if (b.is_string()) st.bx = b.get<std::string>();
        else if (b.is_array() && b.size() == 2 && b[0].is_string() && b[1].is_string())
            st.bx = b[0].get<std::string>(), st.by = b[1].get<std::string>();
        else return where + ".blend must be a parameter name, or [x, y] parameter names for a 2D blend";
        for (const std::string& p : {st.bx, st.by})
            if (!p.empty() && !builtin(p) && !g.kinds.count(p))
                return std::format("{}.blend: unknown parameter '{}' (known: {})", where, p, knownParams(g));
        if (!j.contains("clips") || !j["clips"].is_array() || j["clips"].empty())
            return where + ": a blend needs \"clips\": [[value, \"clip\"], ...] (2D: [[[x, y], \"clip\"], ...])";
        for (size_t i = 0; i < j["clips"].size(); ++i) {
            const ojson& c = j["clips"][i];
            std::string w = std::format("{}.clips[{}]", where, i);
            if (!c.is_array() || c.size() != 2 || !c[1].is_string())
                return w + std::string(" must be [") + (st.by.empty() ? "value" : "[x, y]") + ", \"clip\"]";
            BlendPoint p;
            p.clip = c[1].get<std::string>();
            if (st.by.empty()) {
                if (!c[0].is_number()) return w + "[0] must be a number (1D blend)";
                p.x = c[0].get<float>();
            } else {
                if (!c[0].is_array() || c[0].size() != 2 || !c[0][0].is_number() || !c[0][1].is_number())
                    return w + "[0] must be [x, y] (2D blend)";
                p.x = c[0][0].get<float>(), p.y = c[0][1].get<float>();
            }
            st.points.push_back(p);
        }
        if (st.by.empty())
            std::sort(st.points.begin(), st.points.end(), [](const BlendPoint& a, const BlendPoint& b) { return a.x < b.x; });
    } else if (j.contains("clips")) return where + ": \"clips\" needs \"blend\" (the parameter that picks between them)";
    st.empty = st.clip.empty() && st.points.empty();
    if (j.contains("loop")) {
        if (!j["loop"].is_boolean()) return where + ".loop must be true or false";
        st.loop = j["loop"].get<bool>();
    }
    if (j.contains("sync")) {
        if (!j["sync"].is_boolean()) return where + ".sync must be true or false";
        st.sync = j["sync"].get<bool>();
    }
    if (j.contains("match_speed")) {
        if (!j["match_speed"].is_boolean()) return where + ".match_speed must be true or false";
        st.matchSpeed = j["match_speed"].get<bool>();
        if (st.matchSpeed && st.points.empty()) return where + ".match_speed needs a blend";
    }
    if (j.contains("root_motion")) {
        if (!j["root_motion"].is_boolean()) return where + ".root_motion must be true or false";
        st.rootMotion = j["root_motion"].get<bool>();
        if (st.rootMotion && st.clip.empty()) return where + ".root_motion needs a \"clip\" state";
    }
    if (j.contains("speed")) {
        const ojson& s = j["speed"];
        if (s.is_number()) st.speed = s.get<float>();
        else if (s.is_string()) {
            st.speedParam = s.get<std::string>();
            if (!builtin(st.speedParam) && !g.kinds.count(st.speedParam))
                return std::format("{}.speed: unknown parameter '{}' (known: {})", where, st.speedParam, knownParams(g));
        } else return where + ".speed must be a playback rate or a parameter name";
    }
    return "";
}

std::string parseGraph(const ojson& j, Graph& g) {
    const std::string& f = g.path;
    if (!j.is_object()) return f + ": a graph is an object with \"layers\"";
    if (auto e = fields(j, f, {"params", "layers"}); !e.empty()) return e;
    if (j.contains("params")) {
        if (!j["params"].is_object()) return f + ": \"params\" must be an object: {\"name\": 0 | false | \"trigger\"}";
        for (auto& [k, v] : j["params"].items()) {
            if (builtin(k)) return std::format("{}: params.{} is built in (measured by the engine); pick another name", f, k);
            if (v.is_number()) g.kinds[k] = 0, g.defaults[k] = v.get<float>();
            else if (v.is_boolean()) g.kinds[k] = 1, g.defaults[k] = v.get<bool>() ? 1.f : 0.f;
            else if (v == "trigger") g.kinds[k] = 2, g.defaults[k] = 0;
            else return std::format("{}: params.{} must be a number, true/false or \"trigger\"", f, k);
        }
    }
    if (!j.contains("layers") || !j["layers"].is_array() || j["layers"].empty())
        return f + ": needs \"layers\": [{\"states\": {...}}, ...] (the first is the base layer)";
    for (size_t li = 0; li < j["layers"].size(); ++li) {
        const ojson& lj = j["layers"][li];
        std::string where = std::format("{}: layers[{}]", f, li);
        if (!lj.is_object()) return where + " must be an object";
        if (auto e = fields(lj, where, {"name", "mask", "mode", "weight", "states", "start", "transitions"}); !e.empty()) return e;
        GLayer L;
        L.name = lj.value("name", li == 0 ? std::string("base") : std::format("layer{}", li));
        if (lj.contains("mask")) {
            if (!lj["mask"].is_string()) return where + ".mask must be a joint name";
            L.mask = lj["mask"].get<std::string>();
        }
        if (lj.contains("mode")) {
            std::string m = lj["mode"].is_string() ? lj["mode"].get<std::string>() : "";
            if (m != "override" && m != "additive") return where + ".mode must be \"override\" or \"additive\"";
            L.additive = m == "additive";
        }
        if (lj.contains("weight")) {
            const ojson& w = lj["weight"];
            if (w.is_number()) L.weight = w.get<float>();
            else if (w.is_string()) {
                L.weightParam = w.get<std::string>();
                if (!builtin(L.weightParam) && !g.kinds.count(L.weightParam))
                    return std::format("{}.weight: unknown parameter '{}' (known: {})", where, L.weightParam, knownParams(g));
            } else return where + ".weight must be 0-1 or a parameter name";
        }
        if (!lj.contains("states") || !lj["states"].is_object() || lj["states"].empty())
            return where + ": needs \"states\": {\"name\": {\"clip\": ...}, ...}";
        for (auto& [name, sj] : lj["states"].items()) {
            GState st;
            st.name = name;
            if (auto e = parseState(sj, where + ".states." + name, g, st); !e.empty()) return e;
            L.states.push_back(std::move(st));
        }
        auto stateIndex = [&](const std::string& n) {
            for (size_t i = 0; i < L.states.size(); ++i)
                if (L.states[i].name == n) return (int)i;
            return -1;
        };
        auto stateNames = [&]() {
            std::string s;
            for (auto& st : L.states) s += (s.empty() ? "" : ", ") + st.name;
            return s;
        };
        if (lj.contains("start")) {
            L.start = lj["start"].is_string() ? stateIndex(lj["start"].get<std::string>()) : -1;
            if (L.start < 0) return std::format("{}.start: no state {} (states: {})", where, lj["start"].dump(), stateNames());
        }
        if (lj.contains("transitions")) {
            if (!lj["transitions"].is_array()) return where + ".transitions must be an array";
            for (size_t ti = 0; ti < lj["transitions"].size(); ++ti) {
                const ojson& tj = lj["transitions"][ti];
                std::string tw = std::format("{}.transitions[{}]", where, ti);
                if (!tj.is_object()) return tw + " must be {\"from\", \"to\", \"when\", \"fade\"}";
                if (auto e = fields(tj, tw, {"from", "to", "when", "fade"}); !e.empty()) return e;
                GTransition tr;
                std::string from = tj.value("from", std::string("*"));
                tr.from = from == "*" ? -1 : stateIndex(from);
                if (from != "*" && tr.from < 0) return std::format("{}.from: no state '{}' (states: {}, or \"*\" for any)", tw, from, stateNames());
                if (!tj.contains("to") || !tj["to"].is_string()) return tw + ": needs \"to\": a state name";
                tr.to = stateIndex(tj["to"].get<std::string>());
                if (tr.to < 0) return std::format("{}.to: no state '{}' (states: {})", tw, tj["to"].get<std::string>(), stateNames());
                if (!tj.contains("when") || !tj["when"].is_string())
                    return tw + ": needs \"when\": a condition like \"speed > 2 and not aiming\" or a trigger's name";
                if (auto e = parseCond(tj["when"].get<std::string>(), g, tr.when, tr.triggers); !e.empty())
                    return tw + ".when: " + e;
                if (tj.contains("fade")) {
                    if (!tj["fade"].is_number()) return tw + ".fade must be seconds";
                    tr.fade = std::max(0.f, tj["fade"].get<float>());
                }
                L.transitions.push_back(std::move(tr));
            }
        }
        g.layers.push_back(std::move(L));
    }
    return "";
}

struct Cached {
    std::shared_ptr<const Graph> graph;
    std::string error;
    fs::file_time_type mtime;
    std::chrono::steady_clock::time_point checked;
};
std::unordered_map<std::string, Cached> g_cache;

} // namespace

void setProject(const fs::path& dir) {
    g_project = dir;
    g_cache.clear();
}

std::shared_ptr<const Graph> load(const std::string& rel, std::string& error) {
    auto now = std::chrono::steady_clock::now();
    Cached& c = g_cache[rel];
    if (c.graph || !c.error.empty()) {
        if (now - c.checked < std::chrono::milliseconds(500)) {
            error = c.error;
            return c.graph;
        }
    }
    c.checked = now;
    fs::path p = g_project / rel;
    std::error_code ec;
    fs::file_time_type mt = fs::last_write_time(p, ec);
    if (ec) {
        c.graph.reset();
        c.error = std::format("{}: can't read the graph file (hint: graphs live in the project, e.g. \"anims/humanoid.json\")", rel);
        error = c.error;
        return nullptr;
    }
    if ((c.graph || !c.error.empty()) && mt == c.mtime) {
        error = c.error;
        return c.graph;
    }
    c.mtime = mt;
    std::ifstream in(p);
    auto g = std::make_shared<Graph>();
    g->path = rel;
    try {
        ojson j = ojson::parse(in, nullptr, true, /*ignore_comments=*/true);
        c.error = parseGraph(j, *g);
    } catch (const std::exception& e) {
        c.error = std::format("{}: invalid JSON: {}", rel, e.what());
    }
    c.graph = c.error.empty() ? std::shared_ptr<const Graph>(g) : nullptr;
    error = c.error;
    return c.graph;
}

// ---------- evaluation ----------

struct LayerRun {
    int state = -1;
    float time = 0;              // seconds in this state
    float clipTime = 0;          // clip states: the clip's time
    float phase = 0;             // blend states: shared cycle position 0-1
    float ownTime = 0;           // blend points at the origin (standing clips) play at their own pace
    bool finished = false, wrapped = false;
    Pose from, last;             // the pose frozen when a transition started; last frame's layer pose
    bool fromEmpty = true, lastEmpty = true;
    float fadeLeft = 0, fadeTotal = 0;
    float weight = 0;            // what this layer contributed last frame (report)
};

GraphRun::GraphRun() = default;
GraphRun::~GraphRun() = default;

namespace {

float smooth(float x) { return x * x * (3 - 2 * x); }

float paramValue(const std::string& p, const Inputs& in, const LayerRun& lr, const Graph& g) {
    if (p == "speed") return in.speed;
    if (p == "forward") return in.forward;
    if (p == "strafe") return in.strafe;
    if (p == "turn") return in.turn;
    if (p == "grounded") return in.grounded ? 1.f : 0.f;
    if (p == "aiming") return in.aiming;
    if (p == "time") return lr.time;
    if (p == "finished") return lr.finished ? 1.f : 0.f;
    if (in.triggers) {
        auto k = g.kinds.find(p);
        if (k != g.kinds.end() && k->second == 2) return in.triggers->count(p) ? 1.f : 0.f;
    }
    if (in.params)
        if (auto it = in.params->find(p); it != in.params->end()) return it->second;
    auto d = g.defaults.find(p);
    return d != g.defaults.end() ? d->second : 0.f;
}

bool test(const Cond& c, const Inputs& in, const LayerRun& lr, const Graph& g) {
    if (c.any.empty()) return true;
    for (const auto& all : c.any) {
        bool ok = true;
        for (const Cond::Term& t : all) {
            float v = paramValue(t.param, in, lr, g);
            bool r;
            switch (t.op) {
            case Cond::Term::Truthy: r = v > 0.5f; break;
            case Cond::Term::Not: r = v <= 0.5f; break;
            case Cond::Term::Lt: r = v < t.value; break;
            case Cond::Term::Le: r = v <= t.value; break;
            case Cond::Term::Gt: r = v > t.value; break;
            case Cond::Term::Ge: r = v >= t.value; break;
            case Cond::Term::Eq: r = std::abs(v - t.value) < 1e-4f; break;
            default: r = std::abs(v - t.value) >= 1e-4f; break;
            }
            if (!r) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

// Blend-space weights. 1D: the two neighbours. 2D: gradient-band interpolation (each point's weight falls off
// toward every other point), normalized.
void blendWeights(const GState& st, float x, float y, std::vector<float>& w) {
    size_t n = st.points.size();
    w.assign(n, 0.f);
    if (n == 1) { w[0] = 1; return; }
    if (st.by.empty()) {
        if (x <= st.points.front().x) { w.front() = 1; return; }
        if (x >= st.points.back().x) { w.back() = 1; return; }
        for (size_t i = 0; i + 1 < n; ++i)
            if (x <= st.points[i + 1].x) {
                float span = st.points[i + 1].x - st.points[i].x;
                float f = span > 1e-6f ? (x - st.points[i].x) / span : 0.f;
                w[i] = 1 - f, w[i + 1] = f;
                return;
            }
        return;
    }
    float total = 0;
    for (size_t i = 0; i < n; ++i) {
        float wi = 1;
        float px = x - st.points[i].x, py = y - st.points[i].y;
        for (size_t j = 0; j < n && wi > 0; ++j) {
            if (i == j) continue;
            float dx = st.points[j].x - st.points[i].x, dy = st.points[j].y - st.points[i].y;
            float len2 = dx * dx + dy * dy;
            if (len2 < 1e-8f) continue;
            wi = std::min(wi, std::clamp(1.f - (px * dx + py * dy) / len2, 0.f, 1.f));
        }
        w[i] = wi;
        total += wi;
    }
    if (total <= 1e-6f) { // outside every band: the nearest point
        size_t best = 0;
        float bd = 1e30f;
        for (size_t i = 0; i < n; ++i) {
            float d = (x - st.points[i].x) * (x - st.points[i].x) + (y - st.points[i].y) * (y - st.points[i].y);
            if (d < bd) bd = d, best = i;
        }
        w[best] = 1;
        return;
    }
    for (float& v : w) v /= total;
}

float magnitude(const BlendPoint& p, bool twoD) { return twoD ? std::sqrt(p.x * p.x + p.y * p.y) : std::abs(p.x); }

// The root joint's model-space position in a pose.
float3 rootPos(const SkinData& sk, const Pose& p, int j) {
    float4x4 m = trs(p.t[j], p.r[j], p.s[j]);
    int k = j;
    while (sk.joints[k].parent >= 0) {
        k = sk.joints[k].parent;
        m = trs(p.t[k], p.r[k], p.s[k]) * m;
    }
    return (sk.joints[k].base * m).translation();
}

// Moves joint j so its model-space position is `want` (only its local translation changes).
void placeRoot(const SkinData& sk, Pose& p, int j, float3 want) {
    float4x4 parent;
    std::vector<int> chain;
    for (int k = sk.joints[j].parent; k >= 0; k = sk.joints[k].parent) chain.push_back(k);
    int top = chain.empty() ? j : chain.back();
    parent = sk.joints[top].base;
    for (size_t i = chain.size(); i-- > 0;) parent = parent * trs(p.t[chain[i]], p.r[chain[i]], p.s[chain[i]]);
    p.t[j] = inverse(parent).transformPoint(want);
}

void bind(const SkinData& sk, uint64_t serial, GraphRun& run) {
    const Graph& g = *run.graph;
    run.modelSerial = serial;
    run.error.clear();
    run.layers.clear();
    run.clipIndex.clear();
    run.masks.clear();
    std::string names;
    for (auto& c : sk.clips) names += (names.empty() ? "" : ", ") + c.name;
    for (const GLayer& L : g.layers) {
        run.layers.push_back(std::make_unique<LayerRun>());
        for (const GState& st : L.states) {
            std::vector<int> idx;
            auto find = [&](const std::string& clip) {
                int c = sk.clipIndex(clip);
                if (c < 0 && run.error.empty())
                    run.error = std::format("{}: layer {} state {}: no clip '{}' (clips: {})", g.path, L.name, st.name, clip,
                                            names.empty() ? "none" : names);
                idx.push_back(c);
            };
            if (!st.clip.empty()) find(st.clip);
            for (const BlendPoint& p : st.points) find(p.clip);
            run.clipIndex.push_back(std::move(idx));
        }
        std::vector<uint8_t> m(sk.joints.size(), L.mask.empty() ? 1 : 0);
        if (!L.mask.empty()) {
            int root = -1;
            for (size_t j = 0; j < sk.joints.size(); ++j)
                if (sk.joints[j].name == L.mask) root = (int)j;
            if (root < 0 && run.error.empty()) {
                std::string joints;
                for (auto& J : sk.joints) joints += (joints.empty() ? "" : ", ") + J.name;
                run.error = std::format("{}: layer {}: no joint '{}' for the mask (joints: {})", g.path, L.name, L.mask, joints);
            }
            for (size_t j = 0; j < sk.joints.size(); ++j)
                m[j] = (int)j == root || (sk.joints[j].parent >= 0 && m[sk.joints[j].parent]);
        }
        run.masks.push_back(std::move(m));
    }
}

int stateSlot(const Graph& g, size_t layer, int state) {
    int slot = 0;
    for (size_t l = 0; l < layer; ++l) slot += (int)g.layers[l].states.size();
    return slot + state;
}

} // namespace

void evaluate(const SkinData& sk, uint64_t modelSerial, GraphRun& run, const Inputs& in, Pose& pose, Outputs& out) {
    const Graph& g = *run.graph;
    if (run.modelSerial != modelSerial || run.layers.size() != g.layers.size()) bind(sk, modelSerial, run);
    thread_local Pose layerPose, tmp, ref;
    thread_local std::vector<float> w;
    pose.rest(sk);
    out = {};
    for (size_t li = 0; li < g.layers.size(); ++li) {
        const GLayer& L = g.layers[li];
        LayerRun& lr = *run.layers[li];
        if (lr.state < 0 || lr.state >= (int)L.states.size()) lr.state = L.start;
        // Transitions: the first whose condition holds.
        for (const GTransition& tr : L.transitions) {
            if (tr.from >= 0 ? tr.from != lr.state : tr.to == lr.state) continue;
            if (!test(tr.when, in, lr, g)) continue;
            if (in.triggers)
                for (const std::string& t : tr.triggers) in.triggers->erase(t);
            bool keepPhase = !L.states[lr.state].points.empty() && !L.states[tr.to].points.empty();
            lr.from = lr.last;
            lr.fromEmpty = lr.lastEmpty;
            lr.fadeTotal = lr.fadeLeft = tr.fade;
            lr.state = tr.to;
            lr.time = lr.clipTime = 0;
            if (!keepPhase) lr.phase = 0;
            lr.finished = lr.wrapped = false;
            break;
        }
        const GState& st = L.states[lr.state];
        const std::vector<int>& clips = run.clipIndex[stateSlot(g, li, lr.state)];
        float rate = st.speed * (st.speedParam.empty() ? 1.f : paramValue(st.speedParam, in, lr, g));
        lr.time += in.dt;
        bool empty = st.empty;
        if (!st.clip.empty()) {
            int c = clips.empty() ? -1 : clips[0];
            float dur = c >= 0 ? sk.clips[c].duration : 0.f;
            float prev = lr.clipTime, t = prev + in.dt * rate;
            if (t >= dur) lr.finished = true;
            if (st.loop) lr.clipTime = wrapTime(t, dur, true);
            else lr.clipTime = std::clamp(t, 0.f, dur);
            clipPose(sk, c, lr.clipTime, layerPose);
            if (li == 0) out.clip = c, out.clipTime = lr.clipTime, out.finished = lr.finished;
            if (st.rootMotion && li == 0 && c >= 0 && in.rootJoint >= 0) {
                // Root motion: how far the root moved in the clip this frame (across the loop seam if it wrapped);
                // the root itself stays where it was at the clip's start, so the entity carries the body.
                auto at = [&](float time) {
                    clipPose(sk, c, time, tmp);
                    return rootPos(sk, tmp, in.rootJoint);
                };
                float3 p0 = at(0.f), now = rootPos(sk, layerPose, in.rootJoint);
                float3 d = st.loop && lr.clipTime < prev ? (at(dur) - at(prev)) + (now - p0) : now - at(prev);
                out.rootDelta = float3{d.x, 0, d.z};
                placeRoot(sk, layerPose, in.rootJoint, {p0.x, now.y, p0.z});
            }
        } else if (!st.points.empty()) {
            bool twoD = !st.by.empty();
            float x = paramValue(st.bx, in, lr, g), y = twoD ? paramValue(st.by, in, lr, g) : 0.f;
            blendWeights(st, x, y, w);
            // Cycle length and playback rate from the moving points (those away from the origin).
            float wMove = 0, cyc = 0, ref = 0, minMag = 1e30f;
            for (size_t i = 0; i < st.points.size(); ++i) {
                float mag = magnitude(st.points[i], twoD);
                if (mag < 1e-4f || clips[i] < 0) continue;
                minMag = std::min(minMag, mag);
                wMove += w[i];
                cyc += w[i] * sk.clips[clips[i]].duration;
                ref += w[i] * mag;
            }
            float r = 1;
            if (st.matchSpeed && minMag < 1e29f) {
                float m = twoD ? std::sqrt(x * x + y * y) : std::abs(x);
                float refMag = wMove > 1e-4f ? ref / wMove : minMag;
                r = m < minMag ? std::max(m / minMag, 0.5f) : m / std::max(refMag, 1e-3f);
            }
            cyc = wMove > 1e-4f ? cyc / wMove : 1.f;
            float ph = lr.phase + in.dt * rate * r / std::max(cyc, 1e-3f);
            if (ph >= 1) lr.wrapped = lr.finished = true;
            lr.phase = std::fmod(std::max(ph, 0.f), 1.f);
            lr.ownTime += in.dt * rate;
            float total = 0;
            int dominant = -1;
            float best = -1;
            for (size_t i = 0; i < st.points.size(); ++i) {
                if (w[i] <= 1e-4f) continue;
                int c = clips[i];
                float dur = c >= 0 ? sk.clips[c].duration : 0.f;
                bool still = magnitude(st.points[i], twoD) < 1e-4f || !st.sync;
                float t = still ? wrapTime(lr.ownTime, dur, true) : lr.phase * dur;
                clipPose(sk, c, t, tmp);
                if (total <= 0) layerPose = tmp;
                else blendInto(layerPose, tmp, w[i] / (total + w[i]));
                total += w[i];
                if (w[i] > best) best = w[i], dominant = (int)i;
            }
            if (total <= 0) layerPose.rest(sk);
            if (li == 0 && dominant >= 0) {
                int c = clips[dominant];
                float dur = c >= 0 ? sk.clips[c].duration : 0.f;
                bool still = magnitude(st.points[dominant], twoD) < 1e-4f || !st.sync;
                out.clip = c, out.clipTime = still ? wrapTime(lr.ownTime, dur, true) : lr.phase * dur;
            }
        }
        // Cross-fade out of the pose the layer had when the transition started.
        float presence = empty ? 0.f : 1.f;
        if (lr.fadeLeft > 0) {
            lr.fadeLeft = std::max(0.f, lr.fadeLeft - in.dt);
            float f = smooth(lr.fadeLeft / std::max(lr.fadeTotal, 1e-4f)); // weight of the old pose
            if (!empty && !lr.fromEmpty && lr.from.t.size() == layerPose.t.size()) blendInto(layerPose, lr.from, f);
            else if (empty && !lr.fromEmpty && lr.from.t.size() == sk.joints.size()) layerPose = lr.from, presence = f, empty = false;
            else if (!empty && lr.fromEmpty) presence = 1 - f;
        }
        if (!empty) lr.last = layerPose;
        lr.lastEmpty = empty;
        if (st.rootMotion && li == 0) out.rootWeight = presence;
        // Combine.
        float lw = (li == 0 ? 1.f : L.weight * (L.weightParam.empty() ? 1.f : paramValue(L.weightParam, in, lr, g))) * presence;
        lw = std::clamp(lw, 0.f, 1.f);
        lr.weight = lw;
        if (li == 0) {
            if (!empty) pose = layerPose;
            continue;
        }
        if (empty || lw <= 1e-4f) continue;
        const std::vector<uint8_t>& mask = run.masks[li];
        if (L.additive) {
            // Added on top: each joint's change from the clip's first frame.
            int c = st.clip.empty() ? (clips.empty() ? -1 : clips[0]) : clips[0];
            clipPose(sk, c, 0.f, ref);
            for (size_t j = 0; j < pose.t.size(); ++j) {
                if (!mask[j]) continue;
                quat delta = normalize(conj(ref.r[j]) * layerPose.r[j]);
                pose.r[j] = normalize(pose.r[j] * nlerp(quat{}, delta, lw));
                pose.t[j] = pose.t[j] + (layerPose.t[j] - ref.t[j]) * lw;
            }
        } else {
            for (size_t j = 0; j < pose.t.size(); ++j) {
                if (!mask[j]) continue;
                pose.t[j] = lerp3(pose.t[j], layerPose.t[j], lw);
                pose.s[j] = lerp3(pose.s[j], layerPose.s[j], lw);
                pose.r[j] = nlerp(pose.r[j], layerPose.r[j], lw);
            }
        }
    }
    out.rootDelta = out.rootDelta * out.rootWeight;
}

std::vector<LayerReport> report(const GraphRun& run) {
    std::vector<LayerReport> r;
    if (!run.graph) return r;
    for (size_t i = 0; i < run.graph->layers.size() && i < run.layers.size(); ++i) {
        const GLayer& L = run.graph->layers[i];
        const LayerRun& lr = *run.layers[i];
        int s = lr.state < 0 ? L.start : lr.state;
        r.push_back({L.name, L.states[s].name, lr.time, lr.weight});
    }
    return r;
}

} // namespace kairn::anim
