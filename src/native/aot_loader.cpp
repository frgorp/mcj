#include "native/aot_loader.h"
#include "classpath/zip_reader.h"
#include "common/util.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <queue>
#include <set>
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

struct LoadedClassEntry {
    ParsedClass cls;
    bool is_primary = false;
};

struct LoaderState {
    const AotLoadOptions& opts;
    AotProgram& out;
    std::string& err;

    LoaderState(const AotLoadOptions& o, AotProgram& p, std::string& e)
        : opts(o), out(p), err(e) {}

    std::vector<LoadedClassEntry> loaded_classes;
    std::unordered_map<std::string, size_t> class_index; // internal_name -> index in loaded_classes
    std::unordered_set<std::string> seen_resources;
    std::unordered_map<std::string, size_t> service_resource_idx; // "META-INF/services/X" -> index in out.resources
    std::unordered_map<std::string, std::unordered_set<std::string>> seen_service_providers;
    std::unordered_set<std::string> visited_paths;
    std::queue<std::string> pending_manifest_cp;
    bool captured_primary_manifest = false;

    void add_class(ParsedClass&& pc, bool is_primary) {
        if (pc.name.empty() || (pc.access_flags & ACC_MODULE)) return;
        out.load_stats.total_classes_scanned++;
        if (class_index.find(pc.name) != class_index.end()) return; // first-wins
        size_t idx = loaded_classes.size();
        class_index.emplace(pc.name, idx);
        loaded_classes.push_back({std::move(pc), is_primary});
    }

    void add_service_file(const std::string& resource_path, const std::vector<uint8_t>& bytes) {
        constexpr std::string_view kSvcPrefix = "META-INF/services/";
        if (!starts_with(resource_path, kSvcPrefix)) return;
        std::string svc_raw = resource_path.substr(kSvcPrefix.size());
        if (svc_raw.empty() || svc_raw.find('/') != std::string::npos) return;
        std::string svc_internal = dot_to_slash(svc_raw);

        std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        std::vector<std::string> newly_added;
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
            std::string prov_internal = dot_to_slash(prov);
            if (seen_service_providers[svc_internal].insert(prov_internal).second) {
                out.service_providers[svc_internal].push_back(prov_internal);
                newly_added.push_back(prov);
            }
        }

        if (opts.embed_resources) {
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

    void add_resource(const std::string& resource_path, std::vector<uint8_t>&& bytes) {
        if (resource_path.empty() || is_signature_metadata(resource_path)) return;
        if (starts_with(resource_path, "META-INF/services/") &&
            resource_path.size() > 18 &&
            resource_path.find('/', 18) == std::string::npos) {
            add_service_file(resource_path, bytes);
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
                          std::vector<std::string>& manifest_cp_out) {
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
                add_resource(re.first, std::move(raw));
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

    bool load_source_path(const std::string& raw_path, bool is_primary, bool strict_missing) {
        if (raw_path.empty()) return true;

        std::error_code ec;
        fs::path fp(raw_path);
        fs::path canon = fs::weakly_canonical(fp, ec);
        std::string canon_key = ec ? raw_path : canon.string();
        if (!visited_paths.insert(canon_key).second) return true;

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

        if (ends_with(low, ".jar") || ends_with(low, ".zip") || ends_with(low, ".jmod")) {
            ZipArchive za;
            if (!za.open_file(raw_path)) {
                if (strict_missing) { err = "cannot open archive: " + raw_path; return false; }
                out.warnings.push_back("cannot open archive: " + raw_path);
                return true;
            }
            std::vector<std::string> manifest_cp;
            load_zip_archive(za, raw_path, is_primary, ends_with(low, ".jmod"), manifest_cp);
            // Defer manifest Class-Path entries so all explicit primary CLI inputs are loaded first
            for (auto& dep : manifest_cp) {
                pending_manifest_cp.push(std::move(dep));
            }
            return true;
        }

        // Individual .class file
        std::vector<uint8_t> raw;
        if (!read_file_bytes(raw_path, raw)) {
            if (strict_missing) { err = "cannot read file: " + raw_path; return false; }
            out.warnings.push_back("cannot read file: " + raw_path);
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
            auto it = out.service_providers.find(cls_name);
            if (it != out.service_providers.end()) {
                for (const auto& prov : it->second) mark(prov);
            }
        };

        mark = [&](const std::string& cls_name) {
            if (cls_name.empty()) return;
            trigger_services(cls_name);
            if (class_index.find(cls_name) == class_index.end()) return;
            if (reachable.insert(cls_name).second) {
                worklist.push(cls_name);
            }
        };

        // Seed roots: main_class + --keep patterns
        if (!out.main_class.empty()) mark(out.main_class);
        for (const auto& pat : opts.keep_patterns) {
            for (const auto& e : loaded_classes) {
                if (match_keep_pattern(pat, e.cls.name)) mark(e.cls.name);
            }
        }

        while (!worklist.empty()) {
            std::string cur_name = std::move(worklist.front());
            worklist.pop();

            trigger_services(cur_name);

            auto idx_it = class_index.find(cur_name);
            if (idx_it == class_index.end()) continue;
            const ParsedClass& c = loaded_classes[idx_it->second].cls;

            mark(c.super_name);
            for (const auto& iface : c.interfaces) mark(iface);
            if (c.enclosing_method.present) mark(c.enclosing_method.class_name);
            mark(c.nest_host);

            bool uses_reflection_lookup = false;
            for (size_t i = 1; i < c.cp.size(); ++i) {
                const auto& e = c.cp[i];
                if (e.tag == CP_CLASS) {
                    std::string cn = extract_class_from_cp_class(c.cp_utf8(e.idx1));
                    mark(cn);
                    if (cn == "java/lang/Class" || cn == "java/lang/ClassLoader") {
                        uses_reflection_lookup = true;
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
                        mark(cand);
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
                out.classes.push_back(std::move(e.cls));
            }
        }
        out.load_stats.classes_kept = out.classes.size();
        out.load_stats.classes_pruned = loaded_classes.size() - out.classes.size();
    }

    // Builtin class hierarchy loaded once from mcj_rt_builtins.def so RTA subtype checks
    // cross JDK/runtime classes (e.g. AbstractQueue -> Queue, AbstractList -> List).
    struct BuiltinHierarchy {
        std::unordered_map<std::string, std::string> super_of;
        std::unordered_map<std::string, std::vector<std::string>> ifaces_of;
    };

    static const BuiltinHierarchy& builtin_hierarchy() {
        static const BuiltinHierarchy h = []() {
            BuiltinHierarchy bh;
#if __has_include("native/runtime/mcj_rt_builtins.def")
#define MCJ_BUILTIN_CLASS(iname, cstruct, cisym, sup, allocfn) \
    do { const char* s_ = (sup); if (s_ && s_[0] != '\0') bh.super_of[iname] = s_; } while (0);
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
    void tree_shake_methods_rta() {
        const BuiltinHierarchy& builtins = builtin_hierarchy();
        auto find_cls = [&](const std::string& name) -> const ParsedClass* {
            auto it = class_index.find(name);
            return (it == class_index.end()) ? nullptr : &loaded_classes[it->second].cls;
        };

        auto is_subtype = [&](const std::string& sub, const std::string& sup) -> bool {
            if (sub == sup || sup == "java/lang/Object") return true;
            std::unordered_set<std::string> vis;
            std::queue<std::string> q;
            q.push(sub);
            while (!q.empty()) {
                std::string cur = std::move(q.front());
                q.pop();
                if (cur == sup) return true;
                if (!vis.insert(cur).second) continue;
                if (const ParsedClass* pc = find_cls(cur)) {
                    if (!pc->super_name.empty()) q.push(pc->super_name);
                    for (const auto& ifc : pc->interfaces) q.push(ifc);
                } else {
                    if (auto sit = builtins.super_of.find(cur); sit != builtins.super_of.end()) {
                        q.push(sit->second);
                    }
                    if (auto iit = builtins.ifaces_of.find(cur); iit != builtins.ifaces_of.end()) {
                        for (const auto& ifc : iit->second) q.push(ifc);
                    }
                }
            }
            return false;
        };

        auto find_declared_method = [](const ParsedClass* pc, const std::string& name,
                                       const std::string& desc) -> const ParsedMethod* {
            if (!pc) return nullptr;
            for (const auto& m : pc->methods) {
                if (m.name == name && m.descriptor == desc) return &m;
            }
            return nullptr;
        };

        auto package_of = [](std::string_view cls) -> std::string_view {
            size_t slash = cls.rfind('/');
            return (slash == std::string_view::npos) ? std::string_view{} : cls.substr(0, slash);
        };

        auto is_subclass_of = [&](const std::string& sub, const std::string& sup) -> bool {
            if (sub == sup || sup == "java/lang/Object") return true;
            std::string cur = sub;
            std::unordered_set<std::string> vis;
            while (!cur.empty() && vis.insert(cur).second) {
                if (cur == sup) return true;
                if (const ParsedClass* pc = find_cls(cur)) {
                    cur = pc->super_name;
                } else if (auto sit = builtins.super_of.find(cur); sit != builtins.super_of.end()) {
                    cur = sit->second;
                } else {
                    break;
                }
            }
            return false;
        };

        // JVMS §5.4.5 Method Overriding (including transitive package-private chains)
        std::function<bool(const ParsedClass&, const ParsedMethod&,
                           const ParsedClass&, const ParsedMethod&)> method_overrides;
        method_overrides = [&](const ParsedClass& sub_cls, const ParsedMethod& sub_m,
                               const ParsedClass& sup_cls, const ParsedMethod& sup_m) -> bool {
            if (&sub_cls == &sup_cls) return true;
            if (sub_m.name != sup_m.name || sub_m.descriptor != sup_m.descriptor) return false;
            if ((sub_m.access_flags & (ACC_PRIVATE | ACC_STATIC)) ||
                (sup_m.access_flags & (ACC_PRIVATE | ACC_STATIC))) return false;
            if (!is_subclass_of(sub_cls.name, sup_cls.name)) return false;
            if (sup_m.access_flags & (ACC_PUBLIC | ACC_PROTECTED)) return true;
            if (package_of(sub_cls.name) == package_of(sup_cls.name)) return true;

            std::string cur = sub_cls.super_name;
            std::unordered_set<std::string> vis;
            while (!cur.empty() && cur != sup_cls.name && vis.insert(cur).second) {
                const ParsedClass* mid = find_cls(cur);
                if (!mid) break;
                for (const auto& mid_m : mid->methods) {
                    if (mid_m.name == sup_m.name && mid_m.descriptor == sup_m.descriptor &&
                        !(mid_m.access_flags & (ACC_PRIVATE | ACC_STATIC))) {
                        if (method_overrides(sub_cls, sub_m, *mid, mid_m) &&
                            method_overrides(*mid, mid_m, sup_cls, sup_m)) {
                            return true;
                        }
                    }
                }
                cur = mid->super_name;
            }
            return false;
        };

        // Resolve method(s) per JVMS §5.4.3.3 / §5.4.3.4 / §5.4.5:
        // - Filters ACC_STATIC and ACC_PRIVATE according to invocation kind
        // - Enforces JVMS §5.4.5 package-private override checks relative to declared_owner
        // - Uses maximally-specific superinterface resolution for default methods
        enum class ResolveKind : uint8_t { VIRTUAL, STATIC, SPECIAL };
        using ResolvedMethod = std::pair<const ParsedClass*, const ParsedMethod*>;

        auto resolve_methods = [&](const std::string& start_cls, const std::string& name,
                                   const std::string& desc, ResolveKind kind,
                                   const std::string& declared_owner = "") -> std::vector<ResolvedMethod> {
            std::vector<ResolvedMethod> result;
            const ParsedClass* start_pc = find_cls(start_cls);
            if (!start_pc) return result;

            if (kind == ResolveKind::STATIC) {
                // Interface static methods are never inherited (JVMS §5.4.3.4)
                if (start_pc->access_flags & ACC_INTERFACE) {
                    const ParsedMethod* m = find_declared_method(start_pc, name, desc);
                    if (m && (m->access_flags & ACC_STATIC)) result.push_back({start_pc, m});
                    return result;
                }
                std::string cur = start_cls;
                std::unordered_set<std::string> vis;
                while (!cur.empty() && vis.insert(cur).second) {
                    const ParsedClass* pc = find_cls(cur);
                    if (!pc) break;
                    const ParsedMethod* m = find_declared_method(pc, name, desc);
                    if (m && (m->access_flags & ACC_STATIC)) {
                        result.push_back({pc, m});
                        return result;
                    }
                    cur = pc->super_name;
                }
                return result;
            }

            if (kind == ResolveKind::SPECIAL && (start_pc->access_flags & ACC_INTERFACE)) {
                const ParsedMethod* m = find_declared_method(start_pc, name, desc);
                if (m && !(m->access_flags & ACC_STATIC) && !(m->access_flags & ACC_ABSTRACT)) {
                    result.push_back({start_pc, m});
                    return result;
                }
            } else if (!(start_pc->access_flags & ACC_INTERFACE)) {
                // For VIRTUAL dispatch, check if declared_owner resolves to a package-private method
                const ParsedClass* decl_cls = nullptr;
                const ParsedMethod* decl_m = nullptr;
                if (kind == ResolveKind::VIRTUAL && !declared_owner.empty()) {
                    std::string dcur = declared_owner;
                    std::unordered_set<std::string> dvis;
                    while (!dcur.empty() && dvis.insert(dcur).second) {
                        const ParsedClass* dc = find_cls(dcur);
                        if (!dc) break;
                        const ParsedMethod* dm = find_declared_method(dc, name, desc);
                        if (dm && !(dm->access_flags & (ACC_STATIC | ACC_PRIVATE))) {
                            decl_cls = dc;
                            decl_m = dm;
                            break;
                        }
                        dcur = dc->super_name;
                    }
                }

                std::string cur = start_cls;
                std::unordered_set<std::string> vis;
                while (!cur.empty() && vis.insert(cur).second) {
                    const ParsedClass* pc = find_cls(cur);
                    if (!pc) break;
                    const ParsedMethod* m = find_declared_method(pc, name, desc);
                    if (m && !(m->access_flags & ACC_STATIC)) {
                        bool is_priv = (m->access_flags & ACC_PRIVATE) != 0;
                        // Private methods never participate in virtual dispatch or superclass lookup
                        if (is_priv && (kind == ResolveKind::VIRTUAL || cur != start_cls)) {
                            cur = pc->super_name;
                            continue;
                        }
                        if (decl_cls && decl_m && !(decl_m->access_flags & (ACC_PUBLIC | ACC_PROTECTED)) &&
                            !method_overrides(*pc, *m, *decl_cls, *decl_m)) {
                            cur = pc->super_name;
                            continue;
                        }
                        if (!(m->access_flags & ACC_ABSTRACT)) {
                            result.push_back({pc, m});
                        }
                        return result;
                    }
                    cur = pc->super_name;
                }
            }

            // Collect all non-abstract, non-private, non-static superinterface methods
            std::unordered_set<std::string> vis_ifc;
            std::queue<std::string> q;
            q.push(start_cls);
            std::vector<ResolvedMethod> candidates;
            while (!q.empty()) {
                std::string c = std::move(q.front());
                q.pop();
                if (!vis_ifc.insert(c).second) continue;
                const ParsedClass* pc = find_cls(c);
                if (!pc) continue;
                if (pc->access_flags & ACC_INTERFACE) {
                    const ParsedMethod* m = find_declared_method(pc, name, desc);
                    if (m && !(m->access_flags & ACC_STATIC) && !(m->access_flags & ACC_PRIVATE) &&
                        !(m->access_flags & ACC_ABSTRACT)) {
                        candidates.push_back({pc, m});
                    }
                }
                if (!pc->super_name.empty()) q.push(pc->super_name);
                for (const auto& ifc : pc->interfaces) q.push(ifc);
            }

            // Keep only maximally-specific superinterfaces (not dominated by any strict subinterface)
            for (size_t i = 0; i < candidates.size(); ++i) {
                bool dominated = false;
                for (size_t j = 0; j < candidates.size(); ++j) {
                    if (i != j && is_subtype(candidates[j].first->name, candidates[i].first->name)) {
                        dominated = true;
                        break;
                    }
                }
                if (!dominated) result.push_back(candidates[i]);
            }
            return result;
        };

        auto resolve_field_owner = [&](const std::string& start_cls, const std::string& name) -> std::string {
            std::unordered_set<std::string> vis;
            std::queue<std::string> q;
            q.push(start_cls);
            while (!q.empty()) {
                std::string c = std::move(q.front());
                q.pop();
                if (!vis.insert(c).second) continue;
                const ParsedClass* pc = find_cls(c);
                if (!pc) continue;
                for (const auto& f : pc->fields) {
                    if (f.name == name) return pc->name;
                }
                if (!pc->super_name.empty()) q.push(pc->super_name);
                for (const auto& ifc : pc->interfaces) q.push(ifc);
            }
            return start_cls;
        };

        auto method_key = [](const std::string& owner, const std::string& name, const std::string& desc) {
            return owner + "#" + name + "#" + desc;
        };

        struct MethodRef {
            std::string owner;
            std::string name;
            std::string desc;
        };

        std::unordered_set<std::string> reachable_classes;
        std::unordered_set<std::string> instantiated_classes;
        std::vector<std::string> instantiated_list;
        std::unordered_set<std::string> dispatched_keys;
        std::vector<MethodRef> dispatched_virtuals;
        std::queue<MethodRef> method_worklist;

        std::function<void(const std::string&)> mark_class;
        std::function<void(const std::string&)> mark_instantiated;
        std::function<void(const std::string&, const std::string&, const std::string&)> mark_method;
        std::function<void(const std::string&, const std::string&, const std::string&)> mark_virtual_dispatch;
        std::function<void(const std::string&)> mark_all_methods_of;

        mark_method = [&](const std::string& owner, const std::string& name, const std::string& desc) {
            const ParsedClass* pc = find_cls(owner);
            if (!pc) return;
            const ParsedMethod* pm = find_declared_method(pc, name, desc);
            if (!pm) return;
            std::string key = method_key(owner, name, desc);
            if (out.reachable_methods.insert(key).second) {
                mark_class(owner);
                method_worklist.push({owner, name, desc});
            }
        };

        mark_all_methods_of = [&](const std::string& cls_name) {
            const ParsedClass* pc = find_cls(cls_name);
            if (!pc) return;
            mark_instantiated(cls_name);
            for (const auto& m : pc->methods) {
                mark_method(pc->name, m.name, m.descriptor);
            }
        };

        mark_class = [&](const std::string& cls_name) {
            if (cls_name.empty()) return;
            const ParsedClass* pc = find_cls(cls_name);
            if (!pc) {
                // Even if service interface is a JDK type not in loaded_classes, check service_providers!
                auto sit = out.service_providers.find(cls_name);
                if (sit != out.service_providers.end()) {
                    for (const auto& prov : sit->second) mark_all_methods_of(prov);
                }
                return;
            }
            if (!reachable_classes.insert(cls_name).second) return;

            mark_class(pc->super_name);
            for (const auto& ifc : pc->interfaces) mark_class(ifc);
            if (pc->enclosing_method.present) mark_class(pc->enclosing_method.class_name);
            mark_class(pc->nest_host);

            // Always keep <clinit> on reachable classes
            mark_method(pc->name, "<clinit>", "()V");

            // Enum classes frequently have values()/valueOf(String) called reflectively
            if ((pc->access_flags & ACC_ENUM) || pc->super_name == "java/lang/Enum") {
                for (const auto& m : pc->methods) {
                    if ((m.access_flags & ACC_STATIC) &&
                        ((m.name == "values" && starts_with(m.descriptor, "()")) ||
                         (m.name == "valueOf" && starts_with(m.descriptor, "(Ljava/lang/String;)")))) {
                        mark_method(pc->name, m.name, m.descriptor);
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
                for (const auto& a : f.annotations) {
                    if (a.visibility == 1) {
                        for_each_anno_class(a, mark_class);
                        if (is_reflective_runtime_anno(a)) has_reflective_member_anno = true;
                    }
                }
            }
            bool is_anno_type = (pc->access_flags & ACC_ANNOTATION) != 0;
            for (const auto& m : pc->methods) {
                bool keep_m = false;
                for (const auto& a : m.annotations) {
                    if (a.visibility == 1) {
                        for_each_anno_class(a, mark_class);
                        if (is_reflective_runtime_anno(a)) {
                            keep_m = true;
                            has_reflective_member_anno = true;
                        }
                    }
                }
                if (is_anno_type && m.has_annotation_default) {
                    for_each_anno_value_class(m.annotation_default, mark_class);
                }
                if (keep_m) {
                    mark_method(pc->name, m.name, m.descriptor);
                }
            }
            if (has_reflective_member_anno && !(pc->access_flags & (ACC_ABSTRACT | ACC_INTERFACE))) {
                const ParsedMethod* ctor = find_declared_method(pc, "<init>", "()V");
                if (ctor && (ctor->access_flags & ACC_PUBLIC)) {
                    mark_instantiated(pc->name);
                    mark_method(pc->name, "<init>", "()V");
                }
            }

            // Trigger ServiceLoader providers for this class/interface
            auto sit = out.service_providers.find(cls_name);
            if (sit != out.service_providers.end()) {
                for (const auto& prov : sit->second) mark_all_methods_of(prov);
            }
        };

        mark_instantiated = [&](const std::string& cls_name) {
            if (cls_name.empty()) return;
            const ParsedClass* pc = find_cls(cls_name);
            if (!pc) return;
            mark_class(cls_name);
            if (!instantiated_classes.insert(cls_name).second) return;
            instantiated_list.push_back(cls_name);

            // Keep all fields' types on instantiated classes (struct layout needs them)
            for (const auto& f : pc->fields) {
                for_each_desc_class(f.descriptor, mark_class);
                for (const auto& a : f.annotations) for_each_anno_class(a, mark_class);
            }

            // Always preserve standard Object / runtime virtual hooks overridden on this class
            // (kept in sync with kObjHooks, kBaseHooks, and kNumHooks in aot_dispatch.cpp).
            static const std::pair<const char*, const char*> kRuntimeHooks[] = {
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
                // java.util.List / Collection hooks (invoked via McjMethodInfo::invoke)
                {"size", "()I"},
                {"get", "(I)Ljava/lang/Object;"},
                {"add", "(ILjava/lang/Object;)V"},
                // java.util.concurrent.Callable hook (invoked via McjMethodInfo::invoke)
                {"call", "()Ljava/lang/Object;"},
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
            };
            for (const auto& hk : kRuntimeHooks) {
                for (const auto& [impl_cls, impl_m] :
                     resolve_methods(cls_name, hk.first, hk.second, ResolveKind::VIRTUAL, cls_name)) {
                    mark_method(impl_cls->name, impl_m->name, impl_m->descriptor);
                }
            }

            // Satisfy all previously recorded virtual/interface dispatches
            for (const auto& vd : dispatched_virtuals) {
                if (is_subtype(cls_name, vd.owner)) {
                    for (const auto& [impl_cls, impl_m] :
                         resolve_methods(cls_name, vd.name, vd.desc, ResolveKind::VIRTUAL, vd.owner)) {
                        mark_method(impl_cls->name, impl_m->name, impl_m->descriptor);
                    }
                }
            }
        };

        mark_virtual_dispatch = [&](const std::string& owner, const std::string& name, const std::string& desc) {
            mark_class(owner);
            // Java 11+ nestmate private invocations use invokevirtual/invokeinterface directly
            if (const ParsedClass* owner_pc = find_cls(owner)) {
                const ParsedMethod* priv_m = find_declared_method(owner_pc, name, desc);
                if (priv_m && (priv_m->access_flags & ACC_PRIVATE) && !(priv_m->access_flags & ACC_STATIC)) {
                    mark_method(owner_pc->name, priv_m->name, priv_m->descriptor);
                    return;
                }
            }
            std::string key = method_key(owner, name, desc);
            if (!dispatched_keys.insert(key).second) return;
            dispatched_virtuals.push_back({owner, name, desc});

            for (const auto& inst : instantiated_list) {
                if (is_subtype(inst, owner)) {
                    for (const auto& [impl_cls, impl_m] :
                         resolve_methods(inst, name, desc, ResolveKind::VIRTUAL, owner)) {
                        mark_method(impl_cls->name, impl_m->name, impl_m->descriptor);
                    }
                }
            }
        };

        auto trace_method_handle = [&](const CpMethodHandle& mh) {
            if (!mh.valid()) return;
            mark_class(mh.owner);
            for_each_desc_class(mh.desc, mark_class);
            switch (mh.ref_kind) {
                case REF_GET_FIELD:
                case REF_PUT_FIELD:
                case REF_GET_STATIC:
                case REF_PUT_STATIC:
                    mark_class(resolve_field_owner(mh.owner, mh.name));
                    break;
                case REF_INVOKE_STATIC: {
                    for (const auto& [ic, im] :
                         resolve_methods(mh.owner, mh.name, mh.desc, ResolveKind::STATIC)) {
                        mark_method(ic->name, im->name, im->descriptor);
                    }
                    break;
                }
                case REF_INVOKE_SPECIAL: {
                    for (const auto& [ic, im] :
                         resolve_methods(mh.owner, mh.name, mh.desc, ResolveKind::SPECIAL)) {
                        mark_method(ic->name, im->name, im->descriptor);
                    }
                    break;
                }
                case REF_NEW_INVOKE_SPECIAL: {
                    mark_instantiated(mh.owner);
                    for (const auto& [ic, im] :
                         resolve_methods(mh.owner, mh.name, mh.desc, ResolveKind::SPECIAL)) {
                        mark_method(ic->name, im->name, im->descriptor);
                    }
                    break;
                }
                case REF_INVOKE_VIRTUAL:
                case REF_INVOKE_INTERFACE:
                    mark_virtual_dispatch(mh.owner, mh.name, mh.desc);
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
            trace_method_handle(c.cp_method_handle(bm.method_ref_idx));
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

        trace_cp_loadable = [&](const ParsedClass& c, uint16_t idx) {
            if (idx == 0 || idx >= c.cp.size()) return;
            const auto& e = c.cp[idx];
            switch (e.tag) {
                case CP_CLASS:
                    mark_class(extract_class_from_cp_class(c.cp_utf8(e.idx1)));
                    break;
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
        if (!out.main_class.empty()) {
            mark_instantiated(out.main_class);
            mark_method(out.main_class, "main", "([Ljava/lang/String;)V");
        }
        for (const auto& pat : opts.keep_patterns) {
            for (const auto& e : loaded_classes) {
                if (match_keep_pattern(pat, e.cls.name)) mark_all_methods_of(e.cls.name);
            }
        }

        // Fixed-point worklist
        while (!method_worklist.empty()) {
            MethodRef mr = std::move(method_worklist.front());
            method_worklist.pop();

            const ParsedClass* pc = find_cls(mr.owner);
            const ParsedMethod* pm = find_declared_method(pc, mr.name, mr.desc);
            if (!pc || !pm) continue;

            for_each_desc_class(pm->descriptor, mark_class);
            for (const auto& ex : pm->thrown_exceptions) mark_class(ex);
            for (const auto& a : pm->annotations) for_each_anno_class(a, mark_class);
            for (const auto& pa : pm->param_annotations) {
                for (const auto& a : pa) for_each_anno_class(a, mark_class);
            }
            if (pm->has_annotation_default) for_each_anno_value_class(pm->annotation_default, mark_class);

            if (!pm->has_code) continue;
            for (const auto& eh : pm->code.exceptions) mark_class(eh.catch_type);

            const auto& bc = pm->code.bytecode;
            bool calls_class_for_name = false;
            std::vector<std::string> method_str_lits;

            for (size_t pc_off = 0; pc_off < bc.size(); ) {
                uint8_t op = bc[pc_off];
                size_t len = bc_insn_len(bc, pc_off);
                if (len == 0 || pc_off + len > bc.size()) break;

                switch (op) {
                    case 0x12: { // ldc
                        uint16_t idx = bc[pc_off + 1];
                        if (idx > 0 && idx < pc->cp.size() && pc->cp[idx].tag == CP_STRING) {
                            method_str_lits.push_back(pc->cp_string(idx));
                        } else {
                            trace_cp_loadable(*pc, idx);
                        }
                        break;
                    }
                    case 0x13: // ldc_w
                    case 0x14: { // ldc2_w
                        uint16_t idx = bc_u2(bc, pc_off + 1);
                        if (idx > 0 && idx < pc->cp.size() && pc->cp[idx].tag == CP_STRING) {
                            method_str_lits.push_back(pc->cp_string(idx));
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
                            mark_class(ref.owner);
                            mark_class(resolve_field_owner(ref.owner, ref.name));
                            for_each_desc_class(ref.desc, mark_class);
                        }
                        break;
                    }
                    case 0xB7: // invokespecial
                    case 0xB8: { // invokestatic
                        auto ref = pc->cp_member_ref(bc_u2(bc, pc_off + 1));
                        if (ref.valid()) {
                            mark_class(ref.owner);
                            for_each_desc_class(ref.desc, mark_class);
                            if ((ref.owner == "java/lang/Class" && ref.name == "forName") ||
                                (ref.owner == "java/lang/ClassLoader" && ref.name == "loadClass")) {
                                calls_class_for_name = true;
                            }
                            ResolveKind rkind = (op == 0xB8) ? ResolveKind::STATIC : ResolveKind::SPECIAL;
                            for (const auto& [ic, im] : resolve_methods(ref.owner, ref.name, ref.desc, rkind)) {
                                mark_method(ic->name, im->name, im->descriptor);
                            }
                        }
                        break;
                    }
                    case 0xB6: // invokevirtual
                    case 0xB9: { // invokeinterface
                        auto ref = pc->cp_member_ref(bc_u2(bc, pc_off + 1));
                        if (ref.valid()) {
                            for_each_desc_class(ref.desc, mark_class);
                            if (ref.owner == "java/lang/ClassLoader" && ref.name == "loadClass") {
                                calls_class_for_name = true;
                            }
                            mark_virtual_dispatch(ref.owner, ref.name, ref.desc);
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

            if (calls_class_for_name) {
                for (const auto& lit : method_str_lits) {
                    std::string cand = dot_to_slash(lit);
                    if (find_cls(cand)) mark_all_methods_of(cand);
                }
            }
        }

        // Preserve deterministic load order
        out.classes.reserve(reachable_classes.size());
        for (auto& e : loaded_classes) {
            if (reachable_classes.count(e.cls.name)) {
                out.classes.push_back(std::move(e.cls));
            }
        }
        out.load_stats.classes_kept = out.classes.size();
        out.load_stats.classes_pruned = loaded_classes.size() - out.classes.size();
    }
};

} // namespace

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
    Timer t;
    out = AotProgram{};
    err_out.clear();

    LoaderState state{opts, out, err_out};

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
        err_out = "main class not found: " + slash_to_dot(out.main_class);
        return false;
    }

    // 5. Tree-shake or keep all classes
    bool do_shake = opts.tree_shake && !opts.all_classes &&
                    (!out.main_class.empty() || !opts.keep_patterns.empty());
    if (do_shake) {
        if (opts.shake_methods) {
            state.tree_shake_methods_rta();
        } else {
            state.tree_shake_classes();
        }
    } else {
        out.classes.reserve(state.loaded_classes.size());
        for (auto& e : state.loaded_classes) {
            out.classes.push_back(std::move(e.cls));
        }
        out.load_stats.classes_kept = out.classes.size();
        out.load_stats.classes_pruned = 0;
    }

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
    lopts.all_classes = opts.all_classes || opts.shared_lib;
    lopts.embed_resources = opts.embed_resources;
#else
    lopts.all_classes = opts.shared_lib;
#endif
    return load_aot_program(lopts, out, err_out);
}

} // namespace mcj
