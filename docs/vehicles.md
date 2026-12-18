# Vehicles: drivable cars and AI traffic

A car is a model with the `vehicle` prop. The player gets in with the interact action. A `traffic` entity keeps AI
cars driving the scene's roads around the camera.

```json
"my_car":  {"model": "assets/car.glb", "pos": [4, 0, 10], "ground": true, "rot": [0, -90, 0], "vehicle": true,
            "material": {"color": [0.08, 0.18, 0.45]}},
"traffic": {"pos": [0, 0, 0], "traffic": {"count": 40, "radius": 500}}
```

## The vehicle prop

`"vehicle": true` or `{mass, torque, steer, rear_drive, spring_hz, road_grip, sport_auto, cockpit, sound, sound_rpm}`; `null` removes it.

| field | default | |
|---|---|---|
| `mass` | 1300 | kg (50–60000) |
| `torque` | 350 | engine peak torque, Nm (10–20000) |
| `steer` | 35 | front wheel lock, degrees (0–70) |
| `rear_drive` | 0 | Fraction of torque to the rear axle, 0–1. Use 0.5 for an even all-wheel split. Models with fewer than four wheels use the front axle. |
| `spring_hz` | 1.5 | Suspension frequency, 1.25–3 Hz. Higher values stiffen the ride. |
| `road_grip` | 0 | Positive values up to 1.5 enable road tires, aerodynamic drag and front-biased brakes. Start near 1.0. |
| `sport_auto` | false | Enables six close ratios with a 6500 rpm upshift and a 7200 rpm limit. |
| `cockpit` | disabled | Eye point in model-local metres, e.g. `[-0.376,1.117,0.336]`. Clear with false. |
| `sound` | true | engine sound: true = the built-in synth (from rpm and throttle), false = none, or a looped recording's path |
| `sound_rpm` | 3000 | the rpm a `sound` recording was made at (it is pitched by rpm / sound_rpm) |

Engines run while the car has a driver or has moved in the last 20 s, and die once it is flooded (docs topic
"audio").

It is simulated as a Jolt wheeled vehicle:
- front-wheel drive by default and an automatic gearbox
- anti-roll bars
- the centre of mass is low and slightly forward
- tires get full grip on ordinary ground (body `friction` 0.5 and up: terrain, roads, concrete) and less on slippery
  surfaces

Road tires sample the terrain road mask under each hub. The multiplier falls to 54% off the road and
drops by up to another 24% with wetness. Terrain without a road mask uses full road grip.

**Cockpit.** With a local eye point set, V toggles the regular chase view and a view mounted on the chassis.
Use outward-facing, single-sided glass. Give the interior its own inward-facing surfaces. Optional rigid
joints `steering`, `tach` and `speedometer` turn around model Z at their bind pivots. The steering wheel
turns 380 degrees each way. Both needles sweep clockwise 240 degrees from zero, ending at 8000 rpm and
280 km/h. See the Sunward project in `projects/sunward/source/models.py`.

A small car does 0–60 km/h in about 5 s and brakes at about 7.5 m/s².

**Model.** The front of the model faces -Z and its left side is -X. Wheels come from joints named `wheel*`
(`wheel_fl`, `wheel_fr`, `wheel_rl`, `wheel_rr`), each at its wheel's hub. The wheels turn and steer by those joints,
also in ray-traced reflections. The joint hub positions decide which wheel is front or left. A model without wheel
joints gets wheels at the corners of its bounds, but they don't visibly turn. The chassis collision is a box: the
model's bounds above the wheels. `assets/car.glb` (from `tools/blender/make_test_assets.py`) is a ready-made sedan
with tintable paint (`material.color`).

**Collisions.** Cars hit bodies, other cars and characters. A character is pushed aside or blocked by a car. Anyone
standing on a car that drives off at more than 2 m/s falls off the side. Roads have no collision of their own: cars
drive on the terrain, which is flattened under the road.

## Driving

The player presses **interact** (E / gamepad X) within 4.5 m of a car to get in. The character is hidden and rides
along, and the camera becomes a chase camera that swings behind the car when the look input is idle.

| action | in a car |
|---|---|
| `move_y` + | throttle (brakes first if rolling backward) |
| `move_y` − | brake, then reverse once stopped |
| `move_x` | steer |
| `jump` | handbrake |
| `interact` | get out (on the car's left side; the car parks with its brakes on) |

Getting into a traffic car takes it out of the traffic AI.

A car has four seats: 0 drives, 1 beside it, 2 and 3 behind (`vehicle.enter(character, car, seat)`). Even seats get
out on the left, odd on the right. NPCs ride the same way as the player: hidden, moving with the car.

Test drive through MCP: `play {"reset": true, "input": [{"for": 0.5}, {"for": 0.1, "interact": 1}, {"for": 3,
"move_y": 1}]}`, then `look` (the camera is the chase camera).

## Traffic

`"traffic": {count, radius, speed, model, full}`: keeps `count` AI cars on the roads within `radius` m of this
entity, while the camera is near.

| field | default | |
|---|---|---|
| `count` | 12 | 0–100 |
| `radius` | 400 | m |
| `speed` | 12 | cruise speed, m/s (each car ±15%) |
| `model` | `assets/car.glb` | random paint colours |
| `full` | 70 | m: nearer cars are physics vehicles, further ones simplified |

Cars appear on lanes 50–170 m from the camera, at least 22 m apart (closer when the area first fills). They are
runtime entities named `<entity>_<n>` and are never saved. A car that has flipped or keeps getting stuck is removed
once it is more than 40 m away.

**Levels of detail.**

| level | where | what it is |
|---|---|---|
| full | within `full` m (70) | a Jolt vehicle driven with throttle, brake and steering |
| simplified | out to 260 m | the same entity tagged `Simplified`: no physics vehicle; it slides along its lane on the ground at the speed the driver wants (same junction, gap and bend rules), easing up and down |
| virtual | beyond 260 m | no entity: a record that keeps driving its lanes (no rules: nothing sees it) and becomes an entity again, with the same name and paint, when it comes back 50–170 m from the camera; forgotten beyond 520 m |

A promoted car is made a physics vehicle at its speed. A virtual car coming back is preferred to a new one, so the
car you passed can come round again. `vehicle.state(name)` of a simplified car has `simplified = true`, `speed` and
`ai` (no rpm or gear). Simplified cars have no collision far away (shots, the player and other cars get there only
after they have turned full).

**Lanes.** The lane graph is built from the scene's `roads` and rebuilt when they change.
- A road that ends on another road makes a junction there. An end that touches nothing is a dead end.
- Every stretch of road between two of these carries one lane each way, driving on the right.
- At a junction a car picks any way on except straight back. It avoids a dead end it would reach within view: in a
  tree of roads every route ends at one, and far dead ends are fine because the car is removed before it gets there.
- With no other way, it turns around at the dead end with a three-point turn, one car at a time.

**Drivers.** The AI drives like a player: throttle, brake and steering only (pure pursuit steering on the lane). It
sets its speed from:
- the cruise speed
- the bends ahead
- anything in its lane: it follows cars and stops 2 m behind people, the player, or a parked car
- junctions: a car on the narrower road stops at the line first. Then a car enters only when nobody else is in the
  junction (a reservation; after 12 s of waiting it goes anyway, still braking for anything in the way).

When two cars are stopped nose to nose, the older one creeps past. A car that is stuck against something backs out.

**What a car is doing.** `vehicle.state(name).ai`, for example:
- "cruising"
- "slowing for a bend"
- "following traffic_4 (8 m ahead)"
- "stopped behind player (2 m ahead)"
- "stopping at the junction (minor road)"
- "waiting for traffic_3 to clear the junction"
- "turning around (dead end)"
- "reversing out of being stuck"

**Checks.**
- `status` has a `traffic` line: cars / target (full, simplified; virtual), how many are waiting at junctions, ms per
  frame, lanes, km of road, junctions.
  The `physics` part of the `game` line counts vehicles.
- A road built through a building logs a warning naming both, the first time a car would spawn there: `road
  'mill_st' runs into 'mill_7' at [-70, 25]`.

```lua
-- every traffic car and what it is doing
for _, n in world.list() do
    local s = vehicle.state(n)
    if s and s.driver == "traffic" then print(n, s.speed, s.ai) end
end
```

## Pursuit

`vehicle.pursue(car, target, {style, speed})` makes the car's driver chase an entity (or the car it is in). The
driver code is `engine/vehicle/pursuit.cpp`; it runs right after traffic each frame and, like traffic, only sets
throttle, steering and brakes.

- Far away, or with a building between them, it follows a route along the road lanes (A* over the lane graph,
  re-planned every 1.5 s or when the target leaves the route's end; a route needing a U-turn is planned with a
  penalty, so it takes the other lane when that's shorter).
- Within 45 m and in plain view, it drives at the target: `ram` at where the target will be, `block` at a point
  7 m ahead of it (or straight at it when it is coming the other way), `follow` 12 m behind it at its speed.
- Three rays from the nose (left corner, middle, right corner) steer it around what isn't the target and slow it
  for what's close. People are braked for, not swerved round.
- The way on is behind: a handbrake turn when moving, a three-point turn when slow.
- Stuck (trying to go, not moving for 1.5 s): it backs out on the opposite lock; stuck again within 10 s, it backs
  out further and keeps to the road for 5 s.
- `vehicle.state(car).ai` says which of these it is doing, with the distance. `status` has a `pursuit` line.

The openworld wanted script uses it for police cars: from two stars, cars with two officers come by road
(`vehicle.road_spot` 100-170 m away, on a lane heading toward the player); "block" at two stars, "ram" from three.
Within 18 m of the player on foot (or 14 m of the player's stopped car), or stuck for 6 s, the officers get out and
fight; if the player drives off they get back in.

```lua
local spot, yaw = vehicle.road_spot(world.pos("player"), 100, 170)
world.spawn("pc", {model = "assets/car.glb", pos = {spot[1], spot[2] + 0.4, spot[3]}, rot = {0, yaw, 0}, vehicle = true})
world.spawn("cop", {model = "assets/mannequin.glb", pos = {spot[1] + 3, spot[2] + 0.3, spot[3]}, character = {}})
vehicle.enter("cop", "pc", 0)
vehicle.pursue("pc", "player", {style = "block"})
```

## Script API

See docs topic "scripting":
- `vehicle.state(name)`
- `vehicle.drive(name, {throttle, steer, brake, handbrake})`
- `vehicle.enter(character, car?, seat?)`
- `vehicle.exit(character)`
- `vehicle.pursue(car, target | nil, {style, speed})`
- `vehicle.road_spot(center, min, max)`

## Cost

Traffic AI costs about 0.1 ms of CPU for 40 cars in the openworld project; the physics of the 5-15 full cars is
most of what cars cost (docs topic "ai", "Cost", compares the frame with and without levels of detail). Each car's wheels are posed like an
animated character. Within 40 m, a car is also re-posed in the ray-traced scene: up to 48 posed entities a frame,
shared with characters (the `gi` status line's "posed").

## Limits

- No lane changes, overtaking, traffic lights, or parking. Traffic cars don't steer around obstacles; they stop and
  wait (pursuing cars do swerve).
- Pursuing cars don't use traffic rules, and traffic doesn't pull over for them. Off-road they head straight for the
  target or the nearest lane; terrain steeper than a road can stop them.
- Junction priority is "narrower road gives way, then one car at a time", not right-of-way rules.
- Pedestrians don't look out for cars: a car stops for them, but the player can run them over (they are pushed
  aside, with no injury).
- No damage or horn. The gearbox is automatic.
