#pragma once
#include <cstdint>

// Read-only accessors for the XEX2 header the guest sees at 0x81000000.
//
// Mirrors Memory::headerField in runtime/native/runtime.cpp. That version
// throws on a malformed header because it can afford exceptions; this one
// reports "not found" (0) instead, which is what a guest that asks for an
// absent key has to handle anyway.
//
// Shared by the XEX-agnostic import implementations and by the Horizon image
// loader, so the two cannot drift.

namespace DarkRecomp::Platform {

constexpr uint32_t kGuestXexHeader = 0x81000000;
constexpr uint32_t kGuestXexHeaderMaxSize = 0x100000;

inline uint32_t loadBe32(const uint8_t* base, uint32_t address) {
    const uint8_t* p = base + address;
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint32_t loadBe64Low(const uint8_t* base, uint32_t address) {
    return loadBe32(base, address + 4);
}

inline void storeBe32(uint8_t* base, uint32_t address, uint32_t value) {
    uint8_t* p = base + address;
    p[0] = uint8_t(value >> 24);
    p[1] = uint8_t(value >> 16);
    p[2] = uint8_t(value >> 8);
    p[3] = uint8_t(value);
}

inline void storeBe64(uint8_t* base, uint32_t address, uint64_t value) {
    storeBe32(base, address, uint32_t(value >> 32));
    storeBe32(base, address + 4, uint32_t(value));
}

// Header size field of the mapped header, or 0 when it is not plausible.
inline uint32_t xexHeaderSize(const uint8_t* base) {
    const uint32_t size = loadBe32(base, kGuestXexHeader + 8);
    return size <= kGuestXexHeaderMaxSize ? size : 0;
}

// Guest address of the value of `key`, or 0 when the header has no such key.
// Keys whose low byte is 0 or 1 store the value inline in the table entry.
inline uint32_t xexHeaderField(const uint8_t* base, uint32_t key) {
    const uint32_t size = xexHeaderSize(base);
    if (!size)
        return 0;
    const uint32_t count = loadBe32(base, kGuestXexHeader + 20);
    if (uint64_t(count) * 8 + 24 > size)
        return 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t entry = kGuestXexHeader + 24 + i * 8;
        if (loadBe32(base, entry) != key)
            continue;
        if ((key & 0xff) <= 1)
            return entry + 4;
        const uint32_t offset = loadBe32(base, entry + 4);
        return offset < size ? kGuestXexHeader + offset : 0;
    }
    return 0;
}

} // namespace DarkRecomp::Platform
