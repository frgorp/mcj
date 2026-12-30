#include "common/util.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <atomic>
#include <sys/stat.h>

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
    const uint32_t MOD = 65521;
    uint32_t a = 1, b = 0;
    size_t i = 0;
    while (i < len) {
        size_t chunk = std::min<size_t>(len - i, 5552);
        for (size_t j = 0; j < chunk; ++j) {
            a += data[i + j];
            b += a;
        }
        a %= MOD;
        b %= MOD;
        i += chunk;
    }
    return (b << 16) | a;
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

std::string detect_android_sdk() {
    if (const char* env = std::getenv("ANDROID_HOME")) {
        if (*env && fs::is_directory(env)) return env;
    }
    if (const char* env = std::getenv("ANDROID_SDK_ROOT")) {
        if (*env && fs::is_directory(env)) return env;
    }
    std::string def = get_home_dir() + "/Android/Sdk";
    if (fs::is_directory(def)) return def;
    return "";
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
    std::sort(versions.begin(), versions.end());
    return (bt / versions.back()).string();
}

std::string detect_java_home() {
    if (const char* env = std::getenv("JAVA_HOME")) {
        if (*env && fs::is_regular_file(fs::path(env) / "bin/java")) return env;
    }
    // Prefer JDK 21/17 for Kotlin/Android compatibility, fall back to system
    const char* candidates[] = {
        "/usr/lib/jvm/java-21-openjdk-amd64",
        "/usr/lib/jvm/java-17-openjdk-amd64",
        "/usr/lib/jvm/default-java",
        "/usr/lib/jvm/java-25-openjdk-amd64",
    };
    for (const char* c : candidates) {
        if (fs::is_regular_file(fs::path(c) / "bin/java")) return c;
    }
    return "/usr";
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
