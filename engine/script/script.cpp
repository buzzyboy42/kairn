#include "anim/graph.h"
#include "script/script.h"

#include "ai/nav.h"
#include "vehicle/vehicles.h"
#include "water/water.h"
#include "audio/audio.h"
#include "ui/ui.h"
#include "save/save.h"
#include "ai/population.h"
#include "net/net.h"
#include "ai/senses.h"
#include "anim/ragdoll.h"
#include "combat/combat.h"
#include "game/director.h"
#include "assets/model.h"

#include "core/log.h"
#include "input/input.h"
#include "physics/physics.h"
#include "world/props.h"
#include "world/world.h"

#include "lua.h"
#include "luacode.h"
#include "lualib.h"

#include <chrono>
#include <map>
#include <memory>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>

namespace kairn {
namespace {

// Single VM, so bindings reach engine state through these.
World* g_world = nullptr;
Input* g_input = nullptr;
Physics* g_physics = nullptr;
const EngineClock* g_clock = nullptr;
std::filesystem::path g_projectDir;
uint32_t g_aiGeneration = 1; // bumped when a file under ai/ changes: brains reload their modules
std::string* g_capture = nullptr; // when set, print() appends here as well as logging
std::chrono::steady_clock::time_point g_deadline;
double g_budget = 0;

void interruptCallback(lua_State* L, int gc) {
    if (gc >= 0) return;
    if (std::chrono::steady_clock::now() > g_deadline) {
        lua_rawcheckstack(L, 1);
        luaL_error(L, "script exceeded its %.0f ms time budget (infinite loop?)", g_budget * 1000.0);
    }
}

// Split "main.luau:12: message" into where + message.
void splitError(const std::string& e, std::string& where, std::string& msg) {
    static const std::regex re(R"(^([^:\s]+):(\d+): (.*)$)");
    std::smatch m;
    if (std::regex_match(e, m, re)) {
        where = m[1].str() + ":" + m[2].str();
        msg = m[3].str();
    } else {
        where.clear();
        msg = e;
    }
}

// Compact, depth-limited rendering of a Lua value for tool output.
void describe(lua_State* L, int idx, std::string& out, int depth) {
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx)) {
    case LUA_TNIL: out += "nil"; return;
    case LUA_TBOOLEAN: out += lua_toboolean(L, idx) ? "true" : "false"; return;
    case LUA_TNUMBER: {
        char buf[64];
        snprintf(buf, sizeof buf, "%.6g", lua_tonumber(L, idx));
        out += buf;
        return;
    }
    case LUA_TSTRING: out += "\""; out += lua_tostring(L, idx); out += "\""; return;
    case LUA_TTABLE: {
        if (depth >= 3) { out += "{...}"; return; }
        out += "{";
        int n = 0;
        lua_pushnil(L);
        while (lua_next(L, idx)) {
            if (n > 0) out += ", ";
            if (++n > 24) { out += "..."; lua_pop(L, 2); break; }
            if (lua_type(L, -2) == LUA_TSTRING) {
                out += lua_tostring(L, -2);
                out += "=";
            } else if (lua_type(L, -2) != LUA_TNUMBER) {
                out += "[?]=";
            }
            describe(L, -1, out, depth + 1);
            lua_pop(L, 1);
        }
        out += "}";
        return;
    }
    default: out += luaL_typename(L, idx); return;
    }
}

int l_print(lua_State* L) {
    std::string line;
    int n = lua_gettop(L);
    for (int i = 1; i <= n; ++i) {
        size_t len;
        const char* s = luaL_tolstring(L, i, &len);
        if (i > 1) line += "\t";
        line.append(s, len);
        lua_pop(L, 1);
    }
    if (g_capture) *g_capture += line + "\n";
    log::write(log::Level::Info, "script", line);
    return 0;
}

// ---------------- Lua <-> JSON (props travel as JSON so every entry point shares one parser) ----------------

nlohmann::json toJson(lua_State* L, int idx, int depth = 0) {
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx)) {
    case LUA_TNIL: return nullptr;
    case LUA_TBOOLEAN: return (bool)lua_toboolean(L, idx);
    case LUA_TNUMBER: return lua_tonumber(L, idx);
    case LUA_TSTRING: return std::string(lua_tostring(L, idx));
    case LUA_TTABLE: {
        if (depth > 16) luaL_error(L, "table nested too deeply");
        int n = lua_objlen(L, idx);
        if (n > 0) {
            nlohmann::json arr = nlohmann::json::array();
            for (int i = 1; i <= n; ++i) {
                lua_rawgeti(L, idx, i);
                arr.push_back(toJson(L, -1, depth + 1));
                lua_pop(L, 1);
            }
            return arr;
        }
        nlohmann::json obj = nlohmann::json::object();
        lua_pushnil(L);
        while (lua_next(L, idx)) {
            if (lua_type(L, -2) != LUA_TSTRING) luaL_error(L, "table keys must be strings (or use a {a, b, c} list)");
            obj[lua_tostring(L, -2)] = toJson(L, -1, depth + 1);
            lua_pop(L, 1);
        }
        return obj;
    }
    default: luaL_error(L, "cannot convert a %s to a prop value", luaL_typename(L, idx));
    }
    return nullptr;
}

void pushJson(lua_State* L, const nlohmann::json& j) {
    lua_checkstack(L, 4);
    switch (j.type()) {
    case nlohmann::json::value_t::null: lua_pushnil(L); break;
    case nlohmann::json::value_t::boolean: lua_pushboolean(L, j.get<bool>()); break;
    case nlohmann::json::value_t::string: lua_pushstring(L, j.get<std::string>().c_str()); break;
    case nlohmann::json::value_t::array:
        lua_createtable(L, (int)j.size(), 0);
        for (size_t i = 0; i < j.size(); ++i) {
            pushJson(L, j[i]);
            lua_rawseti(L, -2, (int)i + 1);
        }
        break;
    case nlohmann::json::value_t::object:
        lua_createtable(L, 0, (int)j.size());
        for (auto& [k, v] : j.items()) {
            pushJson(L, v);
            lua_setfield(L, -2, k.c_str());
        }
        break;
    default: lua_pushnumber(L, j.get<double>()); break;
    }
}

// ---------------- world.* ----------------

flecs::entity checkEntity(lua_State* L, int idx) {
    const char* name = luaL_checkstring(L, idx);
    flecs::entity e = g_world->find(name);
    if (!e || !e.has<Transform>()) luaL_error(L, "no entity named '%s' (see world.list())", name);
    return e;
}

void applyOrError(lua_State* L, flecs::entity e, int idx) {
    if (lua_isnoneornil(L, idx)) return;
    luaL_checktype(L, idx, LUA_TTABLE);
    std::string err = applyProps(*g_world, e, toJson(L, idx));
    if (!err.empty()) luaL_error(L, "%s", err.c_str());
}

int l_spawn(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);
    bool existed = (bool)g_world->find(name);
    flecs::entity e = g_world->spawn(name);
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        std::string err = applyProps(*g_world, e, toJson(L, 2));
        if (!err.empty()) {
            if (!existed) e.destruct(); // don't leave a half-made entity behind
            luaL_error(L, "%s", err.c_str());
        }
    }
    lua_pushstring(L, name);
    return 1;
}

int l_set(lua_State* L) {
    applyOrError(L, checkEntity(L, 1), 2);
    return 0;
}

int l_get(lua_State* L) {
    flecs::entity e = g_world->find(luaL_checkstring(L, 1));
    if (!e || !e.has<Transform>()) {
        lua_pushnil(L);
        return 1;
    }
    pushJson(L, getProps(*g_world, e));
    return 1;
}

int l_destroy(lua_State* L) {
    flecs::entity e = g_world->find(luaL_checkstring(L, 1));
    bool found = e && e.has<Transform>();
    if (found) save::noteDestroyed(e); // a scene/cell entity stays gone (cells reload it; saves remember)
    if (found) e.destruct();
    lua_pushboolean(L, found);
    return 1;
}

int l_list(lua_State* L) {
    lua_newtable(L);
    int i = 0;
    g_world->ecs().each([&](flecs::entity e, const Transform&) {
        lua_pushstring(L, e.name().c_str());
        lua_rawseti(L, -2, ++i);
    });
    return 1;
}

int l_clear(lua_State* L) {
    std::vector<flecs::entity> all;
    g_world->ecs().each([&](flecs::entity e, const Transform&) { all.push_back(e); });
    for (auto e : all) e.destruct();
    lua_pushinteger(L, (int)all.size());
    return 1;
}

// ---------------- render.* / engine.* ----------------

int l_env(lua_State* L) {
    if (!lua_isnoneornil(L, 1)) {
        luaL_checktype(L, 1, LUA_TTABLE);
        std::string err = applyEnv(g_world->env, toJson(L, 1));
        if (!err.empty()) luaL_error(L, "%s", err.c_str());
    }
    pushJson(L, getEnv(g_world->env));
    return 1;
}
ScriptHost::SettingsHook g_settingsHook;
std::function<nlohmann::json()> g_texturesHook;

// ---------------- input / physics / character ----------------

float3 checkVec3(lua_State* L, int idx, const char* what) {
    luaL_checktype(L, idx, LUA_TTABLE);
    float v[3];
    for (int i = 0; i < 3; ++i) {
        lua_rawgeti(L, idx, i + 1);
        if (!lua_isnumber(L, -1)) luaL_error(L, "%s must be {x, y, z}", what);
        v[i] = (float)lua_tonumber(L, -1);
        lua_pop(L, 1);
    }
    return {v[0], v[1], v[2]};
}

void pushVec3(lua_State* L, float3 v) {
    lua_createtable(L, 3, 0);
    float c[3] = {v.x, v.y, v.z};
    for (int i = 0; i < 3; ++i) {
        lua_pushnumber(L, std::round(c[i] * 10000.0) / 10000.0);
        lua_rawseti(L, -2, i + 1);
    }
}

Input& needInput(lua_State* L) {
    if (!g_input) luaL_error(L, "input is unavailable");
    return *g_input;
}
Physics& needPhysics(lua_State* L) {
    if (!g_physics) luaL_error(L, "physics is unavailable");
    return *g_physics;
}

int l_inputValue(lua_State* L) { lua_pushnumber(L, needInput(L).value(luaL_checkstring(L, 1))); return 1; }
int l_inputDown(lua_State* L) { lua_pushboolean(L, needInput(L).down(luaL_checkstring(L, 1))); return 1; }
int l_inputPressed(lua_State* L) { lua_pushboolean(L, needInput(L).pressed(luaL_checkstring(L, 1))); return 1; }
int l_inputBind(lua_State* L) {
    Input& in = needInput(L);
    std::string action = luaL_checkstring(L, 1);
    if (lua_isnoneornil(L, 2)) { // get
        pushJson(L, in.bindings(action));
        return 1;
    }
    nlohmann::json j = toJson(L, 2);
    std::vector<std::string> controls;
    if (j.is_string()) controls.push_back(j.get<std::string>());
    else if (j.is_array()) {
        for (auto& c : j) {
            if (!c.is_string()) luaL_error(L, "input.bind: controls must be strings like \"key:space\"");
            controls.push_back(c.get<std::string>());
        }
    } else luaL_error(L, "input.bind(action, {controls}): e.g. input.bind(\"jump\", {\"key:space\", \"pad:a\"})");
    std::string err = in.bind(action, controls);
    if (!err.empty()) luaL_error(L, "input.bind: %s", err.c_str());
    pushJson(L, in.bindings(action));
    return 1;
}

int l_raycast(lua_State* L) {
    float3 o = checkVec3(L, 1, "origin"), d = checkVec3(L, 2, "direction");
    float dist = (float)luaL_optnumber(L, 3, 1000.0);
    uint64_t ignore = 0;
    if (lua_isstring(L, 4)) {
        if (flecs::entity e = g_world->find(lua_tostring(L, 4))) ignore = e.id();
    }
    auto hit = needPhysics(L).raycast(o, d, dist, ignore);
    if (!hit) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 4);
    if (hit->entity == kTerrainBodyId) lua_pushstring(L, "terrain");
    else if (flecs::entity e(g_world->ecs(), hit->entity); hit->entity && e.is_alive() && e.name())
        lua_pushstring(L, e.name().c_str());
    else lua_pushnil(L);
    lua_setfield(L, -2, "entity");
    pushVec3(L, hit->pos);
    lua_setfield(L, -2, "pos");
    pushVec3(L, hit->normal);
    lua_setfield(L, -2, "normal");
    lua_pushnumber(L, hit->dist);
    lua_setfield(L, -2, "dist");
    return 1;
}

int l_impulse(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    if (!needPhysics(L).addImpulse(e.id(), checkVec3(L, 2, "impulse")))
        luaL_error(L, "'%s' has no dynamic body or character", e.name().c_str());
    return 0;
}

int l_velocity(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    Physics& ph = needPhysics(L);
    if (!lua_isnoneornil(L, 2) && !ph.setVelocity(e.id(), checkVec3(L, 2, "velocity")))
        luaL_error(L, "'%s' has no moving body or character", e.name().c_str());
    auto v = ph.velocity(e.id());
    if (v) pushVec3(L, *v);
    else lua_pushnil(L);
    return 1;
}

int l_charControl(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    if (!e.has<Character>()) luaL_error(L, "'%s' has no character (add \"character\": {} to it)", e.name().c_str());
    luaL_checktype(L, 2, LUA_TTABLE);
    nlohmann::json j = toJson(L, 2);
    CharacterControl c;
    for (auto& [k, v] : j.items()) {
        if (k == "move") {
            if (!v.is_array() || v.size() != 2 || !v[0].is_number() || !v[1].is_number())
                luaL_error(L, "move must be {x, z} (a world-space direction, length up to 1)");
            c.move = {v[0].get<float>(), v[1].get<float>()};
        } else if (k == "jump") c.jump = v.is_boolean() && v.get<bool>();
        else if (k == "sprint") c.sprint = v.is_boolean() && v.get<bool>();
        else if (k == "yaw") {
            if (!v.is_number()) luaL_error(L, "yaw must be a number (degrees)");
            c.yaw = v.get<float>();
        } else luaL_error(L, "unknown character control '%s' (valid: move, jump, sprint, yaw)", k.c_str());
    }
    needPhysics(L).control(e.id(), c);
    return 0;
}

int l_charState(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    if (const Driving* d = e.try_get<Driving>()) { // in a car: {vehicle, seat, speed}
        flecs::entity v(g_world->ecs(), d->vehicle);
        lua_createtable(L, 0, 4);
        lua_pushstring(L, v.is_alive() && v.name() ? v.name().c_str() : "");
        lua_setfield(L, -2, "vehicle");
        lua_pushinteger(L, d->seat);
        lua_setfield(L, -2, "seat");
        VehicleState vs = needPhysics(L).vehicle(d->vehicle);
        lua_pushnumber(L, std::round(std::abs(vs.speed) * 100.0) / 100.0);
        lua_setfield(L, -2, "speed");
        lua_pushboolean(L, false);
        lua_setfield(L, -2, "grounded");
        return 1;
    }
    CharacterState s = needPhysics(L).character(e.id());
    if (!s.exists) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 5);
    lua_pushboolean(L, s.grounded);
    lua_setfield(L, -2, "grounded");
    lua_pushboolean(L, s.crouched);
    lua_setfield(L, -2, "crouched");
    lua_pushboolean(L, s.swimming);
    lua_setfield(L, -2, "swimming");
    lua_pushnumber(L, std::round(s.water * 100.0) / 100.0);
    lua_setfield(L, -2, "water");
    pushVec3(L, s.velocity);
    lua_setfield(L, -2, "velocity");
    lua_pushnumber(L, std::sqrt(s.velocity.x * s.velocity.x + s.velocity.z * s.velocity.z));
    lua_setfield(L, -2, "speed");
    return 1;
}

// ---------------- anim ----------------

// anim.state(name) -> {clip, time, duration, finished, speed, clips} | nil (no animation prop)
int l_animState(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    const Animator* an = e.try_get<Animator>();
    if (!an) {
        lua_pushnil(L);
        return 1;
    }
    const SkinData* sk = an->skinData.get();
    bool valid = sk && an->cur.clip >= 0 && an->cur.clip < (int)sk->clips.size();
    lua_createtable(L, 0, 6);
    if (valid) lua_pushstring(L, sk->clips[an->cur.clip].name.c_str());
    else lua_pushnil(L);
    lua_setfield(L, -2, "clip");
    lua_pushnumber(L, an->cur.time);
    lua_setfield(L, -2, "time");
    lua_pushnumber(L, valid ? sk->clips[an->cur.clip].duration : 0.0);
    lua_setfield(L, -2, "duration");
    lua_pushboolean(L, an->finished);
    lua_setfield(L, -2, "finished");
    lua_pushnumber(L, an->moveSpeed);
    lua_setfield(L, -2, "speed");
    lua_createtable(L, sk ? (int)sk->clips.size() : 0, 0);
    if (sk)
        for (size_t i = 0; i < sk->clips.size(); ++i) {
            lua_pushstring(L, sk->clips[i].name.c_str());
            lua_rawseti(L, -2, (int)i + 1);
        }
    lua_setfield(L, -2, "clips");
    // IK: weights 0-1, the pelvis drop and each ankle's correction (m).
    auto r2 = [](float v) { return std::round(v * 100.0) / 100.0; };
    lua_createtable(L, 0, 6);
    lua_pushnumber(L, r2(an->ik.feetWeight));
    lua_setfield(L, -2, "feet");
    lua_pushnumber(L, r2(an->ik.pelvis));
    lua_setfield(L, -2, "pelvis");
    lua_pushnumber(L, r2(an->ik.feet[0].offset));
    lua_setfield(L, -2, "left");
    lua_pushnumber(L, r2(an->ik.feet[1].offset));
    lua_setfield(L, -2, "right");
    lua_pushnumber(L, r2(an->ik.supportWeight));
    lua_setfield(L, -2, "support");
    lua_pushnumber(L, r2(an->ik.lookWeight));
    lua_setfield(L, -2, "look");
    if (an->ik.reload >= 0) {
        lua_pushnumber(L, r2(an->ik.reload));
        lua_setfield(L, -2, "reload");
    }
    if (an->ik.recoil > 0.05f) {
        lua_pushnumber(L, r2(an->ik.recoil));
        lua_setfield(L, -2, "recoil");
    }
    lua_setfield(L, -2, "ik");
    if (an->graphRun && an->graphRun->graph) {
        // graph = {file, layers = {{name, state, time, weight}, ...}, params = {...}, triggers = {...}}
        std::vector<anim::LayerReport> rep = anim::report(*an->graphRun);
        lua_createtable(L, 0, 4);
        lua_pushstring(L, an->graphRun->graph->path.c_str());
        lua_setfield(L, -2, "file");
        lua_createtable(L, (int)rep.size(), 0);
        for (size_t i = 0; i < rep.size(); ++i) {
            lua_createtable(L, 0, 4);
            lua_pushstring(L, rep[i].layer.c_str());
            lua_setfield(L, -2, "name");
            lua_pushstring(L, rep[i].state.c_str());
            lua_setfield(L, -2, "state");
            lua_pushnumber(L, r2(rep[i].time));
            lua_setfield(L, -2, "time");
            lua_pushnumber(L, r2(rep[i].weight));
            lua_setfield(L, -2, "weight");
            lua_rawseti(L, -2, (int)i + 1);
        }
        lua_setfield(L, -2, "layers");
        lua_createtable(L, 0, (int)an->params.size());
        for (auto& [k, v] : an->params) {
            lua_pushnumber(L, v);
            lua_setfield(L, -2, k.c_str());
        }
        lua_setfield(L, -2, "params");
        lua_createtable(L, (int)an->triggers.size(), 0);
        int ti = 0;
        for (auto& [k, v] : an->triggers) {
            lua_pushstring(L, k.c_str());
            lua_rawseti(L, -2, ++ti);
        }
        lua_setfield(L, -2, "triggers");
        lua_setfield(L, -2, "graph");
    }
    if (!an->graphError.empty() || !an->error.empty()) {
        lua_pushstring(L, (!an->graphError.empty() ? an->graphError : an->error).c_str());
        lua_setfield(L, -2, "error");
    }
    return 1;
}

// anim.joint(name, joint) -> {x, y, z}, {model = {x, y, z}}: where a joint is this frame (world, and in the entity's
// model space: +X right, -Z forward).
int l_animJoint(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    std::string j = luaL_checkstring(L, 2);
    const Animator* an = e.try_get<Animator>();
    if (!an || !an->skinData) luaL_error(L, "anim.joint: '%s' has no animated model", e.name() ? e.name().c_str() : "?");
    const SkinData& sk = *an->skinData;
    int idx = -1;
    std::string names;
    for (size_t i = 0; i < sk.joints.size(); ++i) {
        if (sk.joints[i].name == j) idx = (int)i;
        names += (names.empty() ? "" : ", ") + sk.joints[i].name;
    }
    if (idx < 0) luaL_error(L, "anim.joint: no joint '%s' (joints: %s)", j.c_str(), names.c_str());
    if (an->skin.size() != sk.joints.size()) return 0; // not posed yet
    float4x4 M = an->skin[idx] * inverse(sk.joints[idx].inverseBind);
    const Transform& t = e.get<Transform>();
    float3 w = trs(t.pos, t.rot, t.scale).transformPoint(matPos(M)), m = matPos(M);
    pushVec3(L, w);
    lua_createtable(L, 0, 1);
    pushVec3(L, m);
    lua_setfield(L, -2, "model");
    return 2;
}

// The animation graph of an entity, or a Lua error naming why not.
const anim::Graph* needGraph(lua_State* L, flecs::entity e, const char* fn) {
    const Animator* an = e.try_get<Animator>();
    if (!an || an->desc.graph.empty())
        luaL_error(L, "%s: '%s' has no animation graph (hint: \"animation\": {\"graph\": \"anims/humanoid.json\"})", fn,
                   e.name() ? e.name().c_str() : "?");
    std::string err;
    std::shared_ptr<const anim::Graph> g = anim::load(an->desc.graph, err);
    if (!g) luaL_error(L, "%s: %s", fn, err.c_str());
    return g.get(); // the cache keeps it alive
}

// anim.set(name, param, value): a graph parameter (a number or true/false).
int l_animSet(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    std::string p = luaL_checkstring(L, 2);
    const anim::Graph* g = needGraph(L, e, "anim.set");
    auto k = g->kinds.find(p);
    if (k == g->kinds.end() || k->second == 2) {
        std::string names;
        for (auto& [n, kind] : g->kinds)
            if (kind != 2) names += (names.empty() ? "" : ", ") + n;
        bool builtin = std::find_if(std::begin(anim::kBuiltinParams), std::end(anim::kBuiltinParams),
                                    [&](const char* b) { return p == b; }) != std::end(anim::kBuiltinParams);
        luaL_error(L, "anim.set: '%s' %s (settable params of %s: %s)", p.c_str(),
                   k != g->kinds.end() ? "is a trigger: use anim.trigger" : builtin ? "is measured by the engine" : "is not declared in the graph",
                   g->path.c_str(), names.empty() ? "none" : names.c_str());
    }
    float v = lua_isboolean(L, 3) ? (lua_toboolean(L, 3) ? 1.f : 0.f) : (float)luaL_checknumber(L, 3);
    e.get_mut<Animator>().params[p] = v;
    return 0;
}

// anim.trigger(name, trigger): fires a graph trigger (consumed by the first transition that uses it, else gone
// after 0.5 s).
int l_animTrigger(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    std::string p = luaL_checkstring(L, 2);
    const anim::Graph* g = needGraph(L, e, "anim.trigger");
    auto k = g->kinds.find(p);
    if (k == g->kinds.end() || k->second != 2) {
        std::string names;
        for (auto& [n, kind] : g->kinds)
            if (kind == 2) names += (names.empty() ? "" : ", ") + n;
        luaL_error(L, "anim.trigger: '%s' is not a trigger of %s (triggers: %s)", p.c_str(), g->path.c_str(),
                   names.empty() ? "none" : names.c_str());
    }
    e.get_mut<Animator>().triggers[p] = 0.5f;
    return 0;
}

// anim.look_at(name, target, weight?): the head (with the neck and chest) turns toward a point {x, y, z} or an
// entity (by name; characters are looked at in the face) while it is in front of them. nil stops.
int l_animLookAt(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    Animator* an = e.try_get_mut<Animator>();
    if (!an) luaL_error(L, "anim.look_at: '%s' has no animation prop (hint: give it \"animation\": \"locomotion\")",
                        e.name() ? e.name().c_str() : "?");
    AnimIk& ik = an->ik;
    if (lua_isnoneornil(L, 2)) {
        ik.lookTarget = 0;
        return 0;
    }
    float w = (float)luaL_optnumber(L, 3, 1.0);
    if (lua_isstring(L, 2) && !lua_istable(L, 2)) {
        flecs::entity t = checkEntity(L, 2);
        ik.lookEntity = t.id();
        const Transform* tt = t.try_get<Transform>();
        if (tt) ik.lookPos = tt->pos;
    } else {
        ik.lookEntity = 0;
        ik.lookPos = checkVec3(L, 2, "anim.look_at target");
    }
    ik.lookTarget = std::clamp(w, 0.f, 1.f);
    return 0;
}

const luaL_Reg kAnim[] = {{"state", l_animState}, {"look_at", l_animLookAt}, {"set", l_animSet}, {"joint", l_animJoint},
                          {"trigger", l_animTrigger}, {nullptr, nullptr}};

// ---------------- vehicle ----------------

// vehicle.state(name) -> {speed, rpm, gear, driver, ai?} | nil
int l_vehicleState(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    VehicleState s = needPhysics(L).vehicle(e.id());
    bool simple = !s.exists && e.has<Simplified>() && e.has<Vehicle>();
    if (simple) s.speed = vehicles::trafficSpeed(e.id()); // a far traffic car: no physics vehicle, moved along its lane
    if (!s.exists && !simple) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 4);
    if (simple) {
        lua_pushboolean(L, true);
        lua_setfield(L, -2, "simplified");
    }
    lua_pushnumber(L, std::round(s.speed * 100.0) / 100.0);
    lua_setfield(L, -2, "speed");
    lua_pushnumber(L, std::round(s.rpm));
    lua_setfield(L, -2, "rpm");
    lua_pushinteger(L, s.gear);
    lua_setfield(L, -2, "gear");
    if (s.flooded > 0) {
        lua_pushnumber(L, std::round(s.flooded * 100.0) / 100.0);
        lua_setfield(L, -2, "flooded");
    }
    std::string driver = vehicles::isTraffic(e.id()) ? "traffic" : "";
    std::vector<std::string> riders;
    g_world->ecs().each([&](flecs::entity c, const Driving& d) {
        if (d.vehicle != e.id()) return;
        if (d.seat == 0) driver = c.name().c_str();
        else riders.push_back(c.name().c_str());
    });
    lua_pushstring(L, driver.c_str());
    lua_setfield(L, -2, "driver");
    if (!riders.empty()) {
        lua_createtable(L, (int)riders.size(), 0);
        for (size_t i = 0; i < riders.size(); ++i) {
            lua_pushstring(L, riders[i].c_str());
            lua_rawseti(L, -2, (int)i + 1);
        }
        lua_setfield(L, -2, "passengers");
    }
    std::string ai = vehicles::trafficState(e.id());
    if (ai.empty()) ai = vehicles::pursuitState(e.id());
    if (!ai.empty()) {
        lua_pushstring(L, ai.c_str());
        lua_setfield(L, -2, "ai");
    }
    return 1;
}

// vehicle.drive(name, {throttle, steer, brake, handbrake}): held until changed (traffic cars: the AI overrides it)
int l_vehicleDrive(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    if (!e.has<Vehicle>()) luaL_error(L, "vehicle.drive: '%s' has no vehicle prop", e.name().c_str());
    luaL_checktype(L, 2, LUA_TTABLE);
    VehicleControl c;
    auto num = [&](const char* k, float& out) {
        lua_getfield(L, 2, k);
        if (!lua_isnil(L, -1)) out = (float)luaL_checknumber(L, -1);
        lua_pop(L, 1);
    };
    num("throttle", c.throttle);
    num("steer", c.steer);
    num("brake", c.brake);
    lua_getfield(L, 2, "handbrake");
    c.handbrake = lua_toboolean(L, -1);
    lua_pop(L, 1);
    needPhysics(L).drive(e.id(), c);
    return 0;
}

// vehicle.enter(character, vehicle?, seat?) -> ok, err: sit in it (the nearest within 4.5 m if not named)
int l_vehicleEnter(lua_State* L) {
    flecs::entity c = checkEntity(L, 1);
    uint64_t v = lua_isnoneornil(L, 2) ? 0 : checkEntity(L, 2).id();
    int seat = lua_isnoneornil(L, 3) ? -1 : (int)luaL_checkinteger(L, 3);
    std::string err = vehicles::enter(*g_world, needPhysics(L), c.id(), v, seat);
    lua_pushboolean(L, err.empty());
    if (err.empty()) lua_pushnil(L);
    else lua_pushstring(L, (std::string(c.name().c_str()) + " " + err).c_str());
    return 2;
}

// vehicle.exit(character) -> ok, err
int l_vehicleExit(lua_State* L) {
    flecs::entity c = checkEntity(L, 1);
    std::string err = vehicles::exit(*g_world, needPhysics(L), c.id());
    lua_pushboolean(L, err.empty());
    if (err.empty()) lua_pushnil(L);
    else lua_pushstring(L, (std::string(c.name().c_str()) + " " + err).c_str());
    return 2;
}

// vehicle.pursue(car, target | nil, {style = "ram" | "block" | "follow", speed = m/s}?): an AI driver chases the
// target (a character, or the car it is in); nil stops.
int l_vehiclePursue(lua_State* L) {
    flecs::entity v = checkEntity(L, 1);
    if (lua_isnoneornil(L, 2)) {
        vehicles::stopPursuit(v.id());
        needPhysics(L).drive(v.id(), {0, 0, 1, false});
        return 0;
    }
    flecs::entity t = checkEntity(L, 2);
    vehicles::PursuitOptions o;
    if (lua_istable(L, 3)) {
        lua_pushnil(L);
        while (lua_next(L, 3)) {
            std::string k = lua_isstring(L, -2) ? lua_tostring(L, -2) : "?";
            if (k == "style") o.style = luaL_checkstring(L, -1);
            else if (k == "speed") o.speed = (float)luaL_checknumber(L, -1);
            else luaL_error(L, "vehicle.pursue: unknown option '%s' (valid: style, speed)", k.c_str());
            lua_pop(L, 1);
        }
    }
    if (std::string err = vehicles::pursue(*g_world, v.id(), t.id(), o); !err.empty())
        luaL_error(L, "vehicle.pursue: '%s' %s", v.name().c_str(), err.c_str());
    return 0;
}

// vehicle.road_spot(center, min, max) -> {x, y, z}, yaw | nil: a point on a road lane between min and max m from
// center (on the ground), and the lane's heading in degrees (rot y).
int l_vehicleRoadSpot(lua_State* L) {
    float3 c = checkVec3(L, 1, "center");
    float mn = (float)luaL_checknumber(L, 2), mx = (float)luaL_checknumber(L, 3);
    float2 p, d;
    if (!vehicles::roadSpot({c.x, c.z}, mn, mx, p, d)) {
        lua_pushnil(L);
        return 1;
    }
    float y = g_world->terrain && g_world->terrain->contains(p.x, p.y) ? g_world->terrain->heightAt(p.x, p.y) : c.y;
    pushVec3(L, {p.x, y, p.y});
    lua_pushnumber(L, std::atan2(-d.x, -d.y) * kRadToDeg); // yaw that turns -Z (forward) onto d
    return 2;
}

// ---------------- water ----------------

int l_waterSurface(lua_State* L) {
    float x = (float)luaL_checknumber(L, 1), z = (float)luaL_checknumber(L, 2);
    auto s = water::surface(x, z);
    if (!s) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 3);
    lua_pushnumber(L, s->height);
    lua_setfield(L, -2, "height");
    pushVec3(L, s->normal);
    lua_setfield(L, -2, "normal");
    flecs::entity b(g_world->ecs(), s->body);
    lua_pushstring(L, b.is_alive() && b.name() ? b.name().c_str() : "");
    lua_setfield(L, -2, "body");
    return 1;
}

const luaL_Reg kWater[] = {{"surface", l_waterSurface}, {nullptr, nullptr}};

// ---------------- audio ----------------

nlohmann::json optTable(lua_State* L, int idx) {
    if (lua_isnoneornil(L, idx)) return nlohmann::json();
    luaL_checktype(L, idx, LUA_TTABLE);
    nlohmann::json j = toJson(L, idx);
    return j.is_array() && j.empty() ? nlohmann::json::object() : j;
}

int l_audioPlay(lua_State* L) {
    std::string clip = luaL_checkstring(L, 1);
    uint32_t id = 0;
    if (std::string err = audio::play(clip, optTable(L, 2), id); !err.empty()) luaL_error(L, "%s", err.c_str());
    lua_pushnumber(L, id);
    return 1;
}
int l_audioStop(lua_State* L) {
    lua_pushboolean(L, audio::stop((uint32_t)luaL_checknumber(L, 1), (float)luaL_optnumber(L, 2, 0.1)));
    return 1;
}
int l_audioSet(lua_State* L) {
    if (std::string err = audio::set((uint32_t)luaL_checknumber(L, 1), optTable(L, 2)); !err.empty())
        luaL_error(L, "%s", err.c_str());
    return 0;
}
int l_audioMusic(lua_State* L) {
    std::string path = lua_isnoneornil(L, 1) ? std::string() : std::string(luaL_checkstring(L, 1));
    if (std::string err = audio::music(path, optTable(L, 2)); !err.empty()) luaL_error(L, "%s", err.c_str());
    return 0;
}
int l_audioBus(lua_State* L) {
    std::string name = luaL_checkstring(L, 1);
    nlohmann::json opts = optTable(L, 2), out;
    if (std::string err = audio::bus(name, opts.is_null() ? nullptr : &opts, out); !err.empty()) luaL_error(L, "%s", err.c_str());
    pushJson(L, out);
    return 1;
}
int l_audioSettings(lua_State* L) {
    nlohmann::json opts = optTable(L, 1), out;
    if (std::string err = audio::settings(opts.is_null() ? nullptr : &opts, out); !err.empty()) luaL_error(L, "%s", err.c_str());
    pushJson(L, out);
    return 1;
}
int l_audioState(lua_State* L) {
    pushJson(L, audio::state());
    return 1;
}
int l_audioCapture(lua_State* L) {
    if (std::string err = audio::capture((float)luaL_checknumber(L, 1), luaL_checkstring(L, 2)); !err.empty())
        luaL_error(L, "%s", err.c_str());
    return 0;
}

const luaL_Reg kAudio[] = {{"play", l_audioPlay},   {"stop", l_audioStop},         {"set", l_audioSet},
                           {"music", l_audioMusic}, {"bus", l_audioBus},           {"settings", l_audioSettings},
                           {"state", l_audioState}, {"capture", l_audioCapture},   {nullptr, nullptr}};

// ---------------- ui (docs/ui.md) ----------------

// A Luau function kept for the game UI to call later (events, data-event functions). Released with its owner;
// never touched after the VM is gone.
lua_State* g_L = nullptr;
struct LuaRef {
    int ref = 0;
    explicit LuaRef(int r) : ref(r) {}
    ~LuaRef() {
        if (g_L && ref) lua_unref(g_L, ref);
    }
};

ui::Callback makeCallback(lua_State* L, int idx, const std::string& what) {
    lua_pushvalue(L, idx);
    auto r = std::make_shared<LuaRef>(lua_ref(L, -1));
    lua_pop(L, 1);
    return [r, what](const nlohmann::json& args) {
        lua_State* L = g_L;
        if (!L) return;
        auto savedDeadline = g_deadline;
        double savedBudget = g_budget;
        g_budget = 0.05;
        g_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        lua_getref(L, r->ref);
        int n = 0;
        if (args.is_array())
            for (const nlohmann::json& a : args) pushJson(L, a), ++n;
        if (lua_pcall(L, n, 0, 0) != 0) {
            std::string where, msg;
            splitError(lua_tostring(L, -1) ? lua_tostring(L, -1) : "unknown error", where, msg);
            lua_pop(L, 1);
            log::write(log::Level::Error, "script", what + " failed: " + msg, where);
        }
        g_deadline = savedDeadline;
        g_budget = savedBudget;
    };
}

void checkUi(lua_State* L, const std::string& err) {
    if (!err.empty()) luaL_error(L, "%s", err.c_str());
}

int l_uiOpen(lua_State* L) {
    uint32_t id = 0;
    checkUi(L, ui::open(luaL_checkstring(L, 1), optTable(L, 2), id));
    lua_pushnumber(L, id);
    return 1;
}
int l_uiShow(lua_State* L) {
    checkUi(L, ui::show((uint32_t)luaL_checknumber(L, 1), optTable(L, 2)));
    return 0;
}
int l_uiHide(lua_State* L) {
    checkUi(L, ui::hide((uint32_t)luaL_checknumber(L, 1)));
    return 0;
}
int l_uiClose(lua_State* L) {
    checkUi(L, ui::close((uint32_t)luaL_checknumber(L, 1)));
    return 0;
}
int l_uiModel(lua_State* L) {
    std::string name = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    nlohmann::json values = nlohmann::json::object();
    std::map<std::string, ui::Callback> fns;
    lua_pushnil(L);
    while (lua_next(L, 2)) {
        if (lua_type(L, -2) != LUA_TSTRING) luaL_error(L, "ui.model: keys must be names (strings)");
        std::string k = lua_tostring(L, -2);
        if (lua_isfunction(L, -1)) fns[k] = makeCallback(L, -1, "ui model '" + name + "' function " + k + "()");
        else values[k] = toJson(L, -1);
        lua_pop(L, 1);
    }
    checkUi(L, ui::model(name, values, std::move(fns)));
    return 0;
}
int l_uiSet(lua_State* L) {
    std::string name = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    checkUi(L, ui::set(name, toJson(L, 2)));
    return 0;
}
int l_uiGet(lua_State* L) {
    pushJson(L, ui::get(luaL_checkstring(L, 1)));
    return 1;
}
int l_uiOn(lua_State* L) {
    uint32_t id = (uint32_t)luaL_checknumber(L, 1);
    std::string selector = luaL_checkstring(L, 2), event = luaL_checkstring(L, 3);
    luaL_checktype(L, 4, LUA_TFUNCTION);
    checkUi(L, ui::on(id, selector, event, makeCallback(L, 4, "ui.on '" + selector + "' " + event + " handler")));
    return 0;
}
int l_uiElement(lua_State* L) {
    uint32_t id = (uint32_t)luaL_checknumber(L, 1);
    std::string selector = luaL_checkstring(L, 2);
    nlohmann::json set = optTable(L, 3), out;
    checkUi(L, ui::element(id, selector, set.is_null() ? nullptr : &set, out));
    pushJson(L, out);
    return 1;
}
int l_uiState(lua_State* L) {
    pushJson(L, ui::state());
    return 1;
}
int l_uiMap(lua_State* L) {
    pushJson(L, ui::map());
    return 1;
}

const luaL_Reg kUi[] = {{"open", l_uiOpen},   {"show", l_uiShow},       {"hide", l_uiHide},   {"close", l_uiClose},
                        {"model", l_uiModel}, {"set", l_uiSet},         {"get", l_uiGet},     {"on", l_uiOn},
                        {"element", l_uiElement}, {"state", l_uiState}, {"map", l_uiMap},
                        {nullptr, nullptr}};

// ---------------- ragdoll (docs/ragdoll.md) ----------------

float3 vecField(const nlohmann::json& o, const char* key, const char* what) {
    if (!o.contains(key)) return {};
    const auto& v = o[key];
    if (!v.is_array() || v.size() != 3 || !v[0].is_number() || !v[1].is_number() || !v[2].is_number())
        throw std::string(what) + "." + key + " must be {x, y, z}";
    return {v[0].get<float>(), v[1].get<float>(), v[2].get<float>()};
}

int l_ragdollStart(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    nlohmann::json o = optTable(L, 2);
    if (!o.is_object()) o = nlohmann::json::object(); // no options given
    ragdoll::StartOptions so;
    try {
        so.velocity = vecField(o, "velocity", "ragdoll.start");
        so.impulse = vecField(o, "impulse", "ragdoll.start");
    } catch (const std::string& err) {
        luaL_error(L, "%s", err.c_str());
    }
    if (o.contains("part")) so.part = o["part"].is_string() ? o["part"].get<std::string>() : "";
    so.stagger = o.value("stagger", false);
    if (std::string err = ragdoll::start(*g_world, needPhysics(L), e, so); !err.empty())
        luaL_error(L, "ragdoll.start('%s'): %s", e.name().c_str(), err.c_str());
    return 0;
}
int l_ragdollStop(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    nlohmann::json o = optTable(L, 2);
    float blend = o.contains("blend") && o["blend"].is_number() ? o["blend"].get<float>() : 0.3f;
    bool clip = !o.contains("clip") || o["clip"] != false;
    if (std::string err = ragdoll::stop(*g_world, needPhysics(L), e, blend, clip); !err.empty())
        luaL_error(L, "ragdoll.stop('%s'): %s", e.name().c_str(), err.c_str());
    return 0;
}
int l_ragdollState(lua_State* L) {
    pushJson(L, ragdoll::state(*g_world, checkEntity(L, 1)));
    return 1;
}
int l_ragdollImpulse(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    float3 imp = checkVec3(L, 2, "impulse");
    std::string part = lua_isnoneornil(L, 3) ? std::string() : std::string(luaL_checkstring(L, 3));
    if (std::string err = ragdoll::impulse(needPhysics(L), e, part, imp); !err.empty())
        luaL_error(L, "ragdoll.impulse('%s'): %s", e.name().c_str(), err.c_str());
    return 0;
}
const luaL_Reg kRagdoll[] = {{"start", l_ragdollStart}, {"stop", l_ragdollStop}, {"state", l_ragdollState},
                             {"impulse", l_ragdollImpulse}, {nullptr, nullptr}};

// ---------------- combat (docs/combat.md) ----------------

// A target: a position, or an entity name (a character's chest, else its origin).
std::optional<float3> optTarget(lua_State* L, int idx, const char* what) {
    if (lua_isnoneornil(L, idx)) return std::nullopt;
    if (lua_isstring(L, idx) && !lua_istable(L, idx)) {
        flecs::entity t = g_world->find(lua_tostring(L, idx));
        if (!t || !t.has<Transform>()) luaL_error(L, "%s: no entity named '%s'", what, lua_tostring(L, idx));
        float3 p = t.get<Transform>().pos;
        if (t.has<Character>()) p.y += t.has<Ragdolled>() ? 1.1f : 1.3f; // a body lying down: its origin is low
        return p;
    }
    return checkVec3(L, idx, what);
}

int l_combatDefine(lua_State* L) {
    std::string name = luaL_checkstring(L, 1);
    if (std::string err = combat::define(name, toJson(L, 2)); !err.empty()) luaL_error(L, "%s", err.c_str());
    return 0;
}
int l_combatWeapon(lua_State* L) {
    pushJson(L, combat::weaponJson(luaL_checkstring(L, 1)));
    return 1;
}
int l_combatWeapons(lua_State* L) {
    std::string names = combat::weaponNames();
    lua_newtable(L);
    int i = 0;
    for (size_t at = 0; at < names.size();) {
        size_t end = names.find(", ", at);
        std::string n = names.substr(at, end == std::string::npos ? std::string::npos : end - at);
        lua_pushstring(L, n.c_str());
        lua_rawseti(L, -2, ++i);
        if (end == std::string::npos) break;
        at = end + 2;
    }
    return 1;
}
int l_combatFire(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    auto target = optTarget(L, 2, "combat.fire target");
    combat::Shot shot;
    if (std::string err = combat::fire(*g_world, needPhysics(L), e, target, shot); !err.empty())
        luaL_error(L, "combat.fire('%s'): %s", e.name().c_str(), err.c_str());
    nlohmann::json j = {{"fired", shot.fired}};
    if (!shot.why.empty()) j["why"] = shot.why;
    nlohmann::json hits = nlohmann::json::array();
    for (const combat::Hit& h : shot.hits) {
        flecs::entity he(g_world->ecs(), h.entity);
        nlohmann::json o = {{"pos", {h.pos.x, h.pos.y, h.pos.z}}};
        if (h.entity == kTerrainBodyId) o["name"] = "terrain";
        else if (h.entity && he.is_alive() && he.name()) o["name"] = he.name().c_str();
        if (!h.part.empty()) o["part"] = h.part;
        if (h.damage > 0) o["damage"] = std::round(h.damage * 10) / 10;
        if (h.killed) o["killed"] = true;
        hits.push_back(o);
    }
    j["hits"] = hits;
    pushJson(L, j);
    return 1;
}
int l_combatAim(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    combat::aim(e, optTarget(L, 2, "combat.aim target"));
    return 0;
}
int l_combatReload(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    if (std::string err = combat::reload(e); !err.empty()) luaL_error(L, "combat.reload('%s'): %s", e.name().c_str(), err.c_str());
    return 0;
}
// combat.switch(name, which): which = "next" | "prev" | a weapon type | a slot number
int l_combatSwitch(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    std::string which = lua_isnumber(L, 2) ? std::to_string((int)lua_tointeger(L, 2)) : luaL_checkstring(L, 2);
    if (std::string err = combat::switchWeapon(e, which); !err.empty())
        luaL_error(L, "combat.switch('%s', '%s'): %s", e.name().c_str(), which.c_str(), err.c_str());
    return 0;
}
// combat.give(name, type, ammo?) -> changed
int l_combatGive(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    std::string type = luaL_checkstring(L, 2);
    int ammo = (int)luaL_optinteger(L, 3, 0);
    bool changed = false;
    if (std::string err = combat::give(e, type, ammo, &changed); !err.empty())
        luaL_error(L, "combat.give('%s', '%s'): %s", e.name().c_str(), type.c_str(), err.c_str());
    lua_pushboolean(L, changed);
    return 1;
}
int l_combatDamage(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    combat::DamageInfo info;
    info.amount = (float)luaL_checknumber(L, 2);
    nlohmann::json o = optTable(L, 3);
    if (!o.is_object()) o = nlohmann::json::object(); // no options given
    if (o.contains("by") && o["by"].is_string())
        if (flecs::entity by = g_world->find(o["by"].get<std::string>())) info.by = by.id();
    info.cause = o.value("cause", std::string("script"));
    info.part = o.value("part", std::string());
    info.weapon = o.value("weapon", std::string());
    try {
        info.dir = vecField(o, "dir", "combat.damage");
    } catch (const std::string& err) {
        luaL_error(L, "%s", err.c_str());
    }
    info.impulse = o.value("impulse", 0.f);
    bool died = combat::damage(*g_world, needPhysics(L), e, info);
    lua_pushboolean(L, died);
    return 1;
}
int l_combatRevive(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    if (std::string err = combat::revive(*g_world, needPhysics(L), e); !err.empty())
        luaL_error(L, "combat.revive('%s'): %s", e.name().c_str(), err.c_str());
    return 0;
}
int l_combatState(lua_State* L) {
    pushJson(L, combat::state(*g_world, checkEntity(L, 1)));
    return 1;
}
const luaL_Reg kCombat[] = {{"define", l_combatDefine}, {"weapon", l_combatWeapon}, {"weapons", l_combatWeapons},
                            {"fire", l_combatFire},     {"aim", l_combatAim},       {"reload", l_combatReload},
                            {"damage", l_combatDamage}, {"state", l_combatState},   {"revive", l_combatRevive},
                            {"switch", l_combatSwitch}, {"give", l_combatGive},     {nullptr, nullptr}};

// ---------------- camera / cutscene (engine/game/director) ----------------
int l_cameraShake(lua_State* L) {
    director::shake((float)luaL_checknumber(L, 1), (float)luaL_optnumber(L, 2, 0.4), (float)luaL_optnumber(L, 3, 12));
    return 0;
}
int l_cameraShot(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    if (std::string err = director::shot(*g_world, toJson(L, 1)); !err.empty()) luaL_error(L, "%s", err.c_str());
    return 0;
}
int l_cameraRelease(lua_State* L) {
    director::release((float)luaL_optnumber(L, 1, 0));
    return 0;
}
int l_cameraFade(lua_State* L) {
    float to = lua_isboolean(L, 1) ? (lua_toboolean(L, 1) ? 1.f : 0.f) : (float)luaL_checknumber(L, 1);
    float3 color = lua_isnoneornil(L, 3) ? float3{0, 0, 0} : checkVec3(L, 3, "camera.fade color");
    director::fade(to, (float)luaL_optnumber(L, 2, 1), color);
    return 0;
}
int l_cameraLetterbox(lua_State* L) {
    float to = lua_isboolean(L, 1) ? (lua_toboolean(L, 1) ? 1.f : 0.f) : (float)luaL_checknumber(L, 1);
    director::letterbox(to, (float)luaL_optnumber(L, 2, 0.6));
    return 0;
}
int l_directorState(lua_State* L) {
    pushJson(L, director::state(*g_world));
    return 1;
}
const luaL_Reg kCamera[] = {{"shake", l_cameraShake}, {"shot", l_cameraShot},           {"release", l_cameraRelease},
                            {"fade", l_cameraFade},   {"letterbox", l_cameraLetterbox}, {"state", l_directorState},
                            {nullptr, nullptr}};

int l_cutscenePlay(lua_State* L) {
    std::string name = luaL_checkstring(L, 1);
    nlohmann::json opts = lua_isnoneornil(L, 2) ? nlohmann::json::object() : toJson(L, 2);
    if (std::string err = director::play(*g_world, needPhysics(L), name, opts); !err.empty())
        luaL_error(L, "%s", err.c_str());
    return 0;
}
int l_cutsceneStop(lua_State* L) {
    director::stop(*g_world, needPhysics(L), lua_toboolean(L, 1));
    return 0;
}
int l_cutsceneList(lua_State* L) {
    pushJson(L, director::list());
    return 1;
}
int l_cutsceneSay(lua_State* L) {
    director::say(luaL_optstring(L, 2, ""), luaL_checkstring(L, 1), (float)luaL_optnumber(L, 3, 0));
    return 0;
}
const luaL_Reg kCutscene[] = {{"play", l_cutscenePlay}, {"stop", l_cutsceneStop},   {"state", l_directorState},
                              {"list", l_cutsceneList}, {"say", l_cutsceneSay},     {nullptr, nullptr}};

// require("scripts/police") -> what scripts/police.luau returns; loaded once per main-script load.
int l_require(lua_State* L) {
    std::string rel = luaL_checkstring(L, 1);
    if (!rel.ends_with(".luau")) rel += ".luau";
    if (rel.find("..") != std::string::npos || rel.starts_with("/"))
        luaL_error(L, "require('%s'): use a path inside the project, like \"scripts/police\"", rel.c_str());
    lua_getglobal(L, "__project_modules");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setglobal(L, "__project_modules");
    }
    lua_getfield(L, -1, rel.c_str());
    if (!lua_isnil(L, -1)) return 1;
    lua_pop(L, 1);
    std::ifstream in(g_projectDir / rel);
    if (!in) luaL_error(L, "require('%s'): file not found in the project", rel.c_str());
    std::stringstream ss;
    ss << in.rdbuf();
    std::string src = ss.str();
    size_t bcSize = 0;
    lua_CompileOptions opts{};
    opts.optimizationLevel = 1;
    opts.debugLevel = 1;
    char* bc = luau_compile(src.data(), src.size(), &opts, &bcSize);
    int st = luau_load(L, ("=" + rel).c_str(), bc, bcSize, 0);
    free(bc);
    if (st != 0) lua_error(L);
    lua_call(L, 0, 1);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
    }
    lua_pushvalue(L, -1);
    lua_setfield(L, -3, rel.c_str());
    return 1;
}

// ---------------- save (docs/save.md) ----------------

int l_saveWrite(lua_State* L) {
    std::string slot = lua_isnoneornil(L, 1) ? std::string("quick") : std::string(luaL_checkstring(L, 1));
    nlohmann::json opts = optTable(L, 2), scriptData, info;
    if (!g_physics) luaL_error(L, "save.write is unavailable (no physics yet)");
    if (g_world->netClient) luaL_error(L, "save.write: only the host saves a multiplayer game (this engine joined one)");
    lua_getglobal(L, "on_save"); // the main script's own state
    if (lua_isfunction(L, -1)) {
        if (lua_pcall(L, 0, 1, 0) != 0) {
            std::string msg = lua_tostring(L, -1) ? lua_tostring(L, -1) : "unknown error";
            lua_pop(L, 1);
            luaL_error(L, "save.write: on_save() failed: %s", msg.c_str());
        }
        if (!lua_isnil(L, -1)) {
            if (!lua_istable(L, -1)) luaL_error(L, "save.write: on_save() must return a table (or nil)");
            scriptData = toJson(L, -1);
        }
    }
    lua_pop(L, 1);
    if (std::string err = save::write(*g_world, *g_physics, *g_clock, slot, opts, scriptData, info); !err.empty())
        luaL_error(L, "%s", err.c_str());
    pushJson(L, info);
    return 1;
}
int l_saveLoad(lua_State* L) {
    std::string slot = lua_isnoneornil(L, 1) ? std::string("quick") : std::string(luaL_checkstring(L, 1));
    if (std::string err = save::requestLoad(slot); !err.empty()) luaL_error(L, "%s", err.c_str());
    return 0;
}
int l_saveList(lua_State* L) {
    pushJson(L, save::list());
    return 1;
}
int l_saveDelete(lua_State* L) {
    if (std::string err = save::remove(luaL_checkstring(L, 1)); !err.empty()) luaL_error(L, "%s", err.c_str());
    return 0;
}
int l_saveDir(lua_State* L) {
    lua_pushstring(L, save::dir().string().c_str());
    return 1;
}
// ---- net (multiplayer, docs/multiplayer.md) ----
// net.host(port?) / net.join(address, port?): "" errors raise. net.leave(). net.state(). net.player(). net.role().
int l_netHost(lua_State* L) {
    int port = (int)luaL_optinteger(L, 1, net::kDefaultPort);
    if (std::string err = net::host(*g_world, (uint16_t)port); !err.empty()) luaL_error(L, "net.host: %s", err.c_str());
    return 0;
}
int l_netJoin(lua_State* L) {
    std::string addr = luaL_checkstring(L, 1);
    int port = (int)luaL_optinteger(L, 2, net::kDefaultPort);
    if (std::string err = net::join(*g_world, addr, (uint16_t)port); !err.empty()) luaL_error(L, "net.join: %s", err.c_str());
    return 0;
}
int l_netLeave(lua_State* L) {
    net::leave(*g_world);
    return 0;
}
int l_netState(lua_State* L) {
    pushJson(L, net::state());
    return 1;
}
int l_netPlayer(lua_State* L) {
    lua_pushstring(L, net::localPlayer().c_str());
    return 1;
}
int l_netRole(lua_State* L) {
    net::Role r = net::role();
    lua_pushstring(L, r == net::Role::Host ? "host" : r == net::Role::Client ? "client" : "offline");
    return 1;
}
const luaL_Reg kNet[] = {{"host", l_netHost},     {"join", l_netJoin}, {"leave", l_netLeave}, {"state", l_netState},
                         {"player", l_netPlayer}, {"role", l_netRole}, {nullptr, nullptr}};

const luaL_Reg kSave[] = {{"write", l_saveWrite}, {"load", l_saveLoad}, {"list", l_saveList},
                          {"delete", l_saveDelete}, {"dir", l_saveDir},   {nullptr, nullptr}};

const luaL_Reg kVehicle[] = {{"state", l_vehicleState},
                             {"drive", l_vehicleDrive},
                             {"enter", l_vehicleEnter},
                             {"exit", l_vehicleExit},
                             {"pursue", l_vehiclePursue},
                             {"road_spot", l_vehicleRoadSpot},
                             {nullptr, nullptr}};

// ---------------- world.pos ----------------

int l_pos(lua_State* L) {
    flecs::entity e = g_world->find(luaL_checkstring(L, 1));
    const Transform* t = e ? e.try_get<Transform>() : nullptr;
    if (!t) lua_pushnil(L);
    else pushVec3(L, t->pos);
    return 1;
}

// ---------------- nav ----------------

int l_navMoveTo(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    float3 p = checkVec3(L, 2, "nav.move_to target");
    float speed = (float)luaL_optnumber(L, 3, 1.4);
    std::string err = nav::moveTo(*g_world, e.id(), p, speed);
    if (!err.empty()) luaL_error(L, "nav.move_to: '%s' %s", e.name().c_str(), err.c_str());
    return 0;
}

int l_navStop(lua_State* L) {
    nav::stop(*g_world, checkEntity(L, 1).id());
    return 0;
}

int l_navState(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    const NavAgent* a = e.try_get<NavAgent>();
    if (!a) {
        lua_pushnil(L);
        return 1;
    }
    const Transform& t = e.get<Transform>();
    lua_createtable(L, 0, 5);
    lua_pushboolean(L, a->active);
    lua_setfield(L, -2, "moving");
    lua_pushboolean(L, a->arrived);
    lua_setfield(L, -2, "arrived");
    lua_pushboolean(L, a->stuck);
    lua_setfield(L, -2, "stuck");
    pushVec3(L, a->goal);
    lua_setfield(L, -2, "goal");
    float dx = a->goal.x - t.pos.x, dz = a->goal.z - t.pos.z;
    lua_pushnumber(L, std::sqrt(dx * dx + dz * dz));
    lua_setfield(L, -2, "distance");
    return 1;
}

int l_navRandomPoint(lua_State* L) {
    float3 c = checkVec3(L, 1, "nav.random_point center");
    float r = (float)luaL_checknumber(L, 2);
    bool roads = lua_toboolean(L, 3);
    pushVec3(L, nav::randomPoint(*g_world, c, r, roads));
    return 1;
}

// nav.path(from, to) -> { corner, ... } | nil (no navmesh path)
int l_navPath(lua_State* L) {
    float3 a = checkVec3(L, 1, "nav.path from"), b = checkVec3(L, 2, "nav.path to");
    std::vector<float3> pts;
    if (!nav::findPath(a, b, &pts)) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, (int)pts.size(), 0);
    for (size_t i = 0; i < pts.size(); ++i) {
        pushVec3(L, pts[i]);
        lua_rawseti(L, -2, (int)i + 1);
    }
    return 1;
}

// nav.debug(on?) -> on: shows the navmesh as an overlay entity (navmesh_debug)
int l_navDebug(lua_State* L) {
    if (!lua_isnoneornil(L, 1)) nav::setDebug(lua_toboolean(L, 1));
    lua_pushboolean(L, nav::debug());
    return 1;
}

const luaL_Reg kNav[] = {{"move_to", l_navMoveTo},         {"stop", l_navStop}, {"state", l_navState},
                         {"random_point", l_navRandomPoint}, {"path", l_navPath}, {"debug", l_navDebug},
                         {nullptr, nullptr}};

// ---------------- ai ----------------

// ai._load(kind, name) -> module table | nil, error. Loads ai/<kind>/<name>.luau from the project.
int l_aiLoad(lua_State* L) {
    std::string kind = luaL_checkstring(L, 1), name = luaL_checkstring(L, 2);
    std::string rel = "ai/" + kind + "/" + name + ".luau";
    auto fail = [&](const std::string& msg) {
        lua_pushnil(L);
        lua_pushstring(L, msg.c_str());
        return 2;
    };
    if (name.empty() || name.find_first_of("/\\.") != std::string::npos)
        return fail(rel + ": '" + name + "' must be a plain file name");
    std::ifstream in(g_projectDir / rel);
    if (!in)
        return fail(rel + ": file not found (" + (kind == "actions" ? "a brain lists the action '" + name + "'"
                                                                     : "an entity has \"brain\": \"" + name + "\"") +
                    ")");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string src = ss.str();
    size_t bcSize = 0;
    lua_CompileOptions opts{};
    opts.optimizationLevel = 1;
    opts.debugLevel = 1;
    char* bc = luau_compile(src.data(), src.size(), &opts, &bcSize);
    int st = luau_load(L, ("=" + rel).c_str(), bc, bcSize, 0);
    free(bc);
    if (st != 0) return fail(lua_tostring(L, -1) ? lua_tostring(L, -1) : rel + ": does not compile");
    if (lua_pcall(L, 0, 1, 0) != 0) return fail(lua_tostring(L, -1) ? lua_tostring(L, -1) : rel + ": failed");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        return fail(rel + ":1: must return a table (" +
                    (kind == "actions" ? std::string("of functions: score, start, update, stop") : "{ actions = {...} }") + ")");
    }
    return 1;
}

// ai._log(message, entity?): logs an AI error with its file:line as the location.
int l_aiLog(lua_State* L) {
    std::string where, msg;
    splitError(luaL_checkstring(L, 1), where, msg);
    if (!lua_isnoneornil(L, 2)) msg = std::string(lua_tostring(L, 2)) + ": " + msg;
    log::write(log::Level::Error, "ai", msg + " (this brain is off until its files change or its prop is set)", where);
    return 0;
}

int l_aiGeneration(lua_State* L) {
    lua_pushnumber(L, g_aiGeneration);
    return 1;
}

// ai._vars(name) -> the brain prop's vars table | nil
int l_aiVars(lua_State* L) {
    flecs::entity e = g_world->find(luaL_checkstring(L, 1));
    const Brain* b = e ? e.try_get<Brain>() : nullptr;
    if (!b || b->vars == "{}") {
        lua_pushnil(L);
        return 1;
    }
    pushJson(L, nlohmann::json::parse(b->vars));
    return 1;
}

// ai.nearby(name, radius) -> { {name, dist, player}, ... } nearest first: other characters within radius.
int l_aiNearby(lua_State* L) {
    flecs::entity self = checkEntity(L, 1);
    float radius = (float)luaL_checknumber(L, 2);
    float3 p = self.get<Transform>().pos;
    struct Hit {
        flecs::entity e;
        float d;
        bool player;
    };
    std::vector<Hit> hits;
    g_world->ecs().each([&](flecs::entity e, const Character& c, const Transform& t) {
        if (e == self || !e.name()) return;
        float d = length(t.pos - p);
        if (d <= radius) hits.push_back({e, d, c.player});
    });
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.d < b.d; });
    lua_createtable(L, (int)hits.size(), 0);
    for (size_t i = 0; i < hits.size(); ++i) {
        lua_createtable(L, 0, 3);
        lua_pushstring(L, hits[i].e.name().c_str());
        lua_setfield(L, -2, "name");
        lua_pushnumber(L, std::round(hits[i].d * 100.0) / 100.0);
        lua_setfield(L, -2, "dist");
        lua_pushboolean(L, hits[i].player);
        lua_setfield(L, -2, "player");
        if (hits[i].e.has<Dead>()) {
            lua_pushboolean(L, true);
            lua_setfield(L, -2, "dead");
        }
        lua_rawseti(L, -2, (int)i + 1);
    }
    return 1;
}

// ai.player() -> the player character's name | nil
int l_aiPlayer(lua_State* L) {
    std::string name;
    g_world->ecs().each([&](flecs::entity e, const Character& c) {
        if (c.player && name.empty() && e.name()) name = e.name().c_str();
    });
    if (name.empty()) lua_pushnil(L);
    else lua_pushstring(L, name.c_str());
    return 1;
}

// ai.noise(pos, radius, kind, by?): a noise NPCs within radius hear (npc:heard()).
int l_aiNoise(lua_State* L) {
    float3 p = checkVec3(L, 1, "ai.noise pos");
    float radius = (float)luaL_checknumber(L, 2);
    std::string kind = luaL_checkstring(L, 3);
    uint64_t by = 0;
    if (lua_isstring(L, 4))
        if (flecs::entity e = g_world->find(lua_tostring(L, 4))) by = e.id();
    senses::noise(p, radius, kind, by);
    return 0;
}

// ai.heard(name, maxAge?) -> {{kind, pos, by, age, dist}, ...}: noises it is within earshot of, newest first.
int l_aiHeard(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    float maxAge = (float)luaL_optnumber(L, 2, 10);
    float3 p = e.get<Transform>().pos + float3{0, 1.6f, 0};
    auto list = senses::heard(p, maxAge);
    lua_createtable(L, (int)list.size(), 0);
    int i = 0;
    for (const senses::Noise& n : list) {
        if (n.by == e.id()) continue; // its own
        lua_createtable(L, 0, 5);
        lua_pushstring(L, n.kind.c_str());
        lua_setfield(L, -2, "kind");
        pushVec3(L, n.pos);
        lua_setfield(L, -2, "pos");
        flecs::entity by(g_world->ecs(), n.by);
        if (n.by && by.is_alive() && by.name()) {
            lua_pushstring(L, by.name().c_str());
            lua_setfield(L, -2, "by");
        }
        lua_pushnumber(L, std::round((senses::now() - n.time) * 100) / 100);
        lua_setfield(L, -2, "age");
        lua_pushnumber(L, std::round(length(n.pos - p) * 10) / 10);
        lua_setfield(L, -2, "dist");
        lua_rawseti(L, -2, ++i);
    }
    return 1;
}

// ai.routine(name) -> {activity, goal, inside, place?, home?, work?} | nil: a routine population member's plan.
int l_aiRoutine(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    nlohmann::json j = population::routine(*g_world, e.id());
    if (j.is_null()) lua_pushnil(L);
    else pushJson(L, j);
    return 1;
}

// ai.go_inside(name): a routine member at its building's door goes in (the entity is removed next frame).
int l_aiGoInside(lua_State* L) {
    flecs::entity e = checkEntity(L, 1);
    std::string err = population::goInside(*g_world, e.id());
    if (!err.empty()) luaL_error(L, "ai.go_inside: '%s' %s", e.name().c_str(), err.c_str());
    return 0;
}

const luaL_Reg kAi[] = {{"_load", l_aiLoad},     {"_log", l_aiLog},         {"_generation", l_aiGeneration},
                        {"_vars", l_aiVars},     {"nearby", l_aiNearby},    {"player", l_aiPlayer},
                        {"noise", l_aiNoise},    {"heard", l_aiHeard},      {"routine", l_aiRoutine},
                        {"go_inside", l_aiGoInside}, {nullptr, nullptr}};

const char* kAiRuntime =
#include "script/ai_runtime.inc"
    ;

const luaL_Reg kInput[] = {{"value", l_inputValue}, {"down", l_inputDown}, {"pressed", l_inputPressed},
                           {"bind", l_inputBind}, {nullptr, nullptr}};
// ---------------- terrain ----------------

int l_terrainHeight(lua_State* L) {
    float x = (float)luaL_checknumber(L, 1), z = (float)luaL_checknumber(L, 2);
    auto t = g_world->terrain;
    if (!t || !t->contains(x, z)) lua_pushnil(L);
    else lua_pushnumber(L, t->heightAt(x, z));
    return 1;
}

int l_terrainNormal(lua_State* L) {
    float x = (float)luaL_checknumber(L, 1), z = (float)luaL_checknumber(L, 2);
    auto t = g_world->terrain;
    if (!t || !t->contains(x, z)) lua_pushnil(L);
    else pushVec3(L, t->normalAt(x, z));
    return 1;
}

int l_terrainSettings(lua_State* L) {
    if (!lua_isnoneornil(L, 1)) {
        if (lua_isboolean(L, 1) && !lua_toboolean(L, 1)) g_world->terrainDesc.reset(); // terrain.settings(false) removes it
        else {
            luaL_checktype(L, 1, LUA_TTABLE);
            TerrainDesc d = g_world->terrainDesc.value_or(TerrainDesc{});
            std::string err = applyTerrain(d, toJson(L, 1));
            if (!err.empty()) luaL_error(L, "%s", err.c_str());
            g_world->terrainDesc = d; // rebuilt by the engine in the background (a few hundred ms)
        }
    }
    if (g_world->terrainDesc) pushJson(L, getTerrain(*g_world->terrainDesc));
    else lua_pushnil(L);
    return 1;
}

const luaL_Reg kTerrain[] = {{"height", l_terrainHeight}, {"normal", l_terrainNormal}, {"settings", l_terrainSettings},
                             {nullptr, nullptr}};

const luaL_Reg kPhysics[] = {{"raycast", l_raycast}, {"impulse", l_impulse}, {"velocity", l_velocity}, {nullptr, nullptr}};
const luaL_Reg kCharacter[] = {{"control", l_charControl}, {"state", l_charState}, {nullptr, nullptr}};

int l_settings(lua_State* L) {
    if (!g_settingsHook) luaL_error(L, "render.settings is unavailable");
    nlohmann::json props, out;
    if (!lua_isnoneornil(L, 1)) {
        luaL_checktype(L, 1, LUA_TTABLE);
        props = toJson(L, 1);
    }
    std::string err = g_settingsHook(props.is_null() ? nullptr : &props, out);
    if (!err.empty()) luaL_error(L, "%s", err.c_str());
    pushJson(L, out);
    return 1;
}

int l_renderTextures(lua_State* L) {
    if (!g_texturesHook) luaL_error(L, "render.textures is unavailable");
    pushJson(L, g_texturesHook());
    return 1;
}

int l_time(lua_State* L) { lua_pushnumber(L, g_clock->time); return 1; }
int l_dt(lua_State* L) { lua_pushnumber(L, g_clock->dt); return 1; }
int l_frame(lua_State* L) { lua_pushnumber(L, (double)g_clock->frame); return 1; }

std::function<bool(const bool*)> g_pauseHook;
std::function<void()> g_quitHook;
int l_pause(lua_State* L) {
    if (!g_pauseHook) luaL_error(L, "engine.pause is unavailable");
    bool on = false;
    if (!lua_isnoneornil(L, 1)) on = lua_toboolean(L, 1);
    lua_pushboolean(L, g_pauseHook(lua_isnoneornil(L, 1) ? nullptr : &on));
    return 1;
}
int l_quit(lua_State* L) {
    if (g_quitHook) g_quitHook();
    return 0;
}

const luaL_Reg kWorld[] = {{"spawn", l_spawn}, {"set", l_set},     {"get", l_get},     {"destroy", l_destroy},
                           {"list", l_list},   {"clear", l_clear}, {nullptr, nullptr}};
const luaL_Reg kRender[] = {{"env", l_env}, {"settings", l_settings}, {"textures", l_renderTextures}, {nullptr, nullptr}};
const luaL_Reg kEngine[] = {{"time", l_time},   {"dt", l_dt},     {"frame", l_frame},
                            {"pause", l_pause}, {"quit", l_quit}, {nullptr, nullptr}};

} // namespace

ScriptHost::ScriptHost(World& world, const EngineClock& clock) {
    g_world = &world;
    g_clock = &clock;
    L_ = luaL_newstate();
    luaL_openlibs(L_);
    lua_callbacks(L_)->interrupt = interruptCallback;
    lua_pushcfunction(L_, l_print, "print");
    lua_setglobal(L_, "print");
    luaL_register(L_, "world", kWorld);
    luaL_register(L_, "render", kRender);
    luaL_register(L_, "engine", kEngine);
    luaL_register(L_, "input", kInput);
    luaL_register(L_, "physics", kPhysics);
    luaL_register(L_, "character", kCharacter);
    luaL_register(L_, "terrain", kTerrain);
    luaL_register(L_, "anim", kAnim);
    luaL_register(L_, "vehicle", kVehicle);
    luaL_register(L_, "nav", kNav);
    luaL_register(L_, "ai", kAi);
    luaL_register(L_, "water", kWater);
    luaL_register(L_, "audio", kAudio);
    luaL_register(L_, "ui", kUi);
    luaL_register(L_, "save", kSave);
    luaL_register(L_, "ragdoll", kRagdoll);
    luaL_register(L_, "combat", kCombat);
    luaL_register(L_, "camera", kCamera);
    luaL_register(L_, "cutscene", kCutscene);
    luaL_register(L_, "net", kNet);
    lua_pop(L_, 20); // the library tables luaL_register left on the stack
    lua_pushcfunction(L_, l_require, "require");
    lua_setglobal(L_, "require");
    g_L = L_;
    lua_getglobal(L_, "world");
    lua_pushcfunction(L_, l_pos, "pos");
    lua_setfield(L_, -2, "pos");
    lua_pop(L_, 1);
    std::string err;
    if (!exec(kAiRuntime, "ai_runtime", 0, &err, 2.0)) log::error("ai", "brain runtime failed to start: {}", err);
}

void ScriptHost::setRenderSettingsHook(SettingsHook hook) { g_settingsHook = std::move(hook); }
void ScriptHost::setTexturesHook(std::function<nlohmann::json()> hook) { g_texturesHook = std::move(hook); }

void ScriptHost::setEngineHooks(std::function<bool(const bool*)> pause, std::function<void()> quit) {
    g_pauseHook = std::move(pause);
    g_quitHook = std::move(quit);
}

void ScriptHost::setGame(Input* input, Physics* physics) {
    g_input = input;
    g_physics = physics;
}

void ScriptHost::onContact(const std::string& a, const std::string& b, float speed) {
    if (updateFailed_) return;
    lua_getglobal(L_, "on_contact");
    if (!lua_isfunction(L_, -1)) {
        lua_pop(L_, 1);
        return;
    }
    lua_pushstring(L_, a.c_str());
    lua_pushstring(L_, b.c_str());
    lua_pushnumber(L_, speed);
    g_budget = 0.05;
    g_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    if (lua_pcall(L_, 3, 0, 0) != 0) {
        std::string where, msg;
        splitError(lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "unknown error", where, msg);
        lua_pop(L_, 1);
        log::write(log::Level::Error, "script", "on_contact() failed; scripts paused until the next reload: " + msg, where);
        status_ = "on_contact() paused: error at " + (where.empty() ? std::string("?") : where);
        updateFailed_ = true;
    }
}

bool ScriptHost::callGlobal(const char* name, const nlohmann::json& arg) {
    lua_getglobal(L_, name);
    if (!lua_isfunction(L_, -1)) {
        lua_pop(L_, 1);
        return false;
    }
    pushJson(L_, arg);
    g_budget = 0.25;
    g_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    if (lua_pcall(L_, 1, 0, 0) != 0) {
        std::string where, msg;
        splitError(lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "unknown error", where, msg);
        lua_pop(L_, 1);
        log::write(log::Level::Error, "script", std::string(name) + "() failed: " + msg, where);
        return false;
    }
    return true;
}

ScriptHost::~ScriptHost() {
    g_L = nullptr; // UI callbacks still held elsewhere must not touch the closed VM
    if (L_) lua_close(L_);
}

bool ScriptHost::exec(const std::string& source, const std::string& chunkname, int nresults, std::string* err,
                      double budgetSeconds) {
    size_t bcSize = 0;
    lua_CompileOptions opts{};
    opts.optimizationLevel = 1;
    opts.debugLevel = 1;
    char* bc = luau_compile(source.data(), source.size(), &opts, &bcSize);
    int loadStatus = luau_load(L_, ("=" + chunkname).c_str(), bc, bcSize, 0);
    free(bc);
    if (loadStatus != 0) {
        *err = lua_tostring(L_, -1);
        lua_pop(L_, 1);
        return false;
    }
    g_budget = budgetSeconds;
    g_deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                        std::chrono::duration<double>(budgetSeconds));
    if (lua_pcall(L_, 0, nresults, 0) != 0) {
        *err = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "unknown error";
        lua_pop(L_, 1);
        return false;
    }
    return true;
}

bool ScriptHost::loadFile(const std::filesystem::path& file, const std::string& displayName) {
    std::ifstream in(file);
    if (!in) {
        status_ = displayName + ": file not found";
        log::error("script", "cannot open {}", file.string());
        return false;
    }
    std::stringstream ss;
    ss << in.rdbuf();

    lua_pushnil(L_);
    lua_setglobal(L_, "update"); // a reload that removes update() should stop it
    lua_pushnil(L_);
    lua_setglobal(L_, "__project_modules"); // required files load fresh
    updateFailed_ = false;

    std::string err;
    if (!exec(ss.str(), displayName, 0, &err, 2.0)) {
        std::string where, msg;
        splitError(err, where, msg);
        log::write(log::Level::Error, "script", msg, where);
        status_ = displayName + ": error at " + (where.empty() ? displayName : where);
        return false;
    }
    status_ = displayName + " ok";
    log::info("script", "loaded {}", displayName);
    return true;
}

ScriptHost::RunResult ScriptHost::run(const std::string& code) {
    RunResult r;
    std::string captured;
    g_capture = &captured;
    int top = lua_gettop(L_);
    std::string err;
    // Allow bare expressions ("world.list()") as well as statements.
    std::string asExpr = "return " + code;
    size_t bcSize = 0;
    char* probe = luau_compile(asExpr.data(), asExpr.size(), nullptr, &bcSize);
    bool isExpr = bcSize > 0 && probe[0] != 0;
    free(probe);
    r.ok = exec(isExpr ? asExpr : code, "run", LUA_MULTRET, &err, 2.0);
    g_capture = nullptr;
    r.output = captured;
    if (!r.ok) {
        r.output += "error: " + err;
        lua_settop(L_, top);
        return r;
    }
    int n = lua_gettop(L_) - top;
    if (n > 0) {
        r.output += "=> ";
        for (int i = 1; i <= n; ++i) {
            if (i > 1) r.output += ", ";
            describe(L_, top + i, r.output, 0);
        }
    }
    if (r.output.empty()) r.output = "ok";
    lua_settop(L_, top);
    updateFailed_ = false; // the user may have just fixed or redefined update()
    return r;
}

void ScriptHost::update(float dt) {
    if (updateFailed_) return;
    lua_getglobal(L_, "update");
    if (!lua_isfunction(L_, -1)) {
        lua_pop(L_, 1);
        return;
    }
    lua_pushnumber(L_, dt);
    g_budget = 0.25;
    g_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    if (lua_pcall(L_, 1, 0, 0) != 0) {
        std::string where, msg;
        splitError(lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "unknown error", where, msg);
        lua_pop(L_, 1);
        log::write(log::Level::Error, "script", "update() failed and is paused until the next reload: " + msg, where);
        status_ = "update() paused: error at " + (where.empty() ? std::string("?") : where);
        updateFailed_ = true;
    }
}

} // namespace kairn

namespace kairn {

void ScriptHost::setProjectDir(const std::filesystem::path& dir) { g_projectDir = dir; }

void ScriptHost::aiFilesChanged() {
    g_aiGeneration++;
    log::info("ai", "ai files changed: brains reload");
}

void ScriptHost::updateBrains(float dt) {
    auto t0 = std::chrono::steady_clock::now();
    struct B {
        std::string name, type;
        uint32_t rev;
        float dt;
    };
    brainFrame_++;
    std::vector<B> list;
    std::unordered_map<std::string, uint64_t> current;
    g_world->ecs().each([&](flecs::entity e, const Brain& b) {
        // The dead don't think, and actors in a cutscene wait (their brain is forgotten and starts again after).
        if (!e.name() || e.has<Dead>() || e.has<Directed>()) return;
        current[e.name().c_str()] = e.id();
        // A far, simplified NPC thinks a quarter as often (with the time it missed): staggered by entity.
        float& lag = brainLag_[e.id()];
        lag += dt;
        if (e.has<Simplified>() && (brainFrame_ + e.id()) % 4 != 0) return;
        list.push_back({e.name().c_str(), b.type, b.revision, std::min(lag, 0.25f)});
        lag = 0;
    });
    auto call = [&](const char* fn, int nargs, const std::string& who) {
        g_budget = 0.02;
        g_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        if (lua_pcall(L_, nargs, 0, 0) != 0) {
            std::string where, msg;
            splitError(lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "unknown error", where, msg);
            lua_pop(L_, 1);
            log::write(log::Level::Error, "ai", who + ": " + msg, where);
        }
    };
    // Gone, or a new entity under the same name (a reset re-spawns pedestrians by name): its brain starts over.
    for (const auto& [name, id] : brainNames_)
        if (auto it = current.find(name); it == current.end() || it->second != id) {
            lua_getglobal(L_, "ai");
            lua_getfield(L_, -1, "_forget");
            lua_remove(L_, -2);
            lua_pushstring(L_, name.c_str());
            call("_forget", 1, name);
        }
    brainNames_ = std::move(current);
    if (brainLag_.size() > brainNames_.size() * 2 + 64) { // forget the lag of entities that are gone
        std::unordered_set<uint64_t> ids;
        for (auto& [n, id] : brainNames_) ids.insert(id);
        std::erase_if(brainLag_, [&](auto& kv) { return !ids.count(kv.first); });
    }
    for (auto& b : list) {
        lua_getglobal(L_, "ai");
        lua_getfield(L_, -1, "_step");
        lua_remove(L_, -2);
        lua_pushstring(L_, b.name.c_str());
        lua_pushstring(L_, b.type.c_str());
        lua_pushnumber(L_, b.rev);
        lua_pushnumber(L_, b.dt);
        call("_step", 4, b.name);
    }
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    brainMs_ = brainMs_ * 0.9f + ms * 0.1f;
    brainCount_ = (uint32_t)list.size();
}

std::string ScriptHost::brainStatus() {
    if (!brainCount_) return "";
    lua_getglobal(L_, "ai");
    lua_getfield(L_, -1, "_summary");
    lua_remove(L_, -2);
    g_budget = 0.02;
    g_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    if (lua_pcall(L_, 0, 3, 0) != 0) {
        lua_pop(L_, 1);
        return "";
    }
    int n = (int)lua_tonumber(L_, -3), broken = (int)lua_tonumber(L_, -2);
    std::string acts;
    lua_pushnil(L_);
    while (lua_next(L_, -2)) {
        acts += std::format("{}{} {}", acts.empty() ? "" : ", ", lua_tostring(L_, -2), (int)lua_tonumber(L_, -1));
        lua_pop(L_, 1);
    }
    lua_pop(L_, 3);
    return std::format("{} brain{}{} ({}), {:.2f} ms", n, n == 1 ? "" : "s",
                       broken ? std::format(", {} off after errors", broken) : "", acts.empty() ? "idle" : acts, brainMs_);
}

} // namespace kairn
