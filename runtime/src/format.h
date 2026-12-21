// printf-style formatting of guest arguments. GPL v3, see ../../LICENSE.
#pragma once
#include <string>
#include "guest.h"

namespace tov {

// Where a formatted call reads its variadic arguments from.
struct VarArgs {
    // register-passed call: integers continue in r<first_gpr>..r10 then on the stack, doubles in f1..f13
    PPCContext* ctx = nullptr;
    int next_gpr = 0, next_fpr = 1;
    uint32_t stack = 0;  // guest address of the next stack argument slot
    // va_list: guest pointer to 8-byte argument slots
    uint32_t va_list = 0;

    uint64_t NextInt64();
    uint32_t NextInt32() { return uint32_t(NextInt64()); }
    double NextDouble();
};

VarArgs FromRegisters(PPCContext& ctx, int first_gpr);
VarArgs FromVaList(uint32_t va_list);

// Formats guest format string `fmt` (a NUL-terminated byte string in guest memory).
std::string Format(uint32_t fmt, VarArgs& args);

// Guest byte string helpers.
std::string GuestString(uint32_t addr, size_t max = 4096);

}  // namespace tov
