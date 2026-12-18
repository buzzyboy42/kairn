#include "input/input.h"

#include <algorithm>
#include <cmath>

namespace kairn {
namespace {

bool isLook(const std::string& action) { return action == "look_x" || action == "look_y"; }

} // namespace

Input::Input() {
    // Default bindings (projects override them in project.json "input", scripts with input.bind).
    bind("move_x", {"key:d", "-key:a", "pad:leftx"});
    bind("move_y", {"key:w", "-key:s", "-pad:lefty"});
    bind("look_x", {"mouse:x", "pad:rightx", "key:right", "-key:left"});
    bind("look_y", {"mouse:y", "pad:righty", "key:down", "-key:up"});
    bind("jump", {"key:space", "pad:a"});
    bind("sprint", {"key:leftshift", "pad:leftstick"});
    bind("crouch", {"key:c", "pad:b"});
    bind("interact", {"key:e", "pad:x"});
    bind("camera", {"key:v", "pad:y"});
    bind("menu", {"key:escape", "pad:start"});
    bind("aim", {"mouse:right", "pad:lefttrigger"});
    bind("fire", {"mouse:left", "pad:righttrigger"});
    bind("reload", {"key:r", "pad:rightshoulder"});
    bind("next_weapon", {"mouse:wheeldown", "pad:dpright"});
    bind("prev_weapon", {"mouse:wheelup", "pad:dpleft"});
    for (int i = 1; i <= 9; ++i) bind("weapon_" + std::to_string(i), {"key:" + std::to_string(i)});
    bind("skip", {"key:space", "key:return", "pad:a"}); // skips a cutscene
}

void Input::setControl(const std::string& control, float value) { controls_[control] = value; }

void Input::addMouseMotion(float dx, float dy) {
    mouseDx_ += dx;
    mouseDy_ += dy;
}

void Input::releaseAll() {
    controls_.clear();
    mouseDx_ = mouseDy_ = wheel_ = 0;
}

void Input::update(float dt) {
    controls_["mouse:wheelup"] = wheel_ > 0 ? 1.f : 0.f; // one notch: one frame
    controls_["mouse:wheeldown"] = wheel_ < 0 ? 1.f : 0.f;
    wheel_ = 0;
    prev_ = values_;
    values_.clear();
    if (injecting_) {
        for (auto& [a, v] : injected_) values_[a] = isLook(a) ? v * dt : v;
    } else if (enabled_) {
        for (auto& [action, binds] : actions_) {
            float v = 0;
            for (const Binding& b : binds) {
                float c;
                if (b.control == "mouse:x") c = mouseDx_ * mouseSensitivity;
                else if (b.control == "mouse:y") c = mouseDy_ * mouseSensitivity;
                else {
                    auto it = controls_.find(b.control);
                    if (it == controls_.end()) continue;
                    c = it->second;
                    if (b.control.starts_with("pad:") && std::abs(c) < 0.15f) c = 0; // stick dead zone
                    if (isLook(action)) c *= stickTurnRate * dt;                    // rate → degrees this frame
                }
                v += c * b.scale;
            }
            if (!isLook(action)) v = std::clamp(v, -1.f, 1.f);
            if (v != 0) values_[action] = v;
        }
    }
    mouseDx_ = mouseDy_ = 0;
}

float Input::value(const std::string& action) const {
    auto it = values_.find(action);
    return it == values_.end() ? 0.f : it->second;
}

bool Input::pressed(const std::string& action) const {
    auto p = prev_.find(action);
    return down(action) && (p == prev_.end() || p->second <= 0.5f);
}

std::string Input::bind(const std::string& action, const std::vector<std::string>& controls) {
    if (action.empty()) return "action name is empty";
    std::vector<Binding> binds;
    for (std::string c : controls) {
        Binding b;
        if (c.starts_with("-")) {
            b.scale = -1;
            c = c.substr(1);
        }
        bool known = c == "mouse:x" || c == "mouse:y" || (isValidControl ? isValidControl(c) : true);
        if (!known)
            return "unknown control '" + c + "' (examples: key:w, key:space, key:leftshift, mouse:left, mouse:x, "
                   "pad:a, pad:leftx; prefix '-' to invert)";
        b.control = c;
        binds.push_back(b);
    }
    actions_[action] = std::move(binds);
    return "";
}

std::vector<std::string> Input::actions() const {
    std::vector<std::string> out;
    for (auto& [a, _] : actions_) out.push_back(a);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> Input::bindings(const std::string& action) const {
    std::vector<std::string> out;
    if (auto it = actions_.find(action); it != actions_.end())
        for (auto& b : it->second) out.push_back((b.scale < 0 ? "-" : "") + b.control);
    return out;
}

} // namespace kairn
