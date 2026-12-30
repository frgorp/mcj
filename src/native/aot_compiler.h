#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

struct AotOptions {
    std::string output_path;         // output binary or .so path
    std::string main_class;          // optional explicit main class (internal or dot name); auto-detected if empty
    std::string target = "host";     // "host" (native Linux x86_64) or "android-arm64" (Android NDK aarch64)
    bool shared_lib = false;         // emit .so instead of executable
    bool emit_cpp_only = false;      // write generated .cpp directly to output_path
    bool keep_cpp = false;           // keep intermediate .cpp alongside binary
    int opt_level = 3;               // -O0..-O3
    bool stats = false;
};

// Ahead-of-time compile JVM .class buffers (from Java, Kotlin, or .jar) into native ELF machine code!
bool compile_classes_to_native(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    const AotOptions& opts,
    std::string& err_out);

} // namespace mcj
