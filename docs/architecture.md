# Engine architecture (M9d)

## Frame loop (engine/app/engine.cpp)

SDL events → input controls (keys, mouse, gamepad) → file changes (hot reload) → MCP main-thread queue → terrain
(swap in a finished background rebuild with its road meshes, re-snap `ground` entities) → streaming (start cell
loads, apply loaded cells within the time budget, unload far cells, HLOD build phases and proxy visibility) →
building meshes (generate for new `building` props) → fly camera (free camera only) → `simulate(dt)` unless paused →
editor (when on: ImGui frame, panels, picking, gizmos, edits) → render (prepare: camera, cascades, cull/LOD/batch on
all cores, terrain patches; then draw unless minimized, with the editor UI on top).

`simulate(dt)` (engine.cpp) is one game step, shared by the real-time loop and the MCP `play` tool (which calls it
in fixed 1/60 s steps): input actions → gameplay (camera look, player character controls, or the player's car:
getting in and out, throttle/steer) → script `update(dt)`
→ population (spawn/remove pedestrians, `ai/population.cpp`) → AI brains (`ScriptHost::updateBrains`: the Luau
runtime in `script/ai_runtime.inc` steps each brain's action) → navigation (`ai/nav.cpp`: navmesh tiles streamed and
rebuilt, DetourCrowd steering written into character controls) → traffic (`vehicle/traffic.cpp`: spawn/remove AI
cars, lane graph from the roads, each driver's throttle/brake/steering) → flecs `progress` → water (`water/water.cpp`:
find water bodies, FFT waves for the 4 nearest on the job system) → physics (sync components to Jolt, fixed 60 Hz steps with characters and vehicles, buoyancy, write transforms
back, collect events) → events to the event log and `on_contact` → follow cameras (drivers ride their car) → wheel
poses (`vehicles::poseWheels`: Jolt wheel transforms into the car's `Animator` joints) → animation (`anim/animation.cpp`: sample and blend
clips for every `animation` prop on the job system, keep this and last frame's joint matrices) → environment clock and weather (`Environment::advance`: preset blending, wetness, lightning). `clock.time`
is game time: it stops while paused. After `simulate` (and while paused) the run loop calls `audio::update`: the
listener from the active camera, rays for its surroundings and occlusion, what the world plays (sound props, engines,
footsteps, splashes, weather), stream refills, then a non-blocking hand-off to the mixer on the audio thread.
A queued `save.load` runs at the start of the frame, before anything else (`Engine::loadGame`), and
`save::update` follows `simulate`. Inside `simulate`, `ragdoll::update` runs right after `animation::update`. Then `ui::update` runs RmlUi (data bindings the scripts set, layout, animations) and records the game UI's geometry
as a `UiFrame`; the renderer draws it after tonemapping, under the editor's ImGui. Input reaches the game UI first
while playing (`Engine::handleGameUiEvent`): a modal menu takes all of it and frees the mouse.

## Render frame (engine/render/renderer.cpp, `encode`)

atmosphere LUTs (only when haze or shaders change) → sky-view LUT → clouds (`render/weather.cpp`: cloud shadow
map, quarter-resolution march, accumulate) → sky panorama with clouds + mips → sky irradiance → probe GI (`render/gi.cpp`: ray tracing
scene and top-level acceleration structure, probe scheduling, trace rays, update irradiance/distance atlases) →
shadow atlas (4 cascades of 2048², sun or moon; cascades 3 and 4 alternate frames; objects, then terrain) → HDR pass at the internal resolution with sub-pixel (Halton)
jitter (instanced meshes, terrain, then sky; color, motion vectors, reflection surface + weight) → water
(`render/water.cpp`: copy the scene's colour and depth, then the surfaces into the same targets; refraction,
absorption, foam, reflection surface + weight) → reflections
(`render/reflections.cpp`: half-resolution rays, resolve + accumulate, add to the HDR image) → under water (camera
below a surface: the view through the water) → volumetric fog
(half-resolution march, resolve + accumulate, blended over the HDR image) → rain streaks → temporal upscale to the window size (TAAU in post.slang, or
MetalFX) → luminance + mips → exposure (1×1, adapts over time) → bloom down/up → AgX tonemap to the window →
editor UI (Dear ImGui draw lists, `render/ui_draw.cpp`, `shaders/ui.slang`; window only, never in `look`).
History resets when the camera jumps (more than 4 m or 37° in a frame). `look` renders off-screen with its own
targets: 12 frames with temporal upscaling (2 without), so captures are converged and show no adaptation lag.

## Modules

- core: log (ring buffer with sequence numbers), jobs (worker pool, parallelFor), file watcher, main-thread queue,
  math (right-handed Y-up, column-major, reverse-Z)
- rhi: `rhi::Device` / `rhi::CommandList`. Integer handles; buffers, textures with mips, samplers, depth, indexed
  draws; `setData` for transient data; ray tracing acceleration structures (`createBlas`, `buildTlas`,
  `setAccel`) where `DeviceInfo::rayTracing`. Metal backend in rhi/metal (the only Objective-C++)
- assets: importers (glTF via fastgltf, FBX/OBJ via ufbx), primitives, meshoptimizer processing + LODs, image
  decoding (stb) on the job system, GPU upload. Model loads are synchronous (models are small; cells stream)
- input: platform-free action mapping. The app layer feeds raw controls by name ("key:w", "pad:leftx"); games
  read actions; `play` injects action values
- physics: Jolt (static/dynamic/kinematic bodies, shapes from primitives or model geometry, CharacterVirtual
  controllers, raycasts, contact events). The only file that includes Jolt headers is physics.cpp
- game: built-in glue: player characters from input, third/first person camera rig
- anim: skeletal animation (docs topic "animation"). Skins and clips come from glTF (`SkinData` on the model);
  the `Animator` component holds the playing state and joint matrices; the renderer gathers them into one buffer
  per frame and `mesh.slang` skins in the vertex shader (scene and shadow passes)
- ai: navigation and population (docs topic "ai"). `nav.cpp` builds a tiled Recast navmesh around the camera from
  physics' static collision (`Physics::collectStatic`; changes come from `takeStaticChanges`), builds tiles on the
  job system, and runs a DetourCrowd whose velocities become `CharacterControl`s (the player is an agent too).
  Recast/Detour headers are included only in `nav.cpp`. Brains are Luau: `script/ai_runtime.inc` loads
  `ai/brains/*.luau` and `ai/actions/*.luau` and scores actions; `population.cpp` spawns brained characters.
- vehicle: cars beyond the physics (docs topic "vehicles"). `vehicles.cpp` poses wheels from Jolt's
  `VehicleConstraint` (through `Physics::vehicle`) into an `Animator`, so GPU skinning and ray-traced posing show
  them, and seats characters (`Driving` + `Hidden`). `traffic.cpp` builds a lane graph from `world.roads`, spawns
  `traffic` cars and drives them with `Physics::drive`. The Jolt vehicle itself (chassis, wheels, gearbox, tire
  grip) is in `physics.cpp`.
- render: Renderer (forward PBR in HDR, sky, shadows, post), shadows (cascade fitting), gi (probe GI, docs topic
  "lighting"), reflections, weather (clouds and their noise, volumetric fog, rain), water (surfaces, under water;
  caustics are in mesh.slang via water_common.slang), ShaderCompiler (slangc)
- anim/ragdoll: characters going limp (docs topic "ragdoll"). Body plans come from the skeleton and the vertices
  each joint carries (collected at model import); physics builds Jolt ragdolls from them. Triggers: the `Struck`
  physics event (a moving body coming at a character controller), falls, scripts. `ragdoll::update` runs after
  `animation::update`: it drives the joint motors (muscle tone, the stagger's balance), writes the skin matrices of
  limp characters from their bodies, and gets them up, playing a get-up clip through `Animator::override` while the
  `GettingUp` tag holds the character controller still.
- combat: health, weapons and shooting (docs topic "combat"). `combat::fire` casts hitscan rays (physics raycast, then
  `ragdoll::hitTest` against the bone capsules of an animated character), applies damage with body-part multipliers,
  staggers and kills (a `Dead` ragdoll via `ragdoll::start`/`kill`), and makes effects (short-lived unnamed primitive
  entities), sounds and AI noises (`ai/senses`). `combat::update` runs after `ragdoll::update`: timers, reloads,
  regen, the aim layer's targets on the `Animator`, the gun models it creates, effects and pickups. Then
  `attach::update` (anim/attach) poses everything with an `attach` prop from its target's skin matrices. Events
  go to `on_combat`. Who is hostile, crimes, police and missions are project Luau (projects/openworld; docs/missions.md).
- game/director: the view beyond the rig and cutscenes (docs topic "cinematics"). `director::update` runs after
  the script's `update` (cutscene time, events, the player's scripted walks; actors get the `Directed` tag, which
  pauses their brains); `director::updateView` runs after `Gameplay::updateCameras`: it evaluates the shot (spline
  paths, look-at, blends), blends to and from the game camera, adds shake, writes the active camera's Transform and
  `World::viewFov`, flags `World::cameraCut` for the renderer's temporal effects, and feeds `ui::overlay`
  (letterbox, fade, subtitles, hiding the HUD; `data/ui/cinematic.rml`). Cutscenes are JSON files read at play time.
- ai/senses: noises with a position, radius, kind and maker, kept 60 s; brains read them with `npc:heard`.
- save: saved games (docs topic "save"). `save::write` snapshots what play changed (clock, environment, movable
  scene/cell entities, script-spawned entities, drivers, destroyed entities, the script's `on_save` table) to a JSON
  file in the user's data folder. `Engine::loadGame` resets the game, then `save::apply` replays the snapshot, and
  `save::update` finishes what needs bodies or streamed-in cells.
- ui: the player's UI on RmlUi (docs topic "ui"): one context the window's size, project RML/RCSS documents with
  `data/ui/base.rcss` linked first, JSON data models bound through three generic variable definitions, events to
  Luau callbacks, the `#map` image (`map.cpp`). Records geometry into a `UiFrame` (`render/ui_frame.h`); the
  renderer owns textures and the draw (`render/game_ui_draw.cpp`). Only engine/ui includes RmlUi.
- audio: miniaudio device and our own mixer (buses, 512-frame blocks on the audio thread), Steam Audio per 3D voice
  (direct effect: air absorption, occlusion, transmission; HRTF or panning) and one parametric listener reverb;
  generated clips and the engine synth (`synth.cpp`). The main thread decides everything and hands it over with a
  try-lock once a frame. Only engine/audio includes miniaudio or Steam Audio (docs topic "audio").
- water: the `water` prop's simulation (docs topic "water"): JONSWAP spectrum, 3 FFT cascades of 64² per body on the
  CPU, `water::surface(x, z)` for physics, scripts and the renderer, extents for the navmesh. Platform-free.
- world: flecs components (`Transform`, `Primitive`, `ModelRef`, `Material`, `Camera`, `Grounded`, `CellOwned`,
  `Animator`),
  `props` (the single text format for entities, terrain and streaming sections), `scene` (incremental scene-file
  reload), `streaming` (cells: async file loads and scatter placement, budgeted apply)
- terrain: `TerrainDesc` → `TerrainData` (noise or heightmap, flats, roads carved in, road mask, min/max quadtree),
  built on the job system in a background task; the renderer draws it with CDLOD and physics makes Jolt heightfield
  tiles. `roads.cpp`: spline sampling, height profiles, carving, ribbon meshes
- generated models: `Assets::setGenerated` registers meshes under `#` names (`#road/…`, `#bld/<hash>`,
  `#hlod/<cx>_<cz>`). `Assets::prepare` (CPU, any thread) + `setGenerated(prepared)` (GPU buffers, main thread)
  keep heavy work off the main thread. `assets/building.cpp` turns a `building` prop into a mesh
- script: Luau VM and bindings (props pass through JSON), time budgets
- agent: MCP server (HTTP, 127.0.0.1) and tools (tools.cpp; world_tools.cpp has `query`/`edit` with undo/redo,
  also called directly by the editor through `applyEdit`; play_tool.cpp has `play`)
- editor: the in-engine editor (Tab). `editor.cpp` panels (toolbar, outliner, properties, status bar), shortcuts
  and the commits that turn actions into `edit` ops; `viewport.cpp` camera rays, picking (bounds then triangles),
  terrain hits, gizmos, road handles and overlays. Uses only the ImGui API, the world and edit ops: platform-free
- app: engine loop, SDL input translation (keys, mouse capture, gamepads), fly camera (hold right mouse button:
  look, WASD/QE move, Shift faster, scroll for speed), Dear ImGui context and its SDL3 input backend, Tab toggle

## Threads

Main thread owns the world, renderer, assets and VM. Terrain builds, cell loads and HLOD phases run as
`std::async` tasks that touch no world state (HLOD gathering parses cell files into a scratch `World` of its own); their results are applied on the main thread. The MCP server runs on HTTP threads and reaches engine state
only through `MainQueue::call` with a 10 s timeout (30 s for `play`). Jobs run on `hardware_concurrency - 1`
workers; Jolt has its own pool of the same size, used only during physics steps.
