# Scene files and props

The MCP `edit` tool rewrites the scene file in a canonical layout (one entity per line; other sections inline when
short, otherwise one member per line) and drops comments. Hand edits are fine too; the engine reloads either way.

A project's scene lives in `world/scene.json` (override with `"scene"` in `project.json`). Saving it reloads
incrementally: only entities whose JSON changed are re-applied, and entities removed from the file are destroyed.
Entities created by scripts are never touched by a scene reload. Comments (`//`) are allowed.

Keep one entity per line; it is cheaper to read and diff.

```json
{
  "env": {"time": 16.5, "latitude": 34},
  "entities": {
    "camera": {"pos": [0, 2, 8], "rot": [-12, 0, 0], "camera": {"fov": 55}},
    "ground": {"primitive": "plane", "scale": [40, 1, 40], "material": {"color": [0.4, 0.4, 0.4], "roughness": 0.85}},
    "car":    {"model": "assets/car.glb", "pos": [3, 0, 0], "rot": [0, 90, 0]}
  }
}
```

## Props

The same fields are accepted by scene files, `world.spawn` / `world.set` in Luau, and MCP tools.
Unknown fields are errors, and the error lists the valid ones. In a scene file each entity is the whole truth:
omitted props fall back to defaults.

- `pos` [x, y, z]: meters. +Y is up, the default camera looks toward -Z.
- `rot` [pitch, yaw, roll]: degrees. Yaw turns around +Y.
- `scale`: number or [x, y, z].
- `primitive`: "cube" | "sphere" | "plane" | "none". Unit sized and centered. The plane lies on XZ facing +Y.
- `model`: path relative to the project folder. Formats: .glb, .gltf, .fbx, .obj.
- `material` {color [r,g,b(,a)], metallic, roughness, emissive [r,g,b]}: for primitives it is the material. For models
  `color` tints the model's own materials and `emissive` adds glow (see Light units).
- `camera` {fov, near, follow, mode, distance, height, focus, aperture} | true | null: makes the entity a camera. The
  renderer uses the entity named "camera", or else the first camera it finds. `follow` (an entity name) turns on the
  third/first person rig; `mode` "third" | "first" (see docs topic "gameplay"). Depth of field: `aperture` is the
  lens's f-number (1.4 very shallow, 2.8, 8 deep; 0, the default, keeps everything sharp) and `focus` the distance in
  focus in metres (0, the default: autofocus on what the screen centre sees, eased). Docs topic "lighting".
- `body` "static" | "dynamic" | "kinematic" | {type, shape, size, mass, friction, restitution} | null: a rigid body
  (see docs topic "physics").
- `character` {height, radius, speed, sprint_speed, aim_speed, jump, player, shoulder, footsteps} | true | null: a walking character
  controller; `pos` is at its feet (see docs topic "physics"). `aim_speed` (default 2.2 m/s) caps the player's speed while aiming.
  Set `shoulder: true` on a player for camera-facing movement, a right-shoulder view and crouch (docs topic "gameplay").
  `footsteps: false` silences its steps (docs topic
  "audio").
- `animation` "clip" | "locomotion" | "anims/x.json" | {clip, graph, locomotion, speed, loop, fade, walk_speed,
  run_speed, ik} | null: skeletal
  animation for a rigged model. A clip name loops that clip; "locomotion" blends idle/walk/run by how fast the
  entity moves; a `.json` file (or `graph`) is an animation graph. Changes cross-fade over `fade` seconds (default 0.2). `ik`: true / false / {feet, hands, look}
  (default all on: feet on the ground, weapon hands, look-at). See docs topic "animation".
- `ragdoll` {impact, fall, get_up, mass, muscle, bones} | true | false | null: how an animated character goes limp.
  Without it every animated character ragdolls when struck at 5 m/s (staggers below 8 m/s) or falling at 14 m/s and
  gets up after lying still for 2.5 s; `muscle` (0-1, default 0.7) is how tense it is right after a hit (0 = limp,
  no staggering); `false` turns ragdolls off. See docs topic "ragdoll".
- `health` number | {max, value, armor, regen, regen_delay} | null: hit points (default 100 max; armor takes 70% of
  each hit until used up; `regen` hp/s comes back `regen_delay` s after the last hit). See docs topic "combat".
- `weapon` "type" | {type, mag, ammo, carried, slot} | null: the weapon in its hands (`pistol`, `smg`, `rifle`,
  `shotgun`, `fists`, `bat` or one from `combat.define`). `mag` loaded rounds (default full), `ammo` spare (default
  unlimited), `carried` the other weapons it has (types or {type, mag, ammo}), `slot` where the one in its hands sits
  among them. The engine shows it in the right hand. See docs topic "combat".
- `pickup` {weapon, ammo, health, armor} | null: taken by a player who walks within 1.4 m, when it helps; then
  destroyed. See docs topic "combat".
- `attach` "name" | {to, joint, pos, rot} | null: rides on another entity, or on one of its skeleton joints, offset by
  `pos` (m) and `rot` (degrees) in that frame; hidden with it.
- `brain` "type" | {type, vars} | null | false (removes it; Luau tables can't hold nil): AI. Runs ai/brains/<type>.luau and the actions it lists; needs `character`.
  `vars` override the brain's defaults for this entity. See docs topic "ai".
- `population` {count, radius, brain, model, animation, routine, full} | null (`animation`: each member's, default
  "locomotion"): keeps `count` (0-1000) characters with that brain walking within `radius` m of this entity while the
  camera is near (runtime entities `<name>_<n>`, never saved). `routine` true: `count` people live in the area's
  buildings and keep a daily schedule (home at night). `full` (m, default 40): nearer members are full characters,
  further ones simplified. See docs topic "ai".
- `vehicle` {mass, torque, steer, rear_drive, spring_hz, road_grip, sport_auto, cockpit, sound, sound_rpm} | true | null: a drivable car (front -Z, wheels from `wheel*`
  joints). Set `rear_drive` from 0 (front) to 1 (rear), `spring_hz` from 1.25 to 3 (default 1.5) and
  `road_grip` from 0 to 1.5 (zero keeps the original tire model). Set `sport_auto` to true for a six-speed sport automatic. Use `cockpit: [x, y, z]` in local metres
  for the first-person driving eye, or false to disable. The player gets in with interact. See docs topic "vehicles". `sound`: true (the built-in engine synth),
  false, or a looped recording pitched by rpm / `sound_rpm` (docs topic "audio").
- `traffic` {count, radius, speed, model, full} | null: keeps `count` AI cars driving the scene's roads within
  `radius` m of this entity while the camera is near (runtime entities `<name>_<n>`, never saved); `full` (m, default
  70): nearer cars are physics vehicles, further ones simplified. See docs topic "vehicles".
- `water` {size, wind, direction, choppy, clarity, color} | true | null: a lake (`size` [x, z] m around the entity)
  or, without `size`, an ocean; the surface is at `pos[1]`. Things float, characters wade and swim. See docs topic
  "water".
- `sound` "clip" | {clip, volume, pitch, range, loop, play, bus, zone, fade} | null: a sound at the entity (a file
  relative to the project, or a generated "#name"); `zone` [x, y, z] makes an ambience zone heard inside that box.
  See docs topic "audio".
- `ground`: true makes `pos[1]` a height above the terrain, kept when the terrain changes (see docs topic "world").
- `building` {size | footprint, floors, floor_height, roof, color, roof_color, windows} | null: a generated building
  (see docs topic "world").

## terrain, roads, streaming, cells

Three more top-level sections build open worlds. `terrain` is one heightfield with procedural materials and scatter
rules for trees and rocks. `roads` are named splines carved into it. `streaming` splits the world into cells:
entities in `world/cells/<cx>_<cz>.json` load near the camera, and far cells show merged proxies (HLOD). All are
described in docs topic "world".

## env

Lighting is physically based: a real sun and moon, an atmosphere that colors the sky and the light, and an eye-like
auto exposure. Usually only `time` needs setting.

- `time`: hours, 0-24 (local solar time). The sun position comes from `time`, `latitude` and `day_of_year`.
- `time_scale`: game seconds per real second. 0 = clock stopped (default), 60 = one game minute per second.
- `latitude` (degrees, default 34), `day_of_year` (1-365, default 172, the June solstice).
- `sun_elevation`, `sun_azimuth`: pin the sun in degrees (azimuth is a compass bearing: 0 north = -Z,
  90 east = +X). `"auto"` returns it to following `time`.
- `sun_intensity` (multiplier, 1 = the real sun), `sun_color` (tint, [1,1,1]).
- `haze`: aerosol density, 0 = crystal clear, 1 = normal (default), 4+ = smog.
- `fog_visibility`: meters until ground fog hides things (0 = no fog); `fog_height`: fog layer thickness, meters;
  `fog_base`: the height (world y) where the fog has that visibility (default 0, sea level). Set it to the ground
  level of a town on a hill so the weather presets' fog sits on its streets.
- `ambient_intensity`: sky light multiplier (keep 1 for physical results).
- `exposure`: compensation in stops (+1 = twice as bright). `ev100`: `"auto"` (default, adapts like an eye) or a
  fixed camera exposure (15 = sunny day, 9 = sunset, 0 = moonlight).
- `bloom`: glow strength, 0-1 (default 0.04). `shadow_distance`: meters of sun shadows (default 150).

Night has a full moon opposite the sun (it casts the shadows when the sun is down), stars, and a dim airglow.

Weather (see docs topic "lighting" for how it renders):

- `weather`: a preset, `"clear"` (default), `"cloudy"`, `"overcast"`, `"rain"`, `"storm"` (rain, low fog,
  lightning) or `"fog"`. It sets targets for `clouds`, `rain`, `fog_visibility` and `haze`, and those blend toward
  them over `weather_transition` seconds (default 30). A scene that loads with a preset starts at its targets, wet
  if it is raining. Values given next to `weather` in the same object win over the preset.
- `clouds`: cloud cover 0-1 (0.3 fair-weather cumulus, 0.6 broken, 0.9+ overcast). Setting it directly changes it
  at once (so do `rain`, `fog_visibility` and `haze`).
- `rain`: 0-1. Rain streaks fall around the camera and the world gets wet.
- `wetness`: 0-1, read or set. It follows the rain: wet in about a minute, dry in about five. Wet surfaces facing
  the sky get darker and glossier and grow puddles that mirror the world; covered ground stays dry.
- `wind`: `[x, z]` in m/s (default `[5, 2]`): clouds drift with it (faster aloft), rain slants, fog wisps move.
- `cloud_base` (meters above sea level, default 1500), `cloud_thickness` (meters, default 1600).
- `weather_transition`: seconds for a preset change (0 = at once).
- `lightning`: read only, the current flash 0-1 (storms make it).

```lua
render.env({weather = "storm", weather_transition = 60})  -- a storm rolls in over a minute
render.env({weather = "clear"})                            -- it clears; the streets dry over a few minutes
```

## Light units

Emissive `1` = 1000 cd/m², about a phone screen at full brightness. A neon sign is 2-5, a street lamp bulb 20+.
Daylight is about 100 000 lux and moonlight 0.25 lux, so emissive surfaces glow at night and look dim at noon,
as in reality. World y = 0 is sea level (it matters for the atmosphere, only at large altitudes).

## Models

- Drop files under `assets/`. Embedded textures (.glb, FBX with embedded media) and external textures next to the
  model both work.
- Saving any file in a model's folder reloads the models in that folder.
- On import, meshes are optimized and get up to 4 LODs (meshoptimizer). The renderer picks the coarsest LOD whose
  error stays under 1 pixel.
- glTF materials are supported fully except texture transforms. For FBX: base color, normal, emissive and occlusion
  maps; separate roughness/metalness maps arrive with the asset cooker.
