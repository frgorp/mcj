#ifdef MCJ_PLUGIN_HOST
#include "mcj_rt_plugin.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <openssl/evp.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" const char* mcj_host_manifest();
extern "C" const char* mcj_host_compiler();
extern "C" const char* mcj_host_abi();
extern "C" const char* mcj_host_toolchain();
extern "C" const char* mcj_host_clang();
extern "C" const char* mcj_host_ld();
extern "C" int32_t mcj_host_mask();

namespace {
namespace fs = std::filesystem;

// Plugin JARs and the compiler are trusted, just like the host executable.
// Cache entries are executable code; never use a shared writable directory.
fs::path plugin_cache_dir() {
    fs::path dir;
    if (const char* cache = std::getenv("MCJ_PLUGIN_CACHE"); cache && *cache) dir = cache;
    else if (const char* base = std::getenv("MCJ_CACHE_DIR"); base && *base) dir = fs::path(base) / "plugin-cache";
    else if (const char* home = std::getenv("HOME"); home && *home) dir = fs::path(home) / ".cache/mcj/plugin-cache";
    else mcj_throw_unsatisfied_link("No MCJ_PLUGIN_CACHE, MCJ_CACHE_DIR or HOME");
    std::error_code ec;
    fs::create_directories(dir, ec);
    struct stat st {};
    if (ec || ::lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() ||
        (st.st_mode & (S_IWGRP | S_IWOTH))) {
        mcj_throw_unsatisfied_link(("Unsafe or unavailable plugin cache: " + dir.string()).c_str());
    }
    auto absolute = fs::canonical(dir, ec);
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return absolute;
}

class Digest {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx{EVP_MD_CTX_new(), EVP_MD_CTX_free};
public:
    Digest() {
        if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
            mcj_throw_unsatisfied_link("Cannot initialize SHA-256");
    }
    void append(std::string_view bytes) {
        if (EVP_DigestUpdate(ctx.get(), bytes.data(), bytes.size()) != 1) mcj_throw_ioe("Plugin digest failed");
    }
    // Frame all fields, including arbitrary paths and environment strings.
    void field(std::string_view value) {
        append(std::to_string(value.size()));
        append(":");
        append(value);
    }
    std::string finish() {
        unsigned char hash[32];
        if (EVP_DigestFinal_ex(ctx.get(), hash, nullptr) != 1) mcj_throw_ioe("Plugin digest failed");
        static constexpr char hex[] = "0123456789abcdef";
        std::string result;
        result.reserve(64);
        for (auto b : hash) { result += hex[b >> 4]; result += hex[b & 15]; }
        return result;
    }
};

std::string file_digest(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) mcj_throw_fnfe(path.c_str());
    Digest digest;
    char buf[16384];
    while (in.read(buf, sizeof(buf)) || in.gcount()) digest.append({buf, static_cast<size_t>(in.gcount())});
    if (in.bad()) mcj_throw_ioe(path.c_str());
    return digest.finish();
}

void tool_stamp(Digest& digest, const char* path) {
    digest.field(path);
    struct stat st {};
    if (::stat(path, &st) == 0) {
        digest.field(std::to_string(st.st_size));
        digest.field(std::to_string(st.st_mtim.tv_sec));
        digest.field(std::to_string(st.st_mtim.tv_nsec));
    } else digest.field("missing");
}

std::string plugin_key(const std::vector<std::string>& parents, const std::vector<std::string>& jars,
                       const std::string_view* definition, const std::string& opt) {
    static const std::string compiler = file_digest(mcj_host_compiler());
    Digest digest;
    digest.field("mcj-plugin-v2");
    digest.field(mcj_host_abi());
    digest.field(compiler);
    digest.field(mcj_host_toolchain());
    tool_stamp(digest, mcj_host_clang());
    tool_stamp(digest, mcj_host_ld());
    const char* clang = std::getenv("MCJ_CLANG");
    tool_stamp(digest, clang ? clang : "");
    const char* passes = std::getenv("MCJ_AOT_OPTS");
    digest.field(passes ? passes : "");
    digest.field(std::to_string(mcj_host_mask()));
    digest.field(MCJ_GC_MODE ? "stw" : "none");
    digest.field(opt);
    digest.field(std::to_string(parents.size()));
    for (const auto& manifest : parents) {
        // Absolute DT_NEEDED paths are part of the child's link contract.
        digest.field(manifest);
        digest.field(file_digest(manifest));
    }
    digest.field(definition ? "class" : "jars");
    if (definition) digest.field(*definition);
    for (const auto& jar : jars) digest.field(file_digest(jar));
    return digest.finish();
}

struct Files {
    fs::path so, manifest;
    Files(const fs::path& dir, const std::string& key) : so(dir / (key + ".so")), manifest(dir / (key + ".mcjhost")) {}
    bool ready() const {
        std::error_code ec;
        return fs::is_regular_file(so, ec) && fs::is_regular_file(manifest, ec);
    }
};

// mkdtemp creates a private, collision-free staging directory on the same
// filesystem. Publish the manifest first and the DSO last as the commit marker.
// Concurrent builders of a given key publish equivalent, complete pairs.
struct Staging {
    fs::path dir;
    explicit Staging(const fs::path& cache) {
        auto pattern = (cache / ".build-XXXXXX").string();
        if (!::mkdtemp(pattern.data())) mcj_throw_ioe(std::strerror(errno));
        dir = pattern;
    }
    ~Staging() { std::error_code ec; fs::remove_all(dir, ec); }
    void publish(const Files& src, const Files& dst) {
        if (!src.ready()) mcj_throw_ioe("Missing plugin DSO or manifest");
        if (::rename(src.manifest.c_str(), dst.manifest.c_str()) || ::rename(src.so.c_str(), dst.so.c_str()))
            mcj_throw_ioe(std::strerror(errno));
    }
};

void compile_plugin(const std::vector<std::string>& parents, const std::vector<std::string>& jars,
                    const std::string_view* definition, const std::string& opt, const std::string& key,
                    const Files& dst) {
    Staging tmp(dst.so.parent_path());
    Files out(tmp.dir, "plugin");
    std::vector<std::string> args{mcj_host_compiler(), "aot", "--shared", "--all-classes", "--jobs=8",
                                  MCJ_GC_MODE ? "--gc=stw" : "--gc=none", opt, "--plugin-host", mcj_host_manifest()};
    for (const auto& parent : parents) args.insert(args.end(), {"--plugin-host", parent});
    args.insert(args.end(), {"--emit-host-manifest", out.manifest.string(), "-o", out.so.string()});
    if (definition) {
        args.push_back((tmp.dir / "definition.class").string());
        std::ofstream file(args.back(), std::ios::binary);
        file.write(definition->data(), definition->size());
        file.close();
        if (!file) mcj_throw_ioe("Cannot write class definition");
    } else args.insert(args.end(), jars.begin(), jars.end());

    // No shell interpretation of URL-provided paths or filenames.
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    pid_t child;
    int rc = ::posix_spawn(&child, argv[0], nullptr, nullptr, argv.data(), environ);
    if (rc) mcj_throw_unsatisfied_link((args[0] + ": " + std::strerror(rc)).c_str());
    int status;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) mcj_throw_unsatisfied_link(std::strerror(errno));
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        mcj_throw_unsatisfied_link(("Failed to compile plugin: " + args.back()).c_str());
    if (key != plugin_key(parents, jars, definition, opt)) mcj_throw_ioe("Plugin changed during compilation");
    tmp.publish(out, dst);
}

// dlopen reuses a DSO by pathname/inode even with RTLD_LOCAL. A second
// loader for identical input needs a distinct inode (and a stable path for
// children's DT_NEEDED). Copy, don't hardlink, and reuse each ordinal on disk.
Files isolated_copy(const fs::path& cache, const std::string& key, const Files& src, size_t ordinal) {
    Digest digest;
    digest.field(key);
    digest.field(std::to_string(ordinal));
    Files dst(cache, digest.finish());
    if (!dst.ready()) {
        Staging tmp(cache);
        Files copy(tmp.dir, "plugin");
        std::error_code ec;
        if (!fs::copy_file(src.so, copy.so, ec) || !fs::copy_file(src.manifest, copy.manifest, ec))
            mcj_throw_ioe(ec.message().c_str());
        tmp.publish(copy, dst);
    }
    return dst;
}
} // namespace

McjPluginLayer mcj_load_plugin(const std::vector<std::string>& parents, const std::vector<std::string>& jars,
                               const std::string_view* definition, const std::string* expected_name) {
    const char* level = std::getenv("MCJ_PLUGIN_OPT");
    std::string opt = "-O1";
    if (level && level[0] >= '0' && level[0] <= '3' && !level[1]) opt[2] = level[0];
    auto cache = plugin_cache_dir();
    auto key = plugin_key(parents, jars, definition, opt);
    Files files(cache, key);
    if (!files.ready()) compile_plugin(parents, jars, definition, opt, key, files);
    static std::unordered_map<std::string, size_t> instances;
    auto& ordinal = instances[key];
    if (ordinal) files = isolated_copy(cache, key, files, ordinal);
    void* handle = ::dlopen(files.so.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) mcj_throw_unsatisfied_link(::dlerror());
    auto abi = reinterpret_cast<const char* (*)()>(::dlsym(handle, "mcj_plugin_abi"));
    auto reg = reinterpret_cast<void (*)()>(::dlsym(handle, "mcj_plugin_register"));
    auto classes = reinterpret_cast<const McjClassInfo* const* (*)()>(::dlsym(handle, "mcj_plugin_classes"));
    if (!abi || !reg || !classes || std::strcmp(abi(), mcj_host_abi())) {
        ::dlclose(handle);
        mcj_throw_unsatisfied_link(("Incompatible plugin ABI: " + files.so.string()).c_str());
    }
    McjPluginLayer layer{files.manifest.string(), {}};
    for (auto p = classes(); *p; ++p) layer.classes.emplace((*p)->name, *p);
    if (definition && (layer.classes.size() != 1 || (expected_name && !layer.classes.count(*expected_name)))) {
        ::dlclose(handle);
        mcj_throw_no_class_def(expected_name ? expected_name->c_str() : "Invalid class definition");
    }
    // Never dlclose registered DSOs: methods, GC roots and class metadata
    // outlive URLClassLoader.close().
    ++ordinal;
    reg();
    return layer;
}
#endif
