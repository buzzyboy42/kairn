// Editor panels (toolbar, outliner, properties, status bar), shortcuts, and the commits that turn every editor
// action into `edit` ops. Viewport picking and gizmos are in viewport.cpp.
#include "editor/editor.h"

#include "agent/world_tools.h"
#include "app/engine.h"
#include "assets/assets.h"
#include "core/log.h"
#include "world/props.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <map>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace kairn {
namespace {

// Rounded for tidy files; "+ 0.f" turns -0 into 0.
float r3(float v) { return std::round(v * 1000.f) / 1000.f + 0.f; }
float r2(float v) { return std::round(v * 100.f) / 100.f + 0.f; }

const char* toolName(int t) {
    static const char* n[] = {"select", "move", "rotate", "scale", "place", "road"};
    return n[t];
}

// Colors in props are [r, g, b(, a)].
bool colorEdit(const char* label, json& arr, bool alpha = false) {
    float c[4] = {1, 1, 1, 1};
    for (size_t i = 0; i < arr.size() && i < 4; ++i) c[i] = arr[i].get<float>();
    bool changed = alpha ? ImGui::ColorEdit4(label, c, ImGuiColorEditFlags_Float) : ImGui::ColorEdit3(label, c, ImGuiColorEditFlags_Float);
    if (changed) {
        arr = json::array();
        for (int i = 0; i < (alpha ? 4 : 3); ++i) arr.push_back(r3(c[i]));
    }
    return changed;
}

} // namespace

Editor::Editor(Engine& eng) : eng_(eng) {}

void Editor::setActive(bool on) {
    if (on == active_) return;
    active_ = on;
    if (on) {
        wasPaused_ = eng_.paused;
        wasFree_ = eng_.game.freeCamera;
        eng_.paused = true;
        eng_.game.freeCamera = true;
        eng_.input.releaseAll();
        rowsAge_ = 1000;
        // Back where the editor camera was last time (the game camera rig moved it meanwhile).
        if (flecs::entity cam = eng_.world.activeCamera(); cam && editorCam_) cam.set<Transform>(*editorCam_);
        log::info("editor", "on: game paused; right mouse + WASD flies, click selects, Tab returns to the game");
    } else {
        if (drag_.handle != Handle::None) endDrag(selected_.empty() ? flecs::entity() : eng_.world.find(selected_));
        if (flecs::entity cam = eng_.world.activeCamera()) editorCam_ = cam.get<Transform>();
        eng_.paused = wasPaused_;
        eng_.game.freeCamera = wasFree_;
        roadDraft_.clear();
        if (tool_ == Tool::Place || tool_ == Tool::Road) tool_ = Tool::Move;
        log::info("editor", "off");
    }
}

std::string Editor::statusLine() const {
    if (!active_) return "";
    std::string s = "editor: on";
    if (!selected_.empty()) s += ", selected " + selected_;
    else if (!selectedRoad_.empty()) s += ", selected road " + selectedRoad_;
    return s + std::format(" ({})", toolName((int)tool_));
}

void Editor::frame(float dt) {
    time_ += dt;
    // The selection was destroyed (undo, MCP, a script): drop it, unless it only sits in an unloaded cell.
    if (!selected_.empty() && !eng_.world.find(selected_) && !eng_.streaming.cellOf(selected_)) select("");
    if (!selectedRoad_.empty() && std::none_of(eng_.world.roads.begin(), eng_.world.roads.end(),
                                               [&](const RoadDesc& r) { return r.name == selectedRoad_; }))
        selectRoad("");
    updateView();
    shortcuts();
    toolbar();
    outliner();
    properties();
    statusBar();
    viewportInput();
}

// --- commits ---------------------------------------------------------------------------------

void Editor::applyResult(const std::string& text, bool error) {
    result_ = text;
    resultError_ = error;
    resultTime_ = time_;
    if (error) log::warn("editor", "{}", text);
    rowsAge_ = 1000;
    jsonFor_.clear(); // refill the JSON box from the new state
}

bool Editor::commit(const json& ops) {
    // One op or a list (a braced single json can arrive either way).
    json list = ops.is_array() ? ops : json::array({ops});
    ToolResult r = applyEdit(eng_, {{"ops", list}});
    applyResult(r.text, r.isError);
    return !r.isError;
}

bool Editor::commitProps(const std::string& name, const json& props) {
    return commit({{{"op", "set"}, {"name", name}, {"props", props}}});
}

void Editor::restore(const std::string& name, const json& props) {
    flecs::entity e = eng_.world.find(name);
    if (!e || props.is_null()) return;
    json p = props;
    p.erase("name");
    resetProps(e);
    applyProps(eng_.world, e, p);
}

void Editor::commitTransform(flecs::entity e, const json& before) {
    const Transform& t = e.get<Transform>();
    json p;
    float y = t.pos.y;
    if (e.has<Grounded>()) y -= groundAt(t.pos.x, t.pos.z); // grounded: pos[1] is the height above the terrain
    p["pos"] = {r3(t.pos.x), r3(y), r3(t.pos.z)};
    float3 eu = eulerFromQuat(t.rot);
    p["rot"] = {r2(eu.x), r2(eu.y), r2(eu.z)};
    if (t.scale.x == t.scale.y && t.scale.y == t.scale.z) p["scale"] = r3(t.scale.x);
    else p["scale"] = {r3(t.scale.x), r3(t.scale.y), r3(t.scale.z)};
    // Keep files tidy: leave out rot/scale that are still defaults and weren't there before.
    if (eu == float3{} && !(before.contains("rot") && before["rot"] != json{0, 0, 0})) p["rot"] = nullptr;
    if (p["scale"] == 1 && !(before.contains("scale") && before["scale"] != 1)) p["scale"] = nullptr;
    std::string name = e.name().c_str();
    if (!commitProps(name, p)) restore(name, before);
}

std::string Editor::uniqueName(const std::string& prefix) const {
    for (int i = 1;; ++i) {
        std::string n = std::format("{}_{}", prefix, i);
        bool roadTaken = std::any_of(eng_.world.roads.begin(), eng_.world.roads.end(), [&](const RoadDesc& r) { return r.name == n; });
        if (!eng_.world.find(n) && !roadTaken) return n;
    }
}

void Editor::place(const Hit& hit) {
    json props = placeProps_;
    float x = hit.point.x, z = hit.point.z;
    if (snap_ != ImGui::GetIO().KeyCtrl) x = std::round(x / snapMove_) * snapMove_, z = std::round(z / snapMove_) * snapMove_;
    if (hit.name.empty() && eng_.world.terrain) { // on the terrain (or a road): stay on it when the terrain changes
        props["ground"] = true;
        props["pos"] = {r3(x), r3(placeLift_), r3(z)};
    } else {
        props["pos"] = {r3(x), r3(hit.point.y + placeLift_), r3(z)};
    }
    std::string name = uniqueName(placePrefix_);
    json op = {{"op", "spawn"}, {"name", name}, {"props", props}};
    if (eng_.world.streaming) op["cell"] = true; // saved in the cell file where it stands
    if (commit({op})) {
        select(name);
        if (!ImGui::GetIO().KeyShift) tool_ = Tool::Move; // Shift-click keeps placing
    }
}

void Editor::finishRoad() {
    if (!roadExtend_.empty()) {
        auto it = std::find_if(eng_.world.roads.begin(), eng_.world.roads.end(), [&](const RoadDesc& r) { return r.name == roadExtend_; });
        if (it != eng_.world.roads.end() && !roadDraft_.empty()) {
            json pts = json::array();
            for (float2 p : it->points) pts.push_back({r2(p.x), r2(p.y)});
            for (float2 p : roadDraft_) pts.push_back({r2(p.x), r2(p.y)});
            commit({{{"op", "roads"}, {"props", {{roadExtend_, {{"points", pts}}}}}}});
            selectRoad(roadExtend_);
        }
    } else if (roadDraft_.size() >= 2) {
        json pts = json::array();
        for (float2 p : roadDraft_) pts.push_back({r2(p.x), r2(p.y)});
        std::string name = uniqueName("road");
        json road = {{"points", pts}, {"width", r2(roadWidth_)}, {"surface", roadSurface_ ? "dirt" : "asphalt"}};
        json op = {{"op", "roads"}, {"props", {{name, road}}}};
        if (commit(json::array({op}))) selectRoad(name);
    } else {
        applyResult("a road needs at least 2 points: click on the terrain to add them", true);
        return;
    }
    roadDraft_.clear();
    roadExtend_.clear();
    tool_ = Tool::Move;
}

std::string Editor::sourceOf(flecs::entity e) const {
    if (const CellOwned* c = e.try_get<CellOwned>()) return std::format("cell {}_{}", c->cx, c->cz);
    return e.has<SceneOwned>() ? "scene" : "script";
}

void Editor::select(const std::string& name) {
    selected_ = name;
    selectedRoad_.clear();
    jsonFor_.clear();
}

void Editor::selectRoad(const std::string& name) {
    selectedRoad_ = name;
    selected_.clear();
}

void Editor::scanModels() {
    models_.clear();
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(eng_.projectDir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == ".glb" || ext == ".gltf" || ext == ".fbx" || ext == ".obj")
            models_.push_back(fs::relative(it->path(), eng_.projectDir, ec).generic_string());
    }
    std::sort(models_.begin(), models_.end());
}

// --- shortcuts -------------------------------------------------------------------------------

void Editor::shortcuts() {
    ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput) return;
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z)) {
        ToolResult r = applyEdit(eng_, {{"undo", true}});
        applyResult(r.text, r.isError);
    }
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z) || ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y)) {
        ToolResult r = applyEdit(eng_, {{"redo", true}});
        applyResult(r.text, r.isError);
    }
    flecs::entity e = selected_.empty() ? flecs::entity() : eng_.world.find(selected_);
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_D) && e) duplicate();
    if (eng_.flyCamera.active() || io.KeyCtrl || io.KeySuper) return; // WASDQE fly the camera
    toolKeys(e);
}

void Editor::duplicate() {
    flecs::entity e = selected_.empty() ? flecs::entity() : eng_.world.find(selected_);
    if (!e) return;
    {
        json p = getProps(eng_.world, e);
        std::string base = selected_;
        while (!base.empty() && (std::isdigit((unsigned char)base.back()) || base.back() == '_')) base.pop_back();
        std::string as = uniqueName(base.empty() ? "copy" : base);
        float step = std::max(snapMove_, 1.f);
        json pos = p["pos"];
        pos[0] = r3(pos[0].get<float>() + step);
        json op = {{"op", "copy"}, {"name", selected_}, {"as", as}, {"props", {{"pos", pos}}}};
        if (eng_.world.streaming && !e.has<SceneOwned>()) op["cell"] = true;
        if (commit({op})) select(as);
    }
}

// Single keys (not while flying or typing).
void Editor::toolKeys(flecs::entity e) {
    if (ImGui::IsKeyPressed(ImGuiKey_Q, false)) tool_ = Tool::Select;
    if (ImGui::IsKeyPressed(ImGuiKey_W, false)) tool_ = Tool::Move;
    if (ImGui::IsKeyPressed(ImGuiKey_E, false)) tool_ = Tool::Rotate;
    if (ImGui::IsKeyPressed(ImGuiKey_R, false)) tool_ = Tool::Scale;
    if (ImGui::IsKeyPressed(ImGuiKey_F, false)) frameSelection();
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) && tool_ == Tool::Road) finishRoad();
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (drag_.handle != Handle::None) {
            restore(selected_, drag_.before); // cancel the drag: back to where it started
            drag_ = {};
        } else if (tool_ == Tool::Road || tool_ == Tool::Place) {
            roadDraft_.clear();
            roadExtend_.clear();
            tool_ = Tool::Move;
        } else {
            select("");
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)) {
        if (tool_ == Tool::Road) {
            if (!roadDraft_.empty()) roadDraft_.pop_back();
        } else if (e) {
            if (commit({{{"op", "destroy"}, {"name", selected_}}})) select("");
        } else if (!selectedRoad_.empty()) {
            if (commit({{{"op", "roads"}, {"props", {{selectedRoad_, nullptr}}}}})) selectRoad("");
        }
    }
    if (ImGui::IsKeyPressed(ImGuiKey_End, false) && e) { // drop to the ground: bottom of the bounds on the terrain
        float3 mn{0, 0, 0}, mx{0, 0, 0};
        localBounds(e, mn, mx);
        const Transform& t = e.get<Transform>();
        json p = {{"pos", {r3(t.pos.x), r3(-mn.y * t.scale.y), r3(t.pos.z)}}};
        if (eng_.world.terrain) p["ground"] = true;
        else p["pos"][1] = r3(-mn.y * t.scale.y);
        commitProps(selected_, p);
    }
}

// --- panels ----------------------------------------------------------------------------------

void Editor::toolbar() {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize({io.DisplaySize.x, 0});
    ImGui::Begin("##toolbar", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
    auto toolButton = [&](const char* label, Tool t) {
        bool on = tool_ == t;
        if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::Button(label)) {
            tool_ = t;
            if (t != Tool::Road) roadDraft_.clear();
        }
        if (on) ImGui::PopStyleColor();
        ImGui::SameLine();
    };
    toolButton("Select Q", Tool::Select);
    toolButton("Move W", Tool::Move);
    toolButton("Rotate E", Tool::Rotate);
    toolButton("Scale R", Tool::Scale);
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::Checkbox("Snap", &snap_);
    ImGui::SetItemTooltip("Hold Cmd while dragging to invert");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(55);
    ImGui::DragFloat("##sm", &snapMove_, 0.05f, 0.05f, 50.f, "%.2g m");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(45);
    ImGui::DragFloat("##sr", &snapRot_, 0.5f, 1.f, 90.f, "%.0f°");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(45);
    ImGui::DragFloat("##ss", &snapScale_, 0.01f, 0.01f, 5.f, "%.2gx");
    ImGui::SameLine();
    ImGui::TextDisabled("|  Place:");
    ImGui::SameLine();
    auto placeButton = [&](const char* label, const char* prefix, json props, float lift) {
        if (ImGui::Button(label)) {
            tool_ = Tool::Place;
            placeProps_ = std::move(props);
            placePrefix_ = prefix;
            placeLift_ = lift;
        }
        ImGui::SameLine();
    };
    placeButton("Cube", "cube", {{"primitive", "cube"}}, 0.5f);
    placeButton("Sphere", "sphere", {{"primitive", "sphere"}}, 0.5f);
    placeButton("Plane", "plane", {{"primitive", "plane"}, {"scale", {10, 1, 10}}}, 0.01f);
    placeButton("Building", "building", {{"building", {{"size", {10, 8}}, {"floors", 3}}}}, 0.f);
    if (ImGui::Button("Model...")) {
        scanModels();
        ImGui::OpenPopup("models");
    }
    if (ImGui::BeginPopup("models")) {
        static char filter[64] = {};
        ImGui::SetNextItemWidth(260);
        ImGui::InputTextWithHint("##filter", "filter", filter, sizeof filter);
        if (models_.empty()) ImGui::TextDisabled("no .glb/.gltf/.fbx/.obj files in the project");
        ImGui::BeginChild("list", {360, 300});
        for (const std::string& m : models_) {
            if (*filter && m.find(filter) == std::string::npos) continue;
            if (ImGui::Selectable(m.c_str())) {
                tool_ = Tool::Place;
                placeProps_ = {{"model", m}};
                std::string stem = fs::path(m).stem().string();
                placePrefix_ = stem.empty() ? "model" : stem;
                const Model* md = eng_.assets->model(m);
                placeLift_ = md && md->error.empty() && md->boundsMin.x <= md->boundsMax.x ? -md->boundsMin.y : 0.f;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndChild();
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Road")) {
        tool_ = Tool::Road;
        roadDraft_.clear();
        roadExtend_.clear();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::BeginDisabled(undoDepth() == 0);
    if (ImGui::Button(std::format("Undo ({})", undoDepth()).c_str())) {
        ToolResult r = applyEdit(eng_, {{"undo", true}});
        applyResult(r.text, r.isError);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(redoDepth() == 0);
    if (ImGui::Button(std::format("Redo ({})", redoDepth()).c_str())) {
        ToolResult r = applyEdit(eng_, {{"redo", true}});
        applyResult(r.text, r.isError);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("|  Tab: play");
    ImGui::End();
}

void Editor::outliner() {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({0, 44}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({270, std::max(io.DisplaySize.y - 80, 200.f)}, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Outliner")) {
        ImGui::End();
        return;
    }
    if (++rowsAge_ > 20) { // a few times a second is plenty; cells stream in and out
        rowsAge_ = 0;
        rows_.clear();
        eng_.world.ecs().each([&](flecs::entity e, const Transform&) {
            const char* n = e.name().c_str();
            if (!n || !*n) return;
            if (const CellOwned* c = e.try_get<CellOwned>(); c && c->generated) return;
            std::string what = "empty";
            if (e.has<Building>()) what = "building";
            else if (const Primitive* p = e.try_get<Primitive>()) what = p->kind == PrimitiveKind::Cube ? "cube" : p->kind == PrimitiveKind::Sphere ? "sphere" : "plane";
            else if (const ModelRef* m = e.try_get<ModelRef>()) what = fs::path(m->path).filename().string();
            if (e.has<Camera>()) what = "camera";
            else if (e.has<Character>()) what = "character";
            rows_.push_back({n, sourceOf(e), what});
        });
        std::sort(rows_.begin(), rows_.end(), [](const Row& a, const Row& b) {
            return a.group != b.group ? (a.group == "scene") > (b.group == "scene") || (a.group != "scene" && b.group != "scene" && a.group < b.group)
                                      : a.name < b.name;
        });
    }
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##search", "search names", search_, sizeof search_);
    std::string q = search_;
    std::transform(q.begin(), q.end(), q.begin(), ::tolower);
    auto matches = [&](const std::string& s) {
        if (q.empty()) return true;
        std::string l = s;
        std::transform(l.begin(), l.end(), l.begin(), ::tolower);
        return l.find(q) != std::string::npos;
    };
    ImGui::BeginChild("rows");
    // Roads (scene "roads" section).
    if (!eng_.world.roads.empty()) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
        if (ImGui::TreeNode("roads", "roads (%d)", (int)eng_.world.roads.size())) {
            for (const RoadDesc& r : eng_.world.roads) {
                if (!matches(r.name)) continue;
                if (ImGui::Selectable(r.name.c_str(), selectedRoad_ == r.name, ImGuiSelectableFlags_AllowDoubleClick)) {
                    selectRoad(r.name);
                    if (ImGui::IsMouseDoubleClicked(0)) frameSelection();
                }
            }
            ImGui::TreePop();
        }
    }
    size_t i = 0;
    while (i < rows_.size()) {
        size_t j = i;
        int shown = 0;
        while (j < rows_.size() && rows_[j].group == rows_[i].group) shown += matches(rows_[j++].name);
        if (shown) {
            const std::string& g = rows_[i].group;
            bool hasSel = false;
            for (size_t k = i; k < j; ++k) hasSel |= rows_[k].name == selected_;
            if (g == "scene" || !q.empty()) ImGui::SetNextItemOpen(true, ImGuiCond_Once);
            if (hasSel && drag_.handle == Handle::None && ImGui::IsWindowAppearing()) ImGui::SetNextItemOpen(true);
            if (ImGui::TreeNode(g.c_str(), "%s (%d)", g.c_str(), shown)) {
                if (ImGui::BeginTable("t", 2, ImGuiTableFlags_SizingStretchProp)) {
                    for (size_t k = i; k < j; ++k) {
                        const Row& r = rows_[k];
                        if (!matches(r.name)) continue;
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        if (ImGui::Selectable(r.name.c_str(), selected_ == r.name,
                                              ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                            select(r.name);
                            if (ImGui::IsMouseDoubleClicked(0)) frameSelection();
                        }
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%s", r.what.c_str());
                    }
                    ImGui::EndTable();
                }
                ImGui::TreePop();
            }
        }
        i = j;
    }
    ImGui::EndChild();
    ImGui::End();
}

void Editor::roadProperties() {
    auto it = std::find_if(eng_.world.roads.begin(), eng_.world.roads.end(), [&](const RoadDesc& r) { return r.name == selectedRoad_; });
    if (it == eng_.world.roads.end()) {
        ImGui::TextDisabled("road %s is gone", selectedRoad_.c_str());
        return;
    }
    RoadDesc r = *it;
    ImGui::Text("road %s", r.name.c_str());
    ImGui::TextDisabled("scene, %d points (drag them in the view)", (int)r.points.size());
    ImGui::Separator();
    float w = r.width;
    ImGui::DragFloat("width", &w, 0.1f, 2.f, 40.f, "%.1f m");
    if (ImGui::IsItemDeactivatedAfterEdit()) commit({{{"op", "roads"}, {"props", {{r.name, {{"width", r2(w)}}}}}}});
    int surface = r.surface == RoadSurface::Dirt;
    if (ImGui::Combo("surface", &surface, "asphalt\0dirt\0"))
        commit({{{"op", "roads"}, {"props", {{r.name, {{"surface", surface ? "dirt" : "asphalt"}}}}}}});
    if (ImGui::Button("Add points")) {
        tool_ = Tool::Road;
        roadExtend_ = r.name;
        roadDraft_.clear();
    }
    ImGui::SetItemTooltip("Click on the terrain to extend the road from its last point; Enter finishes");
    ImGui::SameLine();
    if (ImGui::Button("Frame (F)")) frameSelection();
    ImGui::SameLine();
    if (ImGui::Button("Delete")) {
        if (commit({{{"op", "roads"}, {"props", {{r.name, nullptr}}}}})) selectRoad("");
    }
}

void Editor::properties() {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({io.DisplaySize.x - 340, 44}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({340, std::max(io.DisplaySize.y - 90, 300.f)}, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Properties")) {
        ImGui::End();
        return;
    }
    if (tool_ == Tool::Road) {
        ImGui::Text(roadExtend_.empty() ? "New road" : "Extending road %s", roadExtend_.c_str());
        ImGui::TextWrapped("Click on the terrain to add points. Enter (or double-click) finishes, Backspace removes the last "
                           "point, Esc cancels.");
        if (roadExtend_.empty()) {
            ImGui::DragFloat("width", &roadWidth_, 0.1f, 2.f, 40.f, "%.1f m");
            ImGui::Combo("surface", &roadSurface_, "asphalt\0dirt\0");
        }
        ImGui::Text("%d point(s)", (int)roadDraft_.size());
        if (ImGui::Button("Finish (Enter)")) finishRoad();
        ImGui::End();
        return;
    }
    if (!selectedRoad_.empty()) {
        roadProperties();
        ImGui::End();
        return;
    }
    flecs::entity e = selected_.empty() ? flecs::entity() : eng_.world.find(selected_);
    if (!e) {
        ImGui::TextDisabled(selected_.empty() ? "Click something to select it." : "%s is not loaded.", selected_.c_str());
        ImGui::End();
        return;
    }
    World& world = eng_.world;
    std::string name = selected_;
    ImGui::Text("%s", name.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("(%s)", sourceOf(e).c_str());

    // Transform: live while dragging a field, saved when it is released.
    Transform t = e.get<Transform>();
    float3 eu = eulerFromQuat(t.rot) + float3{0, 0, 0}; // no "-0.0°"
    bool changed = false;
    changed |= ImGui::DragFloat3("position", &t.pos.x, 0.05f, 0, 0, "%.2f");
    bool posActivated = ImGui::IsItemActivated(), posDone = ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::DragFloat3("rotation", &eu.x, 0.5f, 0, 0, "%.1f°")) {
        t.rot = quatFromEuler(eu);
        changed = true;
    }
    bool rotActivated = ImGui::IsItemActivated(), rotDone = ImGui::IsItemDeactivatedAfterEdit();
    changed |= ImGui::DragFloat3("scale", &t.scale.x, 0.01f, 0.01f, 1000.f, "%.2f");
    bool scaleActivated = ImGui::IsItemActivated(), scaleDone = ImGui::IsItemDeactivatedAfterEdit();
    if (posActivated || rotActivated || scaleActivated) widgetBefore_ = getProps(world, e);
    if (changed) e.set<Transform>(t);
    if (posDone || rotDone || scaleDone) commitTransform(e, widgetBefore_);

    bool grounded = e.has<Grounded>();
    if (ImGui::Checkbox("on the ground", &grounded)) {
        // Turning it on keeps the current height above the terrain; off keeps the world height.
        float y = grounded ? t.pos.y - groundAt(t.pos.x, t.pos.z) : t.pos.y;
        commitProps(name, {{"ground", grounded}, {"pos", {r3(t.pos.x), r3(y), r3(t.pos.z)}}});
    }
    ImGui::SetItemTooltip("Height is kept above the terrain when it changes (End drops it onto the ground)");

    json p = getProps(world, e);
    if (p.contains("primitive")) {
        int kind = p["primitive"] == "sphere" ? 1 : p["primitive"] == "plane" ? 2 : 0;
        if (ImGui::Combo("primitive", &kind, "cube\0sphere\0plane\0"))
            commitProps(name, {{"primitive", kind == 1 ? "sphere" : kind == 2 ? "plane" : "cube"}});
    }
    if (p.contains("model")) {
        ImGui::LabelText("model", "%s", p["model"].get<std::string>().c_str());
        // Animation: none, locomotion, or one of the model's clips (rigged models only).
        const Model* md = eng_.assets->model(p["model"].get<std::string>());
        if (md && md->skin && !md->skin->clips.empty()) {
            std::vector<std::string> items = {"none", "locomotion"};
            for (auto& c : md->skin->clips) items.push_back(c.name);
            int cur = 0;
            if (p.contains("animation")) {
                const json& a = p["animation"];
                std::string v = a.is_string() ? a.get<std::string>() : a.value("locomotion", false) ? "locomotion" : a.value("clip", "");
                for (size_t i = 1; i < items.size(); ++i)
                    if (items[i] == v) cur = (int)i;
            }
            std::string list;
            for (auto& it : items) list += it + '\0';
            if (ImGui::Combo("animation", &cur, list.c_str()))
                commitProps(name, {{"animation", cur == 0 ? json(nullptr) : json(items[cur])}});
        }
    }

    // Material (primitives; a tint and glow for models).
    if (p.contains("primitive") || p.contains("model")) {
        ImGui::SeparatorText("material");
        json m = p.value("material", json::object());
        if (!m.contains("color")) m["color"] = {1, 1, 1};
        if (!m.contains("roughness")) m["roughness"] = 0.5;
        if (!m.contains("metallic")) m["metallic"] = 0;
        if (!m.contains("emissive")) m["emissive"] = {0, 0, 0};
        bool live = false, done = false, act = false;
        auto track = [&] {
            act |= ImGui::IsItemActivated();
            done |= ImGui::IsItemDeactivatedAfterEdit();
        };
        live |= colorEdit("color", m["color"]);
        track();
        float rough = m["roughness"].get<float>(), metal = m["metallic"].get<float>();
        if (ImGui::SliderFloat("roughness", &rough, 0, 1)) m["roughness"] = r3(rough), live = true;
        track();
        if (ImGui::SliderFloat("metallic", &metal, 0, 1)) m["metallic"] = r3(metal), live = true;
        track();
        float em[3] = {m["emissive"][0].get<float>(), m["emissive"][1].get<float>(), m["emissive"][2].get<float>()};
        if (ImGui::DragFloat3("emissive", em, 0.01f, 0.f, 100.f, "%.2f")) {
            m["emissive"] = {r3(em[0]), r3(em[1]), r3(em[2])};
            live = true;
        }
        ImGui::SetItemTooltip("Glow; 1 = 1000 cd/m² (a phone screen). Street lamp bulbs are 20+");
        track();
        if (act) widgetBefore_ = getProps(world, e);
        if (live) applyProps(world, e, {{"material", m}}); // preview
        if (done && !commitProps(name, {{"material", m}})) restore(name, widgetBefore_);
    }

    // Building: saved when a field is released (each change generates a new mesh).
    if (p.contains("building") && p["building"].is_object()) {
        ImGui::SeparatorText("building");
        json b = p["building"];
        json patch;
        if (b.contains("size")) {
            float sz[2] = {b["size"][0].get<float>(), b["size"][1].get<float>()};
            ImGui::DragFloat2("size", sz, 0.1f, 2.f, 200.f, "%.1f m");
            if (ImGui::IsItemDeactivatedAfterEdit()) patch["size"] = {r2(sz[0]), r2(sz[1])};
        } else {
            ImGui::TextDisabled("footprint: %d points (edit in JSON)", (int)b["footprint"].size());
        }
        int floors = b.value("floors", 2);
        if (ImGui::InputInt("floors", &floors) && floors >= 1 && floors <= 100) patch["floors"] = floors;
        float fh = b.value("floor_height", 3.2f);
        ImGui::DragFloat("floor height", &fh, 0.02f, 2.4f, 8.f, "%.2f m");
        if (ImGui::IsItemDeactivatedAfterEdit()) patch["floor_height"] = r2(fh);
        int roof = b.value("roof", std::string("flat")) == "gable";
        if (ImGui::Combo("roof", &roof, "flat\0gable\0")) patch["roof"] = roof ? "gable" : "flat";
        json col = b.value("color", json{0.72, 0.68, 0.6}), rc = b.value("roof_color", json{0.3, 0.29, 0.28});
        colorEdit("wall color", col);
        if (ImGui::IsItemDeactivatedAfterEdit()) patch["color"] = col;
        colorEdit("roof color", rc);
        if (ImGui::IsItemDeactivatedAfterEdit()) patch["roof_color"] = rc;
        bool windows = b.value("windows", true);
        if (ImGui::Checkbox("windows", &windows)) patch["windows"] = windows;
        if (!patch.is_null()) commitProps(name, {{"building", patch}});
    }

    if (!p.contains("character") && !p.contains("camera")) {
        ImGui::SeparatorText("physics");
        int body = 0;
        if (p.contains("body")) {
            const json& bd = p["body"];
            std::string type = bd.is_string() ? bd.get<std::string>() : bd.value("type", std::string("static"));
            body = type == "static" ? 1 : type == "dynamic" ? 2 : 3;
        }
        if (ImGui::Combo("body", &body, "none\0static\0dynamic\0kinematic\0")) {
            const char* types[] = {"", "static", "dynamic", "kinematic"};
            commitProps(name, {{"body", body ? json(types[body]) : json(nullptr)}});
        }
    }

    // Everything else: the entity's props as JSON (merged like MCP `set`; null removes a field).
    ImGui::SeparatorText("JSON");
    if (jsonFor_ != name) {
        json shown = p;
        shown.erase("name");
        jsonText_ = shown.dump(1);
        jsonFor_ = name;
    }
    std::vector<char> buf(jsonText_.begin(), jsonText_.end());
    buf.resize(jsonText_.size() + 4096, 0);
    if (ImGui::InputTextMultiline("##json", buf.data(), buf.size(), {-1, ImGui::GetTextLineHeight() * 9}))
        jsonText_ = buf.data();
    if (ImGui::Button("Apply JSON")) {
        try {
            json patch = json::parse(jsonText_);
            commitProps(name, patch);
        } catch (const std::exception& ex) {
            applyResult(std::string("JSON: ") + ex.what(), true);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Revert")) jsonFor_.clear();

    ImGui::Separator();
    if (ImGui::Button("Frame (F)")) frameSelection();
    ImGui::SameLine();
    if (ImGui::Button("Duplicate (Cmd D)")) duplicate();
    ImGui::SameLine();
    if (ImGui::Button("Delete")) {
        if (commit({{{"op", "destroy"}, {"name", name}}})) select("");
    }
    ImGui::End();
}

void Editor::statusBar() {
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos({0, io.DisplaySize.y}, ImGuiCond_Always, {0, 1});
    ImGui::SetNextWindowSize({io.DisplaySize.x, 0});
    ImGui::Begin("##status", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
    const char* hint = "";
    switch (tool_) {
    case Tool::Select: hint = "Click to select. Right mouse + WASD/QE flies, F frames, Del deletes, Cmd Z undoes"; break;
    case Tool::Move: hint = "Drag an arrow, a square (plane) or the dot (along the ground). Cmd inverts snapping. End drops to the ground"; break;
    case Tool::Rotate: hint = "Drag a ring to rotate around that axis"; break;
    case Tool::Scale: hint = "Drag an axis box, or the center box to scale evenly"; break;
    case Tool::Place: hint = "Click to place (on the terrain it stays on the ground). Shift-click places more. Esc cancels"; break;
    case Tool::Road: hint = "Click points on the terrain. Enter finishes, Backspace removes a point, Esc cancels"; break;
    }
    bool recent = time_ - resultTime_ < (resultError_ ? 12.0 : 5.0);
    if (recent && !result_.empty()) {
        std::string first = result_.substr(0, result_.find('\n'));
        ImGui::TextColored(resultError_ ? ImVec4(1, 0.45f, 0.4f, 1) : ImVec4(0.6f, 0.9f, 0.6f, 1), "%s", first.c_str());
        if (result_.find('\n') != std::string::npos) ImGui::SetItemTooltip("%s", result_.c_str());
    } else {
        ImGui::TextDisabled("%s", hint);
    }
    ImGui::End();
}

} // namespace kairn
