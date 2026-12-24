#pragma once
#include <cstdio>
#include <filesystem>
namespace xe::filesystem {
inline FILE* OpenFile(const std::filesystem::path& path, const char* mode) { return fopen(path.c_str(), mode); }
}  // namespace xe::filesystem
