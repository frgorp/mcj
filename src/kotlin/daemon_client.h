#pragma once

#include <string>
#include <vector>

namespace mcj {

struct KotlinCompileRequest {
    std::string project_id;
    std::string project_root;
    std::string build_dir;
    std::string output_dir;
    std::string kotlin_version = "2.0.21";
    std::string jvm_target = "17";
    std::string module_name = "app_debug";
    std::vector<std::string> classpath;
    std::vector<std::string> plugin_jars;
    std::vector<std::string> plugin_options;
    std::vector<std::string> all_sources;      // all .kt & .java sources
    std::vector<std::string> modified_sources; // incremental delta
    std::vector<std::string> removed_sources;  // incremental delta
    bool incremental = true;
    bool classpath_unchanged = false;
    bool clean_cache = false;
};

struct KotlinCompileResponse {
    bool ok = false;
    int exit_code = 1;
    double daemon_ms = 0.0;
    std::string output; // compiler stdout/stderr messages
};

struct KotlinToolchain {
    std::string version;
    std::string compiler_embeddable;
    std::string build_tools_api;
    std::string build_tools_impl;
    std::string stdlib;
    std::string reflect;
    std::string daemon_embeddable;
    std::string compose_plugin;
    std::string serialization_plugin;
    std::vector<std::string> extra_jars;
    bool valid() const {
        return !compiler_embeddable.empty() && !stdlib.empty();
    }
};

// Locate cached Kotlin 2.x compiler + plugin JARs from ~/.gradle/caches
KotlinToolchain locate_kotlin_toolchain(const std::string& preferred_version = "2.0.21");

// Daemon lifecycle & RPC over Unix domain socket
std::string get_daemon_socket_path();
bool is_daemon_running();
bool ensure_daemon_started(const KotlinToolchain& tc, std::string& err_out);
bool stop_daemon();
KotlinCompileResponse daemon_compile_kotlin(const KotlinToolchain& tc, const KotlinCompileRequest& req);

} // namespace mcj
