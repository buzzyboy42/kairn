#include "world/props.h"

#include <algorithm>
#include <cmath>
#include <format>

using json = nlohmann::json;

namespace kairn {
namespace {

// Parse helpers throw std::string with a precise message; the public functions catch and return it.
float num(const json& j, const char* field) {
    if (!j.is_number()) throw std::format("'{}' must be a number, got {}", field, j.dump());
    return j.get<float>();
}

float3 vec3(const json& j, const char* field) {
    if (!j.is_array() || j.size() != 3 || !j[0].is_number() || !j[1].is_number() || !j[2].is_number())
        throw std::format("'{}' must be [x, y, z], got {}", field, j.dump());
    return {j[0].get<float>(), j[1].get<float>(), j[2].get<float>()};
}

float4 color(const json& j, const char* field) {
    if (!j.is_array() || (j.size() != 3 && j.size() != 4))
        throw std::format("'{}' must be [r, g, b] or [r, g, b, a] in 0-1, got {}", field, j.dump());
    for (auto& c : j)
        if (!c.is_number()) throw std::format("'{}' must contain numbers, got {}", field, j.dump());
    return {j[0].get<float>(), j[1].get<float>(), j[2].get<float>(), j.size() == 4 ? j[3].get<float>() : 1.f};
}

// Round for readable output (avoid 0.30000001192092896).
// Rounded in double precision (rounding in float leaves 1.600000023841858); whole numbers print without ".0".
json r4(float v) {
    double d = std::round((double)v * 10000.0) / 10000.0;
    if (d == std::floor(d) && std::abs(d) < 1e9) return (int64_t)d;
    return d;
}
json arr4(float3 v) { return json::array({r4(v.x), r4(v.y), r4(v.z)}); }

const char* kPrimitiveNames[] = {"cube", "sphere", "plane"};
const char* kBodyTypes[] = {"static", "dynamic", "kinematic"};
const char* kShapeNames[] = {"auto", "box", "sphere", "capsule", "mesh", "hull"};

template <size_t N>
int pick(const json& v, const char* field, const char* (&names)[N]) {
    std::string list;
    for (size_t i = 0; i < N; ++i) list += std::string(i ? ", " : "") + names[i];
    if (!v.is_string()) throw std::format("'{}' must be one of: {}; got {}", field, list, v.dump());
    for (size_t i = 0; i < N; ++i)
        if (v == names[i]) return (int)i;
    throw std::format("'{}' must be one of: {}; got {}", field, list, v.dump());
}

bool flag(const json& j, const char* field) {
    if (!j.is_boolean()) throw std::format("'{}' must be true or false, got {}", field, j.dump());
    return j.get<bool>();
}

// "body" value → Body (merging into `b`). Throws std::string.
Body parseBody(const json& v, Body b) {
    if (v.is_string()) {
        b.type = (BodyType)pick(v, "body", kBodyTypes);
    } else if (v.is_object()) {
        for (auto& [bk, bv] : v.items()) {
            if (bk == "type") b.type = (BodyType)pick(bv, "body.type", kBodyTypes);
            else if (bk == "shape") b.shape = (ShapeKind)pick(bv, "body.shape", kShapeNames);
            else if (bk == "size") {
                if (bv.is_number()) b.size = {bv.get<float>(), 0, 0};
                else if (bv.is_array() && bv.size() == 2 && bv[0].is_number() && bv[1].is_number())
                    b.size = {bv[0].get<float>(), bv[1].get<float>(), 0};
                else b.size = vec3(bv, "body.size");
            } else if (bk == "mass") b.mass = std::max(0.f, num(bv, "body.mass"));
            else if (bk == "friction") b.friction = std::max(0.f, num(bv, "body.friction"));
            else if (bk == "restitution") b.restitution = std::clamp(num(bv, "body.restitution"), 0.f, 1.f);
            else throw std::format("unknown body field '{}' (valid: type, shape, size, mass, friction, restitution)", bk);
        }
    } else {
        throw std::format("'body' must be \"static\", \"dynamic\", \"kinematic\", an object, or null; got {}", v.dump());
    }
    if (b.type == BodyType::Dynamic && b.shape == ShapeKind::Mesh)
        throw std::string("a dynamic body can't use shape \"mesh\" (use \"hull\", \"box\", \"sphere\" or \"capsule\")");
    return b;
}

BuildingDesc parseBuilding(const json& v, const BuildingDesc& base) {
    if (!v.is_object())
        throw std::format("'building' must be an object like {{\"size\": [10, 8], \"floors\": 3}} or null, got {}", v.dump());
    BuildingDesc b = base;
    for (auto& [k, f] : v.items()) {
        if (k == "footprint") {
            if (!f.is_array()) throw std::format("building.footprint must be [[x, z], ...], got {}", f.dump());
            b.footprint.clear();
            for (auto& p : f) {
                if (!p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number())
                    throw std::format("building.footprint: each point is [x, z], got {}", p.dump());
                b.footprint.push_back({p[0].get<float>(), p[1].get<float>()});
            }
        } else if (k == "size") {
            if (!f.is_array() || f.size() != 2 || !f[0].is_number() || !f[1].is_number())
                throw std::format("building.size must be [width, depth] in meters, got {}", f.dump());
            float w = f[0].get<float>() * 0.5f, d = f[1].get<float>() * 0.5f;
            b.footprint = {{-w, -d}, {w, -d}, {w, d}, {-w, d}};
        } else if (k == "floors") {
            float n = num(f, "building.floors");
            if (n != std::floor(n)) throw std::format("building.floors must be a whole number, got {}", n);
            b.floors = (uint32_t)std::max(0.f, n);
        } else if (k == "floor_height") b.floorHeight = num(f, "building.floor_height");
        else if (k == "roof") {
            std::string r = f.is_string() ? f.get<std::string>() : "";
            if (r == "flat") b.roof = RoofKind::Flat;
            else if (r == "gable") b.roof = RoofKind::Gable;
            else throw std::format("building.roof must be \"flat\" or \"gable\" (gable needs a 4-point footprint), got {}", f.dump());
        } else if (k == "color") b.color = vec3(f, "building.color");
        else if (k == "roof_color") b.roofColor = vec3(f, "building.roof_color");
        else if (k == "windows") b.windows = flag(f, "building.windows");
        else
            throw std::format("unknown building field '{}' (valid: footprint, size, floors, floor_height, roof, color, roof_color, "
                              "windows)", k);
    }
    if (std::string err = validateBuilding(b); !err.empty()) throw err;
    return b;
}

// "animation" value -> AnimationDesc: a clip name, "locomotion", or an object. Throws std::string.
AnimationDesc parseAnimation(const json& v, AnimationDesc a) {
    if (v.is_string()) {
        std::string n = v.get<std::string>();
        if (n.empty()) throw std::string("'animation' must name a clip, or be \"locomotion\" or an object");
        const AnimationDesc d; // playback starts over; walk/run speeds and ik are the entity's setup and stay
        a.speed = d.speed, a.loop = d.loop, a.fade = d.fade;
        if (n.size() > 5 && n.ends_with(".json")) { // an animation graph file
            a.graph = n, a.locomotion = false, a.clip.clear();
            return a;
        }
        a.graph.clear();
        a.locomotion = n == "locomotion";
        a.clip = a.locomotion ? "" : n;
        return a;
    }
    if (!v.is_object())
        throw std::format("'animation' must be a clip name, \"locomotion\" or an object like {{\"clip\": \"wave\", "
                          "\"loop\": false}}; got {}", v.dump());
    for (auto& [k, f] : v.items()) {
        if (k == "clip") {
            if (!f.is_string()) throw std::format("animation.clip must be a clip name, got {}", f.dump());
            a.clip = f.get<std::string>();
            a.locomotion = false;
            a.graph.clear();
        } else if (k == "graph") {
            if (!f.is_string() || f.get<std::string>().empty())
                throw std::format("animation.graph must be a graph file like \"anims/humanoid.json\", got {}", f.dump());
            a.graph = f.get<std::string>();
            a.clip.clear();
            a.locomotion = false;
        } else if (k == "locomotion") {
            a.locomotion = flag(f, "animation.locomotion");
            if (a.locomotion) a.graph.clear();
        }
        else if (k == "speed") a.speed = num(f, "animation.speed");
        else if (k == "loop") a.loop = flag(f, "animation.loop");
        else if (k == "fade") a.fade = std::max(0.f, num(f, "animation.fade"));
        else if (k == "walk_speed") a.walkSpeed = std::max(0.1f, num(f, "animation.walk_speed"));
        else if (k == "run_speed") a.runSpeed = std::max(0.2f, num(f, "animation.run_speed"));
        else if (k == "ik") {
            if (f.is_boolean()) a.ikFeet = a.ikHands = a.ikLook = f.get<bool>();
            else if (f.is_object()) {
                for (auto& [ik, iv] : f.items()) {
                    if (ik == "feet") a.ikFeet = flag(iv, "animation.ik.feet");
                    else if (ik == "hands") a.ikHands = flag(iv, "animation.ik.hands");
                    else if (ik == "look") a.ikLook = flag(iv, "animation.ik.look");
                    else throw std::format("unknown animation.ik field '{}' (valid: feet, hands, look)", ik);
                }
            } else
                throw std::format("animation.ik must be true, false or {{\"feet\": bool, \"hands\": bool, "
                                  "\"look\": bool}}; got {}", f.dump());
        } else
            throw std::format("unknown animation field '{}' (valid: clip, graph, locomotion, speed, loop, fade, "
                              "walk_speed, run_speed, ik)", k);
    }
    if (!a.locomotion && a.clip.empty() && a.graph.empty())
        throw std::string("'animation' needs a clip, a graph or \"locomotion\": true");
    if (a.locomotion && a.runSpeed <= a.walkSpeed)
        throw std::format("animation.run_speed ({}) must be above walk_speed ({})", a.runSpeed, a.walkSpeed);
    return a;
}

// "ragdoll" value -> RagdollDesc: true, false or an object. Throws std::string.
RagdollDesc parseRagdoll(const json& v, RagdollDesc r) {
    if (v.is_boolean()) {
        r.enabled = v.get<bool>();
        return r;
    }
    if (!v.is_object())
        throw std::format("'ragdoll' must be true, false or an object like {{\"impact\": 5, \"get_up\": 2.5}}; got {}",
                          v.dump());
    r.enabled = true;
    for (auto& [k, f] : v.items()) {
        if (k == "mass") r.mass = std::max(1.f, num(f, "ragdoll.mass"));
        else if (k == "impact") r.impact = std::max(0.f, num(f, "ragdoll.impact"));
        else if (k == "fall") r.fall = std::max(0.f, num(f, "ragdoll.fall"));
        else if (k == "get_up") r.getUp = std::max(0.f, num(f, "ragdoll.get_up"));
        else if (k == "muscle") r.muscle = std::clamp(num(f, "ragdoll.muscle"), 0.f, 1.f);
        else if (k == "bones") {
            if (!f.is_array()) throw std::format("ragdoll.bones must be a list of joint names, got {}", f.dump());
            r.bones.clear();
            for (const json& b : f) {
                if (!b.is_string()) throw std::format("ragdoll.bones must hold joint names, got {}", b.dump());
                r.bones.push_back(b.get<std::string>());
            }
        } else
            throw std::format("unknown ragdoll field '{}' (valid: mass, impact, fall, get_up, muscle, bones)", k);
    }
    return r;
}

// "health" value -> Health: a number (max, starting full) or an object. Throws std::string.
Health parseHealth(const json& v, Health h) {
    if (v.is_number()) {
        h.max = h.value = std::max(1.f, v.get<float>());
        return h;
    }
    if (!v.is_object())
        throw std::format("'health' must be a number or an object like {{\"max\": 100, \"armor\": 50}}; got {}", v.dump());
    bool value = false;
    for (auto& [k, f] : v.items()) {
        if (k == "max") h.max = std::max(1.f, num(f, "health.max"));
        else if (k == "value") h.value = std::max(0.f, num(f, "health.value")), value = true;
        else if (k == "armor") h.armor = std::max(0.f, num(f, "health.armor"));
        else if (k == "regen") h.regen = std::max(0.f, num(f, "health.regen"));
        else if (k == "regen_delay") h.regenDelay = std::max(0.f, num(f, "health.regen_delay"));
        else throw std::format("unknown health field '{}' (valid: max, value, armor, regen, regen_delay)", k);
    }
    if (!value && v.contains("max")) h.value = h.max;
    h.value = std::min(h.value, h.max);
    return h;
}

// One carried weapon: a type, or {type, mag, ammo}.
Carried parseCarried(const json& v, size_t i) {
    Carried c;
    if (v.is_string()) {
        c.type = v.get<std::string>();
        return c;
    }
    if (!v.is_object())
        throw std::format("weapon.carried[{}] must be a weapon type or {{\"type\": ..., \"ammo\": ...}}, got {}", i, v.dump());
    for (auto& [k, f] : v.items()) {
        if (k == "type") {
            if (!f.is_string()) throw std::format("weapon.carried[{}].type must be a weapon name, got {}", i, f.dump());
            c.type = f.get<std::string>();
        } else if (k == "mag") c.mag = std::max(-1, (int)num(f, "weapon.carried[].mag"));
        else if (k == "ammo") c.ammo = std::max(-1, (int)num(f, "weapon.carried[].ammo"));
        else throw std::format("unknown weapon.carried[{}] field '{}' (valid: type, mag, ammo)", i, k);
    }
    if (c.type.empty()) throw std::format("weapon.carried[{}] needs a type", i);
    return c;
}

// "weapon" value -> Armed: a weapon type, or {type, mag, ammo, carried, slot}. Throws std::string.
Armed parseWeapon(const json& v, Armed a) {
    a.switching = 0, a.switchTo = -1, a.swing = -1; // setting it (a load, world.set) ends a switch or swing under way
    if (v.is_string()) {
        if (a.type != v.get<std::string>()) a.mag = -1; // a new gun comes loaded
        a.type = v.get<std::string>();
        return a;
    }
    if (!v.is_object())
        throw std::format("'weapon' must be a weapon type or an object like {{\"type\": \"pistol\", \"ammo\": 60}}; got {}",
                          v.dump());
    for (auto& [k, f] : v.items()) {
        if (k == "type") {
            if (!f.is_string()) throw std::format("weapon.type must be a weapon name, got {}", f.dump());
            if (a.type != f.get<std::string>() && !v.contains("mag")) a.mag = -1;
            a.type = f.get<std::string>();
        } else if (k == "mag") a.mag = std::max(-1, (int)num(f, "weapon.mag"));
        else if (k == "ammo") a.ammo = std::max(-1, (int)num(f, "weapon.ammo"));
        else if (k == "carried") {
            if (!f.is_array())
                throw std::format("weapon.carried must be a list like [\"smg\", {{\"type\": \"rifle\", \"ammo\": 60}}], got {}",
                                  f.dump());
            a.carried.clear();
            for (size_t i = 0; i < f.size(); ++i) a.carried.push_back(parseCarried(f[i], i));
            if (a.carried.size() > 9) throw std::string("weapon.carried holds at most 9 weapons");
        } else if (k == "slot") a.slot = std::max(0, (int)num(f, "weapon.slot"));
        else throw std::format("unknown weapon field '{}' (valid: type, mag, ammo, carried, slot)", k);
    }
    if (a.type.empty()) throw std::string("weapon needs a type, e.g. {\"type\": \"pistol\"}");
    a.slot = std::min(a.slot, (int)a.carried.size());
    return a;
}

// "pickup" value -> Pickup: {weapon, ammo, health, armor}. Throws std::string.
Pickup parsePickup(const json& v, Pickup p) {
    if (!v.is_object())
        throw std::format("'pickup' must be an object like {{\"weapon\": \"rifle\", \"ammo\": 60}} or {{\"health\": 50}}; "
                          "got {}", v.dump());
    for (auto& [k, f] : v.items()) {
        if (k == "weapon") {
            if (!f.is_string()) throw std::format("pickup.weapon must be a weapon name, got {}", f.dump());
            p.weapon = f.get<std::string>();
        } else if (k == "ammo") p.ammo = std::max(0, (int)num(f, "pickup.ammo"));
        else if (k == "health") p.health = std::max(0.f, num(f, "pickup.health"));
        else if (k == "armor") p.armor = std::max(0.f, num(f, "pickup.armor"));
        else throw std::format("unknown pickup field '{}' (valid: weapon, ammo, health, armor)", k);
    }
    if (p.weapon.empty() && p.ammo == 0 && p.health == 0 && p.armor == 0)
        throw std::string("pickup gives nothing: set weapon (and ammo), health or armor");
    if (p.weapon.empty() && p.ammo > 0) throw std::string("pickup.ammo needs a weapon: the rounds are for that weapon");
    return p;
}

// "attach" value -> Attached: an entity name, or {to, joint, pos, rot}. Throws std::string.
Attached parseAttach(const json& v, Attached a) {
    if (v.is_string()) {
        a.to = v.get<std::string>();
        a.joint.clear();
        return a;
    }
    if (!v.is_object())
        throw std::format("'attach' must be an entity name or an object like {{\"to\": \"player\", \"joint\": \"hand.R\"}}; got {}",
                          v.dump());
    for (auto& [k, f] : v.items()) {
        if (k == "to") {
            if (!f.is_string()) throw std::format("attach.to must be an entity name, got {}", f.dump());
            a.to = f.get<std::string>();
        } else if (k == "joint") {
            if (!f.is_string()) throw std::format("attach.joint must be a joint name, got {}", f.dump());
            a.joint = f.get<std::string>();
        } else if (k == "pos") a.pos = vec3(f, "attach.pos");
        else if (k == "rot") a.rot = quatFromEuler(vec3(f, "attach.rot"));
        else throw std::format("unknown attach field '{}' (valid: to, joint, pos, rot)", k);
    }
    if (a.to.empty()) throw std::string("attach needs \"to\": the entity to ride on");
    a.toId = 0, a.jointIndex = -2;
    return a;
}

// "brain" value -> Brain: a brain type, or {type, vars}. Throws std::string.
Brain parseBrain(const json& v, Brain b) {
    if (v.is_string()) {
        b.type = v.get<std::string>();
        b.vars = "{}";
    } else if (v.is_object()) {
        for (auto& [k, f] : v.items()) {
            if (k == "type") {
                if (!f.is_string()) throw std::format("brain.type must be a brain name, got {}", f.dump());
                b.type = f.get<std::string>();
            } else if (k == "vars") {
                if (!f.is_object()) throw std::format("brain.vars must be an object, got {}", f.dump());
                b.vars = f.dump();
            } else throw std::format("unknown brain field '{}' (valid: type, vars)", k);
        }
    } else {
        throw std::format("'brain' must be a brain name (ai/brains/<name>.luau) or {{\"type\": ..., \"vars\": {{...}}}}, "
                          "got {}", v.dump());
    }
    if (b.type.empty() || b.type.find_first_of("/\\.") != std::string::npos)
        throw std::format("brain type '{}' must be a plain name: it loads ai/brains/<name>.luau", b.type);
    return b;
}

// "vehicle" value -> Vehicle. Throws std::string.
Vehicle parseVehicle(const json& v, Vehicle d) {
    if (v == true) return d;
    if (!v.is_object())
        throw std::format("'vehicle' must be true, an object like {{\"mass\": 1300, \"torque\": 350}}, or null; got {}",
                          v.dump());
    for (auto& [k, f] : v.items()) {
        auto pos = [&](float lo, float hi, const char* what) {
            if (!f.is_number() || f.get<float>() < lo || f.get<float>() > hi)
                throw std::format("vehicle.{} must be {} between {} and {}, got {}", k, what, lo, hi, f.dump());
            return f.get<float>();
        };
        if (k == "mass") d.mass = pos(50, 60000, "kg");
        else if (k == "torque") d.torque = pos(10, 20000, "Nm");
        else if (k == "steer") d.steer = pos(0, 70, "degrees");
        else if (k == "rear_drive") d.rearDrive = pos(0, 1, "a fraction");
        else if (k == "road_grip") d.roadGrip = pos(0, 1.5f, "a multiplier");
        else if (k == "spring_hz") d.springHz = pos(1.25f, 3, "Hz");
        else if (k == "sport_auto") {
            if (!f.is_boolean()) throw std::format("vehicle.sport_auto must be true or false, got {}", f.dump());
            d.sportAuto = f.get<bool>();
        } else if (k == "cockpit") {
            if (f.is_null() || f == false) d.cockpit.reset();
            else d.cockpit = vec3(f, "vehicle.cockpit");
        }
        else if (k == "sound") {
            if (f == false) d.sound = "";
            else if (f == true) d.sound = "#engine";
            else if (f.is_string()) d.sound = f.get<std::string>();
            else throw std::format("vehicle.sound must be true (the built-in engine), false, or a looped recording's path, got {}",
                                   f.dump());
        } else if (k == "sound_rpm") d.soundRpm = pos(100, 20000, "rpm");
        else throw std::format("unknown vehicle field '{}' (valid: mass, torque, steer, sound, sound_rpm, rear_drive, road_grip, spring_hz, sport_auto, cockpit)", k);
    }
    return d;
}

// A whole number: JSON integers, and floats with no fraction (Luau numbers arrive as 14.0).
bool isWhole(const json& f) { return f.is_number_integer() || (f.is_number_float() && std::floor(f.get<double>()) == f.get<double>()); }

// "traffic" value -> Traffic. Throws std::string.
Traffic parseTraffic(const json& v, Traffic t) {
    if (!v.is_object())
        throw std::format("'traffic' must be an object like {{\"count\": 12, \"radius\": 400}}, got {}", v.dump());
    for (auto& [k, f] : v.items()) {
        if (k == "count") {
            if (!isWhole(f) || f.get<int>() < 0 || f.get<int>() > 100)
                throw std::format("traffic.count must be a whole number 0-100, got {}", f.dump());
            // (count is the cars near the camera; more drive on out of sight as virtual cars)
            t.count = f.get<int>();
        } else if (k == "radius" || k == "speed") {
            if (!f.is_number() || f.get<float>() <= 0) throw std::format("traffic.{} must be a number > 0, got {}", k, f.dump());
            (k == "radius" ? t.radius : t.speed) = f.get<float>();
        } else if (k == "model") {
            if (!f.is_string()) throw std::format("traffic.model must be a model path, got {}", f.dump());
            t.model = f.get<std::string>();
        } else if (k == "full") {
            if (!f.is_number() || f.get<float>() < 0)
                throw std::format("traffic.full must be meters >= 0 (cars nearer are physics vehicles), got {}", f.dump());
            t.full = f.get<float>();
        } else {
            throw std::format("unknown traffic field '{}' (valid: count, radius, speed, model, full)", k);
        }
    }
    return t;
}

// "water" value -> Water. Throws std::string.
Water parseWater(const json& v, Water w) {
    if (v == true) return w;
    if (!v.is_object())
        throw std::format("'water' must be true (an ocean) or an object like {{\"size\": [200, 120], \"wind\": 5}}, got {}",
                          v.dump());
    auto num = [&](const json& f, const std::string& k, float lo, float hi, const char* unit) {
        if (!f.is_number() || f.get<float>() < lo || f.get<float>() > hi)
            throw std::format("water.{} must be {} between {} and {}, got {}", k, unit, lo, hi, f.dump());
        return f.get<float>();
    };
    for (auto& [k, f] : v.items()) {
        if (k == "size") {
            if (f.is_number()) {
                w.size = {num(f, k, 0, 100000, "meters"), f.get<float>()};
            } else if (f.is_array() && f.size() == 2 && f[0].is_number() && f[1].is_number() && f[0].get<float>() >= 0 &&
                       f[1].get<float>() >= 0) {
                w.size = {f[0].get<float>(), f[1].get<float>()};
            } else {
                throw std::format("water.size must be [x, z] meters (or 0 for an ocean without edges), got {}", f.dump());
            }
            if ((w.size.x == 0) != (w.size.y == 0))
                throw std::format("water.size must be both 0 (an ocean) or both > 0, got {}", f.dump());
        } else if (k == "wind") w.wind = num(f, k, 0, 40, "m/s");
        else if (k == "direction") w.direction = num(f, k, -360, 360, "degrees");
        else if (k == "choppy") w.choppy = num(f, k, 0, 2, "a number");
        else if (k == "clarity") w.clarity = num(f, k, 0.2f, 100, "meters");
        else if (k == "color") {
            if (!f.is_array() || f.size() != 3 || !f[0].is_number() || !f[1].is_number() || !f[2].is_number())
                throw std::format("water.color must be [r, g, b] (linear, 0-1), got {}", f.dump());
            w.color = {f[0].get<float>(), f[1].get<float>(), f[2].get<float>()};
        } else {
            throw std::format("unknown water field '{}' (valid: size, wind, direction, choppy, clarity, color)", k);
        }
    }
    return w;
}

// "sound" value -> Sound. A string is a looping point source. Throws std::string.
Sound parseSound(const json& v, Sound s) {
    if (v.is_string()) {
        s.clip = v.get<std::string>();
        return s;
    }
    if (!v.is_object())
        throw std::format("'sound' must be a clip path (\"sounds/fountain.wav\", or a generated \"#lapping\") or an object "
                          "like {{\"clip\": \"...\", \"range\": 30}}, got {}", v.dump());
    auto num = [&](const json& f, const std::string& k, float lo, float hi, const char* unit) {
        if (!f.is_number() || f.get<float>() < lo || f.get<float>() > hi)
            throw std::format("sound.{} must be {} between {} and {}, got {}", k, unit, lo, hi, f.dump());
        return f.get<float>();
    };
    for (auto& [k, f] : v.items()) {
        if (k == "clip") {
            if (!f.is_string() || f.get<std::string>().empty())
                throw std::format("sound.clip must be a path or a generated \"#name\", got {}", f.dump());
            s.clip = f.get<std::string>();
        } else if (k == "volume") s.volume = num(f, k, 0, 16, "a number");
        else if (k == "pitch") s.pitch = num(f, k, 0.05f, 4, "a number");
        else if (k == "range") s.range = num(f, k, 1, 5000, "meters");
        else if (k == "fade") s.fade = num(f, k, 0, 5000, "meters");
        else if (k == "loop" || k == "play") {
            if (!f.is_boolean()) throw std::format("sound.{} must be true or false, got {}", k, f.dump());
            (k == "loop" ? s.loop : s.play) = f.get<bool>();
        } else if (k == "bus") {
            if (!f.is_string()) throw std::format("sound.bus must be a bus name (sfx, ambience, music, ...), got {}", f.dump());
            s.bus = f.get<std::string>();
        } else if (k == "zone") {
            if (f.is_number() && f.get<float>() >= 0) s.zone = {f.get<float>(), f.get<float>(), f.get<float>()};
            else if (f.is_array() && f.size() == 3 && f[0].is_number() && f[1].is_number() && f[2].is_number() &&
                     f[0].get<float>() >= 0 && f[1].get<float>() >= 0 && f[2].get<float>() >= 0)
                s.zone = {f[0].get<float>(), f[1].get<float>(), f[2].get<float>()};
            else throw std::format("sound.zone must be a box size [x, y, z] in meters (or one number for a cube), got {}", f.dump());
        } else {
            throw std::format("unknown sound field '{}' (valid: clip, volume, pitch, range, loop, play, bus, zone, fade)", k);
        }
    }
    if (s.clip.empty()) throw std::string("sound needs a clip (a path, or a generated \"#name\")");
    return s;
}

// "population" value -> Population. Throws std::string.
Population parsePopulation(const json& v, Population p) {
    if (!v.is_object())
        throw std::format("'population' must be an object like {{\"count\": 30, \"radius\": 100, \"brain\": \"pedestrian\"}}, "
                          "got {}", v.dump());
    for (auto& [k, f] : v.items()) {
        if (k == "count") {
            if (!isWhole(f) || f.get<int>() < 0 || f.get<int>() > 1000)
                throw std::format("population.count must be a whole number 0-1000, got {}", f.dump());
            p.count = f.get<int>();
        } else if (k == "radius") {
            if (!f.is_number() || f.get<float>() <= 0) throw std::format("population.radius must be meters > 0, got {}", f.dump());
            p.radius = f.get<float>();
        } else if (k == "brain") {
            Brain b = parseBrain(f, Brain{p.brain, p.vars});
            p.brain = b.type;
            p.vars = b.vars;
        } else if (k == "model") {
            if (!f.is_string()) throw std::format("population.model must be a model path, got {}", f.dump());
            p.model = f.get<std::string>();
        } else if (k == "animation") {
            if (!f.is_string() || f.get<std::string>().empty())
                throw std::format("population.animation must be a clip, \"locomotion\" or a graph file, got {}", f.dump());
            p.animation = f.get<std::string>();
        } else if (k == "routine") {
            if (!f.is_boolean()) throw std::format("population.routine must be true or false, got {}", f.dump());
            p.routine = f.get<bool>();
        } else if (k == "full") {
            if (!f.is_number() || f.get<float>() < 0)
                throw std::format("population.full must be meters >= 0 (members nearer are full characters), got {}", f.dump());
            p.full = f.get<float>();
        } else {
            throw std::format("unknown population field '{}' (valid: count, radius, brain, model, animation, routine, full)", k);
        }
    }
    return p;
}

struct Staged {
    std::optional<Transform> transform;
    std::optional<std::optional<PrimitiveKind>> primitive; // outer: touched; inner nullopt: remove
    std::optional<std::optional<std::string>> model;
    std::optional<Material> material;
    std::optional<std::optional<Camera>> camera;
    std::optional<std::optional<Body>> body;
    std::optional<std::optional<Character>> character;
    std::optional<bool> ground;
    std::optional<std::optional<BuildingDesc>> building;
    std::optional<std::optional<AnimationDesc>> animation;
    std::optional<std::optional<Brain>> brain;
    std::optional<std::optional<Population>> population;
    std::optional<std::optional<Vehicle>> vehicle;
    std::optional<std::optional<Traffic>> traffic;
    std::optional<std::optional<Water>> water;
    std::optional<std::optional<Sound>> sound;
    std::optional<std::optional<RagdollDesc>> ragdoll;
    std::optional<std::optional<Health>> health;
    std::optional<std::optional<Armed>> weapon;
    std::optional<std::optional<Attached>> attach;
    std::optional<std::optional<Pickup>> pickup;
};

} // namespace

std::string applyProps(World& world, flecs::entity e, const json& props) {
    if (!props.is_object()) return "props must be an object, got " + props.dump();
    Staged s;
    try {
        Transform t = e.has<Transform>() ? e.get<Transform>() : Transform{};
        bool touchedT = false;
        for (auto& [key, v] : props.items()) {
            if (key == "pos") { t.pos = vec3(v, "pos"); touchedT = true; }
            else if (key == "rot") { t.rot = quatFromEuler(vec3(v, "rot")); touchedT = true; }
            else if (key == "scale") {
                if (v.is_number()) { float k = v.get<float>(); t.scale = {k, k, k}; }
                else t.scale = vec3(v, "scale");
                touchedT = true;
            } else if (key == "primitive") {
                if (v.is_null() || v == "none") { s.primitive = std::optional<PrimitiveKind>{}; continue; }
                if (!v.is_string()) throw std::format("'primitive' must be a string, got {}", v.dump());
                std::string name = v.get<std::string>();
                int found = -1;
                for (int i = 0; i < 3; ++i) if (name == kPrimitiveNames[i]) found = i;
                if (found < 0) throw std::format("unknown primitive '{}' (valid: cube, sphere, plane, none)", name);
                s.primitive = std::optional<PrimitiveKind>{(PrimitiveKind)found};
            } else if (key == "model") {
                if (v.is_null() || v == "") { s.model = std::optional<std::string>{}; continue; }
                if (!v.is_string()) throw std::format("'model' must be a path string, got {}", v.dump());
                s.model = std::optional<std::string>{v.get<std::string>()};
            } else if (key == "material") {
                if (!v.is_object()) throw std::format("'material' must be an object, got {}", v.dump());
                Material m = e.has<Material>() ? e.get<Material>() : Material{};
                for (auto& [mk, mv] : v.items()) {
                    if (mk == "color") m.color = color(mv, "material.color");
                    else if (mk == "metallic") m.metallic = num(mv, "material.metallic");
                    else if (mk == "roughness") m.roughness = num(mv, "material.roughness");
                    else if (mk == "emissive") m.emissive = vec3(mv, "material.emissive");
                    else throw std::format("unknown material field '{}' (valid: color, metallic, roughness, emissive)", mk);
                }
                s.material = m;
            } else if (key == "camera") {
                if (v.is_null() || v == false) { s.camera = std::optional<Camera>{}; continue; }
                Camera c = e.has<Camera>() ? e.get<Camera>() : Camera{};
                if (v.is_object()) {
                    for (auto& [ck, cv] : v.items()) {
                        if (ck == "fov") c.fov = num(cv, "camera.fov");
                        else if (ck == "near") c.near = num(cv, "camera.near");
                        else if (ck == "follow") {
                            if (cv.is_null()) c.follow.clear();
                            else if (!cv.is_string()) throw std::format("'camera.follow' must be an entity name, got {}", cv.dump());
                            else c.follow = cv.get<std::string>();
                        } else if (ck == "mode") {
                            static const char* modes[] = {"third", "first"};
                            c.mode = (CameraMode)pick(cv, "camera.mode", modes);
                        } else if (ck == "distance") c.distance = std::max(0.5f, num(cv, "camera.distance"));
                        else if (ck == "height") c.height = num(cv, "camera.height");
                        else if (ck == "focus") c.focus = std::max(0.f, num(cv, "camera.focus"));
                        else if (ck == "aperture") {
                            c.aperture = num(cv, "camera.aperture");
                            if (c.aperture != 0 && (c.aperture < 0.7f || c.aperture > 64))
                                throw std::format("'camera.aperture' is an f-number: 0.7-64 (1.4 shallow, 8 deep), or 0 for none; got {}", cv.dump());
                        } else throw std::format("unknown camera field '{}' (valid: fov, near, follow, mode, distance, height, focus, aperture)", ck);
                    }
                } else if (v != true) {
                    throw std::format("'camera' must be an object like {{\"fov\": 60}}, true, or null; got {}", v.dump());
                }
                s.camera = std::optional<Camera>{c};
            } else if (key == "body") {
                if (v.is_null() || v == false) { s.body = std::optional<Body>{}; continue; }
                Body b = parseBody(v, e.has<Body>() ? e.get<Body>() : Body{});
                s.body = std::optional<Body>{b};
            } else if (key == "character") {
                if (v.is_null() || v == false) { s.character = std::optional<Character>{}; continue; }
                Character c = e.has<Character>() ? e.get<Character>() : Character{};
                if (v.is_object()) {
                    for (auto& [ck, cv] : v.items()) {
                        if (ck == "height") c.height = std::max(0.3f, num(cv, "character.height"));
                        else if (ck == "radius") c.radius = std::max(0.05f, num(cv, "character.radius"));
                        else if (ck == "speed") c.speed = std::max(0.f, num(cv, "character.speed"));
                        else if (ck == "sprint_speed") c.sprintSpeed = std::max(0.f, num(cv, "character.sprint_speed"));
                        else if (ck == "aim_speed") c.aimSpeed = std::max(0.f, num(cv, "character.aim_speed"));
                        else if (ck == "jump") c.jump = std::max(0.f, num(cv, "character.jump"));
                        else if (ck == "player") c.player = flag(cv, "character.player");
                        else if (ck == "shoulder") c.shoulder = flag(cv, "character.shoulder");
                        else if (ck == "footsteps") c.footsteps = flag(cv, "character.footsteps");
                        else throw std::format("unknown character field '{}' (valid: height, radius, speed, sprint_speed, aim_speed, jump, "
                                               "player, shoulder, footsteps)", ck);
                    }
                } else if (v != true) {
                    throw std::format("'character' must be an object like {{\"player\": true}}, true, or null; got {}", v.dump());
                }
                if (c.height < 2 * c.radius + 0.05f)
                    throw std::format("character.height ({}) must exceed twice the radius ({})", c.height, c.radius);
                s.character = std::optional<Character>{c};
            } else if (key == "building") {
                if (v.is_null()) { s.building = std::optional<BuildingDesc>{}; continue; }
                const Building* cur = e.try_get<Building>();
                s.building = std::optional<BuildingDesc>{parseBuilding(v, cur ? cur->desc : BuildingDesc{})};
            } else if (key == "animation") {
                if (v.is_null()) { s.animation = std::optional<AnimationDesc>{}; continue; }
                const Animator* cur = e.try_get<Animator>();
                s.animation = std::optional<AnimationDesc>{parseAnimation(v, cur ? cur->desc : AnimationDesc{})};
            } else if (key == "ragdoll") {
                if (v.is_null()) { s.ragdoll = std::optional<RagdollDesc>{}; continue; }
                const RagdollDesc* cur = e.try_get<RagdollDesc>();
                s.ragdoll = std::optional<RagdollDesc>{parseRagdoll(v, cur ? *cur : RagdollDesc{})};
            } else if (key == "health") {
                if (v.is_null()) { s.health = std::optional<Health>{}; continue; }
                const Health* cur = e.try_get<Health>();
                s.health = std::optional<Health>{parseHealth(v, cur ? *cur : Health{})};
            } else if (key == "weapon") {
                if (v.is_null() || v == false) { s.weapon = std::optional<Armed>{}; continue; }
                const Armed* cur = e.try_get<Armed>();
                s.weapon = std::optional<Armed>{parseWeapon(v, cur ? *cur : Armed{})};
            } else if (key == "pickup") {
                if (v.is_null() || v == false) { s.pickup = std::optional<Pickup>{}; continue; }
                const Pickup* cur = e.try_get<Pickup>();
                s.pickup = std::optional<Pickup>{parsePickup(v, cur ? *cur : Pickup{})};
            } else if (key == "attach") {
                if (v.is_null() || v == false) { s.attach = std::optional<Attached>{}; continue; }
                const Attached* cur = e.try_get<Attached>();
                s.attach = std::optional<Attached>{parseAttach(v, cur ? *cur : Attached{})};
            } else if (key == "brain") {
                if (v.is_null() || v == false) { s.brain = std::optional<Brain>{}; continue; } // false: Luau has no nil values
                const Brain* cur = e.try_get<Brain>();
                s.brain = std::optional<Brain>{parseBrain(v, cur ? *cur : Brain{})};
            } else if (key == "vehicle") {
                if (v.is_null() || v == false) { s.vehicle = std::optional<Vehicle>{}; continue; }
                const Vehicle* cur = e.try_get<Vehicle>();
                s.vehicle = std::optional<Vehicle>{parseVehicle(v, cur ? *cur : Vehicle{})};
            } else if (key == "traffic") {
                if (v.is_null()) { s.traffic = std::optional<Traffic>{}; continue; }
                const Traffic* cur = e.try_get<Traffic>();
                s.traffic = std::optional<Traffic>{parseTraffic(v, cur ? *cur : Traffic{})};
            } else if (key == "water") {
                if (v.is_null() || v == false) { s.water = std::optional<Water>{}; continue; }
                const Water* cur = e.try_get<Water>();
                s.water = std::optional<Water>{parseWater(v, cur ? *cur : Water{})};
            } else if (key == "sound") {
                if (v.is_null() || v == false) { s.sound = std::optional<Sound>{}; continue; }
                const Sound* cur = e.try_get<Sound>();
                s.sound = std::optional<Sound>{parseSound(v, cur ? *cur : Sound{})};
            } else if (key == "population") {
                if (v.is_null()) { s.population = std::optional<Population>{}; continue; }
                const Population* cur = e.try_get<Population>();
                s.population = std::optional<Population>{parsePopulation(v, cur ? *cur : Population{})};
            } else if (key == "ground") {
                if (!v.is_boolean()) throw std::format("'ground' must be true or false, got {}", v.dump());
                s.ground = v.get<bool>();
            } else if (key == "name") {
                // Ignored: names come from the key / spawn argument. Accepted so get() output round-trips.
            } else {
                throw std::format("unknown prop '{}' (valid: pos, rot, scale, ground, primitive, model, building, material, "
                                  "camera, body, character, vehicle, animation, ragdoll, health, weapon, pickup, attach, brain, population, traffic, water, "
                                  "sound)", key);
            }
        }
        if (touchedT) s.transform = t;
        if (s.building && *s.building && ((s.model && *s.model) || (s.primitive && *s.primitive)))
            throw std::string("'building' generates its own mesh; remove 'model' / 'primitive' from this entity");
    } catch (const std::string& err) {
        return err;
    }

    // Everything parsed: commit.
    if (s.transform) e.set<Transform>(*s.transform);
    if (s.primitive) { if (*s.primitive) e.set<Primitive>({**s.primitive}); else e.remove<Primitive>(); }
    if (s.model) { if (*s.model) e.set<ModelRef>({**s.model}); else e.remove<ModelRef>(); }
    if (s.material) e.set<Material>(*s.material);
    if (s.camera) { if (*s.camera) e.set<Camera>(**s.camera); else e.remove<Camera>(); }
    if (s.body) { if (*s.body) e.set<Body>(**s.body); else e.remove<Body>(); }
    if (s.character) { if (*s.character) e.set<Character>(**s.character); else e.remove<Character>(); }
    if (s.ragdoll) { if (*s.ragdoll) e.set<RagdollDesc>(**s.ragdoll); else e.remove<RagdollDesc>(); }
    if (s.health) { if (*s.health) e.set<Health>(**s.health); else e.remove<Health>(); }
    if (s.weapon) { if (*s.weapon) e.set<Armed>(**s.weapon); else e.remove<Armed>(); } // combat removes its model
    if (s.attach) { if (*s.attach) e.set<Attached>(**s.attach); else e.remove<Attached>(); }
    if (s.pickup) { if (*s.pickup) e.set<Pickup>(**s.pickup); else e.remove<Pickup>(); }
    if (s.brain) {
        if (!*s.brain) {
            e.remove<Brain>();
            e.remove<NavAgent>();
        } else {
            Brain b = **s.brain;
            const Brain* cur = e.try_get<Brain>();
            b.revision = cur ? cur->revision + 1 : 1;
            e.set<Brain>(b);
        }
    }
    if (s.vehicle) { if (*s.vehicle) e.set<Vehicle>(**s.vehicle); else e.remove<Vehicle>(); }
    if (s.traffic) {
        if (!*s.traffic) {
            e.remove<Traffic>();
        } else {
            Traffic t = **s.traffic;
            const Traffic* cur = e.try_get<Traffic>();
            t.revision = cur ? cur->revision + 1 : 1;
            e.set<Traffic>(t);
        }
    }
    if (s.water) {
        if (!*s.water) {
            e.remove<Water>();
        } else {
            Water w = **s.water;
            const Water* cur = e.try_get<Water>();
            w.revision = cur ? cur->revision + 1 : 1;
            e.set<Water>(w);
        }
    }
    if (s.sound) {
        if (!*s.sound) {
            e.remove<Sound>();
        } else {
            Sound so = **s.sound;
            const Sound* cur = e.try_get<Sound>();
            so.revision = cur ? cur->revision + 1 : 1;
            e.set<Sound>(so);
        }
    }
    if (s.population) {
        if (!*s.population) {
            e.remove<Population>();
        } else {
            Population p = **s.population;
            const Population* cur = e.try_get<Population>();
            p.revision = cur ? cur->revision + 1 : 1;
            e.set<Population>(p);
        }
    }
    if (s.animation) {
        if (!*s.animation) e.remove<Animator>();
        else if (Animator* an = e.try_get_mut<Animator>()) an->desc = **s.animation; // keeps playing state: cross-fades
        else {
            Animator an2;
            an2.desc = **s.animation;
            e.set<Animator>(std::move(an2));
        }
    }
    if (s.building) {
        if (*s.building) {
            e.set<Building>({**s.building, (*s.building)->hash()});
            e.remove<Primitive>();
        } else {
            e.remove<Building>();
            e.remove<BuildingMesh>();
            if (const ModelRef* m = e.try_get<ModelRef>(); m && m->path.rfind("#bld/", 0) == 0) e.remove<ModelRef>();
        }
    }
    // ground: pos.y becomes the height above the terrain.
    bool posGiven = props.contains("pos");
    if (s.ground && !*s.ground && e.has<Grounded>()) {
        e.remove<Grounded>();
    } else if ((s.ground && *s.ground) || (e.has<Grounded>() && posGiven)) {
        float offset = posGiven ? s.transform->pos.y : (e.has<Grounded>() ? e.get<Grounded>().offset : 0.f);
        e.set<Grounded>({offset, 0});
        world.snapToGround(e);
    }
    return "";
}

void resetProps(flecs::entity e) {
    e.set<Transform>({});
    e.remove<Grounded>();
    e.remove<Primitive>();
    e.remove<ModelRef>();
    e.remove<Material>();
    e.remove<Camera>();
    e.remove<Body>();
    e.remove<Character>();
    e.remove<Building>();
    e.remove<BuildingMesh>();
}

json getProps(const World& world, flecs::entity e) {
    json j = json::object();
    j["name"] = e.name().c_str();
    if (const Transform* t = e.try_get<Transform>()) {
        j["pos"] = arr4(t->pos);
        if (const Grounded* g = e.try_get<Grounded>()) {
            j["pos"][1] = r4(g->offset);
            j["ground"] = true;
        }
        j["rot"] = arr4(eulerFromQuat(t->rot));
        if (t->scale.x == t->scale.y && t->scale.y == t->scale.z) j["scale"] = r4(t->scale.x);
        else j["scale"] = arr4(t->scale);
    }
    if (const Primitive* p = e.try_get<Primitive>()) j["primitive"] = kPrimitiveNames[(int)p->kind];
    if (const ModelRef* m = e.try_get<ModelRef>(); m && !e.has<Building>()) j["model"] = m->path;
    if (const Building* b = e.try_get<Building>()) {
        const BuildingDesc& d = b->desc;
        json fp = json::array();
        for (float2 p : d.footprint) fp.push_back({r4(p.x), r4(p.y)});
        j["building"] = {{"footprint", fp},
                         {"floors", d.floors},
                         {"floor_height", r4(d.floorHeight)},
                         {"roof", d.roof == RoofKind::Gable ? "gable" : "flat"},
                         {"color", arr4(d.color)},
                         {"roof_color", arr4(d.roofColor)},
                         {"windows", d.windows}};
    }
    if (const Material* m = e.try_get<Material>()) {
        j["material"] = {{"color", json::array({r4(m->color.x), r4(m->color.y), r4(m->color.z), r4(m->color.w)})},
                         {"metallic", r4(m->metallic)},
                         {"roughness", r4(m->roughness)},
                         {"emissive", arr4(m->emissive)}};
    }
    if (const Camera* c = e.try_get<Camera>()) {
        j["camera"] = {{"fov", r4(c->fov)}, {"near", r4(c->near)}};
        if (!c->follow.empty()) {
            j["camera"]["follow"] = c->follow;
            j["camera"]["mode"] = c->mode == CameraMode::First ? "first" : "third";
            j["camera"]["distance"] = r4(c->distance);
            j["camera"]["height"] = r4(c->height);
        }
        if (c->aperture > 0) j["camera"]["aperture"] = r4(c->aperture);
        if (c->focus > 0) j["camera"]["focus"] = r4(c->focus);
    }
    if (const Body* b = e.try_get<Body>()) {
        const Body d;
        if (b->shape == d.shape && b->size == d.size && b->mass == d.mass && b->friction == d.friction &&
            b->restitution == d.restitution) {
            j["body"] = kBodyTypes[(int)b->type];
        } else {
            json o = {{"type", kBodyTypes[(int)b->type]}};
            if (b->shape != d.shape) o["shape"] = kShapeNames[(int)b->shape];
            if (!(b->size == d.size)) o["size"] = arr4(b->size);
            if (b->mass != d.mass) o["mass"] = r4(b->mass);
            if (b->friction != d.friction) o["friction"] = r4(b->friction);
            if (b->restitution != d.restitution) o["restitution"] = r4(b->restitution);
            j["body"] = o;
        }
    }
    if (const Animator* an = e.has<Vehicle>() ? nullptr : e.try_get<Animator>()) { // vehicles: wheels, not a prop
        const AnimationDesc& a = an->desc;
        const AnimationDesc d;
        json o = json::object();
        if (!a.graph.empty()) o["graph"] = a.graph;
        else if (a.locomotion) o["locomotion"] = true;
        else o["clip"] = a.clip;
        if (a.speed != d.speed) o["speed"] = r4(a.speed);
        if (a.loop != d.loop) o["loop"] = a.loop;
        if (a.fade != d.fade) o["fade"] = r4(a.fade);
        if (a.locomotion && a.walkSpeed != d.walkSpeed) o["walk_speed"] = r4(a.walkSpeed);
        if (a.locomotion && a.runSpeed != d.runSpeed) o["run_speed"] = r4(a.runSpeed);
        if (!a.ikFeet && !a.ikHands && !a.ikLook) o["ik"] = false;
        else if (!a.ikFeet || !a.ikHands || !a.ikLook) {
            json ik = json::object();
            if (!a.ikFeet) ik["feet"] = false;
            if (!a.ikHands) ik["hands"] = false;
            if (!a.ikLook) ik["look"] = false;
            o["ik"] = ik;
        }
        if (o.size() == 1) j["animation"] = !a.graph.empty() ? json(a.graph) : a.locomotion ? json("locomotion") : json(a.clip);
        else j["animation"] = o;
    }
    if (const RagdollDesc* r = e.try_get<RagdollDesc>()) {
        RagdollDesc d;
        json o = json::object();
        if (r->mass != d.mass) o["mass"] = r4(r->mass);
        if (r->impact != d.impact) o["impact"] = r4(r->impact);
        if (r->fall != d.fall) o["fall"] = r4(r->fall);
        if (r->getUp != d.getUp) o["get_up"] = r4(r->getUp);
        if (r->muscle != d.muscle) o["muscle"] = r4(r->muscle);
        if (!r->bones.empty()) o["bones"] = r->bones;
        j["ragdoll"] = !r->enabled ? json(false) : o.empty() ? json(true) : o;
    }
    if (const Health* h = e.try_get<Health>()) {
        Health d;
        if (h->value == h->max && h->armor == d.armor && h->regen == d.regen && h->regenDelay == d.regenDelay)
            j["health"] = r4(h->max);
        else {
            json o = {{"max", r4(h->max)}, {"value", r4(h->value)}};
            if (h->armor != d.armor) o["armor"] = r4(h->armor);
            if (h->regen != d.regen) o["regen"] = r4(h->regen);
            if (h->regenDelay != d.regenDelay) o["regen_delay"] = r4(h->regenDelay);
            j["health"] = o;
        }
    }
    if (const Armed* a = e.try_get<Armed>()) {
        if (a->mag < 0 && a->ammo < 0 && a->carried.empty()) j["weapon"] = a->type;
        else {
            json o = {{"type", a->type}};
            if (a->mag >= 0) o["mag"] = a->mag;
            if (a->ammo >= 0) o["ammo"] = a->ammo;
            if (!a->carried.empty()) {
                json list = json::array();
                for (const Carried& c : a->carried) {
                    if (c.mag < 0 && c.ammo < 0) list.push_back(c.type);
                    else {
                        json co = {{"type", c.type}};
                        if (c.mag >= 0) co["mag"] = c.mag;
                        if (c.ammo >= 0) co["ammo"] = c.ammo;
                        list.push_back(co);
                    }
                }
                o["carried"] = list;
                if (a->slot) o["slot"] = a->slot;
            }
            j["weapon"] = o;
        }
    }
    if (const Pickup* p = e.try_get<Pickup>(); p && !p->dropped) {
        json o = json::object();
        if (!p->weapon.empty()) o["weapon"] = p->weapon;
        if (p->ammo) o["ammo"] = p->ammo;
        if (p->health) o["health"] = r4(p->health);
        if (p->armor) o["armor"] = r4(p->armor);
        j["pickup"] = o;
    }
    if (const Attached* a = e.try_get<Attached>()) {
        Attached d;
        if (a->joint.empty() && a->pos == d.pos && a->rot == d.rot) j["attach"] = a->to;
        else {
            json o = {{"to", a->to}};
            if (!a->joint.empty()) o["joint"] = a->joint;
            if (!(a->pos == d.pos)) o["pos"] = {r4(a->pos.x), r4(a->pos.y), r4(a->pos.z)};
            if (!(a->rot == d.rot)) {
                float3 r = eulerFromQuat(a->rot);
                o["rot"] = {r4(r.x), r4(r.y), r4(r.z)};
            }
            j["attach"] = o;
        }
    }
    if (const Brain* b = e.try_get<Brain>()) {
        if (b->vars == "{}") j["brain"] = b->type;
        else j["brain"] = {{"type", b->type}, {"vars", json::parse(b->vars)}};
    }
    if (const Vehicle* v = e.try_get<Vehicle>()) {
        Vehicle d;
        json o = json::object();
        if (v->mass != d.mass) o["mass"] = r4(v->mass);
        if (v->torque != d.torque) o["torque"] = r4(v->torque);
        if (v->steer != d.steer) o["steer"] = r4(v->steer);
        if (v->rearDrive != d.rearDrive) o["rear_drive"] = r4(v->rearDrive);
        if (v->roadGrip != d.roadGrip) o["road_grip"] = r4(v->roadGrip);
        if (v->springHz != d.springHz) o["spring_hz"] = r4(v->springHz);
        if (v->sportAuto) o["sport_auto"] = true;
        if (v->cockpit) o["cockpit"] = arr4(*v->cockpit);
        if (v->sound != d.sound) o["sound"] = v->sound.empty() ? json(false) : json(v->sound);
        if (v->soundRpm != d.soundRpm) o["sound_rpm"] = r4(v->soundRpm);
        j["vehicle"] = o.empty() ? json(true) : o;
    }
    if (const Traffic* t = e.try_get<Traffic>())
    {
        j["traffic"] = {{"count", t->count}, {"radius", r4(t->radius)}, {"speed", r4(t->speed)}, {"model", t->model}};
        if (t->full != Traffic{}.full) j["traffic"]["full"] = r4(t->full);
    }
    if (const Water* w = e.try_get<Water>()) {
        Water d;
        json o = json::object();
        if (w->size.x > 0) o["size"] = {r4(w->size.x), r4(w->size.y)};
        if (w->wind != d.wind) o["wind"] = r4(w->wind);
        if (w->direction != d.direction) o["direction"] = r4(w->direction);
        if (w->choppy != d.choppy) o["choppy"] = r4(w->choppy);
        if (w->clarity != d.clarity) o["clarity"] = r4(w->clarity);
        if (!(w->color == d.color)) o["color"] = {r4(w->color.x), r4(w->color.y), r4(w->color.z)};
        j["water"] = o.empty() ? json(true) : o;
    }
    if (const Sound* so = e.try_get<Sound>()) {
        Sound d;
        json o = {{"clip", so->clip}};
        if (so->volume != d.volume) o["volume"] = r4(so->volume);
        if (so->pitch != d.pitch) o["pitch"] = r4(so->pitch);
        if (so->range != d.range) o["range"] = r4(so->range);
        if (so->loop != d.loop) o["loop"] = so->loop;
        if (so->play != d.play) o["play"] = so->play;
        if (!so->bus.empty()) o["bus"] = so->bus;
        if (so->zone.x > 0) o["zone"] = {r4(so->zone.x), r4(so->zone.y), r4(so->zone.z)};
        if (so->fade != d.fade) o["fade"] = r4(so->fade);
        j["sound"] = o.size() == 1 ? json(so->clip) : o;
    }
    if (const Population* p = e.try_get<Population>()) {
        json o = {{"count", p->count}, {"radius", r4(p->radius)}, {"model", p->model}};
        if (p->animation != "locomotion") o["animation"] = p->animation;
        if (p->routine) o["routine"] = true;
        if (p->full != Population{}.full) o["full"] = r4(p->full);
        if (p->vars == "{}") o["brain"] = p->brain;
        else o["brain"] = {{"type", p->brain}, {"vars", json::parse(p->vars)}};
        j["population"] = o;
    }
    if (const Character* c = e.try_get<Character>()) {
        j["character"] = {{"height", r4(c->height)}, {"radius", r4(c->radius)}, {"speed", r4(c->speed)},
                          {"sprint_speed", r4(c->sprintSpeed)}, {"jump", r4(c->jump)}, {"player", c->player}};
        if (!c->footsteps) j["character"]["footsteps"] = false;
        if (c->shoulder) j["character"]["shoulder"] = true;
        if (c->aimSpeed != Character{}.aimSpeed) j["character"]["aim_speed"] = r4(c->aimSpeed);
    }
    (void)world;
    return j;
}

std::string applyEnv(Environment& env, const json& props) {
    if (!props.is_object()) return "env must be an object, got " + props.dump();
    Environment e = env;
    try {
        bool pinTouched = false;
        // A weather preset first, so explicit values in the same object win over it.
        if (props.contains("weather")) {
            const json& w = props["weather"];
            if (!w.is_string() || !e.applyWeatherPreset(w.get<std::string>()))
                throw std::format("'weather' must be \"clear\", \"cloudy\", \"overcast\", \"rain\", \"storm\" or "
                                  "\"fog\", got {}", w.dump());
        }
        for (auto& [k, v] : props.items()) {
            if (k == "weather" || k == "lightning") continue; // lightning: read only (storms make it)
            if (k == "time") {
                float t = num(v, "time");
                if (t < 0 || t > 24) throw std::format("'time' must be hours in 0-24, got {}", v.dump());
                e.time = t;
            }
            else if (k == "time_scale") e.timeScale = num(v, "time_scale");
            else if (k == "latitude") e.latitude = std::clamp(num(v, "latitude"), -90.f, 90.f);
            else if (k == "day_of_year") e.dayOfYear = num(v, "day_of_year");
            else if (k == "sun_elevation" || k == "sun_azimuth") {
                if (v.is_null() || v == "auto" || v == false) { e.sunPinned = false; continue; } // follow `time` again
                if (!pinTouched && !e.sunPinned) e.solarAngles(e.sunElevation, e.sunAzimuth); // pin where it is now
                pinTouched = true;
                e.sunPinned = true;
                (k == "sun_elevation" ? e.sunElevation : e.sunAzimuth) = num(v, k.c_str());
            }
            else if (k == "sun_intensity") e.sunIntensity = std::max(0.f, num(v, "sun_intensity"));
            else if (k == "sun_color") e.sunColor = vec3(v, "sun_color");
            else if (k == "haze") e.haze = e.target.haze = std::max(0.f, num(v, "haze"));
            else if (k == "fog_visibility")
                e.fogVisibility = e.target.fogVisibility = v.is_null() ? 0.f : std::max(0.f, num(v, "fog_visibility"));
            else if (k == "clouds") e.clouds = e.target.clouds = std::clamp(num(v, "clouds"), 0.f, 1.f);
            else if (k == "rain") e.rain = e.target.rain = std::clamp(num(v, "rain"), 0.f, 1.f);
            else if (k == "wetness") e.wetness = std::clamp(num(v, "wetness"), 0.f, 1.f);
            else if (k == "cloud_base") e.cloudBase = std::clamp(num(v, "cloud_base"), 100.f, 8000.f);
            else if (k == "cloud_thickness") e.cloudThickness = std::clamp(num(v, "cloud_thickness"), 100.f, 6000.f);
            else if (k == "weather_transition") e.weatherTransition = std::max(0.f, num(v, "weather_transition"));
            else if (k == "wind") {
                if (!v.is_array() || v.size() != 2 || !v[0].is_number() || !v[1].is_number())
                    throw std::format("'wind' must be [x, z] in m/s, e.g. [5, 2], got {}", v.dump());
                e.wind = {v[0].get<float>(), v[1].get<float>()};
            }
            else if (k == "fog_height") e.fogHeight = std::max(1.f, num(v, "fog_height"));
            else if (k == "fog_base") e.fogBase = num(v, "fog_base");
            else if (k == "ambient_intensity") e.ambientIntensity = std::max(0.f, num(v, "ambient_intensity"));
            else if (k == "exposure") e.exposure = num(v, "exposure");
            else if (k == "ev100") {
                if (v.is_null() || v == "auto") e.autoExposure = true;
                else { e.ev100 = num(v, "ev100"); e.autoExposure = false; }
            }
            else if (k == "bloom") e.bloom = std::clamp(num(v, "bloom"), 0.f, 1.f);
            else if (k == "shadow_distance") e.shadowDistance = std::clamp(num(v, "shadow_distance"), 5.f, 2000.f);
            else if (k == "clear" || k == "sky_color" || k == "ground_color")
                throw std::format("env field '{}' was removed: the sky and its lighting are now physically based "
                                  "(use time, haze, fog_visibility)", k);
            else
                throw std::format("unknown env field '{}' (valid: time, time_scale, latitude, day_of_year, sun_elevation, "
                                  "sun_azimuth, sun_intensity, sun_color, haze, fog_visibility, fog_height, fog_base, "
                                  "ambient_intensity, exposure, ev100, bloom, shadow_distance, weather, clouds, rain, "
                                  "wetness, wind, cloud_base, cloud_thickness, weather_transition)", k);
        }
    } catch (const std::string& err) {
        return err;
    }
    env = e;
    return "";
}

std::string applyTerrain(TerrainDesc& desc, const json& props) {
    if (!props.is_object()) return "terrain must be an object, got " + props.dump();
    TerrainDesc d = desc;
    auto vec2 = [](const json& j, const char* field) {
        if (!j.is_array() || j.size() != 2 || !j[0].is_number() || !j[1].is_number())
            throw std::format("'{}' must be [x, z], got {}", field, j.dump());
        return float2{j[0].get<float>(), j[1].get<float>()};
    };
    try {
        for (auto& [k, v] : props.items()) {
            if (k == "size") d.size = num(v, "terrain.size");
            else if (k == "spacing") d.spacing = num(v, "terrain.spacing");
            else if (k == "center") d.center = vec2(v, "terrain.center");
            else if (k == "base") d.base = num(v, "terrain.base");
            else if (k == "height") d.height = num(v, "terrain.height");
            else if (k == "seed") {
                double sv = v.is_number() ? v.get<double>() : -1;
                if (sv < 0 || sv != std::floor(sv) || sv > 4294967295.0)
                    throw std::format("'terrain.seed' must be a whole number >= 0, got {}", v.dump());
                d.seed = (uint32_t)sv;
            }
            else if (k == "feature_size") d.featureSize = num(v, "terrain.feature_size");
            else if (k == "mountains") d.mountains = num(v, "terrain.mountains");
            else if (k == "heightmap") {
                if (!v.is_null() && !v.is_string()) throw std::format("'terrain.heightmap' must be a path or null, got {}", v.dump());
                d.heightmap = v.is_null() ? "" : v.get<std::string>();
            }
            else if (k == "collision") {
                if (!v.is_boolean()) throw std::format("'terrain.collision' must be true or false, got {}", v.dump());
                d.collision = v.get<bool>();
            }
            else if (k == "flat") {
                if (v.is_null() || (v.is_object() && v.empty())) { d.flats.clear(); continue; } // {} from Luau
                if (!v.is_array()) throw std::format("'terrain.flat' must be a list of {{pos: [x, z], radius, falloff, height}}, got {}", v.dump());
                d.flats.clear();
                for (auto& f : v) {
                    if (!f.is_object()) throw std::format("'terrain.flat' entries must be objects, got {}", f.dump());
                    TerrainFlat tf;
                    bool hasPos = false;
                    for (auto& [fk, fv] : f.items()) {
                        if (fk == "pos") { tf.pos = vec2(fv, "terrain.flat.pos"); hasPos = true; }
                        else if (fk == "radius") tf.radius = num(fv, "terrain.flat.radius");
                        else if (fk == "falloff") tf.falloff = num(fv, "terrain.flat.falloff");
                        else if (fk == "height") { tf.height = num(fv, "terrain.flat.height"); tf.hasHeight = true; }
                        else throw std::format("unknown terrain.flat field '{}' (valid: pos, radius, falloff, height)", fk);
                    }
                    if (!hasPos) throw std::string("terrain.flat entries need 'pos': [x, z]");
                    d.flats.push_back(tf);
                }
            }
            else if (k == "scatter") {
                if (v.is_null() || (v.is_object() && v.empty())) { d.scatter.clear(); continue; }
                if (!v.is_array())
                    throw std::format("'terrain.scatter' must be a list of {{model, density, ...}}, got {}", v.dump());
                d.scatter.clear();
                auto range = [](const json& j, const char* field) {
                    if (j.is_number()) return float2{j.get<float>(), j.get<float>()};
                    if (!j.is_array() || j.size() != 2 || !j[0].is_number() || !j[1].is_number())
                        throw std::format("'{}' must be [min, max] or a number, got {}", field, j.dump());
                    return float2{j[0].get<float>(), j[1].get<float>()};
                };
                for (auto& r : v) {
                    if (!r.is_object()) throw std::format("'terrain.scatter' entries must be objects, got {}", r.dump());
                    ScatterRule sr;
                    for (auto& [rk, rv] : r.items()) {
                        if (rk == "model") {
                            if (!rv.is_string() || rv.get<std::string>().empty())
                                throw std::format("'terrain.scatter.model' must be a path, got {}", rv.dump());
                            sr.model = rv.get<std::string>();
                        }
                        else if (rk == "density") sr.density = std::clamp(num(rv, "terrain.scatter.density"), 0.f, 400.f);
                        else if (rk == "scale") sr.scale = range(rv, "terrain.scatter.scale");
                        else if (rk == "slope_max") sr.slopeMax = num(rv, "terrain.scatter.slope_max");
                        else if (rk == "height") sr.heightRange = range(rv, "terrain.scatter.height");
                        else if (rk == "cluster") sr.cluster = std::clamp(num(rv, "terrain.scatter.cluster"), 0.f, 1.f);
                        else if (rk == "align") {
                            if (!rv.is_boolean()) throw std::format("'terrain.scatter.align' must be true or false, got {}", rv.dump());
                            sr.align = rv.get<bool>();
                        }
                        else if (rk == "sink") sr.sink = num(rv, "terrain.scatter.sink");
                        else if (rk == "seed") sr.seed = (uint32_t)std::max(0.f, num(rv, "terrain.scatter.seed"));
                        else if (rk == "body") {
                            if (rv.is_null() || rv == false) sr.body.reset();
                            else sr.body = parseBody(rv, Body{});
                        }
                        else throw std::format("unknown terrain.scatter field '{}' (valid: model, density, scale, slope_max, "
                                               "height, cluster, align, sink, seed, body)", rk);
                    }
                    if (sr.model.empty()) throw std::string("terrain.scatter entries need 'model'");
                    if (sr.body && sr.body->type == BodyType::Dynamic)
                        throw std::string("terrain.scatter.body must be static (scattered objects don't move)");
                    d.scatter.push_back(sr);
                }
            }
            else if (k == "material") {
                if (!v.is_object()) throw std::format("'terrain.material' must be an object, got {}", v.dump());
                TerrainMaterial& m = d.material;
                for (auto& [mk, mv] : v.items()) {
                    auto col = [&](const char* f) { float4 c = color(mv, f); return float3{c.x, c.y, c.z}; };
                    if (mk == "grass") m.grass = col("terrain.material.grass");
                    else if (mk == "dry") m.dry = col("terrain.material.dry");
                    else if (mk == "rock") m.rock = col("terrain.material.rock");
                    else if (mk == "dirt") m.dirt = col("terrain.material.dirt");
                    else if (mk == "snow") m.snow = col("terrain.material.snow");
                    else if (mk == "snow_line") m.snowLine = mv.is_null() ? 1e9f : num(mv, "terrain.material.snow_line");
                    else if (mk == "rock_slope") m.rockSlope = std::clamp(num(mv, "terrain.material.rock_slope"), 1.f, 89.f);
                    else throw std::format("unknown terrain.material field '{}' (valid: grass, dry, rock, dirt, snow, "
                                           "snow_line, rock_slope)", mk);
                }
            }
            else
                throw std::format("unknown terrain field '{}' (valid: size, spacing, center, base, height, seed, "
                                  "feature_size, mountains, heightmap, flat, material, scatter, collision)", k);
        }
    } catch (const std::string& err) {
        return err;
    }
    if (std::string err = validateTerrain(d); !err.empty()) return err;
    desc = d;
    return "";
}

json getTerrain(const TerrainDesc& d) {
    json j = json::object();
    j["size"] = r4(d.size);
    j["spacing"] = r4(d.spacing);
    if (d.center.x != 0 || d.center.y != 0) j["center"] = json::array({r4(d.center.x), r4(d.center.y)});
    if (d.base != 0) j["base"] = r4(d.base);
    j["height"] = r4(d.height);
    if (!d.heightmap.empty()) j["heightmap"] = d.heightmap;
    else {
        j["seed"] = d.seed;
        j["feature_size"] = r4(d.featureSize);
        j["mountains"] = r4(d.mountains);
    }
    if (!d.flats.empty()) {
        json fl = json::array();
        for (auto& f : d.flats) {
            json o = {{"pos", json::array({r4(f.pos.x), r4(f.pos.y)})}, {"radius", r4(f.radius)}, {"falloff", r4(f.falloff)}};
            if (f.hasHeight) o["height"] = r4(f.height);
            fl.push_back(o);
        }
        j["flat"] = fl;
    }
    const TerrainMaterial def, &m = d.material;
    if (!(m == def)) {
        json mj = json::object();
        if (!(m.grass == def.grass)) mj["grass"] = arr4(m.grass);
        if (!(m.dry == def.dry)) mj["dry"] = arr4(m.dry);
        if (!(m.rock == def.rock)) mj["rock"] = arr4(m.rock);
        if (!(m.dirt == def.dirt)) mj["dirt"] = arr4(m.dirt);
        if (!(m.snow == def.snow)) mj["snow"] = arr4(m.snow);
        if (m.snowLine != def.snowLine) mj["snow_line"] = r4(m.snowLine);
        if (m.rockSlope != def.rockSlope) mj["rock_slope"] = r4(m.rockSlope);
        j["material"] = mj;
    }
    if (!d.scatter.empty()) {
        json sc = json::array();
        const ScatterRule def;
        for (const ScatterRule& r : d.scatter) {
            json o = {{"model", r.model}, {"density", r4(r.density)}};
            if (!(r.scale == def.scale)) o["scale"] = json::array({r4(r.scale.x), r4(r.scale.y)});
            if (r.slopeMax != def.slopeMax) o["slope_max"] = r4(r.slopeMax);
            if (!(r.heightRange == def.heightRange)) o["height"] = json::array({r4(r.heightRange.x), r4(r.heightRange.y)});
            if (r.cluster != def.cluster) o["cluster"] = r4(r.cluster);
            if (r.align) o["align"] = true;
            if (r.sink != 0) o["sink"] = r4(r.sink);
            if (r.seed) o["seed"] = r.seed;
            if (r.body) {
                const char* types[] = {"static", "dynamic", "kinematic"};
                const char* shapes[] = {"auto", "box", "sphere", "capsule", "mesh", "hull"};
                json b = {{"type", types[(int)r.body->type]}, {"shape", shapes[(int)r.body->shape]}};
                if (r.body->size.x || r.body->size.y || r.body->size.z) b["size"] = arr4(r.body->size);
                o["body"] = b;
            }
            sc.push_back(o);
        }
        j["scatter"] = sc;
    }
    if (!d.collision) j["collision"] = false;
    return j;
}

std::string applyStreaming(StreamingSettings& out, const json& props) {
    if (!props.is_object()) return "streaming must be an object, got " + props.dump();
    StreamingSettings s = out;
    try {
        for (auto& [k, v] : props.items()) {
            auto ranged = [&](const char* field, float lo, float hi) {
                float x = num(v, std::format("streaming.{}", field).c_str());
                if (x < lo || x > hi) throw std::format("streaming.{} must be {} to {}, got {}", field, lo, hi, x);
                return x;
            };
            if (k == "cell_size") s.cellSize = ranged("cell_size", 16.f, 4096.f);
            else if (k == "radius") s.radius = ranged("radius", 16.f, 20000.f);
            else if (k == "budget_ms") s.budgetMs = ranged("budget_ms", 0.25f, 50.f);
            else if (k == "hlod") s.hlod = flag(v, "streaming.hlod");
            else throw std::format("unknown streaming field '{}' (valid: cell_size, radius, budget_ms, hlod)", k);
        }
    } catch (const std::string& err) {
        return err;
    }
    out = s;
    return "";
}

std::string applyRoads(std::vector<RoadDesc>& out, const json& section) {
    if (!section.is_object())
        return "roads must be an object of named roads, e.g. {\"main\": {\"points\": [[0, 0], [200, 50]], \"width\": 8}}, got " +
               section.dump();
    std::vector<RoadDesc> roads;
    try {
        for (auto& [name, r] : section.items()) {
            if (r.is_null()) continue;
            if (!r.is_object()) throw std::format("roads.{} must be an object {{points, width, surface}}, got {}", name, r.dump());
            RoadDesc d;
            d.name = name;
            bool hasPoints = false;
            for (auto& [k, v] : r.items()) {
                if (k == "points") {
                    if (!v.is_array() || v.size() < 2)
                        throw std::format("roads.{}.points must list at least 2 points [[x, z], ...], got {}", name, v.dump());
                    for (auto& p : v) {
                        if (!p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number())
                            throw std::format("roads.{}.points: each point is [x, z], got {}", name, p.dump());
                        d.points.push_back({p[0].get<float>(), p[1].get<float>()});
                    }
                    hasPoints = true;
                } else if (k == "width") {
                    d.width = num(v, "roads.width");
                    if (d.width < 2 || d.width > 40) throw std::format("roads.{}.width must be 2 to 40 m, got {}", name, d.width);
                } else if (k == "surface") {
                    std::string s = v.is_string() ? v.get<std::string>() : "";
                    if (s == "asphalt") d.surface = RoadSurface::Asphalt;
                    else if (s == "dirt") d.surface = RoadSurface::Dirt;
                    else throw std::format("roads.{}.surface must be \"asphalt\" or \"dirt\", got {}", name, v.dump());
                } else {
                    throw std::format("unknown field roads.{}.{} (valid: points, width, surface)", name, k);
                }
            }
            if (!hasPoints) throw std::format("roads.{} needs \"points\": [[x, z], ...]", name);
            roads.push_back(std::move(d));
        }
    } catch (const std::string& err) {
        return err;
    }
    out = std::move(roads);
    return "";
}

json getRoads(const std::vector<RoadDesc>& roads) {
    json j = json::object();
    for (const RoadDesc& r : roads) {
        json pts = json::array();
        for (float2 p : r.points) pts.push_back({r4(p.x), r4(p.y)});
        j[r.name] = {{"points", pts}, {"width", r4(r.width)}, {"surface", r.surface == RoadSurface::Asphalt ? "asphalt" : "dirt"}};
    }
    return j;
}

json getStreaming(const StreamingSettings& s) {
    return {{"cell_size", r4(s.cellSize)}, {"radius", r4(s.radius)}, {"budget_ms", r4(s.budgetMs)}, {"hlod", s.hlod}};
}

json getEnv(const Environment& e) {
    json j = {{"time", r4(e.time)},
              {"time_scale", r4(e.timeScale)},
              {"latitude", r4(e.latitude)},
              {"day_of_year", r4(e.dayOfYear)},
              {"sun_intensity", r4(e.sunIntensity)},
              {"sun_color", arr4(e.sunColor)},
              {"haze", r4(e.haze)},
              {"fog_visibility", r4(e.fogVisibility)},
              {"fog_height", r4(e.fogHeight)},
              {"fog_base", r4(e.fogBase)},
              {"ambient_intensity", r4(e.ambientIntensity)},
              {"exposure", r4(e.exposure)},
              {"ev100", e.autoExposure ? json("auto") : json(r4(e.ev100))},
              {"bloom", r4(e.bloom)},
              {"shadow_distance", r4(e.shadowDistance)},
              {"weather", e.weather},
              {"lightning", r4(e.lightning)},
              {"clouds", r4(e.clouds)},
              {"rain", r4(e.rain)},
              {"wetness", r4(e.wetness)},
              {"wind", {r4(e.wind.x), r4(e.wind.y)}},
              {"cloud_base", r4(e.cloudBase)},
              {"cloud_thickness", r4(e.cloudThickness)},
              {"weather_transition", r4(e.weatherTransition)}};
    if (e.sunPinned) {
        j["sun_elevation"] = r4(e.sunElevation);
        j["sun_azimuth"] = r4(e.sunAzimuth);
    }
    return j;
}

} // namespace kairn
