<h1 align="center">SHSMRe — Silent Hill: Shattered Memories PS2 Recompiled</h1>

<p align="center"><img src="docs/images/cover.jpg" alt="SHSMRe — Silent Hill: Shattered Memories PS2 Recompiled (Windows x64, Vulkan)"></p>

<p align="center">
  <b>English</b> · <a href="README_ES.md">Español</a>
</p>

<p align="center">
  <img alt="Platform" src="https://img.shields.io/badge/Platform-Windows%20x64-0078D6?style=flat-square&logo=windows&logoColor=white">
  <img alt="Renderer" src="https://img.shields.io/badge/Renderer-Vulkan%201.2%2B-AC162C?style=flat-square&logo=vulkan&logoColor=white">
  <img alt="Target" src="https://img.shields.io/badge/Target-SLUS__218.99%20(USA)-1F6FEB?style=flat-square">
  <img alt="License" src="https://img.shields.io/badge/License-GPL--3.0-3DA639?style=flat-square">
</p>

> **Bring your own disc.** You need a legal dump of *Silent Hill: Shattered Memories* for PlayStation 2, **USA release (`SLUS_218.99`)** (`4,812,944` bytes, SHA-256 `1F2A60A386E4A4550E5A3E30D0BF2C2F88B4BD81D29213914855C5CA8F9AC5A2`).
> This repository ships **no disc image, no game code, no game assets, no BIOS, and no compiled game binary**, and does not help you obtain them. Everything game-specific is generated locally on your machine from your own copy.

## What is this?

The PlayStation 2 version of *Silent Hill: Shattered Memories* statically recompiled into a native Windows x64 program. It is **not** an emulator: `ps2_recomp` translates the original MIPS R5900 ELF (`SLUS_218.99`) into C++20 ahead of time, which is then compiled natively and linked against a custom runtime (`ps2xRuntime`) featuring a hardware **Vulkan** GS renderer, high-FPS timing fixes, native PC controls, DualSense speaker/lightbar support, and a Win32/WebView2 launcher.

This project is actively evolving. Expect occasional visual quirks in specific scenes and keep backups of your Memory Card (`mc0/`, `mc1/`) and savestates (`savestate_slot*.bin`).

## What it adds

The highlights below; see [FEATURES](docs/FEATURES.md) for the complete catalog and every `pc_settings.ini` option.

- **Native Vulkan 1.2+ hardware GS renderer:** commercial internal resolutions (`Native`, `1366×768`, `1920×1080`, `2560×1440`, `3840×2160`, and `AUTO` monitor match), selectable aspect ratios (`4:3`, `16:9`, `21:9`, `32:9`), AMD FidelityFX CAS sharpening, FXAA, anisotropic filtering up to `16×`, soft shadows, configurable static/grain filter (`0–10`, where `0` disables it cleanly), color grading, and gameplay FOV offset.
- **High-FPS engine support (up to 240 FPS):** frame caps for `60`, `90`, `120`, `144`, `165`, `240 FPS`, plus automatic monitor refresh-rate (`Hz`) sync, with delta-time fixes across flashlight ON/OFF, running animations, and camera turns.
- **Keyboard & Mouse + dynamic 4× HD button prompts:** raw 1:1 mouse look, 19 rebindable actions, contextual controls for Title Screen (`Enter`), Yes/No prompts (`LMB`/`RMB`), object inspection puzzles (`LMB`/`RMB`), phone camera (`LMB`/`RMB`), enemy grapple cross (`↑/↓/←/→`), and live-RAM synchronized Pause Menu mouse navigation. Button glyphs and standalone icons switch automatically between **DualSense** and **KB+M** in 4× HD (`1024×256` `Font_EUR` atlas + `128×128` icons).
- **Sony DualSense integration:** authentic WASAPI routing of phone calls, voice messages, keypad dialing tones, voice notes/tape recorders, and frozen-world enemy alarms to the DualSense built-in speaker (with automatic fallback to your Windows default output device when no DualSense is connected). Dynamic Lightbar follows flashlight state and flashes green while dialing ([Audio & DualSense](docs/AUDIO.md)).
- **Modern Win32/WebView2 PC Launcher:** enforces legal BYOG verification (SHA-256 check on `SLUS_218.99`, `SYSTEM.CNF`, `DATA.ARC`, `IGC.ARC`, `MODULES/`, and `MOVIES/`), extracts ISO9660 images, runs the 4-stage recompilation/build pipeline, supports 6 UI languages synced directly to the in-game language, and exposes Graphics, Audio, Controls, Accessibility, and Savestate settings.
- **Integrated in-game PC Options & tools:** 5-tab native-styled options menu (`F4` or Pause > Options) with game UI sounds and dynamic per-option descriptions, 10-slot Savestate Manager (`F5` freezes the game while selecting, `F7` quick-loads), and a concise Performance HUD (`F3`).

| ![4K Vulkan gameplay with performance HUD](docs/images/gameplay-4k.jpg) | ![Object inspection with mouse cursor and HD prompts](docs/images/puzzle-mouse.jpg) |
| :--------------------------------------------------------------------: | :----------------------------------------------------------------------------------: |
|            4K internal resolution · Vulkan · 165 FPS HUD               |                 Object puzzle with PC cursor & HD LMB/RMB prompts                    |

| ![Dynamic HD KB+M button prompts](docs/images/prompts-kbm.jpg) | ![Dynamic HD DualSense button prompts](docs/images/prompts-dualsense.jpg) |
| :------------------------------------------------------------: | :-----------------------------------------------------------------------: |
|         Dynamic 4× HD prompts — Keyboard & Mouse               |               Dynamic 4× HD prompts — DualSense                           |

<p align="center"><img src="docs/images/phone-camera.jpg" width="70%" alt="Harry's phone camera rendered in Vulkan"><br><sub>Harry's phone camera with mouse cursor &amp; LMB/RMB support</sub></p>

## Get playing

### Quick start (Windows x64)

1. Clone this repository:
   ```sh
   git clone https://github.com/Trejomonster/SHSMRe.git
   cd SHSMRe
   ```
2. Double-click **`start-windows.bat`** (or open **`ShatteredMemoriesLauncher.exe`** from the latest Release ZIP). **No manual installation of Visual Studio, CMake, Git, or the Vulkan SDK is required** — if Visual Studio 2022 + Vulkan SDK are not installed, the launcher automatically downloads a portable `CMake + Ninja + llvm-mingw` toolchain into `%LOCALAPPDATA%\SHSMRe\toolchain\`.
3. In the launcher's **Configuration** tab, select your own **`SLUS_218.99`** ISO/BIN image or extracted game folder (or drag and drop it onto the window).
4. The launcher verifies the official SHA-256 hash, extracts the disc into local `game_data/`, recompiles `SLUS_218.99` into C++20 with `ps2_recomp`, and builds `ps2EntryRunner.exe`.
5. Once ready, the **Play** button turns icy blue and unlocks the game.

For manual CLI compilation without the launcher, prerequisites, and troubleshooting, see [BUILDING](docs/BUILDING.md).

## Tested on & Performance

Benchmarked on **Windows 11 x64 · NVIDIA GeForce RTX 4070** across all 10 saved test slots (Phase A = initial saved state, Phase B = after toggling the flashlight with `Triangle`, target cap `240 FPS`):

| Slot | 1440p Before (A / B) | 1440p Current (A / B) | 4K Current (A / B) |
| :--: | :------------------: | :-------------------: | :----------------: |
| 0    | 101.9 / 74.3 FPS     | **201.0 / 225.7 FPS** | **200.7 / 235.8 FPS** |
| 1    | 112.1 / 106.4 FPS    | **203.9 / 201.1 FPS** | **205.0 / 202.8 FPS** |
| 2    | 204.3 / 144.3 FPS    | **239.8 / 235.0 FPS** | **239.6 / 236.6 FPS** |
| 3    | 131.4 / 97.1 FPS     | **165.3 / 243.2 FPS** | **168.6 / 239.6 FPS** |
| 4    | 135.7 / 99.3 FPS     | **227.8 / 160.1 FPS** | **222.1 / 161.2 FPS** |
| 5    | 151.4 / 124.3 FPS    | **221.3 / 240.7 FPS** | **223.9 / 240.0 FPS** |
| 6    | 190.6 / 110.7 FPS    | **173.8 / 240.3 FPS** | **188.6 / 241.8 FPS** |
| 7    | 147.4 / 115.4 FPS    | **240.0 / 209.3 FPS** | **240.0 / 209.3 FPS** |
| 8    | 115.0 / 78.4 FPS     | **116.0 / 173.8 FPS** | **116.4 / 171.1 FPS** |
| 9    | 71.9 / 70.7 FPS      | **107.5 / 103.7 FPS** | **103.2 / 105.4 FPS** |

Dense scenes (Slots 8A and 9) are currently limited by the GS frontend translation cost (`~8.4–10.7 ms/frame`), while the majority of gameplay runs between `165` and `240 FPS` at both 1440p and 4K.

## What to expect

- Only the **USA PS2 release (`SLUS_218.99`)** is currently supported and verified.
- Windows x64 (`AVX2` CPU + Vulkan 1.2/1.3 GPU) is the supported platform.
- Certain very dense rooms (e.g., Slot 8A / Slot 9) can dip toward `100–116 FPS` depending on CPU single-thread performance.
- Occasional minor rendering differences vs original PS2 hardware may occur (shadow edges, FMV transitions, specific blend modes).
- **Never** attach or share disc images, `SLUS_218.99`, `DATA.ARC`, `IGC.ARC`, BIOS dumps, or compiled game binaries in issues or pull requests.

## Under the hood

```text
Your SLUS_218.99 disc/ISO
        │
        ▼
  launcher/verifier (BCrypt SHA-256 check + ISO9660 extraction)
        │
        ▼
  ps2_recomp + launcher/recomp_config/{config.toml, functions.csv}
  (10,595 functions · 61,150 code labels · 51 runtime stubs)
        │
        ▼
  Generated C++20 (local only, gitignored)
        + ps2xRuntime (Vulkan GS backend + EE/IOP/SPU2 + SH:SM overrides)
        │
        ▼
  Native x64 PC executable (ps2EntryRunner.exe)
```

Read more in the documentation:

- [Documentation Index](docs/README.md)
- [Architecture & Design](docs/DESIGN.md) — static recompilation stats, Vulkan GS renderer, memory hooks, HD prompt atlas, DualSense WASAPI routing, and launcher internals.
- [PS2Recomp Patches](docs/PS2RECOMP_PATCHES.md) — summary of changes on top of upstream `ran-j/PS2Recomp`.
- [Features & Settings](docs/FEATURES.md) — complete feature catalog and `pc_settings.ini` reference.
- [Controls & Dynamic Prompts](docs/CONTROLS.md) — Keyboard & Mouse, DualSense, contextual actions, and hotkeys.
- [Audio & DualSense](docs/AUDIO.md) — speaker routing, automatic Windows fallback, and Lightbar behavior.
- [Building from Source](docs/BUILDING.md) — automated launcher build vs manual CLI workflow.

## Credits and licence

- **[PS2Recomp](https://github.com/ran-j/PS2Recomp)** by ran-j — the static recompiler, analyzer, IOP module, and base runtime (GPL-3.0).
- **[PCSX2](https://github.com/PCSX2/pcsx2)** — reference documentation for PS2 EE, GS, VU, and SPU2 hardware behavior.
- **[raylib](https://github.com/raysan5/raylib)**, **[GLFW](https://www.glfw.org/)**, **[Dear ImGui](https://github.com/ocornut/imgui)**, **[Vulkan](https://www.vulkan.org/)**, **[FFmpeg](https://ffmpeg.org/)** (LGPL shared builds), and **Microsoft Edge WebView2** — see [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES.md).
- Documentation structure and transparency ethos inspired by [gta-sa-ps2-recompiled](https://github.com/batinium/gta-sa-ps2-recompiled).

Licensed under **GNU GPL v3.0** ([LICENSE](LICENSE)). *Silent Hill* and *Silent Hill: Shattered Memories* are registered trademarks of Konami Digital Entertainment Co., Ltd. Original game developed by Climax Studios. This project is independent, unofficial, non-commercial, and not affiliated with or endorsed by Konami Digital Entertainment or Climax Studios.

## Contributing

Contributions, bug reports, shader improvements, and compatibility notes are welcome — start with [CONTRIBUTING](CONTRIBUTING.md).

## Use of AI

In the spirit of full openness and transparency: AI coding assistants were used extensively during the development of **SHSMRe** to help write and refactor runtime C++ code, Vulkan GLSL shaders, reverse-engineering memory hooks, the Win32/WebView2 launcher UI, and this documentation. All project direction, feature design, gameplay testing across real saved states, visual/audio validation (including DualSense speaker and Lightbar testing), and release decisions are performed and verified by the maintainer.

The underlying static recompiler (`PS2Recomp`) and third-party libraries remain the work of their respective authors — see [Credits and licence](#credits-and-licence).
