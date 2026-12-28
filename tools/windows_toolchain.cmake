# CMake toolchain: x86_64 Windows from Linux with Zig's clang. TOV_ZIG_DIR (environment) holds the wrapper scripts
# zig-cc / zig-c++ / zig-ar / zig-ranlib that tools/build_windows.sh writes.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)
set(CMAKE_C_COMPILER $ENV{TOV_ZIG_DIR}/zig-cc)
set(CMAKE_CXX_COMPILER $ENV{TOV_ZIG_DIR}/zig-c++)
set(CMAKE_AR $ENV{TOV_ZIG_DIR}/zig-ar CACHE FILEPATH "")
set(CMAKE_RANLIB $ENV{TOV_ZIG_DIR}/zig-ranlib CACHE FILEPATH "")
set(CMAKE_RC_COMPILER_WORKS TRUE)
