#pragma once
// The game world: a flecs ECS plus world-level environment settings.
// Components are plain structs. Text I/O (scene files, Luau, MCP) goes through the
// props layer in world/props.h so every entry point accepts exactly the same fields.
#include "core/math.h"
#include "terrain/terrain.h"
#include "terrain/roads.h"
#include "assets/building.h"
#include "world/body.h"
#include "world/streaming.h"

#include <flecs.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace kairn {
namespace anim { struct GraphRun; }

struct Transform {
    float3 pos;
    quat rot;
    float3 scale{1, 1, 1};
    float4x4 matrix() const { return trs(pos, rot, scale); }
};

enum class PrimitiveKind : int32_t { Cube, Sphere, Plane };
struct Primitive {
    PrimitiveKind kind = PrimitiveKind::Cube;
};

// glTF / FBX model, path relative to the project directory.
struct ModelRef {
    std::string path;
    // Renderer cache: the loaded model for `path`, valid while cacheGen matches Assets::generation().
    mutable const void* cached = nullptr;
    mutable uint64_t cacheGen = 0;
};

// Material for primitives (and a tint multiplier for models).
struct Material {
    float4 color{1, 1, 1, 1};
    float metallic = 0;
    float roughness = 0.5f;
    float3 emissive;
};

enum class CameraMode : int32_t { Third, First };
struct Camera {
    float fov = 60;     // vertical, degrees
    float near = 0.1f;  // meters; the far plane is infinite
    std::string follow; // entity to follow (third/first person rig); empty = the camera stays where it is put
    CameraMode mode = CameraMode::Third;
    float distance = 3.5f; // third person: meters behind the pivot
    float height = 1.6f;   // pivot / eye height above the followed entity's position
    float focus = 0;       // depth of field: focus distance (m); 0 = autofocus on what the screen centre sees
    float aperture = 0;    // f-number (1.4 very shallow, 2.8, 8 deep); 0 = no depth of field
};

// Walking character (capsule controller). The entity's position is at its feet.
struct Character {
    float height = 1.8f, radius = 0.3f; // meters
    float speed = 4.5f, sprintSpeed = 7.5f; // m/s
    float aimSpeed = 2.2f;              // m/s at most while the player aims (engine/game)
    float jump = 1.1f;                  // jump height, meters
    bool player = false;                // driven by the move/jump/sprint input actions
    bool shoulder = false;              // camera-facing movement and crouch for a third-person player
    bool footsteps = true;              // the audio system plays steps by surface (engine/audio)
};

// AI (the `brain` prop): the Luau brain runtime (engine/script/ai_runtime.inc) runs the actions that
// ai/brains/<type>.luau lists, from ai/actions/<action>.luau. See docs/ai.md.
struct Brain {
    std::string type;          // ai/brains/<type>.luau
    std::string vars = "{}";   // JSON object handed to the actions as npc.vars (over the brain file's defaults)
    uint32_t revision = 0;     // bumped on every prop change: the runtime rebuilds the npc
    bool operator==(const Brain& o) const { return type == o.type && vars == o.vars; }
};

// The `vehicle` prop: a wheeled car simulated by Jolt (engine/physics). Wheels come from the model's joints named
// wheel_fl / wheel_fr / wheel_rl / wheel_rr (front is -Z, left is -X; radius = the hub's height above the origin),
// which engine/vehicle poses from the simulation; without them, four wheels go at the corners of the model's bounds.
// The origin is on the ground. Default front-wheel drive, automatic gearbox.
struct Vehicle {
    float mass = 1300;   // kg
    float torque = 350;  // engine max torque, Nm
    float steer = 35;    // max front wheel steering angle, degrees
    std::string sound = "#engine"; // engine sound: the built-in synth, a looped recording (pitched by rpm), "" = none
    float soundRpm = 3000;         // the rpm that recording was made at
    float rearDrive = 0; // fraction of torque directed to rear axle
    float roadGrip = 0;  // positive enables road tires with surface-dependent grip
    float springHz = 1.5f;
    bool sportAuto = false;
    std::optional<float3> cockpit; // eye position in model space
    bool operator==(const Vehicle&) const = default;
    bool sameHandling(const Vehicle& o) const {
        return mass == o.mass && torque == o.torque && steer == o.steer &&
               rearDrive == o.rearDrive && roadGrip == o.roadGrip && springHz == o.springHz && sportAuto == o.sportAuto;
    }
};

// On a player character sitting in a vehicle (engine/game): out of physics, not drawn, carried along with the car.
struct Driving {
    uint64_t vehicle = 0;
    int seat = 0; // 0 drives; 1 front passenger, 2-3 behind (vehicles::enter)
};

// Ragdoll settings (the `ragdoll` prop; engine/anim/ragdoll.cpp). Animated characters ragdoll with the defaults
// without the prop; `"ragdoll": false` (enabled = false) turns it off.
struct RagdollDesc {
    bool enabled = true;
    float mass = 70;      // kg, spread over the body parts by volume
    float impact = 5;     // m/s: struck this hard by a car or a moving body -> ragdoll (0 = never)
    float fall = 14;      // m/s: falling this fast -> ragdoll in the air (0 = never)
    float getUp = 2.5f;   // s lying still before getting up (0 = stays down until ragdoll.stop)
    float muscle = 0.7f;  // muscle tone right after a hit, 0-1: tense and protective, fading to slack (0 = limp)
    std::vector<std::string> bones; // joints that get a body (empty = picked from the mesh)
    bool operator==(const RagdollDesc&) const = default;
};
// On a character while it is a ragdoll: out of the character controller, posed by physics.
struct Ragdolled {};
// On a character playing a get-up clip after a ragdoll: its controller holds still, nobody steers it.
struct GettingUp {};

// Hit points (the `health` prop; engine/combat). At 0 a character dies: it goes limp and stays down (Dead tag).
struct Health {
    float max = 100, value = 100;
    float armor = 0;       // takes 70% of each hit until it is used up
    float regen = 0;       // hp per second back, `regenDelay` s after the last damage (0 = none)
    float regenDelay = 5;
    float sinceHit = 1e9f; // runtime: seconds since the last damage
    uint64_t lastBy = 0;   // runtime: who did it (entity id; 0 = nobody / the world)
    bool operator==(const Health& o) const {
        return max == o.max && value == o.value && armor == o.armor && regen == o.regen && regenDelay == o.regenDelay;
    }
};
struct Dead {};
// A far, simplified AI character or car (AI levels of detail, docs/ai.md): physics has no controller or vehicle for
// it; its AI moves it directly (pedestrians by their crowd agent, cars along their lane), and its brain thinks less
// often. Added and removed by engine/ai/population.cpp and engine/vehicle/traffic.cpp; never saved.
struct Simplified {};
// Multiplayer (engine/net, docs/multiplayer.md). Remote: another copy of the engine owns it and sends its state; here it
// is not simulated (physics moves it kinematically to where it is said to be). NetSpawned: made by the network (never
// saved; removed when the session ends).
struct Remote {};
struct NetSpawned {};
// Acted by a cutscene (engine/game/director): its brain pauses until the cutscene ends.
struct Directed {};

// The weapon a character holds (the `weapon` prop; engine/combat). `type` names a weapon definition.
// A weapon carried but not in the hands (Armed::carried).
struct Carried {
    std::string type;
    int mag = -1, ammo = -1; // as in Armed
    bool operator==(const Carried& o) const { return type == o.type && mag == o.mag && ammo == o.ammo; }
};

struct Armed {
    std::string type;      // the weapon in the hands
    int mag = -1;          // rounds in the magazine (-1: a full magazine)
    int ammo = -1;         // spare rounds (-1: unlimited)
    std::vector<Carried> carried; // the others, in order; the one in the hands sits at `slot` among them
    int slot = 0;
    // switching: s left (lowering, then raising); the weapon changes halfway, to `switchTo` (index in the ring)
    float switching = 0;
    int switchTo = -1;
    float swing = -1;      // melee: s since the swing started (-1: not swinging)
    bool swingLanded = false;
    // runtime
    float cooldown = 0, reload = 0; // s until the next shot / the reload finishes
    float aimHold = 0;     // s the aiming pose stays up (aiming, or just fired)
    float3 aimPoint;       // what it points at (world)
    bool hasAim = false, triggerHeld = false;
    uint64_t model = 0;    // the attached weapon entity the engine made (0 = none yet)
    std::string modelOf;   // the weapon type that model shows
    uint64_t magModel = 0; // the magazine entity (in the gun, or in the support hand while reloading)
    int magWhere = 0;      // where magModel rides: 0 none, 1 the gun, 2 the support hand
    float kick = 0, kickVel = 0; // recoil spring (degrees, degrees/s)
    float camKick = 0;     // degrees the player's camera still has to climb (engine/game takes it)
};

// The `pickup` prop: a player walking within 1.4 m takes it (engine/combat). A weapon (with `ammo` rounds) joins what
// they carry, or adds its rounds to the same weapon; health and armor top them up. Taken only when it helps.
struct Pickup {
    std::string weapon;
    int ammo = 0;
    float health = 0, armor = 0;
    float age = 0;         // runtime: s since it appeared (dropped weapons go after 120 s; placed ones stay)
    bool dropped = false;  // runtime: dropped by the dead (unnamed, short-lived)
    bool operator==(const Pickup& o) const {
        return weapon == o.weapon && ammo == o.ammo && health == o.health && armor == o.armor;
    }
};

// Rides on another entity (the `attach` prop): at one of its skeleton's joints, or at its origin.
struct Attached {
    std::string to, joint; // entity name; joint name ("" = the entity's origin)
    float3 pos;            // offset in the joint's (or entity's) frame
    quat rot;
    uint64_t toId = 0;     // runtime: resolved target
    int jointIndex = -2;   // runtime: -2 unresolved, -1 origin
    uint64_t serial = 0;   // runtime: the model the joint index refers to
    bool operator==(const Attached& o) const { return to == o.to && joint == o.joint && pos == o.pos && rot == o.rot; }
};

// The `traffic` prop: keeps `count` AI cars driving the scene's roads within `radius` of this entity while the camera
// is near (engine/vehicle/traffic.cpp). Runtime entities <entity>_<n>, never saved.
struct Traffic {
    int count = 12;
    float radius = 400;                 // m around this entity's position
    float speed = 12;                   // cruising speed, m/s (they slow for curves, junctions and traffic)
    std::string model = "assets/car.glb";
    float full = 70;                    // m: cars nearer the camera are physics vehicles; further out, simplified
    uint32_t revision = 0;              // bumped on every prop change: everyone is respawned
    bool operator==(const Traffic& o) const {
        return count == o.count && radius == o.radius && speed == o.speed && model == o.model && full == o.full;
    }
};

// The `sound` prop (engine/audio, docs/audio.md): a sound at this entity, or an ambience zone (`zone` > 0): heard
// everywhere inside the box of that size around the entity, fading out over `fade` meters outside it.
struct Sound {
    std::string clip;          // a project file (wav, flac, mp3, ogg) or a generated "#name"
    float volume = 1, pitch = 1;
    float range = 40;          // m: full volume within range/20, silent at range (point sources)
    bool loop = true;
    bool play = true;          // false: silent
    std::string bus;           // "" = sfx (point sources) or ambience (zones)
    float3 zone{0, 0, 0};      // box size, m; 0 = a point source
    float fade = 10;           // zone: meters to fade out outside the box
    uint32_t revision = 0;     // bumped on every prop change (a one-shot plays again)
    bool operator==(const Sound& o) const {
        return clip == o.clip && volume == o.volume && pitch == o.pitch && range == o.range && loop == o.loop &&
               play == o.play && bus == o.bus && zone == o.zone && fade == o.fade;
    }
};

// The `water` prop: a body of water whose surface is at this entity's height (engine/water). `size` is its x/z extent
// around the entity (axis aligned; the terrain hides the parts under ground); size 0 = an ocean without edges.
// Waves come from a wind-driven spectrum (wind speed and direction, the fetch from the size).
struct Water {
    float2 size{0, 0};                    // m; {0, 0} = unbounded (ocean)
    float wind = 3;                       // m/s: 0 calm, 2 a sheltered lake, 4 breezy, 8 rough, 12+ open sea
    float direction = 30;                 // degrees the wind blows toward (0 = -z, 90 = +x)
    float choppy = 1;                     // sharp crests (horizontal displacement), 0-2
    float clarity = 8;                    // m: how deep you can see into it
    float3 color{0.006f, 0.03f, 0.034f};  // light scattered back from inside the water (its body colour; small numbers)
    uint32_t revision = 0;                // bumped on every prop change
    bool operator==(const Water& o) const {
        return size.x == o.size.x && size.y == o.size.y && wind == o.wind && direction == o.direction &&
               choppy == o.choppy && clarity == o.clarity && color.x == o.color.x && color.y == o.color.y &&
               color.z == o.color.z;
    }
};

// The `population` prop: keeps `count` characters with a brain walking within `radius` of this entity, spawned on
// the navmesh near the camera and removed when far from it (engine/ai/population.cpp). The spawned characters are
// runtime entities named <entity>_<n>, never saved.
struct Population {
    int count = 30;
    float radius = 100;                     // m around this entity's position
    std::string brain = "pedestrian";       // ai/brains/<brain>.luau
    std::string vars = "{}";                // brain vars (JSON object)
    std::string model = "assets/mannequin.glb";
    std::string animation = "locomotion";   // each member's `animation` (a clip, "locomotion" or a graph file)
    bool routine = false; // daily routines: `count` residents with homes and workplaces in the area's buildings
    float full = 40;      // m: members nearer the camera are full characters; further out they are simplified
    uint32_t revision = 0;                  // bumped on every prop change: everyone is respawned
    bool operator==(const Population& o) const {
        return count == o.count && radius == o.radius && brain == o.brain && vars == o.vars && model == o.model &&
               animation == o.animation && routine == o.routine && full == o.full;
    }
};

// Where a character is walking (nav.move_to). engine/ai/nav.cpp steers its character controller there.
struct NavAgent {
    float3 goal;
    float speed = 1.4f;          // m/s
    bool active = false;         // walking toward the goal
    bool arrived = false;        // reached it (within `radius`)
    bool stuck = false;          // gave up: no progress for 2 s
    float radius = 0.5f;         // arrival distance, m
    float stuckTime = 0;
    float3 lastPos;
    std::vector<float3> path;    // straight-line fallback (off the navmesh): corners to walk through
    uint32_t corner = 0;
    bool plan = false;           // a new goal to send to the crowd
    bool offMesh = false;        // the goal or the agent is off the navmesh: walking straight
    int crowd = -1;              // DetourCrowd agent slot (engine/ai/nav.cpp)
};

struct SkinData;

// Skeletal animation (the `animation` prop) for a skinned or node-animated model; engine/anim/animation.cpp runs
// it. `desc` is what the prop says; the rest is state the animation system keeps.
struct AnimationDesc {
    std::string clip;              // play this clip (looped unless loop = false)
    bool locomotion = false;       // instead: blend the model's idle / walk / run clips by how fast the entity moves
    float speed = 1.0f;            // playback rate
    bool loop = true;
    float fade = 0.2f;             // seconds to cross-fade when the clip changes
    float walkSpeed = 1.4f, runSpeed = 4.5f; // locomotion: m/s the walk and run clips are authored for
    bool ikFeet = true, ikHands = true, ikLook = true; // the `ik` field: which IK the engine may apply
    std::string graph;             // an animation graph file (instead of clip / locomotion); docs/animation.md
    bool operator==(const AnimationDesc&) const = default;
};
// IK state of one Animator (engine/anim/ik.cpp). The main thread fills the inputs before the pose jobs run.
struct AnimIk {
    struct Foot {
        bool hit = false;               // ground found under last frame's foot
        float3 ground, normal{0, 1, 0}; // world space
        float3 last;                    // last frame's ankle, world space
        float offset = 0;               // how far IK moved the ankle up this frame (m; anim.state reports it)
    } feet[2];                          // [0] left, [1] right
    bool feetWanted = false;            // on the ground, near the camera, `ik.feet` on
    float feetWeight = 0, pelvis = 0;   // eased; pelvis = how far the hips were lowered (m, <= 0)
    // Support hand (engine/combat): the hand on the other side reaches `support`, a point in the frame of joint
    // `gripJoint` moved by gripPos / gripRot (the weapon's frame).
    int gripJoint = -1;
    float3 gripPos, support;
    quat gripRot;
    float supportTarget = 0, supportWeight = 0;
    // How the weapon is held while aiming (the upper-body layer's weight): 0 = as the clip has it, 1 = extended
    // (the grip centered in front of the chest at arm's length), 2 = shouldered (`stock`, a point in the weapon's
    // frame, in the shoulder pocket). 1 and 2 place the weapon and move the gun arm to it.
    int hold = 0;
    float3 stock;
    // Reloading (engine/combat): `reload` is the progress 0-1 (-1 = not reloading). The gun comes down in front of
    // the chest and the support hand takes the magazine out at `magPos` (weapon frame; `magDrop` m below it is its
    // bottom), fetches a new one from the hip and puts it in. Easing: reloadWeight.
    float reload = -1, reloadWeight = 0;
    float3 magPos;
    float magDrop = 0.07f;
    // Recoil: degrees the muzzle is kicked up right now (a spring in engine/combat).
    float recoil = 0;
    // Look-at (anim.look_at): the head turns toward `lookPos` (world), or toward entity `lookEntity` when set.
    float3 lookPos;
    uint64_t lookEntity = 0;
    float lookTarget = 0, lookWeight = 0;
    float4x4 world;                     // the entity's transform this frame (model -> world)
    uint32_t solved = 0;                // chains solved this frame (status)
};
struct Animator {
    AnimationDesc desc;
    std::optional<AnimationDesc> override; // played instead of desc while set (engine: get-up clips); not a prop
    // Upper-body layer (engine: aiming): `upperClip` plays on the joints from the spine up, weighted by `upper`
    // (eased toward `upperTarget`), and the spine is pitched by `aimPitch` degrees (+ = up). Not props.
    std::string upperClip;
    float upper = 0, upperTarget = 0, aimPitch = 0;
    float upperTime = 0; // s into upperClip (aiming holds 0, its first frame; a reload plays it through)
    struct Layer {
        int clip = -1;             // index into the model's clips (-1 = none)
        float time = 0, weight = 0;
    };
    Layer cur;                     // the clip playing (in locomotion: the dominant one)
    int target = -2;               // what is playing: a clip index, -1 locomotion (-2 = nothing yet)
    float fadeLeft = 0, fadeTotal = 0;
    // Last frame's local pose, and the pose frozen when the target changed (cross-fades blend out of it).
    std::vector<float3> lastT, lastS, fromT, fromS;
    std::vector<quat> lastR, fromR;
    float phase = 0;               // locomotion: walk / run cycle position, 0-1
    float idleTime = 0;
    float moveSpeed = 0;           // measured horizontal speed, m/s (smoothed)
    float3 lastPos;
    bool hasLastPos = false, finished = false;
    uint64_t modelSerial = 0;      // the model the clip indices refer to
    std::string error;             // e.g. an unknown clip (logged once)
    std::shared_ptr<const SkinData> skinData; // the model's skeleton and clips (for scripts: anim.state)
    std::vector<float4x4> skin, prevSkin; // joint matrices (model space x inverse bind), this frame and last
    AnimIk ik;
    // Animation graphs (engine/anim/graph.cpp): parameters scripts set, pending triggers (name -> seconds left),
    // the graph's state, and root motion (model-space movement this frame, applied by engine/anim next frame).
    std::unordered_map<std::string, float> params, triggers;
    std::shared_ptr<anim::GraphRun> graphRun;
    std::string graphError;
    float3 rootDelta;
    float rootWeight = 0;
    float2 moveLocal;              // measured velocity in the entity's frame: x = strafe (right), y = forward (m/s)
    float turnRate = 0, lastYaw = 0; // measured yaw rate (degrees/s)
};

// Tag: entity was created by a scene file (scene reloads may remove it).
struct SceneOwned {};

// Entity belongs to a streamed world cell (removed when the cell unloads). `generated` = terrain scatter, not in a file.
// Footprint building (the `building` prop): its mesh is generated and kept in BuildingMesh/ModelRef by the engine.
struct Building {
    BuildingDesc desc;
    uint64_t hash = 0;
};
struct BuildingMesh {
    uint64_t hash = 0; // which Building the current ModelRef was generated from
};

// Not drawn (HLOD proxies whose cell is loaded).
struct Hidden {};
// An HLOD proxy: the merged far version of one streaming cell.
struct HlodProxy {
    int32_t cx = 0, cz = 0;
};

// A chunk of road mesh (generated, unnamed; replaced whenever the roads or the terrain rebuild).
struct RoadPiece {};

struct CellOwned {
    int32_t cx = 0, cz = 0;
    bool generated = false;
};

// "ground": true. The entity's y is `offset` meters above the terrain (re-applied when the terrain changes).
struct Grounded {
    float offset = 0;
    uint64_t revision = 0; // terrain revision last snapped to
};

// World-level lighting and atmosphere. Units: meters, degrees, hours.
// Compass: north = -Z, east = +X (so the sun rises toward +X and, north of the tropics, sits toward +Z at noon).
struct Environment {
    // Clock and sun. The sun position comes from time + latitude + day of year unless pinned with
    // sunElevation/sunAzimuth (sunPinned).
    float time = 10.0f;        // hours, 0-24
    float timeScale = 0.0f;    // game seconds per real second (0 = clock stopped, 60 = one game minute per second)
    float latitude = 34.0f;    // degrees, + north
    float dayOfYear = 172.0f;  // 1-365 (172 = June solstice)
    bool sunPinned = false;
    float sunElevation = 45, sunAzimuth = 135; // used only when sunPinned; azimuth = compass bearing

    float sunIntensity = 1.0f;          // multiplier on the physical sun (about 120 000 lux above the atmosphere)
    float3 sunColor{1, 1, 1};           // tint
    float haze = 1.0f;                  // aerosol (Mie) density multiplier: 0 = crystal clear, 4 = smoggy
    float fogVisibility = 0.0f;         // meters to 2% contrast for ground fog; 0 = no fog
    float fogHeight = 60.0f;            // fog scale height, meters
    float fogBase = 0.0f;               // world y where fog has fog_visibility (it thins above, thickens below)
    float ambientIntensity = 1.0f;      // sky light multiplier (keep 1 for physical results)
    float exposure = 0.0f;              // compensation in stops, + = brighter
    float ev100 = 0.0f;                 // fixed exposure when autoExposure is false
    bool autoExposure = true;
    float bloom = 0.04f;                // 0 = off
    float shadowDistance = 150.0f;      // meters covered by sun shadows

    // Weather. A preset (`weather`) sets targets that clouds, rain, fog and haze blend toward over
    // weatherTransition seconds; setting one of those values directly changes it at once. A fresh environment
    // (scene load) starts at its targets.
    struct WeatherTargets {
        float clouds = 0.3f, rain = 0, fogVisibility = 0, haze = 1;
    };
    std::string weather = "clear";
    float clouds = 0.3f;                // cloud cover, 0-1
    float rain = 0.0f;                  // 0-1
    float wetness = 0.0f;               // 0-1: follows rain (wet in about a minute, dry in about five)
    float cloudBase = 1500.0f;          // meters above sea level
    float cloudThickness = 1600.0f;     // meters
    float2 wind{5.0f, 2.0f};            // m/s along x, z: clouds drift and rain slants with it
    float weatherTransition = 30.0f;    // seconds for a preset change
    WeatherTargets target;
    bool weatherStarted = false;        // false until the first advance (then targets are taken at once)
    float lightning = 0.0f;             // 0-1 flash brightness (storms), decays quickly
    float lightningTimer = 0.0f;
    uint32_t lightningCount = 0;

    void advance(float dtSeconds);      // runs the clock and the weather
    bool applyWeatherPreset(const std::string& name); // false if unknown (clear, cloudy, overcast, rain, storm, fog)
    void solarAngles(float& elevationDeg, float& azimuthDeg) const;
    float3 sunDirection() const;        // unit vector toward the sun
    float3 moonDirection() const { return -sunDirection(); } // full moon opposite the sun
};

class World {
public:
    World();
    flecs::world& ecs() { return ecs_; }
    const flecs::world& ecs() const { return ecs_; }
    Environment env;
    std::optional<TerrainDesc> terrainDesc;        // what the scene asks for (null = no terrain)
    std::shared_ptr<const TerrainData> terrain;    // built from terrainDesc (async); what systems read
    std::optional<StreamingSettings> streaming;    // scene "streaming" (cells); defaults apply when only scatter is used
    std::vector<RoadDesc> roads;                   // scene "roads"; built with the terrain (async)
    uint64_t hiddenInView = 0; // entity not drawn in the main view (first person: your own body); still casts shadows
    float viewFov = 0;         // > 0: the director's field of view for the active camera (cutscenes, shots)
    float viewFocus = -1, viewAperture = -1; // >= 0: the director's depth of field (focus m, 0 = auto; f-number)
    uint64_t simTicks = 0;     // simulation steps so far (Engine::simulate)
    bool netClient = false;    // joined another engine's session (engine/net): the host runs the AI and game rules
    bool cameraCut = false;    // the view jumped this frame (a cut): temporal effects start over

    flecs::entity find(const std::string& name) const; // null entity if missing
    flecs::entity spawn(const std::string& name);       // upsert: returns existing entity if name taken
    flecs::entity activeCamera() const;                  // the entity named "camera", else the first camera
    size_t entityCount() const;                          // user-visible entities (have a Transform)
    // Puts a Grounded entity on the terrain now (if there is one). Returns false without a terrain.
    bool snapToGround(flecs::entity e);
    void snapAllToGround();                              // entities not yet snapped to the current terrain

private:
    flecs::world ecs_;
};

} // namespace kairn
