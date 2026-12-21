#if defined(PS2X_USE_VULKAN)

#include "ps2_vk_host.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iostream>
#include <mutex>

namespace ps2_vk_host
{
    namespace
    {
        struct KeyMapEntry
        {
            int hostKey;
            int glfwKey;
        };

        constexpr KeyMapEntry kKeyMap[] = {
            {KEY_UP, GLFW_KEY_UP},
            {KEY_DOWN, GLFW_KEY_DOWN},
            {KEY_LEFT, GLFW_KEY_LEFT},
            {KEY_RIGHT, GLFW_KEY_RIGHT},
            {KEY_W, GLFW_KEY_W},
            {KEY_A, GLFW_KEY_A},
            {KEY_S, GLFW_KEY_S},
            {KEY_D, GLFW_KEY_D},
            {KEY_Z, GLFW_KEY_Z},
            {KEY_X, GLFW_KEY_X},
            {KEY_C, GLFW_KEY_C},
            {KEY_V, GLFW_KEY_V},
            {KEY_Q, GLFW_KEY_Q},
            {KEY_E, GLFW_KEY_E},
            {KEY_ONE, GLFW_KEY_1},
            {KEY_THREE, GLFW_KEY_3},
            {KEY_ENTER, GLFW_KEY_ENTER},
            {KEY_SPACE, GLFW_KEY_SPACE},
            {KEY_ESCAPE, GLFW_KEY_ESCAPE},
            {KEY_TAB, GLFW_KEY_TAB},
            {KEY_LEFT_SHIFT, GLFW_KEY_LEFT_SHIFT},
            {KEY_RIGHT_SHIFT, GLFW_KEY_RIGHT_SHIFT},
            {KEY_LEFT_CONTROL, GLFW_KEY_LEFT_CONTROL},
            {KEY_RIGHT_CONTROL, GLFW_KEY_RIGHT_CONTROL},
            {KEY_LEFT_ALT, GLFW_KEY_LEFT_ALT},
            {KEY_RIGHT_ALT, GLFW_KEY_RIGHT_ALT},
            {KEY_KP_0, GLFW_KEY_KP_0},
            {KEY_KP_1, GLFW_KEY_KP_1},
            {KEY_F1, GLFW_KEY_F1},
            {KEY_F3, GLFW_KEY_F3},
            {KEY_F4, GLFW_KEY_F4},
            {KEY_F5, GLFW_KEY_F5},
            {KEY_F7, GLFW_KEY_F7},
            {KEY_F11, GLFW_KEY_F11},
        };

        struct GamepadSnap
        {
            bool available = false;
            std::array<uint8_t, GP_BTN_COUNT> buttons{};
            std::array<float, GP_AXIS_COUNT> axes{};
        };

        struct HostState
        {
            GLFWwindow *window = nullptr;
            bool glfwInitialized = false;
            std::atomic<bool> ready{false};
            std::atomic<bool> resized{false};

            bool borderlessFullscreen = false;
            int savedX = 100;
            int savedY = 100;
            int savedW = 1280;
            int savedH = 720;

            std::mutex inputMutex;
            std::atomic<bool> uiCapturingKeyboard{false};
            std::atomic<bool> uiCapturingPad{false};
            std::atomic<int> pendingGameUiSound{-1};
            std::atomic<float> gameplayFovOffset{0.0f};
            std::atomic<int> aspectMode{0};
            std::atomic<int> rumbleIntensity{10};
            std::atomic<bool> windowFocused{true};
            std::atomic<bool> mouseLookEnabled{true};
            std::atomic<int> mouseLookSens{5};
            std::atomic<bool> mouseLookInvertY{false};
            std::atomic<bool> mouseLookCaptured{false};
            bool hasPrevMousePos = false;
            double prevMouseX = 0.0;
            double prevMouseY = 0.0;
            double lastMouseSampleTime = 0.0;
            float mouseAxisX = 0.0f;
            float mouseAxisY = 0.0f;
            float mouseIdleSec = 0.0f;
            float pendingMouseDx = 0.0f;
            float pendingMouseDy = 0.0f;
            double winMouseX = 0.0;
            double winMouseY = 0.0;
            int winClientW = 1280;
            int winClientH = 720;
            bool hasWinMousePos = false;
            uint64_t winMouseMoveSeq = 0u;
            std::atomic<bool> shsmPointerCursorActive{false};
            std::atomic<bool> shsmStartGameScreenActive{false};
            std::atomic<bool> shsmYesNoScreenActive{false};
            std::atomic<bool> shsmCameraPhotoActive{false};
            std::atomic<bool> shsmGestureScreenActive{false};
            std::atomic<double> shsmLastGestureTexTime{-10.0};
            std::atomic<bool> lastInputKeyboardMouse{false};
            bool inputDeviceInitialized = false;
            double lastMouseCheckX = 0.0;
            double lastMouseCheckY = 0.0;
            KeyBindings keyBindings{};
            std::array<uint8_t, 360> rawKeysDown{};
            std::array<uint8_t, 360> rawKeysPrev{};
            std::array<uint8_t, 360> rawKeysPressed{};
            std::array<uint8_t, 8> mouseBtnsDown{};
            std::array<uint8_t, 8> mouseBtnsPrev{};
            std::array<uint8_t, 8> mouseBtnsPressed{};
            std::array<uint8_t, KEY_COUNT> keysDown{};
            std::array<uint8_t, KEY_COUNT> keysPressed{};
            std::array<uint8_t, KEY_COUNT> prevKeysDown{};
            std::array<GamepadSnap, 4> gamepads{};
        };

        HostState &state()
        {
            static HostState s;
            return s;
        }

        void framebufferSizeCb(GLFWwindow * /*win*/, int /*w*/, int /*h*/)
        {
            state().resized.store(true, std::memory_order_release);
        }
    } // namespace

    bool initWindow(int width, int height, const char *title)
    {
        HostState &s = state();
        if (s.window)
            return true;

        if (!glfwInit())
        {
            std::cerr << "[VK-Host] glfwInit failed" << std::endl;
            return false;
        }
        s.glfwInitialized = true;

        if (!glfwVulkanSupported())
        {
            std::cerr << "[VK-Host] glfwVulkanSupported returned false" << std::endl;
            glfwTerminate();
            s.glfwInitialized = false;
            return false;
        }

        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);

        s.window = glfwCreateWindow(width, height, title ? title : "PS2-Recomp [Vulkan]", nullptr, nullptr);
        if (!s.window)
        {
            std::cerr << "[VK-Host] glfwCreateWindow failed" << std::endl;
            glfwTerminate();
            s.glfwInitialized = false;
            return false;
        }

        s.savedW = width;
        s.savedH = height;
        glfwGetWindowPos(s.window, &s.savedX, &s.savedY);
        glfwSetFramebufferSizeCallback(s.window, framebufferSizeCb);
        s.resized.store(false, std::memory_order_release);
        s.ready.store(true, std::memory_order_release);
        return true;
    }

    void shutdownWindow()
    {
        HostState &s = state();
        s.ready.store(false, std::memory_order_release);
        if (s.window)
        {
            glfwDestroyWindow(s.window);
            s.window = nullptr;
        }
        if (s.glfwInitialized)
        {
            glfwTerminate();
            s.glfwInitialized = false;
        }
    }

    GLFWwindow *getWindow()
    {
        return state().window;
    }

    bool isWindowReady()
    {
        return state().ready.load(std::memory_order_acquire) && state().window != nullptr;
    }

    bool windowShouldClose()
    {
        HostState &s = state();
        return !s.window || glfwWindowShouldClose(s.window) != 0;
    }

    void pollEvents()
    {
        HostState &s = state();
        if (!s.window)
            return;

        glfwPollEvents();

        std::array<uint8_t, KEY_COUNT> nextDown{};
        for (const auto &km : kKeyMap)
        {
            nextDown[km.hostKey] = (glfwGetKey(s.window, km.glfwKey) == GLFW_PRESS) ? 1u : 0u;
        }

        std::array<GamepadSnap, 4> nextGp{};
        for (int i = 0; i < 4; ++i)
        {
            const int jid = GLFW_JOYSTICK_1 + i;
            if (!glfwJoystickPresent(jid))
                continue;

            GLFWgamepadstate gpState{};
            if (glfwJoystickIsGamepad(jid) && glfwGetGamepadState(jid, &gpState))
            {
                nextGp[i].available = true;
                nextGp[i].buttons[GP_BTN_DPAD_UP] = gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_UP];
                nextGp[i].buttons[GP_BTN_DPAD_DOWN] = gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN];
                nextGp[i].buttons[GP_BTN_DPAD_LEFT] = gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT];
                nextGp[i].buttons[GP_BTN_DPAD_RIGHT] = gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT];
                nextGp[i].buttons[GP_BTN_CROSS] = gpState.buttons[GLFW_GAMEPAD_BUTTON_CROSS];
                nextGp[i].buttons[GP_BTN_CIRCLE] = gpState.buttons[GLFW_GAMEPAD_BUTTON_CIRCLE];
                nextGp[i].buttons[GP_BTN_SQUARE] = gpState.buttons[GLFW_GAMEPAD_BUTTON_SQUARE];
                nextGp[i].buttons[GP_BTN_TRIANGLE] = gpState.buttons[GLFW_GAMEPAD_BUTTON_TRIANGLE];
                nextGp[i].buttons[GP_BTN_L1] = gpState.buttons[GLFW_GAMEPAD_BUTTON_LEFT_BUMPER];
                nextGp[i].buttons[GP_BTN_R1] = gpState.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER];
                nextGp[i].buttons[GP_BTN_L2] = (gpState.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] > -0.5f) ? 1u : 0u;
                nextGp[i].buttons[GP_BTN_R2] = (gpState.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] > -0.5f) ? 1u : 0u;
                nextGp[i].buttons[GP_BTN_SELECT] = gpState.buttons[GLFW_GAMEPAD_BUTTON_BACK];
                nextGp[i].buttons[GP_BTN_START] = gpState.buttons[GLFW_GAMEPAD_BUTTON_START];
                nextGp[i].buttons[GP_BTN_L3] = gpState.buttons[GLFW_GAMEPAD_BUTTON_LEFT_THUMB];
                nextGp[i].buttons[GP_BTN_R3] = gpState.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_THUMB];

                nextGp[i].axes[GP_AXIS_LEFT_X] = gpState.axes[GLFW_GAMEPAD_AXIS_LEFT_X];
                nextGp[i].axes[GP_AXIS_LEFT_Y] = gpState.axes[GLFW_GAMEPAD_AXIS_LEFT_Y];
                nextGp[i].axes[GP_AXIS_RIGHT_X] = gpState.axes[GLFW_GAMEPAD_AXIS_RIGHT_X];
                nextGp[i].axes[GP_AXIS_RIGHT_Y] = gpState.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y];
            }
            else
            {
                // Fallback raw joystick if no SDL_GameControllerDB mapping exists
                int axisCount = 0;
                const float *axes = glfwGetJoystickAxes(jid, &axisCount);
                int btnCount = 0;
                const unsigned char *btns = glfwGetJoystickButtons(jid, &btnCount);
                int hatCount = 0;
                const unsigned char *hats = glfwGetJoystickHats(jid, &hatCount);
                if (axes || btns)
                {
                    nextGp[i].available = true;
                    if (axes)
                    {
                        if (axisCount > 0) nextGp[i].axes[GP_AXIS_LEFT_X] = axes[0];
                        if (axisCount > 1) nextGp[i].axes[GP_AXIS_LEFT_Y] = axes[1];
                        if (axisCount > 2) nextGp[i].axes[GP_AXIS_RIGHT_X] = axes[2];
                        if (axisCount > 3) nextGp[i].axes[GP_AXIS_RIGHT_Y] = axes[3];
                        if (axisCount > 4) nextGp[i].buttons[GP_BTN_L2] = (axes[4] > -0.5f) ? 1u : 0u;
                        if (axisCount > 5) nextGp[i].buttons[GP_BTN_R2] = (axes[5] > -0.5f) ? 1u : 0u;
                    }
                    if (btns)
                    {
                        if (btnCount > 0) nextGp[i].buttons[GP_BTN_CROSS] = btns[0];
                        if (btnCount > 1) nextGp[i].buttons[GP_BTN_CIRCLE] = btns[1];
                        if (btnCount > 2) nextGp[i].buttons[GP_BTN_SQUARE] = btns[2];
                        if (btnCount > 3) nextGp[i].buttons[GP_BTN_TRIANGLE] = btns[3];
                        if (btnCount > 4) nextGp[i].buttons[GP_BTN_L1] = btns[4];
                        if (btnCount > 5) nextGp[i].buttons[GP_BTN_R1] = btns[5];
                        if (btnCount > 6) nextGp[i].buttons[GP_BTN_SELECT] = btns[6];
                        if (btnCount > 7) nextGp[i].buttons[GP_BTN_START] = btns[7];
                        if (btnCount > 8) nextGp[i].buttons[GP_BTN_L3] = btns[8];
                        if (btnCount > 9) nextGp[i].buttons[GP_BTN_R3] = btns[9];
                    }
                    if (hats && hatCount > 0)
                    {
                        nextGp[i].buttons[GP_BTN_DPAD_UP] = (hats[0] & GLFW_HAT_UP) ? 1u : 0u;
                        nextGp[i].buttons[GP_BTN_DPAD_RIGHT] = (hats[0] & GLFW_HAT_RIGHT) ? 1u : 0u;
                        nextGp[i].buttons[GP_BTN_DPAD_DOWN] = (hats[0] & GLFW_HAT_DOWN) ? 1u : 0u;
                        nextGp[i].buttons[GP_BTN_DPAD_LEFT] = (hats[0] & GLFW_HAT_LEFT) ? 1u : 0u;
                    }
                }
            }
        }

        std::array<uint8_t, 360> nextRawKeys{};
        for (int k = GLFW_KEY_SPACE; k <= GLFW_KEY_LAST && k < 360; ++k)
        {
            nextRawKeys[static_cast<size_t>(k)] = (glfwGetKey(s.window, k) == GLFW_PRESS) ? 1u : 0u;
        }
        std::array<uint8_t, 8> nextMouseBtns{};
        for (int b = 0; b < 8; ++b)
        {
            nextMouseBtns[static_cast<size_t>(b)] = (glfwGetMouseButton(s.window, b) == GLFW_PRESS) ? 1u : 0u;
        }

        std::lock_guard<std::mutex> lock(s.inputMutex);
        for (int k = 0; k < KEY_COUNT; ++k)
        {
            s.keysPressed[k] = (nextDown[k] && !s.prevKeysDown[k]) ? 1u : 0u;
            s.prevKeysDown[k] = nextDown[k];
            s.keysDown[k] = nextDown[k];
        }
        for (int k = 0; k < 360; ++k)
        {
            s.rawKeysPressed[static_cast<size_t>(k)] = (nextRawKeys[static_cast<size_t>(k)] && !s.rawKeysPrev[static_cast<size_t>(k)]) ? 1u : 0u;
            s.rawKeysPrev[static_cast<size_t>(k)] = nextRawKeys[static_cast<size_t>(k)];
            s.rawKeysDown[static_cast<size_t>(k)] = nextRawKeys[static_cast<size_t>(k)];
        }
        for (int b = 0; b < 8; ++b)
        {
            s.mouseBtnsPressed[static_cast<size_t>(b)] = (nextMouseBtns[static_cast<size_t>(b)] && !s.mouseBtnsPrev[static_cast<size_t>(b)]) ? 1u : 0u;
            s.mouseBtnsPrev[static_cast<size_t>(b)] = nextMouseBtns[static_cast<size_t>(b)];
            s.mouseBtnsDown[static_cast<size_t>(b)] = nextMouseBtns[static_cast<size_t>(b)];
        }
        s.gamepads = nextGp;

        const bool focused = (glfwGetWindowAttrib(s.window, GLFW_FOCUSED) != 0);
        s.windowFocused.store(focused, std::memory_order_release);

        if (focused)
        {
            double curMx = 0.0, curMy = 0.0;
            int winW = 0, winH = 0;
            glfwGetCursorPos(s.window, &curMx, &curMy);
            glfwGetWindowSize(s.window, &winW, &winH);
            if (winW > 0 && winH > 0)
            {
                if (!s.hasWinMousePos || std::fabs(curMx - s.winMouseX) > 0.25 || std::fabs(curMy - s.winMouseY) > 0.25)
                {
                    ++s.winMouseMoveSeq;
                }
                s.winMouseX = curMx;
                s.winMouseY = curMy;
                s.winClientW = winW;
                s.winClientH = winH;
                s.hasWinMousePos = true;
            }
        }

        // Dynamic input device detection (DualSense vs Keyboard+Mouse)
        {
            if (!s.inputDeviceInitialized)
            {
                s.lastInputKeyboardMouse.store(!nextGp[0].available, std::memory_order_relaxed);
                if (focused && s.hasWinMousePos)
                {
                    s.lastMouseCheckX = s.winMouseX;
                    s.lastMouseCheckY = s.winMouseY;
                }
                s.inputDeviceInitialized = true;
            }

            bool gpActive = false;
            if (nextGp[0].available)
            {
                for (int b = 0; b < GP_BTN_COUNT; ++b)
                {
                    if (nextGp[0].buttons[b] != 0u)
                    {
                        gpActive = true;
                        break;
                    }
                }
                if (!gpActive)
                {
                    if (std::fabs(nextGp[0].axes[GP_AXIS_LEFT_X]) > 0.25f ||
                        std::fabs(nextGp[0].axes[GP_AXIS_LEFT_Y]) > 0.25f ||
                        std::fabs(nextGp[0].axes[GP_AXIS_RIGHT_X]) > 0.25f ||
                        std::fabs(nextGp[0].axes[GP_AXIS_RIGHT_Y]) > 0.25f)
                    {
                        gpActive = true;
                    }
                }
            }

            if (gpActive)
            {
                s.lastInputKeyboardMouse.store(false, std::memory_order_relaxed);
            }
            else if (focused)
            {
                bool kbmActive = false;
                for (int k = GLFW_KEY_SPACE; k < 360; ++k)
                {
                    if (k == GLFW_KEY_F3 || k == GLFW_KEY_F4 || k == GLFW_KEY_F5 ||
                        k == GLFW_KEY_F7 || k == GLFW_KEY_F11)
                        continue;
                    if (s.rawKeysPressed[static_cast<size_t>(k)] != 0u)
                    {
                        kbmActive = true;
                        break;
                    }
                }
                if (!kbmActive)
                {
                    for (int b = 0; b < 5; ++b)
                    {
                        if (s.mouseBtnsPressed[static_cast<size_t>(b)] != 0u)
                        {
                            kbmActive = true;
                            break;
                        }
                    }
                }
                if (!kbmActive && s.hasWinMousePos)
                {
                    const double dx = s.winMouseX - s.lastMouseCheckX;
                    const double dy = s.winMouseY - s.lastMouseCheckY;
                    if (std::hypot(dx, dy) > 3.0)
                        kbmActive = true;
                }
                if (kbmActive)
                {
                    s.lastInputKeyboardMouse.store(true, std::memory_order_relaxed);
                }
                if (s.hasWinMousePos)
                {
                    s.lastMouseCheckX = s.winMouseX;
                    s.lastMouseCheckY = s.winMouseY;
                }
            }
        }

        if (focused && s.mouseLookEnabled.load(std::memory_order_relaxed) &&
            s.mouseLookCaptured.load(std::memory_order_relaxed))
        {
            const double nowT = glfwGetTime();
            const double dt = (s.lastMouseSampleTime > 0.0) ? std::clamp(nowT - s.lastMouseSampleTime, 0.001, 0.05) : (1.0 / 60.0);
            s.lastMouseSampleTime = nowT;

            double mx = 0.0, my = 0.0;
            glfwGetCursorPos(s.window, &mx, &my);
            if (s.hasPrevMousePos)
            {
                const float dx = static_cast<float>(mx - s.prevMouseX);
                const float dy = static_cast<float>(my - s.prevMouseY);
                s.pendingMouseDx += dx;
                s.pendingMouseDy += dy;
                const float sensLevel = static_cast<float>(std::clamp(s.mouseLookSens.load(std::memory_order_relaxed), 1, 10));
                // Recalibrated linear scale: old level 10 (~0.00115) is now level 3, up to level 10 (~0.00385)
                const float gain = 0.000385f * sensLevel;
                const float invY = s.mouseLookInvertY.load(std::memory_order_relaxed) ? -1.0f : 1.0f;

                if (dx != 0.0f || dy != 0.0f)
                {
                    const float vx = dx / static_cast<float>(dt);
                    const float vy = dy / static_cast<float>(dt);
                    const float rawX = std::clamp(vx * gain, -1.0f, 1.0f);
                    const float rawY = std::clamp(vy * gain * invY, -1.0f, 1.0f);
                    const float alpha = 1.0f - std::exp(-static_cast<float>(dt) * 60.0f);
                    s.mouseAxisX += (rawX - s.mouseAxisX) * alpha;
                    s.mouseAxisY += (rawY - s.mouseAxisY) * alpha;
                    s.mouseIdleSec = 0.0f;
                }
                else
                {
                    s.mouseIdleSec += static_cast<float>(dt);
                    // Bridge brief 125 Hz mouse report gaps at 165-240 FPS without stutter, then stop crisply
                    const float decayRate = (s.mouseIdleSec < 0.012f) ? 12.0f : 42.0f;
                    const float decay = std::exp(-static_cast<float>(dt) * decayRate);
                    s.mouseAxisX *= decay;
                    s.mouseAxisY *= decay;
                    if (std::hypot(s.mouseAxisX, s.mouseAxisY) < 0.008f)
                    {
                        s.mouseAxisX = 0.0f;
                        s.mouseAxisY = 0.0f;
                    }
                }
            }
            s.prevMouseX = mx;
            s.prevMouseY = my;
            s.hasPrevMousePos = true;
        }
        else
        {
            s.hasPrevMousePos = false;
            s.lastMouseSampleTime = 0.0;
            s.mouseAxisX = 0.0f;
            s.mouseAxisY = 0.0f;
            s.mouseIdleSec = 0.0f;
            s.pendingMouseDx = 0.0f;
            s.pendingMouseDy = 0.0f;
        }
    }

    bool consumeFramebufferResized()
    {
        return state().resized.exchange(false, std::memory_order_acq_rel);
    }

    void getFramebufferSize(int &w, int &h)
    {
        HostState &s = state();
        if (!s.window)
        {
            w = 0;
            h = 0;
            return;
        }
        glfwGetFramebufferSize(s.window, &w, &h);
    }

    void getMonitorResolution(int &w, int &h)
    {
        HostState &s = state();
        GLFWmonitor *mon = nullptr;
        if (s.window)
        {
            mon = glfwGetWindowMonitor(s.window);
        }
        if (!mon)
        {
            mon = glfwGetPrimaryMonitor();
        }
        if (mon)
        {
            if (const GLFWvidmode *mode = glfwGetVideoMode(mon))
            {
                if (mode->width > 0 && mode->height > 0)
                {
                    w = mode->width;
                    h = mode->height;
                    return;
                }
            }
        }
        w = 1920;
        h = 1080;
    }

    int getMonitorRefreshRate()
    {
        HostState &s = state();
        GLFWmonitor *mon = nullptr;
        if (s.window)
            mon = glfwGetWindowMonitor(s.window);
        if (!mon)
            mon = glfwGetPrimaryMonitor();
        if (mon)
        {
            if (const GLFWvidmode *mode = glfwGetVideoMode(mon))
            {
                if (mode->refreshRate >= 30 && mode->refreshRate <= 500)
                {
                    int hz = mode->refreshRate;
                    if (hz < 60) hz = 60;
                    if (hz > 240) hz = 240;
                    return hz;
                }
            }
        }
        return 60;
    }

    double getTime()
    {
        return glfwGetTime();
    }

    void toggleBorderlessFullscreen()
    {
        HostState &s = state();
        if (!s.window)
            return;

        if (!s.borderlessFullscreen)
        {
            glfwGetWindowPos(s.window, &s.savedX, &s.savedY);
            glfwGetWindowSize(s.window, &s.savedW, &s.savedH);

            GLFWmonitor *monitor = glfwGetPrimaryMonitor();
            const GLFWvidmode *mode = monitor ? glfwGetVideoMode(monitor) : nullptr;
            if (monitor && mode)
            {
                glfwSetWindowAttrib(s.window, GLFW_DECORATED, GLFW_FALSE);
                glfwSetWindowMonitor(s.window, nullptr, 0, 0, mode->width, mode->height, mode->refreshRate);
                glfwSetInputMode(s.window, GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
                s.borderlessFullscreen = true;
            }
        }
        else
        {
            glfwSetWindowAttrib(s.window, GLFW_DECORATED, GLFW_TRUE);
            glfwSetWindowMonitor(s.window, nullptr, s.savedX, s.savedY,
                                 s.savedW > 64 ? s.savedW : 1280,
                                 s.savedH > 64 ? s.savedH : 720,
                                 GLFW_DONT_CARE);
            glfwSetInputMode(s.window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
            s.borderlessFullscreen = false;
        }
    }

    void setCursorHidden(bool hidden)
    {
        HostState &s = state();
        if (!s.window)
            return;
        if (s.mouseLookCaptured.load(std::memory_order_acquire))
            return;
        const int want = hidden ? GLFW_CURSOR_HIDDEN : GLFW_CURSOR_NORMAL;
        if (glfwGetInputMode(s.window, GLFW_CURSOR) != want)
        {
            glfwSetInputMode(s.window, GLFW_CURSOR, want);
        }
    }

    bool isWindowFocused()
    {
        return state().windowFocused.load(std::memory_order_acquire);
    }

    bool isBorderlessFullscreen()
    {
        return state().borderlessFullscreen;
    }

    void setBorderlessFullscreen(bool fullscreen)
    {
        if (state().borderlessFullscreen != fullscreen)
        {
            toggleBorderlessFullscreen();
        }
    }

    void setWindowResolution(int width, int height)
    {
        HostState &s = state();
        if (!s.window || width < 320 || height < 240)
            return;
        s.savedW = width;
        s.savedH = height;
        if (s.borderlessFullscreen)
            return;
        glfwSetWindowSize(s.window, width, height);
        GLFWmonitor *monitor = glfwGetPrimaryMonitor();
        if (const GLFWvidmode *mode = monitor ? glfwGetVideoMode(monitor) : nullptr)
        {
            const int px = (mode->width > width) ? ((mode->width - width) / 2) : 0;
            const int py = (mode->height > height) ? ((mode->height - height) / 2) : 32;
            glfwSetWindowPos(s.window, px, py);
            s.savedX = px;
            s.savedY = py;
        }
    }

    bool isKeyDown(int key)
    {
        if (key <= KEY_UNKNOWN || key >= KEY_COUNT)
            return false;
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        return s.keysDown[key] != 0u;
    }

    bool isKeyPressed(int key)
    {
        if (key <= KEY_UNKNOWN || key >= KEY_COUNT)
            return false;
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        const bool p = (s.keysPressed[key] != 0u);
        s.keysPressed[key] = 0u;
        return p;
    }

    bool isGamepadAvailable(int idx)
    {
        if (idx < 0 || idx >= 4)
            return false;
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        return s.gamepads[idx].available;
    }

    bool isGamepadButtonDown(int idx, int btn)
    {
        if (idx < 0 || idx >= 4 || btn < 0 || btn >= GP_BTN_COUNT)
            return false;
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        return s.gamepads[idx].available && s.gamepads[idx].buttons[btn] != 0u;
    }

    float getGamepadAxis(int idx, int axis)
    {
        if (idx < 0 || idx >= 4 || axis < 0 || axis >= GP_AXIS_COUNT)
            return 0.0f;
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        return s.gamepads[idx].available ? s.gamepads[idx].axes[axis] : 0.0f;
    }

    void setUiCapturingKeyboard(bool capturing)
    {
        state().uiCapturingKeyboard.store(capturing, std::memory_order_release);
    }

    bool isUiCapturingKeyboard()
    {
        return state().uiCapturingKeyboard.load(std::memory_order_acquire);
    }

    void setUiCapturingPad(bool capturing)
    {
        state().uiCapturingPad.store(capturing, std::memory_order_release);
    }

    bool isUiCapturingPad()
    {
        return state().uiCapturingPad.load(std::memory_order_acquire);
    }

    void requestGameUiSound(int soundIndex)
    {
        state().pendingGameUiSound.store(soundIndex, std::memory_order_release);
    }

    int consumeGameUiSound()
    {
        return state().pendingGameUiSound.exchange(-1, std::memory_order_acq_rel);
    }

    void setGameplayFovOffset(float degOffset)
    {
        state().gameplayFovOffset.store(degOffset, std::memory_order_release);
    }

    float getGameplayFovOffset()
    {
        return state().gameplayFovOffset.load(std::memory_order_acquire);
    }

    void setAspectMode(int mode)
    {
        state().aspectMode.store(std::clamp(mode, 0, 4), std::memory_order_release);
    }

    int getAspectMode()
    {
        return state().aspectMode.load(std::memory_order_acquire);
    }

    void setRumbleIntensity(int level0to10)
    {
        state().rumbleIntensity.store(std::clamp(level0to10, 0, 10), std::memory_order_release);
    }

    int getRumbleIntensity()
    {
        return state().rumbleIntensity.load(std::memory_order_acquire);
    }

    void setMouseLookConfig(bool enabled, int sens1to10, bool invertY)
    {
        HostState &s = state();
        s.mouseLookEnabled.store(enabled, std::memory_order_release);
        s.mouseLookSens.store(std::clamp(sens1to10, 1, 10), std::memory_order_release);
        s.mouseLookInvertY.store(invertY, std::memory_order_release);
    }

    void setMouseLookCaptured(bool captured)
    {
        HostState &s = state();
        const bool wantCap = captured && s.mouseLookEnabled.load(std::memory_order_acquire);
        const bool prev = s.mouseLookCaptured.exchange(wantCap, std::memory_order_acq_rel);
        if (!s.window)
            return;
        if (wantCap)
        {
            if (glfwGetInputMode(s.window, GLFW_CURSOR) != GLFW_CURSOR_DISABLED)
            {
                glfwSetInputMode(s.window, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
                if (glfwRawMouseMotionSupported())
                    glfwSetInputMode(s.window, GLFW_RAW_MOUSE_MOTION, GLFW_TRUE);
            }
            if (!prev)
            {
                std::lock_guard<std::mutex> lock(s.inputMutex);
                s.hasPrevMousePos = false;
                s.pendingMouseDx = 0.0f;
                s.pendingMouseDy = 0.0f;
            }
        }
        else if (prev)
        {
            if (glfwRawMouseMotionSupported())
                glfwSetInputMode(s.window, GLFW_RAW_MOUSE_MOTION, GLFW_FALSE);
            const int fallback = s.borderlessFullscreen ? GLFW_CURSOR_HIDDEN : GLFW_CURSOR_NORMAL;
            glfwSetInputMode(s.window, GLFW_CURSOR, fallback);
            std::lock_guard<std::mutex> lock(s.inputMutex);
            s.hasPrevMousePos = false;
            s.pendingMouseDx = 0.0f;
            s.pendingMouseDy = 0.0f;
        }
    }

    bool sampleMouseLookAxes(float &outRx, float &outRy)
    {
        HostState &s = state();
        if (!s.mouseLookEnabled.load(std::memory_order_acquire) ||
            !s.mouseLookCaptured.load(std::memory_order_acquire))
        {
            outRx = 0.0f;
            outRy = 0.0f;
            return false;
        }
        std::lock_guard<std::mutex> lock(s.inputMutex);
        const float mag = std::hypot(s.mouseAxisX, s.mouseAxisY);
        if (mag < 0.008f)
        {
            outRx = 0.0f;
            outRy = 0.0f;
            return false;
        }
        const float invMag = 1.0f / mag;
        const float normMag = std::min(mag, 1.0f);
        // Smooth radial deadzone lift preserves exact 360-degree angle without cardinal axis snapping
        const float lifted = std::clamp(0.20f + 0.80f * std::pow(normMag, 0.82f), 0.0f, 1.0f);
        outRx = std::clamp(s.mouseAxisX * invMag * lifted, -1.0f, 1.0f);
        outRy = std::clamp(s.mouseAxisY * invMag * lifted, -1.0f, 1.0f);
        return true;
    }

    bool consumeRawMouseDelta(float &outDx, float &outDy, int &outSensLevel, bool &outInvertY)
    {
        HostState &s = state();
        if (!s.mouseLookEnabled.load(std::memory_order_acquire) ||
            !s.mouseLookCaptured.load(std::memory_order_acquire))
        {
            outDx = 0.0f;
            outDy = 0.0f;
            outSensLevel = s.mouseLookSens.load(std::memory_order_relaxed);
            outInvertY = s.mouseLookInvertY.load(std::memory_order_relaxed);
            return false;
        }
        std::lock_guard<std::mutex> lock(s.inputMutex);
        outDx = s.pendingMouseDx;
        outDy = s.pendingMouseDy;
        s.pendingMouseDx = 0.0f;
        s.pendingMouseDy = 0.0f;
        outSensLevel = std::clamp(s.mouseLookSens.load(std::memory_order_relaxed), 1, 10);
        outInvertY = s.mouseLookInvertY.load(std::memory_order_relaxed);
        return true;
    }

    bool getWindowMouseNormalized(float &outNx, float &outNy, uint64_t &outMoveSeq)
    {
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        if (!s.hasWinMousePos || s.winClientW <= 0 || s.winClientH <= 0)
            return false;

        const float fw = static_cast<float>(s.winClientW);
        const float fh = static_cast<float>(s.winClientH);
        const int am = s.aspectMode.load(std::memory_order_relaxed);
        float vx0 = 0.0f, vy0 = 0.0f, vw = fw, vh = fh;
        if (am != 2) // 2 = Stretch
        {
            float targetAspect = 16.0f / 9.0f;
            if (am == 1) targetAspect = 4.0f / 3.0f;
            else if (am == 3) targetAspect = 21.0f / 9.0f;
            else if (am == 4) targetAspect = 32.0f / 9.0f;
            const float winAspect = fw / fh;
            if (winAspect > targetAspect)
            {
                vw = fh * targetAspect;
                vx0 = (fw - vw) * 0.5f;
            }
            else
            {
                vh = fw / targetAspect;
                vy0 = (fh - vh) * 0.5f;
            }
        }
        outNx = std::clamp((static_cast<float>(s.winMouseX) - vx0) / std::max(vw, 1.0f), 0.0f, 1.0f);
        outNy = std::clamp((static_cast<float>(s.winMouseY) - vy0) / std::max(vh, 1.0f), 0.0f, 1.0f);
        outMoveSeq = s.winMouseMoveSeq;
        return true;
    }

    void setShsmPointerCursorActive(bool active)
    {
        state().shsmPointerCursorActive.store(active, std::memory_order_relaxed);
    }

    bool isShsmPointerCursorActive()
    {
        return state().shsmPointerCursorActive.load(std::memory_order_relaxed);
    }

    void setShsmStartGameScreenActive(bool active)
    {
        state().shsmStartGameScreenActive.store(active, std::memory_order_relaxed);
    }

    bool isShsmStartGameScreenActive()
    {
        return state().shsmStartGameScreenActive.load(std::memory_order_relaxed);
    }

    void setShsmYesNoScreenActive(bool active)
    {
        state().shsmYesNoScreenActive.store(active, std::memory_order_relaxed);
    }

    bool isShsmYesNoScreenActive()
    {
        return state().shsmYesNoScreenActive.load(std::memory_order_relaxed);
    }

    void setShsmCameraPhotoActive(bool active)
    {
        state().shsmCameraPhotoActive.store(active, std::memory_order_relaxed);
    }

    bool isShsmCameraPhotoActive()
    {
        return state().shsmCameraPhotoActive.load(std::memory_order_relaxed);
    }

    void setShsmGestureActive(bool active)
    {
        state().shsmGestureScreenActive.store(active, std::memory_order_relaxed);
    }

    void notifyShsmGestureTextureDrawn()
    {
        state().shsmLastGestureTexTime.store(glfwGetTime(), std::memory_order_relaxed);
    }

    bool isShsmGestureActive()
    {
        HostState &s = state();
        if (s.shsmGestureScreenActive.load(std::memory_order_relaxed))
            return true;
        const double lastT = s.shsmLastGestureTexTime.load(std::memory_order_relaxed);
        return (lastT >= 0.0) && ((glfwGetTime() - lastT) < 0.12);
    }

    bool isLastInputKeyboardMouse()
    {
        static const int s_forceMode = []() -> int {
            if (const char *env = std::getenv("PS2X_FORCE_INPUT_DEVICE"))
            {
                if (std::strcmp(env, "kbm") == 0) return 1;
                if (std::strcmp(env, "gamepad") == 0) return 0;
            }
            return -1;
        }();
        if (s_forceMode >= 0)
            return s_forceMode != 0;
        return state().lastInputKeyboardMouse.load(std::memory_order_relaxed);
    }

    void setKeyBindings(const KeyBindings &kb)
    {
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        s.keyBindings = kb;
    }

    KeyBindings getKeyBindings()
    {
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        return s.keyBindings;
    }

    bool isRawInputDown(int inputCode)
    {
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        if (inputCode < 0)
        {
            const int btn = (-inputCode) - 1;
            return (btn >= 0 && btn < 8) && (s.mouseBtnsDown[static_cast<size_t>(btn)] != 0u);
        }
        if (inputCode >= 0 && inputCode < 360)
            return s.rawKeysDown[static_cast<size_t>(inputCode)] != 0u;
        return false;
    }

    bool isRawInputPressed(int inputCode)
    {
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        if (inputCode < 0)
        {
            const int btn = (-inputCode) - 1;
            return (btn >= 0 && btn < 8) && (s.mouseBtnsPressed[static_cast<size_t>(btn)] != 0u);
        }
        if (inputCode >= 0 && inputCode < 360)
            return s.rawKeysPressed[static_cast<size_t>(inputCode)] != 0u;
        return false;
    }

    int pollAnyRebindInput()
    {
        HostState &s = state();
        std::lock_guard<std::mutex> lock(s.inputMutex);
        // Check mouse buttons first (RMB, MMB, MB4, MB5; skip LMB so clicking the row doesn't immediately bind LMB)
        for (int b = 1; b < 5; ++b)
        {
            if (s.mouseBtnsPressed[static_cast<size_t>(b)] != 0u)
                return -(b + 1);
        }
        for (int k = GLFW_KEY_SPACE; k <= GLFW_KEY_LAST && k < 360; ++k)
        {
            if (k == GLFW_KEY_F4 || k == GLFW_KEY_F5 || k == GLFW_KEY_F3 || k == GLFW_KEY_F7 || k == GLFW_KEY_F11)
                continue;
            if (s.rawKeysPressed[static_cast<size_t>(k)] != 0u)
                return k;
        }
        return 0;
    }

    const char *getInputDisplayName(int inputCode)
    {
        switch (inputCode)
        {
        case INPUT_MOUSE_LEFT:   return "MOUSE L";
        case INPUT_MOUSE_RIGHT:  return "MOUSE R";
        case INPUT_MOUSE_MIDDLE: return "MOUSE M";
        case INPUT_MOUSE_BTN4:   return "MOUSE 4";
        case INPUT_MOUSE_BTN5:   return "MOUSE 5";
        case GLFW_KEY_SPACE:     return "SPACE";
        case GLFW_KEY_ENTER:     return "ENTER";
        case GLFW_KEY_TAB:       return "TAB";
        case GLFW_KEY_ESCAPE:    return "ESC";
        case GLFW_KEY_BACKSPACE: return "BACKSP";
        case GLFW_KEY_UP:        return "UP";
        case GLFW_KEY_DOWN:      return "DOWN";
        case GLFW_KEY_LEFT:      return "LEFT";
        case GLFW_KEY_RIGHT:     return "RIGHT";
        case GLFW_KEY_LEFT_SHIFT:    return "L-SHIFT";
        case GLFW_KEY_RIGHT_SHIFT:   return "R-SHIFT";
        case GLFW_KEY_LEFT_CONTROL:  return "L-CTRL";
        case GLFW_KEY_RIGHT_CONTROL: return "R-CTRL";
        case GLFW_KEY_LEFT_ALT:      return "L-ALT";
        case GLFW_KEY_RIGHT_ALT:     return "R-ALT";
        case GLFW_KEY_CAPS_LOCK:     return "CAPS";
        case GLFW_KEY_INSERT:    return "INS";
        case GLFW_KEY_DELETE:    return "DEL";
        case GLFW_KEY_HOME:      return "HOME";
        case GLFW_KEY_END:       return "END";
        case GLFW_KEY_PAGE_UP:   return "PGUP";
        case GLFW_KEY_PAGE_DOWN: return "PGDN";
        case GLFW_KEY_KP_ENTER:  return "NUM ENT";
        default: break;
        }
        static char s_buf[24]{};
        if (inputCode >= 'A' && inputCode <= 'Z')
        {
            s_buf[0] = static_cast<char>(inputCode);
            s_buf[1] = '\0';
            return s_buf;
        }
        if (inputCode >= '0' && inputCode <= '9')
        {
            s_buf[0] = static_cast<char>(inputCode);
            s_buf[1] = '\0';
            return s_buf;
        }
        if (inputCode >= GLFW_KEY_KP_0 && inputCode <= GLFW_KEY_KP_9)
        {
            std::snprintf(s_buf, sizeof(s_buf), "NUM %d", inputCode - GLFW_KEY_KP_0);
            return s_buf;
        }
        if (inputCode >= GLFW_KEY_F1 && inputCode <= GLFW_KEY_F12)
        {
            std::snprintf(s_buf, sizeof(s_buf), "F%d", (inputCode - GLFW_KEY_F1) + 1);
            return s_buf;
        }
        if (const char *nm = glfwGetKeyName(inputCode, 0))
        {
            if (nm[0] != '\0')
            {
                std::strncpy(s_buf, nm, sizeof(s_buf) - 1);
                s_buf[sizeof(s_buf) - 1] = '\0';
                for (char *p = s_buf; *p; ++p)
                    *p = static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
                return s_buf;
            }
        }
        std::snprintf(s_buf, sizeof(s_buf), "KEY %d", inputCode);
        return s_buf;
    }
} // namespace ps2_vk_host

#endif // PS2X_USE_VULKAN
