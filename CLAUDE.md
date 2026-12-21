# Kairn engine — working notes for Claude

Read `PLAN.md` for the architecture and roadmap. Per-system docs live in `docs/` (also served by the MCP `docs` tool).

## Build and run

```bash
tools/bootstrap.sh      # once: build tools + pinned third_party deps
tools/build.sh          # configure (first time) + build → build/kairn
tools/run.sh            # run the engine with projects/sandbox, MCP on 127.0.0.1:7777
tools/cook.sh <project> # prebuild cooked shaders/models/textures/terrain into build/cooked, then quit
tools/package.sh <project> [--sign identity]   # standalone signed .app in dist/ (docs/shipping.md)
```

Sources are cooked on first load and reloaded from `build/cooked` until they change (docs/shipping.md); the log says
`(cooked)` / `(cooked it)`. If something looks stale, run with `--no-cook` or delete `build/cooked`.
Texture streaming checks: `render.textures()` in `run` (resident/want/need level per texture, `behind_frames`);
openworld's textured crates are at (-12, 3); a `look` with a close `camera` pulls their detail in on the next frame.

CMake and Ninja live in `.tools/venv/bin` (no Homebrew). `build/compile_commands.json` is generated.

## Working with the running engine

The `kairn` MCP server (see `.mcp.json`) is only up while the engine is running.
- Edit files (`world/scene.json`, `*.luau`, `shaders/*.slang`, `assets/*`) with normal file tools. The engine
  hot-reloads them; check `status`.
- `query` finds entities, `edit` changes them atomically and saves the scene or cell file (`undo: true` reverts,
  `redo: true` re-applies). A person may be editing by hand in the same world (Tab editor): `status` says
  `editor: on, selected X`, and undo is one history shared with them, so check `status` before undoing.
- `run` executes Luau live, `look` returns a screenshot (any `camera`, debug `view`), `logs` gives details, `docs`
  gives the API.
- `play` test-plays with scripted input (`{"reset": true, "input": [{"for": 2, "move_y": 1}]}`) and returns a timeline.
- `look {"profile": true}` gives GPU ms per render pass; `status` line 1 shows hitches in the last 10 s.
- `projects/openworld` is the open-world test project (terrain, scatter, roads, a town, cells, HLOD):
  `tools/run.sh projects/openworld`.
- Lighting checks: `look {"view": "gi"}` shows bounced light alone, `{"view": "reflections"}` the reflections;
  `render.settings({gi = "off"})` or `{reflections = "off"}` compares (set it back to `"auto"`).
  Test geometry for a check goes in with `edit {"live": true, ...}` (not saved).
- Weather: `render.env({weather = "storm", weather_transition = 0})` jumps to a state (presets in docs/scene.md);
  `render.settings({clouds = "off"})` (or `volumetricFog`, `rain`) compares. Set the env back afterwards.
- Animation checks: `play {"pause": true}` first, then `play` scripted input and `look` with a side `camera`, so the
  pose holds still; `anim.state(name)` in `run` reports the clip; `status` has an `animation` line (cost).
- AI checks: `run` with `ai.state(name)` (action, scores, error) and `nav.state(name)`; `nav.debug(true)` shows the
  navmesh in `look` (turn it off afterwards); `status` has an `ai` line. openworld has 160 residents (`townsfolk`,
  `routine`) in the town at about y 98: who is out depends on `render.env().time` (the clock stands still in
  openworld). Re-seed them where the schedule puts them with `render.env({time = 18.6})` then
  `world.set("townsfolk", {population = {count = 160}})`; at 18:36 everyone is out, at 1:00 nearly all are in.
  Levels of detail: the `ai` line's `population` part (full / simplified / virtual / indoors) and the `traffic` line;
  compare cost with `full = 1000` on both props (everyone full). Shooting a far pedestrian: they flee after the
  first shot, so `world.set` one in front of the player first. Simplified pedestrians stand on the terrain (check
  heights with `terrain.height`).
- Vehicle checks: openworld has a parked `player_car` next to the player and 40 AI cars (`traffic`; beyond 70 m they
  are simplified, `vehicle.state(name).simplified`). In `play`,
  `{"interact": 1}` gets in or out; `move_y`/`move_x` drive. `vehicle.state(name)` in `run` gives speed, gear and,
  for AI cars, `ai` (what it is doing and why it is stopped); `status` has a `traffic` line. Look at a jam from above
  with `look` before changing driver code. Place test cars on open ground: a car spawned overlapping a box gets
  shoved.
- Pursuit checks (mute first): `game.wanted.raise(2)` sends a police car (two officers) by road; get into
  `player_car` with `play {"pause": true, "input": [{"for": 0.5}, {"for": 0.1, "interact": 1}]}`, drive 2 s steps
  with `move_y`, and print `vehicle.state("police_car_1").ai` and the distance after each. A stall shows as
  "stuck: backing out" or the same position over several steps: film it from above with `look` before changing
  `engine/vehicle/pursuit.cpp`. A test chase between AI cars: spawn two cars and drivers with `vehicle.road_spot`,
  `vehicle.enter`, then `vehicle.pursue(a, marker, {style = "follow"})` and `vehicle.pursue(b, a)`.
- Water checks: openworld has a `lake` south of the town (level 38, below the bluff) with lakeside houses on its east
  shore. `look` with a `camera` just above and just below the surface; `water.surface(x, z)` in `run`;
  `character.state(name).swimming`, `vehicle.state(name).flooded`. Spawn test cars on the shore above the terrain
  (east shore: x 172, y 46.8, z 255, `rot` [0, 90, 0] drives into the water).
- Audio checks: the user listens on headphones. Mute before testing (`audio.settings({mute = true})`; captures still
  record), never play test tones audibly. `audio.state()` lists the loudest voices with distance, occlusion, doppler,
  rpm; `audio.capture(s, path)` records the mix to a WAV to analyse. openworld has a `radio` on the boathouse
  (streams `sounds/test_music.flac`, good for occlusion) and a `lake_ambience` zone. docs/audio.md.
- UI checks: openworld's `scripts/main.luau` runs a HUD (`ui/hud.rml`: clock, health, minimap from `#map`,
  speedometer, "E Drive" prompt) and a pause menu (`ui/menu.rml`, Esc). `look` draws the UI (`"ui": false` hides
  it). Open the menu with `play {"input": [{"for": 0.2, "menu": 1}]}`, then press its controls with
  `ui.element(id, "#resume", {click = true})` / `{value = ...}` in `run`; `ui.state()` lists document ids.
  docs/ui.md.
- IK checks: `anim.state(name).ik` gives the weights, hip drop and ankle corrections. Feet: spawn a tilted static box
  live (`{"primitive": "cube", "rot": [0, 0, 28], "body": "static"}`, its top above the terrain), stand the player
  across it and `look` from in front with `{"ik": false}` in the animation prop to compare. Hands: `aim` in `play`,
  `look` from both sides and above (an arm pointing at the camera foreshortens). `play {"reset": true}` removes live
  test entities. Mannequin: +X is its right side.
- Animation graph checks: openworld's characters use `anims/humanoid.json`. `anim.state(name).graph` gives each
  layer's state and weight; `anim.set(name, "wave", true)` / `anim.trigger("player", "dive")` (or `{"dive": 1}` in
  `play`, key Q) drive it. Root motion: read the `play` timeline (the dive travels 2.6 m). A broken graph file shows in
  `anim.state(name).error` and `logs`; the entity falls back to plain locomotion.
- Ragdoll checks: `ragdoll.start("player", {impulse = {0, 0, 200}})` in `run`, then `play {"pause": true, "input":
  [{"for": 0.2}]}` and `look` with a side `camera` (not between the player and `player_car`, which parks at x 4 and
  drives toward +X). Car hits: spawn a test character live in front of the car and drive into it.
  `ragdoll.state(name)` shows the body plan, `mode` (limp / stagger / getting_up) and muscle `tone`; `status` has a
  `ragdoll` line. Staggers: `ragdoll.start("player", {stagger = true, velocity = {0, 0, 2}})` (caught) vs 4.5 (falls).
  A pedestrian can walk into the side camera: film from z 19 looking back at the road.
- Reload / recoil checks: give the player a rifle (`world.set("player", {weapon = {type = "rifle", ammo = 90}})`), fire a
  few rounds, then `play {"input": [{"for": 0.05, "reload": 1}]}` and step through it. Measure hands with
  `anim.joint("player", "hand.L")` (`.model` is in the body's frame) rather than judging them from pictures; film from
  the player's own left and from above (set `rot` to 0 first: aiming turns the player to the camera).
- Combat checks (mute first): the openworld player has a pistol. `combat.fire("player", "townsfolk_3")` in `run`
  shoots one (returns hits with the bone), or `play {"pause": true, "input": [{"for": 0.4, "aim": 1}, {"for": 0.05,
  "aim": 1, "fire": 1}]}`; `combat.state(name)` gives health, ammo and whether the gun is posed in the hand.
  `game.wanted.level` shows the stars; `game.wanted.raise(2)` sends police. `status` has a `combat` line.
  docs/combat.md.
- Mission checks (mute first): `game.mission.start("tail")` (or `lakeside`, `collections`) in `run`, step 0.2 s,
  `cutscene.stop()` to skip the intro, then move the player with `world.set` and step; `game.mission.status()` gives
  state, step, vars and checkpoint. Fail one with `combat.damage("player", 500)`, step 7 s, then `play` with
  `{"interact": 1}` retries from the checkpoint. Saving a mission file hot-reloads the scripts and drops the running
  mission: edit between runs. Start markers: lakeside (-6, 14), tail (96, -6), collections (-30, 10).
  docs/missions.md.
- Weapon checks (mute first): `combat.state("player").weapons` / `.slot`; switch with `play {"input": [{"for": 0.05,
  "next_weapon": 1}, {"for": 0.6}]}` or `combat.switch("player", "bat")`. openworld's pickups are west of the start
  (`pickup_smg` at (-3, 2), rifle (-6, 1), bat (-9, 2), health (-3, -2), armor (-6, -2)): `world.set("player", {pos =
  {-3, 0.1, 2.6}})` and step 0.4 s. Melee: spawn a test character 1.3 m in front, `play` with `aim` then `fire`,
  read its health and `ragdoll.state(name).mode`, and film the swing from the side at `hit_at`.
- Cutscene checks (mute first): files are `cutscenes/<name>.json` (docs/cinematics.md). Storyboard the camera with
  `look {"cutscene": {"name": "lakeside_intro", "at": [0, 4, 8, 12]}}`, then `cutscene.play(name)` (or
  `{start = 9}`) in `run` and step with `play {"pause": true, "input": [{"for": 1}]}` + `look` (bars, subtitles,
  fades show). `camera.state()` gives the mode, shot and view; `{"skip": 1}` in `play` skips. openworld's missions
  play `lakeside_intro`, `tail_intro` and `collections_intro` when they start (`game.mission.start(id)`). Check
  heights with `terrain.height(x, z)` before placing cameras.
- Lens checks: depth of field with `look {"camera": {..., "aperture": 1.8, "focus": 3.3}}` (openworld's crates at
  about (-12, 99, 3) make a good subject; `focus` 40 throws them out of focus). Motion blur: get into `player_car`,
  `play {"input": [{"for": 2, "move_y": 1}]}`, then `look` with the scene camera (it shows that last step's motion).
  `look {"profile": true}` lists `depth of field` and `motion blur` GPU ms. Cutscene shots take `focus` (metres or an
  entity) and `aperture`; `collections_intro` uses both. docs/lighting.md.
- Save checks: `save.write("test")` in `run`, change things, `save.load("test")`, read the results in a second `run`
  (the load happens next frame). Real test: quit the engine, restart, load. Files are in `save.dir()`
  (~/Library/Application Support/Kairn/<project>/saves). openworld's pause menu has Save/Load (`#save`, `#load`,
  slot "quick"). docs/save.md.
- Multiplayer checks (mute both copies): `tools/run.sh projects/openworld --host` and a second copy with
  `build/kairn --project projects/openworld --port 7778 --width 960 --height 540 --join 127.0.0.1` (mute it through
  `tools/mcp_call.py --port 7778`). Compare `world.get(name).pos` / `vehicle.state(name)` through both ports, and
  `look` with the same `camera` on each. The client is `player_2`: drive with `play` on port 7778 (`world.set` it
  next to `player_car` first). `status` has a `net` line on both. `net.leave()` / `net.join("127.0.0.1")` in `run`
  re-tests joining. Unmute and stop both copies afterwards. docs/multiplayer.md.
- GPU time in `status` is inflated at vsync (clock scaling); compare settings with the GPU time `look` reports.

## Layout

- `engine/core` logging, jobs, file watching, main-thread queue, cooked-file helpers (`cook.h`)
- `engine/rhi` graphics API abstraction; `engine/rhi/metal` is the only place Metal code may live;
  `engine/rhi/d3d12` is the Windows backend (M8: Direct3D 12 with DXC, no ray tracing yet)
- `engine/platform` the few OS calls with per-platform versions (`os.h`)
- `engine/render` renderer + Slang shader compiler; probe GI in `gi.cpp`, reflections in `reflections.cpp`, clouds/fog/rain in
  `weather.cpp`, depth of field and motion blur in `lens.cpp` (docs/lighting.md); weather state in `engine/world/world.cpp` (`Environment::advance`)
- `engine/assets` model import (glTF, FBX/OBJ), primitives, LODs, textures (mips + BC compression: `textures.cpp`),
  cooked model files, generated models (`#` names), buildings
- `engine/ai` navmesh + crowd steering (`nav.cpp`, the only file with Recast/Detour), pedestrians (`population.cpp`),
  hearing (`senses.cpp`);
  brains/actions are project Luau files in `ai/` run by `engine/script/ai_runtime.inc` (docs/ai.md)
- `engine/vehicle` cars beyond the physics: wheel posing, getting in and out (`vehicles.cpp`), AI traffic (`traffic.cpp`,
  docs/vehicles.md); the Jolt vehicle itself is in `engine/physics/physics.cpp`
- `engine/water` the `water` prop: FFT waves on the CPU, `water::surface` (docs/water.md); drawn by `render/water.cpp` +
  `shaders/water.slang`; buoyancy and swimming in `physics.cpp`
- `engine/net` multiplayer on ENet (`net.cpp`, the only file that includes it): sessions, spawns, ownership, states
  (docs/multiplayer.md); `Remote` and `NetSpawned` tags in `engine/world/world.h`
- `engine/save` saved games (`save.cpp`): snapshot, files, apply; the load itself is `Engine::loadGame`
- `engine/ui` the player's UI on RmlUi (`ui.cpp`), `#map` (`map.cpp`); drawn by `render/game_ui_draw.cpp`; default
  styles and fonts in `data/`. Only engine/ui includes RmlUi
- `engine/audio` sound: mixer + buses (miniaudio), 3D sound (Steam Audio), the `sound` prop, engines, footsteps,
  weather sounds (`audio.cpp`); generated clips and the engine synth (`synth.cpp`). Only engine/audio includes them
- `engine/combat` health, weapons, hitscan shots, deaths, dropped guns, shot effects (`combat.cpp`, docs/combat.md);
  game rules on top (crimes, police, missions: docs/missions.md) are project Luau
- `engine/anim` skeletal animation (the `animation` prop; docs/animation.md), graphs (`graph.cpp`), IK (`ik.cpp`: feet, weapon hands, look-at),
  ragdolls (`ragdoll.cpp`, docs/ragdoll.md),
  the `attach` prop (`attach.cpp`);
  GPU skinning is in `shaders/mesh.slang`
- `engine/world` flecs world, components, props (the one entity text format), scene files, cell streaming, HLOD proxies
- `engine/terrain` heightfield generation (noise / heightmap), roads (`roads.cpp`), LOD quadtree data
- `engine/input` action mapping (platform-free); `engine/physics` Jolt (only physics.cpp includes Jolt);
  `engine/game` player control + camera rig (`gameplay.cpp`), the director: shots, shake, fades, cutscenes
  (`director.cpp`, docs/cinematics.md; overlay `data/ui/cinematic.rml`)
- `engine/script` Luau VM and bindings
- `engine/agent` MCP server and tools
- `engine/editor` the in-engine editor (Tab): panels, picking, gizmos; every action is an `edit` op (docs/editor.md)
- `engine/app` the executable's main loop, shipping mode (packaged games) and the launcher (`launcher.cpp`,
  `data/ui/launcher.rml`)
- `shaders/` Slang sources; `docs/` LLM-facing docs; `projects/sandbox` sample game project
- `site/` the public website + docs (https://buzzcloud.win/kairn/): `landing/index.html` (one file, relative URLs:
  Caddy strips `/kairn`), `landing/brand/`; `site/deploy.sh` copies it to the host in `site/deploy.env` (not in
  git; user unit `kairn-site`, :4390; proxy route in `server/Caddyfile.snippet`). Keep its docs in step with `docs/`.

## Rules

- Keep MCP tool output terse. Never add a tool when a parameter on an existing one will do.
- Error messages: file:line, what went wrong, a hint for the fix.
- Every new script API gets a line in `docs/scripting.md` in the same change; new props go in `docs/scene.md`.
- Each milestone adds an entry to `CHANGELOG.md` (for people: what changed and why) and keeps `DEVELOPING.md`
  current when the structure or extension steps change.
- Entity fields are parsed only in `engine/world/props.cpp`. Scene files, Luau and MCP tools all go through it.
- Never block the main thread from the MCP thread without a timeout.
- Portability: no platform code outside `rhi/<backend>`, `platform` and `app`. OS calls the C++ library and SDL lack
  (process id, running a command, UTC time) go in `engine/platform/os.cpp` with a macOS and a Windows version.
  The Windows build on GitHub Actions (`.github/workflows/windows.yml`) compiles every push and smoke-tests
  the sandbox on WARP (software Direct3D, debug layer on): check it after pushing (`gh run list`); its
  `kairn-windows-smoke` artifact has a screenshot and the logs.
