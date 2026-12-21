# Changelog

What changed in each milestone, written for the people working on Kairn. The roadmap is in [PLAN.md](PLAN.md);
how the code fits together is in [DEVELOPING.md](DEVELOPING.md).

## Direct3D 12 backend and the first downloads (M8, 2026-12-21)

Kairn now runs on Windows. The Direct3D 12 backend replaces the placeholder, and release 0.1.0 has downloads for
macOS and, as a preview, Windows.

- `engine/rhi/d3d12`: the whole RHI on Direct3D 12: textures (with mips and BC formats), buffers, pipelines with a
  root signature per shader (constant and structured buffers as root views, textures and samplers in tables), a
  swap chain, per-frame descriptor rings, deferred release, GPU timestamps for `look {"profile": true}` and readback
  for `look`. No ray tracing yet (the renderer uses its probe and screen-space paths) and no MetalFX equivalent
  (TAAU instead). `KAIRN_D3D12_WARP=1` uses Microsoft's software renderer; `KAIRN_D3D12_DEBUG=1` turns on the debug
  layer and logs its messages.
- Shaders: Slang writes HLSL, `prepareHlsl` (`render/shader_compiler.cpp`) renumbers its registers to the same slots
  as Metal, and DXC compiles it at runtime (HLSL 2018, which accepts Slang's per-component ternaries).
  `tools/bootstrap.sh` fetches a pinned DXC release on Windows; its DLLs ship next to kairn.exe.
- CI starts the sandbox on WARP twice (debug layer: no errors allowed; then a screenshot), packages the Windows zip
  and cooks the sandbox from the unzipped copy.
- `tools/release_windows.sh` makes `Kairn-<version>-windows.zip`. Both release scripts now ship only projects that
  are in git, and the macOS zip has no resource-fork files (they broke cooking).
- The MCP port is bound exclusively, so a second engine on Windows reports the port as taken instead of sharing it.
- The macOS build needs macOS 26 (it was wrongly stated as 14); `tools/package.sh` writes the real minimum.

## Windows build on GitHub Actions (M8 groundwork, 2026-12-17)

Kairn has no Windows PC to test on yet, so the first step of M8 is a build that runs on GitHub's Windows machines on
every push: anything that only compiles on macOS shows up straight away.

- `.github/workflows/windows.yml`: `tools/bootstrap.sh` under Git Bash, then CMake with clang-cl and Ninja, and
  `kairn.exe` with `phonon.dll` as a downloadable artifact.
- CMake: Objective-C++ and the Apple frameworks only on macOS; MSVC-style flags, Winsock for ENet and Steam Audio's
  Windows library on Windows.
- `tools/bootstrap.sh` fetches the Windows builds of Slang and Steam Audio there, and unzips with Python.
- `engine/platform/os.h`: the process id, running the shader compiler and UTC time, which used POSIX-only calls.
- `engine/rhi/d3d12`: a placeholder for the Direct3D 12 backend. kairn.exe links but stops at startup with "no
  graphics device" until it is written.

## Updraft movement course

- Updraft adds a movement course and a rigged player with 12 retargeted movement clips. The original courier remains available.
- Players can opt into a shoulder camera, forward sprint, air steering and a crouch that checks headroom.
  Other projects retain their existing movement mode.
- Updraft now keeps the elbows bent during jumps, leans into turns and shifts the shoulder view smoothly
  into focus. A framing check measures the sprint and camera transitions.
- Updraft uses the supplied Ch20 player with the same 12 movement clips fitted to its 65-joint rig.

## Sunward GT racing and cockpit views

- Race two opponents on the Riviera Circuit, switch between three cars and explore both towns alongside traffic and walkers. The original route and solo trial remain available.
- Kairn supports a selectable torque split, a six-speed sport automatic, road-sensitive tires, suspension tuning and a cockpit eye with moving gauges. Existing projects keep the previous vehicle defaults.
- Blender builds textured paint, leather, carbon weave and coastal architecture. The shared asphalt shader adds fine aggregate and wheel tracks.

## Sunward GT first drive (2026-12-14)

The new Sunward GT project pairs a Blender-built sports coupe with a coastal road network, five places to discover and a timed circuit. Its scripted lap test checks all 14 gates and verifies that the player can take control again.

## The engine is now Kairn; website (2026-12-14)

"Strata" is a common name, so the engine is now **Kairn** (a cairn is a stack of stones that marks a trail).

- Everything is renamed: the binary (`build/kairn`), the CMake target and `KAIRN_*` defines, the MCP server name
  (`kairn` in `.mcp.json`, so Claude Code's tools are `mcp__kairn__*`), the window title, `status`, docs, the UI
  path scheme (`kairn:base.rcss`) and the packaged app's bundle id (`com.kairn.<name>`). The terrain shader's
  `strata` variable stays: it means rock layers.
- User data moves from `~/Library/Application Support/Strata/<project>` to `.../Kairn/<project>` the first time the
  engine starts (`Engine::userDataDir`, logged once). Saves written as `strata_save` still load.
- Fixed while renaming: the UI path prefix is one character shorter, and `JoinPath` skipped a fixed length; it now
  matches `kairn:` exactly (a wrong length showed as "No font face defined" warnings).
- Website and docs at https://buzzcloud.win/kairn/: `site/landing/index.html` (brand and assets in
  `site/landing/brand/`), served by `site/server/server.js` behind a reverse proxy
  (`site/server/Caddyfile.snippet`; the host is in the untracked `site/deploy.env`).
- **Open source: Apache License 2.0**, created by Mason Buzzell. `NOTICE` holds the credit that anything built with
  Kairn must carry; `tools/package.sh` now puts `NOTICE`, `LICENSE` and every bundled library's licence in a game's
  `Contents/Resources/licenses/`. `THIRD_PARTY_NOTICES.md` lists the libraries; `tools/notices.sh` collects their
  full texts.
- **A downloadable engine:** `tools/release.sh` builds `dist/Kairn-<version>-macOS.zip` (46 MB) that runs from any
  folder: a `.kairn-sdk` marker makes the engine use its own folder as the root and its bundled `slangc`
  (`Renderer` now takes the compiler path). Optional Developer ID signing, notarization and an Open World demo app.
  The run, cook and package scripts work in both the repo and the download.
- **Fix: two engines on one MCP port.** httplib's `SO_REUSEPORT` let a second engine listen on 7777 too, and
  requests went to either at random. The server now uses `SO_REUSEADDR` only, so a second copy says the port is
  taken and suggests `--port`.
- **Public on GitHub** at https://github.com/buzzyboy42/kairn. The website links to it from the header, the hero,
  the roadmap, Getting started (which now starts with `git clone`) and the footer. `site/deploy.sh` publishes it. The repo folder is still `~/Desktop/Strata`.

## M15: multiplayer (2026-12-13)

Copies of the engine can share one world. One hosts and the others join; players walk, drive, shoot and see each
other. See [docs/multiplayer.md](docs/multiplayer.md).

- **ENet 1.3.18** in `third_party/enet` (MIT license, checksum-pinned in `tools/bootstrap.sh`, sources only). Only
  `engine/net/net.cpp` includes it.
- **Starting.**
  - `--host [port]` (UDP 7788 by default) and `--join address[:port]` on the command line.
  - `net.host`, `net.join` and `net.leave` from scripts.
  - `--port` on the engine and `tools/mcp_call.py` lets two copies run on one Mac.
- **The host runs the world.** It runs people, traffic, police, missions and the clock.
  - A joining client resets to the bare scene and receives every named character and vehicle with its props.
  - While joined, a client runs no AI or traffic of its own.
  - Each client gets a character (`player_2`, and so on) copied from the host's player.
- **Ownership.**
  - A client owns its character, and the car it drives while it sits in the driver's seat. It takes the car the
    moment it gets in. Getting out hands the car back to the host, which carries on at the car's speed.
  - The host owns everything else.
  - Entities owned elsewhere carry a new `Remote` tag: physics doesn't move those characters, and turns those cars
    into kinematic bodies that follow the network.
- **Replication.**
  - Owners send position, rotation, velocity, health, dead/limp and aim 20 times a second, in unreliable packets.
    Other copies show each entity 100 ms in the past, between two states, and extrapolate up to 250 ms.
  - Spawns, seats, car owners, damage and the environment go reliably.
  - A shot that hits someone owned elsewhere is applied by that owner.
  - The host sends each client only what lies within 350 m of that client's character.
- **Saves.** Only the host saves: `save.write` raises on a client, and the host's saves leave out the clients'
  characters.
- **openworld:** `PLAYER = net.player()`, so the HUD follows this copy's character. The wanted level and missions
  run on the host only. Joins and leaves show on screen.
- **Tested with two copies on one Mac:**
  - walking both ways (same position on both to the centimetre);
  - the client driving `player_car` and the host watching, then the reverse;
  - the host hurting the client;
  - the client killing a host pedestrian (dead and limp on both);
  - leaving and rejoining (`player_2` again);
  - the host quitting (the client is back in its own world within a second);
  - a join with no host ("no host answered...").
  - Traffic was about 34 KB/s from the host to a client and 1 KB/s back, under 0.2 ms of main-thread time on each.
- `status` has a `net` line.
- Fixed: a vehicle whose model path was briefly empty logged "unsupported model format ''" from wheel posing.

## M14: AI levels of detail and daily routines (2026-12-13)

Far pedestrians and cars cost much less, so the town holds more of them, and pedestrians now live somewhere. See
[docs/ai.md](docs/ai.md) and [docs/vehicles.md](docs/vehicles.md).

- **Three levels for people and cars.**
  - Full, near the camera: as before.
  - Simplified, further out: the same entity with a `Simplified` tag. Physics has no character controller or vehicle
    for it. A pedestrian's crowd agent moves it on the ground, and its brain steps a quarter as often (with the
    time it missed). A car slides along its lane at the speed its driver wants, under the same junction and gap
    rules. Promotion keeps the entity, its brain and its speed.
  - Virtual, beyond that: no entity. People walk straight between places; cars keep driving their lanes and come back
    as the same car when the camera gets near.
- People in the player's line of fire while they aim are full out to 150 m. A shot from anyone else tests a
  simplified person's bones, and a hit makes them full.
- **Daily routines** (`"routine": true` on `population`): `count` people live in the area. Pitched-roof buildings
  are homes and flat-roofed ones workplaces. Each person leaves home 6:30–9:30, works until 16:00–18:30 (half go out
  for lunch), strolls, and goes home 19:00–23:30. One in ten stay out past midnight. Indoors they are virtual.
  - Brains ask `npc:routine()` where to go and call `npc:go_inside()` at the door.
  - openworld's pedestrian brain has a `routine` action.
- **openworld now has 160 residents and 40 cars** (it had 40 people and 14 cars).
  - Measured at 18:36 with everyone out: 3.52 ms of CPU per frame, against 3.49 ms for the old 40 and 14.
  - The same new counts with every person and car full cost 4.11 ms.
  - At 1:00, 149 of the 160 are indoors.
- New fields: `full` (m) on `population` (40) and `traffic` (70); `population.count` goes up to 1000.
- `vehicle.state` reports simplified cars (`simplified = true`).
- `status`: the `ai` line breaks the population down by level and gives the crowd and population ms; the `traffic`
  line gives full/simplified/virtual and ms.
- Fixed: `count` fields refused whole numbers from Luau (`14.0`), so `world.set` couldn't change them.

## M13: depth of field and motion blur (2026-12-13)

Two lens effects on the upscaled HDR image, before exposure and bloom. See [docs/lighting.md](docs/lighting.md).

- **Depth of field** is a thin lens on a 36×24 mm sensor. The focal length comes from the field of view.
  - Cameras take `aperture` (an f-number; 0 means none, the default) and `focus` (metres; 0 is autofocus on the
    screen centre, eased).
  - Cutscene shots take `aperture` and `focus`. `focus` can be metres, `[from, to]` for a focus pull, or an entity
    name to keep in focus. Blends ease both.
  - `collections_intro` uses it: the player sharp against a soft town, then Marco against a soft wall.
  - openworld opens the lens to f/2.8 while aiming, so the target at the crosshair stays sharp.
- **Motion blur** uses the motion vectors TAA already makes, times a shutter (`render.settings({motionBlur = 0.5})`;
  0 turns it off). Things that move with the camera stay sharp, a moving car smears over what is behind it and not
  the other way round, and cuts never blur.
- **Under 1 ms each at 1080p on the A18 Pro.**
  - Depth of field: 0.5 ms typical, 0.93 ms at its largest blur.
  - Motion blur: 0.34 ms when nothing moves, 0.7 ms driving.
  - Both gathers run at no more than 540 rows: about 18 spiral samples for depth of field, 12 along the motion
    for motion blur. The motion tiles are found in two short passes.
  - The first versions cost 1.4 ms and 1.8 ms.
  - At 1440p, depth of field reaches 1.0 ms at worst.
- `render.settings` has `dof` and `motionBlur`. The launcher's Low preset turns both off.
- `look`: `camera` takes `aperture` and `focus`. A `look` with the scene camera right after `play` shows that
  step's motion, as the window does. The `play` tool records the step before its last for this.
- TAA ignores motion on that capture frame, because its history is of the same still frame.

## M12c: packaging (2026-12-12)

The last part of M12: a project becomes a standalone Mac app. See [docs/shipping.md](docs/shipping.md#packaging-a-game).

- **`tools/package.sh <project> [--sign identity]`** builds, cooks and assembles `dist/<title>.app`:
  - the engine, with Steam Audio in Frameworks found through `@executable_path` (the build-tree rpath is removed);
  - the project without its model sources;
  - the engine's UI data;
  - the cooked files;
  - Info.plist.
  It then signs the app (ad hoc by default) and verifies it. openworld comes to 66 MB.
- **Shipping mode.** When the engine finds `game.json` in its bundle, it reads only from the bundle, trusts cooked
  files whose sources aren't there, and writes nothing inside it. There is no MCP server, editor, fly camera or file
  watching.
- **Launcher.** A packaged game opens on its title over the running world, with Play, Settings and Quit. Settings
  are quality (Low/Medium/High presets), resolution scale, volume and fullscreen, saved per game in the user's
  Application Support folder. `--launcher` shows it in development, and `ui.hideHud` (C++) hides the HUD under it.
- `project.json` takes `"title"` and `"version"`. openworld is "Open World" 0.12.
- Tested by running a copy of the app with the repo, Xcode and `/Library/Developer` unreadable (`sandbox-exec`).
  Everything loaded from the bundle. The first launch spends about 9 s in Metal's own shader compile; later launches
  take 67 ms.

## M12b: texture streaming (2026-12-12)

Model textures now stream within a memory budget. See [docs/shipping.md](docs/shipping.md#texture-streaming).

- **Small first.** Textures of cooked models start with only their mips up to 128 px on the GPU.
- **Detail by screen size.** The renderer reports how many screen pixels one UV unit covers for each visible
  material, using a UV density measured per part when the model is cooked (cook format 3). The streamer reads the
  levels that need from the cooked file on background threads, 0.6 of a mip early. It builds a larger texture and
  swaps it in behind the same handle, then lets it shrink again 3 s after it is last seen.
- **Budget.** A new render setting, `textureBudget` (MB, default 512; openworld uses 64). Over it, the textures with
  the most texels per screen pixel drop a level first.
- **Checking it.** `render.textures()` lists each texture's resident, wanted and needed level and counts frames that
  showed a texture coarser than needed. `status` shows a summary on its assets line. Moving toward openworld's crates
  at 15 m/s showed none.
- The RHI gained `copyTextureLevel` and `swapTextures`.

## M12a: cooked assets (2026-12-12)

The first part of M12 (shipping a game). The engine no longer re-processes its sources on every start: the result is
kept as cooked files, and later starts load those. See [docs/shipping.md](docs/shipping.md).

- **Shaders.** Slang output is cached under a hash of the shader, the files it `#include`s, the target and slangc,
  in `build/cooked/shaders` (this replaces `build/shader_cache`). An unchanged shader never runs slangc again:
  openworld's shaders take 36 ms instead of 2.9 s. Editing one recompiles only that one.
- **Models and textures.** A model is cooked after import and processing into one file holding its optimised
  meshes, LODs, skin and bone points, nodes and materials. Its textures are stored with a CPU-built mip chain,
  block-compressed with stb_dxt: BC1 or BC3 for colour, BC1 for data, BC5 for normal maps. The file is rebuilt when
  the model, its images or its buffers change. A 1024 px crate with three textures loads in 7 ms instead of 287 ms
  and takes 2.7 MB of GPU memory instead of 16.8 MB.
- **Terrain.** The noise heights are cooked under a hash of the settings that shape them: 0.13 s instead of 0.86 s.
- **Start time.** openworld is ready for MCP calls 0.83 s after launch instead of 4.7 s.
- `tools/cook.sh <project>` (`kairn --cook`) builds everything ahead of time and quits. `--no-cook` loads from
  source only.
- The RHI gained BC formats (`DeviceInfo::bcTextures`) and `uploadTextureLevel`. `mesh.slang` rebuilds the normal
  map's Z from X and Y.
- openworld has three textured crates (`assets/crate.glb`, made by `make_test_assets.py`) west of the start.

## M11c: missions (2026-12-12)

openworld has three missions on a small framework, the last part of M11. Missions are project Luau; the engine
didn't change. See [docs/missions.md](docs/missions.md).

- **The framework.** `scripts/mission.luau` runs missions written as tables in `scripts/missions/`. Each table has
  an id, a title, a start marker, an intro cutscene, `setup`, a list of steps (`enter` and `update`, which returns
  `"next"`, a step's name or `"pass"`), an optional `check` that returns a fail reason, and checkpoints on steps.
  The run object `m` spawns entities under the mission's name (all removed when it ends), places markers, sets the
  HUD objective and blip, and keeps `m.vars`, which a checkpoint copies.
- **Fail and retry.** A mission fails on its own reasons, on death or on arrest. After respawning, E retries from the
  last checkpoint: the stars are cleared, the player is placed there (in their car when the checkpoint says so), and
  the step is entered again with `m.retry` set so it can respawn what it needs. Passed missions are saved with the
  game (`missions_done`).
- **Lakeside Pickup** moved onto the framework, with a checkpoint at the boathouse.
- **Tail Job.** Follow a sedan driven by the M11a pursuit driver ("follow" style) from Church Street to a hideout
  by the tower. Under 15 m for 3 s and he spots you; over 160 m for 6 s and he's lost. Then take out his crew, steal
  the car and bring it to the lock-up. It has a new intro, `tail_intro`.
- **Collections.** Make Marco on Mill Street pay. He punches back (the M11b brawl), gives up below half health and
  cowers; killing him fails the mission. His three friends then come with bats (`street_bat`, a weaker NPC bat).
  It has a new intro, `collections_intro`.
- `game.mission.status()`, `.list()`, `.start(id)`, `.retry()` and `.reset()` let Claude test missions from `run`.

## M11b: weapon inventory, pickups and melee (2026-12-12)

Characters carry more than one weapon, the second part of M11. See [docs/combat.md](docs/combat.md).

- **Carrying and switching.** The `weapon` prop takes `carried` (the other weapons, in order) and `slot`. The player
  switches with the mouse wheel, the d-pad or the number keys (new `next_weapon`, `prev_weapon` and `weapon_1`..`9`
  actions; `mouse:wheelup`/`wheeldown` controls); the arms drop, the weapon changes halfway through 0.5 s, and they
  come up again. Scripts use `combat.switch` and `combat.give`; `combat.state` lists `weapons` and `slot`, and an
  on_combat "switch" event says when the new weapon is in hand.
- **Pickups.** A new `pickup` prop (`{weapon, ammo, health, armor}`) is taken by walking over it when it helps.
  Guns the dead drop are pickups too, and a new weapon field `drops` turns NPC variants into the player's kind, so
  an enemy's SMG adds rounds to the player's SMG. openworld has an SMG, a rifle, a bat, health and armor west of
  the start.
- **Melee.** Weapons can be `melee` (with `reach`, `arc`, `hit_at`, `swing_clip`): firing swings, and the blow lands
  on the nearest character in front, knocking it off balance or down. Built-ins `fists` (nothing in the hand) and
  `bat`; the mannequin has `guard`, `punch` and `swing` clips and there is a bat model. The AI fight action closes in
  and swings with a melee weapon, and openworld pedestrians sometimes punch back (`vars.brawl`).
- The openworld player starts with fists and a pistol; the HUD lists the weapons for a moment after a switch.

## M11a: car pursuits (2026-12-12)

Police can now chase the player in cars, the first part of M11 (gameplay). See
[docs/vehicles.md](docs/vehicles.md#pursuit).

- **Pursuit drivers.** `vehicle.pursue(car, target, {style, speed})` makes a car's driver chase an entity, or the car
  it is in. Far away or out of sight it follows a route along the road lanes; close and in view it drives at the
  target to ram it, cut in front of it ("block") or follow it. It swerves around buildings and traffic, turns
  around with a handbrake or three-point turn, and backs out when stuck. `vehicle.state(car).ai` says what it is
  doing and why, like traffic cars do.
- **Seats.** Cars have four seats (`vehicle.enter(character, car, seat)`); NPCs ride as passengers and get out on
  their own side. `vehicle.state` lists `passengers`, and `character.state` gives the `vehicle` and `seat` of a
  character in a car.
- **Spawning on roads.** `vehicle.road_spot(center, min, max)` picks a lane point and its heading.
- **Police cars in openworld.** From two stars, cars with two officers come by road; at three stars there are two
  and they ram. When they catch the player (on foot, or in a stopped car) the officers get out and fight; if the
  player drives off they get back in. Seeing the player's car counts as seeing the player, so losing them works
  as on foot.
- `brain = false` removes a brain (Luau tables can't hold nil, so `world.set(name, {brain = nil})` did nothing).
- `status` has a `pursuit` line.

## M10c: directional movement, reloads and recoil (2026-12-12)

Aiming characters now move and handle their guns like people do, which closes M10 (animation depth). See
[docs/combat.md](docs/combat.md) and [docs/animation.md](docs/animation.md).

- **Strafing and backpedalling.** The mannequin has walk and run clips for backward, left and right, and openworld's
  graph uses a 2D blend space over strafe and forward speed while aiming. The player walks while aiming
  (`character.aim_speed`, 2.2 m/s) instead of running sideways at full speed.
- **Turning in place.** A `turn_step` clip plays when a standing character turns faster than 70 degrees/s.
- **Aim poses per weapon.** Rifles and shotguns use `aim_rifle` (leaning in, head on the stock); pistols keep `aim`.
- **Reloads with a magazine swap.** The magazine is now a separate model (weapon field `magazine`; the test rifle
  model lost its built-in one). A reload lowers the gun, and the support hand takes the magazine out (it drops to the
  ground), fetches a new one from the hip and pushes it in, while the `reload_clip` looks down at the gun.
- **Recoil.** Each shot kicks the gun up about its grip on a spring (weapon field `recoil`) and the player's view
  climbs a third of it.
- **Checking with numbers.** `anim.joint(name, joint)` gives a joint's position; `anim.state(name).ik` reports
  `reload` and `recoil`.
- Fixed: the IK took the gun hand for the support hand whenever the gun crossed the body's middle (sides now come
  from the rig).

## M10b: animation graphs and root motion (2026-12-12)

What a character plays is now data: a graph file in the project instead of a choice between one clip and the built-in
idle/walk/run blend. See [docs/animation.md](docs/animation.md#graphs).

- **Graph files** (`anims/<name>.json`, hot-reloaded): layers of states and transitions. A state plays a clip, a 1D
  or 2D blend space (synced cycles, playback rate matched to speed) or nothing. Transitions fire on conditions over
  parameters (`"dive and grounded"`, `"speed > 2 or aiming"`) and cross-fade. Built-in parameters are measured each
  frame (speed, forward, strafe, turn, grounded, aiming, time, finished); others are declared (number, bool, trigger).
- **Layers** pose a joint's subtree (`"mask": "upper_arm.R"`) over the layer below, or add a clip's change on top
  (`"mode": "additive"`), with a weight that can be a parameter. Waving while walking is one masked layer.
- **Root motion.** A clip state with `"root_motion": true` moves the character by the clip's own hips travel, through
  the character controller (it still collides) via the new `Physics::rootMotion`; other entities move directly.
- **Scripts and cutscenes.** `anim.set(name, param, value)`, `anim.trigger(name, trigger)`; `anim.state(name).graph`
  shows each layer's state. The cutscene `anim` event takes `params` and `trigger`. Errors name the file, the field
  and what is valid (unknown parameters, states, clips), and a broken graph falls back to locomotion.
- **Populations** take an `animation` field, so pedestrians can use a graph.
- **Mannequin clips:** `dive_roll` (1.2 s, 2.6 m of root motion) and `wave`.
- **openworld:** the player, pedestrians, police and the mission crew use `anims/humanoid.json`. Q (pad LB) dives;
  pedestrians strolling within 6 m sometimes look at the player and wave.
- Cost: 41 graph-driven characters with IK take about 0.25 ms (0.14 ms with plain locomotion).
- Pose helpers moved from `animation.cpp` to `engine/anim/pose.h` so the graph code shares them.

## M10a: IK: feet on the ground, hands on the gun, heads that look (2026-12-12)

The first of six stages the user queued (M10–M15, in PLAN.md). Characters now adapt their pose to the world after the
clips play, instead of floating on slopes and holding guns at arm's length with one hand. See
[docs/animation.md](docs/animation.md#ik).

- **Feet.** A ray under each foot finds the ground; ankles move to it (keeping the clip's lift, so walking works),
  the hips drop to the lower foot, and planted feet tilt to the slope. Characters within 45 m of the camera.
- **Weapons.** While aiming, the weapon is placed the way people hold one: pistols two-handed, centered in front of
  the chest; rifles and shotguns with the stock in the shoulder and the body turned 30 degrees. The gun arm moves to
  the weapon and the other hand holds its grip or handguard. New weapon fields `hold`, `stock`, `support`.
- **Look-at.** `anim.look_at(name, target)` and a cutscene `look` event turn heads toward a point or an entity.
- **Any rig.** Limbs are found by joint names and sides from the rest pose. `animation.ik` turns parts off;
  `anim.state(name).ik` and the `status` animation line report what IK did. Cost: 0.14 ms for openworld's 41
  characters (32 IK chains).
- **Mannequin.** Its left and right were named the wrong way round (guns sat in the left hand); fixed. It gained hand
  bones (15 bones) and more human proportions (narrower shoulders, longer arms), so the off hand can reach a rifle's
  handguard.
- **Fix.** A string `animation` value (`"locomotion"`, a clip name) now starts playback over: before, a `loop =
  false` or `speed` from an earlier object value stuck.

## M9d: Cinematics: camera shots, shake and cutscenes (2026-12-12)

Games can now take the camera: shake it, hold it on a shot, and play cutscenes written as plain JSON files, which
Claude can write and check frame by frame. See [docs/cinematics.md](docs/cinematics.md).

- **Camera effects.** `camera.shake` (impacts, explosions, a handheld drift), `camera.shot` (hold the view on a
  fixed point or a smooth spline path, looking at a point, a moving entity, along the path, or riding along with an
  entity; zooms and dutch angles) with blends in and out of the game camera, `camera.fade`, `camera.letterbox`
  and subtitles (`cutscene.say`).
- **Cutscenes.** `cutscenes/<name>.json`: shots with cuts or blends, and timed events: actors walk, run, face, play
  clips, change props, spawn and disappear; subtitles, sounds, shakes, fades and calls into Luau. They play in the
  living world, hide the HUD, show letterbox bars, take the player's control (and can walk them), pause actors'
  brains, and can be skipped (Space / Return / pad A) with a fade over the jump. An `anchor` makes one reusable
  anywhere; `start` jumps into the middle. Afterwards the game camera faces where the last shot looked.
  `on_cutscene` tells the game when one ends.
- **For Claude.** `look {"cutscene": {"name", "at": [...]}}` renders the camera at several moments as one
  storyboard image without playing anything; `status` and `camera.state()` report the shot and view. Errors name
  the file and field and list the valid ones.
- **Renderer.** A cut restarts the temporal effects (TAA, GI, reflections) so it is clean, and shots can change the
  field of view.
- **openworld.** The mission "Lakeside Pickup" opens with a 15-second cutscene: a push-in on the player, a flight
  over the lake to the boathouse, a handheld look at the crew, and a phone call from "Ray" in subtitles. The
  player's shots now kick the view a little, and getting hit shakes it.
- **Cost.** Under 0.01 ms a frame while a cutscene plays.

## M9c: Combat, police and a first mission (2026-12-12)

The engine can now carry a small action game, and openworld is one: shoot, be chased, play a mission. Everything
game-specific (who is hostile, crimes, police, the mission) is project Luau; the engine supplies health, guns,
shots, deaths and hearing. See [docs/combat.md](docs/combat.md).

- **Health, guns, attachments.** New props `health` (max, armor, regen), `weapon` (type, loaded and spare rounds)
  and `attach` (ride on another entity or one of its joints). Built-in pistol, SMG, rifle and shotgun;
  `combat.define` adds or changes weapons from Luau. Generated gun sounds (`#gunshot`, `#rifle_shot`, `#bullet_hit`).
- **Shooting.** Hitscan rays that know which bone they hit (head ×3, limbs ×0.6), go on through gaps between bones,
  push what they hit, and lose damage with range. Heavy hits make characters stagger; at 0 health they die as a
  limp ragdoll that never gets up and drop their gun, which the player can pick up. Muzzle flash, tracer and impact
  effects.
- **Aiming.** Right mouse / left trigger raises the gun with an upper-body layer (the legs keep walking) and moves the
  camera over the shoulder; left mouse / right trigger fires, R reloads. Sprint moved off the left trigger.
- **Hearing.** Shots and deaths make noises; `npc:heard`, `npc:can_see`, `npc:aim`, `npc:fire`, `ai.noise`,
  `ai.heard`. Dead characters' brains stop, and a killed pedestrian is replaced out of sight.
- **Scripts.** A `combat` library, the `on_combat` hook, `combat.revive`, and `require` to split a game into files.
- **openworld.** Pedestrians flee gunfire (about a third of those close by cower first); a gang shoots back and
  works around a crest or a parked car in the way; a wanted level (1-5 stars, from witnessed crimes) sends police
  on foot, who arrest at one star and shoot from two, until the player stays out of sight; WASTED and BUSTED respawn
  the player. One mission, "Lakeside Pickup": start marker, drive to the boathouse, take out the crew, grab the
  package, lose the police, deliver it. The HUD has ammo, a crosshair, stars, the objective and a minimap blip.
  The mannequin has `aim` and `cower` clips, and there are test `pistol.glb` and `rifle.glb` models.
- **Saves** keep a character's health and gun.
- **Fixes.** AI speeds above walking pace sprinted flat out (7.5 m/s); they now run at the speed asked.
  `ragdoll.start(name)` without an options table raised a JSON error.
- **Cost.** A three-star gunfight with 40 fleeing pedestrians: combat under 0.02 ms, brains 0.36 ms; the CPU frame
  went from 4.5 to 4.7 ms.

## M9b: Heavier, active ragdolls (2026-12-12)

Ragdolls now feel like bodies, in the spirit of GTA's: heavy, with muscles that react. See
[docs/ragdoll.md](docs/ragdoll.md).

- **Weight.** Much less damping (bodies used to drift down as if under water) and joint friction scaled to what each
  joint carries, so limbs swing with their weight but don't flop.
- **Muscles.** Every joint has a motor. Right after a hit or in a fall the body is tense and reaches for a
  protective pose (the model's `brace` clip: arms out, knees bent), then goes slack over about a second, and at once
  when it comes to rest. New prop field `ragdoll.muscle` (default 0.7; 0 = limp, e.g. dead).
- **Staggering.** A knock below 1.6 × `impact` (a car under 8 m/s, a shove, `ragdoll.start(name, {stagger = true})`)
  no longer knocks the character down outright. The legs hold the body up and a balance controller of limited
  strength turns it back over its feet; if it is still upright when that runs out, it catches itself
  (`on_ragdoll` event `"recover"`). A 2 m/s shove is caught, 4.5 m/s knocks it down. It sways rather than steps.
- **Get-up animations.** Lying on its back or front, a character gets up with the model's `getup_back` /
  `getup_front` clip, turned to match how it lies, and holds still while it plays (`GettingUp` tag). Without the
  clips it blends back as before. The test mannequin has both, plus `brace`.
- **Car hits.** The launch is gentler: legs and pelvis at the car's speed, chest and head slower, less lift. The body
  wraps onto the bonnet and is carried or thrown ahead; a car at about 40 km/h that brakes leaves it about 13 m from
  the impact (it used to fly 16 m ahead of the car).
- **Water.** Ragdolls float (the chest a little more than the limbs) with water drag, and come up swimming after
  1.5 s when out of their depth, instead of sinking.
- **Scripts.** `ragdoll.start` takes `stagger`; `ragdoll.stop` takes `clip = false`; `ragdoll.state` gives `mode`
  (limp / stagger / getting_up), `tone` and `clip`; `on_ragdoll` gets `"stagger"` and `"recover"` events.
- **Cost.** 40 pedestrians knocked down at once (520 bodies, muscles on): physics 2.3 ms, ragdoll work 0.09 ms.
- **Fix: pedestrians frozen after a reset.** A reset re-creates pedestrians under the same names, and brains were
  tracked by name only, so a few kept the old brain mid-stroll and stood still for up to 90 s. Brains now restart
  when their name belongs to a new entity.

## M9a: Ragdolls (2026-12-12)

Characters can go limp. Drive into someone in openworld and they fold over the bonnet, get thrown ahead, tumble
and land; once they've lain still for a couple of seconds they get up and walk on. Falling from a height does the
same, and scripts can knock anyone over. See [docs/ragdoll.md](docs/ragdoll.md).

Windows (M8) is still waiting for a Windows PC to test on, so the vertical slice (M9) went first, starting with
ragdolls.

- **No setup.** Every animated character can ragdoll. The body is built from the model itself: each joint that
  carries enough of the mesh gets a capsule fitted to its vertices (fingers and toes ride along with the hand or
  foot). Knees and elbows get hinges that bend one way only; the spine, neck, shoulders, hips and the rest get
  swing-twist joints with limits by what they are. The openworld mannequin gets 13 parts weighing 70 kg in all.
- **Triggers.**
  - Being struck by a car or anything else moving at 5 m/s or more. It's the other body's speed toward the
    character that counts, so walking into a parked car doesn't.
  - Falling at 14 m/s or more, about 10 m of drop.
  - `ragdoll.start` from a script, with an optional push.
- **Getting hit looks right.** The legs are swept along faster than the chest, so a pedestrian folds onto the
  bonnet and is thrown forward instead of slipping under the bumper.
- **Getting up.** After lying still for 2.5 s:
  - the character stands where its pelvis lies, on the ground, stepping clear of any car it was lying against,
    and faces where its head pointed;
  - its pose blends from lying down back into its animation;
  - the player and AI brains get control back.
- **The `ragdoll` prop** tunes the triggers, the get-up delay and the mass, or turns it off (`"ragdoll": false`).
  Scripts get a `ragdoll` library (`start`, `stop`, `impulse`, `state`) and an `on_ragdoll` hook. openworld uses
  the hook: being run over or falling hurts.
- **Fits the rest of the engine.**
  - While limp, the entity follows the body, so cameras, the minimap and AI cars, which stop for it, see where it
    lies.
  - Saves store where a fallen character would stand.
  - A game reset or load gets everyone back on their feet.
- **Bugs found and fixed while testing:**
  - the first get-up wrote its new position after removing a component, which in flecs moves the entity to
    another table. The write was lost and the character fell through the ground;
  - the get-up ground check started inside the car the body lay against and stood the character on the bonnet;
  - a struck body given only most of the car's speed slid under it and the car drove over it.
- **Cost.** All 40 openworld pedestrians knocked over at once (520 bodies): physics went from 3.4 to 5.6 ms while
  they fell and back to normal when they got up; the ragdoll update was 0.2 ms.

## M7b: Saves (2026-12-12)

Games can be saved and loaded. In openworld, open the pause menu, press Save, quit, start the game again, open the
menu and press Load. You're back in the car where you left it, still moving at the same speed, at the same time of
day and in the same weather, with the HUD showing the same distance travelled. See [docs/save.md](docs/save.md).

- **The engine knows what to save.** A snapshot holds the game clock, the environment, every character, car and
  physics body from the scene or its cells (position, rotation, velocity), who is driving what, entities scripts
  spawned (with all their props), and scene entities scripts destroyed. Scripts add their own state by returning a
  table from `on_save()` and getting it back in `on_load(data)`. Ambient pedestrians and traffic are left out and
  regenerate around the player.
- **Load = reset + replay.** Loading resets the game to its start (the scene re-applied, the main script and its UI
  reloaded), then applies the save on top, so nothing from before the load lingers. It happens at the start of a
  frame, never inside a script call, which makes `save.load()` safe from a menu button. Velocities and driver seats
  wait until their physics bodies exist. Entities in far-away cells are placed when their cell streams in.
- **Destroyed stays destroyed.** A scene or cell entity a script destroys now stays gone when its cell reloads.
  Before, walking away and back brought it back.
- **Files.** One readable JSON file per slot (about 2 KB for openworld) in the user's data folder
  (`~/Library/Application Support/Kairn/<project>/saves`), written to a temporary file and swapped in, so a crash
  mid-save can't corrupt the old one. Saves from another project or format version are refused with a message.
- **Luau:** `save.write(slot, {label})`, `save.load(slot)`, `save.list()`, `save.delete(slot)`, `save.dir()`.
  `status` has a `save` line.
- **Tested by quitting.** Saved mid-drive, stopped the engine, started it fresh, loaded:
  - the car came back at its saved position with the player in it;
  - 18:15 and cloudy came back;
  - a spawned crate came back, and a destroyed radio stayed gone;
  - the script's distance counter came back;
  - a car saved at 12 m/s resumed at 12.2 m/s, and rolled on off the bluff into the lake, exactly where it was
    heading.
- **Bugs found and fixed:**
  - the first load restored no entities (it iterated a JSON copy that no longer existed);
  - `physics.setVelocity` ignored cars, so a loaded car stood still;
  - a game reset (the `play` tool's `reset`, and every load) left the player sitting in the car, so loading a
    save made on foot while driving kept you driving. A reset now takes everyone out of their cars first.
- **Cost.** About 8 ms to write and 60 ms to load (most of it the reset), both on the main thread.

## M7a: Game UI (2026-12-12)

Games can now have a real interface. In openworld:
- a clock and the weather sit in the corner;
- a health bar drops after a hard fall and slowly refills;
- a minimap shows the roads, buildings and lake around you, with an arrow for where you face;
- walking up to the car shows "E Drive", and driving brings up a speedometer with the gear and an rpm bar;
- Esc pauses the game and opens a menu with Resume, a volume slider, a time-of-day slider and Quit.

All of it is a handful of HTML/CSS-like files plus about 100 lines of Luau. Saving a file updates the screen while
the game runs. See [docs/ui.md](docs/ui.md).

- **Two new libraries, pinned in `tools/bootstrap.sh`.** RmlUi 6.3 (MIT) lays out and animates documents written in
  RML (like HTML) and RCSS (like CSS). FreeType 2.15.0 draws their text. Only `engine/ui` includes RmlUi.
- **Drawn by our renderer.** RmlUi hands over geometry, and the engine records it as plain data the renderer draws
  after tonemapping, under the editor. It supports textures, clipping, CSS transforms, and linear, radial and conic
  gradients in a new shader (`game_ui.slang`). `look` draws the UI too, scaled to the shot, so Claude sees exactly
  what a player sees.
- **Data models instead of glue code.** A script makes a model (`ui.model("hud", {speed = 0, ...})`) and sets values
  each frame. Documents show them with `{{speed}}`, `data-if`, `data-for`, `data-style-*` and `data-class-*`.
  Only values that changed redraw. Sliders and text fields write back (`data-value`), and buttons call Luau
  functions (`data-event-click="resume()"`).
- **Menus behave like menus.** A modal document owns the mouse and keyboard: the cursor appears and the game's
  actions read zero. When the menu closes, the mouse is captured again. A new default `menu` action (Esc, gamepad
  Start) opens menus, and scripts can now pause and quit: `engine.pause(on)`, `engine.quit()`.
- **Sensible defaults.** The engine's base stylesheet gives every document the Lato font and dark translucent
  buttons, sliders, checkboxes, text fields and scrollbars, so a quick menu looks finished. Sizes in `dp` scale with
  the window height.
- **`#map`.** A generated top-down map of the terrain (hill shading, water, roads, buildings) that any document can
  show as an image. `ui.map()` says where it lies, so a minimap takes six lines of script.
- **Checked without a mouse.** `ui.element(id, "#resume", {click = true})` and `{value = 0.4}` press buttons and move
  sliders as a player would; `status` has a `ui` line. That is how every control in the openworld menu was tested.
  It turned up one gotcha, now in the docs: a slider's change handler runs before its bound value updates, so
  pass `ev.value`.
- **Fixed along the way.** The file watcher now watches `.rml`, `.rcss` and font files. Editing a stylesheet
  reloads the documents using it whole, because RmlUi's own stylesheet reload would drop the base styles.
- **Cost.** About 0.05–0.1 ms of CPU for the openworld HUD (17 draw calls); the GPU pass is below measurement noise.
- **Limits.** Clipping inside rounded or transformed boxes is rectangular. There are no CSS filters. Text is
  left-to-right only.

## M6b: Audio (2026-12-11)

Kairn makes sound now. Walk through openworld and you hear the traffic in town, and the pedestrians' footsteps on
the grass. Down at the lake, water laps at the shore and a radio plays on the boathouse porch; step behind the
boathouse and the music goes muffled. Rain, wind and thunder come with the weather. None of this needed a sound file:
the engine generates its own footsteps, impacts, splashes, weather and car engines, so a new project is not silent.
Every one of those sounds can be replaced with recordings or switched off. See [docs/audio.md](docs/audio.md).

- **Two new libraries, both pinned in `tools/bootstrap.sh`.** miniaudio 0.11.26 (public domain) plays to the
  output device and decodes WAV, FLAC, MP3 and Ogg. Steam Audio 4.8.1 (Apache 2.0, prebuilt) places sound in 3D. Only
  `engine/audio` includes either.
- **Our own mixer.** miniaudio has its own engine, but Steam Audio needs fixed-size blocks and the main thread must
  never wait on the audio thread. So the audio thread runs a small mixer in 512-frame blocks with buses: master, sfx
  (vehicles, footsteps), ambience (weather), music, ui, plus any a project adds. The main thread works out
  everything each frame and hands it over with a try-lock. If the mixer is busy, the hand-off waits for the next
  frame instead of stalling the game. Pausing holds the world sounds and keeps music playing.
- **3D sound.**
  - Each 3D sound gets HRTF (for headphones, the default) or stereo panning, plus air absorption and doppler.
  - Occlusion comes from three physics rays to the source. A wall or a hill makes a sound quieter and duller, and a
    corner fades it gradually.
  - Reverb comes from rays cast around the listener. How enclosed the spot is and how far away the surfaces are
    give a reverb time for Steam Audio's parametric reverb. Open water is dry; the town square rings for about 0.8 s.
  - Under water, the world is muffled and rumbles.
- **What plays by itself.**
  - Car engines are synthesized from each car's rpm and throttle. They pitch up through the gears and die when
    the car floods.
  - Footsteps follow the walk cycle and depend on the surface: grass, rock, asphalt, hard floors, shallow water.
    Swimmers make strokes.
  - Physics contacts make thuds, or crashes when a car is involved. Things dropping into water splash.
  - Rain is quieter under a roof, wind is quieter in sheltered spots, and thunder arrives a few seconds after the
    flash.
- **For projects.**
  - The `sound` prop: a point source, a one-shot, or an ambience zone heard inside a box.
  - `character.footsteps` and `vehicle.sound` (a recording instead of the synth, or off).
  - The Luau `audio` library: `play`, `stop`, `set`, `music` (streamed, cross-faded), `bus`, `settings`, `state`,
    `capture`.
  - `project.json` `"audio"` sets bus volumes and settings.
  - A new `status` line shows voices, occlusion, reverb and peaks.
- **Testing sound without a listener.** `audio.capture` writes the master mix to a WAV even while the output is
  muted. Every check in this milestone was done this way, by analysing the recordings:
  - a tone 6 m to the right is 6 dB louder in the right ear;
  - behind the boathouse it is 15 dB quieter;
  - under water nothing above 1 kHz survives;
  - the engine's periodicity follows rpm/30 (a 4-cylinder firing rate).
  The first check played that tone out loud into the user's headphones, far too loudly. Muted testing became the
  rule after that, and the test tone is now quiet.
- **Fixes found along the way.** Buses turned down still fed the reverb; generated rumbles carried inaudible
  energy below 20 Hz, now filtered out; bus fades never moved; car engines peaked near clipping up close.
- **Cost.** About 0.15 ms of main-thread CPU, and 7–10% of one core on the audio thread with 10–15 3D voices.
  Nothing on the GPU.
- **openworld:** a `lake_ambience` zone, and a `radio` on the boathouse streaming `sounds/test_music.flac`. That is
  an original test loop made by `tools/audio/make_test_music.py`.

## M6a: Water (2026-12-11)

There is water now. A `water` prop on any entity makes a lake (with a `size`) or an ocean (without one), at the
entity's height. openworld has a 200 m lake below the town's bluff, with a boathouse and a few houses on its east
shore. Walk in and you wade, then swim. Drive a car in and it floats, floods and sinks to the bottom. A box floats
or sinks depending on its mass. See [docs/water.md](docs/water.md).

- **Waves are simulated on the CPU.** Each body near the camera runs three cascades of 64×64 FFT waves (Tessendorf)
  from a JONSWAP wind-sea spectrum, on the job system, for 0.3–0.5 ms. `wind`, `direction` and the fetch (from
  `size`) shape them. The cascades cover separate bands, so the swell, the waves and the ripples add up without
  counting anything twice. Running them on the CPU means physics floats things on exactly the surface you see, needs
  no compute shaders, and costs the Windows port nothing.
- **The surface is lit like everything else, plus what water does.** It is drawn after the opaque scene into the
  same targets, from a copy of the scene's colour and depth.
  - Refraction bends what is behind the surface. Absorption takes red first, so shallows show the bottom and deep
    water turns blue-green.
  - Foam appears where waves fold over and in a broken band along the shore. The sun glints.
  - Reflections come from the existing ray-traced reflection pass: water writes the same reflection surface and
    weight as a smooth floor, so the town, trees and sky reflect with no new tracing code.
  - Below the surface, sunlight is tinted with depth and focused into moving caustics on the bottom and on
    anything submerged. With the camera under water, everything is seen through tinted water, and the surface
    above shows the sky through a window that the water reflects around.
- **It fits in about 1 ms of GPU.** The first version cost 3.2 ms at full resolution. Three changes brought it to
  1.0 ms: a camera-centred grid of 16×16-quad patches culled on the CPU and drawn indexed (the vertex work dropped
  about sixfold), hardware-filtered wave lookups, and a four-tap shadow with sky light instead of the GI probes for
  open water.
- **Physics.**
  - Dynamic bodies get Jolt buoyancy and drag, floating by their mass against their volume.
  - Cars float on the air inside them, then flood over about 25 s and sink; the engine dies once they are 30%
    flooded (`vehicle.state(name).flooded`).
  - Characters slow down as the water deepens and swim at chest depth: they float with their head out and cannot
    jump (`character.state(name).swimming`, `.water`; `play` timelines say `wading` and `swimming`).
  - The navmesh leaves out ground more than 0.5 m under water, so pedestrians walk around the lake.
- **Smaller things.**
  - `water.surface(x, z)` in Luau.
  - A `water` line in `status`.
  - Render passes can now draw into a finished pass's targets without clearing them (`RenderPassDesc::loadExtra`).
  - The terrain's `flat` areas with a lower `height` make lake basins.
- **Defaults are tuned for lakes.** Lake water with the first default colour glowed milky teal and hid the bottom.
  Real water sends back only a few percent of the light, so the default is now much darker. Reflections break up
  above about 2 m/s of wind on a lake, as on real water; the openworld lake uses 1.5.

## M5c: Vehicles and traffic (2026-12-11)

There are cars now. A parked car waits next to the player in the openworld project: walk up, press E, and drive
through town with a chase camera. Fourteen AI cars share the roads. They keep to their lane, give way at
junctions, queue behind each other and stop for people in front of them. Reflections now show characters (and
car wheels) in their animated pose, not their bind pose. See [docs/vehicles.md](docs/vehicles.md).

- **Cars are Jolt vehicles.** The `vehicle` prop turns a model into a wheeled vehicle: front-wheel drive, an
  automatic gearbox and anti-roll bars. Wheels come from joints named `wheel*` at the hubs, and a box from the model
  bounds is the chassis. `mass`, `torque` and `steer` tune it. Two details make it feel like a car rather than a toy.
  First, tires get their full grip on ordinary ground: Jolt's default friction mix left a car on asphalt with 70%
  of its grip, and it spun its wheels pulling away. Second, a car off the throttle holds still when stopped instead
  of creeping. A small car does 0–60 km/h in about 5 s.
- **Wheels animate through the existing skinning.** Each car's wheel transforms from Jolt become joint matrices in
  an `Animator`, so GPU skinning, motion vectors and ray-traced posing show turning, steering, bouncing wheels with
  no renderer changes. `car.glb` (generated by `tools/blender/make_test_assets.py`) is a sedan whose paint takes
  `material.color`.
- **Driving.** The interact action (E / gamepad X) gets the player in or out of the nearest car within 4.5 m.
  Throttle/brake/reverse are on move, steering on strafe, and the handbrake on jump. The character rides along
  hidden, and the camera swings behind the car when you stop looking around. Characters and cars meet only through
  the character controller (blocked, pushed aside), never through the capsule's kinematic body, which would push a
  car with unlimited force. Nobody can ride a moving car's roof: a pedestrian the player ran into used to stand on it at 60 km/h.
- **Traffic.** A `traffic` prop keeps AI cars driving the roads near the camera.
  - Lanes are built from the road splines, with junctions where one road ends on another.
  - Drivers use pure pursuit steering. They take their speed from the bends ahead, whatever is in their lane, and
    the junction rules: the narrower road stops first, then one car at a time.
  - The scene's roads form a tree, so every route ends at a dead end. Cars turning around at dead ends in town
    jammed the narrow hillside streets, so drivers now avoid dead ends they would reach in view. If there is no
    other way, they make a three-point turn, one car at a time.
  - Two cars stuck nose to nose let the older one through. A car stuck against something backs out.
  - 14–40 cars cost about 1 ms of CPU.
- **Every AI car says what it is doing.** `vehicle.state(name).ai` gives the car's reason, for example "stopped
  behind player (2 m ahead)" or "waiting for traffic_3 to clear the junction". Every jam during this milestone was
  diagnosed from these strings, and they are there for whoever tunes traffic next. A road built through a building
  logs a warning naming both.
- **Animated characters in ray-traced reflections and GI.** Reflections and bounced light used to see every
  character in its bind pose. Each animated entity near the camera now has a refittable acceleration
  structure, re-posed on the CPU from its joints:
  - every frame within 12 m, every other frame to 40 m, at most 48 a frame
  - all refits go in one GPU pass, for 0–0.9 ms of GPU time with the town's pedestrians nearby
  
  The `gi` status line counts them ("N posed").
- **Scripting and tools.** New: `vehicle.state`, `vehicle.drive`, `vehicle.enter` and `vehicle.exit`. `status` has
  a `traffic` line and counts vehicles in the physics line. The `docs` tool has a "vehicles" topic.

## M5b: Navigation, AI brains and pedestrians (2026-12-11)

The town has people now. Forty pedestrians walk its streets: they choose somewhere to go, keep to the verges and
cross roads where they need to, step around each other and the player, stop for a moment, and turn to look at the
player when they stand close. All of their behavior is in small Luau files in the project, one per action, that
reload while the game runs. See [docs/ai.md](docs/ai.md).

- **Brains are files.** The `brain` prop names a brain file (`ai/brains/<type>.luau`) that lists actions; each action
  is `ai/actions/<name>.luau` with `score`, `start`, `update` and `stop`. Every 0.25 s an NPC scores its actions and
  switches to the best one. That keeps each behavior small and lets a designer (or Claude) add one without touching
  the others. Per-entity `vars` tune a brain without copying it. A broken action is reported with the file and
  line and turns that brain off until the file is fixed, rather than spamming the log.
- **Navmesh.** Recast/Detour (v1.6.0, new dependency) builds 32 m navmesh tiles around the camera on worker threads,
  from the same static collision physics uses. So the navmesh can't disagree with what characters bump into, and
  it rebuilds by itself when cells stream in, buildings are edited or the terrain changes. Road surfaces are their
  own area that costs three times as much to walk on.
- **Crowd steering.** DetourCrowd plans and smooths paths and avoids other agents. The player is an agent too, so
  NPCs step around them. Its output drives the existing character controller, so slopes, steps and collisions behave
  exactly as they do for the player. `nav.*` script functions (`move_to`, `stop`, `state`, `random_point`, `path`,
  `debug`) work for any character, with or without a brain.
- **Pedestrians.** A `population` prop keeps a number of brained characters walking inside an area while the camera
  is near: spawned out of sight on sidewalks, removed when far away, each with a random tint. The openworld town
  has 40 (`townsfolk`, brain `pedestrian`).
- **Tools.** `status` has an `ai` line (brains by action, navmesh tiles and build time, agents walking or stuck,
  population). `ai.state(name)` shows an NPC's scores and memory; `nav.debug(true)` draws the navmesh.
- **Fix: inverted knees and elbows.** The test mannequin's walk and run clips bent its knees and elbows the wrong
  way. The bug was in the asset generator: it measured each bone's bend direction while the parent bone was still
  rotated. Fixed in `make_test_assets.py` and regenerated (both projects). Engine animation code was correct.
- **Cost.** 40 pedestrians cost about 0.5 ms of CPU per frame (brains 0.15 ms) and 0.6 ms more shadow-pass GPU.
  120 cost 3 to 5 ms, mostly character controllers.
- **Limits.** One agent size. Roofs get (unreachable) navmesh. No ladders, jumps, doors or moving obstacles in the
  navmesh. No level of detail for far NPCs yet, so a few hundred would be too many.

## M5a: Skeletal animation (2026-12-11)

Characters were statues that slid around. Now rigged models animate. The player idles when standing, walks when
moving slowly and runs at speed, blended smoothly by how fast it actually moves, and any clip can be played from a
scene file, a script, the MCP or the editor. See [docs/animation.md](docs/animation.md).

- **Import.** glTF skins (joints and weights), meshes parented to bones, and node animations all become one
  skeleton per model (up to 256 joints). Every glTF animation becomes a named clip. This is our own code rather
  than a library like ozz, because ozz needs an offline conversion step and that would break hot reload.
- **GPU skinning.** Joint matrices for every animated entity are uploaded once a frame. The mesh and shadow vertex
  shaders skin with them, so animated characters cast animated shadows, and last frame's matrices give correct
  motion vectors for TAA.
- **The `animation` prop.** A clip name, `"locomotion"`, or `{clip, speed, loop, fade, ...}`. Changing it
  cross-fades from the current pose (0.2 s by default), including between locomotion and a one-shot clip.
- **Locomotion.** Speed is measured from how the entity moved, so it works for the player, physics, scripts and
  (soon) AI alike. Walk and run share one phase, so the feet don't skip through the blend.
- **Scripts and tools.** `anim.state(name)` gives the playing clip, whether a one-shot finished, measured speed
  and the model's clips. `status` has an `animation` line. The editor has an animation picker for rigged models.
- **Test character.** The sample mannequin is now rigged (13 bones) with `idle`, `walk` and `run` clips, made
  procedurally by `tools/blender/make_test_assets.py`. Both sample players use `"animation": "locomotion"`.
- **Cost.** 100 animated mannequins cost 0.15 ms of CPU, and the scene pass's GPU time did not measurably change.
- **Limits.** GI, reflections, collision and HLOD see the rest pose. There is no IK, no layered clips (wave while
  walking) and no root motion yet.

## M4c: Clouds, volumetric fog and weather (2026-12-11)

The sky was always clear and fog was a flat tint. Now there is weather. Clouds drift with the wind and cast moving
shadows on the land. Fog has light shafts where the sun breaks through between buildings. A storm brings rain,
dark skies and lightning, and the streets get wet: darker, glossier, with puddles that mirror the town. All of it
is driven by the environment, so a script can roll a storm in or clear it. See
[docs/lighting.md](docs/lighting.md) and the weather fields in [docs/scene.md](docs/scene.md).

- **Weather state.** New env fields `weather` (presets `clear`, `cloudy`, `overcast`, `rain`, `storm`, `fog`),
  `clouds`, `rain`, `wetness`, `wind`, `cloud_base`, `cloud_thickness` and `weather_transition`. Presets blend
  over 30 s by default; values set directly change at once. Wetness builds up in rain over about a minute and
  dries over about five. Storms flash lightning.
- **Volumetric clouds.** A planet-curved layer of 3D noise (generated on the CPU at startup), lit by the sun
  with multiple scattering and by the sky. It is marched at quarter resolution and accumulated over frames. The
  clouds also go into the sky panorama, so reflections and sky light see them and overcast light turns soft and
  grey. A cloud shadow map dims the sun on surfaces, GI and reflection hits, and in the fog.
- **Volumetric fog.** Within 160 m the height fog is marched with the sun's shadow maps and drifting noise. This
  gives light shafts and wisps. Beyond that the analytic fog takes over without a seam.
- **Rain and wet surfaces.** Rain is streaks generated in the vertex shader around the camera, slanted by the
  wind. Surfaces that see the sky (the GI probes know what is under a roof) darken and get glossy, and flat
  ground grows mirror puddles that the traced reflections fill.
- **Cost.** On the A18 Pro, in the openworld window at 2560×1440 and scale 0.67: clear sky with clouds runs at
  49 fps, against 50 before; a full storm runs at 43 fps (about 2.8 ms more).
- **Controls.** `render.settings({clouds, volumetricFog, rain = "on" | "off"})`, a `weather` line in `status`,
  and `clouds`, `fog trace`, `fog` and `rain` in `look` profiles.
- **Follow-up fixes.** It no longer rains under roofs and awnings: a top-down cover map around the camera hides
  drops below cover. Rain is heavier and easier to see (longer, wider streaks, a 40 m box, up to 30,000 drops,
  still under 0.1 ms). New env field `fog_base` sets the height the fog is measured from; openworld sets it to
  its town at 100 m. Light shafts converge without flicker (interleaved gradient noise jitter, longer history).
  Lightning now lights the clouds from inside, and `render.env().lightning` reads the flash.
- **Under the hood.** The RHI gained 3D textures (`TextureDesc::depth`) and a premultiplied blend mode. New code
  in `weather.cpp` and `cloud_noise.cpp`, and new shaders `clouds_common.slang`, `clouds.slang`, `fog.slang` and
  `rain.slang`. `FrameConstants` has four new vectors (`weather`, `clouds`, `cloudShadow`, `volFog`). The GI ray
  results moved from texture 10 to 11 to make room for the cloud shadow.

## M4b: Reflections (2026-12-11)

Smooth surfaces now reflect the world. Before, every reflection was the sky panorama, so shop windows showed sky
even with a street in front of them. Now windows reflect the houses across the road, a polished floor mirrors what
stands on it, and the player shows up in the glass. See [docs/lighting.md](docs/lighting.md).

- **Ray traced reflections** use the GI ray tracing scene, so they include things off screen and behind the
  camera. Hits visible on screen take their color from the lit image; others are shaded like GI hits (average
  color, sun with a shadow ray, probe light).
- **Screen-space fallback** for GPUs without ray tracing (or `gi` not on hardware): rays march the depth buffer.
- **Cheap by design.** One ray per 2×2 pixels per frame, GGX-sampled for glossy surfaces, filtered by depth and
  normal and accumulated over frames, and only on surfaces smoother than roughness 0.5 (rougher ones keep the
  probe-dimmed sky). About 0.8 ms on a town street and 2 ms with shop windows filling the view on the A18 Pro.
- **Controls.** `render.settings({reflections = "auto" | "hardware" | "screen" | "off"})`, a `reflections` debug
  view, a `reflections` line in `status`, and `reflect trace` / `reflect resolve` / `reflect` in `look` profiles.
- **Under the hood.** The scene pass writes two more targets (reflection surface and weight); the RHI now supports
  four color targets. New shaders `reflect_common.slang`, `reflect.slang`, `reflect_rt.slang`; the shared ray
  tracing helpers moved to `gi_rt_common.slang`, and octahedral encoding, depth-to-world and aerial perspective
  helpers to `common.slang`.

## M4a: Global illumination (2026-12-11)

Light now bounces. Before, everything out of the sun got the same blue light from the open sky, so shaded
streets looked flat and the ground under a roof was as bright as an open field. Now probes around the camera
trace rays into the world, and surfaces pick up light from what is actually around them: color from sunlit walls,
darkness under overhangs. See [docs/lighting.md](docs/lighting.md).

- **Hardware ray tracing in the RHI.** Bottom-level structures per mesh (`createBlas`), a top-level structure
  built on the GPU each time something moves (`buildTlas`), and ray queries from fragment shaders (`setAccel`,
  Slang `RayQuery`). Optional: `DeviceInfo::rayTracing` says whether the GPU has it.
- **DDGI probes.** Two cascades of 32×12×32 probes (2.5 m and 10 m apart) follow the camera. About 768 probes a
  frame trace 64 rays each; hits are shaded with the sun (with a shadow ray), the sky, emissive materials and the
  previous probes (more bounces). Irradiance and distance maps per probe stop most light leaks. Probes inside
  geometry switch themselves off. When the sun moves, probes react quickly for a moment.
- **Software fallback** for GPUs without ray tracing: the terrain heightfield plus boxes around larger models,
  at a quarter of the probe budget.
- **Materials for rays.** Models get an average base color (sampled from their texture); roads, buildings and the
  terrain use their procedural colors (the terrain layer code moved to `shaders/terrain_material.slang` so both
  paths share it).
- **Reflections** are darkened where the probes see less sky than the open sky (specular occlusion), so interiors
  and covered areas no longer mirror a bright sky.
- **Captures converge.** `look` re-centers the probes on its own camera and converges them before shooting.
- **Controls.** `render.settings({gi = "auto" | "hardware" | "software" | "off", giProbes = 768})`, a `gi` debug
  view (`look {"view": "gi"}`), and a `gi` line in `status`.
- **Faster scene pass.** Opaque meshes now use a pipeline without `discard` (alpha-tested ones have their own),
  which lets Apple GPUs skip hidden pixels before shading them: this paid for most of the GI sampling cost. The RHI
  gained a constant blend mode (`Blend::Constant`, `setBlendColor`) used for probe hysteresis.

Cost on the A18 Pro (openworld town, 2048×1440 at scale 0.67): about 2.5–3 ms of GPU time (tracing ~0.8,
probe updates ~0.5, sampling ~1.5–2). The window runs 60 fps at 2560×1440 with GI at `scale = 0.6`, and 54 fps
at the project's 0.67 (61 without GI).

## M3c: Editor v1 (2026-12-11)

People can now build in the engine by hand. Tab opens an editor in any project, and everything it does is an MCP
`edit` op, so a person and Claude work on the same files with one undo history. A street (a road, buildings,
trees and a prop) was built with the mouse alone to check this.

- **Editor mode.** Tab pauses the game, frees the camera and shows the panels; Tab again resumes play. Right mouse
  with WASD flies, and the scroll wheel zooms toward the cursor. The editor remembers its camera between visits.
  `--editor` starts in it.
- **Selection.** Click in the view: rays test the exact triangles of models and buildings. Clicking a road selects
  the road. The outliner lists entities by file (scene, each cell, scripts) and the roads, with search;
  double-click or F frames the selection from above.
- **Gizmos.** Move (axes, planes, and a dot that slides along the ground), rotate (rings) and scale (axes, or
  evenly). Snapping is on by default (0.5 m, 15°, 0.1×), and holding Cmd inverts it. Entities on the ground stay on
  it while moved. End drops the selection onto the terrain. The entity moves live during a drag and is saved once
  on release; Esc cancels a drag.
- **Properties.** Transform, on-the-ground, primitive, material, building fields and physics body, plus a JSON box
  for every other prop. A road has width, surface, "Add points" and Delete, and its points can be dragged.
- **Placing.** Cube, sphere, plane, building or any model in the project: click to place on the terrain (it gets
  `ground: true`) or on top of another entity; Shift-click places more. New entities go into the cell file where
  they stand. The Road tool draws a new road by clicking points on the terrain.
- **Undo and redo.** Cmd+Z and Cmd+Shift+Z, shared with MCP: `edit` gained `redo: true`, and `status` shows
  `editor: on, selected X` while a person is editing.
- **Under the hood.** Dear ImGui v1.93.1 (only its core and SDL3 input backend) is drawn by our own RHI backend
  (`render/ui_draw.cpp`, `shaders/ui.slang`). The RHI gained `setScissor`. The editor code (`engine/editor`) uses
  only the ImGui API, the world and edit ops, so it stays platform-free. Clicks into an inactive window now act
  immediately (SDL click-through). The editor costs about 0.3 ms of CPU per frame while open and nothing while
  closed.

## M3b: Roads, buildings, far proxies (2026-12-11)

The open world now has a road network, a town and a horizon. Roads and buildings are generated from a few numbers
in the scene and cell files, so Claude or a person can lay out a street in one `edit`.

- **Roads.** A `roads` section in the scene file lists named roads as points with a width and a surface (asphalt
  or dirt). Each road becomes a smooth spline. Its height follows the terrain, smoothed and held to a 12% grade,
  and stays level through flat areas such as a town square. The terrain is cut and filled under it with gentle
  banks, the shoulders are painted as gravel, and no trees grow on it. Side roads join the wider road at its
  height, and lane markings fade out inside junctions. Roads rebuild with the terrain in the background.
- **Buildings.** The `building` prop turns an entity into a building from a size or an outline, a floor count and
  a flat or gable roof. Walls, a parapet or eaves, and a plinth that reaches into sloping ground are generated.
  Windows are drawn by the shader: a grid that fits each wall, shop windows at street level, glass that reflects
  the sky, and some rooms lit warm at night. Identical buildings share one mesh, and `body: "static"` collides
  with the exact shape.
- **HLOD (far proxies).** Each cell of the world gets one merged, heavily simplified mesh of its trees, models and
  buildings, built on worker threads and swapped in a few per frame. It is drawn while the cell is not loaded, so
  forests and the town are visible to the horizon. The whole example world costs about 330k triangles, and no
  GPU cost could be measured between on and off. `streaming.hlod` turns it off.
- **Example town.** `projects/openworld` has about 60 buildings along the main road and two new side streets,
  saved in cell files, in place of the old cube houses.
- **Generated models.** Any system can register a mesh under a `#` name (`Assets::setGenerated`), and the heavy
  CPU part can run on a worker (`Assets::prepare`). Procedural looks are shading modes in the one mesh shader, not
  new pipelines. See DEVELOPING.md, "Generate a mesh at runtime".
- **Night colour.** The night blue shift no longer greys out bright lights: lit windows keep their colour, as they
  do to the eye.
- **Fixes and speed.** Removing every road crashed the engine (a tag iterated as a component). Render gathering
  uses cached ECS queries (render prep about 4 ms down to under 1 ms in town). Edits of more than 8 ops reply with
  counts ("spawned 62 in 4 files") instead of a long list. Clear errors for bad road and building fields,
  including a gable roof on an outline that is not 4 points.
- **Measured** on the A18 Pro: driving the 2 km diagonal at 40 m/s, streaming never took more than 2.1 ms of a
  frame. GPU time in town is 14-16 ms at 2048×1440. The window ran at about 50 fps during testing with or
  without HLOD, while the machine was thermally throttled (even the small sandbox dropped frames); re-check 60 fps
  at 2560×1440 on a cool machine.

## M3a: Open world, part 1 (2026-12-10)

Worlds can now be kilometers across. A terrain with hills, mountains, rock, grass and snow covers the ground. Rules
scatter forests and rocks over it, and the world is cut into cells that load in the background around the camera.
M3 is split in three: M3a (this) is the foundation, M3b adds roads, buildings and far-distance proxies (HLOD), and
M3c is the first in-engine editor.

- **Terrain.** A `terrain` section in the scene file describes one square heightfield, up to 4096 samples across.
  It is generated from noise (rolling hills to sharp ridges) or loaded from a heightmap PNG. Flat areas can be
  carved out for towns. It is drawn with continuous level of detail (CDLOD), so about 160,000 triangles cover
  2 km to the horizon with no visible popping. A procedural material picks grass, dry grass, dirt, rock on steep
  slopes and snow above a line. Collision comes as Jolt heightfield tiles. Edits rebuild in the background in
  about 0.6 s, and the old terrain stays until the new one is ready.
- **`ground: true`** on any entity puts it on the terrain: `pos.y` becomes the height above the ground.
- **Scatter.** Rules place trees, bushes and rocks by density, slope, height and clustering, with optional
  collision per instance. Placement is deterministic. The example world has about 28,000 objects.
- **Cells and streaming.** A `streaming` section cuts the world into square cells. Hand-placed entities can live in
  per-cell files (`world/cells/3_-2.json`). Cells near the camera are read, parsed and scattered on worker
  threads, then created on the main thread within a 2 ms budget per frame; far cells unload.
- **Instanced drawing.** Objects that share a model, LOD and material are drawn in one call: 8,000 trees in about
  12 calls instead of 8,000. Tiny objects (under 6 pixels) are skipped, and small ones cast no shadow.
- **Faster frames.** Render preparation runs on all cores (7 ms down to 1.5 ms with 28,000 objects). The two far
  shadow cascades update on alternate frames. Physics sync no longer rebuilds a text key per body every frame
  (9 ms down to 1 ms with 10,000 bodies). On the development Mac the open world holds 60 fps at 2560×1440.
- **Tools.** `edit` writes entities back to their cell files, can spawn into a cell (`"cell": true`), and has
  `terrain` and `streaming` ops; undo covers every file. `query` shows which cell an entity came from.
  `look {"profile": true}` reports GPU time per render pass. `status` reports terrain, streaming, render prep,
  and hitches (frames over 25 ms) in the last 10 s.
- **Luau.** New `terrain` library: `height`, `normal` and live `settings`.
- **Example project.** `projects/openworld`: 2 km of hills and mountains, a small village, forests, and test
  models (pine, broadleaf tree, bush, rock) generated by the Blender script.
- **Docs.** New `docs/world.md`; scene, scripting, MCP, shader and architecture pages updated.

Checked: flew the camera diagonally across the whole map at 40 m/s (faster than a car) with no hitches; the
streaming apply cost peaked at 2.9 ms. The player walks up a 23° hillside at full speed and stays on the surface.

Known gaps: no roads or buildings yet (M3b); far cells simply disappear past 600 m instead of switching to proxies
(HLOD, M3b); one terrain per world; physics only exists in loaded cells; model files still load on the main thread
(they are small; texture streaming comes later).

## M2: Playable (2026-12-10)

The engine is now a game: things fall, collide and get pushed, and a character can be walked around with a
keyboard, mouse or gamepad, or by Claude through the new `play` tool.

- **Physics (Jolt 5.7).** Entities get a `body` prop: static, dynamic or kinematic, with shapes fitted
  automatically to the primitive or model (a convex hull for moving models, the exact mesh for static ones), or
  set by hand. Mass, friction and bounciness are props. Setting the position of a dynamic body teleports it.
- **Character controller.** A `character` prop turns an entity into a walking capsule that climbs stairs and slopes,
  slides along walls and pushes boxes. It has jump buffering and a short grace period at ledges so jumps feel
  responsive. Characters marked `player` follow the input; others are driven from Luau.
- **Cameras.** A camera with `follow` becomes a third-person orbit camera that is pulled in by walls, or a
  first-person camera (your own body is hidden but still casts a shadow). V toggles between them.
- **Input actions.** Games read actions (move, look, jump, sprint, crouch, interact, camera) rather than keys.
  Defaults cover keyboard, mouse and gamepad; projects rebind them in `project.json` or from Luau.
- **`play` MCP tool.** Runs the game in fixed 1/60 s steps with scripted input ("walk forward for 2 s, then jump")
  and returns a timeline of positions, jumps, landings and impacts. Runs are repeatable and can restart from the
  scene file, so Claude can test gameplay the way a QA tester would. Real-time play can be paused.
- **Luau.** New `input`, `physics` (raycasts, impulses, velocity) and `character` libraries, and an
  `on_contact(a, b, speed)` callback.
- **Sandbox.** A procedural mannequin player, a test course (stairs, ramp, ledge, a stack of boxes), and every
  object given a body. Click the window to play; F1 gives you the free fly camera back.
- **Docs.** New `docs/physics.md` and `docs/gameplay.md`, this changelog and the developer guide.

Known gaps: no animation yet (the mannequin slides), no joints, vehicles, triggers or ragdolls; physics bodies are
not streamed.

## M1c: Image quality and world tools (2026-12-10)

- **Temporal upscaling and anti-aliasing.** The scene renders at 75% resolution with sub-pixel jitter and motion
  vectors, then our own TAAU shader rebuilds full resolution. MetalFX is available as an option but was slower on
  the development Mac. This removed the specular shimmer and cut the GPU cost per frame by about 40%.
- **Debug views** for `look` and the window: albedo, normals, material, lighting only, shadow cascades, LOD
  levels and wireframe.
- **`look` from any camera** (`camera: {pos, target}`) without moving the game camera. Shots report their GPU time.
- **`query` and `edit` MCP tools.** Find entities by name, distance or type; change the world in atomic batches
  that are saved back to the scene file, with 32 levels of undo.
- **Lesson learned.** The window's GPU time at 60 fps is inflated because Apple GPUs lower their clock when they
  have spare time. Compare settings with the GPU time `look` reports instead.

## M1b: Light (2026)

Physically based sky and atmosphere (Hillaire 2020), time of day with a moving sun, moon and stars, cascaded sun
shadows, sky lighting and reflections, fog and haze, HDR rendering with eye-like auto exposure, bloom and AgX
tonemapping. Light uses real units (lux, cd/m²).

## M1a: 3D and models (2026)

Reverse-Z 3D renderer with PBR materials, glTF/FBX/OBJ import with automatic LODs, frustum culling, live-reloading
scene files, and a fly camera.

## M0: Foundations (2026)

Metal rendering layer, Slang shaders with hot reload, flecs entity system, Luau scripting, job system, file
watching, and the MCP server with `status`, `look`, `logs`, `run` and `docs`.
