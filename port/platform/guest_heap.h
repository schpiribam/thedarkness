#pragma once
#include <atomic>
#include <cstdint>

// Guest memory pools: the addresses NtAllocateVirtualMemory and
// MmAllocatePhysicalMemoryEx hand out.
//
// The Windows runtime keeps a page-granular allocator (Memory::allocate in
// runtime/native/runtime.cpp) over a sparse 4 GiB reservation it can commit on
// demand. Horizon has one contiguous arena and no demand paging, so the same
// allocator works over two fixed ranges inside that arena:
//
//   virtual  0x10000000 .. 0x60000000  the range Memory::allocate uses by
//                                      default, above the stack and below the
//                                      guest image
//   stack    0x71000000 .. 0x7f000000  the range ExCreateThread uses for
//                                      worker stacks (see kernel.cpp)
//   physical 0x83E00000 .. arena end   immediately past the dispatch table
//
// Addresses are guest addresses. The host pointer is arena base + address,
// which the generated code already computes for every load and store, so an
// allocation needs no mapping work — only bookkeeping and a zero fill (the
// arena is zero-filled by GuestArena::commit and never reused after release).
//
// The observable contract mirrors the Windows allocator:
//   * 4 KiB granularity, alignment forced to at least 4 KiB;
//   * first fit over the pool, in ascending address order;
//   * allocationSize/release match the allocation's *base* address only, so a
//     query for an interior address returns 0 there and here;
//   * the same 512 MiB total budget, so the title's memory plan fails in the
//     same places it fails on Windows instead of silently succeeding.
// That budget is shared by both pools, hence the global counter in the .cpp.

namespace DarkRecomp::Platform {

constexpr uint32_t kGuestPageSize = 4096;

// Same default range as Memory::allocate(size, alignment).
constexpr uint32_t kVirtualPoolBegin = 0x10000000;
constexpr uint32_t kVirtualPoolEnd = 0x60000000;

// Worker thread stacks: the range ExCreateThread requests in the Windows
// runtime (memory->allocate(..., 0x71000000, 0x7f000000)). The main thread
// owns 0x70000000..0x71000000, and the PCR lives at 0x7ff00000.
constexpr uint32_t kThreadStackPoolBegin = 0x71000000;
constexpr uint32_t kThreadStackPoolEnd = 0x7F000000;

// First page after the dispatch table (which ends at 0x83DC2EA0). The loader
// refuses an arena smaller than this range, so an undersized heap cannot
// silently alias the guest image.
constexpr uint32_t kPhysicalPoolBegin = 0x83E00000;

// Memory::allocate refuses once this much is outstanding.
constexpr uint64_t kGuestAllocationBudget = 512ull * 1024 * 1024;

class GuestPool {
public:
    // Ranges are aligned to 4 KiB; initialize clears the pool.
    void initialize(uint32_t begin, uint32_t end);
    bool initialized() const { return begin_ < end_; }

    uint32_t begin() const { return begin_; }
    uint32_t end() const { return end_; }
    uint32_t capacityBytes() const { return end_ - begin_; }

    // Returns the guest address of the allocation, or 0 when the pool is full,
    // the size is zero, or the alignment is not a power of two.
    uint32_t allocate(uint32_t size, uint32_t alignment);

    // Exact base address only, as in the Windows runtime.
    bool release(uint32_t address);
    uint32_t allocationSize(uint32_t address) const;

    uint32_t allocatedBytes() const;
    uint32_t allocationCount() const;

private:
    static constexpr int kMaxAllocations = 1024;

    struct Allocation {
        uint32_t address;
        uint32_t size;
    };

    class Guard; // RAII around lock()/unlock(), defined in the .cpp

    void lock() const { while (flag_.test_and_set(std::memory_order_acquire)) relax(); }
    void unlock() const { flag_.clear(std::memory_order_release); }
    static void relax();

    mutable std::atomic_flag flag_{};
    uint32_t begin_ = 0;
    uint32_t end_ = 0;
    int count_ = 0;
    Allocation allocations_[kMaxAllocations];
};

GuestPool& virtualPool();
GuestPool& stackPool();
GuestPool& physicalPool();

// Total bytes outstanding across every pool, the quantity MmQueryStatistics
// reports and the budget check consumes.
uint32_t allocatedGuestBytes();

// Configures both pools for an arena of `arenaSize` bytes (guest address space
// is [0, arenaSize)). Returns false when the arena cannot hold the physical
// pool at all.
bool initializeGuestHeap(uint32_t arenaSize);

} // namespace DarkRecomp::Platform
