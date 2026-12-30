#pragma once

#include "classpath/classpath.h"
#include "common/util.h"
#include "java/ast.h"
#include <memory>
#include <string>
#include <vector>

namespace mcj {

// Utility helpers for JVM descriptors (shared by sema, codegen, stackmap, dex)
std::vector<std::string> parse_method_param_descs(std::string_view method_desc);
std::string parse_method_return_desc(std::string_view method_desc);
bool is_primitive_desc(std::string_view desc);
bool is_wide_desc(std::string_view desc); // J or D
bool is_ref_desc(std::string_view desc);  // L...; or [...
std::string box_type_internal(std::string_view prim_desc);
std::string unbox_prim_desc(std::string_view box_internal);

struct CompiledUnit {
    std::string source_filename;
    std::vector<ClassDecl*> classes; // All top-level, nested, local, anonymous, lambda classes
};

// Runs full semantic analysis & lowering across all parsed CompilationUnits.
// Populates `out_classes` (owning pointers for synthesized classes are kept inside `extra_classes`).
bool analyze_java(
    std::vector<std::unique_ptr<CompilationUnit>>& units,
    Classpath& cp,
    std::vector<std::unique_ptr<ClassDecl>>& extra_classes,
    std::vector<std::pair<std::string, ClassDecl*>>& all_classes, // (source_file, ClassDecl*)
    Diagnostics& diag);

} // namespace mcj
