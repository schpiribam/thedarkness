// GCC / ARM64 compatibility shims for code emitted by XenonRecomp.
//
// The generator emits three MSVC/Clang-only builtins and relies on
// __builtin_assume() from the PPC context template. Clang and MSVC provide
// them; GCC (which is what devkitA64 uses for the Switch) does not.
//
// These are pure declarations-equivalents: no code changes to the generated
// translation units are needed. Include this header globally, for example
// with -include on the compiler command line, or from ppc_config.h.
//
// Verified against the 89 generated translation units of The Darkness:
//   __builtin_rotateleft64  x 66 967
//   __builtin_rotateleft32  x 12 006
//   __builtin_debugtrap     x      1
//   __builtin_assume        (in ppc_context.h: PPC_FUNC_PROLOGUE)
// __builtin_bswap32/64 and __builtin_clz/clzll are already GCC builtins.

#pragma once

#if defined(__GNUC__) && !defined(__clang__)

#include <bit>
#include <cstdint>

// MSVC/Clang rotate intrinsics. std::rotl compiles to a single ROR/RORV
// instruction on AArch64, so this costs nothing at runtime.
#define __builtin_rotateleft32(value, shift) \
    static_cast<uint32_t>(std::rotl(static_cast<uint32_t>(value), static_cast<int>(shift)))
#define __builtin_rotateleft64(value, shift) \
    static_cast<uint64_t>(std::rotl(static_cast<uint64_t>(value), static_cast<int>(shift)))
#define __builtin_rotateright32(value, shift) \
    static_cast<uint32_t>(std::rotr(static_cast<uint32_t>(value), static_cast<int>(shift)))
#define __builtin_rotateright64(value, shift) \
    static_cast<uint64_t>(std::rotr(static_cast<uint64_t>(value), static_cast<int>(shift)))

// Clang's __builtin_assume: tell the optimizer the condition always holds.
#define __builtin_assume(condition)      \
    do {                                 \
        if (!(condition)) {              \
            __builtin_unreachable();     \
        }                                \
    } while (0)

#define __builtin_debugtrap() __builtin_trap()

#endif // __GNUC__ && !__clang__
