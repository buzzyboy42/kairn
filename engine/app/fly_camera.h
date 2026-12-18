#pragma once
// Editor-style fly camera: hold the right mouse button to look, WASD to move, Q/E down/up,
// Shift to go faster, scroll (while holding) to change speed. Drives the entity named
// "camera" (created at the default view if missing).
union SDL_Event;
struct SDL_Window;

namespace kairn {

class World;

class FlyCamera {
public:
    void handleEvent(const SDL_Event& ev, SDL_Window* window, World& world);
    void update(float dt, World& world);
    bool active() const { return looking_; }

private:
    bool looking_ = false;
    float yaw_ = 0, pitch_ = 0;
    float speed_ = 5.0f; // m/s
};

} // namespace kairn
