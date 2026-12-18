#pragma once
// Combat: health and damage (the `health` prop), weapons (the `weapon` prop and weapon definitions), hitscan shots
// that know which bone they hit, deaths as ragdolls, dropped weapons the player picks up, and the effects and noises
// that go with them. Game rules (wanted levels, missions, who is hostile) stay in project scripts. docs/combat.md.
#include "core/math.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <flecs.h>
#include <nlohmann/json.hpp>

namespace kairn {
class World;
class Physics;
} // namespace kairn

namespace kairn::combat {

struct WeaponDef {
    float damage = 25;        // per bullet (per pellet for shotguns), before body-part multipliers
    float rate = 4;           // shots per second at most
    int mag = 12;             // magazine size
    float reload = 1.5f;      // s
    float range = 150;        // m
    float spread = 2.5f;      // degrees: the cone shots land in from the hip
    float aimSpread = 0.4f;   // degrees: aimed
    int pellets = 1;
    bool automatic = false;   // holding fire keeps shooting
    float impulse = 12;       // N·s on whatever a bullet hits
    float falloff = 40;       // m: damage drops past this, to half at `range`
    float noise = 90;         // m: who hears the shot (AI senses)
    std::string model;        // attached to the hand; "" = a plain box
    float3 muzzle{0, 0.04f, -0.2f};       // in the model's frame (models: barrel along -Z, grip at the origin)
    std::string hand;         // joint it rides on ("" = found by name: a right hand, else right forearm)
    float3 holdPos{0, 0.02f, 0};          // offset from that joint
    float3 holdRot{90, 0, 0};             // degrees
    bool twoHanded = true;                // the other hand holds `support` while aiming (IK)
    float3 support{-0.045f, -0.075f, 0.02f}; // where the support hand's wrist goes, in the model's frame
    std::string hold = "extended";        // aiming: "extended" (pistols), "shoulder" (long guns), "clip" (as posed)
    float3 stock{0, 0.03f, 0.34f};        // "shoulder": the butt of the stock, in the model's frame
    std::string sound = "#gunshot";
    float volume = 1, pitch = 1;
    std::string clip = "aim"; // upper-body clip while aiming
    std::string reloadClip = "reload"; // upper-body clip played through a reload ("" or missing: none)
    float recoil = 6;         // degrees the muzzle kicks up per shot (the camera climbs a third of it)
    // The magazine (a separate model so a reload can swap it): pos = its center and size = its box, in the weapon
    // model's frame; `magModel` "" = a plain box. hasMag false: none shown, the support hand stays put.
    bool hasMag = true;
    float3 magPos{0, -0.055f, 0.01f}, magSize{0.022f, 0.1f, 0.03f};
    std::string magModel;
    bool showModel = true;    // false: nothing in the hand (fists)
    std::string drops;        // the weapon a dropped one becomes ("" = itself): NPC variants drop the player's kind
    // Melee: firing swings (the `swing_clip` on the upper body); `hit_at` s in, the nearest character within `reach`
    // m and `arc` degrees in front takes `damage` and is knocked off balance (impulse / 10 m/s). No ammo.
    bool melee = false;
    float reach = 1.7f, arc = 80, hitAt = 0.2f;
    std::string swingClip;
};

// Built-ins: "pistol", "smg", "rifle", "shotgun", "fists", "bat". define() adds or changes one (fields as in docs/combat.md).
std::string define(const std::string& name, const nlohmann::json& def);
const WeaponDef* weapon(const std::string& name);
nlohmann::json weaponJson(const std::string& name);
std::string weaponNames();

struct Hit {
    uint64_t entity = 0;
    std::string part;          // joint hit ("" = not a character)
    float3 pos, normal;
    float damage = 0;
    bool killed = false;
};
struct Shot {
    bool fired = false;
    std::string why;           // not fired: "reloading", "empty", "cooldown", ...
    std::vector<Hit> hits;
};

struct DamageInfo {
    float amount = 0;
    uint64_t by = 0;
    std::string cause = "script"; // "shot", "fall", "struck", "script", ...
    std::string weapon, part;
    float3 dir;                // direction it came from (pushes the body)
    float impulse = 0;
};

// Fires the entity's weapon at `target` (or where it aims). Errors only for misuse (no weapon, unknown type).
std::string fire(World& world, Physics& physics, flecs::entity shooter, std::optional<float3> target, Shot& out);
// Aims: the upper body raises the weapon toward `target` (nullopt: lowers it). Players aim through Gameplay.
void aim(flecs::entity e, std::optional<float3> target);
std::string reload(flecs::entity e);
// Changes the weapon in the hands (lowered, swapped halfway through kSwitchTime, raised): `which` is "next", "prev", a
// weapon type it carries, or a slot number "1".."9" (1 = the first in its list). "" or an error.
constexpr float kSwitchTime = 0.5f;
std::string switchWeapon(flecs::entity e, const std::string& which);
// Gives a weapon (with `ammo` spare rounds) or, if it has that weapon, adds the rounds. `changed` says whether
// anything changed (false: nine weapons already, or unlimited ammo).
std::string give(flecs::entity e, const std::string& type, int ammo, bool* changed = nullptr);
// Damage (or heal, with a negative amount) a character or anything with health. Returns whether it died.
bool damage(World& world, Physics& physics, flecs::entity target, const DamageInfo& info);
// Multiplayer: damage to a Remote entity goes to the engine that owns it (engine/net sets this; offline it is unset).
void setRemoteDamage(std::function<void(flecs::entity target, const DamageInfo& info)> forward);
// Brings the dead back: health to max, out of the ragdoll where it lies (no get-up clip). "" or an error.
std::string revive(World& world, Physics& physics, flecs::entity e);
nlohmann::json state(World& world, flecs::entity e);

// Each frame after ragdolls: timers, reloads, regeneration, aim poses, weapon models, effects, pickups.
void update(World& world, Physics& physics, float dt);
void clear(World& world);

struct Event {
    std::string event; // "damage" | "death" | "fire" | "reload" | "pickup" | "switch"
    std::string entity, by, weapon, part, cause;
    float amount = 0, health = 0;
    int mag = 0, ammo = 0;
};
std::vector<Event> takeEvents();

struct Stats {
    uint32_t armed = 0, withHealth = 0, dead = 0, shots = 0, effects = 0;
    float ms = 0;
};
const Stats& stats();

} // namespace kairn::combat
