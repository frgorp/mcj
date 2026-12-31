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
                                          bool absolutize_paths) {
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

constexpr const char* kNosJvmFlags =
    "-Xms64m -Xmx2g -XX:+UseParallelGC -XX:MinHeapFreeRatio=10 -XX:MaxHeapFreeRatio=20 -XX:-UsePerfData -XX:+DisableAttachMechanism";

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

bool key_matches_nos_sig(const std::string& key_path, const std::string& current_nos_sig) {
    std::ifstream in(key_path);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (starts_with(line, "nos=")) {
            return line.substr(4) == current_nos_sig;
        }
    }
    return false;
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
    if (starts_with(stem, "ready-") || starts_with(stem, "warm-req-")) return false;
    if (stem.find('.') != std::string::npos) return false;
    return true;
}

void remove_nos_entry_locked(const std::string& nos_dir, const std::string& stem, FlockGuard& lock) {
    std::error_code ec;
    std::string base = nos_dir + "/" + stem;
    fs::remove(base + ".key", ec);
    fs::remove(base + ".fail", ec);
    fs::remove(base + ".used", ec);
    fs::remove_all(base, ec);
    ::unlink((base + ".lock").c_str());
    lock.reset();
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
    size_t pruned_count = 0;

    // Pass 1: evict stale images and orphaned sidecars.
    for (const auto& stem : stems) {
        if (stem == active_hash) continue;
        std::string img = nos_dir + "/" + stem;
        if (is_orphan_or_stale(stem)) {
            FlockGuard lk = acquire_nos_lock(img + ".lock", /*shared=*/false, /*nonblocking=*/true);
            if (!lk.valid()) continue;
            // Re-check after acquiring lock in case a concurrent warmup just replaced it.
            bool has_any = fs::exists(img, ec) || fs::exists(img + ".key", ec) ||
                           fs::exists(img + ".fail", ec) || fs::exists(img + ".used", ec);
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

std::string build_warmup_request_payload(const KotlinCompileRequest& req,
                                         const std::string& global_snap_dir,
                                         const std::string& backend_threads,
                                         const std::vector<fs::path>& mutable_roots,
                                         const fs::path& cache_root,
                                         bool project_mode) {
    auto abs_p = [](const std::string& p) -> std::string {
        if (p.empty()) return "";
        std::error_code ec;
        fs::path ap = fs::absolute(p, ec);
        return ec ? p : ap.lexically_normal().string();
    };
    std::ostringstream out;
    out << "COMPILE\n";
    out << "warmup_mode=" << (project_mode ? "project" : "synthetic") << "\n";
    out << "jvm_target=" << req.jvm_target << "\n";
    if (!req.module_name.empty()) out << "module_name=" << req.module_name << "\n";
    if (!global_snap_dir.empty()) out << "global_snap_dir=" << abs_p(global_snap_dir) << "\n";
    out << "backend_threads=" << backend_threads << "\n";
    for (const auto& r : mutable_roots) out << "exclude_global_root=" << r.string() << "\n";
    for (const auto& c : req.classpath) {
        std::error_code ec;
        if (c.empty()) continue;
        if (project_mode) {
            if (fs::exists(c, ec)) {
                std::string ap = abs_p(c);
                out << "cp=" << ap << "\n";
                if (is_mutable_cp_entry(c, mutable_roots, cache_root)) {
                    out << "warmup_mutable_cp=" << ap << "\n";
                }
            }
        } else {
            if (fs::is_regular_file(c, ec) && ends_with(c, ".jar")) out << "cp=" << abs_p(c) << "\n";
        }
    }
    for (const auto& p : req.plugin_jars) {
        out << "plugin=" << abs_p(p) << "\n";
    }
    for (const auto& po : req.plugin_options) out << "plugin_opt=" << po << "\n";
    if (project_mode) {
        if (!req.project_root.empty()) out << "warmup_orig_root=" << abs_p(req.project_root) << "\n";
        for (const auto& f : req.friend_paths) {
            std::error_code ec;
            if (f.empty() || !fs::exists(f, ec)) continue;
            std::string ap = abs_p(f);
            out << "friend=" << ap << "\n";
            if (is_mutable_cp_entry(f, mutable_roots, cache_root)) {
                out << "warmup_mutable_cp=" << ap << "\n";
            }
        }
        for (const auto& s : req.all_sources) out << "warmup_src=" << abs_p(s) << "\n";
    }
    out << "END\n";
    return out.str();
}

// Run mcj-nos checkpoint with a scrubbed environment (zero user secrets).
bool run_nos_checkpoint(const std::string& nos_bin,
                        const std::string& java_bin,
                        const std::string& rcp,
                        const std::string& kotlin_version,
                        const std::string& nos_dir,
                        const std::string& image_dir,
                        const std::string& key_file,
                        const std::string& hash,
                        const std::string& global_snap_dir,
                        const std::string& backend_threads,
                        const std::vector<fs::path>& mutable_roots,
                        const fs::path& cache_root,
                        bool project_mode,
                        const KotlinCompileRequest& req,
                        std::string& diag_out,
                        bool& is_source_compile_err) {
    is_source_compile_err = false;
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
    std::string warmup_req_file = nos_dir + "/warm-req-" + pid_tag + ".txt";
    fs::remove(ready_file, ec);
    fs::remove(ready_file + ".tmp", ec);

    if (!write_file_mode(warmup_req_file,
                         build_warmup_request_payload(req, global_snap_dir, backend_threads,
                                                      mutable_roots, cache_root, project_mode),
                         0600)) {
        diag_out = "failed to write warmup request file";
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
    std::vector<char*> envp;
    envp.reserve(env_store.size() + 1);
    for (auto& s : env_store) envp.push_back(s.data());
    envp.push_back(nullptr);

    std::string timeout_ms = project_mode ? "240000" : "120000";
    std::vector<std::string> arg_store = {
        nos_bin, "checkpoint", image_dir,
        "--wait-stdin", ready_file,
        "--key-file", key_file,
        "--timeout-ms", timeout_ms,
        "--",
        java_bin,
        "-Xms64m",
        "-Xmx2g",
        "-XX:+UseParallelGC",
        "-XX:MinHeapFreeRatio=10",
        "-XX:MaxHeapFreeRatio=20",
        "-XX:-UsePerfData",
        "-XX:+DisableAttachMechanism",
        "-cp", rcp,
        "McjKotlinRunner",
        "--nos-warmup", ready_file, warmup_req_file,
    };
    std::vector<char*> argv;
    argv.reserve(arg_store.size() + 1);
    for (auto& s : arg_store) argv.push_back(s.data());
    argv.push_back(nullptr);

    if (project_mode) {
        std::cerr << "[mcj-nos] warming Kotlin " << kotlin_version
                  << " project zygote (" << req.all_sources.size() << " sources)...\n";
    } else {
        std::cerr << "[mcj-nos] warming Kotlin " << kotlin_version << " zygote image...\n";
    }
    Timer t_warm;

    int out_pipe[2];
    if (::pipe(out_pipe) != 0) {
        fs::remove(warmup_req_file, ec);
        diag_out = "pipe() failed";
        return false;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        fs::remove(warmup_req_file, ec);
        diag_out = "fork() failed";
        return false;
    }
    if (pid == 0) {
        ::close(out_pipe[0]);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(out_pipe[1], STDERR_FILENO);
        ::close(out_pipe[1]);
        // Keep warmup cwd on a stable, always-accessible directory (never a deleted scratch dir).
        if (::chdir("/tmp") != 0) (void)::chdir("/");
        ::execve(nos_bin.c_str(), argv.data(), envp.data());
        _exit(127);
    }

    ::close(out_pipe[1]);
    std::string raw;
    char buf[4096];
    ssize_t r;
    while ((r = ::read(out_pipe[0], buf, sizeof(buf))) > 0 || (r < 0 && errno == EINTR)) {
        if (r > 0) raw.append(buf, static_cast<size_t>(r));
    }
    ::close(out_pipe[0]);

    int status = 0;
    waitpid_eintr(pid, &status);

    fs::remove(ready_file, ec);
    fs::remove(ready_file + ".tmp", ec);
    fs::remove(warmup_req_file, ec);

    bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && fs::is_directory(image_dir, ec);
    if (ok) {
        double ms = t_warm.elapsed_ms();
        double mb = static_cast<double>(dir_size_bytes(image_dir)) / (1024.0 * 1024.0);
        std::ostringstream msg;
        msg << "[mcj-nos] zygote ready in " << std::fixed << std::setprecision(1) << ms
            << " ms (" << std::setprecision(1) << mb << " MB)\n";
        std::cerr << msg.str();
        return true;
    }

    fs::remove_all(image_dir, ec);
    is_source_compile_err = project_mode && (raw.find("NOS_WARMUP_ERR") != std::string::npos);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
    diag_out = "checkpoint exit=" + std::to_string(rc);
    if (!raw.empty()) {
        std::string trimmed = trim(raw);
        if (trimmed.size() > 400) trimmed = trimmed.substr(trimmed.size() - 400);
        diag_out += ": " + trimmed;
    }
    return false;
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
    std::ostringstream key_oss;
    key_oss << (project_mode ? "mcj-nos-proj-key-v2\n" : "mcj-nos-key-v1\n");
    key_oss << "nos=" << nos_sig << "\n";
    key_oss << "java=" << file_stat_sig(java_bin, true) << "\n";
    key_oss << "jvm_target=" << req.jvm_target << "\n";
    key_oss << "jvm_flags=" << kNosJvmFlags << "\n";
    for (const auto& entry : rcp_entries) {
        if (fs::is_directory(entry, ec)) {
            // Unpacked runner directory (no prebuilt jar): skip mcj-nos so mtime drift can't go stale
            return false;
        }
        key_oss << "rcp=" << file_stat_sig(entry, true) << "\n";
    }
    std::vector<std::string> sorted_plugins = req.plugin_jars;
    std::sort(sorted_plugins.begin(), sorted_plugins.end());
    for (const auto& pj : sorted_plugins) {
        key_oss << "plugin=" << file_stat_sig(pj, true) << "\n";
    }
    if (project_mode) {
        key_oss << "project_id=" << req.project_id << "\n";
        std::vector<std::string> sorted_opts = req.plugin_options;
        std::sort(sorted_opts.begin(), sorted_opts.end());
        for (const auto& po : sorted_opts) key_oss << "plugin_opt=" << po << "\n";
        // FR-20: hash only immutable external JARs/files so --clean and R.jar/BuildConfig
        // regeneration reuse the warm project zygote. Mutable entries are staged out of the
        // project build dir during warmup so the checkpoint holds zero FDs/VMAs into them.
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

    auto ensure_image_locked = [&](bool force_rewarm, std::string& err_reason, bool& is_src_err) -> bool {
        is_src_err = false;
        FlockGuard guard = acquire_nos_lock(lock_file, /*shared=*/false, /*nonblocking=*/false);
        if (!guard.valid()) {
            err_reason = "failed to open lock file";
            return false;
        }

        if (!force_rewarm) {
            if (fail_sidecar_active()) {
                err_reason = "cached .fail sidecar";
                return false;
            }
            if (fs::is_directory(image_dir, ec) && fs::is_regular_file(key_file, ec)) {
                return true;
            }
        } else {
            fs::remove_all(image_dir, ec);
        }

        if (!write_file_mode(key_file, key_str, 0600)) {
            err_reason = "failed to write key file";
            return false;
        }
        bool ok = run_nos_checkpoint(nos_bin, java_bin, rcp, tc.version, nos_dir,
                                     image_dir, key_file, hash, global_snap_dir, backend_threads,
                                     mutable_roots, cache_root, project_mode, req, err_reason, is_src_err);
        if (ok) {
            touch_nos_used(image_dir);
            size_t max_images = resolve_nos_max_images();
            prune_nos_images(nos_dir, hash, nos_sig, max_images);
            std::string other_dir = cache_dir + (project_mode ? "/nos" : "/nos-proj");
            if (fs::is_directory(other_dir, ec)) {
                prune_nos_images(other_dir, "", nos_sig, max_images);
            }
        }
        return ok;
    };

    if (fail_sidecar_active()) return false;

    if (!fs::is_directory(image_dir, ec) || !fs::is_regular_file(key_file, ec)) {
        std::string warm_err;
        bool is_src_err = false;
        if (!ensure_image_locked(false, warm_err, is_src_err)) {
            if (warm_err != "cached .fail sidecar") {
                // Do not poison .fail when a project warmup failed solely due to a user syntax/type error.
                if (!is_src_err) write_fail_sidecar(warm_err);
                std::cerr << "[mcj-nos] warm-up failed (" << warm_err << "), falling back to one-shot java\n";
            }
            return false;
        }
    }

    std::string payload = build_compile_request_payload(req, global_snap_dir, backend_threads,
                                                        mutable_roots, /*absolutize_paths=*/true);

    for (int attempt = 0; attempt < 2; ++attempt) {
        // Hold a shared lock across restore so concurrent restores stay parallel while
        // preventing any pruner (LOCK_EX | LOCK_NB) from removing this image mid-restore.
        FlockGuard restore_lock = acquire_nos_lock(lock_file, /*shared=*/true, /*nonblocking=*/false);
        if (!restore_lock.valid() ||
            !fs::is_directory(image_dir, ec) || !fs::is_regular_file(key_file, ec)) {
            restore_lock.reset();
            if (attempt == 0) {
                std::string warm_err;
                bool is_src_err = false;
                if (!ensure_image_locked(/*force_rewarm=*/false, warm_err, is_src_err)) {
                    if (warm_err != "cached .fail sidecar") {
                        if (!is_src_err) write_fail_sidecar(warm_err);
                        std::cerr << "[mcj-nos] warm-up failed (" << warm_err
                                  << "), falling back to one-shot java\n";
                    }
                    return false;
                }
                continue;
            }
            std::cerr << "[mcj-nos] image missing before restore, falling back to one-shot java\n";
            return false;
        }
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
        // Release LOCK_SH before acquiring LOCK_EX inside ensure_image_locked.
        restore_lock.reset();
        if (raw_rc == 42 && attempt == 0) {
            std::string warm_err;
            bool is_src_err = false;
            if (!ensure_image_locked(/*force_rewarm=*/true, warm_err, is_src_err)) {
                if (!is_src_err) write_fail_sidecar(warm_err);
                std::cerr << "[mcj-nos] re-warm after stale image failed (" << warm_err
                          << "), falling back to one-shot java\n";
                return false;
            }
            continue;
        }
        if (attempt == 1) {
            write_fail_sidecar("restore failed after re-warm (exit=" + std::to_string(raw_rc) + ")");
        }
        std::cerr << "[mcj-nos] restore failed (exit=" << raw_rc << "), falling back to one-shot java\n";
        return false;
    }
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
