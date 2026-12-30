#pragma once

#include <string>
#include <vector>

namespace mcj {

struct AndroidTestOptions {
    std::string project_dir = ".";
    std::string filter;                  // optional --filter <pattern>
    std::vector<std::string> jvm_props;  // -Dkey=value forwarded to test JVM
    bool compile_only = false;
    bool clean = false;
    bool quiet = false;
    bool offline = false;
    bool stats = false;
};

// Compile main + test sources and run JUnit 4 / Robolectric / Roborazzi unit tests!
int run_android_tests(const AndroidTestOptions& opts);

} // namespace mcj
