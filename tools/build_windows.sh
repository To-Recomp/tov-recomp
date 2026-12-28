#!/bin/sh
# Cross-builds the Windows runtime (tov.exe + SDL3.dll) on Linux with the Zig release pinned in tools/zig.pin: no Visual
# Studio, no MinGW compiler. The result holds the recompiled game code: it is for the owner's machines only.
#
#   tools/build_windows.sh <ppc dir> <kernel_stubs.cpp> <simde dir> [work dir, default /var/tmp/tov-win]
#
# Needs a mingw-w64 SDL3 (TOV_SDL3, default the sysroot of the mingw64-SDL3 package, or the x86_64-w64-mingw32 folder of
# SDL's mingw development archive), the host's Vulkan headers (VULKAN_HEADERS, default /usr/include), cmake and ninja.
# glslang and ffmpeg are cross-built once into the work directory. Output: <work>/pack/.
set -e
PPC=$(realpath "${1:?usage: build_windows.sh <ppc dir> <kernel_stubs.cpp> <simde dir> [work dir]}")
STUBS=$(realpath "${2:?missing kernel_stubs.cpp}")
SIMDE=$(realpath "${3:?missing simde dir}")
WORK=$(realpath -m "${4:-/var/tmp/tov-win}")
HERE=$(cd "$(dirname "$0")/.." && pwd)
SDL3=${TOV_SDL3:-/usr/x86_64-w64-mingw32/sys-root/mingw}
VKH=${VULKAN_HEADERS:-/usr/include}
[ -f "$SDL3/lib/libSDL3.dll.a" ] || { echo "no mingw SDL3 in $SDL3 (set TOV_SDL3)" >&2; exit 1; }

ZIG=$("$HERE/tools/fetch_zig.sh" "$WORK/zig")
export TOV_ZIG_DIR="$WORK/bin" ZIG_GLOBAL_CACHE_DIR="$WORK/zig-cache" ZIG_LOCAL_CACHE_DIR="$WORK/zig-cache"
mkdir -p "$TOV_ZIG_DIR" "$WORK/deps/include" "$WORK/deps/lib" "$WORK/deps/sdl3/include" "$WORK/deps/sdl3/lib" "$WORK/pack"
# ffmpeg's configure links mingw programs with --pic-executable, which Zig's linker rejects (Windows images are
# position independent anyway): the wrappers drop it.
for t in cc c++; do
    cat > "$TOV_ZIG_DIR/zig-$t" <<EOT
#!/bin/bash
args=()
for a in "\$@"; do case "\$a" in *--pic-executable*) ;; *) args+=("\$a") ;; esac; done
exec "$ZIG" $t -target x86_64-windows-gnu "\${args[@]}"
EOT
done
for t in ar ranlib; do printf '#!/bin/sh\nexec "%s" %s "$@"\n' "$ZIG" "$t" > "$TOV_ZIG_DIR/zig-$t"; done
chmod +x "$TOV_ZIG_DIR"/*

# Only SDL3's and Vulkan's own headers: the host's /usr/include must not reach the cross compiler.
cp -r "$SDL3/include/SDL3" "$WORK/deps/sdl3/include/"
cp "$SDL3/lib/libSDL3.dll.a" "$WORK/deps/sdl3/lib/"
cp -r "$VKH/vulkan" "$VKH/vk_video" "$WORK/deps/include/"
# Import library of vulkan-1.dll (installed with the GPU driver) from the prototypes of the header.
{ echo "LIBRARY vulkan-1.dll"; echo EXPORTS; grep -oE "VKAPI_CALL vk[A-Za-z0-9]+" "$VKH/vulkan/vulkan_core.h" | awk '{print $2}' | sort -u; } > "$WORK/deps/lib/vulkan-1.def"
"$ZIG" dlltool -m i386:x86-64 -d "$WORK/deps/lib/vulkan-1.def" -l "$WORK/deps/lib/vulkan-1.lib"

[ -f "$WORK/glslang/lib/libglslang.a" ] || TMPDIR="$WORK" TOV_TOOLCHAIN="$HERE/tools/windows_toolchain.cmake" "$HERE/tools/build_glslang.sh" "$WORK/glslang"
[ -f "$WORK/ffmpeg/lib/libavcodec.a" ] || TMPDIR="$WORK" "$HERE/tools/build_ffmpeg.sh" "$WORK/ffmpeg"

cmake -S "$HERE/runtime" -B "$WORK/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$HERE/tools/windows_toolchain.cmake" \
    -DTOV_PPC_DIR="$PPC" -DTOV_STUBS_FILE="$STUBS" -DTOV_SIMDE_DIR="$SIMDE" -DTOV_SDL3="$WORK/deps/sdl3" \
    -DTOV_GLSLANG="$WORK/glslang" -DTOV_FFMPEG="$WORK/ffmpeg" \
    -DCMAKE_DISABLE_FIND_PACKAGE_nlohmann_json=ON \
    -DVulkan_INCLUDE_DIR="$WORK/deps/include" -DVulkan_LIBRARY="$WORK/deps/lib/vulkan-1.lib"
nice -n 19 ionice -c3 cmake --build "$WORK/build" -j3
cp "$WORK/build/tov.exe" "$SDL3/bin/SDL3.dll" "$WORK/pack/"
[ ! -f "$WORK/build/recomplauncher.json" ] || cp "$WORK/build/recomplauncher.json" "$WORK/pack/"  # the in-game menu
echo "[win] wrote $WORK/pack/tov.exe"
