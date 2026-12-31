#pragma once

#include "native/aot_types.h"
#include <string>

namespace mcj {

// JVMS §4.10 Pass 3 compile-time bytecode verifier (0 runtime overhead).
// Verifies all methods of `prog` that will be compiled (honoring `prog.reachable_methods`
// when non-empty, always including static `<clinit>()V`).
// Returns false with a crisp `VerifyError: <cls>.<name><desc> @ pc=<N>: <reason>` on failure.
// Trailing host declarations participate in type checking but contain no bytecode.
bool verify_aot_program(const AotProgram& prog, std::string& err_out, size_t definitions = SIZE_MAX);

} // namespace mcj
