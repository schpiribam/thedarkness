#pragma once
#include <cstdint>

#include "ppc_context.h"
#include "xex_loader.h"

namespace DarkRecomp::Horizon {

// Main guest thread image. The TLS template is copied out of the decoded XEX
// before the guest starts; the PCR/TLS/thread records live in the guest arena
// exactly where the Windows runtime put them.
struct GuestState {
    PPCContext context;
    uint8_t tls[0x200];
    uint32_t tlsSize;
};

// Copies the decoded image and XEX header into the guest arena, installs the
// AOT dispatch table, and initialises the main guest thread (stack, PCR, TLS,
// thread object, r1/r13). Mirrors Memory::load + Memory::initThread.
bool loadGuestImage(const DecodedXex& xex, GuestState& state, const char** error);

// Calls the translated entry point (_xstart). It does not return while the
// guest is running; a return is reported as an error.
bool runGuest(GuestState& state, const char** error);

} // namespace DarkRecomp::Horizon
