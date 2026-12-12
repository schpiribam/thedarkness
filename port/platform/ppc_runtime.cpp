// Host services that the machine-translated guest code calls into.
//
// The generator emits calls to exactly two functions that belong to the host
// rather than the guest:
//
//   PPCRecompFailure   terminal diagnostic for an unreachable guest state
//   PPCQueryTimebase   a monotonic counter expressed in the guest timebase
//
// The Windows build implements both in runtime/native/runtime.cpp on top of
// Win32. This file is the Horizon equivalent and must stay free of libnx and
// of windows.h so that the port can be built and link tested as a plain
// AArch64 static library before the platform layer exists.

#include "ppc_context.h"

#include "host_runtime.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>

// Header-only, platform-neutral, and the single source of truth for the
// 399/80 re-basing of the guest timebase on a 10 MHz clock. Reusing it keeps
// the Switch and Windows counters bit-identical. Validated by
// runtime/native/timebase_scale_tests.h.
#include "runtime/native/timebase_scale.h"

namespace {

// Xenon timebase frequency, also reported by KeQueryPerformanceFrequency.
constexpr uint64_t kXenonTimebaseFrequency = 49875000ull;

// CLOCK_MONOTONIC is defined in nanoseconds and its frequency cannot change
// while the process runs, so the scale factor is built once.
constexpr uint64_t kHostTicksPerSecond = 1000000000ull;

uint64_t hostTicks() {
    // Deltas of this value drive guest timing, so it must never go backwards.
    // Clamp instead of trusting the clock, and keep the previous reading if the
    // call fails: a stalled counter is recoverable, a rewound one is not.
    static std::atomic<uint64_t> last{0};

    timespec now{};
    uint64_t ticks = last.load(std::memory_order_relaxed);
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        const uint64_t measured = static_cast<uint64_t>(now.tv_sec) * kHostTicksPerSecond +
                                  static_cast<uint64_t>(now.tv_nsec);
        if (measured > ticks) {
            ticks = measured;
        }
    }
    last.store(ticks, std::memory_order_relaxed);
    return ticks;
}

} // namespace

// Diagnostics sink. stderr is invisible on Horizon unless a console is
// attached, so the platform layer is expected to provide a strong definition
// that forwards to svcOutputDebugString or the nxlink console. This weak
// default keeps the library self-contained for the host-side link test.
__attribute__((weak)) void DarkSwitchLog(const char* text) {
    fputs(text, stderr);
    fflush(stderr);
}

// telem-70: unbuffered variant for diagnostics that must survive an abrupt exit.
// The Horizon sink buffers DarkSwitchLog lines in a RAM ring that is only
// flushed once a second, so a run that dies within that second loses exactly the
// lines that explain why. The Horizon layer routes this one straight to
// darkness.raw; everywhere else it falls back to the ordinary sink.
__attribute__((weak)) void DarkSwitchRawLog(const char* text) {
    DarkSwitchLog(text);
}

[[noreturn]] void PPCRecompFailure(const PPCContext& ctx, uint32_t address, const char* reason) {
    char buffer[1024];
    int used = snprintf(buffer, sizeof(buffer),
                        "[UNSUPPORTED] guest=0x%08X: %s (called from 0x%08X)\n",
                        address, reason, ctx.lastFunction);

    // Only registers that exist under every ppc_config.h variant are dumped.
    // The generator is free to keep r0/r2/r11/r12/r14-r31 in C++ locals.
    if (used > 0 && static_cast<size_t>(used) < sizeof(buffer)) {
        used += snprintf(buffer + used, sizeof(buffer) - static_cast<size_t>(used),
                         "  r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X\n"
                         "  r8=%08X r9=%08X r10=%08X r13=%08X lr=%08X\n",
                         ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                         ctx.r8.u32, ctx.r9.u32, ctx.r10.u32, ctx.r13.u32,
                         static_cast<uint32_t>(ctx.lr));
    }
    DarkSwitchLog(buffer);
    abort();
}

uint64_t PPCQueryTimebase() {
    static const DarkRecomp::Native::TimebaseScale<kXenonTimebaseFrequency> scale(kHostTicksPerSecond);
    return scale(hostTicks());
}

// Console settings. The Horizon layer overrides both with the system language
// and the device time zone; the plain AArch64 library reports English/UTC so a
// link test needs no platform services.
namespace DarkRecomp::Platform {

__attribute__((weak)) uint32_t hostSystemLanguage() {
    return 1; // XCONFIG English
}

__attribute__((weak)) int32_t hostUtcOffsetMinutes() {
    return 0; // UTC
}

// No-op default; the Horizon layer paces the frame loop. See guestFramePresent
// in guest_kernel.h.
__attribute__((weak)) void guestFramePresent() {
}

} // namespace DarkRecomp::Platform
