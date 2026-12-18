#pragma once

#include <atomic>

// Fast frames: while on, guest vertical blanks come sooner than 1/60 s apart, so the game runs more
// frames per second. Guest time per frame does not change, so the game does exactly what it does at
// 60 Hz, only sooner. Two things turn it on:
// - a game's loading screens (a game override calls EeScheduler::setFastFrames): as many frames as
//   the PC can manage, since the player only waits through them;
// - the player's speed-up binding (speed_up.h), held: a set multiple of 60 Hz, or no limit.
//
// The sound chip runs on guest time too, so it makes sound faster than the audio device plays it.
// While fast frames are on, the audio output keeps its usual small buffer and drops the surplus, so
// the sound does not fall behind the picture afterwards.
namespace ps2x::fast_frames
{
    inline std::atomic<bool> g_on{false};
    inline std::atomic<int> g_speedUp{1}; // 1: off; 0: no limit; n: n times as fast

    // Loading screens: as fast as possible.
    inline void set(bool on) noexcept { g_on.store(on, std::memory_order_release); }
    // The player's speed-up: 1 (off), 0 (no limit) or how many times as fast.
    inline void setSpeedUp(int factor) noexcept { g_speedUp.store(factor, std::memory_order_release); }

    // Whether frames come faster than 60 Hz now, for any reason.
    [[nodiscard]] inline bool on() noexcept
    {
        return g_on.load(std::memory_order_acquire) || g_speedUp.load(std::memory_order_acquire) != 1;
    }
    // How many times 60 Hz frames come at now: 0 for as fast as possible, 1 for normal speed.
    [[nodiscard]] inline int factor() noexcept
    {
        return g_on.load(std::memory_order_acquire) ? 0 : g_speedUp.load(std::memory_order_acquire);
    }
}
