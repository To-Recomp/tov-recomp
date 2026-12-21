// Xbox 360 kernel and XAM functions implemented on the host. Each function overrides the weak stub generated for it.
// Arguments are in r3..r10 (and f1..f13), the result is returned in r3. GPL v3, see ../../LICENSE.
#include "stub_support.h"

#include <set>
#include <string>

namespace tov {

void UnimplementedImport(const char* name, PPCContext& ctx) {
    static std::set<std::string> seen;
    if (seen.insert(name).second)
        fprintf(stderr, "[tov] unimplemented import %s(r3=0x%llx r4=0x%llx r5=0x%llx r6=0x%llx)\n", name,
                (unsigned long long)ctx.r3.u64, (unsigned long long)ctx.r4.u64, (unsigned long long)ctx.r5.u64,
                (unsigned long long)ctx.r6.u64);
    ctx.r3.u64 = 0;
}

}  // namespace tov
