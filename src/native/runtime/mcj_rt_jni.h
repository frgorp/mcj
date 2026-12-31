#pragma once

#include <cstdint>

struct McjObj;

// The JNI 1.8 function tables are part of the C ABI, including the reserved
// prefix. No build-time JDK dependency: tests verify slots against both SDKs.
namespace mcj_jni {
struct NativeTable { void* slots[233]; };
struct InvokeTable { void* slots[8]; };
} // namespace mcj_jni

// Used only by LLVM code containing a native entry point or library load.
extern "C" {
void mcjc_jni_load(McjObj* path);
void mcjc_jni_load_library(McjObj* name);
void* mcjc_jni_resolve(const char* owner, const char* name, const char* desc,
                       int32_t is_static, void** cache);
void* mcjc_jni_env();
void mcjc_jni_local(McjObj* arg) noexcept;
void mcjc_jni_check_exception();
McjObj* mcjc_jni_return(McjObj* result);
}
