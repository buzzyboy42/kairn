#include "app/engine.h"
#include "platform/os.h"

#include "agent/mcp_server.h"
#include "ai/nav.h"
#include "ai/population.h"
#include "net/net.h"
#include "vehicle/vehicles.h"
#include "water/water.h"
#include "audio/audio.h"
#include "ui/ui.h"
#include "save/save.h"
#include "anim/attach.h"
#include "anim/ragdoll.h"
#include "combat/combat.h"
#include "game/director.h"
#include "anim/animation.h"
#include "anim/graph.h"
#include "agent/tools.h"
#include "core/cook.h"
#include "terrain/terrain.h"
#include "world/props.h"
#include "core/jobs.h"
#include "core/log.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

namespace kairn {
namespace {

std::set<std::string> g_controls; // every valid control name

std::string normalizeName(const char* n) {
    std::string s;
    for (const char* p = n; p && *p; ++p)
        if (*p != ' ') s += (char)std::tolower((unsigned char)*p);
    return s;
}

std::string keyControl(SDL_Scancode sc) { return "key:" + normalizeName(SDL_GetScancodeName(sc)); }

void buildControlNames() {
    for (int sc = 0; sc < SDL_SCANCODE_COUNT; ++sc) {
        const char* n = SDL_GetScancodeName((SDL_Scancode)sc);
        if (n && *n) g_controls.insert("key:" + normalizeName(n));
    }
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b)
        if (const char* n = SDL_GetGamepadStringForButton((SDL_GamepadButton)b)) g_controls.insert(std::string("pad:") + n);
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a)
        if (const char* n = SDL_GetGamepadStringForAxis((SDL_GamepadAxis)a)) g_controls.insert(std::string("pad:") + n);
    for (const char* m : {"mouse:left", "mouse:right", "mouse:middle", "mouse:x1", "mouse:x2", "mouse:wheelup", "mouse:wheeldown"})
        g_controls.insert(m);
}

const char* mouseButtonName(uint8_t b) {
    switch (b) {
    case SDL_BUTTON_LEFT: return "mouse:left";
    case SDL_BUTTON_RIGHT: return "mouse:right";
    case SDL_BUTTON_MIDDLE: return "mouse:middle";
    case SDL_BUTTON_X1: return "mouse:x1";
    default: return "mouse:x2";
    }
}

} // namespace

Engine::Engine() = default;

Engine::~Engine() {
    net::shutdown();
    watcher_.stop();
    if (mcp_) mcp_->stop();
    if (ImGui::GetCurrentContext()) {
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
    }
    ui::shutdown(); // before the renderer (its textures) and the scripts (its callbacks)
    scripts.reset();
    nav::shutdown(); // waits for navmesh tile builds
    water::shutdown();
    audio::shutdown();
    physics.reset();
    renderer.reset();
    world.ecs().delete_with<Transform>(); // drop entities before the assets/device they reference
    assets.reset();
    device.reset();
    if (window_) SDL_DestroyWindow(window_);
    SDL_Quit();
    jobs::shutdown();
}

bool Engine::init(int argc, char** argv) {
    engineRoot = KAIRN_ROOT;
    fs::path slangc = KAIRN_SLANGC;
    // A downloaded engine (tools/release.sh, docs/shipping.md): bin/kairn sits in a folder marked by .kairn-sdk that
    // holds data/, shaders/, projects/ and the shader compiler in slang/. It reads nothing from where it was built.
    if (const char* base = SDL_GetBasePath(); base && fs::exists(fs::path(base).parent_path().parent_path() / ".kairn-sdk")) {
        engineRoot = fs::path(base).parent_path().parent_path(); // base ends with a separator: .../bin/
        slangc = engineRoot / "slang" / "bin" / (std::string("slangc") + os::kExeSuffix);
    }
    projectDir = engineRoot / "projects" / "sandbox";
    fs::path cookRoot = engineRoot / "build" / "cooked";
    // A packaged game (tools/package.sh, docs/shipping.md): Contents/Resources holds game.json, the project (game/),
    // the engine's data (engine/data) and the cooked files (cooked/). It reads nothing from where it was built.
    if (const char* base = SDL_GetBasePath(); base && fs::exists(fs::path(base) / "game.json")) {
        fs::path res = base;
        shipping_ = true;
        engineRoot = res / "engine";
        projectDir = res / "game";
        cookRoot = res / "cooked";
        cook::setShipping(true);
    }
    int winW = 1280, winH = 720;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--project") projectDir = fs::absolute(next());
        else if (a == "--port") port_ = std::atoi(next().c_str());
        else if (a == "--width") winW = std::atoi(next().c_str());
        else if (a == "--height") winH = std::atoi(next().c_str());
        else if (a == "--editor") startInEditor_ = true;
        else if (a == "--cook") cookOnly_ = true;          // build every cooked file the project needs, then quit
        else if (a == "--no-cook") cook::setEnabled(false); // load everything from source (and write no cooked files)
        else if (a == "--launcher") launcher_ = true;       // open with the launcher, as a packaged game does
        else if (a == "--host") {                           // host a multiplayer session: --host [port]
            netHost_ = net::kDefaultPort;
            if (i + 1 < argc && std::isdigit((unsigned char)argv[i + 1][0])) netHost_ = std::atoi(next().c_str());
        } else if (a == "--join") netJoin_ = next();         // join one: --join address[:port]
        else if (a.rfind("-psn_", 0) == 0) {}               // (Finder's process serial number)
        else log::warn("engine", "unknown argument '{}'", a);
    }

    // Project manifest (optional):
    //   { "name": "...", "main": "scripts/main.luau", "scene": "world/scene.json", "render": {"scale": 0.67} }
    nlohmann::json renderSettings, inputBindings, audioSettings;
    projectName = projectDir.filename().string();
    mainScript = projectDir / "scripts" / "main.luau";
    sceneFile = projectDir / "world" / "scene.json";
    if (std::ifstream pf{projectDir / "project.json"}) {
        auto j = nlohmann::json::parse(pf, nullptr, false);
        if (j.is_object()) {
            projectName = j.value("name", projectName);
            gameTitle = j.value("title", projectName);
            mainScript = projectDir / j.value("main", std::string("scripts/main.luau"));
            sceneFile = projectDir / j.value("scene", std::string("world/scene.json"));
            if (j.contains("render")) renderSettings = j["render"];
            if (j.contains("input")) inputBindings = j["input"];
            if (j.contains("audio")) audioSettings = j["audio"];
        } else {
            log::error("engine", "project.json is not valid JSON");
        }
    }

    if (gameTitle.empty()) gameTitle = projectName;
    if (shipping_) launcher_ = true;
    // Cooked data (docs/shipping.md): models and textures per project, shaders shared by every project.
    cook::setDir(cookRoot / projectName);

    jobs::init();
    // A click into the window while another app is active acts at once (select, drag a gizmo) instead of only
    // focusing the window.
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        log::error("engine", "SDL_Init failed: {}", SDL_GetError());
        return false;
    }
    std::string title = shipping_ ? gameTitle : "Kairn — " + projectName;
    window_ = SDL_CreateWindow(title.c_str(), winW, winH,
                               #ifdef __APPLE__
                                   SDL_WINDOW_METAL |
#endif
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window_) {
        log::error("engine", "SDL_CreateWindow failed: {}", SDL_GetError());
        return false;
    }
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(window_, &pw, &ph);
    stats.pixelW = (uint32_t)pw;
    stats.pixelH = (uint32_t)ph;

#ifdef __APPLE__
    device = rhi::createMetalDevice(window_);
#else
    std::string deviceError;
    device = rhi::createD3D12Device(window_, deviceError);
    if (!device) {
        log::error("engine", "no graphics device: {}", deviceError);
        return false;
    }
#endif
    const auto& di = device->info();
    log::info("rhi", "{} on {} | ray tracing: {} | working set: {} MB", di.backend, di.gpuName,
              di.rayTracing ? "yes" : "no", di.recommendedMemoryBytes / (1024 * 1024));

    assets = std::make_unique<Assets>(device.get(), projectDir);
    renderer = std::make_unique<Renderer>(device.get(), assets.get(), engineRoot / "shaders", cookRoot / "shaders", slangc);
    renderer->setWindowSize(stats.pixelW, stats.pixelH);
    renderer->loadShaders();
    if (cookOnly_) return cookAll();
    if (!renderSettings.is_null())
        if (std::string err = renderer->applySettings(renderSettings); !err.empty())
            log::write(log::Level::Error, "engine", "render: " + err, "project.json");

    buildControlNames();
    input.isValidControl = [](const std::string& c) { return g_controls.count(c) > 0; };
    if (inputBindings.is_object()) {
        for (auto& [action, controls] : inputBindings.items()) {
            std::vector<std::string> list;
            if (controls.is_array())
                for (auto& c : controls)
                    if (c.is_string()) list.push_back(c.get<std::string>());
            std::string err = controls.is_array() ? input.bind(action, list)
                                                  : "must be an array of controls, e.g. [\"key:space\", \"pad:a\"]";
            if (!err.empty()) log::write(log::Level::Error, "engine", "input '" + action + "': " + err, "project.json");
        }
    } else if (!inputBindings.is_null()) {
        log::write(log::Level::Error, "engine", "\"input\" must be an object: {\"jump\": [\"key:space\"]}", "project.json");
    }
    physics = std::make_unique<Physics>();

    audio::init(projectDir, audioSettings); // before scripts: main.luau may start music
    {
        // Saves live in the user's data folder, not the project: ~/Library/Application Support/Kairn/<project>/saves
        save::init(userDataDir() / "saves", projectName);
    }
    ui::resize(stats.pixelW, stats.pixelH);
    ui::init(projectDir, engineRoot / "data", *renderer, world); // before scripts: main.luau opens its HUD
    director::init(projectDir);
    anim::setProject(projectDir); // animation graph files
    scripts = std::make_unique<ScriptHost>(world, clock);
    scripts->setEngineHooks(
        [this](const bool* set) {
            if (set && *set != paused) {
                paused = *set;
                addEvent(paused ? "paused" : "resumed");
            }
            return paused;
        },
        [this] {
            log::info("app", "quit requested by a script (engine.quit)");
            running_ = false;
        });
    scripts->setGame(&input, physics.get());
    scripts->setProjectDir(projectDir);
    scripts->setRenderSettingsHook([this](const nlohmann::json* props, nlohmann::json& out) {
        std::string err = props ? renderer->applySettings(*props) : "";
        out = renderer->settingsJson();
        return err;
    });
    scripts->setTexturesHook([this] {
        const TextureStreamer& ts = assets->textureStreamer();
        nlohmann::json list = nlohmann::json::array();
        for (auto& i : ts.info())
            list.push_back({{"size", {i.w, i.h}}, {"levels", i.levels}, {"resident", i.resident}, {"want", i.want},
                            {"need", i.need}, {"mb", i.bytes / 1048576.0}});
        return nlohmann::json{{"textures", list}, {"resident_mb", ts.residentBytes() / 1048576.0},
                              {"budget_mb", ts.budget() / 1048576.0}, {"behind_frames", ts.behindFrames()}};
    });
    reloadScene(); // scene first, so the main script can find and modify scene entities
    updateTerrain(true); // scripts may ask for terrain heights on load
    world.snapAllToGround();
    streaming.setProject(projectDir);
    streaming.setAssets(assets.get());
    streaming.update(world, streamingFocus(), /*wait=*/true);
    reloadMainScript();

    if (!shipping_) { // a packaged game's files never change
    watcher_.watch(projectDir, {".luau", ".json", ".glb", ".gltf", ".bin", ".fbx", ".obj", ".png", ".jpg", ".jpeg",
                                ".tga", ".bmp", ".hdr", ".rml", ".rcss", ".ttf", ".otf"});
    watcher_.watch(engineRoot / "shaders", {".slang"});
    watcher_.watch(engineRoot / "data" / "ui", {".rcss"});
    watcher_.start();
    }

    if (!shipping_) { // a packaged game has no MCP server (nothing listens on a port)
        mcp_ = std::make_unique<McpServer>(agentInstructions());
        registerTools(*mcp_, *this);
        if (mcp_->start("127.0.0.1", port_)) {
            title += " — MCP :" + std::to_string(port_);
            SDL_SetWindowTitle(window_, title.c_str());
        }
    }
    initUi();
    editor = std::make_unique<Editor>(*this);
    statusSeq = 0;
    if (launcher_) {
        applyUserSettings(userSettings());
        openLauncher();
    }
    // Multiplayer (docs/multiplayer.md). A join resets the world to the bare scene, at the next frame start.
    net::setHooks({.resetWorld = [this] { mainQueue.post([this] { resetGame(); net::worldReset(); }); },
                   .event = [this](const std::string& ev, const nlohmann::json& j) {
                       nlohmann::json a = j;
                       a["event"] = ev;
                       addEvent("net " + ev + (j.contains("player") ? " " + j["player"].get<std::string>() : ""));
                       scripts->callGlobal("on_net", a);
                   }});
    if (netHost_) {
        if (std::string err = net::host(world, (uint16_t)netHost_); !err.empty()) log::error("net", "--host: {}", err);
    } else if (!netJoin_.empty()) {
        std::string addr = netJoin_;
        uint16_t port = net::kDefaultPort;
        if (auto c = addr.rfind(':'); c != std::string::npos) port = (uint16_t)std::atoi(addr.substr(c + 1).c_str()), addr.resize(c);
        if (std::string err = net::join(world, addr, port); !err.empty()) log::error("net", "--join: {}", err);
    }
    return true;
}

// --cook: shaders are compiled by now; load every model file in the project once so each is cooked, and quit.
bool Engine::cookAll() {
    auto t0 = std::chrono::steady_clock::now();
    size_t n = 0, failed = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(projectDir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext != ".glb" && ext != ".gltf" && ext != ".fbx" && ext != ".obj") continue;
        const Model* m = assets->model(fs::relative(it->path(), projectDir).generic_string());
        ++n;
        if (!m->error.empty()) ++failed;
    }
    // The terrain's heights (the scene's "terrain" section; flats and roads are applied at load, not cooked).
    std::string terrain = "no terrain";
    if (std::ifstream sf{sceneFile}) {
        auto doc = nlohmann::json::parse(sf, nullptr, false);
        if (doc.is_object() && doc.contains("terrain")) {
            TerrainDesc d;
            std::string err = applyTerrain(d, doc["terrain"]);
            if (err.empty() && buildTerrain(d, projectDir, err)) {
                terrain = "terrain";
            } else {
                terrain = "terrain failed: " + err;
                ++failed;
            }
        }
    }
    float s = std::chrono::duration<float>(std::chrono::steady_clock::now() - t0).count();
    log::info("cook", "{}: {} shader file(s) ({} already cooked), {} model(s), {} ({} failed) in {:.1f} s -> {}",
              projectName, renderer->shadersCached() + renderer->shadersBuilt(), renderer->shadersCached(), n, terrain,
              failed, s, cook::dir().string());
    exitCode = failed ? 1 : 0;
    return false; // (main exits with exitCode)
}

void Engine::initUi() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    uiIniPath_ = (engineRoot / "build" / "editor_layout.ini").string(); // panel positions; not part of a project
    io.IniFilename = shipping_ ? nullptr : uiIniPath_.c_str();
    io.BackendRendererName = "kairn_rhi";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.FontSizeBase = 15.f;
    st.WindowRounding = 6.f;
    st.FrameRounding = 4.f;
    st.Colors[ImGuiCol_WindowBg].w = 0.92f;
    // The system UI font when present (fonts rasterize at the display's pixel density), else ImGui's default.
    std::error_code ec;
    for (const char* f : {"/System/Library/Fonts/SFNS.ttf", "/System/Library/Fonts/Helvetica.ttc"})
        if (fs::exists(f, ec) && io.Fonts->AddFontFromFileTTF(f)) break;
    if (io.Fonts->Fonts.empty()) io.Fonts->AddFontDefault();
    ImGui_ImplSDL3_InitForOther(window_);
}

void Engine::toggleEditor() {
    bool on = !editor->active();
    if (on) setMouseCapture(false);
    editor->setActive(on);
    SDL_SetWindowRelativeMouseMode(window_, false);
}

void Engine::addEvent(std::string text) {
    events.push_back({clock.time, std::move(text)});
    if (events.size() > 200) events.pop_front();
    ++eventsTotal;
}

void Engine::syncBuildings() {
    std::vector<std::pair<flecs::entity, Building>> todo; // copies: setting components moves table rows
    world.ecs().each([&](flecs::entity e, const Building& b) {
        const BuildingMesh* m = e.try_get<BuildingMesh>();
        if (!m || m->hash != b.hash || !e.has<ModelRef>()) todo.push_back({e, b});
    });
    for (auto& [e, b] : todo) {
        std::string name = b.desc.modelName();
        if (!assets->hasModel(name)) assets->setGenerated(name, buildBuildingMesh(b.desc));
        e.set<ModelRef>({name});
        e.set<BuildingMesh>({b.hash});
    }
}

void Engine::simulate(float dt) {
    ++world.simTicks;
    net::beforeSimulate(world, *physics, dt); // remote entities placed where their owners say
    syncBuildings();
    clock.dt = dt;
    clock.time += dt;
    input.update(dt);
    game.cinematic = director::active();
    game.update(world, input, *physics, dt);
    scripts->update(dt);
    director::update(world, *physics, input, game, dt); // cutscene time, events, actors (after a script started one)
    if (!world.netClient) { // a client shows the host's people and cars: it runs no AI of its own
        population::update(world, streamingFocus(), dt);
        scripts->updateBrains(dt);
    }
    nav::update(world, *physics, *assets, streamingFocus(), dt);
    if (!world.netClient) {
        vehicles::updateTraffic(world, *physics, streamingFocus(), dt);
        vehicles::updatePursuits(world, *physics, dt);
    }
    world.ecs().progress(dt);
    water::update(world, streamingFocus(), clock.time); // physics floats things on these waves
    physics->step(world, *assets, dt);
    auto name = [&](uint64_t id) -> std::string {
        if (id == kTerrainBodyId) return "terrain";
        flecs::entity e(world.ecs(), id);
        return id && e.is_alive() && e.name() ? std::string(e.name().c_str()) : std::string("(unnamed)");
    };
    for (const PhysicsEvent& ev : physics->takeEvents()) {
        if (ev.kind == PhysicsEvent::Struck) {
            ragdoll::onPhysicsEvent(world, *physics, ev);
        } else if (ev.kind == PhysicsEvent::Contact) {
            std::string a = name(ev.a), b = name(ev.b);
            addEvent(std::format("{} hit {} ({:.1f} m/s)", a, b, ev.speed));
            audio::contact(world, ev.a, ev.b, ev.pos, ev.speed);
            scripts->onContact(a, b, ev.speed);
        } else if (ev.kind == PhysicsEvent::Jump) {
            addEvent(name(ev.a) + " jumped");
        } else {
            addEvent(std::format("{} landed ({:.1f} m/s)", name(ev.a), ev.speed));
            audio::landed(world, ev.a, ev.speed);
        }
    }
    game.updateCameras(world, *physics, dt);
    director::updateView(world, game, dt); // shots, blends and shake on top of the rig; the cinematic overlay
    vehicles::poseWheels(world, *physics, *assets);
    animation::update(world, *assets, *physics, dt);
    ragdoll::update(world, *physics, dt);
    for (const ragdoll::Event& ev : ragdoll::takeEvents()) {
        if (ev.event == "start" || ev.event == "stagger")
            addEvent(std::format("{} {} ({}{}{})", ev.entity, ev.event == "start" ? "went limp" : "staggered", ev.cause,
                                 ev.by.empty() ? "" : " by " + ev.by,
                                 ev.speed > 0 ? std::format(", {:.1f} m/s", ev.speed) : ""));
        else
            addEvent(ev.entity + (ev.event == "recover" ? " caught itself" : " got up"));
        scripts->callGlobal("on_ragdoll", {{"name", ev.entity}, {"event", ev.event}, {"cause", ev.cause},
                                           {"by", ev.by}, {"speed", ev.speed}});
    }
    combat::update(world, *physics, dt);
    attach::update(world); // after everything that poses skeletons, and after combat made this frame's weapons
    for (const combat::Event& ev : combat::takeEvents()) {
        if (ev.event == "death")
            addEvent(std::format("{} died ({}{}{})", ev.entity, ev.cause, ev.by.empty() ? "" : " by " + ev.by,
                                 ev.part.empty() ? "" : ", " + ev.part));
        else if (ev.event == "damage")
            addEvent(std::format("{} took {:.0f} damage ({}{}{}) -> {:.0f}", ev.entity, ev.amount, ev.cause,
                                 ev.by.empty() ? "" : " by " + ev.by, ev.part.empty() ? "" : ", " + ev.part, ev.health));
        else if (ev.event == "pickup")
            addEvent(std::format("{} picked up a {}", ev.entity, ev.weapon));
        nlohmann::json j = {{"event", ev.event}, {"name", ev.entity}};
        if (!ev.by.empty()) j["by"] = ev.by;
        if (!ev.weapon.empty()) j["weapon"] = ev.weapon;
        if (!ev.part.empty()) j["part"] = ev.part;
        if (!ev.cause.empty()) j["cause"] = ev.cause;
        if (ev.event == "damage") j["amount"] = ev.amount, j["health"] = ev.health;
        if (ev.event == "fire" || ev.event == "reload" || ev.event == "pickup") j["mag"] = ev.mag, j["ammo"] = ev.ammo;
        scripts->callGlobal("on_combat", j);
    }
    for (const director::Event& ev : director::takeEvents()) {
        if (ev.kind == "call") {
            if (!scripts->callGlobal(ev.fn.c_str(), ev.args))
                log::warn("cutscene", "{}: call {}: no such global function (or it failed; see logs)", ev.name, ev.fn);
            continue;
        }
        addEvent(std::format("cutscene {} {}{}", ev.name, ev.kind == "start" ? "started" : "ended",
                             ev.args.value("skipped", false) ? " (skipped)" : ""));
        nlohmann::json j = ev.args;
        j["name"] = ev.name;
        j["event"] = ev.kind;
        scripts->callGlobal("on_cutscene", j);
    }
    world.env.advance(dt);
    net::afterSimulate(world, *physics, dt); // this step's states of what is owned here, to the others
}

void Engine::loadGame(const std::string& slot) {
    auto t0 = std::chrono::steady_clock::now();
    nlohmann::json snap;
    if (std::string err = save::read(slot, snap); !err.empty()) {
        log::error("save", "{}", err);
        return;
    }
    resetGame(); // the start state; the snapshot goes on top
    nlohmann::json data = save::apply(world, clock, snap);
    if (!data.is_null()) scripts->callGlobal("on_load", data);
    paused = false; // a loaded game runs (a pause menu that asked for it was closed by the reset)
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    save::noteLoaded(slot, ms);
    addEvent("loaded save '" + slot + "'");
}

void Engine::resetGame() {
    save::clearSession();
    std::vector<flecs::entity> spawned;
    world.ecs().each([&](flecs::entity e, const Transform&) {
        if (!e.has<SceneOwned>() && !e.has<RoadPiece>() && !e.has<HlodProxy>()) spawned.push_back(e);
    });
    for (flecs::entity e : spawned) e.destruct();
    // Everyone out of the cars: driving isn't a prop, so re-applying the scene wouldn't undo it.
    std::vector<flecs::entity> drivers;
    world.ecs().each([&](flecs::entity e, const Driving&) { drivers.push_back(e); });
    for (flecs::entity e : drivers) {
        e.remove<Driving>();
        e.remove<Hidden>();
    }
    combat::clear(world);  // effects, weapon models, pickups, noises
    director::clear(world); // cutscene, shots, shake, fades
    ragdoll::clear(world); // the ragdoll bodies go with physics->clear()
    physics->clear();
    game.reset();
    streaming.forget(); // its entities were destroyed above
    scene.forget();
    reloadScene();
    updateTerrain(true);
    world.snapAllToGround();
    streaming.update(world, streamingFocus(), /*wait=*/true);
    reloadMainScript();
    addEvent("reset");
}

void Engine::setMouseCapture(bool on) {
    if (mouseCaptured == on) return;
    mouseCaptured = on;
    SDL_SetWindowRelativeMouseMode(window_, on);
}

bool Engine::handleGameUiEvent(const SDL_Event& ev) {
    int mods = 0;
    SDL_Keymod m = SDL_GetModState();
    if (m & SDL_KMOD_CTRL) mods |= 1;
    if (m & SDL_KMOD_SHIFT) mods |= 2;
    if (m & SDL_KMOD_ALT) mods |= 4;
    if (m & SDL_KMOD_GUI) mods |= 8;
    float density = window_ ? SDL_GetWindowPixelDensity(window_) : 1.f;
    switch (ev.type) {
    case SDL_EVENT_MOUSE_MOTION:
        if (mouseCaptured) return false;
        return ui::mouseMove(ev.motion.x * density, ev.motion.y * density, mods);
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (mouseCaptured) return false;
        int b = ev.button.button == SDL_BUTTON_LEFT ? 0 : ev.button.button == SDL_BUTTON_RIGHT ? 1
              : ev.button.button == SDL_BUTTON_MIDDLE ? 2 : -1;
        return b >= 0 && ui::mouseButton(b, ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN, mods);
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (mouseCaptured) return false;
        return ui::mouseWheel(-ev.wheel.y, mods);
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        ui::mouseLeave();
        return false;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        // Tab opens the editor unless a text field is being typed in.
        if (ev.key.scancode == SDL_SCANCODE_TAB && !ui::textInputActive()) return false;
        if (ev.key.repeat && !ui::textInputActive()) return ui::modal();
        return ui::key(keyControl(ev.key.scancode), ev.type == SDL_EVENT_KEY_DOWN, mods);
    case SDL_EVENT_TEXT_INPUT:
        return ui::text(ev.text.text);
    default:
        return false;
    }
}

void Engine::handleInputEvent(const SDL_Event& ev) {
    switch (ev.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        bool down = ev.type == SDL_EVENT_KEY_DOWN;
        if (down && !ev.key.repeat) {
            if (ev.key.scancode == SDL_SCANCODE_ESCAPE) setMouseCapture(false);
            if (ev.key.scancode == SDL_SCANCODE_TAB && !shipping_ &&
                !(editor->active() && ImGui::GetIO().WantTextInput)) {
                toggleEditor();
                break;
            }
            if (ev.key.scancode == SDL_SCANCODE_F1 && !shipping_) {
                game.freeCamera = !game.freeCamera;
                setMouseCapture(false);
                log::info("app", "camera: {}", game.freeCamera ? "free fly (hold right mouse to look)" : "game");
            }
        }
        if (!ev.key.repeat) input.setControl(keyControl(ev.key.scancode), down ? 1.f : 0.f);
        break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        bool down = ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (down && ev.button.button == SDL_BUTTON_LEFT && !mouseCaptured && game.followActive(world)) {
            setMouseCapture(true); // click into the window to play; Esc releases the mouse
            break;
        }
        input.setControl(mouseButtonName(ev.button.button), down ? 1.f : 0.f);
        break;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (mouseCaptured) input.addMouseMotion(ev.motion.xrel, ev.motion.yrel);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (mouseCaptured) input.addWheel(ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -ev.wheel.y : ev.wheel.y);
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (SDL_OpenGamepad(ev.gdevice.which)) {
            input.setGamepadConnected(true);
            log::info("app", "gamepad connected: {}", SDL_GetGamepadNameForID(ev.gdevice.which));
        }
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (SDL_Gamepad* g = SDL_GetGamepadFromID(ev.gdevice.which)) SDL_CloseGamepad(g);
        input.setGamepadConnected(SDL_HasGamepad());
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (const char* n = SDL_GetGamepadStringForButton((SDL_GamepadButton)ev.gbutton.button))
            input.setControl(std::string("pad:") + n, ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ? 1.f : 0.f);
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (const char* n = SDL_GetGamepadStringForAxis((SDL_GamepadAxis)ev.gaxis.axis))
            input.setControl(std::string("pad:") + n, std::clamp(ev.gaxis.value / 32767.f, -1.f, 1.f));
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        input.releaseAll();
        setMouseCapture(false);
        break;
    default:
        break;
    }
}

void Engine::reloadMainScript() {
    ui::reset(); // the script opens its documents and models again
    std::error_code ec;
    std::string display = fs::relative(mainScript, projectDir, ec).string();
    scripts->loadFile(mainScript, display.empty() ? mainScript.filename().string() : display);
    if (launcherOpen_) { // (ui::reset closed it)
        launcherOpen_ = false;
        openLauncher();
    }
}

void Engine::reloadScene() {
    std::error_code ec;
    if (!fs::exists(sceneFile, ec)) return; // scenes are optional
    std::string display = fs::relative(sceneFile, projectDir, ec).string();
    scene.load(world, sceneFile, display.empty() ? sceneFile.filename().string() : display);
}

float3 Engine::streamingFocus() const {
    if (flecs::entity cam = world.activeCamera())
        if (const Transform* t = cam.try_get<Transform>()) return t->pos;
    return {};
}

void Engine::applyRoadMeshes(RoadBuild&& build) {
    std::vector<flecs::entity> old;
    // RoadPiece is a tag (no data): iterate with a query term, not a component argument.
    world.ecs().query_builder<>().with<RoadPiece>().build().each([&](flecs::entity e) { old.push_back(e); });
    for (flecs::entity e : old) e.destruct();
    assets->dropGenerated("#road/");
    roadPieces = 0;
    for (RoadChunk& c : build.chunks) {
        assets->setGenerated(c.name, std::move(c.mesh));
        flecs::entity e = world.ecs().entity();
        e.set<Transform>({c.origin, quat{}, {1, 1, 1}});
        e.set<ModelRef>({c.name});
        e.add<RoadPiece>();
        ++roadPieces;
    }
    roadStatus = world.roads.empty() ? "" : std::format("{} road{}, {:.1f} km", world.roads.size(),
                                                         world.roads.size() == 1 ? "" : "s", build.lengthKm);
}

void Engine::updateTerrain(bool wait) {
    auto now = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    // Finish a build in flight.
    if (terrainJob_.valid()) {
        if (!wait && terrainJob_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        TerrainJobResult r = terrainJob_.get();
        if (r.hasTerrain && r.data) {
            world.terrain = r.data;
            const TerrainDesc& d = r.data->desc;
            terrainStatus = std::format("{:g} m square, {:g} m spacing, heights {:.0f} to {:.0f} m", d.size, d.spacing,
                                        r.data->minHeight, r.data->maxHeight);
            log::info("terrain", "built {} in {:.2f} s{}", terrainStatus, now() - terrainJobStart_,
                      r.data->fromCook ? " (heights from the cook cache)" : "");
        } else if (r.hasTerrain) {
            terrainStatus = "error: " + r.err;
            log::write(log::Level::Error, "terrain", r.err, "terrain");
        }
        if (!r.hasTerrain || r.data) applyRoadMeshes(std::move(r.roads));
    }
    const std::optional<TerrainDesc>& want = world.terrainDesc;
    std::vector<RoadDesc> roads = sortedRoads(world.roads);
    bool roadsDiffer = !terrainJobRoads_ || !(*terrainJobRoads_ == roads);
    if (!want) {
        if (world.terrain) {
            world.terrain.reset();
            log::info("terrain", "removed");
            roadsDiffer = true; // roads go back to y = 0
        }
        terrainStatus = "none";
        terrainJobDesc_.reset();
        if (!roadsDiffer || terrainJob_.valid()) return;
        terrainJobRoads_ = roads;
        terrainJob_ = std::async(std::launch::async, [roads] {
            TerrainJobResult r;
            r.roads = buildRoads(roads, nullptr);
            return r;
        });
        if (wait) updateTerrain(true);
        return;
    }
    bool differs = !terrainJobDesc_ || !(*terrainJobDesc_ == *want) || roadsDiffer;
    if (!differs && !terrainFilesChanged_) return;
    if (terrainJob_.valid()) return; // one build at a time; the next frame starts the newer one
    if (!terrainFilesChanged_ && !roadsDiffer && terrainJobDesc_ && terrainJobDesc_->sameHeights(*want) && world.terrain) {
        // Only material, scatter or collision changed: keep the heights (same revision, so no GPU re-upload).
        auto copy = std::make_shared<TerrainData>(*world.terrain);
        copy->desc = *want;
        world.terrain = copy;
        terrainJobDesc_ = *want;
        return;
    }
    terrainFilesChanged_ = false;
    terrainJobDesc_ = *want;
    terrainJobRoads_ = roads;
    terrainJobStart_ = now();
    terrainStatus = "building";
    terrainJob_ = std::async(std::launch::async, [desc = *want, roads, dir = projectDir] {
        TerrainJobResult r;
        r.hasTerrain = true;
        r.data = buildTerrain(desc, dir, r.err, &roads, &r.roads);
        return r;
    });
    if (wait) updateTerrain(true);
}

void Engine::handleFileChanges() {
    bool reloadScripts = false, reloadShaders = false, reloadSceneFile = false, aiChanged = false;
    std::error_code ec;
    for (const auto& p : watcher_.poll()) {
        if (ui::onFileChanged(p)) continue; // .rml, .rcss, fonts
        if (p.extension() == ".luau") {
            auto rel = fs::relative(p, projectDir, ec);
            if (!ec && rel.begin() != rel.end() && *rel.begin() == "ai") aiChanged = true; // brains and actions
            else reloadScripts = true;
        }
        else if (p.extension() == ".slang") reloadShaders = true;
        else if (p.filename() == "project.json") log::warn("engine", "project.json changed; restart to apply");
        else if (fs::equivalent(p, sceneFile, ec)) reloadSceneFile = true;
        else if (p.extension() == ".json") streaming.onFileChanged(p);
        else if (Assets::isAssetFile(p)) {
            assets->onFileChanged(p);
            if (world.terrainDesc && !world.terrainDesc->heightmap.empty() &&
                fs::equivalent(p, projectDir / world.terrainDesc->heightmap, ec))
                terrainFilesChanged_ = true;
        }
    }
    if (reloadShaders) renderer->loadShaders();
    if (reloadSceneFile) reloadScene();
    if (reloadScripts) reloadMainScript();
    if (aiChanged) scripts->aiFilesChanged();
}

void Engine::run() {
    using clk = std::chrono::steady_clock;
    auto last = clk::now();
    while (running_) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_QUIT) {
                log::info("app", "quit requested (window closed), shutting down");
                running_ = false;
            }
            bool editing = editor->active();
            bool tabKey = (ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP) && ev.key.scancode == SDL_SCANCODE_TAB;
            // The game UI (menus, HUD buttons) sees events first while playing. Releases always reach the game
            // too, so a key held when a menu opened doesn't stay held.
            bool release = ev.type == SDL_EVENT_KEY_UP || ev.type == SDL_EVENT_MOUSE_BUTTON_UP;
            if (!editing && handleGameUiEvent(ev) && !release) {
                continue;
            }
            // Tab toggles the editor, so ImGui only sees it while text is being typed.
            if (editing && !(tabKey && !ImGui::GetIO().WantTextInput)) ImGui_ImplSDL3_ProcessEvent(&ev);
            // Over a panel (or typing), the editor's UI owns the mouse / keyboard.
            bool uiMouse = editing && ImGui::GetIO().WantCaptureMouse && !flyCamera.active();
            bool mouseEvent = ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_WHEEL;
            if (editing && (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev.type == SDL_EVENT_MOUSE_BUTTON_UP)) {
                // The game gets no clicks while editing (no mouse capture), only the fly camera does.
            } else {
                handleInputEvent(ev);
            }
            if (!game.followActive(world) && !(uiMouse && mouseEvent)) flyCamera.handleEvent(ev, window_, world);
            if (ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
                stats.pixelW = (uint32_t)ev.window.data1;
                stats.pixelH = (uint32_t)ev.window.data2;
                device->resize(stats.pixelW, stats.pixelH);
                renderer->setWindowSize(stats.pixelW, stats.pixelH);
                ui::resize(stats.pixelW, stats.pixelH);
            }
        }

        auto frameStart = clk::now();
        float dt = std::min(std::chrono::duration<float>(frameStart - last).count(), 0.1f);
        last = frameStart;
        clock.frame++;

        handleFileChanges();
        mainQueue.drain();
        if (auto slot = save::takeLoadRequest()) loadGame(*slot); // start of a frame: nothing mid-update
        updateTerrain();
        world.snapAllToGround();
        streaming.update(world, streamingFocus());
        syncBuildings();
        bool flying = !game.followActive(world) && flyCamera.active();
        // A modal menu owns the mouse and keyboard: the cursor shows, and the game's actions read 0 until it closes.
        bool uiModal = ui::modal() && !editor->active();
        if (uiModal && mouseCaptured) setMouseCapture(false);
        if (!uiModal && uiWasModal_ && game.followActive(world) && !editor->active()) setMouseCapture(true);
        uiWasModal_ = uiModal;
        if (ui::textInputActive() != textInputOn_) {
            textInputOn_ = ui::textInputActive();
            if (textInputOn_) SDL_StartTextInput(window_);
            else SDL_StopTextInput(window_);
        }
        input.setEnabled(!flying && !game.freeCamera && !uiModal);
        if (!game.followActive(world)) flyCamera.update(dt, world);
        if (!paused) simulate(dt);
        else net::service(world, *physics); // keeps a session alive while paused
        if (!paused) save::update(world, *physics); // a load's velocities and seats, once bodies exist
        else water::update(world, streamingFocus(), clock.time); // new or edited water shows while paused
        audio::update(world, *physics, dt, paused); // after the cameras: the listener is where the view is
        ui::update(dt); // after scripts set this frame's HUD values
        if (startInEditor_ && clock.frame == 3) toggleEditor(); // --editor: after the camera rig has placed the camera
        void* ui = nullptr;
        if (editor->active()) {
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            editor->frame(dt);
            ImGui::Render();
            ui = ImGui::GetDrawData();
        }

        auto cpuEnd = clk::now();
        bool minimized = SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED;
        stats.minimized = minimized;
        renderer->renderFrame(world, (float)clock.time, !minimized, ui, ui::frame());
        assets->textureStreamer().update(log::now()); // levels the frame just asked for (docs/shipping.md)
        if (minimized) SDL_Delay(16); // no vsync to pace us while minimized

        float cpu = std::chrono::duration<float, std::milli>(cpuEnd - frameStart).count();
        stats.cpuMs = stats.cpuMs * 0.95f + cpu * 0.05f;
        stats.frameMs = stats.frameMs * 0.95f + dt * 1000.f * 0.05f;
        double nowS = std::chrono::duration<double>(clk::now().time_since_epoch()).count();
        if (clock.frame > 30 && dt * 1000.f > 18.f) stats.slowFrames.push_back({nowS, dt * 1000.f});
        while (!stats.slowFrames.empty() && stats.slowFrames.front().first < nowS - 10) stats.slowFrames.pop_front();
        stats.worstMs10s = 0;
        stats.hitches10s = 0;
        for (auto& [t, ms] : stats.slowFrames) {
            stats.worstMs10s = std::max(stats.worstMs10s, ms);
            stats.hitches10s += ms > 25.f;
        }
    }
}

} // namespace kairn
