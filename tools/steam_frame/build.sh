#!/usr/bin/env bash
# Cross-build God Hand: Rearmed for the Steam Frame (Linux AArch64) from an x86-64 Linux host (WSL2 Ubuntu works),
# check the ELFs and put the package folder together. docs/STEAM_FRAME.md has the whole path.
#
#   tools/steam_frame/build.sh [work-dir]          default ~/build/ghr-frame
#
# The game code has to be generated first, on the host, the way docs/BUILDING.md says (generate, SNR2 extract,
# gen_modules, modules, vu): generated/, generated_modules/ and build/ in the source tree. Those steps run the same
# on x86-64 for either target; only the CMake build here is cross-compiled, with zig (0.16, on PATH or KAMITE_ZIG)
# for aarch64-linux-gnu.2.31 and the Steam Runtime sniper ARM64 sysroot's headers
# (cmake/toolchains/linux-arm64-frame.cmake). The FetchContent sources come from the host build's
# build/port/_deps when it has them, so nothing is downloaded twice.
#
# Needs cmake 3.21+, ninja, python3, curl, aarch64-linux-gnu-readelf (or llvm-readelf).
#
# The package holds nothing from the disc: GHR reads your image at run time. Never put the image, or anything made
# from it, into the package or the repository.
set -euo pipefail

src="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
work="${1:-${KAMITE_FRAME_WORK:-$HOME/build/ghr-frame}}"
jobs="${KAMITE_FRAME_JOBS:-12}"
mkdir -p -- "$work/cache"
work="$(cd -- "$work" && pwd)"
cache="$work/cache"
build="$work/build-frame"
title=GodHandFrame

[[ -f "$src/generated/register_functions.cpp" ]] || {
    echo "the generated game code is missing: run the generate steps of docs/BUILDING.md first" >&2; exit 2; }

if [[ -n "${KAMITE_ZIG:-}" ]]; then
    export PATH="$(dirname -- "$KAMITE_ZIG"):$PATH"
fi
command -v zig >/dev/null || { echo "zig 0.16 is not on PATH (or set KAMITE_ZIG)" >&2; exit 2; }

sysroot_url="https://repo.steampowered.com/steamrt-images-sniper/snapshots/3.0.20260415.224995/com.valvesoftware.SteamRuntime.Sdk-arm64-sniper-sysroot.tar.gz"
sysroot_sha="8e162d235aeb1e6d283ab028e2c7b933061abc1d59830829c9e311cc73b3dd20"
if [[ ! -f "$cache/sniper-arm64-sysroot.tar.gz" ]]; then
    curl --fail --location --retry 3 --output "$cache/sniper-arm64-sysroot.tar.gz.part" "$sysroot_url"
    mv -- "$cache/sniper-arm64-sysroot.tar.gz.part" "$cache/sniper-arm64-sysroot.tar.gz"
fi
echo "$sysroot_sha  $cache/sniper-arm64-sysroot.tar.gz" | sha256sum --check --quiet ||
    { echo "SHA-256 mismatch: sysroot" >&2; exit 2; }
sysroot="$work/sysroot"
if [[ ! -f "$sysroot/.ghr-sha256" || "$(cat -- "$sysroot/.ghr-sha256")" != "$sysroot_sha" ]]; then
    rm -rf -- "$sysroot"
    mkdir -p -- "$sysroot"
    tar -xzf "$cache/sniper-arm64-sysroot.tar.gz" -C "$sysroot"
    python3 "$src/tools/steam_frame/prepare_sysroot.py" "$sysroot"
    printf '%s\n' "$sysroot_sha" > "$sysroot/.ghr-sha256"
fi
export KAMITE_FRAME_SYSROOT="$sysroot"
export ZIG_GLOBAL_CACHE_DIR="$work/zig-cache" ZIG_LOCAL_CACHE_DIR="$work/zig-cache"

# The OpenXR loader for the VR title (GodHandFrameVR is the same package): Khronos' loader from the pinned SDK, built
# as a shared library with the same toolchain and shipped in lib/ (the Steam Linux Runtime container has none on the
# library path). libpcsx2gs.so opens it with dlopen only when stereo is on.
openxr_url="https://github.com/KhronosGroup/OpenXR-SDK/archive/refs/tags/release-1.1.63.tar.gz"
openxr_sha="5b8dac0608f49498fe8e95f562fe6bcf0bc781e561f137348a8c251d06a88b6f"
openxr_lib="$work/openxr/lib/libopenxr_loader.so.1.1.63"
if [[ ! -f "$openxr_lib" ]]; then
    if [[ ! -f "$cache/OpenXR-SDK-release-1.1.63.tar.gz" ]]; then
        curl --fail --location --retry 3 --output "$cache/OpenXR-SDK-release-1.1.63.tar.gz.part" "$openxr_url"
        mv -- "$cache/OpenXR-SDK-release-1.1.63.tar.gz.part" "$cache/OpenXR-SDK-release-1.1.63.tar.gz"
    fi
    echo "$openxr_sha  $cache/OpenXR-SDK-release-1.1.63.tar.gz" | sha256sum --check --quiet ||
        { echo "SHA-256 mismatch: OpenXR SDK" >&2; exit 2; }
    rm -rf -- "$work/openxr-src" "$work/openxr-build" "$work/openxr"
    mkdir -p -- "$work/openxr-src"
    tar -xzf "$cache/OpenXR-SDK-release-1.1.63.tar.gz" -C "$work/openxr-src" --strip-components=1
    cmake -S "$work/openxr-src" -B "$work/openxr-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        "-DCMAKE_TOOLCHAIN_FILE=$src/cmake/toolchains/linux-arm64-frame.cmake" -DDYNAMIC_LOADER=ON -DBUILD_TESTS=OFF \
        -DBUILD_API_LAYERS=OFF -DBUILD_WITH_WAYLAND_HEADERS=OFF -DBUILD_WITH_XCB_HEADERS=OFF \
        -DBUILD_WITH_SYSTEM_JSONCPP=OFF "-DCMAKE_INSTALL_PREFIX=$work/openxr" -DCMAKE_INSTALL_LIBDIR=lib
    cmake --build "$work/openxr-build" --parallel "$jobs"
    cmake --install "$work/openxr-build"
fi

deps=()
for name in raylib sdl3 imgui rlimgui nlohmann_json fmt; do
    [[ -d "$src/build/port/_deps/$name-src" ]] && deps+=("-DFETCHCONTENT_SOURCE_DIR_${name^^}=$src/build/port/_deps/$name-src")
done

cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    "-DCMAKE_TOOLCHAIN_FILE=$src/cmake/toolchains/linux-arm64-frame.cmake" \
    -DKAMITE_LTO=OFF -DKAMITE_BUILD_RECOMP=OFF -DKAMITE_RELEASE=ON -DKAMITE_STEAM_SHORTCUT=OFF "${deps[@]}"
cmake --build "$build" --target kamite --parallel "$jobs"

bin="$build/port/bin"
[[ -x "$bin/GHR" ]] || bin="$build/bin"
package="$work/package/$title"
rm -rf -- "$package"
mkdir -p -- "$package/licenses"
# GHR, its one shared library (SDL3) and the two it opens with dlopen, as regular files under the names they are
# loaded by. Debug info goes into $work/debug (for reading crash addresses), not the package.
strip=$(command -v aarch64-linux-gnu-strip || command -v llvm-strip || true)
objcopy=$(command -v aarch64-linux-gnu-objcopy || command -v llvm-objcopy || true)
mkdir -p -- "$work/debug"
for file in GHR libSDL3.so.0 libpcsx2gs.so libshaderc_shared.so.1; do
    cp -L -- "$bin/$file" "$package/$file"
    if [[ -n "$strip" && -n "$objcopy" ]]; then
        "$objcopy" --only-keep-debug "$package/$file" "$work/debug/$file.debug"
        "$strip" --strip-debug "$package/$file"
        "$objcopy" --add-gnu-debuglink="$work/debug/$file.debug" "$package/$file"
    fi
done
mkdir -p -- "$package/lib"
cp -L -- "$openxr_lib" "$package/lib/libopenxr_loader.so.1"
[[ -n "$strip" ]] && "$strip" --strip-debug "$package/lib/libopenxr_loader.so.1"
cp -r -- "$bin/resources" "$package/"
cp -- "$src/tools/steam_frame/LAUNCH-STEAM-FRAME.sh" "$package/"
chmod +x "$package/LAUNCH-STEAM-FRAME.sh" "$package/GHR"
bash -n "$package/LAUNCH-STEAM-FRAME.sh"
cp -- "$src/LICENSE" "$package/licenses/GHR.txt"
cp -- "$src/thirdparty/pcsx2/COPYING.GPLv3" "$package/licenses/PCSX2.txt"
cp -- "$src/thirdparty/pcsx2/3rdparty/vixl/LICENCE" "$package/licenses/vixl.txt"
cp -- "$src/thirdparty/sse2neon/LICENSE" "$package/licenses/sse2neon.txt"
cp -- "$src/thirdparty/openxr/LICENSE" "$package/licenses/OpenXR.txt"

python3 "$src/tools/steam_frame/validate_elf.py" --sysroot "$sysroot" --output "$work/ELF-CHECK.json" \
    "GHR=$package/GHR" "libpcsx2gs.so=$package/libpcsx2gs.so" "libshaderc_shared.so.1=$package/libshaderc_shared.so.1" \
    "libopenxr_loader.so.1=$package/lib/libopenxr_loader.so.1"
python3 "$src/tools/steam_frame/write_metadata.py" --source "$src" --package "$package" \
    --pin "sysroot=$sysroot_sha" --pin "zig=$(zig version)" --pin "openxr-sdk-1.1.63=$openxr_sha"
# The test tools frame.sh's scripted runs use (not part of the package): keyboard (xkey) and controller (vpad) input.
"$src/tools/steam_frame/zig-cc" -O2 -o "$work/xkey" "$src/tools/steam_frame/xkey.c" \
    "-L$sysroot/usr/lib/aarch64-linux-gnu" -lXtst -lX11 -Wl,--allow-shlib-undefined
"$src/tools/steam_frame/zig-cc" -O2 -o "$work/vpad" "$src/tools/steam_frame/vpad.c"
echo "Package: $package"
