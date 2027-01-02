#pragma once

#include "native/aot_llvm.h"

namespace mcj {

// A private, read-only index. Not a Java resource: neither a resource name
// collision nor --no-resources can replace the compiler's baked identities.
inline void emit_baked_plugins(LlvmTuEmitter& em, const std::string& index) {
    if (!index.empty()) {
        em.body() << "define " << (em.emit_hidden_vis() ? "hidden " : "")
                  << "ptr @mcj_baked_plugins() { ret ptr "
                  << em.intern_cstr(index) << " }\n";
    }
}

} // namespace mcj
