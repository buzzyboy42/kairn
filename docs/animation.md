# Skeletal animation: skinned models, clips, locomotion

Characters and other rigged models move with skeletal animation. A model brings its skeleton and clips from glTF.
The `animation` prop says what an entity plays. Animation sampling runs on the CPU (job system) and the GPU deforms
the mesh. Code: `engine/anim/animation.cpp` (runtime) and `engine/assets/import_gltf.cpp` (import).

## Models

- **glTF skins.** A skinned mesh (`JOINTS_0` / `WEIGHTS_0`) with its armature. Only the first skin of a file is
  used, with up to 256 joints and 4 weights per vertex.
- **Bone-parented meshes.** A mesh that is a child of a bone (a rigid prop, a robot part) follows that bone as if
  fully weighted to it. No weights are needed.
- **Node animation.** Animated nodes without a skin (a door, a fan) count as joints too, so their meshes move.
- **Clips.** Every glTF animation becomes a clip, named as in the file. Translation, rotation and scale channels
  are supported. Step keys hold; cubic-spline keys are played linearly. Morph targets (weights) are ignored.
- **Blender.** Export glTF with animations in "Actions" mode. Each action becomes a clip. Keep clips in place
  (no root motion): the entity's own movement moves the model. `tools/blender/make_test_assets.py` builds the
  test mannequin this way.
- **Facing.** Models face -Z (engine forward). The glTF exporter's +Y up setting does this for Blender +Y.

`assets/mannequin.glb` in the sample projects is a 15-bone figure (hands included) with `idle`, `walk` (1.0 s cycle,
made for 1.4 m/s) and `run` (0.7 s, made for 4.5 m/s), plus `walk_back` / `walk_left` / `walk_right` and
`run_back` / `run_left` / `run_right` (directional locomotion for a 2D blend space), `turn_step` (stepping on the spot
while turning), `aim` / `aim_rifle` (upper-body aim poses), `reload`, `dive_roll` (1.2 s forward roll with 2.6 m of
root motion) and `wave` (the right arm). Its `.R` bones are on its right (+X; it faces -Z).

## The `animation` prop

```json
"player": {"model": "assets/mannequin.glb", "character": {"player": true}, "animation": "locomotion"}
"guard":  {"model": "assets/mannequin.glb", "animation": "idle"}
"waver":  {"model": "assets/robot.glb", "animation": {"clip": "wave", "loop": false, "speed": 1.2, "fade": 0.3}}
```

- A string plays that clip in a loop. `"locomotion"` blends the model's idle, walk and run clips (below). A string
  ending in `.json` is an animation graph file (`"anims/humanoid.json"`, below).
- Object fields: `clip`, `graph` (a graph file), `locomotion` (bool), `speed` (playback rate, default 1), `loop` (default true), `fade`
  (cross-fade seconds when the clip changes, default 0.2), `walk_speed` / `run_speed` (locomotion, m/s, defaults
  1.4 / 4.5), `ik` (true, false or `{feet, hands, look}` booleans; all on by default; see IK below).
- A string starts playback over (speed 1, looped, default fade) and keeps `walk_speed`, `run_speed` and `ik`.
- `null` removes the animation. The model then shows its bind pose.
- Changing the prop (`world.set`, `edit`) cross-fades from the current pose. It is the way to trigger actions:
  set `{"clip": "wave", "loop": false}`, wait for `anim.state(name).finished`, then set `"locomotion"` back.
- An unknown clip logs a warning with the entity name and the model's clip names. Then the rest pose shows.

## Locomotion

The entity's horizontal speed is measured from how it moved, whatever moved it: the character controller, physics,
a script or AI. That speed picks the blend:

- Standing: `idle`. From 0 to `walk_speed`: idle fades into `walk`. Between `walk_speed` and `run_speed`: walk
  blends into `run`. Faster: run plays faster.
- Walk and run share one phase, so feet stay in step through the blend. Playback rate follows the speed, so feet
  roughly keep pace with the ground.
- Clips are found by name: exact `idle` / `walk` / `run` first, else names containing them (`run` also matches
  `jog`). Without a walk clip, locomotion warns.

## Scripts

- `anim.state(name) -> {clip, time, duration, finished, speed, clips} | nil`. `clip` is the playing clip (in
  locomotion, the dominant one). `finished` is true once a non-looping clip has reached its end. `speed` is the
  measured speed in m/s. `clips` lists the model's clip names. nil means the entity has no `animation` prop.
- Play clips with `world.set(name, {animation = ...})`, using the same values as the prop.

## Graphs

An animation graph is a project file (`anims/<name>.json`, comments allowed) that decides what plays from parameters:
layers of state machines. `"animation": "anims/humanoid.json"` (or `{"graph": ...}`) uses one; edits hot-reload
(the entity's graph state starts over). Code: `engine/anim/graph.cpp`.

```json
{
  "params": {"dive": "trigger", "wave": false, "mood": 0},
  "layers": [
    {"name": "base",
     "states": {
       "move": {"blend": "speed", "clips": [[0, "idle"], [1.4, "walk"], [4.5, "run"]], "match_speed": true},
       "dive": {"clip": "dive_roll", "loop": false, "root_motion": true}},
     "transitions": [
       {"from": "move", "to": "dive", "when": "dive and grounded", "fade": 0.12},
       {"from": "dive", "to": "move", "when": "finished", "fade": 0.25}]},
    {"name": "wave", "mask": "upper_arm.R",
     "states": {"off": {}, "on": {"clip": "wave"}},
     "transitions": [{"from": "off", "to": "on", "when": "wave and not aiming"},
                     {"from": "on", "to": "off", "when": "not wave or aiming"}]}
  ]
}
```

- **Parameters.** Built in (measured every frame): `speed` (horizontal m/s), `forward` / `strafe` (velocity in the
  entity's frame, m/s; strafe + = right), `turn` (degrees/s, + = left), `grounded`, `aiming` (0-1, the weapon layer),
  `time` (seconds in the layer's current state), `finished` (the state's clip reached its end, or a loop or blend
  cycle went round once). Declared in `params`: a number, true/false, or `"trigger"` (true until a transition that
  uses it fires, or for 0.5 s). Scripts set them with `anim.set(name, param, value)` and `anim.trigger(name, trigger)`.
- **States.** `{"clip": name, "loop", "speed"}` plays a clip; `speed` is a rate or a parameter name (rate times it).
  `{"blend": param, "clips": [[value, clip], ...]}` is a 1D blend space (the two nearest values mix);
  `{"blend": [px, py], "clips": [[[x, y], clip], ...]}` a 2D one (gradient-band weights, for directions). Blended
  clips share one cycle (`"sync": false` turns that off; clips at 0 or [0, 0] keep their own time), and
  `"match_speed": true` sets the playback rate from how far the parameter is past the points, so feet keep pace with
  the ground. `{}` plays nothing: on a layer above the base the pose below shows through.
- **Transitions** are checked in order every frame; the first whose `from` matches (a state, or `"*"` for any other)
  and whose `when` holds fires and cross-fades over `fade` seconds (default 0.2). `when` is terms joined by `and` /
  `or` (`and` binds tighter): `param`, `not param`, or `param` `<` `<=` `>` `>=` `==` `!=` a number (or true/false).
- **Layers.** The first is the base (whole body). Later ones pose their `mask` joint and everything below it
  ("" = all), `"mode": "override"` (default; blends over the pose below by `weight`) or `"additive"` (adds the clip's
  change from its first frame, e.g. a flinch or breathing on top of anything). `weight` is 0-1 or a parameter name.
  The engine's weapon layer (aiming) and IK still apply after the graph.
- **Root motion.** A base-layer clip state with `"root_motion": true` moves the entity by the clip's own horizontal
  root (hips) movement: a character gets that velocity in the next physics step (it still collides and falls), any
  other entity is moved directly; the root stays over the entity. Author it by moving the hips in the clip (the
  mannequin's `dive_roll` travels 2.6 m).
- **Checking.** `anim.state(name).graph` gives each layer's state, time in it and weight, the parameters set and the
  pending triggers; a bad file or a missing clip or joint is in `anim.state(name).error` and the log, with the file,
  the field and the valid choices. In a cutscene, the `anim` event takes `params` and `trigger` (docs topic
  "cinematics").
- **Cost.** openworld's 41 characters on `anims/humanoid.json` (a 3-clip blend plus a masked layer), with IK: about
  0.25 ms (0.14 ms with plain locomotion).

## IK

After the clips are blended, inverse kinematics adjusts the pose (`engine/anim/ik.cpp`). Limbs are found by joint
names (thigh / upper leg, shin / calf, foot / ankle; upper arm, forearm, hand / wrist; head, neck, chest / spine), and
sides by the rest pose (+X is the right), so any humanoid rig works without setup.

- **Feet** (characters on the ground within 45 m of the camera): a physics ray under each foot finds the ground (terrain
  and static bodies). Each ankle moves up or down to it, keeping the height the clip lifts it to, so walking still
  works. The hips drop to the lower foot (at most 0.45 m), and planted feet tilt to the slope (up to 30 degrees). On a
  28 degree ramp across the slope the uphill foot rises about 12 cm and the hips drop 10 cm.
- **Weapons** (set by engine/combat while aiming): the weapon is placed where people hold it, keeping the aim
  direction: a pistol's grip centered in front of the chest at arm's length, a rifle's stock in the shoulder pocket
  with the chest turned 30 degrees (the head stays on the target). The gun arm moves to it, and the other hand holds
  the weapon's `support` point (docs topic "combat": `hold`, `stock`, `support`). Each shot kicks the gun up about its
  grip (`recoil`). While reloading the gun comes down in front of the chest and the support hand takes the magazine
  out, fetches a new one from the hip and puts it in (`ik.reload` is the progress); sides come from the rig, so the
  gun may cross the middle.
- **Look-at**: `anim.look_at(name, target, weight?)` or a cutscene `look` event turns the head (with the neck and a
  little of the chest) toward a point or an entity, up to 70 degrees; it lets go when the target is behind them.
- `anim.state(name).ik` reports the weights (`feet`, `support`, `look`), the hip drop (`pelvis`), each ankle's
  correction (`left`, `right`, in m), and while they happen `reload` (0-1) and `recoil` (degrees).
  `anim.joint(name, joint)` gives a joint's position, in the world and in the body's frame. `status` counts the IK chains solved in its `animation` line.
- Limbs are solved with two-bone IK: the knee or elbow goes where the two bone lengths meet, bending toward a pole
  (knees forward, elbows down and out), and each bone turns by the smallest rotation, so the clip's twist is kept.

## Rendering

The joint matrices of every animated entity go to the GPU each frame (mesh.slang buffer 7). Their last-frame
matrices go too, so motion blur and TAA see limbs move. Vertices are skinned in the vertex shader, in the scene
pass and every shadow pass. Skinned parts get a culling radius 1.5x their rest bounds.

## Cost

Measured on the A18 Pro with 100 mannequins: the CPU cost is 0.15 ms for 101 animated entities (1313 joints). In
openworld (41 characters, 32 IK chains near the camera) animation with IK costs 0.14 ms.
There is no measurable change in the scene pass's GPU time. `status` has an `animation` line: entities, joints
and CPU ms.

The engine can play a clip over the prop for a while (`Animator::override`): a ragdoll getting up plays the model's
`getup_back` / `getup_front` clip that way. `anim.state` reports that clip; `world.get` still shows the prop.

Aiming a gun uses an upper-body layer (`Animator::upperClip`, `upperTime`, `upper`, `aimPitch`; set by
engine/combat): frame 0 of the weapon's clip (the mannequin's `aim`, or `aim_rifle` for long guns) is blended over the
spine and everything above it, then the spine is pitched toward the aim point. During a reload the weapon's
`reload_clip` plays through instead. The legs keep the locomotion, so a character can walk while aiming. The test mannequin
also has `cower` (crouched, arms over the head), played by openworld's frightened pedestrians.

## Limits

- Ray-traced reflections and GI see the animated pose for characters within 40 m of the camera (every frame within
  12 m, every other frame beyond; the coarsest LOD, skinned on the CPU). Further ones, collision and HLOD proxies
  see the rest pose. Hit shading uses rest-pose triangle normals.
- One skin per model, no morph targets. Root motion is horizontal movement only (no root rotation yet). Feet IK sees static ground only (not cars or other characters), and the ground ray uses last
  frame's foot position.
- `"locomotion"` plays forward walk/run whatever the direction. For strafing and backpedalling, use a graph with a 2D
  blend space over `[strafe, forward]` (openworld's `anims/humanoid.json`, the `strafe` state, used while aiming).
