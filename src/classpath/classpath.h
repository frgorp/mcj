#pragma once

#include "classpath/class_reader.h"
#include <string>
#include <unordered_map>
#include <vector>

namespace mcj {

class Classpath {
public:
    // Add a jar, aar, jmod, or directory of .class files
    bool add_entry(const std::string& path);
    // Add colon-separated classpath string
    void add_classpath(const std::string& cp_str);
    // Add JDK stdlib (java.base.jmod) if not already covered by android.jar
    void add_jdk_stdlib();
    // Register a source-defined class (takes priority over classpath)
    void register_class(ClassSummary cls);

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

    size_t class_count() const { return classes_.size(); }

private:
    bool load_jar_or_jmod(const std::string& path);
    bool load_aar(const std::string& path);
    bool load_directory(const std::string& path);
    bool try_load_index_cache(const std::string& cache_file, uint64_t sig, std::vector<ClassSummary>& out);
    void save_index_cache(const std::string& cache_file, uint64_t sig, const std::vector<ClassSummary>& list);
    void insert_all(std::vector<ClassSummary>&& list);

    std::unordered_map<std::string, ClassSummary> classes_;
    std::unordered_map<std::string, std::vector<std::string>> pkg_index_;
};

} // namespace mcj
