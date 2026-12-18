#pragma once
// Game UI: HUDs and menus as RmlUi documents (RML markup + RCSS styles) in the project, bound to Luau data models,
// drawn by the renderer over the game (docs/ui.md). Only engine/ui includes RmlUi.
//
// Frame: the app feeds input events (window pixels), then update() runs RmlUi (data bindings, layout, animations)
// and records the geometry as a UiFrame that renderFrame and `look` draw.
#include "core/math.h"
#include "render/ui_frame.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace kairn {
class Renderer;
class World;
}

namespace kairn::ui {

// `world` feeds the generated "#map" image.
bool init(const std::filesystem::path& projectDir, const std::filesystem::path& engineDataDir, Renderer& renderer,
          World& world);
void shutdown();

void resize(uint32_t pixelW, uint32_t pixelH);
void update(float dt);                // dt: real time (menus animate while the game is paused)
const UiFrame* frame();               // the last update's geometry; null before the first
bool onFileChanged(const std::filesystem::path& p); // .rml / .rcss / fonts: reloads what uses them; true if handled

// Before the main script reloads: documents, models and listeners made by scripts are removed (the script makes
// them again), so a reload never doubles a HUD.
void reset();

// --- input (pixels in the window; buttons 0 left, 1 right, 2 middle; mods: 1 ctrl, 2 shift, 4 alt, 8 meta) ---
// Each returns true when the UI took the event (the game should not see it).
bool mouseMove(float x, float y, int mods);
bool mouseButton(int button, bool down, int mods);
bool mouseWheel(float dy, int mods);
void mouseLeave();
bool key(const std::string& control, bool down, int mods); // control: "key:escape" (engine/input names)
bool text(const std::string& utf8);
bool modal();          // a shown document was opened with modal = true: it owns the mouse and keyboard
bool textInputActive(); // a text field has focus (the app turns on text input)

// --- scripts (docs/ui.md). Errors are returned as text. ---
using Callback = std::function<void(const nlohmann::json& args)>;
// open(path, {show, modal, input}) -> document id (an already-open path returns its id)
std::string open(const std::string& path, const nlohmann::json& opts, uint32_t& id);
std::string show(uint32_t id, const nlohmann::json& opts);
std::string hide(uint32_t id);
std::string close(uint32_t id);
// A data model: values (numbers, strings, booleans, lists, tables) and functions for data-event-* attributes.
// Create it before opening documents that use it.
std::string model(const std::string& name, const nlohmann::json& values, std::map<std::string, Callback> functions);
std::string set(const std::string& name, const nlohmann::json& values); // merges; changed keys redraw
nlohmann::json get(const std::string& name);
// Calls fn(event) for `event` on elements matching `selector` in the document (now or added later).
std::string on(uint32_t id, const std::string& selector, const std::string& event, Callback fn);
// Reads (and with `set`, changes; `click`/`focus` act on it) the first element matching `selector`.
std::string element(uint32_t id, const std::string& selector, const nlohmann::json* set, nlohmann::json& out);
nlohmann::json state();
nlohmann::json map();

// The director's overlay (data/ui/cinematic.rml), over every document: letterbox bars, a fade, a subtitle.
struct Overlay {
    float bars = 0;  // 0-1: how far the 2.39:1 letterbox bars are in
    float fade = 0;  // 0-1 of fadeColor over everything
    float3 fadeColor{0, 0, 0};
    std::string who, line, hint; // subtitle (speaker, text); hint bottom-right ("Skip: Space / A")
    bool hideHud = false;        // hide the project's documents (not modal ones, such as a pause menu)
};
void overlay(const Overlay& o);
void hideHud(bool on); // the app hides the project's documents too (the launcher), whatever the overlay says // where the "#map" image lies in the world: {x, z, size, pixels}; null without terrain
std::string status(); // the `status` line; "" with no documents

} // namespace kairn::ui
