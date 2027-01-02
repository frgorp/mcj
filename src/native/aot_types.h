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
    std::string baked_plugins; // SHA-256-indexed URL and service descriptors for sealed inputs
    std::vector<ParsedClass> classes;                            // deduplicated, MR-JAR resolved, optionally tree-shaken
    std::string main_class;                                      // internal name e.g. "com/example/App"
    std::vector<AotResource> resources;                          // embedded non-.class JAR/APK resources
    std::unordered_map<std::string, std::string> manifest_attrs; // parsed MANIFEST.MF attributes
    std::unordered_map<std::string, std::vector<std::string>> service_providers;
    std::unordered_set<std::string> reachable_methods;           // optional "owner#name#desc" filter; empty = compile all
    AotLoadStats load_stats;
    std::vector<std::string> warnings;                           // non-fatal loader diagnostics
};

struct AotLoadOptions {
    bool bake_plugins = true;
    std::vector<std::string> inputs;
    std::vector<std::string> classpath;
    std::vector<std::vector<uint8_t>> memory_classes;
    std::string main_class;
    std::vector<std::string> keep_patterns;
    std::vector<std::string> keep_annotations;
    bool all_classes = false;
    bool tree_shake = true;
    bool shake_methods = true;
    bool embed_resources = true;
    int target_java_version = 25;
};

struct AotOptFlags {
    bool devirt = true;
    bool ir_meta = true;
    bool nothrow_frame = true;
    bool subtype_bitmap = true;
    bool flat_vtable = true;
    bool thinlto = false;
    bool aggressive_inline = false;
    bool native_cpu = false;
    bool lazy_frame = false;
    bool inline_fast_ops = false;
    bool unwind_frames = false;
    bool escape_analysis = false;

    constexpr uint32_t mask() const;
};

// Order determines cache-key bits. Append new passes, never reorder existing ones.
struct AotOptPass {
    std::string_view name;
    bool AotOptFlags::*flag;
    std::string_view description;
};
inline constexpr AotOptPass kAotOptPasses[] = {
    {"devirt", &AotOptFlags::devirt, "Specialize closed-world calls, getters and type checks"},
    {"ir-meta", &AotOptFlags::ir_meta, "Emit LLVM optimizer hints and branch weights"},
    {"nothrow-frame", &AotOptFlags::nothrow_frame, "Elide stack frames in proven non-throwing methods"},
    {"subtype-bitmap", &AotOptFlags::subtype_bitmap, "Use a bitmap for class and interface checks"},
    {"flat-vtable", &AotOptFlags::flat_vtable, "Use indexed dispatch tables for polymorphic calls"},
    {"thinlto", &AotOptFlags::thinlto, "Enable LLVM ThinLTO"},
    {"aggressive-inline", &AotOptFlags::aggressive_inline, "Raise LLVM inlining thresholds"},
    {"native-cpu", &AotOptFlags::native_cpu, "Generate code for this CPU (-march=native, host only)"},
    {"lazy-frame", &AotOptFlags::lazy_frame, "Defer stack frame push to cold throw paths in leaf-call methods"},
    {"inline-fast-ops", &AotOptFlags::inline_fast_ops, "Inline fast paths for array, div/rem, and direct type-check ops"},
    {"unwind-frames", &AotOptFlags::unwind_frames, "Use native unwind tables and SCC stack guards instead of shadow frames"},
    {"escape-analysis", &AotOptFlags::escape_analysis, "Stack-allocate provably non-escaping small objects and arrays"},
};

inline constexpr uint32_t AotOptFlags::mask() const {
    uint32_t bits = 0, bit = 1;
    for (const auto& pass : kAotOptPasses) {
        if (this->*pass.flag) bits |= bit;
        bit <<= 1;
    }
    return bits;
}

// A complete, replayable specification for --stats, independent of defaults.
inline std::string format_aot_opt_flags(const AotOptFlags& flags) {
    std::string spec;
    for (const auto& pass : kAotOptPasses) {
        if (!spec.empty()) spec += ',';
        spec += flags.*pass.flag ? '+' : '-';
        spec += pass.name;
    }
    return spec;
}

inline std::string aot_opt_list_help() {
    std::string help =
        "--aot-opt=<spec> (repeatable; MCJ_AOT_OPTS is applied first)\n"
        "Comma-separated, left to right: default, none, all (host-only passes skipped on other targets),\n"
        "list, pass or +pass to enable, -pass or no-pass to disable.\n\n"
        "Pass                Default  Description\n";
    for (const auto& pass : kAotOptPasses) {
        help += pass.name;
        help.append(20 - pass.name.size(), ' ');
        help += AotOptFlags{}.*pass.flag ? "on       " : "off      ";
        help += pass.description;
        help += '\n';
    }
    return help;
}

// Apply each spec after resolving --target. Only `all` implicitly skips native-cpu;
// the caller validates the explicit setting after applying all overrides.
inline bool parse_aot_opt_spec(std::string_view spec, bool host, AotOptFlags& flags,
                               bool& list, std::string& err) {
    for (;;) {
        const auto comma = spec.find(',');
        auto token = spec.substr(0, comma);
        constexpr std::string_view space = " \t\r\n";
        token = token.substr(0, token.find_last_not_of(space) + 1);
        if (!token.empty()) token.remove_prefix(token.find_first_not_of(space));
        if (token == "list") {
            list = true;
        } else if (token == "default") {
            flags = {};
        } else if (token == "all" || token == "none") {
            for (const auto& pass : kAotOptPasses) flags.*pass.flag = token == "all";
            if (!host) flags.native_cpu = false;
        } else {
            auto name = token;
            bool enable = !name.starts_with('-') && !name.starts_with("no-");
            if (name.starts_with("no-")) name.remove_prefix(3);
            else if (name.starts_with('+') || name.starts_with('-')) name.remove_prefix(1);
            bool found = false;
            for (const auto& pass : kAotOptPasses) {
                if (name != pass.name) continue;
                flags.*pass.flag = enable;
                found = true;
                break;
            }
            if (!found) {
                err = "unknown AOT optimization '" + std::string(token) + "' (expected default, none, all, list";
                for (const auto& pass : kAotOptPasses) err.append(", ").append(pass.name);
                err += ')';
                return false;
            }
        }
        if (comma == std::string_view::npos) return true;
        spec.remove_prefix(comma + 1);
    }
}

struct AotOptions {
    std::string output_path;         // output binary or .so path
    std::string main_class;          // optional explicit main class (internal or dot name); overrides MANIFEST.MF
    std::string target = "host";     // "host" (native Linux x86_64), "android-arm64" (NDK), or "windows-x86_64"
    std::string subsystem = "console"; // Windows PE subsystem: "console" or "windows"
    std::string gc_mode = "stw";     // "stw" (-DMCJ_GC_MODE=1) or "none" (-DMCJ_GC_MODE=0)
    bool allow_plugins = false;       // trusted, open-world host executable
    std::string host_manifest;        // host ABI output
    std::vector<std::string> plugin_hosts; // root ABI, then parent DSO ABIs
    std::vector<std::string> open_packages; // slash-separated host extension prefixes
    bool shared_lib = false;         // emit .so instead of executable
    bool no_main = false;            // omit main() and emit mcj_aot_main(int argc, char** argv)
    bool no_link = false;            // emit -fPIC -femulated-tls .o files + libmcj_rt.so + JSON manifest
    bool allow_unsupported_define_class = false; // warn on defineClass and throw UnsupportedOperationException at runtime
    bool emit_llvm_only = false;     // write merged generated LLVM IR (.ll) directly to output_path
    bool keep_ir = false;            // keep intermediate generated .ll files alongside binary
    int opt_level = 3;               // -O0..-O3
    int jobs = 0;                    // parallel C++ compile jobs (0 = auto nproc)
    int max_classes_per_tu = 24;     // max classes per generated C++ translation unit
    int max_loc_per_tu = 3000;       // target generated LOC budget per TU (0 = class-count only)
    bool no_obj_cache = false;       // disable per-TU .o and PCH disk caches (--no-obj-cache)
    bool all_classes = false;        // disable reachability tree-shaking
    bool embed_resources = true;     // embed non-.class JAR/APK resources
    std::vector<std::string> keep_patterns; // extra class/package roots to preserve (--keep)
    std::vector<std::string> keep_annotations; // annotation descriptors/names to preserve (--keep-annotated)
    std::vector<std::string> classpath;     // extra -cp JARs/dirs
    std::vector<std::string> native_libs;   // extra native .a/.lib/.o/.obj/.so/.dll (--native-lib)
    std::vector<std::string> link_args;     // extra flags forwarded to final link (--link-arg)
    bool stats = false;
    bool verbose = false;
    AotOptFlags opt_flags;
};

} // namespace mcj
