#pragma once

#include "ps2x/savestate.h"

#include <string>

// Save states: what the library stubs keep between calls. Each function saves or loads its stub's
// state; each *WhyNotSaveable returns what is in the way of a save (empty when nothing is).
namespace ps2_stubs
{
    void serializePadState(ps2x::savestate::Archive &archive);
    void serializeCdState(ps2x::savestate::Archive &archive);
    void serializeMemoryCardState(ps2x::savestate::Archive &archive);
    std::string memoryCardWhyNotSaveable();
    void serializeSifState(ps2x::savestate::Archive &archive);
    void serializeAudioStubState(ps2x::savestate::Archive &archive);
    void serializeDmaStubState(ps2x::savestate::Archive &archive);
    void serializeMpegState(ps2x::savestate::Archive &archive);
    std::string mpegWhyNotSaveable();
    void serializeGsStubState(ps2x::savestate::Archive &archive);
    std::string libcWhyNotSaveable();
}
