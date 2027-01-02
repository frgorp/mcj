#pragma once

#include "classpath/class_reader.h"
#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcj {

enum class SuperIndexMode {
    AUTO,    // enable bundled mmap .mcjsidx when archive count >= auto_threshold
    FORCE,   // always use bundled mmap .mcjsidx when >= 1 archive exists
    DISABLE, // never read/write bundled .mcjsidx
};

struct ClasspathOptions {
    SuperIndexMode super_index = SuperIndexMode::AUTO;
    bool no_cache = false;        // disable all disk caches (.mcjidx and .mcjsidx)
    size_t auto_threshold = 16;   // minimum archive entries for AUTO super-index
    std::string cache_dir;        // optional override (empty -> get_cache_dir())
    std::string base_dir;         // optional working directory for relative -cp entries
    std::string java_home;        // optional JAVA_HOME override for java.base.jmod lookup
};

class Classpath {
public:
    Classpath() = default;
    ~Classpath();
    Classpath(const Classpath&) = delete;
    Classpath& operator=(const Classpath&) = delete;
    Classpath(Classpath&& other) noexcept;
    Classpath& operator=(Classpath&& other) noexcept;

    // Add a jar, aar, jmod, or directory of .class files
    bool add_entry(const std::string& path);
    // Add colon-separated classpath string
    void add_classpath(const std::string& cp_str);
    // Add JDK stdlib (java.base.jmod) if not already covered by android.jar
    void add_jdk_stdlib();

    // Load an ordered list of classpath strings (each may be colon-separated), optionally
    // appending JDK stdlib (java.base.jmod). Replaces any prior classpath state.
    bool load_entries(const std::vector<std::string>& raw_cp_strings,
                      bool append_jdk_stdlib,
                      const ClasspathOptions& opts = {});

    // Persistent worker fast-path: re-validates the ordered classpath via stat() and
    // reuses the existing mmap and decoded ClassSummary cache in RAM on hit.
    // Always clears source-defined classes and refreshes directory entries.
    bool prepare_for_request(const std::vector<std::string>& raw_cp_strings,
                             bool append_jdk_stdlib,
                             const ClasspathOptions& opts = {});

    // Register a source-defined class (takes priority over classpath)
    void register_class(ClassSummary cls);
    // Clear only source-defined classes registered via register_class()
    void clear_source_classes();

    const ClassSummary* find_class(const std::string& internal_name) const;
    bool has_class(const std::string& internal_name) const;

    // Lookup field or method walking superclasses & interfaces
    struct FieldHit {
        const ClassSummary* owner = nullptr;
        const FieldSummary* field = nullptr;
    };
    struct MethodHit {
        const ClassSummary* owner = nullptr;
        const MethodSummary* method = nullptr;
    };

    FieldHit find_field(const std::string& owner_internal, const std::string& name) const;
    std::vector<MethodHit> find_methods(const std::string& owner_internal, const std::string& name) const;

    // Inheritance check: is `sub` assignable to `sup`?
    bool is_subtype(const std::string& sub, const std::string& sup) const;

    // Find all classes in a package (for wildcard imports `import pkg.*;`)
    std::vector<std::string> classes_in_package(const std::string& pkg_slash) const;

    size_t class_count() const;

    // Super-index & worker cache telemetry
    bool using_super_index() const { return loaded_using_super_; }
    bool super_index_hit() const { return loaded_super_hit_; }
    bool worker_cache_reused() const { return loaded_worker_reused_; }
    size_t decoded_class_count() const;
    const std::string& super_index_path() const { return super_.path; }

private:
    struct SuperIndexMapping {
        const uint8_t* data = nullptr;
        size_t size = 0;
        uint64_t key_hi = 0;
        uint64_t key_lo = 0;
        uint64_t class_count = 0;
        uint64_t class_ht_cap = 0;
        uint64_t pkg_count = 0;
        uint64_t pkg_ht_cap = 0;
        uint64_t class_ht_off = 0;
        uint64_t pkg_ht_off = 0;
        uint64_t class_data_off = 0;
        uint64_t pkg_data_off = 0;
        std::string path;

        bool valid() const { return data != nullptr; }
    };

    struct LayerMap {
        std::unordered_map<std::string, ClassSummary> classes;
        std::unordered_map<std::string, std::vector<std::string>> pkg_index;
        void clear() {
            classes.clear();
            pkg_index.clear();
        }
    };

    bool load_entries_impl(const std::vector<std::string>& raw_cp_strings,
                           bool append_jdk_stdlib,
                           const ClasspathOptions& opts,
                           bool allow_reuse);

    void clear_all_state();
    void unmap_super_index();
    bool try_open_super_index(const std::string& path, uint64_t expected_hi, uint64_t expected_lo);
    uint64_t super_find_record_off(const std::string& internal_name) const;
    bool super_decode_class(uint64_t record_off, ClassSummary& out) const;
    bool super_lookup_pkg(const std::string& pkg_slash, std::vector<std::string>& out) const;

    bool load_jar_or_jmod_into(const std::string& path, LayerMap& target, bool no_cache, const std::string& cache_dir);
    bool load_aar_into(const std::string& path, LayerMap& target, bool no_cache, const std::string& cache_dir);
    bool load_directory_into(const std::string& path, LayerMap& target);
    std::string resolve_jdk_jmod(const std::string& java_home_override);

    static void insert_all(LayerMap& target, std::vector<ClassSummary>&& list);

    // Lookup priority:
    // 1. source_     (source-defined classes from current compile; cleared per worker job)
    // 2. pre_dirs_   (directories appearing before archives in -cp)
    // 3. super_ (mmap + lazy decoded_) OR archives_ (eager archive classes)
    // 4. post_dirs_  (directories appearing after user archives in -cp)
    // 5. tail_       (fallback entries appended after load_entries / JDK tail override)
    LayerMap source_;
    LayerMap pre_dirs_;
    LayerMap archives_;
    LayerMap post_dirs_;
    LayerMap tail_;

    SuperIndexMapping super_;
    mutable std::shared_mutex cache_mu_;
    mutable std::unordered_map<std::string, ClassSummary> decoded_;
    mutable std::unordered_map<std::string, std::vector<std::string>> pkg_decoded_;

    // Last validated classpath state (for persistent worker reuse & stats)
    bool has_loaded_key_ = false;
    uint64_t loaded_key_hi_ = 0;
    uint64_t loaded_key_lo_ = 0;
    bool loaded_using_super_ = false;
    bool loaded_super_hit_ = false;
    bool loaded_worker_reused_ = false;
    bool loaded_interleaved_ = false;
    bool loaded_no_cache_ = false;
    bool loaded_has_tail_ = false;
    bool loaded_append_jdk_ = false;
    std::string loaded_cache_dir_;
    std::string cached_default_jmod_;
    bool default_jmod_probed_ = false;
};

} // namespace mcj
