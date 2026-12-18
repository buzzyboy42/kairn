// AI traffic (the `traffic` prop).
//
// Lane graph: built from the scene's roads whenever they change. Each road's centre line (the curve its mesh
// follows) is split where another road ends on it, which makes a junction; road ends that touch nothing are dead
// ends. Every piece between two nodes carries two lanes, one per direction, driving on the right, half a road
// half-width from the centre and trimmed back from junctions. Cars cross a junction along a curve from the lane
// they arrive on to the one they picked: anything but straight back, and not into a dead end they would reach in
// view (most scene road networks are trees: every route ends at one); if there is no other way, they turn around
// at the end with a three-point turn, one car at a time.
//
// Drivers: pure pursuit steering toward a point ahead on their path; speed from the cruise speed, curves ahead,
// anything in front of them (cars, people, the player) and junctions. At a junction a car on the narrower road
// stops at the line first; then a car goes only when it can reserve the junction (one car in it at a time). Two
// cars stopped nose to nose: the older one creeps past. Stuck against something: back out. The simulation does
// the rest: the AI only sets throttle, brake and steering, like a player would. Each car says what it is doing
// (vehicle.state(name).ai), e.g. "stopped behind player (2 m ahead)".
#include "vehicle/vehicles.h"

#include "core/log.h"
#include "physics/physics.h"
#include "terrain/roads.h"
#include "terrain/terrain.h"
#include "world/props.h"
#include "world/world.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <queue>
#include <random>
#include <unordered_map>
#include <unordered_set>

namespace kairn::vehicles {
namespace {
using json = nlohmann::json;

constexpr float kSpawnMin = 50.f, kSpawnMinFirst = 20.f, kSpawnMax = 170.f; // spawn this far from the focus
constexpr float kDespawn = 260.f;  // beyond this a car becomes virtual (no entity)
constexpr float kForget = 520.f;   // virtual cars this far away are forgotten
constexpr float kFullHysteresis = 10.f;
constexpr float kCarGap = 22.f;     // no spawning this close to another car
constexpr float kWheelbase = 2.64f; // for pure pursuit
constexpr float kMaxSteerDeg = 35.f;

struct Lane {
    std::vector<float2> pts;
    int from = -1, to = -1; // nodes
    int edge = -1;
    float width = 7;        // the road's
    std::string road;       // its name
};
struct Node {
    float2 pos;
    std::vector<int> out, in;
    float maxWidth = 0;
    bool junction = false;  // three or more lane ends meet (else a dead end or a bend)
    uint64_t reservedBy = 0;
    float radius = 6;
};
struct Graph {
    std::vector<Lane> lanes;
    std::vector<Node> nodes;
    std::vector<RoadDesc> roads; // what it was built from
    float km = 0;
};

struct Car {
    uint64_t area = 0;
    std::vector<float2> path;
    std::vector<int> lane; // per path point: lane index, or -1 inside a junction
    std::vector<int> node; // per path point: the junction node being crossed (-1 on a lane)
    size_t idx = 0;        // nearest path point
    float cruise = 12;
    float stoppedFor = 0;  // seconds standing at the current stop line
    float waitFor = 0;     // seconds waiting for a junction
    int holding = -1;      // reserved node
    float stuckFor = 0, upsideDown = 0;
    bool waiting = false;
    std::string reason;    // why it is going slower than cruise (vehicle.state(...).ai)
    uint64_t blocker = 0;  // what it is stopped behind
    float blockedFor = 0;
    uint64_t ignore = 0;   // a deadlock partner it goes ahead of
    float ignoreFor = 0;
    float reverseFor = 0;  // backing out after getting stuck
    int reversals = 0;     // in a row, without getting going
    int turnStage = 0;     // turning around at a dead end: 1 forward on left lock, 2 back on right lock
    float turnTime = 0;
    size_t turnMarker = 0; // path index of the dead end marker
    float2 turnDir, turnCenter;
    float turnHalf = 3;
    float4 paint{0.8f, 0.8f, 0.8f, 1};
    // Simplified (far): no physics vehicle; it slides along its path at simSpeed (g_rideY above the ground).
    float simSpeed = 0;
};

// A virtual car: no entity, out of sight; it keeps driving its path and becomes an entity again when it comes near.
struct Virt {
    Car car;
    float2 pos, dir;
    std::string name;
};

struct Area {
    uint32_t revision = 0;
    std::vector<uint64_t> members;
    std::vector<Virt> virt;
    uint32_t next = 0;
    bool filled = false;
};

Graph g_graph;
std::unordered_map<uint64_t, Car> g_cars;
std::unordered_map<uint64_t, Area> g_areas;
TrafficStats g_stats;
std::mt19937 g_rng(4242);
std::unordered_set<std::string> g_warned; // "road/entity" pairs already reported
float2 g_focus;                           // the streaming focus this frame (route choice)

// A lane into a dead end the car would reach in view: it would have to turn around there. Routes avoid these when
// they can (and cars aren't spawned on them); roads whose end is out past the despawn range are fine, cars are
// recycled before they get there.
bool nearDeadEnd(int lane);
float frand() { return std::uniform_real_distribution<float>(0.f, 1.f)(g_rng); }

float2 xz(float3 v) { return {v.x, v.z}; }
float len(float2 v) { return std::sqrt(v.x * v.x + v.y * v.y); }
float2 norm(float2 v) {
    float l = len(v);
    return l > 1e-6f ? v * (1.f / l) : float2{0, -1};
}
float dot2(float2 a, float2 b) { return a.x * b.x + a.y * b.y; }

// ---- lane graph ----

struct Split {
    float s;  // distance along the road
    int node;
};

void buildGraph(const std::vector<RoadDesc>& roads) {
    Graph gr;
    gr.roads = roads;
    struct Line {
        std::vector<float2> p;
        std::vector<float> s;
        float width;
        std::string name;
    };
    std::vector<Line> lines;
    for (const RoadDesc& r : roads) {
        Line l{roadCenterline(r), {}, r.width, r.name};
        if (l.p.size() < 2) continue;
        l.s.push_back(0);
        for (size_t i = 1; i < l.p.size(); ++i) l.s.push_back(l.s.back() + len(l.p[i] - l.p[i - 1]));
        lines.push_back(std::move(l));
    }
    auto nodeAt = [&](float2 p, float width) {
        for (size_t i = 0; i < gr.nodes.size(); ++i)
            if (len(gr.nodes[i].pos - p) < 8.f) {
                gr.nodes[i].maxWidth = std::max(gr.nodes[i].maxWidth, width);
                return (int)i;
            }
        Node n;
        n.pos = p;
        n.maxWidth = width;
        gr.nodes.push_back(n);
        return (int)gr.nodes.size() - 1;
    };
    std::vector<std::vector<Split>> splits(lines.size());
    // Road ends: on another road (a junction there), or a node of their own.
    for (size_t a = 0; a < lines.size(); ++a)
        for (int end = 0; end < 2; ++end) {
            float2 q = end ? lines[a].p.back() : lines[a].p.front();
            float best = 1e9f, bestS = 0;
            int bestLine = -1;
            for (size_t b = 0; b < lines.size(); ++b) {
                if (b == a) continue;
                const Line& L = lines[b];
                for (size_t i = 0; i + 1 < L.p.size(); ++i) {
                    float2 ab = L.p[i + 1] - L.p[i];
                    float l2 = dot2(ab, ab);
                    float t = l2 > 0 ? std::clamp(dot2(q - L.p[i], ab) / l2, 0.f, 1.f) : 0.f;
                    float d = len(q - (L.p[i] + ab * t));
                    if (d < best) best = d, bestS = L.s[i] + std::sqrt(l2) * t, bestLine = (int)b;
                }
            }
            int node;
            if (bestLine >= 0 && best < lines[bestLine].width * 0.5f + 3.f) {
                const Line& L = lines[bestLine];
                // the point on the other road at bestS
                size_t i = std::upper_bound(L.s.begin(), L.s.end(), bestS) - L.s.begin();
                i = std::clamp<size_t>(i, 1, L.p.size() - 1);
                float t = (bestS - L.s[i - 1]) / std::max(1e-4f, L.s[i] - L.s[i - 1]);
                float2 at = L.p[i - 1] + (L.p[i] - L.p[i - 1]) * t;
                node = nodeAt(at, std::max(L.width, lines[a].width));
                gr.nodes[node].maxWidth = std::max(gr.nodes[node].maxWidth, L.width);
                if (bestS > 1.f && bestS < L.s.back() - 1.f) splits[bestLine].push_back({bestS, node});
            } else {
                node = nodeAt(q, lines[a].width);
            }
            splits[a].push_back({end ? lines[a].s.back() : 0.f, node});
        }
    // Edges between consecutive splits; two lanes each.
    int edges = 0;
    for (size_t a = 0; a < lines.size(); ++a) {
        auto& sp = splits[a];
        std::sort(sp.begin(), sp.end(), [](const Split& x, const Split& y) { return x.s < y.s; });
        const Line& L = lines[a];
        for (size_t k = 0; k + 1 < sp.size(); ++k) {
            float s0 = sp[k].s, s1 = sp[k + 1].s;
            if (s1 - s0 < 4.f || sp[k].node == sp[k + 1].node) continue;
            std::vector<float2> center;
            auto at = [&](float s) {
                size_t i = std::upper_bound(L.s.begin(), L.s.end(), s) - L.s.begin();
                i = std::clamp<size_t>(i, 1, L.p.size() - 1);
                float t = std::clamp((s - L.s[i - 1]) / std::max(1e-4f, L.s[i] - L.s[i - 1]), 0.f, 1.f);
                return L.p[i - 1] + (L.p[i] - L.p[i - 1]) * t;
            };
            for (float s = s0; s < s1; s += 2.f) center.push_back(at(s));
            center.push_back(at(s1));
            int edge = edges++;
            for (int dir = 0; dir < 2; ++dir) {
                std::vector<float2> c = center;
                if (dir) std::reverse(c.begin(), c.end());
                Lane lane;
                lane.edge = edge;
                lane.width = L.width;
                lane.road = L.name;
                lane.from = dir ? sp[k + 1].node : sp[k].node;
                lane.to = dir ? sp[k].node : sp[k + 1].node;
                float off = L.width * 0.25f;
                for (size_t i = 0; i < c.size(); ++i) {
                    float2 d = norm(c[std::min(i + 1, c.size() - 1)] - c[i ? i - 1 : 0]);
                    lane.pts.push_back(c[i] + float2{-d.y, d.x} * off); // right of the direction of travel
                }
                gr.lanes.push_back(std::move(lane));
            }
            gr.km += (s1 - s0) / 1000.f;
        }
    }
    for (size_t i = 0; i < gr.lanes.size(); ++i) {
        gr.nodes[gr.lanes[i].from].out.push_back((int)i);
        gr.nodes[gr.lanes[i].to].in.push_back((int)i);
    }
    for (Node& n : gr.nodes) {
        n.junction = n.out.size() >= 3;
        n.radius = n.junction ? n.maxWidth * 0.5f + 4.f : n.out.size() == 1 ? 8.f : 3.f; // dead ends: room to turn
    }
    // Trim lanes back from their nodes so the crossing curves have room.
    for (Lane& l : gr.lanes) {
        auto trim = [&](float r, bool front) {
            const Node& n = gr.nodes[front ? l.from : l.to];
            while (l.pts.size() > 3 && len((front ? l.pts.front() : l.pts.back()) - n.pos) < r)
                front ? (void)l.pts.erase(l.pts.begin()) : l.pts.pop_back();
        };
        trim(gr.nodes[l.from].radius, true);
        trim(gr.nodes[l.to].radius, false);
    }
    uint32_t junctions = 0;
    for (const Node& n : gr.nodes) junctions += n.junction;
    log::info("traffic", "lane graph: {} lanes, {} junctions, {:.1f} km of road", gr.lanes.size(), junctions, gr.km);
    g_graph = std::move(gr);
}

// ---- routes ----

void appendLane(Car& c, int lane) {
    for (float2 p : g_graph.lanes[lane].pts) {
        c.path.push_back(p);
        c.lane.push_back(lane);
        c.node.push_back(-1);
    }
}

// Extend the path past the end of its last lane: a curve across the node into a random next lane.
void extend(Car& c) {
    int last = c.lane.back();
    if (last < 0) return;
    const Lane& in = g_graph.lanes[last];
    const Node& n = g_graph.nodes[in.to];
    std::vector<int> options, open;
    for (int o : n.out)
        if (g_graph.lanes[o].edge != in.edge) options.push_back(o);
    for (int o : options)
        if (!nearDeadEnd(o)) open.push_back(o);
    if (!open.empty()) options = std::move(open);
    if (options.empty()) // dead end: turn around
        for (int o : n.out) options.push_back(o);
    if (options.empty()) return;
    int next = options[g_rng() % options.size()];
    const Lane& out = g_graph.lanes[next];
    float2 a = in.pts.back(), b = out.pts.front();
    float2 da = norm(in.pts.back() - in.pts[in.pts.size() - 2]), db = norm(out.pts[1] - out.pts.front());
    // Bezier through a control point where the two lane directions meet (or ahead of the dead end).
    float2 ctrl = (a + da * len(b - a) * 0.5f + b - db * len(b - a) * 0.5f) * 0.5f;
    auto push = [&](float2 p) {
        c.path.push_back(p);
        c.lane.push_back(-1);
        c.node.push_back(in.to);
    };
    if (out.edge == in.edge) {
        // A dead end: one marker point where the lane stops; the car turns around on the road there (a three-point
        // turn, in drive()) and goes on along the way back.
        push(a);
    } else {
        int steps = std::max(2, (int)(len(b - a) / 2.f) + 2);
        for (int i = 1; i < steps; ++i) {
            float t = (float)i / steps;
            push(a * ((1 - t) * (1 - t)) + ctrl * (2 * (1 - t) * t) + b * (t * t));
        }
    }
    appendLane(c, next);
}

bool nearDeadEnd(int lane) {
    const Node& n = g_graph.nodes[g_graph.lanes[lane].to];
    return n.out.size() == 1 && len(n.pos - g_focus) < kDespawn - 20.f;
}

// Drop what is behind the car, keep 60+ m ahead.
void maintainPath(Car& c) {
    if (c.idx > 40) {
        c.path.erase(c.path.begin(), c.path.begin() + 30);
        c.lane.erase(c.lane.begin(), c.lane.begin() + 30);
        c.node.erase(c.node.begin(), c.node.begin() + 30);
        c.idx -= 30;
    }
    while (c.path.size() - c.idx < 40 && c.lane.back() >= 0) {
        size_t before = c.path.size();
        extend(c);
        if (c.path.size() == before) break;
    }
}

// ---- spawning ----

float groundAt(const World& world, float2 p) {
    return world.terrain && world.terrain->contains(p.x, p.y) ? world.terrain->heightAt(p.x, p.y) : 0.f;
}

// The car entity at p facing d; Simplified (no physics vehicle) if `simple`.
uint64_t carEntity(World& world, const std::string& name, const Traffic& tr, float2 p, float2 d, float4 c, bool simple,
                   float rideY) {
    flecs::entity e = world.spawn(name);
    if (simple) e.add<Simplified>(); // before the vehicle prop: physics never makes it a vehicle
    json props = {{"model", tr.model},
                  {"pos", {p.x, groundAt(world, p) + (simple ? rideY : 0.15f), p.y}},
                  {"rot", {0, std::atan2(-d.x, -d.y) * 57.29578f, 0}},
                  {"vehicle", true},
                  {"material", {{"color", {c.x, c.y, c.z, 1}}}}};
    if (std::string err = applyProps(world, e, props); !err.empty()) {
        e.destruct();
        log::warn("traffic", "can't spawn a car: {} (hint: check the traffic prop's model)", err);
        return 0;
    }
    return e.id();
}

float g_rideY = 0.03f; // a settled physics car's height above the ground (measured as full cars turn simplified)

uint64_t spawnCar(World& world, const std::string& name, const Traffic& tr, int lane, size_t i, bool simple) {
    const Lane& l = g_graph.lanes[lane];
    float2 p = l.pts[i], d = norm(l.pts[std::min(i + 1, l.pts.size() - 1)] - l.pts[i ? i - 1 : 0]);
    static const float4 kPaint[] = {{0.85f, 0.85f, 0.85f, 1}, {0.5f, 0.52f, 0.55f, 1}, {0.08f, 0.08f, 0.09f, 1},
                                    {0.6f, 0.06f, 0.05f, 1},  {0.08f, 0.18f, 0.45f, 1}, {0.1f, 0.28f, 0.16f, 1},
                                    {0.75f, 0.68f, 0.5f, 1},  {0.9f, 0.55f, 0.1f, 1}};
    float4 c = kPaint[g_rng() % std::size(kPaint)];
    uint64_t id = carEntity(world, name, tr, p, d, c, simple, g_rideY);
    if (!id) return 0;
    Car car;
    car.paint = c;
    car.cruise = tr.speed * (0.85f + 0.3f * frand());
    for (size_t k = i; k < l.pts.size(); ++k) {
        car.path.push_back(l.pts[k]);
        car.lane.push_back(lane);
        car.node.push_back(-1);
    }
    maintainPath(car);
    g_cars[id] = std::move(car);
    return id;
}

// Move `dist` metres along the car's path from pos (heading dir): pos and dir follow it, c.idx is the last point
// passed. Used by simplified and virtual cars.
void advance(Car& c, float2& pos, float2& dir, float dist) {
    if (c.path.empty()) return;
    size_t k = std::min(c.idx, c.path.size() - 1);
    if (dot2(c.path[k] - pos, dir) <= 0.05f) ++k;
    for (int guard = 0; guard < 64; ++guard) {
        if (k >= c.path.size()) {
            c.idx = c.path.size() - 1;
            maintainPath(c);
            k = c.idx + 1;
            if (k >= c.path.size()) break; // the path ends (nothing beyond a dead end)
        }
        float2 r = c.path[k] - pos;
        float d = len(r);
        if (d > 0.05f) dir = r * (1.f / d);
        if (d >= dist) {
            if (d > 1e-4f) pos = pos + r * (dist / d);
            break;
        }
        pos = c.path[k];
        dist -= d;
        ++k;
    }
    c.idx = k ? k - 1 : 0;
    maintainPath(c);
}

// ---- driving ----

struct Obstacle {
    float2 pos;
    float radius; // along the path: how far its front or back reaches
    float half;   // across the path: half its width
    uint64_t id;
};

float segDist(float2 p, float2 a, float2 b) {
    float2 ab = b - a;
    float l2 = dot2(ab, ab);
    float t = l2 > 0 ? std::clamp(dot2(p - a, ab) / l2, 0.f, 1.f) : 0.f;
    return len(p - (a + ab * t));
}

void release(Car& c) {
    if (c.holding >= 0 && c.holding < (int)g_graph.nodes.size()) {
        Node& n = g_graph.nodes[c.holding];
        if (n.reservedBy) n.reservedBy = 0;
    }
    c.holding = -1;
}

void drive(World& world, Physics& physics, uint64_t id, Car& c, const std::vector<Obstacle>& obstacles, float dt) {
    flecs::entity e(world.ecs(), id);
    const Transform& t = e.get<Transform>();
    float2 pos = xz(t.pos);
    float2 fwd = norm(xz(t.rot.rotate({0, 0, -1}))), right{-fwd.y, fwd.x};
    bool simple = e.has<Simplified>();
    float speed = simple ? c.simSpeed : physics.vehicle(id).speed;
    if (simple && c.turnStage) { // it was turning around: the path takes it on (a far car just slides round)
        c.turnStage = 0;
        c.idx = std::min(c.turnMarker + 1, c.path.size() - 1);
    }
    if (simple) c.reverseFor = 0;

    // Nearest path point (searching forward).
    size_t best = c.idx;
    float bd = 1e9f;
    for (size_t i = c.idx; i < std::min(c.path.size(), c.idx + 12); ++i)
        if (float d = len(c.path[i] - pos); d < bd) bd = d, best = i;
    c.idx = best;
    maintainPath(c);

    // Release a junction once past it.
    if (c.holding >= 0) {
        const Node& n = g_graph.nodes[c.holding];
        bool inside = false;
        for (size_t i = c.idx; i < std::min(c.path.size(), c.idx + 3); ++i) inside |= c.node[i] == c.holding;
        if (!inside && !c.turnStage && len(pos - n.pos) > n.radius + 2.f) release(c);
    }

    // A dead end ahead: turn around on the road (three-point turn), then follow the path back.
    if (!c.turnStage && !simple)
        for (size_t i = c.idx; i < std::min(c.path.size(), c.idx + 3); ++i)
            if (c.lane[i] < 0 && c.node[i] >= 0 && g_graph.nodes[c.node[i]].out.size() == 1 && i > 0 &&
                len(c.path[i] - pos) < 2.5f) {
                const Node& n = g_graph.nodes[c.node[i]];
                c.turnStage = 1;
                c.turnTime = 0;
                c.turnMarker = i;
                c.turnDir = norm(c.path[i - 1] - c.path[i]);
                c.turnCenter = n.pos;
                c.turnHalf = c.lane[i - 1] >= 0 ? g_graph.lanes[c.lane[i - 1]].width * 0.5f : 3.f;
            }
    if (c.turnStage) {
        float2 left{-c.turnDir.y, c.turnDir.x}; // left of the way in = right of the way back
        float heading = std::acos(std::clamp(dot2(fwd, c.turnDir), -1.f, 1.f));
        c.turnTime += dt;
        VehicleControl ctl;
        if (heading < 0.35f) { // facing back (within 20 degrees): carry on along the path
            c.turnStage = 0;
            c.idx = std::min(c.turnMarker + 1, c.path.size() - 1);
        } else {
            float latFront = dot2(pos + fwd * 2.f - c.turnCenter, left);
            float latRear = dot2(pos - fwd * 2.f - c.turnCenter, left);
            float edge = c.turnHalf - 0.8f;
            // something right where it is heading (another car, a person): change direction early
            float2 probe = pos + fwd * ((c.turnStage == 1 ? 1.f : -1.f) * 2.8f);
            bool blocked = false;
            for (const Obstacle& o : obstacles)
                if (o.id != id && len(o.pos - probe) < o.half + 1.2f) blocked = true;
            blocked = blocked && c.turnTime > 0.8f;
            if (c.turnTime > 1.5f && std::abs(speed) < 0.15f) blocked = true; // against a bank or kerb: no progress
            if (c.turnStage == 1 && (latFront > edge || c.turnTime > 6.f || blocked)) c.turnStage = 2, c.turnTime = 0;
            else if (c.turnStage == 2 && (latRear < -edge || c.turnTime > 6.f || blocked)) c.turnStage = 1, c.turnTime = 0;
            float dir = c.turnStage == 1 ? 1.f : -1.f;
            // the "left" of the way in: in the car's frame, steer toward it going forward, away from it reversing
            ctl.steer = -dir;
            if (speed * dir < -0.3f) ctl.brake = 1; // still rolling the other way
            else ctl.throttle = dir * std::clamp((2.f - std::abs(speed)) * 0.5f, 0.1f, 0.5f);
            c.reason = "turning around (dead end)";
            c.waiting = false;
            c.stuckFor = 0;
            physics.drive(id, ctl);
            return;
        }
    }

    // Steering: pure pursuit.
    float look = std::clamp(std::abs(speed) * 0.9f, 5.f, 14.f);
    float2 target = c.path.back();
    float acc = 0;
    for (size_t i = c.idx; i + 1 < c.path.size(); ++i) {
        acc += len(c.path[i + 1] - c.path[i]);
        if (acc >= look) {
            target = c.path[i + 1];
            break;
        }
    }
    float2 rel = target - pos;
    float lx = dot2(rel, right), lz = std::max(0.5f, dot2(rel, fwd));
    float L2 = lx * lx + lz * lz;
    float steerRad = std::atan2(2.f * kWheelbase * lx, L2);
    float steer = std::clamp(steerRad / (kMaxSteerDeg * 0.0174533f), -1.f, 1.f);

    // Speed: cruise, curves, junctions, what is ahead. Each limit that wins names itself in c.reason.
    float want = c.cruise;
    std::string reason = "cruising";
    auto limit = [&](float v, auto&& why) {
        if (v < want) want = v, reason = why();
    };
    {
        float2 d0 = norm(c.path[std::min(c.idx + 2, c.path.size() - 1)] - c.path[c.idx]);
        float dist = 0;
        for (size_t i = c.idx + 2; i + 1 < c.path.size() && dist < 40.f; ++i) {
            dist += len(c.path[i + 1] - c.path[i]);
            float ang = std::acos(std::clamp(dot2(d0, norm(c.path[i + 1] - c.path[i])), -1.f, 1.f));
            float radius = std::max(dist, 4.f) / std::max(ang, 0.01f);
            float v = std::sqrt(3.0f * radius) + dist * 0.25f; // ~3 m/s² sideways, and time to brake for it
            limit(std::max(3.f, v), [] { return std::string("slowing for a bend"); });
        }
    }
    c.waiting = false;
    // The next junction on the path.
    float distToJunction = 0;
    int jn = -1;
    size_t jIdx = 0;
    for (size_t i = c.idx; i + 1 < c.path.size() && distToJunction < 45.f; ++i) {
        if (c.node[i] >= 0 && (g_graph.nodes[c.node[i]].junction || g_graph.nodes[c.node[i]].out.size() == 1)) {
            jn = c.node[i];
            jIdx = i;
            break;
        }
        distToJunction += len(c.path[i + 1] - c.path[i]);
    }
    if (jn >= 0 && jn != c.holding) {
        Node& n = g_graph.nodes[jn];
        int arriving = jIdx > 0 ? c.lane[jIdx - 1] : -1;
        bool deadEnd = n.out.size() == 1; // one car at a time turns around there; the next waits well back
        bool minor = !deadEnd && arriving >= 0 && g_graph.lanes[arriving].width < n.maxWidth - 0.1f;
        if (deadEnd) distToJunction -= 10.f;
        // Stale reservation: its holder is gone, no longer holds it, or is far away.
        if (n.reservedBy) {
            auto it = g_cars.find(n.reservedBy);
            flecs::entity holder(world.ecs(), n.reservedBy);
            if (it == g_cars.end() || it->second.holding != jn || !holder.is_alive() ||
                len(xz(holder.get<Transform>().pos) - n.pos) > n.radius + 12.f)
                n.reservedBy = 0;
        }
        bool atLine = distToJunction < 3.5f;
        if (atLine && std::abs(speed) < 0.6f) c.stoppedFor += dt;
        bool mayGo = (!minor || c.stoppedFor > 0.8f) && (!n.reservedBy || n.reservedBy == id);
        // Never wait forever at a junction (avoidance still brakes for what is there). Not at a dead end: a turn takes
        // a while, and its reservation clears anyway if the car turning is removed or leaves.
        if (c.waitFor > 12.f && !deadEnd) mayGo = true;
        if (mayGo && (atLine || (!minor && distToJunction < 10.f))) {
            release(c);
            n.reservedBy = id;
            c.holding = jn;
            c.stoppedFor = 0;
            c.waitFor = 0;
        } else {
            float stopIn = std::max(0.f, distToJunction - 1.f);
            limit(std::sqrt(2.f * 3.f * stopIn), [&] {
                if (!minor || c.stoppedFor > 0.8f) {
                    flecs::entity h(world.ecs(), n.reservedBy);
                    return std::format("waiting for {} to {}", h.is_alive() ? h.name().c_str() : "a car",
                                       deadEnd ? "turn around" : "clear the junction");
                }
                return std::string("stopping at the junction (minor road)");
            });
            if (atLine) {
                c.waiting = true;
                c.waitFor += dt;
            }
        }
    } else {
        c.stoppedFor = 0;
        c.waitFor = 0;
    }
    // Anything ahead: keep a gap.
    if (c.ignoreFor > 0 && (c.ignoreFor -= dt) <= 0) c.ignore = 0;
    uint64_t blocker = 0;
    float carHalf = 2.3f;
    for (const Obstacle& o : obstacles) {
        if (o.id == id) continue;
        float2 r = o.pos - pos;
        float along = dot2(r, fwd);
        if (along <= 0 || along > 40.f) continue;
        // lateral distance from the path ahead (curves) rather than from the car's axis
        float lateral = 1e9f;
        float ahead = 0;
        for (size_t i = c.idx; i + 1 < c.path.size() && ahead < along + 4.f; ++i) {
            float seg = len(c.path[i + 1] - c.path[i]);
            if (ahead + seg >= along - 4.f) lateral = std::min(lateral, segDist(o.pos, c.path[i], c.path[i + 1]));
            ahead += seg;
        }
        if (lateral > 1e8f) lateral = std::abs(dot2(r, right)); // past the end of the path: the car's own axis
        if (lateral > o.half + 0.9f + 0.4f) continue; // my half width, and a margin
        float gap = along - carHalf - o.radius - 2.0f;
        float v = gap < 0.5f ? 0.f : std::sqrt(2.f * 4.f * gap);
        if (o.id == c.ignore) v = std::max(v, 2.5f); // going first out of a deadlock: creep past
        if (v < want) {
            want = v;
            blocker = o.id;
            flecs::entity b(world.ecs(), o.id);
            reason = std::format("{} {} ({:.0f} m ahead)", v < 0.3f ? "stopped behind" : "following",
                                 b.is_alive() ? b.name().c_str() : "something", std::max(0.f, along - carHalf - o.radius));
        }
    }
    // Deadlock: two cars each stopped behind the other (nose to nose in a junction, say). The older one goes first.
    c.blockedFor = blocker && blocker == c.blocker && want < 0.3f ? c.blockedFor + dt : 0;
    c.blocker = blocker;
    if (c.blockedFor > 3.f) {
        auto other = g_cars.find(blocker);
        if (other != g_cars.end() && other->second.blocker == id && other->second.blockedFor > 3.f && id < blocker) {
            c.ignore = blocker;
            c.ignoreFor = 6.f;
            c.blockedFor = 0;
        }
    }

    if (simple) { // no physics: ease to the speed it wants and slide along the path, on the ground
        c.simSpeed = want > speed ? std::min(want, speed + 2.5f * dt) : std::max(want, speed - 6.f * dt);
        c.simSpeed = std::max(0.f, c.simSpeed);
        c.reason = std::move(reason);
        c.stuckFor = c.upsideDown = 0;
        if (c.simSpeed > 0.01f) {
            float2 p = pos, dir = fwd;
            advance(c, p, dir, c.simSpeed * dt);
            float2 face = norm(fwd + (dir - fwd) * std::min(1.f, dt * 5.f));
            float hf = groundAt(world, p + face * 1.4f), hb = groundAt(world, p - face * 1.4f);
            Transform nt = t;
            nt.pos = {p.x, groundAt(world, p) + g_rideY, p.y};
            nt.rot = quatFromEuler({std::atan2(hf - hb, 2.8f) * 57.29578f, std::atan2(-face.x, -face.y) * 57.29578f, 0});
            e.set<Transform>(nt);
        }
        return;
    }
    VehicleControl ctl;
    ctl.steer = steer;
    if (c.reverseFor > 0) { // backing out of being stuck: reverse, wheels turned the other way
        c.reverseFor -= dt;
        ctl.throttle = -0.5f;
        ctl.steer = -steer;
        reason = "reversing out of being stuck";
    } else {
        float err = want - speed;
        if (want < 0.3f && speed < 0.8f) {
            ctl.brake = 1; // hold
        } else if (err > 0) {
            ctl.throttle = std::clamp(err * 0.45f, 0.f, 1.f);
            if (speed < -0.3f) ctl.brake = std::clamp(-speed * 0.5f, 0.3f, 1.f); // rolling back (a hill start): hold it
        } else if (err < -0.4f) {
            ctl.brake = std::clamp(-err * 0.35f, 0.f, 1.f);
        }
    }
    physics.drive(id, ctl);
    c.reason = std::move(reason);

    // Flipped or stuck: back out; if that doesn't help, the spawner recycles the car out of view.
    c.upsideDown = t.rot.rotate({0, 1, 0}).y < 0.3f ? c.upsideDown + dt : 0;
    c.stuckFor = (c.reverseFor <= 0 && want > 2.f && std::abs(speed) < 0.3f) ? c.stuckFor + dt : 0;
    if (c.stuckFor > 3.f) {
        c.reverseFor = 1.5f;
        c.stuckFor = 0;
        ++c.reversals;
    }
    if (std::abs(speed) > 3.f) c.reversals = 0;
}

// The lane point nearest p: lane, index, distance. `dir` (if not zero) prefers lanes running that way.
bool nearestLanePoint(float2 p, float2 dir, int& lane, size_t& idx, float& dist) {
    lane = -1;
    float best = 1e18f;
    for (size_t l = 0; l < g_graph.lanes.size(); ++l) {
        const auto& pts = g_graph.lanes[l].pts;
        for (size_t i = 0; i < pts.size(); ++i) {
            float2 d = pts[i] - p;
            float cost = d.x * d.x + d.y * d.y;
            if (cost > best) continue;
            if (len(dir) > 0.1f && pts.size() > 1) {
                float2 ld = norm(pts[std::min(i + 1, pts.size() - 1)] - pts[i ? i - 1 : 0]);
                if (dot2(ld, dir) < 0) cost += 36.f; // the other lane is about as near: prefer the one going our way
            }
            if (cost < best) best = cost, lane = (int)l, idx = i;
        }
    }
    if (lane < 0) return false;
    dist = len(g_graph.lanes[lane].pts[idx] - p);
    return true;
}

} // namespace

namespace {
// The route along lanes from point ia of lane la to point ib of lane lb (A* over nodes; no U-turns except at dead
// ends). Returns its length, or -1.
float routeFrom(int la, size_t ia, int lb, size_t ib, std::vector<float2>& out) {
    out.clear();
    const auto& A = g_graph.lanes[la].pts;
    auto polyLen = [](const std::vector<float2>& v, size_t a, size_t b) {
        float s = 0;
        for (size_t i = a + 1; i <= b && i < v.size(); ++i) s += len(v[i] - v[i - 1]);
        return s;
    };
    if (la == lb && ia <= ib) { // along one lane
        out.assign(A.begin() + ia, A.begin() + ib + 1);
        return polyLen(A, ia, ib);
    }
    int start = g_graph.lanes[la].to, goal = g_graph.lanes[lb].from;
    if (start < 0 || goal < 0) return -1;
    size_t n = g_graph.nodes.size();
    std::vector<float> gcost(n, 1e30f);
    std::vector<int> via(n, -1); // lane that reached the node
    using Item = std::pair<float, int>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> open;
    gcost[start] = 0;
    open.push({len(g_graph.nodes[start].pos - g_graph.nodes[goal].pos), start});
    while (!open.empty()) {
        auto [f, u] = open.top();
        open.pop();
        if (u == goal) break;
        if (f - len(g_graph.nodes[u].pos - g_graph.nodes[goal].pos) > gcost[u] + 1e-3f) continue;
        int in = u == start ? la : via[u];
        for (int o : g_graph.nodes[u].out) {
            const Lane& l = g_graph.lanes[o];
            if (in >= 0 && l.edge == g_graph.lanes[in].edge && g_graph.nodes[u].out.size() > 1) continue; // no U-turn
            float c = gcost[u] + polyLen(l.pts, 0, l.pts.size() - 1);
            if (c < gcost[l.to]) {
                gcost[l.to] = c;
                via[l.to] = o;
                open.push({c + len(g_graph.nodes[l.to].pos - g_graph.nodes[goal].pos), l.to});
            }
        }
    }
    if (start != goal && via[goal] < 0) return -1;
    std::vector<int> lanes;
    for (int u = goal; u != start && via[u] >= 0; u = g_graph.lanes[via[u]].from) {
        lanes.push_back(via[u]);
        if (lanes.size() > n) return -1;
    }
    std::reverse(lanes.begin(), lanes.end());
    out.assign(A.begin() + ia, A.end());
    for (int l : lanes) out.insert(out.end(), g_graph.lanes[l].pts.begin(), g_graph.lanes[l].pts.end());
    const auto& B = g_graph.lanes[lb].pts;
    out.insert(out.end(), B.begin(), B.begin() + ib + 1);
    return polyLen(A, ia, A.size() - 1) + gcost[goal] + polyLen(B, 0, ib);
}
} // namespace

bool roadRoute(float2 from, float2 fromDir, float2 to, std::vector<float2>& out) {
    // Both ways: the lane the car is heading along, and the other one (it turns around: counted as 25 m more).
    int la, lr, lb;
    size_t ia, ir, ib;
    float da, dr, db;
    if (!nearestLanePoint(to, {}, lb, ib, db) || !nearestLanePoint(from, fromDir, la, ia, da)) return false;
    float ahead = routeFrom(la, ia, lb, ib, out);
    if (len(fromDir) > 0.1f && nearestLanePoint(from, fromDir * -1.f, lr, ir, dr) && lr != la) {
        std::vector<float2> back;
        float around = routeFrom(lr, ir, lb, ib, back);
        if (around >= 0 && (ahead < 0 || around + 25.f < ahead)) {
            out = std::move(back);
            return true;
        }
    }
    return ahead >= 0;
}

bool roadSpot(float2 center, float minDist, float maxDist, float2& pos, float2& dir) {
    if (g_graph.lanes.empty()) return false;
    for (int tries = 0; tries < 200; ++tries) {
        const Lane& l = g_graph.lanes[g_rng() % g_graph.lanes.size()];
        if (l.pts.size() < 3) continue;
        size_t i = 1 + g_rng() % (l.pts.size() - 2);
        float d = len(l.pts[i] - center);
        if (d < minDist || d > maxDist) continue;
        pos = l.pts[i];
        dir = norm(l.pts[i + 1] - l.pts[i - 1]);
        return true;
    }
    return false;
}

const TrafficStats& trafficStats() { return g_stats; }
bool isTraffic(uint64_t entity) { return g_cars.count(entity) > 0; }
float trafficSpeed(uint64_t entity) {
    auto it = g_cars.find(entity);
    return it == g_cars.end() ? 0.f : it->second.simSpeed;
}
// (virtual cars have no entity: isTraffic is about entities)
std::string trafficState(uint64_t entity) {
    auto it = g_cars.find(entity);
    return it == g_cars.end() ? std::string() : it->second.reason;
}
void releaseTraffic(uint64_t entity) {
    auto it = g_cars.find(entity);
    if (it == g_cars.end()) return;
    release(it->second);
    for (auto& [_, a] : g_areas) std::erase(a.members, entity);
    g_cars.erase(it);
}

void updateTraffic(World& world, Physics& physics, float3 focus, float dt) {
    auto t0 = std::chrono::steady_clock::now();
    g_focus = xz(focus);
    if (g_graph.roads != world.roads) {
        buildGraph(world.roads);
        g_warned.clear();
    }
    TrafficStats st;
    st.lanes = (uint32_t)g_graph.lanes.size();
    for (const Node& n : g_graph.nodes) st.junctions += n.junction;
    st.laneKm = g_graph.km;

    // Areas: spawn and remove cars.
    std::vector<uint64_t> live;
    world.ecs().each([&](flecs::entity e, const Traffic& tr, const Transform& t) {
        live.push_back(e.id());
        Area& a = g_areas[e.id()];
        if (a.revision != tr.revision) {
            for (uint64_t id : a.members) {
                if (auto it = g_cars.find(id); it != g_cars.end()) release(it->second), g_cars.erase(it);
                if (flecs::entity m(world.ecs(), id); m.is_alive()) m.destruct();
            }
            a = Area{tr.revision};
        }
        std::string base = e.name().size() ? std::string(e.name().c_str()) : std::format("traffic{}", e.id());
        std::erase_if(a.members, [&](uint64_t id) {
            flecs::entity m(world.ecs(), id);
            auto it = g_cars.find(id);
            if (!m.is_alive() || it == g_cars.end()) {
                if (it != g_cars.end()) release(it->second), g_cars.erase(it);
                return true;
            }
            Car& c = it->second;
            const Transform& mt = m.get<Transform>();
            float d = len(xz(mt.pos) - xz(focus));
            bool lost = (c.upsideDown > 4.f || c.reversals > 4) && d > 40.f;
            if (d <= kDespawn && !lost) {
                // Level of detail: a physics vehicle near the camera, simplified further out.
                bool simple = m.has<Simplified>();
                bool full = d < tr.full + (simple ? 0.f : kFullHysteresis);
                float2 fwd = norm(xz(mt.rot.rotate({0, 0, -1})));
                if (full && simple) {
                    m.remove<Simplified>();
                    physics.setVelocity(id, float3{fwd.x, 0, fwd.y} * c.simSpeed); // made next step, at this speed
                } else if (!full && !simple) {
                    VehicleState vs = physics.vehicle(id);
                    c.simSpeed = std::max(0.f, vs.speed);
                    float rideY = mt.pos.y - groundAt(world, xz(mt.pos));
                    if (vs.exists && rideY > -0.2f && rideY < 1.5f && std::abs(vs.speed) < 25.f) g_rideY = rideY;
                    if (c.turnStage) c.turnStage = 0, c.idx = std::min(c.turnMarker + 1, c.path.size() - 1);
                    m.add<Simplified>();
                }
                (full ? st.full : st.simplified)++;
                return false;
            }
            release(c);
            if (!lost) { // drives on out of sight
                Virt v{std::move(c), xz(mt.pos), norm(xz(mt.rot.rotate({0, 0, -1}))), m.name().c_str()};
                v.car.simSpeed = v.car.cruise;
                v.car.turnStage = 0;
                a.virt.push_back(std::move(v));
            }
            g_cars.erase(it);
            m.destruct();
            return true;
        });
        // Virtual cars drive on (no traffic rules: nothing sees them); the far-off are forgotten.
        for (Virt& v : a.virt) advance(v.car, v.pos, v.dir, v.car.cruise * dt);
        std::erase_if(a.virt, [&](const Virt& v) { return len(v.pos - xz(focus)) > kForget; });
        while (a.virt.size() > (size_t)tr.count * 3) a.virt.erase(a.virt.begin()); // the oldest first
        st.virtualCars += (uint32_t)a.virt.size();
        while ((int)a.members.size() > tr.count) {
            uint64_t id = a.members.back();
            a.members.pop_back();
            if (auto it = g_cars.find(id); it != g_cars.end()) release(it->second), g_cars.erase(it);
            if (flecs::entity m(world.ecs(), id); m.is_alive()) m.destruct();
        }
        if (len(xz(t.pos) - xz(focus)) > tr.radius + kSpawnMax || g_graph.lanes.empty()) {
            a.filled = false;
            st.cars += (uint32_t)a.members.size();
            return;
        }
        st.target += tr.count;
        auto clearAt = [&](float2 p) {
            bool clear = true;
            world.ecs().each([&](const Vehicle&, const Transform& vt) { clear &= len(xz(vt.pos) - p) > kCarGap; });
            return clear;
        };
        // A virtual car that has come back in range (not in plain view) becomes an entity again.
        for (size_t vi = 0; vi < a.virt.size() && (int)a.members.size() < tr.count; ++vi) {
            Virt& v = a.virt[vi];
            float df = len(v.pos - xz(focus));
            if (df < kSpawnMin || df > kSpawnMax || len(v.pos - xz(t.pos)) > tr.radius || !clearAt(v.pos)) continue;
            bool simple = df > tr.full;
            uint64_t id = carEntity(world, v.name, tr, v.pos, v.dir, v.car.paint, simple, g_rideY);
            if (!id) break;
            v.car.area = e.id();
            v.car.holding = -1;
            if (!simple) physics.setVelocity(id, float3{v.dir.x, 0, v.dir.y} * v.car.cruise);
            g_cars[id] = std::move(v.car);
            a.members.push_back(id);
            a.virt.erase(a.virt.begin() + (long)vi);
            (simple ? st.simplified : st.full)++;
            break; // one per frame
        }
        for (int attempt = 0; attempt < 12 && (int)a.members.size() < tr.count; ++attempt) {
            int lane = (int)(g_rng() % g_graph.lanes.size());
            const Lane& l = g_graph.lanes[lane];
            if (l.pts.size() < 4 || (nearDeadEnd(lane) && attempt < 10)) continue;
            size_t i = g_rng() % (l.pts.size() - 2);
            float2 p = l.pts[i];
            float df = len(p - xz(focus));
            if (df < (a.filled ? kSpawnMin : kSpawnMinFirst) || df > kSpawnMax || len(p - xz(t.pos)) > tr.radius) continue;
            if (!clearAt(p)) continue;
            // Something solid standing on the road (a building placed over it): no car here, and say so once.
            float ground = world.terrain && world.terrain->contains(p.x, p.y) ? world.terrain->heightAt(p.x, p.y) : 0.f;
            if (auto hit = physics.raycast({p.x, ground + 40.f, p.y}, {0, -1, 0}, 39.5f); hit && hit->entity) {
                flecs::entity b(world.ecs(), hit->entity);
                if (b.is_alive() && !b.has<Vehicle>() && !b.has<Character>()) {
                    std::string key = l.road + "/" + b.name().c_str();
                    if (g_warned.insert(key).second)
                        log::warn("traffic", "road '{}' runs into '{}' at [{:.0f}, {:.0f}]: cars can't drive through it "
                                  "(hint: move '{}' off the road, or the road around it)",
                                  l.road, b.name().c_str(), p.x, p.y, b.name().c_str());
                    continue;
                }
            }
            uint64_t id = spawnCar(world, std::format("{}_{}", base, a.next++), tr, lane, i, df > tr.full);
            if (!id) break;
            g_cars[id].area = e.id();
            a.members.push_back(id);
            break; // one per frame
        }
        if ((int)a.members.size() >= tr.count) a.filled = true;
        st.cars += (uint32_t)a.members.size();
    });
    for (auto it = g_areas.begin(); it != g_areas.end();) {
        if (std::find(live.begin(), live.end(), it->first) != live.end()) {
            ++it;
            continue;
        }
        for (uint64_t id : it->second.members) {
            if (auto c = g_cars.find(id); c != g_cars.end()) release(c->second), g_cars.erase(c);
            if (flecs::entity m(world.ecs(), id); m.is_alive()) m.destruct();
        }
        it = g_areas.erase(it);
    }

    // What drivers look out for: every vehicle and character.
    std::vector<Obstacle> obstacles;
    world.ecs().each([&](flecs::entity e, const Vehicle&, const Transform& t) { obstacles.push_back({xz(t.pos), 2.2f, 1.0f, e.id()}); });
    world.ecs().each([&](flecs::entity e, const Character& c, const Transform& t) {
        if (!e.has<Driving>()) obstacles.push_back({xz(t.pos), c.radius + 0.4f, c.radius + 0.4f, e.id()});
    });
    for (auto it = g_cars.begin(); it != g_cars.end();) {
        flecs::entity e(world.ecs(), it->first);
        if (!e.is_alive()) {
            release(it->second);
            it = g_cars.erase(it);
            continue;
        }
        drive(world, physics, it->first, it->second, obstacles, dt);
        st.waiting += it->second.waiting;
        ++it;
    }
    float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    st.ms = g_stats.ms * 0.9f + ms * 0.1f;
    g_stats = st;
}

} // namespace kairn::vehicles
