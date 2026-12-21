# Kairn — Plan

An LLM-first engine for realistic third- and first-person games (open-world crime games, sports).
Native macOS first (Metal), Windows second (D3D12). Built so Claude (or any LLM) and human devs
work on the same project side by side.

## Principles

1. **Files are the source of truth.** Cells, prefabs, AI behaviors, scripts and shaders are small text
   files. The engine hot-reloads them. The editor writes the same files. Everything diffs in git.
2. **The MCP is eyes and hands, not a second API.** A handful of tools to observe and drive the running
   engine. Editing happens with normal file tools.
3. **Token economy.** Terse text output, small screenshots by default, diffs ("new since last call"),
   readable entity paths, docs pulled on demand, errors with file:line + cause + hint.
4. **Verifiable.** Every milestone ends with something Claude can confirm via `look` / `play` / `engine test`.
5. **Scalable from day one.** Dev machine (A18 Pro, 8 GB) is the mid tier. Upscaling is mandatory;
   memory budgets are enforced, not hoped for.

## Stack

| Layer | Choice |
|---|---|
| Language / build | C++20 (+ Objective-C++ in the Metal backend), CMake + Ninja |
| Platform | SDL3 (window, input, gamepad) |
| Graphics | Own thin bindless-first RHI. Backend 1: Metal 4. Backend 2: D3D12 |
| Shaders | Slang → MSL / DXIL. Compiled at runtime in dev (hot reload), precompiled for shipping |
| ECS | flecs (reflection → JSON, query DSL) |
| Scripting | Luau (typed, sandboxed, `luau-analyze` for static checks) |
| Editor | In-engine (Tab), Dear ImGui drawn through the RHI; every action is an MCP `edit` op |
| Physics | Jolt |
| Navigation | Recast/Detour |
| Animation | Own (glTF clips sampled and blended on the job system, GPU skinning): ozz needs an offline conversion step that breaks hot reload |
| Audio | miniaudio + Steam Audio |
| Model import | fastgltf (glTF), ufbx (FBX), meshoptimizer |
| UI / HUD | RmlUi (HTML/CSS) |
| Networking | ENet (reliable and unreliable channels over UDP; MIT) |

## MCP surface (target: 8 tools)

| Tool | Purpose | Milestone |
|---|---|---|
| `status` | One-screen summary + only new errors | M0 |
| `look` | Small screenshot from any camera, debug views | M0, M1c |
| `logs` | Filtered log lines with file:line | M0 |
| `run` | Execute Luau in the engine | M0 |
| `docs` | Search engine docs | M0 |
| `query` | Search world entities, compact tables | M1c |
| `edit` | Batched, undoable world edits written back to files (scene, cell files, terrain, streaming) | M1c, M3a |
| `play` | Scripted input in fixed steps, pause/resume, reset; returns a timeline | M2 |

## Systems

- **Lighting**: PBR, GPU-driven visibility-buffer renderer, physically based sky/atmosphere (Hillaire),
  time of day, cascaded → virtual shadow maps, probe GI (DDGI) with HW ray tracing + software fallback,
  RT reflections (high tier), volumetric fog (froxels), TAA + MetalFX, auto exposure, AgX, bloom, DOF, motion blur.
- **Volumetric clouds**: weather-map driven raymarched clouds, temporal reprojection, cloud shadows; tied to weather.
- **Water**: FFT ocean cascades, shallow-water heightfield sim, buoyancy into Jolt, foam/wakes, refraction, caustics, underwater fog.
- **Models**: glTF/FBX import → cooked format (meshlets, auto LODs, BC7). Procedural builders: spline roads,
  footprint buildings, scatter. Blender MCP for hand modeling.
- **Streaming**: world grid cells (one file each), async IO (MTLIOCommandQueue / DirectStorage), distance+velocity
  priority, HLOD proxies, texture mip streaming, memory budget manager.
- **AI**: streamed navmesh + traffic lane graph, perception, utility-AI brains (one Luau file per action with
  `score()`/`run()`), schedules, AI LOD (full / simplified / virtual).
- **Physics**: Jolt rigid bodies, character controller, vehicles, ragdolls, triggers, deterministic mode.
- **Audio**: mixer bus graph, HRTF/occlusion/reverb, RPM-driven engine audio, ambient zones, streaming music.
- **Additions**: animation (blend trees, state machines, IK, root motion → active ragdoll), terrain, weather,
  HUD/UI (RmlUi), profiler, save system, cinematic cameras.

## Roadmap

| | Milestone | Done when |
|---|---|---|
| M0 | Foundations: build, window, Metal RHI, jobs, file watching, flecs, Luau, MCP (status/look/logs/run/docs) | Claude connects and screenshots a triangle |
| M1 | Looks real: glTF import, PBR, sky, sun shadows, upscaling, time of day, `query`/`edit` | A Poly Haven scene looks photographic |
| M2 | Playable: Jolt, character controller, 3rd/1st person cameras, input, `play` | Claude walks a character around via `play` |
| M3 | Open world: cells, streaming, HLOD, terrain, procedural roads/buildings, editor v1 | Drive 4 km² hitch-free within budget |
| M3a | Instanced drawing, terrain (CDLOD, procedural material, collision), scatter, cells + async streaming, GPU pass profiler | Cross a 4 km² forested terrain at 40 m/s with no hitches (done) |
| M3b | Procedural roads (splines that flatten and paint the terrain) and footprint buildings; HLOD proxies for far cells | A road network with a town, drawn to the horizon within budget (done; re-check 60 fps on a cool machine) |
| M3c | Editor v1: in-engine selection, gizmos and an outliner over the same `edit` ops | A person builds a street by hand without touching JSON (done) |
| M4 | Lighting pass 2: GI, RT reflections, volumetric fog, clouds, weather | |
| M4a | Hardware ray tracing in the RHI; DDGI probe GI (2 cascades) with a software fallback | A town street in shade gets warm bounce light instead of flat blue sky light, for about 2–3 ms of GPU time (done: ~2.5–3 ms on the A18 Pro; 60 fps at 1440p needs scale 0.6 there) |
| M4b | Reflections: ray-traced where supported, screen-space fallback | Windows and glossy surfaces reflect the town, including off screen, for about 1–2 ms (done: ~0.8 ms on a street, ~2 ms with shop windows filling the view) |
| M4c | Volumetric clouds, volumetric fog, weather | Clouds that move and cast shadows, sun shafts through fog, and a rain storm that makes the streets wet and reflective, switchable from Luau, for about 3 ms (done: clear sky ~0.5 ms, full storm ~2.8 ms in the openworld window) |
| M5 | Life: animation, navmesh, AI brains, pedestrians, traffic, vehicles | |
| M5a | Skeletal animation: glTF skins and clips, GPU skinning, blending, an `animation` prop | The player idles, walks and runs with blended animation, and a crowd of 100 animated characters costs under 1 ms of CPU and GPU time (done: 100 mannequins cost 0.15 ms of CPU, with no measurable GPU change) |
| M5b | Navigation and AI brains: Recast/Detour navmesh per cell, utility-AI brains in Luau, pedestrians | Pedestrians walk the town's streets and sidewalks, avoid each other and the player, and their behavior is one editable Luau file per action (done: 40 pedestrians in the openworld town for about 0.5 ms of CPU; tiles stream around the camera rather than per cell) |
| M5c | Vehicles and traffic: Jolt vehicles, a drivable car, a lane graph from roads, AI drivers | The player drives a car through town while AI cars follow the roads, stop at junctions and avoid collisions (done: 14 AI cars on openworld's 3.9 km of road for about 1 ms of CPU; also animated characters in ray-traced reflections and GI) |
| M6a | Water: FFT wave cascades, a `water` prop for lakes and oceans, refraction, absorption, foam, caustics, underwater fog; buoyancy in Jolt, wading and swimming, no navmesh under water | A lake in openworld reflects the town and the sky (ray traced), the player can wade and swim in it, a crate floats and a car driven into it floats then sinks, for under 2 ms of GPU time (done: 1.0 ms GPU at 1715x965 internal on an A18 Pro, 0.3–0.5 ms CPU) |
| M6b | Audio: miniaudio mixer and buses, 3D sound (Steam Audio HRTF, occlusion, reverb), engine sound from vehicle RPM, footsteps, ambience zones, streamed music | done: all of these, checked from captured mixes (direction, occlusion behind the boathouse, reverb in town, engine pitch vs rpm); about 0.15 ms main-thread CPU and 8% of the audio thread |
| M7 | Game framework: what every game needs on top of the world | |
| M7a | Game UI: RmlUi (HTML/CSS-like documents) drawn by the renderer, Luau data bindings, a `ui` library, fonts, input routing | A project shows a HUD (health, speed, a minimap) and a pause menu written as RML/RCSS files that hot-reload, driven from Luau, checked with `look`; under 1 ms of CPU and GPU (done: openworld HUD + menu, about 0.1 ms CPU with the script, GPU below noise) |
| M7b | Save system: snapshots of the world, the player, cars and script state to files, load and continue | Save in openworld mid-drive, quit, start again, load: the car, the player, the time of day and a script's counters come back as they were (done: car position, velocity and driver, time and weather, a spawned crate, a destroyed entity, the script's counters; 8 ms to write, 60 ms to load) |
| M8 | Windows: D3D12 backend, DirectStorage (needs a Windows PC to test on) | In progress: builds and smoke-tests on GitHub Actions on every push (2026-12-17); D3D12 backend renders the sandbox on WARP, Windows zip in the 0.1.0 release (2026-12-21). Left: real GPUs, DXR ray tracing, packaged games, DirectStorage |
| M9 | Vertical slice: small open-world district | |
| M9d | Cinematics: camera shake, scripted shots with blends, fades, letterbox, subtitles, and cutscenes as JSON files (spline camera paths, look-at, actor events, skipping); `look` storyboards | The mission opens with a cutscene that Claude wrote and checked with storyboards; it can be skipped, and play resumes facing the way the last shot looked (done: under 0.01 ms a frame) |
| M9c | Combat and a first playable loop: `health`/`weapon`/`attach` props, hitscan guns that know the bone they hit, deaths as ragdolls, an upper-body aim layer and over-the-shoulder aiming, effects, gunshot sounds, AI hearing; in openworld, fleeing and cowering pedestrians, a gang, a wanted level with police, and one mission | The player takes a mission from a marker, drives to the lake, shoots it out with a crew, grabs a package, loses the police and delivers it; dying or an arrest respawns them (done: the mission played through end to end; a three-star gunfight with 40 fleeing pedestrians adds about 0.2 ms of CPU) |
| M9b | Heavier, active ragdolls: muscles (joint motors) that tense and fade, staggering with a balance controller, get-up clips from the back and front, joint friction, buoyancy, a gentler bonnet wrap | A knock is caught on the feet and a harder one knocks over; a car at 40 km/h wraps the body onto the bonnet and lands it about 13 m on; bodies float; they get up with a clip (done: 40 knocked down at once cost 2.3 ms of physics and 0.09 ms of ragdoll work) |
| M9a | Ragdolls: body plans fitted to any skeleton and mesh, Jolt ragdolls, knocked down by cars and hard falls, getting up by blending back into animation, a `ragdoll` prop and library | A car driven into a pedestrian in openworld knocks them over the bonnet; they tumble, lie still and get up; a long fall does the same; 40 at once stay within budget (done: 13 bodies for the mannequin; 40 limp at once add about 2 ms of physics while they fall and 0.2 ms of ragdoll work) |
| M10 | Animation depth (user asked 2026-12-12 for stages M10–M15 in order) | |
| M10a | IK: a two-bone solver, feet that sit on slopes and steps (pelvis drops to the lower foot), the support hand gripping the gun, look-at for heads; hand bones in the mannequin | A character standing across a slope or a step has both feet flat on the ground; the left hand holds the pistol's grip and the rifle's handguard while aiming, walking and turning (done: on a 28 degree ramp the uphill foot rises 12 cm and the hips drop 10 cm; pistols held two-handed at arm's length, rifles shouldered; 0.14 ms for 41 characters) |
| M10b | Animation graphs: states, transitions on parameters and triggers, blend spaces, layers with bone masks (additive or override), set from Luau; root motion from clips into the character | A graph file drives openworld's player and pedestrians (locomotion, aiming, waving while walking), and a dive clip moves the character with its own root motion (done: 41 characters on `anims/humanoid.json`, 0.25 ms; the dive travels 2.6 m in 1.2 s; pedestrians wave at the player while walking) |
| M10c | Real clips: directional locomotion (strafe and backpedal while aiming), aim poses per weapon, reload, recoil, turn in place | The player strafes around a target while aiming, reloads with a visible magazine swap, and the gun kicks when fired (done: strafe/backpedal blend space at 2.2 m/s aiming, turn steps, magazine dropped and replaced by the support hand, pistol kick peaks at 7 degrees after 50 ms) |
| M11 | Gameplay | |
| M11a | Pursuits: police and gang cars that chase, ram and box in the player, occupants who get out and fight or shoot from the car | At two stars police cars chase the player through town and try to stop them; losing them works as on foot (done: police cars come by road from 100-170 m, cut in front of the player's car and box it in within about 25 s, officers get out and fight and get back in if the player drives off; two cars that ram at three stars. M11c's Tail Job drives a gang car with the same driver) |
| M11b | Weapons: an inventory of several guns, switching (wheel or keys), pickups and ammo, melee | The player carries a pistol, an SMG and a rifle, switches between them, and picks up ammo from fallen enemies (done: carried weapons on the `weapon` prop, mouse wheel / d-pad / number keys with a 0.5 s lowered swap, `pickup` prop for weapons, ammo, health and armor; NPC guns drop as the player's kind; fists and a bat with guard/punch/swing clips; punched pedestrians sometimes brawl back) |
| M11c | Missions: a mission framework in project Luau (steps, objectives, fail conditions, checkpoints, cutscenes) and two more openworld missions | Three missions play through, each with a cutscene, a fail state and a retry from a checkpoint (done: `scripts/mission.luau` runs mission tables from `scripts/missions/`; Lakeside Pickup, Tail Job (an AI-driven sedan to follow, fails when too close or too far) and Collections (a debtor who fights back, fails if he dies); each played to the end and retried from its checkpoint after dying) |
| M12 | Shipping a game | |
| M12a | Cooked assets: models, textures (compressed, mips) and shaders built ahead of time into a cache, with hot reload still working in development | A cold start of openworld loads from the cache without compiling shaders or decoding textures (done: `build/cooked/`, content-hashed Slang output, models with their meshes, LODs, skin and BC1/BC3/BC5 mip chains, and terrain noise heights; openworld reaches MCP in 0.83 s instead of 4.7 s, shaders 36 ms instead of 2.9 s; `tools/cook.sh` prebuilds everything; hot reload re-cooks only what changed) |
| M12b | Texture streaming under a memory budget: mips loaded by screen size and distance, evicted when over budget | openworld runs within a fixed texture budget with no visible pops at walking and driving speed (done: cooked textures start at 128 px and stream levels by screen pixels per UV unit (area-weighted UV density per part), 0.6 of a mip early, read in the background and swapped in behind the same handle; `textureBudget` render setting (openworld 64 MB) drops the least-needed levels; approaching at 15 m/s showed no frame coarser than needed; `render.textures()` reports it) |
| M12c | Packaging: a standalone, signed .app per game with its cooked data, no MCP or editor, a launcher screen and settings | A packaged openworld runs on a Mac with no developer tools installed (done: `tools/package.sh` makes `dist/Open World.app`, 66 MB, signed ad hoc or with `--sign`; shipping mode reads only the bundle (cooked files, `game.json`), with no MCP, editor or file watching; a launcher with Play/Settings/Quit and saved quality, resolution, volume and fullscreen; it ran with the repo, Xcode and /Library/Developer blocked by `sandbox-exec`. The first launch on a Mac spends about 9 s in Metal's own shader compile) |
| M13 | Picture polish: depth of field (bokeh, focus from cutscene shots and aiming) and motion blur (camera and per-object) | Cutscene shots have a focus distance and blurred backgrounds; fast car shots blur the road; each under 1 ms (done: `lens.cpp` + `lens.slang`; camera `aperture`/`focus`, shot `aperture` and `focus` (metres or an entity), autofocus on the screen centre, aiming opens the lens in openworld; motion blur from the TAA motion vectors with a shutter setting; at 1080p depth of field 0.5-0.93 ms, motion blur 0.34-0.7 ms; `look` after `play` shows the last step's motion) |
| M14 | Scale: AI levels of detail (full / simplified / virtual for far pedestrians and cars), daily routines for pedestrians | The town holds several times as many people and cars for the same CPU, and they go home at night (done: `Simplified` tag, no controller or physics vehicle, crowd- or lane-driven, brains at a quarter rate; virtual people and cars without entities; `population.routine` homes and workplaces from buildings, `npc:routine()`/`npc:go_inside()`; openworld 160 residents + 40 cars at 3.52 ms CPU vs 40 + 14 at 3.49 ms before; 149 of 160 indoors at 1:00) |
| M15 | Multiplayer: client-server networking, entity replication with prediction, players in one world, saves on the host | Two copies of the engine share openworld: both players walk, drive and see each other (done: ENet 1.3.18, `engine/net`; host-authoritative world, clients own their character and the car they drive; 20 Hz state packets with 100 ms interpolation and `Remote` kinematic followers; spawns, seats, damage, environment reliable; `--host`/`--join`, `net` library, `on_net`; client saves refused; tested with two copies on one Mac: walking, driving both ways, shooting both ways, leave/rejoin, host quitting; ~34 KB/s to a client, under 0.2 ms) |

## Portability rules

- No Metal / Cocoa / Objective-C outside `engine/rhi/metal/` and `engine/platform/`.
- Shaders only in Slang. Engine code talks to `rhi::Device`, never to a backend.
