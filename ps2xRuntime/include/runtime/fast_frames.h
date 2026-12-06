#pragma once

#include <atomic>

// Fast frames: while on, each guest vertical blank comes as soon as the host is ready for it instead
// of 1/60 s after the last, so the game runs as many frames as the PC can manage. Guest time per frame
// does not change, so the game does exactly what it does at 60 Hz, only sooner. Meant for stretches
// the player only waits through, such as a game's loading screens; a game override turns it on and
// off (EeScheduler::setFastFrames).
//
// The sound chip runs on guest time too, so it makes sound faster than the audio device plays it.
// While fast frames are on, the audio output keeps its usual small buffer and drops the surplus, so
// the sound does not fall behind the picture afterwards.
namespace ps2x::fast_frames
{
    inline std::atomic<bool> g_on{false};

    inline void set(bool on) noexcept { g_on.store(on, std::memory_order_release); }
    [[nodiscard]] inline bool on() noexcept { return g_on.load(std::memory_order_acquire); }
}
