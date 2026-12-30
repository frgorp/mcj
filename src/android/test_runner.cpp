#include "android/test_runner.h"
#include "android/android_packager.h"
#include "android/maven_resolver.h"
#include "android/mcj_toml.h"
#include "android/project_builder.h"
#include "classpath/classpath.h"
#include "common/util.h"
#include "java/codegen.h"
#include "java/parser.h"
#include "java/sema.h"
#include "kotlin/kotlin_runner.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>

#include <unistd.h>

namespace fs = std::filesystem;

namespace mcj {

namespace {

std::string find_junit_runner_source() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        fs::path exe_dir = fs::path(buf).parent_path();
        fs::path c1 = exe_dir / "../runner/McjJUnitRunner.java";
        if (fs::is_regular_file(c1)) return fs::canonical(c1).string();
        fs::path c2 = exe_dir / "runner/McjJUnitRunner.java";
        if (fs::is_regular_file(c2)) return fs::canonical(c2).string();
    }
    fs::path c3 = fs::current_path() / "runner/McjJUnitRunner.java";
    if (fs::is_regular_file(c3)) return c3.string();
    return "";
}

std::string find_junit_runner_jar() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        fs::path exe_dir = fs::path(buf).parent_path();
        fs::path c1 = exe_dir / "../runner/mcj-junit-runner.jar";
        if (fs::is_regular_file(c1)) return fs::canonical(c1).string();
        fs::path c2 = exe_dir / "runner/mcj-junit-runner.jar";
        if (fs::is_regular_file(c2)) return fs::canonical(c2).string();
    }
    fs::path c3 = fs::current_path() / "runner/mcj-junit-runner.jar";
    if (fs::is_regular_file(c3)) return c3.string();
    return "";
}

std::string ensure_junit_runner_cp(const std::string& junit_jar, const std::string& jh, std::string& err_out) {
    std::string jar = find_junit_runner_jar();
    if (!jar.empty()) return jar;

    std::string src = find_junit_runner_source();
    if (src.empty()) {
        err_out = "Cannot locate runner/mcj-junit-runner.jar or runner/McjJUnitRunner.java";
        return "";
    }
    std::string out_dir = get_cache_dir() + "/junit-runner";
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    fs::path cls = fs::path(out_dir) / "McjJUnitRunner.class";
    if (!fs::is_regular_file(cls, ec) || fs::last_write_time(src, ec) > fs::last_write_time(cls, ec)) {
        std::string javac_bin = (fs::path(jh) / "bin/javac").string();
        if (!fs::is_regular_file(javac_bin, ec)) javac_bin = "/usr/bin/javac";
        std::string cmd = "\"" + javac_bin + "\" --release 17 -cp \"" + junit_jar + "\" -d \"" + out_dir + "\" \"" + src + "\" 2>&1";
        FILE* p = popen(cmd.c_str(), "r");
        std::string log;
        if (p) {
            char b[512];
            while (fgets(b, sizeof(b), p)) log += b;
            int rc = pclose(p);
            if (rc != 0) {
                err_out = "Failed to compile McjJUnitRunner.java:\n" + log;
                return "";
            }
        }
    }
    return out_dir;
}

} // namespace

int run_android_tests(const AndroidTestOptions& opts) {
    Timer total_t;
    std::error_code ec;
    fs::path proj = fs::canonical(opts.project_dir, ec);
    if (ec || !fs::is_directory(proj)) {
        std::cerr << "mcj test: invalid project directory: " << opts.project_dir << "\n";
        return 1;
    }

    McjProjectConfig cfg = load_project_config(proj);
    std::string sdk_dir = detect_android_sdk(cfg.compile_sdk, proj.string());
    std::string android_jar = find_android_jar(sdk_dir, cfg.compile_sdk);
    if (android_jar.empty()) {
        std::cerr << "mcj test: cannot locate android.jar (compileSdk=" << cfg.compile_sdk << ")\n";
        return 1;
    }

    // 1. Ensure main sources & resources are compiled first (debug variant, no DEX needed!)
    AndroidBuildOptions main_opts;
    main_opts.project_dir = proj.string();
    main_opts.variant = "debug";
    main_opts.emit_dex = false;
    main_opts.clean = opts.clean;
    main_opts.quiet = opts.quiet;
    main_opts.offline = opts.offline;
    if (build_android_project(main_opts) != 0) {
        std::cerr << "mcj test: main compilation failed\n";
        return 1;
    }

    fs::path main_out = proj / "app/build/mcj/debug";
    fs::path main_classes = main_out / "classes";
    fs::path main_java_classes = main_out / "java-classes";
    fs::path main_native_kt_classes = main_out / "native-kt-classes";
    fs::path test_out = proj / "app/build/mcj/test";
    fs::path test_classes = test_out / "classes";
    fs::path test_java_classes = test_out / "java-classes";
    fs::path test_res_dir = test_out / "test-resources";
    if (opts.clean) fs::remove_all(test_out, ec);
    fs::create_directories(test_classes, ec);
    fs::create_directories(test_java_classes, ec);
    fs::create_directories(test_res_dir, ec);

    // 2. Resolve test + main + debug Maven dependencies
    Timer t_dep;
    MavenResolveOptions mopts;
    mopts.repo_urls = cfg.repo_urls;
    mopts.boms = cfg.boms;
    mopts.artifacts = cfg.dependencies;
    mopts.artifacts.insert(mopts.artifacts.end(), cfg.debug_dependencies.begin(), cfg.debug_dependencies.end());
    mopts.artifacts.insert(mopts.artifacts.end(), cfg.test_dependencies.begin(), cfg.test_dependencies.end());
    mopts.prefer_android = true;
    mopts.offline = opts.offline;
    mopts.progress = !opts.quiet;
    mopts.lock_file = (test_out / "test-deps.lock").string();
    mopts.lock_key = hex64(fnv1a_64("test|" + cfg.raw_toml_content));

    std::vector<ResolvedArtifact> resolved_arts;
    std::string dep_err;
    if (!resolve_maven_dependencies(mopts, resolved_arts, dep_err)) {
        std::cerr << "mcj test: dependency resolution failed: " << dep_err << "\n";
        return 1;
    }

    std::vector<UnpackedAar> test_aars;
    std::vector<std::string> test_dep_jars;
    unpack_artifacts_for_android(resolved_arts, test_aars, test_dep_jars);
    double ms_dep = t_dep.elapsed_ms();

    // Find junit jar for McjJUnitRunner compilation if needed
    std::string junit_jar;
    for (const auto& j : test_dep_jars) {
        if (j.find("junit-4.") != std::string::npos) { junit_jar = j; break; }
    }

    // 3. Collect test sources (.kt & .java)
    std::vector<std::string> test_java, test_kt;
    for (const auto& rel_d : cfg.test_src_dirs) {
        fs::path d = proj / rel_d;
        if (!fs::is_directory(d, ec)) continue;
        for (const auto& e : fs::recursive_directory_iterator(d, ec)) {
            if (!e.is_regular_file()) continue;
            std::string p = e.path().string();
            if (ends_with(p, ".java")) test_java.push_back(p);
            else if (ends_with(p, ".kt")) test_kt.push_back(p);
        }
    }
    std::sort(test_java.begin(), test_java.end());
    std::sort(test_kt.begin(), test_kt.end());
    if (test_java.empty() && test_kt.empty()) {
        std::cout << "[mcj test] no test sources found under app/src/test\n";
        return 0;
    }

    // Build test compile classpath
    fs::path r_jar = main_out / "res-build/R.jar";
    std::vector<std::string> test_cp;
    test_cp.push_back(main_classes.string());
    test_cp.push_back(main_java_classes.string());
    if (fs::is_directory(main_native_kt_classes, ec)) test_cp.push_back(main_native_kt_classes.string());
    if (fs::is_regular_file(r_jar, ec)) test_cp.push_back(r_jar.string());
    for (const auto& j : test_dep_jars) test_cp.push_back(j);
    test_cp.push_back(android_jar);

    // 4. Hash test sources for incremental compilation
    std::vector<std::string> all_test_src = test_java;
    all_test_src.insert(all_test_src.end(), test_kt.begin(), test_kt.end());
    std::vector<uint64_t> hashes(all_test_src.size(), 0);
    parallel_for(all_test_src.size(), [&](size_t i) {
        std::vector<uint8_t> b;
        if (read_file_bytes(all_test_src[i], b)) hashes[i] = fnv1a_64(b.data(), b.size());
    });

    fs::path hash_file = test_out / "test-hashes.tsv";
    std::unordered_map<std::string, uint64_t> prev_hashes;
    if (!opts.clean) {
        std::ifstream in(hash_file);
        std::string line;
        while (std::getline(in, line)) {
            auto tab = line.find('\t');
            if (tab != std::string::npos) {
                prev_hashes[line.substr(tab + 1)] = std::strtoull(line.substr(0, tab).c_str(), nullptr, 16);
            }
        }
    }

    std::vector<std::string> mod_kt, mod_java;
    for (size_t i = 0; i < all_test_src.size(); ++i) {
        auto it = prev_hashes.find(all_test_src[i]);
        if (it == prev_hashes.end() || it->second != hashes[i]) {
            if (ends_with(all_test_src[i], ".kt")) mod_kt.push_back(all_test_src[i]);
            else mod_java.push_back(all_test_src[i]);
        }
    }

    // 5. Compile test .java natively in C++
    if (!test_java.empty() && (!mod_java.empty() || prev_hashes.empty())) {
        Diagnostics diag;
        Classpath cp;
        for (const auto& c : test_cp) cp.add_entry(c);
        cp.add_jdk_stdlib();
        std::vector<std::unique_ptr<CompilationUnit>> units(test_java.size());
        parallel_for(test_java.size(), [&](size_t i) {
            std::string src;
            if (read_file_string(test_java[i], src)) units[i] = parse_java(test_java[i], src, diag);
        });
        if (diag.has_errors()) { diag.print_all(); return 1; }
        std::vector<std::unique_ptr<ClassDecl>> extra;
        std::vector<std::pair<std::string, ClassDecl*>> all_cls;
        if (!analyze_java(units, cp, extra, all_cls, diag)) { diag.print_all(); return 1; }
        for (const auto& pair : all_cls) {
            EmittedClass eco;
            emit_class_file(*pair.second, pair.first, cp, eco, diag);
            write_file_bytes((test_java_classes / (eco.internal_name + ".class")).string(), eco.bytes);
            write_file_bytes((test_classes / (eco.internal_name + ".class")).string(), eco.bytes);
        }
    }

    // 6. Compile test .kt via one-shot K2 + Compose + Serialization
    Timer t_kt;
    std::string cur_native_abi, prev_native_abi;
    read_file_string((main_out / "native-kt-abi.txt").string(), cur_native_abi);
    read_file_string((test_out / "main-native-kt-abi.txt").string(), prev_native_abi);
    bool main_native_abi_changed = (cur_native_abi != prev_native_abi);
    bool need_test_kt = !test_kt.empty() &&
                        (!mod_kt.empty() || !mod_java.empty() || prev_hashes.empty() || main_native_abi_changed);
    if (need_test_kt) {
        if (!opts.quiet) {
            std::cout << "==> Compiling Kotlin tests (" << (prev_hashes.empty() ? test_kt.size() : mod_kt.size())
                      << " / " << test_kt.size() << " files)..." << std::endl;
        }
        KotlinToolchain tc = locate_kotlin_toolchain(cfg.kotlin_version);
        if (!tc.valid()) {
            std::cerr << "mcj test: Kotlin " << cfg.kotlin_version << " toolchain not available\n";
            return 1;
        }
        KotlinCompileRequest req;
        req.project_id = proj.string() + ":test";
        req.project_root = proj.string();
        req.build_dir = test_out.string();
        req.output_dir = test_classes.string();
        req.kotlin_version = tc.version;
        req.jvm_target = cfg.jvm_target;
        req.module_name = proj.filename().string() + "_test";
        req.classpath = test_cp;
        req.classpath.push_back(test_java_classes.string());
        req.friend_paths = {main_classes.string(), main_java_classes.string()};
        if (fs::is_directory(main_native_kt_classes, ec)) {
            req.friend_paths.push_back(main_native_kt_classes.string());
        }
        if (cfg.has_compose && !tc.compose_plugin.empty()) req.plugin_jars.push_back(tc.compose_plugin);
        if (cfg.has_serialization && !tc.serialization_plugin.empty()) req.plugin_jars.push_back(tc.serialization_plugin);
        req.all_sources = all_test_src;
        req.modified_sources = mod_kt;
        req.modified_sources.insert(req.modified_sources.end(), mod_java.begin(), mod_java.end());
        req.incremental = true;
        req.classpath_unchanged = !prev_hashes.empty() && !main_native_abi_changed;
        req.clean_cache = opts.clean;

        auto resp = compile_kotlin_k2(tc, req);
        if (!resp.output.empty()) std::cerr << resp.output;
        if (!resp.ok) {
            std::cerr << "mcj test: test Kotlin compilation failed (exit=" << resp.exit_code << ")\n";
            return 1;
        }
        if (!cur_native_abi.empty()) {
            write_file_bytes((test_out / "main-native-kt-abi.txt").string(),
                             reinterpret_cast<const uint8_t*>(cur_native_abi.data()), cur_native_abi.size());
        }
    }
    double ms_kt = t_kt.elapsed_ms();

    {
        std::ofstream out(hash_file);
        for (size_t i = 0; i < all_test_src.size(); ++i) {
            out << hex64(hashes[i]) << "\t" << all_test_src[i] << "\n";
        }
    }

    if (opts.compile_only) {
        std::cout << "[mcj test] compiled " << test_kt.size() << " .kt + " << test_java.size()
                  << " .java test files in " << total_t.elapsed_ms() << " ms (deps=" << ms_dep
                  << "ms, kt=" << ms_kt << "ms)\n";
        return 0;
    }

    // 7. Write Robolectric test_config.properties (for @RunWith(AndroidJUnit4) + Roborazzi)
    fs::path merged_assets = test_out / "merged-assets";
    fs::create_directories(merged_assets, ec);
    for (const auto& aar : test_aars) {
        if (!aar.assets_dir.empty() && fs::is_directory(aar.assets_dir, ec)) {
            fs::copy(aar.assets_dir, merged_assets,
                     fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        }
    }
    fs::path tc_props = test_res_dir / "com/android/tools/test_config.properties";
    {
        std::ostringstream po;
        fs::path mf = main_out / "res-build/AndroidManifest.xml";
        fs::path ap = main_out / "res-build/resources.ap_";
        if (fs::is_regular_file(mf, ec)) po << "android_merged_manifest=" << mf.string() << "\n";
        if (fs::is_regular_file(ap, ec)) po << "android_resource_apk=" << ap.string() << "\n";
        po << "android_merged_assets=" << merged_assets.string() << "\n";
        if (!cfg.namespace_pkg.empty()) po << "android_custom_package=" << cfg.namespace_pkg << "\n";
        std::string s = po.str();
        write_file_bytes(tc_props.string(), reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }

    // 8. Execute JUnit 4 tests on JVM!
    std::string jh = detect_java_home();
    std::string java_bin = (fs::path(jh) / "bin/java").string();
    if (!fs::is_regular_file(java_bin, ec)) java_bin = "/usr/bin/java";

    std::string r_err;
    std::string runner_cp = ensure_junit_runner_cp(junit_jar, jh, r_err);
    if (runner_cp.empty()) {
        std::cerr << "mcj test: " << r_err << "\n";
        return 1;
    }

    // Compile tiny JVM-friendly Android unit-test stub overrides (TextUtils, Log) natively via mcj
    // so non-Robolectric tests don't crash on android.jar `Stub!` (mirrors AGP isReturnDefaultValues=true)
    fs::path unit_stubs_dir = test_out / "unit-stubs";
    if (!fs::is_regular_file(unit_stubs_dir / "android/text/TextUtils.class", ec)) {
        fs::create_directories(unit_stubs_dir, ec);
        std::string tu_src =
            "package android.text;\n"
            "public class TextUtils {\n"
            "  public static boolean isEmpty(CharSequence str) { return str == null || str.length() == 0; }\n"
            "  public static boolean equals(CharSequence a, CharSequence b) {\n"
            "    if (a == b) return true;\n"
            "    if (a == null || b == null || a.length() != b.length()) return false;\n"
            "    return a.toString().equals(b.toString());\n"
            "  }\n"
            "}\n";
        std::string log_src =
            "package android.util;\n"
            "public final class Log {\n"
            "  public static int v(String tag, String msg) { return 0; }\n"
            "  public static int d(String tag, String msg) { return 0; }\n"
            "  public static int i(String tag, String msg) { return 0; }\n"
            "  public static int w(String tag, String msg) { return 0; }\n"
            "  public static int w(String tag, String msg, Throwable tr) { return 0; }\n"
            "  public static int e(String tag, String msg) { return 0; }\n"
            "  public static int e(String tag, String msg, Throwable tr) { return 0; }\n"
            "  public static boolean isLoggable(String tag, int level) { return false; }\n"
            "}\n";
        Diagnostics sdiag;
        Classpath scp;
        scp.add_jdk_stdlib();
        std::vector<std::unique_ptr<CompilationUnit>> sunits;
        sunits.push_back(parse_java("TextUtils.java", tu_src, sdiag));
        sunits.push_back(parse_java("Log.java", log_src, sdiag));
        std::vector<std::unique_ptr<ClassDecl>> sextra;
        std::vector<std::pair<std::string, ClassDecl*>> scls;
        if (!sdiag.has_errors() && analyze_java(sunits, scp, sextra, scls, sdiag)) {
            for (const auto& pair : scls) {
                EmittedClass eco;
                emit_class_file(*pair.second, pair.first, scp, eco, sdiag);
                write_file_bytes((unit_stubs_dir / (eco.internal_name + ".class")).string(), eco.bytes);
            }
        }
    }

    // Runtime classpath: test-classes & test-resources first, then main classes, test deps, unit stubs, android.jar last
    std::ostringstream rcp;
    rcp << runner_cp << ":" << test_classes.string() << ":" << test_java_classes.string()
        << ":" << test_res_dir.string() << ":" << main_classes.string() << ":" << main_java_classes.string();
    if (fs::is_directory(main_native_kt_classes, ec)) rcp << ":" << main_native_kt_classes.string();
    if (fs::is_regular_file(r_jar, ec)) rcp << ":" << r_jar.string();
    for (const auto& j : test_dep_jars) rcp << ":" << j;
    // Include kotlin-stdlib / kotlin-reflect from toolchain if not already in deps
    KotlinToolchain tc = locate_kotlin_toolchain(cfg.kotlin_version);
    if (!tc.stdlib.empty()) rcp << ":" << tc.stdlib;
    if (!tc.reflect.empty()) rcp << ":" << tc.reflect;
    rcp << ":" << unit_stubs_dir.string() << ":" << android_jar;

    fs::path cp_argfile = test_out / "test-run.args";
    {
        std::ofstream ao(cp_argfile);
        ao << "-cp\n" << rcp.str() << "\n";
    }

    // Stage any locally cached Robolectric android-all-instrumented JARs into <test_out>/robolectric-deps
    // so Robolectric uses LocalDependencyResolver (offline, fast, zero lockfile writes to $HOME!)
    fs::path robo_dir = test_out / "robolectric-deps";
    bool has_robo_jars = false;
    {
        std::vector<fs::path> search_roots = {
            fs::path(get_home_dir()) / ".m2/repository/org/robolectric/android-all-instrumented",
            fs::path(get_maven_cache_dir()) / "org/robolectric/android-all-instrumented",
            fs::path(get_home_dir()) / ".gradle/caches/modules-2/files-2.1/org.robolectric/android-all-instrumented",
        };
        for (const auto& root : search_roots) {
            if (!fs::is_directory(root, ec)) continue;
            for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
                if (!e.is_regular_file()) continue;
                std::string fn = e.path().filename().string();
                if (starts_with(fn, "android-all-instrumented-") && ends_with(fn, ".jar")) {
                    fs::create_directories(robo_dir, ec);
                    fs::path dst = robo_dir / fn;
                    if (!fs::exists(dst, ec)) fs::create_symlink(e.path(), dst, ec);
                    has_robo_jars = true;
                }
            }
        }
    }

    // Working directory: <proj>/app if it exists (matches Gradle :app:testDebugUnitTest relative paths like ../docs/screenshots)
    fs::path work_dir = fs::is_directory(proj / "app", ec) ? (proj / "app") : proj;

    std::ostringstream cmd;
    cmd << "cd \"" << work_dir.string() << "\" && \"" << java_bin << "\" -Xmx2g";
    // Add --add-opens for Java 17+ Robolectric / Mockito / Reflection compatibility
    cmd << " --add-opens=java.base/java.lang=ALL-UNNAMED"
        << " --add-opens=java.base/java.util=ALL-UNNAMED"
        << " --add-opens=java.base/java.io=ALL-UNNAMED";
    if (has_robo_jars) {
        cmd << " -Drobolectric.dependency.dir=\"" << robo_dir.string() << "\"";
    }
    if (opts.offline) {
        cmd << " -Drobolectric.offline=true";
    }
    for (const auto& prop : opts.jvm_props) {
        cmd << " \"" << prop << "\"";
    }
    cmd << " @\"" << cp_argfile.string() << "\" McjJUnitRunner \"" << test_classes.string() << "\"";
    if (!opts.filter.empty()) {
        cmd << " --filter \"" << opts.filter << "\"";
    }

    int rc = std::system(cmd.str().c_str());
    return (rc == 0) ? 0 : 1;
}

} // namespace mcj
