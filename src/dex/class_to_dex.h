#pragma once

#include "classpath/class_reader.h"
#include "dex/dex_writer.h"
#include <cstdint>
#include <vector>

namespace mcj {

// Translate a list of raw JVM .class buffers into a single valid Android classes.dex!
bool compile_classes_to_dex(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    std::vector<uint8_t>& out_dex);

} // namespace mcj
