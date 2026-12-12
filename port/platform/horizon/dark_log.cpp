// Strong replacement for the weak DarkSwitchLog in port/platform/ppc_runtime.cpp.
//
// The weak default writes to stderr, which is invisible on Horizon. This one
// feeds the svc debug channel (nxlink -s) and a RAM ring that the heartbeat
// thread flushes to the SD card once a second.
//
// It deliberately does NOT write to stdout. libnx's console is not thread safe:
// stdout is redirected to the console device and works by drawing into the
// framebuffer (`framebufferBegin`, which aborts the process with
// LibnxError_BadGfxDequeueBuffer if a second thread dequeues while a slot is
// still held). DarkSwitchLog is called from the guest's worker threads, so
// letting it touch stdout races the dedicated console thread's consoleUpdate and
// kills the process mid-run. The screen status is produced entirely by the
// console thread, which is the only thread allowed near the display.
//
// DarkSwitchLog does not touch the SD card at all. Every earlier SD sink that
// wrote through a descriptor held open for the process lifetime stopped
// recording a few seconds in: the guest floods the filesystem service, and a
// guest thread that had entered DarkSwitchLog ended up blocked forever inside
// the write while holding the sink's lock, so every later line was dropped.
// The heartbeat's own file, which opens/writes/closes per second, survived, so
// the log now takes the same shape: producers only append to this RAM ring, and
// one consumer (the heartbeat thread) flushes the pending lines to a freshly
// opened descriptor.

#include "dark_log.h"

#include <switch.h>

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

// Chosen by DarkLogOpenFile; the heartbeat flushes pending lines here.
char gLogPath[512];
bool gLogPathSet = false;

// RAM ring of recorded lines. Producers only touch gTailHead; the heartbeat
// thread is the only reader/flusher, so no lock is needed. Sized to hold a whole
// run's worth of lines (a session produces on the order of a few thousand), so
// the once-a-second flush never laps the producer and loses data.
constexpr uint32_t kTailLines = 16384;
constexpr uint32_t kTailLen = 256;
char gTail[kTailLines][kTailLen];
std::atomic<uint32_t> gTailHead{0};
std::atomic<uint32_t> gTailFlushed{0};
std::atomic<uint32_t> gTailDropped{0};
// Lines discarded because the producer lock could not be taken. A rising value
// means a thread was lost between test_and_set and clear, pinning the ring.
std::atomic<uint32_t> gTailGiveUps{0};
// Lines copied by the most recent DarkLogFlushPending but not yet committed.
uint32_t gTailPending = 0;

// Serialises concurrent producers. The previous lock-free load/memcpy/store let
// two threads publish the same slot; worse, a producer descheduled between its
// load and its store leaves its own store writing the *old* head back, so the
// published head can never advance past that point and every later line is
// dropped while the flush sees "nothing pending". That silently ended the log
// under the load of many guest threads all logging. A bounded spin mirrors
// logRaw: the critical section is one short memcpy, and dropping a diagnostic
// line is far preferable to blocking the caller.
std::atomic_flag gTailLock = ATOMIC_FLAG_INIT;

void ringAppend(const char* text) {
    const size_t len = std::strlen(text);
    const size_t n = len < (kTailLen - 1) ? len : (kTailLen - 1);
    for (int i = 0; i < 200000; ++i) {
        if (!gTailLock.test_and_set(std::memory_order_acquire)) {
            const uint32_t head = gTailHead.load(std::memory_order_relaxed);
            char* slot = gTail[head % kTailLines];
            std::memcpy(slot, text, n);
            slot[n] = '\0';
            gTailHead.store(head + 1, std::memory_order_release);
            gTailLock.clear(std::memory_order_release);
            return;
        }
        if ((i & 0x3FF) == 0)
            svcSleepThread(0);
    }
    gTailGiveUps.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

bool DarkLogOpenFile(const char* path) {
    if (!path || !*path)
        return false;
    std::strncpy(gLogPath, path, sizeof(gLogPath) - 1);
    gLogPath[sizeof(gLogPath) - 1] = '\0';
    gLogPathSet = true;
    // The file itself is truncated/created by the first heartbeat flush; the
    // sink no longer keeps a descriptor open.
    return true;
}

void DarkLogCloseFile() {
    gLogPathSet = false;
}

void DarkSwitchLog(const char* text) {
    if (!text || !*text)
        return;
    ringAppend(text);
    // The svc debug channel is intentionally not written here. When the emulator
    // or debugger does not drain it, svcOutputDebugString blocks the calling
    // thread. Because every guest thread logs through this sink, one backed-up
    // burst wedged the whole guest: the watchdog stopped on its first 22-line
    // [Trace] sample (its tick counter froze at 4 while the heartbeat kept
    // beating) and the ring's producer cursor froze right after that burst. The
    // ring flushed by the heartbeat is the reliable log; losing the nxlink mirror
    // is worth never blocking a guest thread here.
}

const char* DarkLogPath() {
    return gLogPathSet ? gLogPath : nullptr;
}

uint32_t DarkLogSequence() {
    return gTailHead.load(std::memory_order_acquire);
}

uint32_t DarkLogFlushPending(char* out, uint32_t bufferSize) {
    if (!out || !bufferSize)
        return 0;
    const uint32_t head = gTailHead.load(std::memory_order_acquire);
    uint32_t flushed = gTailFlushed.load(std::memory_order_relaxed);
    // If the producer lapped us, skip the overwritten lines rather than emit
    // torn ones.
    if (head - flushed > kTailLines) {
        gTailDropped.fetch_add(head - flushed - kTailLines, std::memory_order_relaxed);
        flushed = head - kTailLines;
    }
    uint32_t copied = 0;
    uint32_t written = 0;
    while (flushed + copied < head && written + 1 < bufferSize) {
        const char* line = gTail[(flushed + copied) % kTailLines];
        const uint32_t remaining = bufferSize - written - 1;
        const uint32_t n = uint32_t(std::strlen(line));
        const uint32_t need = n + (n && line[n - 1] != '\n' ? 1u : 0u);
        if (need > remaining) {
            // Line does not fit; stop and retry it on the next flush.
            break;
        }
        std::memcpy(out + written, line, n);
        written += n;
        // Normalise the line ending to '\n' so the file splits cleanly.
        if (n && line[n - 1] != '\n')
            out[written++] = '\n';
        ++copied;
    }
    out[written] = '\0';
    gTailPending = copied;
    return written;
}

void DarkLogCommitFlush() {
    if (!gTailPending)
        return;
    gTailFlushed.fetch_add(gTailPending, std::memory_order_release);
    gTailPending = 0;
}

uint32_t DarkLogTailSequence() {
    return gTailHead.load(std::memory_order_acquire);
}

uint32_t DarkLogFlushedSequence() {
    return gTailFlushed.load(std::memory_order_acquire);
}

uint32_t DarkLogDroppedLines() {
    return gTailDropped.load(std::memory_order_acquire);
}

uint32_t DarkLogGiveUps() {
    return gTailGiveUps.load(std::memory_order_acquire);
}

uint32_t DarkLogTailCount() {
    return 0;
}

const char* DarkLogTailAt(uint32_t index) {
    (void)index;
    return "";
}
