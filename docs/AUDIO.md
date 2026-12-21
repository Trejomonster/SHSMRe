# Audio & DualSense Integration

SHSMRe adds authentic **Sony DualSense** speaker audio routing and dynamic Lightbar behavior on Windows using WASAPI and HID.

## DualSense Speaker Audio Routing

Instead of playing every sound exclusively through your main speakers/headphones, SHSMRe intercepts specific *Silent Hill: Shattered Memories* audio events (`0x00133CC8`) and routes them to a selectable secondary Windows audio output device:

| Category | Option Group | What Plays on the Secondary Device |
| --- | --- | --- |
| **Phone Calls & Messages** | `Phone Audio Out` + `Call Volume (0–10)` | Outgoing & incoming phone calls (including call sequences into cutscenes), saved voice messages in the phone, and keypad dialing tones (`0–9`, `*`, `#`). |
| **Voice Notes / Recorders** | `Voice Note Out` + `Voice Note Volume (0–10)` | Field tape recorders and voice notes played back in the world. |
| **Enemy Alarm** | `Enemy Alarm (DS)` toggle | Frozen-world enemy proximity alarm (menu/UI static is intentionally kept on the main output so only diegetic phone/alarm audio uses the DualSense speaker). |

- Default volume level for calls and voice notes is `5` (out of `10`), giving headroom above the original mix.
- Each group has its own independent output device selector and volume slider in both the **Launcher → Audio** tab and the **In-Game Options → Audio** tab (`F4`).

## Automatic Windows Default Fallback

- When a **DualSense** is connected, the automatic selector displays **`AUTO (DUALSENSE)`** and routes directly to the DualSense speaker endpoint.
- When **no DualSense** is connected, the selector displays **`AUTO (<Windows Default Output Device>)`** and seamlessly plays all phone/note/alarm audio through your regular speakers or headphones with zero silent audio bugs.

## DualSense Lightbar

Configurable under **Accessibility → DualSense Lightbar**:

- **Flashlight OFF:** Lightbar is turned off.
- **Flashlight ON:** Lightbar glows with the configured flashlight tint.
- **Dialing a Number:** Flashes **green** for roughly `0.5 seconds` synchronized with the keypad dial tone.
