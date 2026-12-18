# AI: brains, actions, navigation, pedestrians

NPC behavior is Luau files in the project: one file per brain (which actions an NPC has) and one file per action
(what it does). Edit any of them while the engine runs; every NPC with that brain reloads it.

```
ai/brains/pedestrian.luau     -- { actions = {"stroll", "pause", "notice_player"}, vars = {...} }
ai/actions/stroll.luau        -- { score, start, update, stop }
ai/actions/pause.luau
ai/actions/notice_player.luau
```

## Giving an entity a brain

The entity needs `character` (it walks with the character controller) and usually `animation: "locomotion"`:

```json
"guard": {"model": "assets/mannequin.glb", "pos": [3, 0, 4], "ground": true, "character": {},
          "animation": "locomotion", "brain": {"type": "wanderer", "vars": {"wander_radius": 5}}}
```

`brain` is a brain name, or `{type, vars}`; `vars` override the brain file's defaults for this entity.
`"brain": null` removes it. Changing the prop restarts that NPC's brain (fresh memory).

## Brain files

```lua
-- ai/brains/wanderer.luau
return {
    actions = { "wander", "rest", "greet_player" },   -- files in ai/actions/
    vars = { walk_speed = 1.3, wander_radius = 8 },  -- defaults, read as npc.vars.<name>
}
```

## Action files

```lua
-- ai/actions/rest.luau
return {
    score = function(npc) return npc.last == "wander" and 0.5 or 0.05 end, -- 0..1: how much it wants to do this
    start = function(npc) npc.memory.rest_for = 2 + math.random() * 4 end,  -- optional
    update = function(npc, dt)                                             -- "running" or "done"
        if npc.time > npc.memory.rest_for then return "done" end
        return "running"
    end,
    stop = function(npc) end,                                              -- optional: interrupted or done
}
```

Every 0.25 s each NPC scores all its actions and switches to the best one if it beats the current one by more
than 0.1. When an action returns `"done"`, the NPC chooses again at once. Only `update` runs every frame.

### npc

- `npc.name`, `npc.vars` (brain defaults + the entity's vars), `npc.memory` (a table that lasts until the brain
  restarts), `npc.time` (seconds in the current action), `npc.action`, `npc.last` (the previous action).
- `npc:pos() -> {x, y, z}`
- `npc:move_to(target, speed?)`: walk along the navmesh to a position or an entity name (speed m/s, default
  `vars.walk_speed` or 1.4; above the character's `speed` it runs, at the speed asked). Calling it again re-plans.
- `npc:stop()`, `npc:arrived()`, `npc:moving()`, `npc:stuck()` (no progress for 3 s, or no path).
- `npc:distance(target) -> m` (position or entity name; `math.huge` if missing).
- `npc:nearby(radius) -> {{name, dist, player}, ...}`: characters within radius, nearest first.
- `npc:player() -> name | nil`
- `npc:random_point(radius, center?) -> {x, y, z}`: a reachable navmesh point off roads (center defaults to the npc).
- `npc:face(target)`: turn toward a position or entity.
- `npc:play(clip, opts?)`, `npc:clip_done()`, `npc:restore_animation()`: one-shot clips (docs topic "animation").
- `npc:heard(kinds?, maxAge = 10) -> {kind, pos, by?, age, dist} | nil`: the newest noise it heard, optionally only
  of these kinds (`"gunshot"` or `{"gunshot", "death"}`). Shots and deaths make noises; `ai.noise` makes others.
- `npc:can_see(target, range = 80) -> bool`: nothing between its eyes and the target (entity or position).
- `npc:aim(target | nil)`, `npc:fire(target) -> shot`, `npc:health() -> combat.state`: its gun and health (docs topic
  "combat").
- `npc:routine() -> {activity, goal, inside, place?, home?, work?} | nil`: where its day takes it now (a population
  with `routine`; nil otherwise). `activity` is "home", "work", "lunch" or "out"; `goal` is a building's door when
  `inside` is true, else a point to stroll to. See "Daily routines" below.
- `npc:go_inside()`: at its door (within 4 m of `goal` with `inside` true), it goes in: the entity is removed next
  frame and the person lives on indoors. An error says why not (no building now, or how far the door is).

A dead character's brain stops (the `Dead` tag). A killed pedestrian stops counting for its population area: another
spawns out of sight, and the body is removed after 90 s or when the player is far away.

The `nav`, `ai`, `world`, `character` and `anim` script APIs (docs topic "scripting") are available too.

### Errors

A script error stops that brain type (every NPC with it) and logs `entity: message @ ai/actions/x.luau:line`;
saving a fixed file restarts it. A missing brain or action file is logged once. `ai.state(name)` in `run` shows an
NPC's action, scores, memory and any error. Each NPC gets 20 ms per step at most.

## Navigation

The navmesh is built by Recast in 32 m tiles within about 110 m of the camera, from the same static collision the
physics uses (terrain, buildings, static bodies), so it always matches what characters collide with. Tiles rebuild
when the static collision in them changes (cells streaming in, edits, terrain changes). Ground steeper than 45° and
steps over 0.45 m are not walkable, and neither is ground more than 0.5 m under a `water` body (tiles rebuild when
water is added, moved or removed).

Road surfaces (the terrain's road mask) are a separate "road" area: paths cost three times as much there, so
pedestrians keep to verges and sidewalks and cross where it is short. `nav.random_point` skips roads unless asked.

DetourCrowd steers every walking NPC: path following, smoothing, and avoiding other NPCs and the player. Its velocity
becomes the character's move input; the character controller still does the moving (slopes, steps, collisions).
Off the navmesh (no tile built there yet), an NPC walks straight at its goal.

- `nav.debug(true)` shows the navmesh as an overlay entity `navmesh_debug`: green ground, orange road.
- `nav.path(from, to)` returns the path's corners (or nil), handy for checking reachability.
- `status` shows `navmesh N tiles (building, polys, ms/tile) | agents, walking, stuck`.

## Pedestrians: the population prop

An entity with `population` keeps characters walking near the camera inside an area:

```json
"townsfolk": {"pos": [20, 0, 40], "population": {"count": 160, "radius": 160, "routine": true, "brain": "pedestrian"}}
```

- `count` (0-1000): without `routine`, how many to keep alive while the camera is near the area; with `routine`, how
  many people live in it.
- `radius` (m): the area around the entity's position.
- `brain`: name or `{type, vars}`, as above. `model` (default `assets/mannequin.glb`), `animation`.
- `routine` (default false): daily routines, below.
- `full` (m, default 40): members nearer the camera are full characters; beyond it they are simplified.

Members are spawned on the navmesh (off roads) within 90 m of the camera, and once the area has been filled no
closer than 35 m, so they do not appear in front of the player. They are removed beyond 130 m. Each gets a random
tint. Members are ordinary runtime entities named `<entity>_<n>` (query, `ai.state` and `world.get` work on them);
they are never saved. Changing the prop respawns all of them.

### Levels of detail

A person is one of three things, by distance from the camera:

| level | where | what it is |
|---|---|---|
| full | within `full` m (40), or near the player's line of fire while they aim (150 m) | a character with a controller in physics; brain every frame |
| simplified | out to 130 m | the same entity tagged `Simplified`: no controller (the crowd agent moves it, on the ground), its brain steps a quarter as often |
| virtual | beyond that, or indoors (routine areas only) | no entity: a record that walks straight between places, twice a second |

Turning simplified and back is seamless: same entity, same brain and memory, and a promoted character starts at the
speed it was walking. A simplified character still animates (no foot IK), is still avoided by the crowd and by cars,
and can be shot (its bones are tested; a hit makes it full). Status: `population 91/160 (12 full, 79 simplified; 69
virtual outdoors, 0 indoors), 0.03 ms`.

### Daily routines

With `"routine": true`, the area's `count` people live there. Their homes are the pitched-roof `building`s in the
radius, their workplaces the flat-roofed ones, found as their cells load (each building's door is the middle of the
wall nearest the navmesh). A quarter have no workplace. Each person's day, by the sky clock (`render.env().time`):

- home until they leave, between 6:30 and 9:30;
- at work until 16:00-18:30; half go out for lunch (somewhere near work) between 11:30 and 13:30;
- out (strolling) until bedtime, 19:00-23:30; one in ten stay out until 0:00-2:00;
- then home.

When the area is first filled, everyone starts where their schedule puts them: at 2:00 the streets are empty. A
person indoors, or outdoors far from the camera, is virtual. Near the camera they become entities (out of view, or at
the door they come out of), and their brain asks `npc:routine()` where to go: a `routine` action walks to the door
and calls `npc:go_inside()` there. Everything else the brain does (stroll, flee, fight) still runs; "out" and
"lunch" are left to the brain's strolling. Killed people are replaced, out of sight, by someone new.

```lua
-- ai/actions/routine.luau (openworld's): somewhere to be beats strolling
score = function(npc) local r = npc:routine() return r and r.inside and 0.6 or 0 end,
update = function(npc, dt)
    local r = npc:routine()
    if not r or not r.inside then return "done" end
    if npc:distance(r.goal) < 2.5 then npc:go_inside() return "done" end
    ...
```

## Cost

In openworld on an A18 Pro Mac, at 18:36 (everyone out), the whole frame's CPU:

| setup | people (entities) | cars | CPU | physics |
|---|---|---|---|---|
| before levels of detail: 40 people, 14 cars, all full | 40 (40) | 14 | 3.49 ms | 2.17 ms |
| 160 residents, 40 cars, all full (`full` 1000) | 160 (82) | 40 | 4.11 ms | 2.45 ms |
| 160 residents, 40 cars, levels on | 160 (91: 12 full) | 40 (9 full) + 18 virtual | 3.52 ms | 1.75 ms |

Brains cost about 0.25 ms for 90 NPCs, crowd steering 0.2 ms, the population 0.03 ms. Tile builds run on worker
threads (10-35 ms each); collecting their triangles is held to 2 ms of the main thread per frame. `status` shows each
(`ai ... brains, ms | ... stuck, ms | population ..., ms`).

## Limits

- One agent size (radius 0.35 m, height 1.8 m) for the navmesh.
- Roofs and other unreachable tops get navmesh too; random points never reach them (they start from the NPC).
- No off-mesh links (ladders, jumps), doors or dynamic obstacles yet: moving bodies are avoided only by collision.
- Simplified characters don't collide with physics bodies (the crowd keeps them on the navmesh and apart); a car or
  ragdoll passing through one far away doesn't touch it. Shots and the player's aim do find them.
- Virtual people walk in straight lines and ignore one another; they only exist to be in the right place when the
  camera arrives. Indoors there is nothing: buildings have no interiors.
- Routines need `building` entities in the area: pitched roofs are homes, flat roofs workplaces. A routine area with
  no buildings keeps everyone strolling.
