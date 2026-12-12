// The XamInput surface the title polls while it builds its device.
//
// Ported from the input contract shared by runtime/native/input.cpp and the
// simpler runtime/kernel/kernel_imports.cpp:
//
//   * user 0 is the one local profile; users 1..3 report no device.
//   * the guest state buffer is dwPacketNumber (u32) + XINPUT_GAMEPAD (16 bytes),
//     every multi-byte field big endian.
//   * capabilities are a 20-byte XINPUT_CAPABILITIES: Type, SubType, Flags,
//     Gamepad, Vibration.
//
// The horizon backend has no controller mapping wired yet, so user 0 is
// connected and neutral (the same state the reference logged at boot: one
// connected user, no held buttons, packet changes = 1). Wiring the Switch pad
// in is a follow-up; until then the neutral state is byte-for-byte what the
// reference produced with no keys pressed.
//
// XamInputGetCapabilities deliberately ignores the caller's flag: The Darkness
// passes 1, which is the Xbox 360 XINPUT_FLAG_GAMEPAD (the Windows SDK value is
// 2, and runtime/native rejects the title's own flag). Accepting it and
// reporting Type=GAMEPAD is what the title expects on hardware.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "xex_header.h"

#include <cstdint>
#include <cstring>

using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::storeBe32;

namespace {

constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorDeviceNotConnected = 1167;

constexpr uint32_t kUserCount = 4;
constexpr uint32_t kStateBytes = 16;      // dwPacketNumber + XINPUT_GAMEPAD
constexpr uint32_t kCapabilitiesBytes = 20;
constexpr uint32_t kVibrationBytes = 4;

// XINPUT_DEVTYPE_GAMEPAD / XINPUT_DEVSUBTYPE_GAMEPAD, the values the reference
// writes and the title checks (it accepts a controller only when Type == 1).
constexpr uint8_t kDeviceTypeGamepad = 1;
constexpr uint8_t kDeviceSubtypeGamepad = 1;

// runtime/native/input.cpp keeps a packet number that only advances when the
// gamepad state changes. The neutral state never changes here, so it stays at
// its first value, matching the reference's "changes = 1" counter.
uint32_t gUserZeroPacket = 1;

void writeBe16(uint8_t* base, uint32_t address, uint16_t value) {
    base[address] = uint8_t(value >> 8);
    base[address + 1] = uint8_t(value);
}

} // namespace

PPC_FUNC(__imp__XamInputGetCapabilities) {
    const uint32_t user = ctx.r3.u32;
    const uint32_t out = ctx.r5.u32;
    if (!out || !guestArenaSpan(out, kCapabilitiesBytes)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    uint8_t* p = base + out;
    std::memset(p, 0, kCapabilitiesBytes);
    if (user != 0) {
        ctx.r3.u64 = kErrorDeviceNotConnected;
        return;
    }
    p[0] = kDeviceTypeGamepad;
    p[1] = kDeviceSubtypeGamepad;
    writeBe16(base, out + 2, 0xFFFFu); // fully featured gamepad
    ctx.r3.u64 = kErrorSuccess;
}

PPC_FUNC(__imp__XamInputGetState) {
    const uint32_t user = ctx.r3.u32;
    const uint32_t out = ctx.r5.u32;
    if (!out || !guestArenaSpan(out, kStateBytes)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    uint8_t* p = base + out;
    std::memset(p, 0, kStateBytes);
    if (user != 0) {
        ctx.r3.u64 = kErrorDeviceNotConnected;
        return;
    }
    storeBe32(base, out, gUserZeroPacket);
    // The gamepad itself is neutral: buttons, triggers and both sticks zero.
    std::memset(p + 4, 0, kStateBytes - 4);
    ctx.r3.u64 = kErrorSuccess;
}

PPC_FUNC(__imp__XamInputSetState) {
    const uint32_t user = ctx.r3.u32;
    const uint32_t input = ctx.r5.u32;
    if (!input || !guestArenaSpan(input, kVibrationBytes)) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    // No rumble device yet. The reference reports success for the connected
    // local user and no-device for the rest; a vibration request is still a
    // successful no-op for user 0.
    ctx.r3.u64 = user == 0 ? kErrorSuccess : kErrorDeviceNotConnected;
}
