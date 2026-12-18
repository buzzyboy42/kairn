# Open worlds: terrain, roads, buildings, cells, streaming

A large world is made of:

- one **terrain** (a heightfield in the scene file);
- **roads**: named splines that carve their bed into the terrain and draw with lane markings;
- **buildings**: entities with a `building` prop (a footprint, floors and a roof) whose mesh is generated;
- **cells**: square tiles of the world, each with an optional file of hand-placed entities;
- **scatter**: trees, rocks and bushes generated on the terrain from rules;
- **HLOD proxies**: one merged, simplified mesh per cell, shown while the cell itself is not loaded.

Cells near the camera load in the background and far cells unload, so the world can be much bigger than what fits
in memory at once; the proxies keep far areas visible to the horizon.

```json
{
  "env": {"time": 15.5, "haze": 1.2, "shadow_distance": 250},
  "terrain": {"size": 2048, "height": 180, "seed": 11, "mountains": 0.6,
              "flat": [{"pos": [0, 0], "radius": 45, "falloff": 70}],
              "scatter": [{"model": "assets/pine.glb", "density": 0.5, "height": [35, 170],
                           "body": {"type": "static", "shape": "capsule", "size": [0.3, 6]}}]},
  "streaming": {"cell_size": 256, "radius": 600},
  "entities": {
    "player": {"model": "assets/mannequin.glb", "pos": [0, 0, 8], "ground": true, "character": {"player": true}}
  }
}
```

`projects/openworld` is a working example: 2 km of hills and mountains, a town of about 60 buildings, 4 km of
roads and about 26,000 scattered objects.

## terrain

One square heightfield per world. It is generated from noise, or loaded from an image. It is drawn with
level-of-detail patches (CDLOD) and has collision. Changing it rebuilds in the background (about 0.6 s for 2 km),
and the old terrain stays visible until the new one is ready.

- `size`: meters, square (default 2048). `spacing`: meters between height samples (default 1). `size / spacing`
  must be a power of two from 64 to 4096; the error says which values fit.
- `center` [x, z]: world position of the middle (default [0, 0]).
- `base`: y of the lowest possible point (default 0). `height`: relief, meters from lowest to highest (default 150).
- Noise: `seed` (integer), `feature_size` (meters across the largest hills, default 800), `mountains` (0 rolling
  hills to 1 sharp ridges, default 0.5).
- `heightmap`: a grayscale PNG (16-bit for best results; 8-bit works), project-relative. It replaces the noise.
  Black is `base`, white is `base + height`. Saving the image rebuilds the terrain.
- `flat`: [{pos [x, z], radius, falloff, height}]: level areas for towns, roads and fields. Fully flat inside
  `radius`, blending back over `falloff` meters. Without `height` the area keeps the natural height at `pos`.
- `material`: {grass, dry, dirt, rock, snow ([r, g, b]), snow_line (y in meters; null = no snow), rock_slope
  (degrees, default 35; steeper is rock)}. The material is procedural: grass and dry grass patches, dirt, rock on
  slopes, snow above the line. Changing only the material, scatter or collision does not rebuild the heights.
- `collision`: false turns off terrain collision (default true).
- `scatter`: rules, see below.

Scripts: `terrain.height(x, z)`, `terrain.normal(x, z)` and `terrain.settings(...)` (see docs topic "scripting").
Raycasts that hit the terrain report the entity `"terrain"`, and so do contacts.

### ground: true

On any entity, `"ground": true` makes `pos[1]` an offset above the terrain instead of a height. The entity stays
on the ground when the terrain changes. `{"pos": [120, 0, -40], "ground": true}` stands on the surface at x 120,
z -40.

The offset rule also applies to `world.set` from a script: on a grounded entity, `pos = {x, 0.1, z}` means 0.1 m
above the ground. Pass `ground = false` to give an absolute height.

## roads

`"roads": {"<name>": {points, width, surface}}` in the scene file (top level). Roads are rebuilt with the terrain
(in the background) whenever either changes.

- `points` [[x, z], ...]: the road passes through every point (a Catmull-Rom spline). Space them 50-200 m apart;
  the curve between them is smooth.
- `width`: meters, curb to curb (default 7; 2-40). `surface`: "asphalt" (default; edge lines and a dashed centre
  line) or "dirt" (wheel ruts).
- The road's height follows the terrain, smoothed and limited to a 12% grade. Through a `flat` area it stays at the
  area's level. The terrain is cut or filled under it, with banks of about 22 degrees, and the shoulders are painted
  as worn gravel. No scatter grows on a road or its shoulders.
- Junctions: where roads meet, the wider road (then the first by name) keeps its height and the other joins it;
  markings fade out inside the junction. Start a side road on a point of the main road.
- Without a terrain, roads lie at y = 0.
- Roads have no collision of their own: characters and vehicles stand on the carved terrain under them.

`status` shows `roads 5 roads, 3.9 km (63 mesh pieces)`. Remove one with `{"op": "roads", "props": {"name": null}}`.

## buildings

The `building` prop turns an entity into a building; its mesh is generated, so it needs no model file.

```json
"bakery": {"pos": [40, 0, -12], "ground": true, "rot": [0, 15, 0], "body": "static",
           "building": {"size": [12, 9], "floors": 3, "roof": "gable", "color": [0.8, 0.72, 0.55]}}
```

- `size` [width, depth] (a rectangle centred on the entity) or `footprint` [[x, z], ...] (any simple polygon in
  local meters, either winding; L shapes work).
- `floors` (default 2; 1-80), `floor_height` (meters, default 3.2; 2-10).
- `roof`: "flat" (default; with a low parapet) or "gable" (needs 4 points; the ridge runs along the longer side,
  with eaves).
- `color`, `roof_color` [r, g, b]; `windows`: false for blank walls (sheds, barns).
- Walls reach 1.5 m below `pos`, so a building on sloping ground has no gap under it. Use `ground: true`.
- Windows are drawn procedurally: a grid that fits each wall, shop windows on the ground floor, glass that reflects
  the sky, and some rooms lit at night.
- Identical buildings share one mesh and draw together. Add `"body": "static"` for collision (it uses the exact
  generated shape).
- A building can't also have `model` or `primitive`. `material.color` still tints it.

## scatter

Each rule places one model over the whole terrain, deterministically, so the same rules always give the same
world. Instances are created per cell as cells load. They are not saved anywhere and have no names (`query`
skips them).

- `model` (required): project-relative path. The model's origin should be at its base.
- `density`: instances per 100 m² before filtering (default 1). 0.5 is a forest, 0.05 scattered trees.
- `scale` [min, max]: uniform scale range (default [0.8, 1.2]).
- `slope_max`: degrees (default 30). `height` [min, max]: world y range (default: anywhere).
- `cluster`: 0 even spread to 1 tight groups with clearings (default 0.5).
- `align`: tilt with the slope (rocks); otherwise upright (trees). `sink`: meters pushed into the ground.
- `seed`: varies the placement between rules that are otherwise the same.
- `body`: collision for every instance, the same format as the `body` prop. A capsule for trunks is cheap: 10,000
  static bodies cost about 1 ms of physics.

Flat areas get no scatter, so towns and fields stay clear.

## cells and streaming

`streaming` {cell_size (meters, default 256), radius (meters, default 600), budget_ms (default 2), hlod (default
true; see below)} turns on cells. Without a `streaming` section, terrain scatter still streams with the defaults.

- A cell's entities live in `world/cells/<cx>_<cz>.json`, in the same `{"entities": {...}}` format as the scene
  file. Cell (cx, cz) covers x from `cx * cell_size` to `(cx + 1) * cell_size`, and the same for z.
- An entity belongs to its file, not to where it stands: it loads and unloads with that cell. `edit` warns when a
  move takes an entity outside its cell.
- Entity names are global. Two cells must not use the same name.
- Cells whose square is within `radius` of the camera load. Files are read and parsed, and scatter is placed, on
  worker threads. The main thread then creates the entities in slices of at most `budget_ms` per frame, nearest
  cells first. Cells past `radius` plus a margin unload.
- Saving a cell file reloads that cell. Changing terrain, scatter or streaming settings reloads all cells.
- Physics, scripts and `query` see only loaded cells. A game reset (`play` with reset) reloads the cells around
  the camera before the first step.

## HLOD (far proxies)

With `hlod` on, every cell of the world (the terrain area plus every cell file) gets a proxy: its scatter, models
and buildings merged into one model, grouped by material. Trees and props are simplified hard (about a twelfth of
their coarsest LOD); objects under about 2.5 m (bushes, rocks) are left out; buildings keep their exact shape. A proxy is drawn while
its cell is not loaded, so forests and towns stay visible to the horizon and swap to the real objects as you
approach.

- Proxies are rebuilt in the background when terrain, scatter rules, cell size or any cell file changes, and
  swapped in a few per frame within the streaming budget.
- Primitives (`primitive` entities) are not included; use models or buildings for anything that should be seen
  from far away.
- `status`: `hlod 64 proxies (326k tris)`; "building" while a rebuild runs.

## Editing with MCP

- `edit` saves each entity to the file it came from: the scene file, or its cell file. `set`, `destroy` and
  `copy` find the file on their own for entities in loaded cells.
- `spawn` with `"cell": true` puts the new entity into the cell file at its `pos`. `"cell": [cx, cz]` names the
  cell; use it to reach an entity in a cell that is not loaded. The file is created if needed, and removed when
  its last entity is destroyed.
- `{"op": "terrain", "props": {...}}`, `{"op": "roads", "props": {...}}` and `{"op": "streaming", "props": {...}}`
  change those sections, merged like `set` (for roads, by road name). `{"op": "terrain", "props": null}` removes
  the terrain, and `{"op": "roads", "props": null}` all roads.
- Many buildings at once: one `edit` with a spawn op per building and `"cell": true` saves each into the cell file
  at its position. Batches of more than 8 ops reply with counts ("spawned 62 in 4 files").
- `undo` restores every file the edit wrote.
- `query` shows `cell 3_-2` as the source of cell entities.
- `status` reports streaming (cells loaded, entities, worst main-thread apply time) and terrain (patches drawn,
  triangles, collision tiles). Its first line shows the worst frame and the number of hitches (frames over 25 ms)
  in the last 10 s.

## Performance

Measured on the example project at 2560×1440 (render scale 0.67, TAAU): 60 fps in the densest forest, and no
hitches while flying across the whole 2 km map at 40 m/s.

- Objects using the same model, part, LOD and material draw in one instanced call. 8,000 objects take about 12 calls.
  Buildings of different sizes are different meshes, so a town costs a call per distinct building.
- Objects under 6 pixels on screen are skipped, and objects under 24 pixels cast no shadow. Shadow cascades 3 and
  4 render on alternate frames.
- Render preparation (culling, LODs, batching) runs on all cores. `status` reports it as "render prep".
- `look` with `"profile": true` gives GPU time per pass (sky, shadows, scene, upscale, exposure, bloom, tonemap).
  Use it to find what to cut. The window's GPU time is inflated at vsync; compare the numbers from `look`.
