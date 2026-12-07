#ifndef PS2_PAD_H
#define PS2_PAD_H

#include <cstddef>
#include <cstdint>

#include "ps2x/savestate.h"

class PSPadBackend
{
public:
    PSPadBackend() = default;
    ~PSPadBackend() = default;

    bool readState(int port, int slot, uint8_t *data, size_t size);
    // The DualShock 2's motors as the game sets them: the small one only on or off, the large one in
    // 0-255. Port 0 drives the host's pads, which all play it.
    void setVibration(int port, bool smallMotor, uint8_t largeMotor);
    // Save states: how many times the game has read the pad. Input recordings and replays count
    // frames by it, so a replay goes on from a loaded state with that frame's input.
    void serialize(ps2x::savestate::Archive &archive);
};

#endif
