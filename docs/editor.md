# Editor

The engine has a built-in editor for people. **Tab** switches between playing and editing. Every editor action
is the same `edit` op the MCP tool runs, so the editor writes the same scene and cell files Claude does, and
people and agents share one undo history: Cmd+Z in the editor also undoes Claude's last edit, and
`edit {"undo": true}` undoes the person's.

Start straight in the editor with `tools/run.sh projects/openworld --editor`.

## While editing

- The game is paused and player input is off. Leaving the editor resumes it where it was.
- **Right mouse + WASD** flies the camera (Q/E down/up, Shift faster, scroll while holding changes speed).
  The scroll wheel alone zooms toward what is under the cursor.
- The editor camera is remembered between visits. The game camera takes over again when you leave.
- `status` (MCP) shows `editor: on, selected crate (move)` while a person is editing, so an agent knows what
  they are looking at.

## Selecting

- Click an entity in the view. The ray tests the exact triangles of models and buildings, not only their boxes.
  The selection gets an orange box.
- Click a road to select the road. Its points appear as dots.
- The **Outliner** (left) lists named entities grouped by file (`scene`, `cell 0_-1`, scripts) and the roads.
  Type to filter. Double-click a row (or press **F**) to frame it.
- Esc clears the selection.

## Gizmos

| Key | Tool | Handles |
|---|---|---|
| Q | Select | none |
| W | Move | arrows (one axis), squares (a plane), the dot (along the ground) |
| E | Rotate | rings around X, Y (heading) and Z |
| R | Scale | axis boxes (local axes) and the center box (even) |

- While you drag, the entity moves live. On release, one `set` op saves `pos`, `rot` and `scale` to its file.
- **Snap** is on by default: 0.5 m, 15°, 0.1×, set in the toolbar. Hold Cmd (Ctrl on Windows) to invert snapping while dragging.
- Entities with `ground: true` stay on the terrain when moved sideways. Their file keeps the height above the
  ground.
- **End** drops the selection onto the terrain (the bottom of its bounds touches the ground) and turns on `ground`.
- Esc during a drag puts the entity back.

## Properties

The panel on the right edits the selection:
- Transform fields (drag or type; saved when released) and **on the ground**.
- Primitive kind, material (color, roughness, metallic, emissive), the building (size, floors, floor height,
  roof, colors, windows) and the physics body. Rigged models get an **animation** picker: none, locomotion or
  one of the model's clips.
- **JSON**: the entity's props. Edit and press Apply JSON for anything else (camera, character, a footprint).
  It merges like MCP `set` does: `null` removes a field.
- Buttons: Frame, Duplicate (Cmd+D), Delete (Del).

A road's panel has its width and surface, **Add points** (extend it from its last point), and Delete. Drag a
road's dots to move its points.

## Placing

The toolbar's **Place** buttons: Cube, Sphere, Plane, Building, Model... (any .glb/.gltf/.fbx/.obj in the
project), and Road.

- Click in the view to place. On the terrain (or a road) the new entity gets `ground: true`. Clicking another
  entity places it on top of that one.
- Shift-click keeps placing. Names are `cube_1`, `building_2`, `pine_3` (model file name), and so on.
- With a `streaming` section, new entities go into the cell file where they stand.
- **Road**: click points on the terrain, then Enter (or double-click the last point) to finish. Backspace removes
  the last point, Esc cancels. The road is added to the scene's `roads` section and carved into the terrain in the
  background.

## Undo

Cmd+Z undoes, Cmd+Shift+Z (or Cmd+Y) redoes, with the Undo/Redo buttons as well. There are 32 steps, shared with
MCP `edit`. Undo refuses when a file was changed by hand since that edit.

## Layout

Panel positions are saved in `build/editor_layout.ini`, not in the project.
