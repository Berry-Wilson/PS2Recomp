#pragma once

#include <cstdint>
#include <functional>
#include <string>

class PS2Runtime;

namespace ps2x::iop
{
    class StateArchive;
}

// Save states: the whole machine in a file, in one of five slots. Any thread may ask for one; the EE
// thread carries it out at the next point where no host code is in the middle of something for a
// guest thread (EeScheduler::serviceSaveState). Needs PCSX2's GS, which holds the graphics memory.
namespace ps2x::save_state
{
    constexpr int kSlotCount = 5;

    enum class Request : uint8_t
    {
        None,
        Save,
        Load,
    };

    // Asks for a save or load. It is answered with a message (takeMessage), at the latest after a few
    // seconds, when the game was busy all that time. A request made while another waits is ignored.
    void request(Request what, int slot);
    // The next message for the player. False when there is none.
    bool takeMessage(std::string &text);
    // What a slot holds, e.g. "Slot 2: 19 Dec 21:40" or "Slot 2: empty".
    std::string describeSlot(int slot);

    // For the state of a port's own hooks: called while saving and while loading, after everything else.
    void registerExtra(std::function<void(ps2x::iop::StateArchive &)> serialize);

    // --- For the EE thread ---
    [[nodiscard]] bool pending() noexcept;
    // Why the machine can't be saved (or, when false is passed, replaced) right now. Empty when it can.
    using BusyCheck = std::function<std::string(bool saving)>;
    using Serialize = std::function<bool(ps2x::iop::StateArchive &)>;
    // Carries out the pending request. Returns true when a state was loaded.
    bool service(const BusyCheck &busy, const Serialize &serialize);
    void serializeExtras(ps2x::iop::StateArchive &state);
    // Waits for a state that is still being written.
    void finishWriting();
}
