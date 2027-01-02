#pragma once

#include "classpath/class_reader.h"
#if __has_include("native/aot_types.h")
#include "native/aot_types.h"
#else
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcj {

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
    std::vector<std::string> keep_annotations;
    bool all_classes = false;
    bool tree_shake = true;
    bool shake_methods = false;
    bool embed_resources = true;
    int target_java_version = 25;
};

} // namespace mcj
#include "native/aot_compiler.h"
#endif

#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace mcj {

enum class AotBakeMode : uint8_t {
    Auto,     // retain service providers; retain full secondary JARs only on dynamic class loading (with warning)
    Explicit, // --bake-plugins: retain full secondary positional JARs whenever URLClassLoader is reachable
    Disabled, // --no-bake-plugins: disable baked-JAR retention
};

struct AotLoadExtra {
    std::string jdk_home;       // optional <JAVA_HOME> containing jmods/*.jmod for on-demand pure-Java JDK loading
    AotBakeMode bake_mode = AotBakeMode::Auto;
    std::unordered_set<std::string>* jmod_classes_out = nullptr;
    std::unordered_map<std::string, std::string>* jmod_native_callers_out = nullptr; // "owner#name#desc" -> chain
    size_t* jmod_classes_loaded_out = nullptr;
    std::vector<std::string> sealed_plugins; // Explicit provider-only JARs, in service discovery order.
};

// Normalize an annotation name or descriptor (dotted "a.b.C", internal "a/b/C",
// or JVM descriptor "La/b/C;") to canonical "La/b/C;". Returns empty on invalid input.
std::string normalize_annotation_desc(std::string_view raw);

// Parse a JAR META-INF/MANIFEST.MF (handling CRLF/LF/CR and 72-byte continuation lines)
// into main-section header key->value pairs.
std::unordered_map<std::string, std::string> parse_jar_manifest(std::string_view text);

// Case-insensitive lookup in parsed manifest headers.
std::string manifest_get(const std::unordered_map<std::string, std::string>& attrs,
                         std::string_view key);

// Load, deduplicate (first-wins + Multi-Release JAR), extract resources/services,
// detect Main-Class, and optionally tree-shake an AotProgram.
bool load_aot_program(const AotLoadOptions& opts, AotProgram& out, std::string& err_out);

// Extended overload supporting on-demand --jdk-home .jmod loading and baked-JAR gating.
bool load_aot_program(const AotLoadOptions& opts,
                      const AotLoadExtra& extra,
                      AotProgram& out,
                      std::string& err_out);

// Convenience overload accepting CLI inputs + AotOptions directly.
bool load_aot_program(const std::vector<std::string>& inputs,
                      const AotOptions& opts,
                      AotProgram& out,
                      std::string& err_out);

} // namespace mcj
