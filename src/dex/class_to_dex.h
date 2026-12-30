#pragma once

#include "classpath/class_reader.h"
#include "dex/dex_writer.h"
#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

// Translate a list of raw JVM .class buffers into a single valid Android classes.dex!
// Returns false on unsupported bytecode/bootstrap methods or if the 65,535-ref DEX limit is exceeded.
bool compile_classes_to_dex(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    std::vector<uint8_t>& out_dex);

// Translate raw JVM .class buffers into one or more valid Android DEX shards
// (classes.dex, classes2.dex, ...), keeping string/type/proto/field/method IDs
// strictly <= max_refs (clamped to <= 65535) in every shard.
// Deduplicates classes by descriptor (first wins) and uses DEX v037 automatically
// when a shard contains or invokes interface default/static/private methods (else v035).
bool compile_classes_to_multi_dex(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    std::vector<std::vector<uint8_t>>& out_dex_shards,
    uint32_t max_refs = 65000,
    std::string* err_out = nullptr);

} // namespace mcj
