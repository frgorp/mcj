#include "classpath/classpath.h"
#include "classpath/zip_reader.h"
#include "common/util.h"

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <queue>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace fs = std::filesystem;

namespace mcj {

namespace {

constexpr uint32_t CACHE_MAGIC = 0x4D434A32U; // "MCJ2" (includes nanosecond sig & ConstValue::raw_bits)
constexpr uint32_t SUPER_MAGIC = 0x31534A4DU; // "MJS1"
constexpr uint32_t SUPER_VERSION = 1U;
constexpr uint64_t SUPER_FOOTER_BASE = 0x454E4431534A4D01ULL;
constexpr uint64_t SUPER_HEADER_SIZE = 96ULL;
constexpr uint64_t SUPER_FOOTER_SIZE = 8ULL;
constexpr uint64_t SUPER_CLASS_SLOT_SIZE = 16ULL;
constexpr uint64_t SUPER_PKG_SLOT_SIZE = 24ULL;
constexpr uint64_t SUPER_MAX_FILE_SIZE = 1ULL << 34; // 16 GiB sanity limit

inline uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t read_u64_le(const uint8_t* p) {
    uint64_t lo = read_u32_le(p);
    uint64_t hi = read_u32_le(p + 4);
    return lo | (hi << 32);
}

inline void write_u32_le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}

inline void write_u64_le(uint8_t* p, uint64_t v) {
    write_u32_le(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    write_u32_le(p + 4, static_cast<uint32_t>(v >> 32));
}

inline void put_u16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFU));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
}

inline void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFU));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
}

inline void put_u64(std::vector<uint8_t>& b, uint64_t v) {
    put_u32(b, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    put_u32(b, static_cast<uint32_t>(v >> 32));
}

inline bool put_str(std::vector<uint8_t>& b, std::string_view s) {
    if (s.size() > 0xFFFFU) return false;
    put_u16(b, static_cast<uint16_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
    return true;
}

struct BufRead {
    const uint8_t* p = nullptr;
    size_t len = 0;
    size_t pos = 0;
    bool ok = true;

    uint8_t u8() {
        if (!ok || pos > len || len - pos < 1) { ok = false; return 0; }
        return p[pos++];
    }
    uint16_t u16() {
        if (!ok || pos > len || len - pos < 2) { ok = false; return 0; }
        uint16_t v = read_u16_le(p + pos);
        pos += 2;
        return v;
    }
    uint32_t u32() {
        if (!ok || pos > len || len - pos < 4) { ok = false; return 0; }
        uint32_t v = read_u32_le(p + pos);
        pos += 4;
        return v;
    }
    uint64_t u64() {
        if (!ok || pos > len || len - pos < 8) { ok = false; return 0; }
        uint64_t v = read_u64_le(p + pos);
        pos += 8;
        return v;
    }
    std::string str() {
        uint16_t n = u16();
        if (!ok || pos > len || len - pos < n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + pos), n);
        pos += n;
        return s;
    }
};

bool write_class_record(std::vector<uint8_t>& b, const ClassSummary& c) {
    if (c.interfaces.size() > 0xFFFFU || c.fields.size() > 0xFFFFU ||
        c.methods.size() > 0xFFFFU || c.inner_classes.size() > 0xFFFFU) {
        return false;
    }
    put_u16(b, c.access_flags);
    if (!put_str(b, c.name)) return false;
    if (!put_str(b, c.super_name)) return false;
    put_u16(b, static_cast<uint16_t>(c.interfaces.size()));
    for (const auto& iface : c.interfaces) {
        if (!put_str(b, iface)) return false;
    }
    put_u16(b, static_cast<uint16_t>(c.fields.size()));
    for (const auto& f : c.fields) {
        put_u16(b, f.access_flags);
        if (!put_str(b, f.name)) return false;
        if (!put_str(b, f.descriptor)) return false;
        b.push_back(static_cast<uint8_t>(f.const_value.kind));
        if (f.const_value.kind == ConstValue::INT || f.const_value.kind == ConstValue::LONG) {
            put_u64(b, static_cast<uint64_t>(f.const_value.i));
        } else if (f.const_value.kind == ConstValue::FLOAT) {
            uint32_t bits = static_cast<uint32_t>(f.const_value.raw_bits);
            if (bits == 0 && f.const_value.d != 0.0) {
                float fv = static_cast<float>(f.const_value.d);
                std::memcpy(&bits, &fv, 4);
            }
            put_u32(b, bits);
        } else if (f.const_value.kind == ConstValue::DOUBLE) {
            uint64_t bits = f.const_value.raw_bits;
            if (bits == 0 && f.const_value.d != 0.0) {
                std::memcpy(&bits, &f.const_value.d, 8);
            }
            put_u64(b, bits);
        } else if (f.const_value.kind == ConstValue::STRING) {
            if (!put_str(b, f.const_value.s)) return false;
        }
    }
    put_u16(b, static_cast<uint16_t>(c.methods.size()));
    for (const auto& m : c.methods) {
        put_u16(b, m.access_flags);
        if (!put_str(b, m.name)) return false;
        if (!put_str(b, m.descriptor)) return false;
    }
    put_u16(b, static_cast<uint16_t>(c.inner_classes.size()));
    for (const auto& in : c.inner_classes) {
        if (!put_str(b, in)) return false;
    }
    return true;
}

bool read_class_record(BufRead& r, ClassSummary& c) {
    c.access_flags = r.u16();
    c.name = r.str();
    c.super_name = r.str();
    uint16_t ni = r.u16();
    if (!r.ok) return false;
    c.interfaces.resize(ni);
    for (uint16_t j = 0; j < ni; ++j) {
        c.interfaces[j] = r.str();
        if (!r.ok) return false;
    }
    uint16_t nf = r.u16();
    if (!r.ok) return false;
    c.fields.resize(nf);
    for (uint16_t j = 0; j < nf; ++j) {
        auto& f = c.fields[j];
        f.access_flags = r.u16();
        f.name = r.str();
        f.descriptor = r.str();
        uint8_t kind = r.u8();
        if (!r.ok || kind > static_cast<uint8_t>(ConstValue::STRING)) {
            r.ok = false;
            return false;
        }
        f.const_value.kind = static_cast<ConstValue::Kind>(kind);
        if (f.const_value.kind == ConstValue::INT || f.const_value.kind == ConstValue::LONG) {
            f.const_value.i = static_cast<int64_t>(r.u64());
        } else if (f.const_value.kind == ConstValue::FLOAT) {
            uint32_t bits = r.u32();
            float fv = 0.0f;
            std::memcpy(&fv, &bits, 4);
            f.const_value.d = fv;
            f.const_value.raw_bits = bits;
        } else if (f.const_value.kind == ConstValue::DOUBLE) {
            uint64_t bits = r.u64();
            std::memcpy(&f.const_value.d, &bits, 8);
            f.const_value.raw_bits = bits;
        } else if (f.const_value.kind == ConstValue::STRING) {
            f.const_value.s = r.str();
        }
        if (!r.ok) return false;
    }
    uint16_t nm = r.u16();
    if (!r.ok) return false;
    c.methods.resize(nm);
    for (uint16_t j = 0; j < nm; ++j) {
        c.methods[j].access_flags = r.u16();
        c.methods[j].name = r.str();
        c.methods[j].descriptor = r.str();
        if (!r.ok) return false;
    }
    uint16_t nin = r.u16();
    if (!r.ok) return false;
    c.inner_classes.resize(nin);
    for (uint16_t j = 0; j < nin; ++j) {
        c.inner_classes[j] = r.str();
        if (!r.ok) return false;
    }
    return r.ok;
}

inline uint64_t super_str_hash(std::string_view sv) {
    uint64_t h = fnv1a_64(sv);
    return h == 0 ? 1ULL : h;
}

inline uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline uint64_t mix_alt64(uint64_t h, uint64_t v) {
    h ^= splitmix64(v);
    h = (h << 27) | (h >> 37);
    h = h * 0x94d049bb133111ebULL + 0x52dce729ULL;
    return h;
}

inline uint64_t mix_alt64_bytes(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t i = 0;
    while (i + 8 <= len) {
        uint64_t w = read_u64_le(p + i);
        h = mix_alt64(h, w);
        i += 8;
    }
    if (i < len) {
        uint64_t tail = 0;
        for (size_t k = 0; i + k < len; ++k) {
            tail |= static_cast<uint64_t>(p[i + k]) << (k * 8);
        }
        h = mix_alt64(h, tail ^ (static_cast<uint64_t>(len - i) << 56));
    }
    return h;
}

enum class EntryKind : uint8_t {
    MISSING = 0,
    DIR = 1,
    JAR_OR_JMOD = 2,
    AAR = 3,
};

struct StatEntry {
    std::string norm_path;
    EntryKind kind = EntryKind::MISSING;
    uint64_t dev = 0;
    uint64_t ino = 0;
    uint64_t size = 0;
    int64_t mtime_sec = 0;
    int64_t mtime_nsec = 0;
    uint64_t per_jar_sig = 0;
};

void stat_one_entry(StatEntry& e) {
    struct stat st{};
    if (::stat(e.norm_path.c_str(), &st) != 0) {
        e.kind = EntryKind::MISSING;
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        e.kind = EntryKind::DIR;
        return;
    }
    if (!S_ISREG(st.st_mode)) {
        e.kind = EntryKind::MISSING;
        return;
    }
    if (ends_with(e.norm_path, ".aar")) {
        e.kind = EntryKind::AAR;
    } else if (ends_with(e.norm_path, ".jar") || ends_with(e.norm_path, ".JAR") ||
               ends_with(e.norm_path, ".zip") || ends_with(e.norm_path, ".jmod")) {
        e.kind = EntryKind::JAR_OR_JMOD;
    } else {
        e.kind = EntryKind::MISSING;
        return;
    }
    e.dev = static_cast<uint64_t>(st.st_dev);
    e.ino = static_cast<uint64_t>(st.st_ino);
    e.size = static_cast<uint64_t>(st.st_size);
#ifdef __APPLE__
    e.mtime_sec = static_cast<int64_t>(st.st_mtimespec.tv_sec);
    e.mtime_nsec = static_cast<int64_t>(st.st_mtimespec.tv_nsec);
#else
    e.mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
    e.mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
#endif
    uint64_t h = fnv1a_64("MCJ2");
    h = fnv1a_64(e.norm_path, h);
    h = fnv1a_64(&e.dev, sizeof(e.dev), h);
    h = fnv1a_64(&e.ino, sizeof(e.ino), h);
    h = fnv1a_64(&e.size, sizeof(e.size), h);
    h = fnv1a_64(&e.mtime_sec, sizeof(e.mtime_sec), h);
    h = fnv1a_64(&e.mtime_nsec, sizeof(e.mtime_nsec), h);
    e.per_jar_sig = (h == 0) ? 1ULL : h;
}

std::string normalize_entry_path(const std::string& raw, const fs::path& base_cwd) {
    if (!raw.empty() && raw[0] == '/' && raw.find("//") == std::string::npos &&
        raw.find("/.") == std::string::npos && (raw.size() == 1 || raw.back() != '/')) {
        return raw;
    }
    fs::path p(raw);
    if (p.is_relative()) p = base_cwd / p;
    return p.lexically_normal().string();
}

void expand_raw_cp_list(const std::vector<std::string>& raw_cp_strings,
                        const fs::path& base_cwd,
                        std::vector<std::string>& out_paths) {
    std::error_code ec;
    for (const auto& cp_str : raw_cp_strings) {
        for (const auto& part : split_string(cp_str, ':')) {
            std::string p = trim(part);
            if (p.empty()) continue;
            if (p == "*" || ends_with(p, "/*")) {
                fs::path dir = (p == "*") ? base_cwd
                                          : fs::path(p.substr(0, p.size() - 2));
                if (dir.is_relative()) dir = base_cwd / dir;
                if (fs::is_directory(dir, ec)) {
                    std::vector<std::string> jars;
                    for (const auto& de : fs::directory_iterator(dir, ec)) {
                        if (!de.is_regular_file(ec)) continue;
                        std::string s = de.path().lexically_normal().string();
                        if (ends_with(s, ".jar") || ends_with(s, ".JAR")) {
                            jars.push_back(std::move(s));
                        }
                    }
                    std::sort(jars.begin(), jars.end());
                    for (auto& j : jars) out_paths.push_back(std::move(j));
                    continue;
                }
            }
            out_paths.push_back(normalize_entry_path(p, base_cwd));
        }
    }
}

void compute_super_key(const std::vector<StatEntry>& archives, uint64_t& key_hi, uint64_t& key_lo) {
    uint64_t h1 = fnv1a_64("MJS1-KEY-v1");
    uint64_t h2 = 0x243f6a8885a308d3ULL;
    uint64_t cnt = static_cast<uint64_t>(archives.size());
    h1 = fnv1a_64(&cnt, sizeof(cnt), h1);
    h2 = mix_alt64(h2, cnt ^ 0x13198a2e03707344ULL);

    for (size_t i = 0; i < archives.size(); ++i) {
        const auto& e = archives[i];
        uint64_t idx = static_cast<uint64_t>(i);
        uint64_t plen = static_cast<uint64_t>(e.norm_path.size());

        h1 = fnv1a_64(&idx, sizeof(idx), h1);
        h1 = fnv1a_64(&plen, sizeof(plen), h1);
        h1 = fnv1a_64(e.norm_path, h1);
        h1 = fnv1a_64(&e.dev, sizeof(e.dev), h1);
        h1 = fnv1a_64(&e.ino, sizeof(e.ino), h1);
        h1 = fnv1a_64(&e.size, sizeof(e.size), h1);
        h1 = fnv1a_64(&e.mtime_sec, sizeof(e.mtime_sec), h1);
        h1 = fnv1a_64(&e.mtime_nsec, sizeof(e.mtime_nsec), h1);

        h2 = mix_alt64(h2, idx);
        h2 = mix_alt64(h2, plen);
        h2 = mix_alt64_bytes(h2, e.norm_path.data(), e.norm_path.size());
        h2 = mix_alt64(h2, e.dev);
        h2 = mix_alt64(h2, e.ino);
        h2 = mix_alt64(h2, e.size);
        h2 = mix_alt64(h2, static_cast<uint64_t>(e.mtime_sec));
        h2 = mix_alt64(h2, static_cast<uint64_t>(e.mtime_nsec));
    }

    key_hi = splitmix64(h1 ^ (h2 >> 17));
    key_lo = splitmix64(h2 ^ (h1 << 13));
}

bool try_load_per_jar_cache(const std::string& cache_file, uint64_t sig, std::vector<ClassSummary>& out) {
    std::vector<uint8_t> buf;
    if (!read_file_bytes(cache_file, buf)) return false;
    BufRead r{buf.data(), buf.size(), 0, true};
    if (r.u32() != CACHE_MAGIC) return false;
    if (r.u64() != sig) return false;
    uint32_t nclasses = r.u32();
    if (!r.ok) return false;
    // Sanity bound: every class record is at least 14 bytes
    if (static_cast<uint64_t>(nclasses) * 14ULL > buf.size() - r.pos) return false;
    out.resize(nclasses);
    for (uint32_t i = 0; i < nclasses; ++i) {
        if (!read_class_record(r, out[i])) return false;
    }
    return r.ok && r.pos == buf.size();
}

void save_per_jar_cache(const std::string& cache_file, uint64_t sig, const std::vector<ClassSummary>& list) {
    std::vector<uint8_t> b;
    b.reserve(list.size() * 224 + 16);
    put_u32(b, CACHE_MAGIC);
    put_u64(b, sig);
    put_u32(b, static_cast<uint32_t>(list.size()));
    for (const auto& c : list) {
        if (!write_class_record(b, c)) return;
    }
    write_file_bytes_atomic(cache_file, b);
}

bool load_jar_or_jmod_vec(const StatEntry& e,
                          bool no_cache,
                          const std::string& cache_dir,
                          bool allow_inner_parallel,
                          std::vector<ClassSummary>& out) {
    std::string cache_file;
    if (!no_cache && e.per_jar_sig != 0 && !cache_dir.empty()) {
        cache_file = cache_dir + "/idx-" + hex64(e.per_jar_sig) + ".mcjidx";
        if (try_load_per_jar_cache(cache_file, e.per_jar_sig, out)) {
            return true;
        }
        out.clear();
    }

    ZipArchive zip;
    if (!zip.open_file(e.norm_path)) return false;

    std::vector<const ZipEntry*> class_entries;
    class_entries.reserve(zip.entries().size());
    for (const auto& ze : zip.entries()) {
        if (ends_with(ze.name, ".class") && !ends_with(ze.name, "module-info.class") &&
            !ends_with(ze.name, "package-info.class")) {
            class_entries.push_back(&ze);
        }
    }

    std::vector<ClassSummary> list(class_entries.size());
    auto parse_one = [&](size_t i) {
        std::vector<uint8_t> raw;
        if (zip.extract_entry(*class_entries[i], raw)) {
            ClassSummary cs;
            if (parse_class_summary(raw.data(), raw.size(), cs)) {
                list[i] = std::move(cs);
            }
        }
    };
    if (allow_inner_parallel && class_entries.size() > 32) {
        parallel_for(class_entries.size(), parse_one);
    } else {
        for (size_t i = 0; i < class_entries.size(); ++i) parse_one(i);
    }

    out.clear();
    out.reserve(list.size());
    for (auto& c : list) {
        if (!c.name.empty()) out.push_back(std::move(c));
    }

    if (!no_cache && e.per_jar_sig != 0 && !cache_file.empty() && !out.empty()) {
        save_per_jar_cache(cache_file, e.per_jar_sig, out);
    }
    return true;
}

bool load_aar_vec(const StatEntry& e,
                  bool no_cache,
                  const std::string& cache_dir,
                  bool allow_inner_parallel,
                  std::vector<ClassSummary>& out) {
    std::string cache_file;
    if (!no_cache && e.per_jar_sig != 0 && !cache_dir.empty()) {
        cache_file = cache_dir + "/idx-" + hex64(e.per_jar_sig) + ".mcjidx";
        if (try_load_per_jar_cache(cache_file, e.per_jar_sig, out)) {
            return true;
        }
        out.clear();
    }

    ZipArchive aar;
    if (!aar.open_file(e.norm_path)) return false;

    out.clear();
    for (const auto& ae : aar.entries()) {
        if (ae.name == "classes.jar" || (starts_with(ae.name, "libs/") && ends_with(ae.name, ".jar"))) {
            std::vector<uint8_t> jar_bytes;
            if (!aar.extract_entry(ae, jar_bytes)) continue;
            ZipArchive jar;
            if (!jar.open_memory(std::move(jar_bytes))) continue;
            std::vector<const ZipEntry*> ce;
            for (const auto& je : jar.entries()) {
                if (ends_with(je.name, ".class") && !ends_with(je.name, "module-info.class")) {
                    ce.push_back(&je);
                }
            }
            std::vector<ClassSummary> part(ce.size());
            auto parse_one = [&](size_t i) {
                std::vector<uint8_t> raw;
                if (jar.extract_entry(*ce[i], raw)) {
                    ClassSummary cs;
                    if (parse_class_summary(raw.data(), raw.size(), cs)) part[i] = std::move(cs);
                }
            };
            if (allow_inner_parallel && ce.size() > 32) {
                parallel_for(ce.size(), parse_one);
            } else {
                for (size_t i = 0; i < ce.size(); ++i) parse_one(i);
            }
            for (auto& c : part) {
                if (!c.name.empty()) out.push_back(std::move(c));
            }
        }
    }

    if (!no_cache && e.per_jar_sig != 0 && !cache_file.empty() && !out.empty()) {
        save_per_jar_cache(cache_file, e.per_jar_sig, out);
    }
    return true;
}

uint64_t next_pow2_min16(uint64_t n) {
    uint64_t cap = 16ULL;
    while (cap <= n) {
        if (cap > (1ULL << 62)) break;
        cap <<= 1;
    }
    return cap;
}

bool build_super_index_blob(const std::vector<std::vector<ClassSummary>>& per_archive,
                            uint64_t key_hi,
                            uint64_t key_lo,
                            std::vector<uint8_t>& blob) {
    size_t rough_total = 0;
    for (const auto& v : per_archive) rough_total += v.size();

    std::unordered_set<std::string_view> seen;
    seen.reserve(rough_total);
    std::vector<const ClassSummary*> merged;
    merged.reserve(rough_total);
    std::unordered_map<std::string_view, std::vector<uint32_t>> pkg_to_indices;
    std::vector<std::string_view> pkg_order;

    for (const auto& v : per_archive) {
        for (const auto& c : v) {
            if (c.name.empty()) continue;
            if (!seen.insert(std::string_view(c.name)).second) continue;
            uint32_t idx = static_cast<uint32_t>(merged.size());
            merged.push_back(&c);
            std::string_view sv(c.name);
            auto slash = sv.rfind('/');
            std::string_view pkg = (slash == std::string_view::npos) ? std::string_view{} : sv.substr(0, slash);
            auto [pit, inserted] = pkg_to_indices.emplace(pkg, std::vector<uint32_t>{});
            if (inserted) pkg_order.push_back(pkg);
            pit->second.push_back(idx);
        }
    }

    uint64_t class_count = static_cast<uint64_t>(merged.size());
    uint64_t pkg_count = static_cast<uint64_t>(pkg_order.size());
    // Maintain <= 50% load factor and strict cap > count
    uint64_t class_ht_cap = next_pow2_min16(class_count * 2ULL);
    uint64_t pkg_ht_cap = next_pow2_min16(pkg_count * 2ULL);

    uint64_t class_ht_off = SUPER_HEADER_SIZE;
    uint64_t pkg_ht_off = class_ht_off + class_ht_cap * SUPER_CLASS_SLOT_SIZE;
    uint64_t class_data_off = pkg_ht_off + pkg_ht_cap * SUPER_PKG_SLOT_SIZE;

    blob.clear();
    blob.reserve(static_cast<size_t>(class_data_off + class_count * 192ULL + pkg_count * 32ULL + 64ULL));
    blob.resize(static_cast<size_t>(class_data_off), 0);

    // Emit ClassRecords in first-wins order and populate ClassHashTable
    std::vector<uint64_t> class_offsets(merged.size(), 0);
    for (size_t i = 0; i < merged.size(); ++i) {
        uint64_t rec_off = static_cast<uint64_t>(blob.size());
        if (!write_class_record(blob, *merged[i])) return false;
        class_offsets[i] = rec_off;
    }

    uint64_t pkg_data_off = static_cast<uint64_t>(blob.size());

    // Emit PkgRecords and record their offsets
    std::vector<uint64_t> pkg_offsets(pkg_order.size(), 0);
    std::vector<uint32_t> pkg_counts(pkg_order.size(), 0);
    for (size_t i = 0; i < pkg_order.size(); ++i) {
        std::string_view pkg = pkg_order[i];
        const auto& indices = pkg_to_indices[pkg];
        pkg_offsets[i] = static_cast<uint64_t>(blob.size());
        pkg_counts[i] = static_cast<uint32_t>(indices.size());
        if (!put_str(blob, pkg)) return false;
        put_u32(blob, pkg_counts[i]);
        for (uint32_t cidx : indices) {
            put_u64(blob, class_offsets[cidx]);
        }
    }

    // Trailing 8-byte footer sentinel
    put_u64(blob, SUPER_FOOTER_BASE ^ key_hi ^ key_lo);
    uint64_t file_size = static_cast<uint64_t>(blob.size());

    // Populate ClassHashTable slots (after blob growth is complete so base pointer is stable)
    uint8_t* base = blob.data();
    uint64_t class_mask = class_ht_cap - 1ULL;
    for (size_t i = 0; i < merged.size(); ++i) {
        uint64_t h = super_str_hash(merged[i]->name);
        uint64_t slot = h & class_mask;
        while (true) {
            uint8_t* sp = base + class_ht_off + slot * SUPER_CLASS_SLOT_SIZE;
            if (read_u64_le(sp + 8) == 0ULL) {
                write_u64_le(sp, h);
                write_u64_le(sp + 8, class_offsets[i]);
                break;
            }
            slot = (slot + 1ULL) & class_mask;
        }
    }

    // Populate PkgHashTable slots
    uint64_t pkg_mask = pkg_ht_cap - 1ULL;
    for (size_t i = 0; i < pkg_order.size(); ++i) {
        uint64_t h = super_str_hash(pkg_order[i]);
        uint64_t slot = h & pkg_mask;
        while (true) {
            uint8_t* sp = base + pkg_ht_off + slot * SUPER_PKG_SLOT_SIZE;
            if (read_u64_le(sp + 8) == 0ULL) {
                write_u64_le(sp, h);
                write_u64_le(sp + 8, pkg_offsets[i]);
                write_u32_le(sp + 16, pkg_counts[i]);
                write_u32_le(sp + 20, 0U);
                break;
            }
            slot = (slot + 1ULL) & pkg_mask;
        }
    }

    // Write 96-byte header
    write_u32_le(base + 0, SUPER_MAGIC);
    write_u32_le(base + 4, SUPER_VERSION);
    write_u64_le(base + 8, key_hi);
    write_u64_le(base + 16, key_lo);
    write_u64_le(base + 24, class_count);
    write_u64_le(base + 32, class_ht_cap);
    write_u64_le(base + 40, pkg_count);
    write_u64_le(base + 48, pkg_ht_cap);
    write_u64_le(base + 56, class_ht_off);
    write_u64_le(base + 64, pkg_ht_off);
    write_u64_le(base + 72, class_data_off);
    write_u64_le(base + 80, pkg_data_off);
    write_u64_le(base + 88, file_size);
    return true;
}

bool is_android_like_archive(const std::string& norm_path) {
    auto slash = norm_path.rfind('/');
    std::string_view fname = (slash == std::string::npos)
                                 ? std::string_view(norm_path)
                                 : std::string_view(norm_path).substr(slash + 1);
    return fname == "android.jar" || starts_with(fname, "android-all");
}

bool layer_has_jdk_class(const std::unordered_map<std::string, ClassSummary>& classes) {
    for (const auto& kv : classes) {
        std::string_view n(kv.first);
        if (starts_with(n, "java/") || starts_with(n, "javax/") ||
            starts_with(n, "sun/") || starts_with(n, "jdk/") ||
            starts_with(n, "org/xml/") || starts_with(n, "org/w3c/")) {
            return true;
        }
    }
    return false;
}

} // namespace

Classpath::~Classpath() {
    unmap_super_index();
}

Classpath::Classpath(Classpath&& other) noexcept
    : source_(std::move(other.source_)),
      pre_dirs_(std::move(other.pre_dirs_)),
      archives_(std::move(other.archives_)),
      post_dirs_(std::move(other.post_dirs_)),
      tail_(std::move(other.tail_)),
      super_(std::move(other.super_)),
      decoded_(std::move(other.decoded_)),
      pkg_decoded_(std::move(other.pkg_decoded_)),
      has_loaded_key_(other.has_loaded_key_),
      loaded_key_hi_(other.loaded_key_hi_),
      loaded_key_lo_(other.loaded_key_lo_),
      loaded_using_super_(other.loaded_using_super_),
      loaded_super_hit_(other.loaded_super_hit_),
      loaded_worker_reused_(other.loaded_worker_reused_),
      loaded_interleaved_(other.loaded_interleaved_),
      loaded_no_cache_(other.loaded_no_cache_),
      loaded_has_tail_(other.loaded_has_tail_),
      loaded_append_jdk_(other.loaded_append_jdk_),
      loaded_cache_dir_(std::move(other.loaded_cache_dir_)),
      cached_default_jmod_(std::move(other.cached_default_jmod_)),
      default_jmod_probed_(other.default_jmod_probed_) {
    other.super_.data = nullptr;
    other.super_.size = 0;
    other.has_loaded_key_ = false;
}

Classpath& Classpath::operator=(Classpath&& other) noexcept {
    if (this == &other) return *this;
    unmap_super_index();
    source_ = std::move(other.source_);
    pre_dirs_ = std::move(other.pre_dirs_);
    archives_ = std::move(other.archives_);
    post_dirs_ = std::move(other.post_dirs_);
    tail_ = std::move(other.tail_);
    super_ = std::move(other.super_);
    decoded_ = std::move(other.decoded_);
    pkg_decoded_ = std::move(other.pkg_decoded_);
    has_loaded_key_ = other.has_loaded_key_;
    loaded_key_hi_ = other.loaded_key_hi_;
    loaded_key_lo_ = other.loaded_key_lo_;
    loaded_using_super_ = other.loaded_using_super_;
    loaded_super_hit_ = other.loaded_super_hit_;
    loaded_worker_reused_ = other.loaded_worker_reused_;
    loaded_interleaved_ = other.loaded_interleaved_;
    loaded_no_cache_ = other.loaded_no_cache_;
    loaded_has_tail_ = other.loaded_has_tail_;
    loaded_append_jdk_ = other.loaded_append_jdk_;
    loaded_cache_dir_ = std::move(other.loaded_cache_dir_);
    cached_default_jmod_ = std::move(other.cached_default_jmod_);
    default_jmod_probed_ = other.default_jmod_probed_;
    other.super_.data = nullptr;
    other.super_.size = 0;
    other.has_loaded_key_ = false;
    return *this;
}

void Classpath::unmap_super_index() {
    if (super_.data != nullptr && super_.size > 0) {
        ::munmap(const_cast<uint8_t*>(super_.data), super_.size);
    }
    super_ = SuperIndexMapping{};
    decoded_.clear();
    pkg_decoded_.clear();
}

void Classpath::clear_all_state() {
    unmap_super_index();
    source_.clear();
    pre_dirs_.clear();
    archives_.clear();
    post_dirs_.clear();
    tail_.clear();
    has_loaded_key_ = false;
    loaded_key_hi_ = 0;
    loaded_key_lo_ = 0;
    loaded_using_super_ = false;
    loaded_super_hit_ = false;
    loaded_worker_reused_ = false;
    loaded_interleaved_ = false;
    loaded_no_cache_ = false;
    loaded_has_tail_ = false;
    loaded_append_jdk_ = false;
    loaded_cache_dir_.clear();
}

void Classpath::clear_source_classes() {
    source_.clear();
}

bool Classpath::try_open_super_index(const std::string& path, uint64_t expected_hi, uint64_t expected_lo) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    if (st.st_size < static_cast<off_t>(SUPER_HEADER_SIZE + SUPER_FOOTER_SIZE) ||
        static_cast<uint64_t>(st.st_size) > SUPER_MAX_FILE_SIZE) {
        ::close(fd);
        return false;
    }
    size_t sz = static_cast<size_t>(st.st_size);
    void* mapped = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (mapped == MAP_FAILED) return false;

    const uint8_t* base = static_cast<const uint8_t*>(mapped);
    uint32_t magic = read_u32_le(base + 0);
    uint32_t version = read_u32_le(base + 4);
    uint64_t key_hi = read_u64_le(base + 8);
    uint64_t key_lo = read_u64_le(base + 16);
    uint64_t class_count = read_u64_le(base + 24);
    uint64_t class_ht_cap = read_u64_le(base + 32);
    uint64_t pkg_count = read_u64_le(base + 40);
    uint64_t pkg_ht_cap = read_u64_le(base + 48);
    uint64_t class_ht_off = read_u64_le(base + 56);
    uint64_t pkg_ht_off = read_u64_le(base + 64);
    uint64_t class_data_off = read_u64_le(base + 72);
    uint64_t pkg_data_off = read_u64_le(base + 80);
    uint64_t file_size = read_u64_le(base + 88);

    auto fail = [&]() -> bool {
        ::munmap(mapped, sz);
        return false;
    };

    if (magic != SUPER_MAGIC || version != SUPER_VERSION) return fail();
    if (key_hi != expected_hi || key_lo != expected_lo) return fail();
    if (file_size != static_cast<uint64_t>(sz)) return fail();
    if (class_ht_cap < 16ULL || (class_ht_cap & (class_ht_cap - 1ULL)) != 0ULL || class_ht_cap <= class_count) {
        return fail();
    }
    if (pkg_ht_cap < 16ULL || (pkg_ht_cap & (pkg_ht_cap - 1ULL)) != 0ULL || pkg_ht_cap <= pkg_count) {
        return fail();
    }
    if (class_ht_off != SUPER_HEADER_SIZE) return fail();
    uint64_t body_end = file_size - SUPER_FOOTER_SIZE;
    if (class_ht_off > body_end) return fail();
    if (class_ht_cap > (body_end - class_ht_off) / SUPER_CLASS_SLOT_SIZE) return fail();
    if (pkg_ht_off != class_ht_off + class_ht_cap * SUPER_CLASS_SLOT_SIZE) return fail();
    if (pkg_ht_off > body_end) return fail();
    if (pkg_ht_cap > (body_end - pkg_ht_off) / SUPER_PKG_SLOT_SIZE) return fail();
    if (class_data_off != pkg_ht_off + pkg_ht_cap * SUPER_PKG_SLOT_SIZE) return fail();
    if (class_data_off > pkg_data_off || pkg_data_off > body_end) return fail();

    uint64_t expected_footer = SUPER_FOOTER_BASE ^ key_hi ^ key_lo;
    if (read_u64_le(base + body_end) != expected_footer) return fail();

    unmap_super_index();
    super_.data = base;
    super_.size = sz;
    super_.key_hi = key_hi;
    super_.key_lo = key_lo;
    super_.class_count = class_count;
    super_.class_ht_cap = class_ht_cap;
    super_.pkg_count = pkg_count;
    super_.pkg_ht_cap = pkg_ht_cap;
    super_.class_ht_off = class_ht_off;
    super_.pkg_ht_off = pkg_ht_off;
    super_.class_data_off = class_data_off;
    super_.pkg_data_off = pkg_data_off;
    super_.path = path;
    return true;
}

uint64_t Classpath::super_find_record_off(const std::string& internal_name) const {
    if (!super_.valid() || super_.class_count == 0) return 0;
    uint64_t target_hash = super_str_hash(internal_name);
    uint64_t mask = super_.class_ht_cap - 1ULL;
    uint64_t slot = target_hash & mask;
    const uint8_t* base = super_.data;
    const uint64_t data_begin = super_.class_data_off;
    const uint64_t data_end = super_.pkg_data_off;

    for (uint64_t probe = 0; probe < super_.class_ht_cap; ++probe) {
        const uint8_t* sp = base + super_.class_ht_off + slot * SUPER_CLASS_SLOT_SIZE;
        uint64_t rec_off = read_u64_le(sp + 8);
        if (rec_off == 0ULL) return 0ULL;
        if (read_u64_le(sp) == target_hash) {
            if (rec_off >= data_begin && rec_off <= data_end && data_end - rec_off >= 4ULL) {
                uint16_t name_len = read_u16_le(base + rec_off + 2ULL);
                if (name_len == internal_name.size() &&
                    data_end - rec_off - 4ULL >= name_len &&
                    std::memcmp(base + rec_off + 4ULL, internal_name.data(), name_len) == 0) {
                    return rec_off;
                }
            }
        }
        slot = (slot + 1ULL) & mask;
    }
    return 0ULL;
}

bool Classpath::super_decode_class(uint64_t record_off, ClassSummary& out) const {
    if (!super_.valid()) return false;
    if (record_off < super_.class_data_off || record_off >= super_.pkg_data_off) return false;
    BufRead r{super_.data, static_cast<size_t>(super_.pkg_data_off), static_cast<size_t>(record_off), true};
    return read_class_record(r, out);
}

bool Classpath::super_lookup_pkg(const std::string& pkg_slash, std::vector<std::string>& out) const {
    out.clear();
    if (!super_.valid() || super_.pkg_count == 0) return false;
    uint64_t target_hash = super_str_hash(pkg_slash);
    uint64_t mask = super_.pkg_ht_cap - 1ULL;
    uint64_t slot = target_hash & mask;
    const uint8_t* base = super_.data;
    const uint64_t pkg_begin = super_.pkg_data_off;
    const uint64_t pkg_end = static_cast<uint64_t>(super_.size) - SUPER_FOOTER_SIZE;
    const uint64_t cls_begin = super_.class_data_off;
    const uint64_t cls_end = super_.pkg_data_off;

    for (uint64_t probe = 0; probe < super_.pkg_ht_cap; ++probe) {
        const uint8_t* sp = base + super_.pkg_ht_off + slot * SUPER_PKG_SLOT_SIZE;
        uint64_t rec_off = read_u64_le(sp + 8);
        if (rec_off == 0ULL) return false;
        if (read_u64_le(sp) == target_hash) {
            uint32_t slot_cnt = read_u32_le(sp + 16);
            if (rec_off >= pkg_begin && rec_off <= pkg_end && pkg_end - rec_off >= 2ULL) {
                uint16_t plen = read_u16_le(base + rec_off);
                if (plen == pkg_slash.size() &&
                    pkg_end - rec_off - 2ULL >= static_cast<uint64_t>(plen) + 4ULL &&
                    std::memcmp(base + rec_off + 2ULL, pkg_slash.data(), plen) == 0) {
                    uint64_t cnt_off = rec_off + 2ULL + plen;
                    uint32_t rec_cnt = read_u32_le(base + cnt_off);
                    if (rec_cnt != slot_cnt) return false;
                    uint64_t list_off = cnt_off + 4ULL;
                    if (static_cast<uint64_t>(rec_cnt) > (pkg_end - list_off) / 8ULL) return false;
                    out.reserve(rec_cnt);
                    for (uint32_t i = 0; i < rec_cnt; ++i) {
                        uint64_t coff = read_u64_le(base + list_off + static_cast<uint64_t>(i) * 8ULL);
                        if (coff < cls_begin || coff > cls_end || cls_end - coff < 4ULL) { out.clear(); return false; }
                        uint16_t nlen = read_u16_le(base + coff + 2ULL);
                        if (cls_end - coff - 4ULL < nlen) { out.clear(); return false; }
                        out.emplace_back(reinterpret_cast<const char*>(base + coff + 4ULL), nlen);
                    }
                    return true;
                }
            }
        }
        slot = (slot + 1ULL) & mask;
    }
    return false;
}

void Classpath::insert_all(LayerMap& target, std::vector<ClassSummary>&& list) {
    target.classes.reserve(target.classes.size() + list.size());
    for (auto& c : list) {
        if (c.name.empty()) continue;
        auto it = target.classes.find(c.name);
        if (it == target.classes.end()) {
            std::string pkg;
            auto slash = c.name.rfind('/');
            if (slash != std::string::npos) pkg = c.name.substr(0, slash);
            target.pkg_index[pkg].push_back(c.name);
            target.classes.emplace(c.name, std::move(c));
        }
    }
}

void Classpath::register_class(ClassSummary cls) {
    if (cls.name.empty()) return;
    std::string pkg;
    auto slash = cls.name.rfind('/');
    if (slash != std::string::npos) pkg = cls.name.substr(0, slash);
    if (source_.classes.find(cls.name) == source_.classes.end()) {
        source_.pkg_index[pkg].push_back(cls.name);
    }
    source_.classes[cls.name] = std::move(cls);
}

bool Classpath::load_jar_or_jmod_into(const std::string& path,
                                      LayerMap& target,
                                      bool no_cache,
                                      const std::string& cache_dir) {
    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    StatEntry e;
    e.norm_path = normalize_entry_path(path, cwd);
    stat_one_entry(e);
    if (e.kind != EntryKind::JAR_OR_JMOD) return false;
    std::vector<ClassSummary> list;
    if (!load_jar_or_jmod_vec(e, no_cache, cache_dir, /*allow_inner_parallel=*/true, list)) return false;
    insert_all(target, std::move(list));
    return true;
}

bool Classpath::load_aar_into(const std::string& path,
                              LayerMap& target,
                              bool no_cache,
                              const std::string& cache_dir) {
    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    StatEntry e;
    e.norm_path = normalize_entry_path(path, cwd);
    stat_one_entry(e);
    if (e.kind != EntryKind::AAR) return false;
    std::vector<ClassSummary> list;
    if (!load_aar_vec(e, no_cache, cache_dir, /*allow_inner_parallel=*/true, list)) return false;
    insert_all(target, std::move(list));
    return true;
}

bool Classpath::load_directory_into(const std::string& path, LayerMap& target) {
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(path, ec)) {
        if (entry.is_regular_file(ec) && ends_with(entry.path().string(), ".class")) {
            files.push_back(entry.path().string());
        }
    }
    std::sort(files.begin(), files.end());
    std::vector<ClassSummary> list(files.size());
    parallel_for(files.size(), [&](size_t i) {
        std::vector<uint8_t> raw;
        if (read_file_bytes(files[i], raw)) {
            ClassSummary cs;
            if (parse_class_summary(raw.data(), raw.size(), cs)) list[i] = std::move(cs);
        }
    });
    insert_all(target, std::move(list));
    return true;
}

std::string Classpath::resolve_jdk_jmod(const std::string& java_home_override) {
    std::error_code ec;
    if (!java_home_override.empty()) {
        fs::path jmod = fs::path(java_home_override) / "jmods/java.base.jmod";
        if (fs::is_regular_file(jmod, ec)) return jmod.lexically_normal().string();
    }
    if (default_jmod_probed_) return cached_default_jmod_;
    default_jmod_probed_ = true;

    std::string jh = detect_java_home();
    fs::path jmod = fs::path(jh) / "jmods/java.base.jmod";
    if (fs::is_regular_file(jmod, ec)) {
        cached_default_jmod_ = jmod.lexically_normal().string();
        return cached_default_jmod_;
    }
    if (fs::is_directory("/usr/lib/jvm", ec)) {
        for (const auto& entry : fs::directory_iterator("/usr/lib/jvm", ec)) {
            if (!entry.is_directory(ec)) continue;
            fs::path cand = entry.path() / "jmods/java.base.jmod";
            if (fs::is_regular_file(cand, ec)) {
                cached_default_jmod_ = cand.lexically_normal().string();
                return cached_default_jmod_;
            }
        }
    }
    return {};
}

bool Classpath::add_entry(const std::string& path) {
    if (path.empty()) return false;
    has_loaded_key_ = false;
    LayerMap& target = super_.valid() ? tail_ : archives_;
    std::error_code ec;
    if (fs::is_directory(path, ec)) return load_directory_into(path, target);
    if (!fs::is_regular_file(path, ec)) return false;
    std::string cache_dir = get_cache_dir();
    if (ends_with(path, ".aar")) return load_aar_into(path, target, false, cache_dir);
    if (ends_with(path, ".jar") || ends_with(path, ".JAR") ||
        ends_with(path, ".zip") || ends_with(path, ".jmod")) {
        return load_jar_or_jmod_into(path, target, false, cache_dir);
    }
    return false;
}

void Classpath::add_classpath(const std::string& cp_str) {
    bool empty_cp = !super_.valid() && source_.classes.empty() && pre_dirs_.classes.empty() &&
                    archives_.classes.empty() && post_dirs_.classes.empty() && tail_.classes.empty();
    if (empty_cp) {
        size_t non_empty = 0;
        for (const auto& part : split_string(cp_str, ':')) {
            if (!trim(part).empty()) ++non_empty;
        }
        if (non_empty >= 16) {
            load_entries({cp_str}, /*append_jdk_stdlib=*/false);
            return;
        }
    }
    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    std::vector<std::string> expanded;
    expand_raw_cp_list({cp_str}, cwd, expanded);
    for (const auto& p : expanded) {
        if (!p.empty()) add_entry(p);
    }
}

void Classpath::add_jdk_stdlib() {
    if (has_class("java/lang/Object")) return;
    std::string jmod = resolve_jdk_jmod({});
    if (!jmod.empty()) {
        add_entry(jmod);
    }
}

bool Classpath::load_entries(const std::vector<std::string>& raw_cp_strings,
                             bool append_jdk_stdlib,
                             const ClasspathOptions& opts) {
    return load_entries_impl(raw_cp_strings, append_jdk_stdlib, opts, /*allow_reuse=*/false);
}

bool Classpath::prepare_for_request(const std::vector<std::string>& raw_cp_strings,
                                    bool append_jdk_stdlib,
                                    const ClasspathOptions& opts) {
    return load_entries_impl(raw_cp_strings, append_jdk_stdlib, opts, /*allow_reuse=*/true);
}

bool Classpath::load_entries_impl(const std::vector<std::string>& raw_cp_strings,
                                  bool append_jdk_stdlib,
                                  const ClasspathOptions& opts,
                                  bool allow_reuse) {
    clear_source_classes();

    std::error_code ec;
    fs::path base_cwd = opts.base_dir.empty() ? fs::current_path(ec) : fs::path(opts.base_dir);
    std::vector<std::string> expanded;
    expand_raw_cp_list(raw_cp_strings, base_cwd, expanded);

    std::vector<StatEntry> st_entries(expanded.size());
    for (size_t i = 0; i < expanded.size(); ++i) {
        st_entries[i].norm_path = std::move(expanded[i]);
    }
    if (st_entries.size() > 64) {
        parallel_for(st_entries.size(), [&](size_t i) { stat_one_entry(st_entries[i]); });
    } else {
        for (auto& e : st_entries) stat_one_entry(e);
    }

    std::vector<std::string> pre_dir_paths;
    std::vector<std::string> post_dir_paths;
    std::vector<StatEntry> archives;
    archives.reserve(st_entries.size() + 1);

    bool seen_archive = false;
    bool seen_post_dir = false;
    bool interleaved = false;
    bool has_android_like = false;

    for (const auto& e : st_entries) {
        if (e.kind == EntryKind::MISSING) continue;
        if (e.kind == EntryKind::DIR) {
            if (!seen_archive) pre_dir_paths.push_back(e.norm_path);
            else {
                seen_post_dir = true;
                post_dir_paths.push_back(e.norm_path);
            }
        } else {
            if (seen_post_dir) interleaved = true;
            seen_archive = true;
            if (is_android_like_archive(e.norm_path)) has_android_like = true;
            archives.push_back(e);
        }
    }

    // Load post_dirs right away (when non-interleaved) to check whether a post_dir overrides JDK classes
    LayerMap fresh_post_dirs;
    if (!interleaved) {
        for (const auto& d : post_dir_paths) load_directory_into(d, fresh_post_dirs);
    }
    bool post_dir_overrides_jdk = !fresh_post_dirs.classes.empty() && layer_has_jdk_class(fresh_post_dirs.classes);

    std::string jdk_jmod_path;
    bool defer_jdk_to_tail = false;
    if (append_jdk_stdlib && !has_android_like) {
        jdk_jmod_path = resolve_jdk_jmod(opts.java_home);
        if (!jdk_jmod_path.empty()) {
            StatEntry je;
            je.norm_path = normalize_entry_path(jdk_jmod_path, base_cwd);
            stat_one_entry(je);
            if (je.kind == EntryKind::JAR_OR_JMOD) {
                bool already_present = false;
                for (const auto& a : archives) {
                    if (a.norm_path == je.norm_path) {
                        already_present = true;
                        break;
                    }
                }
                if (!already_present) {
                    if (post_dir_overrides_jdk) {
                        defer_jdk_to_tail = true;
                    } else {
                        archives.push_back(std::move(je));
                    }
                }
            }
        }
    }

    std::string cache_dir;
    if (!opts.no_cache) {
        cache_dir = opts.cache_dir.empty() ? get_cache_dir() : opts.cache_dir;
        if (!opts.cache_dir.empty()) {
            fs::create_directories(cache_dir, ec);
        }
    }

    bool want_super = false;
    if (!opts.no_cache && !interleaved && !archives.empty() && !cache_dir.empty()) {
        if (opts.super_index == SuperIndexMode::FORCE) {
            want_super = true;
        } else if (opts.super_index == SuperIndexMode::AUTO) {
            want_super = (archives.size() >= opts.auto_threshold);
        }
    }

    uint64_t key_hi = 0, key_lo = 0;
    compute_super_key(archives, key_hi, key_lo);

    // Persistent worker reuse fast-path: keep mmap & decoded cache hot in RAM!
    if (allow_reuse && has_loaded_key_ && !interleaved && !loaded_interleaved_ &&
        !defer_jdk_to_tail && !loaded_has_tail_ &&
        loaded_key_hi_ == key_hi && loaded_key_lo_ == key_lo &&
        loaded_using_super_ == want_super && loaded_no_cache_ == opts.no_cache &&
        loaded_cache_dir_ == cache_dir && loaded_append_jdk_ == append_jdk_stdlib &&
        (!want_super || super_.valid())) {
        pre_dirs_.clear();
        for (const auto& d : pre_dir_paths) load_directory_into(d, pre_dirs_);
        post_dirs_ = std::move(fresh_post_dirs);
        loaded_worker_reused_ = true;
        loaded_super_hit_ = want_super;
        return true;
    }

    // Full reload path
    clear_all_state();

    if (interleaved) {
        // Rare: a directory sits between two user archives; preserve exact -cp order eagerly.
        for (const auto& e : st_entries) {
            if (e.kind == EntryKind::MISSING) continue;
            if (e.kind == EntryKind::DIR) {
                load_directory_into(e.norm_path, archives_);
            } else if (e.kind == EntryKind::AAR) {
                std::vector<ClassSummary> list;
                if (load_aar_vec(e, opts.no_cache, cache_dir, true, list)) {
                    insert_all(archives_, std::move(list));
                }
            } else if (e.kind == EntryKind::JAR_OR_JMOD) {
                std::vector<ClassSummary> list;
                if (load_jar_or_jmod_vec(e, opts.no_cache, cache_dir, true, list)) {
                    insert_all(archives_, std::move(list));
                }
            }
        }
        if (append_jdk_stdlib && !has_class("java/lang/Object")) {
            std::string jmod = resolve_jdk_jmod(opts.java_home);
            if (!jmod.empty()) {
                load_jar_or_jmod_into(jmod, tail_, opts.no_cache, cache_dir);
            }
        }
        loaded_interleaved_ = true;
        loaded_no_cache_ = opts.no_cache;
        loaded_cache_dir_ = cache_dir;
        loaded_append_jdk_ = append_jdk_stdlib;
        return true;
    }

    for (const auto& d : pre_dir_paths) load_directory_into(d, pre_dirs_);
    post_dirs_ = std::move(fresh_post_dirs);

    bool super_mapped = false;
    bool super_hit = false;
    std::string sidx_path;
    if (want_super) {
        sidx_path = cache_dir + "/sidx-" + hex64(key_hi) + hex64(key_lo) + ".mcjsidx";
        if (try_open_super_index(sidx_path, key_hi, key_lo)) {
            super_mapped = true;
            super_hit = true;
        }
    }

    if (!super_mapped && !archives.empty()) {
        std::vector<std::vector<ClassSummary>> per_archive(archives.size());
        bool allow_inner_parallel = (archives.size() <= 2);
        auto load_one = [&](size_t i) {
            const auto& e = archives[i];
            if (e.kind == EntryKind::AAR) {
                load_aar_vec(e, opts.no_cache, cache_dir, allow_inner_parallel, per_archive[i]);
            } else if (e.kind == EntryKind::JAR_OR_JMOD) {
                load_jar_or_jmod_vec(e, opts.no_cache, cache_dir, allow_inner_parallel, per_archive[i]);
            }
        };
        if (archives.size() > 1) {
            parallel_for(archives.size(), load_one);
        } else {
            load_one(0);
        }

        if (want_super) {
            std::vector<uint8_t> blob;
            if (build_super_index_blob(per_archive, key_hi, key_lo, blob) &&
                write_file_bytes_atomic(sidx_path, blob) &&
                try_open_super_index(sidx_path, key_hi, key_lo)) {
                super_mapped = true;
                super_hit = false;
            }
        }
        if (!super_mapped) {
            size_t total = 0;
            for (const auto& v : per_archive) total += v.size();
            archives_.classes.reserve(total);
            for (auto& v : per_archive) {
                insert_all(archives_, std::move(v));
            }
        }
    }

    bool used_tail = false;
    if (defer_jdk_to_tail && !jdk_jmod_path.empty()) {
        load_jar_or_jmod_into(jdk_jmod_path, tail_, opts.no_cache, cache_dir);
        used_tail = true;
    } else if (append_jdk_stdlib && has_android_like && !has_class("java/lang/Object")) {
        std::string jmod = resolve_jdk_jmod(opts.java_home);
        if (!jmod.empty()) {
            load_jar_or_jmod_into(jmod, tail_, opts.no_cache, cache_dir);
            used_tail = true;
        }
    }

    has_loaded_key_ = true;
    loaded_key_hi_ = key_hi;
    loaded_key_lo_ = key_lo;
    loaded_using_super_ = super_mapped;
    loaded_super_hit_ = super_hit;
    loaded_worker_reused_ = false;
    loaded_interleaved_ = false;
    loaded_no_cache_ = opts.no_cache;
    loaded_has_tail_ = used_tail;
    loaded_append_jdk_ = append_jdk_stdlib;
    loaded_cache_dir_ = cache_dir;
    return true;
}

const ClassSummary* Classpath::find_class(const std::string& internal_name) const {
    if (auto it = source_.classes.find(internal_name); it != source_.classes.end()) {
        return &it->second;
    }
    if (!pre_dirs_.classes.empty()) {
        if (auto it = pre_dirs_.classes.find(internal_name); it != pre_dirs_.classes.end()) {
            return &it->second;
        }
    }
    if (super_.valid()) {
        {
            std::shared_lock<std::shared_mutex> rlock(cache_mu_);
            if (auto it = decoded_.find(internal_name); it != decoded_.end()) {
                return &it->second;
            }
        }
        uint64_t rec_off = super_find_record_off(internal_name);
        if (rec_off != 0ULL) {
            ClassSummary cs;
            if (super_decode_class(rec_off, cs) && cs.name == internal_name) {
                std::unique_lock<std::shared_mutex> wlock(cache_mu_);
                auto [ins_it, _] = decoded_.emplace(internal_name, std::move(cs));
                return &ins_it->second;
            }
        }
    } else if (!archives_.classes.empty()) {
        if (auto it = archives_.classes.find(internal_name); it != archives_.classes.end()) {
            return &it->second;
        }
    }
    if (!post_dirs_.classes.empty()) {
        if (auto it = post_dirs_.classes.find(internal_name); it != post_dirs_.classes.end()) {
            return &it->second;
        }
    }
    if (!tail_.classes.empty()) {
        if (auto it = tail_.classes.find(internal_name); it != tail_.classes.end()) {
            return &it->second;
        }
    }
    return nullptr;
}

bool Classpath::has_class(const std::string& internal_name) const {
    if (source_.classes.find(internal_name) != source_.classes.end()) return true;
    if (!pre_dirs_.classes.empty() && pre_dirs_.classes.find(internal_name) != pre_dirs_.classes.end()) {
        return true;
    }
    if (super_.valid()) {
        if (super_find_record_off(internal_name) != 0ULL) return true;
    } else if (!archives_.classes.empty()) {
        if (archives_.classes.find(internal_name) != archives_.classes.end()) return true;
    }
    if (!post_dirs_.classes.empty() && post_dirs_.classes.find(internal_name) != post_dirs_.classes.end()) {
        return true;
    }
    if (!tail_.classes.empty() && tail_.classes.find(internal_name) != tail_.classes.end()) {
        return true;
    }
    return false;
}

Classpath::FieldHit Classpath::find_field(const std::string& owner_internal, const std::string& name) const {
    // BFS over class -> superclasses and interfaces
    std::unordered_set<std::string> visited;
    std::queue<std::string> q;
    q.push(owner_internal);
    while (!q.empty()) {
        std::string cur = std::move(q.front());
        q.pop();
        if (!visited.insert(cur).second) continue;
        const ClassSummary* cs = find_class(cur);
        if (!cs) continue;
        for (const auto& f : cs->fields) {
            if (f.name == name) return {cs, &f};
        }
        if (!cs->super_name.empty()) q.push(cs->super_name);
        for (const auto& iface : cs->interfaces) q.push(iface);
    }
    return {};
}

std::vector<Classpath::MethodHit> Classpath::find_methods(const std::string& owner_internal, const std::string& name) const {
    std::vector<MethodHit> hits;
    std::unordered_set<std::string> visited;
    std::unordered_set<std::string> seen_descs;
    std::queue<std::string> q;
    q.push(owner_internal);
    while (!q.empty()) {
        std::string cur = std::move(q.front());
        q.pop();
        if (!visited.insert(cur).second) continue;
        const ClassSummary* cs = find_class(cur);
        if (!cs) continue;
        for (const auto& m : cs->methods) {
            if (m.name == name) {
                // JLS 8.4.8: private methods are never inherited from superclasses/interfaces.
                if (cur != owner_internal && (m.access_flags & ACC_PRIVATE)) continue;
                if (seen_descs.insert(m.descriptor).second) {
                    hits.push_back({cs, &m});
                }
            }
        }
        // Don't inherit constructors
        if (name != "<init>") {
            if (!cs->super_name.empty()) q.push(cs->super_name);
            for (const auto& iface : cs->interfaces) q.push(iface);
        }
    }
    return hits;
}

bool Classpath::is_subtype(const std::string& sub, const std::string& sup) const {
    if (sub == sup) return true;
    if (sup == "java/lang/Object") return true;
    std::unordered_set<std::string> visited;
    std::queue<std::string> q;
    q.push(sub);
    while (!q.empty()) {
        std::string cur = std::move(q.front());
        q.pop();
        if (cur == sup) return true;
        if (!visited.insert(cur).second) continue;
        const ClassSummary* cs = find_class(cur);
        if (!cs) continue;
        if (!cs->super_name.empty()) q.push(cs->super_name);
        for (const auto& iface : cs->interfaces) q.push(iface);
    }
    return false;
}

std::vector<std::string> Classpath::classes_in_package(const std::string& pkg_slash) const {
    const std::vector<std::string>* parts[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    size_t nparts = 0;

    auto grab_layer = [&](const LayerMap& layer) {
        if (layer.pkg_index.empty()) return;
        auto it = layer.pkg_index.find(pkg_slash);
        if (it != layer.pkg_index.end() && !it->second.empty()) {
            parts[nparts++] = &it->second;
        }
    };

    grab_layer(source_);
    grab_layer(pre_dirs_);

    std::vector<std::string> super_pkg_copy;
    if (super_.valid()) {
        bool found_cached = false;
        {
            std::shared_lock<std::shared_mutex> rlock(cache_mu_);
            if (auto it = pkg_decoded_.find(pkg_slash); it != pkg_decoded_.end()) {
                super_pkg_copy = it->second;
                found_cached = true;
            }
        }
        if (!found_cached) {
            std::vector<std::string> decoded_list;
            super_lookup_pkg(pkg_slash, decoded_list);
            std::unique_lock<std::shared_mutex> wlock(cache_mu_);
            auto [ins_it, _] = pkg_decoded_.emplace(pkg_slash, std::move(decoded_list));
            super_pkg_copy = ins_it->second;
        }
        if (!super_pkg_copy.empty()) {
            parts[nparts++] = &super_pkg_copy;
        }
    } else {
        grab_layer(archives_);
    }

    grab_layer(post_dirs_);
    grab_layer(tail_);

    if (nparts == 0) return {};
    if (nparts == 1) return *parts[0];

    std::vector<std::string> result;
    std::unordered_set<std::string> seen;
    for (size_t i = 0; i < nparts; ++i) {
        for (const auto& name : *parts[i]) {
            if (seen.insert(name).second) result.push_back(name);
        }
    }
    return result;
}

size_t Classpath::class_count() const {
    size_t base = super_.valid() ? static_cast<size_t>(super_.class_count) : archives_.classes.size();
    return base + source_.classes.size() + pre_dirs_.classes.size() +
           post_dirs_.classes.size() + tail_.classes.size();
}

size_t Classpath::decoded_class_count() const {
    std::shared_lock<std::shared_mutex> rlock(cache_mu_);
    return decoded_.size();
}

} // namespace mcj
