#pragma once

#include "classpath/class_reader.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

// Returns true if the buffer begins with a valid DEX v035-v041 magic header.
bool is_dex_magic(const uint8_t* data, size_t len) noexcept;

// Parse all classes defined in a DEX v035-v041 binary buffer into mcj::ParsedClass
// representations (typed JVM bytecode, constant pool, StackMapTable, annotations,
// static ConstantValue initializers, LineNumberTable, SourceFile, and BootstrapMethods).
// Returns false and populates err_out on malformed, truncated, or unsupported DEX input.
bool parse_dex_classes(const uint8_t* data, size_t len,
                       std::vector<ParsedClass>& out_classes,
                       std::string& err_out);

} // namespace mcj
