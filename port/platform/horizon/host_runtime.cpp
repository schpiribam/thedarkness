#include "../host_runtime.h"

#include <switch.h>

#include <atomic>
#include <cstdint>

// libnx-backed implementation of port/platform/host_runtime.h.
//
// Fixed pools, not new/delete: the NRO links with -nostdlib++, so operator new
// and delete (which live in libstdc++ on devkitA64) are unavailable. A slot is
// claimed once and reused for the lifetime of the process.

namespace DarkRecomp::Platform {
namespace {

constexpr int kMutexSlots = 512;
constexpr int kCondSlots = 512;
constexpr int kThreadSlots = 128;

struct MutexSlot {
    std::atomic<bool> used{false};
    Mutex mutex{};
};

struct CondSlot {
    std::atomic<bool> used{false};
    CondVar cond{};
};

struct ThreadSlot {
    std::atomic<bool> used{false};
    Thread thread{};
    void* (*entry)(void*) = nullptr;
    void* argument = nullptr;
    uint32_t id = 0;
    bool started = false;
    bool paused = false;
};

MutexSlot gMutexSlots[kMutexSlots];
CondSlot gCondSlots[kCondSlots];
ThreadSlot gThreadSlots[kThreadSlots];

// telem-61: proves whether a created host thread ever reached its trampoline.
// A guest thread that is created and started ("host=ok") but whose body never
// runs leaves this counter short by one, and that is invisible in the log when
// the thread is paused before its first instruction. Exposed through the
// heartbeat (raw channel) via hostTrampolinesEntered().
std::atomic<uint32_t> gHostTrampolinesEntered{0};

std::atomic_flag gAllocationFlag;

void lockAllocation() {
    while (gAllocationFlag.test_and_set(std::memory_order_acquire))
        asm volatile("yield" ::: "memory");
}

void unlockAllocation() {
    gAllocationFlag.clear(std::memory_order_release);
}

void hostThreadTrampoline(void* raw) {
    auto* slot = static_cast<ThreadSlot*>(raw);
    gHostTrampolinesEntered.fetch_add(1, std::memory_order_relaxed);
    slot->entry(slot->argument);
}

} // namespace

HostMutex* hostMutexCreate() {
    lockAllocation();
    for (MutexSlot& slot : gMutexSlots) {
        bool expected = false;
        if (slot.used.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            mutexInit(&slot.mutex);
            unlockAllocation();
            return reinterpret_cast<HostMutex*>(&slot);
        }
    }
    unlockAllocation();
    return nullptr;
}

void hostMutexLock(HostMutex* mutex) {
    mutexLock(&reinterpret_cast<MutexSlot*>(mutex)->mutex);
}

void hostMutexUnlock(HostMutex* mutex) {
    mutexUnlock(&reinterpret_cast<MutexSlot*>(mutex)->mutex);
}

HostCondVar* hostCondVarCreate() {
    lockAllocation();
    for (CondSlot& slot : gCondSlots) {
        bool expected = false;
        if (slot.used.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            condvarInit(&slot.cond);
            unlockAllocation();
            return reinterpret_cast<HostCondVar*>(&slot);
        }
    }
    unlockAllocation();
    return nullptr;
}

bool hostCondVarWait(HostCondVar* cond, HostMutex* mutex, uint64_t timeoutNanoseconds) {
    // Cap an "infinite" wait at an hour instead of handing libnx the raw
    // UINT64_MAX: the callers all re-check their object state and deadlines in
    // a loop, so a long slice is equivalent and removes any overflow risk in
    // the kernel's timeout arithmetic.
    constexpr uint64_t kMaximumSlice = 3600ull * 1000000000ull;
    if (timeoutNanoseconds > kMaximumSlice)
        timeoutNanoseconds = kMaximumSlice;
    const Result rc = condvarWaitTimeout(&reinterpret_cast<CondSlot*>(cond)->cond,
                                         &reinterpret_cast<MutexSlot*>(mutex)->mutex,
                                         timeoutNanoseconds);
    return R_SUCCEEDED(rc);
}

void hostCondVarNotifyAll(HostCondVar* cond) {
    condvarWakeAll(&reinterpret_cast<CondSlot*>(cond)->cond);
}

HostThread* hostThreadCreate(void* (*entry)(void*), void* argument, uint32_t stackSize) {
    // telem-63: guest threads run at 0x3B, the libnx-documented priority on
    // cores 0..2 that enables preemptive multithreading (time-slicing). At the
    // previous 0x2C the scheduler is strict-priority with no round-robin, so a
    // guest thread that busy-waits (e.g. the main thread spinning in a u64->f64
    // helper while a worker produces the first video frame) holds the core for
    // ever and a lower/equal-priority worker never runs a single instruction.
    // The Xbox 360 schedules threads preemptively, so the guest relies on it.
    return hostThreadCreatePriority(entry, argument, stackSize, 0x3B);
}

HostThread* hostThreadCreatePriority(void* (*entry)(void*), void* argument, uint32_t stackSize,
                                     int32_t priority) {
    lockAllocation();
    ThreadSlot* slot = nullptr;
    for (ThreadSlot& candidate : gThreadSlots) {
        bool expected = false;
        if (candidate.used.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            slot = &candidate;
            break;
        }
    }
    unlockAllocation();
    if (!slot)
        return nullptr;

    slot->entry = entry;
    slot->argument = argument;
    slot->started = false;
    slot->paused = false;
    slot->id = 0;

    const Result rc = threadCreate(&slot->thread, hostThreadTrampoline, slot, nullptr,
                                   stackSize, priority, -2);
    if (R_FAILED(rc)) {
        slot->used.store(false, std::memory_order_release);
        return nullptr;
    }

    u64 id = 0;
    if (R_FAILED(svcGetThreadId(&id, slot->thread.handle)))
        id = 0;
    slot->id = uint32_t(id);
    return reinterpret_cast<HostThread*>(slot);
}

bool hostThreadStart(HostThread* thread) {
    auto* slot = reinterpret_cast<ThreadSlot*>(thread);
    if (slot->started)
        return false;
    if (R_FAILED(threadStart(&slot->thread)))
        return false;
    slot->started = true;
    return true;
}

uint32_t hostThreadId(const HostThread* thread) {
    return reinterpret_cast<const ThreadSlot*>(thread)->id;
}

bool hostThreadPause(HostThread* thread) {
    auto* slot = reinterpret_cast<ThreadSlot*>(thread);
    if (!slot->started || slot->paused)
        return false;
    if (R_FAILED(threadPause(&slot->thread)))
        return false;
    slot->paused = true;
    return true;
}

bool hostThreadResume(HostThread* thread) {
    auto* slot = reinterpret_cast<ThreadSlot*>(thread);
    if (!slot->paused)
        return false;
    if (R_FAILED(threadResume(&slot->thread)))
        return false;
    slot->paused = false;
    return true;
}

bool hostThreadWait(HostThread* thread) {
    return R_SUCCEEDED(threadWaitForExit(&reinterpret_cast<ThreadSlot*>(thread)->thread));
}

void hostThreadClose(HostThread* thread) {
    auto* slot = reinterpret_cast<ThreadSlot*>(thread);
    threadClose(&slot->thread);
    slot->used.store(false, std::memory_order_release);
}

uint32_t hostCurrentThreadId() {
    u64 id = 0;
    if (R_FAILED(svcGetThreadId(&id, CUR_THREAD_HANDLE)))
        return 1;
    return id ? uint32_t(id) : 1;
}

// telem-61: how many host threads have entered their trampoline body. Compare
// against the number of started guest threads ("host=ok" lines) to spot a
// created-but-never-run thread.
uint32_t hostTrampolinesEntered() {
    return gHostTrampolinesEntered.load(std::memory_order_relaxed);
}

// telem-62: safe probe. libnx sets Thread.tls_array inside its entry wrapper
// just before calling our trampoline; non-NULL therefore proves the thread did
// begin executing (and is either inside libnx or in guest code), NULL proves it
// never ran a single instruction. svcGetThreadContext3 is unusable here (it
// faulted at far=8), so this read is the substitute.
bool hostThreadEnteredLibnx(HostThread* thread) {
    auto* slot = reinterpret_cast<ThreadSlot*>(thread);
    return slot->thread.tls_array != nullptr;
}

uint32_t hostThreadPriorityOf(HostThread* thread) {
    s32 prio = -1;
    auto* slot = reinterpret_cast<ThreadSlot*>(thread);
    if (R_FAILED(svcGetThreadPriority(&prio, slot->thread.handle)))
        return 0xFFFFFFFFu;
    return uint32_t(prio);
}

void hostSleepNanoseconds(uint64_t nanoseconds) {
    svcSleepThread(int64_t(nanoseconds > uint64_t(INT64_MAX) ? INT64_MAX : nanoseconds));
}

uint64_t hostMonotonicNanoseconds() {
    // svcGetSystemTick counts at 19.2 MHz. Split the division so a long uptime
    // cannot overflow the intermediate product.
    const uint64_t ticks = svcGetSystemTick();
    return (ticks / 19200ull) * 1000000ull + ((ticks % 19200ull) * 1000000ull) / 19200ull;
}

void hostExitCurrentThread() {
    threadExit();
}

// Console language and time zone. Both services are optional: a title that
// boots before set:/time: are available still has to run, and English/UTC are
// the same fallbacks the Windows runtime uses when the OS reports nothing.
uint32_t hostSystemLanguage() {
    static int cached = -1;
    if (cached >= 0)
        return uint32_t(cached);

    uint32_t language = 1; // XCONFIG English
    if (R_SUCCEEDED(setInitialize())) {
        u64 code = 0;
        SetLanguage system = SetLanguage_ENUS;
        if (R_SUCCEEDED(setGetSystemLanguage(&code)) &&
            R_SUCCEEDED(setMakeLanguage(code, &system))) {
            switch (system) {
                case SetLanguage_DE: language = 3; break;          // German
                case SetLanguage_FR:
                case SetLanguage_FRCA: language = 4; break;        // French
                case SetLanguage_ES:
                case SetLanguage_ES419: language = 5; break;       // Spanish
                case SetLanguage_IT: language = 6; break;          // Italian
                default: language = 1; break;                      // English
            }
        }
        setExit();
    }
    cached = int(language);
    return language;
}

int32_t hostUtcOffsetMinutes() {
    static int32_t cached = INT32_MIN;
    if (cached != INT32_MIN)
        return cached;

    int32_t minutes = 0; // UTC
    if (R_SUCCEEDED(timeInitialize())) {
        TimeLocationName name{};
        TimeZoneRule rule{};
        TimeCalendarTime calendar{};
        TimeCalendarAdditionalInfo info{};
        const u64 now = u64(::time(nullptr));
        if (now && R_SUCCEEDED(timeGetDeviceLocationName(&name)) &&
            R_SUCCEEDED(timeLoadTimeZoneRule(&name, &rule)) &&
            R_SUCCEEDED(timeToCalendarTime(&rule, now, &calendar, &info))) {
            // `offset` is seconds east of UTC for this instant; XCONFIG wants
            // minutes, which is all the guest's BIAS field can carry.
            if (info.offset >= -50400 && info.offset <= 50400)
                minutes = int32_t(info.offset) / 60;
        }
        timeExit();
    }
    cached = minutes;
    return minutes;
}

} // namespace DarkRecomp::Platform
