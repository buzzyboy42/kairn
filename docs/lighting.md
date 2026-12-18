# Lighting

Direct light is the sun or moon with cascaded shadows (docs topic "shaders", `mesh.slang`), dimmed by **cloud
shadows**. Smooth surfaces get **traced reflections** (below). **Weather** (clouds, volumetric fog with light
shafts, rain and wet surfaces) comes after that, then **depth of field and motion blur**. Indirect light comes from the sky and from **probe GI**: light that bounced off the ground, walls and roofs, so a street in shade is lit
warm by the sunny facade across from it, and the ground under a roof goes dark instead of getting open-sky light.

## Probe GI (DDGI)

A grid of light probes follows the camera. Each probe traces 64 rays around itself, shades what they hit (sun with
a shadow ray, the sky, and the previous probes for more bounces), and keeps a small octahedral map of the
irradiance and of the distance to geometry in each direction. Surfaces blend the 8 surrounding probes; the
distance maps stop light leaking through walls in the near cascade.

- Two cascades of 32×12×32 probes: 2.5 m spacing (about 80 m around the camera) and 10 m (about 320 m). Beyond
  that, and where no probe is usable, the sky irradiance takes over.
- About 768 probes update per frame (most of the near cascade every few frames). Probes that come into range as
  the camera moves update first. When the time of day or the sun changes, probes respond quickly for a moment.
- `look` captures converge on their own camera before shooting, so a capture anywhere in the world shows settled
  light.
- Probes inside geometry (most of their rays hit backfaces) switch off and are skipped.

### What it sees

| | Hardware ray tracing (`gi = "hardware"`) | Software (`gi = "software"`) |
|---|---|---|
| Geometry | every model's ray tracing mesh (its lowest LOD), generated buildings, the terrain (≤ 512 quads per side) | the terrain heightfield, plus up to 384 boxes (model bounds ≥ 1.5 m) |
| Material | one color per triangle (the material's average texture color, procedural colors for roads and buildings, terrain layers) | box: the model's average color |
| Probes per frame | `giProbes` | a quarter of `giProbes` |

`"auto"` (default) uses hardware ray tracing where the GPU supports ray queries from fragment shaders (checked at
startup; `status` says which), else software. Emissive materials light their surroundings.

### Settings

`render.settings({gi = "auto" | "hardware" | "software" | "off", giProbes = 64..8192})` (Luau, or `run` over MCP).
`status` shows a line like `gi hardware ray tracing | 2 cascades of 32x12x32 probes (2.5 m, 10 m) | 768
probes/frame, 1979 instances | 91 meshes (5k tris)`. `look {"view": "gi"}` shows only the probe light (diffuse
indirect, white materials).

### Cost (A18 Pro, openworld town, 2048×1440 at scale 0.67)

| Part | GPU ms |
|---|---|
| scene upload + top-level acceleration structure (only rebuilt when something moved) | 0.05–0.3 |
| tracing 768 probes × 64 rays | ~0.8 |
| irradiance + distance updates | ~0.5 |
| sampling in the scene pass | ~1.5–2 |

About 2.5–3 ms in all. On the A18 Pro the openworld window runs 60 fps at 2560×1440 with GI at `scale = 0.6`, and
54 fps at 0.67 (61 without GI). The software tracer costs ~1.8 ms for its 192 probes.

### Limits

- Diffuse only: reflections are their own system (below).
- Animated characters are posed in the ray tracing scene within 40 m of the camera (see Reflections); further ones
  use their rest pose. Small detail (under ~2 m) blurs out.
- Light leaks are possible in the 10 m cascade (no visibility test there) and through walls thinner than ~0.3 m.

### Code

`engine/render/gi.h`, `gi.cpp` (scene, scheduling, passes), `shaders/gi_common.slang` (sampling, shared with
`mesh.slang`), `gi_trace_common.slang` (hit shading), `gi_rt.slang` (ray queries), `gi.slang` (probe updates,
software tracer). DEVELOPING.md has the details.

## Reflections

Smooth surfaces (roughness under 0.3, fading out by 0.5: windows, polished metal, glossy floors, wet surfaces)
reflect the world, not only the sky. Rougher ones keep the sky panorama, dimmed by the GI probes where the sky is
hidden.

- **Ray traced** (`reflections = "hardware"`, needs hardware GI): rays go through the GI scene, so they see things
  off screen and behind the camera. A hit that is visible on screen takes its color from the lit image (full
  detail); other hits are shaded like GI hits: the triangle's average color, the sun with a shadow ray, and the
  probes' light.
  Animated characters near the camera are in the ray tracing scene in their current pose, so a mirror or a wet
  street shows a walking pedestrian's front while the camera sees their back: each has its own bottom level,
  refit every frame to its CPU-skinned coarsest LOD within 12 m of the camera and every other frame out to 40 m
  (at most 48 a frame; `status` gi line `N posed`). All refits share one GPU encoder: the `gi scene` pass costs
  about 0-0.9 ms with 7 characters posed.
- **Screen space** (`reflections = "screen"`, and the fallback without hardware GI): rays march the depth buffer
  and pick up the lit image. Anything off screen falls back to the sky, so mirrors facing the camera show gaps.
- **Off**: the sky panorama only (the pre-M4b look).

One ray per 2×2 pixels per frame (a different pixel each frame, GGX-sampled for glossy surfaces), filtered back to
full resolution by depth and normal and accumulated over frames, then added to the scene before temporal upscaling.
Fast camera moves can leave a short trail on mirror-like surfaces.

Settings: `render.settings({reflections = "auto" | "hardware" | "screen" | "off"})` (`auto`, the default: ray
traced when GI runs on hardware, else screen space). `status` shows `reflections ray traced | 858x483 rays,
roughness < 0.5`. `look {"view": "reflections"}` shows the reflections in color over the scene in dim grey.

Cost (A18 Pro, openworld at 2048×1440, scale 0.67): `reflect trace`, `reflect resolve` and `reflect` (composite)
together take about 0.8 ms on a street and about 2 ms when shop windows fill the view. They only run on reflective
pixels.

Code: `engine/render/reflections.cpp`, `shaders/reflect_common.slang`, `reflect.slang` (screen-space trace,
resolve, composite), `reflect_rt.slang` (ray traced).

Water surfaces (docs topic "water") write the same reflection surface and weight, so lakes and the sea get these
reflections too. Under water, light reaching a surface is tinted by the water above it and the sun forms caustics
(`shaders/water_common.slang`, used by `shadeSurface` in mesh.slang).

## Weather: clouds, fog, rain

Set from the environment (docs topic "scene": `weather`, `clouds`, `rain`, `wetness`, `wind`, ...), e.g.
`render.env({weather = "storm", weather_transition = 60})`.

- **Volumetric clouds.** A layer from `cloud_base` up `cloud_thickness` meters that curves with the planet.
  Density is 3D noise (Perlin-Worley shapes eroded by Worley detail, generated on the CPU at startup in
  `cloud_noise.cpp`) shaped by `clouds` cover: scattered cumulus at 0.3, broken at 0.6, a grey deck near 1. Light:
  the sun through the cloud (Beer's law with multiple-scattering octaves, so thick clouds have bright tops and
  dark bases) plus the clear sky's light. They drift with `wind` (three times faster aloft). Marched at quarter
  resolution (40 steps, 5 toward the sun) with a new jitter each frame, accumulated over frames.
- **They light the world.** The sky panorama (reflections and sky light) includes a coarse march of the clouds,
  so overcast skies give grey, soft light. A 256×256 **cloud shadow map** (16 km around the camera) dims the sun
  on surfaces, GI probe hits, ray traced reflections and the fog.
- **Volumetric fog.** Within 160 m (or `shadow_distance`, if less) the height fog is marched per pixel at half
  resolution: 14 steps (jittered with interleaved gradient noise stepped each frame, so shafts converge evenly) that sample the sun's shadow maps and the cloud shadow, so sunlight through gaps
  makes **light shafts**, with drifting noise for wisps. Accumulated over frames and upsampled by depth. Beyond the
  march the analytic fog takes over, so the two meet seamlessly. It runs only when `fog_visibility` > 0. The fog
  thins above `fog_base` (scale height `fog_height`): set `fog_base` to a hill town's ground level so the presets'
  fog lies on its streets.
- **Rain.** Up to 30,000 streaks in a 40 m box that follows the camera, generated in the vertex shader (no
  buffers), slanted by the wind, 5 mm wide (thicker up close) and hidden behind walls by the depth buffer. A
  top-down depth map of what is above the camera (roofs, awnings, trees; 48 m, 12.5 cm texels, drawn with the
  shadow pipeline) hides drops under cover, so it doesn't rain indoors. Lit by the sky (and lightning).
- **Wet surfaces.** `wetness` follows the rain. Surfaces that face the sky and see it (the GI probes say whether
  something is under a roof) get darker where porous and glossier, and flat ground grows puddles that are nearly
  mirrors, so traced reflections show the street in them. Walls darken only a little.
- **Lightning** (storms): a flash every 5-20 s lights the clouds from inside, the sky and, through it, the sky light
  on everything. `render.env().lightning` reads the current flash (0-1).

Settings: `render.settings({clouds = "on" | "off", volumetricFog = "on" | "off", rain = "on" | "off"})` (all on by
default; off skips the effect for speed, the weather state carries on). `status` shows
`weather storm | clouds 1.00, rain 1.00, wet 0.62, fog 700 m | volumetric clouds on, fog on`.

Cost (A18 Pro, openworld window 2560×1440 at scale 0.67): clear sky with clouds 49 fps against 50 before M4c (about
0.5 ms); a full storm (clouds, fog, rain, wet reflections) about 2.8 ms (43 fps). In `look` profiles: `clouds`
(shadow map + view, 0.5-0.8 ms, more from above the layer), `fog trace` and `fog` (resolve + composite, about 1.5 ms
together in the window), `rain` (under 0.1 ms, including the cover map).

Limits: rain cover is only checked within 24 m of the camera (beyond it, rain under a distant awning still shows,
but it is faint there); flying through the cloud layer works but costs more.

Code: `engine/render/weather.cpp` (passes), `cloud_noise.cpp`, `engine/world/world.cpp` (`Environment::advance`:
presets, transitions, wetness, lightning), `shaders/clouds_common.slang` (density and lighting), `clouds.slang`,
`fog.slang`, `rain.slang`; `atmosphere.slang` puts the clouds in the sky and panorama; `mesh.slang`
`applyWetness`.


## Depth of field and motion blur

Lens effects on the upscaled HDR image, before exposure and bloom, so bright out-of-focus points and streaks bloom
like the real thing.

**Depth of field** follows a thin lens on a 36×24 mm sensor:
- The focal length follows the field of view: 60° is about 21 mm, 30° about 45 mm.
- The aperture is the camera's f-number (`camera.aperture`, or a shot's `aperture`). 0, the default, means none, so
  gameplay stays sharp unless a project turns it on.
- The focus is a distance, or autofocus: the median depth of five points at the screen centre, eased over about a
  sixth of a second. A shot can also keep an entity in focus.
- A long lens, a wide aperture and a close focus blur the most. A wide shot at f/8 is sharp almost everywhere. The
  blur is capped at 3% of the image height.
- How it works: a half-resolution image (at most 540 rows) with a signed circle of confusion per pixel; tiles of
  the largest one nearby; a golden-angle spiral gather of about 18 samples, where a sample nearer than the pixel
  spreads over it and one behind it can't; a small tent filter; then a blend with the sharp image wherever the
  blur is more than about a pixel.

**Motion blur** uses the motion vectors TAA already has: the camera's movement and each object's.
- The blur is the motion times the shutter (`render.settings({motionBlur = 0.5})`), so at a higher frame rate it
  shrinks, as on a real camera. It is capped at 2.5% of the image height.
- How it works: tiles of the longest motion (one pass along rows, one down columns); the longest in each 3×3 of
  tiles; a 12-sample gather along it at the depth of field's resolution, weighted by depth and each sample's own
  motion (McGuire 2012), so a moving car smears over the road behind it but the road doesn't smear over the car;
  then a blend over the sharp image.
- Camera cuts, teleports and turns of more than about 37° in one frame don't blur.

**Checking them**
- `look` with `camera {aperture, focus}` shows depth of field from anywhere.
- A `look` with the scene camera right after `play` shows the motion of `play`'s last step, as the window would
  show it, until the game moves on. Example: get into `player_car`, then `play {"input": [{"for": 2, "move_y": 1}]}`,
  then `look`. Any other `look` is a still frame.
- `look {"profile": true}` lists `depth of field` and `motion blur` with their GPU time.

**Cost** (A18 Pro, 1920×1080, `look` profile):
- Depth of field: 0.5 ms with the subject in focus and the background soft; 0.78 ms with everything but the far
  street out of focus; 0.93 ms with the whole frame at the largest blur (f/0.8, 20°).
- Motion blur: 0.34 ms when nothing moves, 0.65-0.7 ms driving at 13 m/s with the world streaking past.
- At 2560×1440 the gathers still run at 540 rows, and only the full-resolution blends grow: motion blur 0.75-0.85
  ms, depth of field 1.0 ms at its worst.
- No camera aperture means no depth of field passes at all. The Low quality preset in the launcher turns both
  effects off.
- openworld opens the lens to f/2.8 while the player aims (`scripts/main.luau`), so autofocus keeps the target at
  the crosshair sharp.

**Limits**
- The blur works on what is visible: no partial occlusion (seeing past a blurred near edge into what it hides).
- Out-of-focus highlights are soft discs, not shaped bokeh.
- Motion blur is linear over a frame (a spinning wheel blurs along a line, not an arc).
- In the window, characters' limbs blur with each bone's own motion. A `look` after `play` only has each body's
  motion, so a swinging arm looks still there.

Code: `engine/render/lens.cpp`, `shaders/lens.slang`. The camera fields are in `engine/world/props.cpp`, the shot
fields in `engine/game/director.cpp`.
