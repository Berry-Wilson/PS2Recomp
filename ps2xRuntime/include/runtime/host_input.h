#pragma once

// Keyboard and gamepad state for the guest pad code, using raylib's key, button and axis numbers.
// With the PCSX2 renderer the game window is a plain GLFW window (HostDisplay), so raylib never opens
// a window: keys come from GLFW and gamepads from SDL3. The main thread polls; the game thread reads.

#if defined(PS2X_HAS_HOST_DISPLAY)

struct GLFWwindow;

namespace hostinput
{
    void attach(GLFWwindow *window); // installs the key callback; call before ImGui's GLFW backend
    void detach();
    void pollGamepads(); // also picks up pads plugged in or out since the last call
    // Rumble for every connected pad, 0 to 1 per motor (low: the big, slow one); any thread. It stays
    // on until changed; PS2X_RUMBLE (0-100, default 100) scales it.
    void setRumble(float low, float high);

    bool IsWindowReady();
    bool IsKeyDown(int key);
    bool IsKeyPressed(int key); // true once per press; main thread only
    bool IsGamepadAvailable(int gamepad);
    const char *GetGamepadName(int gamepad);
    bool IsGamepadButtonDown(int gamepad, int button);
    float GetGamepadAxisMovement(int gamepad, int axis);
    double GetTime();
}

#else

namespace hostinput
{
    inline bool IsWindowReady() { return ::IsWindowReady(); }
    inline bool IsKeyDown(int key) { return ::IsKeyDown(key); }
    inline bool IsKeyPressed(int key) { return ::IsKeyPressed(key); }
    inline bool IsGamepadAvailable(int gamepad) { return ::IsGamepadAvailable(gamepad); }
    inline const char *GetGamepadName(int gamepad) { return ::GetGamepadName(gamepad); }
    inline bool IsGamepadButtonDown(int gamepad, int button) { return ::IsGamepadButtonDown(gamepad, button); }
    inline float GetGamepadAxisMovement(int gamepad, int axis) { return ::GetGamepadAxisMovement(gamepad, axis); }
    inline double GetTime() { return ::GetTime(); }
    inline void setRumble(float, float) {}
}

#endif
