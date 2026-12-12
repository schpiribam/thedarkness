// Batch H: the Vd display / GPU-register surface.
//
// Ported from runtime/native/kernel.cpp. That runtime is headless: it has no
// Xbox GPU, so every Vd entry point except the two below is a successful
// no-op, and VdSwap does not touch a single register. Mirroring that exactly is
// what lets the title walk through graphics initialisation, create its device
// and reach its frame loop; the frames themselves are written into the guest's
// own command buffers, which nothing consumes yet.
//
// A real renderer (decode the Xbox command ring, emulate EDRAM and the scaler,
// present through libnx/deko3d) is a separate, much larger effort. Until then
// VdSwap stays side-effect-free, exactly like the reference, so the port never
// claims to have drawn something it did not.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "host_file.h"
#include "xex_header.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::guestFramePresent;
using DarkRecomp::Platform::guestSpawnDetachedCall;
using DarkRecomp::Platform::HostFile;
using DarkRecomp::Platform::hostFileClose;
using DarkRecomp::Platform::hostFileOpen;
using DarkRecomp::Platform::hostFileWrite;
using DarkRecomp::Platform::loadBe32;
using DarkRecomp::Platform::storeBe32;

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

// telem-70: unbuffered channel (darkness.raw on Horizon). The ordinary sink is a
// RAM ring flushed once a second, so the WMV markers that matter here would be
// lost whenever the run ends right after the movie starts. Every [Wmv] line goes
// through this instead: the volume is bounded (one ctor dump, a handful of pumps).
void DarkSwitchRawLog(const char* text);

// telem-73: resume the player's worker threads from the pump before the
// detached start driver runs its first (blocking) stop/seek step.
void __imp__NtResumeThread(PPCContext& ctx, uint8_t* base);

namespace {

// VdGetCurrentDisplayGamma reports the Xbox HDTV transfer function: gamma
// stored as an integer type, then the exponent. Both outputs are consumed by
// the D3D helpers, so neither may be skipped.
constexpr uint32_t kGammaType = 2;
constexpr uint32_t kGammaValue = 0x400E38E4u; // bits of 2.22222233f

uint32_t gSwapCount = 0;

// ---- D3D command-ring diagnostics -----------------------------------------
//
// The main thread was observed spinning inside the guest's D3D command emitter
// (sub_8285xxxx) and never reaching VdSwap after the intro. These counters,
// installed as strong overrides of the generated leaves, separate the three
// ways that loop can fail to advance:
//   reserve  -- ReserveCommandSpace (sub_8285C358) calls and how many returned
//               null (write cursor past the ring end with no growth)
//   flush    -- the ring-full flush/kick path (sub_8285D468)
//   kick     -- the fence publish (sub_8285CF30), which writes the completion
//               token at device+11816 that a GPU would advance
// With no GPU nothing consumes the ring, so a frozen swap count alongside a
// rising flush/kick count is exactly the missing-completion handshake.
uint32_t gReserveCalls = 0;
uint32_t gReserveFull = 0;
uint32_t gFlushCalls = 0;
uint32_t gKickCalls = 0;
uint32_t gKickFenceBefore = 0; // device+11816 seen at the first kick
uint32_t gKickFenceAfter = 0;  // device+11816 seen at the last kick
uint32_t gGpuIdentifierAddress = 0; // VdSetSystemCommandBufferGpuIdentifierAddress
uint32_t gRingWriteBackArg = 0;     // VdEnableRingBufferRPtrWriteBack
uint32_t gRingWriteBackArgCount = 0;

// In-flight markers. An import body never runs PPC_TRACE_ENTRY, so a thread
// wedged inside one keeps the last *generated* function in its trace, which is
// misleading (it looks like a compiled loop). These flags say which import the
// caller is actually inside. Diagnostic only; a race between threads is benign.
volatile uint32_t gInReserve = 0;
volatile uint32_t gInVdSwap = 0;

// The first few distinct frame-loop call sites. A plain static, not
// thread_local: the guest threads' TLS is not reachable from the recompiled
// code on this target (reading a thread_local there faults at its TLS offset),
// and this is only a diagnostic, so a race between guest threads is harmless.
uint32_t gSwapCallers[8] = {};
unsigned gSwapCallersCount = 0;

// telem-79: read-only video/handshake probes. gGuestBase/gWmvPlayer are
// captured at WMV player construction; the kick override below samples the
// fence, the GPU identifier slot and the RPtr write-back slot after the call.
// These live up here because that override is defined before the WMV block
// further down the file, and the guest behaviour is untouched by all of them.
uint8_t* gGuestBase = nullptr;
uint32_t gWmvPlayer = 0;
uint32_t gKickFenceLow = 0;
uint32_t gKickFenceHigh = 0;
uint32_t gGpuIdLow = 0;
uint32_t gGpuIdHigh = 0;
uint32_t gRingWriteBackValue = 0;

} // namespace

uint32_t DarkRecomp::Platform::guestSwapCount() {
    return gSwapCount;
}

uint32_t DarkRecomp::Platform::guestD3DReserveCalls() {
    return gReserveCalls;
}

uint32_t DarkRecomp::Platform::guestD3DReserveFull() {
    return gReserveFull;
}

uint32_t DarkRecomp::Platform::guestD3DFlushCalls() {
    return gFlushCalls;
}

uint32_t DarkRecomp::Platform::guestD3DKickCalls() {
    return gKickCalls;
}

uint32_t DarkRecomp::Platform::guestD3DKickFenceBefore() {
    return gKickFenceBefore;
}

uint32_t DarkRecomp::Platform::guestD3DKickFenceAfter() {
    return gKickFenceAfter;
}

uint32_t DarkRecomp::Platform::guestGpuIdentifierAddress() {
    return gGpuIdentifierAddress;
}

uint32_t DarkRecomp::Platform::guestRingWriteBackArg() {
    return gRingWriteBackArg;
}

uint32_t DarkRecomp::Platform::guestD3DInReserve() {
    return gInReserve;
}

uint32_t DarkRecomp::Platform::guestInVdSwap() {
    return gInVdSwap;
}

// Strong overrides of the generated leaves that make up the D3D command
// emitter. Each one calls the original through and only counts, so the guest
// behaviour is byte-identical; the counters land in the heartbeat's raw
// channel.
extern "C" {
void __imp__sub_8285C358(PPCContext& ctx, uint8_t* base);
void __imp__sub_8285D468(PPCContext& ctx, uint8_t* base);
void __imp__sub_8285CF30(PPCContext& ctx, uint8_t* base);
}

PPC_FUNC(sub_8285C358) {
    // telem-78: the ring cursor state when the reserve refuses. The guest then
    // treats the returned pointer as usable (telem-77's frame routine stores
    // through r30+4 without checking), so a full ring is not just a stall, it
    // is a corrupted swap packet. The read cursor the GPU would advance lives
    // outside the guest, so this print is the ground truth for the completion
    // stub: +48/+52/+56 are the write cursor, limit and base, +11816 the 64-bit
    // fence the kick publishes.
    const uint32_t device = ctx.r3.u32;
    ++gReserveCalls;
    gInReserve = 1;
    __imp__sub_8285C358(ctx, base);
    gInReserve = 0;
    if (ctx.r3.u32 == 0) {
        ++gReserveFull;
        static uint32_t loggedFull = 0;
        if (loggedFull < 8 && device && guestArenaSpan(device, 0x2E48)) {
            ++loggedFull;
            char line[224];
            std::snprintf(line, sizeof(line),
                          "[Ring] full dev=0x%08X lr=0x%08X w48=0x%08X w52=0x%08X w56=0x%08X "
                          "fence=%08X%08X calls=%u\n",
                          device, uint32_t(ctx.lr), loadBe32(base, device + 48),
                          loadBe32(base, device + 52), loadBe32(base, device + 56),
                          loadBe32(base, device + 11816), loadBe32(base, device + 11820),
                          gReserveCalls);
            DarkSwitchRawLog(line);
        }
    }
}

PPC_FUNC(sub_8285D468) {
    ++gFlushCalls;
    __imp__sub_8285D468(ctx, base);
}

// telem-75: the pool-allocator wrapper. sub_8285C408 fetches its pool from
// [this+16] and calls sub_8285C878 with it; telem-73's host fault was exactly
// there with this == 0, i.e. a null object was passed into this path. Log the
// first few null-pool calls together with the caller LR and the guest trace so
// the origin of the null object is visible, then run the original unchanged.
extern "C" void __imp__sub_8285C408(PPCContext& ctx, uint8_t* base);

PPC_FUNC(sub_8285C408) {
    static uint32_t logged = 0;
    const uint32_t self = ctx.r3.u32;
    if (logged < 16 && self && guestArenaSpan(self, 0x20) && loadBe32(base, self + 16) == 0) {
        ++logged;
        char line[512];
        uint32_t last = 0;
        uint32_t trace[24] = {};
        const uint32_t count = DarkRecomp::Platform::currentGuestTrace(&last, trace, 24);
        int used = std::snprintf(line, sizeof(line),
                                 "[Pool] null pool this=0x%08X vt=0x%08X lr=0x%08X last=0x%08X "
                                 "trace(%u):",
                                 self, loadBe32(base, self), uint32_t(ctx.lr), last, count);
        for (uint32_t i = 0; i < count; ++i) {
            if (used < 0 || size_t(used) >= sizeof(line) - 10)
                break;
            used += std::snprintf(line + used, sizeof(line) - size_t(used), " %08X", trace[i]);
        }
        if (used > 0 && size_t(used) < sizeof(line)) {
            line[used++] = '\n';
            line[used] = '\0';
        }
        DarkSwitchRawLog(line);
        // telem-82: raw first 0x40 bytes of the object, to tell an embedded buffer
        // (vt == 0 by design) from a half-built C++ object whose vtable was missed.
        char dump[208];
        int dn = std::snprintf(dump, sizeof(dump), "[Pool] null obj+0:");
        for (uint32_t w = 0; w < 16 && dn > 0 && size_t(dn) < sizeof(dump) - 12; ++w) {
            if (!guestArenaSpan(self + w * 4, 4))
                break;
            dn += std::snprintf(dump + dn, sizeof(dump) - size_t(dn), " %08X",
                                loadBe32(base, self + w * 4));
        }
        if (dn > 0 && size_t(dn) < sizeof(dump)) {
            dump[dn++] = '\n';
            dump[dn] = '\0';
        }
        DarkSwitchRawLog(dump);
    }
    __imp__sub_8285C408(ctx, base);
}

PPC_FUNC(sub_8285CF30) {
    // telem-79: sample the completion token *after* the kick. telem-78 read it
    // before the call, so both heartbeat fields showed the same pre-kick value
    // and could not tell whether the publish moves the fence at all. The GPU
    // identifier slot and the RPtr write-back slot are read in the same place:
    // a GPU would answer the kick there, and no GPU means they never move.
    const uint32_t device = ctx.r3.u32;
    gGuestBase = base;
    if (gKickCalls == 0 && device && guestArenaSpan(device, 0x2E48))
        gKickFenceBefore = loadBe32(base, device + 11816);
    ++gKickCalls;
    __imp__sub_8285CF30(ctx, base);
    if (device && guestArenaSpan(device, 0x2E48)) {
        gKickFenceLow = loadBe32(base, device + 11816);
        gKickFenceHigh = loadBe32(base, device + 11820);
        gKickFenceAfter = gKickFenceLow;
    }
    if (gGpuIdentifierAddress && guestArenaSpan(gGpuIdentifierAddress, 8)) {
        gGpuIdLow = loadBe32(base, gGpuIdentifierAddress);
        gGpuIdHigh = loadBe32(base, gGpuIdentifierAddress + 4);
    }
    if (gRingWriteBackArg && guestArenaSpan(gRingWriteBackArg, 4))
        gRingWriteBackValue = loadBe32(base, gRingWriteBackArg);
    if (gKickCalls <= 4 || (gKickCalls % 60) == 0) {
        char line[256];
        std::snprintf(line, sizeof(line),
                      "[Kick] n=%u dev=0x%08X w48=0x%08X fence=%08X%08X gpuId=0x%08X "
                      "val=%08X%08X rb=0x%08X val=%08X wmv=0x%08X wait=%08X\n",
                      gKickCalls, device,
                      (device && guestArenaSpan(device, 0x2E48)) ? loadBe32(base, device + 48) : 0,
                      gKickFenceHigh, gKickFenceLow, gGpuIdentifierAddress, gGpuIdHigh, gGpuIdLow,
                      gRingWriteBackArg, gRingWriteBackValue, gWmvPlayer,
                      DarkRecomp::Platform::guestWmvWaitWord());
        DarkSwitchRawLog(line);
    }
}

// ---- Command-stream capture ------------------------------------------------
//
// sub_82867620 is the per-frame present routine: r3 is the D3D device, and it
// emits the frame's draw commands into the primary ring, ending with the swap
// packet. On entry device+48 is the write cursor before this frame, on return
// the cursor just past its last command, so the byte range [start,end) is
// exactly the command stream a GPU would consume. The port has no such consumer
// (VdSwap is a no-op), so this override copies that range to the SD card for the
// first few frames; it is the ground truth for the command decoder that a real
// renderer needs. The guest's own execution is unchanged -- the original leaf
// runs once through __imp__, and only a read-only copy is taken afterwards.
extern "C" void __imp__sub_82867620(PPCContext& ctx, uint8_t* base);

PPC_FUNC(sub_82867620) {
    constexpr uint32_t kMaxCapture = 262144; // 256 KiB is far above one frame
    const uint32_t device = ctx.r3.u32;
    uint32_t start = 0;
    if (device && guestArenaSpan(device, 0x60))
        start = loadBe32(base, device + 48);
    __imp__sub_82867620(ctx, base);
    static uint32_t captured = 0;
    if (captured >= 4 || !device || !guestArenaSpan(device, 0x60))
        return;
    const uint32_t end = loadBe32(base, device + 48);
    const uint32_t bytes = end > start ? end - start : 0;
    if (!bytes || bytes > kMaxCapture || !guestArenaSpan(start, bytes))
        return;

    static uint8_t buffer[kMaxCapture];
    std::memcpy(buffer, base + start, bytes);

    char path[96];
    std::snprintf(path, sizeof(path), "sdmc:/switch/TheDarkness/cmd_frame%u.bin", captured);
    uint32_t status = 0, information = 0, transferred = 0;
    HostFile* file = hostFileOpen(path, 5, true, false, false, &status, &information);
    if (file) {
        hostFileWrite(file, 0, buffer, bytes, &transferred);
        hostFileClose(file);
    }

    // The device record around the ring fields is small and explains the packet
    // targets: +48/+52/+56 cursors, +10896 ring descriptor array, +11816 the
    // 64-bit completion fence the kick publishes. Dumped once, at the first
    // frame, alongside the matching stream.
    if (captured == 0 && guestArenaSpan(device, 0x6000)) {
        static uint8_t deviceImage[0x6000];
        std::memcpy(deviceImage, base + device, sizeof(deviceImage));
        uint32_t devStatus = 0, devInformation = 0, devTransferred = 0;
        HostFile* devFile = hostFileOpen("sdmc:/switch/TheDarkness/cmd_device.bin", 5, true, false,
                                         false, &devStatus, &devInformation);
        if (devFile) {
            hostFileWrite(devFile, 0, deviceImage, sizeof(deviceImage), &devTransferred);
            hostFileClose(devFile);
        }
    }

    char line[160];
    std::snprintf(line, sizeof(line),
                  "[CmdRing] frame=%u device=0x%08X range=0x%08X..0x%08X bytes=%u written=%u "
                  "cur52=0x%08X cur56=0x%08X\n",
                  captured, device, start, end, bytes, transferred, loadBe32(base, device + 52),
                  loadBe32(base, device + 56));
    DarkSwitchLog(line);
    ++captured;
}

// Menu-draw marker. The reference hooks this canvas builder to record the
// distinct call sites that flatten the current screen (the movie backdrop, then
// the menu) onto the frame: in the reference log [DisplayMenu] appears right
// after GUIPrecache finishes, which is exactly the point the menu replaces the
// intro. The port has no renderer, so the reference's menu/movie matrix fit is
// meaningless here; all we keep is the call list, which says whether the guest
// reached the menu path at all.
//
// A plain static, not thread_local: the guest threads' TLS is not reachable from
// the recompiled code on this target, and this is only a diagnostic, so a race
// between guest threads is harmless.
extern "C" void __imp__sub_823471F8(PPCContext& ctx, uint8_t* base);

PPC_FUNC(sub_823471F8) {
    const uint32_t caller = uint32_t(ctx.lr), drawContext = ctx.r3.u32;
    __imp__sub_823471F8(ctx, base);
    static uint32_t seen[24] = {};
    static unsigned count = 0;
    bool known = false;
    for (unsigned i = 0; i < count; ++i)
        if (seen[i] == caller)
            known = true;
    if (!known && count < 24) {
        seen[count++] = caller;
        char line[96];
        std::snprintf(line, sizeof(line), "[DisplayMenu] caller=0x%08X context=0x%08X\n", caller,
                      drawContext);
        DarkSwitchLog(line);
    }
}

PPC_FUNC(__imp__VdCallGraphicsNotificationRoutines) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdEnableDisableClockGating) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdEnableRingBufferRPtrWriteBack) {
    // The GPU write-back target for the ring read pointer. Recorded once: with
    // no GPU the guest's ring can never look drained, so this is the address a
    // completion stub would have to update.
    if (ctx.r3.u32) {
        gRingWriteBackArg = ctx.r3.u32;
        ++gRingWriteBackArgCount;
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdGetCurrentDisplayGamma) {
    if (ctx.r3.u32 && guestArenaSpan(ctx.r3.u32, 4))
        storeBe32(base, ctx.r3.u32, kGammaType);
    if (ctx.r4.u32 && guestArenaSpan(ctx.r4.u32, 4))
        storeBe32(base, ctx.r4.u32, kGammaValue);
    ctx.r3.u64 = 0;
}

// The system command buffer is a fixed kernel-side resource on retail
// hardware; the reference hands back a null pointer and callers only store it.
PPC_FUNC(__imp__VdGetSystemCommandBuffer) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdInitializeRingBuffer) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdInitializeScalerCommandBuffer) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdIsHSIOTrainingSucceeded) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdQueryVideoFlags) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdRetrainEDRAM) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdRetrainEDRAMWorker) {
    ctx.r3.u64 = 0;
}

// Completes one synthetic interrupt: with no Xenon interrupt source on either
// host, the reference invokes the registered routine once so the title worker
// can leave its idle wait. The caller's context is restored afterwards.
PPC_FUNC(__imp__VdSetGraphicsInterruptCallback) {
    const uint32_t callback = ctx.r3.u32;
    const uint32_t callbackContext = ctx.r4.u32;
    if (callback) {
        PPCContext saved = ctx;
        ctx.r3.u64 = 0;
        ctx.r4.u64 = callbackContext;
        PPCSafeIndirect(ctx, base, callback);
        ctx = saved;
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__VdSetSystemCommandBufferGpuIdentifierAddress) {
    // The system command buffer's GPU identifier slot. The GPU writes the
    // last-completed identifier here; the guest uses it as a completion fence.
    if (ctx.r3.u32)
        gGpuIdentifierAddress = ctx.r3.u32;
    ctx.r3.u64 = 0;
}

// Frame flip. The reference runtime has no GPU for the swap to target, so it
// leaves the register file untouched; the port does the same. It does, however,
// hand each flip to the platform layer so the Horizon build can pace the frame
// loop -- the reference is throttled by D3D11 Present, and without an equivalent
// the guest spins unthrottled and starves the host threads.
PPC_FUNC(__imp__VdSwap) {
    ++gSwapCount;
    gInVdSwap = 1;
    if (gSwapCount == 1) {
        DarkSwitchLog("[Video] first VdSwap reached; frames are not presented yet\n");
    } else if ((gSwapCount % 600) == 0) {
        char line[96];
        std::snprintf(line, sizeof(line), "[Video] VdSwap count=%u (frame loop is running)\n",
                      gSwapCount);
        DarkSwitchLog(line);
    }
    // The first few distinct frame-loop call sites: with the swap count frozen
    // at a low number this says which guest function drives the loop, so a stall
    // can be tied to a specific code path instead of guessed at.
    if (gSwapCallersCount < 8) {
        const uint32_t caller = uint32_t(ctx.lr);
        bool known = false;
        for (unsigned i = 0; i < gSwapCallersCount; ++i)
            if (gSwapCallers[i] == caller)
                known = true;
        if (!known) {
            gSwapCallers[gSwapCallersCount++] = caller;
            char line[96];
            std::snprintf(line, sizeof(line), "[Video] VdSwap caller=0x%08X count=%u\n", caller,
                          gSwapCount);
            DarkSwitchLog(line);
        }
    }
    // telem-78: flips come from more than one guest thread once the WMV path
    // runs (telem-77: host tids 5589 and 5643, same guest call site 0x828678D8).
    // The counter survives even if stdio wedges, so the flip that never returns
    // is the last line on the raw channel.
    if (gSwapCount <= 8 || (gSwapCount % 60) == 0) {
        char line[128];
        std::snprintf(line, sizeof(line), "[VdSwap] n=%u lr=0x%08X\n", gSwapCount,
                      uint32_t(ctx.lr));
        DarkSwitchRawLog(line);
    }
    guestFramePresent();
    if (gSwapCount <= 8) {
        char line[96];
        std::snprintf(line, sizeof(line), "[VdSwap] n=%u done\n", gSwapCount);
        DarkSwitchRawLog(line);
    }
    gInVdSwap = 0;
}

// ---- telem-60: WMV intro-player driver trace --------------------------------
//
// The intro movie's four decoder threads (entries 0x828E4398..0x828E4428) are
// created suspended by the WMV player constructor sub_828E4F70 and resumed only
// by the player's start/decode method sub_828E5570 (the teardown method is
// sub_828E5260). All three are reached exclusively through the player's vtable,
// so a static call-site search in the recompiled sources finds only their weak
// wrappers -- nothing that names the driving state machine.
//
// These strong overrides record entry together with ctx.lr, the caller's return
// address, which identifies the driver without the (LZX-compressed) guest image,
// and they dump the vtable the constructor installs so the start slot can be
// read off directly. The NtResumeThread wrapper is traced too, so every guest
// resume attempt and its call site shows up regardless of the import-level cap.
namespace {
uint32_t gWmvCtorCalls = 0;
uint32_t gWmvStartCalls = 0;
uint32_t gWmvStopCalls = 0;
uint32_t gWmvResumeCalls = 0;
uint32_t gWmvPumpCalls = 0;
uint32_t gWmvBodyCalls = 0;
uint32_t gWmvReaderCalls = 0;
bool gWmvStartKicked = false;   // telem-66: the detached-start kick runs once
bool gWmvStartActive = false;   // telem-69: start owns the player, pump is muted
uint32_t gWmvPumpResult = 0;    // last real pump return value (replayed while muted)
uint32_t gWmvPumpSuppressed = 0;

// telem-70: a bit per reached stage, published to the heartbeat so a run whose
// log tail is lost still says how far the movie path got.
constexpr uint32_t kWmvPhaseCtor = 1u << 0;
constexpr uint32_t kWmvPhasePump = 1u << 1;
constexpr uint32_t kWmvPhaseKick = 1u << 2;
constexpr uint32_t kWmvPhaseStartEntered = 1u << 3;
constexpr uint32_t kWmvPhaseReaderEntered = 1u << 4;
constexpr uint32_t kWmvPhaseStartReturned = 1u << 5;
// telem-82: one bit per decoder worker entry trampoline.
constexpr uint32_t kWmvPhaseWorker0 = 1u << 6; // 0x828E4398
constexpr uint32_t kWmvPhaseWorker1 = 1u << 7; // 0x828E43C8
constexpr uint32_t kWmvPhaseWorker2 = 1u << 8; // 0x828E43F8
// telem-83: the telem-82 "decode tick" (0x828E44B0) and "park" (0x828E44F8)
// turned out to be KeWaitForSingleObject wrappers on the player's own events
// (+0x64 and +0x94), so bits 9/10 are retired and re-used. Static disassembly of
// the XEX shows worker0 delivering decoded frames to source->vt+0x48 and the
// reader driving source->vt+0x40/0x44, yet telem-82's log has the .wmv opened
// three times with no read on it at all. These bits say how far the pipeline
// actually gets.
constexpr uint32_t kWmvPhaseReaderBody = 1u << 9;   // 0x828E6908
constexpr uint32_t kWmvPhaseWorker2Body = 1u << 10; // 0x828E63B0
constexpr uint32_t kWmvPhaseSrcPull = 1u << 11;     // src vt+0x3C/0x40/0x44 ran
constexpr uint32_t kWmvPhaseFrameGetter = 1u << 12; // 0x828E2B90/2B40/2B28 nonzero
constexpr uint32_t kWmvPhaseAdvance = 1u << 13;     // 0x82863018 ran
constexpr uint32_t kWmvPhaseCallback = 1u << 14;    // 0x828E4388 ran
constexpr uint32_t kWmvPhaseConsume = 1u << 15;     // 0x8285E0E8 ran
// telem-91: the telem-69 mute replays the first busy result (0x166600E8) on every
// pump call, so the widget never sees the queue drain and the one decoded frame
// stays put. telem-91 bounds the mute, then lets the real pump run; these bits say
// what the real pump observed.
constexpr uint32_t kWmvPhasePumpUnmuted = 1u << 16; // mute limit reached, player released
constexpr uint32_t kWmvPhaseGateNonzero = 1u << 17; // source->2B28(queue+68) != 0
constexpr uint32_t kWmvPhaseDecodePath = 1u << 18;  // pump returned neither E8 nor 0x26
constexpr uint32_t kWmvPhaseRetNotE8 = 1u << 19;    // pump returned something other than E8
uint32_t gWmvPhase = 0;
uint32_t gWmvWorkerCalls[3] = {0, 0, 0};
uint32_t gWmvBody83Calls[4] = {0, 0, 0, 0};
uint32_t gWmvSrcPullCalls = 0;
uint32_t gWmvFrameGetterCalls = 0;
// telem-92: the shared gWmvFrameGetterCalls budget hid the sink loop's queue
// helpers in telem-91 (the pump's get2B28 calls ate the budget first). Each queue
// helper gets its own small budget so one run shows the whole producer/consumer
// path. The queue is EMBEDDED at source+0x8C (its first word is a vtable, not a
// pointer); +48 is the element array, +52 the capacity, +56/+60 the write/read
// cursors and +68 the free-slot counter.
uint32_t gWmvQ28Calls = 0;
uint32_t gWmvQUsedCalls = 0;
uint32_t gWmvQGetCalls = 0;
uint32_t gWmvQProdCalls = 0;
uint32_t gWmvQCommitCalls = 0;
uint32_t gWmvQFreeCalls = 0;
uint32_t gWmvCallbackCalls = 0;
uint32_t gWmvAdvanceCalls = 0;
uint32_t gWmvConsumeCalls = 0;
// telem-93: the sink loop (player vt+144 = sub_828E4C60) is the consumer that
// grants queue credits (2C90) and hands frames to source+0x48, but telem-92 never
// saw it call 2B30/2B90/2C90. Its first gate is [src+48] (source vt+60 out2); a
// null there exits the loop before the queue is touched. These counters bound the
// new sink/source/setter/vtable-entry probes.
uint32_t gWmvSinkCalls = 0;
uint32_t gWmvSrcSetCalls = 0;
uint32_t gWmvVt160Calls = 0;
uint32_t gWmvVt140Calls = 0;
// telem-94: telem-93 proved the consumer reaches the queue and receives a real
// frame element, then froze -- not in guest code but inside our own
// telem-85..89 dump, which wrenched darkness.raw mid-write. The heavy dump is
// retired (budget 0) and the consumer's per-slot call order is traced instead.
constexpr uint32_t kWmvDumpFrames = 0;
uint32_t gWmvStep56 = 0;
uint32_t gWmvStep72 = 0;
uint32_t gWmvStep84 = 0;
uint32_t gWmvStep8 = 0;
uint32_t gWmvAddRefCalls = 0;

// telem-96: the free-priming hunt. telem-95 showed the source queue at
// source+0x8C is built with cap=5 (ring alloc 2DB0 sets +44/+48/+52) but its
// free counter +0x68 is 0 from the first pump, so the pump's gate (2B28) never
// passes, prod2C28 never commits, and the movie ends. The referenced player
// flag word +228 (the "& 6 != 0" end test) is likewise never named. These
// counters bound the probes that (a) name who writes the player status word,
// (b) prove whether any ring geometry/free is ever set at all, and (c) test the
// hypothesis directly by priming +0x68 at the pump's own 2B28 call sites.
uint32_t gWmvFlagCalls = 0;
uint32_t gWmvGeoCalls = 0;
uint32_t gWmvAllocCalls = 0;
uint32_t gWmvRingCtorCalls = 0;
uint32_t gWmvPrimeHits = 0;
// telem-97: bound the producer-exit probe (sink loop sub_828E4C60 logs the ring
// state after each pass so we can see whether it filled src+0x8C this run).
uint32_t gWmvSinkExitCalls = 0;
// telem-98: bound the EOS-setter probe (player vt+96 = sub_828E35D8). After
// telem-69's second start is removed this should never fire in a healthy run.
uint32_t gWmvEosCalls = 0;

void wmvLog(const char* text) { DarkSwitchRawLog(text); }

// telem-92: dump the EMBEDDED source queue (source+0x8C). Its first word is a
// vtable, not a pointer -- telem-91 dereferenced it and printed garbage. +48 is
// the element array, +52 the capacity, +56/+60 the write/read cursors and +68 the
// free-slot counter (2B28 returns it, so 0 == full). Goes to the main log.
// `q` must be the queue address itself (source+0x8C).
void wmvQueueDump(const char* tag, uint32_t q, uint32_t extra) {
    if (!gGuestBase || !q || !guestArenaSpan(q, 0x50))
        return;
    char line[240];
    std::snprintf(line, sizeof(line),
                  "[WmvQ2] %s q=0x%08X base=0x%08X cap=%u wr=%u rd=%u n=%u extra=0x%08X\n", tag, q,
                  loadBe32(gGuestBase, q + 48), loadBe32(gGuestBase, q + 52),
                  loadBe32(gGuestBase, q + 56), loadBe32(gGuestBase, q + 60),
                  loadBe32(gGuestBase, q + 68), extra);
    DarkSwitchLog(line);
}

// telem-93: dump the media source's connection state in one place. The source's
// three downstream/input pointers live at +0x2C/+0x30/+0x34 (setter vt+48), its
// three upstream/output pointers at +0x38/+0x3C/+0x40 (setter vt+52), and three
// embedded queues at +0x44/+0x8C/+0xD4. The player's sink loop gates on
// [source+0x30] (vt+60 out2); a null there is the suspected reason the consumer
// never runs and never grants the producer any queue credits.
void wmvSourceDump(const char* tag, uint32_t src) {
    if (!gGuestBase || !src || !guestArenaSpan(src, 0x100))
        return;
    char line[256];
    std::snprintf(line, sizeof(line),
                  "[WmvSrc] %s src=0x%08X vt=0x%08X p2C=0x%08X p30=0x%08X p34=0x%08X p38=0x%08X "
                  "p3C=0x%08X p40=0x%08X\n",
                  tag, src, loadBe32(gGuestBase, src), loadBe32(gGuestBase, src + 0x2C),
                  loadBe32(gGuestBase, src + 0x30), loadBe32(gGuestBase, src + 0x34),
                  loadBe32(gGuestBase, src + 0x38), loadBe32(gGuestBase, src + 0x3C),
                  loadBe32(gGuestBase, src + 0x40));
    DarkSwitchLog(line);
    const uint32_t queues[3] = {src + 0x44, src + 0x8C, src + 0xD4};
    const char* names[3] = {"q44", "q8C", "qD4"};
    for (int i = 0; i < 3; ++i) {
        const uint32_t q = queues[i];
        if (!guestArenaSpan(q, 0x50))
            continue;
        std::snprintf(line, sizeof(line),
                      "[WmvSrc] %s %s q=0x%08X vt=0x%08X base=0x%08X cap=%u wr=%u rd=%u n=%u c64=%u\n",
                      tag, names[i], q, loadBe32(gGuestBase, q), loadBe32(gGuestBase, q + 48),
                      loadBe32(gGuestBase, q + 52), loadBe32(gGuestBase, q + 56),
                      loadBe32(gGuestBase, q + 60), loadBe32(gGuestBase, q + 68),
                      loadBe32(gGuestBase, q + 64));
        DarkSwitchLog(line);
    }
}
} // namespace

namespace DarkRecomp::Platform {
// telem-69: heartbeat visibility for the start driver. While the detached start
// loop owns the player the per-frame pump is muted, so `wa=1` in the heartbeat
// is what tells a single run whether the driver stays alive or exits.
uint32_t guestWmvStartActive() { return gWmvStartActive ? 1u : 0u; }

// telem-70: phase bits that survive even a one-second log flush loss:
//   bit0 ctor, bit1 pump, bit2 kick issued, bit3 start body entered,
//   bit4 reader worker entered, bit5 start body returned.
uint32_t guestWmvPhase() { return gWmvPhase; }

uint32_t guestWmvAddRefCalls() { return gWmvAddRefCalls; }

// telem-79: the player's wait word and the post-kick handshake. All five are
// read-only samples; none of them changes guest behaviour.
uint32_t guestWmvPlayerAddress() { return gWmvPlayer; }
uint32_t guestWmvWaitWord() {
    // telem-80: +0x64 is the KEVENT *header* (constant 0x01000000 for a
    // notification event); the state a waiter tests is the next word. telem-79
    // read the header and therefore reported a "wait word" that never moves.
    if (!gGuestBase || !gWmvPlayer || !guestArenaSpan(gWmvPlayer + 0x64, 8))
        return 0xFFFFFFFFu;
    return loadBe32(gGuestBase, gWmvPlayer + 0x68);
}

// telem-80: the player owns a block of embedded KEVENTs, 16 bytes each, starting
// at +0x54 (header, state, flink, blink). The decoder waits on the one at +0x64,
// but the peers' events at +0x94/+0xA4/+0xB4 are already signaled, so a single
// state word is ambiguous. One bit per record shows which side of the handshake
// has moved and which never fires.
uint32_t guestWmvEventAddress(uint32_t index) {
    if (!gWmvPlayer || index >= 8)
        return 0;
    return gWmvPlayer + 0x54 + index * 0x10;
}

uint32_t guestWmvEventMask() {
    if (!gGuestBase || !gWmvPlayer || !guestArenaSpan(gWmvPlayer + 0x54, 0x80))
        return 0;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        if (loadBe32(gGuestBase, gWmvPlayer + 0x54 + i * 0x10 + 4))
            mask |= 1u << i;
    }
    return mask;
}
uint32_t guestKickFenceLow() { return gKickFenceLow; }
uint32_t guestGpuIdValue() { return gGpuIdLow; }
uint32_t guestRingWriteBackValue() { return gRingWriteBackValue; }
} // namespace DarkRecomp::Platform

extern "C" void __imp__sub_828E4F70(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4F70) {
    const uint32_t self = ctx.r3.u32;
    const uint32_t config = ctx.r4.u32;
    const uint32_t caller = uint32_t(ctx.lr);
    const uint32_t n = ++gWmvCtorCalls;
    gWmvPhase |= kWmvPhaseCtor;
    char line[128];
    std::snprintf(line, sizeof(line), "[Wmv] ctor #%u this=0x%08X cfg=0x%08X lr=0x%08X\n", n, self,
                  config, caller);
    wmvLog(line);
    __imp__sub_828E4F70(ctx, base);
    // The vtable is installed by the base constructor, so it is present both
    // before and after this body runs. Dump the first 24 slots once: the start
    // method (sub_828E5570) and teardown (sub_828E5260) can then be matched to
    // the exact slot offsets the driver reads.
    if (n <= 2 && self && guestArenaSpan(self, 4)) {
        const uint32_t vtable = loadBe32(base, self);
        std::snprintf(line, sizeof(line), "[Wmv] vtable=0x%08X\n", vtable);
        wmvLog(line);
        for (uint32_t off = 0; off < 320; off += 4) {
            if (!guestArenaSpan(vtable + off, 4))
                break;
            std::snprintf(line, sizeof(line), "[Wmv] vt+%u=0x%08X\n", off,
                          loadBe32(base, vtable + off));
            wmvLog(line);
        }
    }
    // telem-79: the object body, not the vtable. The player parks on +0x64 once
    // the movie starts; dumping the first 0x100 bytes at construction shows what
    // that word is before the worker threads touch it, and the heartbeat then
    // shows what it becomes.
    if (self && guestArenaSpan(self, 0x100)) {
        gGuestBase = base;
        gWmvPlayer = self;
        if (n == 1) {
            for (uint32_t off = 0; off < 0x100; off += 32) {
                char dump[200];
                int used = std::snprintf(dump, sizeof(dump), "[Wmv] obj+%u:", off);
                for (uint32_t k = 0; k < 8; ++k) {
                    if (used < 0 || size_t(used) >= sizeof(dump) - 10)
                        break;
                    used += std::snprintf(dump + used, sizeof(dump) - size_t(used), " %08X",
                                          loadBe32(base, self + off + k * 4));
                }
                if (used > 0 && size_t(used) < sizeof(dump)) {
                    dump[used++] = '\n';
                    dump[used] = '\0';
                }
                wmvLog(dump);
            }
        }
    }
}

extern "C" void __imp__sub_828E5570(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E5570) {
    gWmvPhase |= kWmvPhaseStartEntered;
    if (++gWmvStartCalls <= 16) {
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] start #%u this=0x%08X arg=0x%08X lr=0x%08X\n",
                      gWmvStartCalls, ctx.r3.u32, ctx.r4.u32, uint32_t(ctx.lr));
        wmvLog(line);
    }
    __imp__sub_828E5570(ctx, base);
    // telem-69: the detached kick enters through this wrapper, so its return is
    // the exact moment the driver stops owning the player and the pump may run
    // again. Log it: a missing line means start is still blocked somewhere.
    if (gWmvStartActive) {
        gWmvStartActive = false;
        gWmvPhase |= kWmvPhaseStartReturned;
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] start returned r3=0x%08X\n", ctx.r3.u32);
        wmvLog(line);
    }
}

extern "C" void __imp__sub_828E5260(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E5260) {
    if (++gWmvStopCalls <= 16) {
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] stop #%u this=0x%08X lr=0x%08X\n", gWmvStopCalls,
                      ctx.r3.u32, uint32_t(ctx.lr));
        wmvLog(line);
    }
    __imp__sub_828E5260(ctx, base);
}

// The guest-side NtResumeThread wrapper. Logging here (rather than only at the
// import) captures the call site, so an unexpected resume path is visible too.
extern "C" void __imp__sub_828AB9C8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828AB9C8) {
    if (gWmvResumeCalls < 64) {
        ++gWmvResumeCalls;
        char line[112];
        std::snprintf(line, sizeof(line), "[Wmv] resume handle=0x%08X lr=0x%08X\n", ctx.r3.u32,
                      uint32_t(ctx.lr));
        wmvLog(line);
    }
    __imp__sub_828AB9C8(ctx, base);
}

// telem-64: the guest never reaches [Wmv] start (vt+84 = sub_828E5570), which is
// the only non-teardown path that resumes the 4th decode worker (object+276);
// consequently the .wmv file is opened but never read and no frame is produced.
// The decode loop actually reached is the pump (vt+76 = sub_828E5758), which
// resumes only workers object+264/+268. Logging the pump and the two small
// helpers that resume object+272 captures the driver's call site, so the missing
// start can be tied to a specific path instead of guessed at.
//
// telem-65: the movie widget, not start, drives the intro. Its Open (sub_8279CA98)
// creates the player (sub_828D5BF8 -> sub_828D5728 -> vt+36 ctor) and sets the
// playing flag, then its per-frame update (sub_8279C740) calls process
// (sub_8279C390), which resends the frame descriptor to the player through
// vt+72 -> vt+76 pump. The pump resumes object+264/+268 and sub_828E4300 resumes
// object+272, but nothing in the widget path ever resumes object+276 -- the one
// worker start alone resumes. The .wmv file is therefore opened but never read:
// the reader worker stays suspended and no frame is produced. telem-65 forced
// that single resume through the guest NtResumeThread wrapper and it made no
// difference (0 reads, no frame), so the reader is not the only missing piece:
// the player state that only the full start loop sets up is missing too.
//
// telem-66: run start (sub_828E5570) itself, once, on its own host thread, as
// soon as the pump shows the player is being driven (the factory has already
// wired the source at that point). start resumes object+264/+268/+276 and runs
// the clock/seek steps (vt+20, vt+180..192) the pump never calls. The pump and
// the source vtable are dumped so a single run shows both what the widget wired
// and whether the reader now advances.
//
// telem-68: the telem-66 detached kick raced the widget's own pump on the same
// player, and the telem-67 dump showed why that race was the only failure: the
// gating flags that decide how long start runs (player+252/+256/+260, the getters
// of +220/+224/+228) are ALL zero at the first pump, so start's decode loop test
// (+220 & 2) is false and start would run exactly one pass and return. start is
// therefore not a livelock by itself -- it is a one-shot kick that resumes the
// three decode workers (+264/+268/+276, the last being the never-started .wmv
// reader) and runs the clock/seek steps (vt+20, vt+180..192) the pump omits.
//
// telem-69: telem-68 ran start synchronously on the widget thread and the run
// proved that it never returns: after the first pump there was no pump #2 and no
// "kick done", the widget thread stayed parked inside start, and the reader was
// never resumed. start is a blocking driver loop, not a one-shot call. Run it on
// its own host thread (as telem-66) but mute the pump while it owns the player:
// only one path then touches the player, which removes the telem-66 race without
// freezing the widget. `start returned` and `wa` in the heartbeat tell whether
// the driver exits or stays blocked.
extern "C" void __imp__sub_828E5758(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E5758) {
    // telem-91: bound the mute. The telem-69 replay starved the frame hand-off:
    // the widget re-sends its frame descriptor every frame through this pump, the
    // muted pump answered 0x166600E8 (busy) forever, so the output queue never
    // drained and the single frame the reader produced stayed inside it. Keep the
    // short mute window in which start's prologue resumes the reader, then hand the
    // player back to the real pump so the widget can drain the queue.
    constexpr uint32_t kWmvPumpMuteLimit = 6;
    if (gWmvStartActive) {
        if (gWmvPumpSuppressed < kWmvPumpMuteLimit) {
            ++gWmvPumpSuppressed;
            char line[96];
            std::snprintf(line, sizeof(line), "[Wmv] pump muted #%u\n", gWmvPumpSuppressed);
            wmvLog(line);
            ctx.r3.u64 = gWmvPumpResult;
            return;
        }
        // Mute window over: release the player and let the real pump run. start may
        // still be detached, but the pump and its workers are the intended driver;
        // the telem-69 race is accepted here because the telem-90 run proved the
        // muted pump never lets a frame out.
        gWmvStartActive = false;
        gWmvPhase |= kWmvPhasePumpUnmuted;
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] pump unmuted after %u mutes (start detached)\n",
                      gWmvPumpSuppressed);
        wmvLog(line);
    }
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    const uint32_t callNo = ++gWmvPumpCalls;
    gWmvPhase |= kWmvPhasePump;
    const bool verbose = callNo <= 8;
    if (verbose) {
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] pump #%u this=0x%08X arg=0x%08X lr=0x%08X\n",
                      callNo, self, arg, uint32_t(ctx.lr));
        wmvLog(line);
    }
    if (callNo == 1 && self && guestArenaSpan(self, 288)) {
        char line[192];
        const uint32_t src = loadBe32(base, self + 44);
        const uint32_t w264 = loadBe32(base, self + 264);
        const uint32_t w268 = loadBe32(base, self + 268);
        const uint32_t w272 = loadBe32(base, self + 272);
        const uint32_t w276 = loadBe32(base, self + 276);
        std::snprintf(line, sizeof(line),
                      "[Wmv] telem-68 state src=0x%08X w264=0x%08X w268=0x%08X w272=0x%08X "
                      "w276=0x%08X\n",
                      src, w264, w268, w272, w276);
        wmvLog(line);
        if (src && guestArenaSpan(src, 4)) {
            const uint32_t sourceVtable = loadBe32(base, src);
            std::snprintf(line, sizeof(line), "[Wmv] source vtable=0x%08X\n", sourceVtable);
            wmvLog(line);
            for (uint32_t off = 0; off < 120; off += 4) {
                if (!guestArenaSpan(sourceVtable + off, 4))
                    break;
                std::snprintf(line, sizeof(line), "[Wmv] src vt+%u=0x%08X\n", off,
                              loadBe32(base, sourceVtable + off));
                wmvLog(line);
            }
        }
    }
    // telem-68: the pump's advance branch only runs while player+216 (state) is 1
    // or 7. Dump the gating flag block for the first 8 calls, so the values that
    // keep the decoder parked are visible directly.
    if (callNo <= 8 && self && guestArenaSpan(self, 288)) {
        char line[240];
        std::snprintf(line, sizeof(line),
                      "[Wmv] state #%u +212=%u +216=%u +220=%u +224=%u +228=%u +240=%u "
                      "+244=%u +248=%u +252=%u +256=%u +260=%u\n",
                      callNo, loadBe32(base, self + 212), loadBe32(base, self + 216),
                      loadBe32(base, self + 220), loadBe32(base, self + 224),
                      loadBe32(base, self + 228), loadBe32(base, self + 240),
                      loadBe32(base, self + 244), loadBe32(base, self + 248),
                      loadBe32(base, self + 252), loadBe32(base, self + 256),
                      loadBe32(base, self + 260));
        wmvLog(line);
    }
    // telem-93: dump the media source's pointer/queue block on the first calls, so
    // the sink loop's [source+0x30] gate and the three embedded queues are visible
    // without needing the sink loop to log anything itself.
    if (callNo <= 8 && self && guestArenaSpan(self, 288)) {
        char tag[16];
        std::snprintf(tag, sizeof(tag), "pump%u", callNo);
        wmvSourceDump(tag, loadBe32(base, self + 44));
    }
    __imp__sub_828E5758(ctx, base);
    const PPCContext retCtx = ctx;
    gWmvPumpResult = ctx.r3.u32;
    if (verbose) {
        char line[112];
        std::snprintf(line, sizeof(line), "[Wmv] pump ret r3=0x%08X\n", ctx.r3.u32);
        wmvLog(line);
    }

    // telem-91/92: queue visibility on the *main* log. The queue is EMBEDDED at
    // source+0x8C -- telem-91 dereferenced it as a pointer and printed garbage. The
    // pump's gate is source->2B28 = [q+68] (free slots; 0 == full). The sink loop
    // drains while 2B30 (used = [q+52]-[q+68]) exceeds player+248, so log that
    // threshold too. One compact line per real pump call.
    if (callNo <= 32 && self && guestArenaSpan(self, 288)) {
        const uint32_t src = loadBe32(base, self + 44);
        const uint32_t q = (src && guestArenaSpan(src, 0x90)) ? src + 0x8C : 0;
        const bool qok = q != 0 && guestArenaSpan(q, 0x50);
        const uint32_t gate = qok ? loadBe32(base, q + 68) : 0;
        if (gate)
            gWmvPhase |= kWmvPhaseGateNonzero;
        if (ctx.r3.u32 != 0x166600E8u)
            gWmvPhase |= kWmvPhaseRetNotE8;
        if (ctx.r3.u32 != 0x166600E8u && ctx.r3.u32 != 0x16660026u)
            gWmvPhase |= kWmvPhaseDecodePath;
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[WmvQ] #%u ret=0x%08X src=0x%08X q=0x%08X cap=%u wr=%u rd=%u n=%u thr=%u "
                      "+216=%u +220=%u +228=%u +240=%u\n",
                      callNo, ctx.r3.u32, src, q, qok ? loadBe32(base, q + 52) : 0,
                      qok ? loadBe32(base, q + 56) : 0, qok ? loadBe32(base, q + 60) : 0, gate,
                      loadBe32(base, self + 248), loadBe32(base, self + 216),
                      loadBe32(base, self + 220), loadBe32(base, self + 228),
                      loadBe32(base, self + 240));
        DarkSwitchLog(line);
    }

    // telem-69: one-shot detached start. telem-98 keeps only its pre-resume of
    // the three decode workers and drops the detached start itself (see below);
    // the pump is no longer muted, because no detached driver owns the player.
    if (callNo == 1 && !gWmvStartKicked && self && guestArenaSpan(self, 288)) {
        gWmvStartKicked = true;
        gWmvPhase |= kWmvPhaseKick;
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[Wmv] kick pre this=0x%08X arg=0x%08X +216=%u +220=%u +224=%u +228=%u "
                      "+252=%u +256=%u +260=%u\n",
                      self, arg, loadBe32(base, self + 216), loadBe32(base, self + 220),
                      loadBe32(base, self + 224), loadBe32(base, self + 228),
                      loadBe32(base, self + 252), loadBe32(base, self + 256),
                      loadBe32(base, self + 260));
        wmvLog(line);
        // telem-73: start's very first call (vt+160 = sub_828E4050) waits on
        // the three worker ack events at player+148/+164/+180 before it gets to
        // its own NtResumeThread(+264/+268/+276). The pump has already resumed
        // the two decoders (they sit in the KeSetEvent(+148/+164) wrappers), so
        // only the .wmv reader (+276) is asleep and its +180 ack never arrives:
        // the driver parks there for ever. Resume the three workers here, the
        // way start would a few instructions later, so the ack can be signalled.
        const uint32_t workerOffsets[3] = {264u, 268u, 276u};
        for (uint32_t off : workerOffsets) {
            const uint32_t handle = loadBe32(base, self + off);
            if (!handle)
                continue;
            PPCContext resumeCtx = ctx;
            resumeCtx.r3.u64 = handle;
            resumeCtx.r4.u64 = 0;
            __imp__NtResumeThread(resumeCtx, base);
            std::snprintf(line, sizeof(line), "[Wmv] pre-resume +%u handle=0x%08X -> 0x%08X\n",
                          off, handle, resumeCtx.r3.u32);
            wmvLog(line);
        }
        // telem-98: the detached start is REMOVED. telem-97's last run pinned the
        // movie's death on this very kick: the pump's own first call already ran
        // start (player vt+160 = sub_828E4050) with the player at +212=1/+216=1
        // (the good path), then advanced +212 to 2 and +216 to 3. The kick's
        // sub_828E5570 -> vt+160 was therefore a *second* start; it read +212=2,
        // took the EOS branch (loc_828E409C -> player vt+96 = sub_828E35D8 ->
        // [+228] |= 2) and ended the movie. The pump's next call then returned
        // END 0x16660026 instead of BUSY, and the producer (sink loop,
        // player vt+144) aborted on the [+228]&6 gate before it could fill
        // src+0x8C ([WmvProd] used=0, no prod2C90). The kick was only ever added
        // (telem-65/66) to resume the .wmv reader (+276); the pre-resume loop
        // above already does that directly, so drop the harmful extra start.
        std::snprintf(line, sizeof(line), "[Wmv] kick pre-resume only (no detached start)\n");
        wmvLog(line);
    }
    ctx = retCtx;
}

extern "C" void __imp__sub_828E4300(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4300) {
    if (gWmvBodyCalls < 8) {
        ++gWmvBodyCalls;
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] body4300 this=0x%08X lr=0x%08X\n", ctx.r3.u32,
                      uint32_t(ctx.lr));
        wmvLog(line);
    }
    __imp__sub_828E4300(ctx, base);
}

extern "C" void __imp__sub_828E4250(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4250) {
    if (gWmvBodyCalls < 16) {
        ++gWmvBodyCalls;
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] body4250 this=0x%08X lr=0x%08X\n", ctx.r3.u32,
                      uint32_t(ctx.lr));
        wmvLog(line);
    }
    __imp__sub_828E4250(ctx, base);
}

// telem-69: the .wmv reader worker (player+276, entry 0x828E4428). start is the
// only path that resumes it, so an entry line proves the driver got past its
// blocking prologue; no line means start is still parked before the resume.
extern "C" void __imp__sub_828E4428(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4428) {
    gWmvPhase |= kWmvPhaseReaderEntered;
    if (gWmvReaderCalls < 8) {
        ++gWmvReaderCalls;
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] reader entry #%u this=0x%08X lr=0x%08X\n",
                      gWmvReaderCalls, ctx.r3.u32, uint32_t(ctx.lr));
        wmvLog(line);
    }
    __imp__sub_828E4428(ctx, base);
}

// telem-82: the four guest decoder threads are created suspended by the player
// ctor (entries 0x828E4398..0x828E4428) and resumed only by start. These probe
// the entry trampolines with the caller LR and raise one phase bit (6..8).
namespace {
void wmvWorkerProbe(uint32_t index, uint32_t bit, PPCContext& ctx) {
    gWmvPhase |= bit;
    if (gWmvWorkerCalls[index] < 4) {
        ++gWmvWorkerCalls[index];
        char line[128];
        std::snprintf(line, sizeof(line), "[Wmv] worker%u entry #%u this=0x%08X lr=0x%08X\n", index,
                      gWmvWorkerCalls[index], ctx.r3.u32, uint32_t(ctx.lr));
        wmvLog(line);
    }
}
} // namespace

extern "C" void __imp__sub_828E4398(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4398) {
    wmvWorkerProbe(0, kWmvPhaseWorker0, ctx);
    __imp__sub_828E4398(ctx, base);
}

extern "C" void __imp__sub_828E43C8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E43C8) {
    wmvWorkerProbe(1, kWmvPhaseWorker1, ctx);
    __imp__sub_828E43C8(ctx, base);
}

extern "C" void __imp__sub_828E43F8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E43F8) {
    wmvWorkerProbe(2, kWmvPhaseWorker2, ctx);
    __imp__sub_828E43F8(ctx, base);
}

// ---- telem-83: where does the media pipeline stop? -------------------------
//
// telem-82 proved all four decoder threads run and the player's event block
// handshakes, yet the intro movie (Content/Videos/Wmv/logo_topcow.wmv, 6 277 494
// B) is opened three times and *never read*: not one [File] read touches it. So
// the block is between "source opened" and "source pulls a byte". These probes
// are read-only and call the original through; each raises a phase bit so a lost
// log tail still says which stage ran.
namespace {
void wmvProbeLine(const char* tag, uint32_t a, uint32_t b, uint32_t c, uint32_t lr) {
    char line[160];
    std::snprintf(line, sizeof(line), "[Wmv83] %s a=0x%08X b=0x%08X c=0x%08X lr=0x%08X\n", tag, a,
                  b, c, lr);
    wmvLog(line);
}

void wmvBodyProbe(uint32_t index, uint32_t bit, PPCContext& ctx) {
    gWmvPhase |= bit;
    if (gWmvBody83Calls[index] < 2) {
        ++gWmvBody83Calls[index];
        wmvProbeLine("body", index, ctx.r3.u32, 0, uint32_t(ctx.lr));
    }
}

// telem-94: the consumer's per-slot callees, in call order. Each override logs
// only when the caller is the sink loop sub_828E4C60 (lr in its address range)
// and only up to a small budget, on the MAIN log -- the raw channel is what
// wedged in telem-93. The last step logged before a stall names the callee the
// consumer is stuck in.
bool wmvSinkCaller(uint32_t lr) {
    return lr >= 0x828E4C60u && lr < 0x828E5000u;
}

void wmvSinkStep(const char* tag, uint32_t a, uint32_t b, uint32_t lr, uint32_t* budget) {
    if (!wmvSinkCaller(lr) || *budget >= 12)
        return;
    ++*budget;
    char line[160];
    std::snprintf(line, sizeof(line), "[WmvStep] %s a=0x%08X b=0x%08X lr=0x%08X\n", tag, a, b, lr);
    DarkSwitchLog(line);
}
} // namespace

// The reader loop (vtable+0x98) and the worker2 loop (vtable+0x94): no probe has
// entered the bodies themselves, only the entry trampolines.
extern "C" void __imp__sub_828E6908(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E6908) {
    wmvBodyProbe(3, kWmvPhaseReaderBody, ctx);
    __imp__sub_828E6908(ctx, base);
}

extern "C" void __imp__sub_828E63B0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E63B0) {
    wmvBodyProbe(2, kWmvPhaseWorker2Body, ctx);
    __imp__sub_828E63B0(ctx, base);
}

// Media-source pulls. worker0 pulls its input via src vt+0x3C and its output via
// +0x44; the reader drives +0x40/+0x44. If none of these ever runs, the pipeline
// never asks the source for data and the missing read is upstream of them.
extern "C" void __imp__sub_828DAB38(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DAB38) {
    gWmvPhase |= kWmvPhaseSrcPull;
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    __imp__sub_828DAB38(ctx, base);
    if (gWmvSrcPullCalls < 8) {
        ++gWmvSrcPullCalls;
        wmvProbeLine("srcPull3C", self, arg, ctx.r3.u32, uint32_t(ctx.lr));
    }
}

extern "C" void __imp__sub_828DABF0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DABF0) {
    gWmvPhase |= kWmvPhaseSrcPull;
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    __imp__sub_828DABF0(ctx, base);
    if (gWmvSrcPullCalls < 8) {
        ++gWmvSrcPullCalls;
        wmvProbeLine("srcPull40", self, arg, ctx.r3.u32, uint32_t(ctx.lr));
    }
}

extern "C" void __imp__sub_828DACA8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DACA8) {
    gWmvPhase |= kWmvPhaseSrcPull;
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    __imp__sub_828DACA8(ctx, base);
    if (gWmvSrcPullCalls < 8) {
        ++gWmvSrcPullCalls;
        wmvProbeLine("srcPull44", self, arg, ctx.r3.u32, uint32_t(ctx.lr));
    }
}

// Decode payload helpers. worker0: 0x828E2B30 returns a size compared against
// player+0xF4 and 0x828E2B90 returns the decoded frame element; the reader uses
// the +0x38/+0x40 siblings 0x828E2B28/0x828E2B40. A nonzero element here means
// the decoder really produced a frame.
extern "C" void __imp__sub_828E2B30(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2B30) {
    const uint32_t self = ctx.r3.u32;
    __imp__sub_828E2B30(ctx, base);
    // telem-92: 2B30 = used count ([q+52]-[q+68]). The sink loop drains while this
    // exceeds player+248, so log the queue next to the count with its own budget.
    if (gWmvQUsedCalls < 16) {
        ++gWmvQUsedCalls;
        wmvProbeLine("used2B30", self, ctx.r3.u32, 0, uint32_t(ctx.lr));
        wmvQueueDump("used2B30", self, ctx.r3.u32);
    }
}

extern "C" void __imp__sub_828E2B90(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2B90) {
    const uint32_t self = ctx.r3.u32;
    __imp__sub_828E2B90(ctx, base);
    const uint32_t frame = ctx.r3.u32;
    if (frame)
        gWmvPhase |= kWmvPhaseFrameGetter;
    if (gWmvQGetCalls < 16) {
        ++gWmvQGetCalls;
        wmvProbeLine("frame2B90", self, frame, frame ? loadBe32(base, frame) : 0u, uint32_t(ctx.lr));
        wmvQueueDump("get2B90", self, frame);
    }
    // telem-85: the getter returns a frame element, but it is unknown whether the
    // bytes the reader pulled ever become a decoded picture. Dump the element and
    // scan its words for a YUV CImage (magic 0x82097610; Y format 0x2000/bpp 1,
    // UV format 0x20000/bpp 2 -- offsets from render_trace decodePlaneRaw). A hit
    // proves the decoder works and only the hand-off to the material is missing;
    // no hit means the decode stage never produces a picture.
    static uint32_t frameDumps = 0;
    if (frame && guestArenaSpan(frame, 0x40) && gWmvQGetCalls <= 16) {
        // telem-94: one compact line replaces telem-85..89's multi-line raw dump,
        // which wedged the raw channel and froze this very thread in telem-93.
        char line[200];
        std::snprintf(line, sizeof(line),
                      "[Wmv94] frame=0x%08X vt=0x%08X +12=0x%08X +16=0x%08X +44=0x%08X +48=0x%08X\n",
                      frame, loadBe32(base, frame), loadBe32(base, frame + 12),
                      loadBe32(base, frame + 16), loadBe32(base, frame + 44),
                      loadBe32(base, frame + 48));
        DarkSwitchLog(line);
    }
    if (frame && guestArenaSpan(frame, 0x60) && frameDumps < kWmvDumpFrames) {
        ++frameDumps;
        // telem-87: the element carries 0x01000400 in two words -- it is a flag,
        // not an address. telem-85's bounds-only check let loadBe32 dereference it
        // (base + 0x0100040C) and faulted on the arena's uncommitted low page,
        // which killed the run before the telem-86 buffer dump could print. Only
        // treat a word as a pointer when it lands in the committed guest
        // image/heap window [0x80000000, 0xA4000000); the low 2 GiB and the
        // uncommitted 0x0100_0000 page are then never dereferenced.
        const auto plausible = [](uint32_t p) {
            return p >= 0x80000000u && p < 0xA4000000u;
        };
        for (uint32_t off = 0; off < 0x60; off += 16) {
            char dump[200];
            int used = std::snprintf(dump, sizeof(dump), "[Wmv85] frame=0x%08X +%u:", frame, off);
            for (uint32_t k = 0; k < 4; ++k) {
                if (used < 0 || size_t(used) >= sizeof(dump) - 10)
                    break;
                used += std::snprintf(dump + used, sizeof(dump) - size_t(used), " %08X",
                                      loadBe32(base, frame + off + k * 4));
            }
            if (used > 0 && size_t(used) < sizeof(dump)) {
                dump[used++] = '\n';
                dump[used] = '\0';
            }
            wmvLog(dump);
        }
        for (uint32_t off = 0; off + 4 <= 0x60; off += 4) {
            const uint32_t cand = loadBe32(base, frame + off);
            if (!cand || !plausible(cand) || !guestArenaSpan(cand + 12, 48) ||
                loadBe32(base, cand + 12) != 0x82097610u)
                continue;
            char hit[160];
            std::snprintf(hit, sizeof(hit),
                          "[Wmv85] cimage frame+%u cand=0x%08X %ux%u bpp=%u fmt=0x%X\n", off, cand,
                          loadBe32(base, cand + 28), loadBe32(base, cand + 32),
                          loadBe32(base, cand + 40), loadBe32(base, cand + 44));
            wmvLog(hit);
        }
        // telem-86: frame+0x2C holds a per-element pointer that advances in ~0x99000
        // steps (0x98CCA010 -> 0x98CD3010), i.e. contiguous ~600 KiB buffers -- the
        // right shape for decoded YUV frames. Dump its head and check the CImage
        // magic at +0, +12 and +0x3C, so the next build knows whether a picture is
        // here. telem-87 prints the value even when it is not a usable pointer, so
        // a zero or a flag is distinguishable from a dropped log line.
        const uint32_t buf = loadBe32(base, frame + 0x2C);
        {
            char line[160];
            std::snprintf(line, sizeof(line), "[Wmv86] frame=0x%08X buf=0x%08X usable=%u\n", frame,
                          buf, unsigned(plausible(buf) && guestArenaSpan(buf, 0x40)));
            wmvLog(line);
        }
        if (plausible(buf) && guestArenaSpan(buf, 0x40)) {
            char bd[200];
            int bn = std::snprintf(bd, sizeof(bd), "[Wmv86] buf=0x%08X +0:", buf);
            for (uint32_t k = 0; k < 8; ++k) {
                if (bn < 0 || size_t(bn) >= sizeof(bd) - 10)
                    break;
                bn += std::snprintf(bd + bn, sizeof(bd) - size_t(bn), " %08X", loadBe32(base, buf + k * 4));
            }
            if (bn > 0 && size_t(bn) < sizeof(bd)) {
                bd[bn++] = '\n';
                bd[bn] = '\0';
            }
            wmvLog(bd);
            char mg[160];
            std::snprintf(mg, sizeof(mg),
                          "[Wmv86] buf magic+0=0x%08X magic+12=0x%08X magic+60=0x%08X\n",
                          loadBe32(base, buf), loadBe32(base, buf + 12), loadBe32(base, buf + 60));
            wmvLog(mg);
        }
        // telem-88: frame+0x2C (buf) is a descriptor whose first word is another
        // heap pointer, not a CImage. Follow it (p1 = buf[0]) and the player object
        // itself, dump each head and scan every word of all three regions for the
        // CImage magic, so the actual decoded plane (Y fmt 0x2000, UV fmt 0x20000)
        // is located and its owner is known. All reads gated to the committed
        // guest window.
        {
            const uint32_t p1 = (plausible(buf) && guestArenaSpan(buf, 4)) ? loadBe32(base, buf) : 0;
            const uint32_t regions[3] = {frame, buf, p1};
            const char* tags[3] = {"frame", "buf", "buf0"};
            for (int r = 0; r < 3; ++r) {
                const uint32_t a = regions[r];
                if (!plausible(a) || !guestArenaSpan(a, 0x60))
                    continue;
                for (uint32_t off = 0; off < 0x60; off += 16) {
                    char line[200];
                    int used = std::snprintf(line, sizeof(line), "[Wmv88] %s=0x%08X +%u:", tags[r], a, off);
                    for (uint32_t k = 0; k < 4; ++k) {
                        if (used < 0 || size_t(used) >= sizeof(line) - 10)
                            break;
                        used += std::snprintf(line + used, sizeof(line) - size_t(used), " %08X",
                                              loadBe32(base, a + off + k * 4));
                    }
                    if (used > 0 && size_t(used) < sizeof(line)) {
                        line[used++] = '\n';
                        line[used] = '\0';
                    }
                    wmvLog(line);
                }
                for (uint32_t off = 0; off < 0x60; off += 4) {
                    const uint32_t c = loadBe32(base, a + off);
                    if (!plausible(c) || !guestArenaSpan(c + 12, 48))
                        continue;
                    if (loadBe32(base, c + 12) == 0x82097610u) {
                        char hit[170];
                        std::snprintf(hit, sizeof(hit),
                                      "[Wmv88] CIMAGE %s+%u cand=0x%08X %ux%u bpp=%u fmt=0x%X\n",
                                      tags[r], off, c, loadBe32(base, c + 28), loadBe32(base, c + 32),
                                      loadBe32(base, c + 40), loadBe32(base, c + 44));
                        wmvLog(hit);
                    }
                }
            }
            // The player object head + magic scan: if the decoder publishes the
            // picture, the player likely holds the only pointer to it.
            if (gWmvPlayer && plausible(gWmvPlayer) && guestArenaSpan(gWmvPlayer, 0x80)) {
                for (uint32_t off = 0; off < 0x80; off += 16) {
                    char line[200];
                    int used =
                        std::snprintf(line, sizeof(line), "[Wmv88] player=0x%08X +%u:", gWmvPlayer, off);
                    for (uint32_t k = 0; k < 4; ++k) {
                        if (used < 0 || size_t(used) >= sizeof(line) - 10)
                            break;
                        used += std::snprintf(line + used, sizeof(line) - size_t(used), " %08X",
                                              loadBe32(base, gWmvPlayer + off + k * 4));
                    }
                    if (used > 0 && size_t(used) < sizeof(line)) {
                        line[used++] = '\n';
                        line[used] = '\0';
                    }
                    wmvLog(line);
                }
            }
        }
        // telem-89: in telem-88 the raw channel froze mid-dump (only the first two
        // lines of the frame dump reached the card), so the descriptor follow-up was
        // lost. Emit a compact, few-line summary through the *main* log instead -- a
        // separate sink that demonstrably kept working (darkness.log grew to ~10 MB).
        // Same four regions and the same CImage magic test, just one line per region.
        {
            const uint32_t p1 = (plausible(buf) && guestArenaSpan(buf, 4)) ? loadBe32(base, buf) : 0;
            const uint32_t regs[4] = {frame, buf, p1, gWmvPlayer};
            const char* tags[4] = {"frame", "buf", "buf0", "player"};
            char line[224];
            std::snprintf(line, sizeof(line), "[Wmv89] frame=0x%08X buf=0x%08X buf0=0x%08X player=0x%08X\n",
                          frame, buf, p1, gWmvPlayer);
            DarkSwitchLog(line);
            for (int r = 0; r < 4; ++r) {
                const uint32_t a = regs[r];
                // telem-91: widen to 0x140 so the pointer at frame+0x13C is scanned
                // too (telem-90 saw no CImage in the first 0x100 bytes of any region).
                if (!plausible(a) || !guestArenaSpan(a, 0x140))
                    continue;
                int hits = 0;
                for (uint32_t off = 0; off < 0x140; off += 4) {
                    const uint32_t c = loadBe32(base, a + off);
                    if (!plausible(c) || !guestArenaSpan(c + 12, 48) ||
                        loadBe32(base, c + 12) != 0x82097610u)
                        continue;
                    std::snprintf(line, sizeof(line),
                                  "[Wmv89] CIMAGE %s=0x%08X +%u cand=0x%08X %ux%u bpp=%u fmt=0x%X\n",
                                  tags[r], a, off, c, loadBe32(base, c + 28), loadBe32(base, c + 32),
                                  loadBe32(base, c + 40), loadBe32(base, c + 44));
                    DarkSwitchLog(line);
                    if (++hits >= 4)
                        break;
                }
                std::snprintf(line, sizeof(line),
                              "[Wmv89] scan %s=0x%08X hits=%d w0=%08X w1=%08X w2=%08X w3=%08X\n",
                              tags[r], a, hits, loadBe32(base, a), loadBe32(base, a + 4),
                              loadBe32(base, a + 8), loadBe32(base, a + 12));
                DarkSwitchLog(line);
            }
        }
    }
}

extern "C" void __imp__sub_828E2C90(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2C90) {
    // telem-97: 2C90 = PRODUCER commit (++[+60] write cursor, ++[+68] used). The
    // sink loop (player vt+144 = sub_828E4C60) calls it right after writing a
    // decoded frame into a write slot, so a firing here is the real proof that the
    // producer filled src+0x8C this run.
    if (gWmvQFreeCalls < 16) {
        ++gWmvQFreeCalls;
        wmvProbeLine("prod2C90", ctx.r3.u32, 0, 0, uint32_t(ctx.lr));
        wmvQueueDump("prod2C90", ctx.r3.u32, 0);
    }
    __imp__sub_828E2C90(ctx, base);
}

extern "C" void __imp__sub_828E2C28(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2C28) {
    // telem-97: 2C28 = CONSUMER commit (++[+56] read cursor, --[+68] used). The
    // pump (player vt+76 = sub_828E5758) calls it after it has taken a frame out of
    // a read slot; a firing here means the pump actually consumed a filled slot.
    if (gWmvQCommitCalls < 16) {
        ++gWmvQCommitCalls;
        wmvProbeLine("cons2C28", ctx.r3.u32, 0, 0, uint32_t(ctx.lr));
        wmvQueueDump("cons2C28", ctx.r3.u32, 0);
    }
    __imp__sub_828E2C28(ctx, base);
}

extern "C" void __imp__sub_828E2B28(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2B28) {
    const uint32_t q = ctx.r3.u32;
    // telem-97: the telem-96 "prime +68=cap" experiment is REMOVED. telem-97's
    // static read of the two committers shows [q+68] is the USED count, not free:
    // the producer commit 2C90 does ++[+60],++[+68] and the consumer commit 2C28
    // does ++[+56],--[+68], so a freshly allocated ring is correctly EMPTY at
    // +68=0. Priming it to cap told the pump (the consumer, player vt+76) that
    // five slots were ready, so it popped the not-yet-filled slot, found
    // element+52==0 and returned END on its very first call -- the prime itself
    // killed the stream. With the prime gone the pump must instead return
    // 0x166600E8 (busy) while the producer (sink loop, player vt+144) fills the
    // ring; that is the behaviour we want to observe next.
    __imp__sub_828E2B28(ctx, base);
    if (ctx.r3.u32)
        gWmvPhase |= kWmvPhaseFrameGetter;
    if (gWmvQ28Calls < 24) {
        ++gWmvQ28Calls;
        // telem-93: 2B28 overwrites r3 with the free-slot count, so the queue
        // address has to be captured before the call -- telem-92 logged the count
        // twice and never named the queue.
        wmvProbeLine("get2B28", q, ctx.r3.u32, 0, uint32_t(ctx.lr));
        wmvQueueDump("get2B28", q, ctx.r3.u32);
    }
}

extern "C" void __imp__sub_828E2B40(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2B40) {
    __imp__sub_828E2B40(ctx, base);
    const uint32_t frame = ctx.r3.u32;
    if (frame)
        gWmvPhase |= kWmvPhaseFrameGetter;
    if (gWmvQProdCalls < 16) {
        ++gWmvQProdCalls;
        wmvProbeLine("get2B40", frame ? 1u : 0u, frame, frame ? loadBe32(base, frame) : 0u,
                     uint32_t(ctx.lr));
        wmvQueueDump("get2B40", ctx.r3.u32, frame);
    }
}

// The reader registers this callback on the source at 0x828E69CC (vtable+0x30,
// r5=0x828E4388, r6=this). If the source ever delivers data it runs here; a
// never-called callback is the missing "the stream has data" edge.
extern "C" void __imp__sub_828E4388(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4388) {
    gWmvPhase |= kWmvPhaseCallback;
    if (gWmvCallbackCalls < 8) {
        ++gWmvCallbackCalls;
        wmvProbeLine("callback", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, uint32_t(ctx.lr));
    }
    __imp__sub_828E4388(ctx, base);
}

// sub_82863018 is the reader's per-frame advance (r6=15, mixed float arg) and
// sub_8285E0E8 consumes a source buffer right before it. Both run once per
// decoded frame if frames flow.
extern "C" void __imp__sub_82863018(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82863018) {
    gWmvPhase |= kWmvPhaseAdvance;
    if (gWmvAdvanceCalls < 8) {
        ++gWmvAdvanceCalls;
        wmvProbeLine("advance", ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, uint32_t(ctx.lr));
    }
    __imp__sub_82863018(ctx, base);
}

extern "C" void __imp__sub_8285E0E8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_8285E0E8) {
    gWmvPhase |= kWmvPhaseConsume;
    if (gWmvConsumeCalls < 8) {
        ++gWmvConsumeCalls;
        wmvProbeLine("consume", ctx.r3.u32, 0, 0, uint32_t(ctx.lr));
    }
    __imp__sub_8285E0E8(ctx, base);
}

// ---- telem-94: what the consumer does with the slot it dequeued ------------
//
// telem-93 froze inside the telem-85..89 dump, not in guest code, so the slot
// the consumer had just dequeued (0x97108E14) was never processed. These
// overrides log the consumer's per-slot callees (only for a caller inside
// sub_828E4C60) so the next run shows how far the drain gets, and whether the
// producer is finally granted credits (2C90).
extern "C" void __imp__sub_828DB478(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DB478) { // slot vt+56
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    const uint32_t lr = uint32_t(ctx.lr); // ctx.lr at entry == caller's return address
    __imp__sub_828DB478(ctx, base);
    wmvSinkStep("slot56", self, arg, lr, &gWmvStep56);
}

extern "C" void __imp__sub_828DAD40(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DAD40) { // src vt+72
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828DAD40(ctx, base);
    wmvSinkStep("src72", self, arg, lr, &gWmvStep72);
}

extern "C" void __imp__sub_82243460(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82243460) { // slot vt+84
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_82243460(ctx, base);
    wmvSinkStep("slot84", self, arg, lr, &gWmvStep84);
}

extern "C" void __imp__sub_828DCBC0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DCBC0) { // slot vt+8 (release)
    const uint32_t self = ctx.r3.u32;
    const uint32_t arg = ctx.r4.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828DCBC0(ctx, base);
    wmvSinkStep("slot8", self, arg, lr, &gWmvStep8);
}

// The AddRef (vt+4) is called from inside the queue getter sub_828E2B90, so it
// is counted globally and exposed through the heartbeat rather than logged per
// site: a spinning CAS loop here would show a runaway count.
extern "C" void __imp__sub_828DCB98(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DCB98) {
    ++gWmvAddRefCalls;
    __imp__sub_828DCB98(ctx, base);
}

// ---- telem-93: why the consumer side never runs ----------------------------
//
// telem-92 showed the pump (player vt+76) checks the embedded queue's free-slot
// count (2B28) and starves, and that 2B40/2B90/2C28/2C90 are never called at all.
// Static disassembly of the producer/consumer pair localises it: the sink loop
// (player vt+144 = sub_828E4C60) is the only path that commits consumption (2C90)
// and grants the producer credits, but it exits on the first iteration when its
// gate -- source vt+60's second out pointer, i.e. [source+0x30] -- is null. The
// pump's is the only side that ran. These probes are read-only and say (a) whether
// the sink loop is entered at all, (b) the source's six connection pointers and
// three embedded queues at that moment, (c) who ever calls the connection setters
// (source vt+48 = sub_828DA4D8, vt+52 = sub_828DA5C8), and (d) whether the two
// vt entries that drive the player's start handshake (vt+160 = sub_828E4050,
// vt+140 = sub_828E4978, the latter the only non-ctor setter of event +0x94 that
// the blocked start driver waits on) are reached.

// The consumer: entered once per player update; a single entry line plus the
// source block is enough to see whether the [source+0x30] gate is why it drops out.
extern "C" void __imp__sub_828E4C60(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4C60) {
    const uint32_t self = ctx.r3.u32;
    if (gWmvSinkCalls < 8) {
        ++gWmvSinkCalls;
        char line[128];
        std::snprintf(line, sizeof(line), "[WmvSink] entry #%u self=0x%08X lr=0x%08X\n",
                      gWmvSinkCalls, self, uint32_t(ctx.lr));
        DarkSwitchLog(line);
        if (self && guestArenaSpan(self, 288))
            wmvSourceDump("sink", loadBe32(base, self + 44));
    }
    __imp__sub_828E4C60(ctx, base);
    // telem-97: log the producer's exit state. [q8C+68] is the USED count, so a
    // nonzero used here (or a wr/rd advance) is the proof that the sink loop really
    // wrote a decoded frame into src+0x8C. p248 is the sink's own credit threshold;
    // the loop only produces while free (cap-used) exceeds it.
    if (self && guestArenaSpan(self, 0x100) && gWmvSinkExitCalls < 24) {
        const uint32_t src = loadBe32(base, self + 44);
        if (src && guestArenaSpan(src + 0x8C, 0x4C)) {
            ++gWmvSinkExitCalls;
            char line[176];
            std::snprintf(line, sizeof(line),
                          "[WmvProd] sink exit #%u self=0x%08X src=0x%08X q8C cap=%u used=%u "
                          "wr=%u rd=%u p248=%u\n",
                          gWmvSinkExitCalls, self, src, loadBe32(base, src + 0x8C + 52),
                          loadBe32(base, src + 0x8C + 68), loadBe32(base, src + 0x8C + 56),
                          loadBe32(base, src + 0x8C + 60), loadBe32(base, self + 248));
            DarkSwitchLog(line);
        }
    }
}

// The source's connection setters. vt+48 installs the three pointers at
// source+0x2C/0x30/0x34, vt+52 the three at +0x38/0x3C/0x40. If neither is ever
// called, the source is never connected and no queue can ever be drained.
extern "C" void __imp__sub_828DA4D8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DA4D8) {
    if (gWmvSrcSetCalls < 12) {
        ++gWmvSrcSetCalls;
        char line[176];
        std::snprintf(line, sizeof(line),
                      "[WmvSrcSet] vt48 src=0x%08X a=0x%08X b=0x%08X c=0x%08X lr=0x%08X\n",
                      ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, uint32_t(ctx.lr));
        DarkSwitchLog(line);
    }
    __imp__sub_828DA4D8(ctx, base);
}

extern "C" void __imp__sub_828DA5C8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828DA5C8) {
    if (gWmvSrcSetCalls < 12) {
        ++gWmvSrcSetCalls;
        char line[176];
        std::snprintf(line, sizeof(line),
                      "[WmvSrcSet] vt52 src=0x%08X a=0x%08X b=0x%08X c=0x%08X lr=0x%08X\n",
                      ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, uint32_t(ctx.lr));
        DarkSwitchLog(line);
    }
    __imp__sub_828DA5C8(ctx, base);
}

// vt+160: start's very first step; it waits on the three worker ack events and is
// where a detached start parks if a worker never acks.
extern "C" void __imp__sub_828E4050(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4050) {
    if (gWmvVt160Calls < 8) {
        ++gWmvVt160Calls;
        char line[144];
        std::snprintf(line, sizeof(line), "[WmvVt] 160 #%u this=0x%08X a=0x%08X lr=0x%08X\n",
                      gWmvVt160Calls, ctx.r3.u32, ctx.r4.u32, uint32_t(ctx.lr));
        DarkSwitchLog(line);
    }
    __imp__sub_828E4050(ctx, base);
}

// vt+140: contains the only non-ctor KeSetEvent(+0x94); the blocked start driver
// waits on that same event, so this entry proves whether the producer that should
// wake it ever runs.
extern "C" void __imp__sub_828E4978(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4978) {
    if (gWmvVt140Calls < 8) {
        ++gWmvVt140Calls;
        char line[144];
        std::snprintf(line, sizeof(line), "[WmvVt] 140 #%u this=0x%08X a=0x%08X lr=0x%08X\n",
                      gWmvVt140Calls, ctx.r3.u32, ctx.r4.u32, uint32_t(ctx.lr));
        DarkSwitchLog(line);
    }
    __imp__sub_828E4978(ctx, base);
}

// ---- telem-96: locating the missing free-counter prime and the end flag -----
//
// telem-95 pinned the stall down: the source's embedded queue at source+0x8C is
// allocated with cap=5 (sub_828E2DB0 sets +44/+48/+52 and leaves +68 at 0), the
// pump (sub_828E5758) gates on that queue's free count via 2B28 at lr
// 0x828E5A00/0x828E5A44, and with free==0 the gate never passes, the producer
// commit (2C28) never fires and the movie ends ([player+228]&6 != 0). Neither
// the writer of +68 nor the setter of +228 is reachable by a direct call, so
// these overrides -- the only way an indirect (vtable) call can be observed --
// record the responsible sites, and the 2B28 override above tests the
// free-priming hypothesis by writing +68 itself.
namespace {

// Player status/flag methods. sub_828E4620 (vt+264) stores r4 at +212,
// sub_828E4650 (vt+268) at +216, sub_828E4680 (vt+272) ORs +220,
// sub_828E4750 (vt+280) ORs +228 and sub_828E4888 (vt+292) clears +228. The
// "& 6 != 0" end test reads +228, so the OR is the one that ends the movie.
void wmvFlagLog(const char* tag, uint32_t self, uint32_t off, uint32_t before, uint32_t after,
                uint32_t lr) {
    if (gWmvFlagCalls >= 32)
        return;
    ++gWmvFlagCalls;
    char line[176];
    std::snprintf(line, sizeof(line),
                  "[WmvFlag] %s self=0x%08X p+%u 0x%08X -> 0x%08X lr=0x%08X\n", tag, self, off, before,
                  after, lr);
    DarkSwitchLog(line);
}

bool wmvIsPlayer(uint32_t self) {
    return self && self == gWmvPlayer && guestArenaSpan(self, 300);
}

} // namespace

extern "C" void __imp__sub_828E4620(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4620) { // player vt+264: [+212] = r4
    const uint32_t self = ctx.r3.u32;
    const bool mine = wmvIsPlayer(self);
    const uint32_t before = mine ? loadBe32(base, self + 212) : 0u;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E4620(ctx, base);
    if (mine)
        wmvFlagLog("vt264", self, 212, before, loadBe32(base, self + 212), lr);
}

extern "C" void __imp__sub_828E4650(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4650) { // player vt+268: [+216] = r4
    const uint32_t self = ctx.r3.u32;
    const bool mine = wmvIsPlayer(self);
    const uint32_t before = mine ? loadBe32(base, self + 216) : 0u;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E4650(ctx, base);
    if (mine)
        wmvFlagLog("vt268", self, 216, before, loadBe32(base, self + 216), lr);
}

extern "C" void __imp__sub_828E4680(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4680) { // player vt+272: [+220] |= r4
    const uint32_t self = ctx.r3.u32;
    const bool mine = wmvIsPlayer(self);
    const uint32_t before = mine ? loadBe32(base, self + 220) : 0u;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E4680(ctx, base);
    if (mine)
        wmvFlagLog("vt272", self, 220, before, loadBe32(base, self + 220), lr);
}

extern "C" void __imp__sub_828E4750(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4750) { // player vt+280: [+228] |= r4  (the end flag)
    const uint32_t self = ctx.r3.u32;
    const bool mine = wmvIsPlayer(self);
    const uint32_t before = mine ? loadBe32(base, self + 228) : 0u;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E4750(ctx, base);
    if (mine)
        wmvFlagLog("vt280", self, 228, before, loadBe32(base, self + 228), lr);
}

extern "C" void __imp__sub_828E4888(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E4888) { // player vt+292: [+228] &= ~r4
    const uint32_t self = ctx.r3.u32;
    const bool mine = wmvIsPlayer(self);
    const uint32_t before = mine ? loadBe32(base, self + 228) : 0u;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E4888(ctx, base);
    if (mine)
        wmvFlagLog("vt292", self, 228, before, loadBe32(base, self + 228), lr);
}

// telem-98: player vt+96 = sub_828E35D8 is the EOS setter (it raises [+228]|=2
// through vt+280). telem-97 showed this firing only because the injected second
// start (telem-69 kick) took start's EOS branch when it saw +212=2. With that
// kick gone this entry must not run in a normal movie; if it does, its lr names
// whatever still ends the stream.
extern "C" void __imp__sub_828E35D8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E35D8) { // player vt+96: EOS ([+228] |= 2)
    const uint32_t self = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E35D8(ctx, base);
    if (wmvIsPlayer(self) && gWmvEosCalls < 16) {
        ++gWmvEosCalls;
        char line[144];
        std::snprintf(line, sizeof(line), "[WmvEOS] vt96 self=0x%08X lr=0x%08X p228=0x%08X\n", self,
                      lr, loadBe32(base, self + 228));
        DarkSwitchLog(line);
    }
}

// Geometry setter: sub_828E3268(self, kind=r4, cursor=r5, counter=r6) is reached
// as the player's vt+56 and writes one cursor/counter pair by kind
// (kind1 -> +60/+76, kind2 -> +64/+80, kind3/default -> +52/+68). If any call
// ever runs on a queue-shaped object it is a prime candidate for +68; logging
// the raw post-state says whether +68 is ever made nonzero anywhere.
extern "C" void __imp__sub_828E3268(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E3268) {
    const uint32_t self = ctx.r3.u32, kind = ctx.r4.u32, a = ctx.r5.u32, b = ctx.r6.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E3268(ctx, base);
    if (gWmvGeoCalls < 24 && self && guestArenaSpan(self, 0x90)) {
        ++gWmvGeoCalls;
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[WmvGeo] self=0x%08X kind=%u a=0x%08X b=0x%08X lr=0x%08X "
                      "p52=%u p56=%u p60=%u p64=%u p68=%u\n",
                      self, kind, a, b, lr, loadBe32(base, self + 52), loadBe32(base, self + 56),
                      loadBe32(base, self + 60), loadBe32(base, self + 64), loadBe32(base, self + 68));
        DarkSwitchLog(line);
    }
}

// Ring storage allocator: sub_828E2DB0(self, count=r4, stride=r5, align=r6)
// fills +44 (buffer), +48 (element array) and +52 (cap = count). It does NOT
// touch +68 (free), which is exactly why a freshly built queue reads as full;
// logging it proves the allocator is (or is not) the prime's source.
extern "C" void __imp__sub_828E2DB0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2DB0) {
    const uint32_t self = ctx.r3.u32, count = ctx.r4.u32, stride = ctx.r5.u32, align = ctx.r6.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E2DB0(ctx, base);
    if (gWmvAllocCalls < 24 && self && guestArenaSpan(self, 0x90)) {
        ++gWmvAllocCalls;
        char line[224];
        std::snprintf(line, sizeof(line),
                      "[WmvAlloc] self=0x%08X count=%u stride=%u align=%u lr=0x%08X "
                      "p44=0x%08X p48=0x%08X p52=%u p68=%u\n",
                      self, count, stride, align, lr, loadBe32(base, self + 44),
                      loadBe32(base, self + 48), loadBe32(base, self + 52), loadBe32(base, self + 68));
        DarkSwitchLog(line);
    }
}

namespace {
void wmvRingCtorLog(const char* tag, uint32_t self, uint32_t lr, const uint8_t* base) {
    if (gWmvRingCtorCalls >= 24 || !self || !guestArenaSpan(self, 0x90))
        return;
    ++gWmvRingCtorCalls;
    char line[160];
    std::snprintf(line, sizeof(line), "[WmvRingCtor] %s self=0x%08X lr=0x%08X p52=%u p68=%u\n", tag,
                  self, lr, loadBe32(base, self + 52), loadBe32(base, self + 68));
    DarkSwitchLog(line);
}
} // namespace

// The three ring-reset/ctor bodies. Each zeroes the free counter, so none of
// them can be the missing prime; logging them together with 2DB0 bounds who
// ever touches +68 and where the ~5 must come from.
extern "C" void __imp__sub_828E2D70(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2D70) {
    const uint32_t self = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E2D70(ctx, base);
    wmvRingCtorLog("2D70", self, lr, base);
}

extern "C" void __imp__sub_828E2D10(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2D10) {
    const uint32_t self = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E2D10(ctx, base);
    wmvRingCtorLog("2D10", self, lr, base);
}

extern "C" void __imp__sub_828E2CF8(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828E2CF8) {
    const uint32_t self = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_828E2CF8(ctx, base);
    wmvRingCtorLog("2CF8", self, lr, base);
}
