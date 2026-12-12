// Batch E (audio): the XMA codec context pool.
//
// Ported from runtime/native/runtime.cpp (Memory::xmaPoolBase/xmaCreate/xmaFree)
// and runtime/native/kernel.cpp (XMACreateContext/XMAReleaseContext).
//
// On Windows the pool is a 320-entry run of 64-byte contexts that the runtime
// reserves at 0x60010000 inside its sparse 4 GiB reservation. The port's arena
// covers the same address and no other pool uses it (the virtual pool stops at
// 0x60000000, the thread stacks start at 0x71000000), so the pool keeps the
// identical guest base. The guest-visible contract is unchanged: context
// addresses are pool + slot*64, a context is zeroed on create, freed contexts
// are zeroed again, and exhausting the pool returns STATUS_NO_MEMORY.
//
// sub_828B0B10 is overridden for the same reason the reference overrides it: the
// original reads the XMA hardware register at 0x7FFA1800, which Horizon does not
// implement, and publishes it as the guest's pool base at 0x82A49AD0. Publishing
// the owned pool instead is what lets the engine find its XMA contexts at all.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "xex_header.h"

#include <atomic>
#include <cstdint>
#include <cstring>

using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::storeBe32;

namespace {

constexpr uint32_t kXmaContexts = 320;
constexpr uint32_t kXmaContextBytes = 64;

// Same guest base the Windows runtime reserves (Memory::xmaPoolBase).
constexpr uint32_t kXmaPoolBase = 0x60010000u;
// Guest cell the engine reads its pool base from (kernel.cpp sub_828B0B10).
constexpr uint32_t kXmaPoolBaseCell = 0x82A49AD0u;

constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusNoMemory = 0xC0000017u;

// The reference guards the pool with Memory::mutex_. The port links without
// libstdc++, so a small spin lock stands in; it is only ever held for a few
// dozen bytes of bookkeeping and never around any wait.
std::atomic_flag gXmaLock = ATOMIC_FLAG_INIT;
bool gXmaUsed[kXmaContexts];
bool gXmaPoolCleared = false;

void lockPool() {
    while (gXmaLock.test_and_set(std::memory_order_acquire))
        ;
}

void unlockPool() {
    gXmaLock.clear(std::memory_order_release);
}

// Mirrors the one-time allocation in Memory::xmaPoolBase: the first use zeroes
// the whole pool. The arena is already zero-filled, so this only matters after
// a context has been recycled.
void clearPoolOnce(uint8_t* base) {
    if (gXmaPoolCleared)
        return;
    gXmaPoolCleared = true;
    if (guestArenaSpan(kXmaPoolBase, kXmaContexts * kXmaContextBytes))
        std::memset(base + kXmaPoolBase, 0, kXmaContexts * kXmaContextBytes);
}

uint32_t xmaCreate(uint8_t* base) {
    lockPool();
    clearPoolOnce(base);
    uint32_t context = 0;
    for (uint32_t i = 0; i < kXmaContexts; ++i) {
        if (gXmaUsed[i])
            continue;
        gXmaUsed[i] = true;
        context = kXmaPoolBase + i * kXmaContextBytes;
        std::memset(base + context, 0, kXmaContextBytes);
        break;
    }
    unlockPool();
    return context;
}

bool xmaFree(uint8_t* base, uint32_t context) {
    lockPool();
    clearPoolOnce(base);
    bool freed = false;
    if (context >= kXmaPoolBase &&
        context < kXmaPoolBase + kXmaContexts * kXmaContextBytes &&
        (context - kXmaPoolBase) % kXmaContextBytes == 0) {
        const uint32_t slot = (context - kXmaPoolBase) / kXmaContextBytes;
        if (gXmaUsed[slot]) {
            gXmaUsed[slot] = false;
            std::memset(base + context, 0, kXmaContextBytes);
            freed = true;
        }
    }
    unlockPool();
    return freed;
}

} // namespace

PPC_FUNC(__imp__XMACreateContext) {
    const uint32_t out = ctx.r3.u32;
    if (!out || !guestArenaSpan(out, 4)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint32_t context = xmaCreate(base);
    storeBe32(base, out, context);
    ctx.r3.u64 = context ? kStatusSuccess : kStatusNoMemory;
}

PPC_FUNC(__imp__XMAReleaseContext) {
    ctx.r3.u64 = xmaFree(base, ctx.r3.u32) ? kStatusSuccess : kStatusInvalidParameter;
}

// Strong override of the generated leaf. The original reads a hardware register
// the port does not model; publish the owned pool base instead, exactly like
// runtime/native/kernel.cpp.
PPC_FUNC(sub_828B0B10) {
    storeBe32(base, kXmaPoolBaseCell, kXmaPoolBase);
}
