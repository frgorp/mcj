#pragma once

#include "classpath/class_reader.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcj {

// Shared by reachability and IR lowering, including MethodHandle targets.
inline const char* aot_jni_loader(std::string_view owner, std::string_view name, std::string_view desc) {
    if ((name != "load" && name != "loadLibrary") || desc != "(Ljava/lang/String;)V" ||
        (owner != "java/lang/System" && owner != "java/lang/Runtime")) return nullptr;
    return name == "load" ? "mcjc_jni_load" : "mcjc_jni_load_library";
}

struct AotResource {
    std::string path;               // normalized resource path (no leading '/'), e.g. "META-INF/services/foo"
    std::vector<uint8_t> data;
};

struct AotLoadStats {
    size_t total_classes_scanned = 0;
    size_t classes_kept = 0;
    size_t classes_pruned = 0;
    size_t resources_embedded = 0;
    double load_ms = 0.0;
};

struct AotProgram {
    std::vector<ParsedClass> classes;                            // deduplicated, MR-JAR resolved, optionally tree-shaken
    std::string main_class;                                      // internal name e.g. "com/example/App"
    std::vector<AotResource> resources;                          // embedded non-.class JAR resources
    std::unordered_map<std::string, std::string> manifest_attrs; // parsed MANIFEST.MF attributes
    std::unordered_map<std::string, std::vector<std::string>> service_providers;
    std::unordered_set<std::string> reachable_methods;           // optional "owner#name#desc" filter; empty = compile all
    AotLoadStats load_stats;
    std::vector<std::string> warnings;                           // non-fatal loader diagnostics
};

struct AotLoadOptions {
    std::vector<std::string> inputs;
    std::vector<std::string> classpath;
    std::vector<std::vector<uint8_t>> memory_classes;
    std::string main_class;
    std::vector<std::string> keep_patterns;
    bool all_classes = false;
    bool tree_shake = true;
    bool shake_methods = true;
    bool embed_resources = true;
    int target_java_version = 25;
};

struct AotOptions {
    std::string output_path;         // output binary or .so path
    std::string main_class;          // optional explicit main class (internal or dot name); overrides MANIFEST.MF
    std::string target = "host";     // "host" (native Linux x86_64) or "android-arm64" (Android NDK aarch64)
    std::string gc_mode = "stw";     // "stw" (-DMCJ_GC_MODE=1) or "none" (-DMCJ_GC_MODE=0)
    bool shared_lib = false;         // emit .so instead of executable
    bool emit_llvm_only = false;     // write merged generated LLVM IR (.ll) directly to output_path
    bool keep_ir = false;            // keep intermediate generated .ll files alongside binary
    int opt_level = 3;               // -O0..-O3
    int jobs = 0;                    // parallel C++ compile jobs (0 = auto nproc)
    int max_classes_per_tu = 24;     // max classes per generated C++ translation unit
    int max_loc_per_tu = 3000;       // target generated LOC budget per TU (0 = class-count only)
    bool no_obj_cache = false;       // disable per-TU .o and PCH disk caches (--no-obj-cache)
    bool all_classes = false;        // disable reachability tree-shaking
    bool embed_resources = true;     // embed non-.class JAR resources
    std::vector<std::string> keep_patterns; // extra class/package roots to preserve (--keep)
    std::vector<std::string> classpath;     // extra -cp JARs/dirs
    bool stats = false;
    bool verbose = false;
};

} // namespace mcj
