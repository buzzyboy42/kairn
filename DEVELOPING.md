# Developing Kairn

A guide for people working on the engine: how it is put together, the rules it follows, and step-by-step recipes for
the common kinds of change. The per-system reference is in [docs/](docs/) (the same pages Claude reads through the
MCP `docs` tool), what changed when is in [CHANGELOG.md](CHANGELOG.md), and where it is going is in
[PLAN.md](PLAN.md).

## The idea

Kairn is a realistic 3D engine meant to be built *with* an AI. That shapes three decisions:

1. **Files are the source of truth.** Scenes (`world/scene.json`), scripts (`.luau`), shaders (`.slang`) and assets
   are plain files that hot-reload. A human in an editor and Claude through MCP change the same files.
2. **One text format for entities.** "Props" (`pos`, `model`, `body`, ...) are parsed in exactly one place,
   `engine/world/props.cpp`. Scene files, Luau and the MCP tools all go through it, so they accept the same fields and
   give the same errors.
3. **A small, terse MCP surface.** Eight tools: `status`, `look`, `query`, `edit`, `play`, `logs`, `run`, `docs`.
   New features become parameters on existing tools whenever possible.

## Build and run

Requirements: macOS on Apple silicon, Xcode command line tools, Python 3. No Homebrew needed.

```bash
tools/bootstrap.sh   # once: CMake/Ninja into .tools/venv, pinned dependencies into third_party/
tools/build.sh       # configure + build → build/kairn
tools/run.sh         # run the sandbox project; MCP on http://127.0.0.1:7777/mcp
```

`tools/run.sh path/to/project` runs another project. `tools/mcp_call.py <tool> '<json args>'` calls an MCP
tool from the shell (add `--image out.jpg` for `look`), which is handy for scripted checks. A second copy of the
engine needs its own MCP port: `tools/run.sh projects/openworld --port 7778 --join 127.0.0.1`, then
`tools/mcp_call.py --port 7778 ...` (see [docs/multiplayer.md](docs/multiplayer.md)).

Sandbox controls: click the window to capture the mouse (Esc releases), WASD, mouse, Space, Shift, V (first/third
person), F1 (free fly camera: hold right mouse to look), Tab (the editor; see [docs/editor.md](docs/editor.md)).
`--editor` starts in the editor.

## Layout

| Folder | What lives there |
|---|---|
| `engine/core` | logging (ring buffer the MCP tools read), job system, file watcher, main-thread queue, math, cooked-file helpers (`cook.h`: hash, file stamps, binary writer/reader) |
| `engine/rhi` | graphics API abstraction; `rhi/metal` is the only Metal/Objective-C++ code; `rhi/d3d12` is Direct3D 12 on Windows (M8) |
| `engine/platform` | OS calls with macOS and Windows versions (`os.h`) |
| `engine/render` | renderer (sky, shadows, PBR, TAAU, post), probe GI (`gi.cpp`, `gi.h`), reflections (`reflections.cpp`), weather passes (`weather.cpp`: clouds, volumetric fog, rain) and cloud noise (`cloud_noise.cpp`), water surfaces and the under-water view (`water.cpp`), Slang compiler wrapper, Dear ImGui drawing (`ui_draw.cpp`) |
| `engine/assets` | model import (glTF, FBX, OBJ), primitives, LODs, textures (mips and BC compression in `textures.cpp`), cooked model files (`readCooked`/`writeCooked`), collision geometry; generated models (`setGenerated`); building meshes (`building.cpp`) |
| `engine/ai` | navigation (Recast navmesh tiles, DetourCrowd steering, `nav.cpp`), the ambient population (`population.cpp`) and hearing (`senses.cpp`: noises NPCs hear); the brain runtime is Luau in `engine/script/ai_runtime.inc` |
| `engine/combat` | health and damage, weapon definitions, hitscan shots with body parts, deaths, dropped guns, shot effects and noises (`combat.cpp`) |
| `engine/vehicle` | cars beyond the physics: wheel posing, seats, getting in and out (`vehicles.cpp`); AI traffic, its lane graph, road routes and drivers (`traffic.cpp`); pursuit drivers (`pursuit.cpp`). The Jolt vehicle itself is in `physics.cpp` |
| `engine/net` | multiplayer sessions on ENet (`net.cpp`, the only file that includes it): hosting and joining, spawns, ownership, state packets and interpolation, seats, damage forwarding |
| `engine/save` | saved games: snapshot what play changed to JSON, load by reset + apply (`save.cpp`); `Engine::loadGame` |
| `engine/ui` | the player's UI: RmlUi documents, data models, events, input routing (`ui.cpp`), the `#map` image (`map.cpp`); drawn by `render/game_ui_draw.cpp` + `shaders/game_ui.slang` |
| `engine/audio` | sound: the mixer and buses on miniaudio, Steam Audio 3D sound (HRTF, occlusion, reverb), the `sound` prop, music streams, and what the world plays by itself: engines, footsteps, impacts, splashes, weather (`audio.cpp`); generated clips and the engine synth (`synth.cpp`) |
| `engine/water` | the `water` prop's simulation: FFT wave cascades on the CPU, `water::surface` for physics and scripts, extents for the navmesh (`water.cpp`) |
| `engine/anim` | skeletal animation: clip sampling, cross-fades, locomotion blending, joint matrices for GPU skinning (`animation.cpp`, pose helpers in `pose.h`); animation graphs: state machines, blend spaces, masked and additive layers, root motion (`graph.cpp`); IK: feet on the ground, weapon placement and support hands, look-at (`ik.cpp`); ragdolls: body plans, triggers, muscles and staggering, posing from physics, getting up with clips (`ragdoll.cpp`); the `attach` prop (`attach.cpp`: entities riding on another's joints) |
| `engine/world` | flecs world, components, props, scene files, cell streaming and HLOD proxies (`streaming.cpp`) |
| `engine/terrain` | heightfield generation (noise, heightmap, flat areas), roads carved into it (`roads.cpp`), the LOD quadtree data |
| `engine/physics` | Jolt bodies, character controllers, wheeled vehicles, raycasts; only `physics.cpp` includes Jolt |
| `engine/input` | action mapping (platform-free) |
| `engine/game` | player control (on foot or driving) and the camera rig (`gameplay.cpp`); the director: camera shots, shake, fades, cutscene playback (`director.cpp`) |
| `engine/script` | Luau VM and the `world`/`render`/`input`/`physics`/`character`/`anim`/`vehicle`/`water`/`audio`/`ui`/`save`/`ragdoll`/`combat`/`camera`/`cutscene`/`nav`/`ai`/`net`/`engine` libraries, and `require` for project files |
| `engine/agent` | MCP server and tools |
| `engine/editor` | the in-engine editor: panels and commits (`editor.cpp`), picking, gizmos and overlays (`viewport.cpp`) |
| `engine/app` | main loop, SDL window/input, fly camera, ImGui context + SDL3 input backend |
| `shaders/` | Slang sources (hot-reloaded) |
| `data/` | runtime files the engine ships: `ui/base.rcss` (default UI styles), `fonts/` (Lato, OFL) |
| `docs/` | per-system reference, also served to Claude |
| `projects/sandbox` | the sample project; test assets come from `tools/blender/make_test_assets.py` |
| `site/` | the public website and docs at buzzcloud.win/kairn (`landing/index.html`, `brand/`); `site/deploy.sh` publishes it |
| `projects/openworld` | the open-world test project: 2 km terrain, scatter, roads, a town in cell files |
| `third_party/` | pinned dependencies (fetched by bootstrap, not committed) |

## How a frame runs

The main thread owns everything. Each frame: SDL events become input controls, changed files hot-reload, queued MCP
requests run, a finished terrain rebuild (with its road meshes) is swapped in, streaming applies loaded cells and
HLOD proxies within its time budget, new `building` props get their meshes, then `Engine::simulate(dt)` advances the game one step (network receive and remote placement → input → gameplay → script `update` → cutscene events → population → AI brains → navigation → traffic → ECS →
water waves → physics → physics events (contacts, strikes that knock characters over) → cameras (the rig, then the director: shots, blends, shake) → wheel poses →
animation → ragdolls → combat (timers, aim layer, gun models, effects, pickups) → attachments → time of day and
weather → network send), audio decides what plays
and hands it to the mixer, the game UI lays out and records its geometry, the editor builds its UI when it is on, and the renderer draws (the editor's
ImGui draw lists last, on the display image). The MCP `play` tool calls the same `simulate` in fixed
1/60 s steps, which is why its runs are repeatable. Details: [docs/architecture.md](docs/architecture.md).

## Rules

- **Errors say where, what and how to fix**: `world/scene.json: entity 'crate': unknown prop 'colour' (valid: ...)`.
- **The MCP thread never blocks the main thread** without a timeout; tool bodies that touch engine state run through
  `mainQueue.call(..., timeout)`.
- **No platform code outside `rhi/<backend>`, `platform` and `app`.** `engine/platform/os.h` holds the few OS calls
  (process id, running slangc, UTC time) with macOS and Windows versions. Windows builds on GitHub Actions on every
  push (`.github/workflows/windows.yml`, clang-cl + Ninja), start the sandbox on WARP (a run with the Direct3D
  debug layer, which must log no errors, and a run that takes a screenshot) and build the Windows zip. Shaders reach
  Direct3D 12 as Slang's HLSL, renumbered to the Metal slots by `prepareHlsl` in `render/shader_compiler.cpp`, then
  compiled by DXC (HLSL 2018) in `rhi/d3d12/d3d12_device.cpp`.
- **Units**: meters, kilograms, seconds, degrees in text formats, photometric light units (lux, cd/m²).
- **Coordinates**: right-handed, +Y up, cameras and characters face -Z. Matrices are column-major. Depth is
  reverse-Z.
- **Docs in the same change**: a new prop goes in `docs/scene.md`, a new script function in `docs/scripting.md`, a
  new MCP parameter in `docs/mcp.md`; each milestone adds a `CHANGELOG.md` entry.

## Recipes

### Add an entity prop (a new component)

1. Add the component struct to `engine/world/world.h` and register it in `World::World()`.
2. Parse it in `applyProps` (`engine/world/props.cpp`): stage it, validate everything, then commit. Remove it in
   `resetProps`, and write it back in `getProps` (round-trip: `get` output must be valid `set` input).
3. Use it from a system (renderer, physics, gameplay) by iterating the ECS.
4. Add it to the field order in `canonicalOrder` (`engine/agent/world_tools.cpp`) so `edit` writes it in a natural
   place.
5. Document it in `docs/scene.md` (and the system's own doc page).

`ground` is a small example of all five steps: the `Grounded` component, its staging in `applyProps`, the re-snap in
`World::snapAllToGround`, its place after `pos` in `canonicalOrder`, and its line in `docs/scene.md`.

### Add a scene section (like `terrain` or `streaming`)

Parse and print it in `props.cpp` (`applyTerrain` / `getTerrain` are the model), apply it in `Scene::reload`
(`engine/world/scene.cpp`, which only re-applies a section whose JSON changed), and validate it in the `edit` tool
(`engine/agent/world_tools.cpp`, the `sections` set) so `{"op": "<name>"}` works. Document it in `docs/scene.md`
or its own page.

### Generate a mesh at runtime (like roads, buildings, HLOD)

Build a `ModelData` (parts with vertices and indices, materials) and register it with
`assets.setGenerated("#kind/name", std::move(data))`; entities then use it through an ordinary `ModelRef` with that
name. Names start with `#` so they never clash with files, and `dropGenerated("#kind/")` removes a family. For big
meshes, do the CPU work on a worker with `Assets::prepare(std::move(data))` (LODs, bounds, packing) and call
`setGenerated(name, prepared)` on the main thread, which only creates GPU buffers. A procedural look goes through
`MaterialData::shading` and `proceduralMaterial()` in `shaders/mesh.slang` (see docs/shaders.md); add a new mode
number rather than a new pipeline. `assets/building.cpp` is the smallest complete example, with a hash so identical
buildings share one mesh.

### Work on open-world performance

Use `projects/openworld`. `look {"width": 1920, "height": 1080, "profile": true}` gives GPU time per pass and
draw counts. `status` gives CPU, render prep and hitches. To test streaming, move the camera from Luau every frame
(set `camera.follow` to "" first) and watch `status` for hitches and the streaming line's worst apply time.
For HLOD, toggle `streaming.hlod` with `edit` (then `undo`) and compare `look` GPU times at the same camera,
several times in alternation: Apple GPUs change clock speed, so one sample of each proves nothing. If even
`projects/sandbox` drops frames, the machine is throttling; measure later.

### Add a Luau function

Write the C function in `engine/script/script.cpp`, add it to the library's `luaL_Reg` table, validate arguments
with clear messages (`luaL_error(L, "move must be {x, z}")`), and add a line to `docs/scripting.md`.

### Add something to the editor

The editor must never write files itself: turn the action into `edit` ops and call `Editor::commit` (which calls
`applyEdit` in `engine/agent/world_tools.cpp`), so it gets validation, undo/redo shared with MCP, and the same file
format. For a live preview while a widget or gizmo is dragged, change the component (or `applyProps`) directly and
commit once when it is released; if the commit fails, `Editor::restore` puts the props back. New panels go in
`editor.cpp`, viewport interaction in `viewport.cpp`. Document it in `docs/editor.md`.

To test the UI by hand-driving it, note that the window must get real mouse events: SDL reads the global cursor
position, so synthetic clicks sent to a background window land where the real cursor is. Click-through is on
(`SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH`), so the first click into an inactive window already acts.

### Add an MCP capability

First try a parameter on an existing tool. If it really is a new tool, register it in `registerTools`
(`engine/agent/tools.cpp`) with a one-sentence description, keep the output terse (tables and one-line summaries,
no JSON dumps unless asked), and document it in `docs/mcp.md`.

### Change or add a shader pass

Edit `shaders/*.slang`; the running engine recompiles and swaps pipelines (a compile error keeps the old ones and
shows in `status`). Binding slots follow declaration order per resource type, including `#include`d globals; see
[docs/shaders.md](docs/shaders.md). Anything drawn in the scene pass must also write motion vectors: motion blur
uses them as well as TAA.

Post effects on the upscaled image go in `Renderer::lensPasses` (`engine/render/lens.cpp`, `shaders/lens.slang`)
or after it. Each pass is a `pass(kPipe, target, {{slot, texture}})` with one `LensConstants`. Its pipeline is
listed in `loadShaders` in the same order as the `LensPipe` enum, and its targets are made in `createLensTargets`
and freed in `destroyTargets`. Low-resolution work shares `dofHalf` / `dofBlur` (at most 540 rows). Check the cost
with `look {"profile": true}` at 1920x1080: put a temporary `cmd->mark(name)` after each pass to split it.

### Work on lighting and GI

Probe GI is described for users in [docs/lighting.md](docs/lighting.md). In the code:

- **RHI.** Ray tracing is optional: check `device.info().rayTracing`. `createBlas` builds a bottom-level structure
  from positions and 32-bit indices; `CommandList::buildTlas` (between passes) builds a top-level one from
  `TlasInstance`s (row-major 3×4 transform, BLAS, user id), and `setAccel` binds it for fragment shaders, which
  trace with Slang `RayQuery`. The Metal backend keeps three copies of each top-level structure so a frame in
  flight never sees it rebuilt.
- **Scene (`giScene`).** Each model gets a BLAS from its collision/proxy geometry and one record per triangle
  (normal + albedo) in a shared buffer; the terrain is a decimated grid with user id 0, shaded with the same
  `terrainLayers()` as the terrain pass. Instances come from the render plan (`FramePlan::giCands`), and the
  top-level structure is rebuilt only when their hash changes.
- **Probes (`giSchedule`, `giUpdate`).** Storage is toroidal, so moving the camera only resets probes that came
  into range. Each frame picks probes (new ones first, the rest round-robin with a per-cascade share), traces
  their rays into a 64 × N texture, then draws one quad per probe over its atlas tile: the irradiance pass writes
  alpha = usable, the distance pass mean and mean-squared distance. Hysteresis is the constant blend factor
  (`setBlendColor`); probes on their first update are drawn first with factor 1.
- **Sampling.** `giIrradiance()` in `shaders/gi_common.slang` is called from `shadeSurface`. It is the costliest
  part of GI (it runs for every pixel), so keep it lean; the Chebyshev visibility test runs only in cascade 0.
- **Reflections** (`reflections.cpp`). The scene pass marks smooth pixels and writes their surface and weight
  (extra render targets; the RHI supports four). `reflectMode()` decides each frame, after GI, whether rays go
  through the GI scene (`giBindTrace` binds it for any tracer) or march the depth buffer. Trace at half
  resolution, resolve (filter + accumulate, history per `Targets`) and composite (additive) run before the
  upscaler. The fade range is `kReflFadeStart`/`kReflFadeEnd` in renderer.h.
- **Checking.** Compare `look {"view": "gi"}` and `look` with `gi = "off"` at the same camera; build test cases
  (a roof, a red wall) with `edit {"live": true, ...}` so nothing is saved. Measure cost with
  `look {"profile": true}` (passes `gi scene`, `gi trace`, `gi irradiance`, `gi distance`, and the `scene` pass
  difference for sampling), several times in alternation. For reflections, place a mirror with
  `edit {"live": true}` (a thin cube, `roughness` 0.03, `metallic` 1) and compare `reflections` = `hardware`,
  `screen` and `off`.
- **Weather.** The state (preset targets, blending, wetness, lightning) is `Environment` in `world.h` /
  `world.cpp`, parsed in `props.cpp` like every env field. The renderer turns it into frame constants in
  `weatherConstants()` (weather.cpp) and runs `cloudPasses` (before the panorama: it needs their noise and the
  shadow map), `fogPasses` and `rainPass` (after reflections). To add a preset, add a row to
  `applyWeatherPreset` and the list in docs/scene.md. Passes that include `clouds_common.slang` need
  `bindCloudNoise()` (textures 6-7, sampler 2). The cloud shadow map is texture 16 in `mesh.slang` and is bound
  for GI hits by `giBindTrace`; any new tracer that shades the sun should multiply by `cloudShadowAt()`.
  Temporal passes keep their history in `Targets` and reset on camera cuts, like reflections.
- **Checking weather.** `render.env({weather = "storm", weather_transition = 0, wetness = 1})` jumps straight to a
  state; `render.settings({clouds = "off"})` (or `volumetricFog`, `rain`) gives the before/after. Sun shafts show
  with the sun low and fog thick at the camera's height (`fog_height` is from sea level). For cost, count frames
  in the window (`status`) as well as `look {"profile": true}`: captures run at a different size.

### Add a dependency

Add a pinned `name|repo|tag` line to `tools/bootstrap.sh`, wire it into `CMakeLists.txt` with its tests and extras
turned off, and keep its headers out of engine headers where practical (like Jolt in `physics.cpp`). Prebuilt
libraries go in the same script (see Slang and Steam Audio): download, keep only what the platform needs.

### Add or tune sound

Sound props parse in `engine/world/props.cpp` (`parseSound`). Everything else is `engine/audio/audio.cpp`: what
the world plays each frame (`syncProps`, `syncEngines`, `syncSteps`, `syncSplashes`, `syncWeather`, `contact`), how a
voice is placed (`voiceParams`: distance, direction, air, doppler, occlusion rays), the surroundings estimate for
reverb (`probeSurroundings`), and the mixer (`renderBlock`, on the audio thread). Generated clips and the engine
synth are recipes in `engine/audio/synth.cpp`. The audio thread only mixes; it reads what `sync()` hands it under a
try-lock, so the main thread never waits for it. Test silently: mute, `audio.capture` a WAV, and analyse it
(direction, band energy, decay, periodicity); details in [docs/audio.md](docs/audio.md).

### Add or change game UI features

Everything RmlUi-specific is in `engine/ui/ui.cpp`: the render interface (geometry into `UiFrame`, textures through
`Renderer::createUiTexture`, gradients, clip masks as rectangles), the system interface (paths: `/` is the project,
`kairn:` is `data/ui/`), data models (`ScalarDef`/`ListDef`/`TableDef` over JSON), documents and listeners, and
the input functions the app calls. A new Luau call goes in `engine/script/script.cpp` (`kUi`) and in
docs/scripting.md; default styles for elements go in `data/ui/base.rcss` (hot-reloaded). A new generated image like
`#map` is a branch in `RenderIf::LoadTexture`. Check with `look` (it draws the UI) and drive menus with
`ui.element(..., {click = true})`; details in [docs/ui.md](docs/ui.md).

### Change how ragdolls behave

Body plans are built in `buildPlan` (`engine/anim/ragdoll.cpp`): which joints get bodies, the capsule fit, and the
joint limits by joint name (`classify`). Jolt specifics (shapes, motion quality, damping, collision filtering) are
in `Physics::Impl::buildRagdoll` in `engine/physics/physics.cpp`, along with joint friction and each joint's muscle
strength (`maxTorque`, from what hangs below it); `Physics::ragdollDrive` sets the motor targets. Triggers are
`onPhysicsEvent` (strikes, and whether a hit is a stagger) and the fall check at the top of `ragdoll::update`.
Muscle tone over time, the stagger's balance controller and the recover / get-up / swim decisions are in the
per-ragdoll loop of `ragdoll::update` (constants `kLimpTone`, `kToneFade`, `kStaggerTime`, `kBalance`); the get-up
clip is chosen in `ragdoll::stop` and plays through `Animator::override`. Ragdoll buoyancy is at the end of
`Physics::Impl::stepWater`. The mannequin's `getup_back`, `getup_front` and `brace` clips are keyed in
`tools/blender/make_test_assets.py` (`key_clip`). Check with `ragdoll.state(name)` (mode, tone, parts) and a
frame-by-frame `look` (docs/ragdoll.md).

### Add or tune weapons and combat

A weapon is data: `combat.define(name, fields)` from the project's main script (docs/combat.md lists the fields), or
a built-in in `builtins()` at the top of `engine/combat/combat.cpp`. The shot (spread, the hit loop through bone gaps,
falloff), damage (armor, body-part multipliers in `partMultiplier`, stagger thresholds) and deaths are `fire`,
`damage` and `die` in that file; `update` runs the per-frame side (reloads, regen, the aim layer's targets, the gun
models and magazines it makes with `attach` props, the recoil spring, weapon switches, melee blows landing,
effects, pickups). Carried weapons are `Armed::carried` (world.h) with the one in the hands at `slot`: `ring()` and
`select()` in combat.cpp turn them into one ordered list and back. Melee is the same weapon data with `melee` set:
`fire` starts a swing and `update` lands the blow at `hit_at`. A reload's timing is
`magPhase` there and the support hand's path to match is in `engine/anim/ik.cpp` (with the gun's reload position and
the recoil kick); change both together. Bone hits come from `ragdoll::hitTest`, the aim pose from
`upperLayer` in `engine/anim/animation.cpp`, the player's controls and shoulder camera from `engine/game/gameplay.cpp`.
Who fights whom, crimes, police and missions are project Luau (openworld: `ai/actions/fight.luau`,
`scripts/wanted.luau`, `scripts/mission.luau`). Models: barrel along -Z, grip at the origin
(`tools/blender/make_test_assets.py` makes pistol.glb, rifle.glb and bat.glb, and the guard, punch and swing clips). Test muted with `combat.fire` in `run` and a
side `look`; `combat.state(name).model` shows whether the gun found its hand.

### Make a cutscene, or change what the camera can do

A cutscene is a project file, `cutscenes/<name>.json` (shots and timed events; docs/cinematics.md), started with
`cutscene.play(name)`; the next part of the game goes in `on_cutscene`. Write it, storyboard the camera with
`look {"cutscene": {"name": ..., "at": [...]}}`, then play it and step through with `play` + `look`. The engine
side is `engine/game/director.cpp`: `parseShot` / `parseEvent` (file fields, with the valid ones listed in errors),
`evalShot` (paths, look-at, fov, focus and aperture), `fire` (what each event does), `updateView` (blends, shake, writing the camera)
and `end` (skips, clean-up, turning the rig). New event kinds go in `kEventKinds` and `fire`. The bars, fade and
subtitle are `data/ui/cinematic.rml`, set by `ui::overlay` in `engine/ui/ui.cpp`.

### Add or change a mission

Missions are project Luau (docs/missions.md). openworld's framework is `scripts/mission.luau`: it holds start
markers, the intro, steps, checkpoints, fail, retry and pass, and main.luau calls it every frame and reads its
objective and target for the HUD. A new mission is a table in `scripts/missions/<id>.luau`, added with `M.add`
at the end of mission.luau. Spawn through `m:spawn` so the entities are cleaned up. In every checkpoint step's
`enter`, handle `m.retry` by respawning whatever the steps before it set up. Test from `run` with
`game.mission.start(id)` and `cutscene.stop()`, then fail it and retry. Write the intro last and storyboard it with
`look {"cutscene": ...}`. Saving a mission file reloads the scripts and drops the running mission.

### Cook something new, or change what is cooked

Cooked data is described in docs/shipping.md: files in `build/cooked` built from sources once and reloaded until
the source changes.
- **Changing a cooked thing.** Bump its version: `kCookVersion` in assets.cpp for model processing or texture
  building, `kNoiseVersion` in terrain.cpp for the generator. Otherwise old cooked files keep loading.
- **Cooking a new kind of data.** Give it a key, either a content hash (`cook::hash`, like shaders and terrain) or
  source stamps checked with `cook::unchanged` (like models). Write it with `cook::Writer` and `cook::writeFile`,
  which is atomic. Read it with `cook::Reader` and check `ok` once at the end. Respect `cook::enabled()`
  (`--no-cook`). Add it to `Engine::cookAll` so `tools/cook.sh` builds it.
- **Texture streaming** is `engine/assets/texture_stream.cpp`. Demand comes from the renderer's draw loop
  (`texDemand`, screen pixels per UV unit from `MeshPart::uvMeters`). The streamer runs once a frame after rendering
  (`Engine` main loop) and swaps textures with `Device::swapTextures`, so material handles never change. Test it with
  `render.textures()`, a capture camera close to a textured model, and `render.settings({textureBudget = 1})`.
- **Testing.** Run `tools/cook.sh <project>` twice; the second run should say everything was already cooked. Start
  the engine and read the log's `(cooked)` lines and timings. Change a source and check that only it is rebuilt.

### Package a game, or change what a package holds

`tools/package.sh` assembles the .app (docs/shipping.md). Shipping mode is `Engine::shipping_`: set in
`Engine::init` when `SDL_GetBasePath()` holds `game.json`. It points `engineRoot`, `projectDir` and the cook folder
into Resources, and turns off the MCP server, editor keys and file watcher. Anything new that reads from the source
tree (`KAIRN_ROOT`, `engineRoot / "..."`) must also work from Resources, or be skipped in shipping mode. Anything
that writes must write to the user's folder (`SDL_GetPrefPath`), never the bundle. Test a package as a user would
get it: copy it out of the repo and run `Contents/MacOS/<name>` under `sandbox-exec` with the repo and developer
folders denied. Set the volume to 0 in its settings file first, because there is no MCP to mute it.

### Save something new

Most state needs nothing: anything that moves, spawns or is destroyed is in the snapshot already
(`save::write` in `engine/save/save.cpp`). Game rules belong in the script's `on_save` / `on_load`. For new engine
state that should survive a load, add a field to the snapshot in `save::write`, restore it in `save::apply`, and
if it needs a physics body or a streamed-in entity first, restore it from `save::update` with a retry, the way
velocities and driver seats are. A format change bumps `kVersion`. Test by quitting and restarting the engine
between write and load; details in [docs/save.md](docs/save.md).

### Add an animated character

Export it from Blender (or any tool) as glTF with its armature and actions; name the locomotion clips `idle`,
`walk` and `run`, keep them in place, and face -Z (+X is the model's right: name the `.R` / `Right` bones on that
side). Give the entity `"animation": "locomotion"` (or a clip name), or write an animation graph
(`anims/<name>.json`: states, transitions, blend spaces, layers; openworld's `anims/humanoid.json` is the example)
and give it that file. Clips with root motion move the hips forward in the clip; the graph turns that into movement.
`anim.state(name).clips` lists what was imported. To change how clips are sampled or blended, work in
`engine/anim/animation.cpp`; graph files are parsed and evaluated in `engine/anim/graph.cpp` (`load` caches and
hot-reloads them, `evaluate` poses one entity, root motion goes to the character in the next physics step); IK (which joints are limbs, feet, weapon hands, look-at) is `engine/anim/ik.cpp`, run at
the end of each pose job, with its physics rays in `ik::prepare` on the main thread; skinning on the GPU is
`skinVertex()` in `shaders/mesh.slang`. Details:
[docs/animation.md](docs/animation.md).

### Add NPC behavior (an action or a brain)

Behavior is project content, not engine code: write `ai/actions/<name>.luau` (`score`, `start`, `update`, `stop`)
and list it in a brain's `actions` in `ai/brains/<brain>.luau`. Give entities `"brain": "<brain>"`, or many at once
with a `population` prop. Saved files reload live; `run` with `ai.state(name)` shows the scores. Extend the `npc`
methods in `engine/script/ai_runtime.inc` (Luau) when actions need something new, backed by a binding in
`script.cpp` if it needs the engine. Navigation itself (tile size, agent size, areas, crowd settings) is the top of
`engine/ai/nav.cpp`. For reactions to gunfire, read noises with `npc:heard` (openworld's `ai/lib/alarm.luau` shares
that between its `flee`, `cower` and `fight` actions through `require`). Details: [docs/ai.md](docs/ai.md).

### AI levels of detail and routines

The level of a pedestrian or car is the `Simplified` tag (engine/world/world.h). Each system checks it:
- physics: makes no controller or vehicle;
- `nav.cpp`: moves the entity from its crowd agent;
- `script.cpp` `updateBrains`: steps the brain every fourth frame;
- animation: treats it as grounded;
- `traffic.cpp` `drive`: slides it along the path;
- `combat.cpp` `simplifiedHit`: tests its bones.

A new system that relies on a character controller or a physics vehicle must decide what a simplified entity does.
`population.cpp` and `traffic.cpp` set the tag by distance and keep the virtual records. Routines live in
`population.cpp`: `findPlaces` finds the doors, `wanted` holds the schedule, `plan` and `stepVirtual` do the
walking. Change the day there.

### Multiplayer

Everything network-related is `engine/net/net.cpp`. The engine calls `net::beforeSimulate` at the start of
`simulate` and `net::afterSimulate` at its end; `world.netClient` turns off population, brains, traffic and
pursuits on a client. The rest of the engine knows two tags:
- `Remote`: someone else owns this entity. Physics doesn't move a remote character and makes a remote car
  kinematic. `combat::damage` hands a hit on a remote entity to the network hook.
- `NetSpawned`: it came over the network. Saves skip it, and leaving destroys it.

A new system that moves characters or cars must leave `Remote` ones alone. A new kind of entity to replicate (doors,
props) goes in `scanEntities` (host) and `packState`/`readStates`. A new reliable event gets a `Msg` value, a writer
where it happens and a case in `handle`. Change `kProtocol` whenever the messages change. Test with two copies on one
Mac: `--host` and `--port 7778 --join 127.0.0.1`, and compare `run` results through both MCP ports. Details:
[docs/multiplayer.md](docs/multiplayer.md).

### Add or tune a vehicle, or traffic behavior

A car is a model with wheel joints (`wheel_fl`... at the hubs, front -Z) and the `vehicle` prop; `car.glb` in
`tools/blender/make_test_assets.py` shows how to build one. Handling (suspension, gearbox, tire grip, centre of
mass, collision layers) is `makeVehicle` and the vehicle step in `engine/physics/physics.cpp`. Getting in and out
and the wheel and gauge poses live in `engine/vehicle/vehicles.cpp`. The controls and chassis-mounted camera
live in `engine/game/gameplay.cpp`. For a complete example with multiple drivetrains, run
`projects/sunward` and see its README for the scripted lap and race checks. Traffic is
`engine/vehicle/traffic.cpp`: the lane graph (`buildGraph`), route choice (`extend`), and the driver (`drive`), where
every speed limit names itself in the car's `ai` reason (simplified cars reuse it and slide along the path at the end
of `drive`; virtual ones are `Virt` records moved by `advance`). Pursuit drivers are `engine/vehicle/pursuit.cpp`; they use
`roadRoute` (A* over the same lane graph) far away and steer straight at the target close up, and every
manoeuvre (swerving, turning around, backing out) names itself in the `ai` reason too. Test with
`vehicle.state(name).ai` in `run` across a few samples, and look at jams from above with `look`. Details: [docs/vehicles.md](docs/vehicles.md).

### Add or tune water

The `water` prop is parsed in `engine/world/props.cpp` (`parseWater`). The waves are `engine/water/water.cpp`: the
spectrum and tile sizes (`Sim::init`), the FFTs (`Sim::step`), and `surface()`, which physics, scripts and the
renderer share. Drawing is `engine/render/water.cpp` (grid patches, culling, passes) and `shaders/water.slang`
(surface shading, the scene copy, under water); light under water (tint, caustics) is `shaders/water_common.slang`,
called from `shadeSurface` in mesh.slang. Buoyancy, flooding, wading and swimming are `stepWater` and
`stepCharacter` in `engine/physics/physics.cpp`. Test in openworld's `lake` with `look` cameras above and below the
surface, `look {"profile": true}` for the `water` pass, and `play` timelines (`wading`, `swimming`). Details:
[docs/water.md](docs/water.md).

### Add test assets

Extend `tools/blender/make_test_assets.py` (procedural, original content) and regenerate. The mannequin there
shows how to make a rigged model: pieces weighted to bones, procedural actions, glTF export in "Actions" mode. The
script writes every asset, so copy only the files you changed into a project (`mannequin.glb` goes to both sample
projects).

```bash
/Applications/Blender.app/Contents/MacOS/Blender -b --factory-startup --python tools/blender/make_test_assets.py -- projects/sandbox/assets
```

## Checking your work

There is no unit test suite yet; changes are checked against the running engine:

- `status` shows new warnings/errors, timings, physics and camera state.
- `look` renders a screenshot (any camera, debug views) and reports GPU time; use it, not the window's GPU time, to
  compare performance (the window's number is inflated by GPU clock scaling at 60 fps).
- `play` runs scripted gameplay and returns a timeline; `play {"reset": true, ...}` starts from the scene file.
- `look {"profile": true}` splits the GPU time by render pass; `status` reports hitches over the last 10 s.
- `edit {"undo": true}` reverts the last world edit if a test changed the scene.

## Shoulder movement

Set `character.shoulder` on a player with a follow camera. Input shaping and the camera boom live in
`engine/game/gameplay.cpp`. The fixed physics step consumes crouch edges, checks standing clearance
and resolves velocity after collisions in `engine/physics/physics.cpp`. The Updraft script passes the
resulting stance and vertical speed to its animation graph. Run the course checks
after changing those paths.
