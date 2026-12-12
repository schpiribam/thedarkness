#include "guest_heap.h"

#include "ppc_config.h" // PPC_IMAGE_SIZE, for the same budget the Windows runtime keeps

#include <cstring>

namespace DarkRecomp::Platform {
namespace {

// Total outstanding bytes across every pool. Kept outside GuestPool so the
// budget check never has to hold two pool locks at once.
std::atomic<uint64_t> gAllocatedBytes{0};

uint32_t alignUp(uint64_t value, uint32_t alignment) {
    return uint32_t((value + alignment - 1) & ~uint64_t(alignment - 1));
}

// Namespace scope, not function-local statics: the NRO links without
// libstdc++ (-nostdlib++), so the __cxa_guard_* pair function-local statics
// would need is unavailable. GuestPool has only constant-initializable members,
// so this needs no dynamic initialization at all.
GuestPool gVirtualPool;
GuestPool gStackPool;
GuestPool gPhysicalPool;

} // namespace

class GuestPool::Guard {
public:
    explicit Guard(const GuestPool& pool) : pool_(pool) { pool_.lock(); }
    ~Guard() { pool_.unlock(); }

private:
    const GuestPool& pool_;
};

void GuestPool::relax() {
#if defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

GuestPool& virtualPool() {
    return gVirtualPool;
}

GuestPool& stackPool() {
    return gStackPool;
}

GuestPool& physicalPool() {
    return gPhysicalPool;
}

void GuestPool::initialize(uint32_t begin, uint32_t end) {
    Guard guard(*this);
    begin_ = alignUp(begin, kGuestPageSize);
    end_ = end & ~uint32_t(kGuestPageSize - 1);
    if (end_ < begin_)
        end_ = begin_;
    count_ = 0;
}

uint32_t GuestPool::allocate(uint32_t size, uint32_t alignment) {
    if (!size)
        return 0;
    if (!alignment)
        alignment = kGuestPageSize;
    if (alignment < kGuestPageSize)
        alignment = kGuestPageSize;
    if (alignment & (alignment - 1))
        return 0; // the Windows allocator only accepts powers of two

    const uint32_t length = alignUp(size, kGuestPageSize);

    Guard guard(*this);
    if (!initialized() || count_ >= kMaxAllocations)
        return 0;
    // Same budget as Memory::allocate: 512 MiB minus the image and a 16 MiB
    // margin, so the title's memory plan fails where it fails on Windows.
    if (gAllocatedBytes.load(std::memory_order_relaxed) + length + PPC_IMAGE_SIZE + 0x1000000ull >
        kGuestAllocationBudget)
        return 0;

    uint64_t candidate = alignUp(begin_, alignment);
    for (int i = 0; i < count_; ++i) {
        const uint64_t allocationEnd = uint64_t(allocations_[i].address) + allocations_[i].size;
        if (allocationEnd <= candidate)
            continue; // this allocation is already behind the cursor
        if (candidate + length <= allocations_[i].address)
            break; // the gap before this allocation is large enough
        candidate = alignUp(allocationEnd, alignment);
    }
    if (candidate + length > end_)
        return 0;

    int position = count_;
    while (position > 0 && allocations_[position - 1].address > candidate)
        --position;
    if (position < count_)
        std::memmove(&allocations_[position + 1], &allocations_[position],
                     size_t(count_ - position) * sizeof(Allocation));
    allocations_[position].address = uint32_t(candidate);
    allocations_[position].size = length;
    ++count_;

    gAllocatedBytes.fetch_add(length, std::memory_order_relaxed);
    return uint32_t(candidate);
}

bool GuestPool::release(uint32_t address) {
    Guard guard(*this);
    for (int i = 0; i < count_; ++i) {
        if (allocations_[i].address != address)
            continue;
        const uint32_t size = allocations_[i].size;
        if (i + 1 < count_)
            std::memmove(&allocations_[i], &allocations_[i + 1],
                         size_t(count_ - i - 1) * sizeof(Allocation));
        --count_;
        if (size <= gAllocatedBytes.load(std::memory_order_relaxed))
            gAllocatedBytes.fetch_sub(size, std::memory_order_relaxed);
        return true;
    }
    return false;
}

uint32_t GuestPool::allocationSize(uint32_t address) const {
    Guard guard(*this);
    for (int i = 0; i < count_; ++i) {
        if (allocations_[i].address == address)
            return allocations_[i].size;
    }
    return 0;
}

uint32_t GuestPool::allocatedBytes() const {
    Guard guard(*this);
    uint64_t total = 0;
    for (int i = 0; i < count_; ++i)
        total += allocations_[i].size;
    return uint32_t(total);
}

uint32_t GuestPool::allocationCount() const {
    Guard guard(*this);
    return uint32_t(count_);
}

uint32_t allocatedGuestBytes() {
    return uint32_t(gAllocatedBytes.load(std::memory_order_relaxed));
}

bool initializeGuestHeap(uint32_t arenaSize) {
    if (arenaSize <= kPhysicalPoolBegin)
        return false;

    const uint32_t virtualEnd = arenaSize < kVirtualPoolEnd ? arenaSize : kVirtualPoolEnd;
    const uint32_t stackEnd =
        arenaSize < kThreadStackPoolEnd ? arenaSize : kThreadStackPoolEnd;
    virtualPool().initialize(kVirtualPoolBegin, virtualEnd);
    stackPool().initialize(kThreadStackPoolBegin, stackEnd);
    physicalPool().initialize(kPhysicalPoolBegin, arenaSize);
    return true;
}

} // namespace DarkRecomp::Platform
