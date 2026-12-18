#pragma once
// The engine application: owns every subsystem and runs the frame loop.
#include "app/fly_camera.h"
#include "game/gameplay.h"
#include "input/input.h"
#include "physics/physics.h"
#include "assets/assets.h"
#include "core/filewatch.h"
#include "core/mainqueue.h"
#include "editor/editor.h"
#include "render/renderer.h"
#include "rhi/rhi.h"
#include "script/script.h"
#include "world/scene.h"
#include "world/world.h"

#include <deque>
#include <future>
#include <optional>
#include <filesystem>
#include <memory>
#include <string>

struct SDL_Window;
union SDL_Event;

namespace kairn {

class McpServer;

struct EngineStats {
    float cpuMs = 0;   // smoothed CPU time per frame (excluding vsync wait)
    float frameMs = 0; // smoothed wall time per frame
    uint32_t pixelW = 0, pixelH = 0;
    bool minimized = false; // the window isn't drawn; `look` still works
    // Hitches: frames over 25 ms in the last 10 s (time, ms), and the worst frame in that window.
    std::deque<std::pair<double, float>> slowFrames;
    float worstMs10s = 0;
    uint32_t hitches10s = 0;
};

class Engine {
public:
    Engine();
    ~Engine();
    bool init(int argc, char** argv); // false: quit with exitCode
    int exitCode = 1;
    void run();

    // One simulation step: input → gameplay → scripts → ECS → physics → cameras → environment clock.
    void simulate(float dt);
    // Back to the start: scene file re-applied, script-spawned entities removed, main script reloaded.
    void resetGame();
    void loadGame(const std::string& slot); // reset, then apply the save (save::requestLoad queues it)

    // --- accessed by MCP tools (always on the main thread via mainQueue) ---
    MainQueue mainQueue;
    World world;
    EngineClock clock;
    EngineStats stats;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<Assets> assets;
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<ScriptHost> scripts;
    std::unique_ptr<Physics> physics;
    Input input;
    Gameplay game;
    bool paused = false;
    bool mouseCaptured = false;
    struct GameEvent {
        double time;
        std::string text;
    };
    std::deque<GameEvent> events; // recent gameplay events (jumps, landings, impacts), newest last
    uint64_t eventsTotal = 0;
    void addEvent(std::string text);
    SceneFile scene;
    FlyCamera flyCamera;
    std::filesystem::path engineRoot, projectDir, mainScript, sceneFile;
    std::string gameTitle; // project.json "title" (else its name): the packaged game's window and launcher
    std::string projectName;
    uint64_t statusSeq = 0; // log seq at the last `status` call

    void reloadScene(); // synchronous; incremental (only changed entities are re-applied)
    // Starts a terrain rebuild when the scene's terrain settings changed; swaps it in when done. `wait` blocks.
    void updateTerrain(bool wait = false);
    void syncBuildings(); // generate meshes for new or changed `building` props (shared by identical buildings)
    std::string terrainStatus = "none";
    std::string roadStatus;         // "3 roads, 2.4 km" or ""
    uint32_t roadPieces = 0;
    Streaming streaming;
    std::unique_ptr<Editor> editor; // Tab toggles it
    float3 streamingFocus() const; // where cells load around: the active camera

private:
    void handleInputEvent(const SDL_Event& ev);
    bool handleGameUiEvent(const SDL_Event& ev); // true: the game UI took it
    bool uiWasModal_ = false, textInputOn_ = false;
    void setMouseCapture(bool on);
    void handleFileChanges();
    void reloadMainScript();
    void initUi();                        // Dear ImGui context + SDL3 platform backend
    void toggleEditor();
    std::string uiIniPath_;
    bool startInEditor_ = false;
    bool cookOnly_ = false;
    bool shipping_ = false; // running from a packaged .app: no MCP, editor, file watching or cooking
    bool launcher_ = false; // open with the launcher (packaged games; --launcher)
    int netHost_ = 0;       // --host [port]: host a multiplayer session once loaded
    std::string netJoin_;   // --join address[:port]
    bool launcherOpen_ = false;
    uint32_t launcherDoc_ = 0;
    // engine/app/launcher.cpp
    std::filesystem::path userDataDir() const;      // ~/Library/Application Support/Kairn/<project>
    std::filesystem::path userSettingsFile() const; // <user data>/settings.json
    nlohmann::json userSettings() const;            // saved launcher settings over the defaults
    void applyUserSettings(const nlohmann::json& s);
    void openLauncher();
    void closeLauncher();
    bool cookAll();

    SDL_Window* window_ = nullptr;
    FileWatcher watcher_;
    std::unique_ptr<McpServer> mcp_;
    int port_ = 7777;
    bool running_ = true;
    struct TerrainJobResult {
        bool hasTerrain = false;
        std::shared_ptr<TerrainData> data;
        std::string err;
        RoadBuild roads;
    };
    std::future<TerrainJobResult> terrainJob_;
    std::optional<TerrainDesc> terrainJobDesc_;
    std::optional<std::vector<RoadDesc>> terrainJobRoads_; // sorted, as last sent to a build
    void applyRoadMeshes(RoadBuild&& build);
    bool terrainFilesChanged_ = false;
    double terrainJobStart_ = 0;
};

} // namespace kairn
