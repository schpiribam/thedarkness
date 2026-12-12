#pragma once

#include <cstdint>

// XOVERLAPPED completion shared by the Xam imports.
//
// The Windows runtime's completeStorageOverlapped (runtime/native/kernel.cpp)
// validates the event and the completion routine, writes the IO_STATUS_BLOCK
// fields into the 28-byte guest structure, signals the event and queues the Xam
// APC. The port has no APC queue yet, so the completion event is signalled and
// the pending routine is logged once; the guest-observable status block and the
// returned ERROR_IO_PENDING are identical.
//
// This header must stay free of libnx and of windows.h.

namespace DarkRecomp::Platform {

// XOVERLAPPED is 28 bytes; hEvent sits at +12, pCompletionRoutine at +16.
constexpr uint32_t kGuestOverlappedSize = 28;

// True when the overlap's event, if any, is a live event object and its
// completion routine, if any, is a mapped AOT call target. A null overlap is
// valid (nothing to complete).
bool guestOverlappedTargetsValid(uint8_t* base, uint32_t overlapped);

// Completes the overlap and returns the value the import must hand back:
// ERROR_IO_PENDING (0x3E5) when a structure was completed, or `error` unchanged
// when `overlapped` is null. Invalid overlap targets return
// ERROR_INVALID_PARAMETER without writing to guest memory.
uint32_t completeGuestOverlapped(uint8_t* base, uint32_t overlapped, uint32_t error,
                                 uint32_t length, uint32_t extended);

} // namespace DarkRecomp::Platform
