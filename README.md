# SacrificeModern

A native C++20 / x64 reconstruction of **Sacrifice** (Shiny Entertainment, 2000), built to run the original game's data on modern Windows.

> **Work in progress.** Much of the game already runs: menus, campaign flow, skirmish, terrain, creatures, spells, combat, HUD, music and sound. It is not yet a complete port.

## Working so far

- Menus, campaign flow, the single-player campaign and offline skirmish against the computer
- Terrain, creatures, spells, combat, HUD, music and sound
- Saved games, stored as snapshots of the match in the port's own format
- Direct3D 11 renderer with XAudio2 audio; FFmpeg decodes audio and video
- All stock wizard and creature spell families, with their visuals
- Optional [Remastered Look](#remastered-look), smoothed drawing between ticks and enemy health bars (each marked in code as a modern addition)
- Bot difficulty (a modern addition) on the graphics options page, for skirmish and campaign: *Original*, *Cunning* (plays better by the same rules) and *Godlike* (Cunning with faster mana, tougher units and sight of its enemies)
- F10 developer inspector, F9 free camera, `--debug-trial` quick start, and `sacrifice_tools` for command-line asset inspection
- An experimental WebGPU/WebAssembly browser build (see below)

Not included: multiplayer and the Scapex map editor.

Known issues: there are still bugs in spells, the computer opponent AI and the campaign, so expect some spells, enemy behaviour and missions to differ from the original or break.

## Remastered Look

An optional modern look for both builds. It changes only how the game is drawn, never how it plays. It is on by default; turn it off on the graphics options page or start with `--classic-look`.

- **Lighting:** bloom, colour grading, ambient occlusion and sun shadows
- **Skies and weather:** volumetric skies per world, storms, denser rain and snow, puddles and settling snow
- **Land:** dense grass and plants that sway in the wind and part around your wizard, and a reworked volcano with glowing lava, ash and embers
- **Replacement art:** if the game folder has a `remastered` folder, its models (`.glb`) and textures (`.png`) replace the originals: wizards, buildings, trees, statues, spell icons, HUD and title screen. This art is not included in the repository; anything missing uses the original. The building models (with trees and statues) and the character models are off by default: switch on *Remastered Buildings* and *Remastered Characters* on the graphics options page, or start with `--remastered-models`.
- **Christmas decorations (off by default):** trees, presents, snowmen and lamp posts around altars, manaliths and mana fountains, and strings of lights on trees and buildings, on every map. Switch them on with *Christmas Decorations* on the graphics options page, or start with `--christmas`. The props are this project's own models, in `assets/christmas`, and ship with both builds; `tools/christmas/build.py` makes them in Blender.

## Contributing

Contributions are welcome. Bug reports with steps to reproduce, fixes, and comparisons against the original game's behaviour all help, especially for spells, the AI and the campaign. Open an issue or a pull request.

## Requirements

- Windows with **Visual Studio 2026** (Desktop development with C++, Windows SDK)
- An original copy of Sacrifice (e.g. GOG). No game files are included in this repository.

CMake, Ninja and vcpkg are found automatically. Dependencies are pinned in `vcpkg.json` and built into `out/` on first configure. FFmpeg is a pinned prebuilt LGPL shared build (see `cmake/ffmpeg-prebuilt.cmake`), downloaded into `out/ffmpeg` instead of being compiled.

## Build

```powershell
.\build.ps1 -Preset release
```

Other presets: `debug`, `asan`. Add `-Package` to produce a standalone build in `out/package`.

## Run

```powershell
.\out\release\SacrificeModern.exe --game-dir C:\Path\To\Sacrifice
```

The game folder is found automatically if the build sits inside it. The original `data` and `maps` folders are read, never modified. An optional `remastered` folder is read for replacement art.

### World shortcuts

Skip the menus and start a two-player skirmish with `SacrificeModern.exe --debug-pyro` or any shortcut below.
The shortcut chooses the map. Add `--wizard Shakti` or `--wizard cwl0` to choose your wizard, just as with `--map`.

| World | Shortcut | Map |
| --- | --- | --- |
| Persephone | `--debug-persephone` or `--debug-trial` | Trial |
| Charnel | `--debug-charnel` | Valley of the Dead |
| James | `--debug-james` | High Noon |
| Pyro | `--debug-pyro` | Roads |
| Stratos | `--debug-stratos` | Ferry |

Use `--debug-ethereal` to explore the Ethereal Realm. This opens the campaign scene `(et00).scp` directly.

The web build accepts the same shortcuts as URL parameters, for example `?debug-stratos`, as well as `?classic-look` and `?christmas`.

### Useful extras

- **F10**: developer inspector (assets, maps, models, animations, audio)
- **F9**: free camera
- `sacrifice_tools.exe`: command-line asset validation and inspection, plus exports for Blender and image editors:
  - `export-building` writes a building or model (such as the `alt1` altar) as a `.glb` file; `export-buildings` writes nearly all of them at once
  - `export-character` writes a wizard or creature as a rigged, animated `.glb` file
  - `export-texture` writes interface textures and icons as `.png` files

## Web build

The game also runs in the browser, with WebGPU:

```powershell
.\build.ps1 -Web -Preset release -Package -Serve
```

This opens a start page where you choose the `data` and `maps` folders of your own copy (or the whole game folder, which also picks up `remastered`). The files stay in your browser. It needs a desktop browser with WebGPU, such as Chrome or Edge.

The renderer draws the same looks as the Direct3D 11 one. The browser build is newer and less tested, so expect more rough edges.

## License

[GNU AGPL v3](LICENSE).

## Third-party

FFmpeg (prebuilt LGPL build from BtbN/FFmpeg-Builds), plus zlib, nlohmann-json and Dear ImGui via vcpkg. Their licenses are installed with the package.

Sacrifice is a trademark of its respective owners. This project is an unofficial fan reconstruction and is not affiliated with them.
