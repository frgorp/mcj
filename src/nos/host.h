#pragma once

#include "image.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace nos {
using std::string;
using std::to_string;
namespace fs = std::filesystem;

inline void require(bool ok, const string& why) {
    if (!ok) throw std::runtime_error(why);
}
inline long check(long rc, const string& what) {
    if (rc < 0) throw std::runtime_error(what + ": " + strerror(errno));
    return rc;
}
template<size_t N> void copy(char (&field)[N], const string& text) {
    require(text.size() < N, "oversized field");
    memcpy(field, text.c_str(), text.size() + 1);
}
inline string line(const string& path, const string& prefix = "") {
    std::ifstream in(path);
    for (string s; getline(in, s);) if (s.starts_with(prefix)) return s;
    throw std::runtime_error("cannot read " + path + " " + prefix);
}
inline void put(int fd, const void* buf, size_t len) {
    while (len) {
        long n = check(write(fd, buf, len), "write");
        require(n, "short write");
        len -= n;
        buf = static_cast<const char*>(buf) + n;
    }
}
inline string proc(int pid) { return "/proc/" + to_string(pid) + "/"; }
constexpr int Stale = 42;
struct Options {
    string dir, key, marker, cwd, stdin_file;
    std::vector<string> forbid_prefixes;
    bool has_cwd = false, inherit_cwd = false, keep_locale = false;
    int timeout = 120000;
    char** cmd = nullptr;
};
File describe(const string& path, int fd = -1);
int maps(int pid, Map* out, Image* image = nullptr);
void capture(const Options&, Image&, int pages);
} // namespace nos
