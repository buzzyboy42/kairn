# Gameplay: input, player, cameras, testing

## Input actions

Games read named actions instead of keys. Defaults:

| Action | Keyboard / mouse | Gamepad | Value |
|---|---|---|---|
| move_x | D / A | left stick X | -1..1 (right +) |
| move_y | W / S | left stick Y | -1..1 (forward +) |
| look_x | mouse X, ← → | right stick X | degrees this frame (right +) |
| look_y | mouse Y, ↑ ↓ | right stick Y | degrees this frame (down +) |
| jump | Space | A | 0/1 |
| sprint | Left Shift | left stick click | 0/1 |
| crouch | C | B | 0/1 (toggle for shoulder players) |
| interact | E | X | 0/1 (for your scripts) |
| camera | V | Y | toggles first/third person |
| menu | Esc | Start | 0/1 (for your scripts: open a pause menu; Esc also frees the mouse) |
| aim | right mouse | left trigger | 0/1: raise the player's `weapon`, over-the-shoulder camera |
| fire | left mouse | right trigger | 0/1: shoot (held: automatic weapons repeat) |
| reload | R | right shoulder | 0/1 |
| next_weapon, prev_weapon | mouse wheel down / up | d-pad right / left | 0/1: switch the player's weapon |
| weapon_1 .. weapon_9 | 1 .. 9 | | 0/1: switch to that slot |
| skip | Space, Return | A | skips a cutscene (docs topic "cinematics") |

Rebind in `project.json` (`"input": {"jump": ["key:space", "pad:a"]}`) or in Luau (`input.bind`). Control names:
`key:<name>` (lowercase SDL key name without spaces: `key:w`, `key:space`, `key:leftshift`, `key:return`),
`mouse:left|right|middle|x|y|wheelup|wheeldown` (the wheel reads 1 for one frame per scroll), `pad:a|b|x|y|leftshoulder|rightshoulder|leftstick|dpup|...`,
`pad:leftx|lefty|rightx|righty|lefttrigger|righttrigger`. A leading `-` inverts a control (`-key:a`).
Scripts read actions with `input.value`, `input.down` and `input.pressed` (see docs topic "scripting").

## Player and cameras

An entity with `"character": {"player": true}` walks with move_x/move_y relative to the camera, jumps with jump and
runs with sprint. A camera with `follow` runs a rig:

```json
"camera": {"camera": {"fov": 60, "follow": "player", "mode": "third", "distance": 4, "height": 1.6}}
```

- third: orbits a pivot `height` meters above the target, `distance` meters back; look_x/look_y orbit it, and walls
  between the pivot and the camera pull it in. The character turns toward where it walks.
- Aiming (a player with a `weapon` holding aim): the third-person camera moves in over the right shoulder, the
  player faces where the camera looks and doesn't sprint, and shots go to what is under the middle of the screen
  (docs topic "combat"). A dead player (the `Dead` tag) gets no control until a script revives it.
- first: the eye is `height` meters above the target; the character faces where you look. Your own body is not
  drawn (it still casts a shadow).

Cutscenes and scripted shots (docs topic "cinematics") take over the view on top of the rig; while a cutscene
plays the player stands still unless it walks them, look input is ignored, and afterwards the rig faces where the
cutscene's last shot looked.

Window controls: click into the window to capture the mouse, Esc releases it. F1 switches to a free fly camera
(hold the right mouse button to look, WASD/QE to move) and back. Without a following camera the fly camera is
always available.

## Shoulder controller

For a camera-facing player, set `character.shoulder` to true. It defaults to false. See the Updraft scene
and animation graph for a complete example.

- The character stays aligned with the view even when strafing or backpedaling. Input is normalized before
  lateral and reverse speed adjustments. Sprint needs forward input and has no time limit.
- Press crouch on the ground to toggle the low stance. Jump requests standing first. The physics controller
  checks overhead clearance. `character.state(name).crouched` reports the actual stance.
- The jump uses 2.1 times normal gravity with takeoff speed calculated from the configured jump height.
  Air steering is weaker than ground steering. Releasing movement in the air preserves most of the momentum.
- Hold aim for a close view and reduced speed, even with empty hands. The third-person rig eases height and
  distance while keeping look input direct. A sphere sweep shortens the camera arm near walls.
- Shoulder players with an animation graph use controller velocity for the forward and strafe inputs.
  On rigs with a detected chest joint, the upper body banks up to 10° into running turns. The camera stays level.

## Testing with `play` (MCP)

`play` runs the game in fixed 1/60 s steps with scripted input and returns a timeline:

```
play {"reset": true, "input": [{"for": 1.5, "move_y": 1}, {"jump": 1, "move_y": 1}, {"for": 1, "move_y": 1}]}

t=0 player [0, 0, 5] 0 m/s facing 0
t=0.5 player [0, 0, 3.32] 4.5 m/s facing 0
t=1.52 player jumped
t=2 player [0, 1.06, 2.27] 4.5 m/s airborne (vy -0.26) facing 0
t=2.43 player landed (4.5 m/s)
ran 3.1 s (186 steps)
```

Each input segment holds its action values for `for` seconds (default 0.1, one tap). look_x/look_y are degrees per
second here. `facing` is the yaw in degrees (0 = -Z, 90 = -X, 270 = +X). Runs are repeatable from the same state;
`reset: true` restarts from the scene file first. `look: true` adds a screenshot of the end, `watch` picks the
entities to sample, `pause` stops or resumes real-time play.
