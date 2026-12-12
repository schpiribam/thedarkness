// Batch D: the Xbox file imports.
//
// Ported from runtime/native/filesystem.cpp, the Windows runtime that forwards
// the same imports to ntdll. The guest-visible contract is unchanged:
//
//   * OBJECT_ATTRIBUTES is the guest's 12-byte form: RootDirectory at +0,
//     UNICODE_STRING at +4, Attributes at +8;
//   * paths are narrow counted strings with '\' separators, ASCII only;
//   * "game:", "dvd:", "d:" and "\device\cdrom0" mount the directory that
//     holds default.xex and are read-only;
//   * "cache:"/"cache0:" and Content aliases are writable SD directories;
//   * IO_STATUS_BLOCK is 8 bytes (status at +0, information at +4);
//   * directory enumeration emits one FILE_DIRECTORY_INFORMATION per call with
//     UTF-8 names, including "." and "..".
//
// The host side lives in host_file.h (newlib on Horizon) and guest_path.cpp
// (mount table). This file must stay free of libnx and of windows.h.

#include "ppc_context.h"

#include "guest_apc.h"
#include "guest_kernel.h"
#include "guest_objects.h"
#include "guest_path.h"
#include "host_file.h"
#include "host_runtime.h"
#include "xex_header.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

namespace {

using namespace DarkRecomp::Platform;

// --------------------------------------------------------------- status codes
constexpr uint32_t kStatusSuccess = 0x00000000u;
constexpr uint32_t kStatusUnsuccessful = 0xC0000001u;
constexpr uint32_t kStatusAccessViolation = 0xC0000005u;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008u;
constexpr uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kStatusNoMemory = 0xC0000017u;
constexpr uint32_t kStatusEndOfFile = 0xC0000011u;
constexpr uint32_t kStatusBufferTooSmall = 0xC0000004u;
constexpr uint32_t kStatusObjectNameInvalid = 0xC0000033u;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034u;
constexpr uint32_t kStatusObjectNameCollision = 0xC0000035u;
constexpr uint32_t kStatusObjectPathNotFound = 0xC000003Au;
constexpr uint32_t kStatusObjectPathSyntaxBad = 0xC000003Bu;
constexpr uint32_t kStatusNoSuchDevice = 0xC000000Eu;
// A fresh directory search whose pattern matched nothing. Windows returns this
// error (not the NO_MORE_FILES warning) until the search has matched at least
// one entry; subsequent exhausted queries return kStatusNoMoreFiles.
constexpr uint32_t kStatusNoSuchFile = 0xC000000Fu;
constexpr uint32_t kStatusWriteProtected = 0xC00000A2u;
constexpr uint32_t kStatusAccessDenied = 0xC0000022u;
constexpr uint32_t kStatusInvalidDeviceRequest = 0xC0000010u;
constexpr uint32_t kStatusFileIsADirectory = 0xC00000BAu;
constexpr uint32_t kStatusNotADirectory = 0xC0000103u;
// 0x80000005 / 0x80000006 are warnings: the high bit means "not an error".
constexpr uint32_t kStatusBufferOverflow = 0x80000005u;
constexpr uint32_t kStatusNoMoreFiles = 0x80000006u;

// NT access bits, exactly the set filesystem.cpp treats as a write request.
constexpr uint32_t kGenericWrite = 0x40000000u;
constexpr uint32_t kGenericAll = 0x10000000u;
constexpr uint32_t kMaximumAllowed = 0x02000000u;
constexpr uint32_t kDeleteAccess = 0x00010000u;
constexpr uint32_t kFileWriteData = 0x00000002u;
constexpr uint32_t kFileAppendData = 0x00000004u;
constexpr uint32_t kFileWriteEa = 0x00000010u;
constexpr uint32_t kFileWriteAttributes = 0x00000100u;
constexpr uint32_t kWriteAccessMask = kGenericWrite | kGenericAll | kDeleteAccess |
                                     kFileWriteData | kFileAppendData | kFileWriteEa |
                                     kFileWriteAttributes;

// NtCreateFile/NtOpenFile options the implementation distinguishes.
constexpr uint32_t kOptionDirectoryFile = 0x00000001u;
constexpr uint32_t kOptionNonDirectoryFile = 0x00000040u;
constexpr uint32_t kOptionUnbuffered = 0x00000008u;
// filesystem.cpp treats this option as a write request on a read-only mount.
constexpr uint32_t kOptionWriteLike = 0x00001000u;

constexpr uint32_t kFileAttributeDirectory = 0x10u;

// Successful operation spam is capped; failures are always logged. The log is
// mirrored to the SD card, so a bounded number of successes keeps boot logs
// readable while still showing which data the title opens.
constexpr uint32_t kOpenLogLimit = 512;
constexpr uint32_t kDirectoryLogLimit = 48;
constexpr uint32_t kDirectoryQueryLogLimit = 48;
constexpr uint32_t kReadLogLimit = 40;
uint32_t gOpenLogs = 0;
uint32_t gDirectoryLogs = 0;
uint32_t gDirectoryQueryLogs = 0;
uint32_t gApcLogs = 0;
uint32_t gReadLogs = 0;

// Bundles and shipped resource files are always worth seeing: they show which
// pack the loader consults before it falls back to a loose-file open.
bool endsWithLower(const char* path, const char* suffix) {
    const std::size_t length = std::strlen(suffix);
    const std::size_t total = std::strlen(path);
    if (total < length)
        return false;
    for (std::size_t i = 0; i < length; ++i) {
        char a = path[total - length + i];
        if (a >= 'A' && a <= 'Z')
            a = char(a + 32);
        if (a != suffix[i])
            return false;
    }
    return true;
}

bool worthyOfOpenLog(const char* path) {
    return endsWithLower(path, ".xdf") || endsWithLower(path, ".xrg") ||
           endsWithLower(path, ".xmd") || endsWithLower(path, ".xfc") ||
           endsWithLower(path, ".xsu") || endsWithLower(path, ".xsa") ||
           endsWithLower(path, ".xw") || endsWithLower(path, ".xac") ||
           endsWithLower(path, ".xcd") || endsWithLower(path, ".xtc");
}

void logFile(const char* format, ...) {
    char text[320];
    va_list arguments;
    va_start(arguments, format);
    const int used = std::vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (used > 0)
        DarkSwitchLog(text);
}

bool takeLogBudget(uint32_t& counter, uint32_t limit) {
    if (counter >= limit)
        return false;
    ++counter;
    return true;
}

// ------------------------------------------------------------ guest helpers
inline uint32_t read32(uint8_t* base, uint32_t address) {
    return loadBe32(base, address);
}

inline void write32(uint8_t* base, uint32_t address, uint32_t value) {
    storeBe32(base, address, value);
}

inline uint64_t read64(uint8_t* base, uint32_t address) {
    return (uint64_t(loadBe32(base, address)) << 32) | loadBe32(base, address + 4);
}

inline void write64(uint8_t* base, uint32_t address, uint64_t value) {
    storeBe32(base, address, uint32_t(value >> 32));
    storeBe32(base, address + 4, uint32_t(value));
}

// Big-endian writers for local buffers (directory records held in host memory).
inline void put32(uint8_t* pointer, uint32_t value) {
    pointer[0] = uint8_t(value >> 24);
    pointer[1] = uint8_t(value >> 16);
    pointer[2] = uint8_t(value >> 8);
    pointer[3] = uint8_t(value);
}

inline void put64(uint8_t* pointer, uint64_t value) {
    put32(pointer, uint32_t(value >> 32));
    put32(pointer + 4, uint32_t(value));
}

// RAII for the shared object table. The file imports only hold it while they
// allocate or publish an object, never across host I/O.
class ObjectGuard {
public:
    ObjectGuard() { lockGuestObjects(); }
    ~ObjectGuard() { unlockGuestObjects(); }
    ObjectGuard(const ObjectGuard&) = delete;
    ObjectGuard& operator=(const ObjectGuard&) = delete;
};

// IO_STATUS_BLOCK as the 32-bit guest sees it.
void ioStatus(uint8_t* base, uint32_t pointer, uint32_t status, uint32_t bytes) {
    if (!pointer)
        return;
    write32(base, pointer, status);
    write32(base, pointer + 4, bytes);
}

// Best-effort guest return-address dump for a failed loose model/anim open.
//
// The engine dispatches its asset loader through function pointers, so the
// caller that decides to open a loose .xmd/.xsa is not visible in the recompiled
// call graph. Scanning the guest stack for words that fall inside the guest
// image recovers the call chain regardless of each frame's saved-LR layout; it
// is read-only and bounded, and only runs for the handful of failures below.
constexpr uint32_t kGuestImageBegin = 0x82000000u;
constexpr uint32_t kGuestImageEnd = 0x83DC2EA0u;
constexpr uint32_t kGuestStackScanBytes = 0x600;
constexpr uint32_t kLooseOpenTraceLimit = 8;
uint32_t gLooseOpenTraces = 0;
// The Registry override assets (.xrg/.xcr) are opened through one generic
// helper, so the caller that chose which override to consult is only visible on
// the guest stack. Trace the first few to compare the decision with the
// reference.
constexpr uint32_t kRegistryOpenTraceLimit = 6;
uint32_t gRegistryOpenTraces = 0;

bool looseModelPath(const char* path) {
    return endsWithLower(path, ".xmd") || endsWithLower(path, ".xsa");
}

// A Registry override asset: any ".../Registry/<name>.xrg" or ".xcr".
bool registryAssetPath(const char* path) {
    bool inRegistry = false;
    for (const char* cursor = path; *cursor; ++cursor) {
        if (*cursor != '/' && *cursor != '\\')
            continue;
        const char* tail = cursor + 1;
        static const char prefix[] = "registry/";
        std::size_t i = 0;
        for (; i < sizeof(prefix) - 2 && tail[i]; ++i) {
            const char c = tail[i];
            const char lower = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
            if (lower != prefix[i])
                break;
        }
        if (i == sizeof(prefix) - 2)
            inRegistry = true;
    }
    return inRegistry && (endsWithLower(path, ".xrg") || endsWithLower(path, ".xcr"));
}

void logGuestReturnAddresses(PPCContext& ctx, uint8_t* base) {
    const uint32_t sp = ctx.r1.u32;
    if (!sp || !guestArenaSpan(sp, kGuestStackScanBytes))
        return;
    char text[280];
    int used = std::snprintf(text, sizeof(text), "[File] guest stack: lr=0x%08X",
                             uint32_t(ctx.lr));
    if (used <= 0)
        return;
    for (uint32_t offset = 0; offset < kGuestStackScanBytes; offset += 4) {
        const uint32_t word = read32(base, sp + offset);
        if (word < kGuestImageBegin || word >= kGuestImageEnd)
            continue;
        if (word == uint32_t(ctx.lr))
            continue;
        const int written = std::snprintf(text + used, sizeof(text) - std::size_t(used),
                                          " 0x%08X", word);
        if (written <= 0 || std::size_t(used) + std::size_t(written) >= sizeof(text) - 1)
            break;
        used += written;
    }
    DarkSwitchLog(text);
    DarkSwitchLog("\n");
}

bool invalidUnbufferedRequest(bool unbuffered, uint32_t length, bool hasOffset, int64_t offset) {
    // Unbuffered native I/O requires sector-multiple lengths and offsets; the
    // reference leaves stricter alignment to ntdll and never rejects a zero
    // length or a negative explicit offset here.
    return unbuffered && length &&
           ((length & 511) || (hasOffset && offset >= 0 && (uint64_t(offset) & 511)));
}

char lowerAscii(char c) {
    return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c;
}

bool startsWithLower(const char* text, const char* prefix) {
    while (*prefix) {
        if (!*text || lowerAscii(*text) != *prefix)
            return false;
        ++text;
        ++prefix;
    }
    return true;
}

bool equalsLower(const char* text, const char* expected) {
    while (*text && *expected) {
        if (lowerAscii(*text) != *expected)
            return false;
        ++text;
        ++expected;
    }
    return *text == 0 && *expected == 0;
}

// FileInternalInformation (class 6) reports the host index number. NTFS keeps
// one stable number per file, so two handles opened on the same path agree; the
// guest uses that to decide whether two handles name the same file. A 64-bit
// hash of the case-folded host path gives the same stability without a host
// query, and never collides with itself.
uint64_t fileIndexForPath(const char* path) {
    uint64_t hash = 1469598103934665603ull; // FNV-1a offset basis
    for (const char* cursor = path; *cursor; ++cursor) {
        hash ^= uint64_t(uint8_t(lowerAscii(*cursor)));
        hash *= 1099511628211ull; // FNV-1a prime
    }
    return hash ? hash : 1;
}

// ------------------------------------------------------------- path mapping
struct ResolvedPath {
    char host[512] = {};
    bool writable = false;
    uint32_t status = 0;
};

// Same mount selection as filesystem.cpp resolve(): root handle first-class
// aliases, then Content mounts, then the game directory, then errors. The
// prefix length is measured in the original (not lowercased) string.
ResolvedPath resolvePath(uint8_t* base, uint32_t attributes) {
    ResolvedPath result;
    if (!attributes) {
        result.status = kStatusInvalidParameter;
        return result;
    }
    if (!guestArenaSpan(attributes, 12)) {
        result.status = kStatusAccessViolation;
        return result;
    }
    const uint32_t root = read32(base, attributes);
    const uint32_t string = read32(base, attributes + 4);
    if (!string) {
        result.status = kStatusObjectNameInvalid;
        return result;
    }
    if (!guestArenaSpan(string, 8)) {
        result.status = kStatusAccessViolation;
        return result;
    }
    const uint32_t lengths = read32(base, string);
    uint32_t length = lengths >> 16;
    const uint32_t pointer = read32(base, string + 4);
    if (!pointer || length > (lengths & 0xffff) || length > 1023) {
        result.status = kStatusObjectNameInvalid;
        return result;
    }
    if (!guestArenaSpan(pointer, length)) {
        result.status = kStatusAccessViolation;
        return result;
    }

    char name[1024];
    for (uint32_t i = 0; i < length; ++i) {
        const uint8_t byte = base[pointer + i];
        // The reference reads the counted bytes as ANSI and rejects embedded
        // NULs and non-ASCII bytes outright.
        if (!byte || byte >= 128) {
            result.status = kStatusObjectNameInvalid;
            return result;
        }
        name[i] = char(byte == '/' ? '\\' : byte);
    }
    name[length] = 0;

    char lower[1024];
    for (uint32_t i = 0; i <= length; ++i)
        lower[i] = lowerAscii(name[i]);

    // NT object paths arrive as "\??\D:\foo"; the prefix is presentation only.
    if (length >= 4 && lower[0] == '\\' && lower[1] == '?' && lower[2] == '?' &&
        lower[3] == '\\') {
        std::memmove(name, name + 4, length - 4 + 1);
        std::memmove(lower, lower + 4, length - 4 + 1);
        length -= 4;
    }

    char mount[448] = {};
    bool writable = false;
    size_t prefix = 0;
    size_t colon = 0;
    while (colon < length && lower[colon] != ':')
        ++colon;

    if (startsWithLower(lower, "game:") || startsWithLower(lower, "dvd:") ||
        startsWithLower(lower, "d:")) {
        if (!guestGameDirectory(mount, sizeof(mount))) {
            result.status = kStatusNoSuchDevice;
            return result;
        }
        prefix = colon + 1;
    } else if (equalsLower(lower, "\\device\\cdrom0") ||
               startsWithLower(lower, "\\device\\cdrom0\\")) {
        if (!guestGameDirectory(mount, sizeof(mount))) {
            result.status = kStatusNoSuchDevice;
            return result;
        }
        prefix = 14;
    } else if (startsWithLower(lower, "cache:") || startsWithLower(lower, "cache0:")) {
        if (!guestCacheDirectory(mount, sizeof(mount))) {
            result.status = kStatusNoSuchDevice;
            return result;
        }
        writable = true;
        prefix = colon + 1;
    } else if (colon < length) {
        char alias[64];
        const size_t aliasLength = colon < sizeof(alias) ? colon : sizeof(alias) - 1;
        std::memcpy(alias, lower, aliasLength);
        alias[aliasLength] = 0;
        if (guestLookupMount(alias, mount, sizeof(mount), &writable)) {
            prefix = colon + 1;
        } else if (root && root != 0xfffffffd) {
            KernelObject* parent = guestObjectForHandle(root);
            if (!parent || parent->type != ObjectType::File) {
                result.status = kStatusInvalidHandle;
                return result;
            }
            std::strncpy(mount, parent->path, sizeof(mount) - 1);
            writable = parent->writable;
        } else {
            logFile("[File] no mount for '%.*s'\n", int(length > 80 ? 80 : length), name);
            result.status = kStatusNoSuchDevice;
            return result;
        }
    } else if (root && root != 0xfffffffd) {
        KernelObject* parent = guestObjectForHandle(root);
        if (!parent || parent->type != ObjectType::File) {
            result.status = kStatusInvalidHandle;
            return result;
        }
        std::strncpy(mount, parent->path, sizeof(mount) - 1);
        writable = parent->writable;
    } else if (length && name[0] != '\\' && colon >= length) {
        // A bare relative name with no valid root directory has no volume.
        result.status = kStatusObjectPathSyntaxBad;
        return result;
    } else {
        logFile("[File] no mount for '%.*s'\n", int(length > 80 ? 80 : length), name);
        result.status = kStatusNoSuchDevice;
        return result;
    }

    while (prefix < length && name[prefix] == '\\')
        ++prefix;
    const char* relative = name + prefix;
    if (std::strchr(relative, ':')) {
        result.status = kStatusObjectNameInvalid;
        return result;
    }

    result.writable = writable;
    size_t hostLength = std::strlen(mount);
    if (hostLength >= sizeof(result.host)) {
        result.status = kStatusObjectNameInvalid;
        return result;
    }
    std::memcpy(result.host, mount, hostLength);
    result.host[hostLength] = 0;

    const char* cursor = relative;
    while (*cursor) {
        while (*cursor == '\\')
            ++cursor;
        if (!*cursor)
            break;
        const char* component = cursor;
        while (*cursor && *cursor != '\\')
            ++cursor;
        const size_t componentLength = size_t(cursor - component);
        if (componentLength == 2 && component[0] == '.' && component[1] == '.') {
            result.status = kStatusObjectNameInvalid;
            return result;
        }
        // Reserve the host metadata namespace, case-insensitively, exactly like
        // the Windows runtime.
        char piece[256];
        const size_t pieceLength =
            componentLength < sizeof(piece) - 1 ? componentLength : sizeof(piece) - 1;
        for (size_t i = 0; i < pieceLength; ++i)
            piece[i] = lowerAscii(component[i]);
        piece[pieceLength] = 0;
        if (equalsLower(piece, "_xcontent.meta") || startsWithLower(piece, "_xcontent.meta.tmp")) {
            result.status = kStatusObjectNameInvalid;
            return result;
        }

        const bool needsSlash = hostLength && result.host[hostLength - 1] != '/';
        if (hostLength + (needsSlash ? 1 : 0) + componentLength + 1 > sizeof(result.host)) {
            result.status = kStatusObjectNameInvalid;
            return result;
        }
        if (needsSlash)
            result.host[hostLength++] = '/';
        std::memcpy(result.host + hostLength, component, componentLength);
        hostLength += componentLength;
        result.host[hostLength] = 0;
    }

    return result;
}

// DOS wildcard match used by NtQueryDirectoryFile. Patterns reach us as
// lowercased ANSI; names are lowercased during comparison. "*.*" matches every
// name, as the Win32 layer guarantees.
bool matchPattern(const char* pattern, const char* name) {
    if (std::strcmp(pattern, "*.*") == 0)
        return true;
    const char* p = pattern;
    const char* n = name;
    while (*p) {
        if (*p == '*') {
            while (*p == '*')
                ++p;
            if (!*p)
                return true;
            for (const char* probe = n; *probe; ++probe) {
                if (matchPattern(p, probe))
                    return true;
            }
            return matchPattern(p, n + std::strlen(n));
        }
        if (!*n || (*p != '?' && lowerAscii(*p) != lowerAscii(*n)))
            return false;
        ++p;
        ++n;
    }
    return *n == 0;
}

// ------------------------------------------------------------- notifications
void notifyEvent(KernelObject* event) {
    if (!event)
        return;
    hostMutexLock(event->mutex);
    event->state = 1;
    hostCondVarNotifyAll(event->condition);
    hostMutexUnlock(event->mutex);
}

// Queue the completion routine the guest passed to the file call. The routine
// runs on this thread the next time it enters an alertable wait, which is what
// the Windows runtime gets from QueueUserAPC + WaitForSingleObjectEx.
void queueFileApc(uint32_t apc, uint32_t argument, uint32_t ios) {
    if (!(apc & ~1u))
        return;
    if (gApcLogs < 1) {
        ++gApcLogs;
        logFile("[File] file completion APC queued; delivered on the next alertable wait\n");
    }
    DarkRecomp::Platform::queueGuestFileApc(apc, argument, ios);
}

// ------------------------------------------------------------------ imports
uint32_t createFile(PPCContext& ctx, uint8_t* base, uint32_t out, uint32_t access,
                    uint32_t attributes, uint32_t ios, uint32_t allocationPointer,
                    uint32_t fileAttributes, uint32_t sharing, uint32_t disposition,
                    uint32_t options) {
    (void)fileAttributes;
    (void)sharing;
    if (!out || !ios)
        return kStatusInvalidParameter;
    // Validate before resolving writable mounts or creating a host file. A bad
    // output must not create/truncate a file or leave a registered handle.
    if (!guestArenaSpan(ios, 8))
        return kStatusAccessViolation;
    if (!guestArenaSpan(out, 4) || (allocationPointer && !guestArenaSpan(allocationPointer, 8))) {
        ioStatus(base, ios, kStatusAccessViolation, 0);
        return kStatusAccessViolation;
    }

    ResolvedPath resolved = resolvePath(base, attributes);
    uint32_t status = resolved.status;
    if (!status && !resolved.writable &&
        ((access & kWriteAccessMask) || disposition != 1 || (options & kOptionWriteLike)))
        status = kStatusWriteProtected;

    // ntdll rejects a create/overwrite on a handle without write access before
    // it reaches the filesystem; keep that so read-only opens cannot truncate.
    if (!status && disposition != 1 && !(access & (kWriteAccessMask | kMaximumAllowed)))
        status = kStatusAccessDenied;

    HostFile* file = nullptr;
    HostFileInfo info{};
    uint32_t information = 0;
    if (!status) {
        const bool write = resolved.writable && (access & kWriteAccessMask);
        const bool requireDirectory = (options & kOptionDirectoryFile) != 0;
        const bool forbidDirectory = (options & kOptionNonDirectoryFile) != 0;
        file = hostFileOpen(resolved.host, disposition, write, requireDirectory, forbidDirectory,
                            &status, &information);
        if (file && !hostFileQuery(resolved.host, &info))
            info = HostFileInfo{};
    }

    uint32_t handle = 0;
    if (!status && file) {
        KernelObject* object = nullptr;
        {
            ObjectGuard guard;
            object = allocateGuestObject(ObjectType::File);
            if (object) {
                object->file = file;
                object->writable = resolved.writable;
                object->unbuffered = (options & kOptionUnbuffered) != 0;
                object->fileOpenOptions = options;
                object->grantedAccess = access;
                object->deleteAllowed =
                    (access & (kDeleteAccess | kGenericAll | kMaximumAllowed)) != 0;
                object->isDirectory = info.directory;
                object->fileAttributes = info.attributes;
                object->fileIndex = fileIndexForPath(resolved.host);
                std::strncpy(object->path, resolved.host, sizeof(object->path) - 1);
                handle = publishGuestHandle(object);
                if (!handle) {
                    object->file = nullptr;
                    releaseGuestObject(object);
                }
            }
        }
        if (!handle) {
            hostFileClose(file);
            status = kStatusNoMemory;
        } else {
            write32(base, out, handle);
        }
    } else if (!status) {
        status = kStatusUnsuccessful;
    }

    ioStatus(base, ios, status, status ? 0 : information);
    if (status || worthyOfOpenLog(resolved.host) ||
        takeLogBudget(gOpenLogs, kOpenLogLimit))
        logFile("[File] open '%s' access=0x%08X options=0x%08X status=0x%08X size=%llu lr=0x%08X\n",
                resolved.host, access, options, status,
                static_cast<unsigned long long>(info.size),
                static_cast<uint32_t>(ctx.lr));
    if (status && looseModelPath(resolved.host) && gLooseOpenTraces < kLooseOpenTraceLimit) {
        ++gLooseOpenTraces;
        logGuestReturnAddresses(ctx, base);
    }
    if (!status && registryAssetPath(resolved.host) &&
        gRegistryOpenTraces < kRegistryOpenTraceLimit) {
        ++gRegistryOpenTraces;
        logGuestReturnAddresses(ctx, base);
    }
    return status;
}

} // namespace

PPC_FUNC(__imp__NtCreateFile) {
    // The title's callers keep OpenOptions as the 10th argument on the stack.
    const uint32_t out = ctx.r3.u32;
    const uint32_t access = ctx.r4.u32;
    const uint32_t attributes = ctx.r5.u32;
    const uint32_t ios = ctx.r6.u32;
    const uint32_t allocation = ctx.r7.u32;
    const uint32_t fileAttributes = ctx.r8.u32;
    const uint32_t sharing = ctx.r9.u32;
    const uint32_t disposition = ctx.r10.u32;
    const uint32_t optionsAddress = uint32_t(ctx.r1.u32) + 84;
    if (!guestArenaSpan(optionsAddress, 4)) {
        if (guestArenaSpan(ios, 8))
            ioStatus(base, ios, kStatusAccessViolation, 0);
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    const uint32_t options = read32(base, optionsAddress);
    ctx.r3.u64 = createFile(ctx, base, out, access, attributes, ios, allocation, fileAttributes,
                            sharing, disposition, options);
}

PPC_FUNC(__imp__NtOpenFile) {
    // ShareAccess and OpenOptions are the 7th and 8th arguments; disposition is
    // always FILE_OPEN.
    ctx.r3.u64 = createFile(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, 0, 0,
                            ctx.r7.u32, 1, ctx.r8.u32);
}

PPC_FUNC(__imp__NtQueryFullAttributesFile) {
    const uint32_t attributes = ctx.r3.u32;
    const uint32_t out = ctx.r4.u32;
    if (!out) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!guestArenaSpan(out, 56)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }

    ResolvedPath resolved = resolvePath(base, attributes);
    uint32_t status = resolved.status;
    if (!status) {
        HostFileInfo info{};
        if (!hostFileQuery(resolved.host, &info))
            status = kStatusUnsuccessful;
        else if (!info.exists)
            status = hostFileParentExists(resolved.host) ? kStatusObjectNameNotFound
                                                        : kStatusObjectPathNotFound;
        else {
            const uint64_t allocation = (info.size + 4095) & ~uint64_t(4095);
            std::memset(base + out, 0, 56);
            write64(base, out + 0, info.creationTime);
            write64(base, out + 8, info.lastAccessTime);
            write64(base, out + 16, info.lastWriteTime);
            write64(base, out + 24, info.changeTime);
            write64(base, out + 32, allocation);
            write64(base, out + 40, info.size);
            write32(base, out + 48, info.attributes);
        }
    }
    if (status)
        logFile("[File] attributes '%s' status=0x%08X\n", resolved.host, status);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtReadFile) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t eventHandle = ctx.r4.u32;
    const uint32_t apc = ctx.r5.u32;
    const uint32_t ios = ctx.r7.u32;
    const uint32_t buffer = ctx.r8.u32;
    const uint32_t length = ctx.r9.u32;
    const uint32_t offsetPointer = ctx.r10.u32;

    if (!ios) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!guestArenaSpan(ios, 8)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    KernelObject* file = guestObjectForHandle(handle);
    KernelObject* event = eventHandle ? guestObjectForHandle(eventHandle) : nullptr;
    if (!file || file->type != ObjectType::File ||
        (eventHandle && (!event || event->type != ObjectType::Event))) {
        ioStatus(base, ios, kStatusInvalidHandle, 0);
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    if (!buffer && length) {
        ioStatus(base, ios, kStatusInvalidParameter, 0);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if ((length && !guestArenaSpan(buffer, length)) ||
        (offsetPointer && !guestArenaSpan(offsetPointer, 8))) {
        ioStatus(base, ios, kStatusAccessViolation, 0);
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    const bool hasOffset = offsetPointer != 0;
    const int64_t explicitOffset = hasOffset ? int64_t(read64(base, offsetPointer)) : 0;
    if (invalidUnbufferedRequest(file->unbuffered, length, hasOffset, explicitOffset)) {
        ioStatus(base, ios, kStatusInvalidParameter, 0);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }

    uint32_t status = kStatusUnsuccessful;
    uint32_t transferred = 0;
    hostMutexLock(file->mutex);
    if (file->isDirectory) {
        status = kStatusInvalidDeviceRequest;
    } else if (!length) {
        status = kStatusSuccess;
    } else {
        const int64_t effective = hasOffset ? explicitOffset : int64_t(file->filePosition);
        if (effective < 0) {
            status = kStatusInvalidParameter;
        } else {
            status = hostFileRead(file->file, uint64_t(effective), base + buffer, length,
                                  &transferred);
            if (!status && !hasOffset)
                file->filePosition = uint64_t(effective + int64_t(transferred));
        }
    }
    hostMutexUnlock(file->mutex);

    ioStatus(base, ios, status, transferred);
    notifyEvent(event);
    queueFileApc(apc, ctx.r6.u32, ios);
    if (status) {
        logFile("[File] read '%s' offset=0x%llX bytes=%u status=0x%08X\n", file->path,
                static_cast<unsigned long long>(explicitOffset), transferred, status);
    } else if (endsWithLower(file->path, ".wmv") || endsWithLower(file->path, ".xdf") ||
               takeLogBudget(gReadLogs, kReadLogLimit)) {
        // Every XDF read is logged regardless of budget: the XDF load order and
        // completion decide when the guest's asset cache becomes ready, which is
        // exactly what the loose model-open failure depends on.
        // telem-84: movie reads are logged unconditionally too, mirroring the XDF
        // exception, so the 40-entry read budget can never hide whether the intro
        // video is actually read. `lr` names the guest caller that issued the read.
        logFile("[File] read ok '%s' offset=0x%llX bytes=%u lr=0x%08X\n", file->path,
                static_cast<unsigned long long>(explicitOffset), transferred,
                static_cast<uint32_t>(ctx.lr));
    }
    ctx.r3.u64 = status;
}

// telem-84: the media code calls sub_828AAF20 three times
// (0x828DBDE0/0x828DC300/0x828DC86C); it builds an I/O status block and calls
// the FS manager's read slot, so it is the best candidate for the movie read
// wrapper. Anchoring it separates "the movie never asks for bytes" from "it
// asks and the read beneath returns nothing". The unconditional .wmv log in
// __imp__NtReadFile is the authoritative half of the same experiment.
extern "C" void __imp__sub_828AAF20(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_828AAF20) {
    static uint32_t calls = 0;
    const bool log = calls < 24;
    if (log)
        ++calls;
    if (log) {
        logFile("[Read84] call=%u self=0x%08X a=0x%08X b=0x%08X c=0x%08X lr=0x%08X\n", calls,
                ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, static_cast<uint32_t>(ctx.lr));
    }
    __imp__sub_828AAF20(ctx, base);
    if (log) {
        logFile("[Read84] ret=%u status=0x%08X lr=0x%08X\n", calls, ctx.r3.u32,
                static_cast<uint32_t>(ctx.lr));
    }
}

PPC_FUNC(__imp__NtWriteFile) {
    const uint32_t handle = ctx.r3.u32;
    const uint32_t eventHandle = ctx.r4.u32;
    const uint32_t apc = ctx.r5.u32;
    const uint32_t ios = ctx.r7.u32;
    const uint32_t buffer = ctx.r8.u32;
    const uint32_t length = ctx.r9.u32;
    const uint32_t offsetPointer = ctx.r10.u32;

    if (!ios) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!guestArenaSpan(ios, 8)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    KernelObject* file = guestObjectForHandle(handle);
    KernelObject* event = eventHandle ? guestObjectForHandle(eventHandle) : nullptr;
    if (!file || file->type != ObjectType::File ||
        (eventHandle && (!event || event->type != ObjectType::Event))) {
        ioStatus(base, ios, kStatusInvalidHandle, 0);
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    if (!file->writable) {
        ioStatus(base, ios, kStatusWriteProtected, 0);
        ctx.r3.u64 = kStatusWriteProtected;
        return;
    }
    if (!(file->grantedAccess & (kWriteAccessMask | kMaximumAllowed))) {
        ioStatus(base, ios, kStatusAccessDenied, 0);
        ctx.r3.u64 = kStatusAccessDenied;
        return;
    }
    if (!buffer && length) {
        ioStatus(base, ios, kStatusInvalidParameter, 0);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if ((length && !guestArenaSpan(buffer, length)) ||
        (offsetPointer && !guestArenaSpan(offsetPointer, 8))) {
        ioStatus(base, ios, kStatusAccessViolation, 0);
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    const bool hasOffset = offsetPointer != 0;
    const int64_t explicitOffset = hasOffset ? int64_t(read64(base, offsetPointer)) : 0;
    if (invalidUnbufferedRequest(file->unbuffered, length, hasOffset, explicitOffset)) {
        ioStatus(base, ios, kStatusInvalidParameter, 0);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }

    uint32_t status = kStatusUnsuccessful;
    uint32_t transferred = 0;
    hostMutexLock(file->mutex);
    if (file->isDirectory) {
        status = kStatusInvalidDeviceRequest;
    } else if (!length) {
        status = kStatusSuccess;
    } else {
        const int64_t effective = hasOffset ? explicitOffset : int64_t(file->filePosition);
        if (effective < 0) {
            status = kStatusInvalidParameter;
        } else {
            status = hostFileWrite(file->file, uint64_t(effective), base + buffer, length,
                                   &transferred);
            if (!status && !hasOffset)
                file->filePosition = uint64_t(effective + int64_t(transferred));
        }
    }
    hostMutexUnlock(file->mutex);

    ioStatus(base, ios, status, transferred);
    notifyEvent(event);
    queueFileApc(apc, ctx.r6.u32, ios);
    if (status)
        logFile("[File] write '%s' offset=0x%llX bytes=%u status=0x%08X\n", file->path,
                static_cast<unsigned long long>(explicitOffset), transferred, status);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtQueryInformationFile) {
    KernelObject* file = guestObjectForHandle(ctx.r3.u32);
    const uint32_t ios = ctx.r4.u32;
    const uint32_t out = ctx.r5.u32;
    const uint32_t length = ctx.r6.u32;
    const uint32_t kind = ctx.r7.u32;
    if (ios && !guestArenaSpan(ios, 8)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    if (!file || file->type != ObjectType::File) {
        ioStatus(base, ios, kStatusInvalidHandle, 0);
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }

    uint32_t size;
    switch (kind) {
        case 4: size = 40; break;
        case 5: size = 24; break;
        case 6:
        case 14: size = 8; break;
        case 16:
        case 17: size = 4; break;
        case 34: size = 56; break;
        default:
            PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported file information class");
    }
    if (!out || length < size) {
        ioStatus(base, ios, kStatusBufferTooSmall, 0);
        ctx.r3.u64 = kStatusBufferTooSmall;
        return;
    }
    if (!guestArenaSpan(out, length)) {
        ioStatus(base, ios, kStatusAccessViolation, 0);
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }

    HostFileInfo info{};
    uint32_t status = kStatusSuccess;
    hostMutexLock(file->mutex);
    if (!hostFileQuery(file->path, &info)) {
        status = kStatusUnsuccessful;
    } else {
        std::memset(base + out, 0, size);
        switch (kind) {
            case 4:
                write64(base, out + 0, info.creationTime);
                write64(base, out + 8, info.lastAccessTime);
                write64(base, out + 16, info.lastWriteTime);
                write64(base, out + 24, info.changeTime);
                write32(base, out + 32, info.attributes);
                break;
            case 5: {
                const uint64_t allocation = (info.size + 4095) & ~uint64_t(4095);
                write64(base, out + 0, allocation);
                write64(base, out + 8, info.size);
                write32(base, out + 16, 1); // NumberOfLinks
                base[out + 20] = 0;         // DeletePending
                base[out + 21] = file->isDirectory ? 1 : 0;
                break;
            }
            case 6:
                write64(base, out, file->fileIndex);
                break;
            case 14:
                write64(base, out, file->filePosition);
                break;
            case 16:
                write32(base, out, file->fileOpenOptions & 0x103e);
                break;
            case 17:
                write32(base, out, 4095);
                break;
            case 34: {
                const uint64_t allocation = (info.size + 4095) & ~uint64_t(4095);
                write64(base, out + 0, info.creationTime);
                write64(base, out + 8, info.lastAccessTime);
                write64(base, out + 16, info.lastWriteTime);
                write64(base, out + 24, info.changeTime);
                write64(base, out + 32, allocation);
                write64(base, out + 40, info.size);
                write32(base, out + 48, info.attributes);
                break;
            }
            default: break;
        }
    }
    hostMutexUnlock(file->mutex);

    ioStatus(base, ios, status, status ? 0 : size);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtSetInformationFile) {
    KernelObject* file = guestObjectForHandle(ctx.r3.u32);
    const uint32_t ios = ctx.r4.u32;
    const uint32_t in = ctx.r5.u32;
    const uint32_t length = ctx.r6.u32;
    const uint32_t kind = ctx.r7.u32;
    if (ios && !guestArenaSpan(ios, 8)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    if (!file || file->type != ObjectType::File) {
        ioStatus(base, ios, kStatusInvalidHandle, 0);
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    if (kind != 13 && kind != 14 && kind != 19 && kind != 20)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "unsupported set-file information class");

    const uint32_t wantLength = kind == 13 ? 1 : 8;
    if (!in || length != wantLength) {
        ioStatus(base, ios, kStatusInvalidParameter, 0);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!guestArenaSpan(in, length)) {
        ioStatus(base, ios, kStatusAccessViolation, 0);
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    if (kind != 14 && !file->writable) {
        ioStatus(base, ios, kStatusWriteProtected, 0);
        ctx.r3.u64 = kStatusWriteProtected;
        return;
    }

    const int64_t value = kind == 13 ? 0 : int64_t(read64(base, in));
    if (kind != 13 && kind != 14 && value < 0) {
        ioStatus(base, ios, kStatusInvalidParameter, 0);
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (kind == 13 && base[in] && !file->deleteAllowed) {
        ioStatus(base, ios, kStatusAccessDenied, 0);
        ctx.r3.u64 = kStatusAccessDenied;
        return;
    }

    uint32_t status = kStatusSuccess;
    uint32_t information = 0;
    hostMutexLock(file->mutex);
    switch (kind) {
        case 13:
            file->deleteOnClose = base[in] != 0;
            break;
        case 14:
            file->filePosition = uint64_t(value);
            information = 8;
            break;
        case 19:
            // FileAllocationInformation: the SD filesystem has no separate
            // allocation; the following end-of-file set establishes the size.
            break;
        case 20:
            // FileEndOfFileInformation sets the size; the current position is
            // left alone, exactly like ntdll (it may then point past the end).
            status = hostFileSetEnd(file->file, uint64_t(value));
            break;
    }
    hostMutexUnlock(file->mutex);

    ioStatus(base, ios, status, information);
    if (status)
        logFile("[File] set-information '%s' class=%u status=0x%08X\n", file->path, kind, status);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtQueryDirectoryFile) {
    KernelObject* file = guestObjectForHandle(ctx.r3.u32);
    const uint32_t eventHandle = ctx.r4.u32;
    const uint32_t apc = ctx.r5.u32;
    const uint32_t ios = ctx.r7.u32;
    const uint32_t out = ctx.r8.u32;
    const uint32_t length = ctx.r9.u32;
    const uint32_t patternPointer = ctx.r10.u32;

    if (ios && !guestArenaSpan(ios, 8)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    KernelObject* event = eventHandle ? guestObjectForHandle(eventHandle) : nullptr;
    if (!file || file->type != ObjectType::File ||
        (eventHandle && (!event || event->type != ObjectType::Event))) {
        ioStatus(base, ios, kStatusInvalidHandle, 0);
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }
    if (!ios || !out || length < 64) {
        ioStatus(base, ios, kStatusBufferTooSmall, 0);
        ctx.r3.u64 = kStatusBufferTooSmall;
        return;
    }
    const uint32_t restartAddress = uint32_t(ctx.r1.u32) + 84;
    if (!guestArenaSpan(out, length) || !guestArenaSpan(restartAddress, 4) ||
        (patternPointer && !guestArenaSpan(patternPointer, 8))) {
        ioStatus(base, ios, kStatusAccessViolation, 0);
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }

    char pattern[256] = {};
    uint32_t patternBytes = 0; // decoded ANSI_STRING length; 0 also means no pointer
    if (patternPointer) {
        const uint32_t descriptor = patternPointer;
        const uint32_t count = read32(base, descriptor) >> 16;
        const uint32_t pointer = read32(base, descriptor + 4);
        if (count && !guestArenaSpan(pointer, count)) {
            ioStatus(base, ios, kStatusAccessViolation, 0);
            ctx.r3.u64 = kStatusAccessViolation;
            return;
        }
        if (count > sizeof(pattern) - 1) {
            ioStatus(base, ios, kStatusInvalidParameter, 0);
            ctx.r3.u64 = kStatusInvalidParameter;
            return;
        }
        patternBytes = count;
        for (uint32_t i = 0; i < count; ++i)
            pattern[i] = char(lowerAscii(char(base[pointer + i])));
    }

    const bool restart = read32(base, restartAddress) != 0;
    uint32_t status = kStatusSuccess;
    uint32_t written = 0;

    hostMutexLock(file->mutex);
    if (!file->isDirectory) {
        status = kStatusInvalidDeviceRequest;
    } else {
        if (restart) {
            if (file->directory) {
                hostDirectoryClose(file->directory);
                file->directory = nullptr;
            }
            file->dirStreamOpen = false;
            file->directoryIndex = 0;
            file->directoryMatched = false;
            file->pendingDirectoryEntry = false;
            file->searchPatternSet = false;
        }

        // Win32 captures the search pattern on the first query of a search and
        // ignores FileName on every later call until the next restart. The
        // reference delegates to that ntdll behaviour; here the retained
        // pattern has to be applied explicitly, or a caller that passes an
        // empty pattern after the first call would enumerate the whole
        // directory instead of continuing the original search.
        if (restart || !file->searchPatternSet) {
            std::memcpy(file->searchPattern, pattern, sizeof(file->searchPattern));
            file->searchPatternSet = true;
        }
        const char* const effectivePattern = file->searchPattern;

        uint8_t header[64] = {};
        char entryName[256] = {};
        uint32_t nameBytes = 0;
        bool haveEntry = false;

        if (file->pendingDirectoryEntry) {
            std::memcpy(header, file->pendingHeader, sizeof(header));
            std::memcpy(entryName, file->pendingName, sizeof(entryName));
            nameBytes = file->pendingNameBytes;
            haveEntry = true;
        } else {
            // "." and ".." are the first two entries of every NT directory, but
            // the native runtime filters them through the search pattern like
            // any other name, so a fresh pattern that matches neither must fall
            // through to the real entries (or report NO_SUCH_FILE).
            while (!haveEntry && file->directoryIndex < 2) {
                const char* dot = file->directoryIndex == 0 ? "." : "..";
                if (effectivePattern[0] && !matchPattern(effectivePattern, dot)) {
                    ++file->directoryIndex;
                    continue;
                }
                HostFileInfo self{};
                if (file->directoryIndex == 0)
                    hostFileQuery(file->path, &self);
                self.exists = true;
                self.directory = true;
                self.attributes = kFileAttributeDirectory;
                self.size = 0;
                nameBytes = uint32_t(std::strlen(dot));
                std::memcpy(entryName, dot, nameBytes);
                entryName[nameBytes] = 0;
                std::memset(header, 0, sizeof(header));
                put64(header + 8, self.creationTime);
                put64(header + 16, self.lastAccessTime);
                put64(header + 24, self.lastWriteTime);
                put64(header + 32, self.changeTime);
                put64(header + 40, 0);
                put64(header + 48, 0);
                put32(header + 56, kFileAttributeDirectory);
                put32(header + 60, nameBytes);
                file->directoryMatched = true;
                haveEntry = true;
            }
            if (!haveEntry) {
                if (!file->directory) {
                    file->directory = hostDirectoryOpen(file->path, &status);
                    file->dirStreamOpen = file->directory != nullptr;
                    if (!file->directory)
                        status = status ? status : kStatusObjectNameNotFound;
                }
                if (file->directory) {
                    HostFileInfo child{};
                    char childName[256] = {};
                    uint32_t childBytes = 0;
                    for (;;) {
                        const int next = hostDirectoryNext(file->directory, &child, childName,
                                                            sizeof(childName), &childBytes);
                        if (next < 0) {
                            status = kStatusUnsuccessful;
                            break;
                        }
                        if (next == 0) {
                            // A search that never matched anything is an error on
                            // the first query and the NO_MORE_FILES warning only
                            // after it has matched an entry, matching ntdll.
                            status = file->directoryMatched ? kStatusNoMoreFiles
                                                            : kStatusNoSuchFile;
                            break;
                        }
                        if (effectivePattern[0] && !matchPattern(effectivePattern, childName))
                            continue;
                        // Match the reference's FILE_DIRECTORY_INFORMATION
                        // header field by field.
                        const uint64_t allocation = (child.size + 4095) & ~uint64_t(4095);
                        std::memset(header, 0, sizeof(header));
                        put32(header + 4, file->directoryIndex);
                        put64(header + 8, child.creationTime);
                        put64(header + 16, child.lastAccessTime);
                        put64(header + 24, child.lastWriteTime);
                        put64(header + 32, child.changeTime);
                        put64(header + 40, child.size);
                        put64(header + 48, allocation);
                        put32(header + 56, child.attributes);
                        put32(header + 60, childBytes);
                        std::memcpy(entryName, childName, childBytes + 1);
                        nameBytes = childBytes;
                        file->directoryMatched = true;
                        haveEntry = true;
                        break;
                    }
                    if (!haveEntry && status == kStatusSuccess)
                        status = kStatusNoMoreFiles;
                }
            }
        }

        if (haveEntry) {
            const uint32_t available = length - 64;
            const uint32_t copyBytes = nameBytes < available ? nameBytes : available;
            std::memset(base + out, 0, 64 + copyBytes);
            std::memcpy(base + out, header, 64);
            std::memcpy(base + out + 64, entryName, copyBytes);
            written = 64 + copyBytes;
            if (copyBytes < nameBytes) {
                // The entry did not fit; keep it for the retry, exactly like
                // the Windows runtime's pendingDirectoryEntry.
                status = kStatusBufferOverflow;
                file->pendingDirectoryEntry = true;
                file->pendingNameBytes = nameBytes;
                std::memcpy(file->pendingHeader, header, sizeof(header));
                std::memcpy(file->pendingName, entryName, sizeof(entryName));
            } else {
                status = kStatusSuccess;
                file->pendingDirectoryEntry = false;
                ++file->directoryIndex;
                if (takeLogBudget(gDirectoryLogs, kDirectoryLogLimit))
                    logFile("[File] directory '%s': %s\n", file->path, entryName);
            }
        }
    }
    hostMutexUnlock(file->mutex);

    ioStatus(base, ios, status, written);
    notifyEvent(event);
    queueFileApc(apc, ctx.r6.u32, ios);
    if (int32_t(status) < 0 ||
        takeLogBudget(gDirectoryQueryLogs, kDirectoryQueryLogLimit))
        logFile("[File] directory query '%s' filter='%s' filterBytes=%u class=1 restart=%u length=%u status=0x%08X lr=0x%08X\n",
                file->path, pattern, patternBytes, unsigned(restart), length, status,
                static_cast<uint32_t>(ctx.lr));
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtFlushBuffersFile) {
    KernelObject* file = guestObjectForHandle(ctx.r3.u32);
    const uint32_t ios = ctx.r4.u32;
    if (!ios) {
        ctx.r3.u64 = kStatusInvalidParameter;
        return;
    }
    if (!guestArenaSpan(ios, 8)) {
        ctx.r3.u64 = kStatusAccessViolation;
        return;
    }
    if (!file || file->type != ObjectType::File) {
        ioStatus(base, ios, kStatusInvalidHandle, 0);
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }

    uint32_t status;
    hostMutexLock(file->mutex);
    status = file->isDirectory ? kStatusSuccess : hostFileFlush(file->file);
    hostMutexUnlock(file->mutex);

    ioStatus(base, ios, status, 0);
    if (status)
        logFile("[File] flush '%s' status=0x%08X\n", file->path, status);
    ctx.r3.u64 = status;
}
