# devkitA64 toolchain for a static-library-only build (no Horizon runtime yet).
# Used to compile the PPC->C++ output for AArch64 without pulling in libnx.
# Switch: cmake -S port -B build_switch -G Ninja -DCMAKE_TOOLCHAIN_FILE=port/toolchain/devkitA64.cmake

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(NOT DEFINED ENV{DEVKITPRO})
    set(ENV{DEVKITPRO} "C:/devkitPro")
endif()
set(DEVKITPRO "$ENV{DEVKITPRO}")
set(DEVKITA64 "${DEVKITPRO}/devkitA64")

set(CMAKE_C_COMPILER   "${DEVKITA64}/bin/aarch64-none-elf-gcc.exe")
set(CMAKE_CXX_COMPILER "${DEVKITA64}/bin/aarch64-none-elf-g++.exe")
set(CMAKE_AR           "${DEVKITA64}/bin/aarch64-none-elf-ar.exe")
set(CMAKE_RANLIB       "${DEVKITA64}/bin/aarch64-none-elf-ranlib.exe")
set(CMAKE_STRIP        "${DEVKITA64}/bin/aarch64-none-elf-strip.exe")
set(CMAKE_OBJCOPY      "${DEVKITA64}/bin/aarch64-none-elf-objcopy.exe")

# Static libraries only: never try to link a host executable during configure.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
