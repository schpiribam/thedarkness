#pragma once
#include <cstdint>

// Host services the platform layer needs for guest threads and blocking waits.
//
// The Windows runtime uses std::mutex, std::condition_variable and Win32
// threads directly. The NRO links with -nostdlib++, so neither libstdc++
// synchronisation nor std::thread is available. This header is the small
// interface the platform layer uses instead; port/platform/horizon implements
// it on libnx primitives (Mutex, CondVar, threadCreate).
//
// Everything here is deliberately opaque: platform code may hold and pass
// HostMutex*, HostCondVar* and HostThread*, but never dereferences them. That
// keeps port/platform/*.cpp free of libnx, as the plain AArch64 build requires.
//
// The implementations never allocate with new/delete (operator new lives in
// libstdc++ on this toolchain), so the pools are fixed-size.

namespace DarkRecomp::Platform {

struct HostMutex;
struct HostCondVar;
struct HostThread;

// Non-recursive mutex, created once and never destroyed.
HostMutex* hostMutexCreate();
void hostMutexLock(HostMutex* mutex);
void hostMutexUnlock(HostMutex* mutex);

// Condition variable bound to a mutex at wait time, matching libnx/pthread.
HostCondVar* hostCondVarCreate();
// Returns true when woken, false on timeout. UINT64_MAX waits forever. The
// mutex is held again on return.
bool hostCondVarWait(HostCondVar* cond, HostMutex* mutex, uint64_t timeoutNanoseconds);
void hostCondVarNotifyAll(HostCondVar* cond);

// Creates a thread that is not running yet. The trampoline is called with
// `argument` once hostThreadStart runs. The host stack is separate from the
// guest stack that ExCreateThread allocates.
HostThread* hostThreadCreate(void* (*entry)(void*), void* argument, uint32_t stackSize);
// Same, but with an explicit scheduler priority. Guest threads run at 0x2C; a
// diagnostic thread must outrank them, or a guest thread that spins (the engine
// does spin while it waits for GPU completion) never yields it a slot.
HostThread* hostThreadCreatePriority(void* (*entry)(void*), void* argument, uint32_t stackSize,
                                     int32_t priority);
bool hostThreadStart(HostThread* thread);
uint32_t hostThreadId(const HostThread* thread);
bool hostThreadPause(HostThread* thread);
bool hostThreadResume(HostThread* thread);
bool hostThreadWait(HostThread* thread);
void hostThreadClose(HostThread* thread);

uint32_t hostCurrentThreadId();
void hostSleepNanoseconds(uint64_t nanoseconds);
uint64_t hostMonotonicNanoseconds();
[[noreturn]] void hostExitCurrentThread();

// telem-61: how many host threads have entered their trampoline body. A guest
// thread created and started (hostThreadStart succeeded) but paused before its
// first instruction never increments this, which is otherwise invisible.
uint32_t hostTrampolinesEntered();

// telem-62: safe diagnostic for a started-but-never-run thread (no pause/dump:
// svcGetThreadContext3 faults in this configuration). libnx sets Thread.tls_array
// inside its entry wrapper just before calling our trampoline, so a non-NULL
// tls_array means the thread did start executing libnx code.
bool hostThreadEnteredLibnx(HostThread* thread);
// The OS scheduler priority the host thread actually has (0xFFFFFFFF on error).
uint32_t hostThreadPriorityOf(HostThread* thread);

// Console-wide settings the guest asks for through ExGetXConfigSetting.
//
// hostSystemLanguage returns the retail XCONFIG language id (1 English,
// 3 German, 4 French, 5 Spanish, 6 Italian, ...), not the host enumerations:
// the guest compares it against the ids the original console reported.
// hostUtcOffsetMinutes is local time minus UTC in minutes; the guest turns it
// into its own BIAS value.
//
// Weak defaults (English, UTC) live in ppc_runtime.cpp so the plain AArch64
// library links without the Horizon layer.
uint32_t hostSystemLanguage();
int32_t hostUtcOffsetMinutes();

} // namespace DarkRecomp::Platform
