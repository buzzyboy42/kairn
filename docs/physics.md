# Physics

Rigid bodies and character controllers use Jolt Physics. Add a `body` or `character` prop to an entity; the engine
creates and updates the physics object from it. Units: meters, kilograms, seconds. Gravity is 9.81 m/s² down.
The simulation steps at a fixed 60 Hz (up to 4 steps per frame) and stops while the game is paused.

## Bodies

```json
"ground": {"primitive": "plane", "scale": [200, 1, 200], "body": "static"},
"crate":  {"model": "assets/crate.fbx", "pos": [0, 2, 0], "body": {"type": "dynamic", "mass": 25}},
"door":   {"primitive": "cube", "scale": [1, 2, 0.1], "body": "kinematic"}
```

- `body`: `"static"` | `"dynamic"` | `"kinematic"` | `{type, shape, size, mass, friction, restitution}` | null.
  - static: never moves by itself (floors, walls). Moving it by setting `pos` teleports it.
  - dynamic: simulated. It writes its own `pos`/`rot` every step. Setting them teleports it and stops it.
  - kinematic: moves only when you set `pos`/`rot`, and pushes dynamic bodies as it goes (platforms, doors).
- `shape`: `"auto"` (default) | `"box"` | `"sphere"` | `"capsule"` | `"mesh"` | `"hull"`.
  Auto: cube → box, sphere → sphere, plane → a 10 cm slab under its surface, model → `mesh` (static, kinematic)
  or `hull` (dynamic: convex hull of the model). Dynamic bodies can't use `mesh`.
- `size`: entity-local size before `scale`. Box: [x, y, z] full extents. Sphere: radius. Capsule: [radius, height].
  Omit it to fit the primitive or the model's bounds.
- `mass`: kilograms. Default: from volume at 1000 kg/m³ (water), so set it for anything big.
- `friction` (default 0.5), `restitution` (bounciness 0-1, default 0).

Changing shape-related props (type, shape, size, scale, model) rebuilds the body. Identical shapes are shared.

## Characters

```json
"player": {"model": "assets/mannequin.glb", "pos": [0, 0, 5], "character": {"player": true}}
```

`character` {height 1.8, radius 0.3, speed 4.5, sprint_speed 7.5, jump 1.1, player false} | true | null: a capsule
controller that walks, climbs steps and slopes up to 50°, and is pushed out of walls. The entity's `pos` is at its
feet, so models should have their origin at the feet and face -Z. `jump` is the jump height in meters. A short
grace period lets a jump pressed just before landing, or just after leaving a ledge, still happen.

- `player: true`: driven by the input actions (see docs topic "gameplay"), relative to where the camera looks.
  With `shoulder: true`, crouching shortens the capsule to 70% of standing height (subject to its radius)
  while keeping its feet planted. A blocked stand request retries until there is room. Both the virtual
  controller and its rigid-body collision proxy change shape together.
- Otherwise scripts drive it with `character.control(name, {move = {x, z}, jump, sprint, yaw})`.

Characters push dynamic bodies, and rays and dynamic bodies hit them. An entity with both `character` and `body`
uses only the character.

## Events

Impacts faster than 0.5 m/s, jumps and landings are recorded as gameplay events (shown by the MCP `play` tool).
Scripts can define `function on_contact(a, b, speed)` to hear about impacts (see docs topic "scripting").

## Vehicles

`vehicle` makes a model a Jolt wheeled car: configurable torque split, automatic gearbox, anti-roll bars. See docs topic
"vehicles". Cars collide with everything. A character's capsule doesn't touch a car body, because it would shove the
car with unlimited force. The character controller still collides with cars: it is blocked and pushed by them, and
falls off a moving one.

## Water

Dynamic bodies and vehicles in a `water` body get Jolt buoyancy and drag, on the same waves the renderer draws.
Bodies float by density (mass against shape volume); cars float, flood over about 25 s and sink. Characters wade
(slower with depth) and swim at chest depth. See docs topic "water".

## Limits

No joints, triggers or ragdolls yet. Bodies are simulated everywhere (no streaming).
