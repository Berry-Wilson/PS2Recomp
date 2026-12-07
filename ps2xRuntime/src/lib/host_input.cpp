#include "raylib.h"
#include "runtime/host_input.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

// Keys follow raylib's desktop GLFW platform (rcore_desktop_glfw.c), which is what the pad code ran
// on before, except that Escape does nothing. Gamepads come from SDL3: it can make them rumble and
// tells when they are plugged in or out. They are reported in raylib's numbering, L2/R2 also as
// buttons once their trigger passes 0.1 (of 0 to 1), the way raylib does it.
namespace
{
    constexpr int kKeyCount = GLFW_KEY_LAST + 1;
    constexpr int kMaxGamepads = 4;
    constexpr int kButtonCount = 32;
    constexpr int kAxisCount = 6; // left x, left y, right x, right y, left trigger, right trigger

    struct GamepadState
    {
        std::atomic<bool> ready{false};
        std::array<std::atomic<bool>, kButtonCount> buttons{};
        std::array<std::atomic<float>, kAxisCount> axes{};
        std::string name;
        SDL_Gamepad *handle = nullptr; // main thread only
        SDL_JoystickID id = 0;
    };

    std::atomic<bool> s_attached{false};
    std::array<std::atomic<bool>, kKeyCount> s_keyDown{};
    std::array<std::atomic<bool>, kKeyCount> s_keyPressed{};
    std::array<GamepadState, kMaxGamepads> s_gamepads{};
    bool s_sdlReady = false;
    bool s_sdlFailed = false;

    // Rumble asked for by the game, in 0..1 per motor; applied to every pad on the main thread.
    std::atomic<float> s_rumbleLow{0.0f};
    std::atomic<float> s_rumbleHigh{0.0f};
    float s_rumbleSentLow = 0.0f;
    float s_rumbleSentHigh = 0.0f;
    double s_rumbleSentAt = 0.0;

    void keyCallback(GLFWwindow *, int key, int, int action, int)
    {
        if (key < 0 || key >= kKeyCount)
            return;
        if (action == GLFW_RELEASE)
        {
            s_keyDown[key].store(false, std::memory_order_relaxed);
        }
        else if (action == GLFW_PRESS)
        {
            s_keyDown[key].store(true, std::memory_order_relaxed);
            s_keyPressed[key].store(true, std::memory_order_relaxed);
        }
    }

    int raylibButton(SDL_GamepadButton button)
    {
        switch (button)
        {
        case SDL_GAMEPAD_BUTTON_NORTH: return GAMEPAD_BUTTON_RIGHT_FACE_UP;
        case SDL_GAMEPAD_BUTTON_EAST: return GAMEPAD_BUTTON_RIGHT_FACE_RIGHT;
        case SDL_GAMEPAD_BUTTON_SOUTH: return GAMEPAD_BUTTON_RIGHT_FACE_DOWN;
        case SDL_GAMEPAD_BUTTON_WEST: return GAMEPAD_BUTTON_RIGHT_FACE_LEFT;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return GAMEPAD_BUTTON_LEFT_TRIGGER_1;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return GAMEPAD_BUTTON_RIGHT_TRIGGER_1;
        case SDL_GAMEPAD_BUTTON_BACK: return GAMEPAD_BUTTON_MIDDLE_LEFT;
        case SDL_GAMEPAD_BUTTON_GUIDE: return GAMEPAD_BUTTON_MIDDLE;
        case SDL_GAMEPAD_BUTTON_START: return GAMEPAD_BUTTON_MIDDLE_RIGHT;
        case SDL_GAMEPAD_BUTTON_DPAD_UP: return GAMEPAD_BUTTON_LEFT_FACE_UP;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return GAMEPAD_BUTTON_LEFT_FACE_RIGHT;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return GAMEPAD_BUTTON_LEFT_FACE_DOWN;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return GAMEPAD_BUTTON_LEFT_FACE_LEFT;
        case SDL_GAMEPAD_BUTTON_LEFT_STICK: return GAMEPAD_BUTTON_LEFT_THUMB;
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return GAMEPAD_BUTTON_RIGHT_THUMB;
        default: return -1;
        }
    }

    bool startSdl()
    {
        if (s_sdlReady || s_sdlFailed)
            return s_sdlReady;
        // The window is GLFW's, so SDL never sees it focused: without this it would ignore the pads.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_Init(SDL_INIT_GAMEPAD))
        {
            std::fprintf(stderr, "[input] SDL gamepad support failed to start: %s\n", SDL_GetError());
            s_sdlFailed = true;
            return false;
        }
        s_sdlReady = true;
        return true;
    }

    void openGamepad(SDL_JoystickID id)
    {
        for (GamepadState &pad : s_gamepads)
        {
            if (pad.handle && pad.id == id)
                return;
        }
        for (GamepadState &pad : s_gamepads)
        {
            if (pad.handle)
                continue;
            pad.handle = SDL_OpenGamepad(id);
            if (!pad.handle)
                return;
            pad.id = id;
            const char *name = SDL_GetGamepadName(pad.handle);
            pad.name = name ? name : "";
            s_rumbleSentAt = 0.0; // a new pad gets the current rumble too
            return;
        }
    }

    void closeGamepad(SDL_JoystickID id)
    {
        for (GamepadState &pad : s_gamepads)
        {
            if (!pad.handle || pad.id != id)
                continue;
            pad.ready.store(false, std::memory_order_release);
            SDL_CloseGamepad(pad.handle);
            pad.handle = nullptr;
            pad.id = 0;
            for (auto &button : pad.buttons)
                button.store(false, std::memory_order_relaxed);
        }
    }

    float rumbleStrength()
    {
        // PS2X_RUMBLE: 0 to 100, how strongly the pad shakes; 0 turns rumble off.
        static const float strength = []
        {
            const char *value = std::getenv("PS2X_RUMBLE");
            if (!value || !*value)
                return 1.0f;
            const int percent = std::atoi(value);
            return static_cast<float>(percent < 0 ? 0 : percent > 100 ? 100 : percent) / 100.0f;
        }();
        return strength;
    }

    // Each pad gets the rumble when it changes, and again before the last one runs out: SDL stops a
    // rumble after the time it was given, so a game that stops updating it (or stops running) does
    // not leave the pad shaking forever.
    void applyRumble()
    {
        constexpr uint32_t kRumbleMs = 1000;
        const float low = s_rumbleLow.load(std::memory_order_relaxed) * rumbleStrength();
        const float high = s_rumbleHigh.load(std::memory_order_relaxed) * rumbleStrength();
        const double now = glfwGetTime();
        const bool changed = low != s_rumbleSentLow || high != s_rumbleSentHigh;
        const bool renew = (low > 0.0f || high > 0.0f) && now - s_rumbleSentAt > kRumbleMs / 2000.0;
        if (!changed && !renew && s_rumbleSentAt != 0.0)
            return;
        for (GamepadState &pad : s_gamepads)
        {
            if (pad.handle)
                SDL_RumbleGamepad(pad.handle, static_cast<Uint16>(low * 65535.0f), static_cast<Uint16>(high * 65535.0f),
                                  kRumbleMs);
        }
        s_rumbleSentLow = low;
        s_rumbleSentHigh = high;
        s_rumbleSentAt = now;
    }
}

namespace hostinput
{
    void attach(GLFWwindow *window)
    {
        glfwSetKeyCallback(window, keyCallback);
        s_attached.store(true, std::memory_order_release);
    }

    void detach()
    {
        s_attached.store(false, std::memory_order_release);
        if (s_sdlReady)
        {
            for (GamepadState &pad : s_gamepads)
            {
                if (pad.handle)
                    closeGamepad(pad.id);
            }
            SDL_Quit();
            s_sdlReady = false;
        }
    }

    void pollGamepads()
    {
        if (!startSdl())
            return;
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            if (event.type == SDL_EVENT_GAMEPAD_ADDED)
                openGamepad(event.gdevice.which);
            else if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
                closeGamepad(event.gdevice.which);
        }
        for (GamepadState &out : s_gamepads)
        {
            if (!out.handle)
                continue;
            for (int k = 0; k < SDL_GAMEPAD_BUTTON_COUNT; ++k)
            {
                const int button = raylibButton(static_cast<SDL_GamepadButton>(k));
                if (button >= 0)
                    out.buttons[button].store(SDL_GetGamepadButton(out.handle, static_cast<SDL_GamepadButton>(k)),
                                              std::memory_order_relaxed);
            }
            // Sticks to -1..1; triggers to -1 (released) .. 1 (fully pressed), as GLFW and raylib give them.
            static constexpr SDL_GamepadAxis kAxes[kAxisCount] = {
                SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX,
                SDL_GAMEPAD_AXIS_RIGHTY, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER};
            for (int k = 0; k < kAxisCount; ++k)
            {
                const float value = static_cast<float>(SDL_GetGamepadAxis(out.handle, kAxes[k]));
                out.axes[k].store(k < 4 ? std::fmax(-1.0f, value / 32767.0f) : value / 32767.0f * 2.0f - 1.0f,
                                  std::memory_order_relaxed);
            }
            out.buttons[GAMEPAD_BUTTON_LEFT_TRIGGER_2].store(out.axes[4].load(std::memory_order_relaxed) > 0.1f,
                                                             std::memory_order_relaxed);
            out.buttons[GAMEPAD_BUTTON_RIGHT_TRIGGER_2].store(out.axes[5].load(std::memory_order_relaxed) > 0.1f,
                                                              std::memory_order_relaxed);
            out.ready.store(true, std::memory_order_release);
        }
        applyRumble();
    }

    void setRumble(float low, float high)
    {
        s_rumbleLow.store(std::fmax(0.0f, std::fmin(1.0f, low)), std::memory_order_relaxed);
        s_rumbleHigh.store(std::fmax(0.0f, std::fmin(1.0f, high)), std::memory_order_relaxed);
    }

    bool IsWindowReady()
    {
        return s_attached.load(std::memory_order_acquire);
    }

    bool IsKeyDown(int key)
    {
        return key >= 0 && key < kKeyCount && s_keyDown[key].load(std::memory_order_relaxed);
    }

    bool IsKeyPressed(int key)
    {
        return key >= 0 && key < kKeyCount && s_keyPressed[key].exchange(false, std::memory_order_relaxed);
    }

    bool IsGamepadAvailable(int gamepad)
    {
        return gamepad >= 0 && gamepad < kMaxGamepads && s_gamepads[gamepad].ready.load(std::memory_order_acquire);
    }

    const char *GetGamepadName(int gamepad)
    {
        return IsGamepadAvailable(gamepad) ? s_gamepads[gamepad].name.c_str() : "";
    }

    bool IsGamepadButtonDown(int gamepad, int button)
    {
        return IsGamepadAvailable(gamepad) && button >= 0 && button < kButtonCount &&
               s_gamepads[gamepad].buttons[button].load(std::memory_order_relaxed);
    }

    float GetGamepadAxisMovement(int gamepad, int axis)
    {
        const float idle = (axis == GAMEPAD_AXIS_LEFT_TRIGGER || axis == GAMEPAD_AXIS_RIGHT_TRIGGER) ? -1.0f : 0.0f;
        if (!IsGamepadAvailable(gamepad) || axis < 0 || axis >= kAxisCount)
            return idle;
        return s_gamepads[gamepad].axes[axis].load(std::memory_order_relaxed);
    }

    double GetTime()
    {
        return glfwGetTime();
    }
}
