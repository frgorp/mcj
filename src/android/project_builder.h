#pragma once

#include <string>
#include <vector>

namespace mcj {

struct AndroidBuildOptions {
    std::string project_dir;
    std::string variant = "debug"; // "debug" or "release"
    std::string out_dir;           // defaults to <project>/app/build/mcj/<variant>
    std::string apk_out;           // if non-empty, repackage & sign sideloadable APK here
    bool emit_dex = true;
    bool clean = false;
    bool stats = false;
    bool check_only = false;
    bool no_daemon = false;        // force one-shot K2 invocation if true
};

// Build an Android Java/Kotlin/Compose project (such as memories or classicmaclauncher)
// directly without Gradle, emitting .class files and (optionally) classes.dex!
int build_android_project(const AndroidBuildOptions& opts);

} // namespace mcj
