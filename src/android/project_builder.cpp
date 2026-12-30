#include "android/project_builder.h"
#include "android/android_packager.h"
#include "android/maven_resolver.h"
#include "android/mcj_toml.h"
#include "classpath/class_reader.h"
#include "classpath/classpath.h"
#include "classpath/zip_reader.h"
#include "common/util.h"
#include "dex/class_to_dex.h"
#include "java/codegen.h"
#include "java/parser.h"
#include "java/sema.h"
#include "kotlin/kt_frontend.h"
#include "kotlin/kotlin_runner.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace mcj {

namespace {

struct MavenCoord {
    std::string group;
    std::string artifact;
    std::string version;
};

// Minimal zero-dependency protobuf wire-format decoder for legacy AGP dependencies.pb
bool read_varint(const uint8_t* data, size_t len, size_t& pos, uint64_t& out) {
    out = 0;
    int shift = 0;
    while (pos < len && shift < 64) {
        uint8_t b = data[pos++];
        out |= uint64_t(b & 0x7F) << shift;
        if (!(b & 0x80)) return true;
        shift += 7;
    }
    return false;
}

bool skip_pb_field(const uint8_t* data, size_t len, size_t& pos, uint32_t wire_type) {
    uint64_t v = 0;
    switch (wire_type) {
        case 0: return read_varint(data, len, pos, v);
        case 1: if (pos + 8 > len) return false; pos += 8; return true;
        case 2: if (!read_varint(data, len, pos, v) || pos + v > len) return false; pos += size_t(v); return true;
        case 5: if (pos + 4 > len) return false; pos += 4; return true;
        default: return false;
    }
}

void parse_maven_library(const uint8_t* data, size_t len, MavenCoord& mc) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!read_varint(data, len, pos, tag)) break;
        uint32_t fn = uint32_t(tag >> 3);
        uint32_t wt = uint32_t(tag & 7);
        if (wt == 2) {
            uint64_t slen = 0;
            if (!read_varint(data, len, pos, slen) || pos + slen > len) break;
            std::string s(reinterpret_cast<const char*>(data + pos), size_t(slen));
            pos += size_t(slen);
            if (fn == 1) mc.group = std::move(s);
            else if (fn == 2) mc.artifact = std::move(s);
            else if (fn == 5) mc.version = std::move(s);
        } else {
            if (!skip_pb_field(data, len, pos, wt)) break;
        }
    }
}

void parse_library_msg(const uint8_t* data, size_t len, std::vector<MavenCoord>& out) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!read_varint(data, len, pos, tag)) break;
        uint32_t fn = uint32_t(tag >> 3);
        uint32_t wt = uint32_t(tag & 7);
        if (fn == 1 && wt == 2) {
            uint64_t mlen = 0;
            if (!read_varint(data, len, pos, mlen) || pos + mlen > len) break;
            MavenCoord mc;
            parse_maven_library(data + pos, size_t(mlen), mc);
            pos += size_t(mlen);
            if (!mc.group.empty() && !mc.artifact.empty() && !mc.version.empty()) {
                out.push_back(std::move(mc));
            }
        } else {
            if (!skip_pb_field(data, len, pos, wt)) break;
        }
    }
}

std::vector<MavenCoord> parse_dependencies_pb(const std::string& pb_path) {
    std::vector<MavenCoord> coords;
    std::vector<uint8_t> buf;
    if (!read_file_bytes(pb_path, buf)) return coords;

    size_t pos = 0;
    while (pos < buf.size()) {
        uint64_t tag = 0;
        if (!read_varint(buf.data(), buf.size(), pos, tag)) break;
        uint32_t fn = uint32_t(tag >> 3);
        uint32_t wt = uint32_t(tag & 7);
        if (fn == 1 && wt == 2) {
            uint64_t llen = 0;
            if (!read_varint(buf.data(), buf.size(), pos, llen) || pos + llen > buf.size()) break;
            parse_library_msg(buf.data() + pos, size_t(llen), coords);
            pos += size_t(llen);
        } else {
            if (!skip_pb_field(buf.data(), buf.size(), pos, wt)) break;
        }
    }
    return coords;
}

void resolve_gradle_coord_to_jars(const MavenCoord& mc, std::vector<std::string>& out_jars) {
    fs::path base = fs::path(get_home_dir()) / ".gradle/caches/modules-2/files-2.1" /
                    mc.group / mc.artifact / mc.version;
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return;

    std::string jar_path, aar_path;
    for (const auto& hdir : fs::directory_iterator(base, ec)) {
        if (!hdir.is_directory()) continue;
        for (const auto& f : fs::directory_iterator(hdir.path(), ec)) {
            if (!f.is_regular_file()) continue;
            std::string p = f.path().string();
            std::string fn = f.path().filename().string();
            if (ends_with(fn, "-sources.jar") || ends_with(fn, "-javadoc.jar") || ends_with(fn, "-api.jar")) continue;
            if (ends_with(fn, ".jar") && jar_path.empty()) jar_path = p;
            else if (ends_with(fn, ".aar") && aar_path.empty()) aar_path = p;
        }
    }

    if (!jar_path.empty()) {
        out_jars.push_back(jar_path);
        return;
    }
    if (!aar_path.empty()) {
        std::string key = hex64(fnv1a_64(aar_path));
        std::string unpack_dir = get_cache_dir() + "/aar-jars/" + mc.artifact + "-" + mc.version + "-" + key;
        fs::path marker = fs::path(unpack_dir) / ".done";
        if (!fs::is_regular_file(marker, ec)) {
            fs::create_directories(unpack_dir, ec);
            ZipArchive aar;
            if (aar.open_file(aar_path)) {
                int idx = 0;
                for (const auto& e : aar.entries()) {
                    if (e.name == "classes.jar" || e.name == "api.jar" ||
                        (starts_with(e.name, "libs/") && ends_with(e.name, ".jar"))) {
                        std::vector<uint8_t> jb;
                        if (aar.extract_entry(e, jb) && !jb.empty()) {
                            std::string out_p = unpack_dir + "/" + std::to_string(idx++) + "_" +
                                                fs::path(e.name).filename().string();
                            write_file_bytes(out_p, jb);
                        }
                    }
                }
            }
            write_file_bytes(marker.string(), reinterpret_cast<const uint8_t*>("1"), 1);
        }
        for (const auto& f : fs::directory_iterator(unpack_dir, ec)) {
            if (f.is_regular_file() && ends_with(f.path().string(), ".jar")) {
                out_jars.push_back(f.path().string());
            }
        }
    }
}

std::unordered_map<std::string, uint64_t> load_hash_manifest(const std::string& path) {
    std::unordered_map<std::string, uint64_t> map;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        auto tab = line.find('\t');
        if (tab != std::string::npos) {
            uint64_t h = std::strtoull(line.substr(0, tab).c_str(), nullptr, 16);
            map[line.substr(tab + 1)] = h;
        }
    }
    return map;
}

void save_hash_manifest(const std::string& path, const std::unordered_map<std::string, uint64_t>& map) {
    fs::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream out(path);
    for (const auto& kv : map) {
        out << hex64(kv.second) << "\t" << kv.first << "\n";
    }
}

uint64_t hash_file_fast(const std::string& path) {
    std::vector<uint8_t> b;
    if (!read_file_bytes(path, b)) return 0;
    return fnv1a_64(b.data(), b.size());
}

bool env_flag_enabled(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    std::string s(v);
    return s == "1" || s == "true" || s == "yes" || s == "on";
}

struct NativeCompileResult {
    bool ok = false;
    size_t class_count = 0;
    Diagnostics diag;
};

NativeCompileResult compile_native_sources(
    const std::vector<std::string>& files,
    const std::vector<std::string>* preloaded_sources,
    bool is_kotlin,
    const std::vector<std::string>& cp_entries,
    const std::vector<fs::path>& out_dirs) {
    NativeCompileResult res;
    if (files.empty()) {
        res.ok = true;
        return res;
    }

    Classpath cp;
    for (const auto& e : cp_entries) {
        if (!e.empty()) cp.add_entry(e);
    }
    cp.add_jdk_stdlib();

    std::vector<std::unique_ptr<CompilationUnit>> units(files.size());
    std::vector<Diagnostics> pdiags(files.size());
    parallel_for(files.size(), [&](size_t i) {
        std::string buf;
        const std::string* sp = nullptr;
        if (preloaded_sources) {
            sp = &(*preloaded_sources)[i];
        } else {
            if (!read_file_string(files[i], buf)) {
                pdiags[i].error(files[i], 0, 0, "failed to read source file");
                return;
            }
            sp = &buf;
        }
        units[i] = is_kotlin ? parse_kotlin_to_ast(files[i], *sp, pdiags[i])
                             : parse_java(files[i], *sp, pdiags[i]);
    });
    for (auto& d : pdiags) {
        for (auto& it : d.items) res.diag.items.push_back(std::move(it));
    }
    if (res.diag.has_errors()) return res;
    for (size_t i = 0; i < units.size(); ++i) {
        if (!units[i]) {
            res.diag.error(files[i], 0, 0, "failed to parse source file");
            return res;
        }
    }

    std::vector<std::unique_ptr<ClassDecl>> extra;
    std::vector<std::pair<std::string, ClassDecl*>> all_cls;
    if (!analyze_java(units, cp, extra, all_cls, res.diag) || res.diag.has_errors()) return res;

    std::vector<EmittedClass> emitted(all_cls.size());
    std::vector<Diagnostics> ediags(all_cls.size());
    parallel_for(all_cls.size(), [&](size_t i) {
        emit_class_file(*all_cls[i].second, all_cls[i].first, cp, emitted[i], ediags[i]);
    });
    for (auto& d : ediags) {
        for (auto& it : d.items) res.diag.items.push_back(std::move(it));
    }
    if (res.diag.has_errors()) return res;

    for (const auto& eco : emitted) {
        for (const auto& dir : out_dirs) {
            if (!write_file_bytes((dir / (eco.internal_name + ".class")).string(), eco.bytes)) {
                res.diag.error(eco.internal_name, 0, 0, "failed to write emitted class file");
                return res;
            }
        }
    }
    res.class_count = emitted.size();
    res.ok = true;
    return res;
}

std::string first_diag_error(const Diagnostics& diag) {
    for (const auto& d : diag.items) {
        if (!d.is_warning) {
            std::string loc = d.file.empty() ? "" : (fs::path(d.file).filename().string() + ":" + std::to_string(d.line) + ": ");
            std::string msg = loc + d.message;
            if (msg.size() > 140) msg = msg.substr(0, 137) + "...";
            return msg;
        }
    }
    return "native compile error";
}

// Compute a deterministic ABI hash over all .class files under `dir` using ClassSummary
// (class/super/interfaces/inner classes/fields+ConstantValue/method names+descriptors+flags),
// deliberately excluding method `Code` bytes so body-only edits skip Kotlin K2!
uint64_t compute_classes_dir_abi_hash(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    std::vector<fs::path> files;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file() && ends_with(e.path().string(), ".class")) {
            files.push_back(e.path());
        }
    }
    if (files.empty()) return 0;
    std::sort(files.begin(), files.end());

    uint64_t h = 14695981039346656037ULL;
    auto mix_str = [&](std::string_view sv) {
        h = fnv1a_64(sv, h);
        uint8_t sep = 0xff;
        h = fnv1a_64(&sep, 1, h);
    };
    auto mix_u64 = [&](uint64_t v) {
        h = fnv1a_64(&v, sizeof(v), h);
    };

    for (const auto& f : files) {
        std::vector<uint8_t> bytes;
        if (!read_file_bytes(f.string(), bytes)) continue;
        ClassSummary cs;
        if (!parse_class_summary(bytes.data(), bytes.size(), cs)) {
            mix_str("RAW");
            mix_str(fs::relative(f, dir, ec).string());
            h = fnv1a_64(bytes.data(), bytes.size(), h);
            continue;
        }
        mix_str("C");
        mix_str(cs.name);
        mix_u64(cs.access_flags);
        mix_str(cs.super_name);

        auto ifaces = cs.interfaces;
        std::sort(ifaces.begin(), ifaces.end());
        for (const auto& itf : ifaces) mix_str(itf);

        auto inners = cs.inner_classes;
        std::sort(inners.begin(), inners.end());
        for (const auto& in : inners) mix_str(in);

        std::vector<const FieldSummary*> flds;
        flds.reserve(cs.fields.size());
        for (const auto& fld : cs.fields) flds.push_back(&fld);
        std::sort(flds.begin(), flds.end(), [](const FieldSummary* a, const FieldSummary* b) {
            if (a->name != b->name) return a->name < b->name;
            return a->descriptor < b->descriptor;
        });
        for (const auto* fld : flds) {
            mix_str("F");
            mix_str(fld->name);
            mix_str(fld->descriptor);
            mix_u64(fld->access_flags);
            mix_u64(static_cast<uint64_t>(fld->const_value.kind));
            switch (fld->const_value.kind) {
                case ConstValue::NONE: break;
                case ConstValue::INT:
                case ConstValue::LONG: mix_u64(static_cast<uint64_t>(fld->const_value.i)); break;
                case ConstValue::FLOAT:
                case ConstValue::DOUBLE: mix_u64(fld->const_value.raw_bits); break;
                case ConstValue::STRING: mix_str(fld->const_value.s); break;
            }
        }

        std::vector<const MethodSummary*> mths;
        mths.reserve(cs.methods.size());
        for (const auto& m : cs.methods) mths.push_back(&m);
        std::sort(mths.begin(), mths.end(), [](const MethodSummary* a, const MethodSummary* b) {
            if (a->name != b->name) return a->name < b->name;
            return a->descriptor < b->descriptor;
        });
        for (const auto* m : mths) {
            mix_str("M");
            mix_str(m->name);
            mix_str(m->descriptor);
            mix_u64(m->access_flags);
        }
    }
    return h;
}

struct PersistedKtPartition {
    bool valid = false;
    bool force_k2 = false;
    bool had_demotion = false;
    std::unordered_set<std::string> native_set;
    std::unordered_set<std::string> k2_set;
};

PersistedKtPartition load_kt_partition(const std::string& path) {
    PersistedKtPartition p;
    std::ifstream in(path);
    if (!in) return p;
    std::string line;
    bool saw_hdr = false;
    while (std::getline(in, line)) {
        if (starts_with(line, "#HDR=")) {
            saw_hdr = true;
            p.force_k2 = (line.find("force_k2=1") != std::string::npos);
            p.had_demotion = (line.find("demoted=1") != std::string::npos);
            continue;
        }
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string mode = line.substr(0, tab);
        std::string fp = line.substr(tab + 1);
        if (mode == "native") p.native_set.insert(std::move(fp));
        else if (mode == "k2") p.k2_set.insert(std::move(fp));
    }
    p.valid = saw_hdr;
    return p;
}

void save_kt_partition(
    const std::string& path,
    bool force_k2,
    bool had_demotion,
    const std::vector<std::string>& native_files,
    const std::vector<std::string>& k2_files) {
    fs::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream out(path);
    out << "#HDR=v1;force_k2=" << (force_k2 ? "1" : "0")
        << ";demoted=" << (had_demotion ? "1" : "0") << "\n";
    for (const auto& f : native_files) out << "native\t" << f << "\n";
    for (const auto& f : k2_files) out << "k2\t" << f << "\n";
}

bool is_pure_app_dex(const std::vector<uint8_t>& dex, const std::string& ns_prefix) {
    if (dex.size() < 112 || ns_prefix.empty()) return false;
    if (std::memcmp(dex.data(), "dex\n", 4) != 0) return false;
    auto rd32 = [&](size_t off) -> uint32_t {
        return uint32_t(dex[off]) | (uint32_t(dex[off + 1]) << 8) |
               (uint32_t(dex[off + 2]) << 16) | (uint32_t(dex[off + 3]) << 24);
    };
    uint32_t str_cnt = rd32(56), str_off = rd32(60);
    uint32_t typ_cnt = rd32(64), typ_off = rd32(68);
    uint32_t cls_cnt = rd32(96), cls_off = rd32(100);
    if (cls_cnt == 0) return false;
    if (cls_off + uint64_t(cls_cnt) * 32 > dex.size()) return false;

    std::string r_exact = ns_prefix + "R;";
    std::string r_inner = ns_prefix + "R$";

    for (uint32_t i = 0; i < cls_cnt; ++i) {
        uint32_t tidx = rd32(cls_off + i * 32);
        if (tidx >= typ_cnt) return false;
        uint32_t sidx = rd32(typ_off + tidx * 4);
        if (sidx >= str_cnt) return false;
        uint32_t sdata = rd32(str_off + sidx * 4);
        if (sdata >= dex.size()) return false;
        size_t p = sdata;
        while (p < dex.size() && (dex[p] & 0x80)) ++p;
        ++p;
        if (p >= dex.size()) return false;
        const char* desc = reinterpret_cast<const char*>(dex.data() + p);
        size_t slen = strnlen(desc, dex.size() - p);
        std::string_view sv(desc, slen);
        if (!starts_with(sv, ns_prefix)) return false;
        if (sv == r_exact || starts_with(sv, r_inner)) return false;
    }
    return true;
}

std::string find_debug_keystore_legacy() {
    std::string home = get_home_dir();
    const std::string candidates[] = {
        home + "/.android/debug.keystore",
        home + "/.cache/mulingo-toolchain/debug.keystore",
    };
    std::error_code ec;
    for (const auto& c : candidates) {
        if (fs::is_regular_file(c, ec)) return c;
    }
    return "";
}

bool repack_legacy_gradle_apk(
    const fs::path& proj,
    const fs::path& out_base,
    const fs::path& dex_path,
    const std::string& namespace_pkg,
    const std::string& sdk_dir,
    int min_sdk,
    const std::string& apk_out) {
    std::error_code ec;
    fs::path base_apk = proj / "app/build/outputs/apk/debug/app-debug.apk";
    if (!fs::is_regular_file(base_apk, ec)) base_apk = proj / "app/build/outputs/apk/release/app-release.apk";
    if (!fs::is_regular_file(base_apk, ec)) {
        std::cerr << "mcj build --apk: no base APK found at app/build/outputs/apk/{debug,release}/\n";
        return false;
    }
    std::string bt_dir = find_build_tools_dir(sdk_dir);
    std::string zipalign = bt_dir + "/zipalign";
    std::string apksigner = bt_dir + "/apksigner";
    std::string keystore = find_debug_keystore_legacy();
    if (bt_dir.empty() || keystore.empty()) return false;

    fs::path base_nodex = out_base / "base-nodex.apk";
    fs::path dex_slot_file = out_base / "app-dex-slot.txt";
    std::string base_sig = hex64(fnv1a_64(base_apk.string() + ":" + std::to_string(fs::file_size(base_apk, ec))));
    std::string app_dex_name;
    {
        std::ifstream in(dex_slot_file);
        std::string s1, s2;
        if (std::getline(in, s1) && std::getline(in, s2) && s1 == base_sig && fs::is_regular_file(base_nodex, ec)) {
            app_dex_name = s2;
        }
    }
    if (app_dex_name.empty()) {
        ZipArchive apk_zip;
        if (!apk_zip.open_file(base_apk.string())) return false;
        std::string ns_prefix = namespace_pkg.empty() ? "" : ("L" + dot_to_slash(namespace_pkg) + "/");
        std::vector<std::pair<int, const ZipEntry*>> dex_entries;
        std::vector<std::string> to_delete;
        for (const auto& e : apk_zip.entries()) {
            if (starts_with(e.name, "META-INF/") &&
                (ends_with(e.name, ".SF") || ends_with(e.name, ".RSA") ||
                 ends_with(e.name, ".DSA") || ends_with(e.name, ".EC") || ends_with(e.name, "/MANIFEST.MF"))) {
                to_delete.push_back(e.name);
            } else if (starts_with(e.name, "classes") && ends_with(e.name, ".dex") && e.name.find('/') == std::string::npos) {
                int num = (e.name == "classes.dex") ? 1 : std::atoi(e.name.c_str() + 7);
                dex_entries.push_back({num, &e});
            }
        }
        std::sort(dex_entries.begin(), dex_entries.end());
        std::vector<uint8_t> is_app(dex_entries.size(), 0);
        parallel_for(dex_entries.size(), [&](size_t i) {
            std::vector<uint8_t> raw;
            if (apk_zip.extract_entry(*dex_entries[i].second, raw)) is_app[i] = is_pure_app_dex(raw, ns_prefix) ? 1 : 0;
        });
        std::vector<const ZipEntry*> kept;
        for (size_t i = 0; i < dex_entries.size(); ++i) {
            if (is_app[i]) to_delete.push_back(dex_entries[i].second->name);
            else kept.push_back(dex_entries[i].second);
        }
        fs::copy_file(base_apk, base_nodex, fs::copy_options::overwrite_existing, ec);
        fs::path renum_dir = out_base / "renum-dex";
        fs::remove_all(renum_dir, ec);
        fs::create_directories(renum_dir, ec);
        std::vector<std::string> renum_add;
        for (size_t k = 0; k < kept.size(); ++k) {
            std::string want = (k == 0) ? "classes.dex" : ("classes" + std::to_string(k + 1) + ".dex");
            if (kept[k]->name != want) {
                to_delete.push_back(kept[k]->name);
                std::vector<uint8_t> raw;
                apk_zip.extract_entry(*kept[k], raw);
                write_file_bytes((renum_dir / want).string(), raw);
                renum_add.push_back(want);
            }
        }
        if (!to_delete.empty()) {
            std::string cmd = "zip -q -d \"" + base_nodex.string() + "\"";
            for (const auto& d : to_delete) cmd += " \"" + d + "\"";
            std::system(cmd.c_str());
        }
        if (!renum_add.empty()) {
            std::string cmd = "cd \"" + renum_dir.string() + "\" && zip -q -0 \"" + base_nodex.string() + "\"";
            for (const auto& a : renum_add) cmd += " \"" + a + "\"";
            if (std::system(cmd.c_str()) != 0) return false;
        }
        fs::remove_all(renum_dir, ec);
        size_t slot = kept.size() + 1;
        app_dex_name = (slot == 1) ? "classes.dex" : ("classes" + std::to_string(slot) + ".dex");
        std::ofstream out(dex_slot_file);
        out << base_sig << "\n" << app_dex_name << "\n";
    }
    fs::path unsigned_apk = out_base / "unsigned.apk";
    fs::path aligned_apk = out_base / "aligned.apk";
    fs::path stage_dir = out_base / "dex-stage";
    fs::create_directories(stage_dir, ec);
    fs::copy_file(base_nodex, unsigned_apk, fs::copy_options::overwrite_existing, ec);
    fs::copy_file(dex_path, stage_dir / app_dex_name, fs::copy_options::overwrite_existing, ec);
    if (std::system(("cd \"" + stage_dir.string() + "\" && zip -q -D -6 \"" + unsigned_apk.string() + "\" \"" + app_dex_name + "\"").c_str()) != 0) return false;
    std::string alog;
    if (!run_zipalign_16k(zipalign, unsigned_apk.string(), aligned_apk.string(), alog)) {
        std::cerr << "mcj build --apk: zipalign failed:\n" << alog << "\n";
        return false;
    }
    fs::path final_apk = fs::absolute(apk_out);
    if (final_apk.has_parent_path()) fs::create_directories(final_apk.parent_path(), ec);
    std::string jh = detect_java_home();
    std::string env_prefix = "JAVA_HOME=\"" + jh + "\" PATH=\"" + jh + "/bin:$PATH\" ";
    std::string v1_flag = (min_sdk >= 24) ? " --v1-signing-enabled false" : "";
    return std::system((env_prefix + "\"" + apksigner + "\" sign" + v1_flag + " --v4-signing-enabled false --ks \"" + keystore +
                        "\" --ks-pass pass:android --key-pass pass:android --ks-key-alias androiddebugkey"
                        " --out \"" + final_apk.string() + "\" \"" + aligned_apk.string() + "\"").c_str()) == 0;
}

} // namespace

int build_android_project(const AndroidBuildOptions& opts) {
    Timer total_t;
    std::error_code ec;
    fs::path proj = fs::canonical(opts.project_dir, ec);
    if (ec || !fs::is_directory(proj)) {
        std::cerr << "mcj build: invalid project directory: " << opts.project_dir << "\n";
        return 1;
    }

    McjProjectConfig cfg = load_project_config(proj);
    if (!opts.abi_filters.empty()) cfg.abi_filters = opts.abi_filters;
    auto dotenv = parse_dotenv_file(proj / ".env");
    VersionStamp ver = resolve_version_stamp(proj, cfg, dotenv, opts.bump_version, opts.version_code, opts.version_name);

    std::string sdk_dir = detect_android_sdk(cfg.compile_sdk, proj.string());
    std::string android_jar = find_android_jar(sdk_dir, cfg.compile_sdk);
    if (android_jar.empty()) {
        std::cerr << "mcj build: cannot locate android.jar (compileSdk=" << cfg.compile_sdk << ")\n";
        return 1;
    }

    fs::path out_base = opts.out_dir.empty() ? (proj / "app/build/mcj" / opts.variant) : fs::path(opts.out_dir);
    fs::path classes_dir = out_base / "classes";
    fs::path java_classes_dir = out_base / "java-classes";
    fs::path native_kt_classes_dir = out_base / "native-kt-classes";
    fs::path gen_dir = out_base / "generated";
    bool no_java_fallback = env_flag_enabled("MCJ_NO_JAVA_FALLBACK");
    bool force_k2 = opts.force_k2 || env_flag_enabled("MCJ_FORCE_K2");
    if (opts.clean_global_cache) {
        std::string cache_dir = get_cache_dir();
        if (!cache_dir.empty() && cache_dir != "/" && fs::exists(cache_dir, ec)) {
            if (!opts.quiet) {
                std::cout << "==> Purging global mcj cache (" << cache_dir << ")..." << std::endl;
            }
            fs::remove_all(cache_dir, ec);
        }
    }
    if (opts.clean && fs::exists(out_base, ec)) {
        fs::remove_all(out_base, ec);
    }
    fs::create_directories(classes_dir, ec);
    fs::create_directories(java_classes_dir, ec);
    fs::create_directories(gen_dir, ec);

    // Determine whether we are in standalone mcj.toml mode or legacy Gradle-cache mode
    bool has_deps = !cfg.dependencies.empty() || !cfg.boms.empty() ||
                    (opts.variant != "release" && !cfg.debug_dependencies.empty());
    bool standalone_toml = cfg.from_toml &&
                           (has_deps || !fs::is_directory(proj / "app/build/intermediates/metadata_library_dependencies_report", ec));

    // 1. Resolve Dependencies (FR-1: Native Maven/Gradle Module Resolver OR legacy dependencies.pb)
    Timer t_cp;
    std::vector<std::string> cp_jars;
    std::vector<std::string> dep_jars;
    std::vector<UnpackedAar> aars;
    bool cp_unchanged = false;
    ResourceBuildResult res_out;
    std::string r_jar;
    double ms_res = 0.0;

    if (standalone_toml) {
        if (has_deps) {
            MavenResolveOptions mopts;
            mopts.repo_urls = cfg.repo_urls;
            mopts.boms = cfg.boms;
            mopts.artifacts = cfg.dependencies;
            if (opts.variant != "release") {
                mopts.artifacts.insert(mopts.artifacts.end(), cfg.debug_dependencies.begin(), cfg.debug_dependencies.end());
            }
            mopts.prefer_android = true;
            mopts.offline = opts.offline;
            mopts.progress = !opts.quiet && !opts.check_only;
            mopts.lock_file = (out_base / "deps.lock").string();
            mopts.lock_key = hex64(fnv1a_64(opts.variant + "|" + cfg.raw_toml_content));

            bool had_lock = fs::is_regular_file(mopts.lock_file, ec);
            std::vector<ResolvedArtifact> resolved;
            std::string dep_err;
            if (!resolve_maven_dependencies(mopts, resolved, dep_err)) {
                std::cerr << "mcj build: " << dep_err << "\n";
                return 1;
            }
            unpack_artifacts_for_android(resolved, aars, dep_jars);
            cp_unchanged = had_lock && !opts.clean;
        } else {
            cp_unchanged = !opts.clean && fs::is_regular_file(out_base / "res-build/link.sig", ec);
        }

        // FR-2: Standalone aapt2 compile/link + manifest merge + R.jar!
        Timer t_res;
        res_out = build_android_resources(proj, cfg, ver, opts.variant, sdk_dir, android_jar, aars, out_base, opts.quiet || opts.check_only);
        ms_res = t_res.elapsed_ms();
        if (!res_out.ok) {
            std::cerr << "mcj build: " << res_out.err << "\n";
            return 1;
        }
        r_jar = res_out.r_jar_path;
        if (res_out.changed) cp_unchanged = false;

        cp_jars.push_back(android_jar);
        if (!r_jar.empty()) cp_jars.push_back(r_jar);
        for (const auto& j : dep_jars) cp_jars.push_back(j);
    } else {
        // Legacy Gradle-cache fallback (for projects without mcj.toml [dependencies])
        std::string dep_pb;
        fs::path dep_base = proj / "app/build/intermediates/metadata_library_dependencies_report";
        if (fs::is_directory(dep_base, ec)) {
            for (const auto& entry : fs::recursive_directory_iterator(dep_base, ec)) {
                if (entry.is_regular_file() && entry.path().filename() == "dependencies.pb") {
                    dep_pb = entry.path().string();
                    break;
                }
            }
        }
        fs::path r_base = proj / "app/build/intermediates/compile_and_runtime_not_namespaced_r_class_jar";
        if (fs::is_directory(r_base, ec)) {
            for (const auto& entry : fs::recursive_directory_iterator(r_base, ec)) {
                if (entry.is_regular_file() && entry.path().filename() == "R.jar") {
                    if (entry.path().string().find("/" + opts.variant + "/") != std::string::npos) {
                        r_jar = entry.path().string();
                        break;
                    }
                    if (r_jar.empty()) r_jar = entry.path().string();
                }
            }
        }

        std::string cp_cache_file = (out_base / "classpath.txt").string();
        uint64_t dep_sig = dep_pb.empty() ? 0 : hash_file_fast(dep_pb);
        {
            std::ifstream in(cp_cache_file);
            std::string first_line;
            if (std::getline(in, first_line) && starts_with(first_line, "#SIG=")) {
                uint64_t prev_sig = std::strtoull(first_line.c_str() + 5, nullptr, 16);
                if (prev_sig == dep_sig && dep_sig != 0) {
                    std::string line;
                    while (std::getline(in, line)) if (!line.empty()) cp_jars.push_back(line);
                    cp_unchanged = !cp_jars.empty();
                }
            }
        }
        if (!cp_unchanged) {
            cp_jars.clear();
            cp_jars.push_back(android_jar);
            if (!r_jar.empty()) cp_jars.push_back(r_jar);
            if (!dep_pb.empty()) {
                auto coords = parse_dependencies_pb(dep_pb);
                std::vector<std::vector<std::string>> per_coord(coords.size());
                parallel_for(coords.size(), [&](size_t i) { resolve_gradle_coord_to_jars(coords[i], per_coord[i]); });
                std::unordered_set<std::string> seen;
                for (const auto& j : cp_jars) seen.insert(j);
                for (auto& list : per_coord) {
                    for (auto& j : list) if (seen.insert(j).second) cp_jars.push_back(std::move(j));
                }
            }
            std::ofstream out(cp_cache_file);
            out << "#SIG=" << hex64(dep_sig) << "\n";
            for (const auto& j : cp_jars) out << j << "\n";
        }
    }
    double ms_cp_resolve = t_cp.elapsed_ms();

    // 2. FR-3: Generate BuildConfig.java natively from mcj.toml [build_config] + .env!
    std::string generated_bc_java;
    if (cfg.from_toml && cfg.build_config) {
        generated_bc_java = generate_build_config_java(cfg, opts.variant, ver, dotenv, gen_dir);
    }

    // 3. Discover all .kt and .java sources
    Timer t_scan;
    std::vector<std::string> java_files;
    std::vector<std::string> kt_files;

    auto scan_dir = [&](const fs::path& d) {
        if (!fs::is_directory(d, ec)) return;
        for (const auto& entry : fs::recursive_directory_iterator(d, ec)) {
            if (!entry.is_regular_file()) continue;
            std::string p = entry.path().string();
            if (ends_with(p, ".java")) java_files.push_back(p);
            else if (ends_with(p, ".kt")) kt_files.push_back(p);
        }
    };
    for (const auto& sd : cfg.main_src_dirs) scan_dir(proj / sd);
    if (!generated_bc_java.empty()) {
        java_files.push_back(generated_bc_java);
    } else {
        scan_dir(proj / "app/build/generated/source/buildConfig" / opts.variant);
    }
    std::sort(java_files.begin(), java_files.end());
    std::sort(kt_files.begin(), kt_files.end());

    // Hash all source files in parallel (and retain .kt source text for partitioning/native compile)
    std::vector<uint64_t> java_hashes(java_files.size(), 0);
    std::vector<std::string> kt_sources(kt_files.size());
    std::vector<uint64_t> kt_hashes(kt_files.size(), 0);
    const size_t total_src = java_files.size() + kt_files.size();
    parallel_for(total_src, [&](size_t i) {
        if (i < java_files.size()) {
            java_hashes[i] = hash_file_fast(java_files[i]);
        } else {
            size_t ki = i - java_files.size();
            if (read_file_string(kt_files[ki], kt_sources[ki])) {
                kt_hashes[ki] = fnv1a_64(kt_sources[ki]);
            }
        }
    });

    std::string manifest_path = (out_base / "hashes.tsv").string();
    auto prev_hashes = opts.clean ? std::unordered_map<std::string, uint64_t>{} : load_hash_manifest(manifest_path);
    std::unordered_map<std::string, uint64_t> cur_hashes;
    std::vector<std::string> mod_java, mod_kt, rem_kt;
    std::unordered_set<std::string> mod_kt_set;

    for (size_t i = 0; i < java_files.size(); ++i) {
        cur_hashes[java_files[i]] = java_hashes[i];
        auto it = prev_hashes.find(java_files[i]);
        if (it == prev_hashes.end() || it->second != java_hashes[i]) {
            mod_java.push_back(java_files[i]);
        }
    }
    for (size_t i = 0; i < kt_files.size(); ++i) {
        cur_hashes[kt_files[i]] = kt_hashes[i];
        auto it = prev_hashes.find(kt_files[i]);
        if (it == prev_hashes.end() || it->second != kt_hashes[i]) {
            mod_kt.push_back(kt_files[i]);
            mod_kt_set.insert(kt_files[i]);
        }
    }
    for (const auto& kv : prev_hashes) {
        if (cur_hashes.find(kv.first) == cur_hashes.end() && ends_with(kv.first, ".kt")) {
            rem_kt.push_back(kv.first);
        }
    }

    // Partition .kt files into native C++ (kt_frontend) vs Kotlin K2 subsets
    std::string part_path = (out_base / "kt-partition.tsv").string();
    std::string abi_path = (out_base / "native-kt-abi.txt").string();
    PersistedKtPartition prev_part = opts.clean ? PersistedKtPartition{} : load_kt_partition(part_path);
    if (!prev_part.valid && !prev_hashes.empty() && !opts.clean) {
        // Legacy upgrade compatibility: prior build compiled all .kt files with K2.
        for (const auto& kv : prev_hashes) {
            if (ends_with(kv.first, ".kt")) prev_part.k2_set.insert(kv.first);
        }
    }
    std::string prev_native_abi = "0000000000000000";
    if (!opts.clean) {
        std::string raw_abi;
        if (read_file_string(abi_path, raw_abi)) {
            std::string t = trim(raw_abi);
            if (!t.empty()) prev_native_abi = t;
        }
    }

    std::vector<size_t> native_indices;
    std::vector<size_t> k2_indices;
    if (!kt_files.empty()) {
        bool can_reuse_part = !opts.check_only && mod_kt.empty() && rem_kt.empty() &&
                              !prev_hashes.empty() && !opts.clean && prev_part.valid &&
                              prev_part.force_k2 == force_k2 && (!prev_part.had_demotion || !no_java_fallback) &&
                              (prev_part.native_set.size() + prev_part.k2_set.size() == kt_files.size());
        if (force_k2) {
            k2_indices.resize(kt_files.size());
            for (size_t i = 0; i < kt_files.size(); ++i) k2_indices[i] = i;
        } else if (can_reuse_part) {
            bool all_matched = true;
            for (size_t i = 0; i < kt_files.size(); ++i) {
                if (prev_part.native_set.count(kt_files[i])) native_indices.push_back(i);
                else if (prev_part.k2_set.count(kt_files[i])) k2_indices.push_back(i);
                else { all_matched = false; break; }
            }
            if (!all_matched) {
                native_indices.clear();
                k2_indices.clear();
                can_reuse_part = false;
            }
        }
        if (!force_k2 && !can_reuse_part) {
            KtPartition part = partition_kotlin_files(kt_files, kt_sources);
            native_indices = std::move(part.native_indices);
            k2_indices = std::move(part.k2_indices);
        }
    }
    double ms_scan = t_scan.elapsed_ms();

    if (opts.check_only) {
        std::cout << "Project:      " << proj.string() << (standalone_toml ? " (mcj.toml standalone)" : " (gradle-compat)") << "\n"
                  << "Variant:      " << opts.variant << " (versionCode=" << ver.version_code
                  << ", versionName=" << ver.version_name << ")\n"
                  << "compileSdk:   " << cfg.compile_sdk << " (" << android_jar << ")\n"
                  << "Kotlin:       " << cfg.kotlin_version << " (" << native_indices.size() << " native, "
                  << k2_indices.size() << " K2" << (force_k2 ? "; forced" : "")
                  << "; compose=" << (cfg.has_compose ? "yes" : "no")
                  << ", serialization=" << (cfg.has_serialization ? "yes" : "no") << ")\n"
                  << "Classpath:    " << cp_jars.size() << " JARs (" << aars.size() << " AARs)\n"
                  << "Sources:      " << kt_files.size() << " .kt, " << java_files.size() << " .java\n"
                  << "Dirty files:  " << mod_kt.size() << " .kt, " << mod_java.size() << " .java\n";
        return 0;
    }

    // 4. Compile .java files NATIVELY in C++ with mcj!
    double ms_java = 0.0;
    bool any_compiled = false;
    if (!java_files.empty() && (!mod_java.empty() || prev_hashes.empty())) {
        if (!opts.quiet) {
            std::cout << "==> Compiling " << java_files.size() << " Java source file(s) natively..." << std::endl;
        }
        Timer t_java;
        std::vector<std::string> java_cp = {android_jar};
        if (!r_jar.empty()) java_cp.push_back(r_jar);
        NativeCompileResult jres = compile_native_sources(
            java_files, nullptr, /*is_kotlin=*/false, java_cp, {java_classes_dir, classes_dir});
        if (!jres.ok) {
            jres.diag.print_all();
            return 1;
        }
        ms_java = t_java.elapsed_ms();
        any_compiled = true;
    }

    // 5a. Compile simple .kt files NATIVELY in C++ via kt_frontend into native-kt-classes/
    double ms_native_kt = 0.0;
    double ms_kt = 0.0;
    std::vector<std::string> native_files;
    std::vector<std::string> native_srcs;
    std::unordered_set<std::string> native_set;
    native_files.reserve(native_indices.size());
    native_srcs.reserve(native_indices.size());
    for (size_t idx : native_indices) {
        native_files.push_back(kt_files[idx]);
        native_srcs.push_back(kt_sources[idx]);
        native_set.insert(kt_files[idx]);
    }
    std::vector<std::string> k2_files;
    std::unordered_set<std::string> k2_set;
    k2_files.reserve(k2_indices.size());
    for (size_t idx : k2_indices) {
        k2_files.push_back(kt_files[idx]);
        k2_set.insert(kt_files[idx]);
    }

    size_t demoted_count = 0;
    std::string demote_reason;
    bool need_native_kt = false;
    bool native_kt_abi_changed = false;
    std::string cur_native_abi = "0000000000000000";

    if (native_files.empty()) {
        if (fs::exists(native_kt_classes_dir, ec)) fs::remove_all(native_kt_classes_dir, ec);
        native_kt_abi_changed = (prev_native_abi != cur_native_abi) || !prev_part.native_set.empty();
        if (!prev_part.native_set.empty()) any_compiled = true;
    } else {
        bool native_membership_changed = (native_set != prev_part.native_set);
        bool any_native_dirty = false;
        for (const auto& f : native_files) {
            if (mod_kt_set.count(f)) { any_native_dirty = true; break; }
        }
        bool native_dir_missing = !fs::is_directory(native_kt_classes_dir, ec);
        need_native_kt = native_membership_changed || any_native_dirty || !mod_java.empty() ||
                         res_out.changed || prev_hashes.empty() || opts.clean || native_dir_missing;
        if (need_native_kt) {
            if (!opts.quiet) {
                std::cout << "==> Compiling " << native_files.size() << " Kotlin file(s) natively..." << std::endl;
            }
            fs::remove_all(native_kt_classes_dir, ec);
            fs::create_directories(native_kt_classes_dir, ec);
            std::vector<std::string> native_cp = cp_jars;
            native_cp.push_back(java_classes_dir.string());
            Timer t_nkt;
            NativeCompileResult nres = compile_native_sources(
                native_files, &native_srcs, /*is_kotlin=*/true, native_cp, {native_kt_classes_dir});
            ms_native_kt = t_nkt.elapsed_ms();
            if (!nres.ok) {
                if (no_java_fallback) {
                    nres.diag.print_all();
                    std::cerr << "mcj build: native Kotlin compilation failed and --no-java-fallback is set\n";
                    return 1;
                }
                demoted_count = native_files.size();
                demote_reason = first_diag_error(nres.diag);
                fs::remove_all(native_kt_classes_dir, ec);
                for (const auto& f : native_files) {
                    k2_files.push_back(f);
                    k2_set.insert(f);
                }
                std::sort(k2_files.begin(), k2_files.end());
                native_files.clear();
                native_set.clear();
                cur_native_abi = "0000000000000000";
                native_kt_abi_changed = (prev_native_abi != cur_native_abi) || !prev_part.native_set.empty();
                if (!opts.quiet) {
                    std::cout << "    [mcj] native Kotlin compile failed (" << demote_reason
                              << "); demoting " << demoted_count << " file(s) to K2" << std::endl;
                }
            } else {
                any_compiled = true;
                cur_native_abi = hex64(compute_classes_dir_abi_hash(native_kt_classes_dir));
                native_kt_abi_changed = (cur_native_abi != prev_native_abi) || prev_part.native_set.empty();
            }
        } else {
            cur_native_abi = prev_native_abi;
        }
    }

    // 5b. Compile remaining .kt files incrementally via one-shot Kotlin K2 + Compose + Serialization runner
    bool k2_membership_changed = (k2_set != prev_part.k2_set);
    bool native_membership_changed_final = (native_set != prev_part.native_set);
    bool ran_k2 = false;
    bool skipped_k2_abi_unchanged = false;
    std::string k2_ver_display = cfg.kotlin_version;
    fs::path k2_ok_path = out_base / "k2-ok.sig";
    bool prev_k2_dirty = !prev_part.k2_set.empty() && prev_part.valid && !fs::is_regular_file(k2_ok_path, ec);

    if (k2_files.empty()) {
        if (!prev_part.k2_set.empty() || fs::exists(k2_ok_path, ec)) {
            // All remaining Kotlin files moved to native or were removed: drop stale K2 outputs.
            fs::remove_all(classes_dir, ec);
            fs::create_directories(classes_dir, ec);
            fs::remove_all(out_base / "ic-work", ec);
            fs::remove(k2_ok_path, ec);
            any_compiled = true;
        }
    } else {
        std::vector<std::string> mod_k2;
        std::vector<std::string> rem_k2;
        for (const auto& f : k2_files) {
            if (mod_kt_set.count(f) || !prev_part.k2_set.count(f)) mod_k2.push_back(f);
        }
        size_t dirty_k2_kt_count = mod_k2.size();
        mod_k2.insert(mod_k2.end(), mod_java.begin(), mod_java.end());
        for (const auto& f : prev_part.k2_set) {
            if (!k2_set.count(f)) rem_k2.push_back(f);
        }

        bool need_k2 = !mod_k2.empty() || !rem_k2.empty() || !mod_java.empty() || res_out.changed ||
                       prev_hashes.empty() || opts.clean || native_kt_abi_changed || k2_membership_changed ||
                       prev_k2_dirty;
        if (need_k2) {
            if (!opts.quiet) {
                if (prev_part.k2_set.empty() || opts.clean) {
                    std::cout << "==> Compiling Kotlin (" << k2_files.size() << " files, full build)..." << std::endl;
                } else {
                    std::cout << "==> Compiling Kotlin (" << dirty_k2_kt_count << " dirty / "
                              << k2_files.size() << " total, incremental)..." << std::endl;
                }
            }
            Timer t_kt;
            KotlinToolchain tc = locate_kotlin_toolchain(cfg.kotlin_version);
            if (!tc.valid()) {
                std::cerr << "mcj build: Kotlin " << cfg.kotlin_version << " compiler jars not found in cache or Maven Central\n";
                return 1;
            }
            k2_ver_display = tc.version;

            auto make_k2_req = [&](bool include_native_cp, bool clean_ic) {
                KotlinCompileRequest req;
                req.project_id = proj.string() + ":" + opts.variant;
                req.project_root = proj.string();
                req.build_dir = out_base.string();
                req.output_dir = classes_dir.string();
                req.kotlin_version = tc.version;
                req.jvm_target = cfg.jvm_target;
                req.module_name = proj.filename().string() + "_" + opts.variant;
                req.classpath = cp_jars;
                req.classpath.push_back(java_classes_dir.string());
                if (include_native_cp && !native_files.empty() && fs::is_directory(native_kt_classes_dir, ec)) {
                    req.classpath.push_back(native_kt_classes_dir.string());
                }
                if (cfg.has_compose && !tc.compose_plugin.empty()) req.plugin_jars.push_back(tc.compose_plugin);
                if (cfg.has_serialization && !tc.serialization_plugin.empty()) req.plugin_jars.push_back(tc.serialization_plugin);
                req.all_sources = java_files;
                req.all_sources.insert(req.all_sources.end(), k2_files.begin(), k2_files.end());
                if (!clean_ic) {
                    req.modified_sources = mod_k2;
                    req.removed_sources = rem_k2;
                }
                req.incremental = true;
                req.classpath_unchanged = !clean_ic && !prev_k2_dirty && cp_unchanged &&
                                          !native_kt_abi_changed && !native_membership_changed_final;
                req.clean_cache = clean_ic;
                return req;
            };

            fs::remove(k2_ok_path, ec);
            KotlinCompileRequest req = make_k2_req(!native_files.empty(), opts.clean);
            KotlinCompileResponse resp = compile_kotlin_k2(tc, req);
            if (!resp.ok && !native_files.empty() && !no_java_fallback) {
                // Safety net: demote all native Kotlin files to K2 and retry once.
                // Back up previous K2 outputs/IC cache so a genuine compile error leaves the
                // last-known-good state consistent with hashes.tsv and kt-partition.tsv.
                demoted_count = native_files.size();
                demote_reason = "K2 retry after mixed compile error";
                if (!opts.quiet) {
                    std::cout << "    [mcj] K2 failed with " << demoted_count
                              << " native Kotlin file(s); demoting all to K2 and retrying..." << std::endl;
                }
                fs::path ic_work = out_base / "ic-work";
                fs::path cls_bak = out_base / "classes-retry-bak";
                fs::path ic_bak = out_base / "ic-work-retry-bak";
                fs::remove_all(cls_bak, ec);
                fs::remove_all(ic_bak, ec);
                bool had_cls = fs::exists(classes_dir, ec);
                bool had_ic = fs::exists(ic_work, ec);
                if (had_cls) fs::rename(classes_dir, cls_bak, ec);
                if (had_ic) fs::rename(ic_work, ic_bak, ec);
                fs::remove_all(native_kt_classes_dir, ec);
                fs::create_directories(classes_dir, ec);

                auto saved_native_files = native_files;
                auto saved_k2_files = k2_files;
                for (const auto& f : native_files) {
                    k2_files.push_back(f);
                    k2_set.insert(f);
                }
                std::sort(k2_files.begin(), k2_files.end());
                native_files.clear();
                native_set.clear();
                cur_native_abi = "0000000000000000";
                native_kt_abi_changed = true;

                KotlinCompileRequest retry_req = make_k2_req(/*include_native_cp=*/false, /*clean_ic=*/true);
                resp = compile_kotlin_k2(tc, retry_req);
                if (resp.ok) {
                    fs::remove_all(cls_bak, ec);
                    fs::remove_all(ic_bak, ec);
                } else {
                    fs::remove_all(classes_dir, ec);
                    fs::remove_all(ic_work, ec);
                    if (had_cls) fs::rename(cls_bak, classes_dir, ec);
                    if (had_ic) fs::rename(ic_bak, ic_work, ec);
                    native_files = std::move(saved_native_files);
                    k2_files = std::move(saved_k2_files);
                }
            }
            ms_kt = t_kt.elapsed_ms();
            if (!resp.ok) {
                // Drop uncommitted native-kt-classes if rebuilt this run so reverting an edit
                // cannot reuse stale broken .class files against unchanged hashes.tsv.
                if (need_native_kt) fs::remove_all(native_kt_classes_dir, ec);
                if (!resp.output.empty()) std::cerr << resp.output;
                std::cerr << "mcj build: Kotlin compilation failed (exit=" << resp.exit_code << ")\n";
                return 1;
            }
            if (!resp.output.empty()) std::cerr << resp.output;
            write_file_bytes(k2_ok_path.string(), reinterpret_cast<const uint8_t*>("ok\n"), 3);
            any_compiled = true;
            ran_k2 = true;
        } else if (need_native_kt && !native_files.empty()) {
            skipped_k2_abi_unchanged = true;
        }
    }

    if (!opts.quiet && !kt_files.empty() && (need_native_kt || ran_k2 || demoted_count > 0)) {
        std::cout << "    Kotlin: " << k2_ver_display << " (" << native_files.size() << " native, "
                  << k2_files.size() << " K2";
        if (force_k2) std::cout << "; forced";
        if (demoted_count > 0) std::cout << "; " << demoted_count << " demoted: " << demote_reason;
        if (skipped_k2_abi_unchanged) std::cout << "; K2 skipped, native ABI unchanged";
        std::cout << ")" << std::endl;
    }

    save_hash_manifest(manifest_path, cur_hashes);
    save_kt_partition(part_path, force_k2, demoted_count > 0, native_files, k2_files);
    if (!k2_files.empty() && !prev_k2_dirty && !fs::is_regular_file(k2_ok_path, ec)) {
        write_file_bytes(k2_ok_path.string(), reinterpret_cast<const uint8_t*>("ok\n"), 3);
    }
    {
        std::string abi_line = cur_native_abi + "\n";
        write_file_bytes(abi_path, reinterpret_cast<const uint8_t*>(abi_line.data()), abi_line.size());
    }

    // 6. Emit Android classes.dex natively in C++!
    double ms_dex = 0.0;
    size_t class_count = 0;
    size_t dex_size = 0;
    fs::path dex_path = out_base / "classes.dex";
    fs::path dex_sig_path = out_base / "dex.sig";
    const std::string want_dex_sig = "mcj-dex-v5";
    std::string prev_dex_sig;
    bool dex_stale = !read_file_string(dex_sig_path.string(), prev_dex_sig) || prev_dex_sig != want_dex_sig;
    bool need_app_dex = opts.emit_dex && !(opts.variant == "release" && cfg.minify && !opts.apk_out.empty());
    if (need_app_dex && (any_compiled || dex_stale || !fs::is_regular_file(dex_path, ec))) {
        Timer t_dex;
        std::vector<std::string> cls_files;
        std::unordered_set<std::string> rel_seen;
        auto collect_classes = [&](const fs::path& root) {
            if (!fs::is_directory(root, ec)) return;
            for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
                if (entry.is_regular_file() && ends_with(entry.path().string(), ".class")) {
                    std::string rel = fs::relative(entry.path(), root, ec).string();
                    if (rel_seen.insert(rel).second) cls_files.push_back(entry.path().string());
                }
            }
        };
        collect_classes(native_kt_classes_dir);
        collect_classes(java_classes_dir);
        collect_classes(classes_dir);
        class_count = cls_files.size();
        if (!opts.quiet) {
            std::cout << "==> Emitting classes.dex (" << class_count << " classes)..." << std::endl;
        }
        std::vector<std::vector<uint8_t>> bufs(cls_files.size());
        parallel_for(cls_files.size(), [&](size_t i) { read_file_bytes(cls_files[i], bufs[i]); });
        std::vector<uint8_t> dex_bytes;
        if (!compile_classes_to_dex(bufs, dex_bytes) || !write_file_bytes(dex_path.string(), dex_bytes)) {
            std::cerr << "mcj build: failed to emit " << dex_path.string() << "\n";
            return 1;
        }
        dex_size = dex_bytes.size();
        write_file_bytes(dex_sig_path.string(), reinterpret_cast<const uint8_t*>(want_dex_sig.data()), want_dex_sig.size());
        ms_dex = t_dex.elapsed_ms();
    }

    // 7. Standalone Fresh APK Packaging (FR-2 + FR-4) OR Legacy Gradle APK Repack!
    double ms_apk = 0.0;
    if (!opts.apk_out.empty()) {
        Timer t_apk;
        if (standalone_toml) {
            std::string pkg_err;
            if (!package_standalone_apk(proj, cfg, opts.variant, sdk_dir, android_jar,
                                        aars, dep_jars, res_out, classes_dir, java_classes_dir,
                                        native_kt_classes_dir, dex_path, dotenv, out_base,
                                        opts.apk_out, pkg_err, opts.quiet)) {
                std::cerr << "mcj build --apk: " << pkg_err << "\n";
                return 1;
            }
        } else {
            if (!opts.quiet) {
                std::cout << "==> Packaging & signing " << fs::path(opts.apk_out).filename().string() << "..." << std::endl;
            }
            if (!repack_legacy_gradle_apk(proj, out_base, dex_path, cfg.namespace_pkg, sdk_dir, cfg.min_sdk, opts.apk_out)) {
                return 1;
            }
        }
        ms_apk = t_apk.elapsed_ms();
    }

    std::cout << "[mcj build] " << proj.filename().string() << " (" << opts.variant << "): ";
    if (!any_compiled && !res_out.changed && opts.apk_out.empty()) {
        std::cout << "UP-TO-DATE in " << total_t.elapsed_ms() << " ms "
                  << "(cp=" << ms_cp_resolve << "ms, res=" << ms_res << "ms, scan=" << ms_scan << "ms)\n";
    } else {
        std::cout << kt_files.size() << " .kt + " << java_files.size() << " .java";
        if (need_app_dex) {
            if (class_count > 0) std::cout << " -> " << class_count << " classes, " << dex_size << " B dex";
            else std::cout << " -> cached dex";
        } else if (opts.variant == "release" && cfg.minify && !opts.apk_out.empty()) {
            std::cout << " -> R8 minified";
        } else {
            std::cout << " -> compiled (.class)";
        }
        if (!opts.apk_out.empty()) std::cout << " -> " << opts.apk_out;
        std::cout << " in " << total_t.elapsed_ms() << " ms "
                  << "(cp=" << ms_cp_resolve << "ms [" << cp_jars.size() << " jars]";
        if (standalone_toml) std::cout << ", res=" << ms_res << "ms";
        std::cout << ", scan=" << ms_scan << "ms, java=" << ms_java << "ms";
        if (ms_native_kt > 0.0) std::cout << ", kt_native=" << ms_native_kt << "ms";
        std::cout << ", kt=" << ms_kt << "ms";
        if (need_app_dex) std::cout << ", dex=" << ms_dex << "ms";
        if (!opts.apk_out.empty()) std::cout << ", apk=" << ms_apk << "ms";
        std::cout << ")\n";
    }
    return 0;
}

} // namespace mcj
