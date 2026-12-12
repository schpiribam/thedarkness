#include "guest_loader.h"

#include "dark_log.h"
#include "guest_arena.h"
#include "ppc_context.h"
#include "ppc_image_metadata.h"

#include "../guest_heap.h"
#include "../guest_kernel.h"
#include "../xex_header.h"

#include <switch.h>

#include <cstdio>
#include <cstring>

PPC_EXTERN_FUNC(_xstart);
extern PPCFuncMapping PPCFuncMappings[];

namespace DarkRecomp::Horizon {
namespace {

constexpr uint32_t kXexHeader = DarkRecomp::Platform::kGuestXexHeader;
constexpr uint32_t kStackLow = 0x70000000;
constexpr uint32_t kStackSize = 0x01000000;
constexpr uint32_t kPcr = 0x7ff00000;
constexpr uint32_t kThreadObjectOffset = 0xd00;
constexpr uint32_t kTlsOffset = 0xab0;
constexpr uint32_t kTlsReserve = 256;

using DarkRecomp::Platform::loadBe32;
using DarkRecomp::Platform::storeBe32;
using DarkRecomp::Platform::xexHeaderField;

static_assert(kXexHeader == 0x81000000);

uint32_t currentThreadId() {
    u64 id = 0;
    if (R_FAILED(svcGetThreadId(&id, CUR_THREAD_HANDLE)))
        return 1;
    return uint32_t(id);
}

// The Xbox kernel data page at 0x820007DC..0x8200096C is not plain data: the
// title reads each slot as a pointer to a kernel object (for example
// "lwz r3, VdHSIOCalibrationLock"). The Windows runtime (initializeKernel in
// runtime/native/kernel.cpp) points every slot at its own 4 KiB storage page
// and fills some of them in. Without that, the slot still holds the image's
// bytes, so the first RtlEnterCriticalSection on VdHSIOCalibrationLock writes
// through a garbage pointer and the guest takes a data abort. The same page
// layout (base 0x80000000, stride 0x10000) is reproduced here inside the arena
// so the guest observes exactly what the reference gave it.
constexpr uint32_t kDataStorageBase = 0x80000000u;
constexpr uint32_t kDataStorageStride = 0x10000u;
constexpr uint32_t kDataStorageBytes = 0x2000u;
constexpr uint32_t kXboxVersionPacked = 0x20160000u;

// Which slots the reference gives a real, committed page. The rest stay
// "guarded": they point at reserved space a read is supposed to trap on. The
// horizon arena is one mapping, so the distinction only affects the log line.
bool isSupportedDataImport(const char* name) {
    return std::strcmp(name, "XexExecutableModuleHandle") == 0 ||
           std::strcmp(name, "KeDebugMonitorData") == 0 ||
           std::strcmp(name, "KeCertMonitorData") == 0 ||
           std::strcmp(name, "ExLoadedCommandLine") == 0 ||
           std::strcmp(name, "XboxKrnlVersion") == 0 ||
           std::strcmp(name, "VdGlobalDevice") == 0 ||
           std::strcmp(name, "VdGpuClockInMHz") == 0 ||
           std::strcmp(name, "VdHSIOCalibrationLock") == 0 ||
           std::strcmp(name, "KeTimeStampBundle") == 0;
}

bool initializeDataImports(uint8_t* base, GuestArena& arena, const char** error) {
    uint32_t storage = kDataStorageBase;
    for (const GuestDataImport& entry : kDataImports) {
        storeBe32(base, entry.address, storage);
        const bool supported = isSupportedDataImport(entry.name);
        if (supported && !arena.commit(storage, kDataStorageBytes)) {
            *error = "guest arena cannot hold a kernel data export";
            return false;
        }
        if (std::strcmp(entry.name, "XexExecutableModuleHandle") == 0) {
            storeBe32(base, storage, storage + 0x1000);
            storeBe32(base, storage + 0x1000 + 0x58, kXexHeader);
        } else if (std::strcmp(entry.name, "ExLoadedCommandLine") == 0) {
            std::memcpy(base + storage, "\"default.xex\"", 14);
        } else if (std::strcmp(entry.name, "XboxKrnlVersion") == 0) {
            // Big-endian packed major/minor/build/qfe, read back by the query
            // below and by the title's version check.
            const uint8_t version[] = {
                0, uint8_t((kXboxVersionPacked >> 28) & 0xF),
                0, uint8_t((kXboxVersionPacked >> 24) & 0xF),
                uint8_t(kXboxVersionPacked >> 16), uint8_t(kXboxVersionPacked >> 8),
                0, uint8_t(kXboxVersionPacked),
            };
            std::memcpy(base + storage, version, sizeof(version));
        } else if (std::strcmp(entry.name, "VdGpuClockInMHz") == 0) {
            storeBe32(base, storage, 500);
        } else if (std::strcmp(entry.name, "KeTimeStampBundle") == 0) {
            // 24-byte Xbox uptime bundle: +0/+8 zero, +16 guest uptime in
            // milliseconds, +20 zero. The Windows runtime starts an updater
            // thread here; the port has none yet, so the bundle stays zeroed
            // and uptime reads as 0.
            std::memset(base + storage, 0, 24);
        } else if (std::strcmp(entry.name, "VdHSIOCalibrationLock") == 0) {
            storeBe32(base, storage + 16, 0xffffffffu);
        }
        char line[96];
        std::snprintf(line, sizeof(line), "[DataImport] %s -> 0x%08X (%s)\n",
                      entry.name, storage, supported ? "native" : "guarded");
        DarkSwitchLog(line);
        storage += kDataStorageStride;
    }
    return true;
}

} // namespace

bool loadGuestImage(const DecodedXex& xex, GuestState& state, const char** error) {
    *error = nullptr;

    GuestArena& arena = GuestArena::instance();
    uint8_t* base = arena.base();
    if (!base) {
        *error = "guest arena was not allocated by __libnx_initheap";
        return false;
    }
    if (!xex.image || xex.imageSize > PPC_IMAGE_SIZE || !xex.header ||
        xex.headerSize > 0x100000) {
        *error = "decoded XEX does not fit the guest image layout";
        return false;
    }

    // The memory pools the guest allocates from live in the arena, so they are
    // configured before the guest can call NtAllocateVirtualMemory.
    if (!DarkRecomp::Platform::initializeGuestHeap(uint32_t(arena.size()))) {
        *error = "guest arena cannot hold the memory pool";
        return false;
    }

    // Image first: the XEX header and TLS template are read through the guest
    // address space, so both regions must already be committed.
    if (!arena.commit(PPC_IMAGE_BASE, PPC_IMAGE_SIZE)) {
        *error = "guest arena is smaller than the game image";
        return false;
    }
    std::memcpy(base + PPC_IMAGE_BASE, xex.image, xex.imageSize);

    if (!arena.commit(kXexHeader, xex.headerSize)) {
        *error = "guest arena cannot hold the XEX header";
        return false;
    }
    std::memcpy(base + kXexHeader, xex.header, xex.headerSize);

    // Kernel data imports must point at real storage before the guest reads
    // them; see initializeDataImports.
    if (!initializeDataImports(base, arena, error))
        return false;

    std::memset(state.tls, 0, sizeof(state.tls));
    state.tlsSize = 0;

    const uint32_t tlsHeader = xexHeaderField(base, 0x20104);
    if (!tlsHeader) {
        *error = "XEX has no TLS directory (0x20104)";
        return false;
    }
    const uint32_t slots = loadBe32(base, tlsHeader);
    const uint32_t rawAddress = loadBe32(base, tlsHeader + 4);
    const uint32_t tlsSize = loadBe32(base, tlsHeader + 8);
    const uint32_t rawSize = loadBe32(base, tlsHeader + 12);
    if (slots != 64) {
        *error = "unsupported XEX TLS slot count";
        return false;
    }
    if (tlsSize > kThreadObjectOffset - kTlsOffset - kTlsReserve ||
        rawSize > tlsSize || tlsSize > sizeof(state.tls) ||
        rawAddress < PPC_IMAGE_BASE ||
        uint64_t(rawAddress) + rawSize > uint64_t(PPC_IMAGE_BASE) + PPC_IMAGE_SIZE) {
        *error = "invalid XEX static TLS template";
        return false;
    }
    std::memcpy(state.tls, base + rawAddress, rawSize);
    state.tlsSize = tlsSize;

    const uint32_t dispatchAddress = PPC_IMAGE_BASE + PPC_IMAGE_SIZE;
    const size_t dispatchSize = size_t(PPC_CODE_SIZE) * 2;
    if (!arena.commit(dispatchAddress, dispatchSize)) {
        *error = "guest arena cannot hold the AOT dispatch table";
        return false;
    }
    size_t mapped = 0;
    for (PPCFuncMapping* entry = PPCFuncMappings; entry->host; ++entry) {
        if ((entry->guest & 3) || entry->guest < PPC_CODE_BASE ||
            entry->guest >= PPC_CODE_BASE + PPC_CODE_SIZE) {
            *error = "invalid address in the AOT function manifest";
            return false;
        }
        PPC_LOOKUP_FUNC(base, entry->guest) = entry->host;
        ++mapped;
    }
    if (!mapped) {
        *error = "AOT function manifest is empty";
        return false;
    }

    if (!arena.commit(kStackLow, kStackSize) || !arena.commit(kPcr, 0x10000)) {
        *error = "guest arena cannot hold the main thread stack/PCR";
        return false;
    }

    // Memory::initThreadStorage: TLS template at pcr+0xab0, thread object at
    // pcr+0xd00, and the four fields the Xbox kernel exposes there.
    const uint32_t tlsAddress = kPcr + kTlsOffset;
    const uint32_t thread = kPcr + kThreadObjectOffset;
    std::memcpy(base + tlsAddress, state.tls, state.tlsSize);
    storeBe32(base, kPcr, tlsAddress);
    storeBe32(base, kPcr + 0x100, thread);
    storeBe32(base, thread + 0x5c, kStackLow + kStackSize);
    storeBe32(base, thread + 0x60, kStackLow);
    storeBe32(base, thread + 0x68, tlsAddress);
    storeBe32(base, thread + 0x14c, currentThreadId());

    // Hand the same facts to the HLE kernel: it serves KeTls*, ExCreateThread
    // and the object manager from here on, and keeps the main thread reachable
    // through the 0xFFFFFFFE pseudo-handle.
    DarkRecomp::Platform::initializeGuestKernel(base, uint32_t(arena.size()), state.tls,
                                                state.tlsSize, kPcr, kStackLow, kStackSize);

    // Run the main thread on the kernel's own PPCContext so the stall watchdog
    // samples the main thread like every worker, instead of a private copy.
    PPCContext& mainContext = *DarkRecomp::Platform::mainThreadContext();
    mainContext = PPCContext{};
    mainContext.r1.u64 = 0x70ffff00;
    mainContext.r13.u64 = kPcr;
    mainContext.fpscr.loadFromHost();

    return true;
}

bool runGuest(GuestState& state, const char** error) {
    GuestArena& arena = GuestArena::instance();
    if (!arena.base()) {
        *error = "guest arena is not initialized";
        return false;
    }

    _xstart(*DarkRecomp::Platform::mainThreadContext(), arena.base());
    *error = "guest entry returned before entering the frame loop";
    return false;
}

} // namespace DarkRecomp::Horizon
