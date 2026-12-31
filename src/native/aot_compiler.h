#pragma once

#include "native/aot_types.h"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcj {

struct AotCompileExtra {
    std::string jdk_home;
    const std::unordered_set<std::string>* jmod_classes = nullptr;
    const std::unordered_map<std::string, std::string>* jmod_native_callers = nullptr;
};

// Ahead-of-time compile a loaded AotProgram (multi-JAR classes, manifest, resources, reachability)
// into native ELF machine code (or .so shared library).
bool compile_program_to_native(
    const AotProgram& program,
    const AotOptions& opts,
    std::string& err_out);

bool compile_program_to_native(
    const AotProgram& program,
    const AotOptions& opts,
    const AotCompileExtra& extra,
    std::string& err_out);

// Convenience wrapper: parse raw JVM .class buffers and compile into native ELF machine code.
bool compile_classes_to_native(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    const AotOptions& opts,
    std::string& err_out);

} // namespace mcj
