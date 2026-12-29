#!/bin/sh
# Builds a minimal static ffmpeg (libavcodec with the xma1/xma2/wmapro decoders, libavutil) for the runtime's XMA support.
# Distribution ffmpeg builds omit these decoders. The sources are downloaded to a scratch directory and never enter this
# repository; ffmpeg is LGPL 2.1+. Usage: tools/build_ffmpeg.sh <prefix>   then   cmake ... -DTOV_FFMPEG=<prefix>
# TOV_ZIG_DIR=<dir with the zig-cc wrappers> builds with Zig for TOV_TARGET_OS (tools/build_toolkit.sh).
set -e
PREFIX=${1:?usage: build_ffmpeg.sh <prefix>}
VERSION=8.0
WORK=${TMPDIR:-/var/tmp}/tov-ffmpeg-src
mkdir -p "$WORK"
cd "$WORK"
[ -f ffmpeg-$VERSION.tar.xz ] || curl -fsSLO https://ffmpeg.org/releases/ffmpeg-$VERSION.tar.xz
[ -d ffmpeg-$VERSION ] || tar xf ffmpeg-$VERSION.tar.xz
cd ffmpeg-$VERSION
if [ -n "$TOV_ZIG_DIR" ]; then
    OS=${TOV_TARGET_OS:-linux}
    set -- --enable-cross-compile --arch=x86_64 --cc="$TOV_ZIG_DIR/zig-cc" --ar="$TOV_ZIG_DIR/zig-ar" \
        --ranlib="$TOV_ZIG_DIR/zig-ranlib" --nm=llvm-nm --strip=true
    if [ "$OS" = windows ]; then
        set -- "$@" --target-os=mingw32 --disable-pthreads --enable-w32threads
    else
        set -- "$@" --target-os=linux --enable-pic
    fi
    # configure works in the source tree: one tree per target.
    mkdir -p ../$OS
    cd ../$OS
    [ -d ffmpeg-$VERSION ] || tar xf "$WORK/ffmpeg-$VERSION.tar.xz"
    cd ffmpeg-$VERSION
else
    set -- --enable-pic
fi
nice -n 19 ./configure "$@" --prefix="$PREFIX" --disable-all --disable-autodetect --disable-programs --disable-doc --disable-debug \
    --enable-avcodec --enable-avutil --enable-decoder=xma1,xma2,wmapro --enable-static --disable-shared --disable-x86asm
# Zig's glibc stubs make configure believe in sysctl(), which Linux's glibc dropped with sys/sysctl.h.
[ "$TOV_TARGET_OS" != linux ] || sed -i 's/#define HAVE_SYSCTL 1/#define HAVE_SYSCTL 0/' config.h
nice -n 19 make -j"$(nproc)"
make install
