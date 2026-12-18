# Ragdolls: characters that go limp

Any animated character (a `character` with an `animation` on a rigged model) can become a ragdoll: physics takes
over its skeleton, it tumbles and lands, and when it has lain still for a moment it gets up and its animation
carries on. Bodies are heavy and have muscles: a character that is hit tenses up and reaches out to protect itself,
then goes slack over about a second; a light knock makes it stagger and catch itself instead of falling. No setup is needed. The body comes from the model's skeleton and mesh, and every animated character
reacts to cars and hard falls out of the box. The `ragdoll` prop tunes or turns this off.

## When it happens

| Trigger | Default | Prop field |
|---|---|---|
| Struck by a car or another moving body at least this fast (the other body's speed toward the character, so walking into a parked car doesn't count) | 5 m/s | `impact` (0 = never) |
| Falling at least this fast while in the air (about 10 m of drop) | 14 m/s | `fall` (0 = never) |
| A script: `ragdoll.start(name, ...)` | | |

A struck character is swept off its feet by what hit it: its legs and pelvis go at the striker's speed and its chest
and head more slowly, so it wraps onto a car's bonnet and is carried or thrown ahead rather than slipping under the
bumper or flying off like a ball. A car at 40 km/h that brakes leaves the body about 13 m from where it was hit.
A hit below 1.6 × `impact` (8 m/s by default) is a knock, not a hit: the character staggers (see below).
Characters in a vehicle can't become ragdolls.

## Muscles

GTA-style ragdolls don't flop like empty clothes: the body is heavy (little damping, so it swings and tumbles with
its weight), its joints resist a little (friction, scaled to what each joint carries), and its muscles act:
- just after a hit or in a fall, the muscles are tense (`muscle`, default 0.7) and pull the body toward a protective
  pose: the model's `brace` clip if it has one (arms out in front, knees bent), else the pose it was in;
- the tension fades over about a second (time constant 0.45 s) to a slack 0.06, and goes slack at once when the
  body has come to rest, so limbs settle on the ground instead of staying stiff;
- `muscle: 0` gives a fully limp body (joint friction only), as for a character that has died.

Muscle strength 1 at a joint holds what hangs below it out level, twice over. `ragdoll.state(name).tone` shows the
current tension.

## Staggering

A knock (a car under 8 m/s, a shove, `ragdoll.start(name, {stagger = true})`) doesn't knock the character down
outright. For 0.9 s:
- the legs hold the whole body up (strength 6) and the rest of the body holds its pose;
- a balance controller steers the centre of mass back over the feet with limited strength (7 m/s², fading), turning
  the body about its feet, and keeps the trunk upright. It stands in for the catch steps a person would take; the
  feet don't step yet.

If the pelvis tips past about 50°, it has lost its balance: the stagger ends there and it falls, going slack. If it
is still upright and slow when the stagger ends, it catches itself: it is back on its feet within 0.3 s with no
get-up, and `on_ragdoll` gets `event = "recover"`. With the defaults, a 2 m/s shove is caught, and a 4.5 m/s one
knocks it down.

## Getting up

Once every part has been nearly still (under 0.35 m/s) for `get_up` seconds (default 2.5), the character gets up:
- it stands where its pelvis lies, on the ground (static geometry only), stepping clear of any car or crate the
  standing body would overlap;
- lying on its back, it plays the model's `getup_back` clip; on its front, `getup_front`. It is turned to match the
  clip: `getup_back` starts with the head toward the model's back (+Z) and stands up facing the feet,
  `getup_front` starts face down with the head toward the model's front (-Z). The lying pose fades into the clip's
  first frame over 0.3 s, so the clip only needs to start roughly flat;
- while the clip plays the character holds still (the `GettingUp` tag: no player input, AI steering is ignored) and
  `ragdoll.state(name).mode` is `"getting_up"`; when it ends, its `animation` prop takes over again;
- a model without the clip (or a character lying on its side) blends from the lying pose into its animation over
  0.3 s instead;
- the character controller comes back and AI brains and the player regain control. `on_ragdoll` gets
  `event = "get_up"` when it is standing.

In water out of its depth (more than 1.2 m), it doesn't wait to lie still: 1.5 s after the hit it comes up swimming.

`get_up: 0` keeps it down until a script calls `ragdoll.stop(name)`, for example for a character that died.

## The prop

```json
"ragdoll": {"impact": 5, "fall": 14, "get_up": 2.5, "mass": 70, "muscle": 0.7}
"ragdoll": false
```

| Field | Default | Meaning |
|---|---|---|
| `impact` | 5 | m/s: a hit this hard knocks it over (0 = never) |
| `fall` | 14 | m/s: falling this fast makes it go limp in the air (0 = never) |
| `get_up` | 2.5 | s of lying still before getting up (0 = stays down) |
| `mass` | 70 | kg, spread over the body parts by volume |
| `muscle` | 0.7 | muscle tension right after a hit, 0-1 (0 = limp, e.g. dead); also turns off staggering |
| `bones` | from the mesh | joint names that get a body, e.g. `["hips", "spine", "head", ...]` |

`false` turns ragdolls off for that character (scripts can't start one either). Without the prop the defaults apply.

## Scripts

```lua
ragdoll.start("guard", {impulse = {0, 200, -400}, part = "chest"}) -- shoved (N·s) at the chest
ragdoll.start("guard", {velocity = {0, 3, 0}})  -- or a velocity added to every part
ragdoll.start("guard", {stagger = true, velocity = {0, 0, 2}}) -- a shove it may catch
ragdoll.impulse("guard", {0, 0, -300}, "head")  -- push a ragdoll that is already limp
ragdoll.stop("guard", {blend = 0.3, clip = false}) -- get up now; clip = false skips the get-up clip
ragdoll.state("guard") -- {active, mode, tone, clip, cause, time, still, speed, enabled, parts = {...}}
-- mode: "limp" | "stagger" | "getting_up" (active is false while getting up)

function on_ragdoll(ev)  -- ev = {name, event, cause = "struck" | "fall" | "script", by, speed}
    -- event: "start" (down), "stagger" (knocked), "recover" (caught itself), "get_up" (standing again)
    if ev.name == "player" and ev.event == "start" and ev.cause == "struck" then
        health -= ev.speed * 6
    end
end
```

While limp:
- the entity's `pos` follows the pelvis (its feet would be where the pelvis is, lowered by the standing pelvis
  height), so cameras, AI cars, minimaps and `world.pos` see where the body is;
- `character.state(name)` is nil, because the controller is out of physics;
- the player's input does nothing.

A save made while a character lies down stores where it would stand.

## Water

Ragdoll parts float: the chest and pelvis a little more than water (lungs), the limbs slightly less, so the limbs
hang and the body floats low, with water drag. See "Getting up" for how it comes up swimming.

## Clips a model can have

| Clip | Used for |
|---|---|
| `getup_back` | getting up from the back: starts flat, head toward +Z (model space), ends standing facing -Z |
| `getup_front` | getting up from the front: starts face down, head toward -Z, ends standing facing -Z |
| `brace` | the pose a tense, falling body reaches for (first frame only) |

All are optional. The test mannequin (`tools/blender/make_test_assets.py`) has all three.

## How the body is built

The body plan is built once per model and scale:
- each joint that carries at least 8 vertices spanning 6 cm or more gets a capsule fitted to those vertices (main
  axis by PCA, ends and radius from percentiles, so stray vertices don't bloat it);
- fingers, toes and other small joints ride along with the nearest joint that has a body;
- joints are recognised by name:
  - knees and elbows (`shin`, `calf`, `leg`, `forearm`, `lowerarm`, ...) get hinges that bend one way only: knees
    back, elbows forward. "Forward" comes from where the feet point, or the engine's -Z if there are no feet;
  - everything else gets a swing-twist joint with limits by what it is (`spine`, `neck`, `head`, `thigh`,
    `upperarm`, `shoulder`, `hand`, `foot`);
- `ragdoll.state(name).parts` shows the plan. The openworld mannequin gets 13 parts.

Parts don't collide with the part they hang from, nor with parts touching them at rest. They do collide with
everything else, cars included. Ragdoll parts send no `on_contact` events.

## Checking ragdolls (for Claude)

- In `run`, `ragdoll.start("player", {impulse = {0, 0, 200}})`, then `play {"pause": true, "input": [{"for": 0.2}]}`
  steps and a `look` with a side `camera` show the fall frame by frame.
- Car hits: spawn a test character with `edit {"live": true}` in front of `player_car` (it drives toward +X from
  where it parks) and drive into it with `play`.
- Get-up clips: `world.set(name, {animation = {clip = "getup_back", loop = false, fade = 0}})` after a different clip
  (the same clip doesn't restart), then step `play` and `look` from the side.
- Staggering: `ragdoll.start("player", {stagger = true, velocity = {0, 0, 2}})` should be caught; 4.5 should fall.
- `status` has a `ragdoll` line: how many are limp, their bodies, how many are getting up, body plans built, CPU ms.

## Cost

| Case | Cost |
|---|---|
| One ragdoll | about 0.05 ms of physics while it moves, nothing once asleep |
| 40 pedestrians knocked down at once (520 bodies, muscles on) | physics 2.3 ms; the ragdoll update itself 0.09 ms |
| Body plan | built once per model and scale, under a millisecond |

## Limits

- Staggering doesn't step: balance is held by a controller standing in for steps, so a stagger sways about the
  feet rather than stumbling across the ground. Stepping feet (Euphoria-style) is the next level.
- Get-up clips play in place: the feet slide a little as the hips move over them.
- No reaction to bullets yet (there are no weapons); `ragdoll.impulse` on a part is the hook for it.

Code: `engine/anim/ragdoll.cpp` (plans, triggers, muscles, staggering, posing, getting up); Jolt bodies, constraints,
motors and buoyancy in `engine/physics/physics.cpp` (`startRagdoll`, `ragdollDrive`, the `Struck` event from
character contacts); the get-up clip plays through `Animator::override` (`engine/anim/animation.cpp`); bone points collected at
model import in `engine/assets/assets.cpp`.
