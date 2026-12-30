#pragma once

#include <string>

namespace mcj {

struct AndroidLintOptions {
    std::string project_dir = ".";
    bool strict = false;   // fail with non-zero exit code on warnings as well as errors
    bool sdk_lint = false; // prefer Android SDK standalone lint CLI if installed
};

// Run fast native Android static lint checks (or SDK lint CLI when installed & requested).
int run_android_lint(const AndroidLintOptions& opts);

} // namespace mcj
