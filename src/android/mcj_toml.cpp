#include "android/mcj_toml.h"
#include "common/util.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;

namespace mcj {

namespace {

std::string trim(std::string s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// Strip TOML inline comment (# ...) outside quotes
std::string strip_toml_comment(const std::string& line) {
    bool in_dq = false, in_sq = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '\\' && in_dq && i + 1 < line.size()) { ++i; continue; }
        if (c == '"' && !in_sq) in_dq = !in_dq;
        else if (c == '\'' && !in_dq) in_sq = !in_sq;
        else if (c == '#' && !in_dq && !in_sq) return line.substr(0, i);
    }
    return line;
}

std::string unquote_toml_string(const std::string& raw) {
    std::string s = trim(raw);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        std::string out;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\\' && i + 2 < s.size()) {
                char n = s[++i];
                if (n == 'n') out.push_back('\n');
                else if (n == 't') out.push_back('\t');
                else if (n == 'r') out.push_back('\r');
                else out.push_back(n);
            } else {
                out.push_back(s[i]);
            }
        }
        return out;
    }
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

std::vector<std::string> parse_toml_string_array(const std::string& raw) {
    std::vector<std::string> res;
    size_t i = 0;
    while (i < raw.size() && raw[i] != '[') ++i;
    if (i < raw.size() && raw[i] == '[') ++i;
    while (i < raw.size()) {
        while (i < raw.size() && (std::isspace(static_cast<unsigned char>(raw[i])) || raw[i] == ',')) ++i;
        if (i >= raw.size() || raw[i] == ']') break;
        if (raw[i] == '"' || raw[i] == '\'') {
            char q = raw[i++];
            std::string item;
            while (i < raw.size() && raw[i] != q) {
                if (q == '"' && raw[i] == '\\' && i + 1 < raw.size()) {
                    char n = raw[++i];
                    if (n == 'n') item.push_back('\n');
                    else if (n == 't') item.push_back('\t');
                    else item.push_back(n);
                } else {
                    item.push_back(raw[i]);
                }
                ++i;
            }
            if (i < raw.size() && raw[i] == q) ++i;
            res.push_back(std::move(item));
        } else {
            size_t st = i;
            while (i < raw.size() && raw[i] != ',' && raw[i] != ']') ++i;
            std::string tok = trim(raw.substr(st, i - st));
            if (!tok.empty()) res.push_back(std::move(tok));
        }
    }
    return res;
}

bool parse_toml_bool(const std::string& raw, bool def) {
    std::string v = trim(raw);
    if (v == "true") return true;
    if (v == "false") return false;
    return def;
}

std::string java_escape_string(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

int run_git_rev_count(const fs::path& project_dir) {
    std::string cmd = "git -C \"" + project_dir.string() + "\" rev-list --count HEAD 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return 0;
    char buf[64] = {};
    std::string out;
    while (fgets(buf, sizeof(buf), p)) out += buf;
    int rc = pclose(p);
    if (rc != 0) return 0;
    return std::atoi(trim(out).c_str());
}

} // namespace

McjProjectConfig load_project_config(const fs::path& project_dir) {
    McjProjectConfig cfg;
    std::string toml_text;
    if (read_file_string((project_dir / "mcj.toml").string(), toml_text)) {
        cfg.from_toml = true;
        cfg.raw_toml_content = toml_text;

        std::istringstream iss(toml_text);
        std::string line;
        std::string section;

        while (std::getline(iss, line)) {
            std::string clean = trim(strip_toml_comment(line));
            if (clean.empty()) continue;

            if (clean.front() == '[' && clean.back() == ']') {
                section = trim(clean.substr(1, clean.size() - 2));
                continue;
            }

            auto eq = clean.find('=');
            if (eq == std::string::npos) continue;
            std::string key = trim(clean.substr(0, eq));
            std::string val = trim(clean.substr(eq + 1));

            // Multi-line array accumulation if '[' is not closed on this line
            if (!val.empty() && val.front() == '[') {
                int brackets = 0;
                bool in_q = false;
                char qc = 0;
                auto count_brackets = [&](const std::string& s) {
                    for (size_t i = 0; i < s.size(); ++i) {
                        char c = s[i];
                        if (in_q) {
                            if (qc == '"' && c == '\\' && i + 1 < s.size()) { ++i; continue; }
                            if (c == qc) in_q = false;
                        } else {
                            if (c == '"' || c == '\'') { in_q = true; qc = c; }
                            else if (c == '[') ++brackets;
                            else if (c == ']') --brackets;
                        }
                    }
                };
                count_brackets(val);
                std::string next_line;
                while (brackets > 0 && std::getline(iss, next_line)) {
                    std::string nc = trim(strip_toml_comment(next_line));
                    if (nc.empty()) continue;
                    val += " " + nc;
                    count_brackets(nc);
                }
            }

            if (section == "project") {
                if (key == "name") cfg.name = unquote_toml_string(val);
                else if (key == "application_id") cfg.application_id = unquote_toml_string(val);
                else if (key == "namespace") cfg.namespace_pkg = unquote_toml_string(val);
                else if (key == "compile_sdk") cfg.compile_sdk = std::atoi(val.c_str());
                else if (key == "min_sdk") cfg.min_sdk = std::atoi(val.c_str());
                else if (key == "target_sdk") cfg.target_sdk = std::atoi(val.c_str());
                else if (key == "version_code") cfg.version_code = std::atoi(val.c_str());
                else if (key == "version_name") cfg.version_name = unquote_toml_string(val);
                else if (key == "kotlin_version") cfg.kotlin_version = unquote_toml_string(val);
                else if (key == "jvm_target") cfg.jvm_target = unquote_toml_string(val);
                else if (key == "compose") cfg.has_compose = parse_toml_bool(val, cfg.has_compose);
                else if (key == "serialization") cfg.has_serialization = parse_toml_bool(val, cfg.has_serialization);
                else if (key == "build_config") cfg.build_config = parse_toml_bool(val, cfg.build_config);
                else if (key == "non_transitive_r_class") cfg.non_transitive_r_class = parse_toml_bool(val, cfg.non_transitive_r_class);
                else if (key == "vector_drawables_support_library") cfg.vector_drawables_support_library = parse_toml_bool(val, cfg.vector_drawables_support_library);
            } else if (section == "sources") {
                if (key == "main") cfg.main_src_dirs = parse_toml_string_array(val);
                else if (key == "res") cfg.res_dirs = parse_toml_string_array(val);
                else if (key == "manifest") cfg.manifest_path = unquote_toml_string(val);
                else if (key == "test") cfg.test_src_dirs = parse_toml_string_array(val);
            } else if (section == "release") {
                if (key == "minify") cfg.minify = parse_toml_bool(val, cfg.minify);
                else if (key == "shrink_resources") cfg.shrink_resources = parse_toml_bool(val, cfg.shrink_resources);
                else if (key == "proguard_files") cfg.proguard_files = parse_toml_string_array(val);
            } else if (section == "packaging") {
                if (key == "excludes") cfg.packaging_excludes = parse_toml_string_array(val);
                else if (key == "release_excludes") cfg.release_excludes = parse_toml_string_array(val);
                else if (key == "abi_filters") cfg.abi_filters = parse_toml_string_array(val);
            } else if (section == "build_config") {
                if (!val.empty() && val.front() == '[') {
                    cfg.build_config_fields.push_back({key, parse_toml_string_array(val)});
                } else {
                    cfg.build_config_fields.push_back({key, {unquote_toml_string(val)}});
                }
            } else if (section == "repositories") {
                if (key == "urls") cfg.repo_urls = parse_toml_string_array(val);
            } else if (section == "dependencies") {
                if (key == "boms" || key == "bom") cfg.boms = parse_toml_string_array(val);
                else if (key == "artifacts") cfg.dependencies = parse_toml_string_array(val);
            } else if (section == "debug_dependencies") {
                if (key == "artifacts") cfg.debug_dependencies = parse_toml_string_array(val);
            } else if (section == "test_dependencies") {
                if (key == "artifacts") cfg.test_dependencies = parse_toml_string_array(val);
            }
        }

        if (cfg.application_id.empty()) cfg.application_id = cfg.namespace_pkg;
        if (cfg.namespace_pkg.empty()) cfg.namespace_pkg = cfg.application_id;
        return cfg;
    }

    // Fallback to build.gradle(.kts) for Gradle-based Android repos
    std::string root_gradle;
    if (read_file_string((project_dir / "build.gradle.kts").string(), root_gradle) ||
        read_file_string((project_dir / "build.gradle").string(), root_gradle)) {
        std::smatch sm;
        std::regex kt_re("org\\.jetbrains\\.kotlin\\.android\"\\)\\s*version\\s*\"([0-9.]+)\"");
        if (std::regex_search(root_gradle, sm, kt_re)) cfg.kotlin_version = sm[1];
    }
    std::string app_gradle;
    if (read_file_string((project_dir / "app/build.gradle.kts").string(), app_gradle) ||
        read_file_string((project_dir / "app/build.gradle").string(), app_gradle)) {
        std::smatch sm;
        std::regex sdk_re("compileSdk\\s*=?\\s*([0-9]+)");
        if (std::regex_search(app_gradle, sm, sdk_re)) cfg.compile_sdk = std::atoi(sm[1].str().c_str());
        std::regex min_re("minSdk\\s*=?\\s*([0-9]+)");
        if (std::regex_search(app_gradle, sm, min_re)) cfg.min_sdk = std::atoi(sm[1].str().c_str());
        std::regex tgt_re("targetSdk\\s*=?\\s*([0-9]+)");
        if (std::regex_search(app_gradle, sm, tgt_re)) cfg.target_sdk = std::atoi(sm[1].str().c_str());
        std::regex jvm_re("jvmTarget\\s*=\\s*\"([0-9.]+)\"");
        if (std::regex_search(app_gradle, sm, jvm_re)) cfg.jvm_target = sm[1];
        std::regex ns_re("namespace\\s*=\\s*\"([^\"]+)\"");
        if (std::regex_search(app_gradle, sm, ns_re)) cfg.namespace_pkg = sm[1];
        std::regex appid_re("applicationId\\s*=\\s*\"([^\"]+)\"");
        if (std::regex_search(app_gradle, sm, appid_re)) cfg.application_id = sm[1];
        if (cfg.application_id.empty()) cfg.application_id = cfg.namespace_pkg;

        if (app_gradle.find("plugin.compose") != std::string::npos ||
            app_gradle.find("compose = true") != std::string::npos) {
            cfg.has_compose = true;
        }
        if (app_gradle.find("plugin.serialization") != std::string::npos) {
            cfg.has_serialization = true;
        }
    }
    return cfg;
}

std::unordered_map<std::string, std::string> parse_dotenv_file(const fs::path& dotenv_path) {
    std::unordered_map<std::string, std::string> env_map;
    std::string content;
    if (!read_file_string(dotenv_path.string(), content)) return env_map;

    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        if (starts_with(s, "export ")) s = trim(s.substr(7));
        auto eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(s.substr(0, eq));
        std::string v = trim(s.substr(eq + 1));
        if (k.empty()) continue;

        if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
            v = v.substr(1, v.size() - 2);
        } else {
            // Strip unquoted trailing inline comment
            auto hash = v.find(" #");
            if (hash != std::string::npos) v = trim(v.substr(0, hash));
        }
        env_map[k] = v;
    }
    return env_map;
}

std::string resolve_env_key(
    const std::string& key,
    const std::unordered_map<std::string, std::string>& dotenv) {
    if (const char* ev = std::getenv(key.c_str())) {
        if (*ev) return std::string(ev);
    }
    auto it = dotenv.find(key);
    if (it != dotenv.end() && !it->second.empty()) return it->second;
    return "";
}

VersionStamp resolve_version_stamp(
    const fs::path& project_dir,
    const McjProjectConfig& cfg,
    const std::unordered_map<std::string, std::string>& dotenv,
    bool bump_version,
    int cli_version_code,
    const std::string& cli_version_name) {
    VersionStamp ver;
    ver.version_code = cfg.version_code > 0 ? cfg.version_code : 1;
    ver.version_name = cfg.version_name.empty() ? "1.0.0" : cfg.version_name;

    // Locate persisted monotonic version code file (prefers existing .memories-version-code if present)
    std::error_code ec;
    fs::path vc_file = project_dir / ".memories-version-code";
    if (!fs::is_regular_file(vc_file, ec)) {
        fs::path alt = project_dir / ".mcj-version-code";
        if (fs::is_regular_file(alt, ec)) vc_file = alt;
    }

    int persisted_vc = 0;
    {
        std::string s;
        if (read_file_string(vc_file.string(), s)) {
            persisted_vc = std::atoi(trim(s).c_str());
        }
    }
    if (persisted_vc > ver.version_code) {
        ver.version_code = persisted_vc;
    }

    // Env overrides
    std::string env_vc = resolve_env_key("VERSION_CODE", dotenv);
    if (!env_vc.empty()) {
        int n = std::atoi(env_vc.c_str());
        if (n > 0) ver.version_code = n;
    }
    std::string env_vn = resolve_env_key("VERSION_NAME", dotenv);
    if (!env_vn.empty()) ver.version_name = env_vn;

    // Explicit CLI overrides
    if (cli_version_code > 0) ver.version_code = cli_version_code;
    if (!cli_version_name.empty()) ver.version_name = cli_version_name;

    if (bump_version) {
        int git_cnt = run_git_rev_count(project_dir);
        int next_vc = std::max(git_cnt, std::max(persisted_vc + 1, ver.version_code + 1));
        ver.version_code = next_vc;
        std::string txt = std::to_string(next_vc) + "\n";
        write_file_bytes(vc_file.string(), reinterpret_cast<const uint8_t*>(txt.data()), txt.size());
    }

    return ver;
}

std::string generate_build_config_java(
    const McjProjectConfig& cfg,
    const std::string& variant,
    const VersionStamp& ver,
    const std::unordered_map<std::string, std::string>& dotenv,
    const fs::path& out_generated_dir,
    bool* changed_out) {
    if (changed_out) *changed_out = false;
    if (!cfg.build_config || cfg.namespace_pkg.empty()) return "";

    bool is_debug = (variant != "release");
    std::string app_id = cfg.application_id.empty() ? cfg.namespace_pkg : cfg.application_id;

    std::ostringstream out;
    out << "// Automatically generated by mcj. DO NOT MODIFY.\n";
    out << "package " << cfg.namespace_pkg << ";\n\n";
    out << "public final class BuildConfig {\n";
    out << "  public static final boolean DEBUG = " << (is_debug ? "Boolean.parseBoolean(\"true\")" : "false") << ";\n";
    out << "  public static final String APPLICATION_ID = \"" << java_escape_string(app_id) << "\";\n";
    out << "  public static final String BUILD_TYPE = \"" << java_escape_string(variant) << "\";\n";
    out << "  public static final int VERSION_CODE = " << ver.version_code << ";\n";
    out << "  public static final String VERSION_NAME = \"" << java_escape_string(ver.version_name) << "\";\n";

    for (const auto& field : cfg.build_config_fields) {
        std::string val;
        for (const auto& key : field.second) {
            val = resolve_env_key(key, dotenv);
            if (!val.empty()) break;
        }
        out << "  public static final String " << field.first
            << " = \"" << java_escape_string(val) << "\";\n";
    }
    out << "}\n";

    std::string content = out.str();
    fs::path out_file = out_generated_dir / dot_to_slash(cfg.namespace_pkg) / "BuildConfig.java";

    std::string prev;
    if (read_file_string(out_file.string(), prev) && prev == content) {
        return out_file.string();
    }

    if (!write_file_bytes(out_file.string(), reinterpret_cast<const uint8_t*>(content.data()), content.size())) {
        return "";
    }
    if (changed_out) *changed_out = true;
    return out_file.string();
}

} // namespace mcj
