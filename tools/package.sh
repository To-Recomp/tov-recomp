#!/bin/sh
# Builds the release archive of one OS from the output of tools/build_toolkit.sh: the toolkit, the prepare and start
# programs, Zig and Python. NEVER game data or generated code.
#
#   tools/package.sh <linux|windows> <version> <toolkit dir> <out dir>
#
# Output: <out>/tov-recomp-<version>-<os>-x86_64.(tar.gz|zip). Downloads (Zig, Python; pinned and SHA-256 checked) are kept
# in TOV_DL (default /var/tmp/tov-toolkit/dl).
set -e
OS=${1:?usage: package.sh <linux|windows> <version> <toolkit> <out>}
VERSION=${2:?missing version}
TOOLKIT=$(realpath "${3:?missing toolkit dir}")
OUT=$(realpath -m "${4:?missing out dir}")
HERE=$(cd "$(dirname "$0")/.." && pwd)
DL=${TOV_DL:-/var/tmp/tov-toolkit/dl}
case "$OS" in linux|windows) ;; *) echo "linux or windows" >&2; exit 2 ;; esac
NAME="tov-recomp-$VERSION-$OS-x86_64"
STAGE=$(mktemp -d "${TMPDIR:-/var/tmp}/tov-package.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
ROOT="$STAGE/$NAME"
mkdir -p "$ROOT/tools" "$ROOT/config" "$ROOT/runtime/ppc_config" "$OUT" "$DL"

cp "$HERE/LICENSE" "$HERE/dumps.toml" "$HERE/packaging/README.txt" "$HERE/packaging/THIRD-PARTY-NOTICES.txt" \
    "$HERE/packaging/recomplauncher.json" "$ROOT/"
printf '%s\n' "$VERSION" > "$ROOT/VERSION"
for t in prepare gen_import_stubs input_check xenon_prepare xenon_bounds xenon_switches xiso; do cp "$HERE/tools/$t.py" "$ROOT/tools/"; done
cp "$HERE/config/x360-jp.toml" "$ROOT/config/"
cp -r "$HERE/runtime/ppc_config/x360-jp" "$ROOT/runtime/ppc_config/"
cp -r "$TOOLKIT" "$ROOT/toolkit"
# The in-game menu reads the manifest beside the game: prepare copies toolkit/runtime next to it.
cp "$HERE/packaging/recomplauncher.json" "$ROOT/toolkit/runtime/"

ZIG=$(TMPDIR="$DL" "$HERE/tools/fetch_zig.sh" "$DL/zig-$OS" "x86_64-$OS")
cp -r "$(dirname "$ZIG")" "$ROOT/zig"
rm -rf "$ROOT/zig/doc"

sha=$(awk -v o="$OS" '$1==o{print $2}' "$HERE/packaging/python.pin")
url=$(awk -v o="$OS" '$1==o{print $3}' "$HERE/packaging/python.pin")
py="$DL/$(basename "$url")"
[ -f "$py" ] || curl -fsSL --retry 3 -o "$py" "$url"
echo "$sha  $py" | sha256sum -c - >&2
if [ "$OS" = windows ]; then
    mkdir "$ROOT/python"
    unzip -q "$py" -d "$ROOT/python"
    cp "$HERE/packaging/tov-prepare.cmd" "$HERE/packaging/tov-start.cmd" "$ROOT/"
else
    tar -C "$ROOT" -xzf "$py"  # its top folder is python/
    rm -rf "$ROOT/python/include" "$ROOT/python/share" "$ROOT/python/lib/pkgconfig"
    rm -f "$ROOT"/python/lib/libpython*.so
    cp "$HERE/packaging/tov-prepare" "$HERE/packaging/tov-start" "$ROOT/"
fi

# Nothing derived from a game may be in the archive.
if find "$ROOT/toolkit" "$ROOT/tools" "$ROOT/config" "$ROOT/runtime" -type f | grep -Ei '\.(iso|xex|pe|svo|dat)$|ppc_recomp\.|ppc_func_mapping|kernel_stubs\.cpp|/saves?/'; then
    echo "package.sh: game-derived file names in the archive (listed above)" >&2
    exit 1
fi

if [ "$OS" = windows ]; then
    rm -f "$OUT/$NAME.zip"
    (cd "$STAGE" && zip -q -r "$OUT/$NAME.zip" "$NAME")
else
    # The launcher refuses an archive with any link: store every link as a copy of its target.
    tar --dereference --hard-dereference --sort=name --owner=0 --group=0 --numeric-owner -C "$STAGE" -czf "$OUT/$NAME.tar.gz" "$NAME"
fi
echo "packaged: $OUT/$NAME"
