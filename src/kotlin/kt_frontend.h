#pragma once

#include "common/util.h"
#include "java/ast.h"
#include <memory>
#include <string>

namespace mcj {

// Quick check: does this .kt file require full Kotlin K2 / Compose / Serialization / Coroutines plugins?
bool kt_needs_k2_daemon(const std::string& source);

// Native C++ Kotlin frontend: parses plain Kotlin (.kt) and lowers directly into mcj's
// CompilationUnit AST (emitting <FileName>Kt facades, data classes, objects, enums,
// string templates, when, ranges, null-safety, etc.) for zero-JVM native compilation to .class & .dex!
std::unique_ptr<CompilationUnit> parse_kotlin_to_ast(
    const std::string& filename,
    const std::string& source,
    Diagnostics& diag);

} // namespace mcj
