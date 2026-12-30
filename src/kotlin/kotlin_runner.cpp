#include "kotlin/kotlin_runner.h"
#include "android/maven_resolver.h"
#include "common/util.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace mcj {

namespace {

std::string find_kotlin_artifact_jar(const std::string& group, const std::string& artifact, const std::string& version, bool allow_download) {
    static const std::vector<std::string> repos = {
        "https://repo1.maven.org/maven2",
        "https://dl.google.com/dl/android/maven2"
    };
    return fetch_maven_file(group, artifact, version, artifact + "-" + version + ".jar", repos, !allow_download);
}

std::string find_runner_jar() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        fs::path exe_dir = fs::path(buf).parent_path();
        fs::path c1 = exe_dir / "../runner/mcj-kotlin-runner.jar";
        if (fs::is_regular_file(c1)) return fs::canonical(c1).string();
        fs::path c2 = exe_dir / "runner/mcj-kotlin-runner.jar";
        if (fs::is_regular_file(c2)) return fs::canonical(c2).string();
    }
    fs::path c3 = fs::current_path() / "runner/mcj-kotlin-runner.jar";
    if (fs::is_regular_file(c3)) return c3.string();
    return "";
}

std::string find_runner_source() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        fs::path exe_dir = fs::path(buf).parent_path();
        fs::path c1 = exe_dir / "../runner/McjKotlinRunner.java";
        if (fs::is_regular_file(c1)) return fs::canonical(c1).string();
        fs::path c2 = exe_dir / "runner/McjKotlinRunner.java";
        if (fs::is_regular_file(c2)) return fs::canonical(c2).string();
    }
    fs::path c3 = fs::current_path() / "runner/McjKotlinRunner.java";
    if (fs::is_regular_file(c3)) return c3.string();
    return "";
}

std::string resolve_runner_cp_entry(const KotlinToolchain& tc, const std::string& jh, std::string& err_out) {
    // Prefer prebuilt runner/mcj-kotlin-runner.jar (requires zero javac on target machine)
    std::string jar = find_runner_jar();
    if (!jar.empty()) return jar;

    std::string src = find_runner_source();
    if (src.empty()) {
        err_out = "Cannot locate runner/mcj-kotlin-runner.jar or runner/McjKotlinRunner.java";
        return "";
    }

    std::string runner_dir = get_cache_dir() + "/k2-runner-" + tc.version;
    fs::create_directories(runner_dir);
    std::string runner_cls = runner_dir + "/McjKotlinRunner.class";

    bool need_compile = !fs::is_regular_file(runner_cls);
    if (!need_compile) {
        std::error_code ec;
        if (fs::last_write_time(src, ec) > fs::last_write_time(runner_cls, ec)) {
            need_compile = true;
        }
    }
    if (need_compile) {
        std::string javac_bin = (fs::path(jh) / "bin/javac").string();
        if (!fs::is_regular_file(javac_bin)) javac_bin = "/usr/bin/javac";
        std::string cmd = "\"" + javac_bin + "\" --release 17 -cp \"" + tc.build_tools_api + ":" + tc.stdlib +
                          "\" -d \"" + runner_dir + "\" \"" + src + "\" 2>&1";
        FILE* p = popen(cmd.c_str(), "r");
        std::string out;
        if (p) {
            char b[512];
            while (fgets(b, sizeof(b), p)) out += b;
            int rc = pclose(p);
            if (rc != 0) {
                err_out = "Failed to compile McjKotlinRunner.java:\n" + out;
                return "";
            }
        }
    }
    return runner_dir;
}

} // namespace

KotlinToolchain locate_kotlin_toolchain(const std::string& preferred_version) {
    KotlinToolchain tc;
    std::vector<std::string> try_vers;
    if (!preferred_version.empty()) try_vers.push_back(preferred_version);
    for (const char* v : {"2.0.21", "2.1.0", "2.2.10", "2.2.21", "2.3.20"}) {
        if (preferred_version != v) try_vers.push_back(v);
    }

    auto try_load = [&](const std::string& ver, bool allow_download) -> bool {
        std::string comp = find_kotlin_artifact_jar("org.jetbrains.kotlin", "kotlin-compiler-embeddable", ver, allow_download);
        std::string bta = find_kotlin_artifact_jar("org.jetbrains.kotlin", "kotlin-build-tools-api", ver, allow_download);
        std::string bti = find_kotlin_artifact_jar("org.jetbrains.kotlin", "kotlin-build-tools-impl", ver, allow_download);
        std::string stdlib = find_kotlin_artifact_jar("org.jetbrains.kotlin", "kotlin-stdlib", ver, allow_download);
        if (!comp.empty() && !bta.empty() && !bti.empty() && !stdlib.empty()) {
            tc.version = ver;
            tc.compiler_embeddable = comp;
            tc.build_tools_api = bta;
            tc.build_tools_impl = bti;
            tc.stdlib = stdlib;
            tc.reflect = find_kotlin_artifact_jar("org.jetbrains.kotlin", "kotlin-reflect", ver, allow_download);
            tc.compose_plugin = find_kotlin_artifact_jar("org.jetbrains.kotlin", "kotlin-compose-compiler-plugin-embeddable", ver, allow_download);
            tc.serialization_plugin = find_kotlin_artifact_jar("org.jetbrains.kotlin", "kotlin-serialization-compiler-plugin-embeddable", ver, allow_download);

            const char* extras[][3] = {
                {"org.jetbrains.kotlin", "kotlin-script-runtime", ver.c_str()},
                {"org.jetbrains.kotlin", "kotlin-build-common", ver.c_str()},
                // Required by kotlin-build-tools-impl's BuildToolsApiBuildICReporter even in-process
                {"org.jetbrains.kotlin", "kotlin-daemon-embeddable", ver.c_str()},
                {"org.jetbrains.kotlin", "kotlin-daemon-client", ver.c_str()},
                {"org.jetbrains.kotlin", "kotlin-compiler-runner", ver.c_str()},
                {"org.jetbrains.kotlin", "kotlin-util-io", ver.c_str()},
                {"org.jetbrains.kotlin", "kotlin-util-klib", ver.c_str()},
                {"org.jetbrains.intellij.deps", "trove4j", "1.0.20200330"},
                {"org.jetbrains.kotlinx", "kotlinx-coroutines-core-jvm", "1.6.4"},
                {"org.jetbrains.kotlinx", "kotlinx-coroutines-core-jvm", "1.9.0"},
                {"org.jetbrains", "annotations", "23.0.0"},
                {"org.jetbrains", "annotations", "13.0"},
            };
            for (const auto& ex : extras) {
                std::string j = find_kotlin_artifact_jar(ex[0], ex[1], ex[2], allow_download);
                if (!j.empty()) tc.extra_jars.push_back(j);
            }
            return true;
        }
        return false;
    };

    // First pass: local cache only (~/.cache/mcj/maven or ~/.gradle/caches)
    for (const auto& ver : try_vers) {
        if (try_load(ver, false)) return tc;
    }
    // Second pass: download preferred Kotlin version from Maven Central into ~/.cache/mcj/maven!
    if (!try_vers.empty()) {
        try_load(try_vers[0], true);
    }
    return tc;
}

KotlinCompileResponse compile_kotlin_k2(const KotlinToolchain& tc, const KotlinCompileRequest& req) {
    KotlinCompileResponse resp;
    if (!tc.valid() || tc.build_tools_api.empty() || tc.build_tools_impl.empty()) {
        resp.output = "Kotlin 2.x build-tools jars not found in ~/.gradle/caches";
        return resp;
    }

    std::string jh = detect_java_home();
    std::string java_bin = (fs::path(jh) / "bin/java").string();
    if (!fs::is_regular_file(java_bin)) java_bin = "/usr/bin/java";

    std::string err;
    std::string runner_cp = resolve_runner_cp_entry(tc, jh, err);
    if (runner_cp.empty()) {
        resp.output = err;
        return resp;
    }

    std::string rcp = runner_cp + ":" + tc.build_tools_api + ":" + tc.build_tools_impl + ":" +
                      tc.compiler_embeddable + ":" + tc.stdlib;
    if (!tc.reflect.empty()) rcp += ":" + tc.reflect;
    for (const auto& ex : tc.extra_jars) rcp += ":" + ex;

    // Write compile request to a temporary file (avoids pipe deadlocks on huge classpaths)
    std::string cache_dir = get_cache_dir();
    std::error_code ec;
    fs::create_directories(cache_dir, ec);
    std::string req_path = cache_dir + "/k2-req-" + std::to_string(getpid()) + ".txt";
    {
        std::ofstream out(req_path);
        if (!out) {
            resp.output = "Failed to write temporary Kotlin compile request: " + req_path;
            return resp;
        }
        out << "COMPILE\n";
        out << "project_id=" << req.project_id << "\n";
        out << "project_root=" << req.project_root << "\n";
        out << "build_dir=" << req.build_dir << "\n";
        out << "output_dir=" << req.output_dir << "\n";
        out << "jvm_target=" << req.jvm_target << "\n";
        out << "module_name=" << req.module_name << "\n";
        out << "incremental=" << (req.incremental ? "1" : "0") << "\n";
        out << "cp_unchanged=" << (req.classpath_unchanged ? "1" : "0") << "\n";
        out << "clean_cache=" << (req.clean_cache ? "1" : "0") << "\n";
        for (const auto& c : req.classpath) out << "cp=" << c << "\n";
        for (const auto& f : req.friend_paths) out << "friend=" << f << "\n";
        for (const auto& p : req.plugin_jars) out << "plugin=" << p << "\n";
        for (const auto& po : req.plugin_options) out << "plugin_opt=" << po << "\n";
        for (const auto& s : req.all_sources) out << "src=" << s << "\n";
        for (const auto& m : req.modified_sources) out << "mod=" << m << "\n";
        for (const auto& r : req.removed_sources) out << "rem=" << r << "\n";
        out << "END\n";
    }

    int out_pipe[2];
    if (pipe(out_pipe) != 0) {
        fs::remove(req_path, ec);
        resp.output = "Failed to create pipe for Kotlin K2 runner";
        return resp;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        fs::remove(req_path, ec);
        resp.output = "Failed to fork Kotlin K2 runner";
        return resp;
    }
    if (pid == 0) {
        close(out_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);
        execl(java_bin.c_str(), "java",
              "-Xmx2g",
              "-XX:+UseParallelGC",
              "-cp", rcp.c_str(),
              "McjKotlinRunner", req_path.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }

    close(out_pipe[1]);
    std::string raw;
    char buf[8192];
    ssize_t r;
    while ((r = read(out_pipe[0], buf, sizeof(buf))) > 0) {
        raw.append(buf, size_t(r));
    }
    close(out_pipe[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    fs::remove(req_path, ec);

    bool saw_exit = false;
    std::istringstream iss(raw);
    std::string line;
    std::string non_protocol;
    while (std::getline(iss, line)) {
        if (starts_with(line, "EXIT=")) {
            resp.exit_code = std::atoi(line.c_str() + 5);
            resp.ok = (resp.exit_code == 0);
            saw_exit = true;
        } else if (starts_with(line, "MS=")) {
            resp.compile_ms = std::atof(line.c_str() + 3);
        } else if (starts_with(line, "LOG=")) {
            resp.output += line.substr(4) + "\n";
        } else if (line != "END") {
            non_protocol += line + "\n";
        }
    }

    if (!saw_exit) {
        resp.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        resp.ok = false;
        if (!non_protocol.empty()) resp.output += non_protocol;
    }
    return resp;
}

} // namespace mcj
