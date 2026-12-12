#pragma once

#include <cstdint>

// Per-thread guest APC queue.
//
// The Windows runtime queues file and storage completions to the *current*
// thread with QueueUserAPC (runtime/native/kernel.cpp queueGuestApc /
// queueGuestXamApc) and Windows delivers them the next time that thread enters
// an alertable wait (WaitForSingleObjectEx / SleepEx). Horizon has no APC
// delivery, so this module keeps the same contract explicitly: queue to the
// calling thread, drain on an alertable wait, run each routine with the same
// register set the Windows callback sees (r3/r4/r5) and a scratch stack frame.
//
// The queue is fixed-size (the NRO links without libstdc++); one synchronous
// completion typically queues one APC that the thread drains before its next
// wait, so the depth stays small.
//
// This header must stay free of libnx and of windows.h.

struct PPCContext;

namespace DarkRecomp::Platform {

// File-completion APC. The routine is invoked with r3=argument, r4=ios, r5=0,
// matching queueGuestApc in the reference.
void queueGuestFileApc(uint32_t routine, uint32_t argument, uint32_t ios);

// Xam/storage-completion APC. The routine is invoked with r3=error, r4=length,
// r5=overlapped, matching queueGuestXamApc in the reference.
void queueGuestXamApc(uint32_t routine, uint32_t error, uint32_t length, uint32_t overlapped);

// True when the calling thread has at least one queued APC.
bool guestApcPending();

// Runs every APC queued for the calling thread, in FIFO order, using `ctx` as
// the template for each callback frame (the guest stack pointer is lowered for
// the routine). Returns the number of routines delivered.
uint32_t deliverGuestApcs(PPCContext& ctx, uint8_t* base);

} // namespace DarkRecomp::Platform
