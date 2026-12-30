#pragma once

#include "common/util.h"
#include "java/ast.h"
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace mcj {

enum class KtTier {
    NativeMixSafe,    // Simple, Java-ABI-compatible (e.g., enum class, plain class/interface without top-level funs/object/data-class/default-args/internal) — safe for K2 callers on classpath without @kotlin.Metadata
    NativeStandalone, // Supported by kt_frontend (e.g., data class, object, top-level fun/val), safe when NO K2 files exist or when no K2 file references it (leaf file)
    RequiresK2,       // Uses K2/plugin/unsupported Kotlin features
};

struct KtClassifyResult {
    KtTier tier = KtTier::RequiresK2;
    std::string reason; // empty if NativeMixSafe, short tag otherwise (e.g. "@Composable", "data class", "suspend", "default param")
};

// Lexer/comment/string-aware classification of a single Kotlin source file.
KtClassifyResult kt_classify(const std::string& src);

// Quick check: does this .kt file require full Kotlin K2 / Compose / Serialization / Coroutines plugins?
// Equivalent to kt_classify(source).tier == KtTier::RequiresK2.
bool kt_needs_k2(const std::string& source);

struct KtPartition {
    std::vector<size_t> native_indices; // indices into input kt_files/kt_sources
    std::vector<size_t> k2_indices;
    std::vector<std::string> reasons;   // aligned with input size (why standalone/promoted/sent to K2)
};

// Partition a batch of Kotlin files into native-compiled vs K2-compiled subsets.
// - If every file is NativeMixSafe or NativeStandalone, all stay in native_indices.
// - If any file is RequiresK2, performs fixed-point promotion to k2_indices when a
//   native file references a K2 declaration or a K2 file references a NativeStandalone declaration.
KtPartition partition_kotlin_files(
    const std::vector<std::string>& filenames,
    const std::vector<std::string>& sources);

// Native C++ Kotlin frontend: parses plain Kotlin (.kt) and lowers directly into mcj's
// CompilationUnit AST (emitting <FileName>Kt facades, data classes, objects, enums,
// string templates, when, ranges, null-safety, etc.) for zero-JVM native compilation to .class & .dex!
std::unique_ptr<CompilationUnit> parse_kotlin_to_ast(
    const std::string& filename,
    const std::string& source,
    Diagnostics& diag);

} // namespace mcj
