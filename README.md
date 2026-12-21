# Kairn

An LLM-first engine for realistic third- and first-person games. macOS (Metal) and Windows (Direct3D 12, preview).
See [PLAN.md](PLAN.md) for the architecture and roadmap.

## Quick start

```bash
tools/bootstrap.sh   # build tools + pinned dependencies (once)
tools/build.sh       # build → build/kairn
tools/run.sh         # run projects/sandbox; MCP on http://127.0.0.1:7777/mcp
```

## Using it with Claude Code

Start the engine, then open Claude Code in this folder. `.mcp.json` registers the `kairn` server; approve it
when asked. Tools: `status`, `look`, `logs`, `run`, `docs`, `query`, `edit`, `play`.

From a shell: `tools/mcp_call.py status`, `tools/mcp_call.py look '{}' --image shot.jpg`.

## Status

- M0 (foundations): Metal RHI, Slang shader hot reload, flecs world, Luau scripting, job system, file watching, MCP server.
- M1a (3D + models): reverse-Z 3D renderer with PBR materials, glTF/FBX/OBJ import with automatic LODs, frustum
  culling, live-reloading scene files, fly camera (hold right mouse: look; WASD/QE move).
- M1b (light): physically based sky and atmosphere, time of day with sun, moon and stars, cascaded sun shadows,
  sky lighting, fog and haze, HDR with eye-like auto exposure, bloom and AgX tonemapping.
- M1c (quality + tools): temporal upscaling and anti-aliasing (built-in TAAU, or MetalFX), debug views, `look`
  from any camera, and the `query` / `edit` MCP tools (atomic, saved to the scene file, undoable).
- M2 (playable): Jolt physics (static/dynamic/kinematic bodies), a walking character controller with stairs,
  slopes and jump buffering, third/first person cameras, keyboard/mouse/gamepad input actions, and the `play` MCP
  tool that test-plays the game with scripted input.
- M3a (open world, part 1): terrain with level of detail, procedural materials and collision; trees and rocks
  scattered by rules; world cells that stream in and out around the camera; instanced drawing; a GPU profiler.
  Try it: `tools/run.sh projects/openworld`.
- M3b (open world, part 2): roads that carve themselves into the terrain, generated buildings with windows that
  light up at night, a town in the example world, and merged far-distance proxies (HLOD) so forests and towns reach
  the horizon.
- M3c (editor v1): press Tab in any project for an in-engine editor: click to select, move/rotate/scale gizmos with
  snapping, an outliner, a properties panel, placing models, buildings and primitives, and drawing roads on the
  terrain. It saves through the same edits Claude makes, with one shared undo history. See
  [docs/editor.md](docs/editor.md).
- M4a (global illumination): light now bounces. Probes around the camera trace rays (hardware ray tracing where
  the GPU has it, a software fallback elsewhere), so shaded streets pick up color from sunlit walls and the ground
  under roofs goes dark. See [docs/lighting.md](docs/lighting.md).
- M4b (reflections): windows, polished metal and glossy floors reflect the world, including what is off screen,
  with ray tracing where the GPU has it and screen-space reflections elsewhere.
- M4c (weather): volumetric clouds that drift and cast shadows, volumetric fog with sun shafts, and rain that
  makes streets wet and reflective. Weather presets blend from one to the next, so a script can roll a storm in
  with `render.env({weather = "storm"})`.
- M5a (animation): rigged glTF characters animate. The player idles, walks and runs, blended by how fast it moves,
  and any clip can be played with a cross-fade from a scene file, a script or the editor. A crowd of 100 animated
  characters costs about 0.15 ms. See [docs/animation.md](docs/animation.md).
- M5b (AI): NPC behavior is one Luau file per action, chosen by score and hot-reloaded. A Recast navmesh streams
  around the camera from the physics collision, and DetourCrowd steers NPCs around each other and the player. A
  `population` prop fills the openworld town with pedestrians (160 residents with daily routines since M14). See [docs/ai.md](docs/ai.md).
- M5c (vehicles): any model with wheel joints and a `vehicle` prop is a Jolt car the player can get into (E) and
  drive with a chase camera. A `traffic` prop keeps AI cars on the roads: they follow lanes built from the road
  splines, give way at junctions and stop for cars and people in front of them, for about 1 ms of CPU. Animated
  characters and car wheels now pose in ray-traced reflections and GI too. See [docs/vehicles.md](docs/vehicles.md).
- M6a (water): a `water` prop makes a lake or an ocean with wind-driven FFT waves, ray-traced reflections,
  refraction, foam, caustics and an under-water view. Things float by their density, cars float then flood and
  sink, and characters wade and swim. openworld has a lake below the town for about 1 ms of GPU. See
  [docs/water.md](docs/water.md).
- M6b (audio): a mixer with buses on miniaudio and 3D sound through Steam Audio: HRTF, occlusion through walls and
  hills, a reverb measured from the surroundings, doppler, muffling under water. A `sound` prop for point sources
  and ambience zones, streamed music, and sounds the world makes by itself: car engines synthesized from rpm,
  footsteps by surface, impacts, splashes, rain, wind and thunder. See [docs/audio.md](docs/audio.md).
- M7a (game UI): HUDs and menus as RmlUi documents (HTML/CSS-like RML and RCSS files) that hot-reload, filled from
  Luau data models with two-way bindings and event handlers. Modal menus take the mouse and keyboard, and
  `engine.pause` / `engine.quit` are available to scripts. A generated `#map` image makes minimaps easy. openworld
  has a HUD (clock, health, minimap, speedometer) and a pause menu. See [docs/ui.md](docs/ui.md).
- M7b (saves): `save.write` / `save.load` snapshot what play changed: the clock and weather, everything that
  moves, script-spawned and destroyed entities, who is driving what, and the script's own `on_save` table. A load
  rebuilds the world and replays the save. openworld's pause menu has Save and Load. See [docs/save.md](docs/save.md).
- M9a (ragdolls): any animated character goes limp when a car hits it or it falls hard, tumbles with physics,
  and gets up once it lies still. The body is fitted to the model's skeleton and mesh automatically; the `ragdoll`
  prop and library tune it. See [docs/ragdoll.md](docs/ragdoll.md).
- M9b (heavier, active ragdolls): bodies have weight and muscles. A hit person tenses and braces, then goes slack;
  a light knock makes them stagger and catch themselves; they get up with get-up animations from the back or front
  and float in water.
- M9c (combat): characters carry guns (`weapon` prop), aim them (right mouse: over-the-shoulder camera, crosshair)
  and fire them (left mouse). Bullets know which bone they hit, the dead fall as ragdolls and drop their guns, and
  NPCs hear gunfire. openworld is now a small game: pedestrians flee or cower, a gang fights back, a wanted level
  sends police (they arrest at one star and shoot from two), and the mission "Lakeside Pickup" starts at the yellow
  marker by the player. See [docs/combat.md](docs/combat.md).
- M9d (cinematics): camera shake, scripted camera shots with blends, fades, letterbox bars and subtitles, and
  cutscenes written as JSON files (camera paths, actors walking and animating, timed dialogue and sounds; Space
  skips). Claude previews them with storyboard screenshots. The openworld mission now opens with one. See
  [docs/cinematics.md](docs/cinematics.md).
- M10a (IK): feet stay on slopes and steps, aimed pistols are held two-handed and rifles shouldered with the off
  hand on the handguard, and heads can look at things (`anim.look_at`, a cutscene `look` event). See
  [docs/animation.md](docs/animation.md#ik).
- M10b (animation graphs): characters are driven by graph files (states, transitions, blend spaces, masked and
  additive layers) set from Luau (`anim.set`, `anim.trigger`) or cutscenes, and clips can move the character with
  their own root motion. openworld's player dives forward on Q and pedestrians wave as they pass. See
  [docs/animation.md](docs/animation.md#graphs).
- M10c (movement and gun handling): aiming characters strafe and backpedal, step when turning on the spot, reload
  with a visible magazine swap, and their guns kick when fired. See [docs/combat.md](docs/combat.md).
- M11a (pursuits): AI cars chase an entity by road and then straight at it, ramming, cutting in front or following;
  cars have four seats. In openworld, police cars join from two stars, box the player in, and their officers get
  out to fight. See [docs/vehicles.md](docs/vehicles.md#pursuit).
- M11b (weapons): characters carry several weapons and switch between them (mouse wheel, d-pad, number keys);
  pickups give weapons, ammo, health and armor, and enemies' guns drop as ammo; fists and a bat for melee. See
  [docs/combat.md](docs/combat.md).
- M11c (missions): a mission framework in project Luau (start markers, intro cutscenes, steps, objectives, fail
  reasons, checkpoints with retry) and three openworld missions: Lakeside Pickup, Tail Job (follow a car without
  being seen) and Collections (beat a debt out of someone without killing him). See [docs/missions.md](docs/missions.md).
- M12a (cooked assets): shaders, models, textures (mips, BC compression) and terrain heights are processed once and
  kept in `build/cooked`; openworld starts in under a second. `tools/cook.sh` prebuilds them. See
  [docs/shipping.md](docs/shipping.md).
- M12b (texture streaming): model textures load mip levels by how large they are on screen, within a
  `textureBudget`, reading from the cooked files in the background.
- M13 (lens): depth of field from a camera's or cutscene shot's aperture and focus (autofocus, or an entity kept in
  focus), and motion blur from the motion vectors, each under 1 ms at 1080p.
- M12c (packaging): `tools/package.sh projects/openworld` makes a signed `dist/Open World.app` that needs no
  developer tools: cooked data, no MCP or editor, and a launcher with saved settings.
- M14 (scale): far pedestrians and cars are simplified (no physics, cheaper brains) or virtual (no entity), and
  pedestrians keep daily routines between homes and workplaces. openworld holds 160 residents and 40 cars for the
  CPU 40 people and 14 cars used to cost, and at night they are home.
- M15 (multiplayer): `--host` and `--join address` share one world between copies of the engine over UDP (ENet).
  Players walk, drive, shoot and see each other; the host runs the AI, traffic and game rules and keeps the save.
  See [docs/multiplayer.md](docs/multiplayer.md).

Controls in the sandbox: click the window to capture the mouse (Esc releases), WASD to walk, mouse to look, Space to
jump, Shift to sprint, right mouse to aim and left mouse to fire (R reloads), V for first/third person, E to get into
or out of a car (W/S throttle and brake, A/D steer,
Space handbrake), F1 for a free fly camera, Tab for the editor. A gamepad works too.

See [CHANGELOG.md](CHANGELOG.md) for what changed in each milestone and [DEVELOPING.md](DEVELOPING.md) for how
the engine is put together and how to extend it.

Test assets in `projects/sandbox/assets` are generated by `tools/blender/make_test_assets.py`.

## Download

Prebuilt engine downloads are on the [Releases page](https://github.com/buzzyboy42/kairn/releases): unzip, open
`START_HERE.md`, and run. [Kairn 0.1.0](https://github.com/buzzyboy42/kairn/releases/tag/v0.1.0) is for macOS
(Apple silicon, macOS 26 or later) and, as a preview, Windows 10 and 11 (Direct3D 12; so far tested only on Microsoft's
software renderer). Releases are made with
`tools/release.sh` and `tools/release_windows.sh` ([docs/shipping.md](docs/shipping.md)).

## License

Kairn is open source under the [Apache License 2.0](LICENSE), created by Mason Buzzell. If you ship a game or
anything else built with Kairn, keep the credit in [NOTICE](NOTICE) with it (in your credits or third-party
notices); `tools/package.sh` includes it for you. Third-party libraries are listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

