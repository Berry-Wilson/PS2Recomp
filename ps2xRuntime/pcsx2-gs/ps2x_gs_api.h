#pragma once

// Plain C interface of ps2x-gs.dll, PCSX2's GS (graphics synthesizer) built as a library. The runtime
// loads the DLL at run time and talks to it only through these functions, so the two never share a
// C++ type and the DLL can be built with PCSX2's own toolchain (clang-cl). SPDX-License-Identifier: GPL-3.0+

#ifdef __cplusplus
extern "C" {
#endif

enum Ps2xGsRenderer
{
    PS2XGS_RENDERER_AUTO = 0,
    PS2XGS_RENDERER_DX11 = 1,
    PS2XGS_RENDERER_DX12 = 2,
    PS2XGS_RENDERER_VULKAN = 3,
    PS2XGS_RENDERER_OPENGL = 4,
    PS2XGS_RENDERER_SOFTWARE = 5
};

typedef struct Ps2xGsConfig
{
    unsigned size;          // sizeof(Ps2xGsConfig), so the struct can grow
    void *parent_window;    // HWND to draw inside (a child window fills its client area)
    int renderer;           // Ps2xGsRenderer
    float upscale;          // internal resolution multiplier, 1 = the PS2's
    int widescreen;         // 1: show the picture at 16:9 (the game draws it narrowed), 0: 4:3
    int sharpness;          // 0 off, 1 low, 2 high: anisotropic filtering and CAS sharpening
    int vsync;              // 0: present at once; 1: each picture is shown at the display's next
                            // refresh, a newer one replacing it if it comes first (mailbox);
                            // 2: presenting waits for the refresh (FIFO)
    int osd;                // 1: PCSX2's statistics overlay
    const char *data_dir;   // where PCSX2 writes its shader cache and logs (created if missing)
    const char *resources_dir; // PCSX2's resources folder (shaders, fonts, GameIndex.yaml)
    const char *serial;     // the game's serial, for PCSX2's per-game fixes, e.g. "SLUS-20732"
} Ps2xGsConfig;

typedef int (*Ps2xGsOpenFn)(const Ps2xGsConfig *config);
typedef void (*Ps2xGsGifFn)(unsigned path, const void *data, unsigned bytes);
typedef void *(*Ps2xGsRegsFn)(void);
typedef void (*Ps2xGsVsyncFn)(unsigned field);
typedef void (*Ps2xGsSetUpscaleFn)(float upscale);
typedef void (*Ps2xGsSnapshotFn)(const char *path);
typedef void (*Ps2xGsCloseFn)(void);
typedef void (*Ps2xGsSetOverlayFn)(unsigned line, const char *text, unsigned rgba);
typedef void (*Ps2xGsSetSoftwareRenderingFn)(int software);
typedef void (*Ps2xGsSetMoviePlayingFn)(int playing);
typedef void (*Ps2xGsSetOsdFn)(int show);
typedef void (*Ps2xGsSetSideCropFn)(int pixels);
typedef void *(*Ps2xGsSaveStateFn)(unsigned *bytes);
typedef int (*Ps2xGsLoadStateFn)(const void *data, unsigned bytes);
typedef void (*Ps2xGsFreeStateFn)(void *data);

// Returns 1 on success.
// int ps2xgs_open(const Ps2xGsConfig *config);
// One GIF packet as the GS received it on PATH1, 2 or 3 (path 1-3). The GS keeps each path's state,
// so a transfer may continue in the next packet on the same path.
// void ps2xgs_gif(unsigned path, const void *data, unsigned bytes);
// The privileged registers, laid out as at 0x12000000 (PMODE at 0, ..., CSR at 0x1000): write them
// before each vsync.
// void *ps2xgs_regs(void);
// The end of a frame: the GS thread draws what was queued and presents it.
// void ps2xgs_vsync(unsigned field);
// Changes the internal resolution while running.
// void ps2xgs_set_upscale(float upscale);
// Saves the next presented frame as a PNG.
// void ps2xgs_snapshot(const char *path);
// void ps2xgs_close(void);
// Text drawn over the picture in the top-left corner, one line per slot (0-3), in the runtime's
// overlay style (20 px, with a shadow). rgba is 0xAABBGGRR. Empty or null text clears the line.
// void ps2xgs_set_overlay(unsigned line, const char *text, unsigned rgba);
// 1: draw with PCSX2's software renderer from the next vsync on, 0: back to the renderer it was opened
// with. Used while a movie plays (PCSX2's SoftwareRendererFMV fix). No effect if opened as software.
// void ps2xgs_set_software_rendering(int software);
// 1 while a movie plays, 0 when it is over. With a widescreen picture (Ps2xGsConfig.widescreen), movies
// are shown in 4:3 with bars at the sides, as PCSX2's FMV aspect ratio switch does.
// void ps2xgs_set_movie_playing(int playing);
// Shows or hides PCSX2's statistics overlay while running (Ps2xGsConfig.osd is how it starts).
// void ps2xgs_set_osd(int show);
// Hides this many pixels (of the game's own resolution) at each side of the picture, from the next
// vsync on; what is left keeps its proportions, with black bars beside it. 0 shows it all again.
// void ps2xgs_set_side_crop(int pixels);

// Save states. ps2xgs_save_state waits until everything sent so far is drawn, then returns the GS's
// state (local memory, registers, GIF paths) as PCSX2 saves it, in a buffer freed with
// ps2xgs_free_state; null on failure. ps2xgs_load_state drops what was sent but not drawn yet and puts
// a saved state back; returns 1 on success. Both block until the GS thread has done it.
// void *ps2xgs_save_state(unsigned *bytes);
// int ps2xgs_load_state(const void *data, unsigned bytes);
// void ps2xgs_free_state(void *data);

#ifdef __cplusplus
}
#endif
