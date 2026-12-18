# Missions

Missions are project Luau, not engine code. openworld has a small framework, `scripts/mission.luau`, that runs
missions written as tables in `scripts/missions/`. Copy both into a new project to reuse them. The engine pieces they
use are covered elsewhere: `cutscene.play` and `on_cutscene` (cinematics), entities (`world.spawn`), brains (ai),
`vehicle.pursue` (vehicles) and `combat.state` (combat).

## How a mission plays

1. **Start.** A yellow marker (a disc and a beam of light) stands at each mission's `start`. The HUD points at the
   nearest mission not yet passed. The player starts the mission by walking into its marker on foot, alive and with
   no stars.
2. **Intro.** `setup(m)` spawns what the intro films, then the `intro` cutscene plays. When it ends (or Space skips
   it), the first step begins and the title shows.
3. **Steps.** Each step has `enter(m)` and `update(m, dt)`. `update` returns one of:
   - nothing, to stay;
   - `"next"`;
   - the name of a step;
   - `"pass"`.
   A step with a `checkpoint` saves the place to retry from, along with a copy of `m.vars`, and shows "Checkpoint".
4. **Fail.** The mission fails when `check(m)` returns a reason, when a step calls `m:fail(reason)`, or when the
   player dies or is arrested (main.luau calls `mission.fail`). The screen shows "MISSION FAILED" and the reason, and
   everything the mission spawned is removed. Once the player is back on their feet, E retries from the last
   checkpoint, or from the start if there is none. After 15 s the mission is dropped and the start markers return.
5. **Retry.** The stars are cleared and `m.vars` is set back to the checkpoint's copy. The player is placed at the
   checkpoint's `pos`, in their car if it says `car = true`. The step's `enter` then runs with `m.retry = true`,
   which is the cue to respawn what the earlier steps had set up.
6. **Pass.** The screen shows "MISSION PASSED", the mission joins `mission.done` (saved with the game), and the
   start markers return after 8 s. A passed mission can be played again.

## A mission file

```lua
local M = {
    id = "tail", title = "Tail Job",
    start = { 96, -6 },            -- x, z of the start marker
    intro = "tail_intro",          -- cutscenes/tail_intro.json (optional)
    steps = { "tail", "hideout" },
}
function M.setup(m) m:spawn("car", { model = "assets/car.glb", ... }) end   -- before the intro
function M.check(m) if not m:alive(m:name("car")) then return "The car is gone." end end
M.tail = {
    enter = function(m) m:objective("Follow the sedan.") end,
    update = function(m, dt) if m:dist(m:name("car")) > 160 then return m:fail("You lost him.") end end,
}
M.hideout = {
    checkpoint = { pos = { 360.5, -222.5 }, rot = -34, car = true },
    enter = function(m) if m.retry then --[[ respawn the sedan ]] end end,
    update = function(m) if m:alive_count(m.vars.crew) == 0 then return "pass" end end,
}
return M
```

Add it with `M.add(require("scripts/missions/<file>"))` at the end of `scripts/mission.luau`.

## The run (`m`)

| Field or method | What it does |
|---|---|
| `m.vars` | The mission's own state. A checkpoint copies it, and a retry restores the copy. |
| `m.step`, `m.time`, `m.retry` | The current step, seconds spent in it, and whether a retry entered it. |
| `m.wanted` | `scripts/wanted.luau` (`.level`, `.raise(n)`). |
| `m:spawn(name, props)` | Spawns `<id>_<name>` and returns that full name. Everything spawned is removed when the mission ends. |
| `m:name(name)`, `m:destroy(name)` | The full name; removes an entity early. |
| `m:mark(id, {x, z}, color?)`, `m:unmark(id)` | A marker on the ground (yellow by default). |
| `m:objective(text, {x, z}?)` | The HUD objective line, and where its minimap blip and distance point. |
| `m:near({x, z}, r)`, `m:here()` | Whether the player (or their car) is within r on the ground; their position. |
| `m:driving()`, `m:in_car(name)` | Whether the player is in a car, or in that car. |
| `m:alive(name)`, `m:alive_count(names)`, `m:dist(name)` | For fights and tails. |
| `m:show(big, sub, seconds)` | Big centred text. |
| `m:fail(reason)`, `m:pass()` | End the mission from inside a step. |

## From the MCP

`run` can reach the framework through `game.mission`:

| Call | What it does |
|---|---|
| `game.mission.status()` | Returns `{state, mission, step, time, vars, checkpoint, objective}`. `state` is idle, intro, running, failed or passed. |
| `game.mission.list()` | Lists each mission and whether it is done. |
| `game.mission.start(id)` | Starts a mission without walking to its marker. |
| `game.mission.retry()` | The same as pressing E after a failure. |
| `game.mission.reset()` | Drops the mission. |

Saving a mission file hot-reloads the scripts, and the reload drops a running mission, so edit between test runs.
Mute before testing (`audio.settings({mute = true})`). To skip an intro, call `cutscene.stop()` in `run` after the
first frame.

## openworld's missions

| Mission | Start | What happens | Checkpoint | Fails |
|---|---|---|---|---|
| Lakeside Pickup (`lakeside`) | (-6, 14) | Drive to the boathouse, take out its crew of three, grab the package (2 stars), lose the cops, deliver it to the lock-up at (-38, 30). | Arriving at the boathouse, in the car | Death, arrest |
| Tail Job (`tail`) | (96, -6) | A sedan leaves Church Street 5 s after the intro and is driven by `vehicle.pursue` ("follow") to a hideout by the tower. Follow it without being seen. Take out his crew of four, steal the sedan and drive it to the lock-up. | At the hideout, in the car | Too close (under 15 m for 3 s), lost (over 160 m for 6 s), the sedan destroyed, death, arrest |
| Collections (`collections`) | (-30, 10) | Marco on Mill Street punches back (`vars.brawl`). Below half health he gives up, cowers and drops the money. Take it, then three friends with bats (`street_bat`) run in. Take the money to the church at (60, -4). | Taking the money, as the friends arrive | Marco dead before he pays, death, arrest |

Intros are `cutscenes/lakeside_intro.json`, `tail_intro.json` and `collections_intro.json`, with lines from Ray.

## Limits

- A mission can't be saved halfway: loading a save drops the mission, and only `mission.done` is kept.
- One mission runs at a time, and a start needs no stars.
- Checkpoints place the player but don't restore their health or ammo.
