#pragma once
// The `attach` prop: entities that ride on another entity, at one of its skeleton's joints or at its origin (a gun in
// a hand, a hat on a head, a lamp on a car). Runs after animation and ragdolls, so it follows the pose drawn this
// frame. An attached entity is hidden while what it rides on is hidden (a driver's gun).
namespace kairn {
class World;
}

namespace kairn::attach {

void update(World& world);

} // namespace kairn::attach
