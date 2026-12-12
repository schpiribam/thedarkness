// Batch G: the cheap Xam surface the title touches before it has a device.
//
// Ported from runtime/native/kernel.cpp. Everything here is either a constant,
// a small piece of process-wide state, or a listener object. None of it needs a
// host service the console does not already provide through the batches below,
// so the group is bundled together instead of waiting for the Xam/Vd subsystem
// work in batch E.
//
// The two XamLoader functions keep the launch-data blob in a namespace-scope
// buffer. The reference uses a std::vector, which the NRO cannot link, but the
// guest-visible contract is the same: a copy no larger than 4 KiB, ERROR_NOT_FOUND
// until something is set, and ERROR_INVALID_PARAMETER for a too-large request.
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_kernel.h"
#include "guest_objects.h"
#include "host_runtime.h"
#include "xex_header.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

using DarkRecomp::Platform::KernelObject;
using DarkRecomp::Platform::ObjectType;
using DarkRecomp::Platform::allocateGuestObject;
using DarkRecomp::Platform::guestArenaSpan;
using DarkRecomp::Platform::loadBe32;
using DarkRecomp::Platform::lockGuestObjects;
using DarkRecomp::Platform::publishGuestHandle;
using DarkRecomp::Platform::releaseGuestObject;
using DarkRecomp::Platform::storeBe32;
using DarkRecomp::Platform::unlockGuestObjects;

namespace {

// NTSTATUS and Win32 error values the reference returns from these imports.
constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusNotFound = 0xC0000225u;
constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorNotFound = 1168;
constexpr uint32_t kErrorNoSuchUser = 1317; // ERROR_NO_SUCH_USER

// The retail dashboard build this title was compiled against.
constexpr uint32_t kXboxVersionPacked = 0x20160000u;

// The one offline profile identity the reference signs in.
constexpr uint64_t kLocalUserXuid = 0xE000000000000001ull;

// XamShowAchievementsUI only accepts the four first-party titles that ship the
// achievements viewer; every other title id is a caller bug.
constexpr uint32_t kAchievementsViewerTitle = 0x545407EEu;

void logXam(const char* format, ...) {
    char text[256];
    va_list arguments;
    va_start(arguments, format);
    const int used = std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (used > 0)
        DarkSwitchLog(text);
}

// ------------------------------------------------------------ launch data
// Serialised with the shared object lock: the reference uses a dedicated
// std::mutex, and nothing here calls back into a lock-holding path, so reusing
// the one kernel lock cannot deadlock.
constexpr uint32_t kLaunchDataMax = 0x1000;
uint8_t gLaunchData[kLaunchDataMax];
uint32_t gLaunchDataSize = 0;
bool gLaunchDataPresent = false;

} // namespace

PPC_FUNC(__imp__XamGetSystemVersion) {
    ctx.r3.u64 = kXboxVersionPacked;
}

// XamGetExecutionId(out): writes the guest header's execution-info record pointer
// and requires the whole 24-byte record to be resident, because the caller reads
// the u16 at +12 from it afterwards.
PPC_FUNC(__imp__XamGetExecutionId) {
    const uint32_t out = ctx.r3.u32;
    if (!out || !guestArenaSpan(out, 4)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint32_t field = DarkRecomp::Platform::xexHeaderField(base, 0x40006);
    if (!field || !guestArenaSpan(field, 24)) {
        ctx.r3.u64 = kStatusNotFound;
        return;
    }
    storeBe32(base, out, field);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__XamLoaderGetLaunchData) {
    const uint32_t out = ctx.r3.u32;
    const uint32_t requested = ctx.r4.u32;
    lockGuestObjects();
    if (!gLaunchDataPresent) {
        unlockGuestObjects();
        ctx.r3.u64 = kErrorNotFound;
        return;
    }
    const uint32_t count = requested < gLaunchDataSize ? requested : gLaunchDataSize;
    if (count && (!out || !guestArenaSpan(out, count))) {
        unlockGuestObjects();
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (count)
        std::memcpy(base + out, gLaunchData, count);
    unlockGuestObjects();
    ctx.r3.u64 = kErrorSuccess;
}

PPC_FUNC(__imp__XamLoaderSetLaunchData) {
    const uint32_t source = ctx.r3.u32;
    const uint32_t length = ctx.r4.u32;
    lockGuestObjects();
    if (!source) {
        gLaunchDataSize = 0;
        gLaunchDataPresent = false;
        unlockGuestObjects();
        ctx.r3.u64 = kErrorSuccess;
        return;
    }
    if (length > kLaunchDataMax || (length && !guestArenaSpan(source, length))) {
        unlockGuestObjects();
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    if (length)
        std::memcpy(gLaunchData, base + source, length);
    gLaunchDataSize = length;
    gLaunchDataPresent = true;
    unlockGuestObjects();
    ctx.r3.u64 = kErrorSuccess;
}

// The guest asks the dashboard to relaunch this title. There is no dashboard on
// the Switch, and the reference leaves the register alone, so neither does this.
PPC_FUNC(__imp__XamLoaderLaunchTitle) {
}

// XamNotifyCreateListener(mask, maxVersion): a manual-reset event, initially
// non-signalled, that the guest waits on and drains with XNotifyGetNext. This
// port never queues a notification, so the event stays unsignalled; the object
// is still real so the wait and the close behave like Windows.
PPC_FUNC(__imp__XamNotifyCreateListener) {
    const uint64_t mask = ctx.r3.u64;
    const uint32_t maxVersion = ctx.r4.u32;
    (void)mask;
    (void)maxVersion;

    KernelObject* object = nullptr;
    uint32_t handle = 0;
    {
        lockGuestObjects();
        object = allocateGuestObject(ObjectType::Event);
        if (object) {
            object->manualReset = true;
            object->state = 0;
            object->listener = true;
            handle = publishGuestHandle(object);
            if (!handle)
                releaseGuestObject(object);
        }
        unlockGuestObjects();
    }
    if (!object || !handle) {
        logXam("[Xam] notification listener could not be created\n");
        ctx.r3.u64 = 0;
        return;
    }
    logXam("[Xam] listener handle=0x%08X mask=0x%llX maxVersion=%u\n", handle,
           static_cast<unsigned long long>(mask), maxVersion);
    ctx.r3.u64 = handle;
}

PPC_FUNC(__imp__XNotifyGetNext) {
    // The queue is always empty: nothing in this port raises a notification.
    // telem-67: log the first few polls. The listener event is never signalled,
    // so a parked listener that never runs XNotifyGetNext is itself the signal
    // that the notification that would drive the intro movie is missing.
    static uint32_t sNotifyGetNextCalls = 0;
    if (++sNotifyGetNextCalls <= 8)
        logXam("[Xam] XNotifyGetNext #%u (queue empty)\n", sNotifyGetNextCalls);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__XNotifyPositionUI) {
    // The Xbox notification tray has no native surface here.
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__XamShowAchievementsUI) {
    const uint32_t user = ctx.r3.u32;
    const uint32_t title = ctx.r4.u32;
    if (title && title != kAchievementsViewerTitle) {
        ctx.r3.u64 = kErrorInvalidParameter;
        return;
    }
    // Only the offline user exists; a request for anyone else is rejected and
    // there is no viewer to open.
    ctx.r3.u64 = user == 0 ? kErrorSuccess : kErrorNoSuchUser;
}

PPC_FUNC(__imp__XamShowDirtyDiscErrorUI) {
    // Diagnostic: the guest reached its fatal handler. sub_828A7A68 saves the
    // return address of whoever asked for the UI at r1+88 (the frame is 96 bytes
    // and the LR lands 8 bytes below the caller's stack pointer). Log it so the
    // failing call site can be identified without a debugger.
    const uint32_t sp = ctx.r1.u32;
    const uint32_t caller = sp ? loadBe32(base, sp + 88) : 0;
    logXam("[Xam] dirty disc error UI: lr=0x%08X caller=0x%08X sp=0x%08X\n",
           static_cast<uint32_t>(ctx.lr), caller, sp);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__XamUserGetSigninState) {
    ctx.r3.u64 = ctx.r3.u32 == 0 ? 1 : 0;
}

PPC_FUNC(__imp__XamUserGetXUID) {
    const uint32_t user = ctx.r3.u32;
    const uint32_t mask = ctx.r4.u32;
    const uint32_t out = ctx.r5.u32;
    if (!out || !guestArenaSpan(out, 8) || user >= 4 ||
        (mask != 1 && mask != 2 && mask != 3 && mask != 4 && mask != 7)) {
        ctx.r3.u64 = 0x80070057u; // E_INVALIDARG
        return;
    }
    // Only type 1 (offline) is signed in.
    const uint64_t xuid = user == 0 && (mask & 1) ? kLocalUserXuid : 0;
    storeBe32(base, out, uint32_t(xuid >> 32));
    storeBe32(base, out + 4, uint32_t(xuid));
    ctx.r3.u64 = xuid ? kErrorSuccess : 0x80070525u; // E_NO_SUCH_USER
}

// The title asks the loader to shut it down cleanly. During bring-up the
// reference logs the request and keeps running (its host stack trace is
// host-only), so the next boot stage stays reachable; mirror that.
PPC_FUNC(__imp__XamLoaderTerminateTitle) {
    logXam("[Xam] XamLoaderTerminateTitle requested; ignored during bring-up\n");
    ctx.r3.u64 = kErrorSuccess;
}

// Offline titles route asynchronous setup through the XAM message path. The
// native filesystem completes its own I/O, so a control message succeeds with
// no additional host work, exactly as in the reference.
PPC_FUNC(__imp__XMsgInProcessCall) {
    ctx.r3.u64 = kStatusSuccess;
}

// XMsgStartIORequest(app, message, overlapped, buffer, length) is the XAM
// message entry point. The reference treats every message except the
// achievement write as a no-op success: the title submits asynchronous setup
// requests that the native filesystem has already completed by the time the
// guest resumes. The achievement write (app 0xFB / message 0xB0008) needs the
// achievements catalog, which the port has not built yet, so that single
// message stays a loud failure rather than a fabricated success.
PPC_FUNC(__imp__XMsgStartIORequest) {
    const uint32_t app = ctx.r3.u32;
    const uint32_t message = ctx.r4.u32;
    if (app == 0xFBu && message == 0xB0008u)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr),
                           "XUserWriteAchievements (XMsgStartIORequest 0xB0008) is not ported");
    logXam("[Xam] XMsgStartIORequest app=%u message=0x%08X overlapped=0x%08X buffer=0x%08X size=%u\n",
           app, message, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    ctx.r3.u64 = kStatusSuccess;
}

// Owned background-music (XMP) playback-controller policy. The reference keeps
// the last accepted client/controller/playback triple and only the two
// documented client/controller pairs may claim it; no host audio is touched.
// The reference also raises notification 0x0A000003 here, but this port has no
// notification queue (XNotifyGetNext always reports an empty queue), so the
// title's listener thread stays parked -- the same observable behaviour it has
// today.
struct XmpPolicy {
    uint32_t client = 0;
    uint32_t controller = 0;
    uint32_t playback = 0;
    bool valid = false;
};
XmpPolicy gXmpPolicy;

// XMsgStartIORequestEx(app, message, overlapped, buffer, length) returns HRESULT
// (not NTSTATUS). The orchestrator sub_828D52C0 acts on the return value, so the
// XMP playback-controller request (app 0xFA / message 0x7001A) is handled for
// real. The achievement write (app 0xFB / message 0xB0008) needs the
// achievements catalog, which the port has not built, so it stays a loud
// failure rather than a fabricated success.
PPC_FUNC(__imp__XMsgStartIORequestEx) {
    const uint32_t app = ctx.r3.u32;
    const uint32_t message = ctx.r4.u32;
    const uint32_t overlapped = ctx.r5.u32;
    const uint32_t buffer = ctx.r6.u32;
    const uint32_t length = ctx.r7.u32;

    if (app == 0xFBu && message == 0xB0008u)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr),
                           "XUserWriteAchievements (XMsgStartIORequestEx 0xB0008) is not ported");
    if (app != 0xFAu) {
        ctx.r3.u64 = 0x80070057u; // E_INVALIDARG
        return;
    }
    if (message != 0x7001Au) {
        ctx.r3.u64 = 0x80004001u; // E_NOTIMPL
        return;
    }
    if (overlapped) {
        ctx.r3.u64 = 0x80070032u; // ERROR_NOT_SUPPORTED
        return;
    }
    if (length != 12 || !guestArenaSpan(buffer, 12)) {
        ctx.r3.u64 = 0x80070057u;
        return;
    }
    const uint32_t client = loadBe32(base, buffer);
    const uint32_t controller = loadBe32(base, buffer + 4);
    const uint32_t playback = loadBe32(base, buffer + 8);
    const bool legal = (client == 2 && controller == 0) || (client == 0 && controller == 1);
    if (!legal || playback > 1) {
        ctx.r3.u64 = 0x80070057u;
        return;
    }
    gXmpPolicy = {client, controller, playback, true};
    logXam("[Xam] XMP playback controller client=%u controller=%u playback=%u\n", client,
           controller, playback);
    // Success clears the calling thread's last error through the raw setter the
    // guest itself uses: PCR+0x150 flags, PCR+0x100 thread object, +0x160 error.
    uint32_t flag = 1, threadObj = 0;
    if (guestArenaSpan(ctx.r13.u32 + 336, 4))
        flag = loadBe32(base, ctx.r13.u32 + 336);
    if (!flag && guestArenaSpan(ctx.r13.u32 + 256, 4))
        threadObj = loadBe32(base, ctx.r13.u32 + 256);
    if (!flag && threadObj && guestArenaSpan(threadObj + 352, 4))
        storeBe32(base, threadObj + 352, 0);
    ctx.r3.u64 = kStatusSuccess;
}
