// Saved games (docs/save.md). See save.h for what a snapshot holds.
#include "save/save.h"
#include "platform/os.h"

#include "ai/population.h"
#include "core/log.h"
#include "physics/physics.h"
#include "script/script.h"
#include "vehicle/vehicles.h"
#include "world/body.h"
#include "world/props.h"
#include "world/world.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace kairn::save {

namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;
constexpr int kVersion = 1;
constexpr int kRetryFrames = 180; // velocities and seats wait this long for their bodies

fs::path g_dir;
std::string g_project;
std::optional<std::string> g_loadRequest;
std::set<std::string> g_removed;     // scene/cell entities the game destroyed: kept gone when cells reload
std::map<std::string, json> g_place;  // saved placements for entities not loaded yet (their cell is far away)
struct Pending {
    json value;
    int frames = 0;
};
std::map<std::string, Pending> g_velocity, g_seat;
std::string g_last; // for status

bool validSlot(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s)
        if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-')) return false;
    return true;
}
std::string slotError(const std::string& what, const std::string& slot) {
    return what + ": slot '" + slot + "' must be 1-64 letters, digits, _ or - (e.g. \"quick\", \"slot1\")";
}
fs::path fileOf(const std::string& slot) { return g_dir / (slot + ".json"); }

std::string isoNow() {
    std::time_t t = std::time(nullptr);
    std::tm tm = os::utc(t);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

json vec(float3 v) { return {v.x, v.y, v.z}; }
float3 toVec(const json& j) { return {j[0].get<float>(), j[1].get<float>(), j[2].get<float>()}; }

bool fromFile(flecs::entity e) {
    if (e.has<SceneOwned>()) return true;
    const CellOwned* c = e.try_get<CellOwned>();
    return c && !c->generated;
}

// A file entity's saved state: where it is, and the runtime props that change in play (health, weapon).
bool place(World& world, flecs::entity e, const json& o) {
    Transform t = e.has<Transform>() ? *e.try_get<Transform>() : Transform{};
    if (o.contains("pos")) t.pos = toVec(o["pos"]);
    if (o.contains("rot") && o["rot"].size() == 4)
        t.rot = normalize(quat{o["rot"][0].get<float>(), o["rot"][1].get<float>(), o["rot"][2].get<float>(),
                               o["rot"][3].get<float>()});
    e.set<Transform>(t); // physics sees the move and teleports the body or character
    if (o.contains("props"))
        if (std::string err = applyProps(world, e, o["props"]); !err.empty())
            log::warn("save", "'{}': saved props not restored: {}", e.name().c_str(), err);
    return true;
}
} // namespace

void init(const fs::path& dir, const std::string& project) {
    g_dir = dir;
    g_project = project;
}
const fs::path& dir() { return g_dir; }

std::string write(World& world, Physics& physics, const EngineClock& clock, const std::string& slot, const json& opts,
                  const json& scriptData, json& info) {
    if (!validSlot(slot)) return slotError("save.write", slot);
    auto t0 = std::chrono::steady_clock::now();
    json snap = {{"kairn_save", kVersion},
                 {"project", g_project},
                 {"slot", slot},
                 {"label", opts.is_object() ? opts.value("label", std::string()) : std::string()},
                 {"saved", isoNow()},
                 {"game_time", clock.time},
                 {"env", getEnv(world.env)}};
    json entities = json::object(), drivers = json::object();
    int spawned = 0, moved = 0;
    world.ecs().each([&](flecs::entity e, const Transform& t) {
        if (!e.name() || e.has<RoadPiece>() || e.has<HlodProxy>()) return;
        if (const CellOwned* c = e.try_get<CellOwned>(); c && c->generated) return; // scatter
        if (vehicles::isTraffic(e.id()) || population::isMember(e.id())) return; // ambient, regenerated
        if (e.has<NetSpawned>()) return; // another player's character (multiplayer): not part of this game
        std::string name = e.name().c_str();
        json o;
        if (!fromFile(e)) {
            o["spawn"] = getProps(world, e); // made by a script: recreate it whole
            if (e.has<Ragdolled>() && !o["spawn"].value("ground", false) && o["spawn"].contains("pos"))
                if (auto hit = physics.raycast(t.pos + float3{0, 2.5f, 0}, {0, -1, 0}, 10.f, e.id(), true))
                    o["spawn"]["pos"][1] = hit->pos.y; // standing, not lying below the ground
            ++spawned;
        } else {
            const Body* b = e.try_get<Body>();
            bool moves = e.has<Character>() || e.has<Vehicle>() || (b && b->type != BodyType::Static);
            if (!moves) return;
            float3 pos = t.pos;
            if (e.has<Ragdolled>()) // lying down: its origin follows the pelvis, below the ground. Save where it stands.
                if (auto hit = physics.raycast(pos + float3{0, 2.5f, 0}, {0, -1, 0}, 10.f, e.id(), /*staticOnly=*/true))
                    pos.y = hit->pos.y;
            o["pos"] = vec(pos);
            o["rot"] = {t.rot.x, t.rot.y, t.rot.z, t.rot.w};
            if (e.has<Health>() || e.has<Armed>()) { // what combat changed: health left, the gun and its rounds
                json all = getProps(world, e), props = json::object();
                for (const char* k : {"health", "weapon"})
                    if (all.contains(k)) props[k] = all[k];
                if (!e.has<Armed>()) props["weapon"] = nullptr; // lost it (died): not the scene file's gun on load
                o["props"] = std::move(props);
            }
            ++moved;
        }
        if (auto v = physics.velocity(e.id()); v && length(*v) > 0.01f) o["velocity"] = vec(*v);
        if (const Driving* d = e.try_get<Driving>()) {
            flecs::entity car(world.ecs(), d->vehicle);
            if (car.is_alive() && car.name()) drivers[name] = car.name().c_str();
        }
        entities[name] = std::move(o);
    });
    snap["entities"] = std::move(entities);
    snap["drivers"] = std::move(drivers);
    snap["removed"] = json(std::vector<std::string>(g_removed.begin(), g_removed.end()));
    if (!scriptData.is_null()) snap["script"] = scriptData;

    std::error_code ec;
    fs::create_directories(g_dir, ec);
    if (ec) return "save.write: cannot create " + g_dir.string() + " (" + ec.message() + ")";
    fs::path file = fileOf(slot), tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!out) return "save.write: cannot write " + tmp.string();
        out << snap.dump(1, '\t');
        if (!out) return "save.write: writing " + tmp.string() + " failed (disk full?)";
    }
    fs::rename(tmp, file, ec); // whole or not at all: a crash mid-write leaves the old save
    if (ec) return "save.write: cannot replace " + file.string() + " (" + ec.message() + ")";
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    uintmax_t bytes = fs::file_size(file, ec);
    info = {{"slot", slot}, {"file", file.string()}, {"bytes", bytes}, {"entities", moved + spawned},
            {"spawned", spawned}, {"ms", ms}};
    g_last = std::format("wrote '{}' ({} entities, {:.1f} KB, {:.1f} ms)", slot, moved + spawned, bytes / 1024.0, ms);
    log::info("save", "{} to {}", g_last, file.string());
    return "";
}

std::string read(const std::string& slot, json& out) {
    if (!validSlot(slot)) return slotError("save.load", slot);
    fs::path file = fileOf(slot);
    std::ifstream in(file, std::ios::binary);
    if (!in) return "save.load: no save '" + slot + "' (save.list() shows the slots in " + g_dir.string() + ")";
    try {
        out = json::parse(in);
    } catch (const std::exception& e) {
        return "save.load: " + file.string() + " is not valid JSON (" + e.what() + ")";
    }
    // "strata_save": saves written before the engine was renamed to Kairn (same format).
    if (!out.is_object() || out.value("kairn_save", out.value("strata_save", 0)) != kVersion)
        return "save.load: " + file.string() + " isn't a Kairn save of version " + std::to_string(kVersion);
    if (out.value("project", std::string()) != g_project)
        return "save.load: '" + slot + "' was saved by project '" + out.value("project", std::string("?")) + "', not '" +
               g_project + "'";
    return "";
}

std::string remove(const std::string& slot) {
    if (!validSlot(slot)) return slotError("save.delete", slot);
    std::error_code ec;
    if (!fs::remove(fileOf(slot), ec)) return "save.delete: no save '" + slot + "'";
    return "";
}

json list() {
    json out = json::array();
    std::error_code ec;
    if (!fs::is_directory(g_dir, ec)) return out;
    std::vector<json> items;
    for (auto& e : fs::directory_iterator(g_dir, ec)) {
        if (e.path().extension() != ".json") continue;
        json s;
        try {
            std::ifstream in(e.path(), std::ios::binary);
            s = json::parse(in);
        } catch (...) {
            continue;
        }
        if (!s.is_object() || s.value("project", std::string()) != g_project) continue;
        items.push_back({{"slot", e.path().stem().string()},
                         {"label", s.value("label", std::string())},
                         {"saved", s.value("saved", std::string())},
                         {"game_time", s.value("game_time", 0.0)},
                         {"bytes", fs::file_size(e.path(), ec)}});
    }
    std::sort(items.begin(), items.end(), [](const json& a, const json& b) { return a["saved"] > b["saved"]; });
    for (json& i : items) out.push_back(std::move(i));
    return out;
}

std::string requestLoad(const std::string& slot) {
    json snap;
    if (std::string err = read(slot, snap); !err.empty()) return err;
    g_loadRequest = slot;
    return "";
}

std::optional<std::string> takeLoadRequest() {
    auto r = g_loadRequest;
    g_loadRequest.reset();
    return r;
}

json apply(World& world, EngineClock& clock, const json& snap) {
    g_removed.clear();
    g_place.clear();
    g_velocity.clear();
    g_seat.clear();
    for (const json& n : snap.value("removed", json::array())) g_removed.insert(n.get<std::string>());
    for (const std::string& n : g_removed)
        if (flecs::entity e = world.find(n); e && e.has<Transform>()) e.destruct();
    if (snap.contains("env"))
        if (std::string err = applyEnv(world.env, snap["env"]); !err.empty())
            log::warn("save", "environment not restored: {}", err);
    clock.time = snap.value("game_time", clock.time);
    int placed = 0, waiting = 0, spawned = 0;
    const json entities = snap.value("entities", json::object()); // a local: items() must not outlive it
    for (auto& [name, o] : entities.items()) {
        if (o.contains("spawn")) {
            flecs::entity e = world.spawn(name);
            if (std::string err = applyProps(world, e, o["spawn"]); !err.empty()) {
                log::warn("save", "'{}' not restored: {} (hint: an asset it used may be gone)", name, err);
                e.destruct();
                continue;
            }
            ++spawned;
        } else if (flecs::entity e = world.find(name); e && e.has<Transform>()) {
            place(world, e, o);
            ++placed;
        } else {
            g_place[name] = o; // its cell isn't loaded: placed when it streams in
            ++waiting;
        }
        if (o.contains("velocity")) g_velocity[name] = {o["velocity"]};
    }
    const json drivers = snap.value("drivers", json::object());
    for (auto& [who, car] : drivers.items()) g_seat[who] = {car};
    log::info("save", "loaded '{}': {} placed, {} spawned, {} waiting for their cells, {} removed",
              snap.value("slot", std::string("?")), placed, spawned, waiting, g_removed.size());
    return snap.value("script", json());
}

void update(World& world, Physics& physics) {
    for (const std::string& n : g_removed)
        if (flecs::entity e = world.find(n); e && e.has<Transform>()) e.destruct(); // its cell loaded it again
    for (auto it = g_place.begin(); it != g_place.end();) {
        flecs::entity e = world.find(it->first);
        if (e && e.has<Transform>()) {
            place(world, e, it->second);
            it = g_place.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_seat.begin(); it != g_seat.end();) {
        flecs::entity who = world.find(it->first), car = world.find(it->second.value.get<std::string>());
        std::string err = "not loaded yet";
        if (who && car) {
            const Driving* d = who.try_get<Driving>();
            if (d && d->vehicle == car.id()) err.clear(); // already in it (loaded while driving it)
            else {
                if (d) vehicles::exit(world, physics, who.id()); // in another car: out first
                err = vehicles::enter(world, physics, who.id(), car.id());
            }
        }
        if (err.empty() || ++it->second.frames > kRetryFrames) {
            if (!err.empty()) log::warn("save", "'{}' couldn't get back into '{}': {}", it->first, it->second.value.get<std::string>(), err);
            it = g_seat.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_velocity.begin(); it != g_velocity.end();) {
        flecs::entity e = world.find(it->first);
        bool done = e && physics.setVelocity(e.id(), toVec(it->second.value));
        if (done || ++it->second.frames > kRetryFrames) it = g_velocity.erase(it);
        else ++it;
    }
}

void noteDestroyed(flecs::entity e) {
    if (e && e.name() && fromFile(e)) g_removed.insert(e.name().c_str());
}

void clearSession() {
    g_removed.clear();
    g_place.clear();
    g_velocity.clear();
    g_seat.clear();
}

void noteLoaded(const std::string& slot, double ms) { g_last = std::format("loaded '{}' ({:.0f} ms)", slot, ms); }

std::string status() {
    if (g_last.empty()) return "";
    std::string s = "save " + g_last;
    size_t waiting = g_place.size() + g_seat.size() + g_velocity.size();
    if (waiting) s += std::format(" | {} restores waiting for their entities", waiting);
    return s;
}

} // namespace kairn::save
