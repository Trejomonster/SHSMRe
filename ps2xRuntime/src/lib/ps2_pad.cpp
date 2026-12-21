#include "runtime/ps2_pad.h"
#if defined(PS2X_USE_VULKAN)
#include "ps2_vk_host.h"
#else
#include "ps2_host_backend.h"
#endif
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

static std::atomic<uint16_t> g_syntheticPadMask{0u};
void ps2SetSyntheticPadMask(uint16_t mask)
{
    g_syntheticPadMask.store(mask, std::memory_order_release);
}

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
}

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    constexpr int kGamepad = 0;
#if defined(PS2X_USE_VULKAN)
    if (ps2_vk_host::isUiCapturingPad())
    {
        data[2] = 0xFF;
        data[3] = 0xFF;
        return true;
    }

    const bool useGamepad = ps2_vk_host::isGamepadAvailable(kGamepad);
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;

    if (useGamepad)
    {
        using namespace ps2_vk_host;
        if (isGamepadButtonDown(kGamepad, GP_BTN_DPAD_UP)) clearBit(PAD_UP);
        if (isGamepadButtonDown(kGamepad, GP_BTN_DPAD_DOWN)) clearBit(PAD_DOWN);
        if (isGamepadButtonDown(kGamepad, GP_BTN_DPAD_LEFT)) clearBit(PAD_LEFT);
        if (isGamepadButtonDown(kGamepad, GP_BTN_DPAD_RIGHT)) clearBit(PAD_RIGHT);
        if (isGamepadButtonDown(kGamepad, GP_BTN_CROSS)) clearBit(PAD_CROSS);
        if (isGamepadButtonDown(kGamepad, GP_BTN_CIRCLE)) clearBit(PAD_CIRCLE);
        if (isGamepadButtonDown(kGamepad, GP_BTN_SQUARE)) clearBit(PAD_SQUARE);
        if (isGamepadButtonDown(kGamepad, GP_BTN_TRIANGLE)) clearBit(PAD_TRIANGLE);
        if (isGamepadButtonDown(kGamepad, GP_BTN_L1)) clearBit(PAD_L1);
        if (isGamepadButtonDown(kGamepad, GP_BTN_R1)) clearBit(PAD_R1);
        if (isGamepadButtonDown(kGamepad, GP_BTN_L2)) clearBit(PAD_L2);
        if (isGamepadButtonDown(kGamepad, GP_BTN_R2)) clearBit(PAD_R2);
        if (isGamepadButtonDown(kGamepad, GP_BTN_START)) clearBit(PAD_START);
        if (isGamepadButtonDown(kGamepad, GP_BTN_SELECT)) clearBit(PAD_SELECT);
        if (isGamepadButtonDown(kGamepad, GP_BTN_L3)) clearBit(PAD_L3);
        if (isGamepadButtonDown(kGamepad, GP_BTN_R3)) clearBit(PAD_R3);

        lx = getGamepadAxis(kGamepad, GP_AXIS_LEFT_X);
        ly = getGamepadAxis(kGamepad, GP_AXIS_LEFT_Y);
        rx = getGamepadAxis(kGamepad, GP_AXIS_RIGHT_X);
        ry = getGamepadAxis(kGamepad, GP_AXIS_RIGHT_Y);
    }

    if (!ps2_vk_host::isUiCapturingKeyboard())
    {
        using namespace ps2_vk_host;
        const KeyBindings kb = getKeyBindings();

        // Phone & menu navigation (D-Pad arrows by default)
        const bool gestureActive = isShsmGestureActive();
        if (!gestureActive)
        {
            if (isRawInputDown(kb.phoneUp)) clearBit(PAD_UP);
            if (isRawInputDown(kb.phoneDown)) clearBit(PAD_DOWN);
            if (isRawInputDown(kb.phoneLeft)) clearBit(PAD_LEFT);
            if (isRawInputDown(kb.phoneRight)) clearBit(PAD_RIGHT);
        }
        else
        {
            // Enemy push / grapple QTE cross mapped to Arrow keys
            if (isRawInputDown(265 /*GLFW_KEY_UP*/))    clearBit(PAD_TRIANGLE);
            if (isRawInputDown(264 /*GLFW_KEY_DOWN*/))  clearBit(PAD_CROSS);
            if (isRawInputDown(263 /*GLFW_KEY_LEFT*/))  clearBit(PAD_SQUARE);
            if (isRawInputDown(262 /*GLFW_KEY_RIGHT*/)) clearBit(PAD_CIRCLE);
        }

        // SH:SM PC keyboard & mouse actions (all rebindable)
        const bool yesNoActive    = isShsmYesNoScreenActive();
        const bool pointerActive  = isShsmPointerCursorActive();
        const bool camPhotoActive = isShsmCameraPhotoActive();
        const bool yesFromLmb     = yesNoActive && isRawInputDown(INPUT_MOUSE_LEFT);
        const bool noFromRmb      = yesNoActive && isRawInputDown(INPUT_MOUSE_RIGHT);
        const bool pointerBackRmb = !yesNoActive && pointerActive && isRawInputDown(INPUT_MOUSE_RIGHT);
        const bool camSnapLmb     = !yesNoActive && camPhotoActive && isRawInputDown(INPUT_MOUSE_LEFT);
        const bool camBackRmb     = !yesNoActive && camPhotoActive && isRawInputDown(INPUT_MOUSE_RIGHT);
        const bool rmbOverridesZoom = noFromRmb || pointerBackRmb || camBackRmb;
        const bool startFromEnterOnTitle =
            isShsmStartGameScreenActive() &&
            (isRawInputDown(257 /*GLFW_KEY_ENTER*/) || isRawInputDown(335 /*GLFW_KEY_KP_ENTER*/));
        if (!startFromEnterOnTitle &&
            (isRawInputDown(kb.interact) || isRawInputDown(kb.interactAlt) || isRawInputDown(kb.interactAlt2)))
            clearBit(PAD_CROSS);
        if (camSnapLmb || (!yesNoActive && pointerActive && isRawInputDown(INPUT_MOUSE_LEFT)))
            clearBit(PAD_CROSS);
        if (yesFromLmb)
            clearBit(PAD_SQUARE); // Sí
        if (noFromRmb || pointerBackRmb || camBackRmb || isRawInputDown(kb.phone) || isRawInputDown(kb.cancel))
            clearBit(PAD_CIRCLE); // No / Atrás / Teléfono
        if (isRawInputDown(kb.flashlight)) clearBit(PAD_TRIANGLE);
        if (isRawInputDown(kb.sprint)) clearBit(PAD_L2);
        if (!rmbOverridesZoom && isRawInputDown(kb.zoom)) clearBit(PAD_R2);
        if (isRawInputDown(kb.lookBehind)) clearBit(PAD_R1);
        if (isRawInputDown(kb.pause) || startFromEnterOnTitle) clearBit(PAD_START);

        // Left Analog Stick: WASD movement + Left Ctrl slow walk
        float kx = 0.0f, ky = 0.0f;
        if (isRawInputDown(kb.moveRight)) kx += 1.0f;
        if (isRawInputDown(kb.moveLeft))  kx -= 1.0f;
        if (isRawInputDown(kb.moveDown))  ky += 1.0f;
        if (isRawInputDown(kb.moveUp))    ky -= 1.0f;
        if (kx != 0.0f || ky != 0.0f)
        {
            const float len = std::sqrt(kx * kx + ky * ky);
            if (len > 1.0f)
            {
                kx /= len;
                ky /= len;
            }
            const float walkScale = isRawInputDown(kb.slowWalk) ? 0.62f : 1.0f;
            lx = std::clamp(kx * walkScale, -1.0f, 1.0f);
            ly = std::clamp(ky * walkScale, -1.0f, 1.0f);
        }

        // Right Analog Stick is injected directly into FUN_001028F0 as uncapped linear 1:1 mouse deltas
        // (leaving data[4]/data[5] purely for the physical gamepad right stick).
    }

    data[6] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(128.0f + lx * 127.0f)), 0, 255));
    data[7] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(128.0f + ly * 127.0f)), 0, 255));
    data[4] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(128.0f + rx * 127.0f)), 0, 255));
    data[5] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(128.0f + ry * 127.0f)), 0, 255));
    const uint16_t synth = g_syntheticPadMask.load(std::memory_order_acquire);
    if (synth != 0u)
    {
        btns &= static_cast<uint16_t>(~synth);
    }
#else
    const bool useGamepad = IsGamepadAvailable(kGamepad);
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    if (useGamepad)
    {
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2))
            clearBit(PAD_L2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2))
            clearBit(PAD_R2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
    }
    else
    {
        if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W))
            clearBit(PAD_UP);
        if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S))
            clearBit(PAD_DOWN);
        if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A))
            clearBit(PAD_LEFT);
        if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D))
            clearBit(PAD_RIGHT);
        if (IsKeyDown(KEY_X) || IsKeyDown(KEY_SPACE))
            clearBit(PAD_CROSS);
        if (IsKeyDown(KEY_C) || IsKeyDown(KEY_ESCAPE))
            clearBit(PAD_CIRCLE);
        if (IsKeyDown(KEY_Z) || IsKeyDown(KEY_KP_0))
            clearBit(PAD_SQUARE);
        if (IsKeyDown(KEY_V) || IsKeyDown(KEY_KP_1))
            clearBit(PAD_TRIANGLE);
        if (IsKeyDown(KEY_Q))
            clearBit(PAD_L1);
        if (IsKeyDown(KEY_E))
            clearBit(PAD_R1);
        if (IsKeyDown(KEY_LEFT_SHIFT))
            clearBit(PAD_L2);
        if (IsKeyDown(KEY_RIGHT_SHIFT))
            clearBit(PAD_R2);
        if (IsKeyDown(KEY_ENTER))
            clearBit(PAD_START);
        if (IsKeyDown(KEY_TAB))
            clearBit(PAD_SELECT);
    }
#endif

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
