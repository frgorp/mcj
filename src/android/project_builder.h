#pragma once

#include <string>
#include <vector>

namespace mcj {

struct AndroidBuildOptions {
    std::string project_dir;
    std::string variant = "debug"; // "debug" or "release"
    std::string out_dir;           // defaults to <project>/app/build/mcj/<variant>
    std::string apk_out;           // if non-empty, build & sign sideloadable APK here
    bool emit_dex = true;
    bool clean = false;
    bool clean_global_cache = false; // purge get_cache_dir() before building
    bool stats = false;
    bool check_only = false;
    bool quiet = false;
    bool offline = false;
    bool force_k2 = false;                // bypass native C++ kt_frontend and compile all .kt with K2
    bool bump_version = false;
    int version_code = 0;                 // >0 overrides versionCode
    std::string version_name;             // non-empty overrides versionName
    std::vector<std::string> abi_filters; // non-empty overrides [packaging].abi_filters
};

// Build an Android Java/Kotlin/Compose project (such as memories or classicmaclauncher)
// directly without Gradle, emitting .class files, R.jar, classes.dex, and signed APKs!
int build_android_project(const AndroidBuildOptions& opts);

} // namespace mcj
