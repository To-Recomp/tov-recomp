#!/bin/sh
# Downloads and unpacks the Zig release pinned in tools/zig.pin (MIT licence), checking its SHA-256. Zig is a self-contained
# clang with the mingw-w64 headers and libraries: the Windows cross-build needs no system toolchain.
# Usage: tools/fetch_zig.sh <dir>   (prints the path of the zig executable)
set -e
OUT=${1:?usage: fetch_zig.sh <dir>}
PIN="$(dirname "$0")/zig.pin"
VERSION=$(awk '$1=="version"{print $2}' "$PIN")
SHA=$(awk '$1=="x86_64-linux"{print $2}' "$PIN")
URL=$(awk '$1=="x86_64-linux"{print $4}' "$PIN")
DIR="$OUT/zig-x86_64-linux-$VERSION"
if [ ! -x "$DIR/zig" ]; then
    mkdir -p "$OUT"
    curl -fsSL --retry 2 -o "$OUT/zig.tar.xz" "$URL"
    echo "$SHA  $OUT/zig.tar.xz" | sha256sum -c - >&2
    tar -C "$OUT" -xJf "$OUT/zig.tar.xz"
    rm "$OUT/zig.tar.xz"
fi
echo "$DIR/zig"
