// Minimal stand-in for fmt::format on top of std::format (the vendored Xenia sources use runtime format strings).
#pragma once
#include <format>
#include <string>
namespace fmt {
template <typename... Args>
std::string format(std::string_view f, const Args&... args) {
    return std::vformat(f, std::make_format_args(args...));
}
}  // namespace fmt
