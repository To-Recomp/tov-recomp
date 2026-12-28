#!/bin/sh
# Builds glslang (Khronos' GLSL to SPIR-V compiler, BSD-3-Clause and Apache-2.0) as static libraries for the runtime's shader compiler:
# the translated Xenos shaders are compiled in the process, no glslangValidator is needed to run the game. The sources are downloaded
# to a scratch directory and never enter this repository. Usage: tools/build_glslang.sh <prefix>   then   cmake ... -DTOV_GLSLANG=<prefix>
# TOV_TOOLCHAIN=<cmake toolchain file> cross-builds (tools/build_windows.sh).
set -e
PREFIX=${1:?usage: build_glslang.sh <prefix>}
VERSION=15.4.0
WORK=${TMPDIR:-/var/tmp}/tov-glslang-src
mkdir -p "$WORK"
cd "$WORK"
[ -d glslang ] || git clone --quiet --depth 1 --branch "$VERSION" https://github.com/KhronosGroup/glslang.git
BUILD=build${TOV_TOOLCHAIN:+-cross}
cmake -S glslang -B "$BUILD" -G Ninja ${TOV_TOOLCHAIN:+-DCMAKE_TOOLCHAIN_FILE="$TOV_TOOLCHAIN"} -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_SHARED_LIBS=OFF -DENABLE_OPT=OFF -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF -DBUILD_EXTERNAL=OFF -DENABLE_HLSL=OFF
nice -n 19 ionice -c3 cmake --build "$BUILD" -j3
cmake --install "$BUILD"
