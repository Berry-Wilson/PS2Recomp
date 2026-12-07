#pragma once

#include <chrono>
#include <mutex>
#include <string>

// A short message shown over the picture for a few seconds ("Controller connected", "Saved to slot 1"),
// from any thread. A new one replaces the one showing. The main loop draws it (overlay line 1).
namespace ps2x::notice
{
    struct State
    {
        std::mutex mutex;
        std::string text;
        std::chrono::steady_clock::time_point until{};
    };

    inline State &state()
    {
        static State s;
        return s;
    }

    inline void show(std::string text, double seconds = 2.5)
    {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.text = std::move(text);
        s.until = std::chrono::steady_clock::now() +
                  std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds));
    }

    // The message to show now, or "" once its time is up.
    inline std::string current()
    {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (std::chrono::steady_clock::now() >= s.until)
            s.text.clear();
        return s.text;
    }
}
