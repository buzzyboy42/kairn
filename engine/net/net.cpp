// Multiplayer sessions over ENet (the only file that includes it). See net.h for the model, docs/multiplayer.md.
//
// Channels: 0 reliable and ordered (session, spawns, ownership, seats, damage, environment), 1 unreliable (states).
// Messages are little binary records: a type byte, then fields (Writer / Reader below).
#include "net/net.h"

#include "anim/ragdoll.h"
#include "combat/combat.h"
#include "core/log.h"
#include "physics/physics.h"
#include "vehicle/vehicles.h"
#include "world/props.h"
#include "world/world.h"

#include <enet/enet.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kairn::net {
namespace {
using json = nlohmann::json;

constexpr uint16_t kProtocol = 1;
constexpr float kSendInterval = 0.05f; // 20 states a second
constexpr double kDelay = 0.1;         // remote entities are shown this far in the past (between two states)
constexpr double kExtrapolate = 0.25;  // past the newest state, carry on along its velocity at most this long
constexpr float kInterest = 350.f;     // the host sends a client the states of entities within this of its player
constexpr size_t kPacket = 1100;       // state packets stay under one UDP datagram
constexpr float kEnvInterval = 2.f;

enum Msg : uint8_t { Hello = 1, Welcome, Spawn, Despawn, State, Enter, Exit, Owner, Env, Damage, Bye };
enum Flag : uint8_t { FChar = 1, FAim = 2, FDead = 4, FRagdoll = 8 };

struct Writer {
    std::vector<uint8_t> b;
    template <class T> void put(T v) {
        size_t n = b.size();
        b.resize(n + sizeof(T));
        std::memcpy(b.data() + n, &v, sizeof(T));
    }
    void vec(float3 v) { put(v.x), put(v.y), put(v.z); }
    void str(const std::string& s) {
        put((uint32_t)s.size());
        b.insert(b.end(), s.begin(), s.end());
    }
};
struct Reader {
    const uint8_t* p;
    size_t n, i = 0;
    bool ok = true;
    template <class T> T get() {
        T v{};
        if (i + sizeof(T) > n) {
            ok = false;
            return v;
        }
        std::memcpy(&v, p + i, sizeof(T));
        i += sizeof(T);
        return v;
    }
    float3 vec() {
        float3 v;
        v.x = get<float>(), v.y = get<float>(), v.z = get<float>();
        return v;
    }
    std::string str() {
        uint32_t len = get<uint32_t>();
        if (!ok || i + len > n) {
            ok = false;
            return {};
        }
        std::string s((const char*)p + i, len);
        i += len;
        return s;
    }
};

struct Sample {
    double t;
    float3 pos, vel;
    quat rot;
};

struct Ent {
    uint32_t id = 0;
    uint64_t entity = 0;
    std::string name, props; // props: the JSON it was spawned with (a client re-makes it from these if it goes)
    uint8_t owner = 0;       // 0 = the host, else a client id
    bool character = false, vehicle = false;
    std::deque<Sample> buf;  // states heard (remote)
    uint8_t flags = 0;
    float health = -1;
    float3 aim;
    uint32_t car = 0;        // owned characters: the seat last told (to notice getting in and out)
    int seat = -1;
    bool pendingOwn = false; // client: driving it, before the host has said so
};

struct Peer {
    ENetPeer* peer = nullptr;
    uint8_t id = 0;
    std::string player;
    bool welcomed = false;
    double offset = 1e9; // local time - its time, for its states
};

struct Incoming {
    uint8_t from = 0; // the sender's client id (host), 0 on a client
    std::vector<uint8_t> data;
};

struct G {
    Role role = Role::Offline;
    World* world = nullptr;
    Physics* physics = nullptr;
    ENetHost* host = nullptr;
    ENetPeer* server = nullptr; // client: the host
    bool connected = false;     // client: welcomed
    bool haveSelf = false;      // client: its own character has arrived (net.player() names it from then on)
    uint8_t myId = 0;
    std::string myPlayer = "player";
    std::vector<Peer> peers;
    std::unordered_map<uint32_t, Ent> ents;
    std::unordered_map<uint64_t, uint32_t> byEntity;
    uint32_t nextId = 1;
    double time = 0;           // local simulation time
    double serverOffset = 1e9; // client: local time - host time
    float sendAcc = 0, envAcc = 0;
    std::vector<Incoming> inbox; // held while the world resets for a join
    bool resetPending = false;
    std::string error;
    uint64_t lastSent = 0, lastRecv = 0;
    float rateAcc = 0, kbOut = 0, kbIn = 0;
    Hooks hooks;
    bool enetUp = false;
    float ms = 0, frameMs = 0; // main-thread time per step (smoothed), and this step's so far
} g;

struct Timer { // adds the time until it goes out of scope to g.frameMs
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~Timer() { g.frameMs += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
};

void emit(const std::string& ev, const json& j) {
    if (g.hooks.event) g.hooks.event(ev, j);
}

void sendTo(ENetPeer* p, const Writer& w, bool reliable) {
    if (!p) return;
    ENetPacket* pk = enet_packet_create(w.b.data(), w.b.size(), reliable ? ENET_PACKET_FLAG_RELIABLE : 0);
    enet_peer_send(p, reliable ? 0 : 1, pk);
}
void broadcast(const Writer& w, uint8_t except = 0) { // host: to every welcomed client but `except`
    for (Peer& p : g.peers)
        if (p.welcomed && p.id != except) sendTo(p.peer, w, true);
}
void toHost(const Writer& w, bool reliable) { sendTo(g.server, w, reliable); }

Peer* peerById(uint8_t id) {
    for (Peer& p : g.peers)
        if (p.id == id) return &p;
    return nullptr;
}
Ent* entOf(uint64_t entity) {
    auto it = g.byEntity.find(entity);
    return it == g.byEntity.end() ? nullptr : &g.ents[it->second];
}
uint32_t netIdOf(uint64_t entity) {
    Ent* e = entOf(entity);
    return e ? e->id : 0;
}
flecs::entity entityOf(World& world, uint32_t id) {
    auto it = g.ents.find(id);
    if (it == g.ents.end() || !it->second.entity) return {};
    flecs::entity e(world.ecs(), it->second.entity);
    return e.is_alive() ? e : flecs::entity{};
}
bool mine(const Ent& e) { return e.owner == g.myId || e.pendingOwn; }

void setRemote(flecs::entity e, bool remote) {
    if (!e.is_alive()) return;
    if (remote) e.add<Remote>();
    else e.remove<Remote>();
}

void followWith(World& world, const std::string& name) {
    if (flecs::entity cam = world.activeCamera()) {
        Camera c = cam.get<Camera>();
        c.follow = name;
        cam.set<Camera>(c);
    }
}

void forgetEnt(uint32_t id) {
    auto it = g.ents.find(id);
    if (it == g.ents.end()) return;
    g.byEntity.erase(it->second.entity);
    g.ents.erase(it);
}

// ---- spawns ----------------------------------------------------------------------------------------------------

Writer spawnMsg(World& world, Ent& en) {
    flecs::entity e(world.ecs(), en.entity);
    if (e.is_alive()) {
        json p = getProps(world, e);
        p.erase("name");
        p.erase("brain"); // the host thinks for it
        p.erase("population");
        p.erase("traffic");
        en.props = p.dump();
    }
    Writer w;
    w.put(Spawn);
    w.put(en.id);
    w.put(en.owner);
    w.str(en.name);
    w.str(en.props);
    return w;
}

// Host: a client's player character, next to the host's own.
flecs::entity spawnPlayer(World& world, Peer& p) {
    flecs::entity hostPlayer;
    world.ecs().each([&](flecs::entity e, const Character& c) {
        if (c.player && !hostPlayer) hostPlayer = e;
    });
    json props = hostPlayer ? getProps(world, hostPlayer)
                            : json{{"model", "assets/mannequin.glb"}, {"character", json::object()}};
    props.erase("name");
    props.erase("ground");
    props["character"]["player"] = false; // steered by its own engine, not this one's input
    float3 at = hostPlayer ? hostPlayer.get<Transform>().pos : float3{};
    at = at + float3{2.f * p.id, 0.1f, 1.5f};
    props["pos"] = {at.x, at.y, at.z};
    flecs::entity e = world.spawn(p.player);
    if (std::string err = applyProps(world, e, props); !err.empty())
        log::warn("net", "can't make {}'s character: {} (hint: the host's player entity is the template)", p.player, err);
    e.add<NetSpawned>();
    e.add<Remote>();
    return e;
}

// Host: find new and gone characters and vehicles; tell the clients.
void scanEntities(World& world) {
    std::unordered_set<uint64_t> seen;
    auto consider = [&](flecs::entity e, bool character) {
        if (!e.name() || e.has<HlodProxy>()) return;
        seen.insert(e.id());
        if (g.byEntity.count(e.id())) return;
        Ent en;
        en.id = g.nextId++;
        en.entity = e.id();
        en.name = e.name().c_str();
        en.character = character;
        en.vehicle = !character;
        for (Peer& p : g.peers)
            if (p.player == en.name) en.owner = p.id;
        if (en.owner) e.add<Remote>();
        g.byEntity[e.id()] = en.id;
        Ent& stored = g.ents[en.id] = std::move(en);
        Writer w = spawnMsg(world, stored);
        broadcast(w);
    };
    world.ecs().each([&](flecs::entity e, const Character&) { consider(e, true); });
    world.ecs().each([&](flecs::entity e, const Vehicle&) { consider(e, false); });
    std::vector<uint32_t> gone;
    for (auto& [id, en] : g.ents)
        if (!seen.count(en.entity)) gone.push_back(id);
    for (uint32_t id : gone) {
        Writer w;
        w.put(Despawn);
        w.put(id);
        broadcast(w);
        forgetEnt(id);
    }
}

// Host: a car belongs to whoever owns its driver.
void updateOwners(World& world, Physics& physics) {
    std::unordered_map<uint64_t, uint8_t> driver;
    world.ecs().each([&](flecs::entity c, const Driving& d) {
        if (d.seat != 0) return;
        Ent* en = entOf(c.id());
        driver[d.vehicle] = en ? en->owner : 0;
    });
    for (auto& [id, en] : g.ents) {
        if (!en.vehicle) continue;
        auto it = driver.find(en.entity);
        uint8_t o = it == driver.end() ? 0 : it->second;
        if (o == en.owner) continue;
        en.owner = o;
        flecs::entity e(world.ecs(), en.entity);
        setRemote(e, o != 0);
        if (o == 0 && !en.buf.empty()) physics.setVelocity(en.entity, en.buf.back().vel); // carries on as it was
        en.buf.clear();
        Writer w;
        w.put(Owner);
        w.put(id);
        w.put(o);
        broadcast(w);
    }
}

// ---- states ----------------------------------------------------------------------------------------------------

void packState(World& world, Physics& physics, Writer& w, const Ent& en) {
    flecs::entity e(world.ecs(), en.entity);
    const Transform& t = e.get<Transform>();
    uint8_t flags = 0;
    float3 aim;
    float health = 100;
    if (en.character) {
        flags |= FChar;
        if (const Armed* a = e.try_get<Armed>(); a && a->aimHold > 0 && a->hasAim) flags |= FAim, aim = a->aimPoint;
        if (e.has<Dead>()) flags |= FDead;
        if (e.has<Ragdolled>()) flags |= FRagdoll;
        if (const Health* h = e.try_get<Health>()) health = h->value;
    }
    w.put(en.id);
    w.put(flags);
    w.vec(t.pos);
    w.put(t.rot.x), w.put(t.rot.y), w.put(t.rot.z), w.put(t.rot.w);
    w.vec(physics.velocity(en.entity).value_or(float3{}));
    if (flags & FChar) w.put(health);
    if (flags & FAim) w.vec(aim);
}

// Sends the states of `which` entities to a peer, in packets under one datagram each.
template <class Pred> void sendStates(World& world, Physics& physics, ENetPeer* to, Pred which) {
    Writer w;
    uint16_t count = 0;
    size_t countAt = 0;
    auto start = [&] {
        w.b.clear();
        w.put(State);
        w.put(g.time);
        countAt = w.b.size();
        w.put((uint16_t)0);
        count = 0;
    };
    auto flush = [&] {
        if (!count) return;
        std::memcpy(w.b.data() + countAt, &count, sizeof count);
        sendTo(to, w, false);
    };
    start();
    for (auto& [id, en] : g.ents) {
        flecs::entity e(world.ecs(), en.entity);
        if (!e.is_alive() || !which(en, e)) continue;
        packState(world, physics, w, en);
        ++count;
        if (w.b.size() > kPacket) {
            flush();
            start();
        }
    }
    flush();
}

void readStates(Reader& r, uint8_t from) {
    double ts = r.get<double>();
    uint16_t n = r.get<uint16_t>();
    if (!r.ok) return;
    double sample = g.time - ts;
    double& offset = g.role == Role::Host ? (peerById(from) ? peerById(from)->offset : g.serverOffset) : g.serverOffset;
    offset = sample < offset ? sample : offset + (sample - offset) * 0.02; // the least delay seen, drifting up slowly
    for (uint16_t k = 0; k < n && r.ok; ++k) {
        uint32_t id = r.get<uint32_t>();
        uint8_t flags = r.get<uint8_t>();
        Sample s;
        s.t = ts;
        s.pos = r.vec();
        s.rot.x = r.get<float>(), s.rot.y = r.get<float>(), s.rot.z = r.get<float>(), s.rot.w = r.get<float>();
        s.vel = r.vec();
        float health = flags & FChar ? r.get<float>() : -1;
        float3 aim = flags & FAim ? r.vec() : float3{};
        auto it = g.ents.find(id);
        if (it == g.ents.end()) continue;
        Ent& en = it->second;
        if (g.role == Role::Host ? en.owner != from : mine(en)) continue; // only its owner says where it is
        if (!en.buf.empty() && ts <= en.buf.back().t) continue;         // late or repeated
        en.buf.push_back(s);
        while (en.buf.size() > 30 || (en.buf.size() > 2 && en.buf.front().t < ts - 1.0)) en.buf.pop_front();
        en.flags = flags;
        en.health = health;
        en.aim = aim;
    }
}

quat blend(quat a, quat b, float t) {
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = {-b.x, -b.y, -b.z, -b.w};
    return normalize(quat{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
}

// Places remote entities 100 ms in the past, between the two states around that time.
void placeRemote(World& world, Physics& physics) {
    for (auto& [id, en] : g.ents) {
        flecs::entity e(world.ecs(), en.entity);
        if (!e.is_alive() && g.role == Role::Client && !en.props.empty() && (mine(en) || !en.buf.empty())) {
            // A client's cell unloaded it (or a reset took it): make it again from what the host sent.
            json p = json::parse(en.props, nullptr, false);
            bool me = en.name == g.myPlayer;
            if (p.is_object() && p.contains("character")) p["character"]["player"] = me;
            e = world.spawn(en.name);
            if (!applyProps(world, e, p).empty()) continue;
            e.add<NetSpawned>();
            if (!mine(en)) e.add<Remote>();
            if (me) followWith(world, en.name);
            g.byEntity.erase(en.entity);
            en.entity = e.id();
            g.byEntity[e.id()] = id;
        }
        if (mine(en) || en.buf.empty() || !e.is_alive()) continue;
        if (!e.has<Remote>()) e.add<Remote>();
        double offset = g.role == Role::Host ? (peerById(en.owner) ? peerById(en.owner)->offset : 0) : g.serverOffset;
        double rt = g.time - offset - kDelay;
        Sample s = en.buf.back();
        if (rt <= en.buf.front().t) s = en.buf.front();
        else if (rt >= s.t) s.pos = s.pos + s.vel * (float)std::min(rt - s.t, kExtrapolate);
        else
            for (size_t i = 0; i + 1 < en.buf.size(); ++i) {
                const Sample &a = en.buf[i], &b = en.buf[i + 1];
                if (rt < a.t || rt > b.t) continue;
                float k = (float)((rt - a.t) / std::max(1e-6, b.t - a.t));
                s.pos = a.pos + (b.pos - a.pos) * k;
                s.rot = blend(a.rot, b.rot, k);
                s.vel = a.vel + (b.vel - a.vel) * k;
                break;
            }
        if (en.character) {
            bool dead = en.flags & FDead, limp = en.flags & FRagdoll;
            if (dead && !e.has<Dead>()) {
                e.add<Dead>();
                ragdoll::StartOptions o;
                o.cause = "net";
                o.dead = true;
                if (!e.has<Ragdolled>()) ragdoll::start(world, physics, e, o);
            } else if (!dead && e.has<Dead>()) {
                combat::revive(world, physics, e);
            } else if (limp && !dead && !e.has<Ragdolled>() && !e.has<GettingUp>()) {
                ragdoll::StartOptions o;
                o.cause = "net";
                o.velocity = s.vel;
                ragdoll::start(world, physics, e, o);
            }
            if (en.health >= 0) { // (characters get health when first hurt: the copy may not have it yet)
                if (!e.has<Health>()) e.set<Health>({});
                e.try_get_mut<Health>()->value = en.health;
            }
            if (Armed* a = e.try_get_mut<Armed>()) {
                if (en.flags & FAim) a->aimHold = std::max(a->aimHold, 0.15f), a->aimPoint = en.aim, a->hasAim = true;
            }
        }
        // Seated or limp: the car or its own ragdoll places it here.
        if (e.has<Driving>() || e.has<Ragdolled>() || e.has<GettingUp>()) continue;
        Transform t = e.get<Transform>();
        t.pos = s.pos;
        t.rot = s.rot;
        e.set<Transform>(t);
    }
}

// Owned characters that got into or out of a car since last time: tell the others.
void noticeSeats(World& world) {
    for (auto& [id, en] : g.ents) {
        if (!en.character || en.owner != g.myId) continue;
        flecs::entity e(world.ecs(), en.entity);
        if (!e.is_alive()) continue;
        const Driving* d = e.try_get<Driving>();
        uint32_t car = d ? netIdOf(d->vehicle) : 0;
        int seat = d && car ? d->seat : -1;
        if (car == en.car && seat == en.seat) continue;
        Writer w;
        if (car) {
            w.put(Enter);
            w.put(id);
            w.put(car);
            w.put((int8_t)seat);
        } else {
            w.put(Exit);
            w.put(id);
        }
        if (g.role == Role::Host) broadcast(w);
        else toHost(w, true);
        if (g.role == Role::Client) {
            if (car && seat == 0) { // driving: ours from now (the host will agree)
                Ent& c = g.ents[car];
                c.pendingOwn = true;
                c.buf.clear();
                setRemote(flecs::entity(world.ecs(), c.entity), false);
            }
            if (en.car && en.car != car && en.seat == 0) g.ents[en.car].pendingOwn = false; // until the host says
        }
        en.car = car;
        en.seat = seat;
    }
}

// ---- messages --------------------------------------------------------------------------------------------------

void applySpawn(World& world, Reader& r) {
    uint32_t id = r.get<uint32_t>();
    uint8_t owner = r.get<uint8_t>();
    std::string name = r.str(), props = r.str();
    if (!r.ok) return;
    json p = json::parse(props, nullptr, false);
    if (p.is_discarded()) return;
    flecs::entity e = world.find(name);
    bool made = !e;
    e = world.spawn(name);
    bool me = name == g.myPlayer;
    if (me) p["character"]["player"] = true;
    else if (p.contains("character") && p["character"].is_object()) p["character"]["player"] = false;
    if (made || me) {
        if (std::string err = applyProps(world, e, p); !err.empty())
            log::warn("net", "can't make '{}' from the host: {} (props {})", name, err, props.substr(0, 300));
    } else if (Character* c = e.try_get_mut<Character>()) { // ours already (the scene, a cell): only who steers it
        c->player = false;
    }
    if (made) e.add<NetSpawned>();
    Ent& en = g.ents[id];
    if (en.entity && en.entity != e.id()) g.byEntity.erase(en.entity);
    en.id = id;
    en.entity = e.id();
    en.name = name;
    en.props = props;
    en.owner = owner;
    en.character = e.has<Character>();
    en.vehicle = e.has<Vehicle>();
    g.byEntity[e.id()] = id;
    setRemote(e, owner != g.myId);
    if (me) {
        followWith(world, name);
        g.haveSelf = true;
    }
}

void handle(World& world, Physics& physics, const Incoming& in) {
    Reader r{in.data.data(), in.data.size()};
    uint8_t type = r.get<uint8_t>();
    switch (type) {
    case Hello: { // host
        uint16_t proto = r.get<uint16_t>();
        Peer* p = peerById(in.from);
        if (!p) return;
        if (proto != kProtocol) {
            Writer w;
            w.put(Bye);
            w.str(std::format("protocol {} (this host speaks {}): use the same engine build", proto, kProtocol));
            sendTo(p->peer, w, true);
            enet_peer_disconnect_later(p->peer, 0);
            return;
        }
        p->player = std::format("player_{}", p->id + 1);
        spawnPlayer(world, *p);
        scanEntities(world); // its character gets a net id (and the others hear of it)
        Writer w;
        w.put(Welcome);
        w.put(p->id);
        w.str(p->player);
        w.str(getEnv(world.env).dump());
        sendTo(p->peer, w, true);
        for (auto& [id, en] : g.ents) sendTo(p->peer, spawnMsg(world, en), true);
        for (auto& [id, en] : g.ents) // who sits where
            if (en.character && en.entity) {
                flecs::entity c(world.ecs(), en.entity);
                if (const Driving* d = c.is_alive() ? c.try_get<Driving>() : nullptr; d && netIdOf(d->vehicle)) {
                    Writer s;
                    s.put(Enter);
                    s.put(id);
                    s.put(netIdOf(d->vehicle));
                    s.put((int8_t)d->seat);
                    sendTo(p->peer, s, true);
                }
            }
        p->welcomed = true;
        log::info("net", "{} joined ({} connected)", p->player, g.peers.size());
        emit("joined", {{"player", p->player}});
        return;
    }
    case Welcome: { // client
        g.myId = r.get<uint8_t>();
        g.myPlayer = r.str();
        std::string env = r.str();
        if (!r.ok) return;
        g.connected = true;
        world.netClient = true;
        if (json j = json::parse(env, nullptr, false); !j.is_discarded()) applyEnv(world.env, j);
        // Start from the bare scene: the host's people and cars replace this world's own.
        if (g.hooks.resetWorld) {
            g.resetPending = true;
            g.hooks.resetWorld();
        }
        log::info("net", "joined as {}", g.myPlayer);
        emit("joined", {{"player", g.myPlayer}});
        return;
    }
    case Spawn:
        if (g.role == Role::Client) applySpawn(world, r);
        return;
    case Despawn: {
        uint32_t id = r.get<uint32_t>();
        if (g.role != Role::Client || !r.ok) return;
        if (flecs::entity e = entityOf(world, id); e && e.has<NetSpawned>() && std::string(e.name().c_str()) != g.myPlayer) e.destruct();
        forgetEnt(id);
        return;
    }
    case State:
        readStates(r, in.from);
        return;
    case Enter: {
        uint32_t who = r.get<uint32_t>(), car = r.get<uint32_t>();
        int seat = r.get<int8_t>();
        if (!r.ok) return;
        auto it = g.ents.find(who);
        if (it == g.ents.end() || (g.role == Role::Host && it->second.owner != in.from)) return;
        flecs::entity c = entityOf(world, who), v = entityOf(world, car);
        if (!c || !v) return;
        if (const Driving* d = c.try_get<Driving>(); d && d->vehicle == v.id() && d->seat == seat) return;
        if (c.has<Driving>()) vehicles::exit(world, physics, c.id());
        if (std::string err = vehicles::enter(world, physics, c.id(), v.id(), seat); !err.empty())
            log::warn("net", "{} can't sit in {} (seat {}): {}", c.name().c_str(), v.name().c_str(), seat, err);
        it->second.car = car;
        it->second.seat = seat;
        if (g.role == Role::Host) {
            Writer w;
            w.put(Enter);
            w.put(who);
            w.put(car);
            w.put((int8_t)seat);
            broadcast(w, in.from);
        }
        return;
    }
    case Exit: {
        uint32_t who = r.get<uint32_t>();
        if (!r.ok) return;
        auto it = g.ents.find(who);
        if (it == g.ents.end() || (g.role == Role::Host && it->second.owner != in.from)) return;
        flecs::entity c = entityOf(world, who);
        if (c && c.has<Driving>()) vehicles::exit(world, physics, c.id());
        it->second.car = 0;
        it->second.seat = -1;
        if (g.role == Role::Host) {
            Writer w;
            w.put(Exit);
            w.put(who);
            broadcast(w, in.from);
        }
        return;
    }
    case Owner: { // client
        uint32_t id = r.get<uint32_t>();
        uint8_t o = r.get<uint8_t>();
        auto it = g.ents.find(id);
        if (!r.ok || it == g.ents.end()) return;
        Ent& en = it->second;
        en.owner = o;
        en.pendingOwn = false;
        en.buf.clear();
        setRemote(flecs::entity(world.ecs(), en.entity), o != g.myId);
        return;
    }
    case Env: {
        json j = json::parse(r.str(), nullptr, false);
        if (r.ok && !j.is_discarded() && g.role == Role::Client) applyEnv(world.env, j);
        return;
    }
    case Damage: {
        uint32_t target = r.get<uint32_t>(), by = r.get<uint32_t>();
        combat::DamageInfo info;
        info.amount = r.get<float>();
        info.impulse = r.get<float>();
        info.dir = r.vec();
        info.cause = r.str();
        info.weapon = r.str();
        info.part = r.str();
        if (!r.ok) return;
        flecs::entity t = entityOf(world, target), b = entityOf(world, by);
        info.by = b ? b.id() : 0;
        if (t) combat::damage(world, physics, t, info); // ours: applies; the host relays to another owner
        return;
    }
    case Bye: {
        g.error = r.str();
        log::warn("net", "the host refused: {}", g.error);
        emit("error", {{"message", g.error}});
        return;
    }
    default:
        return;
    }
}

// Damage to a remote entity: to its owner.
void forwardDamage(flecs::entity target, const combat::DamageInfo& info) {
    Ent* en = entOf(target.id());
    if (!en) return;
    Writer w;
    w.put(Damage);
    w.put(en->id);
    w.put(netIdOf(info.by));
    w.put(info.amount);
    w.put(info.impulse);
    w.vec(info.dir);
    w.str(info.cause);
    w.str(info.weapon);
    w.str(info.part);
    if (g.role == Role::Client) toHost(w, true);
    else if (Peer* p = peerById(en->owner)) sendTo(p->peer, w, true);
}

void endSession(World& world, bool resetClient) {
    bool wasClient = g.role == Role::Client && g.connected; // (a join that never got in changed nothing)
    combat::setRemoteDamage(nullptr);
    std::vector<flecs::entity> net;
    world.ecs().query_builder<>().with<NetSpawned>().build().each([&](flecs::entity e) { net.push_back(e); });
    for (flecs::entity e : net)
        if (e.is_alive()) e.destruct();
    std::vector<flecs::entity> remote;
    world.ecs().query_builder<>().with<Remote>().build().each([&](flecs::entity e) { remote.push_back(e); });
    for (flecs::entity e : remote) e.remove<Remote>();
    if (g.host) enet_host_destroy(g.host);
    Hooks hooks = g.hooks;
    bool up = g.enetUp;
    std::string error = g.error; // (why it ended stays readable in net.state() and status)
    g = G{};
    g.hooks = hooks;
    g.enetUp = up;
    g.error = error;
    world.netClient = false;
    if (wasClient && resetClient && g.hooks.resetWorld) g.hooks.resetWorld(); // back to the offline world
}

void pump(World& world, Physics& physics) {
    if (!g.host) return;
    ENetEvent ev;
    while (g.host && enet_host_service(g.host, &ev, 0) > 0) {
        switch (ev.type) {
        case ENET_EVENT_TYPE_CONNECT:
            if (g.role == Role::Host) {
                Peer p;
                p.peer = ev.peer;
                p.id = 1; // the lowest free id: a client that rejoins is player_2 again
                while (peerById(p.id)) ++p.id;
                ev.peer->data = (void*)(uintptr_t)p.id;
                g.peers.push_back(p);
            } else {
                Writer w;
                w.put(Hello);
                w.put(kProtocol);
                toHost(w, true);
            }
            break;
        case ENET_EVENT_TYPE_RECEIVE: {
            Incoming in;
            in.from = (uint8_t)(uintptr_t)ev.peer->data;
            in.data.assign(ev.packet->data, ev.packet->data + ev.packet->dataLength);
            enet_packet_destroy(ev.packet);
            if (g.resetPending || !g.inbox.empty()) g.inbox.push_back(std::move(in));
            else handle(world, physics, in);
            break;
        }
        case ENET_EVENT_TYPE_DISCONNECT:
            if (g.role == Role::Host) {
                uint8_t id = (uint8_t)(uintptr_t)ev.peer->data;
                Peer* p = peerById(id);
                std::string who = p ? p->player : "";
                if (p && !p->player.empty())
                    if (flecs::entity e = world.find(p->player); e && e.has<NetSpawned>()) {
                        if (e.has<Driving>()) vehicles::exit(world, physics, e.id());
                        e.destruct();
                    }
                std::erase_if(g.peers, [&](const Peer& q) { return q.id == id; });
                log::info("net", "{} left", who.empty() ? "a client" : who);
                emit("left", {{"player", who}});
            } else {
                std::string why = g.connected ? "the host closed the session or stopped answering"
                                              : "no host answered at that address (hint: is it hosting? same port?)";
                log::warn("net", "disconnected: {}", why);
                g.error = why;
                World& w = world;
                emit("disconnected", {{"reason", why}});
                endSession(w, true);
                return;
            }
            break;
        default:
            break;
        }
    }
}

bool initEnet() {
    if (g.enetUp) return true;
    if (enet_initialize() != 0) return false;
    g.enetUp = true;
    return true;
}

} // namespace

void setHooks(Hooks hooks) { g.hooks = std::move(hooks); }

std::string host(World& world, uint16_t port, int maxClients) {
    if (g.role != Role::Offline) return "already in a session (net.leave() first)";
    if (!initEnet()) return "couldn't start networking";
    g.error.clear();
    ENetAddress addr{};
    addr.host = ENET_HOST_ANY;
    addr.port = port;
    g.host = enet_host_create(&addr, (size_t)maxClients, 2, 0, 0);
    if (!g.host) return std::format("couldn't listen on UDP port {} (hint: another program, or another engine, uses it)", port);
    g.role = Role::Host;
    g.world = &world;
    g.myId = 0;
    g.myPlayer = "player";
    world.ecs().each([&](flecs::entity e, const Character& c) {
        if (c.player && e.name()) g.myPlayer = e.name().c_str();
    });
    combat::setRemoteDamage(forwardDamage);
    log::info("net", "hosting on UDP port {}", port);
    return "";
}

std::string join(World& world, const std::string& address, uint16_t port) {
    if (g.role != Role::Offline) return "already in a session (net.leave() first)";
    if (!initEnet()) return "couldn't start networking";
    g.error.clear();
    g.host = enet_host_create(nullptr, 1, 2, 0, 0);
    if (!g.host) return "couldn't open a UDP socket";
    ENetAddress addr{};
    if (enet_address_set_host(&addr, address.c_str()) != 0) {
        enet_host_destroy(g.host);
        g.host = nullptr;
        return std::format("can't resolve '{}' (hint: an IP address like 192.168.1.20, or a host name)", address);
    }
    addr.port = port;
    g.server = enet_host_connect(g.host, &addr, 2, 0);
    if (!g.server) {
        enet_host_destroy(g.host);
        g.host = nullptr;
        return "couldn't start connecting";
    }
    enet_peer_timeout(g.server, 0, 3000, 10000);
    g.role = Role::Client;
    g.world = &world;
    combat::setRemoteDamage(forwardDamage);
    log::info("net", "joining {}:{}", address, port);
    return "";
}

void leave(World& world) {
    if (g.role == Role::Offline) return;
    if (g.role == Role::Client && g.server) enet_peer_disconnect_now(g.server, 0);
    for (Peer& p : g.peers) enet_peer_disconnect_now(p.peer, 0);
    if (g.host) enet_host_flush(g.host);
    log::info("net", "left the session");
    endSession(world, true);
}

void beforeSimulate(World& world, Physics& physics, float dt) {
    if (g.role == Role::Offline) return;
    Timer timer;
    g.time += dt;
    g.physics = &physics;
    pump(world, physics);
    if (g.role == Role::Offline) return;
    if (!g.resetPending && !g.inbox.empty()) {
        std::vector<Incoming> held = std::move(g.inbox);
        g.inbox.clear();
        for (const Incoming& in : held) handle(world, physics, in);
    }
    placeRemote(world, physics);
}

void afterSimulate(World& world, Physics& physics, float dt) {
    if (g.role == Role::Offline || g.resetPending) return;
    struct Done {
        ~Done() { g.ms = g.ms * 0.9f + g.frameMs * 0.1f, g.frameMs = 0; }
    } done;
    Timer timer;
    if (g.role == Role::Host) {
        for (Peer& p : g.peers) // a reset took a client's character: make it again
            if (p.welcomed && !world.find(p.player)) spawnPlayer(world, p);
        scanEntities(world);
        updateOwners(world, physics);
    }
    if (g.role == Role::Host || g.connected) noticeSeats(world);
    g.sendAcc += dt;
    if (g.sendAcc >= kSendInterval) {
        g.sendAcc = 0;
        if (g.role == Role::Host) {
            for (Peer& p : g.peers) {
                if (!p.welcomed) continue;
                flecs::entity pe = world.find(p.player);
                float3 at = pe ? pe.get<Transform>().pos : float3{};
                sendStates(world, physics, p.peer, [&](const Ent& en, flecs::entity e) {
                    if (en.owner == p.id) return false; // its own
                    float3 d = e.get<Transform>().pos - at;
                    return std::sqrt(d.x * d.x + d.z * d.z) < kInterest;
                });
            }
        } else if (g.connected) {
            sendStates(world, physics, g.server, [](const Ent& en, flecs::entity) { return mine(en); });
        }
    }
    if (g.role == Role::Host && (g.envAcc += dt) >= kEnvInterval) {
        g.envAcc = 0;
        Writer w;
        w.put(Env);
        w.str(getEnv(world.env).dump());
        broadcast(w);
    }
    if ((g.rateAcc += dt) >= 1.f && g.host) {
        g.kbOut = (g.host->totalSentData - g.lastSent) / 1024.f / g.rateAcc;
        g.kbIn = (g.host->totalReceivedData - g.lastRecv) / 1024.f / g.rateAcc;
        g.lastSent = g.host->totalSentData;
        g.lastRecv = g.host->totalReceivedData;
        g.rateAcc = 0;
    }
    if (g.host) enet_host_flush(g.host);
}

void service(World& world, Physics& physics) {
    if (g.role == Role::Offline) return;
    pump(world, physics);
    if (g.host) enet_host_flush(g.host);
}

void worldReset() { g.resetPending = false; }

void shutdown() {
    g.hooks = {}; // (the engine is going: no reset, no script events)
    if (g.role != Role::Offline && g.world) leave(*g.world);
    if (g.enetUp) enet_deinitialize();
    g.enetUp = false;
}

Role role() { return g.role; }
const std::string& localPlayer() {
    static const std::string kPlayer = "player";
    return g.role == Role::Client && !g.haveSelf ? kPlayer : g.role == Role::Offline ? kPlayer : g.myPlayer;
}

json state() {
    json j;
    j["role"] = g.role == Role::Host ? "host" : g.role == Role::Client ? (g.connected ? "client" : "joining") : "offline";
    j["player"] = localPlayer();
    json peers = json::array();
    if (g.role == Role::Host)
        for (const Peer& p : g.peers) peers.push_back({{"player", p.player}, {"rtt", p.peer->roundTripTime}});
    else if (g.server && g.connected)
        peers.push_back({{"player", "host"}, {"rtt", g.server->roundTripTime}});
    j["peers"] = peers;
    j["replicated"] = g.ents.size();
    j["kb_in"] = std::round(g.kbIn * 10) / 10;
    j["kb_out"] = std::round(g.kbOut * 10) / 10;
    if (!g.error.empty()) j["error"] = g.error;
    return j;
}

std::string status() {
    if (g.role == Role::Offline) return g.error.empty() ? "" : "net offline | last error: " + g.error + "\n";
    size_t owned = 0;
    for (auto& [_, en] : g.ents) owned += mine(en);
    std::string who;
    if (g.role == Role::Host) {
        for (const Peer& p : g.peers)
            who += std::format("{}{} ({} ms)", who.empty() ? "" : ", ", p.player.empty() ? "joining" : p.player,
                               p.peer->roundTripTime);
        if (who.empty()) who = "no one yet";
    } else {
        who = g.connected ? std::format("as {} (host {} ms)", g.myPlayer, g.server ? g.server->roundTripTime : 0)
                          : "joining...";
    }
    return std::format("net {} | {} | {} replicated, {} owned here | {:.1f} KB/s out, {:.1f} KB/s in, {:.2f} ms\n",
                       g.role == Role::Host ? "host" : "client", who, g.ents.size(), owned, g.kbOut, g.kbIn, g.ms);
}

} // namespace kairn::net
