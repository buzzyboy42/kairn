# Combat: health, weapons, shooting, deaths

Characters can carry a gun, aim it, shoot and be shot. Bullets are hitscan rays that know which bone they hit: a
head shot does three times the damage, an arm or leg a little over half. A heavy hit makes a character stagger (its
ragdoll catches itself, docs topic "ragdoll"), and death makes it a dead ragdoll that never gets up and drops its gun.
Shots make a sound, a muzzle flash, a faint tracer and an impact, and a noise that NPCs hear (`npc:heard`, docs
topic "ai").

The engine has no opinion on who is hostile, what a crime is or what happens when the player dies: that is the
game's, in project scripts. projects/openworld shows one way: pedestrians who flee or cower, a gang, a wanted level
with police, and a mission (see "The openworld game" below).

## Props

| Prop | Value | |
|---|---|---|
| `health` | `100`, or `{max, value, armor, regen, regen_delay}` | Hit points. `armor` takes 70% of each hit until used up. `regen` hp/s comes back `regen_delay` s (default 5) after the last hit. A character without `health` gets 100 the first time something hurts it. `null` removes it. |
| `weapon` | `"pistol"`, or `{type, mag, ammo, carried, slot}` | The weapon in its hands (a weapon name, below). `mag` rounds loaded (default: a full magazine), `ammo` spare rounds (default: unlimited). Another type comes loaded. `carried`: the other weapons it has, in order (`["fists", {"type": "smg", "ammo": 90}]`, at most 9 in all); `slot` where the one in its hands sits among them (0 = first). `null` takes them all away. |
| `pickup` | `{weapon, ammo, health, armor}` | A player walking within 1.4 m takes it, when it helps: a weapon joins what they carry (or its `ammo` rounds go to the one they have), `health` and `armor` top them up (armor to 100). It is then destroyed (and stays gone in saves). Give it a model to show. Guns the dead drop are pickups too (gone after 2 minutes). |
| `attach` | `"name"`, or `{to, joint, pos, rot}` | Rides on another entity, or on one of its joints (`joint`: a skeleton joint name), offset by `pos` (m) and `rot` (degrees) in that frame. Hidden when what it rides on is hidden. A missing joint is logged once with the joints there are. The engine uses it for the guns characters hold; use it for hats, props in hands, a package on a back. |

```json
"player": {"model": "assets/mannequin.glb", "character": {"player": true}, "animation": "locomotion",
           "health": {"max": 100, "regen": 2, "regen_delay": 6},
           "weapon": {"type": "pistol", "ammo": 60, "carried": ["fists"], "slot": 1}}
"pickup_rifle": {"model": "assets/rifle.glb", "pos": [-6, 0.25, 1], "rot": [0, -20, 90], "ground": true,
                 "pickup": {"weapon": "rifle", "ammo": 90}}
```

## Weapons

| Name | Damage | Rate /s | Magazine | Reload s | Range m | Notes |
|---|---|---|---|---|---|---|
| `pistol` | 34 | 4 | 12 | 1.4 | 120 | |
| `smg` | 20 | 12 | 30 | 1.8 | 120 | automatic |
| `rifle` | 40 | 8 | 30 | 2.2 | 250 | automatic, `#rifle_shot` |
| `shotgun` | 14 × 9 pellets | 1.2 | 6 | 2.6 | 50 | |
| `fists` | 12 | 2.2 | - | - | 1.1 | melee, nothing in the hand: `guard`, `punch` |
| `bat` | 35 | 1.1 | - | - | 1.6 | melee: `guard`, `swing`; give it a `model` |

`combat.define(name, fields)` adds a weapon or changes one (only the fields given):

| Field | Default | |
|---|---|---|
| `damage` | 25 | per bullet (per pellet), before the body-part multiplier |
| `rate` | 4 | shots per second at most |
| `mag`, `reload` | 12, 1.5 | magazine size, seconds to reload |
| `range`, `falloff` | 150, 40 | m. Damage drops past `falloff`, to half at `range`. |
| `spread`, `aim_spread` | 2.5, 0.4 | degrees: the cone shots land in from the hip and when aimed (half a second of aiming). Moving widens it 1.5×. |
| `pellets` | 1 | rays per shot |
| `automatic` | false | holding fire keeps shooting |
| `impulse` | 12 | N·s on what a bullet hits (bodies, ragdolls) |
| `noise` | 90 | m: how far NPCs hear the shot |
| `model` | "" | a model in the hand ("" = a dark box, `false` = nothing). Barrel along -Z, grip at the origin. |
| `muzzle` | [0, 0.04, -0.2] | where shots leave, in the model's frame |
| `hand`, `hold_pos`, `hold_rot` | "", [0, 0.02, 0], [90, 0, 0] | the joint it rides on ("" = a right hand, else the right forearm, then moved down it by a forearm's length) and the offset from it |
| `hold` | "extended" (rifle, shotgun: "shoulder") | how it is held while aiming (IK, docs topic "animation"): "extended" puts the grip centered in front of the chest at arm's length, "shoulder" puts `stock` in the shoulder pocket and turns the chest, "clip" leaves it where the aim clip has it |
| `stock` | [0, 0.03, 0.34] | "shoulder": the butt of the stock, in the model's frame |
| `support` | [-0.045, -0.075, 0.02] (rifle, shotgun: [-0.03, -0.035, -0.24]) | where the other hand's wrist goes while aiming, in the model's frame; `false` = one-handed |
| `sound`, `volume`, `pitch` | "#gunshot", 1, 1 | generated: `#gunshot`, `#rifle_shot` (docs topic "audio") |
| `clip` | "aim" (rifle, shotgun: "aim_rifle") | the model's upper-body clip while aiming (its first frame) |
| `reload_clip` | "reload" | an upper-body clip played through the reload (stretched to `reload` seconds); "" or a clip the model lacks: none |
| `recoil` | 6 (pistol 7, smg 3, rifle 4, shotgun 12) | degrees the muzzle kicks up per shot (a spring that settles in about 0.2 s); the player's view climbs a third of it |
| `melee` | false | swings instead of shooting: no ammo; `fire` plays `swing_clip` and the blow lands `hit_at` s in. Setting it also sets `magazine` false, `support` false and `hold` "clip" unless given. |
| `reach`, `arc` | 1.7, 80 | melee: m from the attacker to the one hit (plus 0.35 m for the body), and degrees in front |
| `hit_at`, `swing_clip` | 0.2, "" | melee: when the blow lands, and the upper-body clip (required) |
| `drops` | "" | the weapon this one becomes when the dead drop it ("" = itself): NPC variants drop the player's kind, so taking one adds rounds |
| `magazine` | pistol: {pos [0, -0.055, 0.01], size [0.022, 0.1, 0.03]}; rifle, shotgun: {pos [0, -0.02, -0.2], size [0.035, 0.14, 0.05]} | the magazine, shown as its own box (or `model`) so a reload can swap it: `pos` its center and `size` its box in the weapon model's frame; `false` = none (the support hand stays on the gun) |

Definitions live until the engine quits; define them in the main script (a reload defines them again).

## Shooting

- A shot starts at the muzzle of the gun model once the arm is up, else just in front of the right shoulder, and goes
  toward the aim point inside the spread.
- It hits the first thing in the way. On a character the ray is tested against the bone capsules: a shot passing
  under an arm or between the legs goes on.
- Body-part multipliers: head and neck ×3; arms, hands, legs and feet ×0.6; the rest ×1.
- A hit of 30 or more (50 for the player) makes a standing character stagger.
- Bodies and ragdolls get the impulse. Other surfaces get an impact flash and a `#bullet_hit` sound.
- At 0 health the character dies: it gets the `Dead` tag and becomes a ragdoll pushed by the shot. A dead ragdoll goes
  limp at once and never gets up or swims. Its brain stops, and it drops its gun.
- A dropped gun lies on the ground for 2 minutes. The player picks it up by walking over it: the gun itself when
  unarmed, or its rounds when it is the same type.
- Ammo: firing with an empty magazine starts a reload. `ammo` -1 means unlimited spare rounds.
- Reloading: the gun comes down in front of the chest; the support hand takes the magazine out (it drops and
  lies on the ground for 8 s), fetches a new one from the hip and pushes it in, then goes back to the gun. The
  weapon's `reload_clip` moves the head and chest. The phases are fixed fractions of `reload` (magazine out at 14%,
  new one in hand 40-80%), in `magPhase` (`engine/combat/combat.cpp`) and the hand path in `engine/anim/ik.cpp`.
- Recoil: each shot kicks the muzzle up by `recoil` degrees about the grip and pushes the gun back a little; the
  player's camera climbs a third of it and stays there (aim back down, as in most shooters).

### The player

`aim` (right mouse, left trigger) raises the gun and moves the camera over the right shoulder. The player faces
where the camera looks and walks at `character.aim_speed` (2.2 m/s): an animation graph with a strafe blend space
(openworld's `anims/humanoid.json`) steps sideways and backward. The aim point is what is under the middle of the screen. `fire` (left mouse, right trigger)
shoots, and holding it repeats for automatic weapons. `reload` (R, right shoulder) reloads. Sprint stops while
aiming. A dead player gets no control. In `play`, use input actions like `{"for": 0.5, "aim": 1, "fire": 1}`.

`next_weapon` / `prev_weapon` (mouse wheel, d-pad right / left) and `weapon_1`..`weapon_9` (number keys) switch
weapons: the arms drop, the weapon changes halfway through 0.5 s, and they come up again. Nothing fires or reloads
meanwhile; scrolling on during a switch goes on to the next one.

### Melee

With a melee weapon, `fire` swings (`aim` holds the `guard` pose). The blow lands `hit_at` s in: the nearest
character within `reach` and `arc` in front (where the attacker aims, else where it faces), with nothing solid
between them, takes `damage` (cause "melee") and is knocked: `impulse` / 10 m/s (fists 1.5, caught; bat 4.5,
floored; the player half). With nobody there it shoves a loose object in front. It makes a "fight" noise.

### The aim pose

Aiming blends the weapon's `clip` (frame 0, for example the test mannequin's `aim`: both arms straight ahead) over
the spine and arms, then pitches the spine toward the aim point. NPCs get it from `combat.aim` / `npc:aim`. The
Animator's `upperClip`, `upper` and `aimPitch` are how (docs topic "animation").

## Scripts

- `combat.fire(name, target?) -> {fired, why?, hits = {{name, part?, pos, damage?, killed?}}}`: one shot at a
  position or an entity (a character's chest). It needs a `weapon`. Not fired: `why` is "cooldown", "reloading",
  "empty", "switching", "dead" or "can't shoot now" (ragdolled, getting up, driving). A melee weapon swings: the hit
  comes later, as a "damage" event, so `hits` is empty.
- `combat.aim(name, target | nil)`: raise the gun toward a position or entity for a moment; call it every frame to keep aiming.
- `combat.reload(name)`
- `combat.switch(name, which)`: change the weapon in its hands: "next", "prev", a weapon it carries, or a slot
  number (1 = the first in its list). Errors list what it carries.
- `combat.give(name, type, ammo?) -> changed`: a weapon (with `ammo` spare rounds) joins what it carries, or the
  rounds go to the one it has. `changed` is false when it already carries nine or has unlimited ammo.
- `combat.damage(name, amount, {by, cause, part, weapon, dir, impulse}?) -> killed`: hurt it without a shot (falls,
  explosions, scripted deaths). The default `cause` is "script".
- `combat.revive(name)`: back from the dead: full health, out of the ragdoll where it lies (move it afterwards if
  needed).
- `combat.state(name) -> {health, max, armor, dead, hurt_ago?, hurt_by?, weapon?, mag, mag_size, ammo, melee?,
  swinging?, reloading, switching, aiming, aim?, model?, weapons, slot}`. `model` is the gun in its hand: `{joint,
  posed, pos}`; `weapons` everything it carries in order (`{type, mag?, ammo?}`), `slot` which one is in its hands
  (from 1). Melee weapons have no `mag`/`ammo`.
- `combat.define(name, fields)`, `combat.weapon(name) -> fields`, `combat.weapons() -> {names}`
- `on_combat(ev)`: `ev.event` is
  - "fire" (`name`, `weapon`, `mag`, `ammo`);
  - "reload";
  - "damage" (`name`, `by?`, `amount`, `health`, `part?`, `cause`, `weapon?`);
  - "death" (`name`, `by?`, `part?`, `cause`);
  - "pickup" (`name`, `weapon`, `cause`: "weapon", "ammo", "health" or "armor", `mag`, `ammo`);
  - "switch" (`name`, `weapon`, `mag`, `ammo`): the weapon reached its hands.
- `ai.noise(pos, radius, kind, by?)` makes a noise NPCs hear. `ai.heard(name, maxAge?)` lists what one heard (docs
  topic "ai").

Example, a guard that shoots back:

```lua
function on_combat(ev)
    if ev.event == "damage" and ev.name == "guard" and ev.by then combat.fire("guard", ev.by) end
end
```

## The openworld game

projects/openworld builds a small game on this, all in project Luau:

| File | What it does |
|---|---|
| `ai/actions/flee.luau`, `cower.luau` | Pedestrians run from gunfire and killings (`npc:heard`). About a third of those within 15 m freeze and cower first. |
| `ai/brains/gang.luau`, `ai/actions/fight.luau`, `loiter.luau` | Armed NPCs who shoot back at whoever attacks them or fires near them, or at the player when they come close (`vars.aggro_range`). They close in when they can't see the target, and move up when their shots keep hitting the ground or a car. With a melee weapon they close in and swing. Pedestrians (`vars.brawl` 0.35) sometimes hit back with their fists when punched. |
| `ai/brains/police.luau`, `ai/actions/arrest.luau` | Officers: at 1 star they run up and arrest (BUSTED); at 2 or more they shoot. |
| `scripts/wanted.luau` | The wanted level (0-5 stars, raised by witnessed crimes), spawning officers 45-70 m away, and losing the stars after a while out of sight. |
| `scripts/mission.luau`, `scripts/missions/` | Three missions (Lakeside Pickup, Tail Job, Collections) on a small framework with start markers, intros, checkpoints and retries. See [missions.md](missions.md). |
| `scripts/main.luau` | The HUD (health, ammo, the weapon list for 2 s after a switch, crosshair, stars, objective, minimap blip), WASTED and BUSTED with a respawn, and the NPCs' weaker weapons (`street_pistol`, `street_smg`, `police_pistol` and `street_bat`, which drop as the player's `pistol`, `smg` and `bat`). |
| `world/scene.json` | The player starts with fists and a pistol; pickups west of the start: an SMG, a rifle, a bat, health and armor. |

`game.mission.status()` and `game.wanted.level` in `run` show where things stand.

## Checking it

- Arm and fire: `world.set("player", {weapon = "pistol"})`, then `combat.fire("player", "townsfolk_3")` in `run`,
  or `play {"input": [{"for": 0.5, "aim": 1}, {"for": 0.05, "aim": 1, "fire": 1}]}`.
- Look at the hold with a side `camera`. `combat.state(name).model.posed` says whether the gun found its joint.
- Reloads: empty a few rounds, `play {"input": [{"for": 0.05, "reload": 1}]}`, then step through it; `anim.state(name).ik.reload`
  is the progress and `anim.joint(name, "hand.L")` gives the hand's position (`.model` in the body's frame), better
  than judging a hand from a picture. Recoil: `anim.state(name).ik.recoil` just after a shot.
- Weapons: `combat.state("player").weapons` and `.slot`; `play {"input": [{"for": 0.05, "next_weapon": 1}, {"for": 0.6}]}`
  switches. Pickups: put the player on one (`world.set("player", {pos = {-3, 0.1, 2.6}})`) and step 0.4 s.
- Melee: `combat.switch("player", "bat")`, spawn a test character 1.3 m in front, `play` with `aim` then `fire`, and
  read `combat.state(target).health` and `ragdoll.state(target).mode`; film the swing from the side at `hit_at`.
- `status` has a `combat` line: armed, with health, dead, shots, effects alive, noises remembered, and cost.
- Mute first (`audio.settings({mute = true})`): gunshots are loud.

## Cost

40 pedestrians fleeing and 5 officers in a gunfight: combat under 0.02 ms a frame, AI brains 0.36 ms. The CPU frame
was 4.7 ms against 4.5 ms without the fight.

## Limits

- Hitscan only: no projectiles, bullet drop, penetration or ricochets.
- Each weapon keeps its own spare rounds (no ammo shared between guns of a calibre). No weapon wheel: the HUD lists
  the weapons for a moment after a switch.
- No cover system. NPCs stand and shoot, close in, or reposition.
- Melee is one blow per swing to the nearest target, with no blocking or combos. The swing is an overhead blow (the
  test clips move the arms forward and back only). No explosions or vehicle damage: `combat.damage` covers
  scripted ones.
- A character's carried weapons are lost when it dies; only the one in its hands drops.
- The fingers don't close on the grip (the test mannequin has no fingers); the wrists are placed by IK.
- The reload is one generic motion for every weapon (a magazine change): no shell-by-shell shotgun loading, no bolt
  or charging handle. The magazine in the hand is held along the fingers.
- NPCs line up their eyes, not their guns: the fight action works around shots that keep hitting something on the
  way.
