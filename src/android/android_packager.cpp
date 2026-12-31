#include "android/android_packager.h"
#include "classpath/classpath.h"
#include "classpath/zip_reader.h"
#include "common/util.h"
#include "dex/class_to_dex.h"
#include "java/codegen.h"
#include "java/parser.h"
#include "java/sema.h"
#include "native/aot_types.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>
#include <unistd.h>
#include <zlib.h>

namespace fs = std::filesystem;

namespace mcj {

namespace {

int run_cmd_capture(const std::string& cmd, std::string& output) {
    output.clear();
    std::string full = cmd + " 2>&1";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return -1;
    char buf[1024];
    while (fgets(buf, sizeof(buf), p)) output += buf;
    return pclose(p);
}

std::string replace_all_str(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

bool has_xml_attr(const std::string& tag_text, const std::string& attr_name) {
    std::string needle = attr_name + "=";
    size_t pos = 0;
    while ((pos = tag_text.find(needle, pos)) != std::string::npos) {
        if (pos == 0 || std::isspace(static_cast<unsigned char>(tag_text[pos - 1]))) {
            size_t q = pos + needle.size();
            while (q < tag_text.size() && std::isspace(static_cast<unsigned char>(tag_text[q]))) ++q;
            if (q < tag_text.size() && (tag_text[q] == '"' || tag_text[q] == '\'')) {
                return true;
            }
        }
        pos += needle.size();
    }
    return false;
}

std::string extract_xml_attr(const std::string& tag_text, const std::string& attr_name) {
    std::string needle = attr_name + "=";
    size_t pos = 0;
    while ((pos = tag_text.find(needle, pos)) != std::string::npos) {
        if (pos > 0 && !std::isspace(static_cast<unsigned char>(tag_text[pos - 1]))) {
            pos += needle.size();
            continue;
        }
        size_t q = pos + needle.size();
        while (q < tag_text.size() && std::isspace(static_cast<unsigned char>(tag_text[q]))) ++q;
        if (q < tag_text.size() && (tag_text[q] == '"' || tag_text[q] == '\'')) {
            char qc = tag_text[q++];
            size_t end = tag_text.find(qc, q);
            if (end != std::string::npos) return tag_text.substr(q, end - q);
        }
        pos += needle.size();
    }
    return "";
}

std::string strip_tools_attrs(const std::string& xml) {
    std::string out;
    out.reserve(xml.size());
    size_t i = 0;
    while (i < xml.size()) {
        // Match tools:xxx="..." or xmlns:tools="..."
        if (xml.compare(i, 6, "tools:") == 0 && (i == 0 || std::isspace(static_cast<unsigned char>(xml[i - 1])))) {
            size_t eq = xml.find('=', i + 6);
            if (eq != std::string::npos) {
                size_t q = eq + 1;
                while (q < xml.size() && std::isspace(static_cast<unsigned char>(xml[q]))) ++q;
                if (q < xml.size() && (xml[q] == '"' || xml[q] == '\'')) {
                    char qc = xml[q++];
                    size_t end = xml.find(qc, q);
                    if (end != std::string::npos) {
                        i = end + 1;
                        continue;
                    }
                }
            }
        }
        out.push_back(xml[i++]);
    }
    return out;
}

std::string strip_xml_comments_pkg(const std::string& xml) {
    std::string out;
    out.reserve(xml.size());
    size_t i = 0;
    while (i < xml.size()) {
        auto pos = xml.find("<!--", i);
        if (pos == std::string::npos) { out.append(xml, i); break; }
        out.append(xml, i, pos - i);
        auto end = xml.find("-->", pos + 4);
        if (end == std::string::npos) break;
        i = end + 3;
    }
    return out;
}

struct XmlElement {
    std::string tag;
    std::string raw;       // full <tag ...>...</tag> or <tag ... />
    std::string open_tag;  // <tag ...>
    size_t start_pos = 0;
    size_t end_pos = 0;
};

// Extract direct child elements inside `body`
std::vector<XmlElement> parse_direct_xml_elements(const std::string& body) {
    std::vector<XmlElement> elems;
    size_t i = 0;
    while (i < body.size()) {
        size_t lt = body.find('<', i);
        if (lt == std::string::npos) break;
        if (lt + 1 >= body.size()) break;
        if (body[lt + 1] == '?' || body[lt + 1] == '!') {
            size_t gt = body.find('>', lt + 2);
            if (gt == std::string::npos) break;
            i = gt + 1;
            continue;
        }
        if (body[lt + 1] == '/') {
            size_t gt = body.find('>', lt + 2);
            if (gt == std::string::npos) break;
            i = gt + 1;
            continue;
        }
        // Read tag name
        size_t tstart = lt + 1;
        size_t tend = tstart;
        while (tend < body.size() && !std::isspace(static_cast<unsigned char>(body[tend])) &&
               body[tend] != '>' && body[tend] != '/') {
            ++tend;
        }
        std::string tag = body.substr(tstart, tend - tstart);

        // Find end of opening tag (respecting quotes)
        size_t p = tend;
        bool in_q = false;
        char qc = 0;
        while (p < body.size()) {
            if (in_q) {
                if (body[p] == qc) in_q = false;
            } else {
                if (body[p] == '"' || body[p] == '\'') { in_q = true; qc = body[p]; }
                else if (body[p] == '>') break;
            }
            ++p;
        }
        if (p >= body.size()) break;

        bool self_closing = (p > lt && body[p - 1] == '/');
        std::string open_tag = body.substr(lt, p - lt + 1);
        if (self_closing) {
            elems.push_back({tag, open_tag, open_tag, lt, p + 1});
            i = p + 1;
            continue;
        }

        // Find matching closing </tag> tracking nested <tag>
        int depth = 1;
        size_t cur = p + 1;
        while (cur < body.size() && depth > 0) {
            size_t nlt = body.find('<', cur);
            if (nlt == std::string::npos) { cur = body.size(); break; }
            if (nlt + 1 < body.size() && body[nlt + 1] == '/') {
                size_t ngt = body.find('>', nlt + 2);
                if (ngt == std::string::npos) { cur = body.size(); break; }
                std::string ctag = body.substr(nlt + 2, ngt - (nlt + 2));
                // trim ws
                while (!ctag.empty() && std::isspace(static_cast<unsigned char>(ctag.back()))) ctag.pop_back();
                if (ctag == tag) --depth;
                cur = ngt + 1;
            } else if (nlt + 1 < body.size() && body[nlt + 1] != '!' && body[nlt + 1] != '?') {
                size_t nt = nlt + 1;
                while (nt < body.size() && !std::isspace(static_cast<unsigned char>(body[nt])) &&
                       body[nt] != '>' && body[nt] != '/') ++nt;
                std::string ntag = body.substr(nlt + 1, nt - (nlt + 1));
                size_t np = nt;
                bool iq = false;
                char iqc = 0;
                while (np < body.size()) {
                    if (iq) { if (body[np] == iqc) iq = false; }
                    else {
                        if (body[np] == '"' || body[np] == '\'') { iq = true; iqc = body[np]; }
                        else if (body[np] == '>') break;
                    }
                    ++np;
                }
                if (np >= body.size()) { cur = body.size(); break; }
                bool nsc = (np > nlt && body[np - 1] == '/');
                if (!nsc && ntag == tag) ++depth;
                cur = np + 1;
            } else {
                size_t ngt = body.find('>', nlt + 1);
                cur = (ngt == std::string::npos) ? body.size() : (ngt + 1);
            }
        }
        elems.push_back({tag, body.substr(lt, cur - lt), open_tag, lt, cur});
        i = cur;
    }
    return elems;
}

std::string normalize_component_name(const std::string& raw_name, const std::string& pkg) {
    if (raw_name.empty()) return "";
    if (raw_name[0] == '.' && !pkg.empty()) return pkg + raw_name;
    if (raw_name.find('.') == std::string::npos && !pkg.empty()) return pkg + "." + raw_name;
    return raw_name;
}

void insert_attr_into_open_tag(std::string& open_tag, const std::string& attr_text) {
    if (open_tag.size() >= 2 && open_tag[open_tag.size() - 2] == '/' && open_tag.back() == '>') {
        open_tag.insert(open_tag.size() - 2, " " + attr_text);
    } else if (!open_tag.empty() && open_tag.back() == '>') {
        open_tag.insert(open_tag.size() - 1, " " + attr_text);
    }
}

void merge_xml_open_tag_attrs(
    std::string& existing_open,
    const std::string& incoming_open,
    const std::unordered_set<std::string>& skip_attrs) {
    size_t i = 0;
    // Skip "<tagname"
    while (i < incoming_open.size() && !std::isspace(static_cast<unsigned char>(incoming_open[i]))) ++i;
    while (i < incoming_open.size()) {
        while (i < incoming_open.size() && std::isspace(static_cast<unsigned char>(incoming_open[i]))) ++i;
        if (i >= incoming_open.size() || incoming_open[i] == '>' || incoming_open[i] == '/') break;
        size_t nstart = i;
        while (i < incoming_open.size() && !std::isspace(static_cast<unsigned char>(incoming_open[i])) &&
               incoming_open[i] != '=' && incoming_open[i] != '>' && incoming_open[i] != '/') ++i;
        std::string aname = incoming_open.substr(nstart, i - nstart);
        while (i < incoming_open.size() && std::isspace(static_cast<unsigned char>(incoming_open[i]))) ++i;
        if (i >= incoming_open.size() || incoming_open[i] != '=') continue;
        ++i;
        while (i < incoming_open.size() && std::isspace(static_cast<unsigned char>(incoming_open[i]))) ++i;
        if (i >= incoming_open.size() || (incoming_open[i] != '"' && incoming_open[i] != '\'')) continue;
        char qc = incoming_open[i++];
        size_t vstart = i;
        size_t vend = incoming_open.find(qc, vstart);
        if (vend == std::string::npos) break;
        std::string aval = incoming_open.substr(vstart, vend - vstart);
        i = vend + 1;
        if (aname.empty() || starts_with(aname, "tools:") || starts_with(aname, "xmlns:") || aname == "xmlns") continue;
        if (skip_attrs.count(aname)) continue;
        if (!has_xml_attr(existing_open, aname)) {
            insert_attr_into_open_tag(existing_open, aname + "=\"" + aval + "\"");
        }
    }
}

// Expand relative android:name=".Foo" or "Foo" inside an element's opening tag only
std::string expand_element_open_name(const std::string& raw, const std::string& pkg) {
    if (pkg.empty()) return raw;
    size_t gt = raw.find('>');
    if (gt == std::string::npos) return raw;
    std::string open = raw.substr(0, gt + 1);
    std::string name = extract_xml_attr(open, "android:name");
    std::string full = normalize_component_name(name, pkg);
    if (full.empty() || full == name) return raw;
    std::string updated = replace_all_str(open, "android:name=\"" + name + "\"",
                                          "android:name=\"" + full + "\"");
    if (updated == open) {
        updated = replace_all_str(open, "android:name='" + name + "'",
                                  "android:name=\"" + full + "\"");
    }
    return updated + raw.substr(gt + 1);
}

uint64_t hash_single_file(const std::string& path) {
    std::vector<uint8_t> b;
    if (!read_file_bytes(path, b)) return 0;
    return fnv1a_64(b.data(), b.size());
}

// Deterministic content hash of a JAR/ZIP archive ignoring entry timestamps, extra fields, and
// central-directory order (so freshly regenerated R.jar files match across `--clean` builds).
uint64_t hash_jar_contents(const std::string& path) {
    ZipArchive za;
    if (!za.open_file(path)) return hash_single_file(path);
    const auto& entries = za.entries();
    std::vector<size_t> idxs;
    idxs.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].is_directory()) idxs.push_back(i);
    }
    std::sort(idxs.begin(), idxs.end(), [&](size_t a, size_t b) {
        return entries[a].name < entries[b].name;
    });
    std::vector<uint64_t> eh(idxs.size(), 0);
    parallel_for(idxs.size(), [&](size_t i) {
        std::vector<uint8_t> d;
        if (za.extract_entry(entries[idxs[i]], d)) {
            eh[i] = fnv1a_64(d.data(), d.size());
        }
    });
    uint64_t acc = 14695981039346656037ULL;
    for (size_t i = 0; i < idxs.size(); ++i) {
        acc ^= fnv1a_64(entries[idxs[i]].name);
        acc *= 1099511628211ULL;
        acc ^= eh[i];
        acc *= 1099511628211ULL;
    }
    return acc;
}

bool is_classes_dex_name(const std::string& fn) {
    if (fn == "classes.dex") return true;
    if (!starts_with(fn, "classes") || !ends_with(fn, ".dex") || fn.size() <= 11) return false;
    for (size_t i = 7; i + 4 < fn.size(); ++i) {
        if (fn[i] < '0' || fn[i] > '9') return false;
    }
    return true;
}

int link_or_copy_dex_shards(const fs::path& src_dir, const fs::path& dst_dir) {
    std::error_code ec;
    fs::remove_all(dst_dir, ec);
    fs::create_directories(dst_dir, ec);
    int count = 0;
    for (const auto& e : fs::directory_iterator(src_dir, ec)) {
        if (!e.is_regular_file()) continue;
        std::string fn = e.path().filename().string();
        if (!is_classes_dex_name(fn)) continue;
        fs::path dst = dst_dir / fn;
        std::error_code lec;
        fs::create_hard_link(e.path(), dst, lec);
        if (lec) {
            std::error_code cec;
            fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing, cec);
            if (cec) return -1;
        }
        ++count;
    }
    return count;
}

uint64_t hash_dir_contents(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    std::vector<std::string> files;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (e.is_regular_file()) files.push_back(e.path().string());
    }
    std::sort(files.begin(), files.end());
    std::vector<uint64_t> fh(files.size(), 0);
    parallel_for(files.size(), [&](size_t i) {
        std::vector<uint8_t> b;
        if (read_file_bytes(files[i], b)) fh[i] = fnv1a_64(b.data(), b.size());
    });
    uint64_t acc = 14695981039346656037ULL;
    for (size_t i = 0; i < files.size(); ++i) {
        acc ^= fnv1a_64(files[i]);
        acc *= 1099511628211ULL;
        acc ^= fh[i];
        acc *= 1099511628211ULL;
    }
    return acc;
}

bool env_flag_enabled(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    std::string s(v);
    return s == "1" || s == "true" || s == "yes" || s == "on";
}

bool env_flag_disabled(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    std::string s(v);
    return s == "0" || s == "false" || s == "no" || s == "off";
}

std::string first_error_line(const std::string& log) {
    std::istringstream iss(log);
    std::string line;
    while (std::getline(iss, line)) {
        std::string t = trim(line);
        if (t.empty()) continue;
        if (t.find("Exception") != std::string::npos || t.find("Error") != std::string::npos ||
            t.find("error:") != std::string::npos || t.find("NoSuchMethodError") != std::string::npos) {
            return t;
        }
    }
    iss.clear();
    iss.seekg(0);
    while (std::getline(iss, line)) {
        std::string t = trim(line);
        if (!t.empty()) return t;
    }
    return "unknown error";
}

bool looks_like_aot_runtime_gap(const std::string& log) {
    static const char* kMarkers[] = {
        "NoSuchMethodError", "NoSuchFieldError", "NoClassDefFoundError",
        "ClassNotFoundException", "UnsatisfiedLinkError", "AbstractMethodError",
        "UnsupportedOperationException", "IncompatibleClassChangeError",
        "ExceptionInInitializerError", "Segmentation fault", "Aborted",
        "mcj_throw", "mcj aot:",
    };
    for (const char* m : kMarkers) {
        if (log.find(m) != std::string::npos) return true;
    }
    return false;
}

std::string file_stat_sig(const std::string& path) {
    std::error_code ec;
    auto sz = fs::file_size(path, ec);
    if (ec) return "0:0";
    auto mt = fs::last_write_time(path, ec);
    auto ticks = ec ? 0LL : static_cast<long long>(mt.time_since_epoch().count());
    return std::to_string(sz) + ":" + std::to_string(ticks);
}

bool mcj_supports_gc_flag(const std::string& self_exe) {
    static int cached = -1;
    if (cached >= 0) return cached == 1;
    if (self_exe.empty()) { cached = 0; return false; }
    std::string out;
    run_cmd_capture("\"" + self_exe + "\" --help", out);
    cached = (out.find("--gc") != std::string::npos) ? 1 : 0;
    return cached == 1;
}

std::string host_cpu_sig() {
    std::ifstream f("/proc/cpuinfo");
    if (!f) return "unknown";
    std::string line, sig;
    while (std::getline(f, line)) {
        if (line.empty() && !sig.empty()) break; // stop after processor 0
        if (line.rfind("model name", 0) == 0 || line.rfind("flags", 0) == 0 ||
            line.rfind("Features", 0) == 0 || line.rfind("CPU part", 0) == 0) {
            sig += line;
            sig.push_back('\n');
        }
    }
    return sig.empty() ? "unknown" : hex64(fnv1a_64(sig));
}

std::string aot_opts_cache_sig() {
    AotOptFlags flags{};
    const char* env_opts = std::getenv("MCJ_AOT_OPTS");
    if (env_opts && *env_opts) {
        bool list = false;
        std::string parse_err;
        if (!parse_aot_opt_spec(env_opts, /*host=*/true, flags, list, parse_err) || list) {
            return "opt_raw=" + std::string(env_opts);
        }
    }
    std::string sig = "opt=" + std::to_string(flags.mask());
    if (flags.native_cpu) sig += "|cpu=" + host_cpu_sig();
    return sig;
}

// Execute an Android SDK Java tool (`apksigner`, `d8`, `r8`) by dogfooding `mcj aot` (using its
// default optimization level, `-O3`) into a cached native ELF under
// `~/.cache/mcj/native-tools/<name>-<hash>` (or `MCJ_NATIVE_TOOLS_DIR`), keyed by JAR + main class
// + gc mode + resolved MCJ_AOT_OPTS (+ host CPU when native-cpu is enabled) + mcj binary.
// Auto-compiles on demand by default; falls back cleanly to `jvm_cmd` (recording a `.fail` marker
// so subsequent builds skip native with ~0 ms overhead) unless `MCJ_NO_JAVA_FALLBACK=1` is set.
// Set `MCJ_NATIVE_TOOLS=0` to force JVM directly, or `MCJ_NATIVE_TOOLS=1` to ignore a cached
// `.fail` marker and force native retry.
bool run_sdk_tool_aot_or_jvm(
    const std::string& tool_name,
    const std::string& jar_path,
    const std::string& main_class,
    const std::string& gc_mode,
    const std::string& tool_args,
    const std::string& jvm_cmd,
    int aot_timeout_sec,
    bool auto_compile,
    bool quiet,
    std::string& out_log,
    std::string& err_out) {
    std::error_code ec;
    bool disable_native = env_flag_disabled("MCJ_NATIVE_TOOLS");
    bool force_native_build = env_flag_enabled("MCJ_NATIVE_TOOLS");
    bool no_java_fallback = env_flag_enabled("MCJ_NO_JAVA_FALLBACK");

    if (!disable_native && fs::is_regular_file(jar_path, ec)) {
        std::string self_exe = get_self_exe_path();
        if (!self_exe.empty() && fs::is_regular_file(self_exe, ec)) {
            bool has_gc = mcj_supports_gc_flag(self_exe);
            std::ostringstream key_ss;
            key_ss << "v3|" << tool_name << "|" << jar_path << "|" << file_stat_sig(jar_path)
                   << "|" << main_class << "|" << (has_gc ? gc_mode : "default")
                   << "|" << aot_opts_cache_sig()
                   << "|" << file_stat_sig(self_exe);
            std::string key = hex64(fnv1a_64(key_ss.str()));

            fs::path tools_dir;
            bool custom_tools_dir = false;
            if (const char* env_dir = std::getenv("MCJ_NATIVE_TOOLS_DIR"); env_dir && *env_dir) {
                tools_dir = fs::path(env_dir);
                custom_tools_dir = true;
            } else {
                tools_dir = fs::path(get_cache_dir()) / "native-tools";
            }
            fs::create_directories(tools_dir, ec);

            fs::path local_named_bin = custom_tools_dir ? (tools_dir / tool_name) : fs::path();
            bool use_named_bin = custom_tools_dir && fs::is_regular_file(local_named_bin, ec);
            fs::path bin_path = use_named_bin ? local_named_bin : (tools_dir / (tool_name + "-" + key));
            std::string fail_key = use_named_bin
                                       ? hex64(fnv1a_64(key + "|" + file_stat_sig(local_named_bin.string())))
                                       : key;
            fs::path fail_path = tools_dir / (tool_name + "-" + fail_key + ".fail");

            std::string native_reason;
            if (!force_native_build && !no_java_fallback && fs::is_regular_file(fail_path, ec)) {
                read_file_string(fail_path.string(), native_reason);
                native_reason = trim(native_reason);
            } else {
                bool have_bin = fs::is_regular_file(bin_path, ec);
                if (!have_bin && (auto_compile || force_native_build || no_java_fallback)) {
                    if (!quiet) {
                        std::cout << "==> AOT-compiling SDK tool " << tool_name << " (cached in "
                                  << tools_dir.string() << ")..." << std::endl;
                    }
                    fs::path tmp_bin = tools_dir / (tool_name + "-" + key + ".tmp." + std::to_string(::getpid()));
                    std::ostringstream bcmd;
                    if (aot_timeout_sec > 0 && fs::is_regular_file("/usr/bin/timeout", ec)) {
                        bcmd << "timeout " << aot_timeout_sec << " ";
                    }
                    bcmd << "\"" << self_exe << "\" aot \"" << jar_path << "\""
                         << " --main \"" << main_class << "\"";
                    if (has_gc && !gc_mode.empty()) {
                        bcmd << " -j --gc=" << gc_mode;
                    }
                    bcmd << " -o \"" << tmp_bin.string() << "\"";
                    std::string blog;
                    int brc = run_cmd_capture(bcmd.str(), blog);
                    if (brc == 0 && fs::is_regular_file(tmp_bin, ec)) {
                        fs::rename(tmp_bin, bin_path, ec);
                        fs::remove(fail_path, ec);
                        have_bin = true;
                    } else {
                        fs::remove(tmp_bin, ec);
                        native_reason = (brc == (124 << 8))
                                            ? ("AOT compile timed out after " + std::to_string(aot_timeout_sec) + "s")
                                            : ("AOT compile failed: " + first_error_line(blog));
                        write_file_bytes(fail_path.string(),
                                         reinterpret_cast<const uint8_t*>(native_reason.data()),
                                         native_reason.size());
                        if (!quiet) {
                            std::cout << "    [mcj] native " << tool_name << " unavailable (" << native_reason << ")";
                            if (!no_java_fallback) std::cout << "; falling back to JVM";
                            std::cout << std::endl;
                        }
                    }
                } else if (!have_bin) {
                    native_reason = "not precompiled (set MCJ_NATIVE_TOOLS=1 to AOT-compile " + tool_name + ")";
                }

                if (have_bin) {
                    // Q6: native R8 benefits from a 4G demand-paged STW GC arena at memories scale
                    // (14% faster wall, -25% user CPU, 0.89s pause); d8 and apksigner stay at 100M.
                    std::string native_prefix;
                    if (gc_mode == "stw" && tool_name == "r8") {
                        native_prefix = "--mcj-gc-arena=4G ";
                    }
                    int nrc = run_cmd_capture("\"" + bin_path.string() + "\" " + native_prefix + tool_args, out_log);
                    if (nrc == 0) {
                        return true;
                    }
                    native_reason = first_error_line(out_log);
                    if (looks_like_aot_runtime_gap(out_log)) {
                        std::string msg = "AOT runtime gap: " + native_reason;
                        write_file_bytes(fail_path.string(),
                                         reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
                    }
                    if (!quiet) {
                        std::cout << "    [mcj] native " << tool_name << " failed (" << native_reason << ")";
                        if (!no_java_fallback) std::cout << "; falling back to JVM";
                        std::cout << std::endl;
                    }
                }
            }

            if (no_java_fallback) {
                err_out = "Native AOT " + tool_name + " failed and MCJ_NO_JAVA_FALLBACK=1 (" +
                          (native_reason.empty() ? "unknown error" : native_reason) + ")";
                if (!out_log.empty()) err_out += ":\n" + out_log;
                return false;
            }
        }
    }

    if (no_java_fallback) {
        err_out = "Java fallback disabled (MCJ_NO_JAVA_FALLBACK=1) and native " + tool_name + " could not be built";
        return false;
    }

    int jrc = run_cmd_capture(jvm_cmd, out_log);
    if (jrc != 0) {
        err_out = tool_name + " failed:\n" + out_log;
        return false;
    }
    return true;
}

std::string find_debug_keystore_path() {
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

bool glob_match_path(const std::string& pat, size_t pi, const std::string& str, size_t si) {
    while (pi < pat.size()) {
        if (pi + 1 < pat.size() && pat[pi] == '*' && pat[pi + 1] == '*') {
            size_t next_p = pi + 2;
            if (next_p < pat.size() && pat[next_p] == '/') ++next_p;
            for (size_t k = si; k <= str.size(); ++k) {
                if (glob_match_path(pat, next_p, str, k)) return true;
            }
            return false;
        }
        if (pat[pi] == '*') {
            for (size_t k = si; k <= str.size(); ++k) {
                if (k > si && str[k - 1] == '/') break;
                if (glob_match_path(pat, pi + 1, str, k)) return true;
            }
            return false;
        }
        if (si < str.size() && (pat[pi] == '?' ? str[si] != '/' : pat[pi] == str[si])) {
            ++pi; ++si;
        } else {
            return false;
        }
    }
    return si == str.size();
}

bool matches_packaging_pattern(const std::string& entry_name, const std::string& raw_pat) {
    std::string norm = raw_pat;
    if (!norm.empty() && norm[0] == '/') norm = norm.substr(1);
    if (norm.empty()) return false;
    bool has_glob = (norm.find('*') != std::string::npos || norm.find('?') != std::string::npos);
    bool has_slash = (norm.find('/') != std::string::npos);
    if (!has_glob) {
        if (entry_name == norm) return true;
        if (norm.back() == '/' && starts_with(entry_name, norm)) return true;
        if (!has_slash) {
            auto pos = entry_name.rfind('/');
            if (pos != std::string::npos && entry_name.compare(pos + 1, std::string::npos, norm) == 0) return true;
        }
        return starts_with(entry_name, norm + "/");
    }
    if (glob_match_path(norm, 0, entry_name, 0)) return true;
    if (!has_slash) {
        auto pos = entry_name.rfind('/');
        if (pos != std::string::npos) {
            std::string base = entry_name.substr(pos + 1);
            if (glob_match_path(norm, 0, base, 0)) return true;
        }
    }
    return false;
}

bool is_packaging_excluded(
    const std::string& entry_name,
    const std::vector<std::string>& excludes,
    const std::vector<std::string>& release_excludes,
    bool is_release) {
    if (ends_with(entry_name, ".class") || ends_with(entry_name, "/")) return true;
    if (starts_with(entry_name, "META-INF/")) {
        if (entry_name == "META-INF/MANIFEST.MF") return true;
        if (ends_with(entry_name, ".SF") || ends_with(entry_name, ".RSA") ||
            ends_with(entry_name, ".DSA") || ends_with(entry_name, ".EC")) {
            return true;
        }
        if (ends_with(entry_name, "LICENSE") || ends_with(entry_name, "LICENSE.txt") ||
            ends_with(entry_name, "NOTICE") || ends_with(entry_name, "NOTICE.txt") ||
            starts_with(entry_name, "META-INF/maven/") || starts_with(entry_name, "META-INF/proguard/") ||
            starts_with(entry_name, "META-INF/com.android.tools/")) {
            return true;
        }
    }
    for (const auto& ex : excludes) {
        if (matches_packaging_pattern(entry_name, ex)) return true;
    }
    if (is_release) {
        // Strictly preserve ServiceLoader descriptors and OkHttp's public suffix list.
        if (starts_with(entry_name, "META-INF/services/") ||
            entry_name == "okhttp3/internal/publicsuffix/publicsuffixes.gz") {
            return false;
        }
        for (const auto& rx : release_excludes) {
            if (matches_packaging_pattern(entry_name, rx)) return true;
        }
    }
    return false;
}

bool copy_dir_files_only(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    bool copied_any = false;
    for (const auto& e : fs::recursive_directory_iterator(src, ec)) {
        if (!e.is_regular_file()) continue;
        fs::path rel = fs::relative(e.path(), src, ec);
        if (ec || rel.empty()) continue;
        fs::path out = dst / rel;
        fs::create_directories(out.parent_path(), ec);
        fs::copy_file(e.path(), out, fs::copy_options::overwrite_existing, ec);
        if (!ec) copied_any = true;
    }
    return copied_any;
}

bool copy_jni_libs_filtered(const fs::path& src_jni, const fs::path& dst_lib, const std::set<std::string>& abi_allow) {
    std::error_code ec;
    bool copied_any = false;
    for (const auto& e : fs::recursive_directory_iterator(src_jni, ec)) {
        if (!e.is_regular_file() || !ends_with(e.path().string(), ".so")) continue;
        fs::path rel = fs::relative(e.path(), src_jni, ec);
        if (ec || rel.empty()) continue;
        if (!abi_allow.empty()) {
            if (!rel.has_parent_path()) continue;
            std::string abi = rel.begin()->string();
            if (abi_allow.find(abi) == abi_allow.end()) continue;
        }
        fs::path dst = dst_lib / rel;
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing, ec);
        if (!ec) copied_any = true;
    }
    return copied_any;
}

struct RTxtTable {
    std::map<std::string, std::map<std::string, std::string>> scalars; // type -> (name -> value)
    std::map<std::string, std::map<std::string, std::string>> arrays;  // type -> (name -> "{ ... }")
    bool empty() const { return scalars.empty() && arrays.empty(); }
};

void parse_r_txt(const std::string& content, RTxtTable& out) {
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        std::string t = trim(line);
        if (t.empty()) continue;
        std::istringstream ls(t);
        std::string kind, rtype, name;
        if (!(ls >> kind >> rtype >> name)) continue;
        std::string rest;
        std::getline(ls, rest);
        rest = trim(rest);
        if (kind == "int") {
            out.scalars[rtype][name] = rest;
        } else if (kind == "int[]") {
            out.arrays[rtype][name] = rest;
        }
    }
}

bool write_scoped_r_java(const fs::path& r_java_dir, const std::string& pkg, const RTxtTable& tbl) {
    if (tbl.empty()) return false;
    std::set<std::string> types;
    for (const auto& kv : tbl.scalars) if (!kv.second.empty()) types.insert(kv.first);
    for (const auto& kv : tbl.arrays) if (!kv.second.empty()) types.insert(kv.first);
    if (types.empty()) return false;

    std::string pkg_rel = pkg;
    std::replace(pkg_rel.begin(), pkg_rel.end(), '.', '/');
    fs::path out_path = r_java_dir / pkg_rel / "R.java";

    std::ostringstream os;
    os << "package " << pkg << ";\n\n";
    os << "public final class R {\n";
    for (const auto& rt : types) {
        os << "  public static final class " << rt << " {\n";
        auto ait = tbl.arrays.find(rt);
        if (ait != tbl.arrays.end()) {
            for (const auto& kv : ait->second) {
                std::string val = kv.second.empty() ? "{}" : kv.second;
                os << "    public static final int[] " << kv.first << " = " << val << ";\n";
            }
        }
        auto sit = tbl.scalars.find(rt);
        if (sit != tbl.scalars.end()) {
            for (const auto& kv : sit->second) {
                os << "    public static final int " << kv.first << " = " << kv.second << ";\n";
            }
        }
        os << "  }\n";
    }
    os << "}\n";
    std::string body = os.str();
    return write_file_bytes(out_path.string(), reinterpret_cast<const uint8_t*>(body.data()), body.size());
}

bool jar_has_entry(const std::string& jar_path, const std::string& entry_name) {
    static std::unordered_map<std::string, bool> cache;
    std::string key = jar_path + "|" + entry_name;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    ZipArchive za;
    bool found = false;
    if (za.open_file(jar_path)) {
        for (const auto& e : za.entries()) {
            if (e.name == entry_name) { found = true; break; }
        }
    }
    cache[key] = found;
    return found;
}

} // namespace

void unpack_artifacts_for_android(
    const std::vector<ResolvedArtifact>& artifacts,
    std::vector<UnpackedAar>& out_aars,
    std::vector<std::string>& out_all_jars) {
    out_aars.clear();
    out_all_jars.clear();

    std::vector<UnpackedAar> per_art_aar(artifacts.size());
    std::vector<uint8_t> is_aar(artifacts.size(), 0);
    std::vector<std::vector<std::string>> per_art_jars(artifacts.size());

    parallel_for(artifacts.size(), [&](size_t i) {
        const auto& art = artifacts[i];
        std::error_code ec;
        if (art.ext != "aar" && !ends_with(art.file_path, ".aar")) {
            if (fs::is_regular_file(art.file_path, ec)) {
                per_art_jars[i].push_back(art.file_path);
            }
            return;
        }

        is_aar[i] = 1;
        std::string key = hex64(fnv1a_64(art.file_path));
        std::string unpack_dir = get_cache_dir() + "/aar-unpacked/" + art.artifact + "-" + art.version + "-" + key;
        fs::path marker = fs::path(unpack_dir) / ".done_v2";

        if (!fs::is_regular_file(marker, ec)) {
            fs::create_directories(unpack_dir, ec);
            ZipArchive aar;
            if (aar.open_file(art.file_path)) {
                int jidx = 0;
                for (const auto& e : aar.entries()) {
                    if (e.name.empty() || e.name.back() == '/') continue;
                    std::vector<uint8_t> data;
                    if (e.name == "classes.jar" || e.name == "api.jar" ||
                        (starts_with(e.name, "libs/") && ends_with(e.name, ".jar"))) {
                        if (aar.extract_entry(e, data) && !data.empty()) {
                            std::string out_p = unpack_dir + "/jars/" + std::to_string(jidx++) + "_" +
                                                fs::path(e.name).filename().string();
                            write_file_bytes(out_p, data);
                        }
                    } else if (e.name == "AndroidManifest.xml" || e.name == "proguard.txt" || e.name == "R.txt") {
                        if (aar.extract_entry(e, data)) {
                            write_file_bytes(unpack_dir + "/" + e.name, data);
                        }
                    } else if (starts_with(e.name, "res/") || starts_with(e.name, "assets/") ||
                               starts_with(e.name, "jni/")) {
                        if (aar.extract_entry(e, data)) {
                            write_file_bytes(unpack_dir + "/" + e.name, data);
                        }
                    }
                }
            }
            write_file_bytes(marker.string(), reinterpret_cast<const uint8_t*>("1"), 1);
        }

        UnpackedAar ua;
        ua.group = art.group;
        ua.artifact = art.artifact;
        ua.version = art.version;
        ua.dir = unpack_dir;

        fs::path jars_d = fs::path(unpack_dir) / "jars";
        if (fs::is_directory(jars_d, ec)) {
            std::vector<std::string> jlist;
            for (const auto& f : fs::directory_iterator(jars_d, ec)) {
                if (f.is_regular_file() && ends_with(f.path().string(), ".jar")) {
                    jlist.push_back(f.path().string());
                }
            }
            std::sort(jlist.begin(), jlist.end());
            // Prefer classes.jar over api.jar if both exist
            bool has_classes = false;
            for (const auto& jp : jlist) {
                if (ends_with(jp, "_classes.jar")) has_classes = true;
            }
            for (const auto& jp : jlist) {
                if (has_classes && ends_with(jp, "_api.jar")) continue;
                ua.jars.push_back(jp);
                per_art_jars[i].push_back(jp);
            }
        }

        fs::path mf = fs::path(unpack_dir) / "AndroidManifest.xml";
        if (fs::is_regular_file(mf, ec)) {
            ua.manifest_path = mf.string();
            std::string mtxt;
            if (read_file_string(ua.manifest_path, mtxt)) {
                auto pos = mtxt.find("<manifest");
                if (pos != std::string::npos) {
                    auto gt = mtxt.find('>', pos);
                    if (gt != std::string::npos) {
                        ua.manifest_package = extract_xml_attr(mtxt.substr(pos, gt - pos + 1), "package");
                    }
                }
            }
        }
        if (fs::is_directory(fs::path(unpack_dir) / "res", ec)) {
            ua.res_dir = (fs::path(unpack_dir) / "res").string();
        }
        if (fs::is_directory(fs::path(unpack_dir) / "assets", ec)) {
            ua.assets_dir = (fs::path(unpack_dir) / "assets").string();
        }
        if (fs::is_directory(fs::path(unpack_dir) / "jni", ec)) {
            ua.jni_dir = (fs::path(unpack_dir) / "jni").string();
        }
        fs::path pg = fs::path(unpack_dir) / "proguard.txt";
        if (fs::is_regular_file(pg, ec) && fs::file_size(pg, ec) > 0) {
            ua.proguard_file = pg.string();
        }

        per_art_aar[i] = std::move(ua);
    });

    std::unordered_set<std::string> seen_jars;
    for (size_t i = 0; i < artifacts.size(); ++i) {
        if (is_aar[i]) out_aars.push_back(std::move(per_art_aar[i]));
        for (auto& j : per_art_jars[i]) {
            if (seen_jars.insert(j).second) out_all_jars.push_back(std::move(j));
        }
    }
}

bool merge_android_manifests(
    const fs::path& project_dir,
    const McjProjectConfig& cfg,
    const VersionStamp& ver,
    const std::string& variant,
    const std::vector<UnpackedAar>& aars,
    const fs::path& out_manifest_path,
    std::string& err_out) {
    fs::path app_mf_path = project_dir / cfg.manifest_path;
    std::string raw_app;
    if (!read_file_string(app_mf_path.string(), raw_app)) {
        err_out = "Cannot read AndroidManifest.xml at " + app_mf_path.string();
        return false;
    }

    std::string app_id = cfg.application_id.empty() ? cfg.namespace_pkg : cfg.application_id;
    std::string ns_pkg = cfg.namespace_pkg.empty() ? app_id : cfg.namespace_pkg;

    std::string app_xml = strip_xml_comments_pkg(raw_app);
    app_xml = replace_all_str(app_xml, "${applicationId}", app_id);

    // Split app manifest into <manifest ...> header + inner body
    auto m_pos = app_xml.find("<manifest");
    if (m_pos == std::string::npos) {
        err_out = "Malformed AndroidManifest.xml (missing <manifest>)";
        return false;
    }
    auto m_gt = app_xml.find('>', m_pos);
    auto m_end = app_xml.rfind("</manifest>");
    if (m_gt == std::string::npos || m_end == std::string::npos || m_end <= m_gt) {
        err_out = "Malformed AndroidManifest.xml (unclosed <manifest>)";
        return false;
    }
    std::string manifest_open = app_xml.substr(m_pos, m_gt - m_pos + 1);
    std::string manifest_body = app_xml.substr(m_gt + 1, m_end - (m_gt + 1));

    // Ensure package, versionCode, versionName on <manifest>
    if (extract_xml_attr(manifest_open, "package").empty()) {
        manifest_open.insert(manifest_open.size() - 1, "\n    package=\"" + ns_pkg + "\"");
    }
    if (extract_xml_attr(manifest_open, "android:versionCode").empty()) {
        manifest_open.insert(manifest_open.size() - 1, "\n    android:versionCode=\"" + std::to_string(ver.version_code) + "\"");
    }
    if (extract_xml_attr(manifest_open, "android:versionName").empty()) {
        manifest_open.insert(manifest_open.size() - 1, "\n    android:versionName=\"" + ver.version_name + "\"");
    }

    auto top_elems = parse_direct_xml_elements(manifest_body);

    std::unordered_set<std::string> removed_keys;   // "tag|full_name"
    std::unordered_set<std::string> seen_top_keys;  // "tag|name"
    std::unordered_map<std::string, size_t> app_key_index; // "tag|full_name" -> index in merged_app_children
    std::vector<std::string> merged_top;
    std::string app_open = "<application>";
    std::vector<std::string> merged_app_children;
    bool has_uses_sdk = false;

    for (const auto& el : top_elems) {
        if (el.tag == "uses-sdk") has_uses_sdk = true;
        if (el.tag == "application") {
            app_open = expand_element_open_name(el.open_tag, ns_pkg);
            auto gt = el.raw.find('>');
            auto close = el.raw.rfind("</application>");
            if (gt != std::string::npos && close != std::string::npos && close > gt) {
                auto children = parse_direct_xml_elements(el.raw.substr(gt + 1, close - (gt + 1)));
                for (const auto& ch : children) {
                    std::string node_op = extract_xml_attr(ch.open_tag, "tools:node");
                    std::string cname = normalize_component_name(extract_xml_attr(ch.open_tag, "android:name"), ns_pkg);
                    std::string key = ch.tag + "|" + cname;
                    if (node_op == "remove") {
                        removed_keys.insert(key);
                        continue;
                    }
                    if (!cname.empty()) app_key_index[key] = merged_app_children.size();
                    std::string expanded = (ch.tag == "activity" || ch.tag == "activity-alias" ||
                                            ch.tag == "service" || ch.tag == "receiver" || ch.tag == "provider")
                                               ? expand_element_open_name(ch.raw, ns_pkg)
                                               : ch.raw;
                    merged_app_children.push_back(strip_tools_attrs(expanded));
                }
            }
            continue;
        }
        std::string node_op = extract_xml_attr(el.open_tag, "tools:node");
        std::string ename = extract_xml_attr(el.open_tag, "android:name");
        std::string key = el.tag + "|" + ename;
        if (node_op == "remove") {
            removed_keys.insert(key);
            continue;
        }
        if (!ename.empty()) seen_top_keys.insert(key);
        merged_top.push_back(strip_tools_attrs(el.raw));
    }

    // Add android:debuggable="true" for debug builds if not specified
    if (variant != "release" && extract_xml_attr(app_open, "android:debuggable").empty()) {
        insert_attr_into_open_tag(app_open, "android:debuggable=\"true\"");
    }
    // We store native .so libraries uncompressed and page-aligned; match AGP's extractNativeLibs="false"
    if (cfg.min_sdk >= 23 && extract_xml_attr(app_open, "android:extractNativeLibs").empty()) {
        insert_attr_into_open_tag(app_open, "android:extractNativeLibs=\"false\"");
    }
    app_open = strip_tools_attrs(app_open);

    // Helper: merge missing opening-tag attributes (e.g. android:directBootAware) and <meta-data> children
    // from an AAR component into an existing merged component (critical for Firebase
    // ComponentDiscoveryService, ML Kit, and AndroidX InitializationProvider!).
    const std::unordered_set<std::string> comp_skip_attrs = {"android:name"};
    const std::unordered_set<std::string> app_skip_attrs = {
        "android:name", "android:label", "android:icon", "android:roundIcon",
        "android:theme", "android:debuggable", "android:allowBackup", "android:supportsRtl",
    };
    auto merge_component_metadata = [&](std::string& existing_raw, const std::string& tag, const std::string& incoming_raw) {
        auto ex_gt = existing_raw.find('>');
        auto in_gt = incoming_raw.find('>');
        if (ex_gt != std::string::npos && in_gt != std::string::npos) {
            std::string ex_open = existing_raw.substr(0, ex_gt + 1);
            std::string in_open = incoming_raw.substr(0, in_gt + 1);
            std::string orig = ex_open;
            merge_xml_open_tag_attrs(ex_open, in_open, comp_skip_attrs);
            if (ex_open != orig) {
                existing_raw.replace(0, ex_gt + 1, ex_open);
            }
        }
        std::string close_tag = "</" + tag + ">";
        auto in_end = incoming_raw.rfind(close_tag);
        if (in_gt == std::string::npos || in_end == std::string::npos || in_end <= in_gt) return;

        auto in_kids = parse_direct_xml_elements(incoming_raw.substr(in_gt + 1, in_end - (in_gt + 1)));
        std::vector<std::string> meta_to_add;
        for (const auto& k : in_kids) {
            if (k.tag != "meta-data") continue;
            std::string mname = extract_xml_attr(k.open_tag, "android:name");
            if (mname.empty()) continue;
            if (existing_raw.find("android:name=\"" + mname + "\"") == std::string::npos) {
                meta_to_add.push_back(strip_tools_attrs(k.raw));
            }
        }
        if (meta_to_add.empty()) return;

        auto ex_end = existing_raw.rfind(close_tag);
        if (ex_end == std::string::npos) {
            // Convert self-closing <tag ... /> to <tag ...>...</tag>
            auto sc = existing_raw.rfind("/>");
            if (sc == std::string::npos) return;
            existing_raw.replace(sc, 2, ">\n        " + close_tag);
            ex_end = existing_raw.rfind(close_tag);
        }
        std::string ins;
        for (const auto& m : meta_to_add) ins += "\n            " + m;
        ins += "\n        ";
        existing_raw.insert(ex_end, ins);
    };

    // Merge AAR manifests
    for (const auto& aar : aars) {
        if (aar.manifest_path.empty()) continue;
        std::string aar_raw;
        if (!read_file_string(aar.manifest_path, aar_raw)) continue;
        std::string axml = strip_xml_comments_pkg(aar_raw);
        axml = replace_all_str(axml, "${applicationId}", app_id);

        auto am = axml.find("<manifest");
        if (am == std::string::npos) continue;
        auto agt = axml.find('>', am);
        auto aend = axml.rfind("</manifest>");
        if (agt == std::string::npos || aend == std::string::npos || aend <= agt) continue;
        std::string aar_pkg = aar.manifest_package;

        auto a_top = parse_direct_xml_elements(axml.substr(agt + 1, aend - (agt + 1)));
        for (const auto& el : a_top) {
            if (el.tag == "uses-sdk") continue;
            if (el.tag == "application") {
                // Merge attributes even on self-closing <application ... /> (e.g. androidx.core's android:appComponentFactory!)
                merge_xml_open_tag_attrs(app_open, el.open_tag, app_skip_attrs);
                auto gt = el.raw.find('>');
                auto close = el.raw.rfind("</application>");
                if (gt == std::string::npos || close == std::string::npos || close <= gt) continue;
                auto children = parse_direct_xml_elements(el.raw.substr(gt + 1, close - (gt + 1)));
                for (const auto& ch : children) {
                    std::string node_op = extract_xml_attr(ch.open_tag, "tools:node");
                    if (node_op == "remove") continue;
                    std::string raw_name = extract_xml_attr(ch.open_tag, "android:name");
                    std::string full_name = normalize_component_name(raw_name, aar_pkg);
                    std::string key = ch.tag + "|" + full_name;
                    if (!full_name.empty()) {
                        if (removed_keys.count(key)) continue;
                        auto it = app_key_index.find(key);
                        if (it != app_key_index.end()) {
                            merge_component_metadata(merged_app_children[it->second], ch.tag, ch.raw);
                            continue;
                        }
                        app_key_index[key] = merged_app_children.size();
                    }
                    std::string expanded = (ch.tag == "activity" || ch.tag == "activity-alias" ||
                                            ch.tag == "service" || ch.tag == "receiver" || ch.tag == "provider")
                                               ? expand_element_open_name(ch.raw, aar_pkg)
                                               : ch.raw;
                    merged_app_children.push_back(strip_tools_attrs(expanded));
                }
                continue;
            }
            if (el.tag == "uses-permission" || el.tag == "uses-permission-sdk-23" ||
                el.tag == "uses-feature" || el.tag == "permission" || el.tag == "queries") {
                std::string ename = extract_xml_attr(el.open_tag, "android:name");
                std::string key = el.tag + "|" + ename;
                if (!ename.empty()) {
                    if (removed_keys.count(key) || seen_top_keys.count(key)) continue;
                    seen_top_keys.insert(key);
                }
                merged_top.push_back(strip_tools_attrs(el.raw));
            }
        }
    }

    std::ostringstream out;
    out << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    out << strip_tools_attrs(manifest_open) << "\n";
    if (!has_uses_sdk) {
        out << "    <uses-sdk android:minSdkVersion=\"" << cfg.min_sdk
            << "\" android:targetSdkVersion=\"" << cfg.target_sdk << "\" />\n";
    }
    for (const auto& t : merged_top) out << "    " << t << "\n";
    out << "    " << app_open << "\n";
    for (const auto& ch : merged_app_children) out << "        " << ch << "\n";
    out << "    </application>\n";
    out << "</manifest>\n";

    std::string final_xml = out.str();
    std::string prev;
    if (read_file_string(out_manifest_path.string(), prev) && prev == final_xml) {
        return true;
    }
    if (!write_file_bytes(out_manifest_path.string(), reinterpret_cast<const uint8_t*>(final_xml.data()), final_xml.size())) {
        err_out = "Failed to write merged AndroidManifest.xml: " + out_manifest_path.string();
        return false;
    }
    return true;
}

ResourceBuildResult build_android_resources(
    const fs::path& project_dir,
    const McjProjectConfig& cfg,
    const VersionStamp& ver,
    const std::string& variant,
    const std::string& sdk_dir,
    const std::string& android_jar,
    const std::vector<UnpackedAar>& aars,
    const fs::path& out_base,
    bool quiet) {
    ResourceBuildResult res;
    std::error_code ec;

    std::string bt_dir = find_build_tools_dir(sdk_dir);
    if (bt_dir.empty() || !fs::is_regular_file(bt_dir + "/aapt2", ec)) {
        res.err = "aapt2 not found in Android SDK build-tools under " + sdk_dir;
        return res;
    }
    std::string aapt2 = bt_dir + "/aapt2";

    fs::path res_work = out_base / "res-build";
    fs::create_directories(res_work, ec);

    // 1. Merge AndroidManifest.xml
    fs::path merged_mf = res_work / "AndroidManifest.xml";
    if (!merge_android_manifests(project_dir, cfg, ver, variant, aars, merged_mf, res.err)) {
        return res;
    }
    res.merged_manifest_path = merged_mf.string();

    // 2. Compile AAR resources once globally in parallel (~/.cache/mcj/aar-flat/)
    fs::path aar_flat_dir = fs::path(get_cache_dir()) / "aar-flat";
    fs::create_directories(aar_flat_dir, ec);

    size_t uncached_aar_res = 0;
    for (const auto& aar : aars) {
        if (aar.res_dir.empty()) continue;
        std::string key = aar.artifact + "-" + aar.version + "-" + hex64(fnv1a_64(aar.res_dir));
        if (!fs::is_regular_file(aar_flat_dir / (key + ".zip"), ec)) ++uncached_aar_res;
    }
    if (!quiet && uncached_aar_res > 0) {
        std::cout << "==> Compiling " << uncached_aar_res << " AAR resource bundle(s) via aapt2..." << std::endl;
    }

    std::vector<std::string> aar_flat_zips(aars.size());
    std::vector<std::string> aar_compile_errs(aars.size());
    parallel_for(aars.size(), [&](size_t i) {
        if (aars[i].res_dir.empty()) return;
        std::string key = aars[i].artifact + "-" + aars[i].version + "-" + hex64(fnv1a_64(aars[i].res_dir));
        fs::path flat_zip = aar_flat_dir / (key + ".zip");
        std::error_code lec;
        if (!fs::is_regular_file(flat_zip, lec)) {
            std::string out_log;
            std::string cmd = "\"" + aapt2 + "\" compile --dir \"" + aars[i].res_dir + "\" -o \"" + flat_zip.string() + "\"";
            int rc = run_cmd_capture(cmd, out_log);
            if (rc != 0) {
                aar_compile_errs[i] = "aapt2 compile failed for " + aars[i].artifact + ":\n" + out_log;
                return;
            }
        }
        if (fs::is_regular_file(flat_zip, lec)) {
            aar_flat_zips[i] = flat_zip.string();
        }
    });
    for (const auto& e : aar_compile_errs) {
        if (!e.empty()) { res.err = e; return res; }
    }

    // 3. Compile app resources incrementally
    std::vector<std::string> app_flat_zips;
    uint64_t app_res_hash = 0;
    for (size_t i = 0; i < cfg.res_dirs.size(); ++i) {
        fs::path rd = project_dir / cfg.res_dirs[i];
        if (!fs::is_directory(rd, ec)) continue;
        uint64_t h = hash_dir_contents(rd);
        app_res_hash ^= h * 1099511628211ULL;
        fs::path flat_zip = res_work / ("app_res_" + std::to_string(i) + ".zip");
        fs::path hfile = res_work / ("app_res_" + std::to_string(i) + ".hash");
        std::string prev_h;
        if (!read_file_string(hfile.string(), prev_h) || prev_h != hex64(h) || !fs::is_regular_file(flat_zip, ec)) {
            std::string out_log;
            std::string cmd = "\"" + aapt2 + "\" compile --dir \"" + rd.string() + "\" -o \"" + flat_zip.string() + "\"";
            if (run_cmd_capture(cmd, out_log) != 0) {
                res.err = "aapt2 compile failed for " + rd.string() + ":\n" + out_log;
                return res;
            }
            std::string hs = hex64(h);
            write_file_bytes(hfile.string(), reinterpret_cast<const uint8_t*>(hs.data()), hs.size());
        }
        app_flat_zips.push_back(flat_zip.string());
    }

    // 4. Compute link cache key (skip aapt2 link + R.jar compile when unchanged!)
    std::string mf_bytes;
    read_file_string(merged_mf.string(), mf_bytes);
    std::ostringstream sig_ss;
    sig_ss << "v2|" << (cfg.non_transitive_r_class ? "nt" : "tr") << "|"
           << hex64(fnv1a_64(mf_bytes)) << "|" << hex64(app_res_hash) << "|"
           << ver.version_code << "|" << ver.version_name << "|" << variant << "|";
    for (const auto& z : aar_flat_zips) if (!z.empty()) sig_ss << z << ";";
    if (cfg.non_transitive_r_class) {
        for (const auto& aar : aars) {
            fs::path rt = fs::path(aar.dir) / "R.txt";
            if (!aar.dir.empty() && fs::is_regular_file(rt, ec)) {
                sig_ss << aar.manifest_package << ":" << file_stat_sig(rt.string()) << ";";
            }
        }
    }
    std::string link_sig = hex64(fnv1a_64(sig_ss.str()));

    fs::path ap_path = res_work / "resources.ap_";
    fs::path r_jar_path = res_work / "R.jar";
    fs::path pg_path = res_work / "aapt-proguard.pro";
    fs::path link_sig_path = res_work / "link.sig";
    fs::path r_jar_sig_path = res_work / "r-jar.sig";

    res.resources_ap_path = ap_path.string();
    res.r_jar_path = r_jar_path.string();
    res.aapt_proguard_path = pg_path.string();

    std::string prev_sig;
    if (read_file_string(link_sig_path.string(), prev_sig) && prev_sig == link_sig &&
        fs::is_regular_file(ap_path, ec)) {
        if (!fs::is_regular_file(r_jar_path, ec)) res.r_jar_path.clear();
        res.ok = true;
        res.changed = false;
        return res;
    }

    // 5. Run aapt2 link
    if (!quiet) {
        std::cout << "==> Linking Android resources (aapt2)..." << std::endl;
    }
    fs::path r_java_dir = res_work / "r-java";
    fs::remove_all(r_java_dir, ec);
    fs::create_directories(r_java_dir, ec);

    std::set<std::string> extra_pkgs;
    for (const auto& aar : aars) {
        if (aar.manifest_package.empty() || aar.manifest_package == cfg.namespace_pkg) continue;
        if (cfg.non_transitive_r_class) {
            // Only fall back to transitive --extra-packages if an AAR has res/ without R.txt.
            fs::path rt = fs::path(aar.dir) / "R.txt";
            if (!aar.res_dir.empty() && !fs::is_regular_file(rt, ec)) {
                extra_pkgs.insert(aar.manifest_package);
            }
        } else {
            extra_pkgs.insert(aar.manifest_package);
        }
    }

    std::ostringstream link_cmd;
    link_cmd << "\"" << aapt2 << "\" link"
             << " -I \"" << android_jar << "\""
             << " --manifest \"" << merged_mf.string() << "\""
             << " --java \"" << r_java_dir.string() << "\""
             << " --auto-add-overlay"
             << " --min-sdk-version " << cfg.min_sdk
             << " --target-sdk-version " << cfg.target_sdk
             << " --version-code " << ver.version_code
             << " --version-name \"" << ver.version_name << "\""
             << " --proguard \"" << pg_path.string() << "\""
             << " --output-text-symbols \"" << (res_work / "R.txt").string() << "\"";
    if (cfg.vector_drawables_support_library) {
        link_cmd << " --no-version-vectors";
    }
    if (!cfg.application_id.empty() && cfg.application_id != cfg.namespace_pkg) {
        link_cmd << " --rename-manifest-package \"" << cfg.application_id << "\"";
    }
    if (!extra_pkgs.empty()) {
        std::string ep;
        for (const auto& p : extra_pkgs) {
            if (!ep.empty()) ep += ":";
            ep += p;
        }
        link_cmd << " --extra-packages \"" << ep << "\"";
    }
    link_cmd << " -o \"" << ap_path.string() << "\"";
    // AAR flat zips first via -R overlay, then app flat zips via -R overlay last so app resources always win!
    for (const auto& z : aar_flat_zips) {
        if (!z.empty()) link_cmd << " -R \"" << z << "\"";
    }
    for (const auto& z : app_flat_zips) {
        link_cmd << " -R \"" << z << "\"";
    }

    std::string link_log;
    if (run_cmd_capture(link_cmd.str(), link_log) != 0) {
        res.err = "aapt2 link failed:\n" + link_log;
        return res;
    }

    // 5b. Check whether R.txt / R.jar inputs actually changed. Value-only resource edits (e.g.
    //     strings.xml text tweaks) produce an identical R.txt with identical IDs, so skipping
    //     R.java compilation and leaving R.jar's mtime untouched avoids re-running Kotlin K2
    //     and lib-dex!
    std::string master_txt;
    read_file_string((res_work / "R.txt").string(), master_txt);

    std::ostringstream rsig_ss;
    rsig_ss << "v1|" << (cfg.non_transitive_r_class ? "nt" : "tr") << "|" << cfg.namespace_pkg << "|";
    for (const auto& p : extra_pkgs) rsig_ss << p << ";";
    rsig_ss << "|" << hex64(fnv1a_64(master_txt)) << "|";
    if (cfg.non_transitive_r_class) {
        for (const auto& aar : aars) {
            const std::string& pkg = aar.manifest_package;
            if (pkg.empty() || pkg == cfg.namespace_pkg || extra_pkgs.count(pkg)) continue;
            fs::path rt = fs::path(aar.dir) / "R.txt";
            if (!aar.dir.empty() && fs::is_regular_file(rt, ec)) {
                rsig_ss << pkg << ":" << file_stat_sig(rt.string()) << ";";
            }
        }
    }
    std::string r_sig_hash = hex64(fnv1a_64(rsig_ss.str()));
    std::string want_r_jar_sig = "jar:" + r_sig_hash;
    std::string want_r_empty_sig = "empty:" + r_sig_hash;
    std::string prev_r_sig;
    bool r_jar_unchanged = false;
    if (read_file_string(r_jar_sig_path.string(), prev_r_sig)) {
        if (prev_r_sig == want_r_jar_sig && fs::is_regular_file(r_jar_path, ec)) {
            r_jar_unchanged = true;
        } else if (prev_r_sig == want_r_empty_sig && !fs::is_regular_file(r_jar_path, ec)) {
            res.r_jar_path.clear();
            r_jar_unchanged = true;
        }
    }

    if (r_jar_unchanged) {
        if (!quiet) {
            std::cout << "    R.txt unchanged; keeping existing R.jar" << std::endl;
        }
        write_file_bytes(link_sig_path.string(), reinterpret_cast<const uint8_t*>(link_sig.data()), link_sig.size());
        res.ok = true;
        res.ap_changed = true;
        res.r_jar_changed = false;
        res.changed = true;
        return res;
    }

    // 5c. FR-13: When non_transitive_r_class is enabled, emit scoped R.java per AAR package
    //     containing only symbols declared in that AAR's R.txt with resolved IDs from the master R.txt.
    if (cfg.non_transitive_r_class) {
        RTxtTable master_r;
        if (!master_txt.empty()) {
            parse_r_txt(master_txt, master_r);
        }
        std::map<std::string, RTxtTable> scoped_by_pkg;
        for (const auto& aar : aars) {
            const std::string& pkg = aar.manifest_package;
            if (pkg.empty() || pkg == cfg.namespace_pkg || extra_pkgs.count(pkg)) continue;
            fs::path rt_path = fs::path(aar.dir) / "R.txt";
            std::string aar_txt;
            if (!read_file_string(rt_path.string(), aar_txt) || aar_txt.empty()) continue;
            RTxtTable aar_r;
            parse_r_txt(aar_txt, aar_r);
            RTxtTable& dst = scoped_by_pkg[pkg];
            for (const auto& tkv : aar_r.scalars) {
                auto mit = master_r.scalars.find(tkv.first);
                if (mit == master_r.scalars.end()) continue;
                for (const auto& nkv : tkv.second) {
                    auto vit = mit->second.find(nkv.first);
                    if (vit != mit->second.end()) dst.scalars[tkv.first][nkv.first] = vit->second;
                }
            }
            for (const auto& tkv : aar_r.arrays) {
                auto mit = master_r.arrays.find(tkv.first);
                if (mit == master_r.arrays.end()) continue;
                for (const auto& nkv : tkv.second) {
                    auto vit = mit->second.find(nkv.first);
                    if (vit != mit->second.end()) dst.arrays[tkv.first][nkv.first] = vit->second;
                }
            }
        }
        for (const auto& pkv : scoped_by_pkg) {
            write_scoped_r_java(r_java_dir, pkv.first, pkv.second);
        }
    }

    // 6. Compile all generated R.java files -> R.jar NATIVELY using mcj!
    std::vector<std::string> r_java_files;
    for (const auto& e : fs::recursive_directory_iterator(r_java_dir, ec)) {
        if (e.is_regular_file() && ends_with(e.path().string(), ".java")) {
            r_java_files.push_back(e.path().string());
        }
    }
    std::sort(r_java_files.begin(), r_java_files.end());

    fs::path r_cls_dir = res_work / "r-classes";
    fs::remove_all(r_cls_dir, ec);
    fs::create_directories(r_cls_dir, ec);

    if (!r_java_files.empty()) {
        Classpath r_cp;
        r_cp.add_entry(android_jar);
        r_cp.add_jdk_stdlib();

        std::vector<std::unique_ptr<CompilationUnit>> units(r_java_files.size());
        std::vector<Diagnostics> pdiags(r_java_files.size());
        parallel_for(r_java_files.size(), [&](size_t i) {
            std::string src;
            if (read_file_string(r_java_files[i], src)) {
                units[i] = parse_java(r_java_files[i], src, pdiags[i]);
            }
        });
        Diagnostics diag;
        for (auto& d : pdiags) for (auto& it : d.items) diag.items.push_back(std::move(it));
        if (diag.has_errors()) {
            diag.print_all();
            res.err = "Failed to parse generated R.java files";
            return res;
        }

        std::vector<std::unique_ptr<ClassDecl>> extra;
        std::vector<std::pair<std::string, ClassDecl*>> all_cls;
        if (!analyze_java(units, r_cp, extra, all_cls, diag)) {
            diag.print_all();
            res.err = "Failed to analyze generated R.java files";
            return res;
        }

        std::vector<EmittedClass> emitted(all_cls.size());
        std::vector<Diagnostics> ediags(all_cls.size());
        parallel_for(all_cls.size(), [&](size_t i) {
            emit_class_file(*all_cls[i].second, all_cls[i].first, r_cp, emitted[i], ediags[i]);
        });
        parallel_for(emitted.size(), [&](size_t i) {
            write_file_bytes((r_cls_dir / (emitted[i].internal_name + ".class")).string(), emitted[i].bytes);
        });
    }

    fs::remove(r_jar_path, ec);
    std::string final_r_sig = want_r_empty_sig;
    if (!r_java_files.empty()) {
        std::string jar_log;
        std::string jar_cmd = "cd \"" + r_cls_dir.string() + "\" && zip -q -D -0 -r \"" + r_jar_path.string() + "\" .";
        if (run_cmd_capture(jar_cmd, jar_log) != 0) {
            res.err = "Failed to create R.jar:\n" + jar_log;
            return res;
        }
        final_r_sig = want_r_jar_sig;
    } else {
        res.r_jar_path.clear();
    }

    write_file_bytes(r_jar_sig_path.string(), reinterpret_cast<const uint8_t*>(final_r_sig.data()), final_r_sig.size());
    write_file_bytes(link_sig_path.string(), reinterpret_cast<const uint8_t*>(link_sig.data()), link_sig.size());
    res.ok = true;
    res.ap_changed = true;
    res.r_jar_changed = true;
    res.changed = true;
    return res;
}

bool run_zipalign_16k(
    const std::string& zipalign_bin,
    const std::string& in_apk,
    const std::string& out_apk,
    std::string& log_out) {
    std::error_code ec;
    fs::remove(out_apk, ec);
    std::string log16;
    int rc = run_cmd_capture("\"" + zipalign_bin + "\" -f -P 16 4 \"" + in_apk + "\" \"" + out_apk + "\"", log16);
    if (rc == 0 && fs::is_regular_file(out_apk, ec)) {
        log_out = std::move(log16);
        return true;
    }
    fs::remove(out_apk, ec);
    std::string log4;
    rc = run_cmd_capture("\"" + zipalign_bin + "\" -f -p 4 \"" + in_apk + "\" \"" + out_apk + "\"", log4);
    log_out = log16 + log4;
    return rc == 0 && fs::is_regular_file(out_apk, ec);
}

bool package_standalone_apk(
    const fs::path& project_dir,
    const McjProjectConfig& cfg,
    const std::string& variant,
    const std::string& sdk_dir,
    const std::string& android_jar,
    const std::vector<UnpackedAar>& aars,
    const std::vector<std::string>& dep_jars,
    const ResourceBuildResult& res_out,
    const fs::path& classes_dir,
    const fs::path& java_classes_dir,
    const fs::path& app_dex_path,
    const std::unordered_map<std::string, std::string>& dotenv,
    const fs::path& out_base,
    const std::string& apk_out,
    std::string& err_out,
    bool quiet) {
    std::error_code ec;
    std::string bt_dir = find_build_tools_dir(sdk_dir);
    if (bt_dir.empty()) {
        err_out = "Android build-tools not found under " + sdk_dir;
        return false;
    }
    std::string aapt2 = bt_dir + "/aapt2";
    std::string d8_jar = bt_dir + "/lib/d8.jar";
    std::string zipalign = bt_dir + "/zipalign";
    std::string apksigner = bt_dir + "/apksigner";

    std::string jh = detect_java_home();
    std::string java_bin = (fs::path(jh) / "bin/java").string();
    if (!fs::is_regular_file(java_bin, ec)) java_bin = "/usr/bin/java";
    std::string java_env_prefix = "JAVA_HOME=\"" + jh + "\" PATH=\"" + jh + "/bin:$PATH\" ";
    std::string apksigner_jar = bt_dir + "/lib/apksigner.jar";

    bool is_release = (variant == "release");
    fs::path stage_dex = out_base / "apk-dex-stage";
    fs::remove_all(stage_dex, ec);
    fs::create_directories(stage_dex, ec);

    bool use_cached_libdex = false;
    int lib_dex_shard_count = 0;
    fs::path cached_lib_dex_dir;
    std::string cached_lib_dex_sig;
    std::string app_slot_name;
    fs::path effective_res_ap = res_out.resources_ap_path;

    // 1. Produce DEX files (Release R8 shrinking OR Debug cached library pre-dex + native mcj app dex)
    if (is_release && cfg.minify && fs::is_regular_file(d8_jar, ec)) {
        // FR-22: Cache R8 DEX + shrunk-resource outputs under out_base/r8-cache/ keyed strictly on
        // ABI- and signing-independent inputs (excluding abi_filters, release_excludes, keystore,
        // and apk_out) so ABI switches and repacks skip R8 completely.
        fs::path r8_cache_dir = out_base / "r8-cache";
        fs::path r8_dex_dir = r8_cache_dir / "dex";
        fs::path r8_res_shrunk = r8_cache_dir / "resources-shrunk.ap_";
        fs::path r8_sig_path = r8_cache_dir / "r8-output.sig";

        bool has_proto_res = cfg.shrink_resources && fs::is_regular_file(aapt2, ec) &&
                             jar_has_entry(d8_jar, "com/android/tools/r8/ArchiveProtoAndroidResourceProvider.class");

        auto canon_str = [&](const std::string& p) {
            std::error_code cec;
            fs::path c = fs::weakly_canonical(p, cec);
            return cec ? p : c.string();
        };

        std::vector<std::string> sorted_deps = dep_jars;
        std::sort(sorted_deps.begin(), sorted_deps.end());

        std::vector<std::string> sorted_aar_pg;
        for (const auto& aar : aars) {
            if (!aar.proguard_file.empty() && fs::is_regular_file(aar.proguard_file, ec)) {
                sorted_aar_pg.push_back(aar.proguard_file);
            }
        }
        std::sort(sorted_aar_pg.begin(), sorted_aar_pg.end());

        std::vector<std::string> sorted_proj_pg = cfg.proguard_files;
        std::sort(sorted_proj_pg.begin(), sorted_proj_pg.end());

        std::ostringstream r8sig_ss;
        r8sig_ss << "r8-cache-v1|min=" << cfg.min_sdk << "|compile=" << cfg.compile_sdk
                 << "|ns=" << cfg.namespace_pkg << "|minify=" << (cfg.minify ? 1 : 0)
                 << "|shrink=" << (cfg.shrink_resources ? 1 : 0)
                 << "|proto=" << (has_proto_res ? 1 : 0)
                 << "|android=" << canon_str(android_jar) << ":" << file_stat_sig(android_jar)
                 << "|d8=" << canon_str(d8_jar) << ":" << file_stat_sig(d8_jar)
                 << "|aapt2=" << (has_proto_res ? file_stat_sig(aapt2) : std::string("none"))
                 << "|cls=" << hex64(hash_dir_contents(classes_dir))
                 << "|jcls=" << hex64(hash_dir_contents(java_classes_dir))
                 << "|R=" << ((!res_out.r_jar_path.empty() && fs::is_regular_file(res_out.r_jar_path, ec))
                                  ? hex64(hash_single_file(res_out.r_jar_path))
                                  : std::string("none"))
                 << "|aaptpg=" << ((!res_out.aapt_proguard_path.empty() && fs::is_regular_file(res_out.aapt_proguard_path, ec))
                                       ? hex64(hash_single_file(res_out.aapt_proguard_path))
                                       : std::string("none"))
                 << "|res=" << ((has_proto_res && !res_out.resources_ap_path.empty() &&
                                 fs::is_regular_file(res_out.resources_ap_path, ec))
                                    ? hex64(hash_single_file(res_out.resources_ap_path))
                                    : std::string("none"))
                 << "|ppg:";
        for (const auto& pf : sorted_proj_pg) {
            fs::path p = project_dir / pf;
            r8sig_ss << pf << ":" << (fs::is_regular_file(p, ec) ? hex64(hash_single_file(p.string())) : std::string("missing")) << ";";
        }
        r8sig_ss << "|apg:";
        for (const auto& ap : sorted_aar_pg) {
            r8sig_ss << canon_str(ap) << ":" << hex64(hash_single_file(ap)) << ";";
        }
        r8sig_ss << "|deps:";
        for (const auto& dj : sorted_deps) {
            if (fs::is_regular_file(dj, ec)) {
                r8sig_ss << canon_str(dj) << ":" << file_stat_sig(dj) << ";";
            }
        }
        std::string want_r8_sig = hex64(fnv1a_64(r8sig_ss.str()));

        std::string prev_r8_sig;
        bool r8_cache_hit = read_file_string(r8_sig_path.string(), prev_r8_sig) &&
                            prev_r8_sig == want_r8_sig &&
                            fs::is_regular_file(r8_dex_dir / "classes.dex", ec) &&
                            (!has_proto_res || fs::is_regular_file(r8_res_shrunk, ec));
        if (r8_cache_hit && link_or_copy_dex_shards(r8_dex_dir, stage_dex) > 0) {
            if (has_proto_res) effective_res_ap = r8_res_shrunk;
            if (!quiet) {
                std::cout << "==> [mcj/r8] cached (r8-output.sig match)" << std::endl;
            }
        } else {
            fs::remove(r8_sig_path, ec);
            fs::remove_all(r8_dex_dir, ec);
            fs::create_directories(r8_dex_dir, ec);
            fs::remove(r8_res_shrunk, ec);
            fs::remove(out_base / "resources-shrunk.ap_", ec);

            if (!quiet) {
                std::cout << "==> Running R8 release shrinking (" << dep_jars.size() << " dependency JARs + app)..." << std::endl;
            }
            // Pack app compiled .class files into app-classes.jar for R8
            fs::path app_jar = out_base / "app-classes.jar";
            fs::path merged_cls = out_base / "app-classes-merged";
            fs::remove_all(merged_cls, ec);
            fs::create_directories(merged_cls, ec);
            if (fs::is_directory(classes_dir, ec)) {
                fs::copy(classes_dir, merged_cls, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
            }
            if (fs::is_directory(java_classes_dir, ec)) {
                fs::copy(java_classes_dir, merged_cls, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
            }
            fs::remove(app_jar, ec);
            std::string jlog;
            if (run_cmd_capture("cd \"" + merged_cls.string() + "\" && zip -q -0 -r \"" + app_jar.string() + "\" .", jlog) != 0) {
                err_out = "Failed to archive app classes for R8:\n" + jlog;
                return false;
            }

            // Extract JAR-embedded consumer R8/ProGuard rules (e.g. kotlinx-coroutines volatile field
            // rules, kotlinx-serialization, okhttp3) and collect META-INF/services/* providers so R8
            // cannot strip runtime-loaded ServiceLoader implementations or AFU-accessed fields!
            fs::path jar_pg_dir = out_base / "jar-proguard";
            fs::remove_all(jar_pg_dir, ec);
            fs::create_directories(jar_pg_dir, ec);
            std::vector<std::string> jar_pg_files;
            std::set<std::string> service_impls;
            int pg_idx = 0;
            for (const auto& dj : dep_jars) {
                ZipArchive za;
                if (!za.open_file(dj)) continue;
                bool has_r8_rules = false;
                std::vector<const ZipEntry*> r8_entries;
                std::vector<const ZipEntry*> pg_entries;
                for (const auto& e : za.entries()) {
                    if (ends_with(e.name, "/")) continue;
                    if (starts_with(e.name, "META-INF/services/")) {
                        std::vector<uint8_t> d;
                        if (za.extract_entry(e, d)) {
                            std::istringstream iss(std::string(reinterpret_cast<const char*>(d.data()), d.size()));
                            std::string line;
                            while (std::getline(iss, line)) {
                                auto hash = line.find('#');
                                if (hash != std::string::npos) line = line.substr(0, hash);
                                line = trim(line);
                                if (!line.empty()) service_impls.insert(line);
                            }
                        }
                    } else if (starts_with(e.name, "META-INF/com.android.tools/r8")) {
                        has_r8_rules = true;
                        // Skip r8-upto-* rules meant only for legacy R8 (Android build-tools ships R8 8.x+)
                        if (starts_with(e.name, "META-INF/com.android.tools/r8/") ||
                            starts_with(e.name, "META-INF/com.android.tools/r8-from-")) {
                            if (ends_with(e.name, ".pro")) r8_entries.push_back(&e);
                        }
                    } else if (starts_with(e.name, "META-INF/proguard/") && ends_with(e.name, ".pro")) {
                        pg_entries.push_back(&e);
                    }
                }
                const auto& chosen = has_r8_rules ? r8_entries : pg_entries;
                for (const ZipEntry* ze : chosen) {
                    std::vector<uint8_t> d;
                    if (za.extract_entry(*ze, d) && !d.empty()) {
                        fs::path out_p = jar_pg_dir / (std::to_string(pg_idx++) + "_" + fs::path(ze->name).filename().string());
                        if (write_file_bytes(out_p.string(), d)) jar_pg_files.push_back(out_p.string());
                    }
                }
            }

            // FR-14: Prepare proto-format resources for R8 --android-resources shrinking when supported.
            bool use_r8_res_shrink = has_proto_res;
            fs::path res_proto_in = out_base / "resources-proto-in.ap_";
            fs::path res_proto_out = out_base / "resources-proto-out.ap_";
            if (use_r8_res_shrink) {
                std::string clog;
                fs::remove(res_proto_in, ec);
                fs::remove(res_proto_out, ec);
                if (run_cmd_capture("\"" + aapt2 + "\" convert --output-format proto -o \"" + res_proto_in.string() +
                                    "\" \"" + res_out.resources_ap_path + "\"", clog) != 0 ||
                    !fs::is_regular_file(res_proto_in, ec)) {
                    if (!quiet) {
                        std::cout << "    [mcj] aapt2 convert --output-format proto failed; skipping R8 resource shrinking"
                                  << std::endl;
                    }
                    use_r8_res_shrink = false;
                }
            }

            // Default Android R8 keep rules to ensure clean shrink with zero missing-class/reflection aborts
            fs::path default_pg = out_base / "mcj-default-proguard.pro";
            {
                std::ofstream po(default_pg);
                po << "-dontwarn **\n"
                   << "-ignorewarnings\n"
                   << "-keepattributes SourceFile,LineNumberTable,*Annotation*,Signature,InnerClasses,EnclosingMethod,AnnotationDefault\n"
                   << "-keep public class * extends android.app.Application\n"
                   << "-keep public class * extends android.app.Activity\n"
                   << "-keep public class * extends android.app.Service\n"
                   << "-keep public class * extends android.content.BroadcastReceiver\n"
                   << "-keep public class * extends android.content.ContentProvider\n"
                   << "-keep public class * extends android.app.AppComponentFactory { *; }\n"
                   << "-keep class * implements android.os.Parcelable { public static final ** CREATOR; }\n"
                   << "-keepclasseswithmembers,includedescriptorclasses class * { native <methods>; }\n"
                   << "-keepclassmembers enum * { public static **[] values(); public static ** valueOf(java.lang.String); }\n";
                if (!use_r8_res_shrink) {
                    po << "-keep class " << cfg.namespace_pkg << ".R$* { *; }\n";
                }
                for (const auto& impl : service_impls) {
                    po << "-keep class " << impl << " { *; }\n";
                }
            }

            fs::path r8_args = out_base / "r8.args";
            {
                std::ofstream ro(r8_args);
                ro << "--release\n";
                ro << "--min-api\n" << cfg.min_sdk << "\n";
                ro << "--lib\n" << android_jar << "\n";
                ro << "--output\n" << stage_dex.string() << "\n";
                if (use_r8_res_shrink) {
                    ro << "--android-resources\n" << res_proto_in.string() << "\n" << res_proto_out.string() << "\n";
                }
                ro << "--pg-conf\n" << default_pg.string() << "\n";
                if (!res_out.aapt_proguard_path.empty() && fs::is_regular_file(res_out.aapt_proguard_path, ec)) {
                    ro << "--pg-conf\n" << res_out.aapt_proguard_path << "\n";
                }
                for (const auto& pf : cfg.proguard_files) {
                    fs::path p = project_dir / pf;
                    if (fs::is_regular_file(p, ec)) ro << "--pg-conf\n" << p.string() << "\n";
                }
                for (const auto& aar : aars) {
                    if (!aar.proguard_file.empty() && fs::is_regular_file(aar.proguard_file, ec)) {
                        ro << "--pg-conf\n" << aar.proguard_file << "\n";
                    }
                }
                for (const auto& jpf : jar_pg_files) {
                    ro << "--pg-conf\n" << jpf << "\n";
                }
                ro << app_jar.string() << "\n";
                if (!res_out.r_jar_path.empty() && fs::is_regular_file(res_out.r_jar_path, ec)) {
                    ro << res_out.r_jar_path << "\n";
                }
                for (const auto& dj : dep_jars) {
                    if (fs::is_regular_file(dj, ec)) ro << dj << "\n";
                }
            }

            std::string r8_log, r8_err;
            std::string r8_tool_args = "@\"" + r8_args.string() + "\"";
            std::string r8_cmd = java_env_prefix + "\"" + java_bin + "\" -Xmx3g -cp \"" + d8_jar + "\" com.android.tools.r8.R8 " + r8_tool_args;
            if (!run_sdk_tool_aot_or_jvm("r8", d8_jar, "com.android.tools.r8.R8", "stw",
                                         r8_tool_args, r8_cmd, 180, /*auto_compile=*/true, quiet, r8_log, r8_err)) {
                err_out = "R8 release shrinking failed:\n" + r8_err;
                return false;
            }
            bool res_shrunk_ok = true;
            if (use_r8_res_shrink && fs::is_regular_file(res_proto_out, ec)) {
                std::string clog;
                if (run_cmd_capture("\"" + aapt2 + "\" convert --output-format binary -o \"" + r8_res_shrunk.string() +
                                    "\" \"" + res_proto_out.string() + "\"", clog) == 0 &&
                    fs::is_regular_file(r8_res_shrunk, ec)) {
                    effective_res_ap = r8_res_shrunk;
                } else {
                    res_shrunk_ok = false;
                    if (!quiet) {
                        std::cout << "    [mcj] aapt2 convert --output-format binary failed; keeping unshrunk resources"
                                  << std::endl;
                    }
                }
            } else if (has_proto_res) {
                res_shrunk_ok = false;
            }

            if (res_shrunk_ok && link_or_copy_dex_shards(stage_dex, r8_dex_dir) > 0 &&
                fs::is_regular_file(r8_dex_dir / "classes.dex", ec)) {
                fs::path sig_tmp = r8_cache_dir / ("r8-output.sig.tmp." + std::to_string(::getpid()));
                if (write_file_bytes(sig_tmp.string(),
                                     reinterpret_cast<const uint8_t*>(want_r8_sig.data()), want_r8_sig.size())) {
                    fs::rename(sig_tmp, r8_sig_path, ec);
                    if (ec) fs::remove(sig_tmp, ec);
                }
            }
        }
    } else {
        // Cached dependency library DEXes (FR-9 + FR-10):
        //  1) Fast per-project stat check (0 ms on hot incremental rebuilds).
        //  2) Global content-addressed cache under `<cache>/lib-dex/<tool-tag>-<hash>/`
        //     (populated atomically via temp-dir rename, hardlinked into `out_base/lib-dex/`).
        //  3) Prefers native C++ multi-DEX `mcj dex` (`mcj-dex-v1-*`) for debug builds (no `d8`
        //     process!), falling back cleanly to `d8` (`d8-v3-*`) only on unsupported exotic
        //     bytecode / bootstrap methods.
        fs::path lib_dex_dir = out_base / "lib-dex";
        fs::path lib_dex_sig_path = out_base / "lib-dex.sig";
        const std::string mcj_dex_tag = "mcj-dex-v4";
        const std::string d8_dex_tag = "d8-v3";

        std::vector<std::string> sorted_deps = dep_jars;
        std::sort(sorted_deps.begin(), sorted_deps.end());

        std::ostringstream deps_fast_ss;
        deps_fast_ss << "|" << cfg.min_sdk << "|" << cfg.compile_sdk
                     << "|" << res_out.r_jar_path << ":" << file_stat_sig(res_out.r_jar_path) << "|";
        for (const auto& dj : sorted_deps) deps_fast_ss << dj << ":" << file_stat_sig(dj) << ";";
        std::string want_mcj_sig = hex64(fnv1a_64(mcj_dex_tag + deps_fast_ss.str()));
        std::string want_d8_sig = hex64(fnv1a_64(d8_dex_tag + "|" + d8_jar + ":" + file_stat_sig(d8_jar) + deps_fast_ss.str()));
        std::string want_sig = want_mcj_sig;

        std::string prev_sig;
        bool lib_dex_valid = false;
        bool no_lib_inputs = dep_jars.empty() &&
                             (res_out.r_jar_path.empty() || !fs::is_regular_file(res_out.r_jar_path, ec));
        if (no_lib_inputs) {
            if (fs::exists(lib_dex_dir, ec)) fs::remove_all(lib_dex_dir, ec);
            lib_dex_valid = true;
        } else if (read_file_string(lib_dex_sig_path.string(), prev_sig) &&
                   fs::is_regular_file(lib_dex_dir / "classes.dex", ec) &&
                   (prev_sig == want_mcj_sig || prev_sig == want_d8_sig)) {
            want_sig = prev_sig;
            lib_dex_valid = true;
        }
        if (!lib_dex_valid) {
            Timer t_libdex;
            // Content-addressed signature (ignores local R.jar timestamps/paths so `--clean` hits!).
            std::vector<uint64_t> dep_hashes(sorted_deps.size(), 0);
            parallel_for(sorted_deps.size(), [&](size_t i) {
                dep_hashes[i] = hash_single_file(sorted_deps[i]);
            });
            uint64_t r_hash = (!res_out.r_jar_path.empty() && fs::is_regular_file(res_out.r_jar_path, ec))
                                  ? hash_jar_contents(res_out.r_jar_path)
                                  : 0;
            std::ostringstream gdeps_ss;
            gdeps_ss << "|" << cfg.min_sdk << "|nt:" << (cfg.non_transitive_r_class ? "1" : "0")
                     << "|R:" << hex64(r_hash) << "|";
            for (size_t i = 0; i < sorted_deps.size(); ++i) {
                gdeps_ss << fs::path(sorted_deps[i]).filename().string() << ":" << hex64(dep_hashes[i]) << ";";
            }
            std::string global_mcj_sig = mcj_dex_tag + "-" + hex64(fnv1a_64(mcj_dex_tag + gdeps_ss.str()));
            fs::path global_root = fs::path(get_cache_dir()) / "lib-dex";

            auto publish_and_link = [&](fs::path& tmp_dir, const fs::path& global_dir, int& out_shards) -> bool {
                const std::string ok_mark = "ok\n";
                write_file_bytes((tmp_dir / ".complete").string(),
                                 reinterpret_cast<const uint8_t*>(ok_mark.data()), ok_mark.size());
                std::error_code rec;
                fs::rename(tmp_dir, global_dir, rec);
                if (rec) {
                    if (fs::is_regular_file(global_dir / ".complete", ec) &&
                        fs::is_regular_file(global_dir / "classes.dex", ec)) {
                        fs::remove_all(tmp_dir, ec);
                    } else {
                        fs::remove_all(global_dir, ec);
                        fs::rename(tmp_dir, global_dir, rec);
                    }
                }
                fs::path src_dir = (!rec || fs::is_regular_file(global_dir / "classes.dex", ec)) ? global_dir : tmp_dir;
                out_shards = link_or_copy_dex_shards(src_dir, lib_dex_dir);
                if (src_dir == tmp_dir) fs::remove_all(tmp_dir, ec);
                return out_shards > 0;
            };

            // 1) Try native C++ `mcj dex` global cache hit first.
            fs::path global_mcj_dir = global_root / global_mcj_sig;
            if (fs::is_regular_file(global_mcj_dir / ".complete", ec) &&
                fs::is_regular_file(global_mcj_dir / "classes.dex", ec)) {
                int nshards = link_or_copy_dex_shards(global_mcj_dir, lib_dex_dir);
                if (nshards > 0) {
                    if (!quiet) {
                        std::cout << "==> lib-dex: global cache hit (" << nshards << " native shard(s) in "
                                  << t_libdex.elapsed_ms() << " ms)" << std::endl;
                    }
                    want_sig = want_mcj_sig;
                    lib_dex_valid = true;
                }
            }

            // 2) Try native C++ multi-DEX `mcj dex` on R.jar + dep_jars.
            if (!lib_dex_valid) {
                Timer t_native;
                std::vector<std::string> input_jars;
                if (!res_out.r_jar_path.empty() && fs::is_regular_file(res_out.r_jar_path, ec)) {
                    input_jars.push_back(res_out.r_jar_path);
                }
                for (const auto& dj : dep_jars) {
                    if (fs::is_regular_file(dj, ec)) input_jars.push_back(dj);
                }
                if (!quiet) {
                    std::cout << "==> Pre-dexing " << dep_jars.size() << " dependency JAR(s) natively with mcj dex..."
                              << std::endl;
                }
                struct JarClasses { std::vector<std::pair<std::string, std::vector<uint8_t>>> items; };
                std::vector<JarClasses> per_jar(input_jars.size());
                parallel_for(input_jars.size(), [&](size_t ji) {
                    ZipArchive za;
                    if (!za.open_file(input_jars[ji])) return;
                    for (const auto& e : za.entries()) {
                        if (e.is_directory() || !ends_with(e.name, ".class")) continue;
                        if (e.name == "module-info.class" || ends_with(e.name, "/module-info.class")) continue;
                        if (starts_with(e.name, "META-INF/versions/")) continue;
                        std::vector<uint8_t> d;
                        if (za.extract_entry(e, d) && !d.empty()) {
                            per_jar[ji].items.emplace_back(e.name, std::move(d));
                        }
                    }
                });
                std::vector<std::vector<uint8_t>> class_bufs;
                size_t est = 0;
                for (const auto& jc : per_jar) est += jc.items.size();
                class_bufs.reserve(est);
                std::unordered_set<std::string> seen_cls;
                seen_cls.reserve(est * 2);
                for (auto& jc : per_jar) {
                    for (auto& kv : jc.items) {
                        if (seen_cls.insert(kv.first).second) class_bufs.push_back(std::move(kv.second));
                    }
                    jc.items.clear();
                }

                std::vector<std::vector<uint8_t>> shards;
                std::string dex_err;
                if (class_bufs.empty()) {
                    if (fs::exists(lib_dex_dir, ec)) fs::remove_all(lib_dex_dir, ec);
                    want_sig = want_mcj_sig;
                    lib_dex_valid = true;
                } else if (compile_classes_to_multi_dex(class_bufs, shards, 65000, &dex_err) && !shards.empty()) {
                    fs::create_directories(global_root, ec);
                    fs::path tmp_dir = global_root / (global_mcj_sig + ".tmp." + std::to_string(::getpid()));
                    fs::remove_all(tmp_dir, ec);
                    fs::create_directories(tmp_dir, ec);
                    bool wrote_ok = true;
                    for (size_t si = 0; si < shards.size(); ++si) {
                        std::string fn = (si == 0) ? "classes.dex" : ("classes" + std::to_string(si + 1) + ".dex");
                        if (!write_file_bytes((tmp_dir / fn).string(), shards[si])) { wrote_ok = false; break; }
                    }
                    int nshards = 0;
                    if (wrote_ok && publish_and_link(tmp_dir, global_mcj_dir, nshards)) {
                        if (!quiet) {
                            std::cout << "    Pre-dexed " << class_bufs.size() << " class(es) -> " << nshards
                                      << " shard(s) natively in " << t_native.elapsed_ms() << " ms" << std::endl;
                        }
                        want_sig = want_mcj_sig;
                        lib_dex_valid = true;
                    } else {
                        fs::remove_all(tmp_dir, ec);
                    }
                } else if (!quiet) {
                    std::cout << "    [mcj] native mcj dex unavailable ("
                              << (dex_err.empty() ? "unknown error" : dex_err) << "); falling back to d8" << std::endl;
                }
            }

            // 3) Fallback to `d8` (with its own global `d8-v3-*` cache slot).
            if (!lib_dex_valid) {
                std::ostringstream gd8_ss;
                gd8_ss << d8_dex_tag << "|" << cfg.min_sdk << "|" << cfg.compile_sdk
                       << "|" << fs::path(d8_jar).parent_path().parent_path().filename().string()
                       << ":" << hex64(hash_single_file(d8_jar))
                       << "|R:" << hex64(r_hash) << "|";
                for (size_t i = 0; i < sorted_deps.size(); ++i) {
                    gd8_ss << fs::path(sorted_deps[i]).filename().string() << ":" << hex64(dep_hashes[i]) << ";";
                }
                std::string global_d8_sig = d8_dex_tag + "-" + hex64(fnv1a_64(gd8_ss.str()));
                fs::path global_d8_dir = global_root / global_d8_sig;

                if (fs::is_regular_file(global_d8_dir / ".complete", ec) &&
                    fs::is_regular_file(global_d8_dir / "classes.dex", ec)) {
                    int nshards = link_or_copy_dex_shards(global_d8_dir, lib_dex_dir);
                    if (nshards > 0) {
                        if (!quiet) {
                            std::cout << "==> lib-dex: global cache hit (" << nshards << " d8 shard(s) in "
                                      << t_libdex.elapsed_ms() << " ms)" << std::endl;
                        }
                        want_sig = want_d8_sig;
                        lib_dex_valid = true;
                    }
                }
                if (!lib_dex_valid) {
                    fs::create_directories(global_root, ec);
                    fs::path tmp_dir = global_root / (global_d8_sig + ".tmp." + std::to_string(::getpid()));
                    fs::remove_all(tmp_dir, ec);
                    fs::create_directories(tmp_dir, ec);

                    fs::path d8_args = out_base / "d8-libs.args";
                    {
                        std::ofstream do_s(d8_args);
                        do_s << "--min-api\n" << cfg.min_sdk << "\n";
                        do_s << "--lib\n" << android_jar << "\n";
                        do_s << "--output\n" << tmp_dir.string() << "\n";
                        if (!res_out.r_jar_path.empty() && fs::is_regular_file(res_out.r_jar_path, ec)) {
                            do_s << res_out.r_jar_path << "\n";
                        }
                        for (const auto& dj : dep_jars) {
                            if (fs::is_regular_file(dj, ec)) do_s << dj << "\n";
                        }
                    }
                    std::string d8_log, d8_err;
                    std::string d8_tool_args = "@\"" + d8_args.string() + "\"";
                    std::string d8_cmd = java_env_prefix + "\"" + java_bin + "\" -Xmx3g -cp \"" + d8_jar + "\" com.android.tools.r8.D8 " + d8_tool_args;
                    if (!run_sdk_tool_aot_or_jvm("d8", d8_jar, "com.android.tools.r8.D8", "none",
                                                 d8_tool_args, d8_cmd, 180, /*auto_compile=*/true, quiet, d8_log, d8_err)) {
                        fs::remove_all(tmp_dir, ec);
                        err_out = "Dependency pre-dexing (d8) failed:\n" + d8_err;
                        return false;
                    }
                    int nshards = 0;
                    if (!publish_and_link(tmp_dir, global_d8_dir, nshards)) {
                        err_out = "Dependency pre-dexing produced no classes*.dex shards";
                        return false;
                    }
                    want_sig = want_d8_sig;
                }
            }
            write_file_bytes(lib_dex_sig_path.string(), reinterpret_cast<const uint8_t*>(want_sig.data()), want_sig.size());
        }

        // FR-13: Place native mcj app DEX first in primary `classes.dex`; library DEX shards are
        // shifted to `classes2.dex .. classes(N+1).dex` when staging `base-with-libdex.apk`.
        int max_slot = 0;
        for (const auto& e : fs::directory_iterator(lib_dex_dir, ec)) {
            if (!e.is_regular_file()) continue;
            std::string fn = e.path().filename().string();
            if (starts_with(fn, "classes") && ends_with(fn, ".dex")) {
                int slot = (fn == "classes.dex") ? 1 : std::atoi(fn.c_str() + 7);
                if (slot > max_slot) max_slot = slot;
            }
        }
        app_slot_name = "classes.dex";
        fs::copy_file(app_dex_path, stage_dex / app_slot_name, fs::copy_options::overwrite_existing, ec);
        lib_dex_shard_count = max_slot;
        use_cached_libdex = (max_slot > 0);
        cached_lib_dex_dir = lib_dex_dir;
        cached_lib_dex_sig = want_sig;
    }

    // 1b. FR-14: Run `aapt2 optimize` in release builds when `shrink_resources = true`.
    if (is_release && cfg.shrink_resources && fs::is_regular_file(aapt2, ec)) {
        fs::path res_opt_ap = out_base / "resources-optimized.ap_";
        fs::path res_opt_sig_path = out_base / "resources-optimized.sig";
        bool sparse = (cfg.min_sdk >= 32);
        std::string want_osig = hex64(fnv1a_64(
            "v1|" + effective_res_ap.string() + "|" + hex64(hash_single_file(effective_res_ap.string())) +
            "|" + (sparse ? "sparse" : "dense")));
        std::string prev_osig;
        if (!read_file_string(res_opt_sig_path.string(), prev_osig) || prev_osig != want_osig ||
            !fs::is_regular_file(res_opt_ap, ec)) {
            if (!quiet) {
                std::cout << "==> Optimizing release resources (aapt2 optimize)..." << std::endl;
            }
            fs::remove(res_opt_ap, ec);
            std::string ocmd = "\"" + aapt2 + "\" optimize --collapse-resource-names --shorten-resource-paths";
            if (sparse) ocmd += " --enable-sparse-encoding";
            ocmd += " -o \"" + res_opt_ap.string() + "\" \"" + effective_res_ap.string() + "\"";
            std::string olog;
            if (run_cmd_capture(ocmd, olog) == 0 && fs::is_regular_file(res_opt_ap, ec)) {
                write_file_bytes(res_opt_sig_path.string(),
                                 reinterpret_cast<const uint8_t*>(want_osig.data()), want_osig.size());
                effective_res_ap = res_opt_ap;
            } else if (!quiet) {
                std::cout << "    [mcj] aapt2 optimize failed; keeping unoptimized resources" << std::endl;
            }
        } else {
            effective_res_ap = res_opt_ap;
        }
    }

    // 2. Stage cached base APK payload: resources.ap_ + AAR/app assets + jni/*.so + JAR resources (META-INF/services)
    fs::path base_payload = out_base / "base-payload.apk";
    fs::path payload_sig_path = out_base / "base-payload.sig";
    fs::path app_assets_dir = project_dir / "app/src/main/assets";
    fs::path app_jnilibs_dir = project_dir / "app/src/main/jniLibs";

    std::set<std::string> abi_allow;
    for (const auto& raw_abi : cfg.abi_filters) {
        std::string a = trim(raw_abi);
        if (!a.empty()) abi_allow.insert(a);
    }

    std::ostringstream psig;
    psig << "v3|" << (is_release ? "rel" : "dbg") << "|" << effective_res_ap.string()
         << "|" << hex64(hash_single_file(effective_res_ap.string()))
         << "|" << hex64(hash_dir_contents(app_assets_dir)) << "|" << hex64(hash_dir_contents(app_jnilibs_dir))
         << "|" << aars.size() << "|" << dep_jars.size() << "|abis:";
    for (const auto& a : abi_allow) psig << a << ",";
    psig << "|ex:";
    for (const auto& ex : cfg.packaging_excludes) psig << ex << ";";
    if (is_release) {
        psig << "|rex:";
        for (const auto& rx : cfg.release_excludes) psig << rx << ";";
    }
    std::string want_psig = hex64(fnv1a_64(psig.str()));
    std::string prev_psig;

    if (!read_file_string(payload_sig_path.string(), prev_psig) || prev_psig != want_psig || !fs::is_regular_file(base_payload, ec)) {
        fs::copy_file(effective_res_ap, base_payload, fs::copy_options::overwrite_existing, ec);

        fs::path assets_res_stage = out_base / "apk-extras-stage";
        fs::path native_lib_stage = out_base / "apk-libs-stage";
        fs::remove_all(assets_res_stage, ec);
        fs::remove_all(native_lib_stage, ec);
        fs::create_directories(assets_res_stage, ec);
        fs::create_directories(native_lib_stage, ec);

        bool has_extras = false;
        bool has_libs = false;

        // Collect AAR assets/ and jni/<abi>/*.so -> lib/<abi>/*.so (filtered by exact ABI when set)
        for (const auto& aar : aars) {
            if (!aar.assets_dir.empty() && fs::is_directory(aar.assets_dir, ec)) {
                if (copy_dir_files_only(aar.assets_dir, assets_res_stage / "assets")) has_extras = true;
            }
            if (!aar.jni_dir.empty() && fs::is_directory(aar.jni_dir, ec)) {
                if (copy_jni_libs_filtered(aar.jni_dir, native_lib_stage / "lib", abi_allow)) has_libs = true;
            }
        }

        // Overlay app-level assets/ and jniLibs/<abi>/*.so if present
        if (fs::is_directory(app_assets_dir, ec)) {
            if (copy_dir_files_only(app_assets_dir, assets_res_stage / "assets")) has_extras = true;
        }
        if (fs::is_directory(app_jnilibs_dir, ec)) {
            if (copy_jni_libs_filtered(app_jnilibs_dir, native_lib_stage / "lib", abi_allow)) has_libs = true;
        }

        // Merge META-INF/services/* (append lines across JARs!) and other non-class resources from dependency JARs
        std::map<std::string, std::string> services_merged;
        std::unordered_set<std::string> written_res;
        for (const auto& dj : dep_jars) {
            ZipArchive za;
            if (!za.open_file(dj)) continue;
            for (const auto& e : za.entries()) {
                if (is_packaging_excluded(e.name, cfg.packaging_excludes, cfg.release_excludes, is_release)) continue;
                if (starts_with(e.name, "META-INF/services/")) {
                    std::vector<uint8_t> d;
                    if (za.extract_entry(e, d) && !d.empty()) {
                        std::string s(reinterpret_cast<const char*>(d.data()), d.size());
                        if (!services_merged[e.name].empty() && services_merged[e.name].back() != '\n') {
                            services_merged[e.name].push_back('\n');
                        }
                        services_merged[e.name] += s;
                    }
                    continue;
                }
                if (written_res.insert(e.name).second) {
                    std::vector<uint8_t> d;
                    if (za.extract_entry(e, d)) {
                        write_file_bytes((assets_res_stage / e.name).string(), d);
                        has_extras = true;
                    }
                }
            }
        }
        for (const auto& kv : services_merged) {
            write_file_bytes((assets_res_stage / kv.first).string(),
                             reinterpret_cast<const uint8_t*>(kv.second.data()), kv.second.size());
            has_extras = true;
        }

        std::string zlog;
        if (has_extras) {
            // Keep ML/TFLite models and already-compressed media extensions STORED (-n) so
            // AssetManager.openFd() / mmap (e.g. ML Kit barcode scanning) does not throw FileNotFoundException.
            const std::string no_compress =
                ".tflite:.lite:.task:.model:.pb:.onnx:.bin:.dat:"
                ".png:.jpg:.jpeg:.gif:.webp:.wav:.mp2:.mp3:.ogg:.aac:.mpg:.mpeg:"
                ".mid:.midi:.smf:.jet:.rtttl:.imy:.xmf:.mp4:.m4a:.m4v:.3gp:.3gpp:"
                ".3g2:.3gpp2:.amr:.awb:.wma:.wmv:.webm:.mkv:.flac:.opus:"
                ".gz:.zip:.7z:.rar:.jar";
            if (run_cmd_capture("cd \"" + assets_res_stage.string() + "\" && zip -q -D -r -n \"" + no_compress +
                                "\" \"" + base_payload.string() + "\" .", zlog) != 0) {
                err_out = "Failed to package AAR assets/resources into APK:\n" + zlog;
                return false;
            }
        }
        if (has_libs) {
            // Store native .so libraries uncompressed (-0) for 16 KB page alignment via zipalign -P 16 4
            if (run_cmd_capture("cd \"" + native_lib_stage.string() + "\" && zip -q -D -0 -r \"" + base_payload.string() + "\" lib", zlog) != 0) {
                err_out = "Failed to package native .so libraries into APK:\n" + zlog;
                return false;
            }
        }
        fs::remove_all(assets_res_stage, ec);
        fs::remove_all(native_lib_stage, ec);
        write_file_bytes(payload_sig_path.string(), reinterpret_cast<const uint8_t*>(want_psig.data()), want_psig.size());
    }

    // 3. Inject DEX files (DEFLATE-compressed to match AGP APK size; set MCJ_UNCOMPRESSED_DEX=1 for -0)
    //    -> zipalign -p 4 -> sign (cached AOT apksigner or JVM fallback).
    if (!quiet) {
        std::cout << "==> Packaging, zipaligning & signing " << fs::path(apk_out).filename().string() << "..." << std::endl;
    }
    const std::string dex_zip_flag = env_flag_enabled("MCJ_UNCOMPRESSED_DEX") ? "-0" : "-6";
    fs::path unsigned_apk = out_base / "unsigned.apk";
    fs::path aligned_apk = out_base / "aligned.apk";
    std::string zlog;

    if (use_cached_libdex) {
        // Pre-compress shifted library DEXes (`classes2.dex..classes(N+1).dex`) once into
        // base-with-libdex.apk so hot rebuilds only inject app DEX into primary `classes.dex`!
        fs::path base_libdex = out_base / "base-with-libdex.apk";
        fs::path base_libdex_sig = out_base / "base-with-libdex.sig";
        std::string want_ldsig = hex64(fnv1a_64("v4|" + want_psig + "|" + cached_lib_dex_sig + "|" + dex_zip_flag +
                                                "|" + std::to_string(lib_dex_shard_count)));
        std::string prev_ldsig;
        if (!read_file_string(base_libdex_sig.string(), prev_ldsig) || prev_ldsig != want_ldsig ||
            !fs::is_regular_file(base_libdex, ec)) {
            fs::copy_file(base_payload, base_libdex, fs::copy_options::overwrite_existing, ec);
            fs::path shifted = out_base / "lib-dex-shifted";
            fs::remove_all(shifted, ec);
            fs::create_directories(shifted, ec);
            for (int s = 1; s <= lib_dex_shard_count; ++s) {
                fs::path src = cached_lib_dex_dir / (s == 1 ? "classes.dex" : ("classes" + std::to_string(s) + ".dex"));
                if (!fs::is_regular_file(src, ec)) continue;
                fs::path dst = shifted / ("classes" + std::to_string(s + 1) + ".dex");
                std::error_code lec;
                fs::create_hard_link(src, dst, lec);
                if (lec) fs::copy_file(src, dst, fs::copy_options::overwrite_existing, lec);
            }
            bool ok_zip = (run_cmd_capture("cd \"" + shifted.string() + "\" && zip -q -D " + dex_zip_flag +
                                           " \"" + base_libdex.string() + "\" classes*.dex", zlog) == 0);
            fs::remove_all(shifted, ec);
            if (!ok_zip) {
                err_out = "Failed to compress library DEX files into base APK:\n" + zlog;
                return false;
            }
            write_file_bytes(base_libdex_sig.string(),
                             reinterpret_cast<const uint8_t*>(want_ldsig.data()), want_ldsig.size());
        }
        fs::copy_file(base_libdex, unsigned_apk, fs::copy_options::overwrite_existing, ec);
        if (run_cmd_capture("cd \"" + stage_dex.string() + "\" && zip -q -D " + dex_zip_flag +
                            " \"" + unsigned_apk.string() + "\" \"" + app_slot_name + "\"", zlog) != 0) {
            err_out = "Failed to inject app DEX into APK:\n" + zlog;
            return false;
        }
    } else {
        fs::copy_file(base_payload, unsigned_apk, fs::copy_options::overwrite_existing, ec);
        if (run_cmd_capture("cd \"" + stage_dex.string() + "\" && zip -q -D " + dex_zip_flag +
                            " \"" + unsigned_apk.string() + "\" classes*.dex", zlog) != 0) {
            err_out = "Failed to inject DEX files into APK:\n" + zlog;
            return false;
        }
    }

    std::string alog;
    if (!run_zipalign_16k(zipalign, unsigned_apk.string(), aligned_apk.string(), alog)) {
        err_out = "zipalign failed:\n" + alog;
        return false;
    }

    // 4. Resolve signing keystore (custom release keystore from env/.env when configured, else debug.keystore)
    std::string ks_path, ks_pass, key_alias, key_pass;
    if (is_release) {
        std::string r_file = resolve_env_key("MEMORIES_RELEASE_STORE_FILE", dotenv);
        if (r_file.empty()) r_file = resolve_env_key("MCJ_RELEASE_STORE_FILE", dotenv);
        if (!r_file.empty() && fs::is_regular_file(r_file, ec)) {
            ks_path = r_file;
            ks_pass = resolve_env_key("MEMORIES_RELEASE_STORE_PASSWORD", dotenv);
            if (ks_pass.empty()) ks_pass = resolve_env_key("MCJ_RELEASE_STORE_PASSWORD", dotenv);
            key_alias = resolve_env_key("MEMORIES_RELEASE_KEY_ALIAS", dotenv);
            if (key_alias.empty()) key_alias = resolve_env_key("MCJ_RELEASE_KEY_ALIAS", dotenv);
            key_pass = resolve_env_key("MEMORIES_RELEASE_KEY_PASSWORD", dotenv);
            if (key_pass.empty()) key_pass = resolve_env_key("MCJ_RELEASE_KEY_PASSWORD", dotenv);
            if (key_pass.empty()) key_pass = ks_pass;
        }
    }
    if (ks_path.empty()) {
        ks_path = find_debug_keystore_path();
        ks_pass = "android";
        key_alias = "androiddebugkey";
        key_pass = "android";
    }
    if (ks_path.empty()) {
        // Auto-generate debug.keystore if missing!
        fs::path gen_ks = fs::path(get_cache_dir()) / "debug.keystore";
        if (!fs::is_regular_file(gen_ks, ec)) {
            std::string klog;
            std::string keytool_bin = (fs::path(jh) / "bin/keytool").string();
            if (!fs::is_regular_file(keytool_bin, ec)) keytool_bin = "keytool";
            run_cmd_capture(java_env_prefix + "\"" + keytool_bin + "\" -genkeypair -v -keystore \"" + gen_ks.string() +
                            "\" -storepass android -alias androiddebugkey -keypass android "
                            "-keyalg RSA -keysize 2048 -validity 10000 -dname \"CN=Android Debug,O=Android,C=US\"", klog);
        }
        if (fs::is_regular_file(gen_ks, ec)) ks_path = gen_ks.string();
    }
    if (ks_path.empty()) {
        err_out = "No signing keystore available (debug.keystore missing and keytool failed)";
        return false;
    }

    fs::path final_apk = fs::absolute(apk_out);
    if (final_apk.has_parent_path()) fs::create_directories(final_apk.parent_path(), ec);

    std::string slog, serr;
    std::string v1_flag = (cfg.min_sdk >= 24) ? " --v1-signing-enabled false" : "";
    std::string sign_args = "sign" + v1_flag + " --v4-signing-enabled false --ks \"" + ks_path +
                            "\" --ks-pass \"pass:" + ks_pass + "\" --key-pass \"pass:" + key_pass +
                            "\" --ks-key-alias \"" + key_alias + "\" --out \"" + final_apk.string() +
                            "\" \"" + aligned_apk.string() + "\"";
    std::string sign_cmd = java_env_prefix + "\"" + apksigner + "\" " + sign_args;
    if (!run_sdk_tool_aot_or_jvm("apksigner", apksigner_jar, "com.android.apksigner.ApkSignerTool", "none",
                                 sign_args, sign_cmd, 60, /*auto_compile=*/true, quiet, slog, serr)) {
        err_out = "apksigner failed:\n" + serr;
        return false;
    }
    return true;
}

namespace {

inline uint16_t rd_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rd_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void wr_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

inline void wr_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

inline void push_u16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

inline void push_u32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

bool deflate_raw(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
    uLong bound = deflateBound(&zs, static_cast<uLong>(len));
    out.resize(bound);
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
    zs.avail_in = static_cast<uInt>(len);
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = deflate(&zs, Z_FINISH);
    size_t produced = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) return false;
    out.resize(produced);
    return true;
}

bool inflate_raw(const uint8_t* src, size_t src_len, size_t expected_len, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK) return false;
    out.resize(expected_len);
    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
    zs.avail_in = static_cast<uInt>(src_len);
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = inflate(&zs, Z_FINISH);
    size_t produced = zs.total_out;
    inflateEnd(&zs);
    if (rc != Z_STREAM_END) return false;
    out.resize(produced);
    return true;
}

std::string decode_axml_pool_string(const uint8_t* blob, size_t blob_len, size_t off, bool is_utf8) {
    if (off >= blob_len) return "";
    if (is_utf8) {
        uint8_t b0 = blob[off];
        off += (b0 & 0x80) ? 2 : 1;
        if (off >= blob_len) return "";
        size_t blen = 0;
        uint8_t b1 = blob[off];
        if (b1 & 0x80) {
            if (off + 1 >= blob_len) return "";
            blen = ((static_cast<size_t>(b1 & 0x7F) << 8) | blob[off + 1]);
            off += 2;
        } else {
            blen = b1;
            off += 1;
        }
        if (off + blen > blob_len) return "";
        return std::string(reinterpret_cast<const char*>(blob + off), blen);
    }
    if (off + 2 > blob_len) return "";
    uint16_t c0 = rd_u16(blob + off);
    size_t clen = 0;
    if (c0 & 0x8000) {
        if (off + 4 > blob_len) return "";
        uint16_t c1 = rd_u16(blob + off + 2);
        clen = (static_cast<size_t>(c0 & 0x7FFF) << 16) | c1;
        off += 4;
    } else {
        clen = c0;
        off += 2;
    }
    if (off + clen * 2 > blob_len) return "";
    std::string s;
    s.reserve(clen);
    for (size_t i = 0; i < clen; ++i) {
        uint16_t ch = rd_u16(blob + off + i * 2);
        if (ch < 0x80) {
            s.push_back(static_cast<char>(ch));
        } else if (ch < 0x800) {
            s.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            s.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else {
            s.push_back(static_cast<char>(0xE0 | (ch >> 12)));
            s.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
            s.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        }
    }
    return s;
}

std::vector<uint8_t> encode_axml_pool_string(const std::string& s, bool is_utf8) {
    std::vector<uint8_t> out;
    if (is_utf8) {
        auto push_len = [&](size_t n) {
            if (n < 0x80) {
                out.push_back(static_cast<uint8_t>(n));
            } else {
                out.push_back(static_cast<uint8_t>(((n >> 8) & 0x7F) | 0x80));
                out.push_back(static_cast<uint8_t>(n & 0xFF));
            }
        };
        // ASCII / UTF-8 character count (version names are ASCII, count code points properly anyway)
        size_t chars = 0;
        for (unsigned char c : s) {
            if ((c & 0xC0) != 0x80) ++chars;
        }
        push_len(chars);
        push_len(s.size());
        out.insert(out.end(), s.begin(), s.end());
        out.push_back(0);
        return out;
    }
    // UTF-16LE (version names are BMP ASCII/UTF-8)
    std::vector<uint16_t> u16;
    u16.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        if (c < 0x80) { i += 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0F) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3F);
            i += 3;
        } else {
            i += 1;
        }
        u16.push_back(static_cast<uint16_t>(cp));
    }
    if (u16.size() < 0x8000) {
        push_u16(out, static_cast<uint16_t>(u16.size()));
    } else {
        push_u16(out, static_cast<uint16_t>(((u16.size() >> 16) & 0x7FFF) | 0x8000));
        push_u16(out, static_cast<uint16_t>(u16.size() & 0xFFFF));
    }
    for (uint16_t ch : u16) push_u16(out, ch);
    push_u16(out, 0);
    return out;
}

bool patch_axml_version(const std::vector<uint8_t>& axml,
                        int version_code,
                        const std::string& version_name,
                        std::vector<uint8_t>& out,
                        std::string& err_out) {
    if (version_code <= 0 && version_name.empty()) {
        out = axml;
        return true;
    }
    if (axml.size() < 36) {
        err_out = "AndroidManifest.xml is too small to be valid AXML";
        return false;
    }
    uint16_t root_type = rd_u16(axml.data());
    uint16_t root_hdr = rd_u16(axml.data() + 2);
    if (root_type != 0x0003 || root_hdr != 8) {
        err_out = "AndroidManifest.xml is not valid Android binary XML (AXML)";
        return false;
    }
    size_t sp_off = root_hdr;
    uint16_t sp_type = rd_u16(axml.data() + sp_off);
    uint16_t sp_hdr = rd_u16(axml.data() + sp_off + 2);
    uint32_t sp_size = rd_u32(axml.data() + sp_off + 4);
    if (sp_type != 0x0001 || sp_off + sp_size > axml.size() || sp_hdr < 28) {
        err_out = "AndroidManifest.xml missing valid ResStringPool";
        return false;
    }
    uint32_t string_count = rd_u32(axml.data() + sp_off + 8);
    uint32_t style_count = rd_u32(axml.data() + sp_off + 12);
    uint32_t flags = rd_u32(axml.data() + sp_off + 16);
    uint32_t strings_start = rd_u32(axml.data() + sp_off + 20);
    uint32_t styles_start = rd_u32(axml.data() + sp_off + 24);
    bool is_utf8 = (flags & (1u << 8)) != 0;

    size_t offsets_pos = sp_off + sp_hdr;
    if (offsets_pos + static_cast<size_t>(string_count + style_count) * 4 > sp_off + sp_size) {
        err_out = "Corrupt AXML string pool offsets";
        return false;
    }
    std::vector<uint32_t> str_offsets(string_count);
    for (uint32_t i = 0; i < string_count; ++i) {
        str_offsets[i] = rd_u32(axml.data() + offsets_pos + i * 4);
    }
    size_t style_offsets_pos = offsets_pos + static_cast<size_t>(string_count) * 4;
    size_t style_offsets_len = static_cast<size_t>(style_count) * 4;

    size_t strings_abs = sp_off + strings_start;
    size_t strings_end = (style_count > 0 && styles_start > 0) ? (sp_off + styles_start) : (sp_off + sp_size);
    if (strings_abs > strings_end || strings_end > sp_off + sp_size) {
        err_out = "Corrupt AXML string pool data bounds";
        return false;
    }
    const uint8_t* strings_blob = axml.data() + strings_abs;
    size_t strings_blob_len = strings_end - strings_abs;
    const uint8_t* styles_blob = axml.data() + strings_end;
    size_t styles_blob_len = (sp_off + sp_size) - strings_end;

    std::vector<uint8_t> sp_chunk;
    int64_t new_vname_idx = -1;
    if (!version_name.empty()) {
        for (uint32_t i = 0; i < string_count; ++i) {
            if (decode_axml_pool_string(strings_blob, strings_blob_len, str_offsets[i], is_utf8) == version_name) {
                new_vname_idx = static_cast<int64_t>(i);
                break;
            }
        }
        if (new_vname_idx < 0) {
            new_vname_idx = static_cast<int64_t>(string_count);
            std::vector<uint8_t> enc = encode_axml_pool_string(version_name, is_utf8);
            uint32_t new_str_off = static_cast<uint32_t>(strings_blob_len);
            std::vector<uint8_t> new_strings_blob(strings_blob, strings_blob + strings_blob_len);
            new_strings_blob.insert(new_strings_blob.end(), enc.begin(), enc.end());
            while (new_strings_blob.size() % 4 != 0) new_strings_blob.push_back(0);

            uint32_t new_string_count = string_count + 1;
            uint32_t new_strings_start = static_cast<uint32_t>(sp_hdr + (new_string_count + style_count) * 4);
            uint32_t new_styles_start = (style_count > 0 && styles_start > 0)
                ? static_cast<uint32_t>(new_strings_start + new_strings_blob.size()) : 0;
            uint32_t new_sp_size = static_cast<uint32_t>(
                new_strings_start + new_strings_blob.size() + styles_blob_len);

            sp_chunk.reserve(new_sp_size);
            push_u16(sp_chunk, 0x0001);
            push_u16(sp_chunk, sp_hdr);
            push_u32(sp_chunk, new_sp_size);
            push_u32(sp_chunk, new_string_count);
            push_u32(sp_chunk, style_count);
            push_u32(sp_chunk, flags);
            push_u32(sp_chunk, new_strings_start);
            push_u32(sp_chunk, new_styles_start);
            for (size_t z = 28; z < sp_hdr; ++z) sp_chunk.push_back(axml[sp_off + z]);
            for (uint32_t off : str_offsets) push_u32(sp_chunk, off);
            push_u32(sp_chunk, new_str_off);
            if (style_offsets_len > 0) {
                sp_chunk.insert(sp_chunk.end(),
                                axml.begin() + static_cast<ptrdiff_t>(style_offsets_pos),
                                axml.begin() + static_cast<ptrdiff_t>(style_offsets_pos + style_offsets_len));
            }
            sp_chunk.insert(sp_chunk.end(), new_strings_blob.begin(), new_strings_blob.end());
            if (styles_blob_len > 0) {
                sp_chunk.insert(sp_chunk.end(), styles_blob, styles_blob + styles_blob_len);
            }
        } else {
            sp_chunk.assign(axml.begin() + static_cast<ptrdiff_t>(sp_off),
                            axml.begin() + static_cast<ptrdiff_t>(sp_off + sp_size));
        }
    } else {
        sp_chunk.assign(axml.begin() + static_cast<ptrdiff_t>(sp_off),
                        axml.begin() + static_cast<ptrdiff_t>(sp_off + sp_size));
    }

    std::vector<uint8_t> tail(axml.begin() + static_cast<ptrdiff_t>(sp_off + sp_size), axml.end());
    std::vector<uint32_t> res_map;
    bool patched_vc = false;
    bool patched_vn = false;

    for (size_t pos = 0; pos + 8 <= tail.size();) {
        uint16_t ctype = rd_u16(tail.data() + pos);
        uint16_t chdr = rd_u16(tail.data() + pos + 2);
        uint32_t csize = rd_u32(tail.data() + pos + 4);
        if (csize < 8 || pos + csize > tail.size()) break;
        if (ctype == 0x0180) {
            size_t cnt = (csize - chdr) / 4;
            res_map.resize(cnt);
            for (size_t i = 0; i < cnt; ++i) res_map[i] = rd_u32(tail.data() + pos + chdr + i * 4);
        } else if (ctype == 0x0102 && pos + chdr + 14 <= tail.size()) {
            size_t ext = pos + chdr;
            uint32_t name_idx = rd_u32(tail.data() + ext + 4);
            uint16_t attr_start = rd_u16(tail.data() + ext + 8);
            uint16_t attr_size = rd_u16(tail.data() + ext + 10);
            uint16_t attr_count = rd_u16(tail.data() + ext + 12);
            std::string elem_name = (name_idx < string_count)
                ? decode_axml_pool_string(strings_blob, strings_blob_len, str_offsets[name_idx], is_utf8)
                : "";
            if (elem_name == "manifest") {
                size_t attr_base = ext + attr_start;
                for (uint16_t i = 0; i < attr_count; ++i) {
                    size_t aoff = attr_base + static_cast<size_t>(i) * attr_size;
                    if (aoff + 20 > tail.size()) break;
                    uint32_t aname_idx = rd_u32(tail.data() + aoff + 4);
                    uint32_t res_id = (aname_idx < res_map.size()) ? res_map[aname_idx] : 0;
                    std::string aname = (aname_idx < string_count)
                        ? decode_axml_pool_string(strings_blob, strings_blob_len, str_offsets[aname_idx], is_utf8)
                        : "";
                    if (version_code > 0 && (res_id == 0x0101021Bu || aname == "versionCode")) {
                        wr_u32(tail.data() + aoff + 8, 0xFFFFFFFFu);
                        wr_u16(tail.data() + aoff + 12, 8);
                        tail[aoff + 14] = 0;
                        tail[aoff + 15] = 0x10; // TYPE_INT_DEC
                        wr_u32(tail.data() + aoff + 16, static_cast<uint32_t>(version_code));
                        patched_vc = true;
                    } else if (new_vname_idx >= 0 && (res_id == 0x0101021Cu || aname == "versionName")) {
                        uint32_t idx32 = static_cast<uint32_t>(new_vname_idx);
                        wr_u32(tail.data() + aoff + 8, idx32);
                        wr_u16(tail.data() + aoff + 12, 8);
                        tail[aoff + 14] = 0;
                        tail[aoff + 15] = 0x03; // TYPE_STRING
                        wr_u32(tail.data() + aoff + 16, idx32);
                        patched_vn = true;
                    }
                }
                break;
            }
        }
        pos += csize;
    }

    if (version_code > 0 && !patched_vc) {
        err_out = "Could not find android:versionCode in AndroidManifest.xml";
        return false;
    }
    if (!version_name.empty() && !patched_vn) {
        err_out = "Could not find android:versionName in AndroidManifest.xml";
        return false;
    }

    uint32_t total_size = static_cast<uint32_t>(8 + sp_chunk.size() + tail.size());
    out.clear();
    out.reserve(total_size);
    push_u16(out, 0x0003);
    push_u16(out, 8);
    push_u32(out, total_size);
    out.insert(out.end(), sp_chunk.begin(), sp_chunk.end());
    out.insert(out.end(), tail.begin(), tail.end());
    return true;
}

bool is_v1_sig_entry(const std::string& name) {
    if (!starts_with(name, "META-INF/")) return false;
    std::string base = name.substr(9);
    if (base.find('/') != std::string::npos) return false;
    std::string up = base;
    for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return up == "MANIFEST.MF" || ends_with(up, ".SF") || ends_with(up, ".RSA") ||
           ends_with(up, ".DSA") || ends_with(up, ".EC");
}

uint16_t default_repack_compress_method(const std::string& apk_path) {
    if (apk_path == "assets/index.android.bundle" || apk_path == "resources.arsc") return 0;
    std::string ext = fs::path(apk_path).extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const std::unordered_set<std::string> kStoredExts = {
        ".so", ".arsc", ".tflite", ".lite", ".task", ".model", ".pb", ".onnx",
        ".ogg", ".mp3", ".wav", ".flac", ".aac", ".m4a", ".mp4", ".webm",
        ".png", ".jpg", ".jpeg", ".webp", ".gif", ".prof", ".profm"
    };
    return kStoredExts.count(ext) ? 0 : 8;
}

struct ZipOutRecord {
    std::string name;
    uint16_t method = 0;
    uint32_t crc = 0;
    uint32_t comp_size = 0;
    uint32_t uncomp_size = 0;
    uint32_t lfh_offset = 0;
};

bool write_zip_entry(FILE* fp,
                     uint64_t& cursor,
                     std::vector<ZipOutRecord>& cd,
                     const std::string& name,
                     uint16_t method,
                     uint32_t crc,
                     uint32_t uncomp_size,
                     const uint8_t* payload,
                     size_t payload_size) {
    if (cursor > 0xFFFFFFFFull || payload_size > 0xFFFFFFFFull) return false;
    uint8_t lfh[30];
    std::memset(lfh, 0, sizeof(lfh));
    wr_u32(lfh + 0, 0x04034b50u);
    wr_u16(lfh + 4, 20);
    wr_u16(lfh + 6, 0x0800); // UTF-8 filename flag
    wr_u16(lfh + 8, method);
    wr_u32(lfh + 14, crc);
    wr_u32(lfh + 18, static_cast<uint32_t>(payload_size));
    wr_u32(lfh + 22, uncomp_size);
    wr_u16(lfh + 26, static_cast<uint16_t>(name.size()));
    wr_u16(lfh + 28, 0);

    ZipOutRecord rec;
    rec.name = name;
    rec.method = method;
    rec.crc = crc;
    rec.comp_size = static_cast<uint32_t>(payload_size);
    rec.uncomp_size = uncomp_size;
    rec.lfh_offset = static_cast<uint32_t>(cursor);

    if (std::fwrite(lfh, 1, sizeof(lfh), fp) != sizeof(lfh)) return false;
    if (!name.empty() && std::fwrite(name.data(), 1, name.size(), fp) != name.size()) return false;
    if (payload_size > 0 && std::fwrite(payload, 1, payload_size, fp) != payload_size) return false;
    cursor += sizeof(lfh) + name.size() + payload_size;
    cd.push_back(std::move(rec));
    return true;
}

bool write_zip_entry_uncompressed(FILE* fp,
                                  uint64_t& cursor,
                                  std::vector<ZipOutRecord>& cd,
                                  const std::string& name,
                                  uint16_t method,
                                  const uint8_t* raw,
                                  size_t raw_size) {
    uint32_t crc = static_cast<uint32_t>(::crc32(0u, reinterpret_cast<const Bytef*>(raw), static_cast<uInt>(raw_size)));
    if (method == 8) {
        std::vector<uint8_t> comp;
        if (!deflate_raw(raw, raw_size, comp)) return false;
        return write_zip_entry(fp, cursor, cd, name, 8, crc, static_cast<uint32_t>(raw_size),
                               comp.data(), comp.size());
    }
    return write_zip_entry(fp, cursor, cd, name, 0, crc, static_cast<uint32_t>(raw_size),
                           raw, raw_size);
}

bool finish_zip(FILE* fp, uint64_t cursor, const std::vector<ZipOutRecord>& cd) {
    if (cursor > 0xFFFFFFFFull || cd.size() > 0xFFFFu) return false;
    uint64_t cd_start = cursor;
    for (const auto& r : cd) {
        uint8_t hdr[46];
        std::memset(hdr, 0, sizeof(hdr));
        wr_u32(hdr + 0, 0x02014b50u);
        wr_u16(hdr + 4, 20);
        wr_u16(hdr + 6, 20);
        wr_u16(hdr + 8, 0x0800);
        wr_u16(hdr + 10, r.method);
        wr_u32(hdr + 16, r.crc);
        wr_u32(hdr + 20, r.comp_size);
        wr_u32(hdr + 24, r.uncomp_size);
        wr_u16(hdr + 28, static_cast<uint16_t>(r.name.size()));
        wr_u32(hdr + 42, r.lfh_offset);
        if (std::fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) return false;
        if (!r.name.empty() && std::fwrite(r.name.data(), 1, r.name.size(), fp) != r.name.size()) return false;
        cursor += sizeof(hdr) + r.name.size();
    }
    uint64_t cd_size = cursor - cd_start;
    if (cd_size > 0xFFFFFFFFull) return false;
    uint8_t eocd[22];
    std::memset(eocd, 0, sizeof(eocd));
    wr_u32(eocd + 0, 0x06054b50u);
    wr_u16(eocd + 8, static_cast<uint16_t>(cd.size()));
    wr_u16(eocd + 10, static_cast<uint16_t>(cd.size()));
    wr_u32(eocd + 12, static_cast<uint32_t>(cd_size));
    wr_u32(eocd + 16, static_cast<uint32_t>(cd_start));
    return std::fwrite(eocd, 1, sizeof(eocd), fp) == sizeof(eocd);
}

} // namespace

bool repack_apk(const ApkRepackOptions& opts, std::string& err_out) {
    Timer t_total;
    std::error_code ec;
    if (opts.base_apk.empty() || !fs::is_regular_file(opts.base_apk, ec)) {
        err_out = "Base APK not found: " + opts.base_apk;
        return false;
    }
    if (opts.out_apk.empty()) {
        err_out = "Missing output APK path (-o <out.apk>)";
        return false;
    }

    std::string sdk_dir = opts.sdk_dir.empty() ? detect_android_sdk() : opts.sdk_dir;
    std::string bt_dir = find_build_tools_dir(sdk_dir);
    if (bt_dir.empty()) {
        err_out = "Android SDK build-tools not found (set ANDROID_HOME)";
        return false;
    }
    std::string zipalign = bt_dir + "/zipalign";
    std::string apksigner = bt_dir + "/apksigner";
    std::string apksigner_jar = bt_dir + "/lib/apksigner.jar";

    // Read base APK bytes
    std::vector<uint8_t> base_buf;
    if (!read_file_bytes(opts.base_apk, base_buf) || base_buf.size() < 22) {
        err_out = "Failed to read base APK: " + opts.base_apk;
        return false;
    }

    // Locate EOCD
    size_t min_eocd = (base_buf.size() > 65557) ? (base_buf.size() - 65557) : 0;
    size_t eocd_pos = std::string::npos;
    for (size_t p = base_buf.size() - 22;; --p) {
        if (rd_u32(base_buf.data() + p) == 0x06054b50u) {
            eocd_pos = p;
            break;
        }
        if (p == min_eocd) break;
    }
    if (eocd_pos == std::string::npos) {
        err_out = "Base APK is not a valid ZIP archive: " + opts.base_apk;
        return false;
    }
    uint16_t cd_count = rd_u16(base_buf.data() + eocd_pos + 10);
    uint32_t cd_size = rd_u32(base_buf.data() + eocd_pos + 12);
    uint32_t cd_offset = rd_u32(base_buf.data() + eocd_pos + 16);
    if (static_cast<uint64_t>(cd_offset) + cd_size > base_buf.size()) {
        err_out = "Corrupt ZIP central directory in base APK";
        return false;
    }

    std::unordered_set<std::string> abi_allow(opts.abi_filters.begin(), opts.abi_filters.end());
    std::unordered_map<std::string, ApkRepackReplace> replace_map;
    for (const auto& r : opts.replace_files) replace_map[r.apk_path] = r;

    std::vector<std::pair<std::string, std::string>> dir_repls;
    for (const auto& dr : opts.replace_dirs) {
        std::string pfx = dr.first;
        while (!pfx.empty() && pfx.front() == '/') pfx.erase(pfx.begin());
        while (!pfx.empty() && pfx.back() == '/') pfx.pop_back();
        if (!pfx.empty()) pfx.push_back('/');
        dir_repls.emplace_back(std::move(pfx), dr.second);
    }

    fs::path tmp_dir = fs::temp_directory_path(ec) / ("mcj-repack-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);
    struct TmpGuard {
        fs::path p;
        ~TmpGuard() { std::error_code e; fs::remove_all(p, e); }
    } tmp_guard{tmp_dir};

    fs::path unsigned_apk = tmp_dir / "unsigned.apk";
    fs::path aligned_apk = tmp_dir / "aligned.apk";

    FILE* fp = std::fopen(unsigned_apk.c_str(), "wb");
    if (!fp) {
        err_out = "Failed to open temporary APK for writing: " + unsigned_apk.string();
        return false;
    }
    static thread_local std::vector<char> io_buf(1 << 20);
    std::setvbuf(fp, io_buf.data(), _IOFBF, io_buf.size());

    uint64_t cursor = 0;
    std::vector<ZipOutRecord> out_cd;
    std::unordered_set<std::string> written;
    std::unordered_map<std::string, uint16_t> orig_methods;
    bool zip_ok = true;

    size_t pos = cd_offset;
    for (uint16_t i = 0; i < cd_count && pos + 46 <= cd_offset + cd_size; ++i) {
        if (rd_u32(base_buf.data() + pos) != 0x02014b50u) {
            err_out = "Corrupt ZIP central directory entry";
            zip_ok = false;
            break;
        }
        uint16_t method = rd_u16(base_buf.data() + pos + 10);
        uint32_t crc = rd_u32(base_buf.data() + pos + 16);
        uint32_t comp_sz = rd_u32(base_buf.data() + pos + 20);
        uint32_t uncomp_sz = rd_u32(base_buf.data() + pos + 24);
        uint16_t name_len = rd_u16(base_buf.data() + pos + 28);
        uint16_t extra_len = rd_u16(base_buf.data() + pos + 30);
        uint16_t comment_len = rd_u16(base_buf.data() + pos + 32);
        uint32_t lfh_off = rd_u32(base_buf.data() + pos + 42);
        if (pos + 46 + name_len + extra_len + comment_len > base_buf.size()) {
            err_out = "Truncated ZIP central directory entry";
            zip_ok = false;
            break;
        }
        std::string name(reinterpret_cast<const char*>(base_buf.data() + pos + 46), name_len);
        pos += 46 + name_len + extra_len + comment_len;

        if (name.empty() || name.back() == '/' || is_v1_sig_entry(name)) continue;
        orig_methods[name] = method;

        if (!abi_allow.empty() && starts_with(name, "lib/")) {
            size_t s1 = name.find('/', 4);
            if (s1 != std::string::npos) {
                std::string abi = name.substr(4, s1 - 4);
                if (!abi_allow.count(abi)) continue;
            }
        }

        bool in_dir_repl = false;
        for (const auto& dr : dir_repls) {
            if (starts_with(name, dr.first)) { in_dir_repl = true; break; }
        }
        if (in_dir_repl) continue;

        auto rit = replace_map.find(name);
        if (rit != replace_map.end()) {
            std::vector<uint8_t> data;
            if (!read_file_bytes(rit->second.disk_path, data)) {
                err_out = "Failed to read replacement file: " + rit->second.disk_path;
                zip_ok = false;
                break;
            }
            uint16_t use_method = (rit->second.compress_mode >= 0)
                ? static_cast<uint16_t>(rit->second.compress_mode) : method;
            if (!write_zip_entry_uncompressed(fp, cursor, out_cd, name, use_method, data.data(), data.size())) {
                err_out = "Failed to write replaced APK entry: " + name;
                zip_ok = false;
                break;
            }
            written.insert(name);
            continue;
        }

        if (lfh_off + 30 > base_buf.size() || rd_u32(base_buf.data() + lfh_off) != 0x04034b50u) {
            err_out = "Corrupt ZIP local header for: " + name;
            zip_ok = false;
            break;
        }
        uint16_t lfh_nlen = rd_u16(base_buf.data() + lfh_off + 26);
        uint16_t lfh_elen = rd_u16(base_buf.data() + lfh_off + 28);
        size_t data_off = static_cast<size_t>(lfh_off) + 30 + lfh_nlen + lfh_elen;
        if (data_off + comp_sz > base_buf.size()) {
            err_out = "Truncated ZIP payload for: " + name;
            zip_ok = false;
            break;
        }

        if (name == "AndroidManifest.xml" && (opts.version_code > 0 || !opts.version_name.empty())) {
            std::vector<uint8_t> raw_manifest;
            if (method == 0) {
                raw_manifest.assign(base_buf.data() + data_off, base_buf.data() + data_off + comp_sz);
            } else if (method == 8) {
                if (!inflate_raw(base_buf.data() + data_off, comp_sz, uncomp_sz, raw_manifest)) {
                    err_out = "Failed to decompress AndroidManifest.xml";
                    zip_ok = false;
                    break;
                }
            } else {
                err_out = "Unsupported compression method on AndroidManifest.xml";
                zip_ok = false;
                break;
            }
            std::vector<uint8_t> patched;
            if (!patch_axml_version(raw_manifest, opts.version_code, opts.version_name, patched, err_out)) {
                zip_ok = false;
                break;
            }
            if (!write_zip_entry_uncompressed(fp, cursor, out_cd, name, method, patched.data(), patched.size())) {
                err_out = "Failed to write patched AndroidManifest.xml";
                zip_ok = false;
                break;
            }
            written.insert(name);
            continue;
        }

        // Fast zero-recompression raw passthrough!
        if (!write_zip_entry(fp, cursor, out_cd, name, method, crc, uncomp_sz,
                             base_buf.data() + data_off, comp_sz)) {
            err_out = "Failed to copy APK entry: " + name;
            zip_ok = false;
            break;
        }
        written.insert(name);
    }

    // Add any new replacement files not already present in base APK
    if (zip_ok) {
        for (const auto& r : opts.replace_files) {
            if (written.count(r.apk_path)) continue;
            if (!abi_allow.empty() && starts_with(r.apk_path, "lib/")) {
                size_t s1 = r.apk_path.find('/', 4);
                if (s1 != std::string::npos && !abi_allow.count(r.apk_path.substr(4, s1 - 4))) continue;
            }
            std::vector<uint8_t> data;
            if (!read_file_bytes(r.disk_path, data)) {
                err_out = "Failed to read replacement file: " + r.disk_path;
                zip_ok = false;
                break;
            }
            uint16_t use_method = (r.compress_mode >= 0)
                ? static_cast<uint16_t>(r.compress_mode)
                : default_repack_compress_method(r.apk_path);
            if (!write_zip_entry_uncompressed(fp, cursor, out_cd, r.apk_path, use_method, data.data(), data.size())) {
                err_out = "Failed to write injected APK entry: " + r.apk_path;
                zip_ok = false;
                break;
            }
            written.insert(r.apk_path);
        }
    }

    // Inject directory replacements
    if (zip_ok) {
        for (const auto& dr : dir_repls) {
            if (!fs::is_directory(dr.second, ec)) {
                err_out = "Replacement directory not found: " + dr.second;
                zip_ok = false;
                break;
            }
            std::vector<fs::path> files;
            for (const auto& entry : fs::recursive_directory_iterator(dr.second, ec)) {
                if (entry.is_regular_file(ec)) files.push_back(entry.path());
            }
            std::sort(files.begin(), files.end());
            for (const auto& f : files) {
                std::string rel = fs::relative(f, dr.second, ec).generic_string();
                std::string apk_p = dr.first + rel;
                std::vector<uint8_t> data;
                if (!read_file_bytes(f.string(), data)) {
                    err_out = "Failed to read asset file: " + f.string();
                    zip_ok = false;
                    break;
                }
                auto omit = orig_methods.find(apk_p);
                uint16_t use_method = (omit != orig_methods.end())
                    ? omit->second : default_repack_compress_method(apk_p);
                if (!write_zip_entry_uncompressed(fp, cursor, out_cd, apk_p, use_method, data.data(), data.size())) {
                    err_out = "Failed to write directory entry: " + apk_p;
                    zip_ok = false;
                    break;
                }
                written.insert(apk_p);
            }
            if (!zip_ok) break;
        }
    }

    if (zip_ok && !finish_zip(fp, cursor, out_cd)) {
        err_out = "Failed to finalize temporary unsigned APK";
        zip_ok = false;
    }
    std::fclose(fp);
    if (!zip_ok) return false;

    // 16 KiB page alignment
    std::string alog;
    if (!run_zipalign_16k(zipalign, unsigned_apk.string(), aligned_apk.string(), alog)) {
        err_out = "zipalign failed:\n" + alog;
        return false;
    }

    // Resolve signing keystore
    std::string jh = detect_java_home();
    std::string java_env_prefix = jh.empty() ? ""
        : ("JAVA_HOME=\"" + jh + "\" PATH=\"" + jh + "/bin:$PATH\" ");

    std::string ks_path = opts.keystore_path;
    std::string ks_pass = opts.keystore_pass;
    std::string key_alias = opts.key_alias;
    std::string key_pass = opts.key_pass;
    if (ks_path.empty()) {
        ks_path = find_debug_keystore_path();
        ks_pass = "android";
        key_alias = "androiddebugkey";
        key_pass = "android";
    } else {
        if (ks_pass.empty()) ks_pass = "android";
        if (key_alias.empty()) key_alias = "androiddebugkey";
        if (key_pass.empty()) key_pass = ks_pass;
    }
    if (ks_path.empty()) {
        fs::path gen_ks = fs::path(get_cache_dir()) / "debug.keystore";
        if (!fs::is_regular_file(gen_ks, ec)) {
            std::string klog;
            std::string keytool_bin = (fs::path(jh) / "bin/keytool").string();
            if (!fs::is_regular_file(keytool_bin, ec)) keytool_bin = "keytool";
            run_cmd_capture(java_env_prefix + "\"" + keytool_bin + "\" -genkeypair -v -keystore \"" + gen_ks.string() +
                            "\" -storepass android -alias androiddebugkey -keypass android "
                            "-keyalg RSA -keysize 2048 -validity 10000 -dname \"CN=Android Debug,O=Android,C=US\"", klog);
        }
        if (fs::is_regular_file(gen_ks, ec)) ks_path = gen_ks.string();
    }
    if (ks_path.empty()) {
        err_out = "No signing keystore available";
        return false;
    }

    fs::path final_apk = fs::absolute(opts.out_apk);
    if (final_apk.has_parent_path()) fs::create_directories(final_apk.parent_path(), ec);

    const char* prev_njf = std::getenv("MCJ_NO_JAVA_FALLBACK");
    std::string saved_njf = prev_njf ? prev_njf : "";
    bool had_njf = (prev_njf != nullptr);
    if (opts.no_java_fallback) ::setenv("MCJ_NO_JAVA_FALLBACK", "1", 1);

    std::string slog, serr;
    std::string v1_flag = (opts.min_sdk >= 24) ? " --v1-signing-enabled false" : "";
    std::string sign_args = "sign" + v1_flag + " --v4-signing-enabled false --ks \"" + ks_path +
                            "\" --ks-pass \"pass:" + ks_pass + "\" --key-pass \"pass:" + key_pass +
                            "\" --ks-key-alias \"" + key_alias + "\" --out \"" + final_apk.string() +
                            "\" \"" + aligned_apk.string() + "\"";
    std::string sign_cmd = java_env_prefix + "\"" + apksigner + "\" " + sign_args;
    bool sign_ok = run_sdk_tool_aot_or_jvm("apksigner", apksigner_jar, "com.android.apksigner.ApkSignerTool", "none",
                                           sign_args, sign_cmd, 60, /*auto_compile=*/true, opts.quiet, slog, serr);
    if (opts.no_java_fallback) {
        if (had_njf) ::setenv("MCJ_NO_JAVA_FALLBACK", saved_njf.c_str(), 1);
        else ::unsetenv("MCJ_NO_JAVA_FALLBACK");
    }
    if (!sign_ok) {
        err_out = "apksigner failed:\n" + serr;
        return false;
    }

    if (!opts.quiet) {
        uint64_t out_sz = fs::file_size(final_apk, ec);
        std::cout << "[mcj repack] " << out_cd.size() << " entries -> " << final_apk.string()
                  << " (" << (out_sz / (1024.0 * 1024.0)) << " MiB) in "
                  << t_total.elapsed_ms() << " ms" << std::endl;
    }
    return true;
}

} // namespace mcj
