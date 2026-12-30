#pragma once

#include "common/util.h"
#include "java/ast.h"
#include "java/lexer.h"
#include <memory>
#include <string>

namespace mcj {

std::unique_ptr<CompilationUnit> parse_java(
    const std::string& filename,
    const std::string& source,
    Diagnostics& diag);

} // namespace mcj
