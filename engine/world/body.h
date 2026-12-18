#pragma once
// Rigid body settings (a component, also used by terrain scatter rules).
#include "core/math.h"

#include <cstdint>

namespace kairn {

// Rigid body (Jolt). The shape comes from the primitive or model unless given.
enum class BodyType : int32_t { Static, Dynamic, Kinematic };
enum class ShapeKind : int32_t { Auto, Box, Sphere, Capsule, Mesh, Hull };
struct Body {
    BodyType type = BodyType::Static;
    ShapeKind shape = ShapeKind::Auto;
    float3 size;               // entity-local, before scale; 0 = from the primitive/model. box: full extents,
                               // sphere: x radius, capsule: x radius, y total height
    float mass = 0;            // kg; 0 = from volume (1000 kg/m³)
    float friction = 0.5f;
    float restitution = 0;     // bounciness 0-1
    bool operator==(const Body&) const = default;
};

} // namespace kairn
