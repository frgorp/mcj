#pragma once

#include "native/aot_dispatch.h"
#include <cstdint>
#include <ostream>
#include <string>

namespace mcj {

// Pass 1: Scan all classes in ctx for invokedynamic (0xBA) sites and synthesize
// IndyLambdaClass entries for LambdaMetafactory / altMetafactory sites so they
// participate in McjClassInfo and virtual dispatch tables.
void aot_discover_indy_sites(AotContext& ctx);

// Emit struct declarations for synthesized IndyLambda_* classes (into aot_common.h).
void aot_emit_indy_lambda_decls(std::ostream& out, const AotContext& ctx);

// Emit McjClassInfo + factory + SAM/bridge method implementations for synthesized IndyLambda_* classes.
void aot_emit_indy_lambda_defs(std::ostream& out, const AotContext& ctx);

// Emit inline C++ statements for an invokedynamic (0xBA) bytecode instruction at `pc`.
void aot_emit_invokedynamic(std::ostream& out,
                            const AotContext& ctx,
                            const ParsedClass& cls,
                            const ParsedMethod& method,
                            size_t pc,
                            uint16_t cp_idx,
                            int sp);

// Emit inline C++ statements for a ConstantDynamic (tag 17) ldc/ldc_w/ldc2_w instruction.
void aot_emit_condy_ldc(std::ostream& out,
                        const AotContext& ctx,
                        const ParsedClass& cls,
                        size_t pc,
                        uint16_t cp_idx,
                        int sp);

// Helper: emit C++ expression to adapt a value from `from_desc` to `to_desc`
// (handles boxing, unboxing, primitive widening/narrowing, reference checkcast).
std::string aot_emit_type_adapt(const AotContext& ctx,
                                const std::string& expr,
                                const std::string& from_desc,
                                const std::string& to_desc);

} // namespace mcj
