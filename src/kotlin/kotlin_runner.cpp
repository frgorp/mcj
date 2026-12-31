#include "kotlin/kotlin_runner.h"
#include "android/maven_resolver.h"
#include "common/util.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <unordered_set>

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__) && defined(__x86_64__)
#include "nos/image.h"
#endif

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

// DO NOT ENABLE BY DEFAULT:
// Experimental Kotlin `-Xbackend-threads` (e.g. `0` on many-core hosts) has an upstream
// Kotlin 2.0.21 concurrency race — reproduced even with MCJ_NOS=0 on unmodified
// `kotlin-compiler-embeddable-2.0.21.jar` — that intermittently drops 1–2
// `JvmPropertySignature.field` entries (-3 to -7 bytes) inside `@kotlin.Metadata.d1`
// on 0–3 of 1,702 classes in `memories` (`ConversationMergeResult`, `DefaultAppContainer`,
// `LanguageOption`). Default stays `1` (flag omitted in McjKotlinRunner, including during
// project-scoped mcj-nos warmup); callers may opt in explicitly via `MCJ_K2_BACKEND_THREADS`.
// Do NOT re-enable by default without re-verifying bit-exact determinism across repeated
// clean builds on a newer Kotlin version.
std::string resolve_backend_threads() {
    const char* env = std::getenv("MCJ_K2_BACKEND_THREADS");
    if (!env || !*env) return "1";
    std::string_view sv(env);
    bool valid = !sv.empty() && sv.size() <= 9;
    for (char c : sv) {
        if (c < '0' || c > '9') { valid = false; break; }
    }
    if (!valid) {
        std::cerr << "[mcj] ignoring invalid MCJ_K2_BACKEND_THREADS='" << sv
                  << "' (expected non-negative integer), using 1\n";
        return "1";
    }
    return std::string(sv);
}

fs::path canonical_or_norm(const std::string& s) {
    if (s.empty()) return {};
    std::error_code ec;
    fs::path p(s);
    fs::path wc = fs::weakly_canonical(p, ec);
    if (ec) {
        wc = fs::absolute(p, ec);
        if (ec) return p.lexically_normal();
        wc = wc.lexically_normal();
    }
    while (wc.has_relative_path() && (wc.filename().empty() || wc.filename() == ".")) {
        wc = wc.parent_path();
    }
    return wc;
}

bool is_path_under(const fs::path& p, const fs::path& root) {
    if (p.empty() || root.empty()) return false;
    auto pit = p.begin(), pend = p.end();
    auto rit = root.begin(), rend = root.end();
    for (; rit != rend; ++rit, ++pit) {
        if (pit == pend || *pit != *rit) return false;
    }
    return true;
}

// Collect canonical/normalized roots whose classpath entries are project-mutable (e.g. R.jar,
// java-classes/, main classes, friend paths). Entries under these roots (and all directories) are
// excluded from the nos-proj/ cache key, staged out of app/build during project warmup so the
// checkpoint holds zero FDs/VMAs into the project build dir, and kept out of global cp-snaps/.
std::vector<fs::path> collect_mutable_roots(const KotlinCompileRequest& req,
                                            const fs::path& cache_root) {
    std::vector<fs::path> roots;
    auto add = [&](const fs::path& r) {
        if (r.empty()) return;
        for (const auto& existing : roots) {
            if (existing == r) return;
        }
        roots.push_back(r);
    };
    fs::path proj_root = canonical_or_norm(req.project_root);
    fs::path build_dir = canonical_or_norm(req.build_dir);
    fs::path out_dir = canonical_or_norm(req.output_dir);
    fs::path home_root = canonical_or_norm(get_home_dir());
    std::error_code ec;
    fs::path tmp_root = canonical_or_norm(fs::temp_directory_path(ec).string());

    auto is_broad_root = [&](const fs::path& r) -> bool {
        if (r.empty() || r == r.root_path()) return true;
        if (!home_root.empty() && r == home_root) return true;
        if (!tmp_root.empty() && r == tmp_root) return true;
        if (!cache_root.empty() && (r == cache_root || is_path_under(cache_root, r))) return true;
        return false;
    };

    if (!proj_root.empty() && proj_root != proj_root.root_path() &&
        proj_root != home_root && proj_root != tmp_root) {
        add(proj_root);
    }
    if (!build_dir.empty() && !is_broad_root(build_dir)) {
        add(build_dir);
        // Widen to build_dir's parent for nested work/variant dirs (e.g. k2-work, debug, release,
        // test) so sibling R.jar / java-classes / main-classes outside project_root are caught —
        // without ever widening in CLI mode where build_dir is <cache_dir>/cli-k2.
        std::string fn = build_dir.filename().string();
        fs::path parent = build_dir.parent_path();
        if ((fn == "k2-work" || fn == "debug" || fn == "release" || fn == "test") &&
            parent != build_dir && !is_broad_root(parent)) {
            add(parent);
            if (fn == "k2-work") {
                std::string pfn = parent.filename().string();
                fs::path gp = parent.parent_path();
                if ((pfn == "debug" || pfn == "release" || pfn == "test") &&
                    gp != parent && !is_broad_root(gp)) {
                    add(gp);
                }
            }
        }
    }
    if (!out_dir.empty() && !is_broad_root(out_dir)) {
        add(out_dir);
    }
    for (const auto& f : req.friend_paths) {
        fs::path fp = canonical_or_norm(f);
        if (!fp.empty() && !is_broad_root(fp)) add(fp);
    }
    return roots;
}

bool is_mutable_cp_entry(const std::string& entry,
                         const std::vector<fs::path>& mutable_roots,
                         const fs::path& cache_root) {
    if (entry.empty()) return false;
    std::error_code ec;
    if (fs::is_directory(entry, ec)) return true;
    fs::path canon = canonical_or_norm(entry);
    if (canon.empty()) return false;
    if (!cache_root.empty() &&
        (is_path_under(canon, cache_root / "maven") ||
         is_path_under(canon, cache_root / "aar-unpacked"))) {
        return false;
    }
    for (const auto& r : mutable_roots) {
        if (is_path_under(canon, r)) return true;
    }
    return false;
}

std::string build_compile_request_payload(const KotlinCompileRequest& req,
                                          const std::string& global_snap_dir,
                                          const std::string& backend_threads,
                                          const std::vector<fs::path>& mutable_roots,
                                          bool absolutize_paths,
                                          const std::string& checkpoint_ready = "",
                                          const std::vector<fs::path>& forbid_prefixes = {}) {
    auto norm = [&](const std::string& p) -> std::string {
        if (!absolutize_paths || p.empty()) return p;
        std::error_code ec;
        fs::path ap = fs::absolute(p, ec);
        return ec ? p : ap.lexically_normal().string();
    };
    std::ostringstream out;
    out << "COMPILE\n";
    out << "project_id=" << req.project_id << "\n";
    out << "project_root=" << norm(req.project_root) << "\n";
    out << "build_dir=" << norm(req.build_dir) << "\n";
    out << "output_dir=" << norm(req.output_dir) << "\n";
    out << "jvm_target=" << req.jvm_target << "\n";
    out << "module_name=" << req.module_name << "\n";
    if (!global_snap_dir.empty()) out << "global_snap_dir=" << norm(global_snap_dir) << "\n";
    out << "backend_threads=" << backend_threads << "\n";
    for (const auto& r : mutable_roots) out << "exclude_global_root=" << r.string() << "\n";
    if (!checkpoint_ready.empty()) out << "checkpoint_ready=" << norm(checkpoint_ready) << "\n";
    for (const auto& fp : forbid_prefixes) out << "forbid_root=" << fp.string() << "\n";
    out << "incremental=" << (req.incremental ? "1" : "0") << "\n";
    out << "cp_unchanged=" << (req.classpath_unchanged ? "1" : "0") << "\n";
    out << "clean_cache=" << (req.clean_cache ? "1" : "0") << "\n";
    for (const auto& c : req.classpath) out << "cp=" << norm(c) << "\n";
    for (const auto& f : req.friend_paths) out << "friend=" << norm(f) << "\n";
    for (const auto& p : req.plugin_jars) out << "plugin=" << norm(p) << "\n";
    for (const auto& po : req.plugin_options) out << "plugin_opt=" << po << "\n";
    for (const auto& s : req.all_sources) out << "src=" << norm(s) << "\n";
    for (const auto& m : req.modified_sources) out << "mod=" << norm(m) << "\n";
    for (const auto& r : req.removed_sources) out << "rem=" << norm(r) << "\n";
    out << "END\n";
    return out.str();
}

void parse_runner_output(const std::string& raw, int status, KotlinCompileResponse& resp, bool& saw_exit) {
    resp = KotlinCompileResponse{};
    saw_exit = false;
    std::istringstream iss(raw);
    std::string line;
    std::string non_protocol;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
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
        resp.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
        resp.ok = false;
        if (!non_protocol.empty()) resp.output += non_protocol;
    }
}

bool write_file_mode(const std::string& path, const std::string& data, mode_t mode) {
    int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, mode);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < data.size()) {
        ssize_t w = ::write(fd, data.data() + off, data.size() - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    return ::close(fd) == 0;
}

int waitpid_eintr(pid_t pid, int* status) {
    int r;
    do {
        r = static_cast<int>(::waitpid(pid, status, 0));
    } while (r < 0 && errno == EINTR);
    return r;
}

#if defined(__linux__) && defined(__x86_64__)

// Ergonomic HotSpot GC/JIT thread clamping for mcj-nos JVM launches (FR-37a).
// Defaults to ParallelGCThreads=2 and CICompilerCount=2 (overridable via
// MCJ_NOS_GC_THREADS / MCJ_NOS_CI_THREADS; 0 = omit flag / JVM ergonomic default).
constexpr int kDefaultNosGcThreads = 2;
constexpr int kDefaultNosCiThreads = 2;

int resolve_nos_thread_env(const char* env_name, int def_val, int min_nonzero) {
    const char* env = std::getenv(env_name);
    if (!env || !*env) return def_val;
    std::string_view sv(env);
    bool valid = !sv.empty() && sv.size() <= 4;
    for (char c : sv) {
        if (c < '0' || c > '9') { valid = false; break; }
    }
    if (valid) {
        int val = std::atoi(std::string(sv).c_str());
        if (val == 0 || (val >= min_nonzero && val <= 256)) return val;
    }
    std::cerr << "[mcj-nos] ignoring invalid " << env_name << "='" << sv
              << "' (expected 0 or " << min_nonzero << "..256), using " << def_val << "\n";
    return def_val;
}

std::vector<std::string> build_nos_jvm_args(int gc_threads, int ci_threads) {
    std::vector<std::string> args = {
        "-Xms64m",
        "-Xmx2g",
        "-XX:+UseParallelGC",
        "-XX:MinHeapFreeRatio=10",
        "-XX:MaxHeapFreeRatio=20",
        "-XX:-UsePerfData",
        "-XX:+DisableAttachMechanism",
    };
    if (gc_threads > 0) {
        args.push_back("-XX:ParallelGCThreads=" + std::to_string(gc_threads));
    }
    if (ci_threads > 0) {
        args.push_back("-XX:CICompilerCount=" + std::to_string(ci_threads));
    }
    return args;
}

std::string join_nos_jvm_flags(const std::vector<std::string>& args) {
    std::string out;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) out.push_back(' ');
        out += args[i];
    }
    return out;
}

bool nos_ic_upgrade_enabled() {
    const char* env = std::getenv("MCJ_NOS_IC_UPGRADE");
    return !(env && std::string_view(env) == "0");
}

bool is_incremental_edit_request(const KotlinCompileRequest& req) {
    if (!req.incremental || req.clean_cache) return false;
    if (req.modified_sources.empty() && req.removed_sources.empty()) return false;
    std::error_code ec;
    fs::path shrunk = fs::path(req.build_dir) / "ic-work/shrunk-classpath-snapshot.bin";
    return fs::is_regular_file(shrunk, ec);
}

std::string find_mcj_nos() {
    std::string self = get_self_exe_path();
    if (self.empty()) return "";
    fs::path exe_dir = fs::path(self).parent_path();
    std::error_code ec;
    for (const fs::path& cand : {exe_dir / "mcj-nos", exe_dir / "../bin/mcj-nos"}) {
        if (fs::is_regular_file(cand, ec) && ::access(cand.c_str(), X_OK) == 0) {
            fs::path can = fs::canonical(cand, ec);
            return ec ? cand.string() : can.string();
        }
    }
    return "";
}

bool nos_enabled() {
    const char* env = std::getenv("MCJ_NOS");
    return !(env && std::string_view(env) == "0");
}

bool use_project_zygote(const std::string& project_id) {
    if (const char* env = std::getenv("MCJ_NOS_PROJECT")) {
        std::string_view sv(env);
        if (sv == "0") return false;
        if (sv == "1") return true;
    }
    return !project_id.empty() && !starts_with(project_id, "cli:");
}

// Default LRU cap per zygote directory (nos/ and nos-proj/ independently).
// MCJ_NOS_MAX_IMAGES=0 disables LRU eviction while still pruning stale/corrupt images.
constexpr size_t kDefaultNosMaxImages = 4;

size_t resolve_nos_max_images() {
    const char* env = std::getenv("MCJ_NOS_MAX_IMAGES");
    if (!env || !*env) return kDefaultNosMaxImages;
    std::string_view sv(env);
    bool valid = !sv.empty() && sv.size() <= 9;
    for (char c : sv) {
        if (c < '0' || c > '9') { valid = false; break; }
    }
    if (!valid) {
        std::cerr << "[mcj-nos] ignoring invalid MCJ_NOS_MAX_IMAGES='" << sv
                  << "' (expected non-negative integer), using " << kDefaultNosMaxImages << "\n";
        return kDefaultNosMaxImages;
    }
    return static_cast<size_t>(std::strtoull(std::string(sv).c_str(), nullptr, 10));
}

struct FlockGuard {
    int fd = -1;
    FlockGuard() = default;
    explicit FlockGuard(int f) : fd(f) {}
    FlockGuard(const FlockGuard&) = delete;
    FlockGuard& operator=(const FlockGuard&) = delete;
    FlockGuard(FlockGuard&& o) noexcept : fd(o.fd) { o.fd = -1; }
    FlockGuard& operator=(FlockGuard&& o) noexcept {
        if (this != &o) { reset(); fd = o.fd; o.fd = -1; }
        return *this;
    }
    void reset() {
        if (fd >= 0) {
            ::flock(fd, LOCK_UN);
            ::close(fd);
            fd = -1;
        }
    }
    bool valid() const { return fd >= 0; }
    ~FlockGuard() { reset(); }
};

// Acquire an advisory flock (with O_CLOEXEC so checkpointed/restored children never inherit it),
// verifying the locked inode still matches the directory entry in case a pruner unlinked it.
FlockGuard acquire_nos_lock(const std::string& lock_file, bool shared, bool nonblocking) {
    int op = (shared ? LOCK_SH : LOCK_EX) | (nonblocking ? LOCK_NB : 0);
    for (int tries = 0; tries < 8; ++tries) {
        int fd = ::open(lock_file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return {};
        int r;
        do {
            r = ::flock(fd, op);
        } while (r != 0 && errno == EINTR);
        if (r != 0) {
            ::close(fd);
            return {};
        }
        struct stat fst{}, pst{};
        if (::fstat(fd, &fst) == 0 && ::lstat(lock_file.c_str(), &pst) == 0 &&
            fst.st_ino == pst.st_ino && fst.st_dev == pst.st_dev) {
            return FlockGuard(fd);
        }
        ::flock(fd, LOCK_UN);
        ::close(fd);
    }
    return {};
}

void touch_nos_used(const std::string& image_dir) {
    (void)::utimensat(AT_FDCWD, image_dir.c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
}

using LruStamp = std::pair<int64_t, int64_t>; // {tv_sec, tv_nsec}

bool stat_mtime(const std::string& path, LruStamp& out) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return false;
    out = {static_cast<int64_t>(st.st_mtim.tv_sec), static_cast<int64_t>(st.st_mtim.tv_nsec)};
    return true;
}

LruStamp get_nos_lru_stamp(const std::string& image_dir, const std::string& used_file) {
    LruStamp best{0, 0};
    LruStamp ds{};
    if (stat_mtime(image_dir, ds)) best = ds;
    LruStamp us{};
    if (stat_mtime(used_file, us) && us > best) best = us;
    return best;
}

std::string read_current_boot_id() {
    std::ifstream in("/proc/sys/kernel/random/boot_id");
    std::string s;
    if (!std::getline(in, s)) return "";
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

// Cap restore-then-checkpoint chaining depth so repeated cross-project reuse never
// accumulates unbounded restorer scratch islands.
constexpr int kMaxNosChainDepth = 8;

bool parse_nos_key_meta(const std::string& key_path,
                        std::string& header_out,
                        std::string& nos_sig_out,
                        std::string& toolchain_out) {
    header_out.clear();
    nos_sig_out.clear();
    toolchain_out.clear();
    std::ifstream in(key_path);
    if (!in) return false;
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first) {
            header_out = line;
            first = false;
            continue;
        }
        if (starts_with(line, "nos=")) {
            nos_sig_out = line.substr(4);
        } else if (starts_with(line, "toolchain=")) {
            toolchain_out = line.substr(10);
        }
        if (!nos_sig_out.empty() && !toolchain_out.empty()) break;
    }
    return !header_out.empty();
}

bool key_matches_nos_sig(const std::string& key_path, const std::string& current_nos_sig) {
    std::string header, nos_sig, toolchain;
    if (!parse_nos_key_meta(key_path, header, nos_sig, toolchain)) return false;
    if (header != "mcj-nos-proj-key-v3" && header != "mcj-nos-key-v2") return false;
    return nos_sig == current_nos_sig && !toolchain.empty();
}

bool key_matches_toolchain(const std::string& key_path,
                           const std::string& current_nos_sig,
                           const std::string& want_toolchain) {
    std::string header, nos_sig, toolchain;
    if (!parse_nos_key_meta(key_path, header, nos_sig, toolchain)) return false;
    if (header != "mcj-nos-proj-key-v3" && header != "mcj-nos-key-v2") return false;
    return nos_sig == current_nos_sig && toolchain == want_toolchain;
}

int read_chain_depth(const std::string& chain_path) {
    std::string content;
    if (!read_file_string(chain_path, content)) return 0;
    std::string t = trim(content);
    if (t.empty()) return 0;
    int v = std::atoi(t.c_str());
    return v < 0 ? 0 : v;
}

// Must match `Magic` in src/nos/main.cpp (v3 binary metadata header).
bool meta_header_valid(const std::string& meta_path, const std::string& current_boot_id) {
    int fd = ::open(meta_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    nos::Header h{};
    size_t got = 0;
    auto* dst = reinterpret_cast<uint8_t*>(&h);
    while (got < sizeof(h)) {
        ssize_t r = ::read(fd, dst + got, sizeof(h) - got);
        if (r > 0) {
            got += static_cast<size_t>(r);
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            ::close(fd);
            return false;
        }
    }
    ::close(fd);

    static constexpr char kNosMagic[8] = {'M', 'C', 'J', 'N', 'O', 'S', '\0', '\3'};
    if (std::memcmp(h.magic, kNosMagic, sizeof(h.magic)) != 0) return false;
    if (h.threads <= 0 || h.threads > nos::MaxThreads ||
        h.files < 0 || h.files > nos::MaxFiles ||
        h.maps <= 0 || h.maps > nos::MaxMaps ||
        h.runs <= 0 || h.runs > nos::MaxRuns) {
        return false;
    }
    if (!current_boot_id.empty()) {
        if (current_boot_id.size() >= sizeof(h.host.boot_id)) return false;
        char want[sizeof(h.host.boot_id)]{};
        std::memcpy(want, current_boot_id.data(), current_boot_id.size());
        if (std::memcmp(h.host.boot_id, want, sizeof(want)) != 0) return false;
    }
    return true;
}

bool is_prunable_nos_stem(const std::string& stem) {
    if (stem.empty() || stem == "home" || stem == "tmp") return false;
    if (starts_with(stem, "ready-") || starts_with(stem, "warm-req-") ||
        starts_with(stem, "req-") || starts_with(stem, "upg-") ||
        starts_with(stem, "old-")) {
        return false;
    }
    if (stem.find('.') != std::string::npos) return false;
    return true;
}

void remove_nos_entry_locked(const std::string& nos_dir, const std::string& stem, FlockGuard& lock) {
    std::error_code ec;
    std::string base = nos_dir + "/" + stem;
    fs::remove(base + ".key", ec);
    fs::remove(base + ".fail", ec);
    fs::remove(base + ".used", ec);
    fs::remove(base + ".chain", ec);
    fs::remove(base + ".ic", ec);
    fs::remove_all(base, ec);
    ::unlink((base + ".lock").c_str());
    lock.reset();
}

// Reclaim stale `upg-<hash>-<pid>` / `old-<hash>-<pid>` directories left behind if a prior
// mcj process was killed mid-upgrade. Safe against live upgraders because an active upgrader
// holds LOCK_EX on `<hash>.lock` for the full lifetime of its staging/backup directories.
size_t sweep_stale_upgrade_dirs(const std::string& nos_dir, const std::string& locked_hash) {
    std::error_code ec;
    if (!fs::is_directory(nos_dir, ec)) return 0;

    pid_t self_pid = ::getpid();
    size_t swept = 0;
    for (const auto& entry : fs::directory_iterator(nos_dir, ec)) {
        std::string name = entry.path().filename().string();
        if (!starts_with(name, "upg-") && !starts_with(name, "old-")) continue;
        fs::file_status st = entry.symlink_status(ec);
        if (ec || fs::is_symlink(st) || !fs::is_directory(st)) continue;

        size_t dash = name.rfind('-');
        if (dash == std::string::npos || dash <= 4 || dash + 1 >= name.size()) continue;
        std::string hash_part = name.substr(4, dash - 4);
        std::string pid_part = name.substr(dash + 1);
        if (hash_part.empty() || hash_part.find('.') != std::string::npos ||
            hash_part.find('/') != std::string::npos) {
            continue;
        }
        bool pid_digits = !pid_part.empty() && pid_part.size() <= 9;
        for (char c : pid_part) {
            if (c < '0' || c > '9') { pid_digits = false; break; }
        }
        if (!pid_digits) continue;
        pid_t owner_pid = static_cast<pid_t>(std::atoi(pid_part.c_str()));
        if (owner_pid == self_pid) continue;

        if (!locked_hash.empty() && hash_part == locked_hash) {
            // Caller already holds LOCK_EX on locked_hash.lock; no other upgrader can own this slot.
            fs::remove_all(entry.path(), ec);
            if (!ec) ++swept;
            continue;
        }

        std::string img = nos_dir + "/" + hash_part;
        std::string hlock = img + ".lock";
        if (fs::exists(hlock, ec)) {
            FlockGuard lk = acquire_nos_lock(hlock, /*shared=*/false, /*nonblocking=*/true);
            if (!lk.valid()) continue;
            fs::remove_all(entry.path(), ec);
            if (!ec) ++swept;
            bool has_any = fs::exists(img, ec) || fs::exists(img + ".key", ec) ||
                           fs::exists(img + ".fail", ec) || fs::exists(img + ".used", ec) ||
                           fs::exists(img + ".chain", ec) || fs::exists(img + ".ic", ec);
            if (!has_any) {
                ::unlink(hlock.c_str());
            }
        } else if (owner_pid <= 0 || (::kill(owner_pid, 0) == -1 && errno == ESRCH)) {
            fs::remove_all(entry.path(), ec);
            if (!ec) ++swept;
        }
    }
    return swept;
}

// FR-23: Prune stale zygote images (superseded nos_sig, invalid/missing meta.bin, mismatched
// boot_id, or orphaned .key/.fail/.used sidecars) and enforce per-directory LRU cap.
// Always skips home/, tmp/, active_hash, and any image whose .lock cannot be acquired via
// LOCK_EX | LOCK_NB (e.g. concurrent restores holding LOCK_SH or warmups holding LOCK_EX).
void prune_nos_images(const std::string& nos_dir,
                      const std::string& active_hash,
                      const std::string& current_nos_sig,
                      size_t max_images) {
    std::error_code ec;
    if (!fs::is_directory(nos_dir, ec)) return;

    std::string boot_id = read_current_boot_id();
    std::unordered_set<std::string> stems;
    for (const auto& entry : fs::directory_iterator(nos_dir, ec)) {
        std::string name = entry.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        fs::file_status st = entry.symlink_status(ec);
        if (ec || fs::is_symlink(st)) continue;
        if (fs::is_directory(st)) {
            if (is_prunable_nos_stem(name)) stems.insert(name);
        } else if (fs::is_regular_file(st)) {
            std::string stem;
            if (ends_with(name, ".key")) stem = name.substr(0, name.size() - 4);
            else if (ends_with(name, ".fail")) stem = name.substr(0, name.size() - 5);
            else if (ends_with(name, ".used")) stem = name.substr(0, name.size() - 5);
            else if (ends_with(name, ".chain")) stem = name.substr(0, name.size() - 6);
            else if (ends_with(name, ".ic")) stem = name.substr(0, name.size() - 3);
            if (!stem.empty() && is_prunable_nos_stem(stem)) stems.insert(stem);
        }
    }

    auto is_orphan_or_stale = [&](const std::string& stem) -> bool {
        std::error_code iec;
        std::string img = nos_dir + "/" + stem;
        if (!fs::is_directory(img, iec)) return true;
        if (!key_matches_nos_sig(img + ".key", current_nos_sig)) return true;
        if (!meta_header_valid(img + "/meta.bin", boot_id)) return true;
        return false;
    };

    struct ValidCandidate {
        std::string stem;
        LruStamp lru;
    };
    std::vector<ValidCandidate> valid_others;
    size_t pruned_count = sweep_stale_upgrade_dirs(nos_dir, active_hash);

    // Pass 1: evict stale images and orphaned sidecars.
    for (const auto& stem : stems) {
        if (stem == active_hash) continue;
        std::string img = nos_dir + "/" + stem;
        if (is_orphan_or_stale(stem)) {
            FlockGuard lk = acquire_nos_lock(img + ".lock", /*shared=*/false, /*nonblocking=*/true);
            if (!lk.valid()) continue;
            // Re-check after acquiring lock in case a concurrent warmup just replaced it.
            bool has_any = fs::exists(img, ec) || fs::exists(img + ".key", ec) ||
                           fs::exists(img + ".fail", ec) || fs::exists(img + ".used", ec) ||
                           fs::exists(img + ".chain", ec) || fs::exists(img + ".ic", ec);
            if (!has_any) {
                ::unlink((img + ".lock").c_str());
                continue;
            }
            if (!is_orphan_or_stale(stem)) {
                valid_others.push_back({stem, get_nos_lru_stamp(img, img + ".used")});
                continue;
            }
            remove_nos_entry_locked(nos_dir, stem, lk);
            ++pruned_count;
        } else {
            valid_others.push_back({stem, get_nos_lru_stamp(img, img + ".used")});
        }
    }

    // Pass 2: enforce per-directory LRU cap (max_images == 0 disables LRU eviction).
    if (max_images > 0) {
        bool has_active = !active_hash.empty() && fs::is_directory(nos_dir + "/" + active_hash, ec);
        size_t total_valid = valid_others.size() + (has_active ? 1 : 0);
        if (total_valid > max_images) {
            std::sort(valid_others.begin(), valid_others.end(),
                      [](const ValidCandidate& a, const ValidCandidate& b) {
                          if (a.lru != b.lru) return a.lru < b.lru;
                          return a.stem < b.stem;
                      });
            for (const auto& cand : valid_others) {
                if (total_valid <= max_images) break;
                std::string img = nos_dir + "/" + cand.stem;
                FlockGuard lk = acquire_nos_lock(img + ".lock", /*shared=*/false, /*nonblocking=*/true);
                if (!lk.valid()) continue;
                if (!fs::is_directory(img, ec)) {
                    --total_valid;
                    continue;
                }
                // Skip if a concurrent restore/warmup refreshed its LRU timestamp while unlocked.
                if (get_nos_lru_stamp(img, img + ".used") > cand.lru) continue;
                remove_nos_entry_locked(nos_dir, cand.stem, lk);
                --total_valid;
                ++pruned_count;
            }
        }
    }

    if (pruned_count > 0) {
        std::string label = fs::path(nos_dir).filename().string();
        std::cerr << "[mcj-nos] pruned " << pruned_count
                  << " stale/old zygote image(s) from " << label << "\n";
    }
}

std::string file_stat_sig(const std::string& path, bool canonicalize = false) {
    std::string p = path;
    if (canonicalize) {
        std::error_code ec;
        fs::path can = fs::canonical(path, ec);
        if (!ec) p = can.string();
    }
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) return p + "|missing";
    std::ostringstream oss;
    oss << p << "|" << st.st_size << "|" << st.st_mtim.tv_sec << "." << st.st_mtim.tv_nsec;
    return oss.str();
}

std::string sha1_hex_short(const std::string& s) {
    uint8_t digest[20];
    sha1_compute(reinterpret_cast<const uint8_t*>(s.data()), s.size(), digest);
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 16; ++i) {
        out.push_back(kHex[(digest[i] >> 4) & 0xF]);
        out.push_back(kHex[digest[i] & 0xF]);
    }
    return out;
}

uint64_t dir_size_bytes(const fs::path& dir) {
    uint64_t total = 0;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec)) total += e.file_size(ec);
    }
    return total;
}

struct BaseImageCandidate {
    std::string nos_dir;
    std::string stem;
    std::string image_dir;
    std::string key_file;
    std::string lock_file;
    LruStamp lru;
    bool is_proj = false;
    int chain_depth = 0;
};

// Locate compatible existing warm snapshots matching the exact same toolchain key
// (nos binary, JDK binary, jvm_target, JVM flags, runner/K2 classpath, compiler plugin JARs).
// Searches both nos-proj/ siblings and generic nos/, preferring project-warmed and most recently
// used images.
std::vector<BaseImageCandidate> find_compatible_base_images(const std::string& cache_dir,
                                                            const std::string& target_nos_dir,
                                                            const std::string& target_hash,
                                                            const std::string& current_nos_sig,
                                                            const std::string& toolchain_hash) {
    std::vector<BaseImageCandidate> out;
    std::string boot_id = read_current_boot_id();

    auto scan_dir = [&](const std::string& dir, bool is_proj) {
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) return;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            std::string stem = entry.path().filename().string();
            if (!is_prunable_nos_stem(stem)) continue;
            if (dir == target_nos_dir && stem == target_hash) continue;
            fs::file_status st = entry.symlink_status(ec);
            if (ec || fs::is_symlink(st) || !fs::is_directory(st)) continue;
            std::string img = dir + "/" + stem;
            std::string kf = img + ".key";
            if (!key_matches_toolchain(kf, current_nos_sig, toolchain_hash)) continue;
            if (!meta_header_valid(img + "/meta.bin", boot_id)) continue;
            int depth = read_chain_depth(img + ".chain");
            if (depth >= kMaxNosChainDepth) continue;
            BaseImageCandidate cand;
            cand.nos_dir = dir;
            cand.stem = stem;
            cand.image_dir = img;
            cand.key_file = kf;
            cand.lock_file = img + ".lock";
            cand.lru = get_nos_lru_stamp(img, img + ".used");
            cand.is_proj = is_proj;
            cand.chain_depth = depth;
            out.push_back(std::move(cand));
        }
    };

    scan_dir(cache_dir + "/nos-proj", /*is_proj=*/true);
    scan_dir(cache_dir + "/nos", /*is_proj=*/false);

    std::sort(out.begin(), out.end(), [](const BaseImageCandidate& a, const BaseImageCandidate& b) {
        if (a.is_proj != b.is_proj) return a.is_proj > b.is_proj;
        if (a.lru != b.lru) return a.lru > b.lru;
        if (a.chain_depth != b.chain_depth) return a.chain_depth < b.chain_depth;
        return a.stem < b.stem;
    });
    return out;
}

// Compute canonical forbidden prefixes representing mutable project/build directories that must
// never appear as open FDs or file-backed VMAs in a saved mcj-nos checkpoint (FR-20 / FR-36).
// Any root containing an immutable runtime/toolchain file (e.g. CLI mode run from inside the mcj
// repo where runner/mcj-kotlin-runner.jar lives under project_root) is excluded as a blanket
// prefix while still forbidding build_dir, output_dir, friend_paths, and mutable CP entries.
std::vector<fs::path> collect_forbid_prefixes(const KotlinCompileRequest& req,
                                              const std::vector<fs::path>& mutable_roots,
                                              const std::vector<std::string>& rcp_entries,
                                              const std::vector<std::string>& plugin_jars,
                                              const std::string& java_bin,
                                              const fs::path& cache_root) {
    std::vector<fs::path> immutables;
    auto add_imm = [&](const fs::path& p) {
        if (!p.empty()) immutables.push_back(p);
    };
    add_imm(canonical_or_norm(java_bin));
    for (const auto& e : rcp_entries) add_imm(canonical_or_norm(e));
    for (const auto& pj : plugin_jars) add_imm(canonical_or_norm(pj));
    if (!cache_root.empty()) {
        add_imm(cache_root / "maven");
        add_imm(cache_root / "aar-unpacked");
    }

    auto contains_immutable = [&](const fs::path& root) -> bool {
        if (root.empty() || root == root.root_path()) return true;
        for (const auto& imm : immutables) {
            if (is_path_under(imm, root)) return true;
        }
        return false;
    };

    std::vector<fs::path> raw;
    auto add_raw = [&](const fs::path& p) {
        if (p.empty() || contains_immutable(p)) return;
        raw.push_back(p);
    };
    for (const auto& r : mutable_roots) add_raw(r);
    for (const auto& c : req.classpath) {
        if (is_mutable_cp_entry(c, mutable_roots, cache_root)) {
            add_raw(canonical_or_norm(c));
        }
    }
    for (const auto& f : req.friend_paths) {
        if (is_mutable_cp_entry(f, mutable_roots, cache_root)) {
            add_raw(canonical_or_norm(f));
        }
    }

    // Deduplicate and drop child prefixes already covered by a shorter ancestor prefix.
    std::sort(raw.begin(), raw.end(), [](const fs::path& a, const fs::path& b) {
        return a.string().size() < b.string().size();
    });
    std::vector<fs::path> out;
    for (const auto& p : raw) {
        bool covered = false;
        for (const auto& existing : out) {
            if (is_path_under(p, existing)) {
                covered = true;
                break;
            }
        }
        if (!covered) out.push_back(p);
    }
    return out;
}

bool is_permanent_host_ckpt_err(const std::string& diag) {
    return diag.find("noexec filesystem") != std::string::npos ||
           diag.find("XSAVE required") != std::string::npos ||
           diag.find("requires 4K pages") != std::string::npos ||
           diag.find("unsupported XSTATE size") != std::string::npos ||
           diag.find("seize: Operation not permitted") != std::string::npos ||
           diag.find("seize: Permission denied") != std::string::npos ||
           diag.find("no set-id execution") != std::string::npos;
}

// Execute a real compilation inside mcj-nos checkpoint (either bootstrapping from a compatible
// warm base image via restore-then-checkpoint chaining or starting a single cold JVM) and
// piggyback the resulting warmed snapshot into `image_dir`.
bool run_nos_piggyback_checkpoint(const std::string& nos_bin,
                                  const std::string& java_bin,
                                  const std::vector<std::string>& jvm_args,
                                  const std::string& rcp,
                                  const std::string& nos_dir,
                                  const std::string& image_dir,
                                  const std::string& key_file,
                                  const std::string& hash,
                                  const std::string& global_snap_dir,
                                  const std::string& backend_threads,
                                  const std::vector<fs::path>& mutable_roots,
                                  const std::vector<fs::path>& forbid_prefixes,
                                  bool project_mode,
                                  const KotlinCompileRequest& req,
                                  const BaseImageCandidate* base,
                                  KotlinCompileResponse& resp,
                                  bool& saw_exit,
                                  bool& ckpt_ok,
                                  std::string& diag_out) {
    saw_exit = false;
    ckpt_ok = false;
    diag_out.clear();
    resp = KotlinCompileResponse{};

    std::error_code ec;
    // Persistent empty 0700 HOME/TMPDIR under <cache>/nos*/ so no user secrets leak into the
    // checkpoint AND Java's cached user.home / java.io.tmpdir remain valid directories on restore.
    fs::path env_home = fs::path(nos_dir) / "home";
    fs::path env_tmp = fs::path(nos_dir) / "tmp";
    fs::create_directories(env_home, ec);
    fs::create_directories(env_tmp, ec);
    ::chmod(env_home.c_str(), 0700);
    ::chmod(env_tmp.c_str(), 0700);

    std::string pid_tag = std::to_string(getpid()) + "-" + hash.substr(0, 8);
    std::string ready_file = nos_dir + "/ready-" + pid_tag;
    std::string req_file = nos_dir + "/req-" + pid_tag + ".txt";
    fs::remove(ready_file, ec);
    fs::remove(ready_file + ".tmp", ec);

    std::string piggy_payload = build_compile_request_payload(
        req, global_snap_dir, backend_threads, mutable_roots,
        /*absolutize_paths=*/true, ready_file, forbid_prefixes);
    if (!write_file_mode(req_file, piggy_payload, 0600)) {
        diag_out = "failed to write compile request file";
        return false;
    }

    // Build scrubbed environment before fork (async-signal-safe execve).
    std::vector<std::string> env_store;
    for (const char* k : {"PATH", "LANG", "LC_ALL", "JAVA_HOME", "_JAVA_OPTIONS"}) {
        if (const char* v = std::getenv(k)) {
            env_store.push_back(std::string(k) + "=" + v);
        }
    }
    env_store.push_back("HOME=" + env_home.string());
    env_store.push_back("TMPDIR=" + env_tmp.string());
    // Cap glibc malloc arenas so high-core hosts do not retain hundreds of MiB of per-thread
    // native heap arenas in the checkpointed image.
    env_store.push_back("MALLOC_ARENA_MAX=4");
    std::vector<char*> envp;
    envp.reserve(env_store.size() + 1);
    for (auto& s : env_store) envp.push_back(s.data());
    envp.push_back(nullptr);

    std::string timeout_ms = project_mode ? "240000" : "120000";
    std::vector<std::string> arg_store = {
        nos_bin, "checkpoint", image_dir,
        "--wait-stdin", ready_file,
        "--stdin-file", req_file,
        "--key-file", key_file,
        "--timeout-ms", timeout_ms,
    };
    for (const auto& fp : forbid_prefixes) {
        arg_store.push_back("--forbid-prefix");
        arg_store.push_back(fp.string());
    }
    arg_store.push_back("--");
    if (base != nullptr) {
        arg_store.push_back(nos_bin);
        arg_store.push_back("restore");
        arg_store.push_back(base->image_dir);
        arg_store.push_back("--key-file");
        arg_store.push_back(base->key_file);
    } else {
        arg_store.push_back(java_bin);
        for (const auto& flag : jvm_args) {
            arg_store.push_back(flag);
        }
        arg_store.push_back("-cp");
        arg_store.push_back(rcp);
        arg_store.push_back("McjKotlinRunner");
        arg_store.push_back("--nos-loop");
    }
    std::vector<char*> argv;
    argv.reserve(arg_store.size() + 1);
    for (auto& s : arg_store) argv.push_back(s.data());
    argv.push_back(nullptr);

    int out_pipe[2];
    int err_pipe[2];
    if (::pipe(out_pipe) != 0) {
        fs::remove(req_file, ec);
        diag_out = "pipe() failed";
        return false;
    }
    if (::pipe(err_pipe) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        fs::remove(req_file, ec);
        diag_out = "pipe() failed";
        return false;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        ::close(err_pipe[0]); ::close(err_pipe[1]);
        fs::remove(req_file, ec);
        diag_out = "fork() failed";
        return false;
    }
    if (pid == 0) {
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[1]);
        ::close(err_pipe[1]);
        // Keep checkpoint cwd on a stable, always-accessible directory (never a project dir).
        if (::chdir("/tmp") != 0) (void)::chdir("/");
        ::execve(nos_bin.c_str(), argv.data(), envp.data());
        _exit(127);
    }

    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    int out_fd = out_pipe[0];
    int err_fd = err_pipe[0];
    int ofl = ::fcntl(out_fd, F_GETFL, 0);
    int efl = ::fcntl(err_fd, F_GETFL, 0);
    if (ofl >= 0) ::fcntl(out_fd, F_SETFL, ofl | O_NONBLOCK);
    if (efl >= 0) ::fcntl(err_fd, F_SETFL, efl | O_NONBLOCK);

    std::string raw_out;
    std::string raw_err;
    char buf[8192];
    while (out_fd >= 0 || err_fd >= 0) {
        struct pollfd fds[2];
        nfds_t nfds = 0;
        int out_idx = -1, err_idx = -1;
        if (out_fd >= 0) {
            out_idx = static_cast<int>(nfds);
            fds[nfds++] = {out_fd, POLLIN, 0};
        }
        if (err_fd >= 0) {
            err_idx = static_cast<int>(nfds);
            fds[nfds++] = {err_fd, POLLIN, 0};
        }
        int pr = ::poll(fds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        auto drain = [&](int& fd, std::string& dst) {
            for (;;) {
                ssize_t r = ::read(fd, buf, sizeof(buf));
                if (r > 0) {
                    dst.append(buf, static_cast<size_t>(r));
                } else if (r < 0 && errno == EINTR) {
                    continue;
                } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    break;
                } else {
                    ::close(fd);
                    fd = -1;
                    break;
                }
            }
        };
        if (out_idx >= 0 && fds[out_idx].revents != 0) drain(out_fd, raw_out);
        if (err_idx >= 0 && fds[err_idx].revents != 0) drain(err_fd, raw_err);
    }
    if (out_fd >= 0) ::close(out_fd);
    if (err_fd >= 0) ::close(err_fd);

    int status = 0;
    waitpid_eintr(pid, &status);

    fs::remove(ready_file, ec);
    fs::remove(ready_file + ".tmp", ec);
    fs::remove(req_file, ec);

    parse_runner_output(raw_out, status, resp, saw_exit);
    ckpt_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && fs::is_directory(image_dir, ec);
    if (!ckpt_ok) {
        fs::remove_all(image_dir, ec);
        int rc = WIFEXITED(status) ? WEXITSTATUS(status)
                                   : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
        diag_out = "checkpoint exit=" + std::to_string(rc);
        std::string trimmed = trim(raw_err);
        if (!trimmed.empty()) {
            if (trimmed.size() > 400) trimmed = trimmed.substr(trimmed.size() - 400);
            diag_out += ": " + trimmed;
        }
    }
    return true;
}

// Run mcj-nos restore, streaming payload on stdin and reading stdout concurrently via poll().
bool run_nos_restore(const std::string& nos_bin,
                     const std::string& image_dir,
                     const std::string& key_file,
                     const std::string& payload,
                     KotlinCompileResponse& resp,
                     bool& saw_exit,
                     int& raw_exit_code) {
    saw_exit = false;
    raw_exit_code = 1;

    int in_pipe[2];
    int out_pipe[2];
    if (::pipe(in_pipe) != 0) return false;
    if (::pipe(out_pipe) != 0) {
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        return false;
    }

    std::vector<std::string> arg_store = {
        nos_bin, "restore", image_dir, "--key-file", key_file,
    };
    std::vector<char*> argv;
    argv.reserve(arg_store.size() + 1);
    for (auto& s : arg_store) argv.push_back(s.data());
    argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(in_pipe[0]); ::close(in_pipe[1]);
        ::close(out_pipe[0]); ::close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(out_pipe[1], STDERR_FILENO);
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);
        ::execv(nos_bin.c_str(), argv.data());
        _exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);

    int in_fd = in_pipe[1];
    int out_fd = out_pipe[0];
    int in_flags = ::fcntl(in_fd, F_GETFL, 0);
    int out_flags = ::fcntl(out_fd, F_GETFL, 0);
    if (in_flags >= 0) ::fcntl(in_fd, F_SETFL, in_flags | O_NONBLOCK);
    if (out_flags >= 0) ::fcntl(out_fd, F_SETFL, out_flags | O_NONBLOCK);

    // Block SIGPIPE on this thread while writing to the restore pipe so an early child exit
    // (e.g. exit 42 on stale image) returns EPIPE instead of killing mcj.
    sigset_t pipe_set, old_set;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    bool blocked_sigpipe = (::pthread_sigmask(SIG_BLOCK, &pipe_set, &old_set) == 0);
    bool was_blocked = blocked_sigpipe && sigismember(&old_set, SIGPIPE);

    size_t written = 0;
    std::string raw;
    char buf[8192];
    if (payload.empty()) {
        ::close(in_fd);
        in_fd = -1;
    }

    while (in_fd >= 0 || out_fd >= 0) {
        struct pollfd fds[2];
        nfds_t nfds = 0;
        int in_idx = -1, out_idx = -1;
        if (in_fd >= 0) {
            in_idx = static_cast<int>(nfds);
            fds[nfds++] = {in_fd, POLLOUT, 0};
        }
        if (out_fd >= 0) {
            out_idx = static_cast<int>(nfds);
            fds[nfds++] = {out_fd, POLLIN, 0};
        }
        int pr = ::poll(fds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (in_idx >= 0 && fds[in_idx].revents != 0) {
            while (written < payload.size()) {
                ssize_t w = ::write(in_fd, payload.data() + written, payload.size() - written);
                if (w > 0) {
                    written += static_cast<size_t>(w);
                } else if (w < 0 && errno == EINTR) {
                    continue;
                } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    break;
                } else {
                    ::close(in_fd);
                    in_fd = -1;
                    break;
                }
            }
            if (in_fd >= 0 && written >= payload.size()) {
                ::close(in_fd);
                in_fd = -1;
            }
        }
        if (out_idx >= 0 && fds[out_idx].revents != 0) {
            for (;;) {
                ssize_t r = ::read(out_fd, buf, sizeof(buf));
                if (r > 0) {
                    raw.append(buf, static_cast<size_t>(r));
                } else if (r < 0 && errno == EINTR) {
                    continue;
                } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    break;
                } else {
                    ::close(out_fd);
                    out_fd = -1;
                    break;
                }
            }
        }
    }
    if (in_fd >= 0) ::close(in_fd);
    if (out_fd >= 0) ::close(out_fd);

    if (blocked_sigpipe && !was_blocked) {
        struct timespec zero_ts{0, 0};
        sigset_t pending;
        if (::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE)) {
            (void)::sigtimedwait(&pipe_set, nullptr, &zero_ts);
        }
        ::pthread_sigmask(SIG_UNBLOCK, &pipe_set, nullptr);
    }

    int status = 0;
    waitpid_eintr(pid, &status);
    raw_exit_code = WIFEXITED(status) ? WEXITSTATUS(status)
                                      : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
    parse_runner_output(raw, status, resp, saw_exit);
    return true;
}

bool try_compile_via_nos(const std::string& nos_bin,
                         const KotlinToolchain& tc,
                         const KotlinCompileRequest& req,
                         const std::string& java_bin,
                         const std::string& rcp,
                         const std::vector<std::string>& rcp_entries,
                         const std::string& cache_dir,
                         const std::string& global_snap_dir,
                         const std::string& backend_threads,
                         const std::vector<fs::path>& mutable_roots,
                         const fs::path& cache_root,
                         KotlinCompileResponse& resp) {
    bool has_kt = false;
    for (const auto& s : req.all_sources) {
        if (ends_with(s, ".kt")) { has_kt = true; break; }
    }
    bool project_mode = has_kt && use_project_zygote(req.project_id);

    std::error_code ec;
    std::string nos_dir = cache_dir + (project_mode ? "/nos-proj" : "/nos");
    fs::create_directories(nos_dir, ec);
    ::chmod(nos_dir.c_str(), 0700);
    if (!global_snap_dir.empty()) fs::create_directories(global_snap_dir, ec);

    std::string nos_sig = file_stat_sig(nos_bin, true);
    std::string java_sig = file_stat_sig(java_bin, true);
    std::vector<std::string> rcp_sigs;
    rcp_sigs.reserve(rcp_entries.size());
    for (const auto& entry : rcp_entries) {
        if (fs::is_directory(entry, ec)) {
            // Unpacked runner directory (no prebuilt jar): skip mcj-nos so mtime drift can't go stale
            return false;
        }
        rcp_sigs.push_back(file_stat_sig(entry, true));
    }
    std::vector<std::string> sorted_plugins = req.plugin_jars;
    std::sort(sorted_plugins.begin(), sorted_plugins.end());
    std::vector<std::string> plugin_sigs;
    plugin_sigs.reserve(sorted_plugins.size());
    for (const auto& pj : sorted_plugins) {
        plugin_sigs.push_back(file_stat_sig(pj, true));
    }

    int gc_threads = resolve_nos_thread_env("MCJ_NOS_GC_THREADS", kDefaultNosGcThreads, 1);
    int ci_threads = resolve_nos_thread_env("MCJ_NOS_CI_THREADS", kDefaultNosCiThreads, 2);
    std::vector<std::string> jvm_args = build_nos_jvm_args(gc_threads, ci_threads);
    std::string jvm_flags = join_nos_jvm_flags(jvm_args);

    // Exact Kotlin/JVM/plugin/runner toolchain compatibility key shared across compatible
    // nos-proj/ siblings and generic nos/ snapshots (FR-36).
    std::ostringstream tc_oss;
    tc_oss << "mcj-nos-toolchain-v1\n";
    tc_oss << "nos=" << nos_sig << "\n";
    tc_oss << "java=" << java_sig << "\n";
    tc_oss << "jvm_target=" << req.jvm_target << "\n";
    tc_oss << "jvm_flags=" << jvm_flags << "\n";
    for (const auto& sig : rcp_sigs) tc_oss << "rcp=" << sig << "\n";
    for (const auto& sig : plugin_sigs) tc_oss << "plugin=" << sig << "\n";
    std::string toolchain_hash = sha1_hex_short(tc_oss.str());

    std::ostringstream key_oss;
    key_oss << (project_mode ? "mcj-nos-proj-key-v3\n" : "mcj-nos-key-v2\n");
    key_oss << "toolchain=" << toolchain_hash << "\n";
    key_oss << "nos=" << nos_sig << "\n";
    key_oss << "java=" << java_sig << "\n";
    key_oss << "jvm_target=" << req.jvm_target << "\n";
    key_oss << "jvm_flags=" << jvm_flags << "\n";
    for (const auto& sig : rcp_sigs) key_oss << "rcp=" << sig << "\n";
    for (const auto& sig : plugin_sigs) key_oss << "plugin=" << sig << "\n";
    if (project_mode) {
        key_oss << "project_id=" << req.project_id << "\n";
        std::vector<std::string> sorted_opts = req.plugin_options;
        std::sort(sorted_opts.begin(), sorted_opts.end());
        for (const auto& po : sorted_opts) key_oss << "plugin_opt=" << po << "\n";
        // FR-20: hash only immutable external JARs/files so --clean and R.jar/BuildConfig
        // regeneration reuse the warm project zygote.
        std::vector<std::string> ext_cp_sigs;
        ext_cp_sigs.reserve(req.classpath.size());
        for (const auto& c : req.classpath) {
            if (c.empty() || !fs::exists(c, ec)) continue;
            if (is_mutable_cp_entry(c, mutable_roots, cache_root)) continue;
            if (!fs::is_regular_file(c, ec)) continue;
            ext_cp_sigs.push_back(file_stat_sig(c, true));
        }
        std::sort(ext_cp_sigs.begin(), ext_cp_sigs.end());
        ext_cp_sigs.erase(std::unique(ext_cp_sigs.begin(), ext_cp_sigs.end()), ext_cp_sigs.end());
        for (const auto& sig : ext_cp_sigs) {
            key_oss << "cp=" << sig << "\n";
        }
    }
    std::string key_str = key_oss.str();
    std::string hash = sha1_hex_short(key_str);

    std::string image_dir = nos_dir + "/" + hash;
    std::string key_file = nos_dir + "/" + hash + ".key";
    std::string lock_file = nos_dir + "/" + hash + ".lock";
    std::string fail_file = nos_dir + "/" + hash + ".fail";
    std::string chain_file = nos_dir + "/" + hash + ".chain";
    std::string ic_marker_file = nos_dir + "/" + hash + ".ic";

    auto fail_sidecar_active = [&]() -> bool {
        std::string content;
        if (!read_file_string(fail_file, content)) return false;
        size_t nl = content.find('\n');
        std::string first_line = (nl == std::string::npos) ? content : content.substr(0, nl);
        if (first_line == nos_sig) return true;
        fs::remove(fail_file, ec);
        return false;
    };

    auto write_fail_sidecar = [&](const std::string& reason) {
        write_file_mode(fail_file, nos_sig + "\n" + reason + "\n", 0600);
    };

    auto stat_meta_id = [&](std::pair<dev_t, ino_t>& id_out) -> bool {
        struct stat st{};
        if (::lstat((image_dir + "/meta.bin").c_str(), &st) != 0) return false;
        id_out = {st.st_dev, st.st_ino};
        return true;
    };

    if (fail_sidecar_active()) return false;

    std::string payload = build_compile_request_payload(req, global_snap_dir, backend_threads,
                                                        mutable_roots, /*absolutize_paths=*/true);

    // Lazy 1-edit upgrade (gen=0 -> gen=1): on the first real incremental edit after a
    // clean-build snapshot, piggyback-checkpoint an upgraded snapshot in that same run so
    // edit #2+ has Kotlin's incremental-compilation path already loaded & C2-warmed.
    // Uses non-blocking LOCK_EX so concurrent restores are never stalled.
    bool inc_edit = project_mode && is_incremental_edit_request(req);
    if (inc_edit && nos_ic_upgrade_enabled() &&
        fs::is_directory(image_dir, ec) && fs::is_regular_file(key_file, ec) &&
        !fs::is_regular_file(ic_marker_file, ec) &&
        read_chain_depth(chain_file) < kMaxNosChainDepth) {
        FlockGuard upg_lock = acquire_nos_lock(lock_file, /*shared=*/false, /*nonblocking=*/true);
        if (upg_lock.valid() &&
            fs::is_directory(image_dir, ec) && fs::is_regular_file(key_file, ec) &&
            !fs::is_regular_file(ic_marker_file, ec) &&
            read_chain_depth(chain_file) < kMaxNosChainDepth) {
            std::vector<fs::path> forbid_prefixes = collect_forbid_prefixes(
                req, mutable_roots, rcp_entries, req.plugin_jars, java_bin, cache_root);
            std::string upg_dir = nos_dir + "/upg-" + hash + "-" + std::to_string(getpid());
            fs::remove_all(upg_dir, ec);

            BaseImageCandidate self_base;
            self_base.nos_dir = nos_dir;
            self_base.stem = hash;
            self_base.image_dir = image_dir;
            self_base.key_file = key_file;
            self_base.lock_file = lock_file;
            self_base.is_proj = true;
            self_base.chain_depth = read_chain_depth(chain_file);

            Timer t_upg;
            bool saw_exit = false;
            bool ckpt_ok = false;
            std::string diag;
            run_nos_piggyback_checkpoint(nos_bin, java_bin, jvm_args, rcp, nos_dir, upg_dir, key_file, hash,
                                         global_snap_dir, backend_threads, mutable_roots, forbid_prefixes,
                                         project_mode, req, &self_base, resp, saw_exit, ckpt_ok, diag);
            if (saw_exit) {
                if (!resp.ok) {
                    // User compile error: preserve gen=0 untouched and do not mark .ic.
                    fs::remove_all(upg_dir, ec);
                    touch_nos_used(image_dir);
                    return true;
                }
                if (ckpt_ok) {
                    std::string old_dir = nos_dir + "/old-" + hash + "-" + std::to_string(getpid());
                    fs::remove_all(old_dir, ec);
                    std::error_code ren_ec;
                    fs::rename(image_dir, old_dir, ren_ec);
                    if (!ren_ec) {
                        fs::rename(upg_dir, image_dir, ren_ec);
                        if (ren_ec) {
                            std::error_code rb_ec;
                            fs::rename(old_dir, image_dir, rb_ec);
                            fs::remove_all(upg_dir, ec);
                            if (rb_ec) {
                                // Both publish and rollback failed: image_dir is gone, so clear
                                // orphaned sidecars so the next build regenerates cleanly.
                                fs::remove(key_file, ec);
                                fs::remove(ic_marker_file, ec);
                                fs::remove(chain_file, ec);
                            } else {
                                write_file_mode(ic_marker_file, "skipped\n", 0600);
                            }
                        } else {
                            fs::remove_all(old_dir, ec);
                            write_file_mode(ic_marker_file, "1\n", 0600);
                            write_file_mode(chain_file, std::to_string(self_base.chain_depth + 1) + "\n", 0600);
                            touch_nos_used(image_dir);
                            sweep_stale_upgrade_dirs(nos_dir, hash);
                            double mb = static_cast<double>(dir_size_bytes(image_dir)) / (1024.0 * 1024.0);
                            std::ostringstream msg;
                            msg << "[mcj-nos] upgraded snapshot with incremental warmup in "
                                << std::fixed << std::setprecision(1) << t_upg.elapsed_ms()
                                << " ms (compile " << resp.compile_ms << " ms, " << mb << " MB)\n";
                            std::cerr << msg.str();
                        }
                    } else {
                        fs::remove_all(upg_dir, ec);
                        write_file_mode(ic_marker_file, "skipped\n", 0600);
                    }
                    return true;
                }
                // Compile succeeded but upgrade checkpoint skipped: keep gen=0 intact and
                // record .ic marker so future edits do not retry an un-checkpointable upgrade.
                fs::remove_all(upg_dir, ec);
                write_file_mode(ic_marker_file, "skipped\n", 0600);
                touch_nos_used(image_dir);
                std::cerr << "[mcj-nos] warning: incremental snapshot upgrade skipped ("
                          << diag << ")\n";
                return true;
            }
            // Restore of gen=0 failed before runner responded (e.g. stale image): fall through
            // to standard fast-path / stale-refresh handling.
            fs::remove_all(upg_dir, ec);
        }
    }

    // Fast path: exact warm snapshot already exists -> restore directly under LOCK_SH.
    bool force_replace = false;
    bool had_stale_meta = false;
    std::pair<dev_t, ino_t> stale_meta_id{};
    if (fs::is_directory(image_dir, ec) && fs::is_regular_file(key_file, ec)) {
        FlockGuard restore_lock = acquire_nos_lock(lock_file, /*shared=*/true, /*nonblocking=*/false);
        if (restore_lock.valid() &&
            fs::is_directory(image_dir, ec) && fs::is_regular_file(key_file, ec)) {
            had_stale_meta = stat_meta_id(stale_meta_id);
            bool saw_exit = false;
            int raw_rc = 1;
            if (!run_nos_restore(nos_bin, image_dir, key_file, payload, resp, saw_exit, raw_rc)) {
                restore_lock.reset();
                std::cerr << "[mcj-nos] restore spawn failed, falling back to one-shot java\n";
                return false;
            }
            if (saw_exit) {
                touch_nos_used(image_dir);
                // Genuine Kotlin runner result (including exit 1 for compile errors): do NOT fall back.
                return true;
            }
            restore_lock.reset();
            if (raw_rc != 42) {
                std::cerr << "[mcj-nos] restore failed (exit=" << raw_rc
                          << "), falling back to one-shot java\n";
                return false;
            }
            if (resp.output.find("noexec filesystem") != std::string::npos) {
                write_fail_sidecar("restore blocked on noexec filesystem");
                std::cerr << "[mcj-nos] restore blocked on noexec filesystem, falling back to one-shot java\n";
                return false;
            }
            force_replace = true;
            std::cerr << "[mcj-nos] cached zygote stale, refreshing via piggyback compile...\n";
        }
    }

    // Slow/first-build path (FR-36): execute the REAL compilation once inside mcj-nos checkpoint,
    // bootstrapping from a compatible existing warm snapshot when available (restore-then-checkpoint),
    // or starting a single cold JVM piggyback checkpoint otherwise.
    std::vector<fs::path> forbid_prefixes = collect_forbid_prefixes(
        req, mutable_roots, rcp_entries, req.plugin_jars, java_bin, cache_root);

    FlockGuard guard = acquire_nos_lock(lock_file, /*shared=*/false, /*nonblocking=*/false);
    if (!guard.valid()) {
        std::cerr << "[mcj-nos] failed to lock image slot, falling back to one-shot java\n";
        return false;
    }

    if (fail_sidecar_active()) return false;

    // If a concurrent builder created or refreshed the exact image while we waited for LOCK_EX,
    // drop LOCK_EX and restore directly from it.
    bool concurrent_ready = false;
    if (fs::is_directory(image_dir, ec) && fs::is_regular_file(key_file, ec)) {
        if (!force_replace) {
            concurrent_ready = true;
        } else if (had_stale_meta) {
            std::pair<dev_t, ino_t> cur_meta_id{};
            if (stat_meta_id(cur_meta_id) && cur_meta_id != stale_meta_id) {
                concurrent_ready = true;
            }
        }
    }
    if (concurrent_ready) {
        guard.reset();
        FlockGuard restore_lock = acquire_nos_lock(lock_file, /*shared=*/true, /*nonblocking=*/false);
        if (restore_lock.valid() &&
            fs::is_directory(image_dir, ec) && fs::is_regular_file(key_file, ec)) {
            bool saw_exit = false;
            int raw_rc = 1;
            if (run_nos_restore(nos_bin, image_dir, key_file, payload, resp, saw_exit, raw_rc) && saw_exit) {
                touch_nos_used(image_dir);
                return true;
            }
        }
        // If that concurrent image vanished or failed, re-acquire LOCK_EX and proceed below.
        guard = acquire_nos_lock(lock_file, /*shared=*/false, /*nonblocking=*/false);
        if (!guard.valid()) return false;
        force_replace = true;
    }

    if (force_replace) {
        fs::remove_all(image_dir, ec);
        fs::remove(chain_file, ec);
        fs::remove(ic_marker_file, ec);
    }

    if (!write_file_mode(key_file, key_str, 0600)) {
        std::cerr << "[mcj-nos] failed to write key file, falling back to one-shot java\n";
        return false;
    }

    auto finish_piggyback_success = [&](const BaseImageCandidate* base,
                                        FlockGuard& base_lock,
                                        double total_ms) {
        if (base != nullptr) {
            write_file_mode(chain_file, std::to_string(base->chain_depth + 1) + "\n", 0600);
            touch_nos_used(base->image_dir);
        } else {
            fs::remove(chain_file, ec);
        }
        if (inc_edit) {
            write_file_mode(ic_marker_file, "1\n", 0600);
        } else {
            fs::remove(ic_marker_file, ec);
        }
        touch_nos_used(image_dir);
        base_lock.reset();

        double mb = static_cast<double>(dir_size_bytes(image_dir)) / (1024.0 * 1024.0);
        std::ostringstream msg;
        msg << "[mcj-nos] piggyback snapshot ready";
        if (base != nullptr) {
            msg << " from warm base " << base->stem.substr(0, 8);
        }
        msg << " in " << std::fixed << std::setprecision(1) << total_ms
            << " ms (compile " << resp.compile_ms << " ms, " << mb << " MB)\n";
        std::cerr << msg.str();

        size_t max_images = resolve_nos_max_images();
        prune_nos_images(nos_dir, hash, nos_sig, max_images);
        std::string other_dir = cache_dir + (project_mode ? "/nos" : "/nos-proj");
        if (fs::is_directory(other_dir, ec)) {
            prune_nos_images(other_dir, "", nos_sig, max_images);
        }
    };

    auto finish_piggyback_ckpt_skipped = [&](const std::string& diag) {
        fs::remove(key_file, ec);
        fs::remove(chain_file, ec);
        if (is_permanent_host_ckpt_err(diag)) {
            write_fail_sidecar(diag);
        }
        std::cerr << "[mcj-nos] warning: build succeeded but checkpoint skipped ("
                  << diag << ")\n";
    };

    // Part 2: Try bootstrapping the real first build from a compatible existing warm snapshot
    // matching the exact same Kotlin/JVM/plugin/runner toolchain key.
    std::vector<BaseImageCandidate> bases = find_compatible_base_images(
        cache_dir, nos_dir, hash, nos_sig, toolchain_hash);
    for (const auto& base : bases) {
        // Non-blocking LOCK_SH avoids any AB-BA lock inversion with another builder holding LOCK_EX
        // on base while still protecting base from concurrent pruners during restore.
        FlockGuard base_lock = acquire_nos_lock(base.lock_file, /*shared=*/true, /*nonblocking=*/true);
        if (!base_lock.valid() ||
            !fs::is_directory(base.image_dir, ec) || !fs::is_regular_file(base.key_file, ec)) {
            continue;
        }
        std::cerr << "[mcj-nos] bootstrapping Kotlin " << tc.version
                  << " build from warm snapshot " << base.stem.substr(0, 8)
                  << " (" << req.all_sources.size() << " sources)...\n";
        Timer t_piggy;
        bool saw_exit = false;
        bool ckpt_ok = false;
        std::string diag;
        run_nos_piggyback_checkpoint(nos_bin, java_bin, jvm_args, rcp, nos_dir, image_dir, key_file, hash,
                                     global_snap_dir, backend_threads, mutable_roots, forbid_prefixes,
                                     project_mode, req, &base, resp, saw_exit, ckpt_ok, diag);
        if (saw_exit) {
            if (!resp.ok) {
                // Real compilation failed (user syntax/type error): report cleanly, skip checkpoint,
                // and do NOT poison .fail.
                fs::remove(key_file, ec);
                fs::remove(chain_file, ec);
                return true;
            }
            if (ckpt_ok) {
                finish_piggyback_success(&base, base_lock, t_piggy.elapsed_ms());
                return true;
            }
            base_lock.reset();
            finish_piggyback_ckpt_skipped(diag);
            return true;
        }
        base_lock.reset();
        std::cerr << "[mcj-nos] warm base " << base.stem.substr(0, 8)
                  << " unusable (" << diag << "), trying next...\n";
    }

    // Part 1: No compatible base snapshot available -> single cold JVM piggyback checkpoint
    // (1 real compile total, zero throwaway scratch work).
    std::cerr << "[mcj-nos] compiling Kotlin " << tc.version
              << " with piggyback snapshot (" << req.all_sources.size() << " sources)...\n";
    Timer t_piggy;
    bool saw_exit = false;
    bool ckpt_ok = false;
    std::string diag;
    run_nos_piggyback_checkpoint(nos_bin, java_bin, jvm_args, rcp, nos_dir, image_dir, key_file, hash,
                                 global_snap_dir, backend_threads, mutable_roots, forbid_prefixes,
                                 project_mode, req, /*base=*/nullptr, resp, saw_exit, ckpt_ok, diag);
    if (saw_exit) {
        if (!resp.ok) {
            // Real compilation failed (user syntax/type error): report cleanly, skip checkpoint,
            // and do NOT poison .fail.
            fs::remove(key_file, ec);
            fs::remove(chain_file, ec);
            return true;
        }
        if (ckpt_ok) {
            FlockGuard no_base_lock;
            finish_piggyback_success(/*base=*/nullptr, no_base_lock, t_piggy.elapsed_ms());
            return true;
        }
        finish_piggyback_ckpt_skipped(diag);
        return true;
    }

    // Piggyback launch failed before the compiler produced any response: poison .fail and fall
    // back to plain one-shot java.
    fs::remove(key_file, ec);
    fs::remove(chain_file, ec);
    write_fail_sidecar(diag);
    std::cerr << "[mcj-nos] piggyback launch failed (" << diag << "), falling back to one-shot java\n";
    return false;
}

#endif // __linux__ && __x86_64__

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
            };
            for (const auto& ex : extras) {
                std::string j = find_kotlin_artifact_jar(ex[0], ex[1], ex[2], allow_download);
                if (!j.empty()) tc.extra_jars.push_back(j);
            }
            auto add_first = [&](const char* group, const char* artifact, std::initializer_list<const char*> vers) {
                for (const char* v : vers) {
                    std::string j = find_kotlin_artifact_jar(group, artifact, v, allow_download);
                    if (!j.empty()) { tc.extra_jars.push_back(j); return; }
                }
            };
            add_first("org.jetbrains.kotlinx", "kotlinx-coroutines-core-jvm", {"1.6.4", "1.9.0"});
            add_first("org.jetbrains", "annotations", {"23.0.0", "13.0"});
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

    std::vector<std::string> rcp_entries = {
        runner_cp, tc.build_tools_api, tc.build_tools_impl, tc.compiler_embeddable, tc.stdlib,
    };
    if (!tc.reflect.empty()) rcp_entries.push_back(tc.reflect);
    for (const auto& ex : tc.extra_jars) rcp_entries.push_back(ex);

    std::string rcp;
    for (size_t i = 0; i < rcp_entries.size(); ++i) {
        if (i) rcp.push_back(':');
        rcp += rcp_entries[i];
    }

    std::string cache_dir = get_cache_dir();
    std::string global_snap_dir = cache_dir + "/cp-snaps";
    std::string backend_threads = resolve_backend_threads();
    std::error_code ec;
    fs::create_directories(cache_dir, ec);
    fs::path cache_root = canonical_or_norm(cache_dir);
    std::vector<fs::path> mutable_roots = collect_mutable_roots(req, cache_root);

#if defined(__linux__) && defined(__x86_64__)
    if (nos_enabled()) {
        std::string nos_bin = find_mcj_nos();
        if (!nos_bin.empty() &&
            try_compile_via_nos(nos_bin, tc, req, java_bin, rcp, rcp_entries,
                                cache_dir, global_snap_dir, backend_threads,
                                mutable_roots, cache_root, resp)) {
            return resp;
        }
    }
#endif

    // Plain one-shot fallback: write compile request to a temporary file
    std::string req_path = cache_dir + "/k2-req-" + std::to_string(getpid()) + ".txt";
    std::string payload = build_compile_request_payload(req, global_snap_dir, backend_threads,
                                                        mutable_roots, /*absolutize_paths=*/false);
    if (!write_file_mode(req_path, payload, 0600)) {
        resp.output = "Failed to write temporary Kotlin compile request: " + req_path;
        return resp;
    }

    int out_pipe[2];
    if (::pipe(out_pipe) != 0) {
        fs::remove(req_path, ec);
        resp.output = "Failed to create pipe for Kotlin K2 runner";
        return resp;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        fs::remove(req_path, ec);
        resp.output = "Failed to fork Kotlin K2 runner";
        return resp;
    }
    if (pid == 0) {
        ::close(out_pipe[0]);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(out_pipe[1], STDERR_FILENO);
        ::close(out_pipe[1]);
        ::execl(java_bin.c_str(), "java",
                "-Xmx2g",
                "-XX:+UseParallelGC",
                "-cp", rcp.c_str(),
                "McjKotlinRunner", req_path.c_str(),
                static_cast<char*>(nullptr));
        _exit(127);
    }

    ::close(out_pipe[1]);
    std::string raw;
    char buf[8192];
    ssize_t r;
    while ((r = ::read(out_pipe[0], buf, sizeof(buf))) > 0 || (r < 0 && errno == EINTR)) {
        if (r > 0) raw.append(buf, static_cast<size_t>(r));
    }
    ::close(out_pipe[0]);

    int status = 0;
    waitpid_eintr(pid, &status);
    fs::remove(req_path, ec);

    bool saw_exit = false;
    parse_runner_output(raw, status, resp, saw_exit);
    return resp;
}

} // namespace mcj
