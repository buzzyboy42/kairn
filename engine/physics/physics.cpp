#include "physics/physics.h"

#include "assets/assets.h"
#include "core/log.h"
#include "water/water.h"
#include "world/world.h"

#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/TransformedShape.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/Vehicle/VehicleCollisionTester.h>
#include <Jolt/Physics/Vehicle/VehicleConstraint.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Collision/GroupFilterTable.h>
#include <Jolt/Physics/Constraints/HingeConstraint.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/Ragdoll/Ragdoll.h>
#include <Jolt/Skeleton/Skeleton.h>
#include <Jolt/RegisterTypes.h>

#include <bit>
#include <chrono>
#include <cstdarg>
#include <format>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace kairn {
namespace {

constexpr float kStep = 1.f / 60.f;
constexpr int kMaxSteps = 4;

// Vehicles and character inner bodies don't touch each other: an inner body is kinematic and would shove a car with
// unlimited force. Characters still meet cars through their controllers (blocked by them, pushed along by them).
// Ragdoll parts collide with everything but send no contact events (a tumbling body would flood on_contact).
constexpr JPH::ObjectLayer kStaticLayer = 0, kMovingLayer = 1, kVehicleLayer = 2, kCharacterLayer = 3, kRagdollLayer = 4;
const JPH::BroadPhaseLayer kStaticBP(0), kMovingBP(1);

class BPLayers final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override { return 2; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer l) const override { return l == kStaticLayer ? kStaticBP : kMovingBP; }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer l) const override { return l == kStaticBP ? "static" : "moving"; }
#endif
};

class ObjectVsBP final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer l, JPH::BroadPhaseLayer bp) const override { return l != kStaticLayer || bp == kMovingBP; }
};

class ObjectPairs final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
        if (a == kStaticLayer && b == kStaticLayer) return false;
        if ((a == kVehicleLayer && b == kCharacterLayer) || (a == kCharacterLayer && b == kVehicleLayer)) return false;
        // A character's inner body is kinematic too: it would shove ragdolls (its own, the frame it goes limp,
        // included). Controllers still meet ragdoll bodies, so people step around them.
        if ((a == kRagdollLayer && b == kCharacterLayer) || (a == kCharacterLayer && b == kRagdollLayer)) return false;
        return true;
    }
};

class Contacts final : public JPH::ContactListener {
public:
    void OnContactAdded(const JPH::Body& b1, const JPH::Body& b2, const JPH::ContactManifold& m, JPH::ContactSettings&) override {
        if (b1.GetObjectLayer() == kRagdollLayer || b2.GetObjectLayer() == kRagdollLayer) return;
        float speed = std::abs((b2.GetLinearVelocity() - b1.GetLinearVelocity()).Dot(m.mWorldSpaceNormal));
        if (speed < 0.5f) return; // resting contacts are noise
        std::lock_guard lock(mu);
        JPH::RVec3 p = m.mBaseOffset + m.mRelativeContactPointsOn1[0];
        events.push_back({PhysicsEvent::Contact, b1.GetUserData(), b2.GetUserData(), speed, {(float)p.GetX(), (float)p.GetY(), (float)p.GetZ()}});
    }
    std::mutex mu;
    std::vector<PhysicsEvent> events;
};

class IgnoreEntity final : public JPH::BodyFilter {
public:
    explicit IgnoreEntity(uint64_t e) : entity(e) {}
    bool ShouldCollideLocked(const JPH::Body& b) const override { return entity == 0 || b.GetUserData() != entity; }
    uint64_t entity;
};

JPH::Vec3 toJ(float3 v) { return {v.x, v.y, v.z}; }
JPH::Quat toJ(quat q) { return {q.x, q.y, q.z, q.w}; }
float3 fromJ(JPH::Vec3Arg v) { return {v.GetX(), v.GetY(), v.GetZ()}; }
quat fromJ(JPH::QuatArg q) { return {q.GetX(), q.GetY(), q.GetZ(), q.GetW()}; }

float angleDelta(float from, float to) {
    float d = std::fmod(to - from + 540.f, 360.f) - 180.f;
    return d;
}

void traceImpl(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof buf, fmt, args);
    va_end(args);
    log::info("physics", "jolt: {}", buf);
}

void initJoltOnce() {
    static bool done = false;
    if (done) return;
    done = true;
    JPH::RegisterDefaultAllocator();
    JPH::Trace = traceImpl;
    JPH::Factory::sInstance = new JPH::Factory();
    JPH::RegisterTypes();
}

struct BodyRec {
    JPH::BodyID id;
    size_t hash = 0;
    // What the body was built from: compared each frame instead of re-hashing (10k+ static bodies must be cheap).
    Body body;
    float3 scale;
    int prim = -1;
    std::string modelPath;
    float3 pos;
    quat rot;
    BodyType type = BodyType::Static;
    bool kinematicMoving = false;
    bool seen = false;
};

struct CharRec {
    JPH::Ref<JPH::CharacterVirtual> ch;
    JPH::RefConst<JPH::Shape> standing, low;
    bool crouched = false, wantsLow = false;
    size_t hash = 0;
    Character params;
    float3 pos;
    quat rot;
    float yaw = 0;
    CharacterControl ctl;
    float jumpBuffer = 0, coyote = 0, fallSpeed = 0, struckCooldown = 0;
    float water = 0; // feet below the water surface (m)
    bool grounded = true, seen = false, swimming = false, frozen = false;
    bool root = false;   // root motion this frame (Physics::rootMotion)
    bool remote = false; // owned by another engine (net): placed where the Transform says, never stepped
    float3 rootVel;
    float rootYaw = 0;
};

struct VehRec {
    JPH::BodyID id;
    JPH::Ref<JPH::VehicleConstraint> vc;
    Vehicle params;
    uint64_t modelSerial = 0;
    float3 pos;
    quat rot;
    VehicleControl ctl;
    std::vector<int> wheelJoints;
    std::vector<float3> hubs;
    std::vector<float> rightSign; // per wheel: which way the wheel's X axis points for GetWheelLocalTransform
    std::vector<float> tireFactors; // stable during each Jolt step, indexed by wheel
    float flood = 0;              // 0-1 water inside
    bool seen = false;
    bool remote = false;          // owned by another engine (net): kinematic, no vehicle constraint
};

} // namespace

struct Physics::Impl {
    BPLayers bpLayers;
    ObjectVsBP objectVsBP;
    ObjectPairs objectPairs;
    Contacts contacts;
    std::unique_ptr<JPH::TempAllocatorImpl> temp;
    std::unique_ptr<JPH::JobSystemThreadPool> jobs;
    JPH::PhysicsSystem system;
    std::unordered_map<uint64_t, BodyRec> bodies;
    std::unordered_map<uint64_t, CharRec> chars;
    std::unordered_map<uint64_t, VehRec> vehicles;
    std::unordered_map<uint64_t, float3> pendingVel; // setVelocity before the controller or vehicle exists
    struct RagSettings {
        std::shared_ptr<const RagdollPlan> plan;
        JPH::Ref<JPH::RagdollSettings> settings;
        std::vector<float> maxTorque; // per part: what tone 1 can apply at its joint (N·m)
    };
    struct RagRec {
        std::shared_ptr<const RagdollPlan> plan;
        JPH::Ref<JPH::Ragdoll> rd;
        const RagSettings* settings = nullptr;
    };
    std::unordered_map<uint64_t, RagRec> ragdolls;
    // Jolt settings per plan (plans are cached and shared by ragdoll.cpp, so this stays small).
    std::unordered_map<const RagdollPlan*, RagSettings> ragSettings;
    JPH::CollisionGroup::GroupID nextRagGroup = 1;
    void buildRagdoll(const RagdollPlan& plan, RagSettings& out);
    std::unordered_map<size_t, JPH::RefConst<JPH::Shape>> shapes;
    std::unordered_set<size_t> reported; // shape errors already logged
    std::vector<PhysicsEvent> events;
    float accumulator = 0, lastMs = 0;
    std::vector<JPH::BodyID> terrainBodies;
    uint64_t terrainRevision = 0;

    void syncTerrain(const TerrainData* t) {
        uint64_t rev = t && t->desc.collision ? t->revision : 0;
        if (rev == terrainRevision) return;
        JPH::BodyInterface& bi = system.GetBodyInterface();
        for (JPH::BodyID id : terrainBodies) {
            bi.RemoveBody(id);
            bi.DestroyBody(id);
        }
        terrainBodies.clear();
        terrainRevision = rev;
        staticChanges.all = true;
        if (!rev) return;
        // Tiles of 255 cells (256 samples, a multiple of the heightfield block size); samples past the edge are holes.
        constexpr uint32_t kTile = 255, kSamples = kTile + 1;
        uint32_t cells = t->n - 1, tiles = (cells + kTile - 1) / kTile;
        std::vector<float> samples(kSamples * kSamples);
        for (uint32_t tz = 0; tz < tiles; ++tz)
            for (uint32_t tx = 0; tx < tiles; ++tx) {
                for (uint32_t z = 0; z < kSamples; ++z)
                    for (uint32_t x = 0; x < kSamples; ++x) {
                        uint32_t gx = tx * kTile + x, gz = tz * kTile + z;
                        samples[z * kSamples + x] =
                            gx < t->n && gz < t->n ? t->heights[(size_t)gz * t->n + gx] : JPH::HeightFieldShapeConstants::cNoCollisionValue;
                    }
                float sp = t->desc.spacing;
                JPH::HeightFieldShapeSettings hs(samples.data(), JPH::Vec3(t->origin.x + tx * kTile * sp, 0, t->origin.y + tz * kTile * sp),
                                                 JPH::Vec3(sp, 1, sp), kSamples);
                hs.mBlockSize = 4;
                auto res = hs.Create();
                if (res.HasError()) {
                    log::error("physics", "terrain tile {},{}: {}", tx, tz, res.GetError().c_str());
                    continue;
                }
                JPH::BodyCreationSettings bs(res.Get(), JPH::RVec3::sZero(), JPH::Quat::sIdentity(), JPH::EMotionType::Static,
                                             kStaticLayer);
                bs.mFriction = 0.8f;
                bs.mUserData = kTerrainBodyId;
                terrainBodies.push_back(bi.CreateAndAddBody(bs, JPH::EActivation::DontActivate));
            }
    }

    JPH::RefConst<JPH::Shape> makeShape(const Body& b, float3 scale, const Primitive* prim, const Model* geom,
                                        std::string& err);
    void sync(World& world, Assets& assets, float stepTime);
    void stepCharacter(uint64_t id, CharRec& r, float h);
    void stepWater(float h);
    uint32_t inWater = 0;
    void writeBack(World& world);
    Physics::StaticChanges staticChanges;
    void markStatic(JPH::BodyID id) {
        JPH::BodyInterface& bi = system.GetBodyInterface();
        if (bi.GetMotionType(id) != JPH::EMotionType::Static) return;
        JPH::AABox b = bi.GetTransformedShape(id).GetWorldSpaceBounds();
        staticChanges.boxes.push_back({fromJ(JPH::Vec3(b.mMin)), fromJ(JPH::Vec3(b.mMax))});
    }
    void removeVehicle(VehRec& r) {
        JPH::BodyInterface& bi = system.GetBodyInterface();
        if (r.vc) {
            if (!r.remote) { // (a remote vehicle's constraint is already out)
                system.RemoveStepListener(r.vc);
                system.RemoveConstraint(r.vc);
            }
            r.vc = nullptr;
        }
        if (!r.id.IsInvalid()) {
            bi.RemoveBody(r.id);
            bi.DestroyBody(r.id);
            r.id = JPH::BodyID();
        }
    }
    bool makeVehicle(uint64_t id, VehRec& r, const Transform& t, const Vehicle& v, const Model& model);
    // Owned by another engine: kinematic and without its vehicle constraint (and back).
    void setVehicleRemote(VehRec& r, bool remote) {
        if (r.remote == remote || !r.vc) return;
        r.remote = remote;
        JPH::BodyInterface& bi = system.GetBodyInterface();
        if (remote) {
            system.RemoveStepListener(r.vc);
            system.RemoveConstraint(r.vc);
            bi.SetMotionType(r.id, JPH::EMotionType::Kinematic, JPH::EActivation::Activate);
        }
        // (back to local: sync() makes the vehicle again)
    }
    void removeBody(BodyRec& r) {
        JPH::BodyInterface& bi = system.GetBodyInterface();
        markStatic(r.id);
        bi.RemoveBody(r.id);
        bi.DestroyBody(r.id);
    }
};

// A Jolt wheeled vehicle from the model: chassis box from its bounds above the wheels, wheels from its wheel_*
// joints (or the corners of its bounds), selectable driven axles and anti-roll bars.
bool Physics::Impl::makeVehicle(uint64_t id, VehRec& r, const Transform& t, const Vehicle& v, const Model& model) {
    JPH::BodyInterface& bi = system.GetBodyInterface();
    float3 lo = model.boundsMin, hi = model.boundsMax;
    struct W {
        float3 hub;
        int joint;
        bool front, left;
    };
    std::vector<W> wheels;
    if (model.skin)
        for (size_t j = 0; j < model.skin->joints.size(); ++j) {
            const Joint& jt = model.skin->joints[j];
            if (jt.name.rfind("wheel", 0) != 0) continue;
            float4x4 bind = inverse(jt.inverseBind);
            float3 hub{bind.m[3][0], bind.m[3][1], bind.m[3][2]};
            wheels.push_back({hub, (int)j, hub.z < 0, hub.x < 0});
        }
    if (wheels.size() < 3) { // no wheel joints: corners of the bounds
        wheels.clear();
        float r0 = std::clamp((hi.y - lo.y) * 0.22f, 0.2f, 0.6f);
        float hx = (hi.x - lo.x) * 0.5f - 0.12f, hz = (hi.z - lo.z) * 0.5f * 0.62f;
        float cx = (hi.x + lo.x) * 0.5f, cz = (hi.z + lo.z) * 0.5f;
        for (int k = 0; k < 4; ++k) {
            bool front = k < 2, left = (k & 1) == 0;
            wheels.push_back({{cx + (left ? -hx : hx), lo.y + r0, cz + (front ? -hz : hz)}, -1, front, left});
        }
    }
    // Order: front left, front right, rear left, rear right.
    std::stable_sort(wheels.begin(), wheels.end(), [](const W& a, const W& b) {
        return a.front != b.front ? a.front : (a.left != b.left ? a.left : false);
    });
    float radius = std::clamp(wheels[0].hub.y - lo.y, 0.15f, 1.5f);
    float clearance = lo.y + radius * 0.9f;
    float3 half{std::max(0.2f, (hi.x - lo.x) * 0.5f * 0.96f), std::max(0.15f, (hi.y - clearance) * 0.5f),
                std::max(0.4f, (hi.z - lo.z) * 0.5f * 0.98f)};
    float3 center{(hi.x + lo.x) * 0.5f, clearance + half.y, (hi.z + lo.z) * 0.5f};
    JPH::Ref<JPH::Shape> box =
        JPH::RotatedTranslatedShapeSettings(toJ(center), JPH::Quat::sIdentity(), new JPH::BoxShape(toJ(half), 0.05f))
            .Create()
            .Get();
    // Move the static balance rearward with the driven axle. Keep legacy default geometry.
    float rear = wheels.size() >= 4 ? v.rearDrive : 0.f;
    JPH::RefConst<JPH::Shape> shape =
        JPH::OffsetCenterOfMassShapeSettings(JPH::Vec3(0, -half.y * 0.8f, half.z * (0.12f * rear - 0.1f)), box).Create().Get();
    JPH::BodyCreationSettings bs(shape, toJ(t.pos), toJ(normalize(t.rot)), JPH::EMotionType::Dynamic, kVehicleLayer);
    bs.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
    bs.mMassPropertiesOverride.mMass = v.mass;
    bs.mUserData = id;
    bs.mMotionQuality = JPH::EMotionQuality::LinearCast;
    bs.mFriction = 0.4f;
    JPH::Body* body = bi.CreateBody(bs);
    if (!body) return false;

    JPH::VehicleConstraintSettings vs;
    vs.mUp = JPH::Vec3(0, 1, 0);
    vs.mForward = JPH::Vec3(0, 0, -1);
    vs.mMaxPitchRollAngle = JPH::DegreesToRadians(60.f);
    constexpr float kAttach = 0.25f; // suspension attaches this far above the rest hub; it settles about there
    for (const W& w : wheels) {
        auto* ws = new JPH::WheelSettingsWV;
        ws->mPosition = toJ(w.hub + float3{0, kAttach, 0});
        ws->mWheelForward = JPH::Vec3(0, 0, -1);
        ws->mSuspensionMinLength = 0.05f;
        ws->mSuspensionMaxLength = kAttach + 0.11f; // + the static spring deflection at 1.5 Hz
        if (v.springHz != 1.5f) {
            ws->mSuspensionSpring.mFrequency = v.springHz;
            ws->mSuspensionSpring.mDamping = 0.68f;
            // Keep the authored ride height as stiffness changes: static deflection = g / omega^2.
            float omega = 6.2831853f * v.springHz;
            ws->mSuspensionMaxLength = kAttach + 9.81f / (omega * omega);
        }
        if (v.roadGrip > 0) {
            ws->mMaxBrakeTorque = v.mass * radius * (w.front ? 3.65f : 2.15f);
        }
        ws->mRadius = radius;
        ws->mWidth = v.roadGrip > 0 ? 0.25f : 0.22f;
        ws->mMaxSteerAngle = w.front ? JPH::DegreesToRadians(v.steer) : 0.f;
        ws->mMaxHandBrakeTorque = w.front ? 0.f : 4000.f;
        vs.mWheels.push_back(ws);
        r.wheelJoints.push_back(w.joint);
        r.hubs.push_back(w.hub);
    }
    auto* cs = new JPH::WheeledVehicleControllerSettings;
    cs->mEngine.mMaxTorque = v.torque;
    if (v.sportAuto) {
        // Closer ratios keep the engine in its torque band through an upshift.
        cs->mEngine.mMaxRPM = 7200.f;
        cs->mEngine.mInertia = 0.27f;
        cs->mEngine.mAngularDamping = 0.065f;
        auto& box = cs->mTransmission;
        box.mGearRatios = {3.55f, 2.4f, 1.76f, 1.36f, 1.05f, 0.82f};
        box.mSwitchTime = 0.14f;
        box.mClutchReleaseTime = 0.12f;
        box.mShiftUpRPM = 6500.f;
        box.mShiftDownRPM = 2800.f;
    }
    auto axle = [&](int first, float fraction) {
        if (fraction <= 0.f) return;
        auto& diff = cs->mDifferentials.emplace_back();
        diff.mLeftWheel = first;
        diff.mRightWheel = first + 1;
        diff.mEngineTorqueRatio = fraction;
    };
    axle(0, 1.f - rear);
    axle(2, rear);
    vs.mController = cs;
    if (wheels.size() >= 4) {
        vs.mAntiRollBars.resize(2);
        vs.mAntiRollBars[0].mLeftWheel = 0, vs.mAntiRollBars[0].mRightWheel = 1;
        vs.mAntiRollBars[1].mLeftWheel = 2, vs.mAntiRollBars[1].mRightWheel = 3;
    }
    if (v.roadGrip > 0 && vs.mAntiRollBars.size() == 2) {
        vs.mAntiRollBars[0].mStiffness = v.mass * 6.f;
        vs.mAntiRollBars[1].mStiffness = v.mass * 4.5f;
    }
    r.tireFactors.assign(wheels.size(), 1.f);
    r.vc = new JPH::VehicleConstraint(*body, vs);
    r.vc->SetVehicleCollisionTester(new JPH::VehicleCollisionTesterCastCylinder(kVehicleLayer, 0.05f));
    // Tire grip on a surface: full on anything ordinary (friction 0.5 and up: asphalt, terrain, concrete), scaled
    // down on slippery ones. (Jolt's default, sqrt(tire x surface), leaves a car on asphalt with 70% of its grip.)
    r.vc->SetCombineFriction([&r](JPH::uint wheel, float& longitudinal, float& lateral, const JPH::Body& ground, const JPH::SubShapeID&) {
        float k = r.tireFactors[wheel] * std::min(1.f, ground.GetFriction() / 0.5f);
        longitudinal *= k;
        lateral *= k;
    });
    system.AddConstraint(r.vc);
    system.AddStepListener(r.vc);
    bi.AddBody(body->GetID(), JPH::EActivation::Activate);
    r.id = body->GetID();
    for (size_t i = 0; i < wheels.size(); ++i) {
        JPH::Mat44 m = r.vc->GetWheelLocalTransform((JPH::uint)i, JPH::Vec3(1, 0, 0), JPH::Vec3(0, 1, 0));
        r.rightSign.push_back(m.GetAxisX().GetX() < 0 ? -1.f : 1.f);
    }
    r.params = v;
    r.modelSerial = model.serial;
    r.pos = t.pos;
    r.rot = t.rot;
    return true;
}

JPH::RefConst<JPH::Shape> Physics::Impl::makeShape(const Body& b, float3 scale, const Primitive* prim, const Model* geom,
                                                  std::string& err) {
    ShapeKind kind = b.shape;
    bool dynamic = b.type == BodyType::Dynamic;
    if (kind == ShapeKind::Auto) {
        if (prim) kind = prim->kind == PrimitiveKind::Sphere ? ShapeKind::Sphere : ShapeKind::Box;
        else if (geom) kind = dynamic ? ShapeKind::Hull : ShapeKind::Mesh;
        else kind = ShapeKind::Box;
    }
    // Local bounds of what the entity draws.
    float3 bmin{-0.5f, -0.5f, -0.5f}, bmax{0.5f, 0.5f, 0.5f};
    if (prim && prim->kind == PrimitiveKind::Plane) {
        bmin = {-0.5f, -0.1f, -0.5f}; // planes get a thin slab under their surface
        bmax = {0.5f, 0.f, 0.5f};
    } else if (!prim && geom) {
        bmin = geom->boundsMin;
        bmax = geom->boundsMax;
    }
    bool explicitSize = !(b.size == float3{});
    float3 center = explicitSize ? float3{} : (bmin + bmax) * 0.5f;
    if (explicitSize && !prim && geom) {
        // A hand-sized shape on a model stands on the model's base (e.g. a capsule trunk under a tree's crown).
        float tall = kind == ShapeKind::Sphere ? 2 * b.size.x : b.size.y;
        center = {0, bmin.y + tall * 0.5f, 0};
    }
    float3 ext = bmax - bmin;
    float3 s{std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)};
    float smax = std::max(s.x, std::max(s.y, s.z));

    JPH::RefConst<JPH::Shape> shape;
    switch (kind) {
    case ShapeKind::Box: {
        float3 half = (explicitSize ? b.size : ext) * s * 0.5f;
        half = max(half, float3{0.005f, 0.005f, 0.005f});
        float cr = std::min(0.05f, std::min(half.x, std::min(half.y, half.z)) * 0.5f);
        shape = new JPH::BoxShape(toJ(half), cr);
        break;
    }
    case ShapeKind::Sphere: {
        float r = (b.size.x > 0 ? b.size.x : std::max(ext.x, std::max(ext.y, ext.z)) * 0.5f) * smax;
        shape = new JPH::SphereShape(std::max(r, 0.005f));
        break;
    }
    case ShapeKind::Capsule: {
        float r = (b.size.x > 0 ? b.size.x : std::max(ext.x, ext.z) * 0.5f) * std::max(s.x, s.z);
        float h = (b.size.y > 0 ? b.size.y : ext.y) * s.y;
        r = std::max(r, 0.005f);
        shape = new JPH::CapsuleShape(std::max(0.005f, h * 0.5f - r), r);
        break;
    }
    case ShapeKind::Mesh:
    case ShapeKind::Hull: {
        if (!geom || geom->collisionVerts.empty()) {
            err = "no geometry for a mesh/hull shape (model not loaded?)";
            return nullptr;
        }
        const auto& verts = geom->collisionVerts;
        if (kind == ShapeKind::Mesh) {
            JPH::VertexList vl;
            vl.reserve(verts.size());
            for (const float3& v : verts) vl.push_back(JPH::Float3(v.x * scale.x, v.y * scale.y, v.z * scale.z));
            bool mirrored = scale.x * scale.y * scale.z < 0;
            JPH::IndexedTriangleList tris;
            const auto& idx = geom->collisionIndices;
            tris.reserve(idx.size() / 3);
            for (size_t i = 0; i + 2 < idx.size(); i += 3)
                tris.push_back(mirrored ? JPH::IndexedTriangle(idx[i], idx[i + 2], idx[i + 1], 0)
                                        : JPH::IndexedTriangle(idx[i], idx[i + 1], idx[i + 2], 0));
            JPH::MeshShapeSettings ms(std::move(vl), std::move(tris));
            auto r = ms.Create();
            if (r.HasError()) {
                err = std::string("mesh shape: ") + r.GetError().c_str();
                return nullptr;
            }
            shape = r.Get();
        } else {
            JPH::Array<JPH::Vec3> pts;
            size_t stride = std::max<size_t>(1, verts.size() / 1500);
            for (size_t i = 0; i < verts.size(); i += stride) pts.push_back(toJ(verts[i] * scale));
            JPH::ConvexHullShapeSettings hs(pts);
            auto r = hs.Create();
            if (r.HasError()) {
                err = std::string("hull shape: ") + r.GetError().c_str();
                return nullptr;
            }
            shape = r.Get();
        }
        center = {}; // geometry is already in entity space
        break;
    }
    case ShapeKind::Auto:
        break;
    }
    if (!(center == float3{})) {
        auto r = JPH::RotatedTranslatedShapeSettings(toJ(center * scale), JPH::Quat::sIdentity(), shape).Create();
        if (r.HasError()) {
            err = r.GetError().c_str();
            return nullptr;
        }
        shape = r.Get();
    }
    return shape;
}

void Physics::Impl::sync(World& world, Assets& assets, float stepTime) {
    JPH::BodyInterface& bi = system.GetBodyInterface();
    for (auto& [_, r] : bodies) r.seen = false;
    for (auto& [_, r] : chars) r.seen = false;
    int added = 0;

    // Vehicles.
    for (auto& [_, r] : vehicles) r.seen = false;
    world.ecs().each([&](flecs::entity e, const Transform& t, const Vehicle& v, const ModelRef& m) {
        if (e.has<Simplified>()) return; // a far AI car moved along its lane (traffic.cpp)
        uint64_t id = e.id();
        const Model* model = assets.model(m.path);
        if (!model || !model->error.empty()) return; // loading (or broken: the model reports it)
        VehRec& r = vehicles[id];
        r.seen = true;
        bool remote = e.has<Remote>();
        // (back from remote: a fresh vehicle; re-adding the old constraint left its transmission stuck in neutral)
        if (!r.vc || !r.params.sameHandling(v) || r.modelSerial != model->serial || (r.remote && !remote)) {
            removeVehicle(r);
            VehicleControl keep = r.ctl;
            r = VehRec{};
            r.seen = true;
            r.ctl = keep;
            if (!makeVehicle(id, r, t, v, *model)) log::error("physics", "entity '{}': body limit reached", e.name().c_str());
            else if (auto pv = pendingVel.find(id); pv != pendingVel.end()) {
                bi.SetLinearVelocity(r.id, toJ(pv->second));
                pendingVel.erase(pv);
            }
            if (r.vc) setVehicleRemote(r, remote);
            return;
        }
        if (remote != r.remote) setVehicleRemote(r, remote);
        if (r.remote) { // another engine drives it: follow where it is said to be, pushing what it meets
            if (!(t.pos == r.pos) || !(t.rot == r.rot)) {
                if (stepTime > 0) bi.MoveKinematic(r.id, toJ(t.pos), toJ(normalize(t.rot)), stepTime);
                else bi.SetPositionAndRotation(r.id, toJ(t.pos), toJ(normalize(t.rot)), JPH::EActivation::Activate);
                r.pos = t.pos;
                r.rot = t.rot;
            }
            return;
        }
        if (!(t.pos == r.pos) || !(t.rot == r.rot)) { // moved from outside: teleport
            bi.SetPositionAndRotation(r.id, toJ(t.pos), toJ(normalize(t.rot)), JPH::EActivation::Activate);
            bi.SetLinearAndAngularVelocity(r.id, JPH::Vec3::sZero(), JPH::Vec3::sZero());
            r.pos = t.pos;
            r.rot = t.rot;
        }
    });
    for (auto it = vehicles.begin(); it != vehicles.end();) {
        if (!it->second.seen) {
            removeVehicle(it->second);
            it = vehicles.erase(it);
        } else {
            ++it;
        }
    }

    // Characters (not while sitting in a vehicle).
    world.ecs().each([&](flecs::entity e, const Transform& t, const Character& c) {
        if (e.has<Driving>() || e.has<Ragdolled>() || e.has<Simplified>()) return;
        uint64_t id = e.id();
        size_t hash = std::hash<std::string>{}(std::format("{} {}", c.height, c.radius));
        CharRec& r = chars[id];
        r.seen = true;
        r.params = c;
        r.remote = e.has<Remote>();
        r.frozen = e.has<GettingUp>(); // playing a get-up clip: stays put whatever its brain or the player says
        if (!r.ch || r.hash != hash) {
            r.ch = nullptr; // removes the old inner body
            auto settings = new JPH::CharacterVirtualSettings();
            float halfCyl = std::max(0.01f, c.height * 0.5f - c.radius);
            JPH::RefConst<JPH::Shape> capsule =
                JPH::RotatedTranslatedShapeSettings(JPH::Vec3(0, c.height * 0.5f, 0), JPH::Quat::sIdentity(),
                                                    new JPH::CapsuleShape(halfCyl, c.radius))
                    .Create()
                    .Get();
            settings->mShape = capsule;
            r.standing = capsule;
            r.low = nullptr;
            r.crouched = r.wantsLow = false;
            settings->mMaxSlopeAngle = JPH::DegreesToRadians(50.f);
            settings->mSupportingVolume = JPH::Plane(JPH::Vec3::sAxisY(), -c.radius);
            settings->mInnerBodyShape = capsule; // lets rigid bodies and rays hit the character
            settings->mInnerBodyLayer = kCharacterLayer;
            r.yaw = eulerFromQuat(t.rot).y;
            r.ch = new JPH::CharacterVirtual(settings, toJ(t.pos), toJ(quatFromEuler({0, r.yaw, 0})), id, &system);
            r.hash = hash;
            r.pos = t.pos;
            r.rot = t.rot;
            r.grounded = true;
            r.fallSpeed = 0;
            if (auto pv = pendingVel.find(id); pv != pendingVel.end()) {
                r.ch->SetLinearVelocity(toJ(pv->second));
                pendingVel.erase(pv);
            }
        } else if (!(t.pos == r.pos) || !(t.rot == r.rot)) { // moved from outside: teleport
            r.wantsLow = false;
            if (c.shoulder) r.coyote = r.jumpBuffer = r.fallSpeed = 0;
            r.ch->SetPosition(toJ(t.pos));
            r.ch->SetLinearVelocity(JPH::Vec3::sZero());
            r.yaw = eulerFromQuat(t.rot).y;
            r.pos = t.pos;
            r.rot = t.rot;
        }
    });

    // Rigid bodies.
    std::vector<JPH::BodyID> newBodies;
    world.ecs().each([&](flecs::entity e, const Transform& t, const Body& b) {
        if (e.has<Character>() || e.has<Vehicle>()) return; // those make their own collision
        uint64_t id = e.id();
        const Primitive* prim = e.try_get<Primitive>();
        const ModelRef* mref = e.try_get<ModelRef>();
        int primKind = prim ? (int)prim->kind : -1;
        auto it = bodies.find(id);
        bool same = it != bodies.end() && it->second.body == b && it->second.scale == t.scale &&
                    it->second.prim == primKind && (prim || !mref || it->second.modelPath == mref->path);
        if (!same) {
            const Model* model = mref && !prim ? assets.model(mref->path) : nullptr;
            if (model && !model->error.empty()) model = nullptr;
            const Model* geom = prim ? assets.primitive(prim->kind) : model;
            auto mix = [](size_t h, size_t v) { return h ^ (v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2)); };
            auto fb = [](float f) { return (size_t)std::bit_cast<uint32_t>(f); };
            size_t hash = (size_t)b.type;
            for (size_t v : {(size_t)b.shape, fb(b.size.x), fb(b.size.y), fb(b.size.z), fb(t.scale.x), fb(t.scale.y),
                             fb(t.scale.z), fb(b.mass), fb(b.friction), fb(b.restitution), (size_t)(primKind + 1),
                             (size_t)(uintptr_t)geom})
                hash = mix(hash, v);

            if (it != bodies.end()) {
                removeBody(it->second);
                bodies.erase(it);
            }
            if (mref && !prim && !geom) return; // model still loading: build the body once it is there
            JPH::RefConst<JPH::Shape> shape;
            if (auto sc = shapes.find(hash); sc != shapes.end()) shape = sc->second;
            else {
                std::string err;
                shape = makeShape(b, t.scale, prim, geom, err);
                if (!shape) {
                    if (reported.insert(hash).second)
                        log::error("physics", "entity '{}': {}", e.name().c_str(), err);
                    return;
                }
                shapes[hash] = shape;
            }
            JPH::EMotionType motion = b.type == BodyType::Dynamic   ? JPH::EMotionType::Dynamic
                                      : b.type == BodyType::Kinematic ? JPH::EMotionType::Kinematic
                                                                      : JPH::EMotionType::Static;
            JPH::BodyCreationSettings s(shape, toJ(t.pos), toJ(normalize(t.rot)), motion,
                                        b.type == BodyType::Static ? kStaticLayer : kMovingLayer);
            s.mFriction = b.friction;
            s.mRestitution = b.restitution;
            s.mUserData = id;
            if (b.type == BodyType::Dynamic) {
                s.mMotionQuality = JPH::EMotionQuality::LinearCast; // no tunneling for small fast objects
                if (b.mass > 0) {
                    s.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
                    s.mMassPropertiesOverride.mMass = b.mass;
                }
            } else if (b.type == BodyType::Kinematic) {
                s.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
                s.mMassPropertiesOverride.mMass = 1;
                s.mMassPropertiesOverride.mInertia = JPH::Mat44::sIdentity();
            }
            JPH::Body* body = bi.CreateBody(s);
            if (!body) {
                log::error("physics", "entity '{}': body limit reached", e.name().c_str());
                return;
            }
            newBodies.push_back(body->GetID());
            BodyRec rec;
            rec.id = body->GetID();
            rec.hash = hash;
            rec.body = b;
            rec.scale = t.scale;
            rec.prim = primKind;
            if (mref) rec.modelPath = mref->path;
            rec.pos = t.pos;
            rec.rot = t.rot;
            rec.type = b.type;
            rec.seen = true;
            bodies[id] = std::move(rec);
            ++added;
            return;
        }
        BodyRec& r = it->second;
        r.seen = true;
        bool moved = !(t.pos == r.pos) || !(t.rot == r.rot);
        if (r.type == BodyType::Kinematic) {
            if (moved && stepTime > 0) {
                bi.MoveKinematic(r.id, toJ(t.pos), toJ(normalize(t.rot)), stepTime); // pushes what it touches
                r.kinematicMoving = true;
            } else if (moved) {
                bi.SetPositionAndRotation(r.id, toJ(t.pos), toJ(normalize(t.rot)), JPH::EActivation::Activate);
            } else if (r.kinematicMoving) {
                bi.SetLinearAndAngularVelocity(r.id, JPH::Vec3::sZero(), JPH::Vec3::sZero());
                r.kinematicMoving = false;
            }
        } else if (moved) { // static moved, or dynamic teleported
            markStatic(r.id);
            bi.SetPositionAndRotation(r.id, toJ(t.pos), toJ(normalize(t.rot)), JPH::EActivation::Activate);
            markStatic(r.id);
            if (r.type == BodyType::Dynamic) bi.SetLinearAndAngularVelocity(r.id, JPH::Vec3::sZero(), JPH::Vec3::sZero());
        }
        r.pos = t.pos;
        r.rot = t.rot;
    });

    for (auto it = bodies.begin(); it != bodies.end();) {
        if (!it->second.seen) {
            removeBody(it->second);
            it = bodies.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = chars.begin(); it != chars.end();) it = it->second.seen ? std::next(it) : chars.erase(it);
    if (!newBodies.empty()) {
        // Batch insert: much cheaper than adding one by one when a streamed cell brings hundreds of bodies.
        // Dynamic bodies start awake; the rest asleep.
        std::vector<JPH::BodyID> awake, asleep;
        for (JPH::BodyID id : newBodies) (bi.GetMotionType(id) == JPH::EMotionType::Dynamic ? awake : asleep).push_back(id);
        for (auto* list : {&awake, &asleep}) {
            if (list->empty()) continue;
            auto state = bi.AddBodiesPrepare(list->data(), (int)list->size());
            bi.AddBodiesFinalize(list->data(), (int)list->size(), state,
                                 list == &awake ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
        }
        for (JPH::BodyID id : newBodies) markStatic(id);
    }
    if (added > 2000) system.OptimizeBroadPhase(); // big initial loads only; it is costly
}

// Buoyancy and drag for dynamic bodies and vehicles in water (engine/water: the same waves the renderer draws).
// Bodies float by their density (mass / shape volume against water's 1000 kg/m^3); vehicles float on the air inside
// them, then flood and sink.
void Physics::Impl::stepWater(float h) {
    inWater = 0;
    if (water::bodies().empty()) return;
    JPH::BodyInterface& bi = system.GetBodyInterface();
    JPH::Vec3 g = system.GetGravity();
    auto apply = [&](JPH::BodyID id, float buoyancy, float linDrag, float angDrag, float* submergedFrac) -> bool {
        JPH::AABox box = bi.GetTransformedShape(id).GetWorldSpaceBounds();
        JPH::Vec3 c = box.GetCenter();
        auto s = water::surface(c.GetX(), c.GetZ());
        if (!s || box.mMin.GetY() > s->height) return false;
        if (!bi.IsActive(id)) {
            if (box.mMax.GetY() < s->height - 0.05f) return false; // resting on the bottom: let it sleep
            bi.ActivateBody(id); // floating things keep bobbing with the waves
        }
        JPH::BodyLockWrite lock(system.GetBodyLockInterface(), id);
        if (!lock.Succeeded()) return false;
        JPH::Body& b = lock.GetBody();
        if (buoyancy < 0) { // from its density
            float mass = 1.f / std::max(b.GetMotionProperties()->GetInverseMass(), 1e-6f);
            buoyancy = std::clamp(1000.f * b.GetShape()->GetVolume() / mass, 0.05f, 4.f);
        }
        JPH::RVec3 surface(c.GetX(), s->height, c.GetZ());
        JPH::Vec3 n = toJ(s->normal);
        if (submergedFrac) {
            float total, sub;
            JPH::Vec3 cob;
            b.GetSubmergedVolume(surface, n, total, sub, cob);
            *submergedFrac = total > 0 ? sub / total : 0;
        }
        return b.ApplyBuoyancyImpulse(surface, n, buoyancy, linDrag, angDrag, JPH::Vec3::sZero(), g, h);
    };
    for (auto& [id, r] : bodies) {
        if (r.type != BodyType::Dynamic || r.id.IsInvalid() || !bi.IsAdded(r.id)) continue;
        inWater += apply(r.id, -1.f, 0.5f, 0.05f, nullptr);
    }
    for (auto& [id, r] : vehicles) {
        if (r.id.IsInvalid()) continue;
        float frac = 0;
        // Its shape is mostly air: about a third of it under water to float; flooded, it sinks.
        bool wet = apply(r.id, 3.f - 2.5f * r.flood, 0.4f, 0.1f, &frac);
        inWater += wet;
        if (wet && frac > 0.15f) r.flood = std::min(1.f, r.flood + h * std::min(1.f, frac * 2.f) / 25.f);
    }
    // People barely float: the chest and pelvis (lungs) a little more than the limbs, which hang.
    for (auto& [id, r] : ragdolls)
        for (size_t i = 0; i < r.rd->GetBodyCount(); ++i)
            inWater += apply(r.rd->GetBodyID((int)i), i < r.plan->parts.size() && r.plan->parts[i].torso ? 1.12f : 0.97f,
                             0.8f, 0.4f, nullptr);
}

void Physics::Impl::stepCharacter(uint64_t id, CharRec& r, float h) {
    JPH::CharacterVirtual& ch = *r.ch;
    const Character& p = r.params;
    float g = system.GetGravity().GetY();
    ch.UpdateGroundVelocity();
    bool grounded = ch.GetGroundState() == JPH::CharacterBase::EGroundState::OnGround;
    // Water: slower the deeper it gets (wading), and past chest height the character swims at the surface.
    float3 feet = fromJ(ch.GetPosition());
    auto ws = water::surface(feet.x, feet.z);
    r.water = ws ? std::max(0.f, ws->height - feet.y) : 0.f;
    float swimAt = p.height * 0.7f;
    r.swimming = r.water > (r.swimming ? swimAt - 0.15f : swimAt);
    if (r.swimming) grounded = false;
    const bool shoulder = p.player && p.shoulder && !r.swimming && !r.frozen && !r.root;
    if (r.ctl.toggleCrouch && grounded) r.wantsLow = !r.wantsLow;
    r.ctl.toggleCrouch = false;
    if (!shoulder || r.ctl.jump) r.wantsLow = false;
    if (r.crouched != r.wantsLow) {
        // Both shapes are anchored at the feet. Let Jolt veto standing until the head clears the roof.
        if (r.wantsLow && !r.low) {
            float half = std::max(p.radius + 0.025f, p.height * 0.35f);
            r.low = JPH::RotatedTranslatedShapeSettings(JPH::Vec3(0, half, 0), JPH::Quat::sIdentity(),
                                                        new JPH::CapsuleShape(half - p.radius, p.radius)).Create().Get();
        }
        const JPH::Shape* next = r.wantsLow ? r.low.GetPtr() : r.standing.GetPtr();
        if (ch.SetShape(next, 0.035f, system.GetDefaultBroadPhaseLayerFilter(kMovingLayer),
                        system.GetDefaultLayerFilter(kMovingLayer), {}, {}, *temp)) {
            ch.SetInnerBodyShape(next);
            r.crouched = r.wantsLow;
        }
    }
    if (r.crouched) r.ctl.jump = false;
    if (shoulder) g *= 2.1f;
    r.coyote = grounded ? 0.1f : r.coyote - h; // a short grace period to jump after leaving a ledge
    if (r.ctl.jump) {
        r.jumpBuffer = 0.15f; // a jump pressed just before landing still happens
        r.ctl.jump = false;
    } else {
        r.jumpBuffer -= h;
    }

    if (r.frozen) r.ctl = {}, r.jumpBuffer = 0;
    float mx = r.ctl.move.x, mz = r.ctl.move.y;
    float len = std::sqrt(mx * mx + mz * mz);
    if (len > 1) { mx /= len; mz /= len; }
    float speed = r.ctl.sprint ? p.sprintSpeed : p.speed;
    if (r.crouched) speed = p.speed * 0.52f;
    if (r.swimming) speed = r.ctl.sprint ? 2.f : 1.3f;
    else if (r.water > 0.25f) speed *= 1.f - 0.55f * std::min(1.f, (r.water - 0.25f) / std::max(swimAt - 0.25f, 0.1f));
    JPH::Vec3 desired(mx * speed, 0, mz * speed);
    if (r.root) desired = JPH::Vec3(r.rootVel.x, 0, r.rootVel.z); // the clip moves it
    JPH::Vec3 vel = ch.GetLinearVelocity();
    JPH::Vec3 horiz(vel.GetX(), 0, vel.GetZ());
    float accel = r.root ? 1e4f : r.swimming ? 4.f : grounded ? 45.f : 10.f;
    if (shoulder) {
        // Keep takeoff momentum when the stick is released. Steering in air is deliberately limited.
        accel = grounded ? (len < 0.01f ? 68.f : 54.f) : (len < 0.01f ? 1.8f : 9.f);
    }
    JPH::Vec3 d = desired - horiz;
    float dl = d.Length();
    if (dl > accel * h) d *= accel * h / dl;
    horiz += d;

    JPH::Vec3 ground = ch.GetGroundVelocity();
    JPH::Vec3 nv = grounded && vel.GetY() - ground.GetY() < 0.1f ? JPH::Vec3(0, ground.GetY(), 0) : JPH::Vec3(0, vel.GetY(), 0);
    bool jumped = false;
    if (r.jumpBuffer > 0 && r.coyote > 0 && p.jump > 0) {
        nv.SetY(ground.GetY() + std::sqrt(2.f * -g * p.jump));
        r.jumpBuffer = r.coyote = 0;
        jumped = true;
    }
    nv += JPH::Vec3(0, g * h, 0);
    if (r.swimming) {
        // Float with the head out: ease toward the swimming depth instead of falling; no jumping.
        float target = std::clamp((r.water - swimAt) * 2.5f, -1.5f, 1.5f);
        nv.SetY(vel.GetY() + (target - vel.GetY()) * std::min(1.f, h * 6.f));
        r.jumpBuffer = 0;
        jumped = false;
        r.fallSpeed = 0;
    }
    ch.SetLinearVelocity(nv + horiz);
    if (!grounded) r.fallSpeed = std::max(r.fallSpeed, -nv.GetY());

    float target = r.yaw;
    if (r.root) target = r.yaw + r.rootYaw * h;
    else if (r.ctl.yaw) target = *r.ctl.yaw;
    else if (desired.LengthSq() > 0.01f && horiz.Length() > 0.3f) target = std::atan2(-desired.GetX(), -desired.GetZ()) * kRadToDeg;
    float turn = r.ctl.yaw || r.root ? 1e6f : 720.f * h;
    r.yaw += std::clamp(angleDelta(r.yaw, target), -turn, turn);
    ch.SetRotation(toJ(quatFromEuler({0, r.yaw, 0})));

    JPH::CharacterVirtual::ExtendedUpdateSettings eus;
    if (r.swimming) { // nothing pulls a swimmer down onto the bottom
        eus.mStickToFloorStepDown = JPH::Vec3::sZero();
        eus.mWalkStairsStepUp = JPH::Vec3::sZero();
    }
    JPH::BodyFilter bodyFilter;
    JPH::ShapeFilter shapeFilter;
    ch.ExtendedUpdate(h, system.GetGravity(), eus, system.GetDefaultBroadPhaseLayerFilter(kMovingLayer),
                      system.GetDefaultLayerFilter(kMovingLayer), bodyFilter, shapeFilter, *temp);
    if (shoulder) {
        // CharacterVirtual keeps the requested velocity even when a wall stops the capsule.
        // Feed the resolved motion into the next step so leaving the wall doesn't restore a full sprint.
        float3 delta = (fromJ(ch.GetPosition()) - feet) * (1.f / h);
        JPH::Vec3 moved(delta.x, 0, delta.z);
        if (moved.LengthSq() < horiz.LengthSq()) {
            moved.SetY(ch.GetLinearVelocity().GetY());
            ch.SetLinearVelocity(moved);
        }
    }

    // Standing on a moving vehicle (run into, or jumped onto): nobody rides a roof; they fall off the nearer side.
    if (ch.GetGroundState() != JPH::CharacterBase::EGroundState::InAir)
        for (auto& [vid, v] : vehicles) {
            if (v.id != ch.GetGroundBodyID()) continue;
            JPH::BodyLockRead lock(system.GetBodyLockInterface(), v.id);
            if (!lock.Succeeded()) break;
            const JPH::Body& car = lock.GetBody();
            if (car.GetLinearVelocity().Length() < 2.f) break;
            JPH::Vec3 right = car.GetRotation() * JPH::Vec3(1, 0, 0);
            JPH::Vec3 rel = JPH::Vec3(ch.GetPosition() - car.GetPosition());
            float side = rel.Dot(right) >= 0 ? 1.f : -1.f;
            float half = car.GetShape()->GetLocalBounds().GetExtent().GetX();
            JPH::Vec3 flat = rel - right * rel.Dot(right);
            ch.SetPosition(car.GetPosition() + flat + right * (side * (half + 0.8f)));
            ch.SetLinearVelocity(right * (side * 2.f));
            break;
        }

    // Struck: something moving came at the character (a car, a thrown crate, a tumbling ragdoll). The speed is the
    // other body's own speed toward the character, so walking into a parked car isn't a strike.
    r.struckCooldown -= h;
    if (r.struckCooldown <= 0) {
        float best = 2.f;
        const JPH::CharacterContact* hit = nullptr;
        for (const auto& c : ch.GetActiveContacts()) {
            if (c.mMotionTypeB != JPH::EMotionType::Dynamic || c.mDistance > 0.05f || !c.mCharacterIDB.IsInvalid()) continue;
            float closing = c.mLinearVelocity.Dot(c.mContactNormal);
            if (closing > best) best = closing, hit = &c;
        }
        if (hit) {
            r.struckCooldown = 0.3f;
            events.push_back({PhysicsEvent::Struck, id, hit->mUserData, best,
                              {(float)hit->mPosition.GetX(), (float)hit->mPosition.GetY(), (float)hit->mPosition.GetZ()},
                              fromJ(hit->mLinearVelocity)});
        }
    }

    bool now = ch.GetGroundState() == JPH::CharacterBase::EGroundState::OnGround;
    if (jumped) events.push_back({PhysicsEvent::Jump, id});
    if (now && !r.grounded && r.fallSpeed > 2.f) events.push_back({PhysicsEvent::Land, id, 0, r.fallSpeed});
    if (now) r.fallSpeed = 0;
    r.grounded = now;
}

void Physics::Impl::writeBack(World& world) {
    JPH::BodyInterface& bi = system.GetBodyInterface();
    for (auto& [id, r] : bodies) {
        if (r.type != BodyType::Dynamic || !bi.IsActive(r.id)) continue;
        flecs::entity e(world.ecs(), id);
        if (!e.is_alive()) continue;
        JPH::RVec3 p;
        JPH::Quat q;
        bi.GetPositionAndRotation(r.id, p, q);
        Transform t = e.get<Transform>();
        t.pos = fromJ(p);
        t.rot = fromJ(q);
        e.set<Transform>(t);
        r.pos = t.pos;
        r.rot = t.rot;
    }
    for (auto& [id, r] : vehicles) {
        flecs::entity e(world.ecs(), id);
        if (!e.is_alive() || r.id.IsInvalid() || !bi.IsActive(r.id)) continue;
        JPH::RVec3 p;
        JPH::Quat q;
        bi.GetPositionAndRotation(r.id, p, q);
        Transform t = e.get<Transform>();
        t.pos = fromJ(p);
        t.rot = fromJ(q);
        e.set<Transform>(t);
        r.pos = t.pos;
        r.rot = t.rot;
    }
    for (auto& [id, r] : chars) {
        flecs::entity e(world.ecs(), id);
        if (!e.is_alive() || !r.ch || r.remote) continue; // (a remote character is where the net put it)
        Transform t = e.get<Transform>();
        t.pos = fromJ(r.ch->GetPosition());
        t.rot = quatFromEuler({0, r.yaw, 0});
        e.set<Transform>(t);
        r.pos = t.pos;
        r.rot = t.rot;
    }
}

Physics::Physics() : impl_(std::make_unique<Impl>()) {
    initJoltOnce();
    Impl& I = *impl_;
    I.temp = std::make_unique<JPH::TempAllocatorImpl>(16 * 1024 * 1024);
    int threads = std::max(1, (int)std::thread::hardware_concurrency() - 1);
    I.jobs = std::make_unique<JPH::JobSystemThreadPool>(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, threads);
    I.system.Init(65536, 0, 65536, 16384, I.bpLayers, I.objectVsBP, I.objectPairs);
    I.system.SetGravity(JPH::Vec3(0, -9.81f, 0));
    I.system.SetContactListener(&I.contacts);
}

Physics::~Physics() { clear(); }

void Physics::clear() {
    Impl& I = *impl_;
    for (auto& [_, r] : I.vehicles) I.removeVehicle(r);
    I.vehicles.clear();
    for (auto& [_, r] : I.bodies) I.removeBody(r);
    I.bodies.clear();
    I.chars.clear();
    for (auto& [_, r] : I.ragdolls) r.rd->RemoveFromPhysicsSystem();
    I.ragdolls.clear();
    I.accumulator = 0;
}

void Physics::step(World& world, Assets& assets, float dt) {
    auto t0 = std::chrono::steady_clock::now();
    Impl& I = *impl_;
    I.accumulator += dt;
    int steps = std::min(kMaxSteps, (int)((I.accumulator + 1e-4f) / kStep));
    I.syncTerrain(world.terrain.get());
    I.sync(world, assets, steps * kStep);
    for (int i = 0; i < steps; ++i) {
        for (auto& [id, r] : I.chars)
            if (r.ch && !r.remote) I.stepCharacter(id, r, kStep);
        for (auto& [id, r] : I.vehicles) {
            if (!r.vc || r.remote) continue;
            auto* c = static_cast<JPH::WheeledVehicleController*>(r.vc->GetController());
            const VehicleControl& v = r.ctl;
            if (r.params.roadGrip > 0.f) {
                // Sample each tire separately so dropping two wheels onto a shoulder changes the balance.
                auto& bodies = I.system.GetBodyInterface();
                float3 pos = fromJ(bodies.GetPosition(r.id));
                quat rot = fromJ(bodies.GetRotation(r.id));
                for (size_t j = 0; j < r.hubs.size(); ++j) {
                    float3 p = pos + rot.rotate(r.hubs[j]);
                    float road = world.terrain && !world.terrain->roadMask.empty()
                        ? world.terrain->roadMaskAt(p.x, p.z) / 255.f : 1.f;
                    r.tireFactors[j] = r.params.roadGrip * (0.54f + 0.46f * road) * (1.f - 0.24f * world.env.wetness);
                }
                auto velocity = bodies.GetLinearVelocity(r.id);
                if (velocity.LengthSq() > 1.f)
                    bodies.AddForce(r.id, velocity * (-0.42f * velocity.Length()), JPH::EActivation::DontActivate);
            }
            float brake = std::clamp(v.brake, 0.f, 1.f);
            if (v.throttle == 0) { // off the throttle: hold still when (nearly) stopped, else engine braking
                float speed = I.system.GetBodyInterface().GetLinearVelocity(r.id).Length();
                brake = std::max(brake, speed < 0.5f ? 1.f : 0.04f);
            }
            float throttle = r.flood > 0.3f ? 0.f : std::clamp(v.throttle, -1.f, 1.f); // a flooded engine is dead
            c->SetDriverInput(throttle, std::clamp(v.steer, -1.f, 1.f), brake, v.handbrake ? 1.f : 0.f);
            if (v.throttle != 0 || v.steer != 0) I.system.GetBodyInterface().ActivateBody(r.id);
        }
        I.stepWater(kStep);
        I.system.Update(kStep, 1, I.temp.get(), I.jobs.get());
        I.accumulator -= kStep;
    }
    if (I.accumulator > kStep) I.accumulator = 0; // too slow to keep up: drop time instead of spiraling
    for (auto& [id, r] : I.chars) r.root = false; // root motion is set again each frame it applies
    if (steps) I.writeBack(world);
    {
        std::lock_guard lock(I.contacts.mu);
        I.events.insert(I.events.end(), I.contacts.events.begin(), I.contacts.events.end());
        I.contacts.events.clear();
    }
    I.lastMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

namespace {
class OnlyLayers final : public JPH::ObjectLayerFilter {
public:
    explicit OnlyLayers(std::initializer_list<JPH::ObjectLayer> l) : layers(l) {}
    bool ShouldCollide(JPH::ObjectLayer l) const override {
        return std::find(layers.begin(), layers.end(), l) != layers.end();
    }
    std::vector<JPH::ObjectLayer> layers;
};
} // namespace

std::vector<std::pair<uint64_t, float3>> Physics::overlapsUpright(float3 feet, float radius, float height,
                                                                  uint64_t ignoreEntity) const {
    const Impl& I = *impl_;
    std::vector<std::pair<uint64_t, float3>> out;
    float half = std::max(0.01f, height * 0.5f - radius);
    JPH::CapsuleShape capsule(half, radius);
    JPH::CollideShapeSettings settings;
    JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> hits;
    JPH::BroadPhaseLayerFilter bp;
    OnlyLayers layers{kMovingLayer, kVehicleLayer, kRagdollLayer};
    IgnoreEntity bodies(ignoreEntity);
    I.system.GetNarrowPhaseQuery().CollideShape(&capsule, JPH::Vec3::sReplicate(1),
                                                JPH::RMat44::sTranslation(toJ(feet + float3{0, height * 0.5f, 0})),
                                                settings, JPH::RVec3::sZero(), hits, bp, layers, bodies);
    for (const auto& h : hits.mHits) {
        JPH::BodyLockRead lock(I.system.GetBodyLockInterface(), h.mBodyID2);
        if (!lock.Succeeded()) continue;
        const JPH::Body& b = lock.GetBody();
        out.push_back({b.GetUserData(), fromJ(JPH::Vec3(b.GetCenterOfMassPosition()))});
    }
    return out;
}

float Physics::cameraSweep(float3 start, float3 delta, float radius, uint64_t ignoreEntity) const {
    JPH::SphereShape sphere(radius);
    JPH::RShapeCast cast(&sphere, JPH::Vec3::sReplicate(1), JPH::RMat44::sTranslation(toJ(start)), toJ(delta));
    JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> hits;
    impl_->system.GetNarrowPhaseQuery().CastShape(cast, {}, JPH::RVec3::sZero(), hits, {}, {}, IgnoreEntity(ignoreEntity));
    return hits.HadHit() ? std::clamp(hits.mHit.mFraction, 0.f, 1.f) : 1.f;
}

std::optional<RayHit> Physics::raycast(float3 origin, float3 dir, float maxDist, uint64_t ignoreEntity,
                                       bool staticOnly) const {
    const Impl& I = *impl_;
    float3 d = normalize(dir);
    if (d == float3{} || maxDist <= 0) return std::nullopt;
    JPH::RRayCast ray{toJ(origin), toJ(d * maxDist)};
    JPH::RayCastResult hit;
    JPH::BroadPhaseLayerFilter bpFilter;
    JPH::ObjectLayerFilter anyLayer;
    OnlyLayers staticLayer{kStaticLayer};
    IgnoreEntity bodyFilter(ignoreEntity);
    if (!I.system.GetNarrowPhaseQuery().CastRay(ray, hit, bpFilter, staticOnly ? (const JPH::ObjectLayerFilter&)staticLayer : anyLayer,
                                                bodyFilter))
        return std::nullopt;
    RayHit out;
    JPH::RVec3 p = ray.GetPointOnRay(hit.mFraction);
    out.pos = fromJ(p);
    out.dist = hit.mFraction * maxDist;
    JPH::BodyLockRead lock(I.system.GetBodyLockInterface(), hit.mBodyID);
    if (lock.Succeeded()) {
        const JPH::Body& b = lock.GetBody();
        out.normal = fromJ(b.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, p));
        out.entity = b.GetUserData();
        if (auto it = I.ragdolls.find(out.entity); it != I.ragdolls.end())
            for (size_t i = 0; i < it->second.rd->GetBodyCount(); ++i)
                if (it->second.rd->GetBodyID((int)i) == hit.mBodyID) out.part = (int)i;
    }
    return out;
}

bool Physics::addImpulse(uint64_t entity, float3 impulse) {
    Impl& I = *impl_;
    if (auto it = I.bodies.find(entity); it != I.bodies.end()) {
        if (it->second.type != BodyType::Dynamic) return false;
        I.system.GetBodyInterface().AddImpulse(it->second.id, toJ(impulse));
        return true;
    }
    if (auto it = I.chars.find(entity); it != I.chars.end()) { // characters count as 70 kg
        it->second.ch->SetLinearVelocity(it->second.ch->GetLinearVelocity() + toJ(impulse * (1.f / 70.f)));
        return true;
    }
    return false;
}

bool Physics::setVelocity(uint64_t entity, float3 v) {
    Impl& I = *impl_;
    if (auto it = I.bodies.find(entity); it != I.bodies.end()) {
        if (it->second.type == BodyType::Static) return false;
        I.system.GetBodyInterface().SetLinearVelocity(it->second.id, toJ(v));
        return true;
    }
    if (auto it = I.chars.find(entity); it != I.chars.end() && it->second.ch) {
        it->second.ch->SetLinearVelocity(toJ(v));
        return true;
    }
    if (auto it = I.vehicles.find(entity); it != I.vehicles.end() && it->second.vc && !it->second.remote) {
        I.system.GetBodyInterface().SetLinearVelocity(it->second.id, toJ(v));
        I.system.GetBodyInterface().ActivateBody(it->second.id);
        return true;
    }
    I.pendingVel[entity] = v; // its controller or vehicle is made at the next step: it starts at this velocity
    return false;
}

std::optional<float3> Physics::velocity(uint64_t entity) const {
    const Impl& I = *impl_;
    if (auto it = I.bodies.find(entity); it != I.bodies.end())
        return fromJ(I.system.GetBodyInterface().GetLinearVelocity(it->second.id));
    if (auto it = I.chars.find(entity); it != I.chars.end() && it->second.ch)
        return fromJ(it->second.ch->GetLinearVelocity());
    if (auto it = I.vehicles.find(entity); it != I.vehicles.end() && it->second.vc)
        return fromJ(I.system.GetBodyInterface().GetLinearVelocity(it->second.id));
    return std::nullopt;
}

void Physics::rootMotion(uint64_t entity, float3 velocity, float yawRate) {
    auto it = impl_->chars.find(entity);
    if (it == impl_->chars.end() || !it->second.ch) return;
    it->second.root = true;
    it->second.rootVel = velocity;
    it->second.rootYaw = yawRate;
}

void Physics::control(uint64_t entity, const CharacterControl& c) {
    auto it = impl_->chars.find(entity);
    if (it == impl_->chars.end()) {
        // Not created yet (spawned this frame): remember the control for its first step.
        impl_->chars[entity].ctl = c;
        impl_->chars[entity].seen = true;
        return;
    }
    bool jump = c.jump || it->second.ctl.jump; // keep a pending jump until a step consumes it
    bool toggle = c.toggleCrouch != it->second.ctl.toggleCrouch;
    it->second.ctl = c;
    it->second.ctl.jump = jump;
    it->second.ctl.toggleCrouch = toggle;
}

void Physics::drive(uint64_t entity, const VehicleControl& c) { impl_->vehicles[entity].ctl = c; }

VehicleState Physics::vehicle(uint64_t entity, bool wheels) const {
    const Impl& I = *impl_;
    VehicleState s;
    auto it = I.vehicles.find(entity);
    if (it == I.vehicles.end() || !it->second.vc) return s;
    const VehRec& r = it->second;
    const JPH::BodyInterface& bi = I.system.GetBodyInterface();
    s.exists = true;
    s.velocity = fromJ(bi.GetLinearVelocity(r.id));
    s.speed = dot(s.velocity, normalize(r.rot).rotate({0, 0, -1}));
    auto* c = static_cast<const JPH::WheeledVehicleController*>(r.vc->GetController());
    s.rpm = c->GetEngine().GetCurrentRPM();
    s.steering = std::clamp(r.ctl.steer, -1.f, 1.f);
    s.throttle = r.flood > 0.3f ? 0.f : std::clamp(r.ctl.throttle, -1.f, 1.f);
    s.gear = c->GetTransmission().GetCurrentGear();
    s.wheelJoints = r.wheelJoints;
    s.wheelHubs = r.hubs;
    s.flooded = r.flood;
    if (wheels)
        for (size_t i = 0; i < r.hubs.size(); ++i) {
            JPH::Mat44 m = r.vc->GetWheelLocalTransform((JPH::uint)i, JPH::Vec3(r.rightSign[i], 0, 0), JPH::Vec3(0, 1, 0));
            float4x4 o;
            for (int col = 0; col < 4; ++col) {
                JPH::Vec4 v = m.GetColumn4(col);
                o.m[col][0] = v.GetX(), o.m[col][1] = v.GetY(), o.m[col][2] = v.GetZ(), o.m[col][3] = v.GetW();
            }
            s.wheels.push_back(o);
        }
    return s;
}

CharacterState Physics::character(uint64_t entity) const {
    auto it = impl_->chars.find(entity);
    if (it == impl_->chars.end() || !it->second.ch) return {};
    const CharRec& r = it->second;
    return {true, r.grounded && !r.swimming, r.swimming, r.water, fromJ(r.ch->GetLinearVelocity()), r.crouched};
}

std::vector<PhysicsEvent> Physics::takeEvents() {
    std::vector<PhysicsEvent> out;
    out.swap(impl_->events);
    return out;
}

PhysicsStats Physics::stats() const {
    const Impl& I = *impl_;
    PhysicsStats s;
    s.bodies = (uint32_t)I.bodies.size();
    for (auto& [_, r] : I.bodies) s.dynamic += r.type == BodyType::Dynamic;
    s.awake = I.system.GetNumActiveBodies(JPH::EBodyType::RigidBody);
    for (auto& [_, r] : I.chars) s.characters += r.ch ? 1 : 0;
    s.vehicles = (uint32_t)I.vehicles.size();
    s.ms = I.lastMs;
    s.terrainTiles = (uint32_t)I.terrainBodies.size();
    s.inWater = I.inWater;
    for (auto& [_, r] : I.chars) s.swimming += r.swimming;
    s.ragdolls = (uint32_t)I.ragdolls.size();
    for (auto& [_, r] : I.ragdolls) s.ragdollBodies += (uint32_t)r.rd->GetBodyCount();
    return s;
}

float3 Physics::gravity() const { return fromJ(impl_->system.GetGravity()); }

} // namespace kairn

namespace kairn {

void Physics::collectStatic(float3 boxMin, float3 boxMax, std::vector<float3>& tris, std::vector<uint8_t>& terrain) const {
    JPH::AABox box(toJ(boxMin), toJ(boxMax));
    JPH::AllHitCollisionCollector<JPH::TransformedShapeCollector> shapes;
    struct StaticOnly : JPH::ObjectLayerFilter {
        bool ShouldCollide(JPH::ObjectLayer l) const override { return l == kStaticLayer; }
    } layers;
    impl_->system.GetNarrowPhaseQuery().CollectTransformedShapes(box, shapes, {}, layers);
    constexpr int kBatch = JPH::Shape::cGetTrianglesMinTrianglesRequested * 4;
    JPH::Float3 v[kBatch * 3];
    for (const JPH::TransformedShape& ts : shapes.mHits) {
        bool isTerrain = ts.mShape->GetUserData() == 0 && ts.GetShapeScale() == JPH::Vec3::sReplicate(1.f) &&
                         ts.mShape->GetSubType() == JPH::EShapeSubType::HeightField;
        JPH::Shape::GetTrianglesContext ctx;
        ts.GetTrianglesStart(ctx, box, JPH::RVec3::sZero());
        for (int n; (n = ts.GetTrianglesNext(ctx, kBatch, v)) > 0;)
            for (int i = 0; i < n; ++i) {
                for (int k = 0; k < 3; ++k) tris.push_back({v[i * 3 + k].x, v[i * 3 + k].y, v[i * 3 + k].z});
                terrain.push_back(isTerrain);
            }
    }
}

Physics::StaticChanges Physics::takeStaticChanges() {
    StaticChanges c = std::move(impl_->staticChanges);
    impl_->staticChanges = {};
    return c;
}

// ---------------- ragdolls ----------------

namespace {
JPH::Quat rotationFromY(float3 d) { // shortest rotation taking +Y to the unit vector d
    float c = d.y;
    if (c < -0.9999f) return JPH::Quat::sRotation(JPH::Vec3::sAxisX(), JPH::JPH_PI);
    float3 ax = cross({0, 1, 0}, d);
    return JPH::Quat(ax.x, ax.y, ax.z, 1 + c).Normalized();
}
} // namespace

void Physics::Impl::buildRagdoll(const RagdollPlan& plan, RagSettings& out) {
    // What hangs below each joint: its mass and how far out its centre of mass is (for torques).
    size_t np = plan.parts.size();
    std::vector<float> subMass(np, 0);
    std::vector<float3> subMoment(np);
    for (size_t i = np; i-- > 0;) {
        const RagdollPart& p = plan.parts[i];
        float3 com = p.rest.pos + p.rest.rot.rotate((p.a + p.b) * 0.5f);
        subMass[i] += p.mass;
        subMoment[i] += com * p.mass;
        if (p.parent >= 0) subMass[p.parent] += subMass[i], subMoment[p.parent] += subMoment[i];
    }
    out.maxTorque.assign(np, 0);
    std::vector<float> friction(np, 0);
    for (size_t i = 0; i < np; ++i) {
        float3 com = subMoment[i] * (1.f / std::max(subMass[i], 1e-3f));
        float lever = std::max(0.1f, length(com - plan.parts[i].rest.pos));
        out.maxTorque[i] = subMass[i] * 9.81f * lever * 2.f; // tone 1: twice what holding it out level takes
        friction[i] = subMass[i] * 9.81f * lever * 0.06f;     // meat and tendons: limbs don't swing freely
    }
    JPH::Ref<JPH::RagdollSettings> s = new JPH::RagdollSettings();
    s->mSkeleton = new JPH::Skeleton();
    for (const RagdollPart& p : plan.parts) s->mSkeleton->AddJoint(p.joint, p.parent);
    s->mParts.resize(plan.parts.size());
    for (size_t i = 0; i < plan.parts.size(); ++i) {
        const RagdollPart& p = plan.parts[i];
        JPH::RagdollSettings::Part& part = s->mParts[i];
        float3 d = p.b - p.a;
        float len = length(d);
        float3 mid = (p.a + p.b) * 0.5f;
        JPH::RefConst<JPH::Shape> core;
        if (len < 1e-3f) core = new JPH::SphereShape(p.radius);
        else core = new JPH::CapsuleShape(len * 0.5f, p.radius);
        part.SetShape(JPH::RotatedTranslatedShapeSettings(toJ(mid), len < 1e-3f ? JPH::Quat::sIdentity() : rotationFromY(d * (1.f / len)), core)
                          .Create()
                          .Get());
        part.mPosition = toJ(p.rest.pos);
        part.mRotation = toJ(p.rest.rot);
        part.mMotionType = JPH::EMotionType::Dynamic;
        part.mObjectLayer = kRagdollLayer;
        part.mMotionQuality = JPH::EMotionQuality::LinearCast; // a car hit flings limbs fast
        part.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
        part.mMassPropertiesOverride.mMass = p.mass;
        part.mFriction = 0.8f;
        part.mLinearDamping = 0.02f;
        part.mAngularDamping = 0.15f; // heavy: high damping makes bodies drift down like they're under water
        if (p.parent < 0) continue;
        if (p.hinge) {
            auto* c = new JPH::HingeConstraintSettings();
            c->mPoint1 = c->mPoint2 = toJ(p.rest.pos);
            c->mHingeAxis1 = c->mHingeAxis2 = toJ(p.axis);
            c->mNormalAxis1 = c->mNormalAxis2 = toJ(p.normal);
            c->mLimitsMin = std::clamp(p.bendMin, -JPH::JPH_PI, 0.f);
            c->mLimitsMax = std::clamp(p.bendMax, 0.f, JPH::JPH_PI);
            c->mMaxFrictionTorque = friction[i];
            c->mMotorSettings = JPH::MotorSettings(6.f, 1.f);
            part.mToParent = c;
        } else {
            auto* c = new JPH::SwingTwistConstraintSettings();
            c->mPosition1 = c->mPosition2 = toJ(p.rest.pos);
            c->mTwistAxis1 = c->mTwistAxis2 = toJ(p.axis);
            c->mPlaneAxis1 = c->mPlaneAxis2 = toJ(p.normal);
            c->mNormalHalfConeAngle = c->mPlaneHalfConeAngle = p.swing;
            c->mTwistMinAngle = p.twistMin;
            c->mTwistMaxAngle = p.twistMax;
            c->mMaxFrictionTorque = friction[i];
            c->mSwingMotorSettings = c->mTwistMotorSettings = JPH::MotorSettings(6.f, 1.f);
            part.mToParent = c;
        }
    }
    s->Stabilize();
    s->DisableParentChildCollisions(nullptr, 0.02f); // also parts touching at rest (arms against the chest)
    s->CalculateBodyIndexToConstraintIndex();
    s->CalculateConstraintIndexToBodyIdxPair();
    out.settings = s;
}

std::string Physics::startRagdoll(uint64_t entity, const std::shared_ptr<const RagdollPlan>& plan,
                                  const std::vector<BodyPose>& pose, const std::vector<float3>& vel) {
    Impl& I = *impl_;
    if (!plan || plan->parts.empty()) return "the ragdoll has no parts";
    if (pose.size() != plan->parts.size()) return "pose doesn't match the ragdoll's parts";
    stopRagdoll(entity);
    auto it = I.ragSettings.find(plan.get());
    if (it == I.ragSettings.end()) {
        it = I.ragSettings.emplace(plan.get(), Impl::RagSettings{}).first;
        it->second.plan = plan;
        I.buildRagdoll(*plan, it->second);
    }
    JPH::Ref<JPH::Ragdoll> rd = it->second.settings->CreateRagdoll(I.nextRagGroup++, entity, &I.system);
    if (!rd) return "out of physics bodies (65536)";
    rd->AddToPhysicsSystem(JPH::EActivation::DontActivate);
    std::vector<JPH::Mat44> m(pose.size());
    for (size_t i = 0; i < pose.size(); ++i) m[i] = JPH::Mat44::sRotationTranslation(toJ(pose[i].rot), toJ(pose[i].pos));
    rd->SetPose(JPH::RVec3::sZero(), m.data());
    JPH::BodyInterface& bi = I.system.GetBodyInterface();
    for (size_t i = 0; i < rd->GetBodyCount(); ++i)
        bi.SetLinearVelocity(rd->GetBodyID((int)i), toJ(i < vel.size() ? vel[i] : float3{}));
    rd->Activate();
    I.ragdolls[entity] = {plan, rd, &it->second};
    return "";
}

void Physics::stopRagdoll(uint64_t entity) {
    Impl& I = *impl_;
    auto it = I.ragdolls.find(entity);
    if (it == I.ragdolls.end()) return;
    it->second.rd->RemoveFromPhysicsSystem();
    I.ragdolls.erase(it); // the Ragdoll destroys its bodies
}

bool Physics::ragdollPose(uint64_t entity, std::vector<BodyPose>& pose, float& maxSpeed) const {
    const Impl& I = *impl_;
    auto it = I.ragdolls.find(entity);
    if (it == I.ragdolls.end()) return false;
    const JPH::BodyInterface& bi = I.system.GetBodyInterface();
    const JPH::Ragdoll& rd = *it->second.rd;
    pose.resize(rd.GetBodyCount());
    maxSpeed = 0;
    for (size_t i = 0; i < rd.GetBodyCount(); ++i) {
        JPH::RVec3 p;
        JPH::Quat q;
        bi.GetPositionAndRotation(rd.GetBodyID((int)i), p, q);
        pose[i] = {fromJ(JPH::Vec3(p)), fromJ(q)};
        maxSpeed = std::max(maxSpeed, bi.GetLinearVelocity(rd.GetBodyID((int)i)).Length());
    }
    return true;
}

bool Physics::ragdollBodies(uint64_t entity, std::vector<RagdollBody>& out) const {
    const Impl& I = *impl_;
    auto it = I.ragdolls.find(entity);
    if (it == I.ragdolls.end()) return false;
    const JPH::BodyInterface& bi = I.system.GetBodyInterface();
    const JPH::Ragdoll& rd = *it->second.rd;
    out.resize(rd.GetBodyCount());
    for (size_t i = 0; i < rd.GetBodyCount(); ++i) {
        JPH::BodyID id = rd.GetBodyID((int)i);
        JPH::RVec3 p;
        JPH::Quat q;
        bi.GetPositionAndRotation(id, p, q);
        JPH::Vec3 v, w;
        bi.GetLinearAndAngularVelocity(id, v, w);
        out[i] = {{fromJ(JPH::Vec3(p)), fromJ(q)}, fromJ(v), fromJ(w)};
    }
    return true;
}

void Physics::ragdollDrive(uint64_t entity, const std::vector<quat>& target, const std::vector<float>& tone) {
    Impl& I = *impl_;
    auto it = I.ragdolls.find(entity);
    if (it == I.ragdolls.end() || !it->second.settings) return;
    const RagdollPlan& plan = *it->second.plan;
    JPH::Ragdoll& rd = *it->second.rd;
    const auto& settings = *it->second.settings->settings;
    bool any = false;
    for (size_t i = 0; i < plan.parts.size() && i < target.size(); ++i) {
        int ci = settings.GetConstraintIndexForBodyIndex((int)i);
        if (ci < 0) continue;
        int parent = plan.parts[i].parent;
        float k = i < tone.size() ? std::clamp(tone[i], 0.f, 10.f) : 0.f;
        float torque = k * it->second.settings->maxTorque[i];
        JPH::Quat rel = toJ(normalize(quat{-target[parent].x, -target[parent].y, -target[parent].z, target[parent].w} * target[i]));
        JPH::TwoBodyConstraint* c = rd.GetConstraint(ci);
        JPH::EMotorState state = k > 0.001f ? JPH::EMotorState::Position : JPH::EMotorState::Off;
        any |= k > 0.001f;
        if (c->GetSubType() == JPH::EConstraintSubType::SwingTwist) {
            auto* st = static_cast<JPH::SwingTwistConstraint*>(c);
            st->GetSwingMotorSettings().SetTorqueLimit(torque);
            st->GetTwistMotorSettings().SetTorqueLimit(torque);
            st->SetSwingMotorState(state);
            st->SetTwistMotorState(state);
            if (k > 0.001f) st->SetTargetOrientationBS(rel);
        } else if (c->GetSubType() == JPH::EConstraintSubType::Hinge) {
            auto* hc = static_cast<JPH::HingeConstraint*>(c);
            hc->GetMotorSettings().SetTorqueLimit(torque);
            hc->SetMotorState(state);
            if (k > 0.001f) hc->SetTargetOrientationBS(rel);
        }
    }
    if (any) rd.Activate();
}

void Physics::ragdollAddVelocity(uint64_t entity, int part, float3 linear, float3 angular) {
    Impl& I = *impl_;
    auto it = I.ragdolls.find(entity);
    if (it == I.ragdolls.end() || part < 0 || part >= (int)it->second.rd->GetBodyCount()) return;
    I.system.GetBodyInterface().AddLinearAndAngularVelocity(it->second.rd->GetBodyID(part), toJ(linear), toJ(angular));
}

bool Physics::ragdollImpulse(uint64_t entity, int part, float3 impulse) {
    Impl& I = *impl_;
    auto it = I.ragdolls.find(entity);
    if (it == I.ragdolls.end()) return false;
    JPH::Ragdoll& rd = *it->second.rd;
    if (part < 0) {
        float mass = 0;
        for (const RagdollPart& p : it->second.plan->parts) mass += p.mass;
        rd.AddLinearVelocity(toJ(impulse * (1.f / std::max(mass, 1.f))));
        rd.Activate();
        return true;
    }
    if (part >= (int)rd.GetBodyCount()) return false;
    I.system.GetBodyInterface().AddImpulse(rd.GetBodyID(part), toJ(impulse));
    return true;
}

} // namespace kairn
