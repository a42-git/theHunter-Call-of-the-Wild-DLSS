# theHunter: Call of the Wild DLSS

NVIDIA **DLSS / DLAA for theHunter: Call of the Wild** (theHunter: CotW for short) as a drop-in mod. The game has no DLSS of its own. This mod replaces its TAA with DLSS, and it also lets DLSS upscale when you use the game's FSR render-scale options.

You can also run [OptiScaler](https://github.com/cdozdil/OptiScaler) on top of this mod. It was tested and works.

> **Made for single player.** The mod never touches save files. The game has no anti-cheat, but online use is entirely at your own risk.

## Features
- **DLAA at native resolution** and **DLSS upscaling** with the game's FSR 1.0 settings (Quality / Balanced / Performance). DLSS picks up the render scale automatically.
- **Presets** J (default), E, F, K, L and M, switchable in game (see [Presets](#presets)).
- **Sniper scope fix:** the cross-hair reticle no longer smears or shakes, because it is drawn outside the DLAA/DLSS pass. Lens distortion and chromatic aberration are kept.
- **Texture LOD bias** adjusted for the render scale, plus a small -0.15 bump for extra texture sharpness in native DLAA.
- **Configuration file** to choose the default preset and to tune every fix. You do not need to change anything: the defaults are the recommended values, and the file explains each option.
- **Low cost:** see [Performance](#performance).
- Uses the game's own exposure value, so sun bloom and bright lights are kept.

## Requirements
- Windows, 64-bit game (D3D11) and an NVIDIA RTX GPU with a recent driver.
- Other GPUs are untested. They can probably use OptiScaler with FSR 2 or XeSS 2 instead, but I only tested on NVIDIA.
- Steam overlay and RivaTuner can stay on. Both were on during testing.

## Install
1. Get `nvngx_dlss.dll` from [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS) (`lib/Windows_x86_64/rel/`).
2. Copy `XINPUT9_1_0.dll`, `cotw_dlss.ini` and `nvngx_dlss.dll` into the game folder, next to `theHunterCotW_F.exe`.
3. Start the game. In the video settings choose **FXAA+TAA** as anti-aliasing, and **FSR Off** for DLAA, or an FSR level for DLSS upscaling.

To uninstall, delete those three files and the `cotw_dlss` folder.

## Hotkeys (game window focused)
| Key | Action |
|---|---|
| F9 | DLSS on / off (off = the game's own TAA) |
| F8 | cycle preset: J, E, F, K, L, M |

Everything else is in `cotw_dlss.ini`, grouped and commented. The log is `cotw_dlss\cotw_dlss.log` in the game folder. Set `log_level=0` to disable it.

## Presets
| Preset | Type | Notes |
|---|---|---|
| **J** (default) | Transformer, gen 1 | Best image quality. Use this one. |
| **E** | CNN | Sharp and the second best option. Use it for more fps. |
| **F** | CNN | Softer than E. |
| **K** | Transformer, gen 1 | Slightly worse than J in my tests. |
| **L**, **M** | Transformer, gen 2 | Very heavy, and they do not look great in this game. For tests only. |

Press **F8** in game to cycle through them and compare. The preset you start with is `preset` in the ini.

## Performance
GPU time of the DLSS work at 4K output, measured on an RTX 4070 Ti Super (milliseconds per frame, lower is better):

| Preset | Native 4K (DLAA) | Quality (67%) |
|---|---|---|
| E (CNN) | 1.24 | 1.10 + 0.5 |
| J (transformer gen 1) | 2.13 | 2.01 + 0.5 |
| K (transformer gen 1) | 2.19 | 2.07 + 0.5 |

When DLSS upscales, the post-processing (bloom, depth of field, tonemapping, motion blur) is redone at display size, which costs about 0.5 ms more (the "+ 0.5"). Measure it yourself with `perf_log=1` in the ini.

<!-- Add the testing screenshot here, e.g. ![fps test](docs/fps_test.png) -->

## Image comparison
Interactive slider with zoom and a drop-down to choose any two modes (DLAA, UltraQuality, Quality, Balanced, Performance) in original lossless 4K quality:

**https://YOUR-GITHUB-NAME.github.io/YOUR-REPO-NAME/compare/**

## Build from source
Requires Visual Studio (x64 Native Tools command prompt) and a clone of [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS).

    set NGX=C:\path\to\DLSS
    build.bat

This produces `XINPUT9_1_0.dll`. MinHook is included under `minhook/`.

## How it works
The mod is loaded as a proxy `XINPUT9_1_0.dll` (it forwards the real XInput calls). It hooks the D3D11 draw path with MinHook, finds the game's TAA resolve pass by its resource layout, and runs DLSS in its place using the game's depth, motion vectors, camera jitter and exposure. When the game renders below the display size, the post-processing is replayed at display size from the DLSS output.

## AI disclosure
This mod was developed with the help of Claude (Anthropic's Opus and Sonnet 5.5) in a chat interface, which wrote the code from my instructions. I did the research myself: I studied the [theHunterCotW-VR](https://github.com/vaas993/theHunterCotW-VR) mod, made RenderDoc captures to investigate the game's render pipeline, and tested and checked every change in game.

## Credits
- [NVIDIA DLSS](https://github.com/NVIDIA/DLSS) - the upscaler and SDK.
- [MinHook](https://github.com/TsudaKageyu/minhook) by Tsuda Kageyu.
- [vaas993/theHunterCotW-VR](https://github.com/vaas993/theHunterCotW-VR) - the VR mod, consulted as background research on the game's rendering. No code is used from it.
- [OptiScaler](https://github.com/cdozdil/OptiScaler) - tested on top of this mod.

## License
MIT, see [LICENSE](LICENSE). Third-party parts are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
