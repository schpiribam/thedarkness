// XOVERLAPPED completion, shared by the Xam batches.
//
// Mirrors completeStorageOverlapped / storageCallbackValid in
// runtime/native/kernel.cpp without libstdc++. The completion routine is
// validated against the AOT dispatch table exactly like PPCSafeIndirect, so a
// readable heap buffer is never mistaken for a callable guest function. The APC
// itself is not queued (there is no guest APC queue yet); the caller can still
// wait on the completion event.
//
// This file must stay free of libnx and of windows.h.

#include "guest_overlapped.h"

#include "guest_apc.h"
#include "guest_kernel.h"
#include "guest_objects.h"
#include "ppc_context.h"
#include "xex_header.h"

#include <cstdint>

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::guestHandleIsEvent;
using DarkRecomp::Platform::signalGuestEvent;

namespace DarkRecomp::Platform {
namespace {

constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorIoPending = 0x3E5u;

uint32_t gCompletionLogs = 0;

// Same guards as PPCSafeIndirect (ppc_context.h): an aligned address inside the
// AOT code window with a mapped implementation.
bool storageCallbackValid(uint8_t* base, uint32_t routine) {
    const uint32_t address = routine & ~1u;
    if (!address)
        return true;
    if (address & 3)
        return false;
    if (address < PPC_CODE_BASE || address >= PPC_CODE_BASE + PPC_CODE_SIZE)
        return false;
    if (!guestArenaSpan(address, 4))
        return false;
    return PPC_LOOKUP_FUNC(base, address) != nullptr;
}

} // namespace

bool guestOverlappedTargetsValid(uint8_t* base, uint32_t overlapped) {
    if (!overlapped)
        return true;
    const uint32_t event = loadBe32(base, overlapped + 12);
    const uint32_t routine = loadBe32(base, overlapped + 16);
    if (event && !guestHandleIsEvent(event))
        return false;
    if ((routine & ~1u) && !storageCallbackValid(base, routine))
        return false;
    return true;
}

uint32_t completeGuestOverlapped(uint8_t* base, uint32_t overlapped, uint32_t error,
                                uint32_t length, uint32_t extended) {
    if (!overlapped)
        return error;
    const uint32_t event = loadBe32(base, overlapped + 12);
    const uint32_t routine = loadBe32(base, overlapped + 16);
    if (event && !guestHandleIsEvent(event))
        return kErrorInvalidParameter;
    if ((routine & ~1u) && !storageCallbackValid(base, routine))
        return kErrorInvalidParameter;

    storeBe32(base, overlapped, error);
    storeBe32(base, overlapped + 4, length);
    storeBe32(base, overlapped + 8, 0xFFFFFFFEu);
    storeBe32(base, overlapped + 24, extended ? extended : error);
    if (event)
        signalGuestEvent(event);
    // The reference queues the storage completion routine to the current
    // thread (queueGuestXamApc); it runs when the thread next waits alertable.
    if (routine & ~1u) {
        if (gCompletionLogs < 1) {
            ++gCompletionLogs;
            DarkSwitchLog("[Xam] storage completion APC queued; delivered on the next alertable wait\n");
        }
        queueGuestXamApc(routine, error, length, overlapped);
    }
    return kErrorIoPending;
}

} // namespace DarkRecomp::Platform
