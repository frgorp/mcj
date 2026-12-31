#pragma once

#include "native/aot_llvm.h"

namespace mcj {

// Experimental Linux ABI for trusted plugin JARs. Imported declarations take
// part in verification, resolution and layout but are never emitted into a DSO.
struct AotPluginAbi {
    std::string manifest, hash;
    std::unordered_map<std::string, int32_t> host_ids;
    int32_t limit = 0;

    bool import_host(const AotOptions& opts, uint64_t runtime_hash, AotProgram& prog, std::string& err);
    bool prepare(const AotOptions& opts, uint64_t runtime_hash, const AotContext& ctx,
                 const LlvmLayoutTable& lay, std::string& err);
    void emit(LlvmTuEmitter& em, const AotOptions& opts) const;
};

} // namespace mcj
