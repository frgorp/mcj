#pragma once

#include "native/aot_dispatch.h"
#include <cstdint>
#include <ostream>
#include <vector>

namespace mcj {

// Bytecode instruction length helper (handles all JVMS opcodes including wide, tableswitch, lookupswitch, multianewarray, invokedynamic).
size_t aot_jvm_insn_len(const std::vector<uint8_t>& bc, size_t pc);

// Emit a single method's C++ prototype (without trailing semicolon).
void aot_emit_method_proto(std::ostream& out, const ParsedClass& c, const ParsedMethod& m);

// Emit a single method's complete JVMS-compliant C++ body (plus its McjMethodMeta / LineNumberTable).
void aot_emit_method_body(std::ostream& out,
                          const AotContext& ctx,
                          const ParsedClass& cls,
                          const ParsedMethod& m);

// Emit a single call expression/statement (reused by both aot_bytecode and aot_indy).
void aot_emit_invoke_op(std::ostream& out,
                        const AotContext& ctx,
                        const ParsedClass& caller_cls,
                        uint8_t op,
                        int sp,
                        const std::string& owner,
                        const std::string& name,
                        const std::string& desc);

} // namespace mcj
