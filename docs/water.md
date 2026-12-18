# Water: lakes, oceans, buoyancy and swimming

An entity with the `water` prop is a body of water. Its surface is at the entity's height (`pos` y). `size` gives
its x/z extent around the entity. Leave `size` out (or `"water": true`) for an ocean with no edges.

```json
"lake": {"pos": [40, 38, 255], "water": {"size": [270, 270], "wind": 1.5}},
"sea":  {"pos": [0, 0, 0], "water": {"wind": 9}}
```

A lake needs a basin. The terrain must be above the water level all along the edge of `size`, or the surface shows
hanging in the air there. A terrain `flat` area with a lower `height` carves a round basin (docs topic "world"):
`{"pos": [40, 255], "radius": 75, "falloff": 55, "height": 30}` gives a floor at y 30 that rises to the natural
ground over 55 m. Check the rim with `terrain.height` in `run`.

## The water prop

`"water": true` (an ocean with the defaults) or an object; `null` removes it.

| field | default | |
|---|---|---|
| `size` | ocean | `[x, z]` meters around the entity (axis aligned); `0` or left out = an ocean without edges |
| `wind` | 3 | m/s: 0 is a mirror, 1–2 a sheltered lake, 4 breezy, 8 rough, 12+ open sea |
| `direction` | 30 | degrees the wind blows toward (0 = north/-z, 90 = east/+x) |
| `choppy` | 1 | 0–2: sharper crests (the surface also moves sideways) |
| `clarity` | 8 | meters: about where you stop seeing the bottom |
| `color` | [0.006, 0.03, 0.034] | light scattered back out of the water (linear; small numbers, it is lit by the sun and sky) |

The waves come from the wind. A wind-sea spectrum (JONSWAP) uses the wind speed, the direction and the fetch (taken
from `size`): a small pond in a strong wind still only gets ripples. `status` shows the highest crest.

Reflections look best below about 2 m/s on a lake. Steeper waves break up the mirror image, as real water does.

## What you see

- **Reflections.** Ray traced like any smooth surface (the town, trees, the sky), with a screen-space or sky fallback.
- **Refraction and absorption.** You see through the surface into the water. Red fades first, then green, so deep
  water turns blue-green and shallows show the bottom.
- **Sun glints.**
- **Foam.** Whitecaps where the waves fold over (wind above about 4 m/s), and a broken band along the shore.
- **Caustics.** Sunlight under water is focused into moving bright lines on the bottom and on anything submerged.
- **Under water.** With the camera below the surface, everything is seen through tinted water. The surface above
  shows the sky through a bright window and reflects the water's colour outside it.

## Physics

The waves are simulated on the CPU, so physics floats things on the same surface the renderer draws.

- **Dynamic bodies** float by density: their mass against their shape's volume of water (1000 kg/m³). A 1 m box of
  300 kg floats 30% under; a box of 2500 kg sinks. Water also slows bodies down (drag).
- **Vehicles** float on the air inside them, then flood over about 25 s and sink. The engine dies when they are 30%
  flooded. `vehicle.state(name).flooded` gives 0–1.
- **Characters** wade, more slowly the deeper the water. At chest depth (70% of their height) they swim: they float
  with their head out, move at 1.3 m/s (2 m/s sprinting) and cannot jump. They climb out where the bottom rises.
  `character.state(name)` has `swimming` and `water` (how deep the feet are, m).
- **Navmesh.** Ground more than 0.5 m under water is left out, so AI characters walk around lakes, not through them.

## Script API

- `water.surface(x, z) -> {height, normal, body} | nil`: the water surface over a point, with the waves (nil where there is
  no water). `body` is the water entity's name.
- `character.state(name)`: also `swimming` and `water`.
- `vehicle.state(name)`: also `flooded` (only when water got in).

## Checks

- `status`: the `water` line shows bodies, how many are simulated and drawn, CPU ms, and the nearest body's level, wind
  and crest height. The physics line counts bodies in water and characters swimming.
- `look` with a `camera` just above the surface and one below it. `look {"profile": true}` gives the `water` pass
  (and `underwater`) GPU time.
- `play` timelines say `wading (0.6 m deep)` and `swimming`.
- To test floating, drop a `{"primitive": "cube", "body": {"type": "dynamic", "mass": 300}}` in with
  `edit {"live": true}`. Spawn test cars on the shore *above* the terrain, or they start inside the hill.

## Cost

- CPU: 3 cascades of 64×64 FFT waves per body, about 0.3–0.5 ms per frame on the job system. The 4 bodies nearest the
  camera are simulated and drawn; farther ones are flat.
- GPU: about 1 ms for a lake filling half the screen at 1715×965 internal resolution on an A18 Pro. That includes the
  copy of the scene, the surface and its share of the reflections. Under water adds about 0.05 ms.
- The surface is a camera-centred grid of 16×16-quad patches, finest at the camera (25 cm). Patches outside the view
  are culled on the CPU.

## Limits

- Water bodies are axis-aligned rectangles at one level. There are no rivers or flowing water yet, and no waterfalls.
- Where bodies overlap, physics uses one of them (whichever comes first).
- Nothing makes waves yet: no splashes, wakes or ripples from things moving through the water.
- Swimming characters use the walk animation (there is no swim clip yet).
- Volumetric light shafts under water are not drawn. Under-water fog is uniform.
- Objects do not get wet when they leave the water.
