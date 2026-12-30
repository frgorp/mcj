#include "kotlin/daemon_client.h"
#include "common/util.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace mcj {

namespace {

std::string find_gradle_artifact_jar(const std::string& group, const std::string& artifact, const std::string& version) {
    fs::path base = fs::path(get_home_dir()) / ".gradle/caches/modules-2/files-2.1" / group / artifact / version;
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return "";
    std::string target = artifact + "-" + version + ".jar";
    for (const auto& hash_dir : fs::directory_iterator(base, ec)) {
        if (!hash_dir.is_directory()) continue;
        fs::path cand = hash_dir.path() / target;
        if (fs::is_regular_file(cand, ec)) return cand.string();
    }
    return "";
}

std::string find_daemon_jar() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        fs::path exe_dir = fs::path(buf).parent_path();
        fs::path c1 = exe_dir / "../daemon/mcjd.jar";
        if (fs::is_regular_file(c1)) return fs::canonical(c1).string();
        fs::path c2 = exe_dir / "daemon/mcjd.jar";
        if (fs::is_regular_file(c2)) return fs::canonical(c2).string();
    }
    fs::path c3 = fs::current_path() / "daemon/mcjd.jar";
    if (fs::is_regular_file(c3)) return c3.string();
    return "";
}

std::string find_daemon_source() {
    // 1. Check relative to /proc/self/exe
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        fs::path exe_dir = fs::path(buf).parent_path();
        fs::path c1 = exe_dir / "../daemon/McjKotlinDaemon.java";
        if (fs::is_regular_file(c1)) return fs::canonical(c1).string();
        fs::path c2 = exe_dir / "daemon/McjKotlinDaemon.java";
        if (fs::is_regular_file(c2)) return fs::canonical(c2).string();
    }
    // 2. Check current directory
    fs::path c3 = fs::current_path() / "daemon/McjKotlinDaemon.java";
    if (fs::is_regular_file(c3)) return c3.string();
    return "";
}

int connect_unix_socket(const std::string& sock_path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sock_path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool send_all(int fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t w = write(fd, data.data() + sent, data.size() - sent);
        if (w <= 0) return false;
        sent += size_t(w);
    }
    return true;
}

std::string recv_all(int fd) {
    std::string out;
    char buf[8192];
    ssize_t r;
    while ((r = read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, size_t(r));
    }
    return out;
}

} // namespace

KotlinToolchain locate_kotlin_toolchain(const std::string& preferred_version) {
    KotlinToolchain tc;
    std::vector<std::string> try_vers;
    if (!preferred_version.empty()) try_vers.push_back(preferred_version);
    for (const char* v : {"2.0.21", "2.1.0", "2.2.10", "2.2.21", "2.3.20"}) {
        if (preferred_version != v) try_vers.push_back(v);
    }

    for (const auto& ver : try_vers) {
        std::string comp = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-compiler-embeddable", ver);
        std::string bta = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-build-tools-api", ver);
        std::string bti = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-build-tools-impl", ver);
        std::string stdlib = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-stdlib", ver);
        if (!comp.empty() && !bta.empty() && !bti.empty() && !stdlib.empty()) {
            tc.version = ver;
            tc.compiler_embeddable = comp;
            tc.build_tools_api = bta;
            tc.build_tools_impl = bti;
            tc.stdlib = stdlib;
            tc.reflect = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-reflect", ver);
            tc.daemon_embeddable = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-daemon-embeddable", ver);
            tc.compose_plugin = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-compose-compiler-plugin-embeddable", ver);
            tc.serialization_plugin = find_gradle_artifact_jar("org.jetbrains.kotlin", "kotlin-serialization-compiler-plugin-embeddable", ver);

            // Runtime deps of kotlin-compiler-embeddable / build-tools-impl
            const char* extras[][3] = {
                {"org.jetbrains.kotlin", "kotlin-script-runtime", ver.c_str()},
                {"org.jetbrains.kotlin", "kotlin-build-common", ver.c_str()},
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
                std::string j = find_gradle_artifact_jar(ex[0], ex[1], ex[2]);
                if (!j.empty()) tc.extra_jars.push_back(j);
            }
            return tc;
        }
    }
    return tc;
}

std::string get_daemon_socket_path() {
    if (const char* env = std::getenv("MCJ_DAEMON_SOCK")) {
        if (*env) return env;
    }
    return "/tmp/mcj-daemon-" + std::to_string(getuid()) + ".sock";
}

bool is_daemon_running() {
    int fd = connect_unix_socket(get_daemon_socket_path());
    if (fd < 0) return false;
    send_all(fd, "PING\n");
    shutdown(fd, SHUT_WR);
    std::string resp = recv_all(fd);
    close(fd);
    return starts_with(resp, "PONG");
}

bool stop_daemon() {
    int fd = connect_unix_socket(get_daemon_socket_path());
    if (fd < 0) return false;
    send_all(fd, "STOP\n");
    shutdown(fd, SHUT_WR);
    recv_all(fd);
    close(fd);
    return true;
}

bool ensure_daemon_started(const KotlinToolchain& tc, std::string& err_out) {
    if (is_daemon_running()) return true;
    if (!tc.valid() || tc.build_tools_api.empty() || tc.build_tools_impl.empty()) {
        err_out = "Kotlin 2.x build-tools jars not found in ~/.gradle/caches";
        return false;
    }

    std::string jh = detect_java_home();
    std::string java_bin = (fs::path(jh) / "bin/java").string();
    if (!fs::is_regular_file(java_bin)) java_bin = "/usr/bin/java";

    // Prefer prebuilt daemon/mcjd.jar (requires zero JDK/javac on target machine!)
    std::string daemon_cp_entry = find_daemon_jar();
    if (daemon_cp_entry.empty()) {
        std::string daemon_src = find_daemon_source();
        if (daemon_src.empty()) {
            err_out = "Cannot locate daemon/mcjd.jar or daemon/McjKotlinDaemon.java";
            return false;
        }
        std::string daemon_dir = get_cache_dir() + "/mcjd-" + tc.version;
        fs::create_directories(daemon_dir);
        std::string daemon_cls = daemon_dir + "/McjKotlinDaemon.class";

        bool need_compile = !fs::is_regular_file(daemon_cls);
        if (!need_compile) {
            std::error_code ec;
            if (fs::last_write_time(daemon_src, ec) > fs::last_write_time(daemon_cls, ec)) {
                need_compile = true;
            }
        }
        if (need_compile) {
            std::string javac_bin = (fs::path(jh) / "bin/javac").string();
            if (!fs::is_regular_file(javac_bin)) javac_bin = "/usr/bin/javac";
            std::string cmd = "\"" + javac_bin + "\" --release 17 -cp \"" + tc.build_tools_api + ":" + tc.stdlib +
                              "\" -d \"" + daemon_dir + "\" \"" + daemon_src + "\" 2>&1";
            FILE* p = popen(cmd.c_str(), "r");
            std::string out;
            if (p) {
                char b[512];
                while (fgets(b, sizeof(b), p)) out += b;
                int rc = pclose(p);
                if (rc != 0) {
                    err_out = "Failed to compile McjKotlinDaemon.java:\n" + out;
                    return false;
                }
            }
        }
        daemon_cp_entry = daemon_dir;
    }

    // Build daemon classpath
    std::string dcp = daemon_cp_entry + ":" + tc.build_tools_api + ":" + tc.build_tools_impl + ":" +
                      tc.compiler_embeddable + ":" + tc.stdlib;
    if (!tc.reflect.empty()) dcp += ":" + tc.reflect;
    if (!tc.daemon_embeddable.empty()) dcp += ":" + tc.daemon_embeddable;
    for (const auto& ex : tc.extra_jars) dcp += ":" + ex;

    std::string sock = get_daemon_socket_path();
    std::string log_path = "/tmp/mcj-daemon-" + std::to_string(getuid()) + ".log";

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
        int logfd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execl(java_bin.c_str(), "java",
              "-Xmx2g",
              "-XX:+UseParallelGC",
              "-cp", dcp.c_str(),
              "McjKotlinDaemon", sock.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }

    // Wait up to 15 seconds for daemon socket to come online
    for (int i = 0; i < 300; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (is_daemon_running()) return true;
    }

    std::string log_content;
    read_file_string(log_path, log_content);
    err_out = "Timed out waiting for mcjd daemon. Log:\n" + log_content;
    return false;
}

KotlinCompileResponse daemon_compile_kotlin(const KotlinToolchain& tc, const KotlinCompileRequest& req) {
    KotlinCompileResponse resp;
    std::string err;
    if (!ensure_daemon_started(tc, err)) {
        resp.output = err;
        return resp;
    }

    int fd = connect_unix_socket(get_daemon_socket_path());
    if (fd < 0) {
        resp.output = "Failed to connect to mcjd socket";
        return resp;
    }

    std::ostringstream msg;
    msg << "COMPILE\n";
    msg << "project_id=" << req.project_id << "\n";
    msg << "project_root=" << req.project_root << "\n";
    msg << "build_dir=" << req.build_dir << "\n";
    msg << "output_dir=" << req.output_dir << "\n";
    msg << "jvm_target=" << req.jvm_target << "\n";
    msg << "module_name=" << req.module_name << "\n";
    msg << "incremental=" << (req.incremental ? "1" : "0") << "\n";
    msg << "cp_unchanged=" << (req.classpath_unchanged ? "1" : "0") << "\n";
    msg << "clean_cache=" << (req.clean_cache ? "1" : "0") << "\n";
    for (const auto& c : req.classpath) msg << "cp=" << c << "\n";
    for (const auto& p : req.plugin_jars) msg << "plugin=" << p << "\n";
    for (const auto& po : req.plugin_options) msg << "plugin_opt=" << po << "\n";
    for (const auto& s : req.all_sources) msg << "src=" << s << "\n";
    for (const auto& m : req.modified_sources) msg << "mod=" << m << "\n";
    for (const auto& r : req.removed_sources) msg << "rem=" << r << "\n";
    msg << "END\n";

    send_all(fd, msg.str());
    shutdown(fd, SHUT_WR);
    std::string raw = recv_all(fd);
    close(fd);

    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        if (starts_with(line, "EXIT=")) {
            resp.exit_code = std::atoi(line.c_str() + 5);
            resp.ok = (resp.exit_code == 0);
        } else if (starts_with(line, "MS=")) {
            resp.daemon_ms = std::atof(line.c_str() + 3);
        } else if (starts_with(line, "LOG=")) {
            resp.output += line.substr(4) + "\n";
        }
    }
    return resp;
}

} // namespace mcj
