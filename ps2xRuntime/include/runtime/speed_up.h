#pragma once

// Speed-up: while the player holds its binding (Action::SpeedUp in the controls file; Tab, or both
// triggers, by default), the game runs faster. PS2X_SPEED_UP sets how much: 2, 3 or 4 times, or 0 for
// as fast as the PC can. Guest time per frame doesn't change, so the game does exactly what it does at
// 60 Hz, only sooner (see fast_frames.h).
namespace ps2x::speed_up
{
    // Whether the binding is held now, on the keyboard or any controller.
    bool held();
    // PS2X_SPEED_UP: the speed while held, 2 (the default) to 4 times, or 0 for no limit.
    int factor();
}
