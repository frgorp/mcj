#include "classpath/classpath.h"
#include "classpath/zip_reader.h"
#include "common/util.h"

#include <cstring>
#include <filesystem>
#include <mutex>
#include <queue>
#include <unordered_set>
#include <sys/stat.h>

namespace fs = std::filesystem;

namespace mcj {

namespace {

constexpr uint32_t CACHE_MAGIC = 0x4D434A31U; // "MCJ1"

void put_u16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(v & 0xFF); b.push_back((v >> 8) & 0xFF);
}
void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(v & 0xFF); b.push_back((v >> 8) & 0xFF);
    b.push_back((v >> 16) & 0xFF); b.push_back((v >> 24) & 0xFF);
}
void put_u64(std::vector<uint8_t>& b, uint64_t v) {
    put_u32(b, uint32_t(v)); put_u32(b, uint32_t(v >> 32));
}
void put_str(std::vector<uint8_t>& b, const std::string& s) {
    put_u16(b, uint16_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}

struct BufRead {
    const uint8_t* p;
    size_t len;
    size_t pos = 0;
    bool ok = true;
    uint8_t u8() { if (pos + 1 > len) { ok = false; return 0; } return p[pos++]; }
    uint16_t u16() {
        if (pos + 2 > len) { ok = false; return 0; }
        uint16_t v = uint16_t(p[pos]) | (uint16_t(p[pos + 1]) << 8);
        pos += 2; return v;
    }
    uint32_t u32() {
        if (pos + 4 > len) { ok = false; return 0; }
        uint32_t v = uint32_t(p[pos]) | (uint32_t(p[pos + 1]) << 8) |
                     (uint32_t(p[pos + 2]) << 16) | (uint32_t(p[pos + 3]) << 24);
        pos += 4; return v;
    }
    uint64_t u64() {
        uint64_t lo = u32(); uint64_t hi = u32();
        return lo | (hi << 32);
    }
    std::string str() {
        uint16_t n = u16();
        if (pos + n > len) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + pos), n);
        pos += n; return s;
    }
};

uint64_t file_signature(const std::string& path) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return 0;
    uint64_t h = fnv1a_64(path);
    h = fnv1a_64(&st.st_size, sizeof(st.st_size), h);
    h = fnv1a_64(&st.st_mtime, sizeof(st.st_mtime), h);
    return h;
}

} // namespace

bool Classpath::try_load_index_cache(const std::string& cache_file, uint64_t sig, std::vector<ClassSummary>& out) {
    std::vector<uint8_t> buf;
    if (!read_file_bytes(cache_file, buf)) return false;
    BufRead r{buf.data(), buf.size()};
    if (r.u32() != CACHE_MAGIC) return false;
    if (r.u64() != sig) return false;
    uint32_t nclasses = r.u32();
    out.resize(nclasses);
    for (uint32_t i = 0; i < nclasses; ++i) {
        auto& c = out[i];
        c.access_flags = r.u16();
        c.name = r.str();
        c.super_name = r.str();
        uint16_t ni = r.u16();
        c.interfaces.resize(ni);
        for (uint16_t j = 0; j < ni; ++j) c.interfaces[j] = r.str();
        uint16_t nf = r.u16();
        c.fields.resize(nf);
        for (uint16_t j = 0; j < nf; ++j) {
            auto& f = c.fields[j];
            f.access_flags = r.u16();
            f.name = r.str();
            f.descriptor = r.str();
            f.const_value.kind = static_cast<ConstValue::Kind>(r.u8());
            if (f.const_value.kind == ConstValue::INT || f.const_value.kind == ConstValue::LONG) {
                f.const_value.i = static_cast<int64_t>(r.u64());
            } else if (f.const_value.kind == ConstValue::FLOAT || f.const_value.kind == ConstValue::DOUBLE) {
                uint64_t bits = r.u64();
                std::memcpy(&f.const_value.d, &bits, 8);
            } else if (f.const_value.kind == ConstValue::STRING) {
                f.const_value.s = r.str();
            }
        }
        uint16_t nm = r.u16();
        c.methods.resize(nm);
        for (uint16_t j = 0; j < nm; ++j) {
            c.methods[j].access_flags = r.u16();
            c.methods[j].name = r.str();
            c.methods[j].descriptor = r.str();
        }
        uint16_t nin = r.u16();
        c.inner_classes.resize(nin);
        for (uint16_t j = 0; j < nin; ++j) c.inner_classes[j] = r.str();
    }
    return r.ok;
}

void Classpath::save_index_cache(const std::string& cache_file, uint64_t sig, const std::vector<ClassSummary>& list) {
    std::vector<uint8_t> b;
    b.reserve(list.size() * 256);
    put_u32(b, CACHE_MAGIC);
    put_u64(b, sig);
    put_u32(b, uint32_t(list.size()));
    for (const auto& c : list) {
        put_u16(b, c.access_flags);
        put_str(b, c.name);
        put_str(b, c.super_name);
        put_u16(b, uint16_t(c.interfaces.size()));
        for (const auto& iface : c.interfaces) put_str(b, iface);
        put_u16(b, uint16_t(c.fields.size()));
        for (const auto& f : c.fields) {
            put_u16(b, f.access_flags);
            put_str(b, f.name);
            put_str(b, f.descriptor);
            b.push_back(static_cast<uint8_t>(f.const_value.kind));
            if (f.const_value.kind == ConstValue::INT || f.const_value.kind == ConstValue::LONG) {
                put_u64(b, static_cast<uint64_t>(f.const_value.i));
            } else if (f.const_value.kind == ConstValue::FLOAT || f.const_value.kind == ConstValue::DOUBLE) {
                uint64_t bits = 0;
                std::memcpy(&bits, &f.const_value.d, 8);
                put_u64(b, bits);
            } else if (f.const_value.kind == ConstValue::STRING) {
                put_str(b, f.const_value.s);
            }
        }
        put_u16(b, uint16_t(c.methods.size()));
        for (const auto& m : c.methods) {
            put_u16(b, m.access_flags);
            put_str(b, m.name);
            put_str(b, m.descriptor);
        }
        put_u16(b, uint16_t(c.inner_classes.size()));
        for (const auto& in : c.inner_classes) put_str(b, in);
    }
    write_file_bytes_atomic(cache_file, b);
}

void Classpath::insert_all(std::vector<ClassSummary>&& list) {
    classes_.reserve(classes_.size() + list.size());
    for (auto& c : list) {
        if (c.name.empty()) continue;
        auto it = classes_.find(c.name);
        if (it == classes_.end()) {
            std::string pkg;
            auto slash = c.name.rfind('/');
            if (slash != std::string::npos) pkg = c.name.substr(0, slash);
            pkg_index_[pkg].push_back(c.name);
            classes_.emplace(c.name, std::move(c));
        }
    }
}

void Classpath::register_class(ClassSummary cls) {
    if (cls.name.empty()) return;
    std::string pkg;
    auto slash = cls.name.rfind('/');
    if (slash != std::string::npos) pkg = cls.name.substr(0, slash);
    if (classes_.find(cls.name) == classes_.end()) {
        pkg_index_[pkg].push_back(cls.name);
    }
    classes_[cls.name] = std::move(cls);
}

bool Classpath::load_jar_or_jmod(const std::string& path) {
    uint64_t sig = file_signature(path);
    std::string cache_file = get_cache_dir() + "/idx-" + hex64(sig) + ".mcjidx";

    std::vector<ClassSummary> list;
    if (sig != 0 && try_load_index_cache(cache_file, sig, list)) {
        insert_all(std::move(list));
        return true;
    }

    ZipArchive zip;
    if (!zip.open_file(path)) return false;

    std::vector<const ZipEntry*> class_entries;
    for (const auto& e : zip.entries()) {
        if (ends_with(e.name, ".class") && !ends_with(e.name, "module-info.class") &&
            !ends_with(e.name, "package-info.class")) {
            class_entries.push_back(&e);
        }
    }

    list.resize(class_entries.size());
    parallel_for(class_entries.size(), [&](size_t i) {
        std::vector<uint8_t> raw;
        if (zip.extract_entry(*class_entries[i], raw)) {
            ClassSummary cs;
            if (parse_class_summary(raw.data(), raw.size(), cs)) {
                list[i] = std::move(cs);
            }
        }
    });

    std::vector<ClassSummary> compact;
    compact.reserve(list.size());
    for (auto& c : list) {
        if (!c.name.empty()) compact.push_back(std::move(c));
    }

    if (sig != 0 && !compact.empty()) {
        save_index_cache(cache_file, sig, compact);
    }
    insert_all(std::move(compact));
    return true;
}

bool Classpath::load_aar(const std::string& path) {
    uint64_t sig = file_signature(path);
    std::string cache_file = get_cache_dir() + "/idx-" + hex64(sig) + ".mcjidx";

    std::vector<ClassSummary> list;
    if (sig != 0 && try_load_index_cache(cache_file, sig, list)) {
        insert_all(std::move(list));
        return true;
    }

    ZipArchive aar;
    if (!aar.open_file(path)) return false;

    std::vector<ClassSummary> all;
    for (const auto& e : aar.entries()) {
        if (e.name == "classes.jar" || (starts_with(e.name, "libs/") && ends_with(e.name, ".jar"))) {
            std::vector<uint8_t> jar_bytes;
            if (!aar.extract_entry(e, jar_bytes)) continue;
            ZipArchive jar;
            if (!jar.open_memory(std::move(jar_bytes))) continue;
            std::vector<const ZipEntry*> ce;
            for (const auto& je : jar.entries()) {
                if (ends_with(je.name, ".class") && !ends_with(je.name, "module-info.class"))
                    ce.push_back(&je);
            }
            std::vector<ClassSummary> part(ce.size());
            parallel_for(ce.size(), [&](size_t i) {
                std::vector<uint8_t> raw;
                if (jar.extract_entry(*ce[i], raw)) {
                    ClassSummary cs;
                    if (parse_class_summary(raw.data(), raw.size(), cs)) part[i] = std::move(cs);
                }
            });
            for (auto& c : part) if (!c.name.empty()) all.push_back(std::move(c));
        }
    }

    if (sig != 0 && !all.empty()) {
        save_index_cache(cache_file, sig, all);
    }
    insert_all(std::move(all));
    return true;
}

bool Classpath::load_directory(const std::string& path) {
    std::vector<std::string> files;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(path, ec)) {
        if (entry.is_regular_file() && ends_with(entry.path().string(), ".class")) {
            files.push_back(entry.path().string());
        }
    }
    std::vector<ClassSummary> list(files.size());
    parallel_for(files.size(), [&](size_t i) {
        std::vector<uint8_t> raw;
        if (read_file_bytes(files[i], raw)) {
            ClassSummary cs;
            if (parse_class_summary(raw.data(), raw.size(), cs)) list[i] = std::move(cs);
        }
    });
    insert_all(std::move(list));
    return true;
}

bool Classpath::add_entry(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    if (fs::is_directory(path, ec)) return load_directory(path);
    if (!fs::is_regular_file(path, ec)) return false;
    if (ends_with(path, ".aar")) return load_aar(path);
    if (ends_with(path, ".jar") || ends_with(path, ".zip") || ends_with(path, ".jmod")) {
        return load_jar_or_jmod(path);
    }
    return false;
}

void Classpath::add_classpath(const std::string& cp_str) {
    for (const auto& part : split_string(cp_str, ':')) {
        std::string p = trim(part);
        if (!p.empty()) add_entry(p);
    }
}

void Classpath::add_jdk_stdlib() {
    if (has_class("java/lang/Object")) return;
    std::string jh = detect_java_home();
    fs::path jmod = fs::path(jh) / "jmods/java.base.jmod";
    if (fs::is_regular_file(jmod)) {
        add_entry(jmod.string());
        return;
    }
    // Scan /usr/lib/jvm for any installed JDK with jmods/java.base.jmod
    std::error_code ec;
    if (fs::is_directory("/usr/lib/jvm", ec)) {
        for (const auto& entry : fs::directory_iterator("/usr/lib/jvm", ec)) {
            if (!entry.is_directory()) continue;
            fs::path cand = entry.path() / "jmods/java.base.jmod";
            if (fs::is_regular_file(cand, ec)) {
                add_entry(cand.string());
                return;
            }
        }
    }
}

const ClassSummary* Classpath::find_class(const std::string& internal_name) const {
    auto it = classes_.find(internal_name);
    return it == classes_.end() ? nullptr : &it->second;
}

bool Classpath::has_class(const std::string& internal_name) const {
    return classes_.find(internal_name) != classes_.end();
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
                // JLS §8.4.8: private methods are never inherited from superclasses/interfaces.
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
    auto it = pkg_index_.find(pkg_slash);
    if (it == pkg_index_.end()) return {};
    return it->second;
}

} // namespace mcj
