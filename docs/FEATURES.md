# Features & Settings Catalog

All runtime settings are stored in `pc_settings.ini` alongside `ps2EntryRunner.exe` and synchronized bidirectionally between the **Win32/WebView2 Launcher** and the **in-game PC Options menu** (`F4` or Pause > Options).

## Feature Highlights

| Category | Features |
| --- | --- |
| **Graphics** | Native Vulkan 1.2+ GS renderer · Commercial internal resolutions (`Native`, `1366×768`, `1920×1080`, `2560×1440`, `3840×2160`, `AUTO`) · Aspect ratios (`4:3`, `16:9`, `21:9`, `32:9`) · Borderless fullscreen (auto-hides cursor) · VSync · FPS caps (`60–240` + Monitor `Hz` auto-sync) · Anisotropic filtering (up to `16×`) · Texture filtering modes · FXAA · AMD FidelityFX CAS sharpening · Soft shadows · Static/grain filter (`0–10`) · Color grading / Gamma · Gameplay FOV offset |
| **Audio** | Master volume (`0–10`) · DualSense speaker routing for phone calls, voice messages & keypad dialing tones · Separate DualSense speaker routing for voice notes / tape recorders · Independent volume sliders (`0–10`) · Auto-fallback to Windows default output device when no DualSense is connected |
| **Controls** | Full Keyboard & Mouse support with raw 1:1 mouse look · 19 rebindable `kb_*` actions · DualSense / XInput auto-switching · Contextual bindings for Title (`Enter`), Yes/No (`LMB`/`RMB`), Object Puzzles (`LMB`/`RMB`), Phone Camera (`LMB`/`RMB`), Enemy Grapple (`↑/↓/←/→`) · Live-RAM synchronized Pause Menu mouse · Dynamic 4× HD button prompt icons |
| **Accessibility** | DualSense Lightbar (flashlight state + green dialing pulse) · Frozen-world enemy alarm routing to DualSense speaker · Skip boot intros (`PUBDEV` + `INTRO`) |
| **Tools & UI** | 5-tab native in-game options menu with per-option descriptions · 10-slot Savestate Manager (`F5` freezes game, `F7` quick-load) · Performance HUD (`F3`) · 6 launcher languages synced directly to in-game language |

## Key Shortcuts

| Key | Action |
| --- | --- |
| `F3` | Toggle concise Performance HUD |
| `F4` | Open / close PC Options menu (`Graphics`, `Audio`, `Controls`, `Accessibility`) |
| `F5` | Open 10-slot Savestate Manager (pauses/freezes game while selecting) |
| `F7` | Quick-load active savestate slot |
| `F11` / `Alt+Enter` | Toggle Windowed / Borderless Fullscreen |

## Configuration Persistence

- `pc_settings.ini` — all graphics, audio, controls (`kb_*`), accessibility, and language settings.
- `launcher_settings.json` — launcher UI language, verified game data directory, and verified `SLUS_218.99` SHA-256 hash.
- `mc0/` & `mc1/` — PS2 Memory Card directories.
- `savestate_slot*.bin` — quick-save slots (`0–9`).
