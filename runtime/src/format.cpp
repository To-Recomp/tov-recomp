#include "format.h"

#include <cstring>
#include <cwchar>

namespace tov {

std::string GuestString(uint32_t addr, size_t max) {
    std::string s;
    if (!addr) return "(null)";
    for (size_t i = 0; i < max && Ptr<char>(addr)[i]; ++i) s += Ptr<char>(addr)[i];
    return s;
}

static std::string GuestWide(uint32_t addr) {
    std::string s;
    if (!addr) return "(null)";
    for (size_t i = 0; i < 4096; ++i) {
        const uint16_t c = Be16(Ptr<uint16_t>(addr)[i]);
        if (!c) break;
        s += c < 0x80 ? char(c) : '?';
    }
    return s;
}

VarArgs FromRegisters(PPCContext& ctx, int first_gpr) {
    VarArgs a;
    a.ctx = &ctx;
    a.next_gpr = first_gpr;
    a.stack = ctx.r1.u32 + 0x54;
    return a;
}

VarArgs FromVaList(uint32_t va_list) {
    VarArgs a;
    a.va_list = va_list;
    return a;
}

uint64_t VarArgs::NextInt64() {
    if (va_list) {
        const uint64_t v = Load64(va_list);
        va_list += 8;
        return v;
    }
    PPCRegister* gpr[] = {&ctx->r3, &ctx->r4, &ctx->r5, &ctx->r6, &ctx->r7, &ctx->r8, &ctx->r9, &ctx->r10};
    if (next_gpr < 8) return gpr[next_gpr++]->u64;
    const uint64_t v = Load64(stack);
    stack += 8;
    return v;
}

double VarArgs::NextDouble() {
    if (va_list) {
        const uint64_t bits = Load64(va_list);
        va_list += 8;
        double d;
        memcpy(&d, &bits, 8);
        return d;
    }
    PPCRegister* fpr[] = {nullptr, &ctx->f1, &ctx->f2, &ctx->f3, &ctx->f4, &ctx->f5, &ctx->f6, &ctx->f7, &ctx->f8, &ctx->f9, &ctx->f10, &ctx->f11, &ctx->f12, &ctx->f13};
    if (next_fpr <= 13) return fpr[next_fpr++]->f64;
    const uint64_t bits = Load64(stack);
    stack += 8;
    double d;
    memcpy(&d, &bits, 8);
    return d;
}

std::string Format(uint32_t fmt, VarArgs& args) {
    std::string out;
    const std::string f = GuestString(fmt);
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') { out += f[i]; continue; }
        if (++i >= f.size()) break;
        if (f[i] == '%') { out += '%'; continue; }
        std::string spec = "%";
        while (i < f.size() && strchr("-+ #0", f[i])) spec += f[i++];
        if (i < f.size() && f[i] == '*') { spec += std::to_string(int32_t(args.NextInt32())); ++i; }
        while (i < f.size() && isdigit((unsigned char)f[i])) spec += f[i++];
        if (i < f.size() && f[i] == '.') {
            spec += f[i++];
            if (i < f.size() && f[i] == '*') { spec += std::to_string(int32_t(args.NextInt32())); ++i; }
            while (i < f.size() && isdigit((unsigned char)f[i])) spec += f[i++];
        }
        bool wide64 = false, wide_str = false;
        while (i < f.size() && strchr("hlLqIjzt0123456789", f[i])) {
            if (f[i] == 'I' && f.compare(i, 3, "I64") == 0) { wide64 = true; i += 2; }
            else if (f[i] == 'l' && i + 1 < f.size() && f[i + 1] == 'l') { wide64 = true; ++i; }
            else if (f[i] == 'l' && i + 1 < f.size() && f[i + 1] == 's') wide_str = true;
            ++i;
        }
        if (i >= f.size()) break;
        char buf[512];
        const char c = f[i];
        switch (c) {
            case 'd': case 'i':
                spec += wide64 ? "lld" : "d";
                snprintf(buf, sizeof buf, spec.c_str(), wide64 ? (long long)args.NextInt64() : (int)args.NextInt32());
                break;
            case 'u': case 'x': case 'X': case 'o':
                spec += wide64 ? std::string("ll") + c : std::string(1, c);
                if (wide64) snprintf(buf, sizeof buf, spec.c_str(), (unsigned long long)args.NextInt64());
                else snprintf(buf, sizeof buf, spec.c_str(), (unsigned)args.NextInt32());
                break;
            case 'p':
                snprintf(buf, sizeof buf, "%08x", args.NextInt32());
                break;
            case 'c':
                snprintf(buf, sizeof buf, "%c", (int)args.NextInt32());
                break;
            case 's': case 'S': {
                const uint32_t p = args.NextInt32();
                const std::string s = (c == 'S' || wide_str) ? GuestWide(p) : GuestString(p);
                spec += "s";
                snprintf(buf, sizeof buf, spec.c_str(), s.c_str());
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
                spec += c;
                snprintf(buf, sizeof buf, spec.c_str(), args.NextDouble());
                break;
            default:
                snprintf(buf, sizeof buf, "%%%c", c);
        }
        out += buf;
    }
    return out;
}

}  // namespace tov
