// The Darkness, Nintendo Switch skeleton.
//
// Boot order:
//   1. __libnx_initheap (heap_split.cpp) asks the kernel for a large heap and
//      splits it into the guest arena and newlib's malloc range.
//   2. main verifies default.xex against the AOT revisions, decodes it with
//      libnx AES/SHA-256 and copies it into the guest arena.
//   3. The AOT dispatch table and the main guest thread are installed.
//   4. _xstart runs. The first unimplemented Xbox import aborts with a log.

#include <switch.h>
#include <switch/arm/thread_context.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include <atomic>
#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>

#include "dark_log.h"
#include "guest_arena.h"
#include "guest_loader.h"
#include "host_render.h"
#include "xex_loader.h"

#include "../guest_kernel.h"
#include "../host_runtime.h"
#include "../guest_path.h"
#include "../render_feed.h"

namespace {

bool g_consoleReady = false;

// Serialises the display. Only the console thread and park() (after the guest
// has returned) touch the libnx console; the guest's own logging threads never
// do, because DarkSwitchLog no longer writes to stdout. Without the lock,
// park()'s update can still interleave with the console thread's draw/swap and
// trip the same framebuffer dequeue abort.
Mutex g_consoleMutex;

// Set once the guest is done and park() takes over the screen, so the console
// thread stops drawing.
volatile bool g_consoleStop = false;

void logf(const char* format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    DarkSwitchLog(buffer);
}

bool fileExists(const char* path) {
    FILE* file = std::fopen(path, "rb");
    if (!file)
        return false;
    std::fclose(file);
    return true;
}

bool endsWith(const char* text, const char* suffix) {
    const size_t textLength = std::strlen(text);
    const size_t suffixLength = std::strlen(suffix);
    if (suffixLength > textLength)
        return false;
    return std::strcmp(text + textLength - suffixLength, suffix) == 0;
}

// Accepts either a direct path to default.xex or a directory that contains it.
const char* findGameFile(int argc, char** argv) {
    static char candidate[512];

    if (argc > 1 && argv[1] && argv[1][0] && !endsWith(argv[1], ".nro")) {
        if (endsWith(argv[1], ".xex")) {
            std::snprintf(candidate, sizeof(candidate), "%s", argv[1]);
        } else {
            std::snprintf(candidate, sizeof(candidate), "%s/default.xex", argv[1]);
        }
        if (fileExists(candidate))
            return candidate;
    }

    static const char* const fallbacks[] = {
        "sdmc:/switch/TheDarkness/default.xex",
        "sdmc:/switch/darkness/default.xex",
        "sdmc:/switch/TheDarkness/data/default.xex",
        "sdmc:/switch/TheDarkness/game/default.xex",
        "sdmc:/default.xex",
    };
    for (const char* path : fallbacks) {
        if (fileExists(path))
            return path;
    }
    return nullptr;
}

DarkRecomp::Horizon::GuestState gState;

// First writable location wins. The file is truncated at startup, so it always
// describes the current run only.
const char* openLogFile() {
    static const char* const candidates[] = {
        "sdmc:/switch/TheDarkness/darkness.log",
        "sdmc:/switch/darkness/darkness.log",
        "sdmc:/darkness.log",
    };
    for (const char* path : candidates) {
        if (DarkLogOpenFile(path))
            return path;
    }
    return nullptr;
}

void park() {
    if (g_consoleReady) {
        logf("\nPress + to exit.\n");
        consoleUpdate(NULL);
    }

    PadState pad;
    padInitializeDefault(&pad);
    g_consoleStop = true;
    mutexLock(&g_consoleMutex);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
            break;
        if (g_consoleReady)
            consoleUpdate(NULL);
    }
    if (g_consoleReady)
        consoleExit(NULL);
    mutexUnlock(&g_consoleMutex);
}

} // namespace

// The platform layer reports fatal guest states by calling abort(). Without
// this override Horizon tears down the process immediately and the diagnostic
// on the console disappears with it.
extern "C" [[noreturn]] void abort(void) {
    DarkSwitchLog("\n[ABORT] process aborted; see the log above.\n");
    if (g_consoleReady)
        park();
    else
        svcSleepThread(5000000000ull);
    svcExitProcess();
    for (;;) {
    }
}

// libnx's userland exception hook (see switch/arm/thread_context.h). Its default
// weak definition aborts with a generic result code, which an applet never
// surfaces: Horizon tears the process down and the console returns to HOME with
// no message, exactly what hid the M2 stall. This strong handler writes the
// fault to darkness.log first, together with the address of the guest function
// the failing thread was executing, so the crash can be read off the card.
// libnx's default exception stack is only 1 KiB, which is not enough for the
// formatting below, so a larger one is provided here.
extern "C" {
alignas(16) u8 __nx_exception_stack[0x10000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
}

// libnx declares all three as weak symbols, so these strong definitions replace
// them. They are the only remaining ways the process can disappear without a
// guest fault: an explicit exit(), or a fatal service call that would otherwise
// call svcBreak and take libnx's silent abort path. Both log first, so the
// reason survives on the card.
//
// logRaw is defined first because those handlers must not block on the main
// log's stdio lock: if the faulting or aborting thread was killed inside a log
// call, DarkSwitchLog would deadlock. Raw syscalls cannot.
//
// It writes to its own file (darkness.raw) with a descriptor held open for the
// process lifetime. Writing to darkness.log through a second descriptor does
// not work: the main sink keeps a FILE* whose tracked offset is not aware of
// the out-of-band appends, so the next DarkSwitchLog write overwrites them.
// A dedicated descriptor also sidesteps O_APPEND support in the sdmc devoptab,
// which is not guaranteed; the descriptor's offset advances on its own.
// The raw channel holds only the current launch: the first call truncates the
// first writable candidate, later calls append. Each call opens its own
// descriptor. A descriptor held for the process lifetime silently stopped
// accepting writes after a while (darkness.raw froze mid-run while
// darkness.heartbeat, which opens per write, kept growing), which cost the crash
// channel exactly when it was needed.
const char* logRawPath() {
    static const char* resolved = nullptr;
    static bool tried = false;
    if (tried)
        return resolved;
    tried = true;
    static const char* const candidates[] = {
        "sdmc:/switch/TheDarkness/darkness.raw",
        "sdmc:/switch/darkness/darkness.raw",
        "sdmc:/darkness.raw",
    };
    for (const char* path : candidates) {
        // Append, not truncate: the card is cleared before a deploy, but a single
        // deploy can be launched several times. Truncating here threw away the
        // first run's fault dump the moment a second run started, which is
        // exactly the run that crashed (green screen, then a silent exit) while
        // the run left running only showed black. Appending keeps every run.
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND);
        if (fd >= 0) {
            ::close(fd);
            resolved = path;
            break;
        }
    }
    return resolved;
}

void logRaw(const char* text) {
    if (!text || !*text)
        return;
    // telem-71: more than one thread now writes here (the widget's WMV pump and
    // the detached start driver), and O_APPEND is not honoured by the sdmc
    // devoptab: two concurrent open/write/close sequences can overwrite each
    // other, which cost exactly the "[Wmv] start #" line of the telem-70 run.
    // A bounded spin keeps this deadlock-free even if a faulting thread died
    // inside it (the line is dropped rather than hanging the fault handler).
    static std::atomic_flag rawLock = ATOMIC_FLAG_INIT;
    bool locked = false;
    for (int i = 0; i < 200000; ++i) {
        if (!rawLock.test_and_set(std::memory_order_acquire)) {
            locked = true;
            break;
        }
        if ((i & 0x3FF) == 0)
            svcSleepThread(0);
    }
    if (!locked)
        return;
    const size_t length = std::strlen(text);
    const char* path = logRawPath();
    if (path) {
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND);
        if (fd >= 0) {
            ::write(fd, text, length);
            ::close(fd);
        }
    }
    rawLock.clear(std::memory_order_release);
    // The svc debug channel is deliberately not written. It blocks the caller
    // whenever nothing drains it, which is exactly the failure mode that wedged
    // the guest once the log ring burst; the raw file is the durable channel.
}

// telem-70: unbuffered diagnostics. The guest log ring is flushed once a second,
// so a run that ends right after the WMV player appears loses the ctor/pump/start
// lines that were still pending. These go straight to darkness.raw, which is
// written before the call returns.
void DarkSwitchRawLog(const char* text) { logRaw(text); }

extern "C" void __appExit(void) {
    DarkSwitchLog("[EXIT] __appExit reached (process exiting normally)\n");
}

extern "C" void diagAbortWithResult(Result res) {
    char buffer[512];
    // telem-75: the only direct caller in the image is __libnx_initheap (which
    // passes MAKERESULT(345, LibnxError_OutOfMemory) = 0x559), yet telem-74 saw
    // res=0x367 in the middle of a run. Print the caller's return address and
    // the anchor symbol so the caller can be symbolized offline, and dump the
    // guest trace in case the call arrived from guest code through a thunk.
    std::snprintf(buffer, sizeof(buffer),
                  "[FATAL] diagAbortWithResult res=0x%08X module=%u desc=%u "
                  "lr0=0x%llX lr1=0x%llX anchor=0x%llX\n",
                  uint32_t(res), uint32_t(R_MODULE(res)), uint32_t(R_DESCRIPTION(res)),
                  (unsigned long long)uint64_t(reinterpret_cast<uintptr_t>(__builtin_return_address(0))),
                  (unsigned long long)uint64_t(reinterpret_cast<uintptr_t>(__builtin_return_address(1))),
                  (unsigned long long)uint64_t(reinterpret_cast<uintptr_t>(&logRaw)));
    logRaw(buffer);

    uint32_t fatalLast = 0;
    uint32_t fatalTrace[32] = {};
    const uint32_t fatalCount = DarkRecomp::Platform::currentGuestTrace(&fatalLast, fatalTrace, 32);
    int fatalUsed = std::snprintf(buffer, sizeof(buffer), "[FATAL] guest last=0x%08X trace(%u):",
                                  fatalLast, fatalCount);
    for (uint32_t i = 0; i < fatalCount; ++i) {
        if (fatalUsed < 0 || size_t(fatalUsed) >= sizeof(buffer) - 10)
            break;
        fatalUsed += std::snprintf(buffer + fatalUsed, sizeof(buffer) - size_t(fatalUsed),
                                   " %08X", fatalTrace[i]);
    }
    if (fatalUsed > 0 && size_t(fatalUsed) < sizeof(buffer)) {
        buffer[fatalUsed++] = '\n';
        buffer[fatalUsed] = '\0';
        logRaw(buffer);
    }

    // telem-77: lr0 is useless here — it is RaiseError's own return address, the
    // same in every deko3d abort. Walk the frame-pointer chain instead and print
    // the host return addresses plus the host thread id, so the exact deko3d
    // entry point that refused (acquire, present, alloc, texture create) and the
    // thread that called it can be named offline.
    uintptr_t framePointer = 0;
    asm volatile("mov %0, x29" : "=r"(framePointer));
    int btUsed = std::snprintf(buffer, sizeof(buffer), "[FATAL] hosttid=%u bt:",
                               DarkRecomp::Platform::hostCurrentThreadId());
    for (int depth = 0; depth < 12; ++depth) {
        if (!framePointer || (framePointer & 7) || framePointer < 0x1000)
            break;
        const uintptr_t* frame = reinterpret_cast<const uintptr_t*>(framePointer);
        const uintptr_t next = frame[0];
        const uintptr_t lr = frame[1];
        if (!lr)
            break;
        if (btUsed < 0 || size_t(btUsed) >= sizeof(buffer) - 20)
            break;
        btUsed += std::snprintf(buffer + btUsed, sizeof(buffer) - size_t(btUsed),
                                " %llX", (unsigned long long)uint64_t(lr));
        if (next <= framePointer || next - framePointer > 0x40000)
            break;
        framePointer = next;
    }
    if (btUsed > 0 && size_t(btUsed) < sizeof(buffer)) {
        buffer[btUsed++] = '\n';
        buffer[btUsed] = '\0';
        logRaw(buffer);
    }
    svcExitProcess();
    for (;;) {
    }
}

extern "C" void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    char buffer[768];

    std::snprintf(buffer, sizeof(buffer),
                  "\n[EXCEPTION] desc=0x%X pc=0x%llX lr=0x%llX sp=0x%llX fp=0x%llX\n",
                  ctx->error_desc, (unsigned long long)ctx->pc.x,
                  (unsigned long long)ctx->lr.x, (unsigned long long)ctx->sp.x,
                  (unsigned long long)ctx->fp.x);
    logRaw(buffer);

    std::snprintf(buffer, sizeof(buffer),
                  "[EXCEPTION] esr=0x%X far=0x%llX pstate=0x%X aarch64=%d\n",
                  ctx->esr, (unsigned long long)ctx->far.x, ctx->pstate,
                  threadExceptionIsAArch64(ctx) ? 1 : 0);
    logRaw(buffer);

    // The fault address alone is ambiguous: it can be a raw host pointer, a
    // guest address, or base + guest address. Printing the arena base and the
    // resulting guest offset removes the ambiguity in one line.
    {
        const auto& arena = DarkRecomp::Horizon::GuestArena::instance();
        const uint64_t arenaBase = uint64_t(reinterpret_cast<uintptr_t>(arena.base()));
        const uint64_t far = ctx->far.x;
        std::snprintf(buffer, sizeof(buffer),
                      "[EXCEPTION] arena base=0x%llX size=0x%llX far-base=%s0x%llX\n",
                      (unsigned long long)arenaBase, (unsigned long long)arena.size(),
                      far >= arenaBase ? "+" : "-",
                      (unsigned long long)(far >= arenaBase ? far - arenaBase
                                                            : arenaBase - far));
        logRaw(buffer);
        // Runtime address of a known symbol; module base = this - its link-time
        // offset, which is how the host pc/lr above get symbolized offline.
        std::snprintf(buffer, sizeof(buffer),
                      "[EXCEPTION] anchor logRaw=0x%llX\n",
                      (unsigned long long)uint64_t(reinterpret_cast<uintptr_t>(&logRaw)));
        logRaw(buffer);
        // Which host thread faulted: the guest `[Thread]` lines and the
        // heartbeat's per-thread dump are keyed by this id, so it names the
        // worker (main, decoder, reader, ...) without guessing from the trace.
        std::snprintf(buffer, sizeof(buffer), "[EXCEPTION] hosttid=%u\n",
                      DarkRecomp::Platform::hostCurrentThreadId());
        logRaw(buffer);
    }

    for (int base = 0; base < 29; base += 6) {
        int used = std::snprintf(buffer, sizeof(buffer), "[EXCEPTION]");
        for (int i = base; i < base + 6 && i < 29; ++i) {
            if (used < 0 || size_t(used) >= sizeof(buffer))
                break;
            used += std::snprintf(buffer + used, sizeof(buffer) - size_t(used),
                                  " x%d=%llX", i, (unsigned long long)ctx->cpu_gprs[i].x);
        }
        if (used > 0 && size_t(used) < sizeof(buffer)) {
            buffer[used++] = '\n';
            buffer[used] = '\0';
            logRaw(buffer);
        }
    }

    // Where the failing thread was inside the recompiled guest code. This is the
    // part that matters: the host PC above is meaningless without a symbol table.
    uint32_t last = 0;
    uint32_t trace[32] = {};
    const uint32_t count = DarkRecomp::Platform::currentGuestTrace(&last, trace, 32);
    if (count) {
        int used = std::snprintf(buffer, sizeof(buffer),
                                 "[EXCEPTION] guest last=0x%08X trace(%u):", last, count);
        for (uint32_t i = 0; i < count; ++i) {
            if (used < 0 || size_t(used) >= sizeof(buffer) - 10)
                break;
            used += std::snprintf(buffer + used, sizeof(buffer) - size_t(used),
                                  " %08X", trace[i]);
        }
        if (used > 0 && size_t(used) < sizeof(buffer)) {
            buffer[used++] = '\n';
            buffer[used] = '\0';
            logRaw(buffer);
        }
    } else {
        logRaw("[EXCEPTION] no guest trace (fault on a non-guest thread)\n");
    }

    svcExitProcess();
    for (;;) {
    }
}

// svcExitProcess and svcBreak are wrapped at link time (see port/CMakeLists.txt).
// They are the last two ways the process can vanish without tripping the user
// exception handler: a teardown path calling svcExitProcess directly, or a fatal
// libnx result that calls svcBreak. Both otherwise exit silently, so the wrappers
// write the reason to the card first. logRaw is used, not DarkSwitchLog: the
// exiting thread may already hold the stdio lock.
extern "C" {
void __real_svcExitProcess(void) __attribute__((noreturn));
void __real_svcExitThread(void) __attribute__((noreturn));
Result __real_svcBreak(u32 reason, uintptr_t address, uintptr_t size);
}

extern "C" void __wrap_svcExitProcess(void) {
    logRaw("[SVC] svcExitProcess called\n");
    __real_svcExitProcess();
    for (;;) {
    }
}

extern "C" void __wrap_svcExitThread(void) {
    logRaw("[SVC] svcExitThread called\n");
    __real_svcExitThread();
    for (;;) {
    }
}

extern "C" Result __wrap_svcBreak(u32 reason, uintptr_t address, uintptr_t size) {
    char buffer[192];
    std::snprintf(buffer, sizeof(buffer),
                  "[SVC] svcBreak reason=0x%08X address=0x%llX size=%llu\n", reason,
                  (unsigned long long)address, (unsigned long long)size);
    logRaw(buffer);
    return __real_svcBreak(reason, address, size);
}

// Independent liveness probe that does not touch the stdio log at all. If the
// main thread dies inside a stdio call, the log lock is left held and every
// other DarkSwitchLog caller blocks; the log then looks like the process died
// even though it is alive. This thread writes the guest-thread snapshot to its
// own file with raw syscalls, so "process gone" can be told apart from "log
// stuck".
Thread gHeartbeatThread;

// Published to the console thread so the on-screen counter can be refreshed by a
// thread that is allowed to block without taking the heartbeat or the log down
// with it.
volatile uint32_t gHeartbeatBeat = 0;
volatile uint32_t gHeartbeatLive = 0;
// The main guest thread's (slot 0) last entered function, published so the
// console can show whether the engine is advancing or parked on one address.
volatile uint32_t gHeartbeatMainFn = 0;
volatile uint32_t gHeartbeatMainId = 0;

void heartbeatMain(void*) {
    const char* path = "sdmc:/switch/TheDarkness/darkness.heartbeat";
    uint32_t beat = 0;
    logRaw("[Heartbeat] started\n");
    for (;;) {
        svcSleepThread(1000000000ull);
        ++beat;
        // Publish the beat before any SD I/O. If a filesystem write below blocks,
        // gHeartbeatBeat still advances and the console keeps showing a rising
        // `hb`, which tells "SD path wedged" apart from "process frozen".
        gHeartbeatBeat = beat;
        uint32_t ids[32] = {};
        uint32_t fns[32] = {};
        uint32_t states[32] = {};
        uint32_t handles[32] = {};
        uint32_t infinite[32] = {};
        const uint32_t live = DarkRecomp::Platform::guestThreadSnapshot(ids, fns, states, handles,
                                                                       infinite, 32);
        gHeartbeatLive = live;
        if (live > 0) {
            gHeartbeatMainId = ids[0];
            gHeartbeatMainFn = fns[0];
        }
        const uint32_t swaps = DarkRecomp::Platform::guestSwapCount();
        const uint32_t entries = DarkRecomp::Platform::guestWatchdogEntries();
        const uint32_t watchdogTicks = DarkRecomp::Platform::guestWatchdogTicks();
        const uint32_t watchdogPhase = DarkRecomp::Platform::guestWatchdogPhase();
        const uint32_t watchdogLoops = DarkRecomp::Platform::guestWatchdogLoops();
        char line[2400];
        int used = std::snprintf(line, sizeof(line),
                                 "beat=%u live=%u sw=%u ge=%u wt=%u wp=%u wl=%u hw=%llu dw=%llu "
                                 "lh=%u lf=%u ld=%u lu=%u rc=%u rf=%u fc=%u kc=%u "
                                 "fb=%08X fa=%08X gi=%08X rb=%08X inRs=%u inVd=%u pst=%u "
                                 "vo=%u vf=%u vw=%08X fw=%08X gw=%08X rw=%08X ws=%02X "
                                 "vfm=%08X vfc=%u "
                                 "ts=%u tr=%u he=%u we=%u wa=%u ph=%X add=%u\n",
                                 beat, live, swaps, entries, watchdogTicks, watchdogPhase,
                                 watchdogLoops,
                                 static_cast<unsigned long long>(
                                     DarkRecomp::Platform::guestHandleWaitCount()),
                                 static_cast<unsigned long long>(
                                     DarkRecomp::Platform::guestDispatcherWaitCount()),
                                 DarkLogSequence(), DarkLogFlushedSequence(),
                                 DarkLogDroppedLines(), DarkLogGiveUps(),
                                 DarkRecomp::Platform::guestD3DReserveCalls(),
                                 DarkRecomp::Platform::guestD3DReserveFull(),
                                 DarkRecomp::Platform::guestD3DFlushCalls(),
                                 DarkRecomp::Platform::guestD3DKickCalls(),
                                 DarkRecomp::Platform::guestD3DKickFenceBefore(),
                                 DarkRecomp::Platform::guestD3DKickFenceAfter(),
                                 DarkRecomp::Platform::guestGpuIdentifierAddress(),
                                 DarkRecomp::Platform::guestRingWriteBackArg(),
                                 DarkRecomp::Platform::guestD3DInReserve(),
                                 DarkRecomp::Platform::guestInVdSwap(),
                                 DarkRecomp::Platform::guestPresentStage(),
                                 DarkRecomp::Platform::guestVideoObserveCalls(),
                                 DarkRecomp::Platform::guestVideoFramesFound(),
                                 DarkRecomp::Platform::guestWmvWaitWord(),
                                 DarkRecomp::Platform::guestKickFenceLow(),
                                 DarkRecomp::Platform::guestGpuIdValue(),
                                 DarkRecomp::Platform::guestRingWriteBackValue(),
                                 DarkRecomp::Platform::guestWmvEventMask(),
                                 DarkRecomp::Platform::guestVideoFrameWord(),
                                 DarkRecomp::Platform::guestVideoFrameChanges(),
                                 DarkRecomp::Platform::guestThreadsStarted(),
                                 DarkRecomp::Platform::guestThreadResumeCalls(),
                                 DarkRecomp::Platform::hostTrampolinesEntered(),
                                 DarkRecomp::Platform::guestWorkerBodies(),
                                 DarkRecomp::Platform::guestWmvStartActive(),
                                 DarkRecomp::Platform::guestWmvPhase(),
                                 DarkRecomp::Platform::guestWmvAddRefCalls());
        for (uint32_t i = 0; i < live && i < 32 && used > 0 && size_t(used) < sizeof(line) - 96;
             ++i) {
            const int wrote = std::snprintf(line + used, sizeof(line) - size_t(used),
                                            "  t%u fn=%08X st=%u inf=%u wh=%08X", ids[i], fns[i],
                                            states[i], infinite[i], handles[i]);
            if (wrote > 0)
                used += wrote;
            // A blocked thread (st != 0) is parked on a kernel object; name it.
            // An event that was never created, or has the wrong type, is the
            // usual reason a wait never returns, and the [Sync] log that would
            // have said so is exactly what a wedged sink hides.
            if (states[i] != 0 && used > 0 && size_t(used) < sizeof(line) - 96) {
                char description[80];
                DarkRecomp::Platform::guestDescribeHandle(handles[i], description,
                                                          sizeof(description));
                const int extra = std::snprintf(line + used, sizeof(line) - size_t(used), " obj=%s",
                                                description);
                if (extra > 0)
                    used += extra;
            }
            if (used > 0 && size_t(used) < sizeof(line) - 2)
                used += std::snprintf(line + used, sizeof(line) - size_t(used), "\n");
            // snprintf reports the length it *would* have written; a clamped
            // value must not underflow the next size computation.
            if (used < 0 || size_t(used) >= sizeof(line))
                used = int(sizeof(line)) - 1;
        }
        // Where the main thread (slot 0) is looping. The stall watchdog reports
        // this too, but it runs through the RAM log, which is exactly what a
        // wedged log hides; the heartbeat's raw channel cannot be silenced by it.
        {
            uint32_t mainLast = 0;
            uint32_t mainTrace[40] = {};
            const uint32_t mainCount =
                DarkRecomp::Platform::guestThreadTraceBySlot(0, &mainLast, mainTrace, 40);
            if (used > 0 && size_t(used) < sizeof(line) - 64) {
                used += std::snprintf(line + used, sizeof(line) - size_t(used),
                                      "  main last=%08X trace(%u):", mainLast, mainCount);
                for (uint32_t i = 0; i < mainCount && size_t(used) < sizeof(line) - 12; ++i)
                    used += std::snprintf(line + used, sizeof(line) - size_t(used), " %08X",
                                          mainTrace[i]);
                if (size_t(used) < sizeof(line) - 2)
                    used += std::snprintf(line + used, sizeof(line) - size_t(used), "\n");
            }
        }
        // telem-71: where the detached WMV start driver (its own host thread, so
        // absent from the guest thread table above) is parked. Without this the
        // heartbeat shows only wa=1 forever and says nothing about the function
        // start is blocked in.
        {
            uint32_t wmvLast = 0;
            uint32_t wmvTrace[32] = {};
            const uint32_t wmvCount = DarkRecomp::Platform::guestWmvDriverTrace(
                &wmvLast, wmvTrace, 32);
            if ((wmvLast || wmvCount) && used > 0 && size_t(used) < sizeof(line) - 64) {
                used += std::snprintf(line + used, sizeof(line) - size_t(used),
                                      "  wmv last=%08X trace(%u):", wmvLast, wmvCount);
                for (uint32_t i = 0; i < wmvCount && size_t(used) < sizeof(line) - 12; ++i)
                    used += std::snprintf(line + used, sizeof(line) - size_t(used), " %08X",
                                          wmvTrace[i]);
                if (size_t(used) < sizeof(line) - 2)
                    used += std::snprintf(line + used, sizeof(line) - size_t(used), "\n");
            }
        }
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
        if (fd >= 0) {
            ::write(fd, line, size_t(used > 0 ? used : 0));
            ::close(fd);
        }
        // Flush the guest log's RAM ring to darkness.log through a freshly
        // opened descriptor. One writer (this thread) and open/write/close per
        // second avoids the permanently blocked descriptor that silenced every
        // earlier sink. Only lines that were actually written are committed, so
        // a failed open or a short write retries them next beat.
        const char* logPath = DarkLogPath();
        if (logPath) {
            static char flushBuffer[65536];
            const uint32_t bytes = DarkLogFlushPending(flushBuffer, sizeof(flushBuffer));
            if (bytes) {
                const int lfd = ::open(logPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
                if (lfd >= 0) {
                    const ssize_t wrote = ::write(lfd, flushBuffer, bytes);
                    ::close(lfd);
                    if (wrote >= 0)
                        DarkLogCommitFlush();
                }
            }
        }
        // This thread must never block on the display. The heartbeat's own file
        // (raw syscalls, no stdio) and `darkness.raw` are the liveness channel;
        // consoleUpdate runs on its own thread below so a wedged display cannot
        // stop the heartbeat or the main log.
        {
            char raw[256];
            const int rawUsed =
                std::snprintf(raw, sizeof(raw),
                              "[hb %u live=%u sw=%u ge=%u wt=%u wp=%u wl=%u hw=%llu dw=%llu lh=%u lf=%u ld=%u lu=%u pst=%u vo=%u vf=%u vw=%08X fw=%08X gw=%08X rw=%08X ws=%02X vfm=%08X vfc=%u rc=%u rf=%u]\n",
                              beat, live, swaps, entries, watchdogTicks, watchdogPhase,
                              watchdogLoops,
                              static_cast<unsigned long long>(
                                  DarkRecomp::Platform::guestHandleWaitCount()),
                              static_cast<unsigned long long>(
                                  DarkRecomp::Platform::guestDispatcherWaitCount()),
                              DarkLogSequence(), DarkLogFlushedSequence(), DarkLogDroppedLines(),
                              DarkLogGiveUps(), DarkRecomp::Platform::guestPresentStage(),
                              DarkRecomp::Platform::guestVideoObserveCalls(),
                              DarkRecomp::Platform::guestVideoFramesFound(),
                              DarkRecomp::Platform::guestWmvWaitWord(),
                              DarkRecomp::Platform::guestKickFenceLow(),
                              DarkRecomp::Platform::guestGpuIdValue(),
                              DarkRecomp::Platform::guestRingWriteBackValue(),
                              DarkRecomp::Platform::guestWmvEventMask(),
                              DarkRecomp::Platform::guestVideoFrameWord(),
                              DarkRecomp::Platform::guestVideoFrameChanges(),
                              DarkRecomp::Platform::guestD3DReserveCalls(),
                              DarkRecomp::Platform::guestD3DReserveFull());
            if (rawUsed > 0)
                logRaw(raw);
        }
        // telem-62: probe a started-but-never-run thread once in a while. The
        // result goes on the raw channel so a wedged stdio log cannot hide it.
        if (beat >= 20 && (beat % 10) == 0) {
            char stuck[160];
            if (DarkRecomp::Platform::guestProbeStuckThread(stuck, sizeof(stuck)))
                logRaw(stuck);
        }
    }
}

Thread gConsoleThread;

// Refreshes the on-screen console from the heartbeat values. If the display
// wedges, consoleUpdate blocks here and this thread alone stops; the heartbeat,
// the raw log and the main log keep going, which is what tells the two cases
// apart.
//
// `sec` is this thread's own counter and has no dependency on the SD card or on
// the heartbeat thread, so a frozen screen means the display or the process is
// gone, while a rising `sec` next to a stalled `hb` proves the process is alive
// and only the SD logging path wedged.
void consoleMain(void*) {
    uint32_t sec = 0;
    uint32_t lastSeq = 0;
    bool dumpedTail = false;
    for (;;) {
        svcSleepThread(1000000000ull);
        ++sec;
        mutexLock(&g_consoleMutex);
        if (g_consoleStop) {
            mutexUnlock(&g_consoleMutex);
            return;
        }
        const uint32_t seq = DarkLogTailSequence();
        std::printf("[alive sec=%u hb=%u live=%u main=t%u@%08X logseq=%u]\n", sec,
                    uint32_t(gHeartbeatBeat), uint32_t(gHeartbeatLive),
                    uint32_t(gHeartbeatMainId), uint32_t(gHeartbeatMainFn), seq);
        // When the guest log stops advancing, show its final lines on the
        // console (RAM only) so they survive a wedged SD writer.
        if (seq != 0 && seq == lastSeq && !dumpedTail) {
            dumpedTail = true;
            const uint32_t count = DarkLogTailCount();
            const uint32_t first = count > 14 ? count - 14 : 0;
            std::printf("[LOGDONE seq=%u] tail:\n", seq);
            for (uint32_t i = first; i < count; ++i)
                std::printf("%s", DarkLogTailAt(i));
        }
        lastSeq = seq;
        if (g_consoleReady)
            consoleUpdate(nullptr);
        mutexUnlock(&g_consoleMutex);
    }
}

// A Horizon applet must keep draining its message queue: the system delivers
// focus changes and the exit request through it, and an applet that never
// acknowledges them is treated as hung. The guest owns the main thread forever
// (the engine's own loop), so this side thread pumps the queue. Every message is
// logged, so an externally forced exit can be told apart from an exit request
// the system actually sent.
Thread gAppletPumpThread;

void appletPumpMain(void*) {
    uint32_t loops = 0;
    logRaw("[Applet] pump started\n");
    for (;;) {
        u32 msg = 0;
        const Result rc = appletGetMessage(&msg);
        if (R_SUCCEEDED(rc)) {
            char buffer[96];
            std::snprintf(buffer, sizeof(buffer), "[Applet] message 0x%08X\n", msg);
            logRaw(buffer);
            if (!appletProcessMessage(msg)) {
                logRaw("[Applet] exit request received\n");
                svcExitProcess();
            }
        } else if (++loops == 60) {
            loops = 0;
            logRaw("[Applet] pump alive (60 polls)\n");
        }
        svcSleepThread(16000000ull); // one video frame at ~60 Hz
    }
}

// Strong override for the weak guestFramePresent in ppc_runtime.cpp. VdSwap calls
// this once per guest frame flip. The reference's frame loop is paced by the
// Windows D3D11 Present; with VdSwap as a no-op the Horizon build runs it
// unthrottled, and the frame thread then starves the heartbeat, watchdog and
// on-screen console threads (each of which needs to be scheduled to log). Taking
// a 60 Hz budget here restores their liveness. The periodic marker proves the
// loop is actually advancing rather than wedged.
namespace DarkRecomp::Platform {

volatile uint32_t gPresentStage = 0;

uint32_t guestPresentStage() {
    return gPresentStage;
}

// Called from the deko3d present path (host_render.cpp) so the heartbeat's `pst`
// field reports how far the present call got, even when every log sink is wedged:
// 1 = inside VdSwap, 3 = image acquired, 4 = commands submitted, 5 = image
// presented, 2 = VdSwap returned. A frozen `pst` names the blocking deko3d call.
extern "C" void darkPresentStage(uint32_t stage) {
    gPresentStage = stage;
}

void guestFramePresent() {
    static uint32_t frames = 0;
    ++frames;
    gPresentStage = 1;
    if (frames == 1 || frames % 300 == 0) {
        char buffer[96];
        std::snprintf(buffer, sizeof(buffer), "[Video] frame %u flipped (paced to 60 Hz)\n", frames);
        DarkSwitchLog(buffer);
    }
    // Hand the frame to the display path. With deko3d up this acquires a
    // framebuffer and presents; otherwise it is a no-op and the explicit sleep
    // below still paces the guest loop.
    // Publish everything the draw observer accumulated this frame, then render
    // the resulting list. Commit happens once per guest flip, so the renderer
    // never sees a half-built frame.
    feedCommitFrame();
    DarkRecomp::Horizon::renderPresent(frames);
    // A little under one 60 Hz frame: the guest's own per-frame work already
    // costs time, so this lands near the real cadence instead of a strict 16.7 ms.
    svcSleepThread(15000000ull);
    gPresentStage = 2;
}

} // namespace DarkRecomp::Platform

int main(int argc, char** argv) {
    // Opened before the console so that a failure in consoleInit is still
    // recorded on the card.
    const char* logPath = openLogFile();
    // Separates consecutive launches in the appended darkness.raw. If a run
    // faults, its dump sits between two of these markers.
    logRaw("\n===== run start =====\n");

    mutexInit(&g_consoleMutex);
    // The deko3d renderer and the text console both want the default window, so
    // only one is brought up: the renderer when deko3d is available (all
    // diagnostics then live in darkness.log / .raw / .heartbeat), otherwise the
    // text console. renderInit runs before the first logf and before the
    // heartbeat thread, so a fault inside it would otherwise leave no trace:
    // logRaw writes darkness.raw immediately.
    logRaw("[Boot] renderInit begin\n");
    const bool rendering = DarkRecomp::Horizon::renderInit();
    logRaw(rendering ? "[Boot] renderInit ok\n" : "[Boot] renderInit failed\n");
    if (!rendering) {
        consoleInit(NULL);
        g_consoleReady = true;
    }

    // nxlink only redirects stderr, so the on-screen console keeps stdout.
    // __appInit does not bring up BSD sockets, so initialise them first; if the
    // applet has no permission, the console stays the only log sink.
    if (__nxlink_host.s_addr != 0 && R_SUCCEEDED(socketInitializeDefault()))
        nxlinkStdioForDebug();

    logf("\n===== run start =====\n");
    logf("The Darkness -- Nintendo Switch skeleton\n");
    logf("build: telem-102 (advance-gate inputs: real f12/f27 + session vt targets; M3.2)\n");
    logf("renderer: %s\n",
         rendering ? "deko3d (text console off, diagnostics in darkness.log/.raw/.heartbeat)"
                   : "text console");
    logf("log: %s\n", logPath ? logPath : "console only (no writable sdmc path)");

    const char* gamePath = findGameFile(argc, argv);
    if (!gamePath) {
        logf("default.xex not found.\n"
             "Put your extracted dump here:\n"
             "  sdmc:/switch/TheDarkness/default.xex\n");
        park();
        return 1;
    }
    logf("game: %s\n", gamePath);
    // The file imports resolve "game:", "cache:" and Content mounts against
    // this directory. It must be set before the guest reaches _xstart.
    DarkRecomp::Platform::setGuestGamePath(gamePath);

    const auto& arena = DarkRecomp::Horizon::GuestArena::instance();
    if (!arena.base() || arena.size() < 0x83E00000u) {
        logf("guest arena too small: %zu MiB available, at least 2110 MiB needed.\n",
             arena.size() >> 20);
        logf("The kernel refused svcSetHeapSize; try launching from title override "
             "(hold R on a game) or hbmenu with full memory.\n");
        park();
        return 1;
    }
    logf("guest arena: %zu MiB\n", arena.size() >> 20);
    // Printed here as well as in the fault dump so the arena base and a known
    // symbol address are on hand even when the run ends without an exception.
    logf("guest arena base=0x%llX\n",
         (unsigned long long)uint64_t(reinterpret_cast<uintptr_t>(arena.base())));
    logf("anchor logRaw=0x%llX\n",
         (unsigned long long)uint64_t(reinterpret_cast<uintptr_t>(&logRaw)));

    DarkRecomp::Horizon::DecodedXex xex;
    const char* error = nullptr;
    if (!DarkRecomp::Horizon::loadXexFile(gamePath, xex, &error)) {
        logf("XEX: %s\n", error ? error : "unknown error");
        park();
        return 1;
    }
    logf("revision: %s\n", xex.revisionName);
    logf("image: %u bytes, header: %u bytes\n", xex.imageSize, xex.headerSize);

    if (!DarkRecomp::Horizon::loadGuestImage(xex, gState, &error)) {
        logf("LOAD: %s\n", error ? error : "unknown error");
        park();
        return 1;
    }
    logf("dispatch table installed, starting _xstart\n");

    // telem-63: the guest main thread runs at the same preemptive priority as
    // the guest workers (0x3B), so the kernel time-slices them. Raising main
    // above the workers (the old 0x28) made strict priority starve the workers
    // whenever main busy-waited; leaving them equal without time-slicing made
    // main's own wakeup starve instead. 0x3B fixes both by enabling round-robin.
    s32 mainPriority = -1;
    if (R_SUCCEEDED(svcGetThreadPriority(&mainPriority, CUR_THREAD_HANDLE)))
        logf("main thread priority=%d\n", int(mainPriority));
    const Result prioRc = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3B);
    logf("main thread priority -> %d (rc=0x%08X)\n", 0x3B, uint32_t(prioRc));

    // Started before the guest so the probe is already ticking when the guest
    // reaches the stall point.
    logf("threadCreate(heartbeat)=0x%08X\n",
         uint32_t(threadCreate(&gHeartbeatThread, heartbeatMain, nullptr, nullptr, 0x4000, 0x27, -2)));
    logf("threadStart(heartbeat)=0x%08X\n", uint32_t(threadStart(&gHeartbeatThread)));

    // The applet message queue must be drained while the guest runs; see
    // appletPumpMain.
    logf("threadCreate(pump)=0x%08X\n",
         uint32_t(threadCreate(&gAppletPumpThread, appletPumpMain, nullptr, nullptr, 0x4000, 0x27, -2)));
    logf("threadStart(pump)=0x%08X\n", uint32_t(threadStart(&gAppletPumpThread)));

    // The only thread allowed to touch the text console. It can block without
    // taking the heartbeat, the raw log or the main log with it. With the deko3d
    // renderer up there is no console to refresh, so it is not started.
    if (!rendering) {
        logf("threadCreate(console)=0x%08X\n",
             uint32_t(threadCreate(&gConsoleThread, consoleMain, nullptr, nullptr, 0x4000, 0x27, -2)));
        logf("threadStart(console)=0x%08X\n", uint32_t(threadStart(&gConsoleThread)));
    }

    if (!DarkRecomp::Horizon::runGuest(gState, &error)) {
        logf("GUEST: %s\n", error ? error : "unknown error");
    }

    park();
    DarkRecomp::Horizon::renderShutdown();
    return 0;
}
