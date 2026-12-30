#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcj {

struct McjProjectConfig {
    bool from_toml = false;
    std::string raw_toml_content;

    // [project]
    std::string name;
    std::string application_id;
    std::string namespace_pkg;
    int compile_sdk = 35;
    int min_sdk = 26;
    int target_sdk = 35;
    int version_code = 1;
    std::string version_name = "1.0.0";
    std::string kotlin_version = "2.0.21";
    std::string jvm_target = "17";
    bool has_compose = false;
    bool has_serialization = false;
    bool build_config = true;
    bool non_transitive_r_class = true;
    bool vector_drawables_support_library = false;

    // [sources]
    std::vector<std::string> main_src_dirs = {"app/src/main/java", "app/src/main/kotlin"};
    std::vector<std::string> res_dirs = {"app/src/main/res"};
    std::string manifest_path = "app/src/main/AndroidManifest.xml";
    std::vector<std::string> test_src_dirs = {"app/src/test/java", "app/src/test/kotlin"};

    // [release]
    bool minify = false;
    bool shrink_resources = false;
    std::vector<std::string> proguard_files;

    // [packaging]
    std::vector<std::string> packaging_excludes = {"/META-INF/AL2.0", "/META-INF/LGPL2.1"};
    std::vector<std::string> release_excludes = {
        "*.proto", "META-INF/*.kotlin_module", "META-INF/*.version",
        "DebugProbesKt.bin", "META-INF/com.android.tools/**"
    };
    std::vector<std::string> abi_filters; // empty = include all ABIs

    // [build_config] FIELD -> ordered list of env/.env lookup keys
    std::vector<std::pair<std::string, std::vector<std::string>>> build_config_fields;

    // [repositories]
    std::vector<std::string> repo_urls = {
        "https://dl.google.com/dl/android/maven2",
        "https://repo1.maven.org/maven2"
    };

    // [dependencies], [debug_dependencies], [test_dependencies]
    std::vector<std::string> boms;
    std::vector<std::string> dependencies;
    std::vector<std::string> debug_dependencies;
    std::vector<std::string> test_dependencies;
};

struct VersionStamp {
    int version_code = 1;
    std::string version_name = "1.0.0";
};

// Parse mcj.toml if present in project_dir; otherwise fall back to build.gradle(.kts) heuristics.
McjProjectConfig load_project_config(const std::filesystem::path& project_dir);

// Parse a .env file into key -> value (handles comments, quotes, export prefix).
std::unordered_map<std::string, std::string> parse_dotenv_file(const std::filesystem::path& dotenv_path);

// Resolve a key from shell environment first, then .env map (returns empty if unset).
std::string resolve_env_key(
    const std::string& key,
    const std::unordered_map<std::string, std::string>& dotenv);

// Resolve final versionCode / versionName honoring:
// explicit CLI overrides -> VERSION_CODE / VERSION_NAME env -> monotonic --bump-version
// (.memories-version-code / .mcj-version-code + git rev-list --count HEAD) -> mcj.toml defaults.
VersionStamp resolve_version_stamp(
    const std::filesystem::path& project_dir,
    const McjProjectConfig& cfg,
    const std::unordered_map<std::string, std::string>& dotenv,
    bool bump_version,
    int cli_version_code,
    const std::string& cli_version_name);

// Generate BuildConfig.java under out_generated_dir/<pkg_path>/BuildConfig.java.
// Only rewrites the file when contents change (preserving incremental UP-TO-DATE behavior).
// Returns path to generated BuildConfig.java (or empty string if build_config disabled or failed).
std::string generate_build_config_java(
    const McjProjectConfig& cfg,
    const std::string& variant,
    const VersionStamp& ver,
    const std::unordered_map<std::string, std::string>& dotenv,
    const std::filesystem::path& out_generated_dir,
    bool* changed_out = nullptr);

} // namespace mcj
