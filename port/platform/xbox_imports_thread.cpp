// Batch C: TLS, kernel objects, guest threads and dispatcher waits.
//
// Ported from runtime/native/kernel.cpp and runtime/native/dispatcher.cpp, the
// Windows runtime that implements the same imports on Win32. The Windows
// versions use Win32 threads, HANDLEs, std::mutex and std::condition_variable;
// Horizon has libnx, so the host primitives come from
// port/platform/host_runtime.h and the tables below are fixed-size (the NRO
// links without libstdc++). What the guest observes is unchanged: the same
// handle values, object layouts, status codes, suspend/resume behaviour, TLS
// slots and timeout semantics.
//
// Two different wait abstractions coexist, exactly as on Windows:
//
//   Nt*Event/Semaphore/Thread  handle-based host objects (host mutex + condvar)
//   Ke*Event/Semaphore         guest-memory KEVENT/KSEMAPHORE records, served
//                              by the dispatcher below (no host object)
//
// This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_apc.h"
#include "guest_heap.h"
#include "guest_kernel.h"
#include "guest_objects.h"
#include "host_runtime.h"
#include "xex_header.h"

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

// telem-72: unbuffered durable channel (darkness.raw). Used by the WMV driver
// watcher below because the ordinary sink is a ring flushed once a second.
void DarkSwitchRawLog(const char* text);

// Mutually recursive imports: the RaisedIrql variants are the same operations.
PPC_FUNC(__imp__KfAcquireSpinLock);
PPC_FUNC(__imp__KfReleaseSpinLock);

namespace {

using namespace DarkRecomp::Platform;

// --------------------------------------------------------------- status codes
constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusUnsuccessful = 0xC0000001u;
constexpr uint32_t kStatusAccessViolation = 0xC0000005u;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusNoMemory = 0xC0000017u;
constexpr uint32_t kStatusNotFound = 0xC0000225u;
constexpr uint32_t kStatusObjectTypeMismatch = 0xC0000024u;
constexpr uint32_t kStatusNotSupported = 0xC00000BBu;
constexpr uint32_t kStatusSemaphoreLimit = 0xC0000047u;

// Win32 wait results, which the guest sees verbatim from NtWait*.
constexpr uint32_t kWaitObject0 = 0x00000000u;
constexpr uint32_t kWaitTimeout = 0x00000102u;
constexpr uint32_t kWaitIoCompletion = 0x000000C0u;

// ------------------------------------------------------- guest memory layout
constexpr uint32_t kThreadObjectOffset = 0xD00;
constexpr uint32_t kTlsOffset = 0xAB0;
constexpr uint32_t kProcessorByteOffset = 0x10C;
constexpr uint32_t kThreadExitCodeOffset = 320;
constexpr uint32_t kThreadStateOffset = 4;

constexpr uint32_t kCurrentThreadHandle = 0xFFFFFFFEu;

// Fixed table sizes. A GuestThread slot is never recycled: the guest keeps
// polling the KTHREAD at pcr+0xd00 after the thread exits, so the slot has to
// stay valid for the life of the process. 128 is far above the thread count the
// title creates; exhausting it is reported as STATUS_NO_MEMORY.
constexpr int kMaxThreads = 128;

// Host (not guest) stack for each worker. The guest stack is the separate
// allocation ExCreateThread hands to the PPC context; this one only has to hold
// the C++ frames of one recompiled call chain.
constexpr uint32_t kHostThreadStack = 0x100000;

constexpr uint32_t kTlsSlotCount = 64;

// FILETIME counts 100 ns intervals from 1601-01-01; the Unix epoch is this many
// seconds later.
constexpr uint64_t kFileTimeEpochOffsetSeconds = 11644473600ull;
constexpr uint64_t kFileTimeTicksPerSecond = 10000000ull;

void logKernel(const char* format, ...) {
    char text[256];
    va_list arguments;
    va_start(arguments, format);
    const int used = std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (used > 0)
        DarkSwitchLog(text);
}

// ------------------------------------------------------------ address space
uint8_t* gBase = nullptr;
uint32_t gArenaSize = 0;
uint32_t gStaticTlsSize = 0;
uint8_t gTlsTemplate[0x200];

inline uint32_t loadGuest32(uint32_t address) {
    return loadBe32(gBase, address);
}

inline void storeGuest32(uint32_t address, uint32_t value) {
    storeBe32(gBase, address, value);
}

// The arena's lowest guest structures are the data-storage region at 0x80000000
// and the memory pools from 0x10000000; nothing the port maps lives below that.
// The pages at the very base of the arena are not readable: telem-57 caught a
// Data Abort (ESR 0x92000007, translation fault L3) reading arena base + 0xD
// from observeVideo's owner-object scan. `guestSpan` previously accepted any
// non-zero address under the arena size, so a garbage word read out of a guest
// object became a host read of the guard page. Reject anything below this floor
// so such a read fails cleanly (readBytes returns false) instead of faulting.
constexpr uint32_t kGuestAddressFloor = 0x10000;

inline bool guestSpan(uint32_t address, uint32_t bytes) {
    return gBase && address >= kGuestAddressFloor && bytes &&
           uint64_t(address) + bytes <= gArenaSize;
}

// ------------------------------------------------------------------- tables
struct GuestThread {
    bool used = false;
    uint32_t hostId = 0;
    uint32_t pcr = 0;
    uint32_t guestAddress = 0;
    uint32_t stackLow = 0;
    uint32_t stackSize = 0;
    uint32_t allocation = 0;
    uint32_t entry = 0;
    uint32_t startup = 0;
    uint32_t argument = 0;
    uint32_t affinity = 0x3F;
    int32_t priority = 0;
    uint32_t suspendCount = 0;
    bool started = false;
    bool paused = false;
    bool exited = false;
    // telem-62: set as the first statement of guestThreadEntry. A started thread
    // whose body never entered is either never scheduled or wedged inside the
    // libnx entry wrapper before it reached us.
    bool bodyEntered = false;
    uint32_t exitCode = 0;
    // 0 while the thread is executing guest code, 1 while it is blocked in a
    // dispatcher wait, 2 while it is blocked on a handle-based object. Read by
    // the stall watchdog to tell a spinning guest loop from a wait that was
    // never signalled.
    uint32_t waitState = 0;
    // Most recent handle the thread tried to wait on. Published through the
    // heartbeat snapshot (raw channel) because a wedged SD log hides the
    // [Sync] lines exactly when a never-signalled handle needs to be identified.
    uint32_t waitHandle = 0;
    // True while the current wait has no deadline (an "infinite" NtWait). A
    // thread parked on one is stuck until someone signals; a thread on a timed
    // wait is merely polling and will wake on its own.
    bool waitInfinite = false;
    KernelObject* object = nullptr;
    HostThread* host = nullptr;
    PPCContext context;
};

constexpr uint32_t kNoResult = 0xFFFFFFFFu;

// Signed 100 ns timeout, parsed once so every recheck uses the same deadline.
struct TimeoutSpec {
    bool infinite = true;
    int64_t ticks = 0;
    uint64_t deadlineHundredNs = 0; // monotonic for relative, FILETIME for absolute
};

struct PendingWait {
    uint32_t objects[64] = {};
    uint32_t count = 0;
    uint32_t kind = 0; // 0 = wait all, 1 = wait any
    TimeoutSpec timeout{};
    uint32_t result = kNoResult;
    bool allWakePending = false;
    bool enrolled = false;
    PendingWait* next = nullptr;
};

GuestThread gThreads[kMaxThreads];
PendingWait* gPendingWaits = nullptr;

uint64_t gTlsBitmap = 0;

HostMutex* gDispatcherMutex = nullptr;
HostCondVar* gDispatcherCondition = nullptr;
uint32_t gDispatcherWaiters = 0;
uint32_t gThreadCreateLogs = 0;
// telem-59: why do the suspended WMV decoder threads (flags&1) never start?
// Log every resume attempt and every host-thread start, plus running totals the
// heartbeat can show, so a missing/ failing resume is visible without guesswork.
uint32_t gThreadStartLogs = 0;
uint32_t gThreadResumeLogs = 0;
std::atomic<uint32_t> gThreadsStarted{0};
std::atomic<uint32_t> gResumeCalls{0};
// telem-61: host threads that actually entered guestThreadEntry. A thread
// created and started ("host=ok") whose body never runs (paused before its
// first instruction, or never scheduled) leaves this short by one.
std::atomic<uint32_t> gWorkerBodies{0};
uint32_t gThreadSuspendLogs = 0;
uint32_t gWaitLogs = 0;
uint32_t gEventLogs = 0;
uint32_t gApcDeliveryLogs = 0;
uint64_t gWaitCount = 0;
uint64_t gDispatcherWaitCount = 0;

// One-letter object tag for the wait logs: E event, e auto-reset event,
// L notification listener, S semaphore, T thread, F file, ? unknown.
char objectTypeLetter(ObjectType type, bool listener) {
    if (listener)
        return 'L';
    switch (type) {
        case ObjectType::Event:
            return 'E';
        case ObjectType::Semaphore:
            return 'S';
        case ObjectType::Thread:
            return 'T';
        case ObjectType::File:
            return 'F';
        default:
            return '?';
    }
}

class KernelGuard {
public:
    KernelGuard() { lockGuestObjects(); }
    ~KernelGuard() { unlockGuestObjects(); }
    KernelGuard(const KernelGuard&) = delete;
    KernelGuard& operator=(const KernelGuard&) = delete;
};

// ---------------------------------------------------------------------- time
uint64_t currentFileTime() {
    timespec now{};
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        return 0;
    return (uint64_t(now.tv_sec) + kFileTimeEpochOffsetSeconds) * kFileTimeTicksPerSecond +
           uint64_t(now.tv_nsec) / 100ull;
}

uint64_t monotonicHundredNs() {
    return hostMonotonicNanoseconds() / 100ull;
}

// Same reading as runtime/native/dispatcher.cpp: negative is relative, positive
// is an absolute FILETIME, absent means wait forever.
TimeoutSpec parseTimeout(uint32_t pointer) {
    TimeoutSpec timeout{};
    if (!pointer || !guestSpan(pointer, 8))
        return timeout;

    const uint64_t raw = (uint64_t(loadGuest32(pointer)) << 32) | loadGuest32(pointer + 4);
    timeout.ticks = int64_t(raw);
    timeout.infinite = false;
    if (timeout.ticks < 0) {
        const uint64_t interval = uint64_t(-(timeout.ticks + 1)) + 1;
        const uint64_t start = monotonicHundredNs();
        timeout.deadlineHundredNs =
            interval > UINT64_MAX - start ? UINT64_MAX : start + interval;
    } else {
        timeout.deadlineHundredNs = uint64_t(timeout.ticks);
    }
    return timeout;
}

uint64_t remainingNanoseconds(const TimeoutSpec& timeout) {
    if (timeout.infinite)
        return UINT64_MAX;
    const uint64_t now = timeout.ticks < 0 ? monotonicHundredNs() : currentFileTime();
    if (timeout.deadlineHundredNs <= now)
        return 0;
    const uint64_t remaining = timeout.deadlineHundredNs - now;
    // Clamp instead of overflowing: anything above ~584 years is "forever".
    return remaining > UINT64_MAX / 100ull ? UINT64_MAX : remaining * 100ull;
}

bool timeoutExpired(const TimeoutSpec& timeout) {
    return !timeout.infinite && remainingNanoseconds(timeout) == 0;
}

// ---------------------------------------------------------- thread registry
GuestThread* findThreadByHostId(uint32_t id) {
    for (GuestThread& thread : gThreads) {
        if (thread.used && thread.hostId == id)
            return &thread;
    }
    return nullptr;
}

GuestThread* currentGuestThread() {
    return findThreadByHostId(hostCurrentThreadId());
}

// Marks the calling thread as blocked for the duration of the scope so the
// watchdog can report which wait a stalled thread is sitting in. `infinite`
// records whether the wait has no deadline, so the heartbeat can tell a genuine
// deadlock from a poll that will time out on its own.
struct WaitStateGuard {
    GuestThread* thread;
    WaitStateGuard(uint32_t state, bool infinite) : thread(currentGuestThread()) {
        if (thread) {
            thread->waitState = state;
            thread->waitInfinite = infinite;
        }
    }
    ~WaitStateGuard() {
        if (thread) {
            thread->waitState = 0;
            thread->waitInfinite = false;
        }
    }
};

// The thread batch's view of the shared handle table: the calling thread is
// also reachable through the Windows 0xFFFFFFFE pseudo-handle.
KernelObject* objectForHandle(uint32_t handle) {
    if (handle == kCurrentThreadHandle) {
        GuestThread* thread = currentGuestThread();
        return thread ? thread->object : nullptr;
    }
    return findGuestHandleObject(handle);
}

// ---------------------------------------------------------------- dispatcher
bool validDispatcherObject(uint32_t address) {
    if ((address & 3) || !guestSpan(address, 16))
        return false;
    const uint8_t type = gBase[address];
    const uint32_t state = loadGuest32(address + 4);
    if (type == 0 || type == 1)
        return state <= 1;
    if (type != 5 || !guestSpan(address, 20))
        return false;
    const int32_t limit = int32_t(loadGuest32(address + 16));
    return limit > 0 && state <= uint32_t(limit);
}

void consumeDispatcherObject(uint32_t address) {
    if (gBase[address] == 1)
        storeGuest32(address + 4, 0);
    else if (gBase[address] == 5)
        storeGuest32(address + 4, loadGuest32(address + 4) - 1);
}

// The address, not the object, is the identity: the guest can place an event in
// any writable guest memory and later reuse that memory for another one.
void satisfyWaiters(uint32_t address, bool newlySignaled) {
    for (PendingWait* wait = gPendingWaits; wait; wait = wait->next) {
        if (wait->result != kNoResult)
            continue;
        // A waiter whose host thread has not run since its deadline must not
        // consume a signal: retire it here and leave the object for live waits.
        if (wait->enrolled && timeoutExpired(wait->timeout)) {
            if (!wait->allWakePending)
                wait->result = kWaitTimeout;
            continue;
        }
        if (wait->kind == 0 && wait->count > 1) {
            // A newly signaled member wakes wait-all for a recheck without
            // reserving any object. Partial readiness counts.
            if (newlySignaled) {
                for (uint32_t i = 0; i < wait->count; ++i) {
                    if (wait->objects[i] == address) {
                        wait->allWakePending = true;
                        break;
                    }
                }
            }
            continue;
        }
        for (uint32_t i = 0; i < wait->count; ++i) {
            if (wait->objects[i] != address)
                continue;
            consumeDispatcherObject(address);
            wait->result = i;
            if (!loadGuest32(address + 4))
                return;
            break;
        }
    }
}

void enrollWait(PendingWait* wait) {
    if (wait->enrolled)
        return;
    wait->next = gPendingWaits;
    gPendingWaits = wait;
    wait->enrolled = true;
    ++gDispatcherWaiters;
}

void retireWait(PendingWait* wait) {
    if (!wait->enrolled)
        return;
    PendingWait** link = &gPendingWaits;
    while (*link) {
        if (*link == wait) {
            *link = wait->next;
            wait->next = nullptr;
            wait->enrolled = false;
            if (gDispatcherWaiters)
                --gDispatcherWaiters;
            return;
        }
        link = &(*link)->next;
    }
    wait->enrolled = false;
}

uint32_t waitDispatcherObjects(const uint32_t* objects, uint32_t count, uint32_t kind,
                               uint32_t alertable, uint32_t timeoutPointer) {
    if (!count || count > 64 || kind > 1)
        return kStatusInvalidParameter;
    if (alertable)
        return kStatusNotSupported; // guest APC delivery is not implemented
    if (timeoutPointer && !guestSpan(timeoutPointer, 8))
        return kStatusInvalidParameter;

    if (!gDispatcherMutex)
        return kStatusNotSupported;

    const TimeoutSpec timeout = parseTimeout(timeoutPointer);
    const WaitStateGuard waitState(1, timeout.infinite);
    {
        GuestThread* self = currentGuestThread();
        if (self)
            self->waitHandle = count ? objects[0] : 0;
    }

    hostMutexLock(gDispatcherMutex);
    for (uint32_t i = 0; i < count; ++i) {
        if (!validDispatcherObject(objects[i])) {
            hostMutexUnlock(gDispatcherMutex);
            return kStatusInvalidParameter;
        }
        for (uint32_t j = 0; j < i; ++j) {
            if (objects[i] == objects[j]) {
                hostMutexUnlock(gDispatcherMutex);
                return kStatusInvalidParameter;
            }
        }
    }

    PendingWait wait{};
    wait.count = count;
    wait.kind = kind;
    wait.timeout = timeout;
    for (uint32_t i = 0; i < count; ++i)
        wait.objects[i] = objects[i];

    for (;;) {
        if (wait.result != kNoResult) {
            const uint32_t result = wait.result;
            retireWait(&wait);
            hostMutexUnlock(gDispatcherMutex);
            return result;
        }
        // Once blocked, expiry wins over a signal that arrives afterwards.
        if (wait.enrolled && timeoutExpired(timeout) && !wait.allWakePending) {
            retireWait(&wait);
            hostMutexUnlock(gDispatcherMutex);
            return kWaitTimeout;
        }

        uint32_t first = count;
        bool all = true;
        for (uint32_t i = 0; i < count; ++i) {
            if (loadGuest32(objects[i] + 4)) {
                if (first == count)
                    first = i;
            } else {
                all = false;
            }
        }
        if (kind == 1 && first != count) {
            consumeDispatcherObject(objects[first]);
            retireWait(&wait);
            hostMutexUnlock(gDispatcherMutex);
            return first;
        }
        if (kind == 0 && all) {
            for (uint32_t i = 0; i < count; ++i)
                consumeDispatcherObject(objects[i]);
            retireWait(&wait);
            hostMutexUnlock(gDispatcherMutex);
            return kWaitObject0;
        }
        wait.allWakePending = false;

        uint64_t nanoseconds = UINT64_MAX;
        if (!timeout.infinite) {
            nanoseconds = remainingNanoseconds(timeout);
            // Absolute waits recheck the wall clock, so cap the sleep.
            if (timeout.ticks > 0 && nanoseconds > 100000000ull)
                nanoseconds = 100000000ull;
            if (!nanoseconds) {
                retireWait(&wait);
                hostMutexUnlock(gDispatcherMutex);
                return kWaitTimeout;
            }
        }
        ++gDispatcherWaitCount;
        if (gDispatcherWaitCount <= 16) {
            logKernel("[Sync] dispatcher wait count=%u kind=%u timeout=%s ticks=%lld\n",
                      count, kind, timeout.infinite ? "infinite" : "finite",
                      static_cast<long long>(timeout.ticks));
        }
        enrollWait(&wait);
        hostCondVarWait(gDispatcherCondition, gDispatcherMutex, nanoseconds);
    }
}

// ------------------------------------------------------------------- objects
// State lives under the object mutex so a waiter cannot miss a wake between
// testing the state and blocking on the condition.
uint32_t exchangeEventState(KernelObject* object, uint32_t value, bool notify) {
    hostMutexLock(object->mutex);
    const uint32_t previous = object->state;
    object->state = value;
    if (notify)
        hostCondVarNotifyAll(object->condition);
    hostMutexUnlock(object->mutex);
    return previous;
}

// Consumes one count on a successful wait, exactly like WaitForSingleObject:
// auto-reset events clear, semaphores count down, manual-reset events and
// thread objects stay signalled.
void consumeKernelObject(KernelObject* object) {
    if (object->type == ObjectType::Event && !object->manualReset)
        object->state = 0;
    else if (object->type == ObjectType::Semaphore && object->state)
        --object->state;
}

uint32_t waitKernelObject(KernelObject* object, uint32_t timeoutPointer) {
    if (!object)
        return kStatusInvalidHandle;
    if (timeoutPointer && !guestSpan(timeoutPointer, 8))
        return kStatusInvalidParameter;

    const TimeoutSpec timeout = parseTimeout(timeoutPointer);
    hostMutexLock(object->mutex);
    const WaitStateGuard waitState(2, timeout.infinite);
    for (;;) {
        if (object->state) {
            consumeKernelObject(object);
            hostMutexUnlock(object->mutex);
            return kWaitObject0;
        }
        uint64_t nanoseconds = UINT64_MAX;
        if (!timeout.infinite) {
            nanoseconds = remainingNanoseconds(timeout);
            if (timeout.ticks > 0 && nanoseconds > 100000000ull)
                nanoseconds = 100000000ull;
            if (!nanoseconds) {
                hostMutexUnlock(object->mutex);
                return kWaitTimeout;
            }
        }
        hostCondVarWait(object->condition, object->mutex, nanoseconds);
    }
}

// Non-blocking signaled test that consumes the object exactly like a successful
// wait. Win32 WaitForSingleObjectEx tests the dispatcher object before it
// alerts, so a signaled object completes the wait and leaves any queued APC
// untouched; nativeTimedWait's zero-timeout probe relies on the same order.
bool tryConsumeSignaledKernelObject(KernelObject* object) {
    if (!object)
        return false;
    hostMutexLock(object->mutex);
    const bool signaled = object->state != 0;
    if (signaled)
        consumeKernelObject(object);
    hostMutexUnlock(object->mutex);
    return signaled;
}

// ---------------------------------------------------------------------- TLS
uint32_t dynamicTlsAddress(const PPCContext& ctx) {
    return loadGuest32(ctx.r13.u32) + gStaticTlsSize;
}

void clearTlsSlot(uint32_t index) {
    for (GuestThread& thread : gThreads) {
        if (!thread.used)
            continue;
        const uint32_t address = thread.pcr + kTlsOffset + gStaticTlsSize + index * 4;
        if (guestSpan(address, 4))
            storeGuest32(address, 0);
    }
}

// -------------------------------------------------------------- thread start
void publishThreadExit(GuestThread* thread, uint32_t code) {
    if (!thread)
        return;
    thread->exitCode = code;
    thread->exited = true;

    if (thread->guestAddress) {
        // The join poller reports 259 while the low byte at +4 is zero and the
        // code at +320 otherwise; publish the code first.
        storeGuest32(thread->guestAddress + kThreadExitCodeOffset, code);
        const uint32_t state = loadGuest32(thread->guestAddress + kThreadStateOffset);
        storeGuest32(thread->guestAddress + kThreadStateOffset, (state & 0xffffff00u) | 1u);
    }

    if (thread->object) {
        hostMutexLock(thread->object->mutex);
        thread->object->state = 1;
        hostCondVarNotifyAll(thread->object->condition);
        hostMutexUnlock(thread->object->mutex);
    }

    // A guest KeWait* on the thread object must observe the wake as well.
    if (gDispatcherMutex) {
        hostMutexLock(gDispatcherMutex);
        hostCondVarNotifyAll(gDispatcherCondition);
        hostMutexUnlock(gDispatcherMutex);
    }
}

void* guestThreadEntry(void* raw) {
    auto* thread = static_cast<GuestThread*>(raw);
    thread->bodyEntered = true;
    gWorkerBodies.fetch_add(1, std::memory_order_relaxed);
    thread->context.fpscr.loadFromHost();

    logKernel("[Thread] worker start tid=%u entry=0x%08X argument=0x%08X\n", thread->hostId,
              thread->entry, thread->argument);

    if (thread->startup) {
        thread->context.r3.u64 = thread->entry;
        thread->context.r4.u64 = thread->argument;
        PPCSafeIndirect(thread->context, gBase, thread->startup);
    } else {
        thread->context.r3.u64 = thread->argument;
        PPCSafeIndirect(thread->context, gBase, thread->entry);
    }

    const uint32_t result = thread->context.r3.u32;
    publishThreadExit(thread, result);
    logKernel("[Thread] worker exit tid=%u entry=0x%08X result=%u\n", thread->hostId,
              thread->entry, result);
    return nullptr;
}

// ---------------------------------------------------------------- watchdog
// The Windows runtime shows a stalled guest in the log: a thread that stops
// producing output is visibly stuck. The port has no such signal, so this
// sampler stands in for it. Once a second it snapshots every live guest
// thread's dispatch counters; a thread that entered fewer than 64 guest
// functions in three consecutive samples is reported with its last function,
// LR, stack pointer and the tail of its call trace. Every fifth sample it also
// dumps the trace of any thread that is running but not calling into HLE, so a
// guest-side spin (invisible in the log by definition) is exposed too. Reading
// the context while the thread writes it is a benign race for a diagnostic:
// only the values are needed, not exact consistency.
constexpr uint32_t kWatchdogStallEntries = 64;
constexpr uint32_t kWatchdogStallSamples = 3;
constexpr uint32_t kWatchdogReportInterval = 30;
constexpr uint32_t kWatchdogTraceInterval = 5;

struct WatchdogSlot {
    bool primed = false;
    uint32_t traceIndex = 0;
    uint32_t stalls = 0;
    uint32_t sinceReport = 0;
};

WatchdogSlot gWatchdog[kMaxThreads];
bool gWatchdogActive = false;
// Guest functions entered across all threads during the most recent one-second
// watchdog sample. Published through the heartbeat because a parked guest
// produces no log lines, and this is the only signal that separates "waiting"
// from "the process is gone".
uint32_t gWatchdogEntries = 0;
// Completed watchdog samples. Published so the heartbeat can prove the watchdog
// thread is still alive when the log itself stops producing lines.
volatile uint32_t gWatchdogTicks = 0;
// Where in the tick the watchdog last was: 0 sleeping, 1 tick started, 2 thread
// loop done, 3 [Beat] logged. Published before any logging so the heartbeat can
// report the exact step a wedged watchdog stopped at.
volatile uint32_t gWatchdogPhase = 0;
// Loop iterations completed by the watchdog, incremented before the active
// check so a hang in the sleep is distinguishable from a skipped tick.
volatile uint32_t gWatchdogLoops = 0;

void logThreadTrace(const char* tag, const GuestThread& thread, uint32_t entries) {
    char tail[256] = {};
    uint32_t written = 0;
    const uint32_t index = thread.context.traceIndex;
    const uint32_t begin = index > 12 ? index - 12 : 0;
    for (uint32_t j = 0; j < 12; ++j) {
        if (written >= sizeof(tail) - 12)
            break;
        const uint32_t address = thread.context.trace[(begin + j) & 63];
        written += uint32_t(std::snprintf(tail + written, sizeof(tail) - written,
                                          "%s%08X", j ? " " : "", address));
    }
    logKernel("[%s] tid=%u state=%u entries=%u fn=0x%08X lr=0x%08X sp=0x%08X trace=%s\n",
              tag, thread.hostId, thread.waitState, entries, thread.context.lastFunction,
              uint32_t(thread.context.lr), thread.context.r1.u32, tail);
}

void* watchdogMain(void*) {
    uint32_t tick = 0;
    for (;;) {
        hostSleepNanoseconds(1000000000ull);
        // Incremented before the active check, so a frozen `wl` with a frozen
        // `wt` means the sleep itself never returned, while a rising `wl` means
        // the loop is running but skipping (gWatchdogActive cleared).
        gWatchdogLoops = gWatchdogLoops + 1;
        if (!gWatchdogActive)
            continue;
        ++tick;
        // Publish liveness before any logging: if a log call ever wedges again,
        // a rising tick count with a frozen ring cursor proves the watchdog
        // itself is fine and the sink is the problem.
        gWatchdogTicks = tick;
        gWatchdogPhase = 1;
        const bool traceSample = (tick % kWatchdogTraceInterval) == 0;
        uint32_t live = 0;
        uint32_t running = 0;
        uint32_t totalEntries = 0;
        for (int i = 0; i < kMaxThreads; ++i) {
            GuestThread& thread = gThreads[i];
            WatchdogSlot& slot = gWatchdog[i];
            if (!thread.used || !thread.started || thread.exited) {
                slot = WatchdogSlot{};
                continue;
            }
            ++live;
            const uint32_t index = thread.context.traceIndex;
            if (!slot.primed) {
                slot.primed = true;
                slot.traceIndex = index;
                continue;
            }
            const uint32_t entries = index - slot.traceIndex;
            slot.traceIndex = index;
            totalEntries += entries;

            // Sample every live thread, running or blocked: a thread that never
            // calls into HLE produces no log at all, and this is the only way
            // to see where it is.
            if (traceSample)
                logThreadTrace("Trace", thread, entries);

            if (thread.waitState == 0)
                ++running;

            if (entries >= kWatchdogStallEntries) {
                slot.stalls = 0;
                slot.sinceReport = 0;
                continue;
            }
            if (slot.stalls < kWatchdogStallSamples)
                ++slot.stalls;
            if (slot.stalls < kWatchdogStallSamples)
                continue;
            if (slot.sinceReport) {
                --slot.sinceReport;
                continue;
            }
            slot.sinceReport = kWatchdogReportInterval;
            if (!traceSample)
                logThreadTrace("Stall", thread, entries);
        }
        gWatchdogPhase = 2;
        logKernel("[Beat] tick=%u live=%u running=%u\n", tick, live, running);
        gWatchdogPhase = 3;
        gWatchdogEntries = totalEntries;
        gWatchdogPhase = 0;
    }
    return nullptr;
}

void startWatchdog() {
    gWatchdogActive = true;
    // Above the guest threads (0x2C). At equal priority the spinning engine
    // thread starved the watchdog completely: its tick counter and even its
    // sleep loop froze, while the 0x27 heartbeat kept beating.
    HostThread* thread = hostThreadCreatePriority(watchdogMain, nullptr, 0x4000, 0x27);
    if (!thread) {
        gWatchdogActive = false;
        logKernel("[Stall] watchdog thread unavailable\n");
        return;
    }
    if (!hostThreadStart(thread))
        logKernel("[Stall] watchdog thread failed to start\n");
}

// Memory::initThreadStorage: PCR at pcr, static TLS at pcr+0xab0, KTHREAD at
// pcr+0xd00 with the four fields the Xbox kernel exposes there. Split from the
// GuestThread wrapper because the audio render worker also needs a PCR/TLS pair
// but is not a guest thread with a slot and a handle.
void initThreadStorageRange(uint32_t pcr, uint32_t stackLow, uint32_t stackSize, uint32_t id) {
    const uint32_t tls = pcr + kTlsOffset;
    const uint32_t object = pcr + kThreadObjectOffset;
    std::memset(gBase + pcr, 0, 0x1000);
    if (gStaticTlsSize)
        std::memcpy(gBase + tls, gTlsTemplate, gStaticTlsSize);
    storeGuest32(pcr, tls);
    storeGuest32(pcr + 0x100, object);
    storeGuest32(object + 0x5C, stackLow + stackSize);
    storeGuest32(object + 0x60, stackLow);
    storeGuest32(object + 0x68, tls);
    storeGuest32(object + 0x14C, id);
}

void initThreadStorage(GuestThread* thread, uint32_t id) {
    initThreadStorageRange(thread->pcr, thread->stackLow, thread->stackSize, id);
}

GuestThread* allocateThread() {
    for (GuestThread& thread : gThreads) {
        if (thread.used)
            continue;
        thread = GuestThread{};
        thread.used = true;
        return &thread;
    }
    return nullptr;
}

bool startGuestThread(GuestThread* thread) {
    if (!thread || !thread->host || thread->exited)
        return false;
    if (thread->started)
        return true;
    const bool started = hostThreadStart(thread->host);
    if (gThreadStartLogs < 48) {
        ++gThreadStartLogs;
        logKernel("[Thread] start tid=%u entry=0x%08X host=%s\n", thread->hostId, thread->entry,
                  started ? "ok" : "FAIL");
    }
    if (!started)
        return false;
    thread->started = true;
    gThreadsStarted.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool resumeGuestThread(GuestThread* thread) {
    if (!thread || !thread->host || thread->exited)
        return false;
    if (!thread->started)
        return startGuestThread(thread);
    if (!thread->paused)
        return true; // ResumeThread on a running thread is a successful no-op
    if (!hostThreadResume(thread->host))
        return false;
    thread->paused = false;
    return true;
}

// -------------------------------------------------------- audio render worker
// Mirrors AudioRenderDriver in runtime/native/audio_driver.cpp. The reference
// runs the guest's registered render callback on a dedicated host thread once
// per PCM quantum; the callback fills a frame and the guest submits it through
// XAudioSubmitRenderDriverFrame. Without that thread the engine's audio
// producer parks forever and the frame loop stops at the menu boundary, which
// is exactly where the port stalls. There is no host audio device yet, so the
// callback's output is discarded, like the renderer is not presented.
constexpr uint32_t kAudioWorkerStackSize = 0x10000;
constexpr uint32_t kAudioTokenBase = 0x44400000u;
// 48 kHz at 256 frames per submit: one callback every ~5.33 ms.
constexpr uint64_t kAudioCallbackNanoseconds = 1000000000ull * 256 / 48000;

struct AudioRenderWorker {
    bool used = false;
    uint32_t token = 0;
    uint32_t callback = 0;
    uint32_t argCell = 0;
    uint32_t stackAlloc = 0;
    PPCContext context;
    HostThread* host = nullptr;
    volatile bool stop = false;
    uint32_t callbacks = 0;
};

AudioRenderWorker gAudioWorker;

void* audioRenderWorkerMain(void* raw) {
    auto* worker = static_cast<AudioRenderWorker*>(raw);
    worker->context.fpscr.loadFromHost();
    logKernel("[Audio] render worker start callback=0x%08X arg=0x%08X\n", worker->callback,
              worker->argCell);
    while (!worker->stop) {
        worker->context.r3.u64 = worker->argCell;
        PPCSafeIndirect(worker->context, gBase, worker->callback);
        const uint32_t count = ++worker->callbacks;
        if (count == 1 || (count % 600) == 0)
            logKernel("[Audio] render callback count=%u\n", count);
        hostSleepNanoseconds(kAudioCallbackNanoseconds);
    }
    logKernel("[Audio] render worker stop callbacks=%u\n", worker->callbacks);
    return nullptr;
}

} // namespace

namespace DarkRecomp::Platform {

// Called by the Horizon image loader after it has installed the main thread's
// PCR, TLS and KTHREAD. The Windows runtime reaches the same state through
// Memory::initThread + the lazy registration in object(0xFFFFFFFE).
void initializeGuestKernel(uint8_t* base, uint32_t arenaSize, const uint8_t* tlsTemplate,
                           uint32_t tlsSize, uint32_t mainPcr, uint32_t mainStackLow,
                           uint32_t mainStackSize) {
    gBase = base;
    gArenaSize = arenaSize;
    gStaticTlsSize = tlsSize > sizeof(gTlsTemplate) ? sizeof(gTlsTemplate) : tlsSize;
    if (tlsTemplate && gStaticTlsSize)
        std::memcpy(gTlsTemplate, tlsTemplate, gStaticTlsSize);

    gDispatcherMutex = hostMutexCreate();
    gDispatcherCondition = hostCondVarCreate();

    GuestThread& main = gThreads[0];
    main = GuestThread{};
    main.used = true;
    main.hostId = hostCurrentThreadId();
    main.pcr = mainPcr;
    main.stackLow = mainStackLow;
    main.stackSize = mainStackSize;
    main.guestAddress = mainPcr + kThreadObjectOffset;
    main.affinity = 0x3F;
    main.started = true;
    main.suspendCount = 0;

    lockGuestObjects();
    KernelObject* object = allocateGuestObject(ObjectType::Thread);
    if (object) {
        object->guestAddress = main.guestAddress;
        object->thread = &main;
        main.object = object;
        // No handle: like Windows, the main thread is only reachable through
        // the 0xFFFFFFFE pseudo-handle, so the first guest handle stays
        // 0x40000000.
    }
    unlockGuestObjects();

    logKernel("[Thread] main tid=%u pcr=0x%08X stack=0x%08X..0x%08X tls=%u bytes\n", main.hostId,
              mainPcr, mainStackLow, mainStackLow + mainStackSize, gStaticTlsSize);

    startWatchdog();
}

bool guestArenaSpan(uint32_t address, uint32_t bytes) {
    return guestSpan(address, bytes);
}

PPCContext* mainThreadContext() {
    return &gThreads[0].context;
}

uint32_t currentGuestTrace(uint32_t* last, uint32_t* trace, uint32_t count) {
    const GuestThread* thread = currentGuestThread();
    if (!thread)
        return 0;
    if (last)
        *last = thread->context.lastFunction;
    if (!trace || !count)
        return 0;
    const uint32_t index = thread->context.traceIndex;
    const uint32_t available = index < 64 ? index : 64;
    const uint32_t written = available < count ? available : count;
    // Oldest of the retained entries first, ending with the most recent call.
    for (uint32_t i = 0; i < written; ++i)
        trace[i] = thread->context.trace[(index - written + i) & 63];
    return written;
}

uint32_t guestThreadSnapshot(uint32_t* hostIds, uint32_t* lastFunctions, uint32_t* waitStates,
                             uint32_t* waitHandles, uint32_t* waitInfinite, uint32_t max) {
    uint32_t written = 0;
    for (const GuestThread& thread : gThreads) {
        if (!thread.used || !thread.started || thread.exited)
            continue;
        if (written < max) {
            if (hostIds)
                hostIds[written] = thread.hostId;
            if (lastFunctions)
                lastFunctions[written] = thread.context.lastFunction;
            if (waitStates)
                waitStates[written] = thread.waitState;
            if (waitHandles)
                waitHandles[written] = thread.waitHandle;
            if (waitInfinite)
                waitInfinite[written] = thread.waitInfinite ? 1u : 0u;
        }
        ++written;
    }
    return written;
}

uint64_t guestHandleWaitCount() {
    return gWaitCount;
}

uint64_t guestDispatcherWaitCount() {
    return gDispatcherWaitCount;
}

uint32_t guestWatchdogEntries() {
    return gWatchdogEntries;
}

// telem-59: thread-start / resume accounting for the suspended WMV decoder
// threads. `started` counts host threads actually launched; `resumes` counts
// every KeResumeThread/NtResumeThread call from the guest.
uint32_t guestThreadsStarted() {
    return gThreadsStarted.load(std::memory_order_relaxed);
}

uint32_t guestThreadResumeCalls() {
    return gResumeCalls.load(std::memory_order_relaxed);
}

// telem-61: host threads that reached guestThreadEntry. Should equal
// guestThreadsStarted() minus any thread paused before its first instruction.
uint32_t guestWorkerBodies() {
    return gWorkerBodies.load(std::memory_order_relaxed);
}

// telem-62: probe the first started guest thread whose body never ran. Pausing
// it and dumping its context tells "never executed" (lr==0) from "wedged inside
// the libnx entry wrapper" (lr!=0). Runs a bounded number of times so a thread
// that is legitimately paused later is not disturbed repeatedly.
uint32_t guestProbeStuckThread(char* out, uint32_t size) {
    static uint32_t probes = 0;
    if (probes >= 24)
        return 0;
    for (GuestThread& thread : gThreads) {
        if (!thread.used || !thread.started || thread.exited || thread.bodyEntered)
            continue;
        // telem-62c: the main thread (gThreads[0]) is marked started but has no
        // host slot of its own -- it *is* the host's current thread. Probing it
        // dereferences a null HostThread and faults (far=0x28). Only threads with
        // a real host slot can be inspected.
        if (!thread.host)
            continue;
        ++probes;
        const bool libnxRan = hostThreadEnteredLibnx(thread.host);
        const uint32_t prio = hostThreadPriorityOf(thread.host);
        std::snprintf(out, size, "[Stuck] #%u tid=%u prio=%u libnxRan=%u\n", probes, thread.hostId,
                      prio, libnxRan ? 1u : 0u);
        return 1;
    }
    return 0;
}

uint32_t guestWatchdogTicks() {
    return gWatchdogTicks;
}

uint32_t guestWatchdogPhase() {
    return gWatchdogPhase;
}

uint32_t guestWatchdogLoops() {
    return gWatchdogLoops;
}

uint32_t guestThreadTraceBySlot(uint32_t slot, uint32_t* last, uint32_t* trace, uint32_t count) {
    if (slot >= kMaxThreads)
        return 0;
    const GuestThread& thread = gThreads[slot];
    if (!thread.used)
        return 0;
    if (last)
        *last = thread.context.lastFunction;
    if (!trace || !count)
        return 0;
    const uint32_t index = thread.context.traceIndex;
    const uint32_t available = index < 64 ? index : 64;
    const uint32_t written = available < count ? available : count;
    for (uint32_t i = 0; i < written; ++i)
        trace[i] = thread.context.trace[(index - written + i) & 63];
    return written;
}

KernelObject* guestObjectForHandle(uint32_t handle) {
    return objectForHandle(handle);
}

uint32_t guestDescribeHandle(uint32_t handle, char* buffer, uint32_t size) {
    if (!buffer || !size)
        return 0;
    buffer[0] = '\0';
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
        if (!object)
            return uint32_t(std::snprintf(buffer, size, "none"));
        // Copied out under the guard: `object` is a pool slot that may be reused
        // once its last reference closes.
        const char letter = objectTypeLetter(object->type, object->listener);
        const uint32_t state = object->state;
        const uint32_t limit = object->limit;
        const uint32_t refs = object->references;
        const bool manual = object->manualReset;
        const bool referenced = object->referenced;
        return uint32_t(std::snprintf(buffer, size, "%c state=%u limit=%u refs=%u manual=%u iref=%u",
                                      letter, state, limit, refs, manual ? 1u : 0u,
                                      referenced ? 1u : 0u));
    }
}

uint32_t audioRenderRegister(uint32_t guestCallback, uint32_t rawArgument, uint32_t driverOut) {
    // HRESULT-shaped returns, as the XAudio2 render-driver imports are HRESULT.
    constexpr uint32_t kHrBusy = 0x800700AAu; // HRESULT_FROM_WIN32(ERROR_BUSY)
    if (!guestCallback || !guestSpan(driverOut, 4))
        return kStatusInvalidParameter;
    if (gAudioWorker.used)
        return kHrBusy;
    AudioRenderWorker& worker = gAudioWorker;
    worker = AudioRenderWorker{};
    const uint32_t stack = stackPool().allocate(kAudioWorkerStackSize + 0x2000, 0x1000);
    if (!stack)
        return kStatusNoMemory;
    // The Windows allocator hands out freshly committed (zeroed) pages.
    std::memset(gBase + stack, 0, kAudioWorkerStackSize + 0x2000);
    const uint32_t argCell = virtualPool().allocate(4, 4);
    if (!argCell) {
        stackPool().release(stack);
        worker = AudioRenderWorker{};
        return kStatusNoMemory;
    }
    storeGuest32(argCell, rawArgument);
    initThreadStorageRange(stack, stack + 0x2000, kAudioWorkerStackSize, 0);
    worker.callback = guestCallback;
    worker.argCell = argCell;
    worker.stackAlloc = stack;
    worker.context = PPCContext{};
    worker.context.r13.u64 = stack;
    worker.context.r1.u64 = stack + 0x2000 + kAudioWorkerStackSize - 0x100;
    worker.host = hostThreadCreate(audioRenderWorkerMain, &worker, kHostThreadStack);
    if (!worker.host) {
        virtualPool().release(argCell);
        stackPool().release(stack);
        worker = AudioRenderWorker{};
        return kStatusNoMemory;
    }
    worker.used = true;
    worker.token = kAudioTokenBase | 1u;
    storeGuest32(driverOut, worker.token);
    storeGuest32(stack + kThreadObjectOffset + 0x14C, hostThreadId(worker.host));
    if (!hostThreadStart(worker.host)) {
        worker.used = false;
        hostThreadClose(worker.host);
        virtualPool().release(argCell);
        stackPool().release(stack);
        worker = AudioRenderWorker{};
        return kStatusUnsuccessful;
    }
    return kStatusSuccess;
}

uint32_t audioRenderUnregister(uint32_t token) {
    if (!gAudioWorker.used || (token && token != gAudioWorker.token))
        return kStatusInvalidParameter;
    AudioRenderWorker& worker = gAudioWorker;
    // Stop before joining so the worker leaves its loop instead of being closed
    // while it runs guest code.
    worker.stop = true;
    if (worker.host) {
        hostThreadWait(worker.host);
        hostThreadClose(worker.host);
        worker.host = nullptr;
    }
    if (worker.argCell)
        virtualPool().release(worker.argCell);
    if (worker.stackAlloc)
        stackPool().release(worker.stackAlloc);
    worker = AudioRenderWorker{};
    return kStatusSuccess;
}

uint32_t audioRenderSubmit(uint32_t token) {
    if (!gAudioWorker.used || token != gAudioWorker.token)
        return kStatusInvalidParameter;
    return kStatusSuccess;
}

// ------------------------------------------------------ telem-66 detached call
// The movie widget drives the WMV player through the per-frame pump only and
// never dispatches start (vt+84 = sub_828E5570). start is a blocking loop and
// the only path that also resumes the reader worker (player+276) and runs the
// player's clock/seek setup (vt+20/+180..192), so without it the .wmv is opened
// but never read. Run start once on its own host thread -- the same way the
// guest would enter it from a worker: a fresh guest stack, PCR and TLS, just
// enough context to execute guest code.
constexpr uint32_t kDetachedCallStackSize = 0x10000;
constexpr uint32_t kDetachedCallSlots = 4;

struct DetachedCall {
    bool used = false;
    uint32_t entry = 0;
    uint32_t self = 0;
    uint32_t argument = 0;
    uint32_t tag = 0;
    uint32_t stackAlloc = 0;
    PPCContext context;
    HostThread* host = nullptr;
};

DetachedCall gDetachedCalls[kDetachedCallSlots];

// telem-72: see wmvWatchMain below.
HostThread* gWmvWatcher = nullptr;
void* wmvWatchMain(void* raw);

void* detachedCallMain(void* raw) {
    auto* call = static_cast<DetachedCall*>(raw);
    call->context.fpscr.loadFromHost();
    logKernel("[Detached] tag=%u enter entry=0x%08X self=0x%08X arg=0x%08X\n", call->tag,
              call->entry, call->self, call->argument);
    PPCSafeIndirect(call->context, gBase, call->entry);
    logKernel("[Detached] tag=%u leave entry=0x%08X r3=0x%08X\n", call->tag, call->entry,
              call->context.r3.u32);
    return nullptr;
}

bool guestSpawnDetachedCall(uint32_t entry, uint32_t self, uint32_t argument, uint32_t stackSize,
                            uint32_t tag) {
    if (!entry || !guestSpan(entry, 4))
        return false;
    if (stackSize < kDetachedCallStackSize)
        stackSize = kDetachedCallStackSize;
    stackSize = (stackSize + 0xFFFu) & ~0xFFFu;
    DetachedCall* call = nullptr;
    for (DetachedCall& candidate : gDetachedCalls) {
        if (!candidate.used) {
            call = &candidate;
            break;
        }
    }
    if (!call)
        return false;
    const uint32_t stack = stackPool().allocate(stackSize + 0x2000, 0x1000);
    if (!stack)
        return false;
    std::memset(gBase + stack, 0, stackSize + 0x2000);
    initThreadStorageRange(stack, stack + 0x2000, stackSize, 0);
    call->entry = entry;
    call->self = self;
    call->argument = argument;
    call->tag = tag;
    call->stackAlloc = stack;
    call->context = PPCContext{};
    call->context.r3.u64 = self;
    call->context.r4.u64 = argument;
    call->context.r13.u64 = stack;
    call->context.r1.u64 = stack + 0x2000 + stackSize - 0x100;
    call->host = hostThreadCreate(detachedCallMain, call, kHostThreadStack);
    if (!call->host) {
        stackPool().release(stack);
        *call = DetachedCall{};
        return false;
    }
    storeGuest32(stack + kThreadObjectOffset + 0x14C, hostThreadId(call->host));
    call->used = true;
    if (!hostThreadStart(call->host)) {
        call->used = false;
        hostThreadClose(call->host);
        stackPool().release(stack);
        *call = DetachedCall{};
        return false;
    }
    // telem-72: the driver can wedge the guest before the next heartbeat, and
    // the heartbeat's single line buffer is already full by the 32-thread dump,
    // so its WMV trace never made it to disk in telem-71. This watcher is an
    // independent host thread that takes no guest lock -- it only reads the
    // driver's own PPCContext ring and writes darkness.raw every 200 ms.
    if (tag == 70u && !gWmvWatcher) {
        gWmvWatcher = hostThreadCreatePriority(wmvWatchMain, nullptr, 0x4000, 0x3B);
        if (gWmvWatcher)
            hostThreadStart(gWmvWatcher);
    }
    return true;
}

// telem-71: the detached start driver is not a guest thread, so the heartbeat's
// thread dump never showed it; `wa=1` alone cannot distinguish "parked in the
// first resume" from "spinning". Its PPCContext still carries lastFunction and
// the same 64-entry call ring the watchdog uses for guest threads, so publish
// those. Reads race with the running thread exactly like the thread-table dumps.
uint32_t guestWmvDriverTrace(uint32_t* last, uint32_t* trace, uint32_t count) {
    for (const DetachedCall& call : gDetachedCalls) {
        if (!call.used || call.entry != 0x828E5570u)
            continue;
        if (last)
            *last = call.context.lastFunction;
        if (!trace || !count)
            return 0;
        const uint32_t index = call.context.traceIndex;
        const uint32_t available = index < 64 ? index : 64;
        const uint32_t written = available < count ? available : count;
        for (uint32_t i = 0; i < written; ++i)
            trace[i] = call.context.trace[(index - written + i) & 63];
        return written;
    }
    return 0;
}

// telem-72: independent sampler for the detached WMV start driver. It must not
// touch any guest lock, because the very failure being diagnosed is the whole
// process freezing right after the driver enters; only svcSleepThread, a plain
// read of the driver's PPCContext and the raw (spinlock-protected) sink are
// used here. Every sample names the parked function plus the last 8 calls.
void* wmvWatchMain(void*) {
    for (;;) {
        hostSleepNanoseconds(200000000ull);
        const DetachedCall* watched = nullptr;
        for (const DetachedCall& call : gDetachedCalls) {
            if (call.used && call.entry == 0x828E5570u) {
                watched = &call;
                break;
            }
        }
        if (!watched)
            continue;
        // Snapshot once so the fields come from the same instant as the ring.
        const PPCContext& c = watched->context;
        const uint32_t last = c.lastFunction;
        const uint32_t lr = uint32_t(c.lr);
        const uint32_t r3 = c.r3.u32;
        const uint32_t sp = c.r1.u32;
        const uint32_t index = c.traceIndex;
        const uint32_t available = index < 24 ? index : 24;
        char text[640];
        int used = std::snprintf(text, sizeof(text),
                                 "[Wmv] drv tag=%u last=%08X lr=%08X r3=%08X sp=%08X idx=%u "
                                 "trace(%u):",
                                 watched->tag, last, lr, r3, sp, index, available);
        for (uint32_t i = 0; i < available && used > 0 && size_t(used) < sizeof(text) - 12; ++i) {
            const uint32_t entry = c.trace[(index - available + i) & 63];
            used += std::snprintf(text + used, sizeof(text) - size_t(used), " %08X", entry);
        }
        if (used > 0 && size_t(used) < sizeof(text) - 2)
            used += std::snprintf(text + used, sizeof(text) - size_t(used), "\n");
        if (used < 0 || size_t(used) >= sizeof(text))
            used = int(sizeof(text)) - 1;
        DarkSwitchRawLog(text);
    }
    return nullptr;
}

} // namespace DarkRecomp::Platform

using namespace DarkRecomp::Platform;

// Identity of the host thread that owns a guest critical section. The Windows
// runtime uses GetCurrentThreadId; this is the Horizon equivalent, and it must
// be unique per guest thread.
uint32_t DarkCurrentThreadToken() {
    const uint32_t id = DarkRecomp::Platform::hostCurrentThreadId();
    return id ? id : 1;
}

// ---------------------------------------------------------------------- TLS
// KeTlsAlloc: first free slot of the 64-slot bitmap, zeroed in the calling
// thread only, exactly like the Windows runtime.
PPC_FUNC(__imp__KeTlsAlloc) {
    KernelGuard guard;
    for (uint32_t index = 0; index < kTlsSlotCount; ++index) {
        if (!(gTlsBitmap & (uint64_t(1) << index))) {
            gTlsBitmap |= uint64_t(1) << index;
            storeGuest32(dynamicTlsAddress(ctx) + index * 4, 0);
            ctx.r3.u64 = index;
            return;
        }
    }
    ctx.r3.u64 = 0xFFFFFFFFu;
}

PPC_FUNC(__imp__KeTlsFree) {
    KernelGuard guard;
    const uint32_t index = ctx.r3.u32;
    if (index >= kTlsSlotCount) {
        ctx.r3.u64 = 0;
        return;
    }
    clearTlsSlot(index);
    gTlsBitmap &= ~(uint64_t(1) << index);
    ctx.r3.u64 = 1;
}

PPC_FUNC(__imp__KeTlsGetValue) {
    const uint32_t index = ctx.r3.u32;
    ctx.r3.u64 = index < kTlsSlotCount ? loadGuest32(dynamicTlsAddress(ctx) + index * 4) : 0;
}

PPC_FUNC(__imp__KeTlsSetValue) {
    const uint32_t index = ctx.r3.u32;
    if (index >= kTlsSlotCount) {
        ctx.r3.u64 = 0;
        return;
    }
    storeGuest32(dynamicTlsAddress(ctx) + index * 4, ctx.r4.u32);
    ctx.r3.u64 = 1;
}

// -------------------------------------------------------- handle-based waits
// NtCreateEvent(EventHandle=r3, ObjectAttributes=r4, EventType=r5,
//               InitialState=r6). Type 0 is a notification (manual-reset)
// event, type 1 a synchronization (auto-reset) event.
PPC_FUNC(__imp__NtCreateEvent) {
    const uint32_t out = ctx.r3.u32;
    const uint32_t attributes = ctx.r4.u32;
    const uint32_t type = ctx.r5.u32;
    const uint32_t initial = ctx.r6.u32;
    if (!out || type > 1 || !guestSpan(out, 4)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (attributes)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "named event attributes are not implemented");

    KernelObject* object = nullptr;
    uint32_t handle = 0;
    {
        KernelGuard guard;
        object = allocateGuestObject(ObjectType::Event);
        if (object) {
            object->manualReset = type == 0;
            object->state = initial ? 1 : 0;
            handle = publishGuestHandle(object);
            if (!handle)
                releaseGuestObject(object);
        }
    }
    if (!object || !handle) {
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }
    if (gEventLogs < 48) {
        ++gEventLogs;
        logKernel("[Obj] event handle=0x%08X type=%s initial=%u\n", handle,
                  type == 0 ? "manual" : "auto", initial ? 1u : 0u);
    }
    storeGuest32(out, handle);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NtSetEvent) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t previousOut = ctx.r4.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
    }
    if (!object || object->type != ObjectType::Event) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    const uint32_t previous = exchangeEventState(object, 1, true);
    if (previousOut && guestSpan(previousOut, 4))
        storeGuest32(previousOut, previous);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__NtClearEvent) {
    const uint32_t handle = ctx.r3.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
    }
    if (!object || object->type != ObjectType::Event) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    exchangeEventState(object, 0, false);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__NtCreateSemaphore) {
    const uint32_t out = ctx.r3.u32;
    const uint32_t attributes = ctx.r4.u32;
    const int32_t initial = ctx.r5.s32;
    const int32_t limit = ctx.r6.s32;
    if (!out || !guestSpan(out, 4) || initial < 0 || limit <= 0 || initial > limit) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (attributes)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "named semaphore attributes are not implemented");

    KernelObject* object = nullptr;
    uint32_t handle = 0;
    {
        KernelGuard guard;
        object = allocateGuestObject(ObjectType::Semaphore);
        if (object) {
            object->state = uint32_t(initial);
            object->limit = uint32_t(limit);
            handle = publishGuestHandle(object);
            if (!handle)
                releaseGuestObject(object);
        }
    }
    if (!object || !handle) {
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }
    storeGuest32(out, handle);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NtReleaseSemaphore) {
    const uint32_t handle = ctx.r3.u32;
    const int32_t count = ctx.r4.s32;
    const uint32_t previousOut = ctx.r5.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
    }
    if (!object || object->type != ObjectType::Semaphore) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }

    hostMutexLock(object->mutex);
    const uint32_t previous = object->state;
    const bool overLimit = count <= 0 || uint32_t(count) > object->limit - previous;
    if (!overLimit) {
        object->state = previous + uint32_t(count);
        hostCondVarNotifyAll(object->condition);
    }
    hostMutexUnlock(object->mutex);

    if (overLimit) {
        ctx.r3.u64 = kStatusSemaphoreLimit;
        return;
    }
    if (previousOut && guestSpan(previousOut, 4))
        storeGuest32(previousOut, previous);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__NtWaitForSingleObjectEx) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t alertable = ctx.r5.u32;
    const uint32_t timeoutPointer = ctx.r6.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
    }
    if (!object) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    // A signaled object completes a wait before any queued APC runs. Win32
    // WaitForSingleObjectEx tests the dispatcher object first, so an alertable
    // wait reports WAIT_IO_COMPLETION only when the object is not already
    // signaled. Delivering the APC first would reorder the file-completion
    // callback ahead of the read the guest is draining for that same event.
    uint32_t result = kWaitObject0;
    {
        GuestThread* self = currentGuestThread();
        if (self)
            self->waitHandle = handle;
    }
    if (alertable && tryConsumeSignaledKernelObject(object)) {
        // Consumed above; the wait completes on the object immediately.
    } else if (alertable && guestApcPending()) {
        const uint32_t delivered = deliverGuestApcs(ctx, base);
        if (delivered) {
            if (gApcDeliveryLogs < 24) {
                ++gApcDeliveryLogs;
                logKernel("[Sync] delivered %u APC(s) to tid=%u guest=0x%08X\n", delivered,
                          hostCurrentThreadId(), ctx.lastFunction);
            }
            ctx.r3.u64 = kWaitIoCompletion;
            return;
        }
        result = waitKernelObject(object, timeoutPointer);
    } else {
        result = waitKernelObject(object, timeoutPointer);
    }
    // Bounded detail for the first waits, then a periodic heartbeat so a guest
    // that is genuinely looping on timeouts is distinguishable from one that
    // blocked forever on a handle the HLE never signals.
    ++gWaitCount;
    if (gWaitLogs < 40) {
        ++gWaitLogs;
        const char kind = objectTypeLetter(object->type, object->listener);
        logKernel("[Sync] handle wait tid=%u handle=0x%08X kind=%c alertable=%u timeout=%s result=0x%08X guest=0x%08X\n",
                  hostCurrentThreadId(), handle, kind, alertable ? 1u : 0u,
                  timeoutPointer ? "finite" : "infinite", result, ctx.lastFunction);
    } else if ((gWaitCount & 0xFFFu) == 0) {
        logKernel("[Sync] alive: %llu handle waits, %u dispatcher waits\n",
                  static_cast<unsigned long long>(gWaitCount), gDispatcherWaitCount);
    }
    ctx.r3.u64 = result;
}

PPC_FUNC(__imp__NtClose) {
    const uint32_t handle = ctx.r3.u32;
    DetachedFileObject detached{};
    bool closeFile = false;
    {
        KernelGuard guard;
        KernelObject* object = objectForHandle(handle);
        if (!object || !releaseGuestHandle(handle)) {
            ctx.r3.u64 = kStatusInvalidHandle;
            return;
        }
        if (!guestHandleStillReferenced(object)) {
            if (object->type == ObjectType::File)
                closeFile = detachGuestFileObject(object, &detached);
            else
                releaseGuestObject(object);
        }
    }
    // fclose/remove on the SD card must not run while the shared table is
    // locked: every other guest thread would spin waiting for it.
    if (closeFile)
        closeDetachedFileObject(detached);
    ctx.r3.u64 = kStatusSuccess;
}

// NtDuplicateObject(SourceHandle=r3, TargetHandle=r4, Options=r5): publish
// another handle to the same object; options bit 0 also closes the source.
PPC_FUNC(__imp__NtDuplicateObject) {
    const uint32_t source = ctx.r3.u32;
    const uint32_t out = ctx.r4.u32;
    const uint32_t options = ctx.r5.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(source);
        if (!object) {
            ctx.r3.u64 = kStatusInvalidHandle;
            return;
        }
        if (options & ~1u)
            PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported handle duplication options");
        if (out && !guestSpan(out, 4)) {
            ctx.r3.u64 = kStatusAccessViolation;
            return;
        }
        if (out) {
            const uint32_t duplicate = publishGuestHandle(object);
            if (!duplicate) {
                ctx.r3.u64 = kStatusNoMemory;
                return;
            }
            storeGuest32(out, duplicate);
        }
        if (options & 1u) {
            releaseGuestHandle(source);
            if (!guestHandleStillReferenced(object))
                releaseGuestObject(object);
        }
    }
    ctx.r3.u64 = kStatusSuccess;
}

// ------------------------------------------------------------- thread imports
PPC_FUNC(__imp__ExCreateThread) {
    const uint32_t out = ctx.r3.u32;
    uint32_t stackSize = ctx.r4.u32;
    const uint32_t idOut = ctx.r5.u32;
    const uint32_t startup = ctx.r6.u32;
    const uint32_t entry = ctx.r7.u32;
    const uint32_t argument = ctx.r8.u32;
    const uint32_t flags = ctx.r9.u32;

    if (!out || !entry || stackSize > 0x1000000 || !guestSpan(out, 4)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (flags & ~0x3f000001u)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported guest thread creation flags");

    // Flags[24:29] is the set of logical processors the thread may run on.
    const uint32_t affinity = (flags >> 24) & 0x3F;
    uint8_t processor = 0;
    if (affinity) {
        while (processor < 6 && !(affinity & (1u << processor)))
            ++processor;
    }

    stackSize = ((stackSize > 0x10000u ? stackSize : 0x10000u) + 4095u) & ~4095u;
    const uint32_t allocation = stackPool().allocate(stackSize + 0x2000, 0x1000);
    if (!allocation) {
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }
    // The Windows allocator hands out freshly committed (zeroed) pages; freed
    // ranges are reused here, so clear the stack for the same starting state.
    std::memset(gBase + allocation, 0, stackSize + 0x2000);

    GuestThread* thread = nullptr;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        thread = allocateThread();
        if (thread)
            object = allocateGuestObject(ObjectType::Thread);
    }
    if (!thread || !object) {
        if (thread)
            thread->used = false;
        stackPool().release(allocation);
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }

    thread->pcr = allocation;
    thread->guestAddress = allocation + kThreadObjectOffset;
    thread->stackLow = allocation + 0x2000;
    thread->stackSize = stackSize;
    thread->allocation = allocation;
    thread->entry = entry;
    thread->startup = startup;
    thread->argument = argument;
    thread->affinity = affinity ? affinity : 0x3F;
    thread->priority = 0;
    thread->suspendCount = 0;
    thread->started = false;
    thread->paused = false;
    thread->exited = false;
    thread->exitCode = 0;

    object->guestAddress = thread->guestAddress;
    object->thread = thread;
    thread->object = object;

    initThreadStorage(thread, 0);
    // Original mixer barriers index per-processor slots by PCR.Number.
    gBase[allocation + kProcessorByteOffset] = processor;

    thread->context = PPCContext{};
    thread->context.r13.u64 = allocation;
    thread->context.r1.u64 = allocation + 0x2000 + stackSize - 0x100;

    HostThread* host = hostThreadCreate(guestThreadEntry, thread, kHostThreadStack);
    if (!host) {
        object->guestAddress = 0;
        object->thread = nullptr;
        {
            KernelGuard guard;
            releaseGuestObject(object);
        }
        thread->used = false;
        stackPool().release(allocation);
        ctx.r3.u64 = kStatusUnsuccessful;
        return;
    }
    thread->host = host;
    thread->hostId = hostThreadId(host);
    storeGuest32(thread->guestAddress + 0x14C, thread->hostId);

    uint32_t handle = 0;
    {
        KernelGuard guard;
        handle = publishGuestHandle(object);
    }
    if (!handle) {
        hostThreadClose(host);
        object->guestAddress = 0;
        object->thread = nullptr;
        {
            KernelGuard guard;
            releaseGuestObject(object);
        }
        thread->used = false;
        stackPool().release(allocation);
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }

    storeGuest32(out, handle);
    if (idOut && guestSpan(idOut, 4))
        storeGuest32(idOut, thread->hostId);

    if (gThreadCreateLogs < 64) {
        ++gThreadCreateLogs;
        logKernel("[Thread] create handle=0x%08X tid=%u entry=0x%08X startup=0x%08X stack=0x%08X size=0x%08X flags=0x%08X lr=0x%08X\n",
                  handle, thread->hostId, entry, startup, allocation, stackSize, flags,
                  uint32_t(ctx.lr));
    }

    if (flags & 1) {
        // Created suspended: KeResumeThread/NtResumeThread starts the host
        // thread, mirroring CREATE_SUSPENDED on Windows.
        thread->suspendCount = 1;
    } else {
        if (!startGuestThread(thread)) {
            ctx.r3.u64 = kStatusUnsuccessful;
            return;
        }
    }
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__ExTerminateThread) {
    const uint32_t code = ctx.r3.u32;
    GuestThread* thread = currentGuestThread();
    logKernel("[Thread] terminate tid=%u code=%u\n", thread ? thread->hostId : 0, code);
    publishThreadExit(thread, code);
    // The Windows runtime throws ThreadExit and publishes the code on the way
    // out; without exceptions the host thread is ended here instead.
    hostExitCurrentThread();
}

PPC_FUNC(__imp__KeResumeThread) {
    const uint32_t address = ctx.r3.u32;
    gResumeCalls.fetch_add(1, std::memory_order_relaxed);
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = guestFindObjectByGuestAddress(address);
    }
    if (!object || object->type != ObjectType::Thread || !object->guestAddress) {
        if (gThreadResumeLogs < 48) {
            ++gThreadResumeLogs;
            logKernel(
                "[Thread] KeResume addr=0x%08X -> no object (tid=%u prev=%u result=invalid)\n",
                address, 0u, 0u);
        }
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    GuestThread* thread = static_cast<GuestThread*>(object->thread);
    if (!thread) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }

    uint32_t suspendCount = thread->suspendCount;
    if (suspendCount)
        --suspendCount;
    thread->suspendCount = suspendCount;

    bool ok = true;
    if (!thread->started) {
        ok = startGuestThread(thread);
    } else if (!suspendCount) {
        ok = resumeGuestThread(thread);
    }
    if (gThreadResumeLogs < 48) {
        ++gThreadResumeLogs;
        logKernel("[Thread] KeResume addr=0x%08X tid=%u prev=%u result=%s\n", address,
                  thread->hostId, suspendCount + 1, ok ? "ok" : "FAIL");
    }
    ctx.r3.u64 = ok ? kStatusSuccess : kStatusUnsuccessful;
}

PPC_FUNC(__imp__KeSetAffinityThread) {
    const uint32_t address = ctx.r3.u32;
    const uint32_t mask = ctx.r4.u32;
    const uint32_t previousOut = ctx.r5.u32;

    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = guestFindObjectByGuestAddress(address);
    }
    if (!object || object->type != ObjectType::Thread || !object->guestAddress || !mask ||
        (mask & ~0x3Fu)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    GuestThread* thread = static_cast<GuestThread*>(object->thread);
    if (!thread) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }

    // Horizon exposes no host affinity control; the guest-visible part (the
    // reported mask, the previous mask and PCR.Number) is what the title uses.
    if (previousOut && guestSpan(previousOut, 4))
        storeGuest32(previousOut, thread->affinity);
    thread->affinity = mask;
    uint8_t processor = 0;
    while (processor < 6 && !(mask & (1u << processor)))
        ++processor;
    if (guestSpan(thread->pcr + kProcessorByteOffset, 1))
        gBase[thread->pcr + kProcessorByteOffset] = processor;
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__KeSetBasePriorityThread) {
    const uint32_t address = ctx.r3.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = guestFindObjectByGuestAddress(address);
    }
    if (!object || object->type != ObjectType::Thread || !object->thread)
        PPC_RECOMP_FAILURE(ctx, address, "unknown thread object in priority change");
    GuestThread* thread = static_cast<GuestThread*>(object->thread);
    const int32_t previous = thread->priority;
    thread->priority = ctx.r4.s32;
    ctx.r3.s64 = previous;
}

PPC_FUNC(__imp__NtSuspendThread) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t previousOut = ctx.r4.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
    }
    if (!object || object->type != ObjectType::Thread || !object->thread) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    GuestThread* thread = static_cast<GuestThread*>(object->thread);
    const uint32_t previous = thread->suspendCount;
    bool pausedNow = false;
    if (previous == 0 && thread->started && !thread->exited) {
        if (!hostThreadPause(thread->host)) {
            ctx.r3.u64 = kStatusUnsuccessful;
            return;
        }
        thread->paused = true;
        pausedNow = true;
    }
    thread->suspendCount = previous + 1;
    // telem-61: a suspend of a just-created thread is the prime suspect for a
    // "host=ok but the body never ran" thread. Log every call with the state
    // needed to tell "paused before its first instruction" (started=1, bodyNotYet)
    // from "suspended before it was even started".
    if (gThreadSuspendLogs < 64) {
        ++gThreadSuspendLogs;
        logKernel("[Thread] suspend handle=0x%08X tid=%u prev=%u started=%u paused=%u lr=0x%08X\n",
                  handle, thread->hostId, previous, thread->started ? 1u : 0u,
                  pausedNow ? 1u : 0u, uint32_t(ctx.lr));
    }
    if (previousOut && guestSpan(previousOut, 4))
        storeGuest32(previousOut, previous);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__NtResumeThread) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t previousOut = ctx.r4.u32;
    gResumeCalls.fetch_add(1, std::memory_order_relaxed);
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
    }
    if (!object || object->type != ObjectType::Thread || !object->thread) {
        if (gThreadResumeLogs < 48) {
            ++gThreadResumeLogs;
            logKernel("[Thread] NtResume handle=0x%08X -> no object (invalid)\n", handle);
        }
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    GuestThread* thread = static_cast<GuestThread*>(object->thread);
    const uint32_t previous = thread->suspendCount;
    bool ok = true;
    if (previous) {
        thread->suspendCount = previous - 1;
        if (thread->suspendCount == 0) {
            ok = resumeGuestThread(thread);
            if (!ok && !thread->exited) {
                if (gThreadResumeLogs < 48) {
                    ++gThreadResumeLogs;
                    logKernel("[Thread] NtResume handle=0x%08X tid=%u prev=%u result=FAIL\n",
                              handle, thread->hostId, previous);
                }
                ctx.r3.u64 = kStatusUnsuccessful;
                return;
            }
        }
    }
    if (gThreadResumeLogs < 48) {
        ++gThreadResumeLogs;
        logKernel("[Thread] NtResume handle=0x%08X tid=%u prev=%u result=%s\n", handle,
                  thread->hostId, previous, ok ? "ok" : "noop");
    }
    if (previousOut && guestSpan(previousOut, 4))
        storeGuest32(previousOut, previous);
    ctx.r3.u64 = kStatusSuccess;
}

// ------------------------------------------------------------ object manager
PPC_FUNC(__imp__ObLookupThreadByThreadId) {
    const uint32_t id = ctx.r3.u32;
    const uint32_t out = ctx.r4.u32;
    if (!out) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!guestSpan(out, 4)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    GuestThread* thread = nullptr;
    {
        KernelGuard guard;
        thread = findThreadByHostId(id);
        if (thread && thread->object)
            guestAddObjectReference(thread->object);
    }
    if (!thread || !thread->object) {
        ctx.r3.u64 = kStatusNotFound;
        return;
    }
    storeGuest32(out, thread->object->guestAddress);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__ObReferenceObjectByHandle) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t objectType = ctx.r4.u32;
    const uint32_t out = ctx.r5.u32;
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
        if (!object || !object->guestAddress) {
            ctx.r3.u64 = kStatusInvalidHandle;
            return;
        }
        if (!out) {
            ctx.r3.u64 = kStatusInvalidParameter;
            return;
        }
        if (objectType && (object->type != ObjectType::Thread || objectType != 0x80000000u)) {
            ctx.r3.u64 = kStatusObjectTypeMismatch;
            return;
        }
        if (!guestSpan(out, 4)) {
            ctx.r3.u64 = kStatusAccessViolation;
            return;
        }
        guestAddObjectReference(object);
    }
    storeGuest32(out, object->guestAddress);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__ObDereferenceObject) {
    const uint32_t address = ctx.r3.u32;
    KernelGuard guard;
    KernelObject* object = guestFindObjectByGuestAddress(address);
    if (!object)
        PPC_RECOMP_FAILURE(ctx, address, "invalid kernel object dereference");
    if (object->references > 1) {
        --object->references;
        return;
    }
    object->references = 0;
    object->referenced = false;
}

PPC_FUNC(__imp__ObOpenObjectByPointer) {
    const uint32_t address = ctx.r3.u32;
    const uint32_t out = ctx.r4.u32;
    if (!out) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!guestSpan(out, 4)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    KernelGuard guard;
    KernelObject* object = guestFindObjectByGuestAddress(address);
    if (!object) {
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    const uint32_t handle = publishGuestHandle(object);
    if (!handle) {
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }
    storeGuest32(out, handle);
    ctx.r3.u64 = kStatusSuccess;
}

// ------------------------------------------------------- guest dispatcher API
// telem-80: WMV event handshake trace. telem-79 showed the decoder parked on an
// unsignaled KEVENT at player+0x64, but the log could not name who should signal
// it. Every signal, reset and wait touching the player's embedded event block
// (player+0x54, eight 16-byte KEVENTs) now goes to the raw channel, which is not
// lost when the stdio sink wedges. Capped: the block is small and a single run
// needs only the first few transitions.
namespace {
constexpr uint32_t kWmvEventFirst = 0x54;
constexpr uint32_t kWmvEventCount = 8;
uint32_t gWmvEventTraces = 0;

bool wmvEventInBlock(uint32_t address) {
    const uint32_t player = guestWmvPlayerAddress();
    return player && address >= player + kWmvEventFirst &&
           address < player + kWmvEventFirst + kWmvEventCount * 0x10;
}

void traceWmvEvent(const char* what, uint32_t address, uint32_t a, uint32_t b, uint32_t lr) {
    if (!wmvEventInBlock(address) || gWmvEventTraces >= 96)
        return;
    ++gWmvEventTraces;
    char line[192];
    std::snprintf(line, sizeof(line),
                  "[WmvEv] %s addr=0x%08X off=+0x%X a=%u b=%u lr=0x%08X n=%u\n", what, address,
                  address - guestWmvPlayerAddress(), a, b, lr, gWmvEventTraces);
    DarkSwitchRawLog(line);
}
} // namespace

PPC_FUNC(__imp__KeSetEvent) {
    const uint32_t address = ctx.r3.u32;
    if (!gDispatcherMutex) {
        ctx.r3.u64 = kStatusNotSupported;
        return;
    }
    hostMutexLock(gDispatcherMutex);
    if (!validDispatcherObject(address) || gBase[address] > 1) {
        hostMutexUnlock(gDispatcherMutex);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint32_t previous = loadGuest32(address + 4);
    storeGuest32(address + 4, 1);
    satisfyWaiters(address, previous == 0);
    hostCondVarNotifyAll(gDispatcherCondition);
    hostMutexUnlock(gDispatcherMutex);
    traceWmvEvent("set", address, previous, 1, uint32_t(ctx.lr));
    ctx.r3.u64 = previous;
}

PPC_FUNC(__imp__KeResetEvent) {
    const uint32_t address = ctx.r3.u32;
    if (!gDispatcherMutex) {
        ctx.r3.u64 = kStatusNotSupported;
        return;
    }
    hostMutexLock(gDispatcherMutex);
    if (!validDispatcherObject(address) || gBase[address] > 1) {
        hostMutexUnlock(gDispatcherMutex);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint32_t previous = loadGuest32(address + 4);
    storeGuest32(address + 4, 0);
    hostMutexUnlock(gDispatcherMutex);
    traceWmvEvent("reset", address, previous, 0, uint32_t(ctx.lr));
    ctx.r3.u64 = previous;
}

PPC_FUNC(__imp__KeInitializeSemaphore) {
    const uint32_t address = ctx.r3.u32;
    if ((address & 3) || !guestSpan(address, 20) || ctx.r4.s32 < 0 || ctx.r5.s32 <= 0 ||
        ctx.r4.s32 > ctx.r5.s32) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!gDispatcherMutex) {
        ctx.r3.u64 = kStatusNotSupported;
        return;
    }
    hostMutexLock(gDispatcherMutex);
    std::memset(gBase + address, 0, 20);
    gBase[address] = 5;
    storeGuest32(address + 4, ctx.r4.u32);
    storeGuest32(address + 8, address + 8);
    storeGuest32(address + 12, address + 8);
    storeGuest32(address + 16, ctx.r5.u32);
    hostMutexUnlock(gDispatcherMutex);
    ctx.r3.u64 = kStatusSuccess;
}

PPC_FUNC(__imp__KeReleaseSemaphore) {
    const uint32_t address = ctx.r3.u32;
    if (!gDispatcherMutex) {
        ctx.r3.u64 = kStatusNotSupported;
        return;
    }
    hostMutexLock(gDispatcherMutex);
    if (!validDispatcherObject(address) || gBase[address] != 5 || ctx.r5.s32 <= 0) {
        hostMutexUnlock(gDispatcherMutex);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    const uint32_t previous = loadGuest32(address + 4);
    const uint32_t adjustment = ctx.r5.u32; // r4 is a scheduling priority increment
    if (adjustment > loadGuest32(address + 16) - previous) {
        hostMutexUnlock(gDispatcherMutex);
        // Windows raises STATUS_SEMAPHORE_LIMIT_EXCEEDED into the guest's SEH;
        // guest exception dispatch is not implemented yet, so report it.
        logKernel("[Sync] KeReleaseSemaphore limit exceeded address=0x%08X\n", address);
        ctx.r3.u64 = kStatusSemaphoreLimit;
        return;
    }
    storeGuest32(address + 4, previous + adjustment);
    satisfyWaiters(address, previous == 0);
    hostCondVarNotifyAll(gDispatcherCondition);
    hostMutexUnlock(gDispatcherMutex);
    ctx.r3.u64 = previous;
}

PPC_FUNC(__imp__KeWaitForSingleObject) {
    uint32_t address = ctx.r3.u32;
    const uint32_t lr = uint32_t(ctx.lr);
    if (wmvEventInBlock(address))
        traceWmvEvent("wait", address, loadGuest32(address + 4), 0, lr);
    ctx.r3.u64 = waitDispatcherObjects(&address, 1, 1, ctx.r6.u32, ctx.r7.u32);
    if (wmvEventInBlock(address))
        traceWmvEvent("wake", address, uint32_t(ctx.r3.u32), loadGuest32(address + 4), lr);
}

PPC_FUNC(__imp__KeWaitForMultipleObjects) {
    const uint32_t count = ctx.r3.u32;
    const uint32_t array = ctx.r4.u32;
    if (!count || count > 64 || (array & 3) || !guestSpan(array, count * 4)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    uint32_t objects[64];
    for (uint32_t i = 0; i < count; ++i)
        objects[i] = loadGuest32(array + i * 4);
    ctx.r3.u64 = waitDispatcherObjects(objects, count, ctx.r5.u32, ctx.r8.u32, ctx.r9.u32);
}

PPC_FUNC(__imp__KeDelayExecutionThread) {
    const uint32_t timeoutPointer = ctx.r5.u32;
    const uint32_t alertable = ctx.r4.u32;
    if (!timeoutPointer || !guestSpan(timeoutPointer, 8)) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    // SleepEx(0, alertable) and the delay timer both deliver queued APCs first
    // and report WAIT_IO_COMPLETION; the reference does the same through Win32.
    if (alertable && guestApcPending() && deliverGuestApcs(ctx, base)) {
        ctx.r3.u64 = kWaitIoCompletion;
        return;
    }
    const TimeoutSpec timeout = parseTimeout(timeoutPointer);
    if (timeout.ticks == 0) {
        // The original SDK also uses a zero interval as a scheduler yield.
        hostSleepNanoseconds(0);
        ctx.r3.u64 = kStatusSuccess;
        return;
    }
    for (;;) {
        const uint64_t nanoseconds = remainingNanoseconds(timeout);
        if (!nanoseconds)
            break;
        // Slice absolute deadlines so a wall-clock change is honoured, and
        // keep sub-millisecond precision for the audio refill loop.
        hostSleepNanoseconds(nanoseconds > 100000000ull ? 100000000ull : nanoseconds);
    }
    ctx.r3.u64 = kStatusSuccess;
}

// ------------------------------------------------------------ IRQL and APCs
// The CPU has no interrupt levels here, so these are bookkeeping no-ops, as in
// the Windows runtime where the guest never observes them.
PPC_FUNC(__imp__KfAcquireSpinLock) {
    volatile uint32_t* lock = reinterpret_cast<volatile uint32_t*>(gBase + ctx.r3.u32);
    // The guest keeps the owner id big-endian, so the word written here is the
    // byte-swapped owner, exactly like InterlockedCompareExchange on Windows.
    const uint32_t desired = __builtin_bswap32(ctx.r13.u32);
    for (;;) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(lock, &expected, desired, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            break;
        asm volatile("yield" ::: "memory");
    }
}

PPC_FUNC(__imp__KfReleaseSpinLock) {
    __atomic_store_n(reinterpret_cast<volatile uint32_t*>(gBase + ctx.r3.u32), 0,
                     __ATOMIC_RELEASE);
}

PPC_FUNC(__imp__KfLowerIrql) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KeRaiseIrqlToDpcLevel) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KeAcquireSpinLockAtRaisedIrql) {
    __imp__KfAcquireSpinLock(ctx, base);
}

PPC_FUNC(__imp__KeReleaseSpinLockFromRaisedIrql) {
    __imp__KfReleaseSpinLock(ctx, base);
}

PPC_FUNC(__imp__KeEnterCriticalRegion) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KeLeaveCriticalRegion) {
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KiApcNormalRoutineNop) {
    ctx.r3.u64 = 0;
}

namespace DarkRecomp::Platform {

bool guestHandleIsEvent(uint32_t handle) {
    KernelGuard guard;
    KernelObject* object = objectForHandle(handle);
    return object && object->type == ObjectType::Event;
}

bool signalGuestEvent(uint32_t handle) {
    KernelObject* object = nullptr;
    {
        KernelGuard guard;
        object = objectForHandle(handle);
        if (!object || object->type != ObjectType::Event)
            return false;
    }
    exchangeEventState(object, 1, true);
    return true;
}

} // namespace DarkRecomp::Platform
