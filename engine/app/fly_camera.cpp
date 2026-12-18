#include "app/fly_camera.h"

#include "world/world.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

namespace kairn {
namespace {

flecs::entity cameraEntity(World& world) {
    flecs::entity e = world.find("camera");
    if (e && e.has<Camera>()) return e;
    flecs::entity any;
    world.ecs().each([&](flecs::entity c, const Transform&, const Camera&) {
        if (!any) any = c;
    });
    if (any) return any;
    e = world.spawn("camera");
    e.set<Transform>({.pos = {0, 1.6f, 5}, .rot = quatFromEuler({-10, 0, 0})});
    e.set<Camera>({});
    return e;
}

} // namespace

void FlyCamera::handleEvent(const SDL_Event& ev, SDL_Window* window, World& world) {
    if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev.button.button == SDL_BUTTON_RIGHT) {
        float3 e = eulerFromQuat(cameraEntity(world).get<Transform>().rot);
        pitch_ = e.x;
        yaw_ = e.y;
        looking_ = true;
        SDL_SetWindowRelativeMouseMode(window, true);
    } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP && ev.button.button == SDL_BUTTON_RIGHT) {
        looking_ = false;
        SDL_SetWindowRelativeMouseMode(window, false);
    } else if (ev.type == SDL_EVENT_MOUSE_MOTION && looking_) {
        yaw_ -= ev.motion.xrel * 0.12f;
        pitch_ = std::clamp(pitch_ - ev.motion.yrel * 0.12f, -89.f, 89.f);
        flecs::entity cam = cameraEntity(world);
        Transform t = cam.get<Transform>();
        t.rot = quatFromEuler({pitch_, yaw_, 0});
        cam.set<Transform>(t);
    } else if (ev.type == SDL_EVENT_MOUSE_WHEEL && looking_) {
        speed_ = std::clamp(speed_ * std::pow(1.2f, ev.wheel.y), 0.25f, 500.f);
    } else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST && looking_) {
        looking_ = false;
        SDL_SetWindowRelativeMouseMode(window, false);
    }
}

void FlyCamera::update(float dt, World& world) {
    if (!looking_) return;
    const bool* k = SDL_GetKeyboardState(nullptr);
    float3 local{(float)(k[SDL_SCANCODE_D] - k[SDL_SCANCODE_A]), 0, (float)(k[SDL_SCANCODE_S] - k[SDL_SCANCODE_W])};
    float up = (float)(k[SDL_SCANCODE_E] - k[SDL_SCANCODE_Q]);
    if (local == float3{} && up == 0) return;
    float speed = speed_ * (k[SDL_SCANCODE_LSHIFT] || k[SDL_SCANCODE_RSHIFT] ? 4.f : 1.f);
    flecs::entity cam = cameraEntity(world);
    Transform t = cam.get<Transform>();
    t.pos += t.rot.rotate(local) * (speed * dt) + float3{0, up * speed * dt, 0};
    cam.set<Transform>(t);
}

} // namespace kairn
