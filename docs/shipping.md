# Shipping: cooked data

The engine loads the source files a project is made of (glTF, PNG, Slang, terrain settings), but it doesn't
re-process them on every start. The expensive work is done once, and the result is kept as **cooked** files that
later starts load directly. Cooking is automatic, and every change to a source file is picked up as before.

## What is cooked

| Data | Cooked as | Kept under | Rebuilt when |
|---|---|---|---|
| Shaders (`shaders/*.slang`) | Slang's output (MSL on Metal) | `build/cooked/shaders/<name>.<hash>.metal`, shared by all projects | The file, anything it `#include`s, the target or slangc changes (content hash) |
| Models (`.glb`, `.gltf`, `.fbx`, `.obj`) | Optimised vertex and index buffers, LODs, skin and bone points, nodes, materials, and their textures | `build/cooked/<project>/models/<path>.model` | The model file, its external images or its `.bin` buffers change (size and time), or the cook format changes |
| Model textures | A full mip chain built on the CPU, block-compressed: BC1 colour (BC3 with alpha), BC1 for metal/rough and occlusion, BC5 for normal maps | Inside the model's file | With the model |
| Terrain heights (noise) | The generated height grid | `build/cooked/<project>/terrain/heights_<hash>.bin` | Any terrain setting that shapes the noise changes. Flat areas and roads are applied on top at load. |

The numbers for openworld on an A18 Pro:

| What | Before | Cooked |
|---|---|---|
| Shaders | 2.9 s | 36 ms |
| Terrain | 0.86 s | 0.13 s |
| MCP ready | 4.7 s | 0.83 s |
| A 1024 px crate with three textures | 287 ms and 16.8 MB as RGBA8 | 7 ms and 2.7 MB |

Textures:
- Mips are averaged in linear light for colour, and renormalised for normal maps.
- Normal maps keep only X and Y. `mesh.slang` rebuilds Z, so an uncompressed normal map works the same way.
- On a GPU without BC formats (`DeviceInfo::bcTextures`), textures are cooked as RGBA8 with mips. A cooked file made
  for the other kind is rebuilt.

## Texture streaming

Textures of cooked models are streamed. Only their small mips are on the GPU at first: every level up to 128 px on
the longest side, a few KB per texture. Each frame the renderer reports, for every visible material, how many screen
pixels one UV unit covers. That is the part's UV density (its median length per UV unit, weighted by area and
measured at cook time) times its scale, divided by its distance. From this the streamer works out the level each
texture needs, then:

- **Loads ahead.** It wants a level 0.6 of a mip finer than needed, so detail arrives before it is visible.
- **Fits the budget.** When the wanted levels add up to more than the budget, it drops a level from the texture with
  the most texels per screen pixel, and repeats.
- **Reads in the background.** Missing levels are read from the cooked file on background threads (four at a
  time). A texture with the new levels is then built: the new levels are uploaded, the rest are copied on the GPU,
  and it is swapped in behind the same handle. Materials never change.
- **Shrinks at once.** Levels nobody needs are released after 3 s unseen, or straight away when over budget.

The budget is the `textureBudget` render setting (MB, default 512; openworld's project.json sets 64). `status`
shows the streaming state on its assets line, for example `textures 3 streamed, 2.7 of 64 MB, 0 loading, 0 behind`.
`render.textures()` in `run` lists each texture's resident, wanted and needed level.

Measured in openworld with the crates' three 1024 px textures:
- The 0.04 MB at the start becomes 2.7 MB up close.
- Moving toward them at 15 m/s from 70 m, levels arrive ahead of need: no frame showed a texture coarser than needed.
- With `textureBudget = 1` they hold at level 1 (0.67 MB).
- A teleport next to them shows the coarse level for one or two frames.
- Models loaded without cooking (`--no-cook`) and generated models upload their textures whole.

## Using it

- Nothing to do in development. The first load of anything cooks it, and later loads read the cooked copy. The log
  says which: `loaded assets/crate.glb (cooked): ...` or `... (cooked it)`. `status` shows `cook: N loaded cooked,
  M cooked now` on its assets line.
- `tools/cook.sh projects/openworld` (or `kairn --project ... --cook`) builds everything a project needs and quits:
  all shaders, every model file under the project folder, and the terrain. The exit code is 1 if anything failed.
- `--no-cook` loads everything from source and writes no cooked files, to rule the cache out when something looks
  wrong.
- Deleting `build/cooked` is always safe: everything is rebuilt.

## Packaging a game

```bash
tools/package.sh projects/openworld                  # -> dist/Open World.app, signed ad hoc
tools/package.sh projects/openworld --sign "Developer ID Application: ..."   # your own identity
```

The script:
1. Builds the engine and cooks the project.
2. Assembles `dist/<title>.app`:
   - `Contents/MacOS/<name>`: the engine.
   - `Contents/Frameworks/libphonon.dylib`: Steam Audio, found through `@executable_path/../Frameworks`. The build
     tree's rpath is removed.
   - `Contents/Resources/game.json`: marks a packaged game.
   - `Contents/Resources/game/`: the project without its model sources (`.glb`, `.gltf`, `.bin`, `.fbx`, `.obj`),
     which are cooked.
   - `Contents/Resources/engine/data/`: fonts, base styles, the launcher and the cinematic overlay.
   - `Contents/Resources/cooked/`: the project's cooked files, and the latest build of each shader.
3. Writes Info.plist: title, `com.kairn.<name>`, version, macOS 26 or later (what the engine is built for), games category.
4. Signs Steam Audio, then the app, and checks it with `codesign --verify --deep --strict`.

`project.json` can set `"title"` (the app's and window's name) and `"version"`.

### A packaged game

- It runs in **shipping mode**: the engine finds `game.json` in its bundle's Resources and reads only from there,
  cooked files included even though their sources are gone. It writes nothing inside the signed bundle. There is no
  MCP server (no open port), no editor (Tab), no fly camera (F1) and no file watching.
- It opens with the **launcher** (`data/ui/launcher.rml`, `engine/app/launcher.cpp`). This is the game's title over
  the running world with the HUD hidden, and Play, Settings and Quit.
  - Settings: quality (Low: no GI, screen-space reflections, no clouds or volumetric fog; Medium: software GI;
    High: everything on auto), resolution scale 50-100%, volume and fullscreen.
  - They are saved to `~/Library/Application Support/Kairn/<name>/settings.json` and applied at every launch. Saved
    games are kept next to them.
- `--launcher` shows the launcher in development too. It then uses the same settings file.
- Checked on this Mac: a copy of `Open World.app` outside the repo ran with reads of the Kairn folder, Xcode and
  `/Library/Developer` blocked (`sandbox-exec`). Shaders, models, textures and terrain all loaded from the bundle,
  with no errors.

### Signing

Without `--sign`, the app is signed ad hoc. It runs on the Mac that built it. On another Mac, Gatekeeper asks first:
right-click the app and choose Open. To give it to other people without that warning, sign with a Developer ID
identity (`security find-identity -v -p codesigning` lists yours; the script then adds the hardened runtime and a
timestamp) and notarize the result with `xcrun notarytool`.

### Credit: Kairn's NOTICE

Kairn is licensed under the Apache License 2.0. Anything you distribute that is built with it, a game included, must
keep the credit in Kairn's `NOTICE` file with it (section 4(d) of the licence): in your credits, documentation or
third-party notices. `tools/package.sh` puts `NOTICE`, `LICENSE` and the bundled libraries' licences in
`Contents/Resources/licenses/`, and the launcher shows "Made with Kairn". If your game has a credits screen, add the
NOTICE line there too.

## Releasing Kairn

`tools/release.sh` builds the downloadable engine, `dist/Kairn-<version>-macOS.zip` (about 46 MB): `bin/kairn`,
Steam Audio in `lib/`, the Slang shader compiler in `slang/`, `data/`, `shaders/`, `projects/`, `docs/`, the run,
cook and package scripts, `CLAUDE.md`, `AGENTS.md`, `.mcp.json`, and every licence. A `.kairn-sdk` file marks the
folder: an engine started from its `bin/` takes that folder as its root and its own `slang/bin/slangc` as the
shader compiler, so it runs from anywhere without the source tree. `--demo` also packages openworld as
`Kairn-Open-World-<version>-macOS.zip`. The version is `project(Kairn VERSION ...)` in `CMakeLists.txt`.

For a public release, sign with a **Developer ID Application** certificate and notarize:

    xcrun notarytool store-credentials kairn --apple-id <apple id> --team-id <TEAMID>   # once; asks for an app-specific password
    tools/release.sh --sign "Developer ID Application: <Name> (<TEAMID>)" --notarize kairn --demo

The engine zip is notarized (a zip can't be stapled; Gatekeeper checks online). The demo app is notarized and
stapled. Upload both zips to the GitHub release. Only projects tracked in git go into the zip: anything else in
`projects/` is someone's own work and stays out.

**Windows.** `tools/release_windows.sh` (Git Bash, after a build) makes `dist/Kairn-<version>-windows.zip` the same
way: `bin/kairn.exe` with `phonon.dll`, `dxcompiler.dll` and `dxil.dll`, `slang/bin/slangc.exe` and its DLLs, and the
rest as on macOS. The Windows workflow runs it on every push, checks that the unzipped folder cooks the sandbox with
its own shader compiler, and keeps the zip as the `kairn-windows-download` artifact: attach that to the release.

## For engine work

- When you change what a cooked thing contains, bump its version so old files are rebuilt:
  - `kCookVersion` in `engine/assets/assets.cpp` for the model layout or what `prepare()` produces (meshes, LODs,
    texture building in `engine/assets/textures.cpp`);
  - `kNoiseVersion` in `engine/terrain/terrain.cpp` for the terrain generator.
  Shader keys hash their sources, so shaders need no version (except the HLSL post-processing for Direct3D 12:
  bump the `prepare-N` suffix in `engine/render/shader_compiler.cpp` when `prepareHlsl` changes).
- Shared pieces are in `engine/core/cook.h`: a content hash, file stamps, the binary writer and reader, and files
  written atomically.
- In a packaged game (`cook::setShipping(true)`, M12c), cooked files are used even though their sources aren't
  there, and shaders are read from `<name>.<target>`.

## Limits

- Model textures are BC1/BC3/BC4/BC5 (stb_dxt), not BC7, so colour gradients band a little more.
- A changed model also rebuilds its textures. Textures shared between model files are cooked once per model.
- Streaming judges detail per material from the part's median UV density. A part whose UVs vary a lot (a tiled
  floor and a detailed trim in one material) gets one level for all of it.
- Ray-traced reflections and GI don't ask for detail. They use the average colour, or whatever level is resident.
- Scene and cell JSON, Luau and audio files are read from source every time; they are already quick to load.
- Metal still compiles the MSL when pipelines are made. The OS keeps the result per app, so later launches take tens
  of ms, but the first launch of a packaged game on a Mac takes a while: 9 s for openworld here, with the window
  blank. Precompiled metallibs would remove that, but they need Apple's Metal Toolchain (not installed here).
- A packaged game still contains the MCP and editor code. Shipping mode makes them unreachable; they aren't left out
  of the build.
