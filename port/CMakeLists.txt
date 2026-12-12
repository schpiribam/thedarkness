cmake_minimum_required(VERSION 3.20)
project(darkness_switch LANGUAGES CXX)

# Nintendo Switch port of The Darkness (Xbox 360).
#
# Two static libraries for AArch64:
#
#   darkness_ppc       the machine-translated game code (PPC -> C++ emitted by
#                      XenonRecomp), ~22 300 guest functions in 89 TUs
#   darkness_platform  the host side of the HLE contract: the two runtime
#                      services the generated code calls, the mid-asm hooks
#                      from config/darkness.toml, and fail-fast stubs for the
#                      Xbox imports that are not ported yet
#
# With DARK_BUILD_NRO=ON and port/toolchain/switch.cmake they link into a
# Horizon NRO: port/platform/horizon supplies the heap split, the XEX loader
# and the guest bootstrap.
#
# Prerequisite: tools/gen-only.ps1 has produced build_native/generated.
#
#   cmake -S port -B build_switch -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=port/toolchain/devkitA64.cmake \
#         -DCMAKE_BUILD_TYPE=Release
#   cmake --build build_switch -j 4
#
#   cmake -S port -B build_nro -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=port/toolchain/switch.cmake \
#         -DDARK_BUILD_NRO=ON -DCMAKE_BUILD_TYPE=Release
#   cmake --build build_nro -j 4

get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(DARK_GENERATED_DIR "${ROOT}/build_native/generated" CACHE PATH "AOT output from tools/gen-only.ps1")
set(DARK_SIMDE_DIR     "${ROOT}/refs/UnleashedRecomp/tools/XenonRecomp/thirdparty/simde")
set(DARK_COMPAT_DIR    "${ROOT}/port/compat")

if(NOT EXISTS "${DARK_GENERATED_DIR}/sources.cmake")
    message(FATAL_ERROR
        "No generated sources in ${DARK_GENERATED_DIR}.\n"
        "Run: powershell -ExecutionPolicy Bypass -File tools/gen-only.ps1")
endif()

include("${DARK_GENERATED_DIR}/sources.cmake")

# ---------------------------------------------------------------- common settings
# Both libraries must agree on these, so they live on an interface target
# instead of being repeated (and drifting) per target.
add_library(dark_switch_flags INTERFACE)

target_include_directories(dark_switch_flags INTERFACE
    "${DARK_GENERATED_DIR}"
    "${DARK_SIMDE_DIR}"
    "${ROOT}"
    "${ROOT}/runtime/guest"
    "${DARK_COMPAT_DIR}")

# GCC lacks the MSVC/Clang builtins the generator emits
# (__builtin_rotateleft32/64, __builtin_assume, __builtin_debugtrap).
target_compile_options(dark_switch_flags INTERFACE
    -include "${DARK_COMPAT_DIR}/gcc_builtins.h"
    -mcpu=cortex-a57 -mtune=cortex-a57
    -O2 -g0
    -fno-exceptions -fno-rtti
    -fno-strict-aliasing          # guest code does type-punned loads/stores
    -ffp-contract=off             # keep the ordered FP reductions the guest expects
    -fvisibility=hidden
    -Wno-unused-function -Wno-unused-variable -Wno-unused-label)

target_compile_features(dark_switch_flags INTERFACE cxx_std_20)

# x86-only fast path in the original build (/clang:-mssse3 + DARK_NATIVE_SSSE3).
# On AArch64 the SSSE3 byte shuffles come from simde -> NEON instead.
target_compile_definitions(dark_switch_flags INTERFACE
    DARK_NATIVE_SSSE3=0
    NOMINMAX
    WIN32_LEAN_AND_MEAN)

# ---------------------------------------------------------------- generated guest code
add_library(darkness_ppc STATIC ${DARK_PPC_SOURCES})
target_link_libraries(darkness_ppc PUBLIC dark_switch_flags)

# The generated code is enormous; without this a single TU can take minutes.
set_source_files_properties(${DARK_PPC_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-fno-var-tracking;-fno-var-tracking-assignments")

# ---------------------------------------------------------------- platform layer
# platform/generated/xbox_imports_stub.cpp is produced by
# port/tools/gen_platform_stubs.py and shrinks as imports are ported.
file(GLOB DARK_PLATFORM_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/platform/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/platform/generated/*.cpp")

add_library(darkness_platform STATIC ${DARK_PLATFORM_SOURCES})
target_link_libraries(darkness_platform PUBLIC darkness_ppc)

# Keeps the stub file honest without making python a build requirement.
add_custom_target(check_platform_stubs
    COMMAND "${CMAKE_COMMAND}" -E env python
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_platform_stubs.py" --check
    WORKING_DIRECTORY "${ROOT}"
    COMMENT "Verifying that port/platform/generated/xbox_imports_stub.cpp is current"
    VERBATIM)

# ---------------------------------------------------------------- Horizon NRO
# Only configured with port/toolchain/switch.cmake: the static library build
# has no libnx and must keep working without devkitPro at all.
option(DARK_BUILD_NRO "Build the Horizon NRO (requires port/toolchain/switch.cmake)" OFF)

if(DARK_BUILD_NRO)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch")
        message(FATAL_ERROR
            "DARK_BUILD_NRO requires port/toolchain/switch.cmake "
            "(CMAKE_SYSTEM_NAME is '${CMAKE_SYSTEM_NAME}').")
    endif()
    if(NOT NX_ELF2NRO_EXE)
        message(FATAL_ERROR "elf2nro was not found; check your devkitPro installation.")
    endif()

    file(GLOB DARK_HORIZON_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/platform/horizon/*.cpp")

    # deko3d shaders. uam compiles GLSL to the device's DKSH module, then
    # objcopy turns it into an object so it links into the NRO -- no romfs, the
    # binary carries its own shaders.
    find_program(DARK_UAM uam HINTS "${DEVKITPRO}/tools/bin" "${DEVKITPRO}/tools/bin/uam"
        REQUIRED "uam (devkitPro tools) was not found; check your devkitPro installation.")
    set(DARK_SHADER_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/platform/horizon/shaders")
    set(DARK_SHADER_BIN_DIR "${CMAKE_BINARY_DIR}/shaders")
    file(MAKE_DIRECTORY "${DARK_SHADER_BIN_DIR}")

    # Each entry is "<name>:<stage>". The object defines
    # _binary_<name>_dksh_{start,end}, declared in host_render.cpp.
    set(DARK_SHADER_OBJECTS "")
    foreach(entry "text_vsh:vert" "text_fsh:frag" "color_fsh:frag" "video_fsh:frag")
        string(REPLACE ":" ";" parts "${entry}")
        list(GET parts 0 name)
        list(GET parts 1 stage)
        set(dksh "${DARK_SHADER_BIN_DIR}/${name}.dksh")
        set(obj "${DARK_SHADER_BIN_DIR}/${name}.o")
        add_custom_command(
            OUTPUT "${dksh}"
            COMMAND "${DARK_UAM}" "-s" "${stage}" "-o" "${dksh}"
                    "${DARK_SHADER_SRC_DIR}/${name}.glsl"
            DEPENDS "${DARK_SHADER_SRC_DIR}/${name}.glsl"
            COMMENT "Compiling ${name}.glsl to ${name}.dksh (${stage})"
            VERBATIM)
        # objcopy names the blob symbols after the input's base name, so run it in
        # the output directory with a relative file name.
        add_custom_command(
            OUTPUT "${obj}"
            COMMAND "${CMAKE_OBJCOPY}" -I binary -O elf64-littleaarch64 -B aarch64
                    "${name}.dksh" "${name}.o"
            DEPENDS "${dksh}"
            WORKING_DIRECTORY "${DARK_SHADER_BIN_DIR}"
            COMMENT "Embedding ${name}.dksh as ${name}.o"
            VERBATIM)
        list(APPEND DARK_SHADER_OBJECTS "${obj}")
    endforeach()

    # The stock libnx switch.specs expands %:getenv(DEVKITPRO ...), but
    # DEVKITPRO is not exported on this machine. Generate an absolute-path copy
    # in the build directory instead.
    set(DARK_SWITCH_SPECS "${CMAKE_BINARY_DIR}/switch.specs")
    file(WRITE "${DARK_SWITCH_SPECS}"
"*link:
+ -T ${DEVKITPRO}/libnx/switch.ld -pie --no-dynamic-linker --spare-dynamic-tags=0 --gc-sections -z text -z now -z nodynamic-undefined-weak -z pack-relative-relocs --build-id=sha1 --nx-module-name

*startfile:
crti%O%s crtbegin%O%s --require-defined=main
")

    add_executable(darkness_nro ${DARK_HORIZON_SOURCES} ${DARK_SHADER_OBJECTS})
    target_link_libraries(darkness_nro PRIVATE dark_switch_flags)
    target_include_directories(darkness_nro PRIVATE
        "${DEVKITPRO}/libnx/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/platform/horizon")

    # -pie needs position-independent user objects. The generated archive was
    # built without -fPIE, but its relocations are all link-time constants and
    # it links into the PIE executable unchanged (verified with a probe link).
    target_compile_options(darkness_nro PRIVATE -fPIE)

    # libstdc++ is not needed: the generated code and the platform layer use
    # only libc/libm. Linking it pulls RTTI/vtable objects that the devkitA64
    # prebuilt library places in .rodata, which -pie rejects ("read-only
    # segment has dynamic relocations"). libm still supplies sqrt/exp2f.
    target_link_options(darkness_nro PRIVATE
        "-nostdlib++"
        "-specs=${DARK_SWITCH_SPECS}"
        # The last two ways a Horizon process disappears without a guest fault:
        # svcExitProcess (an explicit exit()/teardown) and svcBreak (a fatal
        # service result that never reaches the user exception handler). The
        # wrappers in horizon/main.cpp log the reason to the card before
        # handing over to the real service call.
        "-Wl,--wrap=svcExitProcess"
        "-Wl,--wrap=svcExitThread"
        "-Wl,--wrap=svcBreak")

    # Whole archive: the generated mapping table and the fail-fast import stubs
    # are only reachable through relocations, and _xstart is a weak symbol that
    # must still be pulled out of the archive.
    target_link_libraries(darkness_nro PRIVATE
        "-Wl,--whole-archive"
        "$<TARGET_FILE:darkness_platform>"
        "$<TARGET_FILE:darkness_ppc>"
        "-Wl,--no-whole-archive"
        deko3d
        nx
        m)
    add_dependencies(darkness_nro darkness_platform darkness_ppc)

    # devkitA64's newlib keeps devoptab_list's "stdnull" table, dotab_stdnull,
    # in .rodata. The table holds pointers, so it needs dynamic relocations, and
    # -pie rejects relocating a read-only segment with "read-only segment has
    # dynamic relocations" (the same reason switch.specs passes -z text). Move
    # the section into .data.rel.ro in a private copy of the archive, so the
    # toolchain installation itself is never modified. objcopy leaves an archive
    # without that section untouched, so a future newlib that fixes this layout
    # still builds.
    set(DARK_SYSBASE_SRC "${DEVKITA64}/aarch64-none-elf/lib/libsysbase.a")
    set(DARK_SYSBASE_DIR "${CMAKE_BINARY_DIR}/sysbase")
    set(DARK_SYSBASE_LIB "${DARK_SYSBASE_DIR}/libsysbase.a")
    if(EXISTS "${DARK_SYSBASE_SRC}")
        add_custom_command(
            OUTPUT "${DARK_SYSBASE_LIB}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${DARK_SYSBASE_DIR}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${DARK_SYSBASE_SRC}" "${DARK_SYSBASE_LIB}"
            COMMAND "${CMAKE_OBJCOPY}"
                    --rename-section
                    ".rodata.dotab_stdnull=.data.rel.ro.dotab_stdnull"
                    "${DARK_SYSBASE_LIB}"
            DEPENDS "${DARK_SYSBASE_SRC}"
            COMMENT "Moving dotab_stdnull out of .rodata in libsysbase.a"
            VERBATIM)
        add_custom_target(dark_sysbase DEPENDS "${DARK_SYSBASE_LIB}")
        add_dependencies(darkness_nro dark_sysbase)
        # A private -L before the compiler's defaults; the directory contains
        # only this archive, so no other library can be shadowed.
        target_link_directories(darkness_nro PRIVATE "${DARK_SYSBASE_DIR}")
    endif()

    set_target_properties(darkness_nro PROPERTIES OUTPUT_NAME "TheDarkness")

    add_custom_command(TARGET darkness_nro POST_BUILD
        COMMAND "${NX_ELF2NRO_EXE}"
                "$<TARGET_FILE:darkness_nro>"
                "$<TARGET_FILE_DIR:darkness_nro>/TheDarkness.nro"
        COMMENT "Packing TheDarkness.nro"
        VERBATIM)
endif()
