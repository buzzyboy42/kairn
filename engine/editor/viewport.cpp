// Editor viewport: camera rays, picking, gizmos (move / rotate / scale), road point handles and overlays.
// Gizmos are drawn with ImGui's background draw list (on top of the 3D image, under the panels).
#include "editor/editor.h"

#include "app/engine.h"
#include "world/props.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>

namespace kairn {
namespace {

float& comp(float3& v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; }
float3 axisVec(int i) { return i == 0 ? float3{1, 0, 0} : i == 1 ? float3{0, 1, 0} : float3{0, 0, 1}; }
float snapTo(float v, float step) { return step > 0 ? std::round(v / step) * step : v; }

float segDist(float ax, float ay, float bx, float by, float px, float py) {
    float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
    float t = l2 > 0 ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.f, 1.f) : 0.f;
    float cx = ax + dx * t - px, cy = ay + dy * t - py;
    return std::sqrt(cx * cx + cy * cy);
}

// Ray against an axis-aligned box: entry distance (0 if inside), false if missed.
bool slab(float3 o, float3 d, float3 mn, float3 mx, float& tHit) {
    float t0 = -1e30f, t1 = 1e30f;
    for (int i = 0; i < 3; ++i) {
        float oi = comp(o, i), di = comp(d, i), lo = comp(mn, i), hi = comp(mx, i);
        if (std::abs(di) < 1e-12f) {
            if (oi < lo || oi > hi) return false;
            continue;
        }
        float a = (lo - oi) / di, b = (hi - oi) / di;
        if (a > b) std::swap(a, b);
        t0 = std::max(t0, a);
        t1 = std::min(t1, b);
        if (t0 > t1) return false;
    }
    if (t1 < 0) return false;
    tHit = std::max(t0, 0.f);
    return true;
}

bool triHit(float3 o, float3 d, float3 a, float3 b, float3 c, float& t) {
    float3 e1 = b - a, e2 = c - a, p = cross(d, e2);
    float det = dot(e1, p);
    if (std::abs(det) < 1e-12f) return false;
    float inv = 1.f / det;
    float3 s = o - a;
    float u = dot(s, p) * inv;
    if (u < 0 || u > 1) return false;
    float3 q = cross(s, e1);
    float v = dot(d, q) * inv;
    if (v < 0 || u + v > 1) return false;
    t = dot(e2, q) * inv;
    return t > 0;
}

// Parameter along the line p0 + s*a closest to the ray.
float axisParam(float3 o, float3 d, float3 p0, float3 a) {
    float3 w = p0 - o;
    float b = dot(a, d), dd = dot(d, d), aa = dot(a, a);
    float denom = aa * dd - b * b;
    if (std::abs(denom) < 1e-8f) return 0;
    return (b * dot(d, w) - dd * dot(a, w)) / denom;
}

bool rayPlane(float3 o, float3 d, float3 p0, float3 n, float3& out) {
    float dn = dot(d, n);
    if (std::abs(dn) < 1e-6f) return false;
    float t = dot(p0 - o, n) / dn;
    if (t < 0) return false;
    out = o + d * t;
    return true;
}

void basis(float3 n, float3& u, float3& v) {
    u = std::abs(n.y) < 0.9f ? normalize(cross({0, 1, 0}, n)) : normalize(cross(n, {1, 0, 0}));
    v = cross(n, u);
}

const ImU32 kAxisCol[3] = {IM_COL32(230, 70, 70, 255), IM_COL32(110, 210, 70, 255), IM_COL32(70, 130, 240, 255)};
const ImU32 kHot = IM_COL32(255, 215, 50, 255);
const ImU32 kSel = IM_COL32(255, 150, 30, 255);

} // namespace

void Editor::updateView() {
    ImGuiIO& io = ImGui::GetIO();
    dispW_ = std::max(io.DisplaySize.x, 1.f);
    dispH_ = std::max(io.DisplaySize.y, 1.f);
    View v = Renderer::cameraView(eng_.world, dispW_ / dispH_, (uint32_t)dispH_);
    view_ = v.view;
    viewProj_ = v.viewProj;
    float4x4 iv = inverse(v.view);
    camPos_ = v.pos;
    camRight_ = normalize(float3{iv.m[0][0], iv.m[0][1], iv.m[0][2]});
    camUp_ = normalize(float3{iv.m[1][0], iv.m[1][1], iv.m[1][2]});
    camFwd_ = v.forward;
    tanHalf_ = std::tan(v.fovY * 0.5f);
    aspect_ = v.aspect;
    nearZ_ = v.nearZ;
}

Editor::Ray Editor::mouseRay(float mx, float my) const {
    float nx = 2.f * mx / dispW_ - 1.f, ny = 1.f - 2.f * my / dispH_;
    return {camPos_, normalize(camFwd_ + camRight_ * (nx * tanHalf_ * aspect_) + camUp_ * (ny * tanHalf_))};
}

bool Editor::project(float3 p, float& sx, float& sy) const {
    float3 v = view_.transformPoint(p);
    if (v.z > -nearZ_) return false;
    float iz = 1.f / -v.z;
    sx = (v.x * iz / (tanHalf_ * aspect_) * 0.5f + 0.5f) * dispW_;
    sy = (0.5f - v.y * iz / tanHalf_ * 0.5f) * dispH_;
    return true;
}

bool Editor::projectLine(float3 a, float3 b, float& ax, float& ay, float& bx, float& by) const {
    float3 va = view_.transformPoint(a), vb = view_.transformPoint(b);
    float zc = -nearZ_ * 1.01f;
    if (va.z > zc && vb.z > zc) return false;
    if (va.z > zc) va = va + (vb - va) * ((zc - va.z) / (vb.z - va.z));
    if (vb.z > zc) vb = vb + (va - vb) * ((zc - vb.z) / (va.z - vb.z));
    auto toScreen = [&](float3 v, float& x, float& y) {
        float iz = 1.f / -v.z;
        x = (v.x * iz / (tanHalf_ * aspect_) * 0.5f + 0.5f) * dispW_;
        y = (0.5f - v.y * iz / tanHalf_ * 0.5f) * dispH_;
    };
    toScreen(va, ax, ay);
    toScreen(vb, bx, by);
    return true;
}

float Editor::groundAt(float x, float z) const {
    return eng_.world.terrain ? eng_.world.terrain->heightAt(x, z) : 0.f;
}

bool Editor::terrainHit(const Ray& r, float3& out, float maxDist) const {
    if (!eng_.world.terrain) { // no terrain: the y = 0 plane
        if (r.d.y > -1e-4f) return false;
        float t = -r.o.y / r.d.y;
        if (t < 0 || t > maxDist) return false;
        out = r.o + r.d * t;
        return true;
    }
    const TerrainData& td = *eng_.world.terrain;
    auto above = [&](float t) {
        float3 p = r.o + r.d * t;
        return p.y - td.heightAt(p.x, p.z);
    };
    if (above(0) < 0) return false; // camera under the ground
    float prev = 0, t = 0;
    float step = std::max(td.desc.spacing * 0.5f, 0.25f);
    while (t < maxDist) {
        prev = t;
        t += std::max(step, t * 0.004f);
        if (above(t) < 0) {
            float lo = prev, hi = t;
            for (int i = 0; i < 20; ++i) {
                float mid = (lo + hi) * 0.5f;
                (above(mid) < 0 ? hi : lo) = mid;
            }
            out = r.o + r.d * hi;
            return true;
        }
    }
    return false;
}

bool Editor::localBounds(flecs::entity e, float3& mn, float3& mx) {
    if (const Primitive* p = e.try_get<Primitive>()) {
        mn = {-0.5f, -0.5f, -0.5f};
        mx = {0.5f, 0.5f, 0.5f};
        if (p->kind == PrimitiveKind::Plane) mn.y = -0.01f, mx.y = 0.01f;
        return true;
    }
    if (const ModelRef* m = e.try_get<ModelRef>()) {
        const Model* md = nullptr;
        if (m->cached && m->cacheGen == eng_.assets->generation()) md = (const Model*)m->cached;
        else if (m->path.empty() || (m->path[0] == '#' && !eng_.assets->hasModel(m->path))) return false;
        else md = eng_.assets->model(m->path);
        if (!md || !md->error.empty() || md->boundsMin.x > md->boundsMax.x) return false;
        mn = md->boundsMin;
        mx = md->boundsMax;
        return true;
    }
    return false;
}

Editor::Hit Editor::pick(const Ray& r, bool entities, bool terrainToo) {
    Hit best;
    World& world = eng_.world;
    if (entities) {
        world.ecs().each([&](flecs::entity e, const Transform& tr) {
            if (e.has<Hidden>() || e.has<HlodProxy>()) return;
            bool road = e.has<RoadPiece>();
            if (!road) {
                const char* n = e.name().c_str();
                if (!n || !*n) return;
                if (const CellOwned* c = e.try_get<CellOwned>(); c && c->generated) return;
            }
            float3 mn, mx;
            if (!localBounds(e, mn, mx)) return;
            float4x4 inv = inverse(tr.matrix());
            float3 o = inv.transformPoint(r.o), d = inv.transformDir(r.d);
            float t;
            if (!slab(o, d, mn, mx, t) || t >= best.t) return;
            // Refine: the sphere itself, or the model's triangles (CPU copy of LOD 0).
            const Primitive* prim = e.try_get<Primitive>();
            if (prim && prim->kind == PrimitiveKind::Sphere) {
                float b = dot(o, d), c = dot(o, o) - 0.25f, dd = dot(d, d), disc = b * b - dd * c;
                if (disc < 0) return;
                t = (-b - std::sqrt(disc)) / dd;
                if (t < 0 || t >= best.t) return;
            } else if (const ModelRef* m = e.try_get<ModelRef>()) {
                const Model* md = (m->cached && m->cacheGen == eng_.assets->generation()) ? (const Model*)m->cached
                                                                                         : eng_.assets->model(m->path);
                if (md && !md->collisionIndices.empty() && md->collisionIndices.size() < 3'000'000) {
                    const auto& v = md->collisionVerts;
                    const auto& ix = md->collisionIndices;
                    float tb = 1e30f;
                    for (size_t i = 0; i + 2 < ix.size(); i += 3) {
                        float tt;
                        if (triHit(o, d, v[ix[i]], v[ix[i + 1]], v[ix[i + 2]], tt) && tt < tb) tb = tt;
                    }
                    if (tb >= best.t) return;
                    t = tb;
                }
            }
            best.t = t;
            best.point = r.o + r.d * t;
            best.terrain = false;
            best.name = road ? "" : e.name().c_str();
            best.road.clear();
            if (road) { // which road: the one whose center line passes closest to the hit
                float bestD = 1e30f;
                for (const RoadDesc& rd : world.roads)
                    for (size_t i = 0; i + 1 < rd.points.size(); ++i) {
                        float dd = segDist(rd.points[i].x, rd.points[i].y, rd.points[i + 1].x, rd.points[i + 1].y,
                                           best.point.x, best.point.z);
                        if (dd < bestD) bestD = dd, best.road = rd.name;
                    }
            }
        });
    }
    if (terrainToo) {
        float3 p;
        if (terrainHit(r, p) && length(p - r.o) < best.t) {
            best = {};
            best.t = length(p - r.o);
            best.point = p;
            best.terrain = true;
        }
    }
    return best;
}

float Editor::gizmoLength(float3 pivot) const {
    float depth = std::max(dot(pivot - camPos_, camFwd_), nearZ_ * 2);
    return depth * tanHalf_ * 2.f * (110.f / dispH_);
}

Editor::Handle Editor::hoverHandle(flecs::entity e, float mx, float my) {
    const Transform& t = e.get<Transform>();
    float3 p = t.pos;
    float L = gizmoLength(p);
    float px, py;
    if (!project(p, px, py)) return Handle::None;
    Handle h = Handle::None;
    float best = 8.f;
    float ax, ay, bx, by;
    if (tool_ == Tool::Move) {
        if (std::hypot(mx - px, my - py) < 9.f) return Handle::Center;
        // Plane squares (XZ first: the useful one for street building).
        const Handle planes[3] = {Handle::PlaneXZ, Handle::PlaneXY, Handle::PlaneYZ};
        const int pa[3][2] = {{0, 2}, {0, 1}, {1, 2}};
        for (int k = 0; k < 3; ++k) {
            float3 a = axisVec(pa[k][0]), b = axisVec(pa[k][1]);
            float3 c[4] = {p + a * (0.25f * L) + b * (0.25f * L), p + a * (0.45f * L) + b * (0.25f * L),
                           p + a * (0.45f * L) + b * (0.45f * L), p + a * (0.25f * L) + b * (0.45f * L)};
            float sx[4], sy[4];
            bool ok = true;
            for (int i = 0; i < 4; ++i) ok = ok && project(c[i], sx[i], sy[i]);
            if (!ok) continue;
            int sign = 0;
            bool inside = true;
            for (int i = 0; i < 4 && inside; ++i) {
                int j = (i + 1) % 4;
                float cr = (sx[j] - sx[i]) * (my - sy[i]) - (sy[j] - sy[i]) * (mx - sx[i]);
                int s = cr > 0 ? 1 : -1;
                if (sign && s != sign) inside = false;
                sign = s;
            }
            if (inside) return planes[k];
        }
        for (int i = 0; i < 3; ++i)
            if (projectLine(p, p + axisVec(i) * L, ax, ay, bx, by)) {
                float d = segDist(ax, ay, bx, by, mx, my);
                if (d < best) best = d, h = (Handle)((int)Handle::AxisX + i);
            }
    } else if (tool_ == Tool::Rotate) {
        for (int i = 0; i < 3; ++i) {
            float3 u, v;
            basis(axisVec(i), u, v);
            for (int s = 0; s < 64; ++s) {
                float a0 = s * 2 * kPi / 64, a1 = (s + 1) * 2 * kPi / 64;
                if (!projectLine(p + (u * std::cos(a0) + v * std::sin(a0)) * L, p + (u * std::cos(a1) + v * std::sin(a1)) * L,
                                 ax, ay, bx, by))
                    continue;
                float d = segDist(ax, ay, bx, by, mx, my);
                if (d < best) best = d, h = (Handle)((int)Handle::RotX + i);
            }
        }
    } else if (tool_ == Tool::Scale) {
        if (std::hypot(mx - px, my - py) < 10.f) return Handle::ScaleAll;
        for (int i = 0; i < 3; ++i)
            if (projectLine(p, p + t.rot.rotate(axisVec(i)) * L, ax, ay, bx, by)) {
                float d = segDist(ax, ay, bx, by, mx, my);
                if (d < best) best = d, h = (Handle)((int)Handle::ScaleX + i);
            }
    }
    return h;
}

void Editor::beginDrag(flecs::entity e, Handle h, float mx, float my) {
    const Transform& t = e.get<Transform>();
    drag_ = {};
    drag_.handle = h;
    drag_.startPos = t.pos;
    drag_.startRot = t.rot;
    drag_.startScale = t.scale;
    drag_.pivot = t.pos;
    drag_.mx0 = mx;
    drag_.my0 = my;
    drag_.before = getProps(eng_.world, e);
    drag_.groundOffset = t.pos.y - groundAt(t.pos.x, t.pos.z);
    Ray r = mouseRay(mx, my);
    float L = gizmoLength(t.pos);
    switch (h) {
    case Handle::AxisX: case Handle::AxisY: case Handle::AxisZ:
        drag_.startParam = axisParam(r.o, r.d, t.pos, axisVec((int)h - (int)Handle::AxisX));
        break;
    case Handle::PlaneXZ: case Handle::Center:
        if (!rayPlane(r.o, r.d, t.pos, {0, 1, 0}, drag_.startHit)) drag_.handle = Handle::None;
        break;
    case Handle::PlaneXY:
        if (!rayPlane(r.o, r.d, t.pos, {0, 0, 1}, drag_.startHit)) drag_.handle = Handle::None;
        break;
    case Handle::PlaneYZ:
        if (!rayPlane(r.o, r.d, t.pos, {1, 0, 0}, drag_.startHit)) drag_.handle = Handle::None;
        break;
    case Handle::RotX: case Handle::RotY: case Handle::RotZ: {
        float3 n = axisVec((int)h - (int)Handle::RotX), u, v, hit;
        basis(n, u, v);
        drag_.edgeOn = std::abs(dot(r.d, n)) < 0.15f || !rayPlane(r.o, r.d, t.pos, n, hit);
        if (!drag_.edgeOn) drag_.startAngle = std::atan2(dot(hit - t.pos, v), dot(hit - t.pos, u));
        break;
    }
    case Handle::ScaleX: case Handle::ScaleY: case Handle::ScaleZ: {
        float3 a = t.rot.rotate(axisVec((int)h - (int)Handle::ScaleX));
        drag_.startParam = axisParam(r.o, r.d, t.pos, a);
        if (std::abs(drag_.startParam) < 0.05f * L) drag_.startParam = L;
        break;
    }
    default:
        break;
    }
}

void Editor::updateDrag(flecs::entity e, float mx, float my) {
    Ray r = mouseRay(mx, my);
    if (drag_.handle == Handle::RoadPoint) {
        float3 hit;
        if (terrainHit(r, hit)) {
            float2 p{hit.x, hit.z};
            if (snap_ != ImGui::GetIO().KeyCtrl) p = {snapTo(p.x, snapMove_), snapTo(p.y, snapMove_)};
            drag_.roadPoints[drag_.roadPoint] = p;
            drag_.moved = true;
        }
        return;
    }
    Transform t = e.get<Transform>();
    bool doSnap = snap_ != ImGui::GetIO().KeyCtrl; // Ctrl (or Cmd) inverts snapping while held
    Handle h = drag_.handle;
    bool moveXZ = false;
    switch (h) {
    case Handle::AxisX: case Handle::AxisY: case Handle::AxisZ: {
        int i = (int)h - (int)Handle::AxisX;
        float s = axisParam(r.o, r.d, drag_.pivot, axisVec(i));
        t.pos = drag_.startPos + axisVec(i) * (s - drag_.startParam);
        if (doSnap) comp(t.pos, i) = snapTo(comp(t.pos, i), snapMove_);
        moveXZ = i != 1;
        break;
    }
    case Handle::PlaneXZ: case Handle::Center: case Handle::PlaneXY: case Handle::PlaneYZ: {
        float3 n = h == Handle::PlaneXY ? float3{0, 0, 1} : h == Handle::PlaneYZ ? float3{1, 0, 0} : float3{0, 1, 0};
        float3 hit;
        if (!rayPlane(r.o, r.d, drag_.pivot, n, hit)) return;
        t.pos = drag_.startPos + (hit - drag_.startHit);
        for (int i = 0; i < 3; ++i)
            if (doSnap && std::abs(comp(n, i)) < 0.5f) comp(t.pos, i) = snapTo(comp(t.pos, i), snapMove_);
        moveXZ = h == Handle::PlaneXZ || h == Handle::Center;
        break;
    }
    case Handle::RotX: case Handle::RotY: case Handle::RotZ: {
        float3 n = axisVec((int)h - (int)Handle::RotX), u, v, hit;
        basis(n, u, v);
        float delta;
        if (drag_.edgeOn || !rayPlane(r.o, r.d, drag_.pivot, n, hit)) delta = (mx - drag_.mx0) * 0.01f;
        else delta = std::atan2(dot(hit - drag_.pivot, v), dot(hit - drag_.pivot, u)) - drag_.startAngle;
        if (doSnap) delta = snapTo(delta * kRadToDeg, snapRot_) * kDegToRad;
        t.rot = normalize(axisAngle(n, delta) * drag_.startRot);
        break;
    }
    case Handle::ScaleX: case Handle::ScaleY: case Handle::ScaleZ: {
        int i = (int)h - (int)Handle::ScaleX;
        float s = axisParam(r.o, r.d, drag_.pivot, drag_.startRot.rotate(axisVec(i)));
        float v = std::max(comp(drag_.startScale, i) * (s / drag_.startParam), 0.01f);
        comp(t.scale, i) = doSnap ? std::max(snapTo(v, snapScale_), snapScale_) : v;
        break;
    }
    case Handle::ScaleAll: {
        float f = std::exp(((mx - drag_.mx0) - (my - drag_.my0)) * 0.01f);
        for (int i = 0; i < 3; ++i) {
            float v = std::max(comp(drag_.startScale, i) * f, 0.01f);
            comp(t.scale, i) = doSnap ? std::max(snapTo(v, snapScale_), snapScale_) : v;
        }
        break;
    }
    default:
        return;
    }
    // Grounded entities follow the terrain when moved sideways (their height above it is kept).
    if (moveXZ && e.has<Grounded>()) t.pos.y = groundAt(t.pos.x, t.pos.z) + drag_.groundOffset;
    const Transform& cur = e.get<Transform>();
    if (!(cur.pos == t.pos) || !(cur.rot == t.rot) || !(cur.scale == t.scale)) {
        e.set<Transform>(t);
        drag_.moved = true;
    }
}

void Editor::endDrag(flecs::entity e) {
    Drag d = std::move(drag_);
    drag_ = {};
    if (!d.moved) return;
    if (d.handle == Handle::RoadPoint) {
        nlohmann::json pts = nlohmann::json::array();
        for (float2 p : d.roadPoints) pts.push_back({std::round(p.x * 100) / 100, std::round(p.y * 100) / 100});
        commit({{{"op", "roads"}, {"props", {{selectedRoad_, {{"points", pts}}}}}}});
        return;
    }
    if (e) commitTransform(e, d.before);
}

void Editor::frameSelection() {
    float3 c;
    float radius;
    if (flecs::entity e = selected_.empty() ? flecs::entity() : eng_.world.find(selected_)) {
        const Transform& t = e.get<Transform>();
        float3 mn{-0.5f, -0.5f, -0.5f}, mx{0.5f, 0.5f, 0.5f};
        localBounds(e, mn, mx);
        float4x4 m = t.matrix();
        c = m.transformPoint((mn + mx) * 0.5f);
        radius = std::max(length(m.transformDir((mx - mn) * 0.5f)), 0.5f);
    } else if (!selectedRoad_.empty()) {
        auto it = std::find_if(eng_.world.roads.begin(), eng_.world.roads.end(), [&](const RoadDesc& r) { return r.name == selectedRoad_; });
        if (it == eng_.world.roads.end() || it->points.empty()) return;
        float2 lo = it->points[0], hi = lo;
        for (float2 p : it->points) lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)}, hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
        c = {(lo.x + hi.x) * 0.5f, 0, (lo.y + hi.y) * 0.5f};
        c.y = groundAt(c.x, c.z);
        radius = std::max(length(hi - lo) * 0.5f, 5.f);
    } else {
        return;
    }
    flecs::entity cam = eng_.world.activeCamera();
    if (!cam) return;
    Transform ct = cam.get<Transform>();
    // Look down at it (keep the heading): a level view of a road or a building mostly shows the hill in front.
    float3 eu = eulerFromQuat(ct.rot);
    if (eu.x > -20.f || eu.x < -75.f) eu.x = -30.f;
    ct.rot = quatFromEuler({eu.x, eu.y, 0});
    float3 fwd = ct.rot.rotate({0, 0, -1});
    float dist = radius / std::sin(std::atan(tanHalf_)) * 1.1f + nearZ_;
    ct.pos = c - fwd * dist;
    cam.set<Transform>(ct);
    updateView();
}

void Editor::drawOverlay(flecs::entity e, Handle hover) {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    float ax, ay, bx, by;
    auto line3 = [&](float3 a, float3 b, ImU32 col, float w) {
        if (projectLine(a, b, ax, ay, bx, by)) dl->AddLine({ax, ay}, {bx, by}, col, w);
    };
    // A polyline along the ground (roads), sampled so it follows the terrain.
    auto groundPath = [&](const std::vector<float2>& pts, ImU32 col, float w) {
        for (size_t i = 0; i + 1 < pts.size(); ++i)
            for (int s = 0; s < 8; ++s) {
                float2 a = pts[i] + (pts[i + 1] - pts[i]) * (s / 8.f), b = pts[i] + (pts[i + 1] - pts[i]) * ((s + 1) / 8.f);
                line3({a.x, groundAt(a.x, a.y) + 0.3f, a.y}, {b.x, groundAt(b.x, b.y) + 0.3f, b.y}, col, w);
            }
    };
    auto groundDot = [&](float2 p, ImU32 col, float r) {
        float sx, sy;
        if (project({p.x, groundAt(p.x, p.y) + 0.3f, p.y}, sx, sy)) dl->AddCircleFilled({sx, sy}, r, col);
    };

    if (e) {
        const Transform& t = e.get<Transform>();
        float3 mn, mx;
        if (localBounds(e, mn, mx)) {
            float4x4 m = t.matrix();
            float3 c[8];
            for (int i = 0; i < 8; ++i) c[i] = m.transformPoint({i & 1 ? mx.x : mn.x, i & 2 ? mx.y : mn.y, i & 4 ? mx.z : mn.z});
            const int edges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
            for (auto& ed : edges) line3(c[ed[0]], c[ed[1]], kSel, 1.5f);
        }
        float3 p = t.pos;
        float L = gizmoLength(p);
        Handle active = drag_.handle != Handle::None ? drag_.handle : hover;
        if (tool_ == Tool::Move) {
            const int pa[3][2] = {{0, 2}, {0, 1}, {1, 2}};
            const Handle planes[3] = {Handle::PlaneXZ, Handle::PlaneXY, Handle::PlaneYZ};
            for (int k = 0; k < 3; ++k) {
                float3 a = axisVec(pa[k][0]), b = axisVec(pa[k][1]);
                float3 q[4] = {p + a * (0.25f * L) + b * (0.25f * L), p + a * (0.45f * L) + b * (0.25f * L),
                               p + a * (0.45f * L) + b * (0.45f * L), p + a * (0.25f * L) + b * (0.45f * L)};
                ImVec2 s[4];
                bool ok = true;
                for (int i = 0; i < 4; ++i) ok = ok && project(q[i], s[i].x, s[i].y);
                if (!ok) continue;
                int other = 3 - pa[k][0] - pa[k][1];
                ImU32 col = active == planes[k] ? kHot : (kAxisCol[other] & 0x00FFFFFF) | 0x90000000;
                dl->AddConvexPolyFilled(s, 4, col);
            }
            for (int i = 0; i < 3; ++i) {
                ImU32 col = active == (Handle)((int)Handle::AxisX + i) ? kHot : kAxisCol[i];
                float3 end = p + axisVec(i) * L;
                line3(p, end, col, 3.f);
                // Arrow head: a short cone drawn as two lines.
                float3 u, v;
                basis(axisVec(i), u, v);
                line3(end, end - axisVec(i) * (0.15f * L) + u * (0.06f * L), col, 3.f);
                line3(end, end - axisVec(i) * (0.15f * L) - u * (0.06f * L), col, 3.f);
            }
            float sx, sy;
            if (project(p, sx, sy))
                dl->AddCircleFilled({sx, sy}, 6.f, active == Handle::Center ? kHot : IM_COL32(240, 240, 240, 230));
        } else if (tool_ == Tool::Rotate) {
            for (int i = 0; i < 3; ++i) {
                float3 u, v;
                basis(axisVec(i), u, v);
                ImU32 col = active == (Handle)((int)Handle::RotX + i) ? kHot : kAxisCol[i];
                for (int s = 0; s < 64; ++s) {
                    float a0 = s * 2 * kPi / 64, a1 = (s + 1) * 2 * kPi / 64;
                    line3(p + (u * std::cos(a0) + v * std::sin(a0)) * L, p + (u * std::cos(a1) + v * std::sin(a1)) * L, col, 2.5f);
                }
            }
        } else if (tool_ == Tool::Scale) {
            for (int i = 0; i < 3; ++i) {
                ImU32 col = active == (Handle)((int)Handle::ScaleX + i) ? kHot : kAxisCol[i];
                float3 end = p + t.rot.rotate(axisVec(i)) * L;
                line3(p, end, col, 3.f);
                float sx, sy;
                if (project(end, sx, sy)) dl->AddRectFilled({sx - 5, sy - 5}, {sx + 5, sy + 5}, col);
            }
            float sx, sy;
            if (project(p, sx, sy))
                dl->AddRectFilled({sx - 6, sy - 6}, {sx + 6, sy + 6}, active == Handle::ScaleAll ? kHot : IM_COL32(240, 240, 240, 230));
        }
    }

    // Selected road: its center line and draggable points.
    if (!selectedRoad_.empty()) {
        auto it = std::find_if(eng_.world.roads.begin(), eng_.world.roads.end(), [&](const RoadDesc& r) { return r.name == selectedRoad_; });
        if (it != eng_.world.roads.end()) {
            const std::vector<float2>& pts = drag_.handle == Handle::RoadPoint ? drag_.roadPoints : it->points;
            groundPath(pts, kSel, 2.f);
            for (size_t i = 0; i < pts.size(); ++i)
                groundDot(pts[i], (drag_.handle == Handle::RoadPoint && drag_.roadPoint == (int)i) ? kHot : kSel, 6.f);
        }
    }
    // Road being drawn: placed points plus a rubber band to the mouse.
    if (tool_ == Tool::Road) {
        std::vector<float2> pts;
        if (!roadExtend_.empty())
            for (const RoadDesc& r : eng_.world.roads)
                if (r.name == roadExtend_ && !r.points.empty()) pts.push_back(r.points.back());
        pts.insert(pts.end(), roadDraft_.begin(), roadDraft_.end());
        ImGuiIO& io = ImGui::GetIO();
        float3 hit;
        if (!io.WantCaptureMouse && terrainHit(mouseRay(io.MousePos.x, io.MousePos.y), hit)) {
            float2 m{hit.x, hit.z};
            if (snap_ != io.KeyCtrl) m = {snapTo(m.x, snapMove_), snapTo(m.y, snapMove_)};
            if (!pts.empty()) groundPath({pts.back(), m}, IM_COL32(255, 255, 255, 140), 1.5f);
            groundDot(m, IM_COL32(255, 255, 255, 200), 4.f);
        }
        groundPath(pts, kHot, 2.5f);
        for (float2 p : roadDraft_) groundDot(p, kHot, 5.f);
    }
    // Place: a marker where the click would put the new entity.
    if (tool_ == Tool::Place) {
        ImGuiIO& io = ImGui::GetIO();
        if (!io.WantCaptureMouse) {
            Hit h = pick(mouseRay(io.MousePos.x, io.MousePos.y), false, true);
            float sx, sy;
            if (h.terrain && project(h.point, sx, sy)) {
                dl->AddCircle({sx, sy}, 10.f, kHot, 0, 2.f);
                dl->AddText({sx + 12, sy - 7}, kHot, placePrefix_.c_str());
            }
        }
    }
}

void Editor::viewportInput() {
    ImGuiIO& io = ImGui::GetIO();
    World& world = eng_.world;
    flecs::entity e = selected_.empty() ? flecs::entity() : world.find(selected_);
    bool overUi = io.WantCaptureMouse || ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow);
    bool flying = eng_.flyCamera.active();
    float mx = io.MousePos.x, my = io.MousePos.y;
    Handle hover = Handle::None;

    if (drag_.handle != Handle::None) {
        if (drag_.handle != Handle::RoadPoint && !e) drag_ = {}; // entity vanished (undo from MCP)
        else if (io.MouseDown[0]) updateDrag(e, mx, my);
        else endDrag(e);
    } else if (!overUi && !flying && io.MousePos.x > -1e30f) {
        if (e && (tool_ == Tool::Move || tool_ == Tool::Rotate || tool_ == Tool::Scale)) hover = hoverHandle(e, mx, my);
        int roadPoint = -1;
        if (!selectedRoad_.empty() && tool_ != Tool::Road && tool_ != Tool::Place)
            for (const RoadDesc& r : world.roads)
                if (r.name == selectedRoad_)
                    for (size_t i = 0; i < r.points.size(); ++i) {
                        float sx, sy;
                        float2 p = r.points[i];
                        if (project({p.x, groundAt(p.x, p.y) + 0.3f, p.y}, sx, sy) && std::hypot(mx - sx, my - sy) < 9.f)
                            roadPoint = (int)i;
                    }
        if (io.MouseWheel != 0) { // zoom toward what is under the cursor
            Ray r = mouseRay(mx, my);
            Hit h = pick(r, false, true);
            float dist = h.t < 1e30f ? h.t : 50.f;
            if (flecs::entity cam = world.activeCamera()) {
                Transform ct = cam.get<Transform>();
                float step = std::clamp(io.MouseWheel, -3.f, 3.f) * std::max(dist * 0.15f, 0.5f);
                if (step < dist - 1.f) ct.pos = ct.pos + r.d * step;
                cam.set<Transform>(ct);
                updateView();
            }
        }
        if (ImGui::IsMouseClicked(0)) {
            Ray r = mouseRay(mx, my);
            if (tool_ == Tool::Place) {
                Hit h = pick(r, true, true);
                if (h.t < 1e30f) place(h);
            } else if (tool_ == Tool::Road) {
                float3 hit;
                if (terrainHit(r, hit)) {
                    float2 p{hit.x, hit.z};
                    if (snap_ != io.KeyCtrl) p = {snapTo(p.x, snapMove_), snapTo(p.y, snapMove_)};
                    if (roadDraft_.empty() || length(roadDraft_.back() - p) > 0.5f) roadDraft_.push_back(p);
                    else if (ImGui::IsMouseDoubleClicked(0)) finishRoad(); // double-click on the last point
                }
            } else if (hover != Handle::None) {
                beginDrag(e, hover, mx, my);
            } else if (roadPoint >= 0) {
                drag_ = {};
                drag_.handle = Handle::RoadPoint;
                drag_.roadPoint = roadPoint;
                for (const RoadDesc& rd : world.roads)
                    if (rd.name == selectedRoad_) drag_.roadPoints = rd.points;
            } else {
                Hit h = pick(r, true, false);
                if (!h.name.empty()) select(h.name);
                else if (!h.road.empty()) selectRoad(h.road);
                else select("");
            }
        }
    }
    drawOverlay(e, hover);
}

} // namespace kairn
