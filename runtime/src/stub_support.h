#pragma once
#include "guest.h"

namespace tov {
// Called by the generated weak import stubs: logs the first call of each import and returns 0.
void UnimplementedImport(const char* name, PPCContext& ctx);
}  // namespace tov
