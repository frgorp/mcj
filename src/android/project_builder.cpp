#include "android/project_builder.h"
#include "classpath/classpath.h"
#include "classpath/zip_reader.h"
#include "common/util.h"
#include "dex/class_to_dex.h"
#include "java/codegen.h"
#include "java/parser.h"
#include "java/sema.h"
#include "kotlin/daemon_client.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <regex>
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

// Minimal zero-dependency protobuf wire-format decoder for AGP's dependencies.pb (AppDependencies)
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

// Resolve a Maven coordinate from ~/.gradle/caches/modules-2/files-2.1 into JAR path(s).
// For .aar files, extracts classes.jar and libs/*.jar once into $MCJ_CACHE_DIR/aar-jars/.
void resolve_maven_to_jars(const MavenCoord& mc, std::vector<std::string>& out_jars) {
    fs::path base = fs::path(get_home_dir()) / ".gradle/caches/modules-2/files-2.1" /
                    mc.group / mc.artifact / mc.version;
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return;

    std::string jar_path;
    std::string aar_path;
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

struct GradleMeta {
    int compile_sdk = 35;
    std::string kotlin_version = "2.0.21";
    std::string jvm_target = "17";
    bool has_compose = false;
    bool has_serialization = false;
    std::string namespace_pkg;
};

GradleMeta parse_gradle_meta(const fs::path& project_dir) {
    GradleMeta m;
    std::string root_gradle;
    if (read_file_string((project_dir / "build.gradle.kts").string(), root_gradle) ||
        read_file_string((project_dir / "build.gradle").string(), root_gradle)) {
        std::smatch sm;
        std::regex kt_re("org\\.jetbrains\\.kotlin\\.android\"\\)\\s*version\\s*\"([0-9.]+)\"");
        if (std::regex_search(root_gradle, sm, kt_re)) m.kotlin_version = sm[1];
    }
    std::string app_gradle;
    if (read_file_string((project_dir / "app/build.gradle.kts").string(), app_gradle) ||
        read_file_string((project_dir / "app/build.gradle").string(), app_gradle)) {
        std::smatch sm;
        std::regex sdk_re("compileSdk\\s*=?\\s*([0-9]+)");
        if (std::regex_search(app_gradle, sm, sdk_re)) m.compile_sdk = std::atoi(sm[1].str().c_str());
        std::regex jvm_re("jvmTarget\\s*=\\s*\"([0-9.]+)\"");
        if (std::regex_search(app_gradle, sm, jvm_re)) m.jvm_target = sm[1];
        std::regex ns_re("namespace\\s*=\\s*\"([^\"]+)\"");
        if (std::regex_search(app_gradle, sm, ns_re)) m.namespace_pkg = sm[1];

        if (app_gradle.find("plugin.compose") != std::string::npos ||
            app_gradle.find("compose = true") != std::string::npos) {
            m.has_compose = true;
        }
        if (app_gradle.find("plugin.serialization") != std::string::npos) {
            m.has_serialization = true;
        }
    }
    return m;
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

} // namespace

int build_android_project(const AndroidBuildOptions& opts) {
    Timer total_t;
    std::error_code ec;
    fs::path proj = fs::canonical(opts.project_dir, ec);
    if (ec || !fs::is_directory(proj)) {
        std::cerr << "mcj build: invalid project directory: " << opts.project_dir << "\n";
        return 1;
    }

    GradleMeta meta = parse_gradle_meta(proj);
    std::string sdk_dir = detect_android_sdk();
    std::string android_jar = find_android_jar(sdk_dir, meta.compile_sdk);
    if (android_jar.empty()) {
        std::cerr << "mcj build: cannot locate android.jar (compileSdk=" << meta.compile_sdk << ")\n";
        return 1;
    }

    // 1. Resolve classpath from dependencies.pb (cached in <out_dir>/classpath.cache!)
    Timer t_cp;
    fs::path out_base = opts.out_dir.empty() ? (proj / "app/build/mcj" / opts.variant) : fs::path(opts.out_dir);
    fs::path classes_dir = out_base / "classes";
    fs::path java_classes_dir = out_base / "java-classes";
    if (opts.clean && fs::exists(out_base, ec)) {
        fs::remove_all(out_base, ec);
    }
    fs::create_directories(classes_dir, ec);
    fs::create_directories(java_classes_dir, ec);

    // Find dependencies.pb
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

    // Find R.jar
    std::string r_jar;
    fs::path r_base = proj / "app/build/intermediates/compile_and_runtime_not_namespaced_r_class_jar";
    if (fs::is_directory(r_base, ec)) {
        // Prefer matching variant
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

    // Load or compute resolved classpath jars
    std::vector<std::string> cp_jars;
    std::string cp_cache_file = (out_base / "classpath.txt").string();
    uint64_t dep_sig = dep_pb.empty() ? 0 : hash_file_fast(dep_pb);
    uint64_t prev_dep_sig = 0;
    bool cp_unchanged = false;

    {
        std::ifstream in(cp_cache_file);
        std::string first_line;
        if (std::getline(in, first_line) && starts_with(first_line, "#SIG=")) {
            prev_dep_sig = std::strtoull(first_line.c_str() + 5, nullptr, 16);
            if (prev_dep_sig == dep_sig && dep_sig != 0) {
                std::string line;
                while (std::getline(in, line)) {
                    if (!line.empty()) cp_jars.push_back(line);
                }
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
            parallel_for(coords.size(), [&](size_t i) {
                resolve_maven_to_jars(coords[i], per_coord[i]);
            });
            std::unordered_set<std::string> seen;
            for (const auto& j : cp_jars) seen.insert(j);
            for (auto& list : per_coord) {
                for (auto& j : list) {
                    if (seen.insert(j).second) cp_jars.push_back(std::move(j));
                }
            }
        }
        std::ofstream out(cp_cache_file);
        out << "#SIG=" << hex64(dep_sig) << "\n";
        for (const auto& j : cp_jars) out << j << "\n";
    }
    double ms_cp_resolve = t_cp.elapsed_ms();

    // 2. Discover all .kt and .java sources (main + generated BuildConfig)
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
    scan_dir(proj / "app/src/main/java");
    scan_dir(proj / "app/src/main/kotlin");
    scan_dir(proj / "app/build/generated/source/buildConfig" / opts.variant);
    std::sort(java_files.begin(), java_files.end());
    std::sort(kt_files.begin(), kt_files.end());

    // Hash all source files in parallel to compute exact incremental delta!
    std::vector<std::string> all_src = java_files;
    all_src.insert(all_src.end(), kt_files.begin(), kt_files.end());
    std::vector<uint64_t> hashes(all_src.size(), 0);
    parallel_for(all_src.size(), [&](size_t i) {
        hashes[i] = hash_file_fast(all_src[i]);
    });

    std::string manifest_path = (out_base / "hashes.tsv").string();
    auto prev_hashes = opts.clean ? std::unordered_map<std::string, uint64_t>{} : load_hash_manifest(manifest_path);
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
        if (cur_hashes.find(kv.first) == cur_hashes.end()) {
            if (ends_with(kv.first, ".kt")) rem_kt.push_back(kv.first);
        }
    }
    double ms_scan = t_scan.elapsed_ms();

    if (opts.check_only) {
        std::cout << "Project:      " << proj.string() << "\n"
                  << "Variant:      " << opts.variant << "\n"
                  << "compileSdk:   " << meta.compile_sdk << " (" << android_jar << ")\n"
                  << "Kotlin:       " << meta.kotlin_version << " (compose=" << (meta.has_compose ? "yes" : "no")
                  << ", serialization=" << (meta.has_serialization ? "yes" : "no") << ")\n"
                  << "Classpath:    " << cp_jars.size() << " JARs\n"
                  << "Sources:      " << kt_files.size() << " .kt, " << java_files.size() << " .java\n"
                  << "Dirty files:  " << mod_kt.size() << " .kt, " << mod_java.size() << " .java\n"
                  << "mcjd daemon:  " << (is_daemon_running() ? "running" : "stopped") << "\n";
        return 0;
    }

    // 3. Compile .java files NATIVELY in C++ with mcj!
    double ms_java = 0.0;
    bool any_compiled = false;
    if (!java_files.empty() && (!mod_java.empty() || prev_hashes.empty())) {
        Timer t_java;
        Diagnostics diag;
        Classpath cp;
        cp.add_entry(android_jar);
        if (!r_jar.empty()) cp.add_entry(r_jar);
        cp.add_jdk_stdlib();

        std::vector<std::unique_ptr<CompilationUnit>> units(java_files.size());
        parallel_for(java_files.size(), [&](size_t i) {
            std::string src;
            if (read_file_string(java_files[i], src)) {
                units[i] = parse_java(java_files[i], src, diag);
            }
        });
        if (diag.has_errors()) { diag.print_all(); return 1; }

        std::vector<std::unique_ptr<ClassDecl>> extra;
        std::vector<std::pair<std::string, ClassDecl*>> all_cls;
        if (!analyze_java(units, cp, extra, all_cls, diag)) { diag.print_all(); return 1; }

        for (const auto& pair : all_cls) {
            EmittedClass ec_out;
            emit_class_file(*pair.second, pair.first, cp, ec_out, diag);
            write_file_bytes((java_classes_dir / (ec_out.internal_name + ".class")).string(), ec_out.bytes);
            write_file_bytes((classes_dir / (ec_out.internal_name + ".class")).string(), ec_out.bytes);
        }
        ms_java = t_java.elapsed_ms();
        any_compiled = true;
    }

    // 4. Compile .kt files incrementally via hot mcjd K2 + Compose + Serialization daemon!
    double ms_kt = 0.0;
    bool need_kt = !kt_files.empty() && (!mod_kt.empty() || !rem_kt.empty() || !mod_java.empty() || prev_hashes.empty());
    if (need_kt) {
        Timer t_kt;
        KotlinToolchain tc = locate_kotlin_toolchain(meta.kotlin_version);
        if (!tc.valid()) {
            std::cerr << "mcj build: Kotlin " << meta.kotlin_version << " compiler jars not found in ~/.gradle/caches\n";
            return 1;
        }

        KotlinCompileRequest req;
        req.project_id = proj.string() + ":" + opts.variant;
        req.project_root = proj.string();
        req.build_dir = out_base.string();
        req.output_dir = classes_dir.string();
        req.kotlin_version = tc.version;
        req.jvm_target = meta.jvm_target;
        req.module_name = proj.filename().string() + "_" + opts.variant;
        req.classpath = cp_jars;
        req.classpath.push_back(java_classes_dir.string());

        if (meta.has_compose && !tc.compose_plugin.empty()) {
            req.plugin_jars.push_back(tc.compose_plugin);
        }
        if (meta.has_serialization && !tc.serialization_plugin.empty()) {
            req.plugin_jars.push_back(tc.serialization_plugin);
        }

        // Pass all .kt + .java (Kotlin needs .java paths for Java/Kotlin interop resolution!)
        req.all_sources = all_src;
        req.modified_sources = mod_kt;
        req.modified_sources.insert(req.modified_sources.end(), mod_java.begin(), mod_java.end());
        req.removed_sources = rem_kt;
        req.incremental = true;
        req.classpath_unchanged = cp_unchanged;
        req.clean_cache = opts.clean;

        KotlinCompileResponse resp = daemon_compile_kotlin(tc, req);
        ms_kt = t_kt.elapsed_ms();
        if (!resp.output.empty()) std::cerr << resp.output;
        if (!resp.ok) {
            std::cerr << "mcj build: Kotlin compilation failed (exit=" << resp.exit_code << ")\n";
            return 1;
        }
        any_compiled = true;
    }

    // Save updated file hash manifest
    save_hash_manifest(manifest_path, cur_hashes);

    // 5. Emit Android classes.dex natively in C++!
    double ms_dex = 0.0;
    size_t class_count = 0;
    size_t dex_size = 0;
    fs::path dex_path = out_base / "classes.dex";
    if (opts.emit_dex && (any_compiled || !fs::is_regular_file(dex_path, ec))) {
        Timer t_dex;
        std::vector<std::string> cls_files;
        std::unordered_set<std::string> rel_seen;
        auto collect_classes = [&](const fs::path& root) {
            if (!fs::is_directory(root, ec)) return;
            for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
                if (entry.is_regular_file() && ends_with(entry.path().string(), ".class")) {
                    std::string rel = fs::relative(entry.path(), root, ec).string();
                    if (rel_seen.insert(rel).second) {
                        cls_files.push_back(entry.path().string());
                    }
                }
            }
        };
        // Collect Kotlin classes first, then merge Java classes (e.g. BuildConfig) even if IC cleaned classes_dir
        collect_classes(classes_dir);
        collect_classes(java_classes_dir);
        class_count = cls_files.size();
        std::vector<std::vector<uint8_t>> bufs(cls_files.size());
        parallel_for(cls_files.size(), [&](size_t i) {
            read_file_bytes(cls_files[i], bufs[i]);
        });
        std::vector<uint8_t> dex_bytes;
        if (!compile_classes_to_dex(bufs, dex_bytes) || !write_file_bytes(dex_path.string(), dex_bytes)) {
            std::cerr << "mcj build: failed to emit " << dex_path.string() << "\n";
            return 1;
        }
        dex_size = dex_bytes.size();
        ms_dex = t_dex.elapsed_ms();
    }

    if (opts.stats || true) {
        std::cout << "[mcj build] " << proj.filename().string() << " (" << opts.variant << "): ";
        if (!any_compiled) {
            std::cout << "UP-TO-DATE in " << total_t.elapsed_ms() << " ms "
                      << "(cp=" << ms_cp_resolve << "ms, scan=" << ms_scan << "ms)\n";
        } else {
            std::cout << kt_files.size() << " .kt + " << java_files.size() << " .java";
            if (opts.emit_dex) std::cout << " -> " << class_count << " classes, " << dex_size << " B dex";
            else std::cout << " -> compiled (.class)";
            std::cout << " in " << total_t.elapsed_ms() << " ms "
                      << "(cp=" << ms_cp_resolve << "ms [" << cp_jars.size() << " jars], "
                      << "scan=" << ms_scan << "ms, java=" << ms_java << "ms, kt=" << ms_kt << "ms";
            if (opts.emit_dex) std::cout << ", dex=" << ms_dex << "ms";
            std::cout << ")\n";
        }
    }
    return 0;
}

} // namespace mcj
