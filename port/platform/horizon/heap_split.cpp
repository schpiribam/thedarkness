// Overrides libnx's weak __libnx_initheap.
//
// libnx asks the kernel for at most 512 MiB and hands the whole range to
// newlib. The guest image alone needs just over 2 GiB of contiguous address
// space (image at 0x82000000, dispatch table up to ~0x83DC2EA0), so the heap
// request is raised and the result is split:
//
//   [ base .......... base + arena )   guest address space (GuestArena)
//   [ base + arena .. base + total )   newlib malloc/free
//
// The arena starts at heap base, so guest address zero and the early low-page
// reads map to the first bytes of the allocation, exactly as in the Windows
// sparse reservation. The request is retried at smaller sizes because the
// kernel caps it by the process memory budget, which differs between applet,
// application and hbmenu launches.

#include <switch.h>

#include "guest_arena.h"

extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;

namespace {

constexpr size_t kNewlibHeap = 0x08000000; // 128 MiB: XEX + decoded image + logs

// 0x83E00000 is the smallest arena that still contains the image and the full
// dispatch table (0x82000000 + 0xB10000 + 2 * 0x959750). Start higher so the
// guest has room for its own heap.
//
// The physical pool runs from 0x83E00000 to the end of the arena, and the
// guest's 512 MiB allocation budget is shared with the image and a 16 MiB
// margin. 0xA4000000 gives the pool the full 512 MiB, so a request the Windows
// runtime accepts is accepted here too; the title asks for 464 MiB during
// boot. Every candidate is retried one step lower because the kernel caps the
// heap by the memory the launched application was granted.
constexpr size_t kArenaCandidates[] = {
    0xA4000000, // 2624 MiB, physical pool 512 MiB
    0xA0000000, // 2560 MiB
    0x9C000000, // 2496 MiB
    0x98000000, // 2432 MiB
    0x94000000, // 2368 MiB
    0x90000000, // 2304 MiB, the size validated in M1
    0x8C000000, // 2240 MiB
    0x88000000, // 2176 MiB
    0x84000000, // 2112 MiB
    0x83000000, // 2096 MiB
};

constexpr size_t kFallbackHeap = 0x20000000; // 512 MiB, newlib only
constexpr size_t kMinimumHeap = 0x04000000;  // 64 MiB, diagnostics only

} // namespace

extern "C" void __libnx_initheap(void) {
    void* address = nullptr;
    Result rc = MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed);
    size_t total = 0;
    size_t arena = 0;

    for (size_t candidate : kArenaCandidates) {
        total = (candidate + kNewlibHeap + 0xFFF) & ~size_t(0xFFF);
        rc = svcSetHeapSize(&address, total);
        if (R_SUCCEEDED(rc)) {
            arena = candidate;
            break;
        }
    }

    if (R_FAILED(rc)) {
        arena = 0;
        total = kFallbackHeap;
        rc = svcSetHeapSize(&address, total);
    }
    if (R_FAILED(rc)) {
        arena = 0;
        total = kMinimumHeap;
        rc = svcSetHeapSize(&address, total);
    }
    if (R_FAILED(rc)) {
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_OutOfMemory));
    }

    auto* base = static_cast<uint8_t*>(address);
    DarkRecomp::Horizon::GuestArena::instance().adopt(base, arena);

    fake_heap_start = reinterpret_cast<char*>(base + arena);
    fake_heap_end = fake_heap_start + (total - arena);
}
