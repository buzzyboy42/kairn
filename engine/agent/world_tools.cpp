// MCP `query` and `edit`: find entities, and change the world through the scene file (or live).
// Entity fields are still parsed only by props.cpp: edits merge JSON, then validate with applyProps/applyEnv.
#include "agent/world_tools.h"

#include "app/engine.h"
#include "core/log.h"
#include "world/props.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <format>
#include <fstream>
#include <sstream>

using json = nlohmann::json;
using ojson = nlohmann::ordered_json;
namespace fs = std::filesystem;

namespace kairn {
namespace {

constexpr auto kTimeout = std::chrono::seconds(10);

ToolResult busy() {
    return {"engine main thread did not respond within 10 s (frame stalled?). Try again shortly.", true};
}

bool globMatch(const char* p, const char* s) {
    for (; *p; ++p, ++s) {
        if (*p == '*') {
            while (p[1] == '*') ++p;
            if (!p[1]) return true;
            for (; *s; ++s)
                if (globMatch(p + 1, s)) return true;
            return false;
        }
        if (!*s || (*p != '?' && *p != *s)) return false;
    }
    return !*s;
}

std::string fmt2(float v) {
    std::string s = std::format("{:.2f}", v);
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    return s == "-0" ? "0" : s;
}

std::string what(flecs::entity e) {
    std::string w;
    if (const Primitive* p = e.try_get<Primitive>()) w = p->kind == PrimitiveKind::Cube ? "cube" : p->kind == PrimitiveKind::Sphere ? "sphere" : "plane";
    if (const ModelRef* m = e.try_get<ModelRef>()) w = m->path;
    if (e.has<Camera>()) w += w.empty() ? "camera" : "+camera";
    return w.empty() ? "empty" : w;
}

// --- Scene file text --------------------------------------------------------------------------

std::string readText(const fs::path& p, bool& ok) {
    std::ifstream in(p);
    ok = (bool)in;
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool writeText(const fs::path& p, const std::string& text, std::string& err) {
    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!out) { err = "cannot write " + tmp.string(); return false; }
        out << text;
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) { err = "cannot replace " + p.string() + ": " + ec.message(); return false; }
    return true;
}

// One-line JSON with a space after ':' and ',' (the scene file's style).
void inlineJson(const ojson& j, std::string& out) {
    if (j.is_object()) {
        out += '{';
        bool first = true;
        for (auto& [k, v] : j.items()) {
            if (!first) out += ", ";
            first = false;
            out += json(k).dump() + ": ";
            inlineJson(v, out);
        }
        out += '}';
    } else if (j.is_array()) {
        out += '[';
        for (size_t i = 0; i < j.size(); ++i) {
            if (i) out += ", ";
            inlineJson(j[i], out);
        }
        out += ']';
    } else {
        out += j.dump();
    }
}

// Inline when it fits in ~110 columns, otherwise one member per line (nested the same way).
void prettyJson(const ojson& j, std::string& out, int indent, size_t col) {
    std::string flat;
    inlineJson(j, flat);
    if (col + flat.size() <= 110 || !(j.is_object() || j.is_array()) || j.empty()) {
        out += flat;
        return;
    }
    std::string pad(indent + 2, ' ');
    out += j.is_object() ? "{\n" : "[\n";
    size_t i = 0;
    for (auto it = j.begin(); it != j.end(); ++it, ++i) {
        std::string line = pad;
        if (j.is_object()) line += json(it.key()).dump() + ": ";
        out += line;
        prettyJson(*it, out, indent + 2, line.size());
        out += i + 1 < j.size() ? ",\n" : "\n";
    }
    out += std::string(indent, ' ') + (j.is_object() ? "}" : "]");
}

// Canonical scene file: env on one line, one entity per line with aligned values, other keys kept.
std::string formatScene(const ojson& doc) {
    std::string s = "{\n";
    std::vector<std::string> parts;
    size_t pad = 0;
    if (doc.contains("entities"))
        for (auto& [k, _] : doc["entities"].items()) pad = std::max(pad, json(k).dump().size() + 1);
    for (auto& [key, v] : doc.items()) {
        std::string p = "  " + json(key).dump() + ": ";
        if (key == "entities" && v.is_object()) {
            p += "{\n";
            size_t i = 0;
            for (auto& [name, props] : v.items()) {
                std::string n = json(name).dump() + ":";
                p += "    " + n + std::string(pad + 1 - n.size(), ' ');
                inlineJson(props, p);
                p += ++i < v.size() ? ",\n" : "\n";
            }
            p += "  }";
        } else {
            prettyJson(v, p, 2, p.size());
        }
        parts.push_back(p);
    }
    for (size_t i = 0; i < parts.size(); ++i) s += parts[i] + (i + 1 < parts.size() ? ",\n" : "\n");
    return s + "}\n";
}

// New entities list fields in the order people write them (JSON objects from the request arrive sorted).
ojson canonicalOrder(const ojson& props) {
    static const char* kOrder[] = {"primitive", "model", "building", "pos", "ground", "rot", "scale", "material", "body", "character", "vehicle", "animation", "brain", "population", "traffic", "water", "sound", "camera"};
    ojson out = ojson::object();
    for (const char* k : kOrder)
        if (props.contains(k)) out[k] = props[k];
    for (auto& [k, v] : props.items())
        if (!out.contains(k)) out[k] = v;
    return out;
}

// --- Undo ------------------------------------------------------------------------------------

struct LiveRestore {
    std::string name;
    bool existed = false;
    json props; // state before the edit
    bool existsAfter = false;
    json after; // state after it (for redo)
};
struct FileChange {
    fs::path path;
    bool existed = false; // before the edit
    std::string before, after;
};
struct UndoEntry {
    std::vector<FileChange> files;
    std::vector<LiveRestore> live;
    std::string summary;
};
std::deque<UndoEntry> g_undo; // main thread only
std::deque<UndoEntry> g_redo; // undone entries; cleared by any new edit

void restoreLive(World& world, const std::vector<LiveRestore>& live) {
    for (auto it = live.rbegin(); it != live.rend(); ++it) {
        if (it->existed) {
            flecs::entity e = world.spawn(it->name);
            resetProps(e);
            applyProps(world, e, it->props);
        } else if (flecs::entity e = world.find(it->name)) {
            e.destruct();
        }
    }
}

// After writing files: reload the scene and/or the changed cells synchronously.
void reloadWritten(Engine& eng, const std::vector<FileChange>& files) {
    bool scene = false, cells = false;
    std::error_code ec;
    for (const FileChange& f : files) {
        if (fs::equivalent(f.path, eng.sceneFile, ec)) scene = true;
        else {
            eng.streaming.onFileChanged(f.path);
            cells = true;
        }
    }
    if (scene) eng.reloadScene();
    if (cells) eng.streaming.update(eng.world, eng.streamingFocus(), true);
}

ToolResult undo(Engine& eng) {
    if (g_undo.empty()) return {"nothing to undo", true};
    UndoEntry& u = g_undo.back();
    for (const FileChange& f : u.files) {
        bool ok;
        std::string now = readText(f.path, ok);
        if (now != f.after)
            return {f.path.filename().string() + " changed since that edit (by hand?); undo refused. Edit it directly instead.",
                    true};
    }
    for (const FileChange& f : u.files) {
        std::string err;
        std::error_code ec;
        if (!f.existed) fs::remove(f.path, ec);
        else if (!writeText(f.path, f.before, err)) return {err, true};
    }
    reloadWritten(eng, u.files);
    restoreLive(eng.world, u.live);
    std::string s = "undid: " + u.summary;
    g_redo.push_back(std::move(u));
    g_undo.pop_back();
    return {s + std::format(" ({} more undo step{})", g_undo.size(), g_undo.size() == 1 ? "" : "s")};
}

ToolResult redo(Engine& eng) {
    if (g_redo.empty()) return {"nothing to redo", true};
    UndoEntry& u = g_redo.back();
    for (const FileChange& f : u.files) {
        bool ok;
        if (readText(f.path, ok) != f.before)
            return {f.path.filename().string() + " changed since that undo (by hand?); redo refused. Edit it directly instead.",
                    true};
    }
    for (const FileChange& f : u.files) {
        std::string err;
        std::error_code ec;
        if (f.after.empty()) fs::remove(f.path, ec); // the edit removed an emptied cell file
        else if (!writeText(f.path, f.after, err)) return {err, true};
    }
    reloadWritten(eng, u.files);
    for (const LiveRestore& r : u.live) {
        if (r.existsAfter) {
            flecs::entity e = eng.world.spawn(r.name);
            resetProps(e);
            applyProps(eng.world, e, r.after);
        } else if (flecs::entity e = eng.world.find(r.name)) {
            e.destruct();
        }
    }
    std::string s = "redid: " + u.summary;
    g_undo.push_back(std::move(u));
    g_redo.pop_back();
    return {s + std::format(" ({} more redo step{})", g_redo.size(), g_redo.size() == 1 ? "" : "s")};
}

// --- Edit ------------------------------------------------------------------------------------

struct LiveOp {
    enum Kind { Set, Spawn, Destroy, Env } kind;
    std::string name;
    json props;
};

std::string checkModel(Engine& eng, const json& props) {
    if (props.is_object() && props.contains("model") && props["model"].is_string()) {
        std::string m = props["model"].get<std::string>();
        std::error_code ec;
        if (!m.empty() && !fs::exists(eng.projectDir / m, ec))
            return std::format("model file '{}' not found in the project (paths are relative to {})", m,
                               eng.projectDir.filename().string());
    }
    return "";
}

// A JSON file the edit reads and maybe rewrites: the scene file or a cell file.
struct EditDoc {
    fs::path path;
    std::string label; // "scene" or "world/cells/3_-2.json"
    bool existed = false, comments = false, changed = false;
    std::string before;
    ojson doc = ojson::object();
};

ToolResult edit(Engine& eng, const json& args) {
    if (args.value("undo", false)) return undo(eng);
    if (args.value("redo", false)) return redo(eng);
    if (!args.contains("ops") || !args["ops"].is_array() || args["ops"].empty())
        return {"'ops' must be a non-empty array, e.g. [{\"op\":\"set\",\"name\":\"crate\",\"props\":{\"pos\":[0,1,0]}}]", true};
    bool liveMode = args.value("live", false);
    World& world = eng.world;

    std::map<std::string, EditDoc> docs; // by path
    std::string loadError;
    auto openDoc = [&](const fs::path& path, const std::string& label) -> EditDoc* {
        auto [it, fresh] = docs.try_emplace(path.string());
        EditDoc& d = it->second;
        if (!fresh) return &d;
        d.path = path;
        d.label = label;
        std::error_code ec;
        if (fs::exists(path, ec)) {
            bool ok;
            d.before = readText(path, ok);
            d.existed = true;
            try {
                d.doc = ojson::parse(d.before, nullptr, true, true);
            } catch (const std::exception&) {
                loadError = label + " has a JSON error; fix it first (see `logs`)";
                return nullptr;
            }
            try { (void)ojson::parse(d.before); } catch (const std::exception&) { d.comments = true; }
        }
        if (!d.doc.contains("entities")) d.doc["entities"] = ojson::object();
        return &d;
    };
    EditDoc* scene = nullptr;
    if (!liveMode && !eng.sceneFile.empty()) {
        scene = openDoc(eng.sceneFile, "scene");
        if (!scene) return {loadError, true};
    }
    bool streamingOn = eng.streaming.active(world);
    auto cellDoc = [&](Streaming::CellKey k) { return openDoc(eng.streaming.cellFile(k), eng.streaming.cellName(k)); };
    // Which file an existing entity lives in (nullptr: live/script-spawned, or not found).
    auto homeOf = [&](const std::string& n) -> EditDoc* {
        for (auto& [_, d] : docs)
            if (d.doc["entities"].contains(n)) return &d;
        if (liveMode) return nullptr;
        if (auto k = eng.streaming.cellOf(n)) {
            EditDoc* d = cellDoc(*k);
            if (d && d->doc["entities"].contains(n)) return d;
        }
        return nullptr;
    };

    std::vector<LiveOp> live;
    std::vector<std::string> done, notes;
    std::set<std::pair<EditDoc*, std::string>> touched; // file entities to validate
    std::set<std::string> sections;                     // scene keys changed: env, terrain, streaming
    std::set<std::string> spawnedNames;

    auto opError = [](size_t i, const json& op, const std::string& msg) {
        return ToolResult{std::format("op {} ({}): {}. Nothing was applied.", i + 1, op.dump(), msg), true};
    };

    for (size_t i = 0; i < args["ops"].size(); ++i) {
        const json& op = args["ops"][i];
        if (!op.is_object() || !op.contains("op") || !op["op"].is_string())
            return opError(i, op, "each op needs \"op\": set, spawn, destroy, copy, env, terrain, roads or streaming");
        std::string kind = op["op"].get<std::string>();
        bool section = kind == "env" || kind == "terrain" || kind == "streaming" || kind == "roads";
        std::string name = op.value("name", std::string());
        json props = op.contains("props") ? op["props"] : json::object();
        if (!props.is_object() && !((kind == "terrain" || kind == "roads") && props.is_null()))
            return opError(i, op, "'props' must be an object");
        if (!section && name.empty()) return opError(i, op, "'name' is required");
        if (std::string e = checkModel(eng, props); !e.empty()) return opError(i, op, e);

        // Optional target cell: "cell": true (from props.pos) or [cx, cz].
        EditDoc* target = nullptr;
        if (op.contains("cell")) {
            if (liveMode || !scene) return opError(i, op, "'cell' needs a saved edit (not live)");
            if (!streamingOn) return opError(i, op, "'cell' needs streaming: add a \"streaming\" section (op streaming)");
            const json& c = op["cell"];
            Streaming::CellKey key;
            if (c.is_boolean() && c.get<bool>()) {
                if (!props.contains("pos") || !props["pos"].is_array() || props["pos"].size() != 3)
                    return opError(i, op, "\"cell\": true picks the cell from props.pos; give pos or \"cell\": [cx, cz]");
                key = eng.streaming.cellAt(props["pos"][0].get<float>(), props["pos"][2].get<float>());
            } else if (c.is_array() && c.size() == 2 && c[0].is_number_integer() && c[1].is_number_integer()) {
                key = {c[0].get<int>(), c[1].get<int>()};
            } else {
                return opError(i, op, "'cell' must be true or [cx, cz] (integers), got " + c.dump());
            }
            target = cellDoc(key);
            if (!target) return opError(i, op, loadError);
        }

        EditDoc* home = name.empty() ? nullptr : homeOf(name);
        if (!loadError.empty()) return opError(i, op, loadError);
        bool existsWorld = !name.empty() && (bool)world.find(name);
        if (!home && target && target->doc["entities"].contains(name)) home = target;
        bool exists = existsWorld || home || spawnedNames.count(name);

        if (kind == "set") {
            if (!exists)
                return opError(i, op, "no entity named '" + name +
                                          "' (use `query` to list names; an entity in an unloaded cell needs \"cell\": [cx, cz])");
            if (home) {
                home->doc["entities"][name].merge_patch(ojson::parse(props.dump()));
                touched.insert({home, name});
                home->changed = true;
            } else {
                live.push_back({LiveOp::Set, name, props});
                if (!liveMode) notes.push_back(name + " is script-spawned: edited live only");
            }
            done.push_back("set " + name);
        } else if (kind == "spawn" || kind == "copy") {
            std::string newName = name;
            ojson src = ojson::parse(props.dump());
            if (kind == "copy") {
                newName = op.value("as", std::string());
                if (newName.empty()) return opError(i, op, "copy needs \"as\": the new entity's name");
                if (!exists) return opError(i, op, "no entity named '" + name + "' to copy");
                ojson base = home ? home->doc["entities"][name] : ojson::parse(getProps(world, world.find(name)).dump());
                base.erase("name");
                base.merge_patch(ojson::parse(props.dump()));
                src = base;
                // A copy stays in its source's file unless a cell is given.
                if (!target && home) target = home;
            }
            if (world.find(newName) || homeOf(newName) || spawnedNames.count(newName))
                return opError(i, op, "an entity named '" + newName + "' already exists (op set changes it)");
            spawnedNames.insert(newName);
            EditDoc* dst = target ? target : scene;
            if (dst) {
                dst->doc["entities"][newName] = kind == "copy" ? src : canonicalOrder(src);
                touched.insert({dst, newName});
                dst->changed = true;
            } else {
                live.push_back({LiveOp::Spawn, newName, json::parse(src.dump())});
            }
            done.push_back((kind == "copy" ? "copied " + name + " as " : "spawned ") + newName +
                           (dst && dst != scene ? " in " + dst->label : ""));
        } else if (kind == "destroy") {
            if (!exists) return opError(i, op, "no entity named '" + name + "'");
            if (home) {
                home->doc["entities"].erase(name);
                touched.erase({home, name});
                home->changed = true;
            } else {
                live.push_back({LiveOp::Destroy, name, {}});
            }
            done.push_back("destroyed " + name);
        } else if (section) {
            if (kind != "env" && (liveMode || !scene))
                return opError(i, op, kind + " edits are saved to the scene file (for live-only changes use Luau terrain.settings)");
            if (scene) {
                ojson& sec = scene->doc[kind];
                if (props.is_null()) scene->doc.erase(kind); // remove the terrain / all roads
                else {
                    if (!sec.is_object()) sec = ojson::object();
                    sec.merge_patch(ojson::parse(props.dump()));
                }
                sections.insert(kind);
                scene->changed = true;
            } else {
                live.push_back({LiveOp::Env, "", props});
            }
            done.push_back(kind);
        } else {
            return opError(i, op, "unknown op '" + kind + "' (valid: set, spawn, destroy, copy, env, terrain, roads, streaming)");
        }
    }

    // Validate everything on scratch copies before touching the real world or any file.
    {
        World scratch;
        for (const auto& [d, n] : touched) {
            flecs::entity e = scratch.spawn(n);
            if (std::string err = applyProps(scratch, e, json::parse(d->doc["entities"][n].dump())); !err.empty())
                return {"entity '" + n + "' (" + d->label + "): " + err + ". Nothing was applied.", true};
        }
        if (sections.count("env")) {
            Environment env;
            if (std::string err = applyEnv(env, json::parse(scene->doc["env"].dump())); !err.empty())
                return {"env: " + err + ". Nothing was applied.", true};
        }
        if (sections.count("terrain") && scene->doc.contains("terrain")) {
            TerrainDesc td;
            if (std::string err = applyTerrain(td, json::parse(scene->doc["terrain"].dump())); !err.empty())
                return {"terrain: " + err + ". Nothing was applied.", true};
        }
        if (sections.count("roads") && scene->doc.contains("roads")) {
            std::vector<RoadDesc> rd;
            if (std::string err = applyRoads(rd, json::parse(scene->doc["roads"].dump())); !err.empty())
                return {err + ". Nothing was applied.", true};
        }
        if (sections.count("streaming")) {
            StreamingSettings ss;
            if (std::string err = applyStreaming(ss, json::parse(scene->doc["streaming"].dump())); !err.empty())
                return {"streaming: " + err + ". Nothing was applied.", true};
        }
        Environment liveEnv = world.env;
        for (const LiveOp& l : live) {
            if (l.kind == LiveOp::Set || l.kind == LiveOp::Spawn) {
                flecs::entity e = scratch.spawn("__check_" + l.name);
                if (flecs::entity cur = world.find(l.name); cur && l.kind == LiveOp::Set)
                    applyProps(scratch, e, getProps(world, cur));
                if (std::string err = applyProps(scratch, e, l.props); !err.empty())
                    return {"entity '" + l.name + "': " + err + ". Nothing was applied.", true};
            } else if (l.kind == LiveOp::Env) {
                if (std::string err = applyEnv(liveEnv, l.props); !err.empty())
                    return {"env: " + err + ". Nothing was applied.", true};
            }
        }
    }

    // Commit: files first (then a synchronous reload), then live ops.
    UndoEntry u;
    std::string fileNote;
    for (auto& [_, d] : docs) {
        if (!d.changed) continue;
        std::error_code ec;
        bool emptyCell = &d != scene && d.doc["entities"].empty() && d.doc.size() == 1;
        std::string text = emptyCell ? "" : formatScene(d.doc);
        std::string err;
        if (&d != scene) fs::create_directories(d.path.parent_path(), ec);
        if (emptyCell) fs::remove(d.path, ec); // last entity of a cell destroyed: the file goes too
        else if (!writeText(d.path, text, err)) {
            // Roll back files already written.
            for (const FileChange& f : u.files) {
                std::string e2;
                if (f.existed) writeText(f.path, f.before, e2);
                else fs::remove(f.path, ec);
            }
            return {err + ". Nothing was applied.", true};
        }
        u.files.push_back({d.path, d.existed, d.before, text});
        if (d.comments) notes.push_back("comments in " + d.label + " were removed (edit rewrites it)");
    }
    // Cell entities belong to their file, not to where they stand: warn when one is moved out of its cell.
    for (const auto& [d, n] : touched) {
        if (d == scene || !streamingOn) continue;
        const ojson& e = d->doc["entities"][n];
        if (!e.contains("pos") || !e["pos"].is_array() || e["pos"].size() != 3) continue;
        auto k = eng.streaming.cellAt(e["pos"][0].get<float>(), e["pos"][2].get<float>());
        if (eng.streaming.cellName(k) != d->label)
            notes.push_back(std::format("{} now stands in cell {}_{} but stays in {} (it loads with that cell); "
                                        "to move it, copy with \"cell\": true and destroy the old one",
                                        n, k.first, k.second, d->label));
    }
    if (!u.files.empty()) {
        reloadWritten(eng, u.files);
        if (scene && scene->changed) fileNote = " | " + eng.scene.status();
        if (sections.count("terrain") || sections.count("roads"))
            notes.push_back("terrain and roads rebuild in the background (see `status`)");
    }
    for (const LiveOp& l : live) {
        if (l.kind == LiveOp::Env) {
            applyEnv(world.env, l.props);
            continue;
        }
        flecs::entity e = world.find(l.name);
        LiveRestore r{l.name, (bool)e, e ? getProps(world, e) : json()};
        if (l.kind == LiveOp::Destroy) {
            e.destruct();
        } else {
            if (!e) e = world.spawn(l.name);
            applyProps(world, e, l.props);
        }
        u.live.push_back(std::move(r));
    }
    for (LiveRestore& r : u.live) { // final state of each live-edited entity, for redo
        flecs::entity e = world.find(r.name);
        r.existsAfter = (bool)e;
        r.after = e ? getProps(world, e) : json();
    }

    std::string summary;
    if (done.size() > 8) { // big batches: counts, not a list
        std::map<std::string, int> verbs;
        for (const std::string& d : done) verbs[d.substr(0, d.find(' '))]++;
        for (auto& [v, n] : verbs) summary += (summary.empty() ? "" : ", ") + std::format("{} {}", v, n);
        std::set<std::string> files;
        for (const FileChange& f : u.files) files.insert(f.path.filename().string());
        if (!files.empty()) summary += std::format(" in {} file{}", files.size(), files.size() == 1 ? "" : "s");
    } else {
        for (size_t i = 0; i < done.size(); ++i) summary += (i ? ", " : "") + done[i];
    }
    u.summary = summary;
    bool hasLiveEnv = std::any_of(live.begin(), live.end(), [](const LiveOp& l) { return l.kind == LiveOp::Env; });
    if (!u.files.empty() || !u.live.empty()) {
        g_redo.clear();
        g_undo.push_back(std::move(u));
        if (g_undo.size() > 32) g_undo.pop_front();
    }
    std::string s = "ok: " + summary + (liveMode ? " (live only, not saved)" : "") + fileNote;
    if (hasLiveEnv) notes.push_back("live env changes are not undoable");
    for (auto& n : notes) s += "\nnote: " + n;
    return {s};
}

// --- Query -----------------------------------------------------------------------------------

ToolResult query(Engine& eng, const json& args) {
    World& world = eng.world;
    if (args.value("env", false)) return {getEnv(world.env).dump()};

    std::string pattern = args.value("name", std::string("*"));
    std::optional<float3> center;
    float radius = 0;
    if (args.contains("near")) {
        const json& n = args["near"];
        if (!n.is_array() || n.size() != 4)
            return {"'near' must be [x, y, z, radius], got " + n.dump(), true};
        for (auto& v : n)
            if (!v.is_number()) return {"'near' must contain numbers, got " + n.dump(), true};
        center = float3{n[0].get<float>(), n[1].get<float>(), n[2].get<float>()};
        radius = n[3].get<float>();
    }
    std::string has = args.value("has", std::string());
    if (!has.empty() && has != "model" && has != "primitive" && has != "camera" && has != "material")
        return {"'has' must be one of: model, primitive, camera, material", true};
    int limit = std::clamp(args.value("limit", 50), 1, 1000);

    struct Row { std::string name, src, what; float3 pos; float dist; flecs::entity e; };
    std::vector<Row> rows;
    world.ecs().each([&](flecs::entity e, const Transform& t) {
        const char* nm = e.name().c_str();
        if (!nm || !*nm || !globMatch(pattern.c_str(), nm)) return;
        if (has == "model" && !e.has<ModelRef>()) return;
        if (has == "primitive" && !e.has<Primitive>()) return;
        if (has == "camera" && !e.has<Camera>()) return;
        if (has == "material" && !e.has<Material>()) return;
        float d = center ? length(t.pos - *center) : 0;
        if (center && d > radius) return;
        std::string src = e.has<SceneOwned>() ? "scene" : "script";
        if (const CellOwned* c = e.try_get<CellOwned>()) src = std::format("cell {}_{}", c->cx, c->cz);
        rows.push_back({nm, src, what(e), t.pos, d, e});
    });
    if (rows.empty()) return {"no entities match"};
    if (rows.size() == 1 && pattern.find_first_of("*?") == std::string::npos) {
        json p = getProps(world, rows[0].e);
        return {std::format("{} ({}): {}", rows[0].name, rows[0].src, p.dump())};
    }
    std::sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) { return center ? a.dist < b.dist : a.name < b.name; });
    size_t nameW = 4, whatW = 4;
    for (size_t i = 0; i < rows.size() && i < (size_t)limit; ++i) {
        nameW = std::max(nameW, rows[i].name.size());
        whatW = std::max(whatW, rows[i].what.size());
    }
    std::string s = std::format("{} match{}{}\n", rows.size(), rows.size() == 1 ? "" : "es",
                                rows.size() > (size_t)limit ? std::format(", showing {}", limit) : "");
    for (size_t i = 0; i < rows.size() && i < (size_t)limit; ++i) {
        const Row& r = rows[i];
        s += std::format("{:<{}}  {:<9}  {:<{}}  [{}, {}, {}]", r.name, nameW, r.src, r.what, whatW, fmt2(r.pos.x),
                         fmt2(r.pos.y), fmt2(r.pos.z));
        if (center) s += std::format("  {}m", fmt2(r.dist));
        s += '\n';
    }
    s.pop_back();
    return {s};
}

} // namespace

ToolResult queryTool(Engine& eng, const json& args) {
    auto r = eng.mainQueue.call<ToolResult>([&eng, args] { return query(eng, args); }, kTimeout);
    return r ? *r : busy();
}

ToolResult applyEdit(Engine& eng, const json& args) { return edit(eng, args); }

size_t undoDepth() { return g_undo.size(); }
size_t redoDepth() { return g_redo.size(); }

ToolResult editTool(Engine& eng, const json& args) {
    auto r = eng.mainQueue.call<ToolResult>([&eng, args] { return edit(eng, args); }, kTimeout);
    return r ? *r : busy();
}

} // namespace kairn
