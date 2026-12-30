#pragma once

#include "native/aot_dispatch.h"

namespace mcj {

// Pass 1: Scan all compiled methods in the program for invokedynamic LambdaMetafactory call sites,
// synthesize IndyLambdaClass descriptors (registered into ctx.indy_lambdas()), and populate
// ctx.indy_site_map(). Must run BEFORE ctx.build_dispatch_tables().
void aot_discover_indy_sites(AotContext& ctx);

} // namespace mcj
