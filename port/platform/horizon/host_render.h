#pragma once
#include <cstdint>

// deko3d display path for the Horizon build.
//
// M3.0 scaffold: it owns the default window and presents a full-screen animated
// clear colour once per guest frame, so the display path and the guest frame
// loop are wired together before any real guest-drawn content exists. A later
// milestone replaces the clear with decoded engine geometry/textures; the
// interface below is the seam it plugs into.
//
// This is the only module allowed to touch deko3d. It lives in the libnx layer;
// port/platform/*.cpp stays free of both libnx and deko3d.

namespace DarkRecomp::Horizon {

// Brings up the deko3d device, swapchain and queue on the default window.
// Returns false when deko3d is unavailable, in which case the caller keeps the
// text console instead (the two cannot share the default window).
bool renderInit();

// Presents one frame. `frame` is a monotonically rising counter; the scaffold
// animates its clear colour from it to prove the guest's frame loop is driving
// the screen. A no-op when renderInit failed.
void renderPresent(uint32_t frame);

// Releases the deko3d objects. Call before returning from the process.
void renderShutdown();

} // namespace DarkRecomp::Horizon
