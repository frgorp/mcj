#include "common/util.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <atomic>
#include <unordered_set>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace fs = std::filesystem;

namespace mcj {

void Diagnostics::print_all() const {
    for (const auto& d : items) {
        if (!d.file.empty()) {
            std::cerr << d.file;
            if (d.line > 0) {
                std::cerr << ":" << d.line;
                if (d.col > 0) std::cerr << ":" << d.col;
            }
            std::cerr << ": ";
        }
        std::cerr << (d.is_warning ? "warning: " : "error: ") << d.message << "\n";
    }
}

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    struct stat st{};
    if (fstat(fileno(f), &st) == 0 && st.st_size >= 0) {
        out.resize(static_cast<size_t>(st.st_size));
        if (!out.empty()) {
            size_t got = std::fread(out.data(), 1, out.size(), f);
            out.resize(got);
        }
        std::fclose(f);
        return true;
    }
    out.clear();
    uint8_t buf[16384];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.insert(out.end(), buf, buf + n);
    }
    std::fclose(f);
    return true;
}

bool read_file_string(const std::string& path, std::string& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    struct stat st{};
    if (fstat(fileno(f), &st) == 0 && st.st_size >= 0) {
        out.resize(static_cast<size_t>(st.st_size));
        if (!out.empty()) {
            size_t got = std::fread(out.data(), 1, out.size(), f);
            out.resize(got);
        }
        std::fclose(f);
        return true;
    }
    out.clear();
    char buf[16384];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        out.append(buf, n);
    }
    std::fclose(f);
    return true;
}

bool write_file_bytes(const std::string& path, const uint8_t* data, size_t len) {
    fs::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = (len == 0) || (std::fwrite(data, 1, len, f) == len);
    std::fclose(f);
    return ok;
}

bool write_file_bytes(const std::string& path, const std::vector<uint8_t>& data) {
    return write_file_bytes(path, data.data(), data.size());
}

bool write_file_bytes_atomic(const std::string& path, const uint8_t* data, size_t len) {
    fs::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        if (!fs::is_directory(p.parent_path(), ec)) return false;
    }
    static std::atomic<uint64_t> s_tmp_seq{0};
    size_t tid_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
    uint64_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    std::string tmp = path + ".tmp." + std::to_string(getpid()) + "." +
                      std::to_string(tid_hash) + "." + std::to_string(seq);
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return false;
    FILE* f = ::fdopen(fd, "wb");
    if (!f) {
        ::close(fd);
        ::unlink(tmp.c_str());
        return false;
    }
    bool write_ok = (len == 0) || (std::fwrite(data, 1, len, f) == len);
    bool close_ok = (std::fclose(f) == 0);
    if (!write_ok || !close_ok) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool write_file_bytes_atomic(const std::string& path, const std::vector<uint8_t>& data) {
    return write_file_bytes_atomic(path, data.data(), data.size());
}

uint64_t fnv1a_64(const void* data, size_t len, uint64_t seed) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t fnv1a_64(std::string_view sv, uint64_t seed) {
    return fnv1a_64(sv.data(), sv.size(), seed);
}

std::string hex64(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf, 16);
}

uint32_t adler32_compute(const uint8_t* data, size_t len) {
    return static_cast<uint32_t>(::adler32_z(1, data, len));
}

std::vector<std::string> split_string(std::string_view sv, char delim) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= sv.size()) {
        size_t pos = sv.find(delim, start);
        if (pos == std::string_view::npos) {
            out.emplace_back(sv.substr(start));
            break;
        }
        out.emplace_back(sv.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

std::string trim(std::string_view sv) {
    size_t a = 0, b = sv.size();
    while (a < b && (sv[a] == ' ' || sv[a] == '\t' || sv[a] == '\r' || sv[a] == '\n')) ++a;
    while (b > a && (sv[b - 1] == ' ' || sv[b - 1] == '\t' || sv[b - 1] == '\r' || sv[b - 1] == '\n')) --b;
    return std::string(sv.substr(a, b - a));
}

bool ends_with(std::string_view sv, std::string_view suffix) {
    return sv.size() >= suffix.size() && sv.compare(sv.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool starts_with(std::string_view sv, std::string_view prefix) {
    return sv.size() >= prefix.size() && sv.compare(0, prefix.size(), prefix) == 0;
}

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string get_home_dir() {
    if (const char* h = std::getenv("HOME")) return h;
    return "/tmp";
}

std::string get_cache_dir() {
    auto try_dir = [](const std::string& dir) -> bool {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) return false;
        std::string probe = dir + "/.probe";
        FILE* f = std::fopen(probe.c_str(), "wb");
        if (!f) return false;
        std::fclose(f);
        std::remove(probe.c_str());
        return true;
    };
    if (const char* env = std::getenv("MCJ_CACHE_DIR")) {
        if (*env && try_dir(env)) return env;
    }
    std::string home_cache = get_home_dir() + "/.cache/mcj";
    if (try_dir(home_cache)) return home_cache;
    std::string tmp_cache = "/tmp/mcj-cache";
    try_dir(tmp_cache);
    return tmp_cache;
}

std::string get_self_exe_path() {
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::string(buf, static_cast<size_t>(n));
    }
    return "";
}

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string r;
    r.reserve(s.size());
    for (unsigned char c : s) r.push_back(static_cast<char>(std::tolower(c)));
    return r;
}

std::string read_sdk_dir_from_local_properties(const std::string& project_dir) {
    if (project_dir.empty()) return "";
    std::string content;
    fs::path lp = fs::path(project_dir) / "local.properties";
    if (!read_file_string(lp.string(), content)) return "";
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#' || s[0] == '!') continue;
        if (!starts_with(s, "sdk.dir")) continue;
        size_t pos = 7;
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) ++pos;
        if (pos >= s.size() || (s[pos] != '=' && s[pos] != ':')) continue;
        std::string raw = trim(std::string_view(s).substr(pos + 1));
        std::string out;
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size()) {
                out.push_back(raw[++i]);
            } else {
                out.push_back(raw[i]);
            }
        }
        return out;
    }
    return "";
}

int score_android_sdk(const std::string& dir, int preferred_api) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return -1;
    fs::path root(dir);
    bool has_platforms = fs::is_directory(root / "platforms", ec);
    bool has_bt = fs::is_directory(root / "build-tools", ec);
    if (!has_platforms && !has_bt) return -1;

    int score = 0;
    if (preferred_api > 0 &&
        fs::is_regular_file(root / "platforms" / ("android-" + std::to_string(preferred_api)) / "android.jar", ec)) {
        score += 10000;
    }
    int max_api = 0;
    if (has_platforms) {
        for (const auto& entry : fs::directory_iterator(root / "platforms", ec)) {
            if (!entry.is_directory(ec)) continue;
            std::string name = entry.path().filename().string();
            if (!starts_with(name, "android-")) continue;
            if (!fs::is_regular_file(entry.path() / "android.jar", ec)) continue;
            int api = std::atoi(name.c_str() + 8);
            if (api > max_api) max_api = api;
        }
    }
    score += max_api * 10;
    if (has_bt) {
        for (const auto& entry : fs::directory_iterator(root / "build-tools", ec)) {
            if (entry.is_directory(ec) && fs::is_regular_file(entry.path() / "aapt2", ec)) {
                score += 500;
                break;
            }
        }
    }
    if (fs::is_directory(root / "ndk", ec)) score += 10;
    return score;
}

std::vector<int> parse_dotted_version(const std::string& s) {
    std::vector<int> parts;
    size_t i = 0;
    while (i < s.size()) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) break;
        int v = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            v = v * 10 + (s[i++] - '0');
        }
        parts.push_back(v);
        if (i < s.size() && s[i] == '.') ++i;
        else break;
    }
    return parts;
}

} // namespace

std::string detect_android_sdk(int preferred_api, const std::string& project_dir) {
    std::error_code ec;
    // 1. Honor explicit environment variables first if they exist and look like an SDK.
    if (const char* env = std::getenv("ANDROID_HOME")) {
        if (*env && fs::is_directory(env, ec)) return env;
    }
    if (const char* env = std::getenv("ANDROID_SDK_ROOT")) {
        if (*env && fs::is_directory(env, ec)) return env;
    }

    // 2. Gather candidate SDK locations (local.properties, standard paths, ~/.cache/*).
    struct Cand { std::string path; int bonus; };
    std::vector<Cand> cands;
    std::unordered_set<std::string> seen;
    auto add_cand = [&](const std::string& p, int bonus) {
        if (p.empty() || !fs::is_directory(p, ec)) return;
        std::string canon = fs::weakly_canonical(p, ec).string();
        if (canon.empty()) canon = p;
        if (seen.insert(canon).second) cands.push_back({canon, bonus});
    };

    std::string lp_sdk = read_sdk_dir_from_local_properties(project_dir);
    if (!lp_sdk.empty()) add_cand(lp_sdk, 5000);

    std::string home = get_home_dir();
    add_cand(home + "/Android/Sdk", 100);
    add_cand(home + "/Library/Android/sdk", 100);
    add_cand("/opt/android-sdk", 50);
    add_cand("/usr/lib/android-sdk", 50);
    add_cand(home + "/.cache/mcj/android-sdk", 80);
    add_cand(home + "/.cache/classicmaclauncher-sdk", 60);
    add_cand(home + "/.cache/mulingo-toolchain/android-sdk", 40);

    fs::path cache_root = fs::path(home) / ".cache";
    if (fs::is_directory(cache_root, ec)) {
        for (const auto& d1 : fs::directory_iterator(cache_root, ec)) {
            if (!d1.is_directory(ec)) continue;
            std::string n1 = to_lower_ascii(d1.path().filename().string());
            if (n1.find("sdk") != std::string::npos) {
                add_cand(d1.path().string(), 20);
            }
            if (n1.find("toolchain") != std::string::npos || n1.find("android") != std::string::npos) {
                for (const auto& d2 : fs::directory_iterator(d1.path(), ec)) {
                    if (!d2.is_directory(ec)) continue;
                    std::string n2 = to_lower_ascii(d2.path().filename().string());
                    if (n2.find("sdk") != std::string::npos) {
                        add_cand(d2.path().string(), 20);
                    }
                }
            }
        }
    }

    int best_score = -1;
    std::string best_path;
    for (const auto& c : cands) {
        int s = score_android_sdk(c.path, preferred_api);
        if (s < 0) continue;
        if (s + c.bonus > best_score) {
            best_score = s + c.bonus;
            best_path = c.path;
        }
    }
    return best_path;
}

std::string find_android_jar(const std::string& sdk_dir, int preferred_api) {
    if (sdk_dir.empty()) return "";
    fs::path platforms = fs::path(sdk_dir) / "platforms";
    if (!fs::is_directory(platforms)) return "";

    if (preferred_api > 0) {
        fs::path exact = platforms / ("android-" + std::to_string(preferred_api)) / "android.jar";
        if (fs::is_regular_file(exact)) return exact.string();
    }

    int best_api = -1;
    std::string best_path;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(platforms, ec)) {
        if (!entry.is_directory()) continue;
        std::string name = entry.path().filename().string();
        if (!starts_with(name, "android-")) continue;
        fs::path jar = entry.path() / "android.jar";
        if (!fs::is_regular_file(jar)) continue;
        int api = std::atoi(name.c_str() + 8);
        if (api > best_api) {
            best_api = api;
            best_path = jar.string();
        }
    }
    return best_path;
}

std::string find_build_tools_dir(const std::string& sdk_dir) {
    if (sdk_dir.empty()) return "";
    fs::path bt = fs::path(sdk_dir) / "build-tools";
    if (!fs::is_directory(bt)) return "";
    std::vector<std::string> versions;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(bt, ec)) {
        if (entry.is_directory()) versions.push_back(entry.path().filename().string());
    }
    if (versions.empty()) return "";
    std::sort(versions.begin(), versions.end(), [](const std::string& a, const std::string& b) {
        auto va = parse_dotted_version(a);
        auto vb = parse_dotted_version(b);
        if (va != vb) return va < vb;
        return a < b;
    });
    return (bt / versions.back()).string();
}

int get_jdk_major_version(const std::string& java_home) {
    if (java_home.empty()) return 0;
    std::string rel;
    if (!read_file_string((fs::path(java_home) / "release").string(), rel)) return 0;
    std::istringstream iss(rel);
    std::string line;
    while (std::getline(iss, line)) {
        std::string s = trim(line);
        if (!starts_with(s, "JAVA_VERSION=")) continue;
        std::string val = trim(std::string_view(s).substr(13));
        if (val.size() >= 2 && (val.front() == '"' || val.front() == '\'')) {
            val = val.substr(1, val.size() - 2);
        }
        auto parts = parse_dotted_version(val);
        if (parts.empty()) return 0;
        if (parts[0] == 1 && parts.size() >= 2) return parts[1]; // e.g. 1.8.0 -> 8
        return parts[0];
    }
    return 0;
}

std::string detect_java_home() {
    std::error_code ec;
    if (const char* env = std::getenv("JAVA_HOME")) {
        if (*env && fs::is_regular_file(fs::path(env) / "bin/java", ec)) return env;
    }

    std::vector<std::string> cands;
    std::unordered_set<std::string> seen;
    auto add_cand = [&](const std::string& p) {
        if (p.empty() || !fs::is_regular_file(fs::path(p) / "bin/java", ec)) return;
        std::string canon = fs::weakly_canonical(p, ec).string();
        if (canon.empty()) canon = p;
        if (seen.insert(canon).second) cands.push_back(canon);
    };
    auto scan_children = [&](const fs::path& dir, const char* prefix_filter) {
        if (!fs::is_directory(dir, ec)) return;
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            if (!e.is_directory(ec)) continue;
            if (prefix_filter && *prefix_filter) {
                std::string name = to_lower_ascii(e.path().filename().string());
                if (name.find(prefix_filter) == std::string::npos) continue;
            }
            add_cand(e.path().string());
        }
    };

    std::string home = get_home_dir();
    add_cand("/usr/lib/jvm/java-21-openjdk-amd64");
    add_cand("/usr/lib/jvm/java-17-openjdk-amd64");
    scan_children(fs::path(home) / ".cache/mcj", "jdk");
    scan_children(fs::path(home) / ".cache/mulingo-toolchain", "jdk");
    scan_children(fs::path(home) / ".jdks", "");
    scan_children(fs::path(home) / ".sdkman/candidates/java", "");
    scan_children("/usr/lib/jvm", "");
    if (fs::is_directory("/Library/Java/JavaVirtualMachines", ec)) {
        for (const auto& e : fs::directory_iterator("/Library/Java/JavaVirtualMachines", ec)) {
            add_cand((e.path() / "Contents/Home").string());
        }
    }
    if (const char* path_env = std::getenv("PATH")) {
        for (const auto& part : split_string(path_env, ':')) {
            if (part.empty()) continue;
            fs::path jb = fs::path(part) / "java";
            if (fs::is_regular_file(jb, ec)) {
                fs::path real_jb = fs::canonical(jb, ec);
                if (!ec && real_jb.has_parent_path() && real_jb.parent_path().has_parent_path()) {
                    add_cand(real_jb.parent_path().parent_path().string());
                }
            }
        }
    }

    // Prefer full JDKs (with jmods/java.base.jmod) over JRE-only dirs, and
    // Kotlin-2.0.21-compatible JDK 17-21 over JDK 25+/27+ or older JDK 8/11.
    int best_score = -1000000;
    std::string best_path;
    for (const auto& c : cands) {
        bool has_jmod = fs::is_regular_file(fs::path(c) / "jmods/java.base.jmod", ec);
        bool has_javac = fs::is_regular_file(fs::path(c) / "bin/javac", ec);
        int ver = get_jdk_major_version(c);
        int score = 0;
        if (has_jmod) score += 10000;
        if (has_javac) score += 1000;
        if (ver == 21) score += 5000;
        else if (ver >= 17 && ver <= 21) score += 4000 + ver;
        else if (ver >= 11 && ver <= 24) score += 2000 + ver;
        else if (ver >= 25) score += 1000 - std::min(ver, 500);
        else if (ver == 8) score += 500;
        if (score > best_score) {
            best_score = score;
            best_path = c;
        }
    }
    return best_path.empty() ? "/usr" : best_path;
}

void parallel_for(size_t count, const std::function<void(size_t)>& fn, size_t max_threads) {
    if (count == 0) return;
    if (count == 1) {
        fn(0);
        return;
    }
    size_t hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    size_t nthreads = max_threads > 0 ? std::min(max_threads, hw) : hw;
    nthreads = std::min(nthreads, count);
    if (nthreads <= 1) {
        for (size_t i = 0; i < count; ++i) fn(i);
        return;
    }
    std::atomic<size_t> next{0};
    std::vector<std::thread> workers;
    workers.reserve(nthreads - 1);
    for (size_t t = 0; t < nthreads - 1; ++t) {
        workers.emplace_back([&]() {
            while (true) {
                size_t idx = next.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) break;
                fn(idx);
            }
        });
    }
    while (true) {
        size_t idx = next.fetch_add(1, std::memory_order_relaxed);
        if (idx >= count) break;
        fn(idx);
    }
    for (auto& w : workers) w.join();
}

std::string dot_to_slash(std::string_view s) {
    std::string r(s);
    for (char& c : r) if (c == '.') c = '/';
    return r;
}

std::string slash_to_dot(std::string_view s) {
    std::string r(s);
    for (char& c : r) if (c == '/') c = '.';
    return r;
}

std::string class_to_descriptor(std::string_view internal_name) {
    if (internal_name.empty()) return "V";
    if (internal_name[0] == '[') return std::string(internal_name);
    if (internal_name == "void") return "V";
    if (internal_name == "boolean") return "Z";
    if (internal_name == "byte") return "B";
    if (internal_name == "char") return "C";
    if (internal_name == "short") return "S";
    if (internal_name == "int") return "I";
    if (internal_name == "long") return "J";
    if (internal_name == "float") return "F";
    if (internal_name == "double") return "D";
    std::string r;
    r.reserve(internal_name.size() + 2);
    r.push_back('L');
    for (char c : internal_name) r.push_back(c == '.' ? '/' : c);
    r.push_back(';');
    return r;
}

std::string descriptor_to_internal(std::string_view desc) {
    if (desc.size() >= 2 && desc.front() == 'L' && desc.back() == ';') {
        return std::string(desc.substr(1, desc.size() - 2));
    }
    return std::string(desc);
}

} // namespace mcj
