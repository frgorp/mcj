#pragma once

#include "android/maven_resolver.h"
#include "android/mcj_toml.h"

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcj {

struct UnpackedAar {
    std::string group;
    std::string artifact;
    std::string version;
    std::string dir;
    std::string manifest_path;
    std::string manifest_package;
    std::string res_dir;
    std::string assets_dir;
    std::string jni_dir;
    std::string proguard_file;
    std::vector<std::string> jars;
};

struct ResourceBuildResult {
    bool ok = false;
    bool changed = false;       // true if either resources.ap_ or R.jar changed
    bool ap_changed = false;    // true if resources.ap_ was re-linked
    bool r_jar_changed = false; // true if R.jar symbols/IDs changed (requires K2/lib-dex refresh)
    std::string merged_manifest_path;
    std::string resources_ap_path;     // aapt2 link output (.ap_)
    std::string r_jar_path;            // compiled R.jar (app + AAR R classes)
    std::string aapt_proguard_path;    // ProGuard keep rules emitted by aapt2 link
    std::string err;
};

// Unpack all .aar artifacts in parallel (cached globally in <cache>/aar-unpacked/)
// and collect all compile/runtime JARs (direct JARs + AAR classes.jar/libs/*.jar).
void unpack_artifacts_for_android(
    const std::vector<ResolvedArtifact>& artifacts,
    std::vector<UnpackedAar>& out_aars,
    std::vector<std::string>& out_all_jars);

// Merge app AndroidManifest.xml with AAR manifests (honoring tools:node="remove",
// ${applicationId}, relative AAR class name expansion, and version stamping).
bool merge_android_manifests(
    const std::filesystem::path& project_dir,
    const McjProjectConfig& cfg,
    const VersionStamp& ver,
    const std::string& variant,
    const std::vector<UnpackedAar>& aars,
    const std::filesystem::path& out_manifest_path,
    std::string& err_out);

// Run incremental aapt2 compile + aapt2 link + native mcj R.java -> R.jar compilation.
ResourceBuildResult build_android_resources(
    const std::filesystem::path& project_dir,
    const McjProjectConfig& cfg,
    const VersionStamp& ver,
    const std::string& variant,
    const std::string& sdk_dir,
    const std::string& android_jar,
    const std::vector<UnpackedAar>& aars,
    const std::filesystem::path& out_base,
    bool quiet = false);

// Align an APK with 16 KB uncompressed .so page alignment (`zipalign -f -P 16 4`),
// falling back to `-f -p 4` if an older build-tools `zipalign` rejects `-P 16`.
bool run_zipalign_16k(
    const std::string& zipalign_bin,
    const std::string& in_apk,
    const std::string& out_apk,
    std::string& log_out);

// Build a standalone fresh signed APK (debug or release with R8 shrinking) from scratch —
// zero Gradle base APK required!
bool package_standalone_apk(
    const std::filesystem::path& project_dir,
    const McjProjectConfig& cfg,
    const std::string& variant,
    const std::string& sdk_dir,
    const std::string& android_jar,
    const std::vector<UnpackedAar>& aars,
    const std::vector<std::string>& dep_jars,
    const ResourceBuildResult& res_out,
    const std::filesystem::path& classes_dir,
    const std::filesystem::path& java_classes_dir,
    const std::filesystem::path& app_dex_path,
    const std::unordered_map<std::string, std::string>& dotenv,
    const std::filesystem::path& out_base,
    const std::string& apk_out,
    std::string& err_out,
    bool quiet = false);

struct ApkRepackReplace {
    std::string apk_path;
    std::string disk_path;
    int compress_mode = -1; // -1 = auto (preserve base or by ext), 0 = stored, 8 = deflated
};

struct ApkRepackOptions {
    std::string base_apk;
    std::string out_apk;
    std::vector<ApkRepackReplace> replace_files;
    std::vector<std::pair<std::string, std::string>> replace_dirs; // apk_prefix -> disk_dir
    std::vector<std::string> abi_filters;
    int version_code = 0;       // >0 to patch android:versionCode in AndroidManifest.xml
    std::string version_name;   // non-empty to patch android:versionName in AndroidManifest.xml
    int min_sdk = 24;           // >=24 disables redundant v1 JAR signing
    std::string sdk_dir;        // optional Android SDK override
    std::string keystore_path;  // optional keystore override
    std::string keystore_pass;
    std::string key_alias;
    std::string key_pass;
    bool no_java_fallback = false;
    bool quiet = false;
};

// Fast native APK repacker: copies untouched ZIP entries raw (zero re-compression),
// replaces/injects specified files/directories, optionally filters ABIs and patches
// AndroidManifest.xml binary AXML versionCode/versionName, aligns to 16 KiB pages
// (zipalign -P 16 4), and signs via mcj's auto-AOT native apksigner (v2+v3).
bool repack_apk(const ApkRepackOptions& opts, std::string& err_out);

} // namespace mcj
