# SHSMRe Architecture & Design

This document describes how **SHSMRe** turns a retail PS2 copy of *Silent Hill: Shattered Memories* (`SLUS_218.99`, USA) into a native Windows x64 application.

## 1. Static Recompilation Pipeline

Instead of interpreting or JIT-compiling MIPS instructions at runtime, SHSMRe uses **PS2Recomp** (`ps2xRecomp`) to translate the R5900 ELF ahead of time into C++20:

- **Input ELF:** `SLUS_218.99` (`4,812,944` bytes, SHA-256 `1F2A60A386E4A4550E5A3E30D0BF2C2F88B4BD81D29213914855C5CA8F9AC5A2`).
- **Config & Function Map:** `launcher/recomp_config/config.toml` and `launcher/recomp_config/functions.csv` (exported via Ghidra).
  - `10,595` functions
  - `61,150` code labels
  - `71,745` CSV records
  - `51` runtime-bound syscall/library stubs (`handler@0xADDRESS`)
- **Output (local only, gitignored):**
  - Generated `.cpp` units written to `ps2xRuntime/src/runner/`
  - Generated headers (`ps2_recompiled_functions.h`, `ps2_recompiled_stubs.h`) moved into `ps2xRuntime/include/`
- **Compilation:** MSVC 2022 Release x64 with C++20, Unity Build (`batch size = 32`), Precompiled Headers, and `/arch:AVX2`.

## 2. Custom Vulkan Hardware GS Renderer

Located in `ps2xRuntime/src/lib/gs/` and `ps2xRuntime/src/lib/ps2_vk_host.cpp`:

- **Frontend (`gs_frontend.cpp`):** Parses GIF packets, tracks GS register state, manages draw batching, textures, CLUTs, scissor/alpha/blend state, and dispatches draw calls to the Vulkan backend.
- **Vulkan Backend (`gs_vk_backend.inl`):**
  - Supports commercial internal resolutions (`Native`, `1366×768`, `1920×1080`, `2560×1440`, `3840×2160`, and `AUTO` monitor match).
  - Aspect ratio scaling (`4:3`, `16:9`, `21:9`, `32:9`) and borderless fullscreen toggle (`F11` / `Alt+Enter`).
  - Precompiled SPIR-V shaders (committed alongside GLSL sources in `ps2xRuntime/src/lib/gs/shaders/`):
    - `main.vert` / `main.frag` — primary GS geometry, texturing, PS2 alpha range (`0..128`), fog, blend, and color math.
    - `present_cas.vert` / `present_cas.frag` — final presentation pass with AMD FidelityFX CAS sharpening, FXAA, gamma/color grading, and static/grain overlay control (`0–10`).
    - `clut_l2l.frag` — CLUT local-to-local transfer handling.
    - `g_to_a.frag` — green-to-alpha channel conversion for PS2 post-process/shadow targets.
  - Special handling for FMV playback (`fullyCovered` + `canDeferLinear`) to prevent top-left `16×16` artifacts during video decoding.
  - Shadow-safe texture filtering (`tex_filter_mode=2`) to avoid shadow shard corruption in outdoor scenes.

## 3. High-FPS EE Scheduler & Delta-Time Fixes

Original PS2 logic expects fixed 60 Hz / 30 Hz cadence. Raising presentation framerate naively either speeds up the game (`2×`–`4×`) or slows down character animations when capped incorrectly.

- `ps2xRuntime/include/runtime/ee_scheduler.h` and `ps2_runtime.cpp` decouple rendering cadence from guest gameplay timing while allowing smooth frame pacing at `60`, `90`, `120`, `144`, `165`, `240 FPS`, or automatic monitor refresh-rate (`Hz`) sync.
- Flashlight ON and OFF paths share identical real-time progression so toggling the flashlight does not accelerate or stutter movement/camera rotation.

## 4. Climax Engine Game Overrides (`game_overrides.cpp`)

SHSM-specific hooks are isolated inside `ps2xRuntime/src/lib/game_overrides.cpp` and registered via `PS2_REGISTER_GAME_OVERRIDE`:

| Guest Address | Purpose |
| --- | --- |
| `0x00133CC8` | `Climax Audio::PlayEvent(this, eventName, flags)` — intercepts phone calls, messages, keypad tones, voice notes/recorders, and frozen-world enemy alarm events to route them through the DualSense WASAPI audio endpoint. |
| `0x00202C60` | `Camera::SetFOV` — applies configurable PC gameplay FOV offset outside psychotherapy office scenes (matches player camera vtables `0x0056CF08`, `0x0056CF28`, `0x0056C8E0`, `0x0056C900`). |
| `0x001028F0`, `0x001591A0`, `0x00159338`, `0x00207630`, `0x0020AF40` | Raw 1:1 mouse-look camera injection and sensitivity matching across horizontal/vertical axes whenever KB+M is active and the right stick is neutral. |
| `0x00190310` | Boot intro sequence hook — implements `skip_intro=1` by skipping `PUBDEV` and `INTRO` logos cleanly. |
| `0x001C74A8`, `0x001C71B8` (`0x00101EE8`) | `CCursor` pointer hook — drives the in-game cursor (phone camera, object puzzles) directly with the PC mouse position. |
| `0x002CE228`, `0x002840C8`, `0x001BBAA0` | Rendering/UI state hooks supporting clean transitions and scene fixes. |
| `UI_Manager` (`+0x7D4` HUD/Modal stack) | Live inspection of active UI screens: `UI_StartGame` (`sid=20`), `UI_MainMenu` (`sid=24`), `UI_PauseMenu` (`sid=38`), `UI_IGCPauseMenu` (`sid=39`), `UI_YesNo` (`sid=52`), Phone Camera (`sid=11/12`), Pointer Minigames (`hud=[59,65]`), Enemy Grapple (`sid=56/57/58`). |
| `SH1RButton` (vtable `0x569678`) | Reads live focus (`+0x60`) and `512×448` bounds (`+0x64..+0x70`) from RDRAM so PC mouse hover/click aligns accurately with native Pause/Main Menu buttons. |

## 5. Dynamic 4× HD Prompt Atlas (`shsm_prompt_atlas.h`)

- Located in `ps2xRuntime/src/lib/gs/shsm_prompt_atlas.h`.
- Contains a 4× HD `1024×256` replacement for `Font_EUR` plus `128×128` standalone icons (`UI_X`, `UI_Square`, `UI_PS2LeftThumbstick`, `UI_GestureCross`, `UI_GestureCircle`, `UI_GestureSquare`, `UI_GestureTriangle`) encoded in PS2's `0..128` alpha range.
- In `gs_vk_backend.inl`, the texture uploader inspects `ps2_vk_host::isLastInputKeyboardMouse()` and swaps dynamically between **DualSense** glyphs and **Keyboard & Mouse** glyphs (including `E`, `TAB`, `LMB`, `RMB`, and `↑/↓/←/→` grapple arrows) without restarting.

## 6. DualSense Audio & HID Lightbar

- `ps2xRuntime/src/lib/ps2_dualsense_rumble.cpp` and `ps2_audio.cpp` enumerate Windows WASAPI audio endpoints, identify Sony DualSense wireless/USB speaker devices, and mix routed voice streams independently with dedicated volume sliders (`0–10`).
- Automatically falls back to the Windows default output device when no DualSense is attached.
- Drives the DualSense Lightbar via HID reports (off when flashlight is off, active tint when flashlight is on, green pulse for `~0.5s` when dialing a keypad digit).

## 7. Native Win32 / WebView2 Launcher (`launcher/`)

- `launcher/src/iso9660.cpp` — pure C++ ISO9660 reader and extractor.
- `launcher/src/verifier.cpp` — Windows BCrypt SHA-256 verification of `SLUS_218.99` and required disc layout (`SYSTEM.CNF`, `DATA.ARC`, `IGC.ARC`, `MODULES/`, `MOVIES/`).
- `launcher/src/pipeline.cpp` — 4-stage automated pipeline: Verify → Extract → Recompile (`ps2_recomp`) → Build (`ps2EntryRunner.exe`).
- `launcher/src/settings_io.cpp` — reads/writes `pc_settings.ini` and `launcher_settings.json` with UTF-8 path safety (including accented Windows usernames).
- `launcher/ui/index.html` — embedded minimalist dark/frost UI with collapsible sidebar, 6 languages synced to the in-game language, and icy animated **Play** button once verified.
