#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace mcj {

struct ResolvedArtifact {
    std::string group;
    std::string artifact;
    std::string version;
    std::string ext;       // "jar" or "aar"
    std::string file_path; // local cached .jar or .aar path
};

struct MavenResolveOptions {
    std::vector<std::string> repo_urls;
    std::vector<std::string> boms;        // "group:artifact:version"
    std::vector<std::string> artifacts;   // "group:artifact[:version]"
    bool prefer_android = true;           // true for Android APK/app deps, false for pure JVM
    std::string lock_file;                // optional cache/lockfile path for <1ms offline reuse
    std::string lock_key;                 // hash key invalidating lock_file when mcj.toml changes
    bool offline = false;
    bool verbose = false;
    bool progress = false; // print live flushed progress on cache miss / downloads
};

// Return writable local Maven cache dir (~/.cache/mcj/maven or $MCJ_CACHE_DIR/maven).
std::string get_maven_cache_dir();

// Compare two Maven/Gradle version strings (returns <0, 0, >0).
int compare_maven_versions(const std::string& a, const std::string& b);

// Fetch or locate a single Maven file (e.g. .jar, .aar, .pom, .module).
// Checks ~/.cache/mcj/maven -> ~/.gradle/caches/modules-2/files-2.1 -> downloads via curl from repo_urls.
std::string fetch_maven_file(
    const std::string& group,
    const std::string& artifact,
    const std::string& version,
    const std::string& filename,
    const std::vector<std::string>& repo_urls,
    bool offline = false);

// Resolve BOMs + direct & transitive dependencies (supporting both Gradle .module JSON and Maven .pom XML).
// Populates out_artifacts with deduplicated highest-version-wins .jar / .aar files.
bool resolve_maven_dependencies(
    const MavenResolveOptions& opts,
    std::vector<ResolvedArtifact>& out_artifacts,
    std::string& err_out);

} // namespace mcj
