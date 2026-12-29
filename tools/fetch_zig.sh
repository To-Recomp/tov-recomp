#!/bin/sh
# Downloads and unpacks the Zig release pinned in tools/zig.pin (MIT licence), checking its SHA-256. Zig is a self-contained
# clang with the glibc and mingw-w64 headers and libraries: neither the build nor the player needs a system toolchain.
# Usage: tools/fetch_zig.sh <dir> [x86_64-linux|x86_64-windows]   (prints the unpacked directory's zig executable)
set -e
OUT=${1:?usage: fetch_zig.sh <dir> [host]}
HOST=${2:-x86_64-linux}
PIN="$(dirname "$0")/zig.pin"
VERSION=$(awk '$1=="version"{print $2}' "$PIN")
SHA=$(awk -v h="$HOST" '$1==h{print $2}' "$PIN")
URL=$(awk -v h="$HOST" '$1==h{print $4}' "$PIN")
DIR="$OUT/zig-$HOST-$VERSION"
EXE=zig; [ "$HOST" != x86_64-windows ] || EXE=zig.exe
if [ ! -f "$DIR/$EXE" ]; then
    mkdir -p "$OUT"
    ARCHIVE="$OUT/$(basename "$URL")"
    curl -fsSL --retry 3 -o "$ARCHIVE" "$URL"
    echo "$SHA  $ARCHIVE" | sha256sum -c - >&2
    case "$ARCHIVE" in *.zip) unzip -q -o "$ARCHIVE" -d "$OUT" ;; *) tar -C "$OUT" -xJf "$ARCHIVE" ;; esac
    rm "$ARCHIVE"
fi
echo "$DIR/$EXE"
