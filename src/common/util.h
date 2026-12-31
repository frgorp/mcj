#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include <chrono>
#include <filesystem>
#include <functional>

namespace mcj {

struct Diagnostic {
    std::string file;
    int line = 0;
    int col = 0;
    bool is_warning = false;
    std::string message;
};

struct Diagnostics {
    std::vector<Diagnostic> items;
    bool has_errors() const {
        for (const auto& d : items) if (!d.is_warning) return true;
        return false;
    }
    void error(const std::string& file, int line, int col, std::string msg) {
        items.push_back({file, line, col, false, std::move(msg)});
    }
    void warn(const std::string& file, int line, int col, std::string msg) {
        items.push_back({file, line, col, true, std::move(msg)});
    }
    void print_all() const;
};

class Timer {
    std::chrono::steady_clock::time_point start_;
public:
    Timer() : start_(std::chrono::steady_clock::now()) {}
    double elapsed_ms() const {
        auto end = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::milli>(end - start_).count();
    }
};

// Fast file I/O
bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out);
bool read_file_string(const std::string& path, std::string& out);
bool write_file_bytes(const std::string& path, const uint8_t* data, size_t len);
bool write_file_bytes(const std::string& path, const std::vector<uint8_t>& data);
bool write_file_bytes_atomic(const std::string& path, const uint8_t* data, size_t len);
bool write_file_bytes_atomic(const std::string& path, const std::vector<uint8_t>& data);

// Hashing
uint64_t fnv1a_64(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL);
uint64_t fnv1a_64(std::string_view sv, uint64_t seed = 14695981039346656037ULL);
std::string hex64(uint64_t v);

// SHA-1 (for DEX signature) & Adler-32 (for DEX checksum)
void sha1_compute(const uint8_t* data, size_t len, uint8_t out20[20]);
uint32_t adler32_compute(const uint8_t* data, size_t len);

// String helpers
std::vector<std::string> split_string(std::string_view sv, char delim);
std::string trim(std::string_view sv);
bool ends_with(std::string_view sv, std::string_view suffix);
bool starts_with(std::string_view sv, std::string_view prefix);
std::string replace_all(std::string s, std::string_view from, std::string_view to);

// Environment & Android SDK helpers
std::string get_home_dir();
std::string get_cache_dir();
std::string get_self_exe_path();
std::string detect_android_sdk(int preferred_api = 0, const std::string& project_dir = "");
std::string find_android_jar(const std::string& sdk_dir, int preferred_api = 0);
std::string find_build_tools_dir(const std::string& sdk_dir);
std::string detect_java_home();
int get_jdk_major_version(const std::string& java_home);

// Parallel-for helper using std::thread pool
void parallel_for(size_t count, const std::function<void(size_t)>& fn, size_t max_threads = 0);

// Modified UTF-8 / JVM descriptors
std::string dot_to_slash(std::string_view s);
std::string slash_to_dot(std::string_view s);
std::string class_to_descriptor(std::string_view internal_name);
std::string descriptor_to_internal(std::string_view desc);

} // namespace mcj
