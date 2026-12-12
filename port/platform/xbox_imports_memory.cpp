// Xbox memory imports.
//
// Ported from runtime/native/kernel.cpp, the Windows runtime that implements the
// same imports on Win32. The Windows versions drive Memory::allocate, a page
// allocator over a sparse 4 GiB reservation with commit-on-demand. Horizon has
// one contiguous arena, so the same policy now runs over the two fixed ranges
// in guest_heap.h. What the guest observes is kept identical: the same page
// granularity, the same first-fit order, the same 512 MiB budget, the same
// STATUS_* codes and the same MmQueryStatistics layout.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_heap.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

namespace {

using DarkRecomp::Platform::GuestPool;
using DarkRecomp::Platform::kGuestPageSize;
using DarkRecomp::Platform::physicalPool;
using DarkRecomp::Platform::virtualPool;

// NTSTATUS values the title checks against.
constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusBufferTooSmall = 0xC0000023u;
constexpr uint32_t kStatusNoMemory = 0xC0000017u;

// Only the one protection the title uses is accepted, exactly as on Windows.
constexpr uint32_t kPageReadWrite = 4;
constexpr uint32_t kPageReadWriteMask = ~0xa0000604u;

void logMemory(const char* format, ...) {
    char text[256];
    va_list arguments;
    va_start(arguments, format);
    const int used = std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (used > 0)
        DarkSwitchLog(text);
}

// The Windows runtime keeps one map for every allocation. The port has two
// pools, so a lookup asks the pool that owns the address range first.
GuestPool& owningPool(uint32_t address) {
    return address >= DarkRecomp::Platform::kPhysicalPoolBegin ? physicalPool() : virtualPool();
}

uint32_t allocationSizeAnywhere(uint32_t address) {
    return owningPool(address).allocationSize(address);
}

} // namespace

// MmQueryStatistics(Statistics=r3): fills the 104-byte XMEMORYSTATISTICS.
//
// Field for field the same as the Windows runtime, which the title already
// boots against: physical pages are reported as a fixed 512 MiB and the used
// count is the live heap plus the image and the guest stack.
PPC_FUNC(__imp__MmQueryStatistics) {
    const uint32_t address = ctx.r3.u32;
    if (!address) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint32_t declaredSize = PPC_LOAD_U32(address);
    if (declaredSize != 104) {
        ctx.r3.u64 = kStatusBufferTooSmall;
        return;
    }

    const uint32_t heapBytes = DarkRecomp::Platform::allocatedGuestBytes();
    constexpr uint32_t imagePages = uint32_t(PPC_IMAGE_SIZE / kGuestPageSize);
    constexpr uint32_t stackPages = 0x1000000 / kGuestPageSize; // guest stack, guest_loader.h
    constexpr uint32_t physicalPages = 512 * 1024 * 1024 / kGuestPageSize;
    const uint32_t usedPages = heapBytes / kGuestPageSize + imagePages + stackPages;

    std::memset(base + address, 0, 104);
    PPC_STORE_U32(address, 104);
    PPC_STORE_U32(address + 4, physicalPages);
    PPC_STORE_U32(address + 12, physicalPages - usedPages);
    PPC_STORE_U32(address + 16, 0x50000000);
    PPC_STORE_U32(address + 20, heapBytes);
    PPC_STORE_U32(address + 24, usedPages);
    PPC_STORE_U32(address + 32, stackPages);
    PPC_STORE_U32(address + 36, imagePages);
    PPC_STORE_U32(address + 40, heapBytes / kGuestPageSize);
    PPC_STORE_U32(address + 44, heapBytes / kGuestPageSize);
    PPC_STORE_U32(address + 100, physicalPages - 1);
    ctx.r3.u64 = kStatusSuccess;
}

// MmAllocatePhysicalMemoryEx(Flags=r3, Size=r4, Protect=r5, MinAddress=r6,
//                            MaxAddress=r7, Alignment=r8) -> address or 0.
PPC_FUNC(__imp__MmAllocatePhysicalMemoryEx) {
    const uint32_t flags = ctx.r3.u32;
    const uint32_t size = ctx.r4.u32;
    const uint32_t protection = ctx.r5.u32;
    const uint32_t minimum = ctx.r6.u32;
    const uint32_t maximum = ctx.r7.u32;
    const uint32_t alignment = ctx.r8.u32;

    if (flags > 2 || minimum != 0 || maximum != 0xffffffff)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported physical allocation bounds");
    if ((protection & 0xff) != kPageReadWrite || (protection & kPageReadWriteMask))
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported physical memory protection");

    // The page-size flags pick the granularity the caller expects; the address
    // stays inside the arena, which has no physical aliases to preserve.
    const uint32_t page = (protection & 0x20000000) ? 65536u
                          : (protection & 0x80000000) ? 0x1000000u
                                                      : kGuestPageSize;
    const uint64_t rounded = (uint64_t(size) + page - 1) & ~uint64_t(page - 1);
    uint64_t aligned = ((uint64_t(alignment) + page - 1) / page) * page;
    if (aligned < page)
        aligned = page;
    if (!size || rounded > 0x20000000 || aligned > 0x20000000) {
        ctx.r3.u64 = 0;
        return;
    }

    const uint32_t address = physicalPool().allocate(uint32_t(rounded), uint32_t(aligned));
    if (address)
        logMemory("[Memory] physical allocation size=0x%X page=0x%X address=0x%08X\n", size,
                  page, address);
    else
        logMemory("[Memory] physical allocation size=0x%X page=0x%X refused, 0x%X in use\n",
                  size, page, DarkRecomp::Platform::allocatedGuestBytes());
    ctx.r3.u64 = address;
}

// MmFreePhysicalMemory(Type=r3, Address=r4).
PPC_FUNC(__imp__MmFreePhysicalMemory) {
    const uint32_t address = ctx.r4.u32;
    // Physical pools are suballocated by the title; an interior address must
    // not release the live parent pool.
    if (address && !physicalPool().release(address))
        logMemory("[Memory] physical suballocation release address=0x%08X\n", address);
}

// MmGetPhysicalAddress(BaseAddress=r3) -> physical address in r3, unknown in r4.
// Every guest address is already the physical offset: the arena is flat.
PPC_FUNC(__imp__MmGetPhysicalAddress) {
    ctx.r3.u64 = ctx.r3.u32;
    ctx.r4.u64 = 0;
}

// MmQueryAddressProtect(BaseAddress=r3): everything the pool hands out is RW.
PPC_FUNC(__imp__MmQueryAddressProtect) {
    ctx.r3.u64 = kPageReadWrite;
}

// MmQueryAllocationSize(BaseAddress=r3): size of the allocation whose *base* is
// that address, 0 otherwise.
PPC_FUNC(__imp__MmQueryAllocationSize) {
    ctx.r3.u64 = allocationSizeAnywhere(ctx.r3.u32);
}

// NtAllocateVirtualMemory(BaseAddress=r3, RegionSize=r4, AllocationType=r5,
//                         Protect=r6) -> NTSTATUS.
PPC_FUNC(__imp__NtAllocateVirtualMemory) {
    const uint32_t basePointer = ctx.r3.u32;
    const uint32_t sizePointer = ctx.r4.u32;
    const uint32_t flags = ctx.r5.u32;
    const uint32_t protection = ctx.r6.u32;

    if (!basePointer || !sizePointer || !PPC_LOAD_U32(sizePointer) || !(flags & 0x3000)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (PPC_LOAD_U32(basePointer) || (flags & ~0x3000u) || protection != kPageReadWrite)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported virtual allocation mode");

    const uint32_t size = PPC_LOAD_U32(sizePointer);
    const uint32_t address = virtualPool().allocate(size, kGuestPageSize);
    if (!address) {
        logMemory("[Memory] virtual allocation 0x%X refused, 0x%X in use\n", size,
                  DarkRecomp::Platform::allocatedGuestBytes());
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }
    PPC_STORE_U32(basePointer, address);
    PPC_STORE_U32(sizePointer, virtualPool().allocationSize(address));
    logMemory("[Memory] allocated 0x%X at 0x%08X\n", size, address);
    ctx.r3.u64 = kStatusSuccess;
}
