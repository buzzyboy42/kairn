// Combat (see combat.h, docs/combat.md).
#include "combat/combat.h"

#include "ai/senses.h"
#include "anim/ragdoll.h"
#include "assets/model.h"
#include "audio/audio.h"
#include "core/log.h"
#include "physics/physics.h"
#include "save/save.h"
#include "world/props.h"
#include "world/world.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <random>

namespace kairn::combat {

namespace {
using json = nlohmann::json;

// A short-lived effect entity (muzzle flash, tracer, impact).
struct Fx {
    float life = 0.05f;
};
// The weapon model entity the engine made for a character (unnamed: never saved, never in world.list).
struct WeaponModel {};

std::map<std::string, WeaponDef> g_defs;
std::vector<Event> g_events;
Stats g_stats;
uint32_t g_shots = 0;
std::mt19937 g_rng{1234};

float frand() { return std::uniform_real_distribution<float>(0.f, 1.f)(g_rng); }

void builtins() {
    if (!g_defs.empty()) return;
    WeaponDef pistol;
    pistol.damage = 34, pistol.rate = 4, pistol.mag = 12, pistol.reload = 1.4f, pistol.range = 120;
    pistol.spread = 2.5f, pistol.aimSpread = 0.5f, pistol.impulse = 10, pistol.falloff = 30, pistol.noise = 80;
    pistol.recoil = 7;
    g_defs["pistol"] = pistol;
    WeaponDef smg = pistol;
    smg.damage = 20, smg.rate = 12, smg.mag = 30, smg.reload = 1.8f, smg.automatic = true, smg.spread = 4,
    smg.aimSpread = 1.4f, smg.impulse = 7, smg.pitch = 1.15f, smg.volume = 0.8f, smg.recoil = 3;
    g_defs["smg"] = smg;
    WeaponDef rifle;
    rifle.damage = 40, rifle.rate = 8, rifle.mag = 30, rifle.reload = 2.2f, rifle.range = 250, rifle.automatic = true;
    rifle.spread = 3, rifle.aimSpread = 0.6f, rifle.impulse = 16, rifle.falloff = 80, rifle.noise = 120;
    rifle.sound = "#rifle_shot", rifle.muzzle = {0, 0.05f, -0.62f};
    rifle.support = {-0.03f, -0.035f, -0.24f}, rifle.hold = "shoulder"; // under the handguard
    rifle.clip = "aim_rifle", rifle.recoil = 4;
    rifle.magPos = {0, -0.02f, -0.2f}, rifle.magSize = {0.035f, 0.14f, 0.05f}; // in front of the grip
    g_defs["rifle"] = rifle;
    WeaponDef shotgun;
    shotgun.damage = 14, shotgun.pellets = 9, shotgun.rate = 1.2f, shotgun.mag = 6, shotgun.reload = 2.6f;
    shotgun.range = 50, shotgun.spread = 5, shotgun.aimSpread = 3.5f, shotgun.impulse = 9, shotgun.falloff = 12;
    shotgun.noise = 100, shotgun.sound = "#rifle_shot", shotgun.pitch = 0.75f, shotgun.muzzle = {0, 0.05f, -0.6f};
    shotgun.support = rifle.support, shotgun.hold = "shoulder", shotgun.clip = rifle.clip, shotgun.recoil = 12;
    shotgun.magPos = rifle.magPos, shotgun.magSize = rifle.magSize;
    g_defs["shotgun"] = shotgun;
    WeaponDef fists;
    fists.melee = true, fists.showModel = false, fists.hasMag = false, fists.twoHanded = false, fists.hold = "clip";
    fists.damage = 12, fists.rate = 2.2f, fists.impulse = 15, fists.reach = 1.1f, fists.arc = 80, fists.hitAt = 0.17f;
    fists.range = 1.1f, fists.noise = 15, fists.sound = "#impact", fists.pitch = 1.3f, fists.volume = 0.7f;
    fists.clip = "guard", fists.swingClip = "punch", fists.reloadClip = "", fists.recoil = 0, fists.mag = 1;
    g_defs["fists"] = fists;
    WeaponDef bat = fists;
    bat.showModel = true, bat.damage = 35, bat.rate = 1.1f, bat.impulse = 45, bat.reach = 1.6f, bat.arc = 90;
    bat.hitAt = 0.38f, bat.range = 1.6f, bat.noise = 20, bat.pitch = 0.9f, bat.volume = 0.9f, bat.swingClip = "swing";
    bat.holdPos = {0, 0.03f, 0}, bat.holdRot = {90, 0, 0};
    g_defs["bat"] = bat;
}

float3 vec(const json& v, const char* field) {
    if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
        throw std::format("weapon.{} must be [x, y, z], got {}", field, v.dump());
    return {v[0].get<float>(), v[1].get<float>(), v[2].get<float>()};
}
float num(const json& v, const char* field) {
    if (!v.is_number()) throw std::format("weapon.{} must be a number, got {}", field, v.dump());
    return v.get<float>();
}

std::string nameOf(flecs::entity e) { return e && e.is_alive() && e.name() ? std::string(e.name().c_str()) : ""; }

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

// Damage multiplier by what was hit.
float partMultiplier(const std::string& joint) {
    std::string n = lower(joint);
    if (n.find("head") != std::string::npos || n.find("neck") != std::string::npos) return 3.f;
    for (const char* limb : {"arm", "hand", "thigh", "shin", "calf", "leg", "foot", "toe", "elbow", "knee", "wrist"})
        if (n.find(limb) != std::string::npos) return 0.6f;
    return 1.f;
}

// The joint a weapon rides on: the def's, else a right hand, else a right forearm / lower arm.
std::string handJoint(const SkinData& sk, const WeaponDef& d) {
    if (!d.hand.empty()) return d.hand;
    auto right = [](const std::string& n) {
        return n.ends_with(".r") || n.ends_with("_r") || n.ends_with("right") || n.find("right") != std::string::npos ||
               n.ends_with(" r") || n.ends_with(".R");
    };
    std::string forearm;
    for (const Joint& J : sk.joints) {
        std::string n = lower(J.name);
        if (!right(n)) continue;
        if (n.find("hand") != std::string::npos) return J.name;
        if (forearm.empty() && (n.find("forearm") != std::string::npos || n.find("lowerarm") != std::string::npos))
            forearm = J.name;
    }
    return forearm;
}

// The weapon's offset from its joint: hold_pos, slid down a forearm by its length when there is no hand joint (a
// forearm's origin is the elbow; glTF bones run along +Y).
float3 holdFor(const SkinData& sk, const WeaponDef& d, const std::string& hand) {
    float3 hold = d.holdPos;
    if (d.hand.empty() && lower(hand).find("hand") == std::string::npos) {
        for (const Joint& J : sk.joints)
            if (J.name == hand) {
                float len = length(J.t) * J.s.y;
                hold.y += len > 0.05f && len < 1.f ? len : 0.26f;
            }
    }
    return hold;
}

void spawnFx(World& world, const json& props, float life) {
    flecs::entity e = world.ecs().entity();
    if (std::string err = applyProps(world, e, props); !err.empty()) {
        e.destruct();
        return;
    }
    e.set<Fx>({life});
}

// Muzzle flash, tracer and impact.
void shotFx(World& world, float3 muzzle, float3 end, bool hitSomething, bool flesh) {
    float3 d = end - muzzle;
    float len = length(d);
    quat face = quat{0, 0, 0, 1};
    if (len > 1e-3f) {
        float3 n = d * (1.f / len);
        float yaw = std::atan2(-n.x, -n.z) * kRadToDeg, pitch = std::asin(std::clamp(n.y, -1.f, 1.f)) * kRadToDeg;
        face = quatFromEuler({pitch, yaw, 0});
    }
    auto pos = [](float3 p) { return json{p.x, p.y, p.z}; };
    auto rot = [](quat q) {
        float3 e = eulerFromQuat(q);
        return json{e.x, e.y, e.z};
    };
    spawnFx(world, {{"primitive", "sphere"}, {"pos", pos(muzzle)}, {"scale", {0.09, 0.09, 0.16}}, {"rot", rot(face)},
                    {"material", {{"color", {1, 0.8, 0.4}}, {"emissive", {900, 600, 200}}}}},
            0.04f);
    if (len > 1.5f) { // a faint streak along the path
        float3 mid = muzzle + d * 0.5f;
        spawnFx(world, {{"primitive", "cube"}, {"pos", pos(mid)}, {"scale", {0.008, 0.008, len * 0.8f}}, {"rot", rot(face)},
                        {"material", {{"color", {1, 0.85, 0.5}}, {"emissive", {40, 30, 12}}}}},
                0.03f);
    }
    if (hitSomething)
        spawnFx(world, {{"primitive", "sphere"}, {"pos", pos(end)}, {"scale", flesh ? 0.12 : 0.07},
                        {"material", flesh ? json{{"color", {0.35, 0.02, 0.02}}, {"roughness", 0.4}}
                                           : json{{"color", {1, 0.7, 0.3}}, {"emissive", {120, 70, 20}}}}},
                flesh ? 0.12f : 0.06f);
}

// Where the muzzle is: from the weapon model once the arm is up (the aim layer mostly blended in), else in front of
// the right shoulder (a shot the same frame the trigger is pulled must not leave from the hip).
float3 muzzleOf(World& world, flecs::entity e, const Armed& a, const WeaponDef& d) {
    flecs::entity m(world.ecs(), a.model);
    const Animator* an = e.try_get<Animator>();
    bool up = !an || an->upper > 0.8f;
    if (up && a.model && m.is_alive() && m.has<Transform>()) {
        const Transform& t = m.get<Transform>();
        return t.pos + t.rot.rotate(d.muzzle * t.scale.x);
    }
    const Transform& t = e.get<Transform>();
    return t.pos + float3{0, 1.4f, 0} + t.rot.rotate({0.2f, 0, -0.5f});
}

void killMag(World& world, Armed& a) {
    if (a.magModel) {
        flecs::entity m(world.ecs(), a.magModel);
        if (m.is_alive()) m.destruct();
    }
    a.magModel = 0;
    a.magWhere = 0;
}

void killModel(World& world, Armed& a) {
    killMag(world, a);
    if (!a.model) return;
    flecs::entity m(world.ecs(), a.model);
    if (m.is_alive()) m.destruct();
    a.model = 0;
    a.modelOf.clear();
}

// The same joint on the other side ("hand.R" -> "hand.L", "RightHand" -> "LeftHand"); "" when there is none.
std::string mirrorJoint(const SkinData& sk, const std::string& n) {
    static const std::pair<const char*, const char*> kSwaps[] = {
        {".R", ".L"}, {".r", ".l"}, {"_R", "_L"}, {"_r", "_l"}, {"Right", "Left"}, {"right", "left"}, {" R", " L"}};
    for (auto& [a, b] : kSwaps)
        for (int dir = 0; dir < 2; ++dir) {
            std::string from = dir ? b : a, to = dir ? a : b;
            size_t at = n.rfind(from);
            if (at == std::string::npos) continue;
            std::string m = n.substr(0, at) + to + n.substr(at + from.size());
            for (const Joint& J : sk.joints)
                if (J.name == m) return m;
        }
    return "";
}

// Where the magazine should be at reload progress p (-1: not reloading): 1 in the gun, 0 out (dropped, the hand
// fetching a new one), 2 in the support hand. Matches the hand's path in engine/anim/ik.cpp.
int magPhase(float p) {
    if (p < 0) return 1;
    if (p < 0.14f) return 1;
    if (p < 0.4f) return 0;
    if (p < 0.8f) return 2;
    return 1;
}

// Drops the held weapon as a pickup (the dead let go).
void drop(World& world, flecs::entity e) {
    Armed* a = e.try_get_mut<Armed>();
    if (!a) return;
    Armed copy = *a;
    flecs::entity m(world.ecs(), copy.model);
    const WeaponDef* d = weapon(copy.type);
    int rounds = d && d->melee ? 0 : std::max(0, copy.mag) + (copy.ammo < 0 ? (d ? d->mag * 2 : 24) : copy.ammo);
    if (copy.model && m.is_alive() && m.has<Transform>()) {
        Transform t = m.get<Transform>();
        flecs::entity p = world.ecs().entity(); // unnamed: not saved, not in world.list
        float3 r = eulerFromQuat(t.rot);
        json props = {{"pos", {t.pos.x, t.pos.y, t.pos.z}}, {"rot", {r.x, r.y, r.z}},
                      {"body", {{"type", "dynamic"}, {"shape", "box"}, {"size", {0.05, 0.12, 0.3}}, {"mass", 1.2}}}};
        if (d && !d->model.empty()) props["model"] = d->model;
        else props["primitive"] = "cube", props["scale"] = {0.04, 0.1, 0.24},
        props["material"] = {{"color", {0.08, 0.08, 0.09}}, {"metallic", 0.6}, {"roughness", 0.4}};
        if (applyProps(world, p, props).empty()) {
            Pickup pk;
            pk.weapon = d && !d->drops.empty() ? d->drops : copy.type, pk.ammo = rounds, pk.dropped = true;
            p.set<Pickup>(pk);
        } else p.destruct();
    }
    killModel(world, copy);
    e.remove<Armed>();
}

void die(World& world, Physics& physics, flecs::entity e, const DamageInfo& info) {
    e.add<Dead>();
    std::string by = info.by ? nameOf(flecs::entity(world.ecs(), info.by)) : "";
    g_events.push_back({"death", nameOf(e), by, info.weapon, info.part, info.cause, info.amount, 0});
    senses::noise(e.get<Transform>().pos, 30, "death", info.by);
    drop(world, e);
    if (e.has<Ragdolled>()) {
        ragdoll::kill(e);
    } else if (e.has<Animator>() && e.has<Character>()) {
        ragdoll::StartOptions o;
        o.cause = info.cause;
        o.by = info.by;
        o.dead = true;
        o.part = info.part;
        o.impulse = normalize(info.dir) * std::max(info.impulse * 4.f, 30.f);
        if (std::string err = ragdoll::start(world, physics, e, o); !err.empty()) {
            o.part.clear(); // a part the plan doesn't have: push the whole body
            ragdoll::start(world, physics, e, o);
        }
    }
}

} // namespace

std::string define(const std::string& name, const json& j) {
    builtins();
    if (name.empty()) return "combat.define: give the weapon a name";
    if (!j.is_object()) return "combat.define: the definition must be a table of fields, got " + j.dump();
    WeaponDef d = g_defs.count(name) ? g_defs[name] : WeaponDef{};
    try {
        for (auto& [k, v] : j.items()) {
            if (k == "damage") d.damage = std::max(0.f, num(v, "damage"));
            else if (k == "rate") d.rate = std::max(0.1f, num(v, "rate"));
            else if (k == "mag") d.mag = std::max(1, (int)num(v, "mag"));
            else if (k == "reload") d.reload = std::max(0.f, num(v, "reload"));
            else if (k == "range") d.range = std::max(1.f, num(v, "range"));
            else if (k == "spread") d.spread = std::max(0.f, num(v, "spread"));
            else if (k == "aim_spread") d.aimSpread = std::max(0.f, num(v, "aim_spread"));
            else if (k == "pellets") d.pellets = std::clamp((int)num(v, "pellets"), 1, 32);
            else if (k == "automatic") {
                if (!v.is_boolean()) throw std::format("weapon.automatic must be true or false, got {}", v.dump());
                d.automatic = v.get<bool>();
            } else if (k == "impulse") d.impulse = std::max(0.f, num(v, "impulse"));
            else if (k == "falloff") d.falloff = std::max(0.f, num(v, "falloff"));
            else if (k == "noise") d.noise = std::max(0.f, num(v, "noise"));
            else if (k == "model" && v.is_boolean() && !v.get<bool>()) d.showModel = false; // nothing in the hand
            else if (k == "drops") {
                if (!v.is_string()) throw std::format("weapon.drops must be a weapon name, got {}", v.dump());
                d.drops = v.get<std::string>();
            }
            else if (k == "model" || k == "hand" || k == "sound" || k == "clip" || k == "reload_clip" || k == "swing_clip") {
                if (!v.is_string()) throw std::format("weapon.{} must be a string, got {}", k, v.dump());
                (k == "model" ? d.model : k == "hand" ? d.hand : k == "sound" ? d.sound : k == "clip" ? d.clip
                 : k == "swing_clip" ? d.swingClip : d.reloadClip) = v.get<std::string>();
                if (k == "model") d.showModel = true;
            } else if (k == "melee") {
                if (!v.is_boolean()) throw std::format("weapon.melee must be true or false, got {}", v.dump());
                d.melee = v.get<bool>();
                if (d.melee && !j.contains("magazine")) d.hasMag = false;
                if (d.melee && !j.contains("support")) d.twoHanded = false;
                if (d.melee && !j.contains("hold")) d.hold = "clip";
            } else if (k == "reach") d.reach = std::max(0.3f, num(v, "reach"));
            else if (k == "arc") d.arc = std::clamp(num(v, "arc"), 5.f, 360.f);
            else if (k == "hit_at") d.hitAt = std::max(0.f, num(v, "hit_at")); else if (k == "recoil") d.recoil = std::clamp(num(v, "recoil"), 0.f, 45.f);
            else if (k == "magazine") {
                if (v.is_boolean() && !v.get<bool>()) d.hasMag = false;
                else if (!v.is_object())
                    throw std::format("weapon.magazine must be {{\"pos\": [x, y, z], \"size\": [x, y, z], \"model\": ...}} "
                                      "or false, got {}", v.dump());
                else {
                    d.hasMag = true;
                    for (auto& [mk, mv] : v.items()) {
                        if (mk == "pos") d.magPos = vec(mv, "magazine.pos");
                        else if (mk == "size") d.magSize = vec(mv, "magazine.size");
                        else if (mk == "model") {
                            if (!mv.is_string()) throw std::format("weapon.magazine.model must be a model path, got {}", mv.dump());
                            d.magModel = mv.get<std::string>();
                        } else throw std::format("unknown weapon.magazine field '{}' (valid: pos, size, model)", mk);
                    }
                }
            } else if (k == "muzzle") d.muzzle = vec(v, "muzzle");
            else if (k == "hold_pos") d.holdPos = vec(v, "hold_pos");
            else if (k == "hold_rot") d.holdRot = vec(v, "hold_rot");
            else if (k == "stock") d.stock = vec(v, "stock");
            else if (k == "hold") {
                std::string h = v.is_string() ? v.get<std::string>() : "";
                if (h != "extended" && h != "shoulder" && h != "clip")
                    throw std::format("weapon.hold must be \"extended\", \"shoulder\" or \"clip\", got {}", v.dump());
                d.hold = h;
            } else if (k == "support") {
                if (v.is_boolean() && !v.get<bool>()) d.twoHanded = false;
                else d.support = vec(v, "support"), d.twoHanded = true;
            }
            else if (k == "volume") d.volume = std::max(0.f, num(v, "volume"));
            else if (k == "pitch") d.pitch = std::max(0.1f, num(v, "pitch"));
            else
                throw std::format("unknown weapon field '{}' (valid: damage, rate, mag, reload, range, spread, aim_spread, "
                                  "pellets, automatic, impulse, falloff, noise, model, muzzle, hand, hold_pos, hold_rot, "
                                  "support, hold, stock, sound, volume, pitch, clip, reload_clip, recoil, magazine, melee, reach, arc, "
                                  "hit_at, swing_clip, drops)",
                                  k);
        }
    } catch (const std::string& err) {
        return "combat.define('" + name + "'): " + err;
    }
    if (d.melee && d.swingClip.empty())
        return "combat.define('" + name + "'): a melee weapon needs swing_clip, the upper-body clip it swings with";
    g_defs[name] = d;
    return "";
}

const WeaponDef* weapon(const std::string& name) {
    builtins();
    auto it = g_defs.find(name);
    return it == g_defs.end() ? nullptr : &it->second;
}

std::string weaponNames() {
    builtins();
    std::string s;
    for (auto& [k, _] : g_defs) s += (s.empty() ? "" : ", ") + k;
    return s;
}

json weaponJson(const std::string& name) {
    const WeaponDef* d = weapon(name);
    if (!d) return nullptr;
    auto v = [](float3 p) { return json{p.x, p.y, p.z}; };
    return {{"damage", d->damage}, {"rate", d->rate}, {"mag", d->mag}, {"reload", d->reload}, {"range", d->range},
            {"spread", d->spread}, {"aim_spread", d->aimSpread}, {"pellets", d->pellets}, {"automatic", d->automatic},
            {"impulse", d->impulse}, {"falloff", d->falloff}, {"noise", d->noise}, {"model", d->model},
            {"muzzle", v(d->muzzle)}, {"hand", d->hand}, {"hold_pos", v(d->holdPos)}, {"hold_rot", v(d->holdRot)}, {"support", d->twoHanded ? v(d->support) : json(false)}, {"hold", d->hold}, {"stock", v(d->stock)},
            {"sound", d->sound}, {"volume", d->volume}, {"pitch", d->pitch}, {"clip", d->clip},
            {"reload_clip", d->reloadClip}, {"recoil", d->recoil},
            {"magazine", d->hasMag ? json{{"pos", v(d->magPos)}, {"size", v(d->magSize)}, {"model", d->magModel}} : json(false)},
            {"melee", d->melee}, {"reach", d->reach}, {"arc", d->arc}, {"hit_at", d->hitAt}, {"swing_clip", d->swingClip},
            {"model_shown", d->showModel}, {"drops", d->drops}};
}

void aim(flecs::entity e, std::optional<float3> target) {
    Armed* a = e.try_get_mut<Armed>();
    if (!a) return;
    a->hasAim = target.has_value();
    if (target) {
        a->aimPoint = *target;
        a->aimHold = std::max(a->aimHold, 0.25f);
    }
}

std::string reload(flecs::entity e) {
    Armed* a = e.try_get_mut<Armed>();
    if (!a) return "has no weapon";
    const WeaponDef* d = weapon(a->type);
    if (!d) return "unknown weapon '" + a->type + "' (weapons: " + weaponNames() + ")";
    if (d->melee || a->switching > 0) return "";
    if (a->reload > 0 || a->ammo == 0 || (a->mag >= d->mag)) return "";
    if (a->mag < 0) a->mag = d->mag;
    if (a->mag >= d->mag) return "";
    a->reload = d->reload;
    g_events.push_back({"reload", nameOf(e), "", a->type, "", "", 0, 0, a->mag, a->ammo});
    return "";
}

namespace {
// The weapons in order, with the one in the hands at its slot.
std::vector<Carried> ring(const Armed& a) {
    std::vector<Carried> r = a.carried;
    r.insert(r.begin() + std::clamp(a.slot, 0, (int)r.size()), Carried{a.type, a.mag, a.ammo});
    return r;
}
// Takes ring entry k into the hands (the one there goes back into the list).
void select(Armed& a, int k) {
    std::vector<Carried> r = ring(a);
    k = std::clamp(k, 0, (int)r.size() - 1);
    Carried c = r[k];
    r.erase(r.begin() + k);
    a.carried = r;
    a.slot = k;
    a.type = c.type, a.mag = c.mag, a.ammo = c.ammo;
    a.reload = 0, a.swing = -1, a.kick = a.kickVel = 0;
}
} // namespace

std::string switchWeapon(flecs::entity e, const std::string& which) {
    Armed* a = e.try_get_mut<Armed>();
    if (!a) return "has no weapon";
    std::vector<Carried> r = ring(*a);
    int n = (int)r.size();
    int from = a->switchTo >= 0 ? a->switchTo : a->slot; // scrolling on while switching keeps going
    int to = -1;
    if (which == "next") to = (from + 1) % n;
    else if (which == "prev") to = (from + n - 1) % n;
    else if (which.size() == 1 && which[0] >= '1' && which[0] <= '9') {
        to = which[0] - '1';
        if (to >= n) return std::format("has no weapon in slot {} (it carries {})", which, n);
    } else {
        for (int i = 0; i < n; ++i)
            if (r[i].type == which) to = i;
        if (to < 0) {
            std::string list;
            for (auto& c : r) list += (list.empty() ? "" : ", ") + c.type;
            return "doesn't carry '" + which + "' (it carries " + list + "; give it one with combat.give)";
        }
    }
    if (to == a->slot && a->switchTo < 0) return "";
    if (a->switching <= kSwitchTime * 0.5f && a->switchTo < 0) a->switching = kSwitchTime; // start lowering
    a->switchTo = to == a->slot && a->switching <= kSwitchTime * 0.5f ? -1 : to;
    a->reload = 0;
    return "";
}

std::string give(flecs::entity e, const std::string& type, int ammo, bool* changed) {
    if (changed) *changed = false;
    const WeaponDef* d = weapon(type);
    if (!d) return "unknown weapon '" + type + "' (weapons: " + weaponNames() + ")";
    ammo = d->melee ? -1 : std::max(0, ammo);
    Armed* a = e.try_get_mut<Armed>();
    if (!a) {
        Armed n;
        n.type = type;
        n.ammo = d->melee ? -1 : std::max(0, ammo - d->mag); // the first magazine goes in the gun
        e.set<Armed>(n);
        if (changed) *changed = true;
        return "";
    }
    auto add = [&](int& pool) {
        if (pool < 0 || ammo <= 0) return; // unlimited, or nothing to add
        pool += ammo;
        if (changed) *changed = true;
    };
    if (a->type == type) return add(a->ammo), "";
    for (Carried& c : a->carried)
        if (c.type == type) return add(c.ammo), "";
    if (a->carried.size() >= 8) return "";
    a->carried.push_back({type, -1, d->melee ? -1 : std::max(0, ammo - d->mag)});
    if (changed) *changed = true;
    return "";
}

// The nearest simplified character whose bones the ray crosses before maxDist (they have no physics shape).
std::optional<std::pair<uint64_t, ragdoll::BoneHit>> simplifiedHit(World& world, Physics& physics, float3 origin,
                                                                   float3 dir, float maxDist, uint64_t ignore) {
    std::optional<std::pair<uint64_t, ragdoll::BoneHit>> best;
    world.ecs().each([&](flecs::entity e, const Character&, const Transform& t) {
        if (!e.has<Simplified>() || e.id() == ignore || e.has<Dead>()) return;
        float3 c = t.pos + float3{0, 0.9f, 0} - origin;
        float along = dot(c, dir);
        if (along < -1.f || along > maxDist + 1.f || length(c - dir * along) > 1.3f) return; // not near the ray
        if (auto b = ragdoll::hitTest(world, physics, e, origin, dir, maxDist); b && (!best || b->dist < best->second.dist))
            best = std::pair{e.id(), *b};
    });
    return best;
}

std::string fire(World& world, Physics& physics, flecs::entity e, std::optional<float3> target, Shot& out) {
    out = {};
    Armed* ap = e.try_get_mut<Armed>();
    if (!ap) return "has no weapon (give it one: world.set(name, {weapon = \"pistol\"}))";
    const WeaponDef* dp = weapon(ap->type);
    if (!dp) return "unknown weapon '" + ap->type + "' (weapons: " + weaponNames() + "; add one with combat.define)";
    const WeaponDef& d = *dp;
    if (e.has<Dead>()) return out.why = "dead", "";
    if (e.has<Ragdolled>() || e.has<GettingUp>() || e.has<Driving>()) return out.why = "can't shoot now", "";
    if (ap->switching > 0) return out.why = "switching", "";
    if (d.melee) { // a swing: the hit lands hit_at s in (update)
        if (ap->cooldown > 0 || ap->swing >= 0) return out.why = "cooldown", "";
        if (target) ap->aimPoint = *target, ap->hasAim = true;
        ap->swing = 0;
        ap->swingLanded = false;
        ap->cooldown = 1.f / d.rate;
        ap->aimHold = std::max(ap->aimHold, 0.8f);
        out.fired = true;
        g_events.push_back({"fire", nameOf(e), "", ap->type, "", "", 0, 0, 0, -1});
        return "";
    }
    if (ap->mag < 0) ap->mag = d.mag;
    if (ap->reload > 0) return out.why = "reloading", "";
    if (ap->cooldown > 0) return out.why = "cooldown", "";
    if (ap->mag == 0) {
        reload(e);
        out.why = ap->ammo == 0 ? "empty" : "reloading";
        return "";
    }
    if (target) ap->aimPoint = *target, ap->hasAim = true;
    float3 from = muzzleOf(world, e, *ap, d);
    const Transform& et = e.get<Transform>();
    float3 aimAt = ap->hasAim ? ap->aimPoint : from + et.rot.rotate({0, 0, -50});
    bool aimed = ap->aimHold > 0.3f;
    ap->mag -= 1;
    ap->cooldown = 1.f / d.rate;
    ap->kickVel += d.recoil * 54.f; // a critically damped spring (update): peaks at `recoil` degrees after 50 ms
    ap->camKick += d.recoil * 0.33f;
    ap->aimHold = std::max(ap->aimHold, 0.6f); // the arm comes up to shoot
    Armed armed = *ap; // copies: damage below may add/remove components (moving tables)
    uint64_t shooterId = e.id();
    std::string shooter = nameOf(e);

    float3 dir0 = normalize(aimAt - from);
    if (length(dir0) < 0.5f) dir0 = et.rot.rotate({0, 0, -1});
    float cone = (aimed ? d.aimSpread : d.spread) * kDegToRad;
    if (auto cs = physics.character(e.id()); cs.exists && length(float3{cs.velocity.x, 0, cs.velocity.z}) > 1.f) cone *= 1.5f; // moving
    // A basis around the aim direction for the spread.
    float3 up = std::abs(dir0.y) > 0.95f ? float3{1, 0, 0} : float3{0, 1, 0};
    float3 sx = normalize(cross(dir0, up)), sy = cross(sx, dir0);
    for (int p = 0; p < d.pellets; ++p) {
        float ang = std::sqrt(frand()) * cone, rot = frand() * 2 * kPi;
        float3 dir = normalize(dir0 + (sx * std::cos(rot) + sy * std::sin(rot)) * std::tan(ang));
        float3 origin = from;
        float left = d.range;
        uint64_t ignore = shooterId;
        Hit hit;
        bool any = false, flesh = false;
        float3 end = from + dir * d.range;
        for (int pass = 0; pass < 4 && left > 0.05f; ++pass) {
            auto h = physics.raycast(origin, dir, left, ignore);
            // Simplified (far AI) characters have no physics shape: their bones are tested here.
            if (auto s = simplifiedHit(world, physics, origin, dir, h ? h->dist : left, ignore)) {
                flecs::entity se(world.ecs(), s->first);
                se.remove<Simplified>(); // a full character from now on (it falls, flees, ...); far ones go back later
                hit = {s->first, s->second.joint, s->second.pos, -dir, 0, false};
                flesh = true;
                end = hit.pos;
                any = true;
                break;
            }
            if (!h) break;
            flecs::entity he(world.ecs(), h->entity);
            bool character = h->entity && he.is_alive() && he.has<Animator>() && (he.has<Character>() || he.has<Ragdolled>());
            if (character) {
                std::string joint;
                float3 at = h->pos;
                if (h->part >= 0) joint = ragdoll::partJoint(he, h->part);
                else if (auto b = ragdoll::hitTest(world, physics, he, origin, dir, left)) joint = b->joint, at = b->pos;
                else { // between the bones (under an arm, between the legs): on through
                    float skip = h->dist + 0.8f;
                    origin = origin + dir * skip;
                    left -= skip;
                    ignore = h->entity;
                    continue;
                }
                hit = {h->entity, joint, at, h->normal, 0, false};
                flesh = true;
            } else {
                hit = {h->entity, "", h->pos, h->normal, 0, false};
                if (h->entity && h->entity != kTerrainBodyId) physics.addImpulse(h->entity, dir * d.impulse);
            }
            end = hit.pos;
            any = true;
            break;
        }
        if (any) {
            float dist = length(hit.pos - from);
            float fall = dist <= d.falloff ? 1.f
                                           : 1.f - 0.5f * std::clamp((dist - d.falloff) / std::max(1.f, d.range - d.falloff), 0.f, 1.f);
            flecs::entity he(world.ecs(), hit.entity);
            if (hit.entity && he.is_alive() && (he.has<Health>() || flesh)) {
                DamageInfo info;
                info.amount = d.damage * fall * (flesh ? partMultiplier(hit.part) : 1.f);
                info.by = shooterId;
                info.cause = "shot";
                info.weapon = armed.type;
                info.part = hit.part;
                info.dir = dir;
                info.impulse = d.impulse;
                hit.damage = info.amount;
                hit.killed = damage(world, physics, he, info);
                if (flesh && he.is_alive() && he.has<Ragdolled>() && !hit.killed) { // a body on the ground jerks
                    flecs::entity again(world.ecs(), hit.entity);
                    ragdoll::impulse(physics, again, hit.part, dir * d.impulse * 2.f);
                } else if (flesh && hit.killed) {
                    ragdoll::impulse(physics, flecs::entity(world.ecs(), hit.entity), hit.part, dir * d.impulse * 2.f);
                }
            }
            out.hits.push_back(hit);
            if (!flesh) {
                uint32_t id;
                audio::play("#bullet_hit", {{"pos", {hit.pos.x, hit.pos.y, hit.pos.z}}, {"volume", 0.5}, {"range", 30}}, id);
            }
        }
        if (p == 0 || p % 3 == 0) shotFx(world, from, end, any, flesh);
    }
    uint32_t sid;
    audio::play(d.sound, {{"pos", {from.x, from.y, from.z}}, {"volume", d.volume}, {"range", std::max(60.f, d.noise * 1.5f)},
                          {"pitch", d.pitch * (0.96f + 0.08f * frand())}},
                sid);
    senses::noise(from, d.noise, "gunshot", shooterId);
    ++g_shots;
    out.fired = true;
    flecs::entity again(world.ecs(), shooterId);
    if (const Armed* a2 = again.is_alive() ? again.try_get<Armed>() : nullptr)
        g_events.push_back({"fire", shooter, "", a2->type, "", "", 0, 0, a2->mag, a2->ammo});
    return "";
}

std::function<void(flecs::entity, const DamageInfo&)> g_remoteDamage;
void setRemoteDamage(std::function<void(flecs::entity, const DamageInfo&)> forward) { g_remoteDamage = std::move(forward); }

bool damage(World& world, Physics& physics, flecs::entity e, const DamageInfo& info) {
    if (!e.is_alive() || e.has<Dead>()) return false;
    if (e.has<Remote>() && g_remoteDamage) { // its owner decides (its health, death and ragdoll replicate back)
        g_remoteDamage(e, info);
        return true;
    }
    Health* hp = e.try_get_mut<Health>();
    if (!hp) { // characters always have health (100) once something hurts them
        if (!e.has<Character>()) return false;
        e.set<Health>({});
        hp = e.try_get_mut<Health>();
    }
    float amount = info.amount;
    if (amount > 0 && hp->armor > 0) {
        float soak = std::min(hp->armor, amount * 0.7f); // armor takes most of it
        hp->armor -= soak;
        amount -= soak;
    }
    hp->value = std::clamp(hp->value - amount, 0.f, hp->max);
    if (info.amount > 0) hp->sinceHit = 0, hp->lastBy = info.by;
    float left = hp->value;
    std::string by = info.by ? nameOf(flecs::entity(world.ecs(), info.by)) : "";
    if (info.amount > 0)
        g_events.push_back({"damage", nameOf(e), by, info.weapon, info.part, info.cause, info.amount, left});
    if (left <= 0) {
        die(world, physics, e, info);
        return true;
    }
    // A heavy hit knocks a standing character off balance (it may catch itself).
    const Character* ch = e.try_get<Character>();
    float staggerAt = ch && ch->player ? 50.f : 30.f; // the player keeps their feet more (and keeps shooting)
    bool melee = info.cause == "melee"; // every blow knocks: impulse / 10 m/s (a punch is caught, a bat floors)
    if ((melee || (info.amount >= staggerAt && info.cause == "shot")) && e.has<Animator>() && ch &&
        !e.has<Ragdolled>() && !e.has<Driving>()) {
        ragdoll::StartOptions o;
        o.cause = info.cause;
        o.by = info.by;
        o.stagger = true;
        float push = melee ? std::min(6.f, info.impulse * 0.1f) * (ch->player ? 0.5f : 1.f) // the player keeps their feet
                           : std::min(2.5f, info.amount * 0.04f);
        o.velocity = normalize(float3{info.dir.x, 0, info.dir.z}) * push;
        ragdoll::start(world, physics, e, o);
    }
    return false;
}

std::string revive(World& world, Physics& physics, flecs::entity e) {
    if (!e.has<Dead>()) return "";
    e.remove<Dead>();
    if (Health* h = e.try_get_mut<Health>()) h->value = h->max, h->sinceHit = 1e9f, h->lastBy = 0;
    if (e.has<Ragdolled>()) return ragdoll::stop(world, physics, e, 0.f, false);
    return "";
}

json state(World& world, flecs::entity e) {
    json j = json::object();
    if (const Health* h = e.try_get<Health>()) {
        j["health"] = std::round(h->value * 10) / 10;
        j["max"] = h->max;
        j["armor"] = std::round(h->armor * 10) / 10;
        if (h->sinceHit < 1e8f) { // was hurt: how long ago, and by whom
            j["hurt_ago"] = std::round(h->sinceHit * 100) / 100;
            flecs::entity by(world.ecs(), h->lastBy);
            if (h->lastBy && by.is_alive() && by.name()) j["hurt_by"] = by.name().c_str();
        }
    } else if (e.has<Character>()) {
        j["health"] = 100, j["max"] = 100, j["armor"] = 0;
    }
    j["dead"] = e.has<Dead>();
    if (const Armed* a = e.try_get<Armed>()) {
        const WeaponDef* d = weapon(a->type);
        j["weapon"] = a->type;
        if (d && d->melee) j["melee"] = true, j["swinging"] = a->swing >= 0;
        else {
            j["mag"] = a->mag < 0 && d ? d->mag : a->mag;
            j["mag_size"] = d ? d->mag : 0;
            j["ammo"] = a->ammo;
        }
        j["reloading"] = a->reload > 0;
        j["switching"] = a->switching > 0;
        json list = json::array();
        for (const Carried& c : ring(*a)) {
            const WeaponDef* cd = weapon(c.type);
            json w = {{"type", c.type}};
            if (cd && !cd->melee) w["mag"] = c.mag < 0 ? cd->mag : c.mag, w["ammo"] = c.ammo;
            list.push_back(w);
        }
        j["weapons"] = list;
        j["slot"] = a->slot + 1;
        j["aiming"] = a->aimHold > 0;
        if (a->hasAim) j["aim"] = {a->aimPoint.x, a->aimPoint.y, a->aimPoint.z};
        flecs::entity m(world.ecs(), a->model);
        if (a->model && m.is_alive()) { // the gun in its hand
            const Attached* at = m.try_get<Attached>();
            json mj = {{"joint", at ? at->joint : ""}, {"posed", at && at->jointIndex >= 0}};
            if (const Transform* t = m.try_get<Transform>()) mj["pos"] = {t->pos.x, t->pos.y, t->pos.z};
            j["model"] = mj;
        }
        if (!d) j["error"] = "unknown weapon '" + a->type + "' (weapons: " + weaponNames() + ")";
    }
    return j;
}

void update(World& world, Physics& physics, float dt) {
    auto t0 = std::chrono::steady_clock::now();
    builtins();
    senses::advance(dt);
    Stats st;

    // Health: regeneration; anything set to 0 dies.
    std::vector<flecs::entity> dying;
    world.ecs().each([&](flecs::entity e, Health& h) {
        ++st.withHealth;
        if (e.has<Dead>()) {
            ++st.dead;
            return;
        }
        h.sinceHit += dt;
        if (h.regen > 0 && h.sinceHit > h.regenDelay) h.value = std::min(h.max, h.value + h.regen * dt);
        if (h.value <= 0) dying.push_back(e);
    });
    for (flecs::entity e : dying) {
        DamageInfo info;
        info.cause = "script";
        die(world, physics, e, info);
    }

    // Weapons: timers, models, aim poses.
    struct ModelJob {
        flecs::entity e;
        std::string type;
    };
    std::vector<ModelJob> models;
    struct MagJob {
        flecs::entity e;
        int where;
    };
    std::vector<MagJob> mags;
    std::vector<flecs::entity> unarmedModels, swaps, blows;
    world.ecs().each([&](flecs::entity e, Armed& a) {
        ++st.armed;
        const WeaponDef* d = weapon(a.type);
        a.cooldown = std::max(0.f, a.cooldown - dt);
        a.aimHold = std::max(0.f, a.aimHold - dt);
        if (a.switching > 0) { // lowered, swapped halfway, raised
            float before = a.switching;
            a.switching = std::max(0.f, a.switching - dt);
            if (a.switchTo >= 0 && a.switching <= kSwitchTime * 0.5f && before > 0) swaps.push_back(e);
        }
        if (a.swing >= 0) { // melee: the blow lands hit_at s in; the swing lasts its clip
            a.swing += dt;
            float len = d ? d->hitAt * 2.5f : 0.5f;
            if (const Animator* an = e.try_get<Animator>(); d && an && an->skinData)
                if (int c = an->skinData->clipIndex(d->swingClip); c >= 0) len = an->skinData->clips[c].duration;
            if (!a.swingLanded && d && a.swing >= d->hitAt) {
                a.swingLanded = true;
                if (!e.has<Ragdolled>() && !e.has<Dead>()) blows.push_back(e);
            }
            if (a.swing >= len || e.has<Ragdolled>()) a.swing = -1;
        }
        if (d && !d->showModel && (a.model || a.magModel)) { // nothing in the hand: the cleanup below removes them
            a.model = a.magModel = 0;
            a.magWhere = 0;
            a.modelOf.clear();
        }
        if (a.reload > 0) {
            a.reload -= dt;
            if (a.reload <= 0 && d) {
                a.reload = 0;
                int want = d->mag - std::max(0, a.mag);
                int take = a.ammo < 0 ? want : std::min(want, a.ammo);
                a.mag = std::max(0, a.mag) + take;
                if (a.ammo >= 0) a.ammo -= take;
            }
        }
        // Recoil: a critically damped spring (omega 20/s) kicked by each shot.
        { // exact step: x(t) = (x0 + (v0 + w x0) t) e^-wt
            const float w = 20.f, ex = std::exp(-w * dt);
            float b = a.kickVel + w * a.kick;
            a.kick = std::clamp((a.kick + b * dt) * ex, -5.f, 40.f);
            a.kickVel = (a.kickVel - w * b * dt) * ex;
        }
        bool wantModel = d && d->showModel && e.has<Animator>() && !e.has<Dead>();
        flecs::entity m(world.ecs(), a.model);
        if (wantModel && (!a.model || !m.is_alive() || a.modelOf != a.type + "@" + d->model))
            models.push_back({e, a.type});
        float progress = d && a.reload > 0 && d->reload > 0 ? 1.f - a.reload / d->reload : -1.f;
        if (wantModel && a.model && m.is_alive() && d->hasMag && !d->melee) {
            int want = magPhase(progress);
            if (want != a.magWhere || (a.magModel && !flecs::entity(world.ecs(), a.magModel).is_alive()))
                mags.push_back({e, want});
        }
        if (Animator* an = e.try_get_mut<Animator>()) {
            bool reloading = progress >= 0 && !e.has<Ragdolled>() && !e.has<Dead>();
            bool up = a.aimHold > 0 && d && !e.has<Ragdolled>();
            an->upperClip = d ? d->clip : "";
            an->upperTime = 0;
            if (reloading && an->skinData && !d->reloadClip.empty()) {
                int c = an->skinData->clipIndex(d->reloadClip);
                if (c >= 0) {
                    an->upperClip = d->reloadClip;
                    an->upperTime = progress * an->skinData->clips[c].duration;
                }
            }
            bool swinging = d && d->melee && a.swing >= 0 && !e.has<Ragdolled>();
            if (swinging && an->skinData) {
                int c = an->skinData->clipIndex(d->swingClip);
                if (c >= 0) an->upperClip = d->swingClip, an->upperTime = std::min(a.swing, an->skinData->clips[c].duration);
            }
            an->upperTarget = (up || reloading || swinging) && a.switching <= 0 ? 1.f : 0.f;
            an->ik.reload = reloading ? progress : -1.f;
            an->ik.recoil = a.kick;
            if (d) an->ik.magPos = d->magPos, an->ik.magDrop = d->magSize.y * 0.5f;
            if (up && a.hasAim) {
                const Transform& t = e.get<Transform>();
                float3 chest = t.pos + float3{0, 1.35f * t.scale.y, 0};
                float3 v = a.aimPoint - chest;
                float flat = std::sqrt(v.x * v.x + v.z * v.z);
                an->aimPitch = std::atan2(v.y, std::max(flat, 0.3f)) * kRadToDeg;
            } else if (!up) {
                an->aimPitch *= std::max(0.f, 1.f - dt * 6.f);
            }
            // IK: the other hand holds the weapon's support point while aiming.
            an->ik.supportTarget = (up && d->twoHanded) || (reloading && d->hasMag) ? 1.f : 0.f;
            an->ik.gripJoint = -1;
            if (d && an->skinData) {
                std::string hand = handJoint(*an->skinData, *d);
                const auto& J = an->skinData->joints;
                for (size_t i = 0; i < J.size(); ++i)
                    if (J[i].name == hand) an->ik.gripJoint = (int)i;
                an->ik.gripPos = holdFor(*an->skinData, *d, hand);
                an->ik.gripRot = quatFromEuler(d->holdRot);
                an->ik.support = d->support;
                an->ik.hold = d->hold == "shoulder" ? 2 : d->hold == "extended" ? 1 : 0;
                an->ik.stock = d->stock;
            }
        }
    });
    for (flecs::entity e : swaps) { // halfway through a switch: the new weapon into the hands
        Armed* a = e.try_get_mut<Armed>();
        if (!a || a->switchTo < 0) continue;
        int to = a->switchTo;
        a->switchTo = -1;
        killModel(world, *a);
        a = e.try_get_mut<Armed>();
        select(*a, to);
        g_events.push_back({"switch", nameOf(e), "", a->type, "", "", 0, 0, a->mag, a->ammo});
    }
    for (flecs::entity e : blows) { // melee blows landing
        if (!e.is_alive() || !e.has<Armed>()) continue;
        Armed a = e.get<Armed>();
        const WeaponDef* d = weapon(a.type);
        if (!d) continue;
        const Transform t = e.get<Transform>();
        float3 chest = t.pos + float3{0, 1.3f * t.scale.y, 0};
        float3 fwd = t.rot.rotate({0, 0, -1});
        if (a.hasAim) fwd = a.aimPoint - t.pos;
        fwd.y = 0;
        fwd = length(fwd) > 1e-4f ? normalize(fwd) : float3{0, 0, -1};
        float cosHalf = std::cos(d->arc * 0.5f * kDegToRad);
        flecs::entity best;
        float bestD = 1e9f;
        world.ecs().each([&](flecs::entity c, const Character&, const Transform& ct) {
            if (c.id() == e.id() || c.has<Dead>() || c.has<Driving>()) return;
            float3 v = ct.pos - t.pos;
            if (std::abs(v.y) > 1.2f) return;
            v.y = 0;
            float dist = length(v);
            if (dist > d->reach + 0.35f || dist >= bestD) return; // 0.35: the body's radius
            if (dist > 0.2f && dot(v * (1.f / dist), fwd) < cosHalf) return;
            best = c, bestD = dist;
        });
        uint64_t who = e.id();
        if (best) {
            float3 at = best.get<Transform>().pos + float3{0, 1.3f, 0};
            float3 dir = at - chest;
            float dl = std::max(0.01f, length(dir));
            dir = dir * (1.f / dl);
            auto wall = physics.raycast(chest, dir, dl, who);
            if (wall && wall->entity != best.id() && !flecs::entity(world.ecs(), wall->entity).has<Character>() &&
                wall->dist < dl - 0.4f)
                best = {}; // something between them
            if (best) {
                std::string part = "spine";
                if (auto b = ragdoll::hitTest(world, physics, best, chest, dir, dl + 0.5f)) part = b->joint, at = b->pos;
                DamageInfo info;
                info.amount = d->damage;
                info.by = who;
                info.cause = "melee";
                info.weapon = a.type;
                info.part = part;
                info.dir = fwd;
                info.impulse = d->impulse;
                uint64_t hitId = best.id();
                bool killed = damage(world, physics, best, info);
                if (killed) ragdoll::impulse(physics, flecs::entity(world.ecs(), hitId), part, fwd * d->impulse);
                uint32_t sid;
                audio::play(d->sound, {{"pos", {at.x, at.y, at.z}}, {"volume", d->volume}, {"range", 30},
                                       {"pitch", d->pitch * (0.92f + 0.16f * frand())}}, sid);
            }
        }
        if (!best) { // nobody: knock whatever loose thing is in front
            if (auto h = physics.raycast(chest - float3{0, 0.3f, 0}, fwd, d->reach, who);
                h && h->entity && h->entity != kTerrainBodyId) {
                flecs::entity he(world.ecs(), h->entity);
                if (!he.has<Character>()) {
                    physics.addImpulse(h->entity, fwd * d->impulse);
                    uint32_t sid;
                    audio::play(d->sound, {{"pos", {h->pos.x, h->pos.y, h->pos.z}}, {"volume", d->volume * 0.6f},
                                           {"range", 25}, {"pitch", d->pitch * 0.8f}}, sid);
                }
            }
        }
        senses::noise(chest, d->noise, "fight", who);
    }
    std::vector<flecs::entity> armsDown;
    world.ecs().each([&](flecs::entity e, Animator& an) {
        if (an.upperTarget > 0 && !e.has<Armed>()) armsDown.push_back(e);
    });
    for (flecs::entity e : armsDown) {
        Animator& an = e.get_mut<Animator>();
        an.upperTarget = 0;
        an.ik.supportTarget = 0;
    }
    for (auto& [e, type] : models) {
        Armed* a = e.try_get_mut<Armed>();
        const WeaponDef* d = weapon(type);
        const Animator* an = e.try_get<Animator>();
        if (!a || !d || !an || !an->skinData) continue;
        killModel(world, *a);
        std::string hand = handJoint(*an->skinData, *d);
        float3 hold = holdFor(*an->skinData, *d, hand);
        flecs::entity m = world.ecs().entity();
        json props = {{"attach", {{"to", nameOf(e)},
                                  {"joint", hand},
                                  {"pos", {hold.x, hold.y, hold.z}},
                                  {"rot", {d->holdRot.x, d->holdRot.y, d->holdRot.z}}}}};
        if (!d->model.empty()) props["model"] = d->model;
        else props["primitive"] = "cube", props["scale"] = {0.04, 0.1, 0.24},
        props["material"] = {{"color", {0.08, 0.08, 0.09}}, {"metallic", 0.6}, {"roughness", 0.4}};
        if (std::string err = applyProps(world, m, props); !err.empty()) {
            m.destruct();
            log::write(log::Level::Warn, "combat", "can't show the weapon: " + err, nameOf(e));
            continue;
        }
        m.add<WeaponModel>();
        a = e.try_get_mut<Armed>(); // applyProps above may have moved tables
        a->model = m.id();
        a->modelOf = type + "@" + d->model; // a new model in the def rebuilds it
    }
    // Magazines: in the gun, dropped (a falling box), or in the support hand.
    for (auto& [e, where] : mags) {
        Armed* a = e.try_get_mut<Armed>();
        const WeaponDef* d = a ? weapon(a->type) : nullptr;
        const Animator* an = e.try_get<Animator>();
        if (!a || !d || !an || !an->skinData) continue;
        flecs::entity old(world.ecs(), a->magModel);
        if (where == 0 && a->magWhere == 1 && old.is_alive() && old.has<Transform>()) {
            // The old magazine drops out of the gun.
            Transform ot = old.get<Transform>();
            json drop = {{"pos", {ot.pos.x, ot.pos.y, ot.pos.z}}, {"rot", {0, 0, 0}},
                         {"body", {{"type", "dynamic"}, {"mass", 0.3}}}};
            float3 eu = eulerFromQuat(ot.rot);
            drop["rot"] = {eu.x, eu.y, eu.z};
            if (!d->magModel.empty()) drop["model"] = d->magModel;
            else drop["primitive"] = "cube", drop["scale"] = {d->magSize.x, d->magSize.y, d->magSize.z},
                drop["material"] = {{"color", {0.03, 0.03, 0.03}}, {"roughness", 0.7}};
            spawnFx(world, drop, 8.f);
        }
        a = e.try_get_mut<Armed>();
        killMag(world, *a);
        a->magWhere = where;
        if (where == 0) continue;
        std::string hand = handJoint(*an->skinData, *d), joint = hand;
        float3 pos;
        float3 rot{0, 0, 0};
        if (where == 1) {
            float3 hold = holdFor(*an->skinData, *d, hand);
            pos = hold + quatFromEuler(d->holdRot).rotate(d->magPos);
            rot = d->holdRot;
        } else {
            joint = mirrorJoint(*an->skinData, hand);
            if (joint.empty()) continue; // no support hand: it just appears back in the gun
            pos = {0, d->magSize.y * 0.5f + 0.05f, 0}; // the hand's +Y runs along the fingers
        }
        json props = {{"attach", {{"to", nameOf(e)}, {"joint", joint}, {"pos", {pos.x, pos.y, pos.z}}, {"rot", {rot.x, rot.y, rot.z}}}}};
        if (!d->magModel.empty()) props["model"] = d->magModel;
        else props["primitive"] = "cube", props["scale"] = {d->magSize.x, d->magSize.y, d->magSize.z},
            props["material"] = {{"color", {0.03, 0.03, 0.03}}, {"roughness", 0.7}};
        flecs::entity mm = world.ecs().entity();
        if (std::string err = applyProps(world, mm, props); !err.empty()) {
            mm.destruct();
            log::write(log::Level::Warn, "combat", "can't show the magazine: " + err, nameOf(e));
            continue;
        }
        mm.add<WeaponModel>();
        a = e.try_get_mut<Armed>();
        a->magModel = mm.id();
    }
    // Weapon models whose owner is gone or no longer armed.
    world.ecs().each([&](flecs::entity m, const Attached& at) {
        if (!m.has<WeaponModel>()) return; // (a tag: flecs can't pass it to each())
        flecs::entity owner(world.ecs(), at.toId);
        if (!at.toId) return; // not resolved yet (this frame's new model)
        const Armed* a = owner.is_alive() ? owner.try_get<Armed>() : nullptr;
        if (!a || (a->model != m.id() && a->magModel != m.id())) unarmedModels.push_back(m);
    });
    for (flecs::entity m : unarmedModels) m.destruct();

    // Effects.
    std::vector<flecs::entity> expired;
    world.ecs().each([&](flecs::entity e, Fx& fx) {
        ++st.effects;
        fx.life -= dt;
        if (fx.life <= 0) expired.push_back(e);
    });
    for (flecs::entity e : expired) e.destruct();

    // Pickups (the `pickup` prop, and weapons the dead dropped): players take them by walking within 1.4 m, when they
    // help (a new weapon, rounds for one with limited ammo, health or armor below full).
    std::vector<std::pair<flecs::entity, flecs::entity>> taken;
    std::vector<flecs::entity> stale;
    world.ecs().each([&](flecs::entity p, Pickup& pk, const Transform& pt) {
        pk.age += dt;
        if (pk.dropped && pk.age > 120) {
            stale.push_back(p);
            return;
        }
        if (pk.dropped && pk.age < 0.8f) return;
        world.ecs().each([&](flecs::entity c, const Character& ch, const Transform& ct) {
            if (!ch.player || c.has<Dead>() || c.has<Driving>()) return;
            float3 d = pt.pos - ct.pos;
            if (std::abs(d.y) > 1.8f || d.x * d.x + d.z * d.z > 1.4f * 1.4f) return;
            taken.push_back({p, c});
        });
    });
    for (auto& [p, c] : taken) {
        if (!p.is_alive() || !c.is_alive()) continue;
        Pickup pk = p.get<Pickup>();
        bool used = false;
        std::string kind;
        if (!pk.weapon.empty()) {
            const Armed* before = c.try_get<Armed>();
            bool had = false;
            if (before) {
                had = before->type == pk.weapon;
                for (const Carried& k : before->carried) had |= k.type == pk.weapon;
            }
            bool changed = false;
            if (give(c, pk.weapon, pk.ammo, &changed).empty() && changed) used = true, kind = had ? "ammo" : "weapon";
        }
        if (pk.health > 0) {
            if (!c.has<Health>()) c.set<Health>({});
            Health& h = c.get_mut<Health>();
            if (h.value < h.max) h.value = std::min(h.max, h.value + pk.health), used = true, kind = kind.empty() ? "health" : kind;
        }
        if (pk.armor > 0) {
            if (!c.has<Health>()) c.set<Health>({});
            Health& h = c.get_mut<Health>();
            if (h.armor < 100) h.armor = std::min(100.f, h.armor + pk.armor), used = true, kind = kind.empty() ? "armor" : kind;
        }
        if (!used) continue;
        const Armed* a = c.try_get<Armed>();
        g_events.push_back({"pickup", nameOf(c), "", pk.weapon, "", kind, pk.health + pk.armor,
                            c.has<Health>() ? c.get<Health>().value : 100.f, a ? a->mag : 0, a ? a->ammo : 0});
        if (!pk.dropped) save::noteDestroyed(p); // a placed one stays taken in saves
        p.destruct();
    }
    for (flecs::entity p : stale) p.destruct();

    st.shots = g_shots;
    st.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    g_stats = st;
}

void clear(World& world) {
    std::vector<flecs::entity> gone;
    world.ecs().each([&](flecs::entity e, const Fx&) { gone.push_back(e); });
    world.ecs().each([&](flecs::entity e, const Attached&) {
        if (e.has<WeaponModel>()) gone.push_back(e);
    });
    world.ecs().each([&](flecs::entity e, const Pickup& p) {
        if (p.dropped) gone.push_back(e); // placed ones belong to the scene
    });
    for (flecs::entity e : gone)
        if (e.is_alive()) e.destruct();
    g_events.clear();
    senses::clear();
}

std::vector<Event> takeEvents() {
    std::vector<Event> out;
    out.swap(g_events);
    return out;
}

const Stats& stats() { return g_stats; }

} // namespace kairn::combat
