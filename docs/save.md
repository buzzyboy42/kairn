# Saves: saving and loading a game

`save.write("slot1")` writes what play changed to a file. `save.load("slot1")` puts the world back to its start
and replays those changes on top. Scripts add their own state with two functions. Nothing needs registering:
anything that moves, is spawned, or is destroyed during play is already covered.

## What a save holds

| Saved | How it comes back |
|---|---|
| Game clock (`engine.time()`) and the environment: time of day, weather, fog, everything `render.env()` returns | exactly |
| Entities a script spawned (`world.spawn`) | respawned from their full props (model, material, body, brain, ...) |
| Scene and cell entities that move: characters, vehicles, dynamic and kinematic bodies | position, rotation and velocity. Entities in cells that aren't loaded yet are placed when their cell streams in |
| Their `health` and `weapon` (health left, the gun, rounds loaded and spare; no gun if it was lost) | set again with the position |
| Who is driving what | the character gets back in once the car exists |
| Scene and cell entities a script destroyed (`world.destroy`) | destroyed again, and kept destroyed when their cell reloads |
| The main script's own table: `on_save()` returns it, `on_load(data)` gets it back | as JSON: numbers, strings, booleans, lists and tables (no functions) |

Not saved:
- ambient pedestrians (`population`) and AI traffic, which are regenerated around the player;
- scatter and roads, which come from the scene;
- AI brain memory;
- a car's gear and rpm;
- prop changes a script made to a scene entity that doesn't move (`world.set("door", {material = ...})`). Keep
  those in `on_save` and set them again in `on_load`.

## Script API

```lua
function on_save()                 -- called by save.write
    return {health = health, quests = quests}
end
function on_load(data)             -- called after a load has rebuilt the world
    health, quests = data.health, data.quests
end

save.write("slot1", {label = "Harbor, day 3"})  -- -> {slot, file, bytes, entities, spawned, ms}
save.load("slot1")                 -- queued: happens at the start of the next frame
save.list()                        -- newest first: {{slot, label, saved, game_time, bytes}, ...}
save.delete("slot1")
save.dir()                         -- the folder
```

- Slot names are 1-64 letters, digits, `_` or `-`. `save.write()` and `save.load()` with no slot use `"quick"`.
- `save.write` is synchronous and safe to call at any time, even from a menu button while paused. It writes a
  temporary file and swaps it in, so a crash mid-save leaves the old save intact.
- `save.load` checks that the file exists, is a Kairn save and belongs to this project, then queues the load.
  It fails right away, with a message, if the file is missing or wrong. At the start of the next frame the engine:
  1. resets the game (as the `play` tool's `reset` does: the scene is re-applied, script-spawned entities are
     removed, the main script reloads and opens its UI again);
  2. applies the save;
  3. calls `on_load(data)`;
  4. unpauses.

  Code after `save.load()` in the same call still runs in the old world.
- Saves are JSON (readable, about 2 KB for openworld). They live in the user's data folder, not the project:
  `~/Library/Application Support/Kairn/<project>/saves/` on macOS. Save files are never hot-reloaded.

A Save / Load pair in a pause menu (openworld's `ui/menu.rml`):

```lua
save_game = function()
    local ok, info = pcall(save.write, "quick")
    ui.set("menu", {note = ok and "Saved" or tostring(info)})
end,
load_game = function()
    local ok, err = pcall(save.load, "quick")
    if not ok then ui.set("menu", {note = "No save yet"}) end
end,
```

## Checking saves (for Claude)

- In `run`: `save.write("test")`, change things, then `save.load("test")`. Read the results a frame later in
  another `run` call, because the load happens at the start of the next frame.
- `status` has a `save` line once something was saved or loaded: the last write (entities, KB, ms) or load (ms),
  and how many restores are waiting for their entities (cells not loaded yet).
- To see what is in a save, read the file at `save.dir() .. "/test.json"`.
- Test the real thing by quitting the engine, starting it again, and loading.

## Cost

openworld: writing takes about 8 ms (2 KB, with the player in a car, a spawned crate, a removed entity and the
script table). Loading takes about 60 ms, mostly the reset that re-applies the scene and reloads the script. Both
run on the main thread, so a load is one long frame.

## Limits

- One format version (`"kairn_save": 1`). A save from an older engine with a different version is refused with a
  message, not migrated.
- Movable scene entities are matched by name. Renaming one in the scene orphans its saved state, which is skipped.
- A load resets the whole game; there is no partial or streamed load.
- Multiplayer (docs topic "multiplayer"): only the host saves. `save.write` raises on a client, and the host's saves
  leave out the clients' characters.

Code: `engine/save/save.cpp` (snapshot, files, apply, pending restores); `Engine::loadGame` in
`engine/app/engine.cpp`; the Luau `save` library in `engine/script/script.cpp`.
