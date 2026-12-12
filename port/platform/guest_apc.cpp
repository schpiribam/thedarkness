// Per-thread guest APC queue. See guest_apc.h for the contract.
//
// Mirrors queueGuestApc / deliverGuestApc from runtime/native/kernel.cpp without
// Windows APCs and without libstdc++. The pool is global and each entry records
// the host thread id that queued it, which is the thread that must run it: file
// completions are queued to the thread that issued the operation, exactly like
// QueueUserAPC(deliverGuestApc, GetCurrentThread(), ...).
//
// This file must stay free of libnx and of windows.h.

#include "guest_apc.h"

#include "ppc_context.h"

#include "host_runtime.h"

#include <atomic>
#include <cstdint>

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

namespace DarkRecomp::Platform {
namespace {

constexpr int kMaxApcs = 64;

// 0x200 bytes of scratch stack below the caller's frame, 16-byte aligned, the
// same adjustment deliverGuestApc makes before PPCSafeIndirect.
constexpr uint32_t kApcStackReserve = 0x200;

struct GuestApc {
    bool used = false;
    uint32_t owner = 0; // host thread id
    uint32_t routine = 0;
    uint32_t a = 0;
    uint32_t b = 0;
    uint32_t c = 0;
};

GuestApc gApcs[kMaxApcs];
std::atomic_flag gApcLock = ATOMIC_FLAG_INIT;
uint32_t gApcOverflowLogs = 0;

void lockApcs() {
    while (gApcLock.test_and_set(std::memory_order_acquire))
        asm volatile("yield" ::: "memory");
}

void unlockApcs() {
    gApcLock.clear(std::memory_order_release);
}

void enqueue(uint32_t routine, uint32_t a, uint32_t b, uint32_t c) {
    routine &= ~1u;
    if (!routine)
        return;
    const uint32_t owner = hostCurrentThreadId();
    lockApcs();
    for (GuestApc& apc : gApcs) {
        if (!apc.used) {
            apc.used = true;
            apc.owner = owner;
            apc.routine = routine;
            apc.a = a;
            apc.b = b;
            apc.c = c;
            unlockApcs();
            return;
        }
    }
    unlockApcs();
    // The reference aborts when QueueUserAPC fails; a full pool is the local
    // equivalent and is reported once rather than taking the process down.
    if (gApcOverflowLogs < 1) {
        ++gApcOverflowLogs;
        DarkSwitchLog("[Sync] APC queue is full; a completion routine was dropped\n");
    }
}

} // namespace

void queueGuestFileApc(uint32_t routine, uint32_t argument, uint32_t ios) {
    enqueue(routine, argument, ios, 0);
}

void queueGuestXamApc(uint32_t routine, uint32_t error, uint32_t length, uint32_t overlapped) {
    enqueue(routine, error, length, overlapped);
}

bool guestApcPending() {
    const uint32_t owner = hostCurrentThreadId();
    lockApcs();
    bool found = false;
    for (const GuestApc& apc : gApcs) {
        if (apc.used && apc.owner == owner) {
            found = true;
            break;
        }
    }
    unlockApcs();
    return found;
}

uint32_t deliverGuestApcs(PPCContext& ctx, uint8_t* base) {
    uint32_t delivered = 0;
    const uint32_t owner = hostCurrentThreadId();
    for (;;) {
        GuestApc request{};
        bool haveRequest = false;
        lockApcs();
        for (GuestApc& apc : gApcs) {
            if (apc.used && apc.owner == owner) {
                request = apc;
                apc = GuestApc{};
                haveRequest = true;
                break;
            }
        }
        unlockApcs();
        if (!haveRequest)
            break;

        // Run on a copy so the interrupted import's own context is untouched;
        // the routine sees the arguments in r3/r4/r5 exactly like the Windows
        // callback and gets a fresh scratch frame below the caller's stack.
        PPCContext callback = ctx;
        callback.r1.u64 = (callback.r1.u32 - kApcStackReserve) & ~15u;
        callback.r3.u64 = request.a;
        callback.r4.u64 = request.b;
        callback.r5.u64 = request.c;
        PPCSafeIndirect(callback, base, request.routine);
        ++delivered;
    }
    return delivered;
}

} // namespace DarkRecomp::Platform
