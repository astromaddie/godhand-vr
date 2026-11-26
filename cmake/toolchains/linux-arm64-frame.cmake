# The Steam Frame build: GHR and its libraries for AArch64 Linux (SteamOS on the Frame's Snapdragon), from an x86-64
# Linux host. The same idea as linux-portable.cmake: zig's clang against glibc 2.31 with a static libc++, so the binary
# needs nothing from the device but glibc, the Vulkan loader and the X11 libraries SDL3 and GLFW open at run time.
# tools/steam_frame/build.sh fetches the sniper ARM64 sysroot and sets KAMITE_FRAME_SYSROOT (headers only).
#   cmake -S . -B build/frame -G Ninja --toolchain cmake/toolchains/linux-arm64-frame.cmake
if(NOT DEFINED ENV{KAMITE_FRAME_SYSROOT} OR NOT IS_DIRECTORY "$ENV{KAMITE_FRAME_SYSROOT}/usr/include")
    message(FATAL_ERROR "Set KAMITE_FRAME_SYSROOT to the extracted sniper ARM64 sysroot (tools/steam_frame/build.sh)")
endif()
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER "${CMAKE_CURRENT_LIST_DIR}/../../tools/steam_frame/zig-cc")
set(CMAKE_CXX_COMPILER "${CMAKE_CURRENT_LIST_DIR}/../../tools/steam_frame/zig-c++")
set(CMAKE_AR "${CMAKE_CURRENT_LIST_DIR}/../../tools/linux/zig-ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${CMAKE_CURRENT_LIST_DIR}/../../tools/linux/zig-ranlib" CACHE FILEPATH "" FORCE)

# Headers and the X11 libraries from the sysroot (find_package(X11) needs them; GLFW and SDL3 open them at run time),
# libc, libm, librt and libpthread by name (zig's glibc 2.31 stubs), never a host x86-64 library.
# zig reports no multiarch folder; the sysroot keeps its libraries in usr/lib/aarch64-linux-gnu.
set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH "$ENV{KAMITE_FRAME_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(RT_LIBRARY rt CACHE STRING "" FORCE)
set(MATH_LIBRARY m CACHE STRING "" FORCE)
set(pthread pthread CACHE STRING "" FORCE)
set(ENV{PKG_CONFIG_SYSROOT_DIR} "$ENV{KAMITE_FRAME_SYSROOT}")
set(ENV{PKG_CONFIG_LIBDIR} "$ENV{KAMITE_FRAME_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:$ENV{KAMITE_FRAME_SYSROOT}/usr/share/pkgconfig")

set(KAMITE_LINUX_PORTABLE ON CACHE BOOL "Built with the portable toolchain (glibc 2.31, static libc++)" FORCE)
set(KAMITE_STEAM_FRAME ON CACHE BOOL "The Steam Frame build (AArch64)" FORCE)
