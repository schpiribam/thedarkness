#pragma once
#include <cstdint>

// Bridge between the Horizon image loader and the guest kernel implementation
// in port/platform/xbox_imports_thread.cpp.
//
// The loader owns the arena and builds the main thread's PCR/TLS; the import
// layer needs the same facts to serve KeTls*, ExCreateThread and the object
// manager. Everything is handed over once, before _xstart runs.

struct PPCContext; // global; the generated ppc_context.h defines it

namespace DarkRecomp::Platform {

// `tlsTemplate` is the XEX static TLS image; `tlsSize` its declared size.
// New threads copy it to pcr+0xab0 exactly like Memory::initThreadStorage.
void initializeGuestKernel(uint8_t* base, uint32_t arenaSize, const uint8_t* tlsTemplate,
                           uint32_t tlsSize, uint32_t mainPcr, uint32_t mainStackLow,
                           uint32_t mainStackSize);

// True when [address, address + bytes) lies inside the guest arena. All guest
// pointers that the imports dereference must pass this check; the arena is a
// single mapping, so no protection query is needed.
bool guestArenaSpan(uint32_t address, uint32_t bytes);

// The main guest thread's PPC context. The watchdog samples it like any other
// thread, and the loader runs _xstart on it so the two see the same registers.
PPCContext* mainThreadContext();

// Diagnostic for the Horizon exception handler: copies the calling guest
// thread's last entered function into *last and up to `count` recent dispatch
// addresses into `trace` (oldest first). Returns the number of trace entries
// written, or 0 when the caller is not a guest thread. Reads the thread's live
// context, so it reports where the faulting thread actually was.
uint32_t currentGuestTrace(uint32_t* last, uint32_t* trace, uint32_t count);

// Out-of-band snapshot of every live guest thread, for a heartbeat that runs
// outside the stdio log: fills up to `max` entries of (hostId, lastFunction,
// waitState, waitHandle, waitInfinite) and returns the number of live guest
// threads. Values are read without stopping the threads, so they are a
// diagnostic sample, not a frozen state.
uint32_t guestThreadSnapshot(uint32_t* hostIds, uint32_t* lastFunctions, uint32_t* waitStates,
                             uint32_t* waitHandles, uint32_t* waitInfinite, uint32_t max);

// Names the kernel object a handle refers to (type letter, signal state, limit,
// reference count), or "none". Lets the stall diagnostic say which object a
// blocked thread is parked on without going through the RAM log.
uint32_t guestDescribeHandle(uint32_t handle, char* buffer, uint32_t size);

// Total handle waits and dispatcher waits seen so far; the heartbeat prints them
// so a rising count proves the guest is polling rather than blocked forever.
uint64_t guestHandleWaitCount();
uint64_t guestDispatcherWaitCount();

// Number of guest functions entered across all threads in the watchdog's most
// recent one-second sample. A non-zero value proves the guest is still
// executing; a frozen zero with rising `hb` means it is parked in a wait.
uint32_t guestWatchdogEntries();

// Watchdog samples completed so far. The watchdog logs a [Beat] every sample, so
// a frozen `ge` next to a rising tick count means the log producer stopped, not
// the watchdog: the two are distinguishable only through this counter, which the
// heartbeat reports on its raw channel.
uint32_t guestWatchdogTicks();

// The step the watchdog is currently inside (0 sleeping, 1 tick started, 2
// thread loop done, 3 [Beat] logged). A frozen tick count plus this phase says
// exactly which call wedged it.
uint32_t guestWatchdogPhase();

// Watchdog loop iterations, counted before the active check. Rising with a
// frozen tick count means the sleep returns and the tick is being skipped.
uint32_t guestWatchdogLoops();

// telem-59: guest thread start / resume accounting. A decoder thread created
// suspended (ExCreateThread flags&1) shows up in `resumes` only if the guest
// actually calls KeResumeThread/NtResumeThread for it; `started` counts host
// threads really launched. A pair that never moves while the guest draws the
// video quad pins the blocker to "the decoder threads were never resumed".
uint32_t guestThreadsStarted();
uint32_t guestThreadResumeCalls();

// telem-61: host threads that actually reached guestThreadEntry. Paired with
// guestThreadsStarted() this separates "the host thread was launched but never
// ran" (paused before its first instruction, or never scheduled) from "it ran".
uint32_t guestWorkerBodies();

// telem-62: fills `out` with a diagnostic line about the first started guest
// thread whose body never entered (pause+dump+resume), or returns 0 when there
// is none / the probe budget is spent.
uint32_t guestProbeStuckThread(char* out, uint32_t size);

// Copies guest thread slot `slot`'s last entered function and up to `count`
// recent dispatch addresses (oldest first) into the caller's arrays. Returns the
// number of trace entries written, or 0 when the slot is not live. Unlike
// currentGuestTrace this reads any slot, so the heartbeat can report where the
// main thread is even while that thread is wedged inside a log or a wait.
uint32_t guestThreadTraceBySlot(uint32_t slot, uint32_t* last, uint32_t* trace, uint32_t count);

// VdSwap calls seen so far. The port only logs the first one, so this counter is
// how the heartbeat tells a running frame loop from a single flip: it rises at
// ~60/s when the engine presents and stays at 1 when it never reaches the loop.
uint32_t guestSwapCount();

// D3D command-emitter diagnostics, installed as strong overrides of the
// generated leaves. They let the heartbeat tell a busy but wedged ring from a
// real frame loop: reserveFull rising means the command ring is perpetually
// full, flush/kick rising means the guest keeps submitting but nothing consumes
// the ring, and kick fence values pin the completion token a GPU would advance.
uint32_t guestD3DReserveCalls();
uint32_t guestD3DReserveFull();
uint32_t guestD3DFlushCalls();
uint32_t guestD3DKickCalls();
uint32_t guestD3DKickFenceBefore();
uint32_t guestD3DKickFenceAfter();
uint32_t guestGpuIdentifierAddress();
uint32_t guestRingWriteBackArg();
// In-flight markers for imports (which never update the guest call trace).
uint32_t guestD3DInReserve();
uint32_t guestInVdSwap();
// Guest frame present (VdSwap -> guestFramePresent) stage: 0 idle, 1 entered,
// 2 returned from the pacing sleep.
uint32_t guestPresentStage();

// telem-57: video-container-selector reach. `calls` counts observeVideo entries
// and `frames` those that found a non-zero frame pointer, so the heartbeat shows
// whether the video path runs (and whether a frame ever appears) even when a hard
// exit truncates the log tail.
uint32_t guestVideoObserveCalls();
uint32_t guestVideoFramesFound();
// telem-81: live material frame slot and how many times it changed. The selector
// anchor fires before the movie player starts, so a zero there is not evidence
// that the decoder never produced a frame.
uint32_t guestVideoFrameWord();
uint32_t guestVideoFrameChanges();

// telem-69: 1 while the detached WMV start driver owns the player (and the
// per-frame pump is muted), 0 otherwise. A run that never returns to 0 shows
// start is blocked before it finishes its prologue.
uint32_t guestWmvStartActive();

// telem-70: stage bitmask for the movie path, so a run whose log tail is lost
// still reports how far it got: bit0 ctor, bit1 pump, bit2 kick issued,
// bit3 start body entered, bit4 reader worker entered, bit5 start body returned.
uint32_t guestWmvPhase();

// telem-94: 32-bit count of InterlockedIncrement (slot vt+4 = sub_828DCB98)
// calls. The consumer's queue getter calls it once per dequeued slot; a
// runaway count means the consumer is spinning in the refcount CAS loop while
// the queue stops draining.
uint32_t guestWmvAddRefCalls();

// telem-79: the movie player's completion handshake, sampled live, plus the
// state the kick leaves behind: the 64-bit completion fence, the GPU identifier
// slot a GPU would answer at, and the RPtr write-back slot. A GPU would move all
// three; with none they stay put, which is what the completion stub must fake.
// telem-80: the wait word is the KEVENT *state* at player+0x68 (telem-79 read the
// constant header at +0x64), and guestWmvEventMask reports one bit per embedded
// KEVENT in the block that starts at player+0x54.
uint32_t guestWmvPlayerAddress();
uint32_t guestWmvWaitWord();
uint32_t guestWmvEventAddress(uint32_t index);
uint32_t guestWmvEventMask();
uint32_t guestKickFenceLow();
uint32_t guestGpuIdValue();
uint32_t guestRingWriteBackValue();

// telem-71: last guest function and recent call chain of the detached WMV start
// driver. It runs on its own host thread and is not in the guest thread table,
// so this is the only way the heartbeat can show where start is parked.
uint32_t guestWmvDriverTrace(uint32_t* last, uint32_t* trace, uint32_t count);

// Called once per guest frame flip (VdSwap). The reference's frame loop is paced
// by the Windows D3D11 Present; with VdSwap as a no-op the Horizon build runs it
// unthrottled, and one guest thread then starves the host's heartbeat, watchdog
// and on-screen console threads. The Horizon layer overrides this to sleep to a
// 60 Hz budget; the weak default does nothing so the host-side link test needs
// no platform services.
void guestFramePresent();

// Audio render-driver worker, mirroring AudioRenderDriver in
// runtime/native/audio_driver.cpp. `audioRenderRegister` starts a dedicated host
// thread that invokes the guest render callback once per PCM quantum; the
// callback fills a frame and the guest submits it through
// XAudioSubmitRenderDriverFrame. Without this thread the engine's audio producer
// parks forever and the frame loop stops at the menu boundary. There is no host
// audio device yet, so the produced PCM is discarded. All three return an
// HRESULT the XAudio2 imports hand back to the guest; the token written to
// `driverOut` is what the guest passes back to submit/unregister.
uint32_t audioRenderRegister(uint32_t guestCallback, uint32_t rawArgument, uint32_t driverOut);
uint32_t audioRenderUnregister(uint32_t token);
uint32_t audioRenderSubmit(uint32_t token);

// telem-66: run a guest function once on its own host thread with a fresh guest
// stack/PCR/TLS, mirroring how the guest would enter it from a worker. The WMV
// intro player's blocking start loop (sub_828E5570) is never dispatched by the
// movie widget (which drives the player through the per-frame pump only), yet it
// is the sole path that resumes the reader worker (object+276) and runs the
// player's clock/seek setup -- so the .wmv is opened but never read and no frame
// is produced. `entry` is called as entry(self) with r4=argument through
// PPCSafeIndirect and `tag` only labels the log lines. Returns false (without
// starting anything) if no thread slot, stack or host thread is available.
bool guestSpawnDetachedCall(uint32_t entry, uint32_t self, uint32_t argument, uint32_t stackSize,
                            uint32_t tag);

} // namespace DarkRecomp::Platform
