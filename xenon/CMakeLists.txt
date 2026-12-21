cmake_minimum_required(VERSION 3.20)
project(xenon LANGUAGES C CXX)

# Fork of hedge-dev/XenonRecomp (MIT, ./LICENSE-XenonRecomp.md) that reads a plain PE basefile and contains no
# decryption or decompression code. Dependencies are fetched at configure time from their upstream repositories.

set(CMAKE_CXX_STANDARD 17)
set(BUILD_SHARED_LIBS OFF)

include(FetchContent)
FetchContent_Declare(fmt GIT_REPOSITORY https://github.com/fmtlib/fmt.git GIT_TAG 11.0.2)
FetchContent_Declare(tomlplusplus GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git GIT_TAG v3.4.0)
FetchContent_Declare(xxHash GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git GIT_TAG v0.8.3 SOURCE_SUBDIR cmake_unofficial)
FetchContent_Declare(simde GIT_REPOSITORY https://github.com/simd-everywhere/simde.git GIT_TAG v0.8.2)
FetchContent_MakeAvailable(fmt tomlplusplus xxHash)
FetchContent_GetProperties(simde)
if(NOT simde_POPULATED)
    FetchContent_Populate(simde)
endif()
add_library(simde INTERFACE)
target_include_directories(simde INTERFACE ${simde_SOURCE_DIR}/simde)

add_subdirectory(thirdparty/disasm)
add_subdirectory(XenonUtils)
add_subdirectory(XenonAnalyse)
add_subdirectory(XenonRecomp)
