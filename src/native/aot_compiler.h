#pragma once

#include "native/aot_types.h"
#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

// Ahead-of-time compile a loaded AotProgram (multi-JAR classes, manifest, resources, reachability)
// into native ELF machine code (or .so shared library).
bool compile_program_to_native(
    const AotProgram& program,
    const AotOptions& opts,
    std::string& err_out);

// Convenience wrapper: parse raw JVM .class buffers and compile into native ELF machine code.
bool compile_classes_to_native(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    const AotOptions& opts,
    std::string& err_out);

} // namespace mcj
