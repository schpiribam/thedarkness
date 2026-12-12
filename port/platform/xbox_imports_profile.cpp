// Batch I: the offline profile read path.
//
// Ported from runtime/native/kernel.cpp XamUserReadProfileSettings. The title
// asks for a small set of INT32 gamer preferences before it shows its menu;
// each has a documented offline default (Xenia user_profile.cc). Unknown ids
// and non-INT32 requests are rejected honestly instead of being invented.
//
// The import completes an XOVERLAPPED, so this file is also where the shared
// completion helper (guest_overlapped.cpp) is first exercised.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "guest_overlapped.h"
#include "xex_header.h"

#include <cstdint>
#include <cstring>

using DarkRecomp::Platform::completeGuestOverlapped;
using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::guestOverlappedTargetsValid;
using DarkRecomp::Platform::loadBe32;
using DarkRecomp::Platform::storeBe32;
using DarkRecomp::Platform::xexHeaderField;

namespace {

// Win32 errors the reference returns.
constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorNoSuchUser = 1317; // ERROR_NO_SUCH_USER

// Offline gamer-preference defaults (INT32 only), matching the documented
// values in Xenia user_profile.cc. The title's six requested settings are all
// covered.
struct ProfileDefault {
    uint32_t id;
    uint32_t value;
};
constexpr ProfileDefault kProfileDefaults[] = {
    {0x10040002, 0},          {0x10040003, 3},          {0x10040004, 0},
    {0x10040005, 0},          {0x10040006, 0xFA},       {0x1004000C, 0},
    {0x1004000D, 0},          {0x1004000E, 0x64},       {0x10040012, 1},
    {0x10040013, 0},          {0x10040015, 0},          {0x10040018, 0},
    {0x1004001D, 0xFFFF0000u},{0x1004001E, 0xFF00FF00u},{0x10040022, 1},
    {0x10040023, 0},          {0x10040024, 0},          {0x10040026, 0},
    {0x10040027, 0},          {0x10040028, 0},          {0x10040029, 0},
    {0x10040038, 0},          {0x10040039, 0},
};
constexpr uint32_t kProfileRecordSize = 40;

bool profileDefaultValue(uint32_t id, uint32_t& value) {
    for (const ProfileDefault& entry : kProfileDefaults) {
        if (entry.id == id) {
            value = entry.value;
            return true;
        }
    }
    return false;
}

} // namespace

PPC_FUNC(__imp__XamUserReadProfileSettings) {
    // Proven wrapper ABI (sub_82883970): r3=title, r4=user, r5=xuidCount,
    // r6=xuids, r7=settingCount, r8=ids, r9=sizePtr, r10=buffer, overlap at
    // guest stack +84.
    const uint32_t title = ctx.r3.u32;
    const uint32_t user = ctx.r4.u32;
    const uint32_t xuidCount = ctx.r5.u32;
    const uint32_t xuids = ctx.r6.u32;
    const uint32_t count = ctx.r7.u32;
    const uint32_t idsPtr = ctx.r8.u32;
    const uint32_t sizePtr = ctx.r9.u32;
    const uint32_t buffer = ctx.r10.u32;

    const uint64_t stack64 = uint64_t(ctx.r1.u32) + 84;
    if (stack64 + 4 > 0x100000000ull) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    const uint32_t stackAddr = uint32_t(stack64);
    if (!guestArenaSpan(stackAddr, 4)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    const uint32_t overlapped = loadBe32(base, stackAddr);

    // Xenia ordering: XUID modes, count range, size pointer, size shortfall,
    // then user, unknown settings and title.
    if (xuidCount != 0 || xuids != 0) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (count < 1 || count > 32 || !idsPtr) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (!sizePtr || !guestArenaSpan(sizePtr, 4)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (!guestArenaSpan(idsPtr, count * 4)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }

    // Snapshot the ids and the caller's buffer size before writing anything, so
    // aliasing between the id array, size cell and data buffer cannot corrupt
    // the query.
    uint32_t ids[32];
    for (uint32_t i = 0; i < count; ++i)
        ids[i] = loadBe32(base, idsPtr + i * 4);
    const uint32_t bufSize = loadBe32(base, sizePtr);
    const uint32_t needed = 8 + kProfileRecordSize * count;
    // A nonzero size with a null buffer is invalid, not a size query.
    if (!buffer && bufSize) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (!buffer || bufSize < needed) {
        if (!bufSize)
            storeBe32(base, sizePtr, needed);
        ctx.r3.u64 = kErrorInsufficientBuffer;
        return;
    }
    if (!guestArenaSpan(buffer, needed)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (!guestOverlappedTargetsValid(base, overlapped)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (user != 0) {
        ctx.r3.u64 = completeGuestOverlapped(base, overlapped, kErrorNoSuchUser, 0, kErrorNoSuchUser);
        return;
    }
    if (title != 0) {
        uint32_t liveTitle = 0;
        const uint32_t exec = xexHeaderField(base, 0x40006);
        if (exec && guestArenaSpan(exec, 16))
            liveTitle = loadBe32(base, exec + 12);
        if (title != liveTitle) {
            ctx.r3.u64 = completeGuestOverlapped(base, overlapped, kErrorInvalidParameter, 0,
                                                 kErrorInvalidParameter);
            return;
        }
    }
    // Reject the whole batch before writing any record.
    uint32_t value = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!profileDefaultValue(ids[i], value)) {
            ctx.r3.u64 = completeGuestOverlapped(base, overlapped, kErrorInvalidParameter, 0,
                                                 kErrorInvalidParameter);
            return;
        }
    }

    storeBe32(base, buffer, count);
    storeBe32(base, buffer + 4, buffer + 8);
    for (uint32_t i = 0; i < count; ++i) {
        profileDefaultValue(ids[i], value);
        const uint32_t record = buffer + 8 + i * kProfileRecordSize;
        std::memset(base + record, 0, kProfileRecordSize);
        storeBe32(base, record, 1);
        storeBe32(base, record + 8, user);
        storeBe32(base, record + 16, ids[i]);
        base[record + 24] = 1;
        storeBe32(base, record + 32, value);
    }
    ctx.r3.u64 = completeGuestOverlapped(base, overlapped, kErrorSuccess, 0, 0);
}
