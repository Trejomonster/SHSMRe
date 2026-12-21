# Third-Party Notices

**SHSMRe** builds on top of the following open-source projects and platform libraries. All copyrights remain with their respective authors.

| Project | Purpose | License |
| --- | --- | --- |
| [PS2Recomp](https://github.com/ran-j/PS2Recomp) (ran-j) | Base MIPS R5900 static recompiler, analyzer, IOP module, and runtime | GPL-3.0 |
| [raylib](https://github.com/raysan5/raylib) | Windowing/input integration and cross-platform host layer | zlib/libpng |
| [GLFW](https://www.glfw.org/) | Desktop windowing, raw mouse input, and Vulkan surface creation | zlib/libpng |
| [Dear ImGui](https://github.com/ocornut/imgui) | Runtime debug UI, performance HUD (`F3`), and savestate/options overlays | MIT |
| [Vulkan SDK / Headers](https://www.vulkan.org/) | Hardware graphics backend for the PS2 GS renderer | Apache-2.0 / MIT |
| [FFmpeg](https://ffmpeg.org/) (`ffmpeg-msvc-prebuilt`) | MPEG video decoding for PS2 FMV sequences (linked dynamically) | LGPL-2.1+ |
| [Microsoft.Web.WebView2](https://developer.microsoft.com/en-us/microsoft-edge/webview2/) | Embedded modern HTML/CSS/JS UI host for `ShatteredMemoriesLauncher` | Microsoft WebView2 SDK License |
| [ELFIO](https://github.com/serge1/ELFIO) | PS2 ELF parsing in `ps2xRecomp` / `ps2xAnalyzer` | MIT |
| [toml11](https://github.com/ToruNiina/toml11) | TOML config parsing in `ps2xRecomp` | MIT |
| [fmt](https://github.com/fmtlib/fmt) | String formatting in `ps2xRecomp` | MIT |

## Optional / Non-redistributed SDKs

The `third_party/` directory is **excluded** from this repository (`.gitignore`) and is not required to build or run SHSMRe.

## Trademarks & Original Game

*Silent Hill* and *Silent Hill: Shattered Memories* are registered trademarks of **Konami Digital Entertainment Co., Ltd.** The original PlayStation 2 title was developed by **Climax Studios**. This project contains no copyrighted game code, data, audio, video, or trademarks from the retail disc.
