#pragma once

#include "classpath/classpath.h"
#include "common/util.h"
#include "java/ast.h"
#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

struct EmittedClass {
    std::string internal_name; // e.g. "com/example/Hello"
    std::vector<uint8_t> bytes;
};

bool emit_class_file(
    const ClassDecl& cls,
    const std::string& source_filename,
    const Classpath& cp,
    EmittedClass& out,
    Diagnostics& diag);

} // namespace mcj
