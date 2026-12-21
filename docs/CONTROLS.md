# Controls & Dynamic Prompts

SHSMRe supports seamless automatic switching between **Keyboard & Mouse** and **Sony DualSense / Gamepad**. Whenever you press a key/mouse button or touch a controller, the active input mode updates immediately and **4× HD button prompt icons** swap in real time.

## Default Keyboard & Mouse Bindings

All 19 keyboard actions can be rebound in **Launcher → Controls** or **In-Game (`F4` / Pause → Controls)**.

| Action | Default Key | PS2 Equivalent |
| --- | --- | --- |
| Move Forward / Back / Left / Right | `W` / `S` / `A` / `D` | Left Analog Stick |
| Camera Look | Mouse (raw 1:1) | Right Analog Stick |
| Run / Sprint | `Left Shift` | `L2` |
| Slow Walk (hold while moving) | `Left Ctrl` | Analog partial tilt |
| Interact / Confirm / Open Doors | `E`, `Enter`, or `Space` | `×` (Cross) |
| Flashlight Toggle | `Q` | `△` (Triangle) |
| Look Behind | `C` | `R1` |
| Zoom | `Right Click` (hold) | `R2` |
| Toggle Cell Phone | `TAB` | `Select` / Phone |
| Phone Navigation | Arrow Keys (`↑/↓/←/→`) | D-Pad |
| Pause Menu | `Esc` | `Start` |

## Contextual Controls

SHSMRe automatically adapts mouse and keyboard shortcuts to the active screen (detected via live `UI_Manager` state inspection):

| Context | Left Click | Right Click | Other |
| --- | --- | --- | --- |
| **Title Screen** (`UI_StartGame`) | — | — | `Enter` / `Num Enter` starts the game (`PAD_START`) |
| **Yes / No Prompt** (`UI_YesNo`) | **Yes** (`□`) | **No** (`○`) | Dynamic icons show `LMB`/`RMB` or `□`/`○` |
| **Object Inspection Puzzles** (`hud=[59,65]`) | **Grab / Interact** (`×`) | **Back** (`○`) | PC mouse directly drives the in-game cursor |
| **Phone Camera** (`sid=11/12`) | **Take Photo** (`×`) | **Back** (`○`) | PC mouse directly drives the viewfinder/cursor |
| **Enemy Grapple / Push** (`sid=56/57/58`) | — | — | Arrow Keys `↑/↓/←/→` map to `△/×/□/○` and icons show arrows |
| **Pause / Main Menu** (`sid=24,38,39`) | Select button | Back | Hover/click synchronized directly to live `SH1RButton` bounds in RAM |

## Dynamic 4× HD Prompt Atlas

- Powered by `ps2xRuntime/src/lib/gs/shsm_prompt_atlas.h`.
- Replaces `Font_EUR` with a crisp `1024×256` atlas and standalone UI textures (`UI_X`, `UI_Square`, `UI_PS2LeftThumbstick`, `UI_Gesture*`) with `128×128` art in PS2's `0..128` alpha range.
- Automatically switches between **DualSense** symbols and **Keyboard & Mouse** icons depending on the last input device used.
