# Changes on Top of Upstream PS2Recomp

**SHSMRe** is built on top of [`ran-j/PS2Recomp`](https://github.com/ran-j/PS2Recomp) (GPL-3.0). Below is a transparent summary of the major subsystems added or extended in this repository:

## 1. Vulkan Hardware GS Backend (`ps2xRuntime/src/lib/gs/`, `ps2_vk_host.cpp`)
- Added a full hardware **Vulkan 1.2+** Graphics Synthesizer backend (`gs_vk_backend.inl`) alongside upstream's CPU/OpenGL backends.
- Added GLSL/SPIR-V shaders (`main`, `present_cas`, `clut_l2l`, `g_to_a`) with internal resolution scaling up to 4K, aspect ratio presets, FXAA, CAS sharpening, anisotropic filtering, color grading, and static/grain overlay control.
- Added FMV decode handling (`fullyCovered` + `canDeferLinear`) and shadow-safe texture filtering.
- Added dynamic 4× HD UI prompt texture swapping (`shsm_prompt_atlas.h`) keyed off the active input device.

## 2. Runtime, Timing, and Savestates (`ps2_runtime.cpp`, `ps2_debug_panel.cpp`)
- Decoupled presentation framerate from guest EE timing so gameplay runs smoothly up to `240 FPS` / monitor refresh rate (`Hz`) without speed-up or slow-motion.
- Added a **10-slot Savestate Manager** (`F5` freezes emulation while selecting, `F7` quick-loads).
- Added a **5-tab native-styled in-game PC Options menu** (`F4` or Pause > Options) with game fonts, UI sounds, UTF-8 accented character rendering, and dynamic bottom option descriptions.
- Added a concise **Performance HUD** (`F3`) displaying real FPS, target cap, 1% low, frame time, GPU/CPU/RAM usage, and active resolutions.

## 3. Input & DualSense Integration (`ps2_pad.cpp`, `ps2_vk_host.cpp`, `ps2_dualsense_rumble.cpp`, `ps2_audio.cpp`)
- Added full Keyboard & Mouse support with raw 1:1 mouse look, 19 rebindable actions, contextual minigame/UI bindings, and live cursor injection.
- Added DualSense HID Lightbar control and WASAPI secondary audio routing with automatic fallback to Windows default output.

## 4. Game-Specific Override Module (`ps2xRuntime/src/lib/game_overrides.cpp`)
- Added scoped runtime overrides for *Silent Hill: Shattered Memories* (`SLUS_218.99`) covering audio event routing, FOV offset, raw mouse camera, intro skip, cursor injection, and live-RAM `SH1RButton` pause menu synchronization.

## 5. Native PC Launcher (`launcher/`)
- Added a standalone Win32/WebView2 launcher (`ShatteredMemoriesLauncher`) enforcing legal BYOG SHA-256 verification, ISO9660 extraction, 4-stage source recompilation/build orchestration, 6-language UI/game sync, and full configuration persistence.
