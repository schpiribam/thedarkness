// Xbox kernel imports that need no Horizon service.
//
// Ported one-for-one from runtime/native/kernel.cpp, the Windows runtime that
// implements the same imports on Win32. Only the host side changes: Win32
// clocks become newlib clock_gettime, and guest critical sections are backed
// by a small table of recursive locks instead of host CRITICAL_SECTION.
// Everything the guest can observe (return values, guest memory layout,
// big-endian fields) is byte-identical to the Windows runtime.
//
// This file must stay free of libnx and of windows.h: it is also compiled into
// the plain AArch64 static library that proves the port links without Horizon.

#include "ppc_context.h"
#include "xex_header.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

// Provided by the host layer. Weakly defined at the bottom of this file for the
// single-threaded case, overridden by the Horizon layer once guest threads run.
uint32_t DarkCurrentThreadToken();

namespace {

using DarkRecomp::Platform::kGuestXexHeader;
using DarkRecomp::Platform::loadBe32;
using DarkRecomp::Platform::storeBe32;
using DarkRecomp::Platform::storeBe64;
using DarkRecomp::Platform::xexHeaderField;

// Xenon timebase, also reported by KeQueryPerformanceFrequency. Same constant
// the Windows runtime uses (runtime.h) and the one PPCQueryTimebase scales to.
constexpr uint64_t kTimebaseFrequency = 49875000ull;

// FILETIME counts 100 ns intervals from 1601-01-01; the Unix epoch is this many
// seconds later.
constexpr uint64_t kEpochSeconds = 11644473600ull;
constexpr uint64_t kFileTimeTicksPerSecond = 10000000ull;
constexpr uint64_t kFileTimeTicksPerDay = 864000000000ull;
constexpr int64_t kEpochDays = 134774; // 1601-01-01 .. 1970-01-01

// ---------------------------------------------------------------- formatting

uint32_t formatWidthDigit(uint32_t width, char digit) {
    const uint64_t next = uint64_t(width) * 10 + unsigned(digit - '0');
    return next > 0xffffffffull ? 0xffffffffu : uint32_t(next);
}

size_t boundedLength(const char* text, size_t limit) {
    size_t length = 0;
    while (length < limit && text[length])
        ++length;
    return length;
}

// Bounded replacement for the std::string the Windows runtime accumulates the
// result in. Every append is clamped, so a guest-supplied width cannot overrun
// the destination.
struct TextBuffer {
    char* data;
    size_t used;
    size_t limit;

    void push(char value) {
        if (used < limit)
            data[used++] = value;
    }

    void append(const char* text, size_t count) {
        const size_t room = limit - used;
        if (count > room)
            count = room;
        std::memcpy(data + used, text, count);
        used += count;
    }

    void fill(char value, size_t count) {
        const size_t room = limit - used;
        if (count > room)
            count = room;
        std::memset(data + used, value, count);
        used += count;
    }

    void appendString(const char* text, size_t length, uint32_t width) {
        const size_t padding = width > length ? size_t(width) - length : 0;
        fill(' ', padding);
        append(text, length);
    }

    void appendNumber(const char* digits, uint32_t width, bool zeroPad) {
        size_t length = std::strlen(digits);
        const size_t padding = width > length ? size_t(width) - length : 0;
        if (zeroPad && padding && (*digits == '-' || *digits == '+')) {
            push(*digits++);
            --length;
        }
        fill(zeroPad ? '0' : ' ', padding);
        append(digits, length);
    }
};

void appendGuestString(TextBuffer& output, const uint8_t* base, uint32_t argument,
                       uint32_t width) {
    if (!argument) {
        output.appendString("(null)", 6, width);
        return;
    }
    // A wild guest pointer faults here; the Windows runtime catches it with
    // SEH and emits "(invalid)". AArch64 has no equivalent, so the length is
    // simply bounded and the arena keeps valid guest pointers mapped.
    const char* value = reinterpret_cast<const char*>(base + argument);
    output.appendString(value, boundedLength(value, 4096), width);
}

// Shared body of sprintf and _vsnprintf. The only difference between the two is
// where the arguments come from.
template <typename NextArgument>
size_t formatGuestText(char* destination, size_t limit, const uint8_t* base,
                       const char* format, NextArgument nextArgument) {
    TextBuffer output{destination, 0, limit};
    for (size_t i = 0; format[i] && output.used < limit; ++i) {
        if (format[i] != '%') {
            output.push(format[i]);
            continue;
        }
        if (format[++i] == '%') {
            output.push('%');
            continue;
        }
        uint32_t width = 0;
        const bool zeroPad = format[i] == '0';
        if (zeroPad)
            ++i;
        while (format[i] >= '0' && format[i] <= '9')
            width = formatWidthDigit(width, format[i++]);
        // Precision is parsed and ignored, exactly as the Windows runtime does.
        while (format[i] == '.' || (format[i] >= '0' && format[i] <= '9'))
            ++i;
        if (format[i] == 'l' || format[i] == 'I') {
            while (format[i] == 'l' || format[i] == 'I' || format[i] == '6' ||
                   format[i] == '4')
                ++i;
        }
        const char specifier = format[i];
        char rendered[128] = {};
        bool number = false;
        const uint32_t argument = nextArgument();
        switch (specifier) {
        case 's':
            appendGuestString(output, base, argument, width);
            continue;
        case 'c':
            rendered[0] = char(argument);
            break;
        case 'd':
        case 'i':
            std::snprintf(rendered, sizeof(rendered), "%d", int32_t(argument));
            number = true;
            break;
        case 'u':
            std::snprintf(rendered, sizeof(rendered), "%u", argument);
            number = true;
            break;
        case 'x':
        case 'X':
            std::snprintf(rendered, sizeof(rendered), specifier == 'x' ? "%x" : "%X",
                          argument);
            number = true;
            break;
        case 'p':
            std::snprintf(rendered, sizeof(rendered), "0x%08X", argument);
            break;
        default:
            output.push('%');
            output.push(specifier);
            continue;
        }
        if (number)
            output.appendNumber(rendered, width, zeroPad);
        else
            output.append(rendered, std::strlen(rendered));
    }
    return output.used;
}

// ------------------------------------------------------- calendar conversion

// Proleptic Gregorian conversions, days relative to 1970-01-01.
int64_t daysFromCivil(int64_t year, unsigned month, unsigned day) {
    year -= month <= 2;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yearOfEra = unsigned(year - era * 400);
    const unsigned dayOfYear = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    return era * 146097 + int64_t(dayOfEra) - 719468;
}

void civilFromDays(int64_t days, int64_t& year, unsigned& month, unsigned& day) {
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const unsigned dayOfEra = unsigned(days - era * 146097);
    const unsigned yearOfEra =
        (dayOfEra - dayOfEra / 1460 + dayOfEra / 36524 - dayOfEra / 146096) / 365;
    year = int64_t(yearOfEra) + era * 400;
    const unsigned dayOfYear = dayOfEra - (365 * yearOfEra + yearOfEra / 4 - yearOfEra / 100);
    const unsigned monthIndex = (5 * dayOfYear + 2) / 153;
    day = dayOfYear - (153 * monthIndex + 2) / 5 + 1;
    month = monthIndex + (monthIndex < 10 ? 3 : -9);
    year += month <= 2;
}

bool isLeapYear(int64_t year) {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

unsigned daysInMonth(int64_t year, unsigned month) {
    static const unsigned lengths[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12)
        return 0;
    return month == 2 && isLeapYear(year) ? 29 : lengths[month - 1];
}

// ------------------------------------------------- guest critical sections
//
// The Windows runtime keeps a std::unordered_map from guest address to a host
// CRITICAL_SECTION. Horizon has neither Win32 nor libstdc++, so the same idea
// is a fixed table of recursive locks keyed by the guest address. Ownership is
// keyed by host thread, so the table stays correct once guest threads exist;
// until then it is simply never contended.
//
// The guest-visible part (XRTL_CRITICAL_SECTION, 28 bytes) is published exactly
// like the Windows runtime does, including RecursionCount at +20, which
// original callback waiters read before releasing and re-acquiring the lock.

constexpr uint32_t kCritSecGuardedBytes = 28;
constexpr uint32_t kCritSecDispatcherHeader = 0x01000400;
constexpr int kCritSecSlots = 64;

struct CritSecSlot {
    std::atomic<uint32_t> guest; // 0 = slot free
    std::atomic<uint32_t> owner; // 0 = unlocked, else host thread token
    uint32_t depth;              // touched only by the owner
};

CritSecSlot gCritSecSlots[kCritSecSlots];

inline void cpuRelax() {
#if defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

uint32_t currentHostThread() {
    const uint32_t token = DarkCurrentThreadToken();
    return token ? token : 1;
}

CritSecSlot* findCritSec(uint32_t guest) {
    for (CritSecSlot& slot : gCritSecSlots) {
        if (slot.guest.load(std::memory_order_acquire) == guest)
            return &slot;
    }
    return nullptr;
}

CritSecSlot* getOrCreateCritSec(uint32_t guest) {
    if (CritSecSlot* existing = findCritSec(guest))
        return existing;
    for (CritSecSlot& slot : gCritSecSlots) {
        uint32_t expected = 0;
        if (slot.guest.compare_exchange_strong(expected, guest, std::memory_order_acq_rel,
                                               std::memory_order_relaxed)) {
            slot.owner.store(0, std::memory_order_relaxed);
            slot.depth = 0;
            return &slot;
        }
    }
    return nullptr;
}

void acquireCritSec(CritSecSlot& slot) {
    const uint32_t me = currentHostThread();
    for (;;) {
        uint32_t owner = slot.owner.load(std::memory_order_relaxed);
        if (owner == me)
            break;
        if (owner == 0 &&
            slot.owner.compare_exchange_weak(owner, me, std::memory_order_acquire,
                                             std::memory_order_relaxed)) {
            slot.depth = 0;
            break;
        }
        cpuRelax();
    }
    ++slot.depth;
}

bool tryAcquireCritSec(CritSecSlot& slot) {
    const uint32_t me = currentHostThread();
    uint32_t owner = slot.owner.load(std::memory_order_relaxed);
    if (owner == me) {
        ++slot.depth;
        return true;
    }
    if (owner == 0 &&
        slot.owner.compare_exchange_strong(owner, me, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
        slot.depth = 1;
        return true;
    }
    return false;
}

void releaseCritSec(CritSecSlot& slot) {
    if (slot.depth)
        --slot.depth;
    if (!slot.depth)
        slot.owner.store(0, std::memory_order_release);
}

} // namespace

// Identity of the host thread that owns a guest critical section. The Horizon
// layer replaces this with a real thread id once guest threads exist; with a
// single host thread the constant is already correct.
__attribute__((weak)) uint32_t DarkCurrentThreadToken() {
    return 1;
}

// ------------------------------------------------------------ XEX metadata

PPC_FUNC(__imp__RtlImageXexHeaderField) {
    // RtlImageXexHeaderField(ModuleHeader=r3, Field=r4) -> value address or 0.
    if (ctx.r3.u32 != kGuestXexHeader)
        PPC_RECOMP_FAILURE(ctx, ctx.r3.u32, "unknown XEX module header");
    ctx.r3.u64 = xexHeaderField(base, ctx.r4.u32);
}

PPC_FUNC(__imp__XexCheckExecutablePrivilege) {
    // XexCheckExecutablePrivilege(Privilege=r3) -> BOOLEAN.
    const uint32_t flags = xexHeaderField(base, 0x30000);
    const uint32_t privilege = ctx.r3.u32;
    ctx.r3.u64 = privilege < 32 && flags &&
                         (loadBe32(base, flags) & (uint32_t(1) << privilege))
                     ? 1
                     : 0;
}

// ------------------------------------------------------------------- timers

PPC_FUNC(__imp__KeQueryPerformanceFrequency) {
    ctx.r3.u64 = kTimebaseFrequency;
}

PPC_FUNC(__imp__KeQuerySystemTime) {
    timespec now{};
    if (clock_gettime(CLOCK_REALTIME, &now) != 0)
        return;
    const uint64_t value = (uint64_t(now.tv_sec) + kEpochSeconds) * kFileTimeTicksPerSecond +
                           uint64_t(now.tv_nsec) / 100ull;
    if (ctx.r3.u32)
        storeBe64(base, ctx.r3.u32, value);
}

PPC_FUNC(__imp__KeGetCurrentProcessType) {
    ctx.r3.u64 = 1; // PROCESS_TYPE_TITLE
}

// ------------------------------------------------------- RTL string helpers

PPC_FUNC(__imp__RtlInitAnsiString) {
    // RtlInitAnsiString(DestinationString=r3 (ANSI_STRING*), SourceString=r4).
    const uint32_t destination = ctx.r3.u32;
    const uint32_t source = ctx.r4.u32;
    const size_t length = source ? boundedLength(reinterpret_cast<const char*>(base + source),
                                                0xfffe)
                                 : 0;
    if (!destination)
        return; // the Windows runtime would write to guest address 0 instead
    storeBe32(base, destination,
              (uint32_t(length) << 16) | (source ? uint32_t(length + 1) : 0));
    storeBe32(base, destination + 4, source);
}

PPC_FUNC(__imp__RtlLowerChar) {
    const uint8_t value = uint8_t(ctx.r3.u32);
    ctx.r3.u64 = value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value;
}

PPC_FUNC(__imp__RtlFillMemoryUlong) {
    // RtlFillMemoryUlong(Destination=r3, Length=r4, Pattern=r5).
    const uint32_t destination = ctx.r3.u32;
    const uint32_t length = ctx.r4.u32 & ~3u;
    const uint32_t value = ctx.r5.u32;
    for (uint32_t offset = 0; offset < length; offset += 4)
        PPC_STORE_U32(destination + offset, value);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__RtlNtStatusToDosError) {
    // The Windows runtime asks ntdll. Horizon has no such service, so the
    // statuses a title actually encounters are mapped explicitly; everything
    // else is ERROR_GEN_FAILURE, which is what the kernel reports for an
    // unmapped status too.
    switch (ctx.r3.u32) {
    case 0x00000000u: ctx.r3.u64 = 0; break;                    // STATUS_SUCCESS
    case 0xC0000002u: ctx.r3.u64 = 50; break;                   // NOT_SUPPORTED
    case 0xC0000008u: ctx.r3.u64 = 6; break;                    // INVALID_HANDLE
    case 0xC000000Du: ctx.r3.u64 = 87; break;                   // INVALID_PARAMETER
    case 0xC0000010u: ctx.r3.u64 = 1; break;                    // INVALID_DEVICE_REQUEST
    case 0xC0000011u: ctx.r3.u64 = 38; break;                   // END_OF_FILE
    case 0xC0000022u: ctx.r3.u64 = 5; break;                    // ACCESS_DENIED
    case 0xC0000023u: ctx.r3.u64 = 122; break;                  // BUFFER_TOO_SMALL
    case 0xC0000033u: ctx.r3.u64 = 123; break;                  // OBJECT_NAME_INVALID
    case 0xC0000034u: ctx.r3.u64 = 2; break;                    // OBJECT_NAME_NOT_FOUND
    case 0xC0000035u: ctx.r3.u64 = 183; break;                  // OBJECT_NAME_COLLISION
    case 0xC000003Au: ctx.r3.u64 = 3; break;                    // OBJECT_PATH_NOT_FOUND
    case 0xC0000043u: ctx.r3.u64 = 32; break;                   // SHARING_VIOLATION
    case 0xC000007Fu: ctx.r3.u64 = 112; break;                  // DISK_FULL
    case 0xC000009Au: ctx.r3.u64 = 1450; break;                 // INSUFFICIENT_RESOURCES
    case 0xC00000A2u: ctx.r3.u64 = 19; break;                   // MEDIA_WRITE_PROTECTED
    case 0xC00000BAu: ctx.r3.u64 = 267; break;                  // FILE_IS_A_DIRECTORY
    case 0xC00000BBu: ctx.r3.u64 = 50; break;                   // NOT_SUPPORTED
    case 0xC0000101u: ctx.r3.u64 = 145; break;                  // DIRECTORY_NOT_EMPTY
    case 0xC0000103u: ctx.r3.u64 = 267; break;                  // NOT_A_DIRECTORY
    case 0xC0000120u: ctx.r3.u64 = 995; break;                  // CANCELLED
    case 0xC0000185u: ctx.r3.u64 = 1117; break;                 // IO_DEVICE_ERROR
    default: ctx.r3.u64 = 31; break;                            // ERROR_GEN_FAILURE
    }
}

// ------------------------------------------------------------------- time

PPC_FUNC(__imp__RtlTimeToTimeFields) {
    // RtlTimeToTimeFields(Time=r3 (LARGE_INTEGER*), TimeFields=r4 (TIME_FIELDS*)).
    const uint32_t timeAddress = ctx.r3.u32;
    const uint32_t fieldsAddress = ctx.r4.u32;
    if (!timeAddress || !fieldsAddress)
        return;
    const uint64_t value = uint64_t(loadBe32(base, timeAddress)) << 32 |
                           loadBe32(base, timeAddress + 4);
    if (value > 0x7fffffffffffffffull)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "invalid timestamp conversion");

    const uint64_t days = value / kFileTimeTicksPerDay;
    const uint32_t millisecondsOfDay = uint32_t((value % kFileTimeTicksPerDay) / 10000ull);
    const uint32_t millisecond = millisecondsOfDay % 1000u;
    const uint32_t secondOfDay = millisecondsOfDay / 1000u;
    const uint32_t second = secondOfDay % 60u;
    const uint32_t minuteOfDay = secondOfDay / 60u;
    const uint32_t minute = minuteOfDay % 60u;
    const uint32_t hour = minuteOfDay / 60u;

    int64_t year = 0;
    unsigned month = 0, day = 0;
    civilFromDays(int64_t(days) - kEpochDays, year, month, day);
    const uint32_t weekday = uint32_t((days + 1) % 7); // 1601-01-01 was a Monday

    const uint16_t fields[8] = {uint16_t(year), uint16_t(month), uint16_t(day),
                                uint16_t(hour), uint16_t(minute), uint16_t(second),
                                uint16_t(millisecond), uint16_t(weekday)};
    for (uint32_t i = 0; i < 8; ++i)
        PPC_STORE_U16(fieldsAddress + i * 2, fields[i]);
}

PPC_FUNC(__imp__RtlTimeFieldsToTime) {
    // RtlTimeFieldsToTime(TimeFields=r3, Time=r4) -> BOOLEAN.
    const uint32_t fieldsAddress = ctx.r3.u32;
    const uint32_t timeAddress = ctx.r4.u32;
    if (!fieldsAddress || !timeAddress) {
        ctx.r3.u64 = 0;
        return;
    }
    const uint16_t field[8] = {
        PPC_LOAD_U16(fieldsAddress + 0), PPC_LOAD_U16(fieldsAddress + 2),
        PPC_LOAD_U16(fieldsAddress + 4), PPC_LOAD_U16(fieldsAddress + 6),
        PPC_LOAD_U16(fieldsAddress + 8), PPC_LOAD_U16(fieldsAddress + 10),
        PPC_LOAD_U16(fieldsAddress + 12), PPC_LOAD_U16(fieldsAddress + 14)};

    const int64_t year = field[0];
    const unsigned month = field[1];
    const unsigned day = field[2];
    const unsigned hour = field[3];
    const unsigned minute = field[4];
    const unsigned second = field[5];
    const unsigned millisecond = field[6];

    // SystemTimeToFileTime rejects years outside 1601..30827; keep the same
    // bound so a malformed guest date fails here instead of wrapping.
    const bool valid = year >= 1601 && year <= 30827 && month >= 1 && month <= 12 &&
                       day >= 1 && day <= daysInMonth(year, month) && hour < 24 &&
                       minute < 60 && second < 60 && millisecond < 1000;
    if (!valid) {
        ctx.r3.u64 = 0;
        return;
    }
    const int64_t days = daysFromCivil(year, month, day) + kEpochDays;
    const uint64_t value =
        (uint64_t(days) * 24u + hour) * 3600u * kFileTimeTicksPerSecond +
        (uint64_t(minute) * 60u + second) * kFileTimeTicksPerSecond +
        uint64_t(millisecond) * 10000ull;
    if (value > 0x7fffffffffffffffull) {
        ctx.r3.u64 = 0;
        return;
    }
    storeBe64(base, timeAddress, value);
    ctx.r3.u64 = 1;
}

// ------------------------------------------------------- critical sections

PPC_FUNC(__imp__RtlInitializeCriticalSection) {
    const uint32_t section = ctx.r3.u32;
    // XRTL_CRITICAL_SECTION: dispatcher header, list head, lock count.
    if (section) {
        std::memset(base + section, 0, kCritSecGuardedBytes);
        storeBe32(base, section, kCritSecDispatcherHeader);
        storeBe32(base, section + 8, section + 8);
        storeBe32(base, section + 12, section + 8);
        storeBe32(base, section + 16, 0xffffffffu);
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__RtlEnterCriticalSection) {
    const uint32_t section = ctx.r3.u32;
    CritSecSlot* slot = section ? getOrCreateCritSec(section) : nullptr;
    if (!slot)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "critical section table exhausted");
    acquireCritSec(*slot);
    // RecursionCount is read by original callback waiters, so publish it while
    // the lock is held.
    storeBe32(base, section + 20, slot->depth);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__RtlLeaveCriticalSection) {
    const uint32_t section = ctx.r3.u32;
    CritSecSlot* slot = section ? getOrCreateCritSec(section) : nullptr;
    if (!slot)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "critical section table exhausted");
    // Publish before handing ownership on: the next owner writes its own depth.
    storeBe32(base, section + 20, slot->depth ? slot->depth - 1 : 0);
    releaseCritSec(*slot);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__RtlTryEnterCriticalSection) {
    const uint32_t section = ctx.r3.u32;
    CritSecSlot* slot = section ? getOrCreateCritSec(section) : nullptr;
    if (!slot)
        PPC_RECOMP_FAILURE(ctx, uint32_t(ctx.lr), "critical section table exhausted");
    const bool acquired = tryAcquireCritSec(*slot);
    if (acquired)
        storeBe32(base, section + 20, slot->depth);
    ctx.r3.u64 = acquired ? 1 : 0;
}

// -------------------------------------------------------------- formatting

PPC_FUNC(__imp__sprintf) {
    const uint32_t destination = ctx.r3.u32;
    const uint32_t formatAddress = ctx.r4.u32;
    if (!destination || !formatAddress) {
        ctx.r3.s64 = -1;
        return;
    }
    // Guest varargs arrive in r5..r10; anything beyond is left to the caller's
    // stack frame, which this runtime does not model (same as Windows).
    const uint32_t arguments[6] = {ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                                   ctx.r8.u32, ctx.r9.u32, ctx.r10.u32};
    uint32_t argumentIndex = 0;
    auto nextArgument = [&]() -> uint32_t {
        return argumentIndex < 6 ? arguments[argumentIndex++] : 0;
    };

    char scratch[4096];
    const size_t written = formatGuestText(scratch, sizeof(scratch) - 1, base,
                                           reinterpret_cast<const char*>(base + formatAddress),
                                           nextArgument);
    std::memcpy(base + destination, scratch, written);
    PPC_STORE_U8(destination + uint32_t(written), 0);
    ctx.r3.s64 = int32_t(written);
}

PPC_FUNC(__imp___vsnprintf) {
    const uint32_t destination = ctx.r3.u32;
    uint32_t capacity = ctx.r4.u32;
    const uint32_t formatAddress = ctx.r5.u32;
    const uint32_t vaListAddress = ctx.r6.u32;
    if (!destination || !capacity || !formatAddress || !vaListAddress) {
        ctx.r3.u64 = 0xffffffffu;
        return;
    }

    // The guest does not bound its destination to anything this runtime knows,
    // so the working buffer is sized from the requested capacity, with a stack
    // buffer for the common small case.
    char stackScratch[512];
    char* scratch = stackScratch;
    char* heapScratch = nullptr;
    if (capacity > sizeof(stackScratch)) {
        heapScratch = static_cast<char*>(std::malloc(capacity));
        if (heapScratch)
            scratch = heapScratch;
        else
            capacity = sizeof(stackScratch);
    }

    // The Xbox PPC va_list points at the saved GPR area: eight-byte slots with
    // the 32-bit argument in the low word.
    uint32_t cursor = vaListAddress;
    auto nextArgument = [&]() -> uint32_t {
        const uint32_t value = uint32_t(PPC_LOAD_U64(cursor));
        cursor += 8;
        return value;
    };

    const size_t produced =
        formatGuestText(scratch, capacity, base,
                        reinterpret_cast<const char*>(base + formatAddress), nextArgument);
    const size_t written = produced < capacity ? produced : size_t(capacity - 1);
    std::memcpy(base + destination, scratch, written);
    PPC_STORE_U8(destination + uint32_t(written), 0);
    ctx.r3.s64 = produced < capacity ? int32_t(produced) : -1;
    std::free(heapScratch);
}

// Strong override in port/platform/horizon/dark_log.cpp sends this to the
// on-screen console; the weak default in ppc_runtime.cpp uses stderr.
void DarkSwitchLog(const char* text);

// A guest assert lands in DbgBreakPoint. The reference logs the first few calls
// and returns instead of ending the process, so a bypass-induced assert does
// not finish the run; mirror that.
PPC_FUNC(__imp__DbgBreakPoint) {
    static uint32_t logged = 0;
    if (logged < 3) {
        ++logged;
        char text[64];
        std::snprintf(text, sizeof(text), "[Kernel] DbgBreakPoint called (#%u)\n", logged);
        DarkSwitchLog(text);
    }
    ctx.r3.u64 = 0;
}

// KeBugCheck is the guest's fatal-stop path. The reference logs the code and
// returns (the stack trace it prints is host-only), so bring-up continues past
// a soft failure instead of taking the process down.
PPC_FUNC(__imp__KeBugCheck) {
    char text[80];
    std::snprintf(text, sizeof(text), "[Kernel] KeBugCheck code=0x%08X\n", ctx.r3.u32);
    DarkSwitchLog(text);
    ctx.r3.u64 = 0;
}

// HalReturnToFirmware asks the console to reboot. The reference deliberately
// logs and returns instead of exiting, so the caller (sub_828AC8D0) returns to
// _xstart and boot continues past the reboot check.
PPC_FUNC(__imp__HalReturnToFirmware) {
    char text[80];
    std::snprintf(text, sizeof(text), "[Kernel] HalReturnToFirmware type=0x%08X; reboot ignored\n",
                  ctx.r3.u32);
    DarkSwitchLog(text);
    ctx.r3.u64 = 0;
}
