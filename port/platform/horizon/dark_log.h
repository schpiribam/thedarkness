#pragma once

#include <cstdint>

// Console logging for the Horizon build.
//
// DarkSwitchLog is the strong override of the platform layer's weak sink: every
// diagnostic in port/platform ends up here. It appends to a RAM ring and mirrors
// to the svc debug channel (nxlink -s). It does NOT write to stdout (the libnx
// console is single-threaded) and it does NOT touch a long-lived SD descriptor
// (which wedged under guest filesystem load). The heartbeat thread flushes the
// ring to `path` once a second through a freshly opened descriptor.
void DarkSwitchLog(const char* text);

// Records the flush target for the heartbeat's ring drain. No descriptor is
// opened here; returns false only when `path` is empty.
bool DarkLogOpenFile(const char* path);

void DarkLogCloseFile();

// A RAM ring of every recorded log line. DarkSwitchLog appends here on every
// call; the heartbeat thread is the only consumer and flushes the pending lines
// to the SD card once a second through a freshly opened descriptor. This keeps
// the log producer (any guest thread) off the filesystem entirely, so a wedged
// filesystem write cannot silence the log the way it did when a descriptor was
// held open for the process lifetime.
uint32_t DarkLogTailSequence();
uint32_t DarkLogTailCount();
const char* DarkLogTailAt(uint32_t index);

// Path chosen by DarkLogOpenFile, or nullptr when no file was opened.
const char* DarkLogPath();

// Number of lines recorded so far (monotonic).
uint32_t DarkLogSequence();

// Producer/consumer cursors for the RAM ring. The heartbeat prints the gap so a
// wedged log can be told from "the guest stopped producing": a rising producer
// with a frozen consumer means the flush/file path is stuck, and two equal
// frozen values mean no thread is logging at all.
uint32_t DarkLogFlushedSequence();
uint32_t DarkLogDroppedLines();
uint32_t DarkLogGiveUps();

// Copies not-yet-flushed lines (each '\n'-terminated) into `out`, up to
// `bufferSize` bytes, without advancing the cursor. Call DarkLogCommitFlush once
// the bytes have actually been written, so a failed write does not lose them.
// Returns the bytes written.
uint32_t DarkLogFlushPending(char* out, uint32_t bufferSize);

// Advances the flush cursor past the lines copied by the last successful
// DarkLogFlushPending.
void DarkLogCommitFlush();
