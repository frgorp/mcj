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
#include "kotlin/kt_frontend.h"
#include "native/aot_compiler.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void print_usage() {
    std::cout <<
        "mcj (my crappy javac) v0.4 — standalone native Android Java/Kotlin -> .class, .dex, APK & AOT compiler\n"
        "\n"
        "Usage:\n"
        "  mcj [options] <source.java|source.kt ...>\n"
        "  mcj build <project-dir> [--debug|--release] [--no-dex] [--apk <out.apk>] [--bump-version] [--clean] [--check]\n"
        "  mcj test <project-dir> [--filter <pattern>] [--compile-only] [--clean] [-Dkey=value ...]\n"
        "  mcj lint <project-dir> [--strict] [--sdk-lint]\n"
        "  mcj dex <input.class|dir|jar ...> -o <classes.dex>\n"
        "  mcj aot <input.java|.kt|.class|.jar|dir ...> -o <out_bin> [--target host|android-arm64] [--shared] [--main <cls>]\n"
        "\n"
        "Options:\n"
        "  -d <dir>               Output directory for .class files (default: .)\n"
        "  -cp, -classpath <cp>   Colon-separated classpath (.jar, .aar, .jmod, or dirs)\n"
        "  --android-sdk <path>   Android SDK path (auto-detected from $ANDROID_HOME)\n"
        "  --api <level>          Android API level for android.jar (default: latest)\n"
        "  --no-android           Do not auto-load android.jar (use JDK stdlib)\n"
        "  --k2                   Force Kotlin .kt files through one-shot Kotlin K2 compiler\n"
        "  --dex <out.dex>        Emit Android classes.dex directly (skips d8!)\n"
        "  --dex-only <out.dex>   Emit only classes.dex (do not write .class files)\n"
        "  --native <out>         AOT-compile to native ELF binary (or .so with --shared)\n"
        "  --target <arch>        AOT target: host (default) or android-arm64 (NDK)\n"
        "  --shared               AOT-compile as shared library (.so) instead of executable\n"
        "  --main <class>         Explicit main class for AOT entry point\n"
        "  --emit-cpp             Write generated AOT C++ source instead of invoking C++ compiler\n"
        "  --keep-cpp             Keep generated intermediate .cpp file alongside AOT binary\n"
        "  -O0..-O3               AOT native optimization level (default: -O3)\n"
        "  --stats                Print phase timing breakdown\n"
        "  -v, --version          Show version\n"
        "  -h, --help             Show this help\n"
        "  @argfile               Read additional arguments from file\n";
}

bool compile_sources_in_memory(
    const std::vector<std::string>& java_files,
    const std::vector<std::string>& kt_files,
    const std::vector<std::string>& cp_entries,
    bool use_android,
    const std::string& android_sdk,
    int api_level,
    std::vector<mcj::EmittedClass>& out_emitted,
    double* ms_cp_out = nullptr,
    double* ms_parse_out = nullptr,
    double* ms_sema_out = nullptr,
    double* ms_emit_out = nullptr,
    size_t* cp_count_out = nullptr) {
    mcj::Diagnostics diag;

    mcj::Timer t_cp;
    mcj::Classpath cp;
    for (const auto& cpe : cp_entries) cp.add_classpath(cpe);
    if (use_android) {
        std::string ajar = mcj::find_android_jar(android_sdk, api_level);
        if (!ajar.empty()) cp.add_entry(ajar);
    }
    cp.add_jdk_stdlib();
    if (ms_cp_out) *ms_cp_out = t_cp.elapsed_ms();
    if (cp_count_out) *cp_count_out = cp.class_count();

    mcj::Timer t_parse;
    std::vector<std::string> kt_sources(kt_files.size());
    if (!kt_files.empty()) {
        mcj::parallel_for(kt_files.size(), [&](size_t i) {
            mcj::read_file_string(kt_files[i], kt_sources[i]);
        });
    }
    size_t total_files = java_files.size() + kt_files.size();
    std::vector<std::unique_ptr<mcj::CompilationUnit>> units(total_files);
    std::vector<mcj::Diagnostics> per_file_diag(total_files);

    mcj::parallel_for(total_files, [&](size_t i) {
        if (i < java_files.size()) {
            std::string src;
            if (!mcj::read_file_string(java_files[i], src)) {
                per_file_diag[i].error(java_files[i], 0, 0, "failed to read source file");
                return;
            }
            units[i] = mcj::parse_java(java_files[i], src, per_file_diag[i]);
        } else {
            size_t ki = i - java_files.size();
            units[i] = mcj::parse_kotlin_to_ast(kt_files[ki], kt_sources[ki], per_file_diag[i]);
        }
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

int run_aot_subcommand(int argc, char** argv) {
    mcj::Timer total_t;
    mcj::AotOptions opts;
    std::vector<std::string> java_files;
    std::vector<std::string> kt_files;
    std::vector<std::string> bin_inputs;
    std::vector<std::string> cp_entries;
    bool use_android = false;
    int api_level = 0;
    std::string android_sdk = mcj::detect_android_sdk();

    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if ((a == "-o" || a == "--output") && i + 1 < argc) opts.output_path = argv[++i];
        else if (a == "--main" && i + 1 < argc) opts.main_class = argv[++i];
        else if (a == "--target" && i + 1 < argc) opts.target = argv[++i];
        else if (a == "--shared") opts.shared_lib = true;
        else if (a == "--emit-cpp") opts.emit_cpp_only = true;
        else if (a == "--keep-cpp") opts.keep_cpp = true;
        else if (a == "--stats") opts.stats = true;
        else if (a == "-O0") opts.opt_level = 0;
        else if (a == "-O1") opts.opt_level = 1;
        else if (a == "-O2") opts.opt_level = 2;
        else if (a == "-O3") opts.opt_level = 3;
        else if ((a == "-cp" || a == "-classpath") && i + 1 < argc) cp_entries.push_back(argv[++i]);
        else if (a == "--android-sdk" && i + 1 < argc) { android_sdk = argv[++i]; use_android = true; }
        else if (a == "--api" && i + 1 < argc) { api_level = std::atoi(argv[++i]); use_android = true; }
        else if (a == "--android") use_android = true;
        else if (a == "--no-android") use_android = false;
        else if (a == "-h" || a == "--help") { print_usage(); return 0; }
        else if (mcj::ends_with(a, ".java")) java_files.push_back(a);
        else if (mcj::ends_with(a, ".kt")) kt_files.push_back(a);
        else bin_inputs.push_back(a);
    }

    if (java_files.empty() && kt_files.empty() && bin_inputs.empty()) {
        std::cerr << "mcj aot: no input .java/.kt/.class/.jar/directory specified\n";
        return 1;
    }
    if (opts.output_path.empty()) {
        opts.output_path = opts.emit_cpp_only ? "a.out.cpp" : (opts.shared_lib ? "libmcj_app.so" : "a.out");
    }

    std::vector<std::vector<uint8_t>> class_bufs;

    if (!java_files.empty() || !kt_files.empty()) {
        std::vector<mcj::EmittedClass> emitted;
        if (!compile_sources_in_memory(java_files, kt_files, cp_entries, use_android, android_sdk, api_level, emitted)) {
            return 1;
        }
        for (auto& ec : emitted) class_bufs.push_back(std::move(ec.bytes));
    }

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
            } else {
                std::cerr << "mcj aot: cannot open archive " << inp << "\n";
                return 1;
            }
        } else {
            std::vector<uint8_t> b;
            if (mcj::read_file_bytes(inp, b)) class_bufs.push_back(std::move(b));
            else {
                std::cerr << "mcj aot: cannot read " << inp << "\n";
                return 1;
            }
        }
    }

    std::string err;
    if (!mcj::compile_classes_to_native(class_bufs, opts, err)) {
        std::cerr << "mcj aot: " << err << "\n";
        return 1;
    }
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
                    if (mcj::ends_with(e.name, ".class") && !mcj::ends_with(e.name, "module-info.class")) {
                        std::vector<uint8_t> b;
                        if (z.extract_entry(e, b)) class_bufs.push_back(std::move(b));
                    }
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

    std::vector<uint8_t> dex_bytes;
    if (!mcj::compile_classes_to_dex(class_bufs, dex_bytes)) {
        std::cerr << "mcj dex: failed to compile classes to DEX\n";
        return 1;
    }
    if (!mcj::write_file_bytes(out_dex, dex_bytes)) {
        std::cerr << "mcj dex: failed to write " << out_dex << "\n";
        return 1;
    }
    if (stats) {
        std::cerr << "[mcj dex] " << class_bufs.size() << " classes -> " << out_dex
                  << " (" << dex_bytes.size() << " bytes) in " << total_t.elapsed_ms() << " ms\n";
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
        else if (a == "--check") opts.check_only = true;
        else if (a == "-q" || a == "--quiet") opts.quiet = true;
        else if (a == "--offline") opts.offline = true;
        else if (a == "--bump-version") opts.bump_version = true;
        else if (a == "--version-code" && i + 1 < argc) opts.version_code = std::atoi(argv[++i]);
        else if (a == "--version-name" && i + 1 < argc) opts.version_name = argv[++i];
        else if (a == "--stats") opts.stats = true;
        else if (a == "--apk" && i + 1 < argc) { opts.apk_out = argv[++i]; opts.emit_dex = true; }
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
    if (sub == "aot") return run_aot_subcommand(argc, argv);

    // Expand @argfiles
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (!a.empty() && a[0] == '@' && a.size() > 1) {
            std::string content;
            if (mcj::read_file_string(a.substr(1), content)) {
                std::string cur;
                for (char c : content) {
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                        if (!cur.empty()) { args.push_back(cur); cur.clear(); }
                    } else cur.push_back(c);
                }
                if (!cur.empty()) args.push_back(cur);
            }
        } else {
            args.push_back(std::move(a));
        }
    }

    std::string out_dir = ".";
    bool explicit_out_dir = false;
    std::string dex_out;
    std::string native_out;
    mcj::AotOptions aot_opts;
    bool write_classes = true;
    bool use_android = true;
    bool show_stats = false;
    bool force_k2 = false;
    int api_level = 0;
    std::string android_sdk = mcj::detect_android_sdk();
    std::vector<std::string> cp_entries;
    std::vector<std::string> java_files;
    std::vector<std::string> kt_files;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-h" || a == "--help") { print_usage(); return 0; }
        if (a == "-v" || a == "--version" || a == "-version") {
            std::cout << "mcj 0.3.0\n";
            return 0;
        }
        if (a == "-d" && i + 1 < args.size()) { out_dir = args[++i]; explicit_out_dir = true; }
        else if ((a == "-cp" || a == "-classpath" || a == "--class-path") && i + 1 < args.size()) {
            cp_entries.push_back(args[++i]);
        } else if (a == "--android-sdk" && i + 1 < args.size()) { android_sdk = args[++i]; }
        else if (a == "--api" && i + 1 < args.size()) { api_level = std::atoi(args[++i].c_str()); }
        else if (a == "--no-android") { use_android = false; }
        else if (a == "--k2") { force_k2 = true; }
        else if (a == "--dex" && i + 1 < args.size()) { dex_out = args[++i]; }
        else if (a == "--dex-only" && i + 1 < args.size()) { dex_out = args[++i]; write_classes = false; }
        else if (a == "--native" && i + 1 < args.size()) { native_out = args[++i]; }
        else if (a == "--target" && i + 1 < args.size()) { aot_opts.target = args[++i]; }
        else if (a == "--shared") { aot_opts.shared_lib = true; }
        else if (a == "--main" && i + 1 < args.size()) { aot_opts.main_class = args[++i]; }
        else if (a == "--emit-cpp") { aot_opts.emit_cpp_only = true; }
        else if (a == "--keep-cpp") { aot_opts.keep_cpp = true; }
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

    if (java_files.empty() && kt_files.empty()) {
        std::cerr << "mcj: no source files specified\n";
        return 1;
    }

    // Check if any .kt file requires full Kotlin K2 / Compose / Serialization / Coroutines plugins
    bool need_k2 = force_k2 && !kt_files.empty();
    std::vector<std::string> kt_sources(kt_files.size());
    if (!kt_files.empty()) {
        mcj::parallel_for(kt_files.size(), [&](size_t i) {
            mcj::read_file_string(kt_files[i], kt_sources[i]);
        });
        if (!need_k2) {
            for (const auto& s : kt_sources) {
                if (mcj::kt_needs_k2(s)) { need_k2 = true; break; }
            }
        }
    }

    if (need_k2) {
        auto tc = mcj::locate_kotlin_toolchain();
        if (!tc.valid()) {
            std::cerr << "mcj: .kt file uses advanced Kotlin/Compose features requiring Kotlin K2 jars in ~/.gradle/caches\n";
            return 1;
        }
        mcj::KotlinCompileRequest req;
        req.project_id = "cli:" + fs::current_path().string();
        req.project_root = fs::current_path().string();
        req.build_dir = mcj::get_cache_dir() + "/cli-k2";
        req.output_dir = out_dir;
        req.kotlin_version = tc.version;
        req.incremental = false;
        for (const auto& cpe : cp_entries) {
            for (const auto& p : mcj::split_string(cpe, ':')) if (!p.empty()) req.classpath.push_back(p);
        }
        req.classpath.push_back(tc.stdlib);
        if (use_android) {
            std::string ajar = mcj::find_android_jar(android_sdk, api_level);
            if (!ajar.empty()) req.classpath.push_back(ajar);
        }
        if (!tc.compose_plugin.empty()) req.plugin_jars.push_back(tc.compose_plugin);
        if (!tc.serialization_plugin.empty()) req.plugin_jars.push_back(tc.serialization_plugin);
        req.all_sources = kt_files;
        req.all_sources.insert(req.all_sources.end(), java_files.begin(), java_files.end());

        auto resp = mcj::compile_kotlin_k2(tc, req);
        if (!resp.output.empty()) std::cerr << resp.output;
        if (!resp.ok) return 1;

        if (!dex_out.empty()) {
            std::vector<std::vector<uint8_t>> bufs;
            std::error_code ec;
            for (const auto& entry : fs::recursive_directory_iterator(out_dir, ec)) {
                if (entry.is_regular_file() && mcj::ends_with(entry.path().string(), ".class")) {
                    std::vector<uint8_t> b;
                    if (mcj::read_file_bytes(entry.path().string(), b)) bufs.push_back(std::move(b));
                }
            }
            std::vector<uint8_t> dex_bytes;
            if (!mcj::compile_classes_to_dex(bufs, dex_bytes) || !mcj::write_file_bytes(dex_out, dex_bytes)) {
                std::cerr << "mcj: failed to write DEX output: " << dex_out << "\n";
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

    // 1. Load Classpath (parallel + binary .mcjidx cache!)
    mcj::Timer t_cp;
    mcj::Classpath cp;
    for (const auto& cpe : cp_entries) cp.add_classpath(cpe);
    if (use_android) {
        std::string ajar = mcj::find_android_jar(android_sdk, api_level);
        if (!ajar.empty()) cp.add_entry(ajar);
    }
    cp.add_jdk_stdlib();
    double ms_cp = t_cp.elapsed_ms();

    // 2. Read & Parse all Java AND plain Kotlin files in parallel natively in C++!
    mcj::Timer t_parse;
    size_t total_files = java_files.size() + kt_files.size();
    std::vector<std::unique_ptr<mcj::CompilationUnit>> units(total_files);
    std::vector<mcj::Diagnostics> per_file_diag(total_files);

    mcj::parallel_for(total_files, [&](size_t i) {
        if (i < java_files.size()) {
            std::string src;
            if (!mcj::read_file_string(java_files[i], src)) {
                per_file_diag[i].error(java_files[i], 0, 0, "failed to read source file");
                return;
            }
            units[i] = mcj::parse_java(java_files[i], src, per_file_diag[i]);
        } else {
            size_t ki = i - java_files.size();
            units[i] = mcj::parse_kotlin_to_ast(kt_files[ki], kt_sources[ki], per_file_diag[i]);
        }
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
        std::vector<std::vector<uint8_t>> bufs;
        bufs.reserve(emitted.size());
        for (auto& ec : emitted) bufs.push_back(ec.bytes);
        aot_opts.output_path = native_out;
        std::string aot_err;
        if (!mcj::compile_classes_to_native(bufs, aot_opts, aot_err)) {
            std::cerr << "mcj: native AOT failed: " << aot_err << "\n";
            return 1;
        }
        ms_aot = t_aot.elapsed_ms();
    }

    if (show_stats) {
        std::cerr << "[mcj] compiled " << total_files << " file(s) -> " << emitted.size()
                  << " class(es) in " << total_timer.elapsed_ms() << " ms "
                  << "(cp=" << ms_cp << "ms [" << cp.class_count() << " cls], "
                  << "parse=" << ms_parse << "ms, sema=" << ms_sema << "ms, emit=" << ms_emit << "ms";
        if (!dex_out.empty()) std::cerr << ", dex=" << ms_dex << "ms";
        if (!native_out.empty()) std::cerr << ", aot=" << ms_aot << "ms";
        std::cerr << ")\n";
    }
    return 0;
}
