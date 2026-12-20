#pragma once

#include "runtime/gs/gs_backend.h"

#include <memory>

struct GSRegisters;

namespace ps2x::iop
{
    class StateArchive;
}

// PCSX2's GS, built as ps2x-gs.dll (ps2xRuntime/pcsx2-gs), draws the picture into a child of the
// game window with its own swapchain (DirectX 11/12, Vulkan, OpenGL or its software renderer), at
// an upscaled internal resolution. It receives the raw GIF stream and, at each vsync, the
// privileged display registers. The DLL reports nothing back, so SIGNAL/FINISH/LABEL are applied
// to the privileged registers here, as the GIF stream is handed over.
//
// Returns null when the DLL cannot be loaded or PCSX2's GS does not start (the caller keeps its
// other renderer). parentWindow is the game window's HWND.
std::unique_ptr<GSRasterBackend> CreatePcsx2GSBackend(GSRegisters &registers, void *parentWindow, const char *gameElfName);

// Text over the picture in the top-left corner (line 0-3, rgba 0xAABBGGRR); empty text clears the
// line. Does nothing unless PCSX2's GS is running.
void ps2xPcsx2SetOverlay(unsigned line, const char *text, uint32_t rgba);

// The width / height the picture is shown at, from PS2X_ASPECT (only "16:9" so far); 0 keeps the
// PS2's own 4:3. PCSX2 then stretches the picture to that shape, and the game window starts that
// shape. The game must draw for it (narrower 3D projection and screen art), which is up to the port.
float ps2xOutputAspect();

// Shows or hides PCSX2's statistics overlay (PS2X_PCSX2_OSD=1 shows it from the start). Does
// nothing unless PCSX2's GS is running.
void ps2xPcsx2ToggleOsd();

// Whether the running GS can save and load its state (ps2x-gs.dll has the functions since save states
// were added).
bool ps2xPcsx2CanSaveState();
// The graphics memory and registers, for a save state. Waits for the GS thread.
void ps2xPcsx2SerializeState(ps2x::iop::StateArchive &state);

// Changes to the next internal resolution, 1x to 8x and then 1x again, and returns it. Returns 0
// (and does nothing) unless PCSX2's GS is running.
int ps2xPcsx2NextUpscale();

// Tells PCSX2's GS a full-screen movie is playing (or is over): with PS2X_ASPECT=16:9 it shows the
// picture at 4:3 meanwhile, as PCSX2's FMV aspect switch would (it goes by the IPU, which the runtime
// doesn't use). Does nothing unless PCSX2's GS is running.
void ps2xPcsx2SetMoviePlaying(bool playing);

// Saves the next presented frame as a PNG at `path`, at the internal resolution. Returns false
// unless PCSX2's GS is running.
bool ps2xPcsx2QueueSnapshot(const char *path);

// Whether PCSX2's GS is drawing the picture (the host window then shows its child window).
bool ps2xPcsx2Active();
