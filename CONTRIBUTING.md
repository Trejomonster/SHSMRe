# Contributing to SHSMRe

Thank you for your interest in improving **SHSMRe**.

## Legal & Repository Rules (Strict)

1. **Zero copyrighted material.** Never commit, attach, or link to:
   - Disc images (`.iso`, `.bin`, `.img`), `SLUS_218.99`, `DATA.ARC`, `IGC.ARC`, `MODULES/`, `MOVIES/`, or `SYSTEM.CNF`.
   - PlayStation 2 BIOS dumps.
   - Generated C++ output produced by `ps2_recomp` (`ps2xRuntime/src/runner/`, `ps2_recompiled_functions.h`, `ps2_recompiled_stubs.h`).
   - Compiled game executables (`ps2EntryRunner.exe`, DLLs, or packaged builds containing game data).
2. **Keep personal state out of commits.** Do not commit `pc_settings.ini`, `launcher_settings.json`, `mc0/`, `mc1/`, or `savestate_slot*.bin`.
3. **License.** By contributing, you agree that your changes are licensed under **GNU GPL v3.0** ([LICENSE](LICENSE)).

## Reporting Bugs

When opening an issue, please include:

- Your Windows version, CPU, GPU, and Vulkan driver version.
- Internal resolution, aspect ratio, FPS cap, and VSync settings.
- Whether you are using Keyboard & Mouse or a DualSense / gamepad.
- Exact steps to reproduce (location/scene, actions, flashlight state, audio device setup).
- Relevant log lines from `last_run.log` (without personal paths if preferred).

## Code Style & Testing

- Keep SH:SM-specific memory hooks scoped inside `ps2xRuntime/src/lib/game_overrides.cpp`.
- Guard any GS renderer changes carefully so both standard gameplay and FMV playback remain accurate.
- When adding a setting, wire it through both `pc_settings.ini` (in-game options menu) and `launcher/src/settings_io.cpp` + `launcher/ui/index.html`.
- Rebuild and smoke-test in Release x64 before submitting a pull request.
