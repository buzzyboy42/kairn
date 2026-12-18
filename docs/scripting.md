# Luau scripting API

Scripts are Luau (typed Lua). A project's entry point is `scripts/main.luau` (override with `"main"` in
`project.json`). It runs after the scene file loads, so it can find scene entities. Saving any `.luau` file in the
project reloads the main script.

Put static layout in `world/scene.json` (see docs topic "scene") and behavior in scripts.

## Lifecycle

- The main script runs top to bottom on load (2 s time budget).
- If it defines a global `function update(dt)`, the engine calls it every frame (250 ms budget per call).
- If `update` errors, it is paused until the next reload or `run` call. The error appears in `status`.
- If it defines `function on_contact(a, b, speed)`, the engine calls it when two physics objects hit each other
  faster than 0.5 m/s (names of both entities, closing speed in m/s; 50 ms budget).
- If it defines `function on_ragdoll(ev)`, the engine calls it when a character goes limp, staggers, catches itself
  or gets up (`ev = {name, event = "start" | "stagger" | "recover" | "get_up", cause = "struck" | "fall" | "script",
  by, speed}`; docs topic "ragdoll").
- If it defines `function on_combat(ev)`, the engine calls it for shots, reloads, damage, deaths, pickups and weapon
  switches (`ev.event` = "fire" | "reload" | "damage" | "death" | "pickup" | "switch", with `name`, `by`, `weapon`, `part`, `cause`,
  `amount`, `health`, `mag`, `ammo` as they apply; docs topic "combat").
- If it defines `function on_cutscene(ev)`, the engine calls it when a cutscene starts and ends (`ev = {name,
  event = "start" | "end", skipped?}`; docs topic "cinematics").
- If it defines `function on_net(ev)`, the engine calls it when a multiplayer session changes (`ev.event` =
  "joined" | "left" | "disconnected" | "error"; docs topic "multiplayer").
- `require("scripts/police")` runs the project file `scripts/police.luau` once and returns what it returns, so a game
  can be split into files. Each main-script reload loads them again.
- Nothing runs while the game is paused. `update` runs before physics each step.

```lua
function update(dt)
    local m = world.get("monkey")
    world.set("monkey", { rot = { 0, m.rot[2] + 30 * dt, 0 } })
end
```

## world

Entities have unique flat names. Props are the same as in scene files: `pos`, `rot`, `scale`, `ground`,
`primitive`, `model`, `building`, `material`, `camera`, `body`, `character`, `animation`, `brain`, `population`
(see docs topic "scene"). On a grounded entity
`pos[2]` is the height above the terrain; pass `ground = false` with `pos` for an absolute height. Vectors are lists: `pos = {1, 2, 3}`.

- `world.spawn(name, props?) -> name`: create, or update if the name exists. Bad props raise an error, and
  nothing is created.
- `world.set(name, props)`: update only the given props. Errors if the entity is missing.
- `world.get(name) -> props | nil`: e.g. `{name="crate", model="assets/crate.fbx", pos={1.6, 0.6, 0.2}, rot={0, -25, 0}, scale=1.2}`
- `world.destroy(name) -> bool`: a scene or cell entity destroyed during play stays destroyed when its cell
  reloads, and in saves
- `world.list() -> {name}`
- `world.clear() -> count`: destroy every entity (scene entities come back on the next scene save)
- `world.pos(name) -> {x, y, z} | nil`: the entity's position (cheaper than `world.get`).

## render

- `render.env(props?) -> env`: get, or merge and get, environment settings, e.g.
  `render.env({time = 19.5, time_scale = 60})` for a sunset that keeps moving, `render.env({weather = "storm"})`
  for a storm that rolls in over 30 s. Fields: see docs topic "scene".
- `render.textures() -> {textures = {{size, levels, resident, want, need, mb}, ...}, resident_mb, budget_mb,
  behind_frames}`: texture streaming. `resident` is the mip level the texture starts at on the GPU, `want` where
  streaming is taking it, and `need` the level the screen needs (0 = full size). `behind_frames` counts frames ×
  textures shown coarser than needed (pops, or the budget). See docs topic "shipping".
- `render.settings(props?) -> settings`: get, or merge and get, render quality settings:
  - `upscaler`: `"taa"` (default: our temporal upscaler + anti-aliasing), `"metalfx"` (Apple's, where supported),
    or `"off"` (native resolution, no anti-aliasing)
  - `scale`: internal resolution relative to the window, 0.33-1 (default 0.75; 1 = anti-aliasing only)
  - `view`: debug view for the window (`lit`, `albedo`, `normals`, `material`, `lighting`, `shadows`, `lod`,
    `wireframe`, `gi`, `reflections`; see docs topic "mcp"). Debug views render at native resolution.
  - `gi`: probe global illumination, `"auto"` (default: hardware ray tracing where supported, else software),
    `"hardware"`, `"software"` or `"off"`; `true`/`false` mean auto/off. See docs topic "lighting".
  - `giProbes`: probes updated per frame, 64-8192 (default 768). More converges faster and costs more GPU time.
  - `textureBudget`: MB of GPU memory for streamed model textures, 1-16384 (default 512). Over it, the textures that
    lose least drop a mip level. See docs topic "shipping".
  - `reflections`: reflections on smooth surfaces, `"auto"` (default: ray traced with hardware GI, else screen
    space), `"hardware"`, `"screen"` or `"off"` (sky only); `true`/`false` mean auto/off. See docs topic
    "lighting".
  - `motionBlur`: the shutter, as a fraction of each frame (default 0.5, film's 180 degrees; 0 or `"off"` turns it
    off). Things moving across the screen, and the world while the camera turns or flies past it, smear along
    their motion; what moves with the camera stays sharp. Cuts never blur.
  - `dof`: `"on"` (default) or `"off"`: depth of field where a camera or shot has an `aperture` (docs topic
    "scene", `camera`).
  - `clouds`, `volumetricFog`, `rain`: `"on"` (default) or `"off"` (also `true`/`false`): skip volumetric
    clouds (clear sky), the volumetric fog march (analytic fog only) or rain streaks, for speed. The weather itself
    is set with `render.env` (`weather`, `clouds`, `rain`, ...; docs topic "scene").

  Projects can set defaults in `project.json`: `"render": {"scale": 0.75, "upscaler": "taa"}`.

## terrain

- `terrain.height(x, z) -> y | nil`: ground height (nil outside the terrain or with no terrain)
- `terrain.normal(x, z) -> {x, y, z} | nil`: surface normal; slope in degrees is `math.deg(math.acos(n[2]))`
- `water.surface(x, z) -> {height, normal, body} | nil`: the water surface over a point with its waves (nil where there
  is no water); `body` is the water entity's name (docs topic "water")
- `terrain.settings(props?) -> settings | nil`: get, or merge and get, the terrain section (fields: docs topic
  "world"). `terrain.settings(false)` removes the terrain. Live only, not saved: use the scene file or MCP `edit`
  op `terrain` to keep a change. The rebuild runs in the background.

Raycasts and `on_contact` report terrain hits as entity `"terrain"`.

## input

- `input.value(action) -> number`: buttons 0/1, axes -1..1, look_x/look_y degrees this frame
- `input.down(action) -> bool`, `input.pressed(action) -> bool` (went down this frame)
- `input.bind(action, controls?) -> controls`: get, or replace, e.g. `input.bind("jump", {"key:space", "pad:a"})`.
  Actions and control names: docs topic "gameplay".

## physics

- `physics.raycast(origin, dir, maxDist?, ignore?) -> {entity, pos, normal, dist} | nil`: first hit along the ray
  (default 1000 m). `ignore` is an entity name to skip (e.g. the shooter).
- `physics.impulse(name, {x, y, z})`: kick a dynamic body. Impulse = mass × velocity change, so 250 on a 25 kg
  crate adds 10 m/s. On a character it changes velocity as if it weighed 70 kg.
- `physics.velocity(name, v?) -> {x, y, z} | nil`: get, or set, the velocity of a body or character.

## anim

- `anim.state(name) -> {clip, time, duration, finished, speed, clips, ik} | nil`: what the entity's animation is doing.
  `ik = {feet, support, look, pelvis, left, right}`: IK weights, hip drop and ankle corrections (m).
- `anim.set(name, param, value)`: an animation graph parameter (number or true/false; declared in the graph's
  `params`). `anim.trigger(name, trigger)`: fires a graph trigger. `anim.state(name).graph` = `{file, layers =
  {{name, state, time, weight}}, params, triggers}`; `.error` names a bad graph file or a missing clip.
- `anim.joint(name, joint) -> {x,y,z}, {model = {x,y,z}}`: where a joint is this frame, in the world and in the
  entity's model space (+X right, -Z forward); for checking poses with numbers.
- `anim.look_at(name, target, weight?)`: turn the head toward `target` ({x, y, z} or an entity name; characters are
  looked at in the face), weight 0-1 (default 1). `nil` stops. Needs an `animation` prop.
  `clip` is the playing clip (in locomotion, the dominant one), `finished` is true when a non-looping clip has
  ended, `speed` is the measured speed (m/s) and `clips` lists the model's clips. nil without an `animation` prop.
  Play a clip with `world.set(name, {animation = {clip = "wave", loop = false}})` (docs topic "animation").

## ragdoll

Characters going limp (docs topic "ragdoll").

- `ragdoll.start(name, {impulse = {x,y,z}, part = "joint", velocity = {x,y,z}, stagger = bool}?)`: goes limp now
  (`stagger`: a knock it tries to stay standing through); the impulse
  (N·s) pushes `part` or, without one, the whole body; `velocity` is added to every part
- `ragdoll.stop(name, {blend = 0.3, clip = true}?)`: gets up now, with the model's `getup_back` / `getup_front` clip
  (`clip = false`: blending back to its animation over `blend` seconds instead)
- `ragdoll.impulse(name, {x,y,z}, part?)`: pushes a ragdoll that is limp
- `ragdoll.state(name) -> {active, mode, tone, clip, cause, time, still, speed, enabled, error, parts}`: `mode` is
  "limp", "stagger" or "getting_up" (then `clip`, and `active` is false), `tone` the muscle tension; `parts` lists the body plan
  ({joint, joint_type, mass, radius, length}) even when it isn't limp

## combat

Health, guns and shooting (docs topic "combat").

- `combat.fire(name, target?) -> {fired, why?, hits = {{name, part?, pos, damage?, killed?}}}`: one shot from its
  `weapon` at a position or entity (a melee weapon swings; its hit comes later as a "damage" event)
- `combat.aim(name, target | nil)`: raise the gun toward it for a moment (call each frame to keep aiming)
- `combat.reload(name)`
- `combat.switch(name, which)`: change weapons: "next", "prev", a weapon it carries, or a slot number (from 1)
- `combat.give(name, type, ammo?) -> changed`: add a weapon to what it carries, or rounds to the one it has
- `combat.damage(name, amount, {by, cause, part, weapon, dir, impulse}?) -> killed`
- `combat.revive(name)`: back from the dead, full health, out of the ragdoll
- `combat.state(name) -> {health, max, armor, dead, hurt_ago?, hurt_by?, weapon?, mag, mag_size, ammo, melee?,
  swinging?, reloading, switching, aiming, aim?, model?, weapons, slot}`
- `combat.define(name, fields)`: add or change a weapon. `combat.weapon(name) -> fields`, `combat.weapons() -> {names}`

## camera and cutscene

Docs topic "cinematics" has the shot fields and the cutscene file format.
- `camera.shake(amount, seconds?, freq?)`: amount 0-1, default 0.4 s at 12 Hz
- `camera.shot(spec)`: hold the view on a shot `{pos, target | look_at | rot, fov, for, blend, track, roll, ease,
  shake}`; `camera.release(blend?)` gives it back to the game camera
- `camera.fade(to, seconds?, color?)`, `camera.letterbox(to, seconds?)`: 0-1 or true/false
- `camera.state()` / `cutscene.state() -> {mode, view = {pos, rot, fov}, fade, letterbox, shaking, subtitle?,
  cutscene?}`
- `cutscene.play(name, {start?})`: plays `cutscenes/<name>.json`; `cutscene.stop(skip?)`; `cutscene.list()`
- `cutscene.say(text, who?, seconds?)`: a subtitle

## character

- `character.control(name, {move = {x, z}, jump = bool, sprint = bool, yaw = degrees})`: what a non-player
  character does until changed. `move` is a world-space ground direction (length up to 1, scaled by its speed);
  `jump` happens once; `yaw` makes it face that way, otherwise it turns toward its movement.
- `character.state(name) -> {grounded, crouched, swimming, water, velocity, speed} | {vehicle, seat, speed, grounded} | nil`
  (the second while in a car): `water` is how deep the feet are
  under a water surface (m), `swimming` true at chest depth

```lua
-- an NPC that walks back and forth
local dir = 1
function update(dt)
    local p = world.get("guard").pos
    if p[1] > 5 then dir = -1 elseif p[1] < -5 then dir = 1 end
    character.control("guard", {move = {dir, 0}})
end
```

## net

Multiplayer sessions (docs topic "multiplayer").

- `net.host(port?)`: host (UDP, default 7788); `net.join(address, port?)`: join (returns at once; `on_net` reports);
  `net.leave()`
- `net.role() -> "offline" | "host" | "client"`; `net.player() -> name` of this copy's player character ("player",
  or "player_2"... on a client once it has arrived)
- `net.state() -> {role, player, peers = {{player, rtt}}, replicated, kb_in, kb_out, error?}`
- `function on_net(ev)`: `ev.event` = "joined" | "left" | "disconnected" | "error", with `player`, `reason` or
  `message`

## save

Saved games (docs topic "save"). The engine saves what moves, spawns and is destroyed; the script adds its own.

- `save.write(slot?, {label}?) -> {slot, file, bytes, entities, spawned, ms}`: slot defaults to "quick"; calls the
  global `on_save()` and stores the table it returns. Raises on a multiplayer client (only the host saves)
- `save.load(slot?)`: checks the file, then at the start of the next frame resets the game, applies the save and
  calls the global `on_load(data)`
- `save.list() -> {{slot, label, saved, game_time, bytes}}` (newest first), `save.delete(slot)`, `save.dir() -> path`

## ui

The player's UI: RML/RCSS documents in the project, filled from data models (docs topic "ui").

- `ui.model(name, {values..., functions...})`: make a data model before opening documents that use it
  (`data-model="name"`). Values: numbers, strings, booleans, lists, tables; functions answer `data-event-*`
- `ui.set(name, {key = value})` (only changed values redraw), `ui.get(name) -> table`
- `ui.open(path, {show = true, modal = false, input = modal}) -> id`: `modal` menus own the mouse and keyboard
  and the game's actions read 0; `input = false` HUDs let clicks through
- `ui.show(id, opts?)`, `ui.hide(id)`, `ui.close(id)`
- `ui.on(id, selector, event, fn)`: `fn(ev)` with `type, id, target, value, key, x, y, button`
- `ui.element(id, selector, {text, rml, class, style, attr, value, focus, click}?) -> {tag, id, text, value,
  visible, x, y, width, height} | nil`
- `ui.map() -> {x, z, size, pixels} | nil`: where the generated `#map` image lies in the world
- `ui.state() -> {documents, models, hover, focus, size, dp, ms, draws, vertices, modal}`

## audio

Sound, music and the mix (docs topic "audio"). Clips are project files (wav, flac, mp3, ogg) or generated "#names".

- `audio.play(clip, {pos | entity, volume, pitch, range, loop, bus, delay}?) -> id`: `pos` {x, y, z} or `entity`
  (a name it follows) places it in 3D; without either it is 2D. `range` m: silent beyond (default 40)
- `audio.set(id, {volume, pitch, range, pos})`, `audio.stop(id, fade?) -> bool` (fade in seconds, default 0.1)
- `audio.music(path | nil, {volume, fade, loop}?)`: streams on the music bus, cross-fading; nil fades it out
- `audio.bus(name, {volume, fade, parent}?) -> {volume, peak_db, parent}`: set a bus volume (with a fade), or make a
  bus. Built in: master, sfx, vehicles, footsteps, ambience, weather, music, ui
- `audio.settings({output = "hrtf" | "speakers", volume, doppler, reverb, occlusion, weather, footsteps, mute}?) ->
  settings`
- `audio.state() -> {device, listener, reverb, under_water, peak_db, buses, voices}`: `voices` are the 16 loudest,
  with distance, occlusion, doppler, rpm
- `audio.capture(seconds, path)`: records the master mix to a WAV (path relative to the project unless absolute);
  works while muted

## vehicle

Cars (docs topic "vehicles").

- `vehicle.state(name) -> {speed, rpm, gear, driver, passengers, ai, flooded, simplified} | nil`: a far traffic car
  (no physics vehicle) has `simplified = true`, `speed`, `driver` and `ai` only. Speed in m/s along the car
  (negative backing up), gear (-1 reverse, 0 neutral), `driver` the character in it, "traffic" for an AI car, or "".
  `passengers` lists the others in it. `ai` says what a traffic car is doing ("following traffic_4 (8 m ahead)",
  "waiting for traffic_3 to clear the junction", ...) or what a pursuing car is ("chasing player (94 m, by road)",
  "cutting in front of player (15 m)", "swerving around main_7 to chase player", "stuck: backing out", ...).
  `flooded` (0-1, only once water got in): a car in water floods and sinks; its engine dies past 0.3.
- `vehicle.drive(name, {throttle, steer, brake, handbrake})`: inputs held until changed. throttle -1..1 (negative
  reverses once stopped), steer -1..1 (positive right), brake 0..1, handbrake bool. Off the throttle a car brakes
  gently, and holds still once stopped. Traffic and the player's own car are driven every frame, so this is for
  other cars.
- `vehicle.enter(character, car?, seat?) -> ok, err`: sit in the car (or the nearest within 4.5 m). Seats 0-3: 0
  drives, 1 is beside it, 2 and 3 behind; without `seat`, the first free one (the player always drives). The
  character is hidden and rides along; for the player the controls drive it. Errors say which seat is taken.
- `vehicle.exit(character) -> ok, err`: get out on the seat's side (0 and 2 left, 1 and 3 right); when the driver
  gets out, the car stops chasing and parks.
- `vehicle.pursue(car, target | nil, {style?, speed?}) -> ok, err`: the car's driver (seat 0) chases `target` (an
  entity; one in a car means the car): by road when far or out of sight, straight at it within 45 m. `style`
  "ram" (default: drives into it), "block" (cuts in front of it), "follow" (12 m behind, matching its speed);
  `speed` top speed in m/s (default 24). `nil` stops the chase. Takes the car out of traffic.
- `vehicle.road_spot(center, min, max) -> {x, y, z}, yaw | nil`: a random point on a road lane between `min` and
  `max` m from `center`, with the lane's heading (for `rot = {0, yaw, 0}`): where to spawn a car.

## nav

Navigation on the navmesh (docs topic "ai"). Positions are `{x, y, z}`.

- `nav.move_to(name, pos, speed?)`: walk a character there along the navmesh (speed m/s, default 1.4), avoiding
  other characters. Errors if it has no `character` or is the player.
- `nav.stop(name)`: stop walking; the character is left to `character.control` again.
- `nav.state(name) -> {moving, arrived, stuck, goal, distance} | nil`
- `nav.random_point(center, radius, roads?) -> {x, y, z}`: a reachable point on the navmesh near center, off roads
  unless `roads` is true (anywhere on the terrain where no navmesh is built yet).
- `nav.path(from, to) -> {corner, ...} | nil`: the navmesh path's corners; nil when unreachable or not built.
- `nav.debug(on?) -> on`: show the navmesh as an overlay entity `navmesh_debug` (green ground, orange road).

## ai

Brains and actions are files (docs topic "ai"). These are for inspecting them and for action code.

- `ai.state(name) -> {brain, action, time, last, scores, vars, memory, error} | nil`: what an NPC's brain is doing.
- `ai.nearby(name, radius) -> {{name, dist, player, dead?}, ...}`: characters within radius of an entity, nearest
  first.
- `ai.player() -> name | nil`: the player character.
- `ai.noise(pos, radius, kind, by?)`: a noise NPCs within `radius` m hear (gunshots and deaths make their own:
  "gunshot", "death").
- `ai.heard(name, maxAge = 10) -> {{kind, pos, by?, age, dist}, ...}`: the noises it is within earshot of, newest
  first, not counting its own.
- `ai.routine(name) -> {activity, goal, inside, place?, home?, work?} | nil`: a routine population member's plan now
  (`npc:routine()`; docs topic "ai", "Daily routines").
- `ai.go_inside(name)`: a routine member at its building's door goes in (`npc:go_inside()`); errors say why not.

## engine

- `engine.time() -> game seconds (stops while paused)`
- `engine.dt() -> current step length`
- `engine.frame() -> frame number`
- `engine.pause(on?) -> paused`: pause or resume the game (game time, physics, `update`, AI stop; music, UI and
  `run` keep going). With no argument it just reports.
- `engine.quit()`: close the game (the window closes at the end of the frame)

## print

`print(...)` writes to the engine log (system "script") and to the `run` tool output.
