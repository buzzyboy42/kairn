// The launcher (docs/shipping.md): the first screen of a packaged game (and of `--launcher` in development), over the
// running world with the HUD hidden: Play, Settings (quality, resolution scale, volume, fullscreen; saved in the user's settings file), Quit.
#include "app/engine.h"

#include "audio/audio.h"
#include "core/log.h"
#include "render/renderer.h"
#include "ui/ui.h"

#include <SDL3/SDL.h>

#include <fstream>

namespace fs = std::filesystem;
using nlohmann::json;

namespace kairn {

namespace {
constexpr const char* kModel = "kairn_launcher";

// Quality presets: what each sets in the renderer (docs/scripting.md render.settings).
json qualityPreset(int q) {
    if (q <= 0)
        return {{"gi", "off"}, {"reflections", "screen"}, {"clouds", "off"}, {"volumetricFog", "off"}, {"dof", "off"},
                {"motionBlur", 0}};
    if (q == 1)
        return {{"gi", "software"}, {"reflections", "screen"}, {"clouds", "on"}, {"volumetricFog", "off"}, {"dof", "on"},
                {"motionBlur", 0.5}};
    return {{"gi", "auto"}, {"reflections", "auto"}, {"clouds", "on"}, {"volumetricFog", "on"}, {"dof", "on"},
            {"motionBlur", 0.5}};
}
} // namespace

fs::path Engine::userDataDir() const {
    char* pref = SDL_GetPrefPath("Kairn", projectName.c_str());
    if (!pref) return projectDir;
    fs::path dir = fs::path(pref).parent_path(); // SDL ends it with a separator
    SDL_free(pref);
    // The engine was called Strata before: move that folder's saves and settings over once.
    fs::path old = dir.parent_path().parent_path() / "Strata" / projectName;
    std::error_code ec;
    if (fs::is_directory(old, ec) && fs::is_empty(dir, ec)) {
        for (const auto& entry : fs::directory_iterator(old, ec))
            fs::rename(entry.path(), dir / entry.path().filename(), ec);
        fs::remove(old, ec);
        fs::remove(old.parent_path(), ec); // only if nothing else is left in it
        log::info("engine", "moved user data from {} to {}", old.string(), dir.string());
    }
    return dir;
}

fs::path Engine::userSettingsFile() const { return userDataDir() / "settings.json"; }

json Engine::userSettings() const {
    json s = {{"quality", 2}, {"scale", renderer->settingsJson().value("scale", 0.75)}, {"volume", 1.0},
              {"fullscreen", false}};
    if (std::ifstream f{userSettingsFile()}) {
        json j = json::parse(f, nullptr, false);
        if (j.is_object())
            for (auto& [k, v] : j.items())
                if (s.contains(k) && v.type() == s[k].type() ||
                    (s.contains(k) && v.is_number() && s[k].is_number()))
                    s[k] = v;
    }
    return s;
}

void Engine::applyUserSettings(const json& s) {
    json r = qualityPreset(s.value("quality", 2));
    r["scale"] = std::clamp(s.value("scale", 0.75), 0.5, 1.0);
    if (std::string err = renderer->applySettings(r); !err.empty()) log::warn("launcher", "settings: {}", err);
    json out, a = {{"volume", std::clamp(s.value("volume", 1.0), 0.0, 1.0)}};
    audio::settings(&a, out);
    SDL_SetWindowFullscreen(window_, s.value("fullscreen", false));
}

void Engine::openLauncher() {
    json s = userSettings();
    json values = {{"title", gameTitle}, {"page", "main"}, {"quality", s["quality"]}, {"scale", s["scale"]},
                   {"volume", s["volume"]}, {"fullscreen", s["fullscreen"]}};
    std::map<std::string, ui::Callback> fns;
    fns["play"] = [this](const json&) { closeLauncher(); };
    fns["settings"] = [](const json&) { ui::set(kModel, {{"page", "settings"}}); };
    fns["quality"] = [](const json& args) {
        int q = args.is_array() && !args.empty() && args[0].is_number() ? args[0].get<int>() : 2;
        ui::set(kModel, {{"quality", std::clamp(q, 0, 2)}});
    };
    fns["back"] = [this](const json&) {
        json v = ui::get(kModel);
        json s = {{"quality", v.value("quality", 2)}, {"scale", v.value("scale", 0.75)}, {"volume", v.value("volume", 1.0)},
                  {"fullscreen", v.value("fullscreen", false)}};
        applyUserSettings(s);
        std::ofstream(userSettingsFile()) << s.dump(2); // (the user's folder, not the package)
        ui::set(kModel, {{"page", "main"}});
    };
    fns["quit"] = [this](const json&) { running_ = false; };
    if (std::string err = ui::model(kModel, values, fns); !err.empty()) {
        log::error("launcher", "{}", err);
        return;
    }
    std::string err = ui::open((engineRoot / "data" / "ui" / "launcher.rml").string(), {{"modal", true}}, launcherDoc_);
    if (!err.empty()) {
        log::error("launcher", "{}", err);
        return;
    }
    launcherOpen_ = true; // (the world goes on behind it; the launcher is modal, so the player stands still)
    ui::hideHud(true);
    setMouseCapture(false);
}

void Engine::closeLauncher() {
    if (!launcherOpen_) return;
    ui::close(launcherDoc_);
    launcherOpen_ = false;
    ui::hideHud(false);
    setMouseCapture(true);
}

} // namespace kairn
