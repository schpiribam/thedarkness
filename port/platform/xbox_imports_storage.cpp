// Batch J: the save-device state query.
//
// Ported from runtime/native/kernel.cpp XamContentGetDeviceState. The title
// asks whether the save device is usable before it reads or writes a save; on
// the Switch the save root is <game>/saves, created on demand (the port's
// documented divergence from the reference, which uses a directory beside the
// game data).
//
// The result is delivered through an XOVERLAPPED, so this is the second user of
// guest_overlapped.cpp and the place a real device error would surface.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "guest_overlapped.h"
#include "guest_path.h"

#include <cstdint>

using DarkRecomp::Platform::completeGuestOverlapped;
using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::guestOverlappedTargetsValid;
using DarkRecomp::Platform::guestUserDirectory;

namespace {

constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorDeviceNotConnected = 0x48Fu; // ERROR_DEVICE_NOT_CONNECTED
constexpr uint32_t kSaveDeviceId = 1;

uint32_t deviceState(uint32_t device) {
    if (device != kSaveDeviceId)
        return kErrorDeviceNotConnected;
    char root[448];
    if (!guestUserDirectory(root, sizeof(root)))
        return kErrorDeviceNotConnected;
    return 0;
}

} // namespace

PPC_FUNC(__imp__XamContentGetDeviceState) {
    const uint32_t device = ctx.r3.u32;
    const uint32_t overlapped = ctx.r4.u32;
    if (overlapped && !guestArenaSpan(overlapped, DarkRecomp::Platform::kGuestOverlappedSize)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    // Prove every nonzero overlap target valid before touching the filesystem.
    if (!guestOverlappedTargetsValid(base, overlapped)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    const uint32_t state = deviceState(device);
    ctx.r3.u64 = completeGuestOverlapped(base, overlapped, state, 0, state);
}
