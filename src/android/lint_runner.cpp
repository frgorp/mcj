#include "android/lint_runner.h"
#include "android/mcj_toml.h"
#include "common/util.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <regex>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace mcj {

namespace {

struct LintIssue {
    std::string severity; // "ERROR" or "WARN"
    std::string id;
    std::string file;
    int line = 0;
    std::string message;
};

std::string find_sdk_lint_bin(const std::string& sdk_dir) {
    if (sdk_dir.empty()) return "";
    std::error_code ec;
    fs::path ct = fs::path(sdk_dir) / "cmdline-tools";
    if (fs::is_directory(ct, ec)) {
        std::vector<std::string> dirs;
        for (const auto& e : fs::directory_iterator(ct, ec)) {
            if (e.is_directory()) dirs.push_back(e.path().string());
        }
        std::sort(dirs.begin(), dirs.end());
        for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
            fs::path cand = fs::path(*it) / "bin/lint";
            if (fs::is_regular_file(cand, ec)) return cand.string();
        }
    }
    return "";
}

int line_number_at(const std::string& text, size_t offset) {
    int ln = 1;
    for (size_t i = 0; i < offset && i < text.size(); ++i) {
        if (text[i] == '\n') ++ln;
    }
    return ln;
}

} // namespace

int run_android_lint(const AndroidLintOptions& opts) {
    Timer t;
    std::error_code ec;
    fs::path proj = fs::canonical(opts.project_dir, ec);
    if (ec || !fs::is_directory(proj)) {
        std::cerr << "mcj lint: invalid project directory: " << opts.project_dir << "\n";
        return 1;
    }

    McjProjectConfig cfg = load_project_config(proj);
    std::string sdk_dir = detect_android_sdk(cfg.compile_sdk, proj.string());
    if (opts.sdk_lint) {
        std::string sdk_lint = find_sdk_lint_bin(sdk_dir);
        if (!sdk_lint.empty()) {
            std::string cmd = "\"" + sdk_lint + "\" \"" + (proj / "app").string() + "\"";
            return std::system(cmd.c_str()) == 0 ? 0 : 1;
        }
    }

    std::vector<LintIssue> issues;

    // 1. Validate mcj.toml / SDK levels
    std::string cfg_file = fs::is_regular_file(proj / "mcj.toml", ec) ? "mcj.toml" : "app/build.gradle.kts";
    if (cfg.min_sdk > cfg.target_sdk) {
        issues.push_back({"ERROR", "SdkVersionOrder", cfg_file, 1,
                          "min_sdk (" + std::to_string(cfg.min_sdk) + ") exceeds target_sdk (" + std::to_string(cfg.target_sdk) + ")"});
    }
    if (cfg.target_sdk > cfg.compile_sdk) {
        issues.push_back({"ERROR", "TargetSdkExceedsCompileSdk", cfg_file, 1,
                          "target_sdk (" + std::to_string(cfg.target_sdk) + ") exceeds compile_sdk (" + std::to_string(cfg.compile_sdk) + ")"});
    }
    if (cfg.target_sdk < 33) {
        issues.push_back({"WARN", "ExpiredTargetSdkVersion", cfg_file, 1,
                          "target_sdk (" + std::to_string(cfg.target_sdk) + ") is below Google Play minimum (33+)"});
    }
    if (cfg.namespace_pkg.empty()) {
        issues.push_back({"ERROR", "MissingNamespace", cfg_file, 1, "Project namespace / application_id is empty"});
    }

    // 2. Validate AndroidManifest.xml
    fs::path mf_path = proj / cfg.manifest_path;
    std::string mf_xml;
    std::unordered_set<std::string> declared_perms;
    if (!read_file_string(mf_path.string(), mf_xml)) {
        issues.push_back({"ERROR", "MissingManifest", cfg.manifest_path, 1, "Cannot read AndroidManifest.xml"});
    } else {
        // Collect declared permissions
        std::regex perm_re("<uses-permission[^>]*android:name\\s*=\\s*\"([^\"]+)\"");
        for (std::sregex_iterator it(mf_xml.begin(), mf_xml.end(), perm_re), end; it != end; ++it) {
            declared_perms.insert((*it)[1].str());
        }

        // Android 12+ (targetSdk >= 31): components with <intent-filter> MUST declare android:exported
        if (cfg.target_sdk >= 31) {
            std::regex comp_re("<(activity|service|receiver)([^>]*)>([\\s\\S]*?)</\\1>");
            for (std::sregex_iterator it(mf_xml.begin(), mf_xml.end(), comp_re), end; it != end; ++it) {
                std::string attrs = (*it)[2].str();
                std::string body = (*it)[3].str();
                if (body.find("<intent-filter") != std::string::npos &&
                    attrs.find("android:exported") == std::string::npos) {
                    issues.push_back({"ERROR", "IntentFilterExportedReceiver", cfg.manifest_path,
                                      line_number_at(mf_xml, size_t(it->position())),
                                      "<" + (*it)[1].str() + "> with <intent-filter> must specify android:exported on API 31+"});
                }
            }
        }

        if (mf_xml.find("android:usesCleartextTraffic=\"true\"") != std::string::npos) {
            issues.push_back({"WARN", "UsesCleartextTraffic", cfg.manifest_path, 1,
                              "android:usesCleartextTraffic=\"true\" permits insecure HTTP traffic"});
        }
        if (mf_xml.find("android:debuggable=\"true\"") != std::string::npos) {
            issues.push_back({"ERROR", "HardcodedDebugMode", cfg.manifest_path, 1,
                              "Avoid hardcoding android:debuggable=\"true\" in source AndroidManifest.xml"});
        }
    }

    // 3. Validate res/ XML files (well-formedness + duplicate string keys)
    std::unordered_set<std::string> res_strings;
    for (const auto& rd_rel : cfg.res_dirs) {
        fs::path rd = proj / rd_rel;
        if (!fs::is_directory(rd, ec)) continue;
        for (const auto& e : fs::recursive_directory_iterator(rd, ec)) {
            if (!e.is_regular_file() || !ends_with(e.path().string(), ".xml")) continue;
            std::string xml;
            if (!read_file_string(e.path().string(), xml)) continue;
            std::string rel = fs::relative(e.path(), proj, ec).string();
            if (xml.find('<') == std::string::npos || xml.find('>') == std::string::npos) {
                issues.push_back({"ERROR", "MalformedXml", rel, 1, "Resource XML appears empty or malformed"});
            }
            if (rel.find("values/strings.xml") != std::string::npos) {
                std::regex str_re("<string\\s+[^>]*name\\s*=\\s*\"([^\"]+)\"");
                for (std::sregex_iterator it(xml.begin(), xml.end(), str_re), end; it != end; ++it) {
                    std::string k = (*it)[1].str();
                    if (!res_strings.insert(k).second) {
                        issues.push_back({"ERROR", "DuplicateStringResource", rel,
                                          line_number_at(xml, size_t(it->position())),
                                          "Duplicate <string name=\"" + k + "\">"});
                    }
                }
            }
        }
    }

    // 4. Scan main .kt / .java sources for security, BuildConfig, and Android API hygiene
    std::unordered_set<std::string> known_bc = {"DEBUG", "APPLICATION_ID", "BUILD_TYPE", "VERSION_CODE", "VERSION_NAME"};
    for (const auto& f : cfg.build_config_fields) known_bc.insert(f.first);

    std::vector<fs::path> src_files;
    for (const auto& sd_rel : cfg.main_src_dirs) {
        fs::path sd = proj / sd_rel;
        if (!fs::is_directory(sd, ec)) continue;
        for (const auto& e : fs::recursive_directory_iterator(sd, ec)) {
            if (!e.is_regular_file()) continue;
            std::string p = e.path().string();
            if (ends_with(p, ".kt") || ends_with(p, ".java")) src_files.push_back(e.path());
        }
    }
    std::sort(src_files.begin(), src_files.end());

    std::regex secret_re("\"(AIzaSy[0-9A-Za-z_-]{25,}|sk-[0-9A-Za-z]{20,})\"");
    std::regex bc_re("BuildConfig\\.([A-Z0-9_]+)");

    bool uses_camera = false, uses_audio = false;
    for (const auto& sf : src_files) {
        std::string txt;
        if (!read_file_string(sf.string(), txt)) continue;
        std::string rel = fs::relative(sf, proj, ec).string();

        // Check for hardcoded API secrets
        for (std::sregex_iterator it(txt.begin(), txt.end(), secret_re), end; it != end; ++it) {
            issues.push_back({"ERROR", "HardcodedApiKey", rel,
                              line_number_at(txt, size_t(it->position())),
                              "Possible hardcoded API key literal in source code (move to .env / BuildConfig)"});
        }

        // Verify BuildConfig.* references exist in mcj.toml [build_config]
        if (cfg.from_toml && cfg.build_config) {
            for (std::sregex_iterator it(txt.begin(), txt.end(), bc_re), end; it != end; ++it) {
                std::string field = (*it)[1].str();
                if (!known_bc.count(field)) {
                    issues.push_back({"ERROR", "UndefinedBuildConfigField", rel,
                                      line_number_at(txt, size_t(it->position())),
                                      "BuildConfig." + field + " is not declared in mcj.toml [build_config]"});
                }
            }
        }

        if (txt.find("ProcessCameraProvider") != std::string::npos) uses_camera = true;
        if (txt.find("AudioRecord") != std::string::npos) uses_audio = true;
    }

    if (uses_camera && !declared_perms.count("android.permission.CAMERA")) {
        issues.push_back({"ERROR", "MissingPermission", cfg.manifest_path, 1,
                          "CameraX used in source but android.permission.CAMERA is missing from AndroidManifest.xml"});
    }
    if (uses_audio && !declared_perms.count("android.permission.RECORD_AUDIO")) {
        issues.push_back({"ERROR", "MissingPermission", cfg.manifest_path, 1,
                          "AudioRecord used in source but android.permission.RECORD_AUDIO is missing from AndroidManifest.xml"});
    }

    int err_cnt = 0, warn_cnt = 0;
    for (const auto& is : issues) {
        if (is.severity == "ERROR") ++err_cnt;
        else ++warn_cnt;
        std::cout << is.file << ":" << is.line << ": [" << is.severity << "] [" << is.id << "] "
                  << is.message << "\n";
    }

    std::cout << "[mcj lint] scanned " << src_files.size() << " source file(s) + manifest + res in "
              << t.elapsed_ms() << " ms: " << err_cnt << " error(s), " << warn_cnt << " warning(s)\n";

    if (err_cnt > 0) return 1;
    if (opts.strict && warn_cnt > 0) return 1;
    return 0;
}

} // namespace mcj
