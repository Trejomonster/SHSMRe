#pragma once

#if defined(PS2X_USE_VULKAN)

#include <cstdint>

struct GLFWwindow;

namespace ps2_vk_host
{
    enum KeyCode
    {
        KEY_UNKNOWN = 0,
        KEY_UP,
        KEY_DOWN,
        KEY_LEFT,
        KEY_RIGHT,
        KEY_W,
        KEY_A,
        KEY_S,
        KEY_D,
        KEY_Z,
        KEY_X,
        KEY_C,
        KEY_V,
        KEY_Q,
        KEY_E,
        KEY_ONE,
        KEY_THREE,
        KEY_ENTER,
        KEY_SPACE,
        KEY_ESCAPE,
        KEY_TAB,
        KEY_LEFT_SHIFT,
        KEY_RIGHT_SHIFT,
        KEY_LEFT_CONTROL,
        KEY_RIGHT_CONTROL,
        KEY_LEFT_ALT,
        KEY_RIGHT_ALT,
        KEY_KP_0,
        KEY_KP_1,
        KEY_F1,
        KEY_F3,
        KEY_F4,
        KEY_F5,
        KEY_F7,
        KEY_F11,
        KEY_COUNT
    };

    enum GamepadButton
    {
        GP_BTN_DPAD_UP = 0,
        GP_BTN_DPAD_DOWN,
        GP_BTN_DPAD_LEFT,
        GP_BTN_DPAD_RIGHT,
        GP_BTN_CROSS,
        GP_BTN_CIRCLE,
        GP_BTN_SQUARE,
        GP_BTN_TRIANGLE,
        GP_BTN_L1,
        GP_BTN_R1,
        GP_BTN_L2,
        GP_BTN_R2,
        GP_BTN_SELECT,
        GP_BTN_START,
        GP_BTN_L3,
        GP_BTN_R3,
        GP_BTN_COUNT
    };

    enum GamepadAxis
    {
        GP_AXIS_LEFT_X = 0,
        GP_AXIS_LEFT_Y,
        GP_AXIS_RIGHT_X,
        GP_AXIS_RIGHT_Y,
        GP_AXIS_COUNT
    };

    bool initWindow(int width, int height, const char *title);
    void shutdownWindow();

    GLFWwindow *getWindow();
    bool isWindowReady();
    bool windowShouldClose();
    void pollEvents();
    bool consumeFramebufferResized();
    void getFramebufferSize(int &w, int &h);
    void getMonitorResolution(int &w, int &h);
    int getMonitorRefreshRate();
    double getTime();
    void toggleBorderlessFullscreen();
    bool isBorderlessFullscreen();
    void setBorderlessFullscreen(bool fullscreen);
    void setCursorHidden(bool hidden);
    bool isWindowFocused();
    void setWindowResolution(int width, int height);

    // Thread-safe snapshots (safe from GameThread and MainThread)
    bool isKeyDown(int key);
    bool isKeyPressed(int key);
    bool isGamepadAvailable(int idx);
    bool isGamepadButtonDown(int idx, int btn);
    float getGamepadAxis(int idx, int axis);

    void setUiCapturingKeyboard(bool capturing);
    bool isUiCapturingKeyboard();
    void setUiCapturingPad(bool capturing);
    bool isUiCapturingPad();

    void requestGameUiSound(int soundIndex);
    int consumeGameUiSound();

    // Negative input codes represent mouse buttons for unified keyboard/mouse rebinding
    constexpr int INPUT_MOUSE_LEFT   = -1;
    constexpr int INPUT_MOUSE_RIGHT  = -2;
    constexpr int INPUT_MOUSE_MIDDLE = -3;
    constexpr int INPUT_MOUSE_BTN4   = -4;
    constexpr int INPUT_MOUSE_BTN5   = -5;

    struct KeyBindings
    {
        int moveUp      = 87;  // GLFW_KEY_W
        int moveDown    = 83;  // GLFW_KEY_S
        int moveLeft    = 65;  // GLFW_KEY_A
        int moveRight   = 68;  // GLFW_KEY_D
        int sprint      = 340; // GLFW_KEY_LEFT_SHIFT
        int slowWalk    = 341; // GLFW_KEY_LEFT_CONTROL
        int interact    = 69;  // GLFW_KEY_E
        int interactAlt = 257; // GLFW_KEY_ENTER
        int interactAlt2 = 32; // GLFW_KEY_SPACE
        int flashlight  = 81;  // GLFW_KEY_Q
        int lookBehind  = 67;  // GLFW_KEY_C
        int phone       = 258; // GLFW_KEY_TAB
        int zoom        = INPUT_MOUSE_RIGHT; // Hold Right Mouse Button
        int phoneUp     = 265; // GLFW_KEY_UP
        int phoneDown   = 264; // GLFW_KEY_DOWN
        int phoneLeft   = 263; // GLFW_KEY_LEFT
        int phoneRight  = 262; // GLFW_KEY_RIGHT
        int pause       = 256; // GLFW_KEY_ESCAPE
        int cancel      = 259; // GLFW_KEY_BACKSPACE
    };

    void setGameplayFovOffset(float degOffset);
    float getGameplayFovOffset();
    void setAspectMode(int mode);
    int getAspectMode();
    void setRumbleIntensity(int level0to10);
    int getRumbleIntensity();
    void setMouseLookConfig(bool enabled, int sens1to10, bool invertY);
    void setMouseLookCaptured(bool captured);
    bool sampleMouseLookAxes(float &outRx, float &outRy);
    bool consumeRawMouseDelta(float &outDx, float &outDy, int &outSensLevel, bool &outInvertY);
    bool getWindowMouseNormalized(float &outNx, float &outNy, uint64_t &outMoveSeq);
    void setShsmPointerCursorActive(bool active);
    bool isShsmPointerCursorActive();
    void setShsmStartGameScreenActive(bool active);
    bool isShsmStartGameScreenActive();
    void setShsmYesNoScreenActive(bool active);
    bool isShsmYesNoScreenActive();
    void setShsmCameraPhotoActive(bool active);
    bool isShsmCameraPhotoActive();
    void setShsmGestureActive(bool active);
    bool isShsmGestureActive();
    void notifyShsmGestureTextureDrawn();
    bool isLastInputKeyboardMouse();

    void setKeyBindings(const KeyBindings &kb);
    KeyBindings getKeyBindings();
    bool isRawInputDown(int inputCode);
    bool isRawInputPressed(int inputCode);
    int pollAnyRebindInput(); // Returns newly pressed GLFW key or INPUT_MOUSE_* code, or 0
    const char *getInputDisplayName(int inputCode);
} // namespace ps2_vk_host

#endif // PS2X_USE_VULKAN
