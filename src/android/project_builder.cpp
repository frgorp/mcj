#include "android/project_builder.h"
#include "android/android_packager.h"
#include "android/maven_resolver.h"
#include "android/mcj_toml.h"
#include "classpath/classpath.h"
#include "classpath/zip_reader.h"
#include "common/util.h"
#include "dex/class_to_dex.h"
#include "java/codegen.h"
#include "java/parser.h"
#include "java/sema.h"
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

struct NativeCompileResult {
    bool ok = false;
    Diagnostics diag;
};

NativeCompileResult compile_native_sources(
    const std::vector<std::string>& java_files,
    const std::vector<std::string>& cp_entries,
    const std::vector<fs::path>& out_dirs) {
    NativeCompileResult res;
    if (java_files.empty()) {
        res.ok = true;
        return res;
    }
    Classpath cp;
    for (const auto& e : cp_entries) {
        if (!e.empty()) cp.add_entry(e);
    }
    cp.add_jdk_stdlib();

    std::vector<std::unique_ptr<CompilationUnit>> units(java_files.size());
    std::vector<Diagnostics> pdiags(java_files.size());
    parallel_for(java_files.size(), [&](size_t i) {
        std::string src;
        if (!read_file_string(java_files[i], src)) {
            pdiags[i].error(java_files[i], 0, 0, "failed to read source file");
            return;
        }
        units[i] = parse_java(java_files[i], src, pdiags[i]);
    });
    for (auto& d : pdiags) {
        for (auto& it : d.items) res.diag.items.push_back(std::move(it));
    }
    if (res.diag.has_errors()) return res;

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
    res.ok = true;
    return res;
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
    fs::path gen_dir = out_base / "generated";
    if (opts.clean_global_cache) {
        // Purges all global mcj caches under get_cache_dir(), including lib-dex/ and cp-snaps/.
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
    // Remove leftover artifacts from the retired hybrid native-Kotlin path so stale .class files
    // cannot linger and any previously native-compiled .kt files are rebuilt cleanly via K2.
    bool had_legacy_native_kt = false;
    if (!opts.check_only) {
        fs::path legacy_native_kt = out_base / "native-kt-classes";
        had_legacy_native_kt = fs::exists(legacy_native_kt, ec);
        if (had_legacy_native_kt) {
            fs::remove_all(legacy_native_kt, ec);
            fs::remove_all(classes_dir, ec);
            fs::remove(out_base / "hashes.tsv", ec);
        }
        fs::remove(out_base / "kt-partition.tsv", ec);
        fs::remove(out_base / "native-kt-abi.txt", ec);
        fs::remove(out_base / "k2-ok.sig", ec);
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
        if (res_out.r_jar_changed) cp_unchanged = false;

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

    // Hash all source files in parallel
    std::vector<std::string> all_src = java_files;
    all_src.insert(all_src.end(), kt_files.begin(), kt_files.end());
    std::vector<uint64_t> hashes(all_src.size(), 0);
    parallel_for(all_src.size(), [&](size_t i) { hashes[i] = hash_file_fast(all_src[i]); });

    std::string manifest_path = (out_base / "hashes.tsv").string();
    auto prev_hashes = (opts.clean || had_legacy_native_kt)
                           ? std::unordered_map<std::string, uint64_t>{}
                           : load_hash_manifest(manifest_path);
    std::unordered_map<std::string, uint64_t> cur_hashes;
    std::vector<std::string> mod_java, mod_kt, rem_kt;

    for (size_t i = 0; i < all_src.size(); ++i) {
        cur_hashes[all_src[i]] = hashes[i];
        auto it = prev_hashes.find(all_src[i]);
        if (it == prev_hashes.end() || it->second != hashes[i]) {
            if (ends_with(all_src[i], ".java")) mod_java.push_back(all_src[i]);
            else mod_kt.push_back(all_src[i]);
        }
    }
    for (const auto& kv : prev_hashes) {
        if (cur_hashes.find(kv.first) == cur_hashes.end() && ends_with(kv.first, ".kt")) {
            rem_kt.push_back(kv.first);
        }
    }
    double ms_scan = t_scan.elapsed_ms();

    if (opts.check_only) {
        std::cout << "Project:      " << proj.string() << (standalone_toml ? " (mcj.toml standalone)" : " (gradle-compat)") << "\n"
                  << "Variant:      " << opts.variant << " (versionCode=" << ver.version_code
                  << ", versionName=" << ver.version_name << ")\n"
                  << "compileSdk:   " << cfg.compile_sdk << " (" << android_jar << ")\n"
                  << "Kotlin:       " << cfg.kotlin_version << " (compose=" << (cfg.has_compose ? "yes" : "no")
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
        NativeCompileResult jres = compile_native_sources(java_files, java_cp, {java_classes_dir, classes_dir});
        if (!jres.ok) {
            jres.diag.print_all();
            return 1;
        }
        ms_java = t_java.elapsed_ms();
        any_compiled = true;
    }

    // 5. Compile .kt files incrementally via one-shot Kotlin K2 + Compose + Serialization runner
    double ms_kt = 0.0;
    bool need_kt = !kt_files.empty() && (!mod_kt.empty() || !rem_kt.empty() || !mod_java.empty() || prev_hashes.empty() || res_out.r_jar_changed);
    if (need_kt) {
        if (!opts.quiet) {
            if (prev_hashes.empty() || opts.clean) {
                std::cout << "==> Compiling Kotlin (" << kt_files.size() << " files, full build)..." << std::endl;
            } else {
                std::cout << "==> Compiling Kotlin (" << mod_kt.size() << " dirty / " << kt_files.size() << " total, incremental)..." << std::endl;
            }
        }
        Timer t_kt;
        KotlinToolchain tc = locate_kotlin_toolchain(cfg.kotlin_version);
        if (!tc.valid()) {
            std::cerr << "mcj build: Kotlin " << cfg.kotlin_version << " compiler jars not found in cache or Maven Central\n";
            return 1;
        }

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

        if (cfg.has_compose && !tc.compose_plugin.empty()) req.plugin_jars.push_back(tc.compose_plugin);
        if (cfg.has_serialization && !tc.serialization_plugin.empty()) req.plugin_jars.push_back(tc.serialization_plugin);

        req.all_sources = all_src;
        req.modified_sources = mod_kt;
        req.modified_sources.insert(req.modified_sources.end(), mod_java.begin(), mod_java.end());
        req.removed_sources = rem_kt;
        req.incremental = true;
        req.classpath_unchanged = cp_unchanged && !had_legacy_native_kt;
        req.clean_cache = opts.clean || had_legacy_native_kt;

        KotlinCompileResponse resp = compile_kotlin_k2(tc, req);
        ms_kt = t_kt.elapsed_ms();
        if (!resp.output.empty()) std::cerr << resp.output;
        if (!resp.ok) {
            std::cerr << "mcj build: Kotlin compilation failed (exit=" << resp.exit_code << ")\n";
            return 1;
        }
        any_compiled = true;
    }

    save_hash_manifest(manifest_path, cur_hashes);

    // 6. Emit Android classes.dex natively in C++!
    double ms_dex = 0.0;
    size_t class_count = 0;
    size_t dex_size = 0;
    fs::path dex_path = out_base / "classes.dex";
    fs::path dex_sig_path = out_base / "dex.sig";
    const std::string want_dex_sig = "mcj-dex-v6";
    std::string prev_dex_sig;
    bool dex_stale = !read_file_string(dex_sig_path.string(), prev_dex_sig) || prev_dex_sig != want_dex_sig;
    bool need_app_dex = opts.emit_dex && !(opts.variant == "release" && cfg.minify && !opts.apk_out.empty());
    // A prior --no-dex compile or an interrupted emission must not leave a
    // valid signature pointing at an older app DEX.
    if (any_compiled) fs::remove(dex_sig_path, ec);
    if (need_app_dex && (any_compiled || dex_stale || !fs::is_regular_file(dex_path, ec))) {
        Timer t_dex;
        std::vector<DexClassFile> cls_files;
        std::unordered_set<std::string> rel_seen;
        auto collect_classes = [&](const fs::path& root) {
            if (!fs::is_directory(root, ec)) return;
            for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
                if (entry.is_regular_file() && ends_with(entry.path().string(), ".class")) {
                    std::string rel = entry.path().lexically_relative(root).string();
                    if (rel_seen.insert(rel).second) cls_files.push_back({entry.path().string(), std::move(rel)});
                }
            }
        };
        collect_classes(classes_dir);
        collect_classes(java_classes_dir);
        class_count = cls_files.size();
        if (!opts.quiet) {
            std::cout << "==> Emitting classes.dex (" << class_count << " classes)..." << std::endl;
        }
        std::vector<uint8_t> dex_bytes;
        DexCacheStats dex_stats;
        if (!compile_class_files_to_dex_incremental(cls_files, (out_base / "dex-cache").string(),
                                                    dex_bytes, &dex_stats) ||
            !write_file_bytes(dex_path.string(), dex_bytes)) {
            std::cerr << "mcj build: failed to emit " << dex_path.string() << "\n";
            return 1;
        }
        if (!opts.quiet && dex_stats.reused) {
            std::cout << "[mcj/dex] reused " << dex_stats.reused << "/" << class_count << " class records"
                      << (dex_stats.reused_layout ? " and DEX layout" : "") << "\n";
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
                                        dex_path, dotenv, out_base, opts.apk_out, pkg_err, opts.quiet)) {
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
        std::cout << ", scan=" << ms_scan << "ms, java=" << ms_java << "ms, kt=" << ms_kt << "ms";
        if (need_app_dex) std::cout << ", dex=" << ms_dex << "ms";
        if (!opts.apk_out.empty()) std::cout << ", apk=" << ms_apk << "ms";
        std::cout << ")\n";
    }
    return 0;
}

} // namespace mcj
