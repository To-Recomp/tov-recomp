#pragma once
#include <cstdio>
#include <filesystem>
namespace xe::filesystem {
// path::c_str() is wide on Windows.
inline FILE* OpenFile(const std::filesystem::path& path, const char* mode) { return fopen(path.string().c_str(), mode); }
}  // namespace xe::filesystem
