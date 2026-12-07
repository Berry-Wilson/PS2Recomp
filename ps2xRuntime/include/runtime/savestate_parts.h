#pragma once

#include "ps2x/savestate.h"

#include <string>
#include <utility>
#include <vector>

// Save states: state kept outside the runtime (a game's own overrides) joins a save state by
// registering a part, usually from a static initializer. Parts are saved in name order, after the
// machine, each in its own section, so a game part that changes only breaks its own section.
namespace ps2x::savestate
{
    using PartFn = void (*)(Archive &archive);

    std::vector<std::pair<std::string, PartFn>> &parts();

    inline bool registerPart(const char *name, PartFn fn)
    {
        auto &list = parts();
        list.emplace_back(name, fn);
        std::sort(list.begin(), list.end(),
                  [](const auto &left, const auto &right) { return left.first < right.first; });
        return true;
    }
}
