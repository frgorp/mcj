#pragma once

#ifdef MCJ_PLUGIN_HOST
#include "mcj_rt.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// One URL[] bundle or one defineClass call. Manifests are ordered root first;
// each describes only classes defined in its own resident DSO.
struct McjPluginLayer {
    std::string manifest;
    std::unordered_map<std::string, const McjClassInfo*> classes;
};

// Serialized by the loader lock. A non-null definition selects a single class
// instead of JARs; expected_name may be null for anonymous-name defineClass.
McjPluginLayer mcj_load_plugin(const std::vector<std::string>& parents,
                               const std::vector<std::string>& jars,
                               const std::string_view* definition = nullptr,
                               const std::string* expected_name = nullptr);
#endif
