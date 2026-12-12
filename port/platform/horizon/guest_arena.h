#pragma once
#include <cstddef>
#include <cstdint>

namespace DarkRecomp::Horizon {

// The guest sees one flat 32-bit address space: generated code computes
// `base + guest_address` for every load and store. Horizon has no equivalent
// of the Windows sparse reservation (VirtualAlloc2 + MapViewOfFile3), and the
// libnx build in use has no MemoryBlock API, so the arena is one contiguous
// heap range that must cover every address the guest touches.
//
// The arena is adopted from __libnx_initheap before newlib starts allocating.
// `commit` mirrors Memory::commit: it validates the range and zero-fills it on
// first use, so guest code observes the same zeroed pages Windows would give
// it from MEM_COMMIT.
//
// The class deliberately has a trivial default constructor and no in-class
// initializers: the single global instance must be usable from
// __libnx_initheap, which can run before C++ dynamic initialization.
class GuestArena {
public:
    GuestArena() = default;

    void adopt(uint8_t* base, size_t size);
    void release();

    uint8_t* base() const { return base_; }
    size_t size() const { return size_; }

    bool contains(uint32_t address, size_t size) const;
    bool commit(uint32_t address, size_t size);

    static GuestArena& instance();

private:
    struct Range {
        uint32_t address;
        uint32_t size;
    };

    static constexpr int kMaxRanges = 64;

    uint8_t* base_;
    size_t size_;
    Range ranges_[kMaxRanges];
    int rangeCount_;
};

} // namespace DarkRecomp::Horizon
