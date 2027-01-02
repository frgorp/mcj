#include "android/android_packager.h"
#include "android/lint_runner.h"
#include "android/project_builder.h"
#include "android/test_runner.h"
#include "classpath/classpath.h"
#include "classpath/zip_reader.h"
#include "common/util.h"
#include "dex/class_to_dex.h"
#include "java/codegen.h"
#include "java/parser.h"
#include "java/sema.h"
#include "kotlin/kotlin_runner.h"
#include "native/aot_compiler.h"
#include "native/aot_loader.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

void print_usage() {
    std::cout <<
        "mcj (my could-be-better java) v0.4 — standalone native Android Java/Kotlin -> .class, .dex, APK & AOT compiler\n"
        "\n"
        "Usage:\n"
        "  mcj [options] <source.java|source.kt ...>\n"
        "  mcj build <project-dir> [--debug|--release] [--no-dex] [--apk <out.apk>] [--abi <abis>] [--bump-version] [--clean] [--clean-global-cache] [--check] [--no-java-fallback]\n"
        "  mcj test <project-dir> [--filter <pattern>] [--compile-only] [--clean] [-Dkey=value ...]\n"
        "  mcj lint <project-dir> [--strict] [--sdk-lint]\n"
        "  mcj dex <input.class|dir|jar ...> -o <classes.dex|out_dir>\n"
        "  mcj repack <base.apk> -o <out.apk> [--replace <apk>=<file>[:stored|:deflated]] [--replace-dir <pfx>=<dir>] [--version-code <N>] [--version-name <S>] [--abi <abis>]\n"
        "  mcj aot <input.java|.kt|.class|.jar|.dex|.apk|dir ...> -o <out_bin> [aot options]\n"
        "\n"
        "Options:\n"
        "  -d <dir>                   Output directory for .class files (default: .)\n"
        "  -cp, -classpath <cp>       Colon-separated classpath (.jar, .aar, .jmod, dirs, or dir/*)\n"
        "  --super-index              Force bundled mmap classpath super-index (.mcjsidx)\n"
        "  --no-super-index           Disable bundled classpath super-index (auto for >= 16 archives)\n"
        "  --no-cache                 Disable all classpath disk caches (.mcjidx and .mcjsidx)\n"
        "  --worker[=line|pool]       Run persistent stateless Java compiler worker (line or mcj-nos pool framing)\n"
        "  --android-sdk <path>       Android SDK path (auto-detected from $ANDROID_HOME)\n"
        "  --api <level>              Android API level for android.jar (default: latest)\n"
        "  --no-android               Do not auto-load android.jar (use JDK stdlib)\n"
        "  --no-java-fallback         Disable JVM/K2 fallback (fails if .kt inputs are passed)\n"
        "  --dex <out.dex>            Emit Android classes.dex directly (skips d8!)\n"
        "  --dex-only <out.dex>       Emit only classes.dex (do not write .class files)\n"
        "  --native <out>             AOT-compile to native ELF binary (or .so with --shared)\n"
        "  --target <arch>            AOT target: host (default), android-arm64 (NDK), or windows-x86_64\n"
        "  --subsystem <kind>         Windows AOT subsystem: console (default) or windows\n"
        "  --shared                   AOT-compile as shared library (.so, or .dll on windows-x86_64)\n"
        "  --no-main                  Omit main() and emit mcj_aot_main(int argc, char** argv) for native hosts\n"
        "  --no-link                  Emit -fPIC -femulated-tls .o files + cached libmcj_rt.so + JSON manifest (host only)\n"
        "  --native-lib <path>        Link native .a/.lib/.o/.obj/.so/.dll (repeatable; preserves archive symbols)\n"
        "  --link-arg <flag>          Forward extra flag to final AOT link command (repeatable)\n"
        "  --open-world, --allow-plugins  mcj aot: trusted Linux plugin host (retains all classes)\n"
        "  --seal-plugins <jar>       Seal declared service providers, not the whole JAR (repeatable)\n"
        "  --bake-plugins             Force-retain secondary positional JARs for URLClassLoader lookups\n"
        "  --no-bake-plugins          Do not bind URL/service lookups to sealed input JARs\n"
        "  --allow-unsupported-define-class  Warn on defineClass and throw UnsupportedOperationException at runtime\n"
        "  --jdk-home <path>          mcj aot: JDK root (with jmods/*.jmod) for on-demand pure-Java JDK classes\n"
        "  --open-pkg PREFIX          Open only this host package and descendants (repeatable)\n"
        "  --emit-host-manifest PATH  Host ABI manifest (default: <output>.mcjhost)\n"
        "  --plugin-host PATH         --shared: import host ABI, then ordered parent ABIs (repeatable)\n"
        "  --main <class>             Explicit main class for AOT entry point (overrides MANIFEST.MF)\n"
        "  --keep <class|glob>        Preserve class/package pattern during AOT tree-shaking (repeatable)\n"
        "  --keep-annotated <name>    Preserve classes/members carrying this annotation (desc, internal, or dotted; repeatable)\n"
        "  --all-classes              Disable AOT reachability tree-shaking\n"
        "  --shake-methods            Enable method-level RTA tree-shaking in AOT loader\n"
        "  --no-shake-methods         Disable method-level RTA tree-shaking (use class-level only)\n"
        "  --no-resources             Do not embed non-.class JAR/APK resources in AOT binary\n"
        "  --release-version <N>      Target Java version for Multi-Release JARs (default: 25)\n"
        "  --gc <stw|none>            AOT GC mode: stw (default, stop-the-world) or none (block allocator)\n"
        "  -j[N], --jobs[=N]          Parallel Clang compilation jobs for AOT (0 or bare -j = auto)\n"
        "  --max-classes-per-tu <N>   Classes per generated AOT LLVM IR translation unit (default: 24)\n"
        "  --max-loc-per-tu <N>       Target LOC budget per generated AOT LLVM IR TU (default: 3000; 0 = class-count only)\n"
        "  --no-obj-cache             Disable incremental per-TU .o disk cache for AOT builds\n"
        "  --emit-llvm, --emit-ir     Write generated AOT LLVM IR (.ll) instead of invoking Clang\n"
        "  --keep-ir                  Keep generated intermediate .ll file(s) alongside AOT binary\n"
        "  -O0..-O3                   AOT native optimization level (default: -O3)\n"
        "  --aot-opt <spec>           Comma-separated AOT passes (repeatable; overrides MCJ_AOT_OPTS)\n"
        "                             Use --aot-opt=list for defaults, pass names and syntax\n"
        "  --verbose                  Verbose loader & AOT diagnostics\n"
        "  --stats                    Print phase timing breakdown\n"
        "  -v, --version              Show version\n"
        "  -h, --help                 Show this help\n"
        "  @argfile                   Read additional arguments from file\n";
}

bool compile_sources_in_memory(
    const std::vector<std::string>& java_files,
    const std::vector<std::string>& cp_entries,
    bool use_android,
    const std::string& android_sdk,
    int api_level,
    std::vector<mcj::EmittedClass>& out_emitted,
    double* ms_cp_out = nullptr,
    double* ms_parse_out = nullptr,
    double* ms_sema_out = nullptr,
    double* ms_emit_out = nullptr,
    size_t* cp_count_out = nullptr,
    const mcj::ClasspathOptions& cp_opts = {}) {
    mcj::Diagnostics diag;

    mcj::Timer t_cp;
    mcj::Classpath cp;
    std::vector<std::string> full_cp = cp_entries;
    if (use_android) {
        std::string ajar = mcj::find_android_jar(android_sdk, api_level);
        if (!ajar.empty()) full_cp.push_back(std::move(ajar));
    }
    cp.load_entries(full_cp, /*append_jdk_stdlib=*/true, cp_opts);
    if (ms_cp_out) *ms_cp_out = t_cp.elapsed_ms();
    if (cp_count_out) *cp_count_out = cp.class_count();

    mcj::Timer t_parse;
    size_t total_files = java_files.size();
    std::vector<std::unique_ptr<mcj::CompilationUnit>> units(total_files);
    std::vector<mcj::Diagnostics> per_file_diag(total_files);

    mcj::parallel_for(total_files, [&](size_t i) {
        std::string src;
        if (!mcj::read_file_string(java_files[i], src)) {
            per_file_diag[i].error(java_files[i], 0, 0, "failed to read source file");
            return;
        }
        units[i] = mcj::parse_java(java_files[i], src, per_file_diag[i]);
    });
    for (auto& d : per_file_diag) {
        for (auto& item : d.items) diag.items.push_back(std::move(item));
    }
    if (diag.has_errors()) {
        diag.print_all();
        return false;
    }
    if (ms_parse_out) *ms_parse_out = t_parse.elapsed_ms();

    mcj::Timer t_sema;
    std::vector<std::unique_ptr<mcj::ClassDecl>> extra_classes;
    std::vector<std::pair<std::string, mcj::ClassDecl*>> all_classes;
    if (!mcj::analyze_java(units, cp, extra_classes, all_classes, diag)) {
        diag.print_all();
        return false;
    }
    if (ms_sema_out) *ms_sema_out = t_sema.elapsed_ms();

    mcj::Timer t_emit;
    out_emitted.resize(all_classes.size());
    std::vector<mcj::Diagnostics> emit_diags(all_classes.size());
    mcj::parallel_for(all_classes.size(), [&](size_t i) {
        mcj::emit_class_file(*all_classes[i].second, all_classes[i].first, cp, out_emitted[i], emit_diags[i]);
    });
    for (auto& d : emit_diags) {
        for (auto& item : d.items) diag.items.push_back(std::move(item));
    }
    if (diag.has_errors()) {
        diag.print_all();
        return false;
    }
    if (ms_emit_out) *ms_emit_out = t_emit.elapsed_ms();
    return true;
}

bool run_k2_cli(
    const std::vector<std::string>& k2_kt_files,
    const std::vector<std::string>& java_files,
    const std::vector<std::string>& cp_entries,
    const std::vector<std::string>& extra_cp_dirs,
    bool use_android,
    const std::string& android_sdk,
    int api_level,
    const std::string& out_dir,
    std::string* stdlib_jar_out = nullptr) {
    auto tc = mcj::locate_kotlin_toolchain();
    if (!tc.valid()) {
        std::cerr << "mcj: Kotlin (.kt) compilation requires Kotlin K2 toolchain JARs in ~/.gradle/caches\n";
        return false;
    }
    if (stdlib_jar_out) *stdlib_jar_out = tc.stdlib;
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    mcj::KotlinCompileRequest req;
    req.project_id = "cli:" + fs::current_path().string();
    req.project_root = fs::current_path().string();
    req.build_dir = mcj::get_cache_dir() + "/cli-k2";
    req.output_dir = out_dir;
    req.kotlin_version = tc.version;
    req.incremental = false;
    for (const auto& d : extra_cp_dirs) {
        if (!d.empty()) req.classpath.push_back(d);
    }
    for (const auto& cpe : cp_entries) {
        for (const auto& p : mcj::split_string(cpe, ':')) if (!p.empty()) req.classpath.push_back(p);
    }
    req.classpath.push_back(tc.stdlib);
    if (use_android) {
        std::string ajar = mcj::find_android_jar(android_sdk, api_level);
        if (!ajar.empty()) req.classpath.push_back(ajar);
    }
    bool has_compose = false;
    bool has_serialization = false;
    for (const auto& cp_item : req.classpath) {
        if (cp_item.find("compose-runtime") != std::string::npos ||
            cp_item.find("compose/runtime") != std::string::npos) {
            has_compose = true;
        }
        if (cp_item.find("kotlinx-serialization") != std::string::npos) {
            has_serialization = true;
        }
    }
    if (has_compose && !tc.compose_plugin.empty()) req.plugin_jars.push_back(tc.compose_plugin);
    if (has_serialization && !tc.serialization_plugin.empty()) req.plugin_jars.push_back(tc.serialization_plugin);
    req.all_sources = k2_kt_files;
    req.all_sources.insert(req.all_sources.end(), java_files.begin(), java_files.end());

    auto resp = mcj::compile_kotlin_k2(tc, req);
    if (!resp.output.empty()) std::cerr << resp.output;
    return resp.ok;
}

bool emit_dex_from_dir(
    const std::string& out_dir,
    const std::vector<mcj::EmittedClass>& extra_classes,
    const std::string& dex_out) {
    std::vector<std::vector<uint8_t>> bufs;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(out_dir, ec)) {
        if (entry.is_regular_file() && mcj::ends_with(entry.path().string(), ".class")) {
            std::vector<uint8_t> b;
            if (mcj::read_file_bytes(entry.path().string(), b)) bufs.push_back(std::move(b));
        }
    }
    for (const auto& c : extra_classes) bufs.push_back(c.bytes);
    std::vector<uint8_t> dex_bytes;
    if (!mcj::compile_classes_to_dex(bufs, dex_bytes) || !mcj::write_file_bytes(dex_out, dex_bytes)) {
        std::cerr << "mcj: failed to write DEX output: " << dex_out << "\n";
        return false;
    }
    return true;
}

std::vector<std::string> expand_cli_args(int argc, char** argv, int start_idx) {
    std::vector<std::string> args;
    for (int i = start_idx; i < argc; ++i) {
        std::string a = argv[i];
        if (!a.empty() && a[0] == '@' && a.size() > 1) {
            std::string content;
            if (mcj::read_file_string(a.substr(1), content)) {
                std::string cur;
                char quote = 0;
                for (char c : content) {
                    if (quote) {
                        if (c == quote) quote = 0;
                        else cur.push_back(c);
                    } else if (c == '"' || c == '\'') {
                        quote = c;
                    } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                        if (!cur.empty()) { args.push_back(cur); cur.clear(); }
                    } else {
                        cur.push_back(c);
                    }
                }
                if (!cur.empty()) args.push_back(cur);
            }
        } else {
            args.push_back(std::move(a));
        }
    }
    return args;
}

bool parse_nonneg_int(const std::string& s, int& out) {
    if (s.empty()) return false;
    int64_t val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        val = val * 10 + (c - '0');
        if (val > 100000000LL) return false;
    }
    out = static_cast<int>(val);
    return true;
}

bool is_ascii_digits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

bool validate_gc_mode(const std::string& mode, const char* prefix) {
    if (mode == "stw" || mode == "none") return true;
    std::cerr << prefix << ": invalid --gc mode '" << mode << "' (expected 'stw' or 'none')\n";
    return false;
}

bool validate_aot_target(const std::string& target, const char* prefix) {
    if (target == "host" || target == "android-arm64" || target == "windows-x86_64") return true;
    std::cerr << prefix << ": invalid --target '" << target
              << "' (expected 'host', 'android-arm64', or 'windows-x86_64')\n";
    return false;
}

bool validate_aot_subsystem(const std::string& subsystem, const char* prefix) {
    if (subsystem == "console" || subsystem == "windows") return true;
    std::cerr << prefix << ": invalid --subsystem '" << subsystem
              << "' (expected 'console' or 'windows')\n";
    return false;
}

bool try_parse_aot_target_flag(const std::vector<std::string>& args, size_t& i,
                               const char* prefix, mcj::AotOptions& opts, bool& ok_out) {
    const std::string& a = args[i];
    ok_out = true;
    if (a == "--target") {
        if (i + 1 >= args.size()) {
            std::cerr << prefix << ": --target requires a value ('host', 'android-arm64', or 'windows-x86_64')\n";
            ok_out = false;
            return true;
        }
        opts.target = args[++i];
        ok_out = validate_aot_target(opts.target, prefix);
        return true;
    }
    if (mcj::starts_with(a, "--target=")) {
        opts.target = a.substr(9);
        ok_out = validate_aot_target(opts.target, prefix);
        return true;
    }
    if (a == "--subsystem") {
        if (i + 1 >= args.size()) {
            std::cerr << prefix << ": --subsystem requires a value ('console' or 'windows')\n";
            ok_out = false;
            return true;
        }
        opts.subsystem = args[++i];
        ok_out = validate_aot_subsystem(opts.subsystem, prefix);
        return true;
    }
    if (mcj::starts_with(a, "--subsystem=")) {
        opts.subsystem = a.substr(12);
        ok_out = validate_aot_subsystem(opts.subsystem, prefix);
        return true;
    }
    if (a == "--no-main") {
        opts.no_main = true;
        return true;
    }
    if (a == "--no-link") {
        opts.no_link = true;
        return true;
    }
    if (a == "--allow-unsupported-define-class") {
        opts.allow_unsupported_define_class = true;
        return true;
    }
    if (a == "--native-lib") {
        if (i + 1 >= args.size() || args[i + 1].empty()) {
            std::cerr << prefix << ": --native-lib requires a non-empty path\n";
            ok_out = false;
            return true;
        }
        opts.native_libs.push_back(args[++i]);
        return true;
    }
    if (mcj::starts_with(a, "--native-lib=")) {
        std::string val = a.substr(13);
        if (val.empty()) {
            std::cerr << prefix << ": --native-lib requires a non-empty path\n";
            ok_out = false;
            return true;
        }
        opts.native_libs.push_back(std::move(val));
        return true;
    }
    if (a == "--link-arg") {
        if (i + 1 >= args.size() || args[i + 1].empty()) {
            std::cerr << prefix << ": --link-arg requires a non-empty flag\n";
            ok_out = false;
            return true;
        }
        opts.link_args.push_back(args[++i]);
        return true;
    }
    if (mcj::starts_with(a, "--link-arg=")) {
        std::string val = a.substr(11);
        if (val.empty()) {
            std::cerr << prefix << ": --link-arg requires a non-empty flag\n";
            ok_out = false;
            return true;
        }
        opts.link_args.push_back(std::move(val));
        return true;
    }
    return false;
}

bool try_parse_keep_annotated_flag(const std::vector<std::string>& args, size_t& i,
                                   const char* prefix, std::vector<std::string>& out,
                                   bool& ok_out) {
    const std::string& a = args[i];
    ok_out = true;
    std::string raw;
    if (a == "--keep-annotated") {
        if (i + 1 >= args.size() || args[i + 1].empty()) {
            std::cerr << prefix << ": --keep-annotated requires a non-empty annotation descriptor or name\n";
            ok_out = false;
            return true;
        }
        raw = args[++i];
    } else if (mcj::starts_with(a, "--keep-annotated=")) {
        raw = a.substr(17);
    } else {
        return false;
    }
    std::string norm = mcj::normalize_annotation_desc(raw);
    if (norm.empty()) {
        std::cerr << prefix << ": invalid --keep-annotated value '" << raw
                  << "' (expected descriptor La/b/C;, internal a/b/C, or dotted a.b.C)\n";
        ok_out = false;
        return true;
    }
    out.push_back(std::move(norm));
    return true;
}

// Resolve after the entire command line: --target may come after --aot-opt=all.
// A return value means exit before loading or compiling any inputs.
std::optional<int> resolve_aot_opts(const char* prefix, const std::vector<std::string_view>& specs,
                                    mcj::AotOptions& opts) {
    const bool host = opts.target == "host";
    bool list = false;
    std::string err;
    const char* env = std::getenv("MCJ_AOT_OPTS");
    if (env && *env && !mcj::parse_aot_opt_spec(env, host, opts.opt_flags, list, err)) {
        std::cerr << prefix << ": MCJ_AOT_OPTS: " << err << '\n';
        return 1;
    }
    for (auto spec : specs) {
        if (!mcj::parse_aot_opt_spec(spec, host, opts.opt_flags, list, err)) {
            std::cerr << prefix << ": --aot-opt: " << err << '\n';
            return 1;
        }
    }
    if (list) {
        std::cout << mcj::aot_opt_list_help();
        return 0;
    }
    if (!host && opts.opt_flags.native_cpu) {
        std::cerr << prefix << ": native-cpu requires --target host (got " << opts.target << ")\n";
        return 1;
    }
    if (opts.no_link) {
        opts.opt_flags.thinlto = false;
    }
    return std::nullopt;
}

bool validate_no_link_opts(const char* prefix, const mcj::AotOptions& opts) {
    if (!opts.no_link) return true;
    if (opts.target != "host") {
        std::cerr << prefix << ": --no-link is only supported for --target host (got " << opts.target << ")\n";
        return false;
    }
    if (opts.shared_lib) {
        std::cerr << prefix << ": --no-link cannot be used with --shared\n";
        return false;
    }
    if (!opts.plugin_hosts.empty()) {
        std::cerr << prefix << ": --no-link cannot be used with --plugin-host\n";
        return false;
    }
    if (opts.emit_llvm_only) {
        std::cerr << prefix << ": --no-link cannot be used with --emit-llvm\n";
        return false;
    }
    return true;
}

bool try_parse_aot_shared_flag(
    const std::vector<std::string>& args,
    size_t& i,
    const char* prefix,
    std::string& gc_mode,
    int& jobs,
    int& max_classes_per_tu,
    int& max_loc_per_tu,
    bool& no_obj_cache,
    std::vector<std::string_view>& opt_specs,
    bool& ok_out) {
    const std::string& a = args[i];
    ok_out = true;

    if (a == "--aot-opt") {
        if (i + 1 >= args.size()) {
            std::cerr << prefix << ": --aot-opt requires a spec (see --aot-opt=list)\n";
            ok_out = false;
        } else {
            opt_specs.push_back(args[++i]);
        }
        return true;
    }
    constexpr std::string_view opt_prefix = "--aot-opt=";
    if (a.starts_with(opt_prefix)) {
        opt_specs.push_back(std::string_view(a).substr(opt_prefix.size()));
        return true;
    }
    if (a == "--gc") {
        if (i + 1 >= args.size()) {
            std::cerr << prefix << ": --gc requires a value ('stw' or 'none')\n";
            ok_out = false;
            return true;
        }
        gc_mode = args[++i];
        ok_out = validate_gc_mode(gc_mode, prefix);
        return true;
    }
    if (mcj::starts_with(a, "--gc=")) {
        gc_mode = a.substr(5);
        ok_out = validate_gc_mode(gc_mode, prefix);
        return true;
    }
    if (a == "-j") {
        if (i + 1 < args.size() && is_ascii_digits(args[i + 1])) {
            int n = 0;
            if (!parse_nonneg_int(args[++i], n)) {
                std::cerr << prefix << ": invalid -j value '" << args[i] << "'\n";
                ok_out = false;
                return true;
            }
            jobs = n;
        } else {
            jobs = 0; // bare -j = auto (all cores)
        }
        return true;
    }
    if (mcj::starts_with(a, "-j") && a.size() > 2) {
        std::string val = a.substr(2);
        int n = 0;
        if (!parse_nonneg_int(val, n)) {
            std::cerr << prefix << ": invalid -j value '" << val << "'\n";
            ok_out = false;
            return true;
        }
        jobs = n;
        return true;
    }
    if (a == "--jobs") {
        if (i + 1 >= args.size()) {
            std::cerr << prefix << ": --jobs requires a non-negative integer\n";
            ok_out = false;
            return true;
        }
        std::string val = args[++i];
        int n = 0;
        if (!parse_nonneg_int(val, n)) {
            std::cerr << prefix << ": invalid --jobs value '" << val << "'\n";
            ok_out = false;
            return true;
        }
        jobs = n;
        return true;
    }
    if (mcj::starts_with(a, "--jobs=")) {
        std::string val = a.substr(7);
        int n = 0;
        if (!parse_nonneg_int(val, n)) {
            std::cerr << prefix << ": invalid --jobs value '" << val << "'\n";
            ok_out = false;
            return true;
        }
        jobs = n;
        return true;
    }
    if (a == "--max-classes-per-tu") {
        if (i + 1 >= args.size()) {
            std::cerr << prefix << ": --max-classes-per-tu requires a positive integer\n";
            ok_out = false;
            return true;
        }
        std::string val = args[++i];
        int n = 0;
        if (!parse_nonneg_int(val, n) || n <= 0) {
            std::cerr << prefix << ": invalid --max-classes-per-tu value '" << val << "'\n";
            ok_out = false;
            return true;
        }
        max_classes_per_tu = n;
        return true;
    }
    if (mcj::starts_with(a, "--max-classes-per-tu=")) {
        std::string val = a.substr(21);
        int n = 0;
        if (!parse_nonneg_int(val, n) || n <= 0) {
            std::cerr << prefix << ": invalid --max-classes-per-tu value '" << val << "'\n";
            ok_out = false;
            return true;
        }
        max_classes_per_tu = n;
        return true;
    }
    if (a == "--max-loc-per-tu") {
        if (i + 1 >= args.size()) {
            std::cerr << prefix << ": --max-loc-per-tu requires a non-negative integer\n";
            ok_out = false;
            return true;
        }
        std::string val = args[++i];
        int n = 0;
        if (!parse_nonneg_int(val, n)) {
            std::cerr << prefix << ": invalid --max-loc-per-tu value '" << val << "'\n";
            ok_out = false;
            return true;
        }
        max_loc_per_tu = n;
        return true;
    }
    if (mcj::starts_with(a, "--max-loc-per-tu=")) {
        std::string val = a.substr(17);
        int n = 0;
        if (!parse_nonneg_int(val, n)) {
            std::cerr << prefix << ": invalid --max-loc-per-tu value '" << val << "'\n";
            ok_out = false;
            return true;
        }
        max_loc_per_tu = n;
        return true;
    }
    if (a == "--no-obj-cache") {
        no_obj_cache = true;
        return true;
    }
    return false;
}

int run_aot_subcommand(int argc, char** argv) {
    mcj::Timer total_t;
    mcj::AotOptions opts;
    std::vector<std::string_view> opt_specs;
    std::vector<std::string> java_files;
    std::vector<std::string> kt_files;
    std::vector<std::string> bin_inputs;
    std::vector<std::string> cp_entries;
    std::vector<std::string> keep_patterns;
    std::vector<std::string> keep_annotations;
    bool all_classes = false;
    std::vector<std::string> sealed_plugins;
    bool bake_plugins = true;
    mcj::AotBakeMode bake_mode = mcj::AotBakeMode::Auto;
    std::string jdk_home;
    bool shake_methods = mcj::AotLoadOptions{}.shake_methods;
    bool embed_resources = true;
    int release_version = 25;
    std::string gc_mode = "stw";
    int jobs = 0;
    int max_classes_per_tu = 24;
    int max_loc_per_tu = 3000;
    bool no_obj_cache = false;
    bool verbose = false;
    bool use_android = false;
    int api_level = 0;
    std::string android_sdk = mcj::detect_android_sdk();

    std::vector<std::string> args = expand_cli_args(argc, argv, 2);
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        bool flag_ok = true;
        if (try_parse_aot_shared_flag(args, i, "mcj aot", gc_mode, jobs, max_classes_per_tu,
                                      max_loc_per_tu, no_obj_cache, opt_specs, flag_ok)) {
            if (!flag_ok) return 1;
            continue;
        }
        if (try_parse_aot_target_flag(args, i, "mcj aot", opts, flag_ok)) {
            if (!flag_ok) return 2;
            continue;
        }
        if ((a == "-o" || a == "--output") && i + 1 < args.size()) opts.output_path = args[++i];
        else if (a == "--main" && i + 1 < args.size()) opts.main_class = args[++i];
        else if (a == "--shared") opts.shared_lib = true;
        else if (a == "--seal-plugins") {
            std::error_code ec;
            if (++i >= args.size() || !mcj::ends_with(args[i], ".jar") || !fs::is_regular_file(args[i], ec)) {
                std::cerr << "mcj aot: --seal-plugins expects an existing plugin JAR: "
                          << (i < args.size() ? args[i] : "<missing>") << "\n";
                return 1;
            }
            sealed_plugins.push_back(args[i]);
        }
        else if (a == "--bake-plugins") { bake_plugins = true; bake_mode = mcj::AotBakeMode::Explicit; }
        else if (a == "--no-bake-plugins") { bake_plugins = false; bake_mode = mcj::AotBakeMode::Disabled; }
        else if (a == "--jdk-home" && i + 1 < args.size()) jdk_home = args[++i];
        else if (mcj::starts_with(a, "--jdk-home=")) jdk_home = a.substr(11);
        else if (a == "--allow-plugins" || a == "--open-world") opts.allow_plugins = true;
        else if (a == "--open-pkg" && i + 1 < args.size()) {
            auto prefix = mcj::dot_to_slash(args[++i]);
            if (prefix.empty() || prefix.front() == '/' || prefix.back() == '/' ||
                prefix.find("//") != std::string::npos || prefix.find_first_of("*;[ ") != std::string::npos) {
                std::cerr << "mcj aot: --open-pkg expects a package prefix (e.g. app.api)\n";
                return 1;
            }
            opts.allow_plugins = true;
            opts.open_packages.push_back(prefix);
            keep_patterns.push_back(prefix + "/**");
        }
        else if (a == "--emit-host-manifest" && i + 1 < args.size()) opts.host_manifest = args[++i];
        else if (a == "--plugin-host" && i + 1 < args.size()) opts.plugin_hosts.push_back(args[++i]);
        else if (a == "--emit-llvm" || a == "--emit-ir") opts.emit_llvm_only = true;
        else if (a == "--keep-ir") opts.keep_ir = true;
        else if (a == "--stats") opts.stats = true;
        else if (a == "--verbose" || a == "-v") verbose = true;
        else if (a == "--all-classes") all_classes = true;
        else if (a == "--shake-methods") shake_methods = true;
        else if (a == "--no-shake-methods") shake_methods = false;
        else if (a == "--no-resources") embed_resources = false;
        else if (a == "--keep" && i + 1 < args.size()) keep_patterns.push_back(args[++i]);
        else if (bool ka_ok = true; try_parse_keep_annotated_flag(args, i, "mcj aot", keep_annotations, ka_ok)) {
            if (!ka_ok) return 2;
        }
        else if ((a == "--release-version" || a == "--java-version") && i + 1 < args.size()) {
            release_version = std::atoi(args[++i].c_str());
        }
        else if (a == "-O0") opts.opt_level = 0;
        else if (a == "-O1") opts.opt_level = 1;
        else if (a == "-O2") opts.opt_level = 2;
        else if (a == "-O3") opts.opt_level = 3;
        else if ((a == "-cp" || a == "-classpath" || a == "--class-path") && i + 1 < args.size()) {
            cp_entries.push_back(args[++i]);
        }
        else if (a == "--android-sdk" && i + 1 < args.size()) { android_sdk = args[++i]; use_android = true; }
        else if (a == "--api" && i + 1 < args.size()) { api_level = std::atoi(args[++i].c_str()); use_android = true; }
        else if (a == "--android") use_android = true;
        else if (a == "--no-android") use_android = false;
        else if (a == "-h" || a == "--help") { print_usage(); return 0; }
        else if (!a.empty() && a[0] == '-') {
            std::cerr << "mcj aot: unknown option: " << a << "\n";
            return 1;
        }
        else if (mcj::ends_with(a, ".java")) java_files.push_back(a);
        else if (mcj::ends_with(a, ".kt")) kt_files.push_back(a);
        else bin_inputs.push_back(a);
    }

    if (auto exit_code = resolve_aot_opts("mcj aot", opt_specs, opts)) return *exit_code;
    if (!validate_no_link_opts("mcj aot", opts)) return 2;
    if (java_files.empty() && kt_files.empty() && bin_inputs.empty()) {
        std::cerr << "mcj aot: no input .java/.kt/.class/.jar/.dex/.apk/directory specified\n";
        return 1;
    }
    if (opts.output_path.empty()) {
        if (opts.emit_llvm_only) {
            opts.output_path = "a.out.ll";
        } else if (opts.no_link) {
            opts.output_path = "mcj_aot_objs";
        } else if (opts.target == "windows-x86_64") {
            opts.output_path = opts.shared_lib ? "mcj_app.dll" : "a.exe";
        } else {
            opts.output_path = opts.shared_lib ? "libmcj_app.so" : "a.out";
        }
    }
    if (opts.no_link) {
        while (opts.output_path.size() > 1 && opts.output_path.back() == '/') {
            opts.output_path.pop_back();
        }
    }

    const bool plugin = !opts.plugin_hosts.empty();
    if (plugin && (opts.no_main || !opts.native_libs.empty() || !opts.link_args.empty())) {
        std::cerr << "mcj aot: --no-main, --native-lib, and --link-arg cannot be used with --plugin-host\n";
        return 1;
    }
    if (!sealed_plugins.empty() && (opts.allow_plugins || plugin || opts.shared_lib ||
                                    bake_mode != mcj::AotBakeMode::Auto)) {
        std::cerr << "mcj aot: --seal-plugins requires a closed-world executable without bake overrides\n";
        return 1;
    }
    if (opts.allow_plugins || plugin || !opts.host_manifest.empty()) {
        if (opts.target != "host" || opts.opt_flags.thinlto || opts.emit_llvm_only ||
            opts.allow_plugins == plugin || opts.shared_lib != plugin) {
            std::cerr << "mcj aot: use --open-world [--open-pkg PREFIX] or --shared --plugin-host PATH; "
                         "requires native host link without ThinLTO\n";
            return 1;
        }
        if (opts.host_manifest.empty()) {
            opts.host_manifest = plugin ? fs::path(opts.output_path).replace_extension(".mcjhost").string()
                                        : opts.output_path + ".mcjhost";
        }
        const auto manifest = fs::absolute(opts.host_manifest).lexically_normal();
        if (manifest == fs::absolute(opts.output_path).lexically_normal()) {
            std::cerr << "mcj aot: manifest must not overwrite output\n";
            return 1;
        }
        for (const auto& parent : opts.plugin_hosts) {
            if (parent.empty() || manifest == fs::absolute(parent).lexically_normal()) {
                std::cerr << "mcj aot: --plugin-host must name a distinct input manifest\n";
                return 1;
            }
        }
        if (opts.open_packages.empty()) {
            all_classes = true;
            shake_methods = false;
        }
    }

    mcj::AotLoadOptions load_opts;
    load_opts.bake_plugins = bake_plugins && !opts.allow_plugins && !plugin;
    load_opts.inputs = bin_inputs;
    load_opts.classpath = cp_entries;
    load_opts.main_class = opts.main_class;
    load_opts.keep_patterns = keep_patterns;
    load_opts.keep_annotations = keep_annotations;
    load_opts.all_classes = all_classes || opts.shared_lib;
    load_opts.tree_shake = !load_opts.all_classes;
    load_opts.shake_methods = shake_methods;
    load_opts.embed_resources = embed_resources;
    load_opts.target_java_version = release_version;

    if (!kt_files.empty()) {
        const char* njf_env = std::getenv("MCJ_NO_JAVA_FALLBACK");
        if (njf_env && std::string(njf_env) == "1") {
            std::cerr << "mcj aot: Kotlin (.kt) inputs require the Kotlin K2 runner (disabled by MCJ_NO_JAVA_FALLBACK=1)\n";
            return 1;
        }
        uint64_t nonce = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count()) ^
            (static_cast<uint64_t>(getpid()) << 20);
        std::string kt_out_dir = mcj::get_cache_dir() + "/aot-k2-" + mcj::hex64(nonce);
        struct TempDirGuard {
            std::string path;
            ~TempDirGuard() {
                if (!path.empty()) {
                    std::error_code ec;
                    fs::remove_all(path, ec);
                }
            }
        } dir_guard{kt_out_dir};
        std::string stdlib_jar;
        if (!run_k2_cli(kt_files, java_files, cp_entries, {}, use_android, android_sdk, api_level, kt_out_dir, &stdlib_jar)) {
            return 1;
        }
        if (!stdlib_jar.empty()) load_opts.classpath.push_back(stdlib_jar);
        std::error_code ec;
        for (const auto& entry : fs::recursive_directory_iterator(kt_out_dir, ec)) {
            if (entry.is_regular_file() && mcj::ends_with(entry.path().string(), ".class")) {
                std::vector<uint8_t> b;
                if (mcj::read_file_bytes(entry.path().string(), b)) {
                    load_opts.memory_classes.push_back(std::move(b));
                }
            }
        }
        if (!java_files.empty()) {
            std::vector<std::string> java_cp = cp_entries;
            java_cp.push_back(kt_out_dir);
            std::vector<mcj::EmittedClass> emitted;
            if (!compile_sources_in_memory(java_files, java_cp, use_android, android_sdk, api_level, emitted)) {
                return 1;
            }
            for (auto& ec_cls : emitted) load_opts.memory_classes.push_back(std::move(ec_cls.bytes));
        }
    } else if (!java_files.empty()) {
        std::vector<mcj::EmittedClass> emitted;
        if (!compile_sources_in_memory(java_files, cp_entries, use_android, android_sdk, api_level, emitted)) {
            return 1;
        }
        load_opts.memory_classes.reserve(emitted.size());
        for (auto& ec : emitted) load_opts.memory_classes.push_back(std::move(ec.bytes));
    }

    mcj::AotProgram program;
    std::unordered_set<std::string> jmod_classes;
    std::unordered_map<std::string, std::string> jmod_native_callers;
    size_t jmod_loaded = 0;
    mcj::AotLoadExtra load_extra;
    load_extra.jdk_home = jdk_home;
    load_extra.sealed_plugins = std::move(sealed_plugins);
    load_extra.bake_mode = load_opts.bake_plugins ? bake_mode : mcj::AotBakeMode::Disabled;
    if (!jdk_home.empty()) {
        load_extra.jmod_classes_out = &jmod_classes;
        load_extra.jmod_native_callers_out = &jmod_native_callers;
        load_extra.jmod_classes_loaded_out = &jmod_loaded;
    }
    std::string err;
    if (!mcj::load_aot_program(load_opts, load_extra, program, err)) {
        std::cerr << "mcj aot: " << err << "\n";
        return 1;
    }
    for (const auto& w : program.warnings) {
        if (verbose || mcj::starts_with(w, "baked-plugins: retaining ")) {
            std::cerr << "[mcj aot] warning: " << w << "\n";
        }
    }
    if (opts.stats || verbose) {
        std::cerr << "[mcj aot] loaded " << program.load_stats.classes_kept << "/"
                  << program.load_stats.total_classes_scanned << " classes (pruned "
                  << program.load_stats.classes_pruned;
        if (jmod_loaded > 0) {
            std::cerr << ", jmod " << jmod_classes.size() << "/" << jmod_loaded;
        }
        std::cerr << ", resources "
                  << program.load_stats.resources_embedded << ", main="
                  << (program.main_class.empty() ? "<none>" : mcj::slash_to_dot(program.main_class))
                  << ") in " << program.load_stats.load_ms << " ms\n";
    }

    if (opts.main_class.empty() && !program.main_class.empty()) {
        opts.main_class = program.main_class;
    }

#if __has_include("native/aot_types.h")
    opts.gc_mode = gc_mode;
    opts.jobs = jobs;
    opts.max_classes_per_tu = max_classes_per_tu;
    opts.max_loc_per_tu = max_loc_per_tu;
    opts.no_obj_cache = no_obj_cache;
    opts.all_classes = all_classes || opts.shared_lib;
    // With --no-resources the loader still supplies the sealed service index
    // needed by the system ClassLoader, but no unrelated resources.
    opts.embed_resources = embed_resources || !load_extra.sealed_plugins.empty();
    opts.keep_patterns = keep_patterns;
    opts.keep_annotations = keep_annotations;
    opts.classpath = cp_entries;
    opts.verbose = verbose;
    mcj::AotCompileExtra compile_extra;
    compile_extra.jdk_home = jdk_home;
    if (!jmod_classes.empty()) {
        compile_extra.jmod_classes = &jmod_classes;
        compile_extra.jmod_native_callers = &jmod_native_callers;
    }
    if (!mcj::compile_program_to_native(program, opts, compile_extra, err)) {
        std::cerr << "mcj aot: " << err << "\n";
        return 1;
    }
#else
    (void)gc_mode;
    (void)jobs;
    (void)max_classes_per_tu;
    (void)max_loc_per_tu;
    (void)no_obj_cache;
    // Pre-merge compatibility path until compile_program_to_native lands from aot_compiler
    std::vector<std::vector<uint8_t>> class_bufs = std::move(load_opts.memory_classes);
    for (const auto& inp : bin_inputs) {
        std::error_code ec;
        if (fs::is_directory(inp, ec)) {
            for (const auto& entry : fs::recursive_directory_iterator(inp, ec)) {
                if (entry.is_regular_file() && mcj::ends_with(entry.path().string(), ".class")) {
                    std::vector<uint8_t> b;
                    if (mcj::read_file_bytes(entry.path().string(), b)) class_bufs.push_back(std::move(b));
                }
            }
        } else if (mcj::ends_with(inp, ".jar") || mcj::ends_with(inp, ".zip")) {
            mcj::ZipArchive z;
            if (z.open_file(inp)) {
                for (const auto& e : z.entries()) {
                    if (mcj::ends_with(e.name, ".class") && !mcj::ends_with(e.name, "module-info.class")) {
                        std::vector<uint8_t> b;
                        if (z.extract_entry(e, b)) class_bufs.push_back(std::move(b));
                    }
                }
            }
        } else {
            std::vector<uint8_t> b;
            if (mcj::read_file_bytes(inp, b)) class_bufs.push_back(std::move(b));
        }
    }
    if (!mcj::compile_classes_to_native(class_bufs, opts, err)) {
        std::cerr << "mcj aot: " << err << "\n";
        return 1;
    }
#endif

    if (opts.stats) {
        std::cerr << "[mcj aot] total " << total_t.elapsed_ms() << " ms\n";
    }
    return 0;
}

int run_dex_subcommand(int argc, char** argv) {
    mcj::Timer total_t;
    std::string out_dex = "classes.dex";
    std::vector<std::string> inputs;
    bool stats = false;

    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if ((a == "-o" || a == "--output") && i + 1 < argc) out_dex = argv[++i];
        else if (a == "--stats") stats = true;
        else if (a == "-h" || a == "--help") { print_usage(); return 0; }
        else inputs.push_back(a);
    }
    if (inputs.empty()) {
        std::cerr << "mcj dex: no input .class/.jar/directory specified\n";
        return 1;
    }

    std::vector<std::vector<uint8_t>> class_bufs;
    for (const auto& inp : inputs) {
        std::error_code ec;
        if (fs::is_directory(inp, ec)) {
            for (const auto& entry : fs::recursive_directory_iterator(inp, ec)) {
                if (entry.is_regular_file() && mcj::ends_with(entry.path().string(), ".class")) {
                    std::vector<uint8_t> b;
                    if (mcj::read_file_bytes(entry.path().string(), b)) class_bufs.push_back(std::move(b));
                }
            }
        } else if (mcj::ends_with(inp, ".jar") || mcj::ends_with(inp, ".zip")) {
            mcj::ZipArchive z;
            if (z.open_file(inp)) {
                for (const auto& e : z.entries()) {
                    if (e.is_directory() || !mcj::ends_with(e.name, ".class")) continue;
                    if (e.name == "module-info.class" || mcj::ends_with(e.name, "/module-info.class")) continue;
                    if (mcj::starts_with(e.name, "META-INF/versions/")) continue;
                    std::vector<uint8_t> b;
                    if (z.extract_entry(e, b) && !b.empty()) class_bufs.push_back(std::move(b));
                }
            }
        } else {
            std::vector<uint8_t> b;
            if (mcj::read_file_bytes(inp, b)) class_bufs.push_back(std::move(b));
            else {
                std::cerr << "mcj dex: cannot read " << inp << "\n";
                return 1;
            }
        }
    }

    std::vector<std::vector<uint8_t>> shards;
    std::string err;
    if (!mcj::compile_classes_to_multi_dex(class_bufs, shards, 65000, &err) || shards.empty()) {
        std::cerr << "mcj dex: " << (err.empty() ? "failed to compile classes to DEX" : err) << "\n";
        return 1;
    }

    std::error_code ec;
    bool out_is_dir = (!out_dex.empty() && out_dex.back() == '/') || fs::is_directory(out_dex, ec);
    std::string stem = mcj::ends_with(out_dex, ".dex") ? out_dex.substr(0, out_dex.size() - 4) : out_dex;
    bool treat_as_dir = out_is_dir || (shards.size() > 1 && !mcj::ends_with(out_dex, ".dex"));
    if (treat_as_dir) fs::create_directories(out_dex, ec);

    size_t total_bytes = 0;
    std::string first_path, last_path;
    for (size_t k = 0; k < shards.size(); ++k) {
        std::string shard_path;
        if (treat_as_dir) {
            std::string name = (k == 0) ? "classes.dex" : ("classes" + std::to_string(k + 1) + ".dex");
            shard_path = (fs::path(out_dex) / name).string();
        } else if (shards.size() == 1) {
            shard_path = out_dex;
        } else {
            shard_path = (k == 0) ? out_dex : (stem + std::to_string(k + 1) + ".dex");
        }
        if (!mcj::write_file_bytes(shard_path, shards[k])) {
            std::cerr << "mcj dex: failed to write " << shard_path << "\n";
            return 1;
        }
        total_bytes += shards[k].size();
        if (k == 0) first_path = shard_path;
        last_path = shard_path;
    }
    if (stats) {
        if (shards.size() == 1) {
            std::cerr << "[mcj dex] " << class_bufs.size() << " classes -> " << first_path
                      << " (" << total_bytes << " bytes) in " << total_t.elapsed_ms() << " ms\n";
        } else {
            std::cerr << "[mcj dex] " << class_bufs.size() << " classes -> " << shards.size()
                      << " shards (" << first_path << " .. " << last_path << ", "
                      << total_bytes << " bytes) in " << total_t.elapsed_ms() << " ms\n";
        }
    }
    return 0;
}

int run_build_subcommand(int argc, char** argv) {
    mcj::AndroidBuildOptions opts;
    opts.project_dir = ".";
    bool got_dir = false;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--debug") opts.variant = "debug";
        else if (a == "--release") opts.variant = "release";
        else if (a == "--no-dex") opts.emit_dex = false;
        else if (a == "--dex") opts.emit_dex = true;
        else if (a == "--clean") opts.clean = true;
        else if (a == "--clean-global-cache") opts.clean_global_cache = true;
        else if (a == "--check") opts.check_only = true;
        else if (a == "-q" || a == "--quiet") opts.quiet = true;
        else if (a == "--offline") opts.offline = true;
        else if (a == "--no-java-fallback") setenv("MCJ_NO_JAVA_FALLBACK", "1", 1);
        else if (a == "--bump-version") opts.bump_version = true;
        else if (a == "--version-code" && i + 1 < argc) opts.version_code = std::atoi(argv[++i]);
        else if (a == "--version-name" && i + 1 < argc) opts.version_name = argv[++i];
        else if (a == "--stats") opts.stats = true;
        else if (a == "--apk" && i + 1 < argc) { opts.apk_out = argv[++i]; opts.emit_dex = true; }
        else if (a == "--abi" || mcj::starts_with(a, "--abi=")) {
            std::string val;
            if (a == "--abi") {
                if (i + 1 >= argc) {
                    std::cerr << "mcj build: --abi requires a comma-separated ABI list\n";
                    return 1;
                }
                val = argv[++i];
            } else {
                val = a.substr(6);
            }
            bool got_any = false;
            for (const auto& tok : mcj::split_string(val, ',')) {
                std::string t = mcj::trim(tok);
                if (!t.empty()) {
                    opts.abi_filters.push_back(std::move(t));
                    got_any = true;
                }
            }
            if (!got_any) {
                std::cerr << "mcj build: --abi requires at least one non-empty ABI name\n";
                return 1;
            }
        }
        else if ((a == "-o" || a == "-d") && i + 1 < argc) opts.out_dir = argv[++i];
        else if (a == "-h" || a == "--help") { print_usage(); return 0; }
        else if (!got_dir) { opts.project_dir = a; got_dir = true; }
    }
    return mcj::build_android_project(opts);
}

int run_test_subcommand(int argc, char** argv) {
    mcj::AndroidTestOptions opts;
    opts.project_dir = ".";
    bool got_dir = false;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--filter" && i + 1 < argc) opts.filter = argv[++i];
        else if (a == "--compile-only") opts.compile_only = true;
        else if (a == "--clean") opts.clean = true;
        else if (a == "-q" || a == "--quiet") opts.quiet = true;
        else if (a == "--offline") opts.offline = true;
        else if (a == "--stats") opts.stats = true;
        else if (mcj::starts_with(a, "-D")) opts.jvm_props.push_back(a);
        else if (a == "-h" || a == "--help") { print_usage(); return 0; }
        else if (!got_dir) { opts.project_dir = a; got_dir = true; }
    }
    return mcj::run_android_tests(opts);
}

int run_lint_subcommand(int argc, char** argv) {
    mcj::AndroidLintOptions opts;
    opts.project_dir = ".";
    bool got_dir = false;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--strict") opts.strict = true;
        else if (a == "--sdk-lint") opts.sdk_lint = true;
        else if (a == "-h" || a == "--help") { print_usage(); return 0; }
        else if (!got_dir) { opts.project_dir = a; got_dir = true; }
    }
    return mcj::run_android_lint(opts);
}

int run_repack_subcommand(int argc, char** argv) {
    mcj::ApkRepackOptions opts;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if ((a == "-o" || a == "--out") && i + 1 < argc) opts.out_apk = argv[++i];
        else if (a == "--base" && i + 1 < argc) opts.base_apk = argv[++i];
        else if (a == "--replace" && i + 1 < argc) {
            std::string spec = argv[++i];
            size_t eq = spec.find('=');
            if (eq == std::string::npos || eq == 0) {
                std::cerr << "mcj repack: invalid --replace spec (expected apk_path=disk_path[:stored|:deflated]): " << spec << "\n";
                return 2;
            }
            mcj::ApkRepackReplace r;
            r.apk_path = spec.substr(0, eq);
            std::string rhs = spec.substr(eq + 1);
            if (mcj::ends_with(rhs, ":stored")) {
                r.disk_path = rhs.substr(0, rhs.size() - 7);
                r.compress_mode = 0;
            } else if (mcj::ends_with(rhs, ":deflated")) {
                r.disk_path = rhs.substr(0, rhs.size() - 9);
                r.compress_mode = 8;
            } else {
                r.disk_path = rhs;
            }
            opts.replace_files.push_back(std::move(r));
        } else if (a == "--replace-dir" && i + 1 < argc) {
            std::string spec = argv[++i];
            size_t eq = spec.find('=');
            if (eq == std::string::npos || eq == 0) {
                std::cerr << "mcj repack: invalid --replace-dir spec (expected apk_prefix=disk_dir): " << spec << "\n";
                return 2;
            }
            opts.replace_dirs.emplace_back(spec.substr(0, eq), spec.substr(eq + 1));
        } else if (a == "--version-code" && i + 1 < argc) {
            opts.version_code = std::atoi(argv[++i]);
        } else if (a == "--version-name" && i + 1 < argc) {
            opts.version_name = argv[++i];
        } else if (a == "--abi" && i + 1 < argc) {
            std::string s = argv[++i];
            size_t start = 0;
            while (start <= s.size()) {
                size_t comma = s.find(',', start);
                std::string tok = (comma == std::string::npos) ? s.substr(start) : s.substr(start, comma - start);
                if (!tok.empty()) opts.abi_filters.push_back(tok);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        } else if (a == "--min-sdk" && i + 1 < argc) {
            opts.min_sdk = std::atoi(argv[++i]);
        } else if (a == "--android-sdk" && i + 1 < argc) {
            opts.sdk_dir = argv[++i];
        } else if (a == "--keystore" && i + 1 < argc) {
            opts.keystore_path = argv[++i];
        } else if (a == "--ks-pass" && i + 1 < argc) {
            opts.keystore_pass = argv[++i];
        } else if (a == "--key-alias" && i + 1 < argc) {
            opts.key_alias = argv[++i];
        } else if (a == "--key-pass" && i + 1 < argc) {
            opts.key_pass = argv[++i];
        } else if (a == "--no-java-fallback") {
            opts.no_java_fallback = true;
        } else if (a == "-q" || a == "--quiet") {
            opts.quiet = true;
        } else if (a == "-h" || a == "--help") {
            print_usage();
            return 0;
        } else if (a[0] != '-' && opts.base_apk.empty()) {
            opts.base_apk = a;
        } else {
            std::cerr << "mcj repack: unknown option: " << a << "\n";
            return 2;
        }
    }
    if (opts.base_apk.empty() || opts.out_apk.empty()) {
        std::cerr << "Usage: mcj repack <base.apk> -o <out.apk> [options]\n";
        return 2;
    }
    std::string err;
    if (!mcj::repack_apk(opts, err)) {
        std::cerr << "mcj repack: " << err << "\n";
        return 1;
    }
    return 0;
}

std::string format_diagnostics_string(const mcj::Diagnostics& diag) {
    std::ostringstream oss;
    for (const auto& d : diag.items) {
        if (!d.file.empty()) {
            oss << d.file;
            if (d.line > 0) {
                oss << ":" << d.line;
                if (d.col > 0) oss << ":" << d.col;
            }
            oss << ": ";
        }
        oss << (d.is_warning ? "warning: " : "error: ") << d.message << "\n";
    }
    return oss.str();
}

std::string format_cp_stats_suffix(const mcj::Classpath& cp) {
    std::ostringstream oss;
    oss << cp.class_count() << " cls";
    if (cp.worker_cache_reused()) {
        oss << ", sidx=" << (cp.using_super_index() ? "reuse" : "mem-reuse");
        if (cp.using_super_index()) oss << ", dec=" << cp.decoded_class_count();
    } else if (cp.using_super_index()) {
        oss << ", sidx=" << (cp.super_index_hit() ? "hit" : "build")
            << ", dec=" << cp.decoded_class_count();
    }
    return oss.str();
}

std::string resolve_job_path(const std::string& p, const std::string& job_cwd) {
    if (p.empty()) return p;
    fs::path fp(p);
    if (fp.is_relative() && !job_cwd.empty()) {
        return (fs::path(job_cwd) / fp).lexically_normal().string();
    }
    return fp.lexically_normal().string();
}

bool tokenize_worker_line(const std::string& line, std::vector<std::string>& out, std::string& err) {
    out.clear();
    std::string cur;
    bool in_tok = false;
    char quote = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (quote == '\'') {
            if (c == '\'') quote = 0;
            else cur.push_back(c);
        } else if (quote == '"') {
            if (c == '"') {
                quote = 0;
            } else if (c == '\\' && i + 1 < line.size()) {
                char nxt = line[i + 1];
                if (nxt == '"' || nxt == '\\' || nxt == '$' || nxt == '`') {
                    cur.push_back(nxt);
                    ++i;
                } else {
                    cur.push_back(c);
                }
            } else {
                cur.push_back(c);
            }
        } else {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                if (in_tok) {
                    out.push_back(std::move(cur));
                    cur.clear();
                    in_tok = false;
                }
            } else if (c == '\'' || c == '"') {
                quote = c;
                in_tok = true;
            } else if (c == '\\' && i + 1 < line.size()) {
                cur.push_back(line[++i]);
                in_tok = true;
            } else {
                cur.push_back(c);
                in_tok = true;
            }
        }
    }
    if (quote != 0) {
        err = "mcj --worker: unterminated quote in request line\n";
        return false;
    }
    if (in_tok) out.push_back(std::move(cur));
    return true;
}

bool expand_worker_args(const std::vector<std::string>& raw_args,
                        const std::string& job_cwd,
                        std::vector<std::string>& out,
                        std::string& err) {
    out.clear();
    for (const auto& a : raw_args) {
        if (!a.empty() && a[0] == '@' && a.size() > 1) {
            std::string arg_path = resolve_job_path(a.substr(1), job_cwd);
            std::string content;
            if (!mcj::read_file_string(arg_path, content)) {
                err = "mcj: failed to read argfile: " + arg_path + "\n";
                return false;
            }
            std::string cur;
            char quote = 0;
            for (char c : content) {
                if (quote) {
                    if (c == quote) quote = 0;
                    else cur.push_back(c);
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                    if (!cur.empty()) {
                        out.push_back(std::move(cur));
                        cur.clear();
                    }
                } else {
                    cur.push_back(c);
                }
            }
            if (!cur.empty()) out.push_back(std::move(cur));
        } else {
            out.push_back(a);
        }
    }
    return true;
}

int compile_java_request(const std::vector<std::string>& raw_args,
                         const std::string& initial_cwd,
                         const std::unordered_map<std::string, std::string>& job_env,
                         mcj::Classpath& persistent_cp,
                         std::string& out_buf,
                         std::string& err_buf) {
    mcj::Timer total_timer;
    out_buf.clear();
    err_buf.clear();

    struct SourceClassResetGuard {
        mcj::Classpath& cp;
        ~SourceClassResetGuard() { cp.clear_source_classes(); }
    } reset_guard{persistent_cp};

    std::error_code ec;
    const std::string base_cwd = initial_cwd.empty() ? fs::current_path(ec).string() : initial_cwd;
    std::string job_cwd = base_cwd;

    // Pre-scan --cwd so @argfile paths resolve relative to it if passed in line worker mode
    for (size_t i = 0; i + 1 < raw_args.size(); ++i) {
        if (raw_args[i] == "--cwd") {
            job_cwd = resolve_job_path(raw_args[i + 1], base_cwd);
        }
    }

    std::vector<std::string> args;
    if (!expand_worker_args(raw_args, job_cwd, args, err_buf)) {
        return 1;
    }

    auto env_get = [&](const char* key) -> std::string {
        auto it = job_env.find(key);
        if (it != job_env.end()) return it->second;
        if (const char* v = std::getenv(key)) return v;
        return {};
    };

    std::string out_dir = ".";
    std::string dex_out;
    bool write_classes = true;
    bool use_android = true;
    bool show_stats = false;
    int api_level = 0;
    std::string android_sdk;
    mcj::ClasspathOptions cp_opts;
    std::vector<std::string> cp_entries;
    std::vector<std::string> java_files;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") {
            out_buf = "mcj persistent Java worker (--worker=line | --worker=pool)\n";
            return 0;
        }
        if (a == "-v" || a == "--version" || a == "-version") {
            out_buf = "mcj 0.4.0\n";
            return 0;
        }
        if (a == "--cwd" && i + 1 < args.size()) {
            job_cwd = resolve_job_path(args[++i], base_cwd);
        } else if (a == "-d" && i + 1 < args.size()) {
            out_dir = args[++i];
        } else if ((a == "-cp" || a == "-classpath" || a == "--class-path") && i + 1 < args.size()) {
            cp_entries.push_back(args[++i]);
        } else if (a == "--super-index") {
            cp_opts.super_index = mcj::SuperIndexMode::FORCE;
        } else if (a == "--no-super-index") {
            cp_opts.super_index = mcj::SuperIndexMode::DISABLE;
        } else if (a == "--no-cache") {
            cp_opts.no_cache = true;
        } else if (a == "--android-sdk" && i + 1 < args.size()) {
            android_sdk = resolve_job_path(args[++i], job_cwd);
        } else if (a == "--api" && i + 1 < args.size()) {
            api_level = std::atoi(args[++i].c_str());
        } else if (a == "--no-android") {
            use_android = false;
        } else if (a == "--no-java-fallback") {
            continue;
        } else if (a == "--dex" && i + 1 < args.size()) {
            dex_out = args[++i];
        } else if (a == "--dex-only" && i + 1 < args.size()) {
            dex_out = args[++i];
            write_classes = false;
        } else if (a == "--stats") {
            show_stats = true;
        } else if (a == "-source" || a == "-target" || a == "-release" || a == "-encoding" ||
                   a == "-sourcepath" || a == "-bootclasspath") {
            if (i + 1 < args.size()) ++i;
        } else if (mcj::starts_with(a, "-g") || mcj::starts_with(a, "-X") ||
                   mcj::starts_with(a, "-J") || a == "-nowarn" || a == "-deprecation" ||
                   a == "-parameters" || a == "-proc:none") {
            continue;
        } else if (a == "--native" || mcj::ends_with(a, ".kt")) {
            err_buf = "mcj --worker: only Java -> .class/.dex compilation is supported in persistent worker mode\n";
            return 2;
        } else if (mcj::ends_with(a, ".java")) {
            java_files.push_back(resolve_job_path(a, job_cwd));
        } else {
            std::string candidate = resolve_job_path(a, job_cwd);
            if (fs::is_directory(candidate, ec)) {
                for (const auto& entry : fs::recursive_directory_iterator(candidate, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    std::string p = entry.path().string();
                    if (mcj::ends_with(p, ".java")) java_files.push_back(std::move(p));
                }
            } else {
                err_buf = "mcj: unknown option or input: " + a + "\n";
                return 1;
            }
        }
    }

    if (java_files.empty()) {
        err_buf = "mcj: no source files specified\n";
        return 1;
    }

    out_dir = resolve_job_path(out_dir, job_cwd);
    if (!dex_out.empty()) dex_out = resolve_job_path(dex_out, job_cwd);

    cp_opts.base_dir = job_cwd;
    if (auto it = job_env.find("MCJ_CACHE_DIR"); it != job_env.end() && !it->second.empty()) {
        cp_opts.cache_dir = resolve_job_path(it->second, job_cwd);
    }
    if (auto it = job_env.find("JAVA_HOME"); it != job_env.end() && !it->second.empty()) {
        cp_opts.java_home = resolve_job_path(it->second, job_cwd);
    }

    std::vector<std::string> full_cp = cp_entries;
    if (use_android) {
        if (android_sdk.empty()) {
            std::string ah = env_get("ANDROID_HOME");
            if (ah.empty()) ah = env_get("ANDROID_SDK_ROOT");
            android_sdk = ah.empty() ? mcj::detect_android_sdk() : resolve_job_path(ah, job_cwd);
        }
        std::string ajar = mcj::find_android_jar(android_sdk, api_level);
        if (!ajar.empty()) full_cp.push_back(std::move(ajar));
    }

    mcj::Diagnostics diag;

    // 1. Validate/reuse persistent Classpath
    mcj::Timer t_cp;
    persistent_cp.prepare_for_request(full_cp, /*append_jdk_stdlib=*/true, cp_opts);
    double ms_cp = t_cp.elapsed_ms();

    // 2. Parse Java sources in parallel
    mcj::Timer t_parse;
    size_t total_files = java_files.size();
    std::vector<std::unique_ptr<mcj::CompilationUnit>> units(total_files);
    std::vector<mcj::Diagnostics> per_file_diag(total_files);
    mcj::parallel_for(total_files, [&](size_t i) {
        std::string src;
        if (!mcj::read_file_string(java_files[i], src)) {
            per_file_diag[i].error(java_files[i], 0, 0, "failed to read source file");
            return;
        }
        units[i] = mcj::parse_java(java_files[i], src, per_file_diag[i]);
    });
    for (auto& d : per_file_diag) {
        for (auto& item : d.items) diag.items.push_back(std::move(item));
    }
    if (diag.has_errors()) {
        err_buf = format_diagnostics_string(diag);
        return 1;
    }
    double ms_parse = t_parse.elapsed_ms();

    // 3. Semantic analysis & lowering
    mcj::Timer t_sema;
    std::vector<std::unique_ptr<mcj::ClassDecl>> extra_classes;
    std::vector<std::pair<std::string, mcj::ClassDecl*>> all_classes;
    if (!mcj::analyze_java(units, persistent_cp, extra_classes, all_classes, diag)) {
        err_buf = format_diagnostics_string(diag);
        return 1;
    }
    double ms_sema = t_sema.elapsed_ms();

    // 4. Emit .class bytecode in parallel
    mcj::Timer t_emit;
    std::vector<mcj::EmittedClass> emitted(all_classes.size());
    std::vector<mcj::Diagnostics> emit_diags(all_classes.size());
    mcj::parallel_for(all_classes.size(), [&](size_t i) {
        mcj::emit_class_file(*all_classes[i].second, all_classes[i].first, persistent_cp, emitted[i], emit_diags[i]);
    });
    for (auto& d : emit_diags) {
        for (auto& item : d.items) diag.items.push_back(std::move(item));
    }
    if (diag.has_errors()) {
        err_buf = format_diagnostics_string(diag);
        return 1;
    }

    if (write_classes) {
        std::vector<uint8_t> write_ok(emitted.size(), 1);
        mcj::parallel_for(emitted.size(), [&](size_t i) {
            std::string path = out_dir + "/" + emitted[i].internal_name + ".class";
            if (!mcj::write_file_bytes(path, emitted[i].bytes)) {
                write_ok[i] = 0;
            }
        });
        for (size_t i = 0; i < emitted.size(); ++i) {
            if (!write_ok[i]) {
                err_buf = "mcj: failed to write class output: " + out_dir + "/" +
                          emitted[i].internal_name + ".class\n";
                return 1;
            }
        }
    }
    double ms_emit = t_emit.elapsed_ms();

    // 5. Optional DEX output
    double ms_dex = 0.0;
    if (!dex_out.empty()) {
        mcj::Timer t_dex;
        std::vector<std::vector<uint8_t>> bufs;
        bufs.reserve(emitted.size());
        for (const auto& ec_item : emitted) bufs.push_back(ec_item.bytes);
        std::vector<uint8_t> dex_bytes;
        if (!mcj::compile_classes_to_dex(bufs, dex_bytes) || !mcj::write_file_bytes(dex_out, dex_bytes)) {
            err_buf = "mcj: failed to write DEX output: " + dex_out + "\n";
            return 1;
        }
        ms_dex = t_dex.elapsed_ms();
    }

    if (!diag.items.empty()) {
        err_buf += format_diagnostics_string(diag);
    }
    if (show_stats) {
        std::ostringstream oss;
        oss << "[mcj] compiled " << total_files << " file(s) -> " << emitted.size()
            << " class(es) in " << total_timer.elapsed_ms() << " ms "
            << "(cp=" << ms_cp << "ms [" << format_cp_stats_suffix(persistent_cp) << "], "
            << "parse=" << ms_parse << "ms, sema=" << ms_sema << "ms, emit=" << ms_emit << "ms";
        if (!dex_out.empty()) oss << ", dex=" << ms_dex << "ms";
        oss << ")\n";
        err_buf += oss.str();
    }
    return 0;
}

bool read_exact_fd(int fd, uint8_t* dst, size_t n, bool& eof_at_start) {
    eof_at_start = false;
    size_t got = 0;
    while (got < n) {
        ssize_t r = ::read(fd, dst + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) {
            if (got == 0) eof_at_start = true;
            return false;
        }
        got += static_cast<size_t>(r);
    }
    return true;
}

bool write_all_fd(int fd, const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = ::write(fd, p + sent, n - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        sent += static_cast<size_t>(w);
    }
    return true;
}

inline uint32_t read_u32_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline void append_u32_be(std::string& dst, uint32_t v) {
    char b[4] = {
        static_cast<char>((v >> 24) & 0xFFU),
        static_cast<char>((v >> 16) & 0xFFU),
        static_cast<char>((v >> 8) & 0xFFU),
        static_cast<char>(v & 0xFFU),
    };
    dst.append(b, 4);
}

// Persistent worker speaking the mcj-nos pool --exec big-endian length-prefixed framing:
//   req  = field(field(cwd) + u32(env_count) + field("K=V")... + nul_terminated_argv_payload)
//   resp = field(u32(exit_code 0..255) + field(stdout) + stderr)
int run_pool_worker() {
    constexpr size_t kMaxFrame = 64U << 20;
    std::signal(SIGPIPE, SIG_IGN);
    mcj::Classpath persistent_cp;

    for (;;) {
        uint8_t len_hdr[4];
        bool eof_clean = false;
        if (!read_exact_fd(STDIN_FILENO, len_hdr, 4, eof_clean)) {
            return eof_clean ? 0 : 1;
        }
        uint32_t frame_len = read_u32_be(len_hdr);
        if (frame_len > kMaxFrame) return 1;

        std::vector<uint8_t> frame(frame_len);
        bool body_eof = false;
        if (frame_len > 0 && !read_exact_fd(STDIN_FILENO, frame.data(), frame_len, body_eof)) {
            return 1;
        }

        size_t pos = 0;
        auto take_u32 = [&](uint32_t& out) -> bool {
            if (pos + 4 > frame.size()) return false;
            out = read_u32_be(frame.data() + pos);
            pos += 4;
            return true;
        };
        auto take_field = [&](std::string& out) -> bool {
            uint32_t n = 0;
            if (!take_u32(n) || n > frame.size() - pos) return false;
            out.assign(reinterpret_cast<const char*>(frame.data() + pos), n);
            pos += n;
            return true;
        };

        std::string job_cwd;
        uint32_t env_count = 0;
        std::unordered_map<std::string, std::string> job_env;
        bool parse_ok = take_field(job_cwd) && take_u32(env_count);
        for (uint32_t i = 0; parse_ok && i < env_count; ++i) {
            std::string kv;
            if (!take_field(kv)) {
                parse_ok = false;
                break;
            }
            auto eq = kv.find('=');
            if (eq != std::string::npos && eq > 0) {
                job_env[kv.substr(0, eq)] = kv.substr(eq + 1);
            }
        }

        std::string out_buf;
        std::string err_buf;
        int rc = 2;
        if (!parse_ok) {
            err_buf = "mcj --worker=pool: malformed request frame\n";
        } else {
            std::string payload(reinterpret_cast<const char*>(frame.data() + pos), frame.size() - pos);
            std::vector<std::string> raw_args;
            if (payload.find('\0') != std::string::npos) {
                size_t p = 0;
                while (p < payload.size()) {
                    size_t nul = payload.find('\0', p);
                    if (nul == std::string::npos) {
                        raw_args.push_back(payload.substr(p));
                        break;
                    }
                    raw_args.push_back(payload.substr(p, nul - p));
                    p = nul + 1;
                }
            } else if (!mcj::trim(payload).empty()) {
                if (!tokenize_worker_line(payload, raw_args, err_buf)) {
                    raw_args.clear();
                }
            }
            if (err_buf.empty()) {
                rc = compile_java_request(raw_args, job_cwd, job_env, persistent_cp, out_buf, err_buf);
            }
        }

        uint32_t wire_rc = static_cast<uint32_t>(std::clamp(rc, 0, 255));
        if (8U + out_buf.size() + err_buf.size() > kMaxFrame) {
            size_t cap = kMaxFrame - 8U;
            if (out_buf.size() > cap) {
                out_buf.resize(cap);
                err_buf.clear();
            } else {
                err_buf.resize(cap - out_buf.size());
            }
        }
        std::string reply;
        reply.reserve(12U + out_buf.size() + err_buf.size());
        append_u32_be(reply, static_cast<uint32_t>(8U + out_buf.size() + err_buf.size()));
        append_u32_be(reply, wire_rc);
        append_u32_be(reply, static_cast<uint32_t>(out_buf.size()));
        reply.append(out_buf);
        reply.append(err_buf);
        if (!write_all_fd(STDOUT_FILENO, reply.data(), reply.size())) {
            return 1;
        }
    }
}

// Standalone stdin/stdout line worker:
//   req  = one command line per line (shell quotes & @argfiles supported)
//   resp = "RESULT <rc> <out_len> <err_len>\n<out_bytes><err_bytes>"
int run_line_worker() {
    std::signal(SIGPIPE, SIG_IGN);
    mcj::Classpath persistent_cp;
    std::unordered_map<std::string, std::string> empty_env;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (mcj::trim(line).empty()) continue;

        std::vector<std::string> raw_args;
        std::string out_buf;
        std::string err_buf;
        int rc = 2;
        if (tokenize_worker_line(line, raw_args, err_buf)) {
            rc = compile_java_request(raw_args, {}, empty_env, persistent_cp, out_buf, err_buf);
        }
        std::cout << "RESULT " << rc << " " << out_buf.size() << " " << err_buf.size() << "\n";
        if (!out_buf.empty()) std::cout.write(out_buf.data(), static_cast<std::streamsize>(out_buf.size()));
        if (!err_buf.empty()) std::cout.write(err_buf.data(), static_cast<std::streamsize>(err_buf.size()));
        std::cout.flush();
        if (!std::cout.good()) return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    mcj::Timer total_timer;

    if (argc < 2) {
        print_usage();
        return 1;
    }
    std::string sub = argv[1];
    if (sub == "dex") return run_dex_subcommand(argc, argv);
    if (sub == "build") return run_build_subcommand(argc, argv);
    if (sub == "test") return run_test_subcommand(argc, argv);
    if (sub == "lint") return run_lint_subcommand(argc, argv);
    if (sub == "repack") return run_repack_subcommand(argc, argv);
    if (sub == "aot") return run_aot_subcommand(argc, argv);
    if (sub == "--worker" || sub == "--worker=line") {
        if (argc != 2) {
            std::cerr << "mcj: --worker takes no additional positional arguments\n";
            return 2;
        }
        return run_line_worker();
    }
    if (sub == "--worker=pool") {
        if (argc != 2) {
            std::cerr << "mcj: --worker=pool takes no additional positional arguments\n";
            return 2;
        }
        return run_pool_worker();
    }
    if (mcj::starts_with(sub, "--worker=")) {
        std::cerr << "mcj: unknown worker mode: " << sub << " (expected --worker=line or --worker=pool)\n";
        return 2;
    }

    // Expand @argfiles
    std::vector<std::string> args = expand_cli_args(argc, argv, 1);

    std::string out_dir = ".";
    bool explicit_out_dir = false;
    std::string dex_out;
    std::string native_out;
    mcj::AotOptions aot_opts;
    std::vector<std::string_view> opt_specs;
    std::vector<std::string> aot_keep_patterns;
    std::vector<std::string> aot_keep_annotations;
    bool aot_all_classes = false;
    bool aot_shake_methods = mcj::AotLoadOptions{}.shake_methods;
    bool aot_embed_resources = true;
    int aot_release_version = 25;
    std::string aot_gc_mode = "stw";
    int aot_jobs = 0;
    int aot_max_classes_per_tu = 24;
    int aot_max_loc_per_tu = 3000;
    bool aot_no_obj_cache = false;
    bool aot_verbose = false;
    bool write_classes = true;
    bool use_android = true;
    bool show_stats = false;
    const char* njf_env = std::getenv("MCJ_NO_JAVA_FALLBACK");
    bool no_java_fallback = (njf_env && std::string(njf_env) == "1");
    int api_level = 0;
    std::string android_sdk;
    mcj::ClasspathOptions cp_opts;
    std::vector<std::string> cp_entries;
    std::vector<std::string> java_files;
    std::vector<std::string> kt_files;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        bool flag_ok = true;
        if (try_parse_aot_shared_flag(args, i, "mcj", aot_gc_mode, aot_jobs, aot_max_classes_per_tu,
                                      aot_max_loc_per_tu, aot_no_obj_cache, opt_specs, flag_ok)) {
            if (!flag_ok) return 1;
            continue;
        }
        if (a == "-h" || a == "--help") { print_usage(); return 0; }
        if (a == "-v" || a == "--version" || a == "-version") {
            std::cout << "mcj 0.4.0\n";
            return 0;
        }
        if (a == "-d" && i + 1 < args.size()) { out_dir = args[++i]; explicit_out_dir = true; }
        else if ((a == "-cp" || a == "-classpath" || a == "--class-path") && i + 1 < args.size()) {
            cp_entries.push_back(args[++i]);
        } else if (a == "--android-sdk" && i + 1 < args.size()) { android_sdk = args[++i]; }
        else if (a == "--api" && i + 1 < args.size()) { api_level = std::atoi(args[++i].c_str()); }
        else if (a == "--no-android") { use_android = false; }
        else if (a == "--no-java-fallback") { no_java_fallback = true; }
        else if (a == "--super-index") { cp_opts.super_index = mcj::SuperIndexMode::FORCE; }
        else if (a == "--no-super-index") { cp_opts.super_index = mcj::SuperIndexMode::DISABLE; }
        else if (a == "--no-cache") { cp_opts.no_cache = true; }
        else if (a == "--dex" && i + 1 < args.size()) { dex_out = args[++i]; }
        else if (a == "--dex-only" && i + 1 < args.size()) { dex_out = args[++i]; write_classes = false; }
        else if (a == "--native" && i + 1 < args.size()) { native_out = args[++i]; }
        else if (bool tgt_ok = true; try_parse_aot_target_flag(args, i, "mcj", aot_opts, tgt_ok)) {
            if (!tgt_ok) return 2;
        }
        else if (a == "--shared") { aot_opts.shared_lib = true; }
        else if (a == "--main" && i + 1 < args.size()) { aot_opts.main_class = args[++i]; }
        else if (a == "--keep" && i + 1 < args.size()) { aot_keep_patterns.push_back(args[++i]); }
        else if (bool ka_ok = true; try_parse_keep_annotated_flag(args, i, "mcj", aot_keep_annotations, ka_ok)) {
            if (!ka_ok) return 2;
        }
        else if (a == "--all-classes") { aot_all_classes = true; }
        else if (a == "--shake-methods") { aot_shake_methods = true; }
        else if (a == "--no-shake-methods") { aot_shake_methods = false; }
        else if (a == "--no-resources") { aot_embed_resources = false; }
        else if ((a == "--release-version" || a == "--java-version") && i + 1 < args.size()) {
            aot_release_version = std::atoi(args[++i].c_str());
        }
        else if (a == "--verbose") { aot_verbose = true; }
        else if (a == "--emit-llvm" || a == "--emit-ir") { aot_opts.emit_llvm_only = true; }
        else if (a == "--keep-ir") { aot_opts.keep_ir = true; }
        else if (a == "-O0") { aot_opts.opt_level = 0; }
        else if (a == "-O1") { aot_opts.opt_level = 1; }
        else if (a == "-O2") { aot_opts.opt_level = 2; }
        else if (a == "-O3") { aot_opts.opt_level = 3; }
        else if (a == "--stats") { show_stats = true; aot_opts.stats = true; }
        // Ignore common javac compat flags gracefully
        else if (a == "-source" || a == "-target" || a == "-release" || a == "-encoding" ||
                 a == "-sourcepath" || a == "-bootclasspath") {
            if (i + 1 < args.size()) ++i;
        } else if (mcj::starts_with(a, "-g") || mcj::starts_with(a, "-X") ||
                   mcj::starts_with(a, "-J") || a == "-nowarn" || a == "-deprecation" ||
                   a == "-parameters" || a == "-proc:none") {
            continue;
        } else if (mcj::ends_with(a, ".java")) {
            java_files.push_back(a);
        } else if (mcj::ends_with(a, ".kt")) {
            kt_files.push_back(a);
        } else if (fs::is_directory(a)) {
            std::error_code ec;
            for (const auto& entry : fs::recursive_directory_iterator(a, ec)) {
                if (!entry.is_regular_file()) continue;
                std::string p = entry.path().string();
                if (mcj::ends_with(p, ".java")) java_files.push_back(p);
                else if (mcj::ends_with(p, ".kt")) kt_files.push_back(p);
            }
        } else {
            std::cerr << "mcj: unknown option or input: " << a << "\n";
            return 1;
        }
    }

    if (aot_opts.no_link && native_out.empty()) {
        std::cerr << "mcj: --no-link requires --native <out>\n";
        return 2;
    }
    if (!native_out.empty() || !opt_specs.empty()) {
        if (auto exit_code = resolve_aot_opts("mcj", opt_specs, aot_opts)) return *exit_code;
    }
    if (!validate_no_link_opts("mcj", aot_opts)) return 2;
    if (java_files.empty() && kt_files.empty()) {
        std::cerr << "mcj: no source files specified\n";
        return 1;
    }

    // All Kotlin (.kt) inputs compile through the Kotlin K2 runner; Java compiles natively in C++.
    if (!kt_files.empty()) {
        if (no_java_fallback) {
            std::cerr << "mcj: Kotlin (.kt) compilation requires the Kotlin K2 runner "
                      << "(disabled by --no-java-fallback / MCJ_NO_JAVA_FALLBACK=1)\n";
            return 1;
        }
        bool use_temp_kt_dir = !native_out.empty() && !explicit_out_dir;
        std::string kt_out_dir = out_dir;
        struct TempDirGuard {
            std::string path;
            ~TempDirGuard() {
                if (!path.empty()) {
                    std::error_code ec;
                    fs::remove_all(path, ec);
                }
            }
        } dir_guard;
        if (use_temp_kt_dir) {
            uint64_t nonce = static_cast<uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count()) ^
                (static_cast<uint64_t>(getpid()) << 20);
            kt_out_dir = mcj::get_cache_dir() + "/cli-k2-aot-" + mcj::hex64(nonce);
            dir_guard.path = kt_out_dir;
        }
        std::string stdlib_jar;
        if (use_android && android_sdk.empty()) android_sdk = mcj::detect_android_sdk();
        if (!run_k2_cli(kt_files, java_files, cp_entries, {}, use_android, android_sdk, api_level, kt_out_dir, &stdlib_jar)) {
            return 1;
        }
        std::vector<mcj::EmittedClass> java_emitted;
        if (!java_files.empty()) {
            std::vector<std::string> java_cp = cp_entries;
            java_cp.push_back(kt_out_dir);
            if (!compile_sources_in_memory(java_files, java_cp, use_android, android_sdk, api_level, java_emitted,
                                           nullptr, nullptr, nullptr, nullptr, nullptr, cp_opts)) {
                return 1;
            }
            if (write_classes && !use_temp_kt_dir) {
                mcj::parallel_for(java_emitted.size(), [&](size_t i) {
                    std::string path = out_dir + "/" + java_emitted[i].internal_name + ".class";
                    mcj::write_file_bytes(path, java_emitted[i].bytes);
                });
            }
        }
        if (!dex_out.empty()) {
            std::vector<mcj::EmittedClass> extra;
            if (!write_classes || use_temp_kt_dir) extra = java_emitted;
            if (!emit_dex_from_dir(kt_out_dir, extra, dex_out)) return 1;
        }
        if (!native_out.empty()) {
            aot_opts.output_path = native_out;
            std::string aot_err;
            mcj::AotLoadOptions lopts;
            lopts.classpath = cp_entries;
            if (!stdlib_jar.empty()) lopts.classpath.push_back(stdlib_jar);
            lopts.main_class = aot_opts.main_class;
            lopts.keep_patterns = aot_keep_patterns;
            lopts.keep_annotations = aot_keep_annotations;
            lopts.all_classes = aot_all_classes || aot_opts.shared_lib;
            lopts.tree_shake = !lopts.all_classes;
            lopts.shake_methods = aot_shake_methods;
            lopts.embed_resources = aot_embed_resources;
            lopts.target_java_version = aot_release_version;
            std::error_code ec;
            for (const auto& entry : fs::recursive_directory_iterator(kt_out_dir, ec)) {
                if (entry.is_regular_file() && mcj::ends_with(entry.path().string(), ".class")) {
                    std::vector<uint8_t> b;
                    if (mcj::read_file_bytes(entry.path().string(), b)) {
                        lopts.memory_classes.push_back(std::move(b));
                    }
                }
            }
            for (auto& jc : java_emitted) lopts.memory_classes.push_back(jc.bytes);
            mcj::AotProgram program;
            if (!mcj::load_aot_program(lopts, program, aot_err)) {
                std::cerr << "mcj: native AOT load failed: " << aot_err << "\n";
                return 1;
            }
            aot_opts.gc_mode = aot_gc_mode;
            aot_opts.jobs = aot_jobs;
            aot_opts.max_classes_per_tu = aot_max_classes_per_tu;
            aot_opts.max_loc_per_tu = aot_max_loc_per_tu;
            aot_opts.no_obj_cache = aot_no_obj_cache;
            aot_opts.all_classes = aot_all_classes || aot_opts.shared_lib;
            aot_opts.embed_resources = aot_embed_resources;
            aot_opts.keep_patterns = aot_keep_patterns;
            aot_opts.keep_annotations = aot_keep_annotations;
            aot_opts.classpath = lopts.classpath;
            aot_opts.verbose = aot_verbose;
            if (aot_opts.main_class.empty() && !program.main_class.empty()) {
                aot_opts.main_class = program.main_class;
            }
            if (!mcj::compile_program_to_native(program, aot_opts, aot_err)) {
                std::cerr << "mcj: native AOT failed: " << aot_err << "\n";
                return 1;
            }
        }
        if (show_stats) {
            std::cerr << "[mcj/k2] compiled " << kt_files.size() << " .kt + " << java_files.size()
                      << " .java in " << total_timer.elapsed_ms() << " ms\n";
        }
        return 0;
    }

    mcj::Diagnostics diag;

    // 1. Load Classpath (bundled mmap .mcjsidx super-index or parallel .mcjidx cache)
    mcj::Timer t_cp;
    mcj::Classpath cp;
    std::vector<std::string> full_cp = cp_entries;
    if (use_android) {
        if (android_sdk.empty()) android_sdk = mcj::detect_android_sdk();
        std::string ajar = mcj::find_android_jar(android_sdk, api_level);
        if (!ajar.empty()) full_cp.push_back(std::move(ajar));
    }
    cp.load_entries(full_cp, /*append_jdk_stdlib=*/true, cp_opts);
    double ms_cp = t_cp.elapsed_ms();

    // 2. Read & Parse all Java files in parallel natively in C++!
    mcj::Timer t_parse;
    size_t total_files = java_files.size();
    std::vector<std::unique_ptr<mcj::CompilationUnit>> units(total_files);
    std::vector<mcj::Diagnostics> per_file_diag(total_files);

    mcj::parallel_for(total_files, [&](size_t i) {
        std::string src;
        if (!mcj::read_file_string(java_files[i], src)) {
            per_file_diag[i].error(java_files[i], 0, 0, "failed to read source file");
            return;
        }
        units[i] = mcj::parse_java(java_files[i], src, per_file_diag[i]);
    });
    for (auto& d : per_file_diag) {
        for (auto& item : d.items) diag.items.push_back(std::move(item));
    }
    if (diag.has_errors()) {
        diag.print_all();
        return 1;
    }
    double ms_parse = t_parse.elapsed_ms();

    // 3. Semantic analysis & lowering
    mcj::Timer t_sema;
    std::vector<std::unique_ptr<mcj::ClassDecl>> extra_classes;
    std::vector<std::pair<std::string, mcj::ClassDecl*>> all_classes;
    if (!mcj::analyze_java(units, cp, extra_classes, all_classes, diag)) {
        diag.print_all();
        return 1;
    }
    double ms_sema = t_sema.elapsed_ms();

    // 4. Emit .class bytecode in parallel!
    mcj::Timer t_emit;
    std::vector<mcj::EmittedClass> emitted(all_classes.size());
    std::vector<mcj::Diagnostics> emit_diags(all_classes.size());
    mcj::parallel_for(all_classes.size(), [&](size_t i) {
        mcj::emit_class_file(*all_classes[i].second, all_classes[i].first, cp, emitted[i], emit_diags[i]);
    });
    for (auto& d : emit_diags) {
        for (auto& item : d.items) diag.items.push_back(std::move(item));
    }
    if (diag.has_errors()) {
        diag.print_all();
        return 1;
    }

    if (write_classes && (native_out.empty() || explicit_out_dir)) {
        mcj::parallel_for(emitted.size(), [&](size_t i) {
            std::string path = out_dir + "/" + emitted[i].internal_name + ".class";
            mcj::write_file_bytes(path, emitted[i].bytes);
        });
    }
    double ms_emit = t_emit.elapsed_ms();

    // 5. Optional direct native DEX emission (skips d8!)
    double ms_dex = 0.0;
    if (!dex_out.empty()) {
        mcj::Timer t_dex;
        std::vector<std::vector<uint8_t>> bufs;
        bufs.reserve(emitted.size());
        for (auto& ec : emitted) bufs.push_back(ec.bytes);
        std::vector<uint8_t> dex_bytes;
        if (!mcj::compile_classes_to_dex(bufs, dex_bytes) || !mcj::write_file_bytes(dex_out, dex_bytes)) {
            std::cerr << "mcj: failed to write DEX output: " << dex_out << "\n";
            return 1;
        }
        ms_dex = t_dex.elapsed_ms();
    }

    // 6. Optional AOT native machine-code emission!
    double ms_aot = 0.0;
    if (!native_out.empty()) {
        mcj::Timer t_aot;
        aot_opts.output_path = native_out;
        std::string aot_err;
#if __has_include("native/aot_types.h")
        mcj::AotLoadOptions lopts;
        lopts.classpath = cp_entries;
        lopts.main_class = aot_opts.main_class;
        lopts.keep_patterns = aot_keep_patterns;
        lopts.keep_annotations = aot_keep_annotations;
        lopts.all_classes = aot_all_classes || aot_opts.shared_lib;
        lopts.tree_shake = !lopts.all_classes;
        lopts.shake_methods = aot_shake_methods;
        lopts.embed_resources = aot_embed_resources;
        lopts.target_java_version = aot_release_version;
        lopts.memory_classes.reserve(emitted.size());
        for (auto& ec : emitted) lopts.memory_classes.push_back(ec.bytes);
        mcj::AotProgram program;
        if (!mcj::load_aot_program(lopts, program, aot_err)) {
            std::cerr << "mcj: native AOT load failed: " << aot_err << "\n";
            return 1;
        }
        aot_opts.gc_mode = aot_gc_mode;
        aot_opts.jobs = aot_jobs;
        aot_opts.max_classes_per_tu = aot_max_classes_per_tu;
        aot_opts.max_loc_per_tu = aot_max_loc_per_tu;
        aot_opts.no_obj_cache = aot_no_obj_cache;
        aot_opts.all_classes = aot_all_classes || aot_opts.shared_lib;
        aot_opts.embed_resources = aot_embed_resources;
        aot_opts.keep_patterns = aot_keep_patterns;
        aot_opts.keep_annotations = aot_keep_annotations;
        aot_opts.classpath = cp_entries;
        aot_opts.verbose = aot_verbose;
        if (aot_opts.main_class.empty() && !program.main_class.empty()) {
            aot_opts.main_class = program.main_class;
        }
        if (!mcj::compile_program_to_native(program, aot_opts, aot_err)) {
            std::cerr << "mcj: native AOT failed: " << aot_err << "\n";
            return 1;
        }
#else
        (void)aot_gc_mode;
        (void)aot_keep_patterns;
        (void)aot_keep_annotations;
        (void)aot_all_classes;
        (void)aot_shake_methods;
        (void)aot_embed_resources;
        (void)aot_release_version;
        (void)aot_jobs;
        (void)aot_max_classes_per_tu;
        (void)aot_max_loc_per_tu;
        (void)aot_no_obj_cache;
        (void)aot_verbose;
        std::vector<std::vector<uint8_t>> bufs;
        bufs.reserve(emitted.size());
        for (auto& ec : emitted) bufs.push_back(ec.bytes);
        if (!mcj::compile_classes_to_native(bufs, aot_opts, aot_err)) {
            std::cerr << "mcj: native AOT failed: " << aot_err << "\n";
            return 1;
        }
#endif
        ms_aot = t_aot.elapsed_ms();
    }

    if (show_stats) {
        std::cerr << "[mcj] compiled " << total_files << " file(s) -> " << emitted.size()
                  << " class(es) in " << total_timer.elapsed_ms() << " ms "
                  << "(cp=" << ms_cp << "ms [" << format_cp_stats_suffix(cp) << "], "
                  << "parse=" << ms_parse << "ms, sema=" << ms_sema << "ms, emit=" << ms_emit << "ms";
        if (!dex_out.empty()) std::cerr << ", dex=" << ms_dex << "ms";
        if (!native_out.empty()) std::cerr << ", aot=" << ms_aot << "ms";
        std::cerr << ")\n";
    }
    return 0;
}
