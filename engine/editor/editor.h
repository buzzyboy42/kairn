#pragma once
// The in-engine editor (Tab): selection, move/rotate/scale gizmos, an outliner, a properties panel, placing
// entities and drawing roads. Every change goes through the same `edit` ops as the MCP tool (agent/world_tools),
// so people and agents share one file format and one undo history.
//
// UI is Dear ImGui (platform input in engine/app, drawing in render/ui_draw.cpp). This file only uses the ImGui
// API, the world and the edit ops, so it stays platform-free.
#include "core/math.h"
#include "world/world.h"

#include <nlohmann/json.hpp>

#include <flecs.h>

#include <optional>
#include <string>
#include <vector>

namespace kairn {

class Engine;

class Editor {
public:
    explicit Editor(Engine& eng);

    bool active() const { return active_; }
    void setActive(bool on); // on: the game pauses and the fly camera takes over; off: back to playing
    // Build the editor UI for this frame. Call between ImGui::NewFrame and ImGui::Render while active.
    void frame(float dt);

    const std::string& selected() const { return selected_; }
    const std::string& selectedRoad() const { return selectedRoad_; }
    std::string statusLine() const; // for MCP `status`: "editor: on, selected crate (move)"

private:
    enum class Tool { Select, Move, Rotate, Scale, Place, Road };
    struct Ray {
        float3 o, d;
    };
    struct Hit {
        float t = 1e30f;
        float3 point;
        std::string name;  // entity hit ("" = none)
        std::string road;  // road hit (a road mesh)
        bool terrain = false;
    };
    enum class Handle { None, AxisX, AxisY, AxisZ, PlaneXZ, PlaneXY, PlaneYZ, Center, RotX, RotY, RotZ, ScaleX, ScaleY, ScaleZ, ScaleAll, RoadPoint };
    struct Drag {
        Handle handle = Handle::None;
        float3 startPos, startScale, pivot, startHit;
        quat startRot;
        float startParam = 0, startAngle = 0, groundOffset = 0;
        bool edgeOn = false; // rotation plane seen edge-on: rotate by horizontal mouse movement instead
        float mx0 = 0, my0 = 0;
        int roadPoint = -1;
        std::vector<float2> roadPoints;
        nlohmann::json before; // props at the start, restored if the commit fails
        bool moved = false;
    };

    // --- viewport (viewport.cpp) ---
    void updateView();
    Ray mouseRay(float mx, float my) const;
    bool project(float3 p, float& sx, float& sy) const;  // false if behind the camera
    bool projectLine(float3 a, float3 b, float& ax, float& ay, float& bx, float& by) const; // clipped at the near plane
    Hit pick(const Ray& r, bool entities, bool terrainToo);
    bool terrainHit(const Ray& r, float3& out, float maxDist = 4000.f) const;
    float groundAt(float x, float z) const; // terrain height (0 without terrain)
    bool localBounds(flecs::entity e, float3& mn, float3& mx);
    float gizmoLength(float3 pivot) const;
    Handle hoverHandle(flecs::entity e, float mx, float my);
    void beginDrag(flecs::entity e, Handle h, float mx, float my);
    void updateDrag(flecs::entity e, float mx, float my);
    void endDrag(flecs::entity e);
    void drawOverlay(flecs::entity e, Handle hover);
    void viewportInput();
    void frameSelection();

    // --- panels and commits (editor.cpp) ---
    void toolbar();
    void outliner();
    void properties();
    void roadProperties();
    void statusBar();
    void shortcuts();
    void toolKeys(flecs::entity e);
    void duplicate();
    void applyResult(const std::string& text, bool error);
    bool commit(const nlohmann::json& ops);           // runs the edit; shows the result; true on success
    bool commitProps(const std::string& name, const nlohmann::json& props);
    void commitTransform(flecs::entity e, const nlohmann::json& before); // saves pos/rot/scale of a live-moved entity
    void restore(const std::string& name, const nlohmann::json& props); // put back live state after a failed commit
    void place(const Hit& hit);
    void finishRoad();
    std::string uniqueName(const std::string& prefix) const;
    std::string sourceOf(flecs::entity e) const;
    void select(const std::string& name);
    void selectRoad(const std::string& name);
    void scanModels();

    Engine& eng_;
    bool active_ = false, wasPaused_ = false, wasFree_ = false;
    std::optional<Transform> editorCam_; // camera pose when the editor was last left
    Tool tool_ = Tool::Move;
    std::string selected_, selectedRoad_;
    Drag drag_;
    bool snap_ = true;
    float snapMove_ = 0.5f, snapRot_ = 15.f, snapScale_ = 0.1f;

    // View for this frame (from the active camera).
    float4x4 view_, viewProj_;
    float3 camPos_, camRight_, camUp_, camFwd_;
    float tanHalf_ = 0.5f, aspect_ = 1, nearZ_ = 0.1f, dispW_ = 1, dispH_ = 1;

    // Placing: the props of the next entity and its name prefix; roads being drawn.
    nlohmann::json placeProps_;
    std::string placePrefix_;
    float placeLift_ = 0; // meters from the hit point to the entity origin (half a cube, a model's base)
    std::vector<float2> roadDraft_;
    std::string roadExtend_; // drawing more points onto this road ("" = a new road)
    float roadWidth_ = 7;
    int roadSurface_ = 0;

    struct Row {
        std::string name, group, what;
    };
    std::vector<Row> rows_; // outliner, refreshed a few times a second
    int rowsAge_ = 1000;
    std::vector<std::string> models_; // project model files (Place panel)
    std::string modelFilter_;
    char search_[128] = {};
    std::string jsonFor_;             // entity the JSON box was filled from
    std::string jsonText_;
    nlohmann::json widgetBefore_;     // props when a property widget became active
    std::string result_;              // last edit result
    bool resultError_ = false;
    double resultTime_ = -1e9;
    double time_ = 0;
};

} // namespace kairn
