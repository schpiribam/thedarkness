// Batch F: console configuration, diagnostics and the video-mode queries.
//
// Ported from runtime/native/kernel.cpp. These imports do not touch the
// renderer: they answer questions the title asks before it creates a device
// (screen size, refresh rate, console language, time zone, entropy) plus the
// two debug entry points. Keeping them faithful means the guest reaches the
// first real graphics call with the same values the Windows runtime reports.
//
// The video settings below are data-only mirrors of the reference. The GPU
// itself is not implemented yet, so VdSwap still fails fast; nothing here can
// make the guest wait for an interrupt that never arrives.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "host_runtime.h"
#include "xex_header.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

using DarkRecomp::Platform::audioRenderRegister;
using DarkRecomp::Platform::audioRenderSubmit;
using DarkRecomp::Platform::audioRenderUnregister;
using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::hostCurrentThreadId;
using DarkRecomp::Platform::hostMonotonicNanoseconds;
using DarkRecomp::Platform::hostSystemLanguage;
using DarkRecomp::Platform::hostUtcOffsetMinutes;
using DarkRecomp::Platform::loadBe32;
using DarkRecomp::Platform::storeBe32;

namespace {

// Status codes the reference returns from these imports.
constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusAccessViolation = 0xC0000005u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusBufferTooSmall = 0xC0000023u;
constexpr uint32_t kStatusInvalidBufferSize = 0xC00000F1u;
constexpr uint32_t kStatusNotSupported = 0xC00000BBu;

// One mode for the whole port: 1280x720 is the Switch panel resolution in
// handheld mode and a valid docked mode. The Windows runtime starts at the
// same size and lets the window layer change it later.
constexpr uint32_t kDisplayWidth = 1280;
constexpr uint32_t kDisplayHeight = 720;
constexpr uint32_t kRefreshRate = 0x42700000u; // 60.0f, big-endian bits

void logConsole(const char* format, ...) {
    char text[512];
    va_list arguments;
    va_start(arguments, format);
    const int used = std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (used > 0)
        DarkSwitchLog(text);
}

void put16(uint8_t* base, uint32_t address, uint16_t value) {
    base[address] = uint8_t(value >> 8);
    base[address + 1] = uint8_t(value);
}

void put32(uint8_t* base, uint32_t address, uint32_t value) {
    storeBe32(base, address, value);
}

// XVIDEO_MODE (0x30 bytes): the fields D3D reads back to size its swap chain.
void writeVideoMode(uint8_t* base, uint32_t address) {
    if (!address)
        return;
    std::memset(base + address, 0, 0x30);
    put32(base, address + 0x00, kDisplayWidth);
    put32(base, address + 0x04, kDisplayHeight);
    put32(base, address + 0x08, 0); // interlaced
    put32(base, address + 0x0c, 1); // progressive
    put32(base, address + 0x10, 1);
    put32(base, address + 0x14, kRefreshRate);
    put32(base, address + 0x18, 1);
    put32(base, address + 0x1c, 0x4a);
    put32(base, address + 0x20, 1);
}

// X_DISPLAY_INFO (0x58 bytes). The title's swap copies display_width/height
// (+0x48/+0x4A) and actual_display_width (+0x56) into the device and divides by
// them when it rebuilds the scaler, so the block must never be left as
// uninitialised guest stack.
void writeDisplayInformation(uint8_t* base, uint32_t info) {
    std::memset(base + info, 0, 0x58);
    put16(base, info + 0x00, uint16_t(kDisplayWidth));  // front_buffer_width
    put16(base, info + 0x02, uint16_t(kDisplayHeight)); // front_buffer_height
    put32(base, info + 0x10, kDisplayWidth);            // scaler source rect x2
    put32(base, info + 0x14, kDisplayHeight);           // scaler source rect y2
    put32(base, info + 0x18, kDisplayWidth);            // scaled output width
    put32(base, info + 0x1c, kDisplayHeight);           // scaled output height
    put32(base, info + 0x20, 1);                        // vertical filter type
    put32(base, info + 0x30, 1);                        // horizontal filter type
    put16(base, info + 0x40, 320);                      // overscan
    put16(base, info + 0x42, 180);
    put16(base, info + 0x44, 320);
    put16(base, info + 0x46, 180);
    put16(base, info + 0x48, uint16_t(kDisplayWidth));  // display_width
    put16(base, info + 0x4A, uint16_t(kDisplayHeight)); // display_height
    put32(base, info + 0x4C, kRefreshRate);             // refresh rate 60.0f
    put16(base, info + 0x56, uint16_t(kDisplayWidth));  // actual_display_width
}

// xorshift64*: enough for the session ids XNetRandom feeds. Seeded once from
// the monotonic clock and the calling thread, never from the guest.
uint64_t gRandomState = 0;

uint64_t nextRandom() {
    if (!gRandomState) {
        uint64_t seed = hostMonotonicNanoseconds() ^ (uint64_t(hostCurrentThreadId()) << 32);
        gRandomState = seed ? seed : 0x9E3779B97F4A7C15ull;
    }
    gRandomState ^= gRandomState >> 12;
    gRandomState ^= gRandomState << 25;
    gRandomState ^= gRandomState >> 27;
    return gRandomState * 0x2545F4914F6CDD1Dull;
}

} // namespace

PPC_FUNC(__imp__DbgPrint) {
    const uint32_t address = ctx.r3.u32;
    if (address && guestArenaSpan(address, 1)) {
        // The guest's format string is consumed verbatim: the Windows runtime
        // prints it with its own placeholders intact, and so does this port.
        const char* message = reinterpret_cast<const char*>(base + address);
        uint32_t length = 0;
        while (length < 4095 && guestArenaSpan(address + length, 1) &&
               message[length] != 0)
            ++length;
        if (length) {
            char line[4200];
            const int prefix = std::snprintf(line, sizeof(line), "[Guest] ");
            if (prefix > 0) {
                const uint32_t copy = length < sizeof(line) - uint32_t(prefix) - 2
                                          ? length
                                          : uint32_t(sizeof(line) - uint32_t(prefix) - 2);
                std::memcpy(line + prefix, message, copy);
                line[prefix + copy] = '\n';
                line[prefix + copy + 1] = 0;
                DarkSwitchLog(line);
            }
        }
    }
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__KeEnableFpuExceptions) {
    if (ctx.r3.u32)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr),
                           "guest floating-point exception delivery is not implemented");
    // The guest starts with FP exceptions masked; the host FPU state is not
    // exposed through the PPC context, so only the guest-visible MSR bits move.
    ctx.msr &= ~0x900u; // clear PPC MSR FE0 and FE1
    ctx.fpscr.loadFromHost();
}

PPC_FUNC(__imp__ExRegisterTitleTerminateNotification) {
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__FscSetCacheElementCount) {
    // Horizon owns the filesystem cache through newlib; its size is not a
    // title-local setting. Report the unsupported request, like the reference.
    logConsole("[File] cache-size request is unsupported (device=%u, count=%u)\n", ctx.r3.u32,
               ctx.r4.u32);
    ctx.r3.u64 = kStatusNotSupported;
}

PPC_FUNC(__imp__ExGetXConfigSetting) {
    const uint32_t category = ctx.r3.u16;
    const uint32_t setting = ctx.r4.u16;
    const uint32_t buffer = ctx.r5.u32;
    const uint32_t length = ctx.r6.u16;
    const uint32_t neededOut = ctx.r7.u32;

    if (category != 3 || (setting != 9 && setting != 10 && setting != 12 &&
                          (setting < 1 || setting > 7)))
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported console configuration setting");

    if (neededOut) {
        if (!guestArenaSpan(neededOut, 2)) {
            ctx.r3.u64 = kStatusAccessViolation;
            return;
        }
        put16(base, neededOut, 4);
    }
    if (!buffer) {
        ctx.r3.u64 = length ? kStatusInvalidBufferSize : kStatusSuccess;
        return;
    }
    if (length < 4) {
        ctx.r3.u64 = kStatusBufferTooSmall;
        return;
    }
    if (!guestArenaSpan(buffer, 4)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }

    const int32_t utcOffset = hostUtcOffsetMinutes();
    uint32_t value = 0;
    switch (setting) {
        case 1:
            // XCONFIG BIAS is minutes west of UTC, the opposite sign of the
            // offset the Switch time zone service reports.
            value = uint32_t(-utcOffset);
            break;
        case 9:
            value = hostSystemLanguage();
            break;
        case 12:
            // Bit 1 set means "daylight saving disabled"; the offset above
            // already accounts for the current instant.
            value = 2;
            break;
        default:
            // Time zone name/date/bias fields and setting 10: the reference
            // reports zero when the host has nothing to say.
            value = 0;
            break;
    }
    put32(base, buffer, value);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__NetDll_XNetRandom) {
    const uint32_t buffer = ctx.r4.u32;
    const uint32_t length = ctx.r5.u32;
    if ((!buffer && length) || uint64_t(buffer) + length > 0x100000000ull) {
        ctx.r3.u64 = 10014; // WSAEFAULT
        return;
    }
    if (length && !guestArenaSpan(buffer, length)) {
        ctx.r3.u64 = 10014;
        return;
    }
    for (uint32_t offset = 0; offset < length;) {
        uint64_t bits = nextRandom();
        for (uint32_t byte = 0; byte < 8 && offset < length; ++byte, ++offset)
            base[buffer + offset] = uint8_t(bits >> (byte * 8));
    }
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__XGetVideoMode) {
    if (!ctx.r3.u32 || !guestArenaSpan(ctx.r3.u32, 0x30)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    writeVideoMode(base, ctx.r3.u32);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__VdQueryVideoMode) {
    if (!ctx.r3.u32 || !guestArenaSpan(ctx.r3.u32, 0x30)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    writeVideoMode(base, ctx.r3.u32);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__VdGetCurrentDisplayInformation) {
    const uint32_t info = ctx.r3.u32;
    if (info && guestArenaSpan(info, 0x58))
        writeDisplayInformation(base, info);
    ctx.r3.u64 = kStatusSuccess;
}

// These two only program the console's display controller on retail hardware.
// The reference keeps them side-effect-free successes so title initialisation
// can continue; the same is true here until the renderer exists.
PPC_FUNC(__imp__VdSetDisplayMode) {
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__VdInitializeEngines) {
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__VdPersistDisplay) {
    if (ctx.r4.u32 && guestArenaSpan(ctx.r4.u32, 4))
        put32(base, ctx.r4.u32, 0);
    ctx.r3.u64 = kStatusSuccess;
}

// XAudio render-driver plumbing. The register call starts the host worker that
// invokes the guest render callback once per PCM quantum, exactly like
// runtime/native/audio_driver.cpp; the token it hands back is what the guest
// passes to submit/unregister. The callback's PCM is discarded because there is
// no host audio device yet -- this only exists to let the engine's audio
// producer run, which is what unblocks the frame loop at the menu boundary.
PPC_FUNC(__imp__XAudioRegisterRenderDriverClient) {
    const uint32_t descriptor = ctx.r3.u32;
    const uint32_t driver = ctx.r4.u32;
    uint32_t callback = 0;
    uint32_t argument = 0;
    if (descriptor && guestArenaSpan(descriptor, 8)) {
        callback = loadBe32(base, descriptor);
        argument = loadBe32(base, descriptor + 4);
    }
    const uint32_t status = audioRenderRegister(callback, argument, driver);
    char line[176];
    std::snprintf(line, sizeof(line),
                  "[Audio] render client registered callback=0x%08X argument=0x%08X "
                  "driver=0x%08X status=0x%08X\n",
                  callback, argument, driver, status);
    DarkSwitchLog(line);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__XAudioUnregisterRenderDriverClient) {
    const uint32_t status = audioRenderUnregister(ctx.r3.u32);
    char line[112];
    std::snprintf(line, sizeof(line),
                  "[Audio] render client unregistered token=0x%08X status=0x%08X\n", ctx.r3.u32,
                  status);
    DarkSwitchLog(line);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__XAudioSubmitRenderDriverFrame) {
    static uint32_t submitCount = 0;
    const uint32_t status = audioRenderSubmit(ctx.r3.u32);
    ++submitCount;
    if (submitCount == 1 || (submitCount % 600) == 0) {
        char line[144];
        std::snprintf(line, sizeof(line),
                      "[Audio] submit token=0x%08X samples=0x%08X count=%u status=0x%08X\n",
                      ctx.r3.u32, ctx.r4.u32, submitCount, status);
        DarkSwitchLog(line);
    }
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__XAudioGetVoiceCategoryVolumeChangeMask) {
    const uint32_t mask = ctx.r4.u32;
    if (mask && guestArenaSpan(mask, 4))
        put32(base, mask, 0);
    static uint32_t maskCount = 0;
    if (++maskCount == 1 || (maskCount % 600) == 0) {
        char line[128];
        std::snprintf(line, sizeof(line),
                      "[Audio] volume-change-mask token=0x%08X out=0x%08X count=%u\n", ctx.r3.u32,
                      mask, maskCount);
        DarkSwitchLog(line);
    }
    ctx.r3.u64 = kStatusSuccess;
}
