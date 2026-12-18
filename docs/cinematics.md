# Cinematics: camera shots, shake, fades and cutscenes

The director (`engine/game/director.cpp`) works on top of the gameplay camera rig. It adds camera effects that any
script can use, and plays **cutscenes**: JSON files in `<project>/cutscenes/` that move the camera along shots and
fire timed events. Cutscenes play in the running world, so traffic, pedestrians, weather and physics keep going.
While one plays, the player has no control (the cutscene can walk them), the HUD is hidden, letterbox bars come
in, and the skip input (Space / Return / pad A) skips it.

## Camera effects (Luau)

- `camera.shake(amount, seconds?, freq?)`: amount 0-1 (0.07 a pistol shot, 0.3 a hard hit, 1 an explosion
  close by); seconds default 0.4; freq Hz, default 12 (1-2 is a slow sway). Shakes add up and fade out.
- `camera.shot(spec)`: holds the view on a shot (fields as for a cutscene shot below, without `at`; `for` is how
  long a path, a target path or a `fov` change takes; it then holds the end). It blends in over `blend` seconds,
  or cuts. The view stays until `camera.release(blend?)` or the next `camera.shot`. A cutscene goes on top.
- `camera.fade(to, seconds?, color?)`: fade the screen to `to` (0 clear, 1 the colour; `true`/`false` work too)
  over seconds (default 1). Color {r, g, b} 0-1, default black. Fades cover the HUD.
- `camera.letterbox(to, seconds?)`: 2.39:1 bars, 0-1 or true/false (default 0.6 s).
- `cutscene.say(text, who?, seconds?)`: a subtitle ("who: text"); seconds default from the text's length; ""
  clears it.
- `camera.state()` (same as `cutscene.state()`): `{mode = "game" | "shot" | "cutscene", view = {pos, rot, fov},
  fade, letterbox, shaking, subtitle?, cutscene = {name, t, length, shot, shots, skippable}?}`.

## Cutscenes

- `cutscene.play(name, opts?)`: plays `cutscenes/<name>.json`. `opts.start` seeks: events before it apply at once
  (walks arrive, fades jump, passing effects such as sounds and shakes are left out). Errors name the file and the
  field. Files are read when played, so an edit shows on the next play.
- `cutscene.stop(skip?)`: ends it; `skip = true` acts like the player skipping (remaining events apply at once,
  a quick fade from black hides the jump).
- `cutscene.list()`: the names in `cutscenes/`.
- `on_cutscene(ev)`: `{name, event = "start" | "end", skipped?, t?, length?}`. Start the next part of a mission
  from `end`: it comes for a skip too.

```json
{
  "length": 15,
  "letterbox": true,
  "actors": ["player"],
  "shots": [
    {"at": 0, "track": "player", "pos": [[1.7, 1.9, -4.6], [0.7, 1.7, -2.5]], "look_at": "player",
     "fov": 38, "ease": "out", "focus": "player", "aperture": 2.8},
    {"at": 4.5, "pos": [[62, 72, 168], [96, 64, 196], [118, 56, 216]], "target": [154, 43, 250], "fov": [50, 40]},
    {"at": 9.5, "pos": [150.8, 43.3, 240.6], "look_at": "crew_1", "shake": 0.25, "blend": 1}
  ],
  "events": [
    {"at": 0, "fade": 1, "for": 0},
    {"at": 0, "fade": "in", "for": 0.8},
    {"at": 0.6, "say": "A crew took something of mine down at the lake.", "who": "Ray"},
    {"at": 5, "walk": "crew_1", "to": [158, 43, 250]},
    {"at": 14.4, "fade": "out", "for": 0.5}
  ]
}
```

Comments (`//`) are allowed, and so is a `note` field on the file, a shot or an event.

**File fields:**
- `length` seconds (default: the end of the last shot or event).
- `letterbox` (default true) and `hud` (default false: the project's UI documents hide, except modal ones such as
  a pause menu).
- `skippable` (default true).
- `anchor`: an entity. Every position in the file (shots without `track`, walk and face targets, sound and prop
  positions) is relative to where it stood and faced when the cutscene started, so a cutscene can play anywhere.
  -Z is the anchor's forward and +X its right.
- `actors`: entities whose brains pause for the cutscene (anyone a walk, run, face, look or anim event moves is added).
- `end_blend` seconds back to the game camera (default 0: a cut).
- `align` (default true): the game camera turns to face where the last shot looked, so play goes on facing that
  way.
- `keep_fade` (default false: if it ends faded out, the picture fades back in).

**Shots** (each lasts until the next one's `at`; the last until `length`):
- `at` seconds.
- `pos` [x, y, z] or a path of points: a smooth curve through them, travelled at an even speed over the shot.
- What it looks at, one of:
  - `look_at`: an entity, followed live. Characters are framed at head height, cars at their middle;
    `look_offset` [x, y, z] changes that.
  - `target`: [x, y, z], or a path that pans along with `pos`.
  - `rot`: [pitch, yaw, roll], or [[from], [to]].
  - nothing, if `pos` is a path: the camera looks along the path.
- `track`: an entity. `pos` and `target` are relative to it, live (-Z its forward, +X its right): a chase or
  orbit shot.
- `fov` degrees, or [from, to] for a zoom. Default: the camera's own.
- `aperture`: f-number for depth of field (1.4-2.8 for a soft background behind a face, 8 for deep focus, 0 for
  none), or [from, to]. Default: the camera's own (normally 0).
- `focus`: what is sharp. An entity name keeps it in focus as it or the camera moves (a character's head); metres,
  or [from, to] for a focus pull; 0 for autofocus on the screen centre. Default: the camera's own. Blends between
  shots ease the focus and aperture too.
- `roll` degrees: a dutch angle.
- `ease` "in_out" (default), "in", "out" or "linear": how the shot moves along its path.
- `blend` seconds from the previous shot (default 0: a cut). The first shot's blend is from the game camera.
- `shake`: a handheld drift, 0.1-0.3.
- `for`: only for `camera.shot` (see above).

**Events** (`at` plus one action):

| Action | Fields | Does |
|---|---|---|
| `walk` / `run` | `to` [x,y,z], `speed` | moves the entity there (NPCs on the navmesh, the player straight); walk 1.5 m/s, run its run speed |
| `face` | `to` [x,y,z] or an entity | turns it to face that |
| `look` | `to` [x,y,z], an entity or null, `weight` | turns its head toward that (IK look-at, up to 70 degrees); null looks ahead again; heads are released at the end |
| `anim` | `clip`, `loop`, `speed`, `fade`; or `locomotion: true`; or `graph`; `params` {name: value}, `trigger` | plays a clip (the `animation` prop); `locomotion` goes back to walking; `params` / `trigger` drive an animation graph (a trigger is not fired when skipping) |
| `set` | `props` | changes props (any entity: lights, cars, the environment's entities) |
| `spawn` | `props`, `keep` | creates an entity; it is removed at the end unless `keep` is true |
| `destroy` | | removes an entity |
| `say` | `who`, `for` | a subtitle |
| `sound` | audio.play options (`pos`, `entity`, `volume`, ...) | plays a clip (docs topic "audio") |
| `shake` | `for`, `freq` | `camera.shake(amount, for, freq)` |
| `fade` | `for` (default 1), `color` | "out", "in" or 0-1 |
| `letterbox` | `for` | true, false or 0-1 |
| `call` | `args` | calls a global Luau function with `args`, also when skipped or seeked |

## Making a cutscene (with Claude through the MCP)

1. Get the places: `query` for entity positions; `terrain.height(x, z)` in `run` for the ground. Keep cameras above
   it: shots go straight through hills.
2. Write `cutscenes/<name>.json`.
3. Storyboard it without playing it: `look {"cutscene": {"name": "intro", "at": [0, 3, 6, 9, 12], "cols": 3}}` tiles
   the camera at those times into one image. Only the camera moves there; actors, fades and subtitles show as
   they are now.
4. Play it for real: `run` `cutscene.play("intro")`, then `play {"pause": true, "input": [{"for": 2}]}` steps and
   `look` shows the frame with bars, subtitles and fades. `cutscene.play(name, {start = 9})` jumps to a moment.
   `camera.state()` shows the shot number and the view.
5. Test skipping with `play {"input": [{"for": 0.1, "skip": 1}]}`.

`status` has a `cutscene` line while one plays.

## Notes

- Cuts tell the renderer to restart its temporal effects (TAA, GI, reflections), so a cut is clean.
- The `skip` action can be rebound like any other (`input.bind`, docs topic "gameplay").
- The overlay (bars, fade, subtitle, skip hint) is `data/ui/cinematic.rml`, drawn over every project document.
- With F1's fly camera on, the director leaves the view alone.
- Saves don't keep a cutscene: loading in the middle of one starts without it.
