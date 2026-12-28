// Guest function tracing. Build with -DTOV_TRACE_FILE=<file> where each line of the file is TOV_TRACE(<hex address>);
// the listed functions log their entry arguments and return value (TOV_LOG=1). The strong definitions here override the
// weak sub_XXXXXXXX symbols of the recompiled code, so direct and table-driven calls are both covered. GPL v3, see ../../LICENSE.
#ifdef TOV_TRACE_FILE
#include "guest.h"

extern "C" {
#define TOV_TRACE(a) void __imp__sub_##a(PPCContext& __restrict ctx, uint8_t* base);
#include TOV_TRACE_FILE
#undef TOV_TRACE
}

#define TOV_TRACE(a)                                                                                                  \
    void sub_##a(PPCContext& __restrict ctx, uint8_t* base) {                                                         \
        tov::Log("-> %s r3=%08x r4=%08x r5=%08x r6=%08x lr=%08x\n", #a, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32,          \
                 ctx.r6.u32, (uint32_t)ctx.lr);                                                                       \
        __imp__sub_##a(ctx, base);                                                                                    \
        tov::Log("<- %s r3=%08x\n", #a, ctx.r3.u32);                                                                  \
    }
#include TOV_TRACE_FILE
#undef TOV_TRACE
#endif
