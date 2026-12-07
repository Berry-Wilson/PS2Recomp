#pragma once

#include <atomic>
#include <cstdlib>

// The master volume, 0 to 100 percent: everything the game plays, movies included. It starts at
// PS2X_VOLUME (default 100); F9 and F10 step it while playing. Applied as the sound goes to the audio
// device, on a curve that makes each step sound about as big as the last.
namespace ps2x::audio_volume
{
    inline std::atomic<int> &percentRef()
    {
        static std::atomic<int> percent = []
        {
            const char *value = std::getenv("PS2X_VOLUME");
            const int start = value && *value ? std::atoi(value) : 100;
            return start < 0 ? 0 : start > 100 ? 100 : start;
        }();
        return percent;
    }

    inline int percent() { return percentRef().load(std::memory_order_relaxed); }

    inline void setPercent(int value)
    {
        percentRef().store(value < 0 ? 0 : value > 100 ? 100 : value, std::memory_order_relaxed);
    }

    // The factor the samples are multiplied by.
    inline float gain()
    {
        const float level = static_cast<float>(percent()) / 100.0f;
        return level * level;
    }
}
