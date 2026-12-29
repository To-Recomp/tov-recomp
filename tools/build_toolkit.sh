#!/bin/sh
# Builds, on Linux, what a release archive carries so that a player's machine only has to translate and compile their own
# default.pe (tools/prepare.py): the host runtime as a static library, every library it links, the headers the generated
# code includes, and XenonAnalyse/XenonRecomp. Nothing of a game goes in. Zig (tools/zig.pin) builds all of it for Linux
# (glibc 2.35) or Windows.
#
#   tools/build_toolkit.sh <linux|windows> <out dir> [work dir, default /var/tmp/tov-toolkit]
#
# Needs cmake, ninja, curl, the Vulkan headers (VULKAN_HEADERS, default /usr/include), To-Recomp/overlay (TOV_OVERLAY_DIR,
# default ../overlay). SDL3: TOV_SDL3 = a prefix holding include/SDL3 and lib/libSDL3.so(.0) or lib/libSDL3.dll.a plus
# bin/SDL3.dll; without it the pinned release (tools/sdl3.pin) is downloaded, and built with the system compiler on Linux.
set -e
OS=${1:?usage: build_toolkit.sh <linux|windows> <out dir> [work dir]}
case "$OS" in linux) TARGET=x86_64-linux-gnu.2.35 ;; windows) TARGET=x86_64-windows-gnu ;; *) echo "linux or windows" >&2; exit 2 ;; esac
OUT=$(realpath -m "${2:?missing out dir}")
WORK=$(realpath -m "${3:-/var/tmp/tov-toolkit}")
HERE=$(cd "$(dirname "$0")/.." && pwd)
OVERLAY=$(realpath "${TOV_OVERLAY_DIR:-$HERE/../overlay}")
VKH=${VULKAN_HEADERS:-/usr/include}
JOBS=${TOV_JOBS:-3}
W="$WORK/$OS"
mkdir -p "$W/bin" "$W/deps/include" "$W/deps/lib" "$W/deps/sdl3" "$WORK/dl"

ZIG=$("$HERE/tools/fetch_zig.sh" "$WORK/zig")
export TOV_ZIG_DIR="$W/bin" TOV_TARGET_OS="$OS" ZIG_GLOBAL_CACHE_DIR="$WORK/zig-cache" ZIG_LOCAL_CACHE_DIR="$WORK/zig-cache"
# ffmpeg's configure links mingw programs with --pic-executable, which Zig's linker rejects: the wrappers drop it.
for t in cc c++; do
    cat > "$TOV_ZIG_DIR/zig-$t" <<EOT
#!/bin/bash
args=()
for a in "\$@"; do case "\$a" in *--pic-executable*) ;; *) args+=("\$a") ;; esac; done
exec "$ZIG" $t -target $TARGET "\${args[@]}"
EOT
done
for t in ar ranlib; do printf '#!/bin/sh\nexec "%s" %s "$@"\n' "$ZIG" "$t" > "$TOV_ZIG_DIR/zig-$t"; done
chmod +x "$TOV_ZIG_DIR"/*
TOOLCHAIN="$HERE/tools/zig_toolchain.cmake"

fetch() { # <pin name>: prints the path of the verified download
    sha=$(awk -v n="$1" '$1==n{print $2}' "$HERE/tools/sdl3.pin"); url=$(awk -v n="$1" '$1==n{print $3}' "$HERE/tools/sdl3.pin")
    f="$WORK/dl/$(basename "$url")"
    [ -f "$f" ] || curl -fsSL --retry 3 -o "$f" "$url"
    echo "$sha  $f" | sha256sum -c - >&2
    echo "$f"
}

# Only SDL3's and Vulkan's own headers: the host's /usr/include must not reach Zig.
SDLV=$(awk '$1=="version"{print $2}' "$HERE/tools/sdl3.pin")
SDL=${TOV_SDL3:-}
if [ -z "$SDL" ] && [ "$OS" = windows ]; then
    tar -C "$W" -xzf "$(fetch mingw)"
    SDL="$W/SDL3-$SDLV/x86_64-w64-mingw32"
elif [ -z "$SDL" ]; then
    SDL="$W/sdl3-system"
    if [ ! -f "$SDL/lib/libSDL3.so.0" ]; then
        tar -C "$W" -xzf "$(fetch source)"
        cmake -S "$W/SDL3-$SDLV" -B "$W/sdl3-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$SDL" -DCMAKE_INSTALL_LIBDIR=lib \
            -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TESTS=OFF
        cmake --build "$W/sdl3-build" -j"$JOBS"
        cmake --install "$W/sdl3-build"
    fi
fi
mkdir -p "$W/deps/sdl3/include" "$W/deps/sdl3/lib"
cp -r "$SDL/include/SDL3" "$W/deps/sdl3/include/"
cp -r "$VKH/vulkan" "$VKH/vk_video" "$W/deps/include/"
# An import library for the Vulkan loader the GPU driver installs, from the prototypes of the header.
FUNCS=$(grep -oE "VKAPI_CALL vk[A-Za-z0-9]+" "$VKH/vulkan/vulkan_core.h" | awk '{print $2}' | sort -u)
if [ "$OS" = windows ]; then
    cp "$SDL/lib/libSDL3.dll.a" "$W/deps/sdl3/lib/"
    { echo "LIBRARY vulkan-1.dll"; echo EXPORTS; echo "$FUNCS"; } > "$W/deps/lib/vulkan-1.def"
    "$ZIG" dlltool -m i386:x86-64 -d "$W/deps/lib/vulkan-1.def" -l "$W/deps/lib/vulkan-1.lib"
    VKLIB="$W/deps/lib/vulkan-1.lib"
else
    cp -L "$SDL/lib/libSDL3.so.0" "$W/deps/sdl3/lib/libSDL3.so.0"
    cp -L "$SDL/lib/libSDL3.so.0" "$W/deps/sdl3/lib/libSDL3.so"
    for f in $FUNCS; do echo "void $f(void) {}"; done > "$W/deps/lib/vulkan_stub.c"
    "$TOV_ZIG_DIR/zig-cc" -shared -fPIC -Wl,-soname,libvulkan.so.1 -o "$W/deps/lib/libvulkan.so" "$W/deps/lib/vulkan_stub.c"
    VKLIB="$W/deps/lib/libvulkan.so"
fi

[ -f "$W/glslang/lib/libglslang.a" ] || TMPDIR="$W" TOV_TOOLCHAIN="$TOOLCHAIN" "$HERE/tools/build_glslang.sh" "$W/glslang"
[ -f "$W/ffmpeg/lib/libavcodec.a" ] || TMPDIR="$WORK/dl" "$HERE/tools/build_ffmpeg.sh" "$W/ffmpeg"

# The recompiler (and its dependencies, fetched by its CMake: simde's headers come from there too).
cmake -S "$HERE/xenon" -B "$W/xenon" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN"
nice -n 19 cmake --build "$W/xenon" -j"$JOBS" --target XenonAnalyse XenonRecomp
SIMDE="$W/xenon/_deps/simde-src/simde"  # the directory holding x86/sse.h

mkdir -p "$W/ppc"
cp "$HERE/runtime/ppc_config/x360-jp/ppc_config.h" "$HERE/xenon/XenonUtils/ppc_context.h" "$W/ppc/"
cmake -S "$HERE/runtime" -B "$W/host" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DTOV_HOST_ONLY=ON \
    -DTOV_PPC_DIR="$W/ppc" -DTOV_SIMDE_DIR="$SIMDE" -DTOV_SDL3="$W/deps/sdl3" -DTOV_OVERLAY_DIR="$OVERLAY" \
    -DTOV_GLSLANG="$W/glslang" -DTOV_FFMPEG="$W/ffmpeg" -DCMAKE_DISABLE_FIND_PACKAGE_nlohmann_json=ON \
    -DVulkan_INCLUDE_DIR="$W/deps/include" -DVulkan_LIBRARY="$VKLIB"
nice -n 19 cmake --build "$W/host" -j"$JOBS"

rm -rf "$OUT"
mkdir -p "$OUT/lib" "$OUT/include" "$OUT/runtime" "$OUT/bin"
find "$W/host" "$W/glslang/lib" "$W/ffmpeg/lib" -name '*.a' -exec cp {} "$OUT/lib/" \;
EXE=""; [ "$OS" != windows ] || EXE=.exe
cp "$W/xenon/XenonAnalyse/XenonAnalyse$EXE" "$W/xenon/XenonRecomp/XenonRecomp$EXE" "$OUT/bin/"
cp "$HERE"/runtime/src/*.h "$HERE/xenon/XenonUtils/ppc_context.h" "$OUT/include/"
cp -r "$SIMDE" "$OUT/include/simde"
cp "$HERE/packaging/recomplauncher.json" "$OUT/runtime/"
if [ "$OS" = windows ]; then
    cp "$VKLIB" "$OUT/lib/"
    cp "$W/deps/sdl3/lib/libSDL3.dll.a" "$OUT/lib/"
    cp "$SDL/bin/SDL3.dll" "$OUT/runtime/"
    SYS='"-lwinmm", "-limm32", "-lbcrypt"'
else
    cp "$VKLIB" "$W/deps/sdl3/lib/libSDL3.so" "$OUT/lib/"
    cp "$W/deps/sdl3/lib/libSDL3.so.0" "$OUT/runtime/"
    SYS='"-Wl,--allow-shlib-undefined", "-Wl,-rpath,$ORIGIN", "-lpthread", "-ldl", "-lm"'
fi
libs=""
for f in "$OUT"/lib/*; do n=$(basename "$f"); [ "$n" = libtovhost.a ] || libs="$libs, \"$n\""; done
printf '{"target": "%s", "host": "libtovhost.a", "libs": [%s], "system": [%s]}\n' "$TARGET" "${libs#, }" "$SYS" > "$OUT/link.json"
echo "[toolkit] wrote $OUT"
