#include "native/aot_loader.h"
#include "native/runtime/mcj_rt_bake_hash.h"
#include "classpath/zip_reader.h"
#include "common/util.h"
#include "dex/dex_reader.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <memory>
#include <queue>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace mcj {

namespace {

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string to_lower_ascii(std::string_view sv) {
    std::string r;
    r.reserve(sv.size());
    for (char c : sv) r.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return r;
}

std::string url_decode(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '%' && i + 2 < sv.size()) {
            int hi = hex_val(sv[i + 1]);
            int lo = hex_val(sv[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(sv[i]);
    }
    return out;
}

std::string normalize_entry_path(std::string_view raw) {
    std::string s(raw);
    std::replace(s.begin(), s.end(), '\\', '/');
    size_t start = 0;
    while (start < s.size() && s[start] == '/') ++start;
    if (start > 0) s.erase(0, start);
    return s;
}

bool is_signature_metadata(std::string_view path) {
    if (!starts_with(path, "META-INF/")) return false;
    std::string_view rest = path.substr(9);
    if (rest.find('/') != std::string_view::npos) return false;
    std::string low = to_lower_ascii(rest);
    return low == "index.list" || ends_with(low, ".sf") || ends_with(low, ".dsa") ||
           ends_with(low, ".rsa") || ends_with(low, ".ec");
}

bool is_module_info_path(std::string_view path) {
    return path == "module-info.class" || ends_with(path, "/module-info.class");
}

// Match root-level APK DEX entries: "classes.dex" (index 1) and "classes<N>.dex" (N >= 2).
bool parse_apk_dex_index(std::string_view path, uint32_t& idx_out) {
    if (path == "classes.dex") {
        idx_out = 1;
        return true;
    }
    constexpr std::string_view kPrefix = "classes";
    constexpr std::string_view kSuffix = ".dex";
    if (!starts_with(path, kPrefix) || !ends_with(path, kSuffix)) return false;
    if (path.size() <= kPrefix.size() + kSuffix.size()) return false;
    std::string_view num = path.substr(kPrefix.size(), path.size() - kPrefix.size() - kSuffix.size());
    if (num[0] < '1' || num[0] > '9') return false;
    uint64_t v = 0;
    for (char c : num) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
        if (v > 1000000) return false;
    }
    if (v < 2) return false;
    idx_out = static_cast<uint32_t>(v);
    return true;
}

// Parse "META-INF/versions/<N>/<rel>" -> returns true if versioned path, setting version & rel.
bool parse_mr_version_path(std::string_view path, int& version_out, std::string& rel_out) {
    constexpr std::string_view kPrefix = "META-INF/versions/";
    if (!starts_with(path, kPrefix)) return false;
    std::string_view rem = path.substr(kPrefix.size());
    size_t slash = rem.find('/');
    if (slash == std::string_view::npos || slash == 0) return false;
    std::string_view vstr = rem.substr(0, slash);
    int v = 0;
    for (char c : vstr) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
        if (v > 10000) return false;
    }
    if (v < 9) return false;
    std::string_view rel = rem.substr(slash + 1);
    if (rel.empty()) return false;
    version_out = v;
    rel_out.assign(rel);
    return true;
}

// Glob matcher supporting '*' (single segment, no '/') and '**' (any chars including '/').
bool match_pattern_impl(std::string_view pat, size_t pi, std::string_view str, size_t si) {
    while (pi < pat.size()) {
        if (pi + 1 < pat.size() && pat[pi] == '*' && pat[pi + 1] == '*') {
            pi += 2;
            if (pi < pat.size() && pat[pi] == '/') {
                // Match zero or more directory segments
                if (match_pattern_impl(pat, pi + 1, str, si)) return true;
            }
            for (size_t k = si; k <= str.size(); ++k) {
                if (match_pattern_impl(pat, pi, str, k)) return true;
            }
            return false;
        }
        if (pat[pi] == '*') {
            ++pi;
            for (size_t k = si; k <= str.size(); ++k) {
                if (match_pattern_impl(pat, pi, str, k)) return true;
                if (k < str.size() && str[k] == '/') break;
            }
            return false;
        }
        if (si >= str.size() || pat[pi] != str[si]) return false;
        ++pi;
        ++si;
    }
    return si == str.size();
}

bool match_keep_pattern(std::string_view raw_pattern, std::string_view internal_cls) {
    std::string pat = dot_to_slash(trim(raw_pattern));
    if (pat.empty()) return false;
    if (pat == internal_cls) return true;
    // Allow "com.foo.*" to match classes directly in package, and "com.foo.**" recursively.
    return match_pattern_impl(pat, 0, internal_cls, 0);
}

std::unordered_set<std::string> build_keep_anno_set(const std::vector<std::string>& raw_list) {
    std::unordered_set<std::string> out;
    out.reserve(raw_list.size());
    for (const auto& item : raw_list) {
        std::string norm = normalize_annotation_desc(item);
        if (!norm.empty()) out.insert(std::move(norm));
    }
    return out;
}

bool has_keep_annotation(const std::vector<ParsedAnnotation>& annos,
                         const std::unordered_set<std::string>& keep_descs) {
    if (keep_descs.empty()) return false;
    for (const auto& a : annos) {
        if ((a.visibility == 0 || a.visibility == 1) && keep_descs.count(a.type_desc) != 0) {
            return true;
        }
    }
    return false;
}

std::string extract_class_from_cp_class(std::string_view s) {
    if (s.empty()) return {};
    if (s[0] != '[') return std::string(s);
    size_t i = 0;
    while (i < s.size() && s[i] == '[') ++i;
    if (i < s.size() && s[i] == 'L' && s.back() == ';' && s.size() > i + 2) {
        return std::string(s.substr(i + 1, s.size() - i - 2));
    }
    return {};
}

template <typename Fn>
void for_each_desc_class(std::string_view desc, Fn&& fn) {
    size_t i = 0;
    while (i < desc.size()) {
        if (desc[i] == 'L') {
            size_t semi = desc.find(';', i + 1);
            if (semi == std::string_view::npos) break;
            if (semi > i + 1) fn(std::string(desc.substr(i + 1, semi - i - 1)));
            i = semi + 1;
        } else {
            ++i;
        }
    }
}

template <typename Fn>
void for_each_anno_value_class(const ParsedAnnoValue& v, Fn&& fn);

template <typename Fn>
void for_each_anno_class(const ParsedAnnotation& a, Fn&& fn) {
    for_each_desc_class(a.type_desc, fn);
    for (const auto& kv : a.elements) {
        for_each_anno_value_class(kv.second, fn);
    }
}

template <typename Fn>
void for_each_anno_value_class(const ParsedAnnoValue& v, Fn&& fn) {
    if (v.kind == ParsedAnnoValue::CLASS || v.kind == ParsedAnnoValue::ENUM) {
        for_each_desc_class(v.s1, fn);
    } else if (v.kind == ParsedAnnoValue::ANNOTATION) {
        for (const auto& n : v.nested) for_each_anno_class(n, fn);
    } else if (v.kind == ParsedAnnoValue::ARRAY) {
        for (const auto& el : v.array) for_each_anno_value_class(el, fn);
    }
}

static inline uint16_t bc_u2(const std::vector<uint8_t>& bc, size_t pc) {
    if (pc + 2 > bc.size()) return 0;
    return (uint16_t(bc[pc]) << 8) | bc[pc + 1];
}

static inline int32_t bc_i4(const std::vector<uint8_t>& bc, size_t pc) {
    if (pc + 4 > bc.size()) return 0;
    return (int32_t(bc[pc]) << 24) | (int32_t(bc[pc + 1]) << 16) |
           (int32_t(bc[pc + 2]) << 8) | int32_t(bc[pc + 3]);
}

size_t bc_insn_len(const std::vector<uint8_t>& bc, size_t pc) {
    if (pc >= bc.size()) return 0;
    uint8_t op = bc[pc];
    switch (op) {
        case 0x10: case 0x12: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19:
        case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0xA9: case 0xBC:
            return 2;
        case 0x11: case 0x13: case 0x14: case 0x84:
        case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
        case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
        case 0xA5: case 0xA6: case 0xA7: case 0xA8:
        case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: case 0xB8:
        case 0xBB: case 0xBD: case 0xC0: case 0xC1: case 0xC6: case 0xC7:
            return 3;
        case 0xC5: return 4;
        case 0xB9: case 0xBA: case 0xC8: case 0xC9: return 5;
        case 0xAA: { // tableswitch
            size_t p = (pc + 4) & ~size_t(3);
            if (p + 12 > bc.size()) return bc.size() - pc;
            int32_t lo = bc_i4(bc, p + 4);
            int32_t hi = bc_i4(bc, p + 8);
            if (hi < lo) return bc.size() - pc;
            uint64_t count = uint64_t(int64_t(hi) - int64_t(lo) + 1);
            uint64_t total = (p - pc) + 12 + count * 4;
            return (total > bc.size() - pc) ? (bc.size() - pc) : size_t(total);
        }
        case 0xAB: { // lookupswitch
            size_t p = (pc + 4) & ~size_t(3);
            if (p + 8 > bc.size()) return bc.size() - pc;
            int32_t np = bc_i4(bc, p + 4);
            if (np < 0) return bc.size() - pc;
            uint64_t total = (p - pc) + 8 + uint64_t(np) * 8;
            return (total > bc.size() - pc) ? (bc.size() - pc) : size_t(total);
        }
        case 0xC4: { // wide
            if (pc + 1 >= bc.size()) return 1;
            return (bc[pc + 1] == 0x84) ? 6 : 4;
        }
        default:
            return 1;
    }
}

bool is_aot_intrinsic_bsm(std::string_view owner) {
    return owner == "java/lang/invoke/StringConcatFactory" ||
           owner == "java/lang/invoke/LambdaMetafactory" ||
           owner == "java/lang/invoke/ConstantBootstraps" ||
           owner == "java/lang/runtime/ObjectMethods" ||
           owner == "java/lang/runtime/SwitchBootstraps";
}

bool is_aot_intrinsic_class(std::string_view name) {
    return is_aot_intrinsic_bsm(name) ||
           name == "java/lang/invoke/CallSite" ||
           name == "java/lang/invoke/ConstantCallSite" ||
           name == "java/lang/invoke/MutableCallSite" ||
           name == "java/lang/invoke/VolatileCallSite" ||
           name == "java/lang/invoke/VarHandle";
}

bool is_jdk_module_class(std::string_view name) {
    return starts_with(name, "java/") ||
           starts_with(name, "javax/") ||
           starts_with(name, "jdk/") ||
           starts_with(name, "sun/") ||
           starts_with(name, "org/w3c/") ||
           starts_with(name, "org/xml/") ||
           starts_with(name, "com/sun/");
}

bool is_dynamic_class_load_call(std::string_view owner, std::string_view name, std::string_view desc) {
    if ((owner == "java/net/URLClassLoader" || owner == "java/lang/ClassLoader") &&
        (name == "loadClass" || name == "findClass")) {
        return true;
    }
    if (owner == "java/lang/Class" && name == "forName" &&
        (desc == "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;" ||
         desc == "(Ljava/lang/Module;Ljava/lang/String;)Ljava/lang/Class;")) {
        return true;
    }
    return false;
}

struct JmodIndex {
    struct EntryRef {
        size_t archive_idx = 0;
        size_t entry_idx = 0;
    };
    std::vector<std::string> archive_paths;
    std::vector<ZipArchive> archives;
    std::unordered_map<std::string, EntryRef> classes;
    std::unordered_map<std::string, std::vector<std::pair<std::string, EntryRef>>> pkg_resources;

    bool open(const std::string& jdk_home, std::string& err_out) {
        std::error_code ec;
        fs::path jmods_dir = fs::path(jdk_home) / "jmods";
        if (!fs::is_directory(jmods_dir, ec)) {
            err_out = "--jdk-home '" + jdk_home + "' does not contain a jmods/ directory";
            return false;
        }
        archive_paths.clear();
        for (const auto& entry : fs::directory_iterator(jmods_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::string p = entry.path().string();
            if (ends_with(to_lower_ascii(p), ".jmod")) {
                archive_paths.push_back(std::move(p));
            }
        }
        if (archive_paths.empty()) {
            err_out = "--jdk-home '" + jdk_home + "' has no .jmod files under jmods/";
            return false;
        }
        std::sort(archive_paths.begin(), archive_paths.end());
        archives.resize(archive_paths.size());
        std::vector<uint8_t> ok_flags(archive_paths.size(), 0);
        parallel_for(archive_paths.size(), [&](size_t i) {
            if (archives[i].open_file(archive_paths[i])) ok_flags[i] = 1;
        });
        size_t opened = 0;
        classes.reserve(32768);
        for (size_t i = 0; i < archive_paths.size(); ++i) {
            if (!ok_flags[i]) continue;
            ++opened;
            bool is_java_base = ends_with(archive_paths[i], "/java.base.jmod") ||
                                ends_with(archive_paths[i], "\\java.base.jmod") ||
                                archive_paths[i] == "java.base.jmod";
            bool is_java_xml = ends_with(archive_paths[i], "/java.xml.jmod") ||
                               ends_with(archive_paths[i], "\\java.xml.jmod") ||
                               archive_paths[i] == "java.xml.jmod";
            const auto& ents = archives[i].entries();
            for (size_t ei = 0; ei < ents.size(); ++ei) {
                const auto& e = ents[ei];
                if (e.is_directory()) continue;
                std::string_view sv = e.name;
                if (!starts_with(sv, "classes/")) continue;
                sv.remove_prefix(8);
                if (sv.empty()) continue;
                if (!ends_with(sv, ".class")) {
                    if (is_java_base && !starts_with(sv, "META-INF/")) {
                        size_t sl = sv.rfind('/');
                        std::string pkg = (sl == std::string_view::npos) ? std::string() : std::string(sv.substr(0, sl));
                        pkg_resources[std::move(pkg)].emplace_back(std::string(sv), EntryRef{i, ei});
                    } else if (is_java_xml && !starts_with(sv, "META-INF/")) {
                        if (starts_with(sv, "jdk/xml/internal/jdkcatalog/")) {
                            pkg_resources["jdk/xml/internal/jdkcatalog"].emplace_back(std::string(sv), EntryRef{i, ei});
                        } else if (ends_with(sv, ".properties")) {
                            size_t sl = sv.rfind('/');
                            std::string_view base = (sl == std::string_view::npos) ? sv : sv.substr(sl + 1);
                            if (base.find('_') == std::string_view::npos) {
                                std::string pkg = (sl == std::string_view::npos) ? std::string() : std::string(sv.substr(0, sl));
                                pkg_resources[std::move(pkg)].emplace_back(std::string(sv), EntryRef{i, ei});
                            }
                        }
                    }
                    continue;
                }
                if (is_module_info_path(sv) || starts_with(sv, "META-INF/versions/")) continue;
                sv.remove_suffix(6);
                if (sv.empty()) continue;
                classes.try_emplace(std::string(sv), EntryRef{i, ei});
            }
        }
        if (opened == 0) {
            err_out = "--jdk-home '" + jdk_home + "': failed to open any .jmod archive under jmods/";
            return false;
        }
        return true;
    }

    bool extract_class(const std::string& internal_name, ParsedClass& out) const {
        auto it = classes.find(internal_name);
        if (it == classes.end()) return false;
        const auto& za = archives[it->second.archive_idx];
        std::vector<uint8_t> raw;
        if (!za.extract_entry(za.entries()[it->second.entry_idx], raw)) return false;
        return parse_class_full(raw.data(), raw.size(), out);
    }
};

struct LoadedClassEntry {
    ParsedClass cls;
    bool is_primary = false;
    bool from_jmod = false;
};

struct LoaderState {
    const AotLoadOptions& opts;
    const AotLoadExtra& extra;
    AotProgram& out;
    std::string& err;

    LoaderState(const AotLoadOptions& o, const AotLoadExtra& ex, AotProgram& p, std::string& e)
        : opts(o), extra(ex), out(p), err(e) {}

    // std::deque preserves element pointers across on-demand .jmod push_back during RTA.
    std::deque<LoadedClassEntry> loaded_classes;
    std::unordered_map<std::string, size_t> class_index; // internal_name -> index in loaded_classes
    std::unique_ptr<JmodIndex> jmod_index;
    std::unordered_set<std::string> jmod_failed;
    std::unordered_set<std::string> jmod_res_pkgs;
    size_t jmod_loaded_count = 0;
    std::unordered_set<std::string> seen_resources;
    std::unordered_map<std::string, size_t> service_resource_idx; // "META-INF/services/X" -> index in out.resources
    std::unordered_map<std::string, std::unordered_set<std::string>> seen_service_providers;
    std::unordered_set<std::string> visited_paths, sealed_paths;
    std::queue<std::string> pending_manifest_cp;
    bool captured_primary_manifest = false;

    // Only positional or explicitly sealed JARs qualify; never promote -cp,
    // manifest Class-Path or nested AAR libraries to URL-accessible plugins.
    struct BakeInput {
        std::string label;
        std::string digest;
        size_t begin, end; // first-wins classes inserted by this archive
        std::vector<std::pair<std::string, std::string>> services;
    };
    std::vector<BakeInput> bake_inputs;
    bool baked_urls = false;
    bool baked_manifest_has_classes = false;
    bool baked_services_kept = false;
    bool saw_url_classloader = false;
    bool saw_dynamic_class_load = false;
    std::string dynamic_load_reason;

    template <typename Keep>
    void emit_baked_manifest(bool include_classes, Keep&& keep) {
        if (!out.baked_plugins.empty() && (!include_classes || baked_manifest_has_classes)) {
            if (!baked_services_kept) {
                baked_services_kept = true;
                for (const auto& jar : bake_inputs) {
                    for (const auto& entry : jar.services) keep(dot_to_slash(entry.second));
                }
            }
            return;
        }
        const size_t main = class_index.at(out.main_class);
        out.baked_plugins.clear();
        // An initial '!' distinguishes service-only seals from legacy baked
        // indexes (whose first byte is always a hex digest character).
        if (!extra.sealed_plugins.empty()) out.baked_plugins += '!';
        // NUL-delimited records: digest, plugin classes, empty, pairs of
        // (descriptor path, provider), empty. intern_cstr adds end sentinel.
        auto put = [&](std::string_view s) {
            if (s.find('\0') != std::string_view::npos) {
                err = "Invalid NUL in baked class or service name";
                return;
            }
            out.baked_plugins += s;
            out.baked_plugins += '\0';
        };
        for (const auto& jar : bake_inputs) {
            if (jar.digest.empty()) {
                err = "Cannot SHA-256 baked JARs; build mcj with OpenSSL or use --no-bake-plugins";
                return;
            }
            put(jar.digest);
            if (!extra.sealed_plugins.empty()) {
                // Never publish a blanket allowlist of all classes in this JAR.
                for (const auto& entry : jar.services) put(dot_to_slash(entry.second));
            } else if (include_classes && (main < jar.begin || main >= jar.end)) {
                for (size_t i = jar.begin; i < jar.end; ++i) put(loaded_classes[i].cls.name);
            }
            put({});
            for (const auto& [path, provider] : jar.services) {
                put(path);
                put(provider);
            }
            put({});
        }
        baked_manifest_has_classes = include_classes;
        if (!baked_services_kept) {
            baked_services_kept = true;
            // Descriptors are roots even if the service type is looked up by
            // name. Retain provider constructors and interface implementations.
            for (const auto& jar : bake_inputs) {
                for (const auto& entry : jar.services) keep(dot_to_slash(entry.second));
            }
        }
    }

    template <typename Keep>
    void maybe_retain_baked_urls(Keep&& keep) {
        if (baked_urls || !saw_url_classloader || !err.empty()) return;
        const bool allow_full = (extra.bake_mode == AotBakeMode::Explicit) || saw_dynamic_class_load;
        if (!allow_full) return;
        emit_baked_manifest(/*include_classes=*/true, keep);
        if (!err.empty()) return;
        baked_urls = true;
        const size_t main = class_index.at(out.main_class);
        size_t retained = 0;
        size_t sec_count = 0;
        std::string jar_list;
        for (const auto& jar : bake_inputs) {
            if (main >= jar.begin && main < jar.end) continue;
            ++sec_count;
            retained += (jar.end - jar.begin);
            if (sec_count <= 3) {
                if (!jar_list.empty()) jar_list += ", ";
                jar_list += jar.label;
            }
            for (size_t i = jar.begin; i < jar.end; ++i) keep(loaded_classes[i].cls.name);
        }
        if (sec_count > 3) jar_list += ", ...";
        if (extra.bake_mode == AotBakeMode::Auto && sec_count > 0) {
            std::string reason = dynamic_load_reason.empty() ? "dynamic class loading" : dynamic_load_reason;
            out.warnings.push_back(
                "baked-plugins: retaining all " + std::to_string(retained) + " class" +
                (retained == 1 ? "" : "es") + " across " + std::to_string(sec_count) +
                " secondary positional JAR" + (sec_count == 1 ? "" : "s") + " (" + jar_list +
                ") because URLClassLoader and " + reason +
                " are reachable; pass -cp instead of positional JARs or --no-bake-plugins to enable "
                "tree-shaking, or --bake-plugins to silence this warning");
        }
    }

    template <typename Keep>
    void note_bake_owner(std::string_view owner, Keep&& keep) {
        if (!extra.sealed_plugins.empty() || bake_inputs.size() < 2 ||
            extra.bake_mode == AotBakeMode::Disabled || !err.empty()) return;
        if (owner == "java/util/ServiceLoader") {
            emit_baked_manifest(/*include_classes=*/baked_manifest_has_classes, keep);
            return;
        }
        if (owner == "java/net/URLClassLoader") {
            saw_url_classloader = true;
            maybe_retain_baked_urls(keep);
        }
    }

    template <typename Keep>
    void note_bake_call(std::string_view owner, std::string_view name, std::string_view desc, Keep&& keep) {
        if (!extra.sealed_plugins.empty() || bake_inputs.size() < 2 ||
            extra.bake_mode == AotBakeMode::Disabled || !err.empty()) return;
        if (!saw_dynamic_class_load && is_dynamic_class_load_call(owner, name, desc)) {
            saw_dynamic_class_load = true;
            dynamic_load_reason = slash_to_dot(owner) + "." + std::string(name);
            maybe_retain_baked_urls(keep);
        }
        note_bake_owner(owner, keep);
    }

    const ParsedClass* load_jmod_class(const std::string& name) {
        if (!jmod_index || name.empty() || !is_jdk_module_class(name) || is_aot_intrinsic_class(name)) return nullptr;
        if (class_index.find(name) != class_index.end()) return nullptr;
        if (builtin_hierarchy().classes.count(name)) return nullptr;
        if (jmod_failed.count(name)) return nullptr;
        ParsedClass pc;
        if (!jmod_index->extract_class(name, pc)) {
            if (jmod_index->classes.count(name)) {
                jmod_failed.insert(name);
                out.warnings.push_back("failed to parse class '" + name + "' from --jdk-home jmods");
            }
            return nullptr;
        }
        if (pc.name.empty() || pc.name != name || (pc.access_flags & ACC_MODULE)) {
            jmod_failed.insert(name);
            return nullptr;
        }
        out.load_stats.total_classes_scanned++;
        ++jmod_loaded_count;
        size_t idx = loaded_classes.size();
        class_index.emplace(pc.name, idx);
        if (opts.embed_resources && !jmod_index->pkg_resources.empty()) {
            auto emit_pkg_res = [&](const std::string& pkg) {
                if (!jmod_res_pkgs.insert(pkg).second) return;
                auto rit = jmod_index->pkg_resources.find(pkg);
                if (rit == jmod_index->pkg_resources.end()) return;
                for (const auto& [rpath, ref] : rit->second) {
                    if (seen_resources.count(rpath)) continue;
                    const auto& za = jmod_index->archives[ref.archive_idx];
                    std::vector<uint8_t> raw;
                    if (za.extract_entry(za.entries()[ref.entry_idx], raw) &&
                        seen_resources.insert(rpath).second) {
                        out.resources.push_back({rpath, std::move(raw)});
                    }
                }
            };
            size_t sl = pc.name.rfind('/');
            emit_pkg_res((sl == std::string::npos) ? std::string() : pc.name.substr(0, sl));
            if (pc.name == "jdk/xml/internal/JdkCatalog") emit_pkg_res("jdk/xml/internal/jdkcatalog");
        }
        loaded_classes.push_back({std::move(pc), /*is_primary=*/false, /*from_jmod=*/true});
        return &loaded_classes[idx].cls;
    }

    void add_class(ParsedClass&& pc, bool is_primary) {
        if (pc.name.empty() || (pc.access_flags & ACC_MODULE)) return;
        out.load_stats.total_classes_scanned++;
        if (class_index.find(pc.name) != class_index.end()) return; // first-wins
        size_t idx = loaded_classes.size();
        class_index.emplace(pc.name, idx);
        loaded_classes.push_back({std::move(pc), is_primary, /*from_jmod=*/false});
    }

    void add_service_file(const std::string& resource_path, const std::vector<uint8_t>& bytes,
                          BakeInput* bake, bool from_module = false) {
        constexpr std::string_view kSvcPrefix = "META-INF/services/";
        if (!starts_with(resource_path, kSvcPrefix)) return;
        std::string svc_raw = resource_path.substr(kSvcPrefix.size());
        if (svc_raw.empty() || svc_raw.find('/') != std::string::npos) return;
        std::string svc_internal = dot_to_slash(svc_raw);

        std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        std::vector<std::string> newly_added;
        std::unordered_set<std::string> local_providers;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t nl = text.find('\n', pos);
            std::string_view line = (nl == std::string::npos)
                ? std::string_view(text).substr(pos)
                : std::string_view(text).substr(pos, nl - pos);
            pos = (nl == std::string::npos) ? text.size() : nl + 1;

            size_t hash = line.find('#');
            if (hash != std::string_view::npos) line = line.substr(0, hash);
            std::string prov = trim(line);
            if (prov.empty()) continue;
            // A provider can appear in two different URL-scoped descriptors,
            // even though the merged system registry has only one entry.
            if (bake && (extra.sealed_plugins.empty() || local_providers.insert(prov).second))
                bake->services.emplace_back(resource_path, prov);
            std::string prov_internal = dot_to_slash(prov);
            if (seen_service_providers[svc_internal].insert(prov_internal).second) {
                out.service_providers[svc_internal].push_back(prov_internal);
                newly_added.push_back(prov);
            }
        }

        // Sealed service records are part of the static registry even when
        // other resources are omitted. The system loader reads this merge.
        if (opts.embed_resources || ((bake || from_module) && !extra.sealed_plugins.empty())) {
            auto it = service_resource_idx.find(resource_path);
            if (it == service_resource_idx.end()) {
                std::string merged;
                for (const auto& p : newly_added) {
                    merged += p;
                    merged.push_back('\n');
                }
                std::vector<uint8_t> mbytes(merged.begin(), merged.end());
                service_resource_idx[resource_path] = out.resources.size();
                seen_resources.insert(resource_path);
                out.resources.push_back({resource_path, std::move(mbytes)});
            } else if (!newly_added.empty()) {
                auto& dst = out.resources[it->second].data;
                for (const auto& p : newly_added) {
                    dst.insert(dst.end(), p.begin(), p.end());
                    dst.push_back('\n');
                }
            }
        }
    }

    // The class reader skips Module attributes. Mirror jdk.compiler's four
    // `provides` declarations (java.compiler declares none), but only publish
    // a service once reached and only if this JDK ships its implementation.
    // Use the same merged system registry as JARs, not a plugin URL scope.
    void add_compiler_service(const std::string& service) {
        static constexpr std::pair<const char*, const char*> providers[] = {
            {"com/sun/tools/javac/platform/PlatformProvider", "com/sun/tools/javac/platform/JDKPlatformProvider"},
            {"javax/tools/JavaCompiler", "com/sun/tools/javac/api/JavacTool"},
            {"javax/tools/Tool", "com/sun/tools/javac/api/JavacTool"},
            {"java/util/spi/ToolProvider", "com/sun/tools/javac/main/JavacToolProvider"},
        };
        for (const auto& [iface, impl] : providers) {
            if (service != iface) continue;
            auto it = jmod_index->classes.find(impl);
            if (it == jmod_index->classes.end()) continue;
            const auto& path = jmod_index->archive_paths[it->second.archive_idx];
            if (fs::path(path).filename() != "jdk.compiler.jmod") continue;
            std::string provider = slash_to_dot(impl);
            add_service_file("META-INF/services/" + slash_to_dot(service),
                             {provider.begin(), provider.end()}, nullptr, /*from_module=*/true);
        }
    }

    void add_resource(const std::string& resource_path, std::vector<uint8_t>&& bytes, BakeInput* bake = nullptr) {
        if (resource_path.empty() || is_signature_metadata(resource_path)) return;
        if (starts_with(resource_path, "META-INF/services/") &&
            resource_path.size() > 18 &&
            resource_path.find('/', 18) == std::string::npos) {
            add_service_file(resource_path, bytes, bake);
            return;
        }
        if (!opts.embed_resources) return;
        if (seen_resources.insert(resource_path).second) {
            out.resources.push_back({resource_path, std::move(bytes)});
        }
    }

    bool load_zip_archive(const ZipArchive& za,
                          const std::string& source_path,
                          bool is_primary,
                          bool is_jmod,
                          std::vector<std::string>& manifest_cp_out,
                          BakeInput* bake = nullptr) {
        // 1. Parse META-INF/MANIFEST.MF if present (case-insensitive fallback)
        std::unordered_map<std::string, std::string> mf;
        std::vector<uint8_t> mf_bytes;
        bool has_mf = za.extract_by_name("META-INF/MANIFEST.MF", mf_bytes);
        if (!has_mf) {
            for (const auto& e : za.entries()) {
                if (iequals(e.name, "META-INF/MANIFEST.MF")) {
                    has_mf = za.extract_entry(e, mf_bytes);
                    break;
                }
            }
        }
        if (has_mf) {
            std::string_view mf_sv(reinterpret_cast<const char*>(mf_bytes.data()), mf_bytes.size());
            mf = parse_jar_manifest(mf_sv);
            if (is_primary && !mf.empty()) {
                if (!captured_primary_manifest) {
                    out.manifest_attrs = mf;
                    captured_primary_manifest = true;
                } else if (manifest_get(out.manifest_attrs, "Main-Class").empty()) {
                    std::string mc = manifest_get(mf, "Main-Class");
                    if (!mc.empty()) out.manifest_attrs["Main-Class"] = std::move(mc);
                }
            }
        }

        bool is_multi_release = iequals(manifest_get(mf, "Multi-Release"), "true");

        // 2. Resolve Multi-Release overlays within this single archive (highest version <= target wins)
        struct ResolvedEntry {
            const ZipEntry* entry = nullptr;
            int version = -1; // 0 = base, >= 9 = META-INF/versions/<N>
        };
        std::unordered_map<std::string, ResolvedEntry> selected;
        selected.reserve(za.entries().size());

        for (const auto& e : za.entries()) {
            if (e.is_directory()) continue;
            std::string p = normalize_entry_path(e.name);
            if (p.empty()) continue;

            if (is_jmod) {
                if (!starts_with(p, "classes/")) continue;
                p.erase(0, 8);
                if (p.empty()) continue;
            }

            if (starts_with(p, "META-INF/versions/")) {
                int ver = 0;
                std::string rel;
                if (is_multi_release && parse_mr_version_path(p, ver, rel) &&
                    ver <= opts.target_java_version) {
                    auto& slot = selected[rel];
                    if (ver > slot.version) {
                        slot.entry = &e;
                        slot.version = ver;
                    }
                }
                // Always skip raw META-INF/versions/* paths (unmatched versions are ignored)
                continue;
            }

            auto& slot = selected[p];
            if (slot.version < 0) {
                slot.entry = &e;
                slot.version = 0;
            }
        }

        // 3. Separate deterministic sorted lists of .class entries and resource entries
        std::vector<std::pair<std::string, const ZipEntry*>> class_entries;
        std::vector<std::pair<std::string, const ZipEntry*>> res_entries;
        for (const auto& kv : selected) {
            const std::string& logical = kv.first;
            const ZipEntry* ze = kv.second.entry;
            if (!ze) continue;
            if (ends_with(logical, ".class")) {
                if (!is_module_info_path(logical)) {
                    class_entries.push_back({logical, ze});
                }
            } else {
                res_entries.push_back({logical, ze});
            }
        }

        std::sort(class_entries.begin(), class_entries.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        std::sort(res_entries.begin(), res_entries.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });

        // 4. Extract & parse all classes in parallel, then insert in deterministic sorted order
        std::vector<ParsedClass> parsed(class_entries.size());
        std::vector<uint8_t> ok_flags(class_entries.size(), 0);
        parallel_for(class_entries.size(), [&](size_t i) {
            std::vector<uint8_t> raw;
            if (!za.extract_entry(*class_entries[i].second, raw)) return;
            if (parse_class_full(raw.data(), raw.size(), parsed[i])) {
                ok_flags[i] = 1;
            }
        });
        for (size_t i = 0; i < class_entries.size(); ++i) {
            if (ok_flags[i]) {
                add_class(std::move(parsed[i]), is_primary);
            } else {
                out.warnings.push_back("failed to parse class entry '" + class_entries[i].first +
                                       "' in " + source_path);
            }
        }

        // 5. Extract resources & META-INF/services/*
        for (const auto& re : res_entries) {
            bool is_svc = starts_with(re.first, "META-INF/services/");
            if (!opts.embed_resources && !is_svc) continue;
            if (is_signature_metadata(re.first)) continue;
            if (!is_svc && seen_resources.count(re.first)) continue;
            std::vector<uint8_t> raw;
            if (za.extract_entry(*re.second, raw)) {
                add_resource(re.first, std::move(raw), bake);
            }
        }

        // 6. Collect Manifest Class-Path relative entries
        std::string cp_val = manifest_get(mf, "Class-Path");
        if (!cp_val.empty() && !source_path.empty()) {
            fs::path base_dir = fs::path(source_path).parent_path();
            size_t pos = 0;
            while (pos < cp_val.size()) {
                while (pos < cp_val.size() && std::isspace(static_cast<unsigned char>(cp_val[pos]))) ++pos;
                size_t start = pos;
                while (pos < cp_val.size() && !std::isspace(static_cast<unsigned char>(cp_val[pos]))) ++pos;
                if (pos > start) {
                    std::string tok = url_decode(std::string_view(cp_val).substr(start, pos - start));
                    if (starts_with(tok, "file://")) tok.erase(0, 7);
                    else if (starts_with(tok, "file:")) tok.erase(0, 5);
                    if (!tok.empty()) {
                        fs::path resolved = fs::path(tok).is_absolute() ? fs::path(tok) : (base_dir / tok);
                        manifest_cp_out.push_back(resolved.string());
                    }
                }
            }
        }

        return true;
    }

    bool load_source_path(const std::string& raw_path, bool is_primary, bool strict_missing,
                          bool seal_services = false) {
        if (raw_path.empty()) return true;

        std::error_code ec;
        fs::path fp(raw_path);
        fs::path canon = fs::weakly_canonical(fp, ec);
        std::string canon_key = ec ? raw_path : canon.string();
        if (!visited_paths.insert(canon_key).second) {
            if (seal_services && !sealed_paths.count(canon_key)) {
                err = "--seal-plugins JAR also given as a positional input: " + raw_path;
                return false;
            }
            return true;
        }
        if (seal_services) sealed_paths.insert(canon_key);

        if (!fs::exists(fp, ec)) {
            if (strict_missing) {
                err = "input path does not exist: " + raw_path;
                return false;
            }
            out.warnings.push_back("skipping missing classpath entry: " + raw_path);
            return true;
        }

        if (fs::is_directory(fp, ec)) {
            std::vector<std::pair<std::string, fs::path>> class_files;
            std::vector<std::pair<std::string, fs::path>> res_files;
            for (const auto& entry : fs::recursive_directory_iterator(fp, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                fs::path rel_p = fs::relative(entry.path(), fp, ec);
                std::string rel = normalize_entry_path(rel_p.generic_string());
                if (rel.empty() || starts_with(rel, "META-INF/versions/")) continue;
                if (ends_with(rel, ".class")) {
                    if (!is_module_info_path(rel)) class_files.push_back({rel, entry.path()});
                } else {
                    res_files.push_back({rel, entry.path()});
                }
            }
            std::sort(class_files.begin(), class_files.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            std::sort(res_files.begin(), res_files.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });

            std::vector<ParsedClass> parsed(class_files.size());
            std::vector<uint8_t> ok_flags(class_files.size(), 0);
            parallel_for(class_files.size(), [&](size_t i) {
                std::vector<uint8_t> raw;
                if (!read_file_bytes(class_files[i].second.string(), raw)) return;
                if (parse_class_full(raw.data(), raw.size(), parsed[i])) ok_flags[i] = 1;
            });
            for (size_t i = 0; i < class_files.size(); ++i) {
                if (ok_flags[i]) {
                    add_class(std::move(parsed[i]), is_primary);
                } else {
                    out.warnings.push_back("failed to parse class file: " + class_files[i].second.string());
                }
            }
            for (const auto& rf : res_files) {
                if (rf.first == "META-INF/MANIFEST.MF" && is_primary && !captured_primary_manifest) {
                    std::string mf_txt;
                    if (read_file_string(rf.second.string(), mf_txt)) {
                        auto mf = parse_jar_manifest(mf_txt);
                        if (!mf.empty()) {
                            out.manifest_attrs = std::move(mf);
                            captured_primary_manifest = true;
                        }
                    }
                }
                bool is_svc = starts_with(rf.first, "META-INF/services/");
                if (!opts.embed_resources && !is_svc) continue;
                if (is_signature_metadata(rf.first)) continue;
                if (!is_svc && seen_resources.count(rf.first)) continue;
                std::vector<uint8_t> raw;
                if (read_file_bytes(rf.second.string(), raw)) {
                    add_resource(rf.first, std::move(raw));
                }
            }
            return true;
        }

        std::string low = to_lower_ascii(raw_path);
        if (ends_with(low, ".aar")) {
            ZipArchive aar;
            if (!aar.open_file(raw_path)) {
                if (strict_missing) { err = "cannot open AAR archive: " + raw_path; return false; }
                out.warnings.push_back("cannot open AAR archive: " + raw_path);
                return true;
            }
            std::vector<const ZipEntry*> embedded_jars;
            for (const auto& e : aar.entries()) {
                if (e.name == "classes.jar" || (starts_with(e.name, "libs/") && ends_with(to_lower_ascii(e.name), ".jar"))) {
                    embedded_jars.push_back(&e);
                }
            }
            std::sort(embedded_jars.begin(), embedded_jars.end(),
                      [](const ZipEntry* a, const ZipEntry* b) {
                          if (a->name == "classes.jar") return true;
                          if (b->name == "classes.jar") return false;
                          return a->name < b->name;
                      });
            for (const ZipEntry* je : embedded_jars) {
                std::vector<uint8_t> jbytes;
                if (!aar.extract_entry(*je, jbytes)) continue;
                ZipArchive jar;
                if (!jar.open_memory(std::move(jbytes))) continue;
                std::vector<std::string> nested_cp;
                load_zip_archive(jar, raw_path + "!" + je->name, is_primary, false, nested_cp);
            }
            return true;
        }

        if (ends_with(low, ".apk")) {
            ZipArchive za;
            if (!za.open_file(raw_path)) {
                if (strict_missing) { err = "cannot open APK archive: " + raw_path; return false; }
                out.warnings.push_back("cannot open APK archive: " + raw_path);
                return true;
            }
            struct ApkDexEntry {
                uint32_t index = 0;
                std::string path;
                const ZipEntry* entry = nullptr;
            };
            std::vector<ApkDexEntry> dex_entries;
            std::vector<std::pair<std::string, const ZipEntry*>> res_entries;
            std::unordered_set<std::string> seen_apk_paths;
            seen_apk_paths.reserve(za.entries().size());

            for (const auto& e : za.entries()) {
                if (e.is_directory()) continue;
                std::string p = normalize_entry_path(e.name);
                if (p.empty() || !seen_apk_paths.insert(p).second) continue;
                uint32_t dex_idx = 0;
                if (parse_apk_dex_index(p, dex_idx)) {
                    dex_entries.push_back({dex_idx, std::move(p), &e});
                } else {
                    if (is_primary && iequals(p, "META-INF/MANIFEST.MF")) {
                        std::vector<uint8_t> mf_bytes;
                        if (za.extract_entry(e, mf_bytes)) {
                            std::string_view mf_sv(reinterpret_cast<const char*>(mf_bytes.data()), mf_bytes.size());
                            auto mf = parse_jar_manifest(mf_sv);
                            if (!mf.empty()) {
                                if (!captured_primary_manifest) {
                                    out.manifest_attrs = std::move(mf);
                                    captured_primary_manifest = true;
                                } else if (manifest_get(out.manifest_attrs, "Main-Class").empty()) {
                                    std::string mc = manifest_get(mf, "Main-Class");
                                    if (!mc.empty()) out.manifest_attrs["Main-Class"] = std::move(mc);
                                }
                            }
                        }
                    }
                    res_entries.push_back({std::move(p), &e});
                }
            }

            std::sort(dex_entries.begin(), dex_entries.end(),
                      [](const ApkDexEntry& a, const ApkDexEntry& b) { return a.index < b.index; });
            std::sort(res_entries.begin(), res_entries.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });

            for (const auto& de : dex_entries) {
                std::vector<uint8_t> dex_bytes;
                if (!za.extract_entry(*de.entry, dex_bytes)) {
                    if (strict_missing) {
                        err = "failed to extract DEX entry '" + de.path + "' from APK: " + raw_path;
                        return false;
                    }
                    out.warnings.push_back("failed to extract DEX entry '" + de.path + "' from APK: " + raw_path);
                    continue;
                }
                std::vector<ParsedClass> dex_classes;
                std::string dex_err;
                if (!parse_dex_classes(dex_bytes.data(), dex_bytes.size(), dex_classes, dex_err)) {
                    if (strict_missing) {
                        err = "failed to parse DEX entry '" + de.path + "' in " + raw_path + ": " + dex_err;
                        return false;
                    }
                    out.warnings.push_back("failed to parse DEX entry '" + de.path + "' in " + raw_path + ": " + dex_err);
                    continue;
                }
                for (auto& pc : dex_classes) {
                    add_class(std::move(pc), is_primary);
                }
            }

            for (const auto& re : res_entries) {
                bool is_svc = starts_with(re.first, "META-INF/services/");
                if (!opts.embed_resources && !is_svc) continue;
                if (is_signature_metadata(re.first)) continue;
                if (!is_svc && seen_resources.count(re.first)) continue;
                std::vector<uint8_t> raw;
                if (za.extract_entry(*re.second, raw)) {
                    add_resource(re.first, std::move(raw));
                }
            }
            return true;
        }

        if (ends_with(low, ".dex")) {
            std::vector<uint8_t> raw;
            if (!read_file_bytes(raw_path, raw)) {
                if (strict_missing) { err = "cannot read DEX file: " + raw_path; return false; }
                out.warnings.push_back("cannot read DEX file: " + raw_path);
                return true;
            }
            std::vector<ParsedClass> dex_classes;
            std::string dex_err;
            if (!parse_dex_classes(raw.data(), raw.size(), dex_classes, dex_err)) {
                if (strict_missing) {
                    err = "failed to parse DEX file '" + raw_path + "': " + dex_err;
                    return false;
                }
                out.warnings.push_back("failed to parse DEX file '" + raw_path + "': " + dex_err);
                return true;
            }
            for (auto& pc : dex_classes) {
                add_class(std::move(pc), is_primary);
            }
            return true;
        }

        if (ends_with(low, ".jar") || ends_with(low, ".zip") || ends_with(low, ".jmod")) {
            ZipArchive za;
            if (!za.open_file(raw_path)) {
                if (strict_missing) { err = "cannot open archive: " + raw_path; return false; }
                out.warnings.push_back("cannot open archive: " + raw_path);
                return true;
            }
            std::vector<std::string> manifest_cp;
            BakeInput* bake = nullptr;
            if (seal_services || (extra.sealed_plugins.empty() && is_primary && opts.bake_plugins &&
                extra.bake_mode != AotBakeMode::Disabled && opts.inputs.size() > 1 && ends_with(low, ".jar"))) {
                bake = &bake_inputs.emplace_back();
                bake->label = fs::path(raw_path).filename().string();
                if (bake->label.empty()) bake->label = raw_path;
                bake->digest = bytes_sha256_hex(za.bytes().data(), za.bytes().size());
                bake->begin = loaded_classes.size();
            }
            load_zip_archive(za, raw_path, is_primary, ends_with(low, ".jmod"), manifest_cp, bake);
            if (bake) bake->end = loaded_classes.size();
            // Defer manifest Class-Path entries so all explicit primary CLI inputs are loaded first
            for (auto& dep : manifest_cp) {
                pending_manifest_cp.push(std::move(dep));
            }
            return true;
        }

        // Individual .class (or raw DEX magic) file
        std::vector<uint8_t> raw;
        if (!read_file_bytes(raw_path, raw)) {
            if (strict_missing) { err = "cannot read file: " + raw_path; return false; }
            out.warnings.push_back("cannot read file: " + raw_path);
            return true;
        }
        if (is_dex_magic(raw.data(), raw.size())) {
            std::vector<ParsedClass> dex_classes;
            std::string dex_err;
            if (!parse_dex_classes(raw.data(), raw.size(), dex_classes, dex_err)) {
                if (strict_missing) {
                    err = "failed to parse DEX file '" + raw_path + "': " + dex_err;
                    return false;
                }
                out.warnings.push_back("failed to parse DEX file '" + raw_path + "': " + dex_err);
                return true;
            }
            for (auto& pc : dex_classes) {
                add_class(std::move(pc), is_primary);
            }
            return true;
        }
        ParsedClass pc;
        if (!parse_class_full(raw.data(), raw.size(), pc)) {
            if (strict_missing) { err = "failed to parse classfile: " + raw_path; return false; }
            out.warnings.push_back("failed to parse classfile: " + raw_path);
            return true;
        }
        add_class(std::move(pc), is_primary);
        return true;
    }

    // Expand a classpath specification (colon-separated, supporting Java "dir/*" JAR wildcards)
    void expand_classpath_spec(const std::string& spec, std::vector<std::string>& out_paths) {
        for (const auto& raw_part : split_string(spec, ':')) {
            std::string part = trim(raw_part);
            if (part.empty()) continue;
            if (part == "*" || ends_with(part, "/*")) {
                fs::path dir = (part == "*") ? fs::path(".") : fs::path(part.substr(0, part.size() - 2));
                std::error_code ec;
                if (fs::is_directory(dir, ec)) {
                    std::vector<std::string> jars;
                    for (const auto& entry : fs::directory_iterator(dir, ec)) {
                        if (!entry.is_regular_file(ec)) continue;
                        std::string p = entry.path().string();
                        if (ends_with(to_lower_ascii(p), ".jar")) jars.push_back(std::move(p));
                    }
                    std::sort(jars.begin(), jars.end());
                    for (auto& j : jars) out_paths.push_back(std::move(j));
                } else {
                    out.warnings.push_back("wildcard classpath directory not found: " + dir.string());
                }
            } else {
                out_paths.push_back(std::move(part));
            }
        }
    }

    std::string detect_main_class() const {
        if (!opts.main_class.empty()) return dot_to_slash(trim(opts.main_class));
        std::string mf_main = manifest_get(out.manifest_attrs, "Main-Class");
        if (!mf_main.empty()) return dot_to_slash(trim(mf_main));

        auto has_main = [](const ParsedClass& c, bool require_public) -> bool {
            for (const auto& m : c.methods) {
                if (m.name == "main" && m.descriptor == "([Ljava/lang/String;)V" &&
                    (m.access_flags & ACC_STATIC) &&
                    (!require_public || (m.access_flags & ACC_PUBLIC))) {
                    return true;
                }
            }
            return false;
        };

        // Prefer public static main in primary inputs, then any static main in primary, then anywhere.
        for (const auto& e : loaded_classes) {
            if (e.is_primary && has_main(e.cls, true)) return e.cls.name;
        }
        for (const auto& e : loaded_classes) {
            if (e.is_primary && has_main(e.cls, false)) return e.cls.name;
        }
        for (const auto& e : loaded_classes) {
            if (has_main(e.cls, true)) return e.cls.name;
        }
        for (const auto& e : loaded_classes) {
            if (has_main(e.cls, false)) return e.cls.name;
        }
        return "";
    }

    // Class-level whole-program reachability (when shake_methods == false).
    // Keeps every class referenced by any method/field/CP/annotation/super/interface of a reachable class.
    void tree_shake_classes() {
        std::unordered_set<std::string> reachable;
        std::unordered_set<std::string> triggered_services;
        std::queue<std::string> worklist;

        std::function<void(const std::string&)> mark;
        auto trigger_services = [&](const std::string& cls_name) {
            if (cls_name.empty() || !triggered_services.insert(cls_name).second) return;
            if (jmod_index) add_compiler_service(cls_name);
            auto it = out.service_providers.find(cls_name);
            if (it != out.service_providers.end()) {
                std::vector<std::string> providers = it->second;
                for (const auto& prov : providers) mark(prov);
            }
        };

        mark = [&](const std::string& cls_name) {
            if (cls_name.empty()) return;
            trigger_services(cls_name);
            if (class_index.find(cls_name) == class_index.end()) {
                if (!jmod_index || !load_jmod_class(cls_name)) return;
            }
            if (reachable.insert(cls_name).second) {
                worklist.push(cls_name);
            }
        };

        // Explicit service roots are independent of the host's visible calls.
        if (!extra.sealed_plugins.empty()) emit_baked_manifest(false, mark);
        // Seed roots: main_class + --keep patterns
        if (!out.main_class.empty()) mark(out.main_class);
        for (const auto& pat : opts.keep_patterns) {
            const size_t cur_n = loaded_classes.size();
            for (size_t i = 0; i < cur_n; ++i) {
                if (match_keep_pattern(pat, loaded_classes[i].cls.name)) mark(loaded_classes[i].cls.name);
            }
        }
        const auto keep_anno_descs = build_keep_anno_set(opts.keep_annotations);
        if (!keep_anno_descs.empty()) {
            const size_t cur_n = loaded_classes.size();
            for (size_t i = 0; i < cur_n; ++i) {
                const auto& c = loaded_classes[i].cls;
                bool matched = has_keep_annotation(c.annotations, keep_anno_descs);
                if (!matched) {
                    for (const auto& f : c.fields) {
                        if (has_keep_annotation(f.annotations, keep_anno_descs)) { matched = true; break; }
                    }
                }
                if (!matched) {
                    for (const auto& m : c.methods) {
                        if (has_keep_annotation(m.annotations, keep_anno_descs)) { matched = true; break; }
                    }
                }
                if (matched) mark(c.name);
            }
        }
        if (jmod_index && !opts.keep_patterns.empty()) {
            const auto& bclasses = builtin_hierarchy().classes;
            std::vector<std::string> matched;
            for (const auto& kv : jmod_index->classes) {
                if (bclasses.count(kv.first) || !is_jdk_module_class(kv.first)) continue;
                for (const auto& pat : opts.keep_patterns) {
                    if (match_keep_pattern(pat, kv.first)) {
                        matched.push_back(kv.first);
                        break;
                    }
                }
            }
            std::sort(matched.begin(), matched.end());
            for (const auto& cn : matched) mark(cn);
        }

        bool jni_reachable = false;
        auto keep_jni_callbacks = [&]() {
            if (jni_reachable) return;
            jni_reachable = true;
            const size_t n = loaded_classes.size();
            for (size_t i = 0; i < n; ++i) {
                if (loaded_classes[i].is_primary) {
                    std::string nm = loaded_classes[i].cls.name;
                    mark(nm);
                }
            }
        };
        while (!worklist.empty()) {
            std::string cur_name = std::move(worklist.front());
            worklist.pop();

            trigger_services(cur_name);

            auto idx_it = class_index.find(cur_name);
            if (idx_it == class_index.end()) continue;
            const auto& entry_ref = loaded_classes[idx_it->second];
            const ParsedClass& c = entry_ref.cls;
            const bool is_jmod_cls = entry_ref.from_jmod;

            mark(c.super_name);
            for (const auto& iface : c.interfaces) mark(iface);
            if (c.enclosing_method.present) mark(c.enclosing_method.class_name);
            mark(c.nest_host);

            bool uses_reflection_lookup = false;
            for (size_t i = 1; i < c.cp.size(); ++i) {
                const auto& e = c.cp[i];
                if (e.tag == CP_CLASS) {
                    std::string cn = extract_class_from_cp_class(c.cp_utf8(e.idx1));
                    if (!is_jmod_cls) note_bake_owner(cn, mark);
                    mark(cn);
                    if (!is_jmod_cls && (cn == "java/lang/Class" || cn == "java/lang/ClassLoader")) {
                        uses_reflection_lookup = true;
                    }
                } else if (e.tag == CP_METHODREF || e.tag == CP_INTERFACE_METHODREF) {
                    auto ref = c.cp_member_ref(static_cast<uint16_t>(i));
                    if (ref.valid() && !is_jmod_cls) {
                        note_bake_call(ref.owner, ref.name, ref.desc, mark);
                        if (!jni_reachable && e.tag == CP_METHODREF &&
                            aot_jni_loader(ref.owner, ref.name, ref.desc)) {
                            keep_jni_callbacks();
                        }
                    }
                } else if (e.tag == CP_NAME_AND_TYPE) {
                    for_each_desc_class(c.cp_utf8(e.idx2), mark);
                } else if (e.tag == CP_METHOD_TYPE) {
                    for_each_desc_class(c.cp_utf8(e.idx1), mark);
                }
            }

            if (uses_reflection_lookup) {
                for (size_t i = 1; i < c.cp.size(); ++i) {
                    if (c.cp[i].tag == CP_STRING) {
                        std::string cand = dot_to_slash(c.cp_utf8(c.cp[i].idx1));
                        if (!jmod_index || class_index.find(cand) != class_index.end()) {
                            mark(cand);
                        }
                    }
                }
            }

            for (const auto& a : c.annotations) for_each_anno_class(a, mark);
            for (const auto& f : c.fields) {
                for_each_desc_class(f.descriptor, mark);
                for (const auto& a : f.annotations) for_each_anno_class(a, mark);
            }
            for (const auto& rc : c.record_components) {
                for_each_desc_class(rc.descriptor, mark);
                for (const auto& a : rc.annotations) for_each_anno_class(a, mark);
            }
            for (const auto& m : c.methods) {
                if ((m.access_flags & ACC_NATIVE) && !is_jmod_cls) keep_jni_callbacks();
                for_each_desc_class(m.descriptor, mark);
                for (const auto& ex : m.thrown_exceptions) mark(ex);
                for (const auto& eh : m.code.exceptions) mark(eh.catch_type);
                for (const auto& a : m.annotations) for_each_anno_class(a, mark);
                for (const auto& pa : m.param_annotations) {
                    for (const auto& a : pa) for_each_anno_class(a, mark);
                }
                if (m.has_annotation_default) for_each_anno_value_class(m.annotation_default, mark);
            }
        }

        // Preserve deterministic load order
        out.classes.reserve(reachable.size());
        for (auto& e : loaded_classes) {
            if (reachable.count(e.cls.name)) {
                if (e.from_jmod && extra.jmod_classes_out) {
                    extra.jmod_classes_out->insert(e.cls.name);
                }
                out.classes.push_back(std::move(e.cls));
            }
        }
        out.load_stats.classes_kept = out.classes.size();
        out.load_stats.classes_pruned = loaded_classes.size() - out.classes.size();
    }

    // Builtin class hierarchy loaded once from mcj_rt_builtins.def so RTA subtype checks
    // cross JDK/runtime classes (e.g. AbstractQueue -> Queue, AbstractList -> List).
    struct BuiltinHierarchy {
        std::unordered_set<std::string> classes;
        std::unordered_map<std::string, std::string> super_of;
        std::unordered_map<std::string, std::vector<std::string>> ifaces_of;
    };

    static const BuiltinHierarchy& builtin_hierarchy() {
        static const BuiltinHierarchy h = []() {
            BuiltinHierarchy bh;
#if __has_include("native/runtime/mcj_rt_builtins.def")
#define MCJ_BUILTIN_CLASS(iname, cstruct, cisym, sup, allocfn) \
    do { bh.classes.emplace(iname); const char* s_ = (sup); if (s_ && s_[0] != '\0') bh.super_of[iname] = s_; } while (0);
#define MCJ_BUILTIN_IFACE(iname, iface) \
    do { bh.ifaces_of[iname].emplace_back(iface); } while (0);
#define MCJ_BUILTIN_METHOD(owner, name, desc, cppfn, flags)
#define MCJ_BUILTIN_SFIELD(owner, name, desc, expr)
#define MCJ_BUILTIN_FIELD(owner, name, desc, getter, setter)
#include "native/runtime/mcj_rt_builtins.def"
#undef MCJ_BUILTIN_CLASS
#undef MCJ_BUILTIN_IFACE
#undef MCJ_BUILTIN_METHOD
#undef MCJ_BUILTIN_SFIELD
#undef MCJ_BUILTIN_FIELD
#endif
            return bh;
        }();
        return h;
    }

    // Method-level Rapid Type Analysis (when shake_methods == true).
    // Uses dense integer node/signature IDs, memoized ancestor sets, inverted
    // instantiated/dispatch indexes, 256-bit runtime-hook masks, and default-method
    // existence flags to stay near-linear even on 6,500+-class JARs like d8.jar/r8.jar.
    void tree_shake_methods_rta(bool keep_all_non_jmod = false) {
        const BuiltinHierarchy& builtins = builtin_hierarchy();
        const bool track_callers = (jmod_index != nullptr && extra.jmod_native_callers_out != nullptr);
        const auto keep_anno_descs = build_keep_anno_set(opts.keep_annotations);

        static constexpr uint32_t kInvalidId = 0xFFFFFFFFU;
        static constexpr std::pair<const char*, const char*> kRuntimeHooks[] = {
            // Object / Comparable / Comparator / Runnable / Closeable / Iterable / Iterator / CharSequence
            {"toString", "()Ljava/lang/String;"},
            {"equals", "(Ljava/lang/Object;)Z"},
            {"hashCode", "()I"},
            {"clone", "()Ljava/lang/Object;"},
            {"compareTo", "(Ljava/lang/Object;)I"},
            {"compare", "(Ljava/lang/Object;Ljava/lang/Object;)I"},
            {"run", "()V"},
            {"close", "()V"},
            {"iterator", "()Ljava/util/Iterator;"},
            {"hasNext", "()Z"},
            {"next", "()Ljava/lang/Object;"},
            {"length", "()I"},
            {"charAt", "(I)C"},
            {"finalize", "()V"},
            // java.util.function.* hooks (object + primitive SAMs)
            {"apply", "(Ljava/lang/Object;)Ljava/lang/Object;"},
            {"apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"},
            {"apply", "(I)Ljava/lang/Object;"},
            {"apply", "(J)Ljava/lang/Object;"},
            {"apply", "(D)Ljava/lang/Object;"},
            {"applyAsInt", "(I)I"},
            {"applyAsInt", "(II)I"},
            {"applyAsInt", "(Ljava/lang/Object;)I"},
            {"applyAsInt", "(J)I"},
            {"applyAsInt", "(D)I"},
            {"applyAsLong", "(J)J"},
            {"applyAsLong", "(JJ)J"},
            {"applyAsLong", "(Ljava/lang/Object;)J"},
            {"applyAsLong", "(I)J"},
            {"applyAsLong", "(D)J"},
            {"applyAsDouble", "(D)D"},
            {"applyAsDouble", "(DD)D"},
            {"applyAsDouble", "(Ljava/lang/Object;)D"},
            {"applyAsDouble", "(I)D"},
            {"applyAsDouble", "(J)D"},
            {"test", "(Ljava/lang/Object;)Z"},
            {"test", "(I)Z"},
            {"test", "(J)Z"},
            {"test", "(D)Z"},
            {"accept", "(Ljava/lang/Object;)V"},
            {"accept", "(Ljava/lang/Object;Ljava/lang/Object;)V"},
            {"accept", "(I)V"},
            {"accept", "(J)V"},
            {"accept", "(D)V"},
            {"accept", "(Ljava/lang/Object;I)V"},
            {"accept", "(Ljava/lang/Object;J)V"},
            {"accept", "(Ljava/lang/Object;D)V"},
            {"get", "()Ljava/lang/Object;"},
            {"getAsInt", "()I"},
            {"getAsLong", "()J"},
            {"getAsDouble", "()D"},
            {"getAsBoolean", "()Z"},
            // java.util.LinkedHashMap hook
            {"removeEldestEntry", "(Ljava/util/Map$Entry;)Z"},
            // java.util.stream.Collector hooks (invoked via McjMethodInfo::invoke)
            {"supplier", "()Ljava/util/function/Supplier;"},
            {"accumulator", "()Ljava/util/function/BiConsumer;"},
            {"combiner", "()Ljava/util/function/BinaryOperator;"},
            {"finisher", "()Ljava/util/function/Function;"},
            {"characteristics", "()Ljava/util/Set;"},
            // java.util.List / Collection / AbstractQueue hooks (invoked via McjMethodInfo::invoke)
            {"size", "()I"},
            {"get", "(I)Ljava/lang/Object;"},
            {"add", "(ILjava/lang/Object;)V"},
            {"offer", "(Ljava/lang/Object;)Z"},
            {"poll", "()Ljava/lang/Object;"},
            {"peek", "()Ljava/lang/Object;"},
            // java.util.ListResourceBundle / ResourceBundle / java.time / java.nio.file hooks
            {"getContents", "()[[Ljava/lang/Object;"},
            {"handleGetObject", "(Ljava/lang/String;)Ljava/lang/Object;"},
            {"handleKeySet", "()Ljava/util/Set;"},
            {"isDurationEstimated", "()Z"},
            {"getDuration", "()Ljava/time/Duration;"},
            {"accept", "(Ljava/lang/Object;)Z"},
            {"preVisitDirectory", "(Ljava/lang/Object;Ljava/nio/file/attribute/BasicFileAttributes;)Ljava/nio/file/FileVisitResult;"},
            {"visitFile", "(Ljava/lang/Object;Ljava/nio/file/attribute/BasicFileAttributes;)Ljava/nio/file/FileVisitResult;"},
            {"visitFileFailed", "(Ljava/lang/Object;Ljava/io/IOException;)Ljava/nio/file/FileVisitResult;"},
            {"postVisitDirectory", "(Ljava/lang/Object;Ljava/io/IOException;)Ljava/nio/file/FileVisitResult;"},
            // java.util.concurrent.Callable / PrivilegedAction / ThreadLocal hooks
            {"call", "()Ljava/lang/Object;"},
            {"run", "()Ljava/lang/Object;"},
            {"initialValue", "()Ljava/lang/Object;"},
            {"newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;"},
            {"rejectedExecution", "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V"},
            {"done", "()V"},
            // java.io.FilenameFilter hook
            {"accept", "(Ljava/io/File;Ljava/lang/String;)Z"},
            // java.lang.Number hooks
            {"intValue", "()I"},
            {"longValue", "()J"},
            {"floatValue", "()F"},
            {"doubleValue", "()D"},
            // java.io.InputStream / OutputStream / Reader / Writer hooks
            {"read", "()I"},
            {"read", "([BII)I"},
            {"read", "([CII)I"},
            {"skip", "(J)J"},
            {"available", "()I"},
            {"mark", "(I)V"},
            {"reset", "()V"},
            {"markSupported", "()Z"},
            {"ready", "()Z"},
            {"write", "(I)V"},
            {"write", "([BII)V"},
            {"write", "([CII)V"},
            {"write", "(Ljava/lang/String;II)V"},
            {"flush", "()V"},
            // java.util.Random hook
            {"next", "(I)I"},
            // java.util.Spliterator / Iterable / ListIterator / List / Map / Map$Entry / Readable hooks
            {"tryAdvance", "(Ljava/util/function/Consumer;)Z"},
            {"trySplit", "()Ljava/util/Spliterator;"},
            {"forEachRemaining", "(Ljava/util/function/Consumer;)V"},
            {"spliterator", "()Ljava/util/Spliterator;"},
            {"estimateSize", "()J"},
            {"characteristics", "()I"},
            {"listIterator", "(I)Ljava/util/ListIterator;"},
            {"listIterator", "()Ljava/util/ListIterator;"},
            {"subList", "(II)Ljava/util/List;"},
            {"add", "(Ljava/lang/Object;)Z"},
            {"remove", "()V"},
            {"hasPrevious", "()Z"},
            {"previous", "()Ljava/lang/Object;"},
            {"nextIndex", "()I"},
            {"previousIndex", "()I"},
            {"set", "(Ljava/lang/Object;)V"},
            {"add", "(Ljava/lang/Object;)V"},
            {"set", "(ILjava/lang/Object;)Ljava/lang/Object;"},
            {"remove", "(I)Ljava/lang/Object;"},
            {"removeRange", "(II)V"},
            {"entrySet", "()Ljava/util/Set;"},
            {"get", "(Ljava/lang/Object;)Ljava/lang/Object;"},
            {"put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"},
            {"remove", "(Ljava/lang/Object;)Ljava/lang/Object;"},
            {"containsKey", "(Ljava/lang/Object;)Z"},
            {"getKey", "()Ljava/lang/Object;"},
            {"getValue", "()Ljava/lang/Object;"},
            {"setValue", "(Ljava/lang/Object;)Ljava/lang/Object;"},
            {"comparator", "()Ljava/util/Comparator;"},
            // Proxy invokes handlers from native code, not an invokeinterface instruction.
            {"invoke", "(Ljava/lang/Object;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;"},
            {"read", "(Ljava/nio/CharBuffer;)I"},
        };
        static constexpr size_t kNumHooks = sizeof(kRuntimeHooks) / sizeof(kRuntimeHooks[0]);
        static constexpr size_t kMaxHooks = 256;
        static constexpr size_t kHookWords = kMaxHooks / 64;
        static_assert(kNumHooks <= kMaxHooks, "HookBits supports up to 256 hooks");

        struct HookBits {
            uint64_t w[kHookWords] = {};
            void set(size_t b) { w[b >> 6] |= (uint64_t(1) << (b & 63)); }
            void or_with(const HookBits& o) {
                for (size_t i = 0; i < kHookWords; ++i) w[i] |= o.w[i];
            }
        };

        struct SvPair {
            std::string_view name;
            std::string_view desc;
            bool operator==(const SvPair& o) const { return name == o.name && desc == o.desc; }
        };
        struct SvPairHash {
            size_t operator()(const SvPair& p) const {
                uint64_t h = fnv1a_64(p.name);
                h ^= 0x9e3779b97f4a7c15ULL;
                return static_cast<size_t>(fnv1a_64(p.desc, h));
            }
        };

        struct NodeInfo {
            std::string name;
            const ParsedClass* pc = nullptr;
            uint32_t super_id = kInvalidId;
            uint32_t pkg_id = 0;
            std::vector<uint32_t> iface_ids;
            std::vector<std::pair<uint32_t, const ParsedMethod*>> methods_by_sig;
            std::vector<uint32_t> all_ancestors; // sorted, unique, includes self + java/lang/Object
            std::vector<uint32_t> default_iface_ancestors; // loaded interfaces declaring any default method
            HookBits own_hooks;
            HookBits anc_hooks;
            bool ancestors_ready = false;
            bool is_reachable = false;
            bool is_instantiated = false;
            bool from_jmod = false;
            bool jmod_checked = false;
            bool builtin_edges_ready = false;
            std::vector<uint32_t> instantiated_subtypes;
            std::vector<uint32_t> dispatched_sigs;
        };

        std::vector<NodeInfo> nodes;
        nodes.reserve(loaded_classes.size() + 512);
        std::vector<uint8_t> iface_has_any_default;
        iface_has_any_default.reserve(loaded_classes.size() + 512);
        std::vector<uint32_t> vis_stamp;
        vis_stamp.reserve(loaded_classes.size() + 512);
        std::vector<uint8_t> forname_seeded;
        forname_seeded.reserve(loaded_classes.size() + 512);
        std::unordered_map<std::string, uint32_t> node_id_map;
        node_id_map.reserve(loaded_classes.size() * 2 + 512);

        std::unordered_map<std::string, uint32_t> pkg_map;
        auto get_pkg_id = [&](std::string_view cls) -> uint32_t {
            size_t slash = cls.rfind('/');
            std::string pkg(slash == std::string_view::npos ? std::string_view{} : cls.substr(0, slash));
            auto [it, inserted] = pkg_map.emplace(std::move(pkg), static_cast<uint32_t>(pkg_map.size()));
            return it->second;
        };

        auto ensure_node = [&](const std::string& name) -> uint32_t {
            auto it = node_id_map.find(name);
            if (it != node_id_map.end()) return it->second;
            uint32_t id = static_cast<uint32_t>(nodes.size());
            node_id_map.emplace(name, id);
            NodeInfo ni;
            ni.name = name;
            ni.pkg_id = get_pkg_id(name);
            nodes.push_back(std::move(ni));
            iface_has_any_default.push_back(0);
            vis_stamp.push_back(0);
            forname_seeded.push_back(0);
            return id;
        };

        // Pre-populate node 0 as java/lang/Object and all loaded classes first (preserving order)
        const uint32_t obj_id = ensure_node("java/lang/Object");
        for (const auto& e : loaded_classes) {
            uint32_t id = ensure_node(e.cls.name);
            nodes[id].pc = &e.cls;
        }
        // Register hierarchy edges for loaded classes and transitively reachable builtins
        std::vector<uint32_t> init_queue;
        init_queue.reserve(nodes.size());
        for (uint32_t id = 0; id < nodes.size(); ++id) init_queue.push_back(id);
        for (size_t qi = 0; qi < init_queue.size(); ++qi) {
            uint32_t id = init_queue[qi];
            size_t prev_sz = nodes.size();
            if (nodes[id].pc) {
                const ParsedClass* pc = nodes[id].pc;
                uint32_t sup = pc->super_name.empty() ? kInvalidId : ensure_node(pc->super_name);
                std::vector<uint32_t> ifcs;
                ifcs.reserve(pc->interfaces.size());
                for (const auto& iname : pc->interfaces) {
                    ifcs.push_back(ensure_node(iname));
                }
                nodes[id].super_id = sup;
                nodes[id].iface_ids = std::move(ifcs);
            } else {
                std::string nm = nodes[id].name;
                uint32_t sup = kInvalidId;
                if (auto sit = builtins.super_of.find(nm); sit != builtins.super_of.end()) {
                    sup = ensure_node(sit->second);
                }
                std::vector<uint32_t> ifcs;
                if (auto iit = builtins.ifaces_of.find(nm); iit != builtins.ifaces_of.end()) {
                    ifcs.reserve(iit->second.size());
                    for (const auto& iname : iit->second) ifcs.push_back(ensure_node(iname));
                }
                nodes[id].super_id = sup;
                nodes[id].iface_ids = std::move(ifcs);
                nodes[id].builtin_edges_ready = true;
            }
            for (size_t nid = prev_sz; nid < nodes.size(); ++nid) {
                init_queue.push_back(static_cast<uint32_t>(nid));
            }
        }

        auto populate_builtin_edges = [&](uint32_t start_id) {
            if (start_id == kInvalidId || nodes[start_id].pc || nodes[start_id].builtin_edges_ready) return;
            std::vector<uint32_t> bq{start_id};
            for (size_t qi = 0; qi < bq.size(); ++qi) {
                uint32_t id = bq[qi];
                if (nodes[id].pc || nodes[id].builtin_edges_ready) continue;
                nodes[id].builtin_edges_ready = true;
                std::string nm = nodes[id].name;
                if (!builtins.classes.count(nm)) continue;
                size_t prev_sz = nodes.size();
                uint32_t sup = kInvalidId;
                if (auto sit = builtins.super_of.find(nm); sit != builtins.super_of.end()) {
                    sup = ensure_node(sit->second);
                }
                std::vector<uint32_t> ifcs;
                if (auto iit = builtins.ifaces_of.find(nm); iit != builtins.ifaces_of.end()) {
                    ifcs.reserve(iit->second.size());
                    for (const auto& iname : iit->second) ifcs.push_back(ensure_node(iname));
                }
                nodes[id].super_id = sup;
                nodes[id].iface_ids = std::move(ifcs);
                for (size_t nid = prev_sz; nid < nodes.size(); ++nid) bq.push_back(static_cast<uint32_t>(nid));
            }
        };

        auto find_node = [&](const std::string& name) -> uint32_t {
            auto it = node_id_map.find(name);
            return (it == node_id_map.end()) ? kInvalidId : it->second;
        };

        // Intern all method signatures into dense uint32_t IDs.
        // std::deque keeps element addresses stable across push_back so SvPair views remain valid.
        std::deque<std::pair<std::string, std::string>> sig_table;
        std::unordered_map<SvPair, uint32_t, SvPairHash> sig_to_id;
        sig_to_id.reserve(nodes.size() * 8 + 256);
        std::vector<uint8_t> sig_has_default;
        std::vector<int16_t> sig_hook_idx;

        auto intern_sig = [&](const std::string& name, const std::string& desc) -> uint32_t {
            auto it = sig_to_id.find(SvPair{name, desc});
            if (it != sig_to_id.end()) return it->second;
            uint32_t id = static_cast<uint32_t>(sig_table.size());
            sig_table.emplace_back(name, desc);
            sig_to_id.emplace(SvPair{sig_table.back().first, sig_table.back().second}, id);
            sig_has_default.push_back(0);
            sig_hook_idx.push_back(-1);
            return id;
        };
        auto find_sig = [&](std::string_view name, std::string_view desc) -> uint32_t {
            auto it = sig_to_id.find(SvPair{name, desc});
            return (it == sig_to_id.end()) ? kInvalidId : it->second;
        };

        // Register all kRuntimeHooks signatures first
        uint32_t hook_sig_ids[kNumHooks];
        for (size_t h = 0; h < kNumHooks; ++h) {
            hook_sig_ids[h] = intern_sig(kRuntimeHooks[h].first, kRuntimeHooks[h].second);
            sig_hook_idx[hook_sig_ids[h]] = static_cast<int16_t>(h);
        }
        const uint32_t sig_clinit = intern_sig("<clinit>", "()V");
        const uint32_t sig_init_void = intern_sig("<init>", "()V");
        const uint32_t sig_main = intern_sig("main", "([Ljava/lang/String;)V");

        // Index every loaded class's declared methods (keeping first occurrence on duplicates)
        // and track which signatures have any default interface implementation.
        auto index_node_methods = [&](uint32_t id) {
            const ParsedClass* pc = nodes[id].pc;
            if (!pc) return;
            bool is_ifc = (pc->access_flags & ACC_INTERFACE) != 0;
            auto& mlist = nodes[id].methods_by_sig;
            mlist.clear();
            mlist.reserve(pc->methods.size());
            for (const auto& m : pc->methods) {
                uint32_t sid = intern_sig(m.name, m.descriptor);
                mlist.emplace_back(sid, &m);
                if (is_ifc && !(m.access_flags & (ACC_STATIC | ACC_PRIVATE | ACC_ABSTRACT))) {
                    sig_has_default[sid] = 1;
                    iface_has_any_default[id] = 1;
                }
                int16_t hidx = sig_hook_idx[sid];
                if (hidx >= 0 && !(m.access_flags & (ACC_STATIC | ACC_PRIVATE))) {
                    nodes[id].own_hooks.set(static_cast<size_t>(hidx));
                }
            }
            std::stable_sort(mlist.begin(), mlist.end(),
                             [](const auto& a, const auto& b) { return a.first < b.first; });
            // Keep only the first method for any duplicate sig_id (matching linear scan semantics)
            size_t wr = 0;
            for (size_t rd = 0; rd < mlist.size(); ++rd) {
                if (wr == 0 || mlist[rd].first != mlist[wr - 1].first) {
                    mlist[wr++] = mlist[rd];
                }
            }
            mlist.resize(wr);
        };
        for (uint32_t id = 0; id < nodes.size(); ++id) {
            index_node_methods(id);
        }

        auto maybe_load_jmod_node = [&](uint32_t id) {
            if (!jmod_index || id == kInvalidId) return;
            if (nodes[id].pc || nodes[id].jmod_checked) return;
            nodes[id].jmod_checked = true;
            std::string name = nodes[id].name;
            if (builtins.classes.count(name) || !is_jdk_module_class(name)) {
                populate_builtin_edges(id);
                return;
            }
            const ParsedClass* pc = load_jmod_class(name);
            if (!pc) return;
            nodes[id].pc = pc;
            nodes[id].from_jmod = true;
            index_node_methods(id);
            uint32_t sup = pc->super_name.empty() ? kInvalidId : ensure_node(pc->super_name);
            std::vector<uint32_t> ifcs;
            ifcs.reserve(pc->interfaces.size());
            for (const auto& iname : pc->interfaces) ifcs.push_back(ensure_node(iname));
            nodes[id].super_id = sup;
            nodes[id].iface_ids = std::move(ifcs);
        };

        auto resolve_or_load_node = [&](const std::string& name, bool include_builtins = false) -> uint32_t {
            uint32_t id = find_node(name);
            if (id != kInvalidId) {
                if (jmod_index && !nodes[id].pc) maybe_load_jmod_node(id);
                return id;
            }
            if (!jmod_index || name.empty()) return kInvalidId;
            if (builtins.classes.count(name)) {
                if (!include_builtins) return kInvalidId;
                id = ensure_node(name);
                populate_builtin_edges(id);
                return id;
            }
            if (!is_jdk_module_class(name)) return kInvalidId;
            if (jmod_index->classes.find(name) == jmod_index->classes.end()) return kInvalidId;
            id = ensure_node(name);
            maybe_load_jmod_node(id);
            return id;
        };

        auto find_declared_method = [&](uint32_t cid, uint32_t sid) -> const ParsedMethod* {
            if (cid == kInvalidId || sid == kInvalidId || !nodes[cid].pc) return nullptr;
            const auto& mlist = nodes[cid].methods_by_sig;
            auto it = std::lower_bound(mlist.begin(), mlist.end(), sid,
                                       [](const auto& p, uint32_t s) { return p.first < s; });
            return (it != mlist.end() && it->first == sid) ? it->second : nullptr;
        };

        // Reusable stamp array for allocation-free BFS/DFS inside RTA
        uint32_t cur_stamp = 0;
        auto next_stamp = [&]() -> uint32_t {
            if (++cur_stamp == 0) {
                std::fill(vis_stamp.begin(), vis_stamp.end(), 0);
                cur_stamp = 1;
            }
            return cur_stamp;
        };
        std::vector<uint32_t> bfs_q;
        bfs_q.reserve(64);

        auto ensure_ancestors = [&](uint32_t id) {
            if (nodes[id].ancestors_ready) return;
            if (jmod_index) {
                std::vector<uint32_t> stack{id};
                std::unordered_set<uint32_t> seen{id};
                while (!stack.empty()) {
                    uint32_t c = stack.back();
                    stack.pop_back();
                    maybe_load_jmod_node(c);
                    populate_builtin_edges(c);
                    if (nodes[c].super_id != kInvalidId && seen.insert(nodes[c].super_id).second) {
                        stack.push_back(nodes[c].super_id);
                    }
                    auto ifcs = nodes[c].iface_ids;
                    for (uint32_t ifc : ifcs) {
                        if (ifc != kInvalidId && seen.insert(ifc).second) stack.push_back(ifc);
                    }
                }
            }
            uint32_t st = next_stamp();
            bfs_q.clear();
            auto push = [&](uint32_t x) {
                if (x != kInvalidId && vis_stamp[x] != st) {
                    vis_stamp[x] = st;
                    bfs_q.push_back(x);
                }
            };
            push(id);
            push(obj_id);
            HookBits hb;
            std::vector<uint32_t> def_ifcs;
            for (size_t i = 0; i < bfs_q.size(); ++i) {
                uint32_t c = bfs_q[i];
                hb.or_with(nodes[c].own_hooks);
                if (iface_has_any_default[c]) def_ifcs.push_back(c);
                push(nodes[c].super_id);
                for (uint32_t ifc : nodes[c].iface_ids) push(ifc);
            }
            std::sort(bfs_q.begin(), bfs_q.end());
            nodes[id].all_ancestors = bfs_q;
            nodes[id].default_iface_ancestors = std::move(def_ifcs);
            nodes[id].anc_hooks = hb;
            nodes[id].ancestors_ready = true;
        };

        auto is_subtype_id = [&](uint32_t sub, uint32_t sup) -> bool {
            if (sub == sup || sup == obj_id) return true;
            if (sub == kInvalidId || sup == kInvalidId) return false;
            ensure_ancestors(sub);
            const auto& anc = nodes[sub].all_ancestors;
            return std::binary_search(anc.begin(), anc.end(), sup);
        };

        auto is_subclass_of_id = [&](uint32_t sub, uint32_t sup) -> bool {
            if (sub == sup || sup == obj_id) return true;
            if (sub == kInvalidId || sup == kInvalidId) return false;
            uint32_t cur = sub;
            uint32_t st = next_stamp();
            while (cur != kInvalidId && vis_stamp[cur] != st) {
                vis_stamp[cur] = st;
                if (cur == sup) return true;
                cur = nodes[cur].super_id;
            }
            return false;
        };

        // JVMS §5.4.5 Method Overriding (including transitive package-private chains)
        std::function<bool(uint32_t, const ParsedMethod*, uint32_t, const ParsedMethod*)> method_overrides;
        method_overrides = [&](uint32_t sub_id, const ParsedMethod* sub_m,
                               uint32_t sup_id, const ParsedMethod* sup_m) -> bool {
            if (sub_id == sup_id) return true;
            if ((sub_m->access_flags & (ACC_PRIVATE | ACC_STATIC)) ||
                (sup_m->access_flags & (ACC_PRIVATE | ACC_STATIC))) return false;
            if (!is_subclass_of_id(sub_id, sup_id)) return false;
            if (sup_m->access_flags & (ACC_PUBLIC | ACC_PROTECTED)) return true;
            if (nodes[sub_id].pkg_id == nodes[sup_id].pkg_id) return true;

            uint32_t sid = find_sig(sup_m->name, sup_m->descriptor);
            uint32_t cur = nodes[sub_id].super_id;
            while (cur != kInvalidId && cur != sup_id && nodes[cur].pc) {
                const ParsedMethod* mid_m = find_declared_method(cur, sid);
                if (mid_m && !(mid_m->access_flags & (ACC_PRIVATE | ACC_STATIC))) {
                    if (method_overrides(sub_id, sub_m, cur, mid_m) &&
                        method_overrides(cur, mid_m, sup_id, sup_m)) {
                        return true;
                    }
                }
                cur = nodes[cur].super_id;
            }
            return false;
        };

        auto is_strict_superclass_id = [&](uint32_t sub, uint32_t sup) -> bool {
            if (sub == kInvalidId || sup == kInvalidId || sub == sup) return false;
            if (jmod_index) ensure_ancestors(sub);
            uint32_t cur = nodes[sub].super_id;
            uint32_t st = next_stamp();
            while (cur != kInvalidId && vis_stamp[cur] != st) {
                vis_stamp[cur] = st;
                if (cur == sup) return true;
                cur = nodes[cur].super_id;
            }
            return false;
        };

        enum class ResolveKind : uint8_t { VIRTUAL, STATIC, SPECIAL, SPECIAL_SUPER };
        using ResolvedMethod = std::pair<uint32_t, uint32_t>; // (owner_id, sig_id)

        auto resolve_methods = [&](uint32_t start_id, uint32_t sid, ResolveKind kind,
                                   uint32_t declared_owner_id,
                                   std::vector<ResolvedMethod>& result) {
            result.clear();
            if (jmod_index) {
                maybe_load_jmod_node(start_id);
                if (declared_owner_id != kInvalidId) maybe_load_jmod_node(declared_owner_id);
                if (start_id != kInvalidId) {
                    uint32_t cur = start_id;
                    std::unordered_set<uint32_t> seen;
                    while (cur != kInvalidId && seen.insert(cur).second) {
                        maybe_load_jmod_node(cur);
                        cur = nodes[cur].super_id;
                    }
                }
            }
            if (start_id == kInvalidId || sid == kInvalidId || !nodes[start_id].pc) return;
            const ParsedClass* start_pc = nodes[start_id].pc;

            if (kind == ResolveKind::STATIC) {
                if (start_pc->access_flags & ACC_INTERFACE) {
                    const ParsedMethod* m = find_declared_method(start_id, sid);
                    if (m && (m->access_flags & ACC_STATIC)) result.emplace_back(start_id, sid);
                    return;
                }
                uint32_t cur = start_id;
                uint32_t st = next_stamp();
                while (cur != kInvalidId && vis_stamp[cur] != st && nodes[cur].pc) {
                    vis_stamp[cur] = st;
                    const ParsedMethod* m = find_declared_method(cur, sid);
                    if (m && (m->access_flags & ACC_STATIC)) {
                        result.emplace_back(cur, sid);
                        return;
                    }
                    cur = nodes[cur].super_id;
                }
                return;
            }

            if (kind == ResolveKind::SPECIAL && (start_pc->access_flags & ACC_INTERFACE)) {
                const ParsedMethod* m = find_declared_method(start_id, sid);
                if (m && !(m->access_flags & ACC_STATIC) && !(m->access_flags & ACC_ABSTRACT)) {
                    result.emplace_back(start_id, sid);
                    return;
                }
            } else if (!(start_pc->access_flags & ACC_INTERFACE)) {
                uint32_t decl_id = kInvalidId;
                const ParsedMethod* decl_m = nullptr;
                if (kind == ResolveKind::VIRTUAL && declared_owner_id != kInvalidId) {
                    uint32_t dcur = declared_owner_id;
                    uint32_t dst = next_stamp();
                    while (dcur != kInvalidId && vis_stamp[dcur] != dst && nodes[dcur].pc) {
                        vis_stamp[dcur] = dst;
                        const ParsedMethod* dm = find_declared_method(dcur, sid);
                        if (dm && !(dm->access_flags & (ACC_STATIC | ACC_PRIVATE))) {
                            decl_id = dcur;
                            decl_m = dm;
                            break;
                        }
                        dcur = nodes[dcur].super_id;
                    }
                }

                uint32_t cur = start_id;
                uint32_t st = next_stamp();
                while (cur != kInvalidId && vis_stamp[cur] != st && nodes[cur].pc) {
                    vis_stamp[cur] = st;
                    const ParsedMethod* m = find_declared_method(cur, sid);
                    if (m && !(m->access_flags & ACC_STATIC)) {
                        bool is_priv = (m->access_flags & ACC_PRIVATE) != 0;
                        if (is_priv && (kind == ResolveKind::VIRTUAL ||
                                        kind == ResolveKind::SPECIAL_SUPER ||
                                        cur != start_id)) {
                            cur = nodes[cur].super_id;
                            continue;
                        }
                        if (decl_id != kInvalidId && decl_m &&
                            !(decl_m->access_flags & (ACC_PUBLIC | ACC_PROTECTED)) &&
                            !method_overrides(cur, m, decl_id, decl_m)) {
                            cur = nodes[cur].super_id;
                            continue;
                        }
                        if (!(m->access_flags & ACC_ABSTRACT)) {
                            result.emplace_back(cur, sid);
                        }
                        return;
                    }
                    cur = nodes[cur].super_id;
                }
            }

            // Ensure lazy jmod superinterfaces are indexed before checking sig_has_default
            // on non-virtual fallbacks (rare path after superclass lookup misses).
            if (jmod_index && kind != ResolveKind::VIRTUAL) ensure_ancestors(start_id);

            // Fast skip when no interface anywhere in the program defines a default method for `sid`
            if (!sig_has_default[sid]) return;

            ensure_ancestors(start_id);
            const auto& def_ifcs = nodes[start_id].default_iface_ancestors;
            if (def_ifcs.empty()) return;

            uint32_t candidates_buf[32];
            std::vector<uint32_t> candidates_vec;
            uint32_t ncand = 0;
            for (uint32_t cid : def_ifcs) {
                const ParsedMethod* m = find_declared_method(cid, sid);
                if (m && !(m->access_flags & (ACC_STATIC | ACC_PRIVATE | ACC_ABSTRACT))) {
                    if (ncand < 32) {
                        candidates_buf[ncand++] = cid;
                    } else {
                        if (candidates_vec.empty()) candidates_vec.assign(candidates_buf, candidates_buf + 32);
                        candidates_vec.push_back(cid);
                        ++ncand;
                    }
                }
            }
            if (ncand == 0) return;
            const uint32_t* cands = candidates_vec.empty() ? candidates_buf : candidates_vec.data();
            for (uint32_t i = 0; i < ncand; ++i) {
                bool dominated = false;
                for (uint32_t j = 0; j < ncand; ++j) {
                    if (i != j && is_subtype_id(cands[j], cands[i])) {
                        dominated = true;
                        break;
                    }
                }
                if (!dominated) result.emplace_back(cands[i], sid);
            }
        };

        auto resolve_field_owner = [&](uint32_t start_id, std::string_view fname) -> uint32_t {
            if (start_id == kInvalidId) return kInvalidId;
            if (jmod_index) ensure_ancestors(start_id);
            uint32_t st = next_stamp();
            bfs_q.clear();
            auto push = [&](uint32_t x) {
                if (x != kInvalidId && vis_stamp[x] != st) {
                    vis_stamp[x] = st;
                    bfs_q.push_back(x);
                }
            };
            push(start_id);
            for (size_t i = 0; i < bfs_q.size(); ++i) {
                uint32_t c = bfs_q[i];
                const ParsedClass* pc = nodes[c].pc;
                if (!pc) continue;
                for (const auto& f : pc->fields) {
                    if (f.name == fname) return c;
                }
                push(nodes[c].super_id);
                for (uint32_t ifc : nodes[c].iface_ids) push(ifc);
            }
            return start_id;
        };

        std::unordered_set<uint64_t> reachable_method_keys;
        reachable_method_keys.reserve(nodes.size() * 8);
        std::unordered_set<uint64_t> dispatched_keys;
        dispatched_keys.reserve(nodes.size() * 4);
        std::vector<ResolvedMethod> method_worklist;
        method_worklist.reserve(nodes.size() * 8);
        std::vector<ResolvedMethod> res_tmp;
        res_tmp.reserve(8);
        bool any_class_for_name = false;
        std::vector<uint32_t> pending_forname_cids;
        bool any_ctor_new_instance = false;
        std::unordered_set<uint32_t> ldc_class_seeded;
        std::vector<uint32_t> pending_ldc_class_cids;
        bool jmod_locale_bundles_seeded = false;

        constexpr uint64_t kRootCaller = ~uint64_t(0);
        uint64_t cur_caller_key = kRootCaller;
        std::string cur_caller_reason;
        std::unordered_map<uint64_t, uint64_t> method_caller;
        std::unordered_map<uint64_t, std::string> method_root_reason;
        struct CallerGuard {
            uint64_t& k;
            std::string& r;
            uint64_t prev_k;
            std::string prev_r;
            CallerGuard(uint64_t& key_ref, std::string& reason_ref, uint64_t nk, std::string nr)
                : k(key_ref), r(reason_ref), prev_k(key_ref), prev_r(std::move(reason_ref)) {
                k = nk;
                r = std::move(nr);
            }
            ~CallerGuard() { k = prev_k; r = std::move(prev_r); }
        };

        auto pack_key = [](uint32_t a, uint32_t b) -> uint64_t {
            return (uint64_t(a) << 32) | uint64_t(b);
        };

        std::function<void(uint32_t)> mark_class_id;
        std::function<void(uint32_t)> mark_instantiated_id;
        std::function<void(uint32_t, uint32_t)> mark_method_id;
        std::function<void(uint32_t, uint32_t)> mark_virtual_dispatch_id;
        std::function<void(uint32_t)> mark_all_methods_of_id;

        auto mark_services = [&](const std::string& name) {
            if (jmod_index) add_compiler_service(name);
            auto it = out.service_providers.find(name);
            if (it == out.service_providers.end()) return;
            std::vector<std::string> providers = it->second;
            for (const auto& provider : providers) {
                mark_all_methods_of_id(resolve_or_load_node(provider));
            }
        };

        auto mark_class = [&](const std::string& name) {
            if (name.empty()) return;
            uint32_t id = resolve_or_load_node(name);
            if (id != kInvalidId) mark_class_id(id);
            else mark_services(name);
        };

        auto mark_instantiated = [&](const std::string& name) {
            if (name.empty()) return;
            uint32_t id = resolve_or_load_node(name);
            if (id != kInvalidId) mark_instantiated_id(id);
        };

        mark_method_id = [&](uint32_t owner_id, uint32_t sid) {
            if (owner_id == kInvalidId || sid == kInvalidId) return;
            if (jmod_index && !nodes[owner_id].pc) maybe_load_jmod_node(owner_id);
            if (!nodes[owner_id].pc) return;
            if (!find_declared_method(owner_id, sid)) return;
            uint64_t mkey = pack_key(owner_id, sid);
            if (reachable_method_keys.insert(mkey).second) {
                if (track_callers) {
                    method_caller.emplace(mkey, cur_caller_key);
                    if (cur_caller_key == kRootCaller && !cur_caller_reason.empty()) {
                        method_root_reason.emplace(mkey, cur_caller_reason);
                    }
                }
                mark_class_id(owner_id);
                method_worklist.emplace_back(owner_id, sid);
            }
        };

        mark_all_methods_of_id = [&](uint32_t cid) {
            if (cid == kInvalidId) return;
            if (jmod_index && !nodes[cid].pc) maybe_load_jmod_node(cid);
            if (!nodes[cid].pc) return;
            mark_instantiated_id(cid);
            const ParsedClass* pc = nodes[cid].pc;
            for (const auto& m : pc->methods) {
                uint32_t sid = find_sig(m.name, m.descriptor);
                mark_method_id(cid, sid);
            }
        };

        mark_class_id = [&](uint32_t cid) {
            if (cid == kInvalidId) return;
            if (jmod_index && !nodes[cid].pc) maybe_load_jmod_node(cid);
            const ParsedClass* pc = nodes[cid].pc;
            if (nodes[cid].is_reachable) return;
            nodes[cid].is_reachable = true;
            if (!pc) {
                // Built-in service interfaces need not have a parsed class.
                mark_services(nodes[cid].name);
                return;
            }
            const bool is_jmod_cls = nodes[cid].from_jmod;

            uint32_t sup_id = nodes[cid].super_id;
            if (sup_id != kInvalidId) mark_class_id(sup_id);
            auto ifcs = nodes[cid].iface_ids;
            for (uint32_t ifc : ifcs) mark_class_id(ifc);
            if (pc->enclosing_method.present) mark_class(pc->enclosing_method.class_name);
            mark_class(pc->nest_host);

            // Always keep <clinit> on reachable classes
            mark_method_id(cid, sig_clinit);

            // Enum classes frequently have values()/valueOf(String) called reflectively
            if ((pc->access_flags & ACC_ENUM) || pc->super_name == "java/lang/Enum") {
                for (const auto& m : pc->methods) {
                    if ((m.access_flags & ACC_STATIC) &&
                        ((m.name == "values" && starts_with(m.descriptor, "()")) ||
                         (m.name == "valueOf" && starts_with(m.descriptor, "(Ljava/lang/String;)")))) {
                        mark_method_id(cid, find_sig(m.name, m.descriptor));
                    }
                }
            }

            // Record components & class annotations
            for (const auto& a : pc->annotations) for_each_anno_class(a, mark_class);
            for (const auto& rc : pc->record_components) {
                for_each_desc_class(rc.descriptor, mark_class);
                for (const auto& a : rc.annotations) for_each_anno_class(a, mark_class);
            }

            // Trace RuntimeVisibleAnnotations (visibility == 1) on fields/methods and
            // AnnotationDefault values on @interface methods; retain reflectively-annotated
            // methods (e.g. JUnit @Test/@Before, TestFMA) and public no-arg constructors.
            auto is_reflective_runtime_anno = [](const ParsedAnnotation& a) -> bool {
                if (a.visibility != 1) return false;
                const std::string& d = a.type_desc;
                if (d == "Ljava/lang/Deprecated;" || d == "Ljava/lang/SafeVarargs;" ||
                    d == "Lkotlin/Deprecated;" || d == "Lkotlin/DeprecatedSinceKotlin;" ||
                    d == "Lkotlin/PublishedApi;" || d == "Lkotlin/SinceKotlin;" ||
                    starts_with(d, "Lkotlin/jvm/Jvm")) {
                    return false;
                }
                return true;
            };

            bool has_reflective_member_anno = false;
            for (const auto& f : pc->fields) {
                bool keep_f = false;
                for (const auto& a : f.annotations) {
                    if (a.visibility == 1) {
                        for_each_anno_class(a, mark_class);
                        if (!is_jmod_cls && is_reflective_runtime_anno(a)) has_reflective_member_anno = true;
                    }
                    if (!keep_f && (a.visibility == 0 || a.visibility == 1) &&
                        keep_anno_descs.count(a.type_desc) != 0) {
                        keep_f = true;
                    }
                }
                if (keep_f) for_each_desc_class(f.descriptor, mark_class);
                if (!is_jmod_cls &&
                    (f.access_flags & (ACC_STATIC | ACC_FINAL)) == (ACC_STATIC | ACC_FINAL) &&
                    f.const_value.kind == ConstValue::STRING &&
                    f.const_value.s.find('.') != std::string::npos) {
                    uint32_t fcid = find_node(dot_to_slash(f.const_value.s));
                    if (fcid != kInvalidId && nodes[fcid].pc && !forname_seeded[fcid]) {
                        forname_seeded[fcid] = 1;
                        if (any_class_for_name) mark_all_methods_of_id(fcid);
                        else pending_forname_cids.push_back(fcid);
                    }
                }
            }
            bool is_anno_type = (pc->access_flags & ACC_ANNOTATION) != 0;
            for (const auto& m : pc->methods) {
                bool keep_m = false;
                bool keep_m_explicit = false;
                for (const auto& a : m.annotations) {
                    if (a.visibility == 1) {
                        for_each_anno_class(a, mark_class);
                        if (!is_jmod_cls && is_reflective_runtime_anno(a)) {
                            keep_m = true;
                            has_reflective_member_anno = true;
                        }
                    }
                    if ((a.visibility == 0 || a.visibility == 1) &&
                        keep_anno_descs.count(a.type_desc) != 0) {
                        keep_m = true;
                        keep_m_explicit = true;
                    }
                }
                if (is_anno_type && m.has_annotation_default) {
                    for_each_anno_value_class(m.annotation_default, mark_class);
                }
                if (keep_m) {
                    uint32_t msid = find_sig(m.name, m.descriptor);
                    if (!(keep_m_explicit && (m.access_flags & ACC_ABSTRACT))) {
                        mark_method_id(cid, msid);
                    }
                    if (keep_m_explicit && m.name != "<init>" &&
                        !(m.access_flags & (ACC_STATIC | ACC_PRIVATE | ACC_FINAL))) {
                        mark_virtual_dispatch_id(cid, msid);
                    }
                    if ((m.name == "<init>" || (keep_m_explicit && !(m.access_flags & ACC_STATIC))) &&
                        !(pc->access_flags & (ACC_ABSTRACT | ACC_INTERFACE))) {
                        mark_instantiated_id(cid);
                    }
                }
            }
            if (has_reflective_member_anno && !(pc->access_flags & (ACC_ABSTRACT | ACC_INTERFACE))) {
                const ParsedMethod* ctor = find_declared_method(cid, sig_init_void);
                if (ctor && (ctor->access_flags & ACC_PUBLIC)) {
                    mark_instantiated_id(cid);
                    mark_method_id(cid, sig_init_void);
                }
            }

            mark_services(nodes[cid].name);

            if (jmod_index) {
                auto retain_jmod_ctor = [&](const std::string& cls_name, const char* desc) {
                    uint32_t tid = resolve_or_load_node(cls_name);
                    if (tid == kInvalidId) return;
                    if (!nodes[tid].pc) maybe_load_jmod_node(tid);
                    if (!nodes[tid].pc) return;
                    mark_instantiated_id(tid);
                    mark_method_id(tid, intern_sig("<init>", desc));
                };
                const std::string nm = nodes[cid].name;
                if (nm == "java/time/temporal/TemporalUnit" ||
                    nm == "java/time/temporal/ChronoUnit" ||
                    nm == "java/time/temporal/UnsupportedTemporalTypeException") {
                    retain_jmod_ctor("java/time/temporal/UnsupportedTemporalTypeException",
                                     "(Ljava/lang/String;)V");
                } else if (nm == "sun/util/locale/provider/LocaleProviderAdapter") {
                    // LocaleProviderAdapter.forType() instantiates adapters via Class.forName +
                    // getDeclaredConstructor().newInstance() from enum string constants.
                    static constexpr const char* kAdapters[] = {
                        "sun/util/cldr/CLDRLocaleProviderAdapter",
                        "sun/util/locale/provider/FallbackLocaleProviderAdapter",
                        "sun/util/locale/provider/JRELocaleProviderAdapter",
                        "sun/util/locale/provider/SPILocaleProviderAdapter",
                        "sun/util/locale/provider/HostLocaleProviderAdapter",
                    };
                    for (const char* a : kAdapters) retain_jmod_ctor(a, "()V");
                } else if (!jmod_locale_bundles_seeded &&
                           (nm == "sun/util/resources/Bundles" ||
                            nm == "sun/util/resources/LocaleData")) {
                    jmod_locale_bundles_seeded = true;
                    // Bundles.of() uses SharedSecrets.getJavaUtilResourceBundleAccess() (registered
                    // by ResourceBundle.<clinit> -> ResourceBundle$1) and Class.forName(Module, String)
                    // on java.base locale resource bundle subclasses.
                    retain_jmod_ctor("java/util/ResourceBundle$1", "()V");
                    uint32_t ss_id = resolve_or_load_node("jdk/internal/access/SharedSecrets");
                    if (ss_id != kInvalidId) {
                        mark_method_id(ss_id, intern_sig(
                            "setJavaUtilResourceBundleAccess",
                            "(Ljdk/internal/access/JavaUtilResourceBundleAccess;)V"));
                    }
                    uint32_t bl_id = resolve_or_load_node("sun/util/locale/BaseLocale");
                    if (bl_id != kInvalidId) {
                        mark_method_id(bl_id, intern_sig(
                            "getInstance",
                            "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Lsun/util/locale/BaseLocale;"));
                    }
                    // Retain java.base.jmod locale resource bundles only (never jdk.localedata.jmod).
                    static constexpr std::string_view kBundlePrefixes[] = {
                        "sun/text/resources/cldr/FormatData",
                        "sun/text/resources/FormatData",
                        "sun/text/resources/CollationData",
                        "sun/text/resources/JavaTimeSupplementary",
                        "sun/text/resources/BreakIteratorInfo",
                        "sun/util/resources/cldr/CalendarData",
                        "sun/util/resources/cldr/CurrencyNames",
                        "sun/util/resources/cldr/LocaleNames",
                        "sun/util/resources/cldr/TimeZoneNames",
                        "sun/util/resources/CalendarData",
                        "sun/util/resources/CurrencyNames",
                        "sun/util/resources/LocaleNames",
                        "sun/util/resources/TimeZoneNames",
                    };
                    std::vector<std::string> base_bundles;
                    for (const auto& [cn, ref] : jmod_index->classes) {
                        const auto& ap = jmod_index->archive_paths[ref.archive_idx];
                        if (fs::path(ap).filename() != "java.base.jmod") continue;
                        if (ends_with(cn, "Provider") || ends_with(cn, "Bundle")) continue;
                        for (std::string_view pfx : kBundlePrefixes) {
                            if (starts_with(cn, pfx) &&
                                (cn.size() == pfx.size() || cn[pfx.size()] == '_')) {
                                base_bundles.push_back(cn);
                                break;
                            }
                        }
                    }
                    std::sort(base_bundles.begin(), base_bundles.end());
                    for (const std::string& bn : base_bundles) retain_jmod_ctor(bn, "()V");
                }
            }
        };

        auto mark_resolved = [&](uint32_t start_id, uint32_t sid, ResolveKind kind, uint32_t decl_owner_id) {
            std::vector<ResolvedMethod> local_res;
            resolve_methods(start_id, sid, kind, decl_owner_id, local_res);
            for (const auto& rm : local_res) {
                mark_method_id(rm.first, rm.second);
            }
        };

        // JVMS 6.5 invokespecial resolution (matching AotContext::resolve_special_impl):
        // handles <init>, private methods on the referenced owner, interface super-calls,
        // and ACC_SUPER re-targeting to caller.super_id when ref_owner is a strict
        // superclass of caller (so overrides on uninstantiated intermediate superclasses
        // are marked reachable without marking those superclasses instantiated).
        auto mark_special_call = [&](uint32_t caller_id, uint32_t rid,
                                     const std::string& ref_owner,
                                     std::string_view ref_name, uint32_t rsid) {
            if (rsid == kInvalidId) return;
            if (ref_name == "<init>") {
                if (rid != kInvalidId && nodes[rid].pc) mark_method_id(rid, rsid);
                return;
            }
            if (rid != kInvalidId && nodes[rid].pc) {
                const ParsedMethod* priv = find_declared_method(rid, rsid);
                if (priv && (priv->access_flags & ACC_PRIVATE) && !(priv->access_flags & ACC_STATIC)) {
                    if (!(priv->access_flags & ACC_ABSTRACT)) mark_method_id(rid, rsid);
                    return;
                }
                if (nodes[rid].pc->access_flags & ACC_INTERFACE) {
                    mark_resolved(rid, rsid, ResolveKind::SPECIAL, kInvalidId);
                    return;
                }
            }
            uint32_t start_id = rid;
            if (caller_id != kInvalidId && nodes[caller_id].pc) {
                const ParsedClass* cpc = nodes[caller_id].pc;
                if ((cpc->access_flags & ACC_SUPER) && !(cpc->access_flags & ACC_INTERFACE)) {
                    uint32_t sup_id = rid;
                    if (sup_id == kInvalidId && jmod_index) {
                        ensure_ancestors(caller_id);
                        sup_id = find_node(ref_owner);
                    }
                    if (is_strict_superclass_id(caller_id, sup_id)) {
                        start_id = nodes[caller_id].super_id;
                    }
                }
            }
            if (start_id != kInvalidId) {
                mark_resolved(start_id, rsid, ResolveKind::SPECIAL_SUPER, kInvalidId);
            }
        };

        mark_instantiated_id = [&](uint32_t cid) {
            if (cid == kInvalidId) return;
            if (jmod_index && !nodes[cid].pc) maybe_load_jmod_node(cid);
            if (!nodes[cid].pc) return;
            mark_class_id(cid);
            if (nodes[cid].is_instantiated) return;
            nodes[cid].is_instantiated = true;

            const ParsedClass* pc = nodes[cid].pc;
            // Keep all fields' types on instantiated classes (struct layout needs them)
            for (const auto& f : pc->fields) {
                for_each_desc_class(f.descriptor, mark_class);
                for (const auto& a : f.annotations) for_each_anno_class(a, mark_class);
            }

            ensure_ancestors(cid);
            // Copy ancestor IDs so re-entrant mark_instantiated calls can never invalidate references
            std::vector<uint32_t> ancs = nodes[cid].all_ancestors;
            for (uint32_t anc_id : ancs) {
                nodes[anc_id].instantiated_subtypes.push_back(cid);
            }

            // Always preserve standard Object / runtime virtual hooks present in cid's hierarchy
            // (checked in O(1) via 256-bit HookBits mask).
            HookBits hb = nodes[cid].anc_hooks;
            for (size_t wi = 0; wi < kHookWords; ++wi) {
                uint64_t word = hb.w[wi];
                while (word != 0) {
                    int b = __builtin_ctzll(word);
                    word &= (word - 1);
                    mark_resolved(cid, hook_sig_ids[(wi << 6) + static_cast<size_t>(b)],
                                  ResolveKind::VIRTUAL, cid);
                }
            }

            // Satisfy only virtual/interface dispatches whose declared owner is an ancestor of cid
            for (uint32_t anc_id : ancs) {
                size_t dsz = nodes[anc_id].dispatched_sigs.size();
                for (size_t k = 0; k < dsz; ++k) {
                    uint32_t sid = nodes[anc_id].dispatched_sigs[k];
                    mark_resolved(cid, sid, ResolveKind::VIRTUAL, anc_id);
                }
            }
        };

        mark_virtual_dispatch_id = [&](uint32_t owner_id, uint32_t sid) {
            if (owner_id == kInvalidId) return;
            mark_class_id(owner_id);
            if (sid == kInvalidId) return;

            // Java 11+ nestmate private invocations use invokevirtual/invokeinterface directly
            if (nodes[owner_id].pc) {
                const ParsedMethod* priv_m = find_declared_method(owner_id, sid);
                if (priv_m && (priv_m->access_flags & ACC_PRIVATE) && !(priv_m->access_flags & ACC_STATIC)) {
                    mark_method_id(owner_id, sid);
                    return;
                }
            }
            if (!dispatched_keys.insert(pack_key(owner_id, sid)).second) return;
            nodes[owner_id].dispatched_sigs.push_back(sid);

            // Satisfy only instantiated classes that actually derive from owner_id
            size_t isz = nodes[owner_id].instantiated_subtypes.size();
            for (size_t k = 0; k < isz; ++k) {
                uint32_t inst_id = nodes[owner_id].instantiated_subtypes[k];
                mark_resolved(inst_id, sid, ResolveKind::VIRTUAL, owner_id);
            }
        };

        // JNI_OnLoad and native methods can look up arbitrary application classes
        // by name. Seed primary inputs only once JNI is actually reachable, then
        // let normal RTA trace callback bodies. Use --keep for C-only -cp types.
        bool jni_reachable = false;
        auto keep_jni_callbacks = [&]() {
            if (jni_reachable) return;
            jni_reachable = true;
            const size_t n = loaded_classes.size();
            for (size_t i = 0; i < n; ++i) {
                if (loaded_classes[i].is_primary) {
                    std::string nm = loaded_classes[i].cls.name;
                    mark_all_methods_of_id(find_node(nm));
                }
            }
        };

        // Sealed providers can be instantiated by an injector. Keep every
        // declared <init> overload, not just ServiceLoader's public ()V ctor.
        auto keep_baked = [&](const std::string& name) { mark_all_methods_of_id(find_node(name)); };
        bool cur_from_jmod = false;
        auto trace_method_handle = [&](const CpMethodHandle& mh) {
            if (!mh.valid()) return;
            if (!cur_from_jmod) {
                note_bake_call(mh.owner, mh.name, mh.desc, keep_baked);
                if (aot_jni_loader(mh.owner, mh.name, mh.desc)) keep_jni_callbacks();
            }
            bool is_virt = (mh.ref_kind == REF_INVOKE_VIRTUAL || mh.ref_kind == REF_INVOKE_INTERFACE);
            uint32_t owner_id = resolve_or_load_node(mh.owner, is_virt);
            if (owner_id != kInvalidId) mark_class_id(owner_id);
            for_each_desc_class(mh.desc, mark_class);
            uint32_t sid = jmod_index ? intern_sig(mh.name, mh.desc) : find_sig(mh.name, mh.desc);
            switch (mh.ref_kind) {
                case REF_GET_FIELD:
                case REF_PUT_FIELD:
                case REF_GET_STATIC:
                case REF_PUT_STATIC: {
                    uint32_t fowner = resolve_field_owner(owner_id, mh.name);
                    if (fowner != kInvalidId) mark_class_id(fowner);
                    break;
                }
                case REF_INVOKE_STATIC:
                    mark_resolved(owner_id, sid, ResolveKind::STATIC, kInvalidId);
                    break;
                case REF_INVOKE_SPECIAL:
                    mark_resolved(owner_id, sid, ResolveKind::SPECIAL, kInvalidId);
                    break;
                case REF_NEW_INVOKE_SPECIAL:
                    if (owner_id != kInvalidId) mark_instantiated_id(owner_id);
                    mark_resolved(owner_id, sid, ResolveKind::SPECIAL, kInvalidId);
                    break;
                case REF_INVOKE_VIRTUAL:
                case REF_INVOKE_INTERFACE:
                    mark_virtual_dispatch_id(owner_id, sid);
                    break;
                default:
                    break;
            }
        };

        std::function<void(const ParsedClass&, uint16_t)> trace_cp_loadable;
        auto trace_bsm = [&](const ParsedClass& c, const CpDynamicInfo& dyn) {
            if (!dyn.valid()) return;
            for_each_desc_class(dyn.desc, mark_class);
            if (dyn.bsm_attr_idx >= c.bootstrap_methods.size()) return;
            const auto& bm = c.bootstrap_methods[dyn.bsm_attr_idx];
            if (!jmod_index || !is_aot_intrinsic_bsm(bm.owner)) {
                trace_method_handle(c.cp_method_handle(bm.method_ref_idx));
            }
            for (uint16_t arg_idx : bm.args) {
                trace_cp_loadable(c, arg_idx);
            }
            // LambdaMetafactory synthesizes a concrete class implementing the returned
            // functional interface (plus any altMetafactory FLAG_MARKERS extra interfaces),
            // so mark them instantiated to retain their default methods and virtual hooks.
            if (bm.owner == "java/lang/invoke/LambdaMetafactory" &&
                (bm.name == "metafactory" || bm.name == "altMetafactory")) {
                size_t rparen = dyn.desc.rfind(')');
                if (rparen != std::string::npos) {
                    for_each_desc_class(std::string_view(dyn.desc).substr(rparen + 1), mark_instantiated);
                }
                if (bm.name == "altMetafactory" && bm.args.size() >= 5) {
                    uint16_t flags_idx = bm.args[3];
                    uint16_t count_idx = bm.args[4];
                    if (flags_idx > 0 && flags_idx < c.cp.size() && c.cp[flags_idx].tag == CP_INTEGER &&
                        count_idx > 0 && count_idx < c.cp.size() && c.cp[count_idx].tag == CP_INTEGER) {
                        int32_t flags = c.cp[flags_idx].int_val;
                        int32_t marker_count = c.cp[count_idx].int_val;
                        if ((flags & 2) != 0 && marker_count > 0) { // FLAG_MARKERS = 1 << 1
                            for (int32_t k = 0; k < marker_count; ++k) {
                                size_t ai = 5 + size_t(k);
                                if (ai >= bm.args.size()) break;
                                mark_instantiated(extract_class_from_cp_class(c.cp_class(bm.args[ai])));
                            }
                        }
                    }
                }
            }
        };

        auto retain_reflective_ctors = [&](uint32_t cid) {
            if (cid == kInvalidId || cid >= nodes.size() || nodes[cid].from_jmod) return;
            const ParsedClass* pc = nodes[cid].pc;
            if (!pc) return;
            if (pc->access_flags & (ACC_ABSTRACT | ACC_INTERFACE | ACC_ANNOTATION | ACC_ENUM)) return;
            bool has_ctor = false;
            for (const auto& m : pc->methods) {
                if (m.name == "<init>" && !(m.access_flags & ACC_SYNTHETIC)) {
                    mark_method_id(cid, find_sig(m.name, m.descriptor));
                    has_ctor = true;
                }
            }
            if (has_ctor) mark_instantiated_id(cid);
        };

        auto record_ldc_class = [&](const std::string& cn) {
            if (cn.empty()) return;
            uint32_t cid = find_node(cn);
            if (cid == kInvalidId || !nodes[cid].pc || nodes[cid].from_jmod) return;
            if (!ldc_class_seeded.insert(cid).second) return;
            if (any_ctor_new_instance) retain_reflective_ctors(cid);
            else pending_ldc_class_cids.push_back(cid);
        };

        auto trigger_ctor_new_instance = [&]() {
            if (any_ctor_new_instance) return;
            any_ctor_new_instance = true;
            while (!pending_ldc_class_cids.empty()) {
                std::vector<uint32_t> batch;
                batch.swap(pending_ldc_class_cids);
                for (uint32_t cid : batch) retain_reflective_ctors(cid);
            }
        };

        trace_cp_loadable = [&](const ParsedClass& c, uint16_t idx) {
            if (idx == 0 || idx >= c.cp.size()) return;
            const auto& e = c.cp[idx];
            switch (e.tag) {
                case CP_CLASS: {
                    std::string cn = extract_class_from_cp_class(c.cp_utf8(e.idx1));
                    mark_class(cn);
                    if (!cur_from_jmod) record_ldc_class(cn);
                    break;
                }
                case CP_METHOD_HANDLE:
                    trace_method_handle(c.cp_method_handle(idx));
                    break;
                case CP_METHOD_TYPE:
                    for_each_desc_class(c.cp_method_type(idx), mark_class);
                    break;
                case CP_DYNAMIC:
                    trace_bsm(c, c.cp_dynamic(idx));
                    break;
                default:
                    break;
            }
        };

        // Seed roots
        const size_t initial_loaded_count = loaded_classes.size();
        if (!extra.sealed_plugins.empty()) {
            CallerGuard cg(cur_caller_key, cur_caller_reason, kRootCaller, "--seal-plugins");
            emit_baked_manifest(false, keep_baked);
        }
        if (keep_all_non_jmod) {
            CallerGuard cg(cur_caller_key, cur_caller_reason, kRootCaller, "--all-classes/--open-world");
            for (size_t i = 0; i < initial_loaded_count; ++i) {
                std::string nm = loaded_classes[i].cls.name;
                uint32_t id = find_node(nm);
                if (id != kInvalidId) mark_all_methods_of_id(id);
            }
        }
        if (!out.main_class.empty()) {
            CallerGuard cg(cur_caller_key, cur_caller_reason, kRootCaller, "main entry");
            uint32_t mid = find_node(out.main_class);
            if (mid != kInvalidId) {
                mark_instantiated_id(mid);
                mark_method_id(mid, sig_main);
            }
        }
        for (const auto& pat : opts.keep_patterns) {
            CallerGuard cg(cur_caller_key, cur_caller_reason, kRootCaller, "--keep " + pat);
            for (size_t i = 0; i < initial_loaded_count; ++i) {
                std::string nm = loaded_classes[i].cls.name;
                if (match_keep_pattern(pat, nm)) {
                    mark_all_methods_of_id(find_node(nm));
                }
            }
        }
        if (!keep_anno_descs.empty()) {
            for (size_t i = 0; i < initial_loaded_count; ++i) {
                std::string nm = loaded_classes[i].cls.name;
                uint32_t cid = find_node(nm);
                if (cid == kInvalidId || !nodes[cid].pc) continue;
                const ParsedClass* pc = nodes[cid].pc;
                if (has_keep_annotation(pc->annotations, keep_anno_descs)) {
                    CallerGuard cg(cur_caller_key, cur_caller_reason, kRootCaller, "--keep-annotated " + nm);
                    mark_all_methods_of_id(cid);
                    continue;
                }
                bool has_annotated_member = false;
                for (const auto& f : pc->fields) {
                    if (has_keep_annotation(f.annotations, keep_anno_descs)) {
                        has_annotated_member = true;
                        break;
                    }
                }
                if (!has_annotated_member) {
                    for (const auto& m : pc->methods) {
                        if (has_keep_annotation(m.annotations, keep_anno_descs)) {
                            has_annotated_member = true;
                            break;
                        }
                    }
                }
                if (has_annotated_member) {
                    CallerGuard cg(cur_caller_key, cur_caller_reason, kRootCaller, "--keep-annotated " + nm);
                    mark_class_id(cid);
                }
            }
        }
        if (jmod_index && !opts.keep_patterns.empty()) {
            std::vector<std::string> matched;
            for (const auto& kv : jmod_index->classes) {
                if (builtins.classes.count(kv.first) || !is_jdk_module_class(kv.first)) continue;
                if (class_index.find(kv.first) != class_index.end()) continue;
                for (const auto& pat : opts.keep_patterns) {
                    if (match_keep_pattern(pat, kv.first)) {
                        matched.push_back(kv.first);
                        break;
                    }
                }
            }
            std::sort(matched.begin(), matched.end());
            for (const auto& cn : matched) {
                CallerGuard cg(cur_caller_key, cur_caller_reason, kRootCaller, "--keep " + cn);
                uint32_t id = resolve_or_load_node(cn);
                if (id != kInvalidId) mark_all_methods_of_id(id);
            }
        }

        auto record_forname_cp_string = [&](const ParsedClass& c, uint16_t idx) {
            if (idx == 0 || idx >= c.cp.size() || c.cp[idx].tag != CP_STRING) return;
            uint16_t u_idx = c.cp[idx].idx1;
            if (u_idx == 0 || u_idx >= c.cp.size() || c.cp[u_idx].tag != CP_UTF8) return;
            const std::string& raw = c.cp[u_idx].utf8;
            if (raw.find('.') == std::string::npos) return;
            uint32_t cid = find_node(dot_to_slash(raw));
            if (cid == kInvalidId || !nodes[cid].pc || forname_seeded[cid]) return;
            forname_seeded[cid] = 1;
            if (any_class_for_name) mark_all_methods_of_id(cid);
            else pending_forname_cids.push_back(cid);
        };

        auto trigger_class_for_name = [&]() {
            if (any_class_for_name) return;
            any_class_for_name = true;
            while (!pending_forname_cids.empty()) {
                std::vector<uint32_t> batch;
                batch.swap(pending_forname_cids);
                for (uint32_t cid : batch) mark_all_methods_of_id(cid);
            }
        };

        // Fixed-point worklist
        for (size_t wi = 0; wi < method_worklist.size(); ++wi) {
            auto [owner_id, sid] = method_worklist[wi];
            const ParsedClass* pc = nodes[owner_id].pc;
            const ParsedMethod* pm = find_declared_method(owner_id, sid);
            if (!pc || !pm) continue;
            cur_from_jmod = nodes[owner_id].from_jmod;
            CallerGuard cg(cur_caller_key, cur_caller_reason, pack_key(owner_id, sid), "");

            for_each_desc_class(pm->descriptor, mark_class);
            for (const auto& ex : pm->thrown_exceptions) mark_class(ex);
            for (const auto& a : pm->annotations) for_each_anno_class(a, mark_class);
            for (const auto& pa : pm->param_annotations) {
                for (const auto& a : pa) for_each_anno_class(a, mark_class);
            }
            if (pm->has_annotation_default) for_each_anno_value_class(pm->annotation_default, mark_class);

            if ((pm->access_flags & ACC_NATIVE) && !cur_from_jmod) {
                keep_jni_callbacks();
                mark_all_methods_of_id(owner_id);
            }
            if (!pm->has_code) continue;
            for (const auto& eh : pm->code.exceptions) mark_class(eh.catch_type);

            const auto& bc = pm->code.bytecode;

            for (size_t pc_off = 0; pc_off < bc.size(); ) {
                uint8_t op = bc[pc_off];
                size_t len = bc_insn_len(bc, pc_off);
                if (len == 0 || pc_off + len > bc.size()) break;

                switch (op) {
                    case 0x12: { // ldc
                        uint16_t idx = bc[pc_off + 1];
                        if (idx > 0 && idx < pc->cp.size() && pc->cp[idx].tag == CP_STRING) {
                            if (!cur_from_jmod) record_forname_cp_string(*pc, idx);
                        } else {
                            trace_cp_loadable(*pc, idx);
                        }
                        break;
                    }
                    case 0x13: // ldc_w
                    case 0x14: { // ldc2_w
                        uint16_t idx = bc_u2(bc, pc_off + 1);
                        if (idx > 0 && idx < pc->cp.size() && pc->cp[idx].tag == CP_STRING) {
                            if (!cur_from_jmod) record_forname_cp_string(*pc, idx);
                        } else {
                            trace_cp_loadable(*pc, idx);
                        }
                        break;
                    }
                    case 0xBB: { // new
                        std::string cn = extract_class_from_cp_class(pc->cp_class(bc_u2(bc, pc_off + 1)));
                        mark_instantiated(cn);
                        break;
                    }
                    case 0xBD: // anewarray
                    case 0xC0: // checkcast
                    case 0xC1: // instanceof
                    case 0xC5: { // multianewarray
                        std::string cn = extract_class_from_cp_class(pc->cp_class(bc_u2(bc, pc_off + 1)));
                        mark_class(cn);
                        break;
                    }
                    case 0xB2: // getstatic
                    case 0xB3: // putstatic
                    case 0xB4: // getfield
                    case 0xB5: { // putfield
                        auto ref = pc->cp_member_ref(bc_u2(bc, pc_off + 1));
                        if (ref.valid()) {
                            uint32_t rid = resolve_or_load_node(ref.owner);
                            if (rid != kInvalidId) {
                                mark_class_id(rid);
                                uint32_t fowner = resolve_field_owner(rid, ref.name);
                                if (fowner != kInvalidId) mark_class_id(fowner);
                            }
                            for_each_desc_class(ref.desc, mark_class);
                        }
                        break;
                    }
                    case 0xB7: // invokespecial
                    case 0xB8: { // invokestatic
                        auto ref = pc->cp_member_ref(bc_u2(bc, pc_off + 1));
                        if (ref.valid()) {
                            uint32_t rid = resolve_or_load_node(ref.owner);
                            if (rid != kInvalidId) mark_class_id(rid);
                            for_each_desc_class(ref.desc, mark_class);
                            if (!cur_from_jmod) {
                                note_bake_call(ref.owner, ref.name, ref.desc, keep_baked);
                                if (aot_jni_loader(ref.owner, ref.name, ref.desc)) keep_jni_callbacks();
                                if ((ref.owner == "java/lang/Class" && ref.name == "forName") ||
                                    (ref.owner == "java/lang/ClassLoader" && ref.name == "loadClass")) {
                                    trigger_class_for_name();
                                }
                            }
                            uint32_t rsid = jmod_index ? intern_sig(ref.name, ref.desc) : find_sig(ref.name, ref.desc);
                            if (op == 0xB8) {
                                mark_resolved(rid, rsid, ResolveKind::STATIC, kInvalidId);
                            } else {
                                mark_special_call(owner_id, rid, ref.owner, ref.name, rsid);
                            }
                        }
                        break;
                    }
                    case 0xB6: // invokevirtual
                    case 0xB9: { // invokeinterface
                        auto ref = pc->cp_member_ref(bc_u2(bc, pc_off + 1));
                        if (ref.valid()) {
                            for_each_desc_class(ref.desc, mark_class);
                            if (!cur_from_jmod) {
                                note_bake_call(ref.owner, ref.name, ref.desc, keep_baked);
                                if (aot_jni_loader(ref.owner, ref.name, ref.desc)) keep_jni_callbacks();
                                if (ref.owner == "java/lang/ClassLoader" && ref.name == "loadClass") {
                                    trigger_class_for_name();
                                }
                                if (((ref.owner == "java/lang/reflect/Constructor" ||
                                      ref.owner == "java/lang/Class") &&
                                     ref.name == "newInstance") ||
                                    (ref.owner == "java/lang/invoke/MethodHandles$Lookup" &&
                                     ref.name == "findConstructor")) {
                                    trigger_ctor_new_instance();
                                }
                            }
                            uint32_t rid = resolve_or_load_node(ref.owner, /*include_builtins=*/true);
                            uint32_t rsid = jmod_index ? intern_sig(ref.name, ref.desc) : find_sig(ref.name, ref.desc);
                            mark_virtual_dispatch_id(rid, rsid);
                        }
                        break;
                    }
                    case 0xBA: { // invokedynamic
                        auto indy = pc->cp_invoke_dynamic(bc_u2(bc, pc_off + 1));
                        trace_bsm(*pc, indy);
                        break;
                    }
                    default:
                        break;
                }
                pc_off += len;
            }
        }

        // Materialize reachable_methods strings once at the end
        out.reachable_methods.reserve(reachable_method_keys.size());
        for (uint64_t key : reachable_method_keys) {
            uint32_t oid = static_cast<uint32_t>(key >> 32);
            uint32_t sid = static_cast<uint32_t>(key & 0xFFFFFFFFU);
            const auto& sp = sig_table[sid];
            std::string full;
            full.reserve(nodes[oid].name.size() + sp.first.size() + sp.second.size() + 2);
            full += nodes[oid].name;
            full.push_back('#');
            full += sp.first;
            full.push_back('#');
            full += sp.second;
            if (track_callers && nodes[oid].from_jmod) {
                const ParsedMethod* pm = find_declared_method(oid, sid);
                if (pm && (pm->access_flags & ACC_NATIVE)) {
                    std::vector<std::string> frames;
                    std::unordered_set<uint64_t> seen_k;
                    uint64_t cur = key;
                    bool truncated = false;
                    while (cur != kRootCaller && seen_k.insert(cur).second) {
                        if (frames.size() >= 16) { truncated = true; break; }
                        uint32_t co = static_cast<uint32_t>(cur >> 32);
                        uint32_t cs = static_cast<uint32_t>(cur & 0xFFFFFFFFU);
                        frames.push_back(slash_to_dot(nodes[co].name) + "." + sig_table[cs].first + sig_table[cs].second);
                        auto cit = method_caller.find(cur);
                        if (cit == method_caller.end()) break;
                        if (cit->second == kRootCaller) {
                            auto rit = method_root_reason.find(cur);
                            if (rit != method_root_reason.end() && !rit->second.empty()) {
                                frames.push_back("[" + rit->second + "]");
                            }
                            break;
                        }
                        cur = cit->second;
                    }
                    std::reverse(frames.begin(), frames.end());
                    std::string chain = truncated ? "... -> " : "";
                    for (size_t fi = 0; fi < frames.size(); ++fi) {
                        if (fi > 0) chain += " -> ";
                        chain += frames[fi];
                    }
                    extra.jmod_native_callers_out->emplace(full, std::move(chain));
                }
            }
            out.reachable_methods.insert(std::move(full));
        }

        // Preserve deterministic load order
        out.classes.reserve(loaded_classes.size());
        for (auto& e : loaded_classes) {
            uint32_t id = find_node(e.cls.name);
            if (id != kInvalidId && nodes[id].is_reachable) {
                if (e.from_jmod && extra.jmod_classes_out) {
                    extra.jmod_classes_out->insert(e.cls.name);
                }
                out.classes.push_back(std::move(e.cls));
            }
        }
        out.load_stats.classes_kept = out.classes.size();
        out.load_stats.classes_pruned = loaded_classes.size() - out.classes.size();
    }
};

} // namespace

std::string normalize_annotation_desc(std::string_view raw) {
    std::string s = dot_to_slash(trim(raw));
    if (s.size() >= 2 && s.front() == 'L' && s.back() == ';') {
        s = s.substr(1, s.size() - 2);
    }
    if (s.empty() || s.front() == '-' || s.front() == '/' || s.back() == '/' ||
        s.find("//") != std::string::npos ||
        s.find_first_of(" \t\r\n;[*<>()@") != std::string::npos) {
        return {};
    }
    return "L" + s + ";";
}

std::unordered_map<std::string, std::string> parse_jar_manifest(std::string_view text) {
    std::unordered_map<std::string, std::string> attrs;

    // Strip optional UTF-8 BOM
    if (text.size() >= 3 && static_cast<uint8_t>(text[0]) == 0xEF &&
        static_cast<uint8_t>(text[1]) == 0xBB && static_cast<uint8_t>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }

    // Split into logical lines preserving raw spaces (handles \r\n, \n, \r)
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t start = pos;
        while (pos < text.size() && text[pos] != '\r' && text[pos] != '\n') ++pos;
        lines.emplace_back(text.substr(start, pos - start));
        if (pos < text.size()) {
            if (text[pos] == '\r' && pos + 1 < text.size() && text[pos + 1] == '\n') pos += 2;
            else ++pos;
        }
    }

    // Fold 72-byte continuation lines (lines beginning with single ASCII space) in main section
    std::string cur_key;
    std::string cur_val;
    bool have_header = false;

    auto flush_header = [&]() {
        if (!have_header || cur_key.empty()) return;
        attrs[cur_key] = trim(cur_val);
        cur_key.clear();
        cur_val.clear();
        have_header = false;
    };

    for (const auto& line : lines) {
        if (line.empty()) {
            if (have_header || !attrs.empty()) {
                // End of main-attributes section
                break;
            }
            continue;
        }
        if (line[0] == ' ') {
            // Continuation of previous header: strip ONLY the single leading space
            if (have_header) {
                cur_val.append(line.data() + 1, line.size() - 1);
            }
            continue;
        }
        flush_header();
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        cur_key = trim(std::string_view(line).substr(0, colon));
        size_t vstart = colon + 1;
        if (vstart < line.size() && line[vstart] == ' ') ++vstart;
        cur_val = line.substr(vstart);
        have_header = !cur_key.empty();
    }
    flush_header();

    return attrs;
}

std::string manifest_get(const std::unordered_map<std::string, std::string>& attrs,
                         std::string_view key) {
    auto exact = attrs.find(std::string(key));
    if (exact != attrs.end()) return exact->second;
    for (const auto& kv : attrs) {
        if (iequals(kv.first, key)) return kv.second;
    }
    return {};
}

bool load_aot_program(const AotLoadOptions& opts, AotProgram& out, std::string& err_out) {
    return load_aot_program(opts, AotLoadExtra{}, out, err_out);
}

bool load_aot_program(const AotLoadOptions& opts,
                      const AotLoadExtra& extra,
                      AotProgram& out,
                      std::string& err_out) {
    Timer t;
    out = AotProgram{};
    err_out.clear();
    if (extra.jmod_classes_out) extra.jmod_classes_out->clear();
    if (extra.jmod_native_callers_out) extra.jmod_native_callers_out->clear();
    if (extra.jmod_classes_loaded_out) *extra.jmod_classes_loaded_out = 0;

    LoaderState state{opts, extra, out, err_out};
    if (!extra.jdk_home.empty()) {
        auto idx = std::make_unique<JmodIndex>();
        if (!idx->open(extra.jdk_home, err_out)) return false;
        state.jmod_index = std::move(idx);
    }

    // 1. Load in-memory compiled classes first (highest priority, primary)
    if (!opts.memory_classes.empty()) {
        std::vector<ParsedClass> parsed(opts.memory_classes.size());
        std::vector<uint8_t> ok_flags(opts.memory_classes.size(), 0);
        parallel_for(opts.memory_classes.size(), [&](size_t i) {
            if (parse_class_full(opts.memory_classes[i].data(), opts.memory_classes[i].size(), parsed[i])) {
                ok_flags[i] = 1;
            }
        });
        for (size_t i = 0; i < opts.memory_classes.size(); ++i) {
            if (ok_flags[i]) {
                state.add_class(std::move(parsed[i]), true);
            } else {
                err_out = "failed to parse in-memory class buffer #" + std::to_string(i);
                return false;
            }
        }
    }

    auto drain_manifest_cp = [&]() {
        while (!state.pending_manifest_cp.empty()) {
            std::string dep = std::move(state.pending_manifest_cp.front());
            state.pending_manifest_cp.pop();
            state.load_source_path(dep, false, false);
        }
    };

    // 2. Load ALL primary inputs in exact CLI order before traversing manifest Class-Path entries
    for (const auto& inp : opts.inputs) {
        if (!state.load_source_path(inp, true, true)) return false;
    }
    // Sealed providers participate in ordinary linking but never supply the
    // host manifest or opt unrelated positional dependencies into full baking.
    for (const auto& jar : extra.sealed_plugins) {
        if (!state.load_source_path(jar, false, true, true)) return false;
    }
    // 2b. Follow transitive manifest Class-Path entries from primary JARs (before -cp)
    drain_manifest_cp();

    // 3. Load explicit -cp / -classpath entries (expanding colons and "dir/*" wildcards)
    std::vector<std::string> cp_paths;
    for (const auto& cp_spec : opts.classpath) {
        state.expand_classpath_spec(cp_spec, cp_paths);
    }
    for (const auto& cp_p : cp_paths) {
        if (!state.load_source_path(cp_p, false, false)) return false;
        drain_manifest_cp();
    }

    if (state.loaded_classes.empty()) {
        err_out = "no valid JVM classes found in inputs";
        return false;
    }

    // 4. Resolve main class
    out.main_class = state.detect_main_class();
    if (!out.main_class.empty() && state.class_index.find(out.main_class) == state.class_index.end()) {
        if (!state.jmod_index || !state.load_jmod_class(out.main_class)) {
            err_out = "main class not found: " + slash_to_dot(out.main_class);
            return false;
        }
    }

    // 5. Tree-shake or keep all classes
    if (out.main_class.empty() && !extra.sealed_plugins.empty()) {
        err_out = "--seal-plugins requires a main class";
        return false;
    }
    if (out.main_class.empty()) state.bake_inputs.clear();
    bool do_shake = opts.tree_shake && !opts.all_classes &&
                    (!out.main_class.empty() || !opts.keep_patterns.empty() ||
                     !opts.keep_annotations.empty());
    if (do_shake) {
        if (opts.shake_methods) {
            state.tree_shake_methods_rta();
        } else {
            state.tree_shake_classes();
        }
    } else if (state.jmod_index) {
        // Keep 100% of non-jmod classes/methods while loading & shaking .jmod classes on demand.
        state.tree_shake_methods_rta(/*keep_all_non_jmod=*/true);
    } else {
        if (!extra.sealed_plugins.empty()) {
            state.emit_baked_manifest(false, [](const auto&) {});
        } else if (state.bake_inputs.size() >= 2) {
            auto noop = [](const auto&) {};
            for (const auto& e : state.loaded_classes) {
                if (state.baked_urls) break;
                for (size_t i = 1; i < e.cls.cp.size(); ++i) {
                    const auto& cp = e.cls.cp[i];
                    if (cp.tag == CP_CLASS) {
                        state.note_bake_owner(e.cls.cp_utf8(cp.idx1), noop);
                    } else if (cp.tag == CP_METHODREF || cp.tag == CP_INTERFACE_METHODREF) {
                        auto ref = e.cls.cp_member_ref(static_cast<uint16_t>(i));
                        if (ref.valid()) state.note_bake_call(ref.owner, ref.name, ref.desc, noop);
                    }
                }
            }
        }
        out.classes.reserve(state.loaded_classes.size());
        for (auto& e : state.loaded_classes) {
            out.classes.push_back(std::move(e.cls));
        }
        out.load_stats.classes_kept = out.classes.size();
        out.load_stats.classes_pruned = 0;
    }

    if (state.saw_url_classloader && !state.baked_urls &&
        extra.bake_mode == AotBakeMode::Auto && state.bake_inputs.size() >= 2) {
        out.warnings.push_back(
            "baked-plugins: URLClassLoader is referenced without loadClass/findClass; "
            "keeping tree-shaking enabled on secondary positional JARs "
            "(pass --bake-plugins to retain all classes for URL lookups)");
    }

    if (extra.jmod_classes_loaded_out) *extra.jmod_classes_loaded_out = state.jmod_loaded_count;
    if (!err_out.empty()) return false;
    out.load_stats.resources_embedded = out.resources.size();
    out.load_stats.load_ms = t.elapsed_ms();
    return true;
}

bool load_aot_program(const std::vector<std::string>& inputs,
                      const AotOptions& opts,
                      AotProgram& out,
                      std::string& err_out) {
    AotLoadOptions lopts;
    lopts.inputs = inputs;
    lopts.main_class = opts.main_class;
#if __has_include("native/aot_types.h")
    lopts.classpath = opts.classpath;
    lopts.keep_patterns = opts.keep_patterns;
    lopts.keep_annotations = opts.keep_annotations;
    lopts.all_classes = opts.all_classes || opts.shared_lib;
    lopts.bake_plugins = !opts.allow_plugins && !opts.shared_lib;
    lopts.embed_resources = opts.embed_resources;
#else
    lopts.all_classes = opts.shared_lib;
#endif
    return load_aot_program(lopts, out, err_out);
}

} // namespace mcj
