# MCP tools and workflow

The engine serves MCP at `http://127.0.0.1:7777/mcp` while running (`--port` to change).

## Workflow

1. `query` to find entities, `edit` to change them (saved to the scene file), or edit files (scene, scripts,
   shaders, models under `assets/`) with normal file tools. The engine hot-reloads files.
2. `status`: did it work? It shows only problems that are new since the last call.
3. `look`: see the result. Keep the default 768 px wide unless detail matters. `camera` looks from anywhere
   without moving the game camera; `view` shows debug buffers.
4. `logs` with `grep` or `since` for detail. `run` for quick live experiments.
5. `play` to test gameplay: scripted input in fixed steps, a timeline back (docs topic "gameplay").

Prefer `edit` or file edits over `run` for anything that should persist: `run` changes live state only.
`status` also shows the active camera, draw/triangle/cull counts, LOD usage, GPU memory and asset state (with how
many models were loaded from the cook cache: docs topic "shipping").

## Tools

- `status`: timing (CPU, render prep, GPU; worst frame and hitches over 25 ms in the last 10 s), GPU, entities,
  draws, streaming (with HLOD proxies), terrain, roads, physics (bodies, characters, vehicles, in water, swimming),
  GI (mode, probes, ray tracing scene, posed animated entities), reflections, weather (preset, clouds, rain, wetness,
  fog), water (bodies, simulated/drawn, CPU ms, patches; the nearest body's level, wind, crest height), audio (output,
  voices: 3D mixed / virtual / occluded, audio-thread load, main ms, listener reverb time and enclosure, peak), ui
  (documents and which are shown, models, draws, CPU ms, whether a modal menu has the input), save (the last write or
  load, restores waiting for entities not loaded yet), ragdoll (how many are limp, bodies, getting up, body plans, ms), combat
  (armed, with health, dead, shots fired, effects alive, noises remembered, ms), cutscene (while one plays: time,
  shot, ms), animation
  (entities, joints, IK chains, CPU ms), ai (brains by action, ms; navmesh tiles/polys/build ms; agents walking/stuck;
  population alive/wanted), traffic (cars/wanted, waiting at junctions, lanes, km of road, junctions), pursuit (cars chasing),
  net (in a multiplayer session: role, peers with round-trip ms, replicated/owned entities, KB/s each way, ms;
  docs topic "multiplayer"), script/shader state, new warnings/errors
- `look {width?, height?, quality?, camera?, cutscene?, view?, profile?, ui?}`: JPEG rendered off-screen (works when the
  window is hidden). The game UI (HUD, menus) is drawn over it, scaled to the shot; `ui: false` leaves it out.
  - `camera {pos: [x,y,z], rot: [pitch,yaw,roll] | target: [x,y,z], fov, aperture, focus}`: this shot only; missing
    fields come from the scene camera. `aperture` (f-number) and `focus` (m, 0 = autofocus) show depth of field.
    Example: `{"camera": {"pos": [10, 4, 10], "target": [0, 1, 0]}}`.
  - Motion blur: a `look` with the scene camera right after `play` shows the motion of `play`'s last step (what the
    window would show); other shots are still.
  - `cutscene {name, at: seconds | [seconds...], cols?}`: the camera of `cutscenes/<name>.json` at those times
    without playing it. Several times tile into one storyboard image (default 4 columns, `width` is the whole
    sheet). Only the camera is at that time: actors, fades and subtitles are as they are now (docs topic
    "cinematics").
  - `view`: `lit` (default), `albedo`, `normals`, `material` (R roughness, G metallic, B occlusion), `lighting`
    (white materials), `shadows` (cascades tinted red, green, blue, yellow; grey = beyond shadow range), `lod`
    (green 0, yellow 1, orange 2, red 3), `wireframe`, `gi` (probe light only: bounced light on white materials), `reflections` (traced reflections in
    color over the scene in dim grey).
  - The reply ends with the shot's GPU time. `profile: true` adds GPU time per pass (sky, shadows, scene,
    upscale, exposure, bloom, tonemap, and the gi, reflect, clouds, fog and rain passes) and draw counts: where the frame time goes.
- `query {name?, near?, has?, limit?, env?}`: entities as `name source what [pos]` (source: `scene` = from the
  scene file, `cell 3_-2` = from that cell file, `script` = spawned at runtime). Terrain scatter is unnamed and not
  listed. `name` is a glob (`lamp_*`); `near [x,y,z,r]` sorts by distance;
  `has` = model | primitive | camera | material. One exact name returns its full props; `env: true` the environment.
- `edit {ops, live?, undo?, redo?}`: change the world atomically: every op is validated first, and if one fails nothing
  changes. Ops:
  - `{op: "set", name, props}` merges props (nested `material`/`camera` merge too; `null` removes a field)
  - `{op: "spawn", name, props}`, `{op: "destroy", name}`
  - `{op: "copy", name, as, props?}` duplicates `name` as `as`, then applies props
  - `{op: "env", props}` merges environment settings
  - `{op: "terrain", props}` / `{op: "roads", props}` / `{op: "streaming", props}` merge those scene sections
    (props null removes the terrain / all roads); docs topic "world"
  - `cell` on spawn/copy: `true` = the cell file at `props.pos`, `[cx, cz]` = that cell (also reaches entities in
    unloaded cells)

  Edits are written to the file each entity lives in (the scene file or its cell file; reformatted, comments
  removed) and reloaded at once, so they persist. Script-spawned entities can only change live. `live: true`
  changes the running world without saving. `undo: true` reverts the last edit, every file it wrote (32 kept;
  refused if a file was changed by hand since); `redo: true` re-applies an undone one (cleared by a new edit).
  The in-engine editor (Tab, docs topic "editor") runs these same edits and shares the undo history, and `status`
  shows `editor: on, selected X` while a person is editing. Batches of more than 8 ops reply with counts ("spawned 62 in 4
  files").
- `play {input?, seconds?, watch?, sample?, reset?, look?, pause?}`: run the game with scripted input, e.g.
  `{"input": [{"for": 2, "move_y": 1}, {"jump": 1}]}` (any input action: `{"aim": 1, "fire": 1}` shoots). Returns sampled positions/speeds of the player (or `watch`
  entities), jumps, landings, impacts and script output. Repeatable; `reset: true` restarts from the scene file.
  `pause: true` alone pauses real-time play (`false` resumes). Details: docs topic "gameplay".
- `logs {level?, since?, grep?, limit?}`
- `run {code}`: Luau in the engine. Bare expressions return their value.
- `docs {query?}`: these pages

## Performance numbers

`status` reports the window's GPU time, but while the frame rate is capped by vsync the GPU lowers its clock to
fill the frame, so that number overstates the cost. To compare settings, use the GPU time `look` reports (it renders
back to back) and average a few shots.
