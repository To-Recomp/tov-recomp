// Replacement for xenia/base/string_buffer.h backed by std::string.
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include "third_party/fmt/include/fmt/format.h"
namespace xe {
class StringBuffer {
 public:
  explicit StringBuffer(size_t = 0) {}
  char* buffer() { return s_.data(); }
  size_t length() const { return s_.size(); }
  void Reset() { s_.clear(); }
  void Append(char c) { s_.push_back(c); }
  void Append(char c, size_t count) { s_.append(count, c); }
  void Append(const char* v) { s_.append(v); }
  void Append(const std::string_view v) { s_.append(v); }
  template <typename... Args>
  void AppendFormat(const char* f, const Args&... args) { s_.append(fmt::format(f, args...)); }
  void AppendVarargs(const char* f, va_list args) {
    va_list c; va_copy(c, args);
    int n = vsnprintf(nullptr, 0, f, c); va_end(c);
    if (n > 0) { std::string t(n + 1, 0); vsnprintf(t.data(), t.size(), f, args); t.resize(n); s_ += t; }
  }
  void AppendBytes(const uint8_t* b, size_t n) { s_.append(reinterpret_cast<const char*>(b), n); }
  std::string to_string() { return s_; }
  std::string_view to_string_view() const { return s_; }
 private:
  std::string s_;
};
}  // namespace xe
