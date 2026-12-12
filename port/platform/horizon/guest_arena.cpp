#include "guest_arena.h"

#include <cstring>

namespace DarkRecomp::Horizon {
namespace {

// Zero-initialized at load; no dynamic constructor, because
// __libnx_initheap may run before __libc_init_array.
GuestArena gGuestArena;

} // namespace

GuestArena& GuestArena::instance() {
    return gGuestArena;
}

void GuestArena::adopt(uint8_t* base, size_t size) {
    base_ = base;
    size_ = base ? size : 0;
    rangeCount_ = 0;
}

void GuestArena::release() {
    base_ = nullptr;
    size_ = 0;
    rangeCount_ = 0;
}

bool GuestArena::contains(uint32_t address, size_t size) const {
    if (!base_ || !size)
        return false;
    return uint64_t(address) + size <= uint64_t(size_);
}

bool GuestArena::commit(uint32_t address, size_t size) {
    if (!contains(address, size))
        return false;

    for (int i = 0; i < rangeCount_; ++i) {
        if (ranges_[i].address == address && ranges_[i].size == size)
            return true;
    }

    // The loader commits a small number of disjoint regions before writing
    // them. Windows returns zero pages from MEM_COMMIT; reproduce that here so
    // the guest cannot observe stale heap contents.
    std::memset(base_ + address, 0, size);

    if (rangeCount_ < kMaxRanges) {
        ranges_[rangeCount_].address = address;
        ranges_[rangeCount_].size = static_cast<uint32_t>(size);
        ++rangeCount_;
    }
    return true;
}

} // namespace DarkRecomp::Horizon
