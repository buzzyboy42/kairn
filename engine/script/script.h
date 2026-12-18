#pragma once
// Luau script host. One VM per engine instance.
// - Project scripts load from files and hot-reload on change.
// - A global `update(dt)` function, if defined, runs every frame.
// - run() executes ad-hoc code (used by the MCP `run` tool).
// Every call runs under a time budget so a runaway loop can't freeze the engine.
#include <cstdint>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>

struct lua_State;

namespace kairn {

class Input;
class Physics;

class World;

struct EngineClock {
    double time = 0;   // game seconds (stops while paused; `play` advances it in fixed steps)
    float dt = 0;      // last simulation step
    uint64_t frame = 0;
};

class ScriptHost {
public:
    ScriptHost(World& world, const EngineClock& clock);
    ~ScriptHost();

    bool loadFile(const std::filesystem::path& file, const std::string& displayName);

    struct RunResult {
        bool ok = false;
        std::string output; // printed lines, then "=> <return values>" or the error
    };
    RunResult run(const std::string& code);

    void update(float dt);

    // render.settings(props?): applies props (returns "" or an error) and returns the current settings.
    using SettingsHook = std::function<std::string(const nlohmann::json* props, nlohmann::json& out)>;
    void setRenderSettingsHook(SettingsHook hook);
    // render.textures(): texture streaming state as JSON (docs/shipping.md).
    void setTexturesHook(std::function<nlohmann::json()> hook);
    void setGame(Input* input, Physics* physics); // enables the input, physics and character libraries
    // engine.pause(on?) and engine.quit(): the app owns pausing and the window.
    void setEngineHooks(std::function<bool(const bool* set)> pause, std::function<void()> quit);
    void onContact(const std::string& a, const std::string& b, float speed); // calls on_contact(a, b, speed)
    // Calls a global function with one value (e.g. on_load(data)); false if it isn't defined or failed.
    bool callGlobal(const char* name, const nlohmann::json& arg);

    // AI brains (docs/ai.md): files load from <project>/ai/; updateBrains steps every `brain` entity (each under
    // its own 20 ms budget); aiFilesChanged makes them reload their brain and action files.
    void setProjectDir(const std::filesystem::path& dir);
    void updateBrains(float dt);
    void aiFilesChanged();
    std::string brainStatus(); // "" without brains

    // e.g. "main.luau ok" or "main.luau: error at main.luau:12"
    const std::string& status() const { return status_; }

private:
    bool exec(const std::string& source, const std::string& chunkname, int nresults, std::string* err,
              double budgetSeconds);

    lua_State* L_ = nullptr;
    std::string status_ = "no script loaded";
    bool updateFailed_ = false;
    std::unordered_map<std::string, uint64_t> brainNames_; // name -> the entity it belonged to last update
    uint32_t brainCount_ = 0;
    uint64_t brainFrame_ = 0;
    std::unordered_map<uint64_t, float> brainLag_; // seconds since each brain last stepped
    float brainMs_ = 0;
};

} // namespace kairn
