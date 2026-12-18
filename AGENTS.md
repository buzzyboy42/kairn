# Kairn engine — notes for Codex and other agents

Kairn is a C++/Metal engine for realistic first- and third-person open-world games, built to be driven by an AI
through MCP. **Read `CLAUDE.md` in this folder before working**: it is the full set of working notes (build, every
system's checks, layout, rules) and applies to you too. Per-system reference: `docs/*.md`, also served live by the
`docs` MCP tool.

## Rules that matter most

- **Audio: the user wears headphones.** Before any test that can make sound, mute:
  `run {"code": "audio.settings({mute = true})"}`. Never play test tones audibly. Unmute
  (`audio.settings({mute = false})`) before you stop an engine you started. Mute is not saved between runs.
- **Games must be original.** No recreations of existing games, characters, logos, music or levels, even renamed.
- Don't commit, push or delete outside what the task needs (the repo is not under git). Ask before downloading
  anything.
- Keep `projects/openworld`'s render scale at 0.67.
- Engine rules (from CLAUDE.md): entity fields are parsed only in `engine/world/props.cpp`; no platform code outside
  `engine/rhi/<backend>` and `engine/app`; new script APIs go in `docs/scripting.md`, new props in `docs/scene.md`;
  error messages give file:line, the problem and a hint.

## Connecting to the engine

The `kairn` MCP server (`http://127.0.0.1:7777/mcp`) is only up while the engine runs. If its tools fail to connect,
ask the user to start it (`tools/run.sh projects/<game>` in a terminal), or start it yourself in the background.
From a shell, `tools/mcp_call.py <tool> '<json>'` calls the same tools (`--image shot.jpg` saves a `look`).

Tools: `status` (check after every change), `look` (screenshot from any camera), `query`, `edit` (atomic, saved,
undoable), `play` (test-play with scripted input), `run` (Luau), `logs`, `docs`. A person may be editing the same
world in the engine's editor: `status` says `editor: on`, and undo is shared.

Check ground heights with `terrain.height(x, z)` before placing cameras or entities (openworld's town is at y ≈ 98).

## Making a new game

1. Copy the sample project: `cp -R projects/sandbox projects/<game>` and set `"name"` (and `"title"`) in its
   `project.json`.
2. Run it: `tools/run.sh projects/<game>`. Everything in the project is a watched text file:
   - `world/scene.json`: entities and environment (`docs/scene.md`, `docs/world.md` for terrain, roads, cells)
   - `scripts/main.luau`: game logic (`docs/scripting.md`)
   - `ai/brains`, `ai/actions` (`docs/ai.md`), `anims/*.json` (`docs/animation.md`), `cutscenes/*.json`
     (`docs/cinematics.md`), `ui/*.rml` (`docs/ui.md`), `assets/` models (.glb .gltf .fbx .obj)
3. Build it up with `edit` and file edits; after each step check `status`, `look` at it, and `play` it.
   `projects/openworld` is a full example (town, traffic, police, missions) to read for patterns.
4. Ship: `tools/package.sh projects/<game>` makes a signed Mac app in `dist/` (`docs/shipping.md`).
