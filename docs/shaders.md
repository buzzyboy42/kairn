# Shaders

All shaders are Slang (`shaders/*.slang`), compiled at runtime by `slangc` to the backend language (MSL on Metal)
with column-major matrices. Saving a `.slang` file recompiles it. On error the previous pipeline stays active, and
diagnostics show up in `status` / `logs` as `file.slang:line:col`.

## Conventions

- Buffers, textures and samplers each bind by declaration order in their own index space: the first declared
  buffer is buffer 0, the first texture is texture 0, and so on.
- Constant buffers use only `float4` and `float4x4` members, so CPU and GPU layouts match on every backend.
- `mul(M, v)` multiplies a column vector. CPU matrices are column-major (`engine/core/math.h`).
- Projection is reverse-Z with an infinite far plane: depth clears to 0, the test is `greater`.
- Front faces are counter-clockwise (glTF convention).

## Files

- `common.slang`: shared frame constants, bindings, atmosphere math. Include it first: its bindings come first.
  Frame constants include `viewProj` (jittered while upscaling), `viewProjNoJitter`, `prevViewProj` (last frame)
  and `debug` (x view, y raw output). Common bindings: buffer 0 frame constants; textures 0 transmittance LUT, 1 multi-scattering LUT, 2 sky-view LUT,
  3 sky panorama (mips = blurrier reflections), 4 sky irradiance, 5 exposure; samplers 0 linear clamp,
  1 lat-long (wraps horizontally). Never add a texture here: every file's slots would shift. Weather constants:
  `weather` (cover, rain, wetness, lightning), `clouds` (base, thickness, wind drift), `cloudShadow` (map corner,
  size, on), `volFog` (volumetric fog range, noise, wind). `fogTransmittance()` skips the first `volFog.x` meters
  (the volumetric pass owns them); `cloudShadowAt(tex, p)` reads the cloud shadow map.
- Weather (docs topic "lighting"): `clouds_common.slang` (include right after common: textures 6-7 3D noise,
  sampler 2 repeat; `cloudDensity()`, `marchClouds()`), `clouds.slang` (shadow map, quarter-resolution view,
  resolve; buffer 1, textures 8-9), `fog.slang` (volumetric fog trace and resolve; buffer 1, textures 8-14,
  sampler 3), `rain.slang` (streaks from the instance id; buffer 1). `atmosphere.slang` includes clouds_common
  (texture 8: the clouds for `fsSky`). The cloud shadow is texture 16 in `mesh.slang` and texture 10 in
  `gi_trace_common.slang` (so `gi.slang`'s ray results moved to texture 11).
- `atmosphere.slang`: sky LUTs (Hillaire 2020), sky lighting maps (the panorama includes clouds and lightning),
  the visible sky with sun, moon, stars and the clouds.
- `mesh.slang`: PBR (GGX, height-correlated Smith, Schlick), main light with cascaded shadows (16-tap PCF,
  cascade blending), sky light, aerial perspective and fog. Buffer 1 draw constants (a structured buffer indexed by
  `SV_InstanceID`: one draw call renders many objects), 2 vertices; textures 6-10 material (base, metal/rough,
  normal, emissive, occlusion), 11 shadow atlas, 16 cloud shadow; samplers 2 material, 3 shadow compare. Draw constants carry
  `prevModel` (last frame's transform) for motion vectors, and `skin` (x first joint matrix, y last frame's, z 1 =
  skinned). Skinning (docs topic "animation"): buffer 6 per-vertex joints/weights (`uint4`: joints 0|1, joints 2|3,
  four unorm8 weights; all-zero weights = a rigid part), buffer 7 joint matrices for every animated entity this frame
  (model space times inverse bind). `skinVertex()` runs in `vsMain` and `vsShadow`. Lighting is `shadeSurface(Surface)`, shared by meshes
  and terrain; `applyWetness()` makes rain-wet surfaces darker, glossier and puddled before shading.
  Procedural materials for generated geometry: `MaterialData::shading` arrives in `draw.emissive.w` (1 asphalt,
  2 dirt road, 3 facade, 4 flat roof, 5 tiled roof) and `proceduralMaterial()` replaces the textured inputs. With a
  procedural mode, `extra.x` (normal scale) carries a parameter (roads: half width) and `tangent.w` a 0..1 value
  (roads: junction, where markings fade). Road vertices are pulled toward the camera with distance so coarse terrain
  LODs never cover them. Facade UVs are (window column, floor); u < 0 is a blank wall, v < 0 the plinth.
  Terrain (`vsTerrain`, `fsTerrain`): buffer 3 patches (float4 x, z, size, lod), buffer 4 terrain constants (grid,
  material colors, morph ranges); textures 12 heights (R32F, read in the vertex stage), 13 normals (alpha: road shoulder mask). Patches are
  32×32-quad grids generated from the vertex id and morph toward the coarser grid with distance (CDLOD).
- Probe GI (docs topic "lighting"): `gi_common.slang` declares the GI constants and the irradiance and distance
  atlases and `giIrradiance()`, the 8-probe sampling used by `shadeSurface`; `mesh.slang` includes it after its
  own bindings (buffer 5, textures 14-15). Irradiance alpha marks usable probes. `gi_trace_common.slang` shades ray
  hits (buffer 2 probe entries, 3 instances, 4 per-triangle records: oct normal + RGBA8 albedo, 5 terrain constants,
  6 ray directions; textures 8-9 terrain). `gi_rt.slang` traces with `RayQuery` (the acceleration structure is
  buffer 7; Slang lowers it to Metal `intersection_query`). `gi.slang` has the atlas updates (one quad per probe,
  blended with the constant blend factor 1 - hysteresis) and the software tracer (heightfield march + boxes).
  `terrain_material.slang` holds the terrain layer colors, shared by `fsTerrain` and GI hits.
- Reflections (docs topic "lighting"): `reflect_common.slang` (constants and inputs: buffer 1, textures 6-13; GGX
  direction sampling, the 2x2 pixel rotation), `reflect.slang` (screen-space trace, resolve, composite),
  `reflect_rt.slang` (ray traced; then gi_common, gi_trace_common and gi_rt_common bind from buffer 2 and texture
  14). `gi_rt_common.slang` holds the ray tracing scene and `sunVisibility()`, shared with `gi_rt.slang`.
- `post.slang`: TAAU, luminance metering, exposure adaptation, bloom, AgX tonemap. Buffer 1 pass constants;
  textures 6-10 pass inputs.
- `ui.slang`: the editor's Dear ImGui overlay, alpha-blended onto the display image after tonemapping. It does not
  include `common.slang`: buffer 0 vertices (5 words each), buffer 1 32-bit indices, buffer 2 constants, texture 0
  and sampler 0. Colors are already display (sRGB) values.

The scene pass writes four targets: HDR color (SV_Target0); motion (SV_Target1, RG16F): last frame's screen
position minus this frame's, in UV units (`motionVector(curClip, prevClip)`); and for reflections the surface
(SV_Target2, RGBA16F: octahedral normal, roughness, specular occlusion) and the reflection weight (SV_Target3,
RGBA8: sqrt of EnvBRDF x occlusion x haze, a = 1 where reflections are traced). Anything drawn in the scene pass
must write all four (`sceneOut()` in mesh.slang starts with no reflection), or temporal upscaling smears it.
`common.slang` also has `octEncode`/`octDecode`, `worldFromDepth`, and the aerial perspective helpers. Raw debug views (`frame.debug.y = 1`) write display values that the
tonemap pass passes through.

The HDR target holds luminance (cd/m²) times the exposure ("pre-exposed") so it fits in fp16. Shaders that write
it multiply by `preExposure()` and clamp to `MAX_HDR`.

Opaque meshes use `fsMain`, which never discards (Apple GPUs skip hidden fragments only for pipelines without
`discard`); alpha-tested materials use `fsMainCutout`.

Saving any `.slang` file recompiles all of them; each file's pipelines are replaced together or not at all.
