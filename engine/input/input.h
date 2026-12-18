#pragma once
// Input actions. The app layer feeds raw controls by name; games read named actions.
//
// Control names: "key:w", "key:space", "key:leftshift" (SDL key names, lowercase, no spaces),
// "mouse:left|right|middle", "mouse:x|y" (motion), "pad:a|b|x|y|leftshoulder|...", "pad:leftx|lefty|rightx|
// righty|lefttrigger|righttrigger". A leading '-' inverts a control ("-key:a").
// Actions are numbers: buttons 0/1, axes -1..1. look_x/look_y are degrees to turn this frame.
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace kairn {

class Input {
public:
    Input();

    // --- raw controls (app layer) ---
    void setControl(const std::string& control, float value);
    void addMouseMotion(float dx, float dy);
    void addWheel(float dy) { wheel_ += dy; } // + = scrolled up; reads as mouse:wheelup / mouse:wheeldown for a frame
    void releaseAll(); // focus lost
    void setGamepadConnected(bool c) { gamepad_ = c; }
    bool gamepadConnected() const { return gamepad_; }

    // --- per frame ---
    void update(float dt);
    void setEnabled(bool on) { enabled_ = on; } // off: every action reads 0 (free camera, menus)

    // --- actions ---
    float value(const std::string& action) const;
    bool down(const std::string& action) const { return value(action) > 0.5f; }
    bool pressed(const std::string& action) const; // went down this frame
    // Replace an action's bindings. Returns "" or an error.
    std::string bind(const std::string& action, const std::vector<std::string>& controls);
    std::vector<std::string> actions() const;
    std::vector<std::string> bindings(const std::string& action) const;
    std::function<bool(const std::string&)> isValidControl; // set by the app (knows key names)

    // --- scripted input (`play`): these values replace real input until cleared. look_* are degrees/second. ---
    void inject(const std::unordered_map<std::string, float>& values) { injected_ = values; injecting_ = true; }
    void clearInjected() { injected_.clear(); injecting_ = false; }

    float mouseSensitivity = 0.12f; // degrees per pixel
    float stickTurnRate = 150.f;    // degrees per second at full stick

private:
    struct Binding {
        std::string control;
        float scale = 1;
    };
    std::unordered_map<std::string, std::vector<Binding>> actions_;
    std::unordered_map<std::string, float> controls_, values_, prev_, injected_;
    float mouseDx_ = 0, mouseDy_ = 0, wheel_ = 0;
    bool enabled_ = true, injecting_ = false, gamepad_ = false;
};

} // namespace kairn
