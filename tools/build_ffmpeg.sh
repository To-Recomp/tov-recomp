#!/bin/sh
# Builds a minimal static ffmpeg (libavcodec with the xma1/xma2/wmapro decoders, libavutil) for the runtime's XMA support.
# Distribution ffmpeg builds omit these decoders. The sources are downloaded to a scratch directory and never enter this
# repository; ffmpeg is LGPL 2.1+. Usage: tools/build_ffmpeg.sh <prefix>   then   cmake ... -DTOV_FFMPEG=<prefix>
set -e
PREFIX=${1:?usage: build_ffmpeg.sh <prefix>}
VERSION=8.0
WORK=${TMPDIR:-/var/tmp}/tov-ffmpeg-src
mkdir -p "$WORK"
cd "$WORK"
[ -f ffmpeg-$VERSION.tar.xz ] || curl -fsSLO https://ffmpeg.org/releases/ffmpeg-$VERSION.tar.xz
[ -d ffmpeg-$VERSION ] || tar xf ffmpeg-$VERSION.tar.xz
cd ffmpeg-$VERSION
nice -n 19 ./configure --prefix="$PREFIX" --disable-all --disable-autodetect --disable-programs --disable-doc --disable-debug \
    --enable-avcodec --enable-avutil --enable-decoder=xma1,xma2,wmapro --enable-static --disable-shared --disable-x86asm --enable-pic
nice -n 19 make -j"$(nproc)"
make install
