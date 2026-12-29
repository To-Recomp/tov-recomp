# CMake toolchain: Zig's clang, for x86_64 Linux (glibc 2.35) or Windows, from Linux. tools/build_toolkit.sh writes the
# wrapper scripts zig-cc / zig-c++ / zig-ar / zig-ranlib and sets TOV_ZIG_DIR (their folder) and TOV_TARGET_OS in the
# environment.
if("$ENV{TOV_TARGET_OS}" STREQUAL "windows")
    set(CMAKE_SYSTEM_NAME Windows)
    set(CMAKE_RC_COMPILER_WORKS TRUE)
else()
    set(CMAKE_SYSTEM_NAME Linux)
endif()
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(TOV_ZIG TRUE)
set(CMAKE_C_COMPILER $ENV{TOV_ZIG_DIR}/zig-cc)
set(CMAKE_CXX_COMPILER $ENV{TOV_ZIG_DIR}/zig-c++)
set(CMAKE_AR $ENV{TOV_ZIG_DIR}/zig-ar CACHE FILEPATH "")
set(CMAKE_RANLIB $ENV{TOV_ZIG_DIR}/zig-ranlib CACHE FILEPATH "")
