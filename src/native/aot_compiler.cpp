#include "native/aot_compiler.h"
#include "native/aot_plugin.h"
#include "native/aot_bake.h"
#include "native/aot_verifier.h"
#include "native/aot_dispatch.h"
#include "native/aot_indy.h"
#include "native/aot_llvm.h"
#include "common/util.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <numeric>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <unistd.h>

namespace fs = std::filesystem;

namespace mcj {

namespace {

std::string shell_arg(std::string_view value) {
    std::string result = "'";
    for (char c : value) {
        if (c == '\'') result += "'\\''";
        else result += c;
    }
    return result + "'";
}

std::string shell_arg_if_needed(std::string_view value) {
    if (!value.empty() && value.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./-+:=@,") == std::string_view::npos) {
        return std::string(value);
    }
    return shell_arg(value);
}

std::string ascii_lower(std::string_view value) {
    std::string out(value);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool is_static_archive_lib(const std::string& path) {
    std::string name = ascii_lower(fs::path(path).filename().string());
    return (ends_with(name, ".a") && !ends_with(name, ".dll.a")) || ends_with(name, ".lib");
}

bool is_shared_native_lib(const std::string& path) {
    std::string name = ascii_lower(fs::path(path).filename().string());
    return ends_with(name, ".so") || name.find(".so.") != std::string::npos ||
           ends_with(name, ".dll") || ends_with(name, ".dll.a");
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0xFu]);
                    out.push_back(kHex[c & 0xFu]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

bool copy_or_link_file_atomic(const fs::path& src, const fs::path& dst, std::string& err_out) {
    std::error_code ec;
    if (fs::is_regular_file(dst, ec) && fs::equivalent(src, dst, ec) && !ec) {
        return true;
    }
    fs::path tmp = dst.string() + ".tmp." + std::to_string(::getpid());
    fs::remove(tmp, ec);
    ec.clear();
    fs::create_hard_link(src, tmp, ec);
    if (ec) {
        ec.clear();
        fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            std::error_code rm_ec;
            fs::remove(tmp, rm_ec);
            err_out = "failed writing object " + dst.string() + " from " + src.string() + ": " + ec.message();
            return false;
        }
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        err_out = "failed renaming object into " + dst.string() + ": " + ec.message();
        return false;
    }
    return true;
}

bool run_shell_cmd(const std::string& cmd, std::string& out_log) {
    FILE* p = popen(("( " + cmd + " ) 2>&1").c_str(), "r");
    if (!p) {
        out_log = "failed to spawn: " + cmd;
        return false;
    }
    char buf[512];
    while (fgets(buf, sizeof(buf), p)) out_log += buf;
    return pclose(p) == 0;
}

std::string find_ndk_root(const std::string& sdk_dir) {
    fs::path ndk_root = fs::path(sdk_dir) / "ndk";
    std::error_code ec;
    if (!fs::is_directory(ndk_root, ec)) return "";
    std::vector<std::string> vers;
    for (const auto& e : fs::directory_iterator(ndk_root, ec)) {
        if (e.is_directory()) vers.push_back(e.path().string());
    }
    if (vers.empty()) return "";
    std::sort(vers.begin(), vers.end());
    return vers.back();
}

std::string find_ndk_arm64_tool(const std::string& ndk_ver_dir, const std::string& tool_suffix,
                                bool api_prefixed, int* api_out = nullptr) {
    if (ndk_ver_dir.empty()) return "";
    std::error_code ec;
    fs::path bin_dir = fs::path(ndk_ver_dir) / "toolchains/llvm/prebuilt/linux-x86_64/bin";
    if (!api_prefixed) {
        fs::path cand = bin_dir / tool_suffix;
        return fs::is_regular_file(cand, ec) ? cand.string() : "";
    }
    for (int api : {26, 28, 30, 34, 35, 24, 21}) {
        fs::path cand = bin_dir / ("aarch64-linux-android" + std::to_string(api) + "-" + tool_suffix);
        if (fs::is_regular_file(cand, ec)) {
            if (api_out) *api_out = api;
            return cand.string();
        }
    }
    return "";
}

bool verify_file_sha256(const fs::path& file_path, const std::string& expected_hex) {
    std::string out;
    std::string cmd = "sha256sum \"" + file_path.string() + "\"";
    if (!run_shell_cmd(cmd, out)) {
        out.clear();
        cmd = "shasum -a 256 \"" + file_path.string() + "\"";
        if (!run_shell_cmd(cmd, out)) return false;
    }
    size_t sp = out.find_first_of(" \t\r\n");
    std::string got = (sp == std::string::npos) ? out : out.substr(0, sp);
    if (got.size() != expected_hex.size()) return false;
    for (size_t i = 0; i < got.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(got[i])) !=
            std::tolower(static_cast<unsigned char>(expected_hex[i]))) {
            return false;
        }
    }
    return true;
}

bool is_exec_file(const fs::path& p) {
    return ::access(p.c_str(), X_OK) == 0;
}

std::string find_in_path(const char* name) {
    if (const char* path_env = std::getenv("PATH")) {
        std::string p(path_env);
        size_t start = 0;
        while (start <= p.size()) {
            size_t colon = p.find(':', start);
            std::string dir = (colon == std::string::npos) ? p.substr(start) : p.substr(start, colon - start);
            if (!dir.empty()) {
                fs::path cand = fs::path(dir) / name;
                if (is_exec_file(cand)) return cand.string();
            }
            if (colon == std::string::npos) break;
            start = colon + 1;
        }
    }
    return "";
}

std::string find_ranlib_tool(const std::string& clang_bin, const std::string& mingw_bin_dir) {
    fs::path clang_dir = fs::path(clang_bin).parent_path();
    if (is_exec_file(clang_dir / "llvm-ranlib")) return (clang_dir / "llvm-ranlib").string();
    if (!mingw_bin_dir.empty() && is_exec_file(fs::path(mingw_bin_dir) / "ranlib")) {
        return (fs::path(mingw_bin_dir) / "ranlib").string();
    }
    if (std::string p = find_in_path("llvm-ranlib"); !p.empty()) return p;
    if (std::string p = find_in_path("ranlib"); !p.empty()) return p;
    return "ranlib";
}

struct MingwSysroot {
    std::string sysroot;     // directory passed to --sysroot=
    std::string bin_dir;     // optional bin dir passed to -B (for cross ld)
    std::string prefix_dir;  // directory containing include/ and lib/ (for checking sysroot zlib)
};

bool probe_mingw_candidate(fs::path cand, MingwSysroot& out) {
    std::error_code ec;
    cand = cand.lexically_normal();
    if (!cand.empty() && cand.filename().empty() && cand.has_parent_path()) {
        cand = cand.parent_path();
    }
    fs::path triple_dir = cand / "x86_64-w64-mingw32";
    if (fs::is_regular_file(triple_dir / "include/windows.h", ec)) {
        out.sysroot = cand.string();
        out.prefix_dir = triple_dir.string();
        if (fs::is_directory(triple_dir / "bin", ec)) {
            out.bin_dir = (triple_dir / "bin").string();
        } else if (is_exec_file(cand / "bin/x86_64-w64-mingw32-ld")) {
            out.bin_dir = (cand / "bin").string();
        }
        return true;
    }
    if (fs::is_regular_file(cand / "include/windows.h", ec)) {
        out.prefix_dir = cand.string();
        if (cand.filename() == "x86_64-w64-mingw32" && cand.has_parent_path()) {
            out.sysroot = cand.parent_path().string();
            if (fs::is_directory(cand / "bin", ec)) out.bin_dir = (cand / "bin").string();
        } else {
            out.sysroot = cand.string();
            if (fs::is_directory(triple_dir / "bin", ec)) {
                out.bin_dir = (triple_dir / "bin").string();
            } else if (fs::is_directory(cand / "bin", ec)) {
                out.bin_dir = (cand / "bin").string();
            }
        }
        return true;
    }
    return false;
}

bool is_exported_jni_symbol(std::string_view sym) {
    if (sym.find_first_of("\";= \t\r\n") != std::string_view::npos) return false;
    return starts_with(sym, "Java_") ||
           sym == "JNI_OnLoad" || starts_with(sym, "JNI_OnLoad_") ||
           sym == "JNI_OnUnload" || starts_with(sym, "JNI_OnUnload_");
}

std::string find_nm_tool(const fs::path& clang_dir, const std::string& mingw_bin_dir) {
    if (is_exec_file(clang_dir / "llvm-nm")) return (clang_dir / "llvm-nm").string();
    if (!mingw_bin_dir.empty() && is_exec_file(fs::path(mingw_bin_dir) / "nm")) {
        return (fs::path(mingw_bin_dir) / "nm").string();
    }
    if (std::string p = find_in_path("llvm-nm"); !p.empty()) return p;
    if (std::string p = find_in_path("x86_64-w64-mingw32-nm"); !p.empty()) return p;
    if (std::string p = find_in_path("nm"); !p.empty()) return p;
    return "";
}

bool collect_windows_native_exports(const std::vector<std::string>& native_libs,
                                    const std::string& nm_tool,
                                    std::vector<std::string>& exports_out,
                                    std::string& err_out) {
    bool any_static_or_obj = false;
    for (const auto& lib : native_libs) {
        if (!is_shared_native_lib(lib)) {
            any_static_or_obj = true;
            break;
        }
    }
    if (!any_static_or_obj) return true;
    if (nm_tool.empty()) {
        err_out = "llvm-nm (or x86_64-w64-mingw32-nm / nm) not found to scan --native-lib exports for windows-x86_64";
        return false;
    }
    for (const auto& lib : native_libs) {
        if (is_shared_native_lib(lib)) continue;
        std::string out;
        std::string base_cmd = shell_arg(nm_tool) + " --defined-only -g --format=posix " + shell_arg(lib);
        if (!run_shell_cmd(base_cmd + " 2>/dev/null", out)) {
            std::string err_log;
            run_shell_cmd(base_cmd, err_log);
            err_out = "failed inspecting exports of " + lib + " with " + nm_tool + ":\n" + err_log;
            return false;
        }
        std::istringstream iss(out);
        std::string line;
        while (std::getline(iss, line)) {
            std::istringstream ls(line);
            std::string sym, type;
            if (!(ls >> sym >> type)) continue;
            if (type.size() != 1 || (type[0] != 'T' && type[0] != 'W' && type[0] != 'i')) continue;
            if (is_exported_jni_symbol(sym)) exports_out.push_back(std::move(sym));
        }
    }
    return true;
}

bool mingw_libstdcxx_uses_emutls(const std::string& clangxx_bin,
                                 const std::string& target_triple,
                                 const std::string& sysroot) {
    std::string out;
    std::string cmd = shell_arg(clangxx_bin) + " --target=" + target_triple +
                      " --sysroot=" + shell_arg(sysroot) + " -print-file-name=libstdc++.a 2>/dev/null";
    if (!run_shell_cmd(cmd, out)) return false;
    std::string lib_path = trim(out);
    std::error_code ec;
    if (lib_path.empty() || lib_path == "libstdc++.a" || !fs::is_regular_file(lib_path, ec)) {
        return false;
    }
    std::string bytes;
    if (!read_file_string(lib_path, bytes)) return false;
    return bytes.find("__emutls_v._ZSt11__once_call") != std::string::npos;
}

bool detect_mingw_sysroot(MingwSysroot& out, std::string& err_out) {
    if (const char* env = std::getenv("MCJ_MINGW_SYSROOT"); env && *env) {
        if (probe_mingw_candidate(env, out)) return true;
        err_out = std::string("MCJ_MINGW_SYSROOT='") + env +
                  "' is missing x86_64-w64-mingw32/include/windows.h (or include/windows.h)";
        return false;
    }
    std::vector<fs::path> candidates;
    if (const char* home = std::getenv("HOME"); home && *home) {
        candidates.push_back(fs::path(home) / ".local/cross/usr");
    }
    candidates.emplace_back("/usr/x86_64-w64-mingw32");
    for (const auto& cand : candidates) {
        if (probe_mingw_candidate(cand, out)) return true;
    }
    std::ostringstream oss;
    oss << "MinGW-w64 sysroot not found for --target windows-x86_64 "
        << "(expected x86_64-w64-mingw32/include/windows.h or include/windows.h). "
        << "Set MCJ_MINGW_SYSROOT or install under:";
    for (const auto& cand : candidates) oss << " " << cand.string();
    err_out = oss.str();
    return false;
}

bool fetch_verified_tarball(const std::string& label,
                            const std::string& target,
                            const fs::path& tarball,
                            const char* const* urls,
                            size_t url_count,
                            const char* expected_sha256,
                            std::string& err_out) {
    std::error_code ec;
    fs::create_directories(tarball.parent_path(), ec);
    if (fs::is_regular_file(tarball, ec) && verify_file_sha256(tarball, expected_sha256)) {
        return true;
    }

    std::cerr << "[mcj aot] Fetching " << label << " on demand for " << target << "...\n";
    fs::path tmp_tb = tarball.string() + ".tmp." + std::to_string(::getpid());
    bool downloaded = false;
    std::string last_log;
    for (size_t i = 0; i < url_count; ++i) {
        const char* url = urls[i];
        fs::remove(tmp_tb, ec);
        std::string log;
        std::string cmd = "curl -fsSL --retry 2 --connect-timeout 20 -o " + shell_arg(tmp_tb.string()) +
                          " " + shell_arg(url);
        if (!run_shell_cmd(cmd, log)) {
            std::string wlog;
            std::string wcmd = "wget -q -O " + shell_arg(tmp_tb.string()) + " " + shell_arg(url);
            if (!run_shell_cmd(wcmd, wlog)) {
                last_log = log + "\n" + wlog;
                continue;
            }
        }
        if (verify_file_sha256(tmp_tb, expected_sha256)) {
            downloaded = true;
            break;
        }
        last_log = std::string("SHA-256 verification failed for ") + url;
        fs::remove(tmp_tb, ec);
    }
    if (!downloaded) {
        err_out = "Failed to fetch official " + label + " tarball:\n" + last_log;
        return false;
    }
    fs::rename(tmp_tb, tarball, ec);
    if (ec) {
        if (!fs::is_regular_file(tarball, ec)) {
            fs::remove(tmp_tb, ec);
            err_out = "Failed caching " + label + " tarball to " + tarball.string();
            return false;
        }
        fs::remove(tmp_tb, ec);
    }
    return true;
}

// On-demand fetch & cross-build of official zlib 1.3.1 static libz.a for Windows MinGW-w64
// when the sysroot does not provide zlib.h and libz.a.
bool ensure_zlib_static_lib(const std::string& clang_bin,
                            const std::string& ar_tool,
                            const std::string& mingw_sysroot,
                            const std::string& mingw_bin_dir,
                            size_t eff_jobs,
                            std::string& inc_dir_out,
                            std::string& lib_path_out,
                            std::string& err_out) {
    constexpr const char* kVer = "1.3.1";
    constexpr const char* kSha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23";
    constexpr const char* kUrls[2] = {
        "https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz",
        "https://zlib.net/fossils/zlib-1.3.1.tar.gz"
    };

    std::error_code ec;
    fs::path tp_root = fs::path(get_cache_dir()) / "third_party";
    fs::path install_dir = tp_root / (std::string("zlib-") + kVer) / "windows-x86_64";
    fs::path inc_dir = install_dir / "include";
    fs::path lib_file = install_dir / "lib" / "libz.a";
    if (fs::is_regular_file(inc_dir / "zlib.h", ec) &&
        fs::is_regular_file(inc_dir / "zconf.h", ec) &&
        fs::is_regular_file(lib_file, ec) && fs::file_size(lib_file, ec) > 0) {
        inc_dir_out = inc_dir.string();
        lib_path_out = lib_file.string();
        return true;
    }

    fs::path tarball = tp_root / "src" / (std::string("zlib-") + kVer + ".tar.gz");
    if (!fetch_verified_tarball(std::string("zlib ") + kVer, "windows-x86_64", tarball,
                                kUrls, 2, kSha256, err_out)) {
        return false;
    }

    std::cerr << "[mcj aot] Building static zlib " << kVer << " libz.a for windows-x86_64"
              << " (cached in " << install_dir.string() << ")...\n";

    std::string pid_s = std::to_string(::getpid());
    fs::path build_root = tp_root / ("build-zlib-windows-x86_64-" + pid_s);
    fs::path stage_dir = install_dir.string() + ".tmp." + pid_s;
    fs::remove_all(build_root, ec);
    fs::remove_all(stage_dir, ec);
    fs::create_directories(build_root, ec);

    std::string log;
    if (!run_shell_cmd("tar -xzf " + shell_arg(tarball.string()) + " -C " + shell_arg(build_root.string()), log)) {
        fs::remove_all(build_root, ec);
        err_out = "Failed extracting zlib tarball:\n" + log;
        return false;
    }

    fs::path unpacked = build_root / (std::string("zlib-") + kVer);
    std::string cc_val = shell_arg_if_needed(clang_bin) +
                         " --target=x86_64-w64-windows-gnu --sysroot=" + shell_arg_if_needed(mingw_sysroot) +
                         " -Wno-deprecated-non-prototype";
    std::string ranlib_tool = find_ranlib_tool(clang_bin, mingw_bin_dir);
    std::string build_cmd = "cd " + shell_arg(unpacked.string()) +
                            " && make -f win32/Makefile.gcc -j" + std::to_string(eff_jobs) + " libz.a" +
                            " " + shell_arg("CC=" + cc_val) +
                            " " + shell_arg("AR=" + shell_arg_if_needed(ar_tool)) +
                            " " + shell_arg("RANLIB=" + shell_arg_if_needed(ranlib_tool)) +
                            " RC=true STRIP=true";
    log.clear();
    if (!run_shell_cmd(build_cmd, log)) {
        fs::remove_all(build_root, ec);
        fs::remove_all(stage_dir, ec);
        if (log.size() > 4096) log = "...\n" + log.substr(log.size() - 4096);
        err_out = "Failed building zlib " + std::string(kVer) + " for windows-x86_64:\n" + log;
        return false;
    }

    fs::create_directories(stage_dir / "include", ec);
    fs::create_directories(stage_dir / "lib", ec);
    fs::copy_file(unpacked / "zlib.h", stage_dir / "include/zlib.h",
                  fs::copy_options::overwrite_existing, ec);
    if (!ec) {
        fs::copy_file(unpacked / "zconf.h", stage_dir / "include/zconf.h",
                      fs::copy_options::overwrite_existing, ec);
    }
    if (!ec) {
        fs::copy_file(unpacked / "libz.a", stage_dir / "lib/libz.a",
                      fs::copy_options::overwrite_existing, ec);
    }
    fs::remove_all(build_root, ec);
    if (ec || !fs::is_regular_file(stage_dir / "lib/libz.a", ec) ||
        fs::file_size(stage_dir / "lib/libz.a", ec) == 0) {
        fs::remove_all(stage_dir, ec);
        err_out = "Failed staging zlib headers/libz.a for windows-x86_64";
        return false;
    }

    fs::create_directories(install_dir.parent_path(), ec);
    fs::rename(stage_dir, install_dir, ec);
    if (ec) {
        fs::remove_all(stage_dir, ec);
        if (!fs::is_regular_file(lib_file, ec)) {
            err_out = "Failed installing cached zlib to " + install_dir.string();
            return false;
        }
    }

    inc_dir_out = inc_dir.string();
    lib_path_out = lib_file.string();
    return true;
}

// On-demand fetch & build of official OpenSSL 3.5.10 static libcrypto.a (cached under ~/.cache/mcj/third_party/).
// Used automatically when reachable code references OpenSSL-backed JCA/crypto APIs and either:
//  - target == "android-arm64" (cross-compiled with Android NDK),
//  - target == "windows-x86_64" (cross-compiled with Clang + MinGW-w64), or
//  - target == "host" without system /usr/include/openssl/evp.h.
bool ensure_openssl_static_lib(const std::string& target,
                               const std::string& clang_bin,
                               const std::string& ar_tool,
                               const std::string& ndk_ver_dir,
                               int android_api,
                               size_t eff_jobs,
                               std::string& inc_dir_out,
                               std::string& lib_path_out,
                               std::string& err_out,
                               const std::string& mingw_sysroot = "",
                               const std::string& mingw_bin_dir = "") {
    constexpr const char* kVer = "3.5.10";
    constexpr const char* kSha256 = "809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03";
    constexpr const char* kUrls[2] = {
        "https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz",
        "https://www.openssl.org/source/openssl-3.5.10.tar.gz"
    };

    std::error_code ec;
    fs::path tp_root = fs::path(get_cache_dir()) / "third_party";
    std::string target_key;
    if (target == "android-arm64") {
        target_key = "android-arm64-api" + std::to_string(android_api);
    } else if (target == "windows-x86_64") {
        target_key = "windows-x86_64";
    } else {
#if defined(__aarch64__) || defined(_M_ARM64)
        target_key = "host-aarch64";
#else
        target_key = "host-x86_64";
#endif
    }

    fs::path install_dir = tp_root / (std::string("openssl-") + kVer) / target_key;
    fs::path inc_dir = install_dir / "include";
    fs::path lib_file = install_dir / "lib" / "libcrypto.a";
    if (fs::is_regular_file(inc_dir / "openssl/evp.h", ec) &&
        fs::is_regular_file(lib_file, ec) && fs::file_size(lib_file, ec) > 0) {
        inc_dir_out = inc_dir.string();
        lib_path_out = lib_file.string();
        return true;
    }

    fs::path tarball = tp_root / "src" / (std::string("openssl-") + kVer + ".tar.gz");
    if (!fetch_verified_tarball(std::string("OpenSSL ") + kVer, target, tarball,
                                kUrls, 2, kSha256, err_out)) {
        return false;
    }

    std::cerr << "[mcj aot] Building static OpenSSL " << kVer << " libcrypto.a for " << target
              << " (cached in " << install_dir.string() << ")...\n";

    std::string pid_s = std::to_string(::getpid());
    fs::path build_root = tp_root / ("build-openssl-" + target_key + "-" + pid_s);
    fs::path stage_dir = install_dir.string() + ".tmp." + pid_s;
    fs::remove_all(build_root, ec);
    fs::remove_all(stage_dir, ec);
    fs::create_directories(build_root, ec);

    std::string log;
    if (!run_shell_cmd("tar -xzf " + shell_arg(tarball.string()) + " -C " + shell_arg(build_root.string()), log)) {
        fs::remove_all(build_root, ec);
        err_out = "Failed extracting OpenSSL tarball:\n" + log;
        return false;
    }

    fs::path unpacked = build_root / (std::string("openssl-") + kVer);
    std::string cfg_and_build;
    if (target == "android-arm64") {
        fs::path ndk_bin = fs::path(clang_bin).parent_path();
        std::string env = "ANDROID_NDK_ROOT=\"" + ndk_ver_dir + "\" PATH=\"" + ndk_bin.string() + ":$PATH\"";
        cfg_and_build = "cd \"" + unpacked.string() + "\" && " + env +
                        " ./Configure android-arm64 -D__ANDROID_API__=" + std::to_string(android_api) +
                        " -fPIC no-shared no-tests no-apps no-docs no-dso no-module" +
                        " --prefix=\"" + install_dir.string() + "\" --libdir=lib && " + env +
                        " make -j" + std::to_string(eff_jobs) + " build_generated && " + env +
                        " make -j" + std::to_string(eff_jobs) + " libcrypto.a";
    } else if (target == "windows-x86_64") {
        std::string ranlib_tool = find_ranlib_tool(clang_bin, mingw_bin_dir);
        std::string cc_val = shell_arg_if_needed(clang_bin) +
                             " --target=x86_64-w64-windows-gnu --sysroot=" + shell_arg_if_needed(mingw_sysroot);
        std::string env;
        if (!mingw_bin_dir.empty()) {
            env += "PATH=" + shell_arg(mingw_bin_dir) + ":\"$PATH\" ";
        }
        env += "CC=" + shell_arg(cc_val) + " AR=" + shell_arg(shell_arg_if_needed(ar_tool)) +
               " RANLIB=" + shell_arg(shell_arg_if_needed(ranlib_tool));
        cfg_and_build = "cd " + shell_arg(unpacked.string()) + " && " + env +
                        " ./Configure mingw64 --cross-compile-prefix=" +
                        " no-shared no-tests no-apps no-docs no-dso no-module" +
                        " --prefix=" + shell_arg(install_dir.string()) + " --libdir=lib && " + env +
                        " make -j" + std::to_string(eff_jobs) + " build_generated && " + env +
                        " make -j" + std::to_string(eff_jobs) + " libcrypto.a";
    } else {
#if defined(__aarch64__) || defined(_M_ARM64)
        const char* ossl_host = "linux-aarch64";
#else
        const char* ossl_host = "linux-x86_64";
#endif
        cfg_and_build = "cd \"" + unpacked.string() + "\" && CC=\"" + clang_bin + "\" AR=\"" + ar_tool + "\"" +
                        " ./Configure " + ossl_host +
                        " -fPIC no-shared no-tests no-apps no-docs no-dso no-module" +
                        " --prefix=\"" + install_dir.string() + "\" --libdir=lib && " +
                        " make -j" + std::to_string(eff_jobs) + " build_generated && " +
                        " make -j" + std::to_string(eff_jobs) + " libcrypto.a";
    }

    log.clear();
    if (!run_shell_cmd(cfg_and_build, log)) {
        fs::remove_all(build_root, ec);
        fs::remove_all(stage_dir, ec);
        // Trim log to last ~4KB if huge so error stays readable
        if (log.size() > 4096) log = "...\n" + log.substr(log.size() - 4096);
        err_out = "Failed building OpenSSL " + std::string(kVer) + " for " + target + ":\n" + log;
        return false;
    }

    // Stage headers & libcrypto.a atomically into install_dir
    fs::create_directories(stage_dir / "include", ec);
    fs::create_directories(stage_dir / "lib", ec);
    fs::copy(unpacked / "include/openssl", stage_dir / "include/openssl",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (!ec) {
        fs::copy_file(unpacked / "libcrypto.a", stage_dir / "lib/libcrypto.a",
                      fs::copy_options::overwrite_existing, ec);
    }
    fs::remove_all(build_root, ec);
    if (ec || !fs::is_regular_file(stage_dir / "lib/libcrypto.a", ec)) {
        fs::remove_all(stage_dir, ec);
        err_out = "Failed staging OpenSSL headers/libcrypto.a for " + target;
        return false;
    }

    fs::create_directories(install_dir.parent_path(), ec);
    fs::rename(stage_dir, install_dir, ec);
    if (ec) {
        // Another process may have finished concurrently
        fs::remove_all(stage_dir, ec);
        if (!fs::is_regular_file(lib_file, ec)) {
            err_out = "Failed installing cached OpenSSL to " + install_dir.string();
            return false;
        }
    }

    inc_dir_out = inc_dir.string();
    lib_path_out = lib_file.string();
    return true;
}

// Discover host Clang/Clang++ (MCJ_CLANG > newest /usr/lib/llvm-*/bin/clang > PATH).
struct HostClangToolchain {
    std::string clang;
    std::string clangxx;
    std::string ar;
    std::string gcc_dir_flag;
    std::string triple;
    std::string ld_flag;
    std::string ld_name;
};

HostClangToolchain detect_host_clang() {
    static const HostClangToolchain cached = []() -> HostClangToolchain {
        HostClangToolchain tc;
        std::error_code ec;

        // 1. Find clang / clang++
        if (const char* env = std::getenv("MCJ_CLANG"); env && *env) {
            fs::path p(env);
            if (is_exec_file(p)) {
                std::string fn = p.filename().string();
                if (ends_with(fn, "++")) {
                    tc.clangxx = p.string();
                    fs::path c = p.parent_path() / fn.substr(0, fn.size() - 2);
                    tc.clang = is_exec_file(c) ? c.string() : tc.clangxx;
                } else {
                    tc.clang = p.string();
                    fs::path cxx = p.parent_path() / (fn + "++");
                    tc.clangxx = is_exec_file(cxx) ? cxx.string() : tc.clang;
                }
            }
        }
        if (tc.clang.empty()) {
            // Scan /usr/lib/llvm-<N>/bin/clang++ newest version first
            std::vector<std::pair<int, fs::path>> llvm_dirs;
            if (fs::is_directory("/usr/lib", ec)) {
                for (const auto& e : fs::directory_iterator("/usr/lib", ec)) {
                    if (!e.is_directory()) continue;
                    std::string nm = e.path().filename().string();
                    if (starts_with(nm, "llvm-")) {
                        int ver = std::atoi(nm.c_str() + 5);
                        fs::path c = e.path() / "bin/clang";
                        fs::path cxx = e.path() / "bin/clang++";
                        if (is_exec_file(c) && is_exec_file(cxx)) {
                            llvm_dirs.push_back({ver, e.path() / "bin"});
                        }
                    }
                }
            }
            std::sort(llvm_dirs.begin(), llvm_dirs.end(), [](const auto& a, const auto& b) {
                return a.first > b.first;
            });
            if (!llvm_dirs.empty()) {
                tc.clang = (llvm_dirs[0].second / "clang").string();
                tc.clangxx = (llvm_dirs[0].second / "clang++").string();
                if (is_exec_file(llvm_dirs[0].second / "llvm-ar")) {
                    tc.ar = (llvm_dirs[0].second / "llvm-ar").string();
                }
            }
        }
        if (tc.clang.empty()) {
            tc.clang = find_in_path("clang");
            tc.clangxx = find_in_path("clang++");
        }
        if (tc.clang.empty()) {
            // Fallback to Android NDK's bundled Clang/Clang++ (supports host x86_64 + lld out of the box!)
            std::string sdk = detect_android_sdk();
            std::string ndk_ver_dir = sdk.empty() ? "" : find_ndk_root(sdk);
            if (!ndk_ver_dir.empty()) {
                std::string ndk_c = find_ndk_arm64_tool(ndk_ver_dir, "clang", false);
                std::string ndk_cxx = find_ndk_arm64_tool(ndk_ver_dir, "clang++", false);
                if (!ndk_c.empty() && !ndk_cxx.empty() && is_exec_file(ndk_c) && is_exec_file(ndk_cxx)) {
                    tc.clang = ndk_c;
                    tc.clangxx = ndk_cxx;
                    std::string ndk_ar = find_ndk_arm64_tool(ndk_ver_dir, "llvm-ar", false);
                    if (!ndk_ar.empty() && is_exec_file(ndk_ar)) tc.ar = ndk_ar;
                }
            }
        }
        if (tc.ar.empty()) {
            tc.ar = find_in_path("llvm-ar");
            if (tc.ar.empty()) tc.ar = "ar";
        }
        if (tc.clang.empty() || tc.clangxx.empty()) return tc;

        // 2. Auto-detect matching GCC install dir that actually has C++ STL headers (/usr/include/c++/<N>/atomic).
        // Prevents Debian/Ubuntu Clang 19 from selecting a headerless newer GCC dir (e.g. gcc/16 without c++/16).
        std::vector<std::pair<int, fs::path>> gcc_cands;
        for (const char* base : {"/usr/lib/gcc/x86_64-linux-gnu", "/usr/lib/gcc/aarch64-linux-gnu"}) {
            if (!fs::is_directory(base, ec)) continue;
            for (const auto& e : fs::directory_iterator(base, ec)) {
                if (!e.is_directory()) continue;
                std::string ver_s = e.path().filename().string();
                int ver = std::atoi(ver_s.c_str());
                if (ver <= 0) continue;
                if (fs::is_regular_file(fs::path("/usr/include/c++") / ver_s / "atomic", ec)) {
                    gcc_cands.push_back({ver, e.path()});
                }
            }
        }
        std::sort(gcc_cands.begin(), gcc_cands.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        if (!gcc_cands.empty()) {
            tc.gcc_dir_flag = " --gcc-install-dir=\"" + gcc_cands[0].second.string() + "\"";
        }

        // 3. Target triple (compile-time host triple avoids a 25-30 ms `clang -dumpmachine` spawn on every run!)
#if defined(__x86_64__) || defined(_M_X64)
        tc.triple = "x86_64-pc-linux-gnu";
#elif defined(__aarch64__) || defined(_M_ARM64)
        tc.triple = "aarch64-unknown-linux-gnu";
#else
        tc.triple = "";
#endif

        // 4. Fast linker (mold > lld > gold > default)
        fs::path clang_bin = fs::path(tc.clang).parent_path();
        if (!find_in_path("mold").empty() || !find_in_path("ld.mold").empty()) {
            tc.ld_flag = " -fuse-ld=mold";
            tc.ld_name = "mold";
        } else if (is_exec_file(clang_bin / "ld.lld") || !find_in_path("ld.lld").empty()) {
            tc.ld_flag = " -fuse-ld=lld";
            tc.ld_name = "lld";
        } else if (is_exec_file("/usr/bin/ld.gold") || !find_in_path("ld.gold").empty()) {
            tc.ld_flag = " -fuse-ld=gold";
            tc.ld_name = "gold";
        } else {
            tc.ld_name = "ld";
        }
        return tc;
    }();
    return cached;
}

// Keep the bitcode writer, archive indexer and linker in the same toolchain.
// In particular, don't borrow an older NDK's lld to read newer host bitcode.
bool configure_thinlto(const AotOptions& opts, const std::string& clangxx,
                       std::string& ar_tool, std::string& ld_name,
                       std::string& ld_extra, std::string& err_out) {
    std::error_code ec;
    fs::path bin = fs::weakly_canonical(clangxx, ec).parent_path();
    if (is_exec_file(bin / "llvm-ar")) ar_tool = (bin / "llvm-ar").string();
    if (ar_tool == "ar" || !is_exec_file(ar_tool)) {
        err_out = "ThinLTO requires llvm-ar matching " + clangxx + " (or disable with --aot-opt=-thinlto)";
        return false;
    }

    ld_extra += " -O" + std::to_string(opts.opt_level) + " -flto=thin";
    if (is_exec_file(bin / "ld.lld") || !find_in_path("ld.lld").empty()) {
        ld_name = "lld";
        ld_extra += " -fuse-ld=lld";
        if (opts.opt_flags.aggressive_inline) ld_extra += " -Wl,-mllvm,-inline-threshold=500";
    } else {
        // On Linux the Clang package may ship LLVMgold.so but not lld.
        // Clang supplies the plugin to GNU gold/bfd when passed -flto=thin.
        std::string plugin;
        if (opts.target != "host" ||
            !run_shell_cmd("\"" + clangxx + "\" -print-file-name=LLVMgold.so", plugin) ||
            !fs::is_regular_file(trim(plugin), ec)) {
            err_out = "ThinLTO requires ld.lld or a host linker with LLVMgold.so matching " + clangxx +
                      " (or disable with --aot-opt=-thinlto)";
            return false;
        }
        ld_name = !find_in_path("ld.gold").empty() ? "gold" : "bfd";
        ld_extra += " -fuse-ld=" + ld_name;
        if (opts.opt_flags.aggressive_inline) ld_extra += " -Wl,-plugin-opt=-inline-threshold=500";
    }
    if (opts.jobs > 0) ld_extra += " -Wl,-plugin-opt=jobs=" + std::to_string(opts.jobs);
    return true;
}

std::string locate_runtime_dir() {
    if (const char* env = std::getenv("MCJ_RUNTIME_DIR"); env && *env) {
        std::error_code ec;
        if (fs::is_regular_file(fs::path(env) / "mcj_rt.h", ec)) return env;
    }
    std::vector<fs::path> candidates;
    char exe_buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        exe_buf[n] = '\0';
        fs::path exe_dir = fs::path(exe_buf).parent_path();
        candidates.push_back(exe_dir / "../src/native/runtime");
        candidates.push_back(exe_dir / "../../src/native/runtime");
        candidates.push_back(exe_dir / "../share/mcj/runtime");
    }
    candidates.push_back(fs::current_path() / "src/native/runtime");

    std::error_code ec;
    for (const auto& dir : candidates) {
        if (fs::is_regular_file(dir / "mcj_rt.h", ec) &&
            fs::is_regular_file(dir / "mcj_rt_cabi.cpp", ec)) {
            return fs::weakly_canonical(dir, ec).string();
        }
    }
    return "";
}

uint64_t hash_runtime_headers(const std::string& rt_dir, bool include_sources = false) {
    std::vector<fs::path> hdrs;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(rt_dir, ec)) {
        if (!e.is_regular_file()) continue;
        std::string p = e.path().string();
        if (ends_with(p, ".h") || ends_with(p, ".def") || ends_with(p, ".hpp") ||
            (include_sources && ends_with(p, ".cpp"))) {
            hdrs.push_back(e.path());
        }
    }
    std::sort(hdrs.begin(), hdrs.end());
    uint64_t h = 14695981039346656037ULL;
    for (const auto& f : hdrs) {
        std::string content;
        read_file_string(f.string(), content);
        h = fnv1a_64(f.filename().string(), h);
        h = fnv1a_64(content, h);
    }
    return h;
}

std::vector<fs::path> collect_runtime_cpps(const std::string& rt_dir) {
    std::vector<fs::path> rt_cpps;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(rt_dir, ec)) {
        if (!e.is_regular_file()) continue;
        std::string p = e.path().string();
        if (ends_with(p, ".cpp") && !ends_with(p, "_test.cpp") && !ends_with(p, "_probe.cpp")) {
            rt_cpps.push_back(e.path());
        }
    }
    std::sort(rt_cpps.begin(), rt_cpps.end());
    return rt_cpps;
}

bool compile_runtime_objects(const std::vector<fs::path>& rt_cpps,
                             const std::string& rt_dir,
                             const std::string& clangxx,
                             const std::string& gcc_dir_flag,
                             const std::string& rt_def_flags,
                             const AotOptions& opts,
                             const fs::path& obj_dir,
                             std::vector<std::string>& objs_out,
                             std::string& err_out) {
    // Largest-first LPT scheduling
    std::vector<size_t> order(rt_cpps.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        std::error_code ec1, ec2;
        return fs::file_size(rt_cpps[a], ec1) > fs::file_size(rt_cpps[b], ec2);
    });

    objs_out.assign(rt_cpps.size(), {});
    std::atomic<bool> failed{false};
    std::mutex err_mtx;
    std::string first_err;

    parallel_for(rt_cpps.size(), [&](size_t k) {
        if (failed.load(std::memory_order_relaxed)) return;
        size_t i = order[k];
        std::string obj = (obj_dir / (rt_cpps[i].stem().string() + ".o")).string();
        objs_out[i] = obj;
        std::string cmd = "\"" + clangxx + "\"" + gcc_dir_flag + " -std=c++20 -O" + std::to_string(opts.opt_level) +
                          rt_def_flags + " -I\"" + rt_dir + "\" -c \"" + rt_cpps[i].string() +
                          "\" -o \"" + obj + "\"";
        std::string log;
        if (!run_shell_cmd(cmd, log)) {
            failed.store(true, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lk(err_mtx);
            if (first_err.empty()) first_err = "Failed compiling runtime " + rt_cpps[i].filename().string() + ":\n" + log;
        }
    }, opts.jobs > 0 ? size_t(opts.jobs) : 0);

    if (failed.load()) {
        err_out = first_err;
        return false;
    }
    return true;
}

// Compile & cache src/native/runtime/*.cpp (excluding *_test.cpp & *_probe.cpp) -> libmcj_rt_llvm_*.a
bool ensure_runtime_static_lib(const std::string& rt_dir,
                               const std::string& clangxx,
                               const std::string& gcc_dir_flag,
                               const std::string& ar_tool,
                               const std::string& rt_def_flags,
                               const std::string& backend_key,
                               uint64_t rt_hdr_hash,
                               const AotOptions& opts,
                               std::string& lib_path_out,
                               std::string& err_out) {
    std::vector<fs::path> rt_cpps = collect_runtime_cpps(rt_dir);
    std::error_code ec;

    uint64_t h = fnv1a_64("llvm-rt|" + backend_key + "|" + opts.target + "|" + clangxx + "|" + gcc_dir_flag +
                          "|O" + std::to_string(opts.opt_level) + "|gc=" + opts.gc_mode + "|" + rt_def_flags +
                          (opts.shared_lib ? "|pic|" : "|nopic|") + hex64(rt_hdr_hash));
    for (const auto& f : rt_cpps) {
        std::string content;
        read_file_string(f.string(), content);
        h = fnv1a_64(f.filename().string(), h);
        h = fnv1a_64(content, h);
    }

    fs::path cache_dir = fs::path(get_cache_dir()) / "aot-rt";
    fs::create_directories(cache_dir, ec);
    std::string lib_prefix = opts.opt_flags.thinlto ? "libmcj_rt_lto_" : "libmcj_rt_llvm_";
    fs::path lib_p = cache_dir / (lib_prefix + opts.target + "_O" + std::to_string(opts.opt_level) +
                                  "_gc" + opts.gc_mode + "_" + hex64(h) + ".a");
    if (fs::is_regular_file(lib_p, ec) && fs::file_size(lib_p, ec) > 0) {
        lib_path_out = lib_p.string();
        return true;
    }

    fs::path obj_dir = cache_dir / ("obj_llvm_" + hex64(h) + "_" + std::to_string(::getpid()));
    fs::create_directories(obj_dir, ec);

    std::vector<std::string> objs;
    if (!compile_runtime_objects(rt_cpps, rt_dir, clangxx, gcc_dir_flag, rt_def_flags, opts,
                                 obj_dir, objs, err_out)) {
        fs::remove_all(obj_dir, ec);
        return false;
    }

    fs::path tmp_lib = lib_p.string() + ".tmp." + std::to_string(::getpid());
    std::ostringstream ar_cmd;
    ar_cmd << "\"" << ar_tool << "\" rcs \"" << tmp_lib.string() << "\"";
    for (const auto& o : objs) ar_cmd << " \"" << o << "\"";
    std::string ar_log;
    if (!run_shell_cmd(ar_cmd.str(), ar_log)) {
        fs::remove_all(obj_dir, ec);
        err_out = "Failed archiving libmcj_rt.a:\n" + ar_log;
        return false;
    }
    fs::rename(tmp_lib, lib_p, ec);
    fs::remove_all(obj_dir, ec);
    lib_path_out = lib_p.string();
    return true;
}

// Compile & cache src/native/runtime/*.cpp -> shared libmcj_rt_*.so (normal host ELF TLS, -fPIC -shared)
bool ensure_runtime_shared_lib(const std::string& rt_dir,
                               const std::string& clangxx,
                               const std::string& gcc_dir_flag,
                               const std::string& rt_def_flags,
                               const std::string& rt_so_ld_flags,
                               const std::string& backend_key,
                               uint64_t rt_hdr_hash,
                               const AotOptions& opts,
                               std::string& lib_path_out,
                               std::string& err_out) {
    std::vector<fs::path> rt_cpps = collect_runtime_cpps(rt_dir);
    std::error_code ec;

    uint64_t h = fnv1a_64("llvm-rt-so|" + backend_key + "|" + opts.target + "|" + clangxx + "|" + gcc_dir_flag +
                          "|O" + std::to_string(opts.opt_level) + "|gc=" + opts.gc_mode + "|" + rt_def_flags +
                          "|" + rt_so_ld_flags + "|" + hex64(rt_hdr_hash));
    for (const auto& f : rt_cpps) {
        std::string content;
        read_file_string(f.string(), content);
        h = fnv1a_64(f.filename().string(), h);
        h = fnv1a_64(content, h);
    }

    fs::path cache_dir = fs::path(get_cache_dir()) / "aot-rt";
    fs::create_directories(cache_dir, ec);
    fs::path lib_p = cache_dir / ("libmcj_rt_" + opts.target + "_O" + std::to_string(opts.opt_level) +
                                  "_gc" + opts.gc_mode + "_" + hex64(h) + ".so");
    if (fs::is_regular_file(lib_p, ec) && fs::file_size(lib_p, ec) > 0) {
        lib_path_out = lib_p.string();
        return true;
    }

    fs::path obj_dir = cache_dir / ("obj_so_" + hex64(h) + "_" + std::to_string(::getpid()));
    fs::create_directories(obj_dir, ec);

    std::vector<std::string> objs;
    if (!compile_runtime_objects(rt_cpps, rt_dir, clangxx, gcc_dir_flag, rt_def_flags, opts,
                                 obj_dir, objs, err_out)) {
        fs::remove_all(obj_dir, ec);
        return false;
    }

    fs::path tmp_so = lib_p.string() + ".tmp." + std::to_string(::getpid());
    std::ostringstream ld_cmd;
    ld_cmd << "\"" << clangxx << "\"" << gcc_dir_flag << " -shared -fPIC"
           << " -Wl,-soname," << shell_arg(lib_p.filename().string());
    for (const auto& o : objs) ld_cmd << " " << shell_arg(o);
    ld_cmd << rt_so_ld_flags << " -Wl,--no-as-needed -lgcc_s -Wl,--as-needed -o " << shell_arg(tmp_so.string());
    std::string ld_log;
    if (!run_shell_cmd(ld_cmd.str(), ld_log)) {
        fs::remove(tmp_so, ec);
        fs::remove_all(obj_dir, ec);
        err_out = "Failed linking shared runtime libmcj_rt.so:\n" + ld_log;
        return false;
    }
    fs::rename(tmp_so, lib_p, ec);
    if (ec) {
        std::error_code chk_ec;
        if (!fs::is_regular_file(lib_p, chk_ec) || fs::file_size(lib_p, chk_ec) == 0) {
            fs::remove(tmp_so, chk_ec);
            fs::remove_all(obj_dir, chk_ec);
            err_out = "Failed caching shared runtime to " + lib_p.string() + ": " + ec.message();
            return false;
        }
        fs::remove(tmp_so, chk_ec);
    }
    fs::remove_all(obj_dir, ec);
    lib_path_out = lib_p.string();
    return true;
}

// Compile & cache mcj_rt_layout_probe.cpp via `clang++ -S -emit-llvm` (works for both host & cross-target!).
bool ensure_target_layout(const std::string& rt_dir,
                          const std::string& clangxx,
                          const std::string& gcc_dir_flag,
                          const std::string& rt_def_flags,
                          uint64_t rt_hdr_hash,
                          const AotOptions& opts,
                          TargetLayout& layout_out,
                          std::string& err_out) {
    fs::path probe_cpp = fs::path(rt_dir) / "mcj_rt_layout_probe.cpp";
    std::string probe_src;
    if (!read_file_string(probe_cpp.string(), probe_src)) {
        err_out = "missing " + probe_cpp.string();
        return false;
    }
    uint64_t h = fnv1a_64("layout|" + opts.target + "|" + clangxx + "|" + gcc_dir_flag +
                          "|gc=" + opts.gc_mode + "|" + rt_def_flags + "|" + hex64(rt_hdr_hash));
    h = fnv1a_64(probe_src, h);

    std::error_code ec;
    fs::path cache_dir = fs::path(get_cache_dir()) / "aot-rt";
    fs::create_directories(cache_dir, ec);
    fs::path ll_p = cache_dir / ("layout_" + opts.target + "_gc" + opts.gc_mode + "_" + hex64(h) + ".ll");

    std::string ll_text;
    if (!fs::is_regular_file(ll_p, ec) || !read_file_string(ll_p.string(), ll_text) || ll_text.empty()) {
        fs::path tmp_ll = ll_p.string() + ".tmp." + std::to_string(::getpid());
        std::string cmd = "\"" + clangxx + "\"" + gcc_dir_flag + " -std=c++20 -O1" + rt_def_flags +
                          " -I\"" + rt_dir + "\" -S -emit-llvm \"" + probe_cpp.string() + "\" -o \"" + tmp_ll.string() + "\"";
        std::string log;
        if (!run_shell_cmd(cmd, log)) {
            fs::remove(tmp_ll, ec);
            err_out = "Failed compiling target layout probe:\n" + log;
            return false;
        }
        fs::rename(tmp_ll, ll_p, ec);
        if (!read_file_string(ec ? tmp_ll.string() : ll_p.string(), ll_text)) {
            err_out = "Failed reading layout probe LLVM IR";
            return false;
        }
        if (ec) fs::remove(tmp_ll, ec);
    }
    return parse_target_layout_from_ll(ll_text, layout_out, err_out);
}

struct GeneratedTu {
    std::string name;
    std::string content;
    std::string obj_path;
    std::string tmp_obj_path;
    bool cache_hit = false;
    bool has_jni = false;
    double cc_ms = 0.0;
};

struct ClassMethodSlice {
    const ParsedClass* cls = nullptr;
    bool emit_meta = false;
    std::vector<size_t> method_indices;
};

} // namespace

bool compile_program_to_native(
    const AotProgram& input,
    const AotOptions& opts,
    std::string& err_out) {
    return compile_program_to_native(input, opts, AotCompileExtra{}, err_out);
}

bool compile_program_to_native(
    const AotProgram& input,
    const AotOptions& opts_in,
    const AotCompileExtra& extra,
    std::string& err_out) {
    Timer t_total;
    AotOptions opts = opts_in;
    if (opts.no_link) {
        if (opts.target != "host") {
            err_out = "--no-link is only supported for --target host (got " + opts.target + ")";
            return false;
        }
        if (opts.shared_lib) {
            err_out = "--no-link cannot be used with --shared";
            return false;
        }
        if (!opts.plugin_hosts.empty()) {
            err_out = "--no-link cannot be used with --plugin-host";
            return false;
        }
        if (opts.emit_llvm_only) {
            err_out = "--no-link cannot be used with --emit-llvm";
            return false;
        }
        opts.opt_flags.thinlto = false;
        if (opts.output_path.empty()) opts.output_path = "mcj_aot_objs";
        while (opts.output_path.size() > 1 && opts.output_path.back() == '/') {
            opts.output_path.pop_back();
        }
    }
    if (input.classes.empty()) {
        err_out = "no classes provided for AOT compilation";
        return false;
    }

    if (opts.target != "host" && opts.target != "android-arm64" && opts.target != "windows-x86_64") {
        err_out = "invalid --target '" + opts.target +
                  "' (expected 'host', 'android-arm64', or 'windows-x86_64')";
        return false;
    }
    if (opts.subsystem != "console" && opts.subsystem != "windows") {
        err_out = "invalid --subsystem '" + opts.subsystem + "' (expected 'console' or 'windows')";
        return false;
    }
    if (opts.opt_flags.native_cpu && opts.target != "host") {
        err_out = "--aot-opt=+native-cpu is only supported for --target host";
        return false;
    }

    int gc_mode_val = 1;
    if (opts.gc_mode.empty() || opts.gc_mode == "stw") {
        gc_mode_val = 1;
        opts.gc_mode = "stw";
    } else if (opts.gc_mode == "none") {
        gc_mode_val = 0;
    } else {
        err_out = "invalid --gc mode '" + opts.gc_mode + "' (expected 'stw' or 'none')";
        return false;
    }
    std::string gc_flag = " -DMCJ_GC_MODE=" + std::to_string(gc_mode_val);

    std::string rt_dir = locate_runtime_dir();
    if (rt_dir.empty()) {
        err_out = "mcj AOT runtime directory (src/native/runtime/mcj_rt_cabi.cpp) not found";
        return false;
    }

    const bool plugin = !opts.plugin_hosts.empty();
    const bool open_world = opts.allow_plugins || plugin;
    if (open_world && opts.target != "host") {
        err_out = "--open-world and --plugin-host are only supported for --target host";
        return false;
    }
    if (plugin && (opts.no_main || !opts.native_libs.empty() || !opts.link_args.empty())) {
        err_out = "--no-main, --native-lib, and --link-arg cannot be used with --plugin-host";
        return false;
    }
    if (!opts.emit_llvm_only) {
        std::error_code lib_ec;
        for (const auto& lib : opts.native_libs) {
            if (!fs::is_regular_file(lib, lib_ec)) {
                err_out = "--native-lib not found: " + lib;
                return false;
            }
        }
    }
    AotPluginAbi abi;
    AotProgram combined;
    uint64_t rt_hdr_hash = hash_runtime_headers(rt_dir, open_world);
    if (plugin) {
        combined = input;
        if (!abi.import_host(opts, rt_hdr_hash, combined, err_out)) return false;
    }
    const auto& program = plugin ? combined : input;

    // Pass 0 (fail-fast): JVMS §4.10 Pass 3 compile-time bytecode verification (0 runtime overhead)
    Timer t_verify;
    if (!verify_aot_program(program, err_out, input.classes.size())) {
        return false;
    }
    double ms_verify = t_verify.elapsed_ms();

    // Pass 1 (early, fail-fast): Context, Indy discovery, closed-world forbidden API refusal & dep detection
    AotContext ctx(program, opts.opt_flags);
    ctx.open_world = open_world;
    ctx.allow_unsupported_define_class = opts.allow_unsupported_define_class;
    ctx.open_packages = opts.open_packages;
    if (open_world) ctx.enable_plugin_builtins();
    for (const auto& [name, id] : abi.host_ids) ctx.imports.emplace(name);
    auto report_passes = [&] {
        if (!opts.stats) return;
        const auto& st = ctx.stats;
        std::cerr << "[mcj aot] aot_opts=" << format_aot_opt_flags(ctx.opts)
                  << " mask=" << ctx.opts.mask() << "\n"
                  << "[mcj aot] devirt: direct=" << st.direct << " bimorphic=" << st.bimorphic
                  << " getters=" << st.getters << " intervals=" << st.intervals
                  << " builtin_caches=" << st.cached_dispatchers
                  << "; ir-meta: nonnull_this=" << st.nonnull_this << " fresh_decls=" << st.alloc_returns
                  << " cold_edges=" << st.cold_edges
                  << "; nothrow-frame: elided=" << st.frames_elided << " lazy=" << st.frames_lazy
                  << ((ctx.opts.unwind_frames && !ctx.open_world)
                          ? ("; unwind-frames: guards=" + std::to_string(st.unwind_guards) +
                             " vdisp_guards=" + std::to_string(st.unwind_vdisp_guards) +
                             " split_vdisps=" + std::to_string(st.unwind_split_vdisps) +
                             " notail=" + std::to_string(st.unwind_notail) +
                             " noinline=" + std::to_string(st.unwind_noinline))
                          : std::string())
                  << "; inline-fast-ops: arr=" << st.inline_arrays << " div=" << st.inline_divs
                  << " cast=" << st.inline_casts << " iof=" << st.inline_instanceofs
                  << "; subtype-bitmap: sites=" << st.bitmap_sites << " bytes=" << ctx.subtype_bits().size()
                  << "; flat-vtable: tables=" << st.flat_tables << " bytes=" << st.flat_bytes
                  << " capped=" << st.flat_capped
                  << "; thinlto=" << ctx.opts.thinlto << " aggressive-inline=" << ctx.opts.aggressive_inline
                  << " native-cpu=" << ctx.opts.native_cpu << "\n";
    };
    aot_discover_indy_sites(ctx);
    std::string forbidden_msg;
    if (!ctx.check_forbidden_apis(forbidden_msg)) {
        err_out = std::move(forbidden_msg);
        return false;
    }
    if (!forbidden_msg.empty()) {
        std::cerr << "[mcj aot] " << forbidden_msg;
    }
    if (extra.jmod_classes && !extra.jmod_classes->empty()) {
        std::vector<std::string> native_hits;
        std::vector<std::string> native_owners;
        for (const ParsedClass* c : ctx.topo_order()) {
            if (!extra.jmod_classes->count(c->name)) continue;
            bool owner_added = false;
            for (const auto& m : c->methods) {
                if (!(m.access_flags & ACC_NATIVE)) continue;
                if (!ctx.is_method_compiled(*c, m)) continue;
                const bool is_static = (m.access_flags & ACC_STATIC) != 0;
                const auto* bm = ctx.find_builtin_method(c->name, m.name, m.descriptor, is_static, false);
                if (bm && bm->owner == c->name) continue;
                if (!owner_added) {
                    native_owners.push_back(slash_to_dot(c->name));
                    owner_added = true;
                }
                std::string key = c->name + "#" + m.name + "#" + m.descriptor;
                std::string line = slash_to_dot(c->name) + "." + m.name + m.descriptor;
                if (extra.jmod_native_callers) {
                    auto it = extra.jmod_native_callers->find(key);
                    if (it != extra.jmod_native_callers->end() && !it->second.empty()) {
                        line += "\n      caller chain: " + it->second;
                    }
                }
                native_hits.push_back(std::move(line));
            }
        }
        if (!native_hits.empty()) {
            std::sort(native_owners.begin(), native_owners.end());
            std::ostringstream oss;
            oss << "JDK module AOT compilation refused: " << native_hits.size()
                << " reachable native method" << (native_hits.size() == 1 ? "" : "s")
                << " across " << native_owners.size() << " class"
                << (native_owners.size() == 1 ? "" : "es")
                << " loaded from --jdk-home jmods ha" << (native_hits.size() == 1 ? "s" : "ve")
                << " no libmcj_rt.a implementation (classes: ";
            for (size_t i = 0; i < native_owners.size(); ++i) {
                if (i > 0) oss << ", ";
                oss << native_owners[i];
            }
            oss << "):\n";
            constexpr size_t kMaxShown = 15;
            size_t shown = std::min(native_hits.size(), kMaxShown);
            for (size_t i = 0; i < shown; ++i) {
                oss << "  - " << native_hits[i] << "\n";
            }
            if (native_hits.size() > shown) {
                oss << "  ... and " << (native_hits.size() - shown) << " more\n";
            }
            oss << "Only pure-Java JDK module classes (or classes backed by libmcj_rt.a builtins) "
                << "can be AOT-compiled via --jdk-home; add a runtime builtin or avoid reaching "
                << "the native method (ensure --shake-methods is enabled).";
            err_out = oss.str();
            return false;
        }
    }
    bool needs_openssl = opts.allow_plugins || !program.baked_plugins.empty() || ctx.uses_openssl_crypto();

    size_t hw_threads = std::thread::hardware_concurrency();
    if (hw_threads == 0) hw_threads = 4;
    size_t eff_jobs = opts.jobs > 0 ? size_t(opts.jobs) : hw_threads;

    // Resolve Clang toolchain (host, Android NDK ARM64, or Windows MinGW-w64) & on-demand deps
    std::string clang_bin, clangxx_bin, ar_tool, win_nm_tool, gcc_dir_flag, target_triple, ir_target_flag, cc_extra, ld_extra, ld_name;
    std::string zlib_inc_flag, ossl_inc_flag, rt_so_ld_flags;
    std::vector<std::string> no_link_sys_libs;
    bool has_openssl = false;
    if (opts.target == "android-arm64") {
        std::string sdk = detect_android_sdk();
        std::string ndk_ver_dir = find_ndk_root(sdk);
        int api = 26;
        clangxx_bin = find_ndk_arm64_tool(ndk_ver_dir, "clang++", true, &api);
        clang_bin = find_ndk_arm64_tool(ndk_ver_dir, "clang", true, &api);
        ar_tool = find_ndk_arm64_tool(ndk_ver_dir, "llvm-ar", false);
        if (ar_tool.empty()) ar_tool = "ar";
        if (clangxx_bin.empty() || clang_bin.empty()) {
            err_out = "Android NDK aarch64-linux-android*-clang(++) not found under " + sdk + "/ndk";
            return false;
        }
        target_triple = "aarch64-unknown-linux-android" + std::to_string(api);
        cc_extra = opts.shared_lib ? " -fPIC" : " -fPIE";
        ld_extra = (opts.shared_lib ? " -shared -fPIC" : " -fPIE -pie") + std::string(" -lz");
        ld_name = "lld";

        if (needs_openssl && !opts.emit_llvm_only) {
            std::string ossl_inc, ossl_lib;
            if (!ensure_openssl_static_lib(opts.target, clang_bin, ar_tool, ndk_ver_dir, api, eff_jobs,
                                           ossl_inc, ossl_lib, err_out)) {
                return false;
            }
            has_openssl = true;
            ossl_inc_flag = " -I\"" + ossl_inc + "\"";
            ld_extra += " \"" + ossl_lib + "\"";
        }
    } else if (opts.target == "windows-x86_64") {
        auto tc = detect_host_clang();
        if (tc.clang.empty() || tc.clangxx.empty()) {
            err_out = "clang/clang++ not found (install clang or set MCJ_CLANG=/path/to/clang)";
            return false;
        }
        MingwSysroot mingw;
        if (!detect_mingw_sysroot(mingw, err_out)) return false;

        clang_bin = tc.clang;
        clangxx_bin = tc.clangxx;
        std::error_code tc_ec;
        fs::path canon_clang = fs::weakly_canonical(tc.clang, tc_ec);
        fs::path clang_dir = tc_ec ? fs::path(tc.clang).parent_path() : canon_clang.parent_path();
        if (is_exec_file(clang_dir / "llvm-ar")) {
            ar_tool = (clang_dir / "llvm-ar").string();
        } else if (!mingw.bin_dir.empty() && is_exec_file(fs::path(mingw.bin_dir) / "ar")) {
            ar_tool = (fs::path(mingw.bin_dir) / "ar").string();
        } else if (std::string p = find_in_path("llvm-ar"); !p.empty()) {
            ar_tool = p;
        } else {
            ar_tool = tc.ar;
        }
        win_nm_tool = find_nm_tool(clang_dir, mingw.bin_dir);

        target_triple = "x86_64-w64-windows-gnu";
        ir_target_flag = " --target=" + target_triple + " --sysroot=" + shell_arg(mingw.sysroot);
        // MinGW-w64 GCC libstdc++.a exports emutls symbols (e.g. __emutls_v._ZSt11__once_call
        // for std::call_once), whereas Clang defaults to native COFF TLS on windows-gnu.
        // Place -femulated-tls on ir_target_flag before copying to gcc_dir_flag so it covers
        // libmcj_rt.a, -c -x ir, final/ThinLTO linking, and both cache keys.
        if (mingw_libstdcxx_uses_emutls(clangxx_bin, target_triple, mingw.sysroot)) {
            ir_target_flag += " -femulated-tls";
        }
        // Do not reuse host tc.gcc_dir_flag; Clang resolves MinGW GCC/libstdc++ headers from --sysroot.
        gcc_dir_flag = ir_target_flag;
        if (!mingw.bin_dir.empty()) {
            gcc_dir_flag += " -B" + shell_arg(mingw.bin_dir);
        }

        bool has_lld = is_exec_file(clang_dir / "ld.lld") || !find_in_path("ld.lld").empty();
        ld_name = has_lld ? "lld" : "ld.bfd";
        // Avoid -Wl,--export-all-symbols on PE32+ (hard 65,535 export ordinal cap);
        // selective exports are emitted via a module-definition .def file below.
        ld_extra = opts.shared_lib
            ? " -shared"
            : (" -Wl,--subsystem," + opts.subsystem);
        if (has_lld && !opts.opt_flags.thinlto) ld_extra += " -fuse-ld=lld";
        ld_extra += " -static -pthread";

        if (!opts.emit_llvm_only) {
            std::error_code dep_ec;
            fs::path pfx(mingw.prefix_dir);
            if (fs::is_regular_file(pfx / "include/zlib.h", dep_ec) &&
                fs::is_regular_file(pfx / "lib/libz.a", dep_ec)) {
                ld_extra += " -lz";
            } else {
                std::string z_inc, z_lib;
                if (!ensure_zlib_static_lib(clang_bin, ar_tool, mingw.sysroot, mingw.bin_dir, eff_jobs,
                                            z_inc, z_lib, err_out)) {
                    return false;
                }
                zlib_inc_flag = " -I" + shell_arg(z_inc);
                ld_extra += " " + shell_arg(z_lib);
            }

            if (needs_openssl) {
                std::string ossl_inc, ossl_lib;
                if (!ensure_openssl_static_lib(opts.target, clang_bin, ar_tool, "", 0, eff_jobs,
                                               ossl_inc, ossl_lib, err_out, mingw.sysroot, mingw.bin_dir)) {
                    return false;
                }
                has_openssl = true;
                ossl_inc_flag = " -I" + shell_arg(ossl_inc);
                ld_extra += " " + shell_arg(ossl_lib) + " -lws2_32 -lcrypt32 -lbcrypt";
            }
        }
        ld_extra += " -lpsapi";
    } else {
        auto tc = detect_host_clang();
        if (tc.clang.empty() || tc.clangxx.empty()) {
            err_out = "clang/clang++ not found (install clang or set MCJ_CLANG=/path/to/clang)";
            return false;
        }
        clang_bin = tc.clang;
        clangxx_bin = tc.clangxx;
        ar_tool = tc.ar;
        gcc_dir_flag = tc.gcc_dir_flag;
        target_triple = tc.triple;
        cc_extra = (opts.shared_lib || opts.no_link) ? " -fPIC" : "";
        ld_name = tc.ld_name;
        ld_extra = opts.shared_lib ? " -shared -fPIC" : "";
        if (!opts.opt_flags.thinlto) ld_extra += tc.ld_flag;
        ld_extra += " -pthread -lz";
        rt_so_ld_flags = tc.ld_flag + " -lz";
        no_link_sys_libs.push_back("-lz");

        std::error_code ossl_ec;
        bool sys_openssl = fs::is_regular_file("/usr/include/openssl/evp.h", ossl_ec);
        if (sys_openssl) {
            // Reuse system OpenSSL directly when installed (zero download & single shared host rt-lib cache).
            has_openssl = true;
            ld_extra += " -lcrypto";
            rt_so_ld_flags += " -lcrypto";
            no_link_sys_libs.push_back("-lcrypto");
        } else if (needs_openssl && !opts.emit_llvm_only) {
            // System libssl-dev missing and program uses JCA/crypto -> fetch & build static OpenSSL on demand!
            std::string ossl_inc, ossl_lib;
            if (!ensure_openssl_static_lib(opts.target, clang_bin, ar_tool, "", 0, eff_jobs,
                                           ossl_inc, ossl_lib, err_out)) {
                return false;
            }
            has_openssl = true;
            ossl_inc_flag = " -I\"" + ossl_inc + "\"";
            ld_extra += " \"" + ossl_lib + "\"";
            rt_so_ld_flags += " " + shell_arg(ossl_lib);
        }
        rt_so_ld_flags += " -lpthread -ldl -lm";
        no_link_sys_libs.push_back("-lpthread");
        no_link_sys_libs.push_back("-ldl");
        no_link_sys_libs.push_back("-lm");
        no_link_sys_libs.push_back("-lgcc_s");
    }

    // Runtime C++ and generated IR use identical backend options. Include even
    // IR-only passes in both cache keys for unambiguous per-pass comparisons.
    std::string backend_key = "opts=" + std::to_string(opts.opt_flags.mask());
    if (!opts.emit_llvm_only) {
        if (opts.opt_flags.native_cpu) {
            cc_extra += " -march=native";
            ld_extra += " -march=native";
            // A shared cache may be used from different CPUs. Hash Clang's
            // resolved target CPU/features, not just the literal 'native'.
            std::string native;
            if (!run_shell_cmd("\"" + clang_bin + "\" -march=native -### -S -emit-llvm -x c /dev/null -o -", native)) {
                err_out = "Failed to resolve -march=native:\n" + native;
                return false;
            }
            backend_key += "|cpu=" + hex64(fnv1a_64(native));
        }
        if (opts.opt_flags.aggressive_inline) {
            cc_extra += " -mllvm -inline-threshold=500 -mllvm -inlinehint-threshold=1000";
        }
        if (opts.opt_flags.thinlto) {
            cc_extra += " -flto=thin";
            if (!configure_thinlto(opts, clangxx_bin, ar_tool, ld_name, ld_extra, err_out)) return false;
        }
    }
    // Under --no-link, app IR uses -fPIC -femulated-tls while libmcj_rt.so uses normal host ELF TLS
    // so C++ runtime std::call_once matches system libstdc++.so.6.
    std::string ir_cc_extra = cc_extra;
    if (opts.no_link) {
        ir_cc_extra += " -femulated-tls";
    }
    std::string layout_def_flags = gc_flag + (has_openssl ? " -DMCJ_HAS_OPENSSL=1" : " -DMCJ_HAS_OPENSSL=0");
    if (open_world) {
        layout_def_flags += " -DMCJ_PLUGIN_HOST=1";
        abi.clang_path = fs::absolute(clang_bin).string();
        abi.linker_path = find_in_path("ld");
        if (abi.linker_path.empty()) { err_out = "plugin linking requires a native ld on PATH"; return false; }
        abi.linker_path = fs::absolute(abi.linker_path).string();
    }
    std::string rt_def_flags = layout_def_flags + zlib_inc_flag + ossl_inc_flag + cc_extra;
    if (!program.baked_plugins.empty()) rt_def_flags += " -DMCJ_BAKED_PLUGINS=1";
    if (ctx.uses_proxy() || opts.allow_plugins) rt_def_flags += " -DMCJ_PROXY=1";
    if (opts.allow_plugins) {
        std::string clang_version, ld_version;
        if (!run_shell_cmd(shell_arg(abi.clang_path) + " --version", clang_version) ||
            !run_shell_cmd(shell_arg(abi.linker_path) + " --version", ld_version)) {
            err_out = "cannot identify plugin compiler and linker versions";
            return false;
        }
        abi.toolchain = clang_version + "\n" + ld_version;
        ld_extra += " -rdynamic -ldl";
    }

    // Run TargetLayout probe + libmcj_rt.a check/build in parallel (skip libmcj_rt.a for --emit-llvm)
    Timer t_rt;
    TargetLayout target_layout;
    std::string rt_lib_path;
    std::string layout_err, rt_err;
    bool layout_ok = false, rt_ok = true;

    if (opts.emit_llvm_only || plugin) {
        layout_ok = ensure_target_layout(rt_dir, clangxx_bin, gcc_dir_flag, layout_def_flags, rt_hdr_hash,
                                         opts, target_layout, layout_err);
    } else if (opts.no_link) {
        std::thread lay_thr([&]() {
            layout_ok = ensure_target_layout(rt_dir, clangxx_bin, gcc_dir_flag, layout_def_flags, rt_hdr_hash,
                                             opts, target_layout, layout_err);
        });
        rt_ok = ensure_runtime_shared_lib(rt_dir, clangxx_bin, gcc_dir_flag, rt_def_flags, rt_so_ld_flags,
                                          backend_key, rt_hdr_hash, opts, rt_lib_path, rt_err);
        lay_thr.join();
    } else {
        std::thread lay_thr([&]() {
            layout_ok = ensure_target_layout(rt_dir, clangxx_bin, gcc_dir_flag, layout_def_flags, rt_hdr_hash,
                                             opts, target_layout, layout_err);
        });
        rt_ok = ensure_runtime_static_lib(rt_dir, clangxx_bin, gcc_dir_flag, ar_tool, rt_def_flags,
                                          backend_key, rt_hdr_hash, opts, rt_lib_path, rt_err);
        lay_thr.join();
    }
    double ms_rt = t_rt.elapsed_ms();
    if (!layout_ok) { err_out = layout_err; return false; }
    if (!rt_ok) { err_out = rt_err; return false; }

    // Pass 2: Dispatch tables & exact LLVM object layouts
    Timer t_gen2;
    ctx.build_dispatch_tables();
    LlvmLayoutTable layout_table(ctx, target_layout);
    if (open_world && !abi.prepare(opts, rt_hdr_hash, ctx, layout_table, err_out)) return false;
    std::string main_cls = plugin ? "" : ctx.resolve_main_class(opts.main_class);
    auto emit_meta = [&](LlvmTuEmitter& em, bool per_class) {
        if (open_world) abi.emit(em, opts);
        llvm_emit_meta_unit(em, ctx, layout_table, main_cls, !opts.shared_lib && !opts.no_main,
                            opts.embed_resources, per_class, opts.no_main);
        if (!program.baked_plugins.empty()) emit_baked_plugins(em, program.baked_plugins);
    };

    // Single-file --emit-llvm / --emit-ir mode
    if (opts.emit_llvm_only) {
        LlvmTuEmitter em(target_triple, ctx);
        llvm_emit_dispatch_preamble(em, ctx, layout_table);
        llvm_emit_vdisp_range(em, ctx, layout_table, 0, ctx.vdisp_count());
        for (const auto* c : ctx.topo_order()) {
            if (plugin && ctx.imports.count(c->name)) continue;
            for (const auto& m : c->methods) {
                if (ctx.is_method_compiled(*c, m)) llvm_emit_method_body(em, ctx, layout_table, *c, m);
            }
        }
        emit_meta(em, true);
        std::string ll_src = em.finish();
        report_passes();
        if (!write_file_bytes(opts.output_path, reinterpret_cast<const uint8_t*>(ll_src.data()), ll_src.size())) {
            err_out = "failed to write LLVM IR output: " + opts.output_path;
            return false;
        }
        return true;
    }

    // Decide single-TU vs LOC-budgeted sharded multi-TU pure LLVM IR emission
    size_t nclasses = ctx.topo_order().size() - ctx.imports.size();
    size_t max_per_tu = opts.max_classes_per_tu > 0 ? size_t(opts.max_classes_per_tu) : 24;
    size_t loc_budget = opts.max_loc_per_tu > 0 ? size_t(opts.max_loc_per_tu) : 0;

    auto est_method_loc = [](const ParsedMethod& m) -> size_t {
        return 16 + m.code.bytecode.size();
    };
    auto est_meta_loc = [](const ParsedClass& c) -> size_t {
        return 24 + 4 * c.methods.size() + 2 * c.fields.size();
    };

    size_t total_cls_loc = 0;
    for (const auto* c : ctx.topo_order()) {
        if (plugin && ctx.imports.count(c->name)) continue;
        total_cls_loc += est_meta_loc(*c);
        for (const auto& m : c->methods) {
            if (ctx.is_method_compiled(*c, m)) total_cls_loc += est_method_loc(m);
        }
    }
    size_t est_vdisp_loc = ctx.vdisp_count() * 14 + ctx.indy_lambdas().size() * 30;
    size_t total_est_loc = total_cls_loc + est_vdisp_loc;
    bool multi_tu = (nclasses > max_per_tu) ||
                    (loc_budget > 0 && total_est_loc > loc_budget &&
                     (nclasses > 1 || total_cls_loc > loc_budget));

    size_t eff_loc_budget = loc_budget;
    if (eff_loc_budget > 0) {
        size_t max_tus = std::max<size_t>(eff_jobs * 4, 128);
        if (total_est_loc / eff_loc_budget > max_tus) {
            eff_loc_budget = (total_est_loc + max_tus - 1) / max_tus;
        }
    }

    std::vector<GeneratedTu> tus;
    if (!multi_tu) {
        LlvmTuEmitter em(target_triple, ctx, opts.no_link);
        llvm_emit_dispatch_preamble(em, ctx, layout_table);
        llvm_emit_vdisp_range(em, ctx, layout_table, 0, ctx.vdisp_count());
        for (const auto* c : ctx.topo_order()) {
            if (plugin && ctx.imports.count(c->name)) continue;
            for (const auto& m : c->methods) {
                if (ctx.is_method_compiled(*c, m)) llvm_emit_method_body(em, ctx, layout_table, *c, m);
            }
        }
        emit_meta(em, true);
        GeneratedTu tu;
        tu.name = "aot_all.ll";
        tu.has_jni = em.has_jni();
        tu.content = em.finish();
        tus.push_back(std::move(tu));
    } else {
        std::vector<std::vector<ClassMethodSlice>> unit_specs;
        std::vector<ClassMethodSlice> cur_unit;
        size_t cur_loc = 0;
        size_t cur_cls_cnt = 0;

        auto flush_unit = [&]() {
            if (!cur_unit.empty()) {
                unit_specs.push_back(std::move(cur_unit));
                cur_unit.clear();
                cur_loc = 0;
                cur_cls_cnt = 0;
            }
        };

        for (const auto* c : ctx.topo_order()) {
            if (plugin && ctx.imports.count(c->name)) continue;
            size_t mloc = est_meta_loc(*c);
            if (!cur_unit.empty() &&
                ((eff_loc_budget > 0 && cur_loc + mloc > eff_loc_budget) ||
                 (eff_loc_budget == 0 && cur_cls_cnt >= max_per_tu))) {
                flush_unit();
            }
            cur_unit.push_back({c, /*emit_meta=*/true, {}});
            cur_loc += mloc;
            ++cur_cls_cnt;

            for (size_t mi = 0; mi < c->methods.size(); ++mi) {
                const auto& m = c->methods[mi];
                if (!ctx.is_method_compiled(*c, m)) continue;
                size_t ml = est_method_loc(m);
                if (eff_loc_budget > 0 && cur_loc > 0 && cur_loc + ml > eff_loc_budget) {
                    flush_unit();
                    cur_unit.push_back({c, /*emit_meta=*/false, {}});
                    cur_cls_cnt = 1;
                }
                cur_unit.back().method_indices.push_back(mi);
                cur_loc += ml;
            }
        }
        flush_unit();

        struct DispatchRange {
            bool annos = false;
            size_t lam_begin = 0, lam_end = 0;
            size_t vd_begin = 0, vd_end = 0;
        };
        std::vector<DispatchRange> disp_ranges;
        size_t total_vd = ctx.vdisp_count();
        size_t total_lam = ctx.indy_lambdas().size();
        size_t vd_per_tu = eff_loc_budget > 0 ? std::max<size_t>(64, eff_loc_budget / 14) : std::max<size_t>(total_vd, 1);
        size_t lam_per_tu = eff_loc_budget > 0 ? std::max<size_t>(32, eff_loc_budget / 35) : std::max<size_t>(total_lam, 1);
        bool has_annos = !ctx.anno_types().empty();

        if (total_lam <= lam_per_tu && total_vd <= vd_per_tu) {
            disp_ranges.push_back({has_annos, 0, total_lam, 0, total_vd});
        } else {
            // Shard IndyLambdas across multiple LLVM TUs (eliminates giant single-TU straggler on d8.jar!)
            if (total_lam > 0) {
                for (size_t b = 0; b < total_lam; b += lam_per_tu) {
                    bool put_annos = (b == 0 && has_annos);
                    disp_ranges.push_back({put_annos, b, std::min(b + lam_per_tu, total_lam), 0, 0});
                }
            } else if (has_annos) {
                disp_ranges.push_back({true, 0, 0, 0, 0});
            }
            // Shard vdisp_* by estimated switch-case weight so huge dispatchers (e.g. d8.jar's
            // toString/equals/hashCode/a() with 500-5500 cases) compile in parallel across cores!
            const auto& vlist = ctx.vdisp_list();
            const auto& sdefs = ctx.sig_defining_classes();
            const auto& csubs = ctx.concrete_subtypes_of();
            size_t vd_case_budget = eff_loc_budget > 0 ? std::max<size_t>(256, eff_loc_budget / 6) : SIZE_MAX;
            size_t b = 0;
            while (b < total_vd) {
                size_t e = b;
                size_t acc_weight = 0;
                while (e < total_vd) {
                    const auto& vk = vlist[e];
                    size_t w = 8;
                    if (auto it = sdefs.find({vk.name, vk.desc}); it != sdefs.end()) {
                        for (const ParsedClass* dc : it->second) {
                            if (auto cs = csubs.find(dc->name); cs != csubs.end()) w += cs->second.size();
                        }
                    }
                    if (e > b && (acc_weight + w > vd_case_budget || (e - b) >= vd_per_tu)) break;
                    acc_weight += w;
                    ++e;
                    if (w >= vd_case_budget) break; // giant single vdisp gets its own TU
                }
                disp_ranges.push_back({false, 0, 0, b, e});
                b = e;
            }
            if (disp_ranges.empty()) {
                disp_ranges.push_back({false, 0, 0, 0, 0});
            }
        }

        size_t n_disp = disp_ranges.size();
        size_t n_units = unit_specs.size();
        tus.resize(1 + n_disp + n_units);

        parallel_for(tus.size(), [&](size_t idx) {
            LlvmTuEmitter em(target_triple, ctx, opts.no_link);
            if (idx == 0) {
                tus[idx].name = "aot_meta.ll";
                emit_meta(em, false);
            } else if (idx <= n_disp) {
                size_t di = idx - 1;
                tus[idx].name = (n_disp == 1) ? "aot_dispatch.ll" : ("aot_dispatch_" + std::to_string(di) + ".ll");
                if (disp_ranges[di].lam_begin < disp_ranges[di].lam_end) {
                    llvm_emit_indy_lambdas_range(em, ctx, layout_table, disp_ranges[di].lam_begin, disp_ranges[di].lam_end);
                }
                if (disp_ranges[di].annos) {
                    llvm_emit_anno_preamble(em, ctx, layout_table);
                }
                if (disp_ranges[di].vd_begin < disp_ranges[di].vd_end) {
                    llvm_emit_vdisp_range(em, ctx, layout_table, disp_ranges[di].vd_begin, disp_ranges[di].vd_end);
                }
            } else {
                size_t ui = idx - 1 - n_disp;
                tus[idx].name = "aot_unit_" + std::to_string(ui) + ".ll";
                for (const auto& sl : unit_specs[ui]) {
                    for (size_t mi : sl.method_indices) {
                        llvm_emit_method_body(em, ctx, layout_table, *sl.cls, sl.cls->methods[mi]);
                    }
                    if (sl.emit_meta) {
                        llvm_emit_class_metadata(em, ctx, layout_table, *sl.cls);
                    }
                }
            }
            tus[idx].has_jni = em.has_jni();
            tus[idx].content = em.finish();
        }, eff_jobs);
    }
    double ms_gen = t_gen2.elapsed_ms();
    report_passes();

    // Per-TU 128-bit FNV-1a .o disk cache (ZERO shared header invalidation!)
    std::error_code ec;
    fs::path obj_cache_root = fs::path(get_cache_dir()) / "aot-obj-llvm" /
        (opts.target + "_O" + std::to_string(opts.opt_level) + "_gc" + opts.gc_mode);
    const bool is_pic = opts.shared_lib || opts.no_link;
    std::string key_prefix = "llvm|" + backend_key + "|" + clang_bin + "|" + opts.target + "|O" + std::to_string(opts.opt_level) +
                             "|gc=" + opts.gc_mode + (opts.no_link ? "|nolink|" : "|link|") +
                             (is_pic ? "|pic|" : "|nopic|") + ir_target_flag + ir_cc_extra + "|";

    std::vector<size_t> misses;
    size_t cache_hits = 0;
    if (!opts.no_obj_cache) {
        for (size_t i = 0; i < tus.size(); ++i) {
            uint64_t h1 = fnv1a_64(tus[i].content, fnv1a_64(key_prefix, 14695981039346656037ULL));
            uint64_t h2 = fnv1a_64(tus[i].content, fnv1a_64(key_prefix, 0x9e3779b97f4a7c15ULL));
            std::string key = hex64(h1) + hex64(h2);
            fs::path shard_dir = obj_cache_root / key.substr(0, 2);
            fs::path cached_o = shard_dir / (key + ".o");
            tus[i].obj_path = cached_o.string();
            if (fs::is_regular_file(cached_o, ec) && fs::file_size(cached_o, ec) > 0) {
                tus[i].cache_hit = true;
                ++cache_hits;
            } else {
                misses.push_back(i);
            }
        }
    } else {
        misses.resize(tus.size());
        std::iota(misses.begin(), misses.end(), 0);
    }

    // Materialize work_dir only for misses or --keep-ir
    fs::path work_dir;
    bool created_work_dir = false;
    bool keep_ir = opts.keep_ir;
    if (!misses.empty() || keep_ir) {
        uint64_t build_hash = fnv1a_64(opts.output_path + "|" + main_cls + "|" + std::to_string(program.classes.size()) +
                                       "|" + std::to_string(::getpid()));
        work_dir = keep_ir
            ? fs::path(opts.output_path + ".mcj_ir")
            : (fs::path(get_cache_dir()) / ("aot-ir-" + hex64(build_hash)));
        fs::create_directories(work_dir, ec);
        created_work_dir = true;

        for (size_t i = 0; i < tus.size(); ++i) {
            if (keep_ir || !tus[i].cache_hit) {
                std::string p = (work_dir / tus[i].name).string();
                if (!write_file_bytes(p, reinterpret_cast<const uint8_t*>(tus[i].content.data()),
                                      tus[i].content.size())) {
                    err_out = "failed to write " + p;
                    return false;
                }
            }
        }
        if (keep_ir && tus.size() == 1) {
            std::string single_ll = opts.output_path + ".ll";
            write_file_bytes(single_ll, reinterpret_cast<const uint8_t*>(tus[0].content.data()),
                             tus[0].content.size());
        }
    }

    // Parallel compile cache-miss .ll TUs -> .o via `clang -c -x ir` (LPT largest-first!)
    Timer t_cc;
    double straggler_ms = 0.0;
    std::string straggler_name;
    if (!misses.empty()) {
        std::sort(misses.begin(), misses.end(), [&](size_t a, size_t b) {
            return tus[a].content.size() > tus[b].content.size();
        });

        std::atomic<bool> failed{false};
        std::mutex err_mtx;
        std::string first_err;
        pid_t pid = ::getpid();

        parallel_for(misses.size(), [&](size_t k) {
            if (failed.load(std::memory_order_relaxed)) return;
            size_t i = misses[k];
            Timer t_one;
            std::string ll_path = (work_dir / tus[i].name).string();
            std::string out_obj;
            if (opts.no_obj_cache) {
                out_obj = (work_dir / (tus[i].name + ".o")).string();
                tus[i].obj_path = out_obj;
            } else {
                fs::path cached_p(tus[i].obj_path);
                std::error_code dir_ec;
                fs::create_directories(cached_p.parent_path(), dir_ec);
                out_obj = cached_p.string() + ".tmp." + std::to_string(pid) + "_" + std::to_string(i);
                tus[i].tmp_obj_path = out_obj;
            }

            std::string cmd = "\"" + clang_bin + "\" -O" + std::to_string(opts.opt_level) +
                              " -Wno-override-module" + ir_target_flag + ir_cc_extra + " -c -x ir \"" + ll_path + "\" -o \"" + out_obj + "\"";
            std::string log;
            if (!run_shell_cmd(cmd, log)) {
                std::error_code rm_ec;
                if (!tus[i].tmp_obj_path.empty()) fs::remove(tus[i].tmp_obj_path, rm_ec);
                failed.store(true, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(err_mtx);
                if (first_err.empty()) first_err = "LLVM IR compilation failed (" + tus[i].name + "):\n" + log;
                return;
            }
            if (!opts.no_obj_cache) {
                std::error_code ren_ec;
                fs::rename(out_obj, tus[i].obj_path, ren_ec);
                if (!ren_ec) {
                    tus[i].tmp_obj_path.clear();
                } else {
                    tus[i].obj_path = out_obj;
                }
            }
            tus[i].cc_ms = t_one.elapsed_ms();
        }, eff_jobs);

        if (failed.load()) {
            for (const auto& tu : tus) {
                if (!tu.tmp_obj_path.empty()) fs::remove(tu.tmp_obj_path, ec);
            }
            if (created_work_dir && !keep_ir) fs::remove_all(work_dir, ec);
            err_out = first_err;
            return false;
        }
        for (size_t i : misses) {
            if (tus[i].cc_ms > straggler_ms) {
                straggler_ms = tus[i].cc_ms;
                straggler_name = tus[i].name;
            }
        }
    }
    double ms_cc = t_cc.elapsed_ms();

    // mcj_rt_jni.cpp is a separate archive member. Only TUs with JNI calls or
    // explicit --native-lib inputs pull it in; export symbols so mcjc_jni_resolve
    // finds them via RTLD_DEFAULT (ELF) or GetModuleHandleA(nullptr) (Windows .def).
    const bool has_jni = std::any_of(tus.begin(), tus.end(), [](const GeneratedTu& tu) { return tu.has_jni; });
    if (opts.target != "windows-x86_64" && (has_jni || !opts.native_libs.empty())) {
        ld_extra += opts.shared_lib ? " -ldl" : " -ldl -rdynamic";
    }

    fs::path win_def_path;
    bool remove_win_def = false;
    auto cleanup_build_temps = [&]() {
        for (const auto& tu : tus) {
            if (!tu.tmp_obj_path.empty()) fs::remove(tu.tmp_obj_path, ec);
        }
        if (remove_win_def && !win_def_path.empty()) fs::remove(win_def_path, ec);
        if (created_work_dir && !keep_ir) fs::remove_all(work_dir, ec);
    };

    if (opts.no_link) {
        fs::path out_p(opts.output_path);
        fs::path manifest_path, objs_dir;
        if (ends_with(ascii_lower(out_p.filename().string()), ".json")) {
            manifest_path = out_p;
            fs::path parent = out_p.has_parent_path() ? out_p.parent_path() : fs::path(".");
            std::string stem = out_p.stem().string();
            objs_dir = (stem.empty() || stem == "manifest") ? (parent / "objs") : (parent / (stem + "_objs"));
        } else {
            objs_dir = out_p;
            manifest_path = out_p / "manifest.json";
        }
        ec.clear();
        fs::create_directories(objs_dir, ec);
        if (ec) {
            cleanup_build_temps();
            err_out = "failed creating --no-link object directory " + objs_dir.string() + ": " + ec.message();
            return false;
        }
        if (manifest_path.has_parent_path()) {
            ec.clear();
            fs::create_directories(manifest_path.parent_path(), ec);
            if (ec) {
                cleanup_build_temps();
                err_out = "failed creating --no-link manifest directory " +
                          manifest_path.parent_path().string() + ": " + ec.message();
                return false;
            }
        }

        std::vector<std::string> abs_objects;
        abs_objects.reserve(tus.size());
        std::unordered_set<std::string> wanted_names;
        wanted_names.reserve(tus.size());
        for (const auto& tu : tus) {
            std::string obj_name = fs::path(tu.name).replace_extension(".o").string();
            fs::path dst = objs_dir / obj_name;
            if (!copy_or_link_file_atomic(fs::path(tu.obj_path), dst, err_out)) {
                cleanup_build_temps();
                return false;
            }
            wanted_names.insert(obj_name);
            abs_objects.push_back(fs::absolute(dst).lexically_normal().string());
        }
        // Remove stale mcj-emitted aot_*.o objects left over from an earlier TU count.
        ec.clear();
        for (const auto& e : fs::directory_iterator(objs_dir, ec)) {
            if (!e.is_regular_file()) continue;
            std::string fname = e.path().filename().string();
            if (starts_with(fname, "aot_") && ends_with(fname, ".o") && !wanted_names.count(fname)) {
                std::error_code rm_ec;
                fs::remove(e.path(), rm_ec);
            }
        }
        cleanup_build_temps();

        std::vector<std::string> abs_native_libs;
        abs_native_libs.reserve(opts.native_libs.size());
        for (const auto& lib : opts.native_libs) {
            abs_native_libs.push_back(fs::absolute(lib).lexically_normal().string());
        }
        std::vector<std::string> manifest_link_args = opts.link_args;
        if ((has_jni || !opts.native_libs.empty()) &&
            std::find(manifest_link_args.begin(), manifest_link_args.end(), "-rdynamic") == manifest_link_args.end()) {
            manifest_link_args.push_back("-rdynamic");
        }

        auto emit_json_str_array = [](std::ostringstream& os, const std::vector<std::string>& items) {
            if (items.empty()) {
                os << "[]";
                return;
            }
            os << "[\n";
            for (size_t i = 0; i < items.size(); ++i) {
                os << "    " << json_escape(items[i]) << (i + 1 < items.size() ? ",\n" : "\n");
            }
            os << "  ]";
        };

        const std::string main_dot = main_cls.empty() ? "" : slash_to_dot(main_cls);
        const std::string entry_sym = main_cls.empty() ? "" : (opts.no_main ? "mcj_aot_main" : "main");
        const std::string abs_rt_so = fs::absolute(rt_lib_path).lexically_normal().string();
        const std::string gc_str = (gc_mode_val != 0) ? "stw" : "none";

        std::ostringstream mj;
        mj << "{\n"
           << "  \"version\": 1,\n"
           << "  \"target\": " << json_escape(opts.target) << ",\n"
           << "  \"gc\": " << json_escape(gc_str) << ",\n"
           << "  \"main_class\": " << json_escape(main_dot) << ",\n"
           << "  \"entry_symbol\": " << json_escape(entry_sym) << ",\n"
           << "  \"runtime_so\": " << json_escape(abs_rt_so) << ",\n"
           << "  \"objects\": ";
        emit_json_str_array(mj, abs_objects);
        mj << ",\n  \"native_libs\": ";
        emit_json_str_array(mj, abs_native_libs);
        mj << ",\n  \"system_libs\": ";
        emit_json_str_array(mj, no_link_sys_libs);
        mj << ",\n  \"link_args\": ";
        emit_json_str_array(mj, manifest_link_args);
        mj << "\n}\n";

        std::string mj_str = mj.str();
        if (!write_file_bytes_atomic(manifest_path.string(),
                reinterpret_cast<const uint8_t*>(mj_str.data()), mj_str.size())) {
            err_out = "failed to write --no-link manifest: " + manifest_path.string();
            return false;
        }
        if (open_world && !write_file_bytes_atomic(opts.host_manifest,
                reinterpret_cast<const uint8_t*>(abi.manifest.data()), abi.manifest.size())) {
            err_out = "cannot write host manifest: " + opts.host_manifest;
            return false;
        }
        if (opts.stats) {
            std::cerr << "[mcj aot] " << nclasses << " class(es)"
                      << " [" << tus.size() << " LLVM TU" << (tus.size() == 1 ? "" : "s")
                      << ", cache=" << cache_hits << "/" << tus.size()
                      << ", jobs=" << eff_jobs << "]"
                      << " -> " << manifest_path.string() << " (" << opts.target
                      << " no-link, gc=" << gc_str << ")"
                      << " in " << t_total.elapsed_ms() << " ms"
                      << " (verify=" << ms_verify << "ms, ir-gen=" << ms_gen << "ms, rt-so=" << ms_rt
                      << "ms, tu-cc=" << ms_cc << "ms";
            if (!straggler_name.empty()) {
                std::cerr << " [straggler=" << straggler_name << ":" << straggler_ms << "ms]";
            }
            std::cerr << ")\n";
        }
        return true;
    }

    if (opts.target == "windows-x86_64" && !plugin) {
        std::vector<std::string> exports;
        if (!collect_windows_native_exports(opts.native_libs, win_nm_tool, exports, err_out)) {
            cleanup_build_temps();
            return false;
        }
        if (!main_cls.empty() && (opts.shared_lib || opts.no_main)) {
            exports.push_back("mcj_aot_main");
        }
        if (has_jni && (opts.shared_lib || !opts.native_libs.empty())) {
            exports.push_back("mcj_jni_set_library_hooks");
        }
        std::sort(exports.begin(), exports.end());
        exports.erase(std::unique(exports.begin(), exports.end()), exports.end());
        constexpr size_t kMaxPeExports = 65535;
        if (exports.size() > kMaxPeExports) {
            err_out = "PE32+ export table limit exceeded: " + std::to_string(exports.size()) +
                      " exported symbols (max " + std::to_string(kMaxPeExports) + ")";
            cleanup_build_temps();
            return false;
        }
        if (!exports.empty()) {
            std::ostringstream def_ss;
            def_ss << "EXPORTS\n";
            for (const auto& sym : exports) {
                def_ss << "  " << sym << "\n";
            }
            fs::path def_dir = created_work_dir ? work_dir : fs::path(get_cache_dir());
            fs::create_directories(def_dir, ec);
            win_def_path = def_dir / ("aot-exports-" + hex64(fnv1a_64(opts.output_path)) +
                                      "-" + std::to_string(::getpid()) + ".def");
            remove_win_def = !created_work_dir || !keep_ir;
            std::string def_str = def_ss.str();
            if (!write_file_bytes(win_def_path.string(),
                                  reinterpret_cast<const uint8_t*>(def_str.data()), def_str.size())) {
                err_out = "failed to write Windows module-definition file: " + win_def_path.string();
                cleanup_build_temps();
                return false;
            }
            ld_extra += " " + shell_arg(win_def_path.string());
        }
    }

    // Link all .o files + libmcj_rt.a via clang++
    fs::path out_p(opts.output_path);
    if (out_p.has_parent_path()) {
        fs::create_directories(out_p.parent_path(), ec);
    }

    Timer t_link;
    std::ostringstream ld_cmd;
    if (plugin) {
        // Pure IR DSOs have no CRT entry point, C++ constructors or libraries
        // of their own. Avoid starting another Clang driver; resolve imports
        // against the host, but bind same-name definitions within each DSO.
        ld_name = "ld";
        ld_cmd << shell_arg(abi.linker_path) << " -shared -Bsymbolic --eh-frame-hdr -z relro -z now -z noexecstack";
    } else {
        ld_cmd << "\"" << clangxx_bin << "\"" << gcc_dir_flag;
    }
    for (const auto& tu : tus) ld_cmd << " " << shell_arg(tu.obj_path);
    if (plugin) {
        // A local parent DSO is not visible through RTLD_DEFAULT. Explicit
        // absolute DT_NEEDED entries give the child its own dependency scope.
        for (size_t i = 1; i < opts.plugin_hosts.size(); ++i) {
            auto so = fs::absolute(opts.plugin_hosts[i]).replace_extension(".so");
            ld_cmd << " --no-as-needed " << shell_arg(so.string());
        }
    } else {
        // Place static archives (with --whole-archive so unreferenced Java_*/JNI_OnLoad
        // symbols survive) and object files before libmcj_rt.a so they can reference
        // mcj_rt_jni and runtime symbols under single-pass archive linkers.
        for (const auto& lib : opts.native_libs) {
            if (is_shared_native_lib(lib)) continue;
            if (is_static_archive_lib(lib)) {
                ld_cmd << " -Wl,--whole-archive " << shell_arg(lib) << " -Wl,--no-whole-archive";
            } else {
                ld_cmd << " " << shell_arg(lib);
            }
        }
        if (opts.allow_plugins) ld_cmd << " -Wl,--whole-archive";
        ld_cmd << " \"" << rt_lib_path << "\"";
        if (opts.allow_plugins) ld_cmd << " -Wl,--no-whole-archive";
        for (const auto& lib : opts.native_libs) {
            if (!is_shared_native_lib(lib)) continue;
            if (opts.target != "windows-x86_64") {
                ld_cmd << " -Wl,--no-as-needed " << shell_arg(lib) << " -Wl,--as-needed";
            } else {
                ld_cmd << " " << shell_arg(lib);
            }
        }
        ld_cmd << ld_extra;
        for (const auto& arg : opts.link_args) {
            ld_cmd << " " << shell_arg(arg);
        }
    }
    ld_cmd << " -o " << shell_arg(opts.output_path);
    std::string ld_out;
    bool ok = run_shell_cmd(ld_cmd.str(), ld_out);
    double ms_link = t_link.elapsed_ms();

    cleanup_build_temps();
    if (!ok) {
        err_out = opts.opt_flags.thinlto
            ? "ThinLTO linking failed with " + ld_name + "; install ld.lld matching " + clangxx_bin +
              " or disable with --aot-opt=-thinlto:\n" + ld_out
            : "Native backend linking failed:\n" + ld_out;
        return false;
    }

    if (open_world && !write_file_bytes_atomic(opts.host_manifest,
            reinterpret_cast<const uint8_t*>(abi.manifest.data()), abi.manifest.size())) {
        err_out = "cannot write host manifest: " + opts.host_manifest;
        return false;
    }
    if (opts.stats) {
        const char* out_kind = (opts.target == "windows-x86_64")
            ? (opts.shared_lib ? " .dll" : " .exe")
            : (opts.shared_lib ? " .so" : " elf");
        std::cerr << "[mcj aot] " << nclasses << " class(es)";
        if (extra.jmod_classes && !extra.jmod_classes->empty()) {
            std::cerr << " (incl. " << extra.jmod_classes->size() << " from --jdk-home)";
        }
        std::cerr << " [" << tus.size() << " LLVM TU" << (tus.size() == 1 ? "" : "s")
                  << ", cache=" << cache_hits << "/" << tus.size()
                  << ", jobs=" << eff_jobs << "]"
                  << " -> " << opts.output_path << " (" << opts.target
                  << out_kind << ", gc=" << opts.gc_mode << ")"
                  << " in " << t_total.elapsed_ms() << " ms"
                  << " (verify=" << ms_verify << "ms, ir-gen=" << ms_gen << "ms, rt-lib=" << ms_rt << "ms, tu-cc=" << ms_cc << "ms";
        if (!straggler_name.empty()) {
            std::cerr << " [straggler=" << straggler_name << ":" << straggler_ms << "ms]";
        }
        std::cerr << ", link=" << ms_link << "ms [" << ld_name << "])\n";
    }
    return true;
}

bool compile_classes_to_native(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    const AotOptions& opts,
    std::string& err_out) {
    AotProgram prog;
    prog.classes.reserve(class_buffers.size());
    for (const auto& buf : class_buffers) {
        ParsedClass pc;
        if (!parse_class_full(buf.data(), buf.size(), pc)) {
            err_out = "failed to parse .class buffer for AOT compilation";
            return false;
        }
        prog.classes.push_back(std::move(pc));
    }
    prog.main_class = opts.main_class;
    return compile_program_to_native(prog, opts, err_out);
}

} // namespace mcj
