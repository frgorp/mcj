#pragma once

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdint.h>
#endif

struct McjObj;

#ifdef __cplusplus
// The JNI 1.8 function tables are part of the C ABI, including the reserved
// prefix. No build-time JDK dependency: tests verify slots against both SDKs.
namespace mcj_jni {
struct NativeTable { void* slots[233]; };
struct InvokeTable { void* slots[8]; };
} // namespace mcj_jni

// Used only by LLVM code containing a native entry point or library load,
// or by host embedders registering custom JNI library/symbol hooks.
extern "C" {
#endif

// Return codes for McjJniLoadHook.
enum McjJniHookResult {
    MCJ_JNI_HOOK_FALLBACK = 0, // Not handled; proceed with OS dlopen / LoadLibraryA.
    MCJ_JNI_HOOK_OK = 1,       // Handled and loaded; skip OS library loading.
    MCJ_JNI_HOOK_ERROR = -1,   // Handled and failed; throw UnsatisfiedLinkError
                               // (or any pending JNI exception raised by the hook).
};

// Optional hook invoked by mcjc_jni_load and mcjc_jni_load_library prior to
// OS dlopen / LoadLibraryA and platform path/name validation or rewriting.
//   name_or_path: NUL-terminated UTF-8 library name (is_path == 0,
//                 System.loadLibrary) or path (is_path != 0, System.load).
//   is_path:      0 for System.loadLibrary, 1 for System.load.
//   java_vm:      process JavaVM* (for calling JNI_OnLoad / GetEnv); the
//                 calling thread is attached with an active JNI local frame,
//                 and RegisterNatives calls are committed only if the hook
//                 returns MCJ_JNI_HOOK_OK with no pending JNI exception.
//   err_buf:      caller-supplied buffer for an optional NUL-terminated error
//                 message when returning MCJ_JNI_HOOK_ERROR (may be left empty).
//   err_buf_len:  size of err_buf in bytes (always >= 1).
// Serialized with other library loads via a recursive mutex (re-entrant loads
// on the same thread are permitted). Must not throw C++ exceptions.
typedef int32_t (*McjJniLoadHook)(const char* name_or_path, int32_t is_path,
                                  void* java_vm, char* err_buf, int32_t err_buf_len);

// Optional hook invoked by mcjc_jni_resolve prior to OS dlsym / GetProcAddress
// when a native method is not yet bound. Called with the exact mangled overload
// symbol first (including trailing "__" for 0-arg methods), and if that returns
// NULL, the short unmangled symbol.
// Returns the resolved function pointer (handled), or NULL to fall back to
// the next candidate / OS lookup. Called without holding the JNI registry
// mutex. Must not throw C++ exceptions.
typedef void* (*McjJniResolveHook)(const char* symbol, const char* owner,
                                   const char* name, const char* desc,
                                   int32_t is_static);

// Install (or replace) custom JNI library-load and symbol-resolution hooks
// atomically as a pair. Pass NULL for either parameter to clear that hook.
void mcj_jni_set_library_hooks(McjJniLoadHook load_fn, McjJniResolveHook resolve_fn);

void mcjc_jni_load(struct McjObj* path);
void mcjc_jni_load_library(struct McjObj* name);
void* mcjc_jni_resolve(const char* owner, const char* name, const char* desc,
                       int32_t is_static, void** cache);
void* mcjc_jni_env(void);
void mcjc_jni_local(struct McjObj* arg);
void mcjc_jni_check_exception(void);
struct McjObj* mcjc_jni_return(struct McjObj* result);

#ifdef __cplusplus
}
#endif
