// Standalone runtime test for FR-57:
//   1. mcj_jni_set_library_hooks (System.loadLibrary / System.load / native resolve)
//   2. Builtin JDK JNI GetMethodID / GetStaticMethodID / NewObject / Call*Method
//
// Compile with -DMCJ_GC_MODE=1 or -DMCJ_GC_MODE=0 against libmcj_rt.a (or all
// non-plugin mcj_rt_*.cpp TUs) and JDK <jni.h> include paths.
#ifndef MCJ_GC_MODE
#define MCJ_GC_MODE 1
#endif

#include "mcj_rt.h"
#include "mcj_rt_jni.h"
#include <jni.h>

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_checks = 0;

void fail(const char* expr, int line) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    std::exit(1);
}

#define CHECK(expr) do { ++g_checks; if (!(expr)) fail(#expr, __LINE__); } while (0)

#define CHECK_NO_EXC(env) do { \
    ++g_checks; \
    if ((env)->ExceptionCheck()) { \
        (env)->ExceptionDescribe(); \
        fail("unexpected JNI exception", __LINE__); \
    } \
} while (0)

void expect_exc(JNIEnv* env, const char* cls_name, int line) {
    ++g_checks;
    jthrowable ex = env->ExceptionOccurred();
    if (!ex) {
        std::fprintf(stderr, "FAIL line %d: expected exception %s\n", line, cls_name);
        std::exit(1);
    }
    env->ExceptionClear();
    jclass cls = env->FindClass(cls_name);
    if (!cls || !env->IsInstanceOf(ex, cls)) {
        std::fprintf(stderr, "FAIL line %d: wrong exception type (expected %s)\n", line, cls_name);
        std::exit(1);
    }
    if (cls) env->DeleteLocalRef(cls);
    env->DeleteLocalRef(ex);
}

#define CHECK_EXC(env, cls_name) expect_exc((env), (cls_name), __LINE__)

std::string jstr_to_utf8(JNIEnv* env, jstring s) {
    if (!s) return "<null>";
    const char* p = env->GetStringUTFChars(s, nullptr);
    std::string out(p ? p : "");
    if (p) env->ReleaseStringUTFChars(s, p);
    return out;
}

// ---------------------------------------------------------------------------
// Synthetic user classes for testing native resolution, RegisterNatives,
// ctor non-inheritance, and virtual overrides.
// ---------------------------------------------------------------------------
struct CustomObj final : McjObj {
    explicit CustomObj(const McjClassInfo* ci) : McjObj(ci) {}
    int runs = 0;
    void j_run() override { ++runs; }
};

McjObj* new_custom_obj() { return mcj_alloc<CustomObj>(&MCJ_CLS_java_lang_Object); }

McjSlot custom_to_string(McjObj*, const McjSlot*, int32_t) {
    McjSlot s{};
    s.r = mcj_str_from_utf8("custom-override");
    return s;
}

McjSlot custom_run(McjObj* self, const McjSlot*, int32_t) {
    static_cast<CustomObj*>(self)->runs += 10;
    return McjSlot{};
}

static const McjClassInfo* const kRunnableIfaces[] = { &MCJ_CLS_java_lang_Runnable };
static const McjMethodInfo kCustomMethods[] = {
    { "toString", "()Ljava/lang/String;", MCJ_ACC_PUBLIC, custom_to_string },
    { "run", "()V", MCJ_ACC_PUBLIC, custom_run },
};
static const McjClassInfo kCustomCls = {
    MCJ_CID_USER_BASE + 1, "fr57/Custom", "fr57.Custom", MCJ_ACC_PUBLIC,
    &MCJ_CLS_java_lang_Object, kRunnableIfaces, 1,
    nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(CustomObj), nullptr, new_custom_obj,
    nullptr, 0, kCustomMethods, 2, nullptr, nullptr,
};

// Subclass of ArrayList with NO no-arg constructor.
static const McjMethodInfo kSubListMethods[] = {
    { "<init>", "(I)V", MCJ_ACC_PUBLIC, nullptr },
};
static const McjClassInfo kSubListCls = {
    MCJ_CID_USER_BASE + 2, "fr57/NoDefaultList", "fr57.NoDefaultList", MCJ_ACC_PUBLIC,
    &MCJ_CLS_java_util_ArrayList, nullptr, 0,
    nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ArrayList,
    nullptr, 0, kSubListMethods, 1, nullptr, nullptr,
};

// Native host class with native methods for mcjc_jni_resolve & RegisterNatives.
static const McjMethodInfo kNativeHostMethods[] = {
    { "ping", "(I)I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "ov", "(I)I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "ov", "(Ljava/lang/String;)I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "missing", "()V", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "regOk", "()I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "regFail", "()I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "regExc", "()I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "instFn", "(I)I", MCJ_ACC_PUBLIC | MCJ_ACC_NATIVE, nullptr },
    { "nativeFoo", "()Z", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "nativeFoo", "(J)Z", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "nativeBar", "(I)I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
};
static const McjClassInfo kNativeHostCls = {
    MCJ_CID_USER_BASE + 3, "fr57/NativeHost", "fr57.NativeHost", MCJ_ACC_PUBLIC,
    &MCJ_CLS_java_lang_Object, nullptr, 0,
    nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Object,
    nullptr, 0, kNativeHostMethods, 11, nullptr, nullptr,
};

static const McjMethodInfo kDlsymHostMethods[] = {
    { "nativeFoo", "()Z", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "nativeFoo", "(J)Z", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
    { "nativeBar", "(I)I", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC | MCJ_ACC_NATIVE, nullptr },
};
static const McjClassInfo kDlsymHostCls = {
    MCJ_CID_USER_BASE + 4, "fr60/DlsymHost", "fr60.DlsymHost", MCJ_ACC_PUBLIC,
    &MCJ_CLS_java_lang_Object, nullptr, 0,
    nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Object,
    nullptr, 0, kDlsymHostMethods, 3, nullptr, nullptr,
};

int32_t JNICALL impl_ping(JNIEnv*, jclass, jint x) { return x + 100; }
int32_t JNICALL impl_ov_i(JNIEnv*, jclass, jint x) { return x * 3; }
int32_t JNICALL impl_reg_ok(JNIEnv*, jclass) { return 777; }
int32_t JNICALL impl_reg_fail(JNIEnv*, jclass) { return 888; }
int32_t JNICALL impl_reg_exc(JNIEnv*, jclass) { return 999; }
int32_t JNICALL impl_inst_fn(JNIEnv*, jobject, jint x) { return x - 5; }
jboolean JNICALL impl_foo_short(JNIEnv*, jclass) { return JNI_FALSE; }
jboolean JNICALL impl_foo_0(JNIEnv*, jclass) { return JNI_TRUE; }
jboolean JNICALL impl_foo_j(JNIEnv*, jclass, jlong x) { return x == 7 ? JNI_TRUE : JNI_FALSE; }
jint JNICALL impl_bar(JNIEnv*, jclass, jint x) { return x + 10; }

// ---------------------------------------------------------------------------
// Library & symbol hook recording state
// ---------------------------------------------------------------------------
struct LoadCall { std::string target; int32_t is_path; };
struct ResolveCall {
    std::string symbol;
    std::string owner;
    std::string name;
    std::string desc;
    int32_t is_static;
};

std::vector<LoadCall> g_loads;
std::vector<ResolveCall> g_resolves;

int32_t test_load_hook(const char* name_or_path, int32_t is_path, void* java_vm,
                       char* err_buf, int32_t err_buf_len) {
    CHECK(name_or_path != nullptr);
    CHECK(java_vm != nullptr);
    CHECK(err_buf != nullptr && err_buf_len >= 1);
    g_loads.push_back({name_or_path, is_path});

    auto* vm = static_cast<JavaVM*>(java_vm);
    JNIEnv* env = nullptr;
    CHECK(vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK);
    CHECK(env != nullptr);

    std::string s(name_or_path);
    if (s == "virtual_lib" && is_path == 0) {
        // Re-entrant nested load (recursive load_mu check)
        mcjc_jni_load_library(mcj_str_from_utf8("virtual_dep"));
        jclass cls = env->FindClass("fr57/NativeHost");
        CHECK(cls != nullptr);
        JNINativeMethod nm = { const_cast<char*>("regOk"), const_cast<char*>("()I"),
                               reinterpret_cast<void*>(impl_reg_ok) };
        CHECK(env->RegisterNatives(cls, &nm, 1) == 0);
        return MCJ_JNI_HOOK_OK;
    }
    if (s == "virtual_dep" && is_path == 0) {
        return MCJ_JNI_HOOK_OK;
    }
    if (s == "relative/virtual/path.so" && is_path == 1) {
        // Non-absolute path must be intercepted before OS path validation.
        return MCJ_JNI_HOOK_OK;
    }
    if (s == "virtual_fail") {
        jclass cls = env->FindClass("fr57/NativeHost");
        CHECK(cls != nullptr);
        JNINativeMethod nm = { const_cast<char*>("regFail"), const_cast<char*>("()I"),
                               reinterpret_cast<void*>(impl_reg_fail) };
        CHECK(env->RegisterNatives(cls, &nm, 1) == 0);
        // Deliberately omit trailing NUL in a separate case; here verify custom message.
        std::snprintf(err_buf, static_cast<size_t>(err_buf_len), "custom-hook-failure");
        return MCJ_JNI_HOOK_ERROR;
    }
    if (s == "virtual_fail_unterm") {
        std::memset(err_buf, 'E', static_cast<size_t>(err_buf_len));
        return MCJ_JNI_HOOK_ERROR;
    }
    if (s == "virtual_fail_empty") {
        return MCJ_JNI_HOOK_ERROR;
    }
    if (s == "virtual_throw") {
        jclass cls = env->FindClass("fr57/NativeHost");
        CHECK(cls != nullptr);
        JNINativeMethod nm = { const_cast<char*>("regExc"), const_cast<char*>("()I"),
                               reinterpret_cast<void*>(impl_reg_exc) };
        CHECK(env->RegisterNatives(cls, &nm, 1) == 0);
        jclass iae = env->FindClass("java/lang/IllegalStateException");
        CHECK(iae != nullptr);
        env->ThrowNew(iae, "hook-pending-ise");
        // Even with OK return, pending exception must discard regExc and propagate.
        return MCJ_JNI_HOOK_OK;
    }
    return MCJ_JNI_HOOK_FALLBACK;
}

void* test_resolve_hook(const char* symbol, const char* owner, const char* name,
                        const char* desc, int32_t is_static) {
    g_resolves.push_back({symbol, owner, name, desc, is_static});
    if (std::strcmp(symbol, "Java_fr57_NativeHost_ping") == 0) {
        return reinterpret_cast<void*>(impl_ping);
    }
    if (std::strcmp(symbol, "Java_fr57_NativeHost_ov__I") == 0) {
        return reinterpret_cast<void*>(impl_ov_i);
    }
    if (std::strcmp(symbol, "Java_fr57_NativeHost_instFn") == 0) {
        return reinterpret_cast<void*>(impl_inst_fn);
    }
    if (std::strcmp(symbol, "Java_fr57_NativeHost_nativeFoo") == 0) {
        return reinterpret_cast<void*>(impl_foo_short);
    }
    if (std::strcmp(symbol, "Java_fr57_NativeHost_nativeFoo__") == 0) {
        return reinterpret_cast<void*>(impl_foo_0);
    }
    if (std::strcmp(symbol, "Java_fr57_NativeHost_nativeFoo__J") == 0) {
        return reinterpret_cast<void*>(impl_foo_j);
    }
    if (std::strcmp(symbol, "Java_fr57_NativeHost_nativeBar") == 0) {
        return reinterpret_cast<void*>(impl_bar);
    }
    return nullptr;
}

void test_library_and_resolve_hooks() {
    mcj_jni_set_library_hooks(test_load_hook, test_resolve_hook);

    // 1. System.loadLibrary (is_path == 0) with nested load + RegisterNatives commit
    mcjc_jni_load_library(mcj_str_from_utf8("virtual_lib"));
    CHECK(g_loads.size() == 2);
    CHECK(g_loads[0].target == "virtual_lib" && g_loads[0].is_path == 0);
    CHECK(g_loads[1].target == "virtual_dep" && g_loads[1].is_path == 0);

    // regOk was committed by RegisterNatives and resolves without hitting resolve_hook
    void* cache_reg_ok = nullptr;
    void* fn_reg_ok = mcjc_jni_resolve("fr57/NativeHost", "regOk", "()I", 1, &cache_reg_ok);
    CHECK(fn_reg_ok == reinterpret_cast<void*>(impl_reg_ok));
    CHECK(cache_reg_ok == fn_reg_ok);
    CHECK(g_resolves.empty());

    // 2. System.load (is_path == 1) with relative path (intercepted prior to OS check)
    mcjc_jni_load(mcj_str_from_utf8("relative/virtual/path.so"));
    CHECK(g_loads.size() == 3);
    CHECK(g_loads[2].target == "relative/virtual/path.so" && g_loads[2].is_path == 1);

    // 3. Handled error -> UnsatisfiedLinkError with custom message, regFail discarded
    bool caught = false;
    try {
        mcjc_jni_load_library(mcj_str_from_utf8("virtual_fail"));
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
        auto* msg = static_cast<McjThrowable*>(ex)->detail_message;
        CHECK(msg != nullptr && msg->to_utf8() == "custom-hook-failure");
    }
    CHECK(caught);

    caught = false;
    try {
        (void)mcjc_jni_resolve("fr57/NativeHost", "regFail", "()I", 1, nullptr);
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
    }
    CHECK(caught);

    // 4. Handled error with empty err_buf -> uses name_or_path
    caught = false;
    try {
        mcjc_jni_load_library(mcj_str_from_utf8("virtual_fail_empty"));
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
        auto* msg = static_cast<McjThrowable*>(ex)->detail_message;
        CHECK(msg != nullptr && msg->to_utf8() == "virtual_fail_empty");
    }
    CHECK(caught);

    // 4b. Unterminated err_buf is NUL-clamped safely
    caught = false;
    try {
        mcjc_jni_load_library(mcj_str_from_utf8("virtual_fail_unterm"));
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
        auto* msg = static_cast<McjThrowable*>(ex)->detail_message;
        CHECK(msg != nullptr && msg->to_utf8().size() == 511 && msg->to_utf8()[0] == 'E');
    }
    CHECK(caught);

    // 5. Pending JNI exception in hook -> propagates, discards regExc
    caught = false;
    try {
        mcjc_jni_load_library(mcj_str_from_utf8("virtual_throw"));
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_ILLEGAL_STATE_EXCEPTION);
        auto* msg = static_cast<McjThrowable*>(ex)->detail_message;
        CHECK(msg != nullptr && msg->to_utf8() == "hook-pending-ise");
    }
    CHECK(caught);

    caught = false;
    try {
        (void)mcjc_jni_resolve("fr57/NativeHost", "regExc", "()I", 1, nullptr);
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
    }
    CHECK(caught);

    // 6. Fallback -> OS dlopen fails with UnsatisfiedLinkError
    size_t before = g_loads.size();
    caught = false;
    try {
        mcjc_jni_load_library(mcj_str_from_utf8("definitely_nonexistent_fr57_xyz"));
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
    }
    CHECK(caught && g_loads.size() == before + 1);

    // 7. Resolve hook: exact mangled overload is probed before short symbol (FR-60)
    g_resolves.clear();
    void* cache_ping = nullptr;
    void* fn_ping = mcjc_jni_resolve("fr57/NativeHost", "ping", "(I)I", 1, &cache_ping);
    CHECK(fn_ping == reinterpret_cast<void*>(impl_ping));
    CHECK(cache_ping == fn_ping);
    CHECK(g_resolves.size() == 2);
    CHECK(g_resolves[0].symbol == "Java_fr57_NativeHost_ping__I");
    CHECK(g_resolves[1].symbol == "Java_fr57_NativeHost_ping");
    CHECK(g_resolves[0].owner == "fr57/NativeHost" && g_resolves[0].name == "ping" &&
          g_resolves[0].desc == "(I)I" && g_resolves[0].is_static == 1);

    // Cached second resolve does not re-invoke hook
    void* fn_ping2 = mcjc_jni_resolve("fr57/NativeHost", "ping", "(I)I", 1, &cache_ping);
    CHECK(fn_ping2 == fn_ping && g_resolves.size() == 2);

    // Overloaded symbol: hits exact overload on first probe
    void* cache_ov = nullptr;
    void* fn_ov = mcjc_jni_resolve("fr57/NativeHost", "ov", "(I)I", 1, &cache_ov);
    CHECK(fn_ov == reinterpret_cast<void*>(impl_ov_i));
    CHECK(cache_ov == fn_ov);
    CHECK(g_resolves.size() == 3);
    CHECK(g_resolves[2].symbol == "Java_fr57_NativeHost_ov__I");

    // 0-arg overload when both short `nativeFoo` and `nativeFoo__` exist -> `__` wins
    g_resolves.clear();
    void* cache_foo0 = nullptr;
    void* fn_foo0 = mcjc_jni_resolve("fr57/NativeHost", "nativeFoo", "()Z", 1, &cache_foo0);
    CHECK(fn_foo0 == reinterpret_cast<void*>(impl_foo_0));
    CHECK(cache_foo0 == fn_foo0);
    CHECK(g_resolves.size() == 1 && g_resolves[0].symbol == "Java_fr57_NativeHost_nativeFoo__");

    // 1-arg overload `nativeFoo(J)Z` -> `__J` wins over short
    void* cache_fooj = nullptr;
    void* fn_fooj = mcjc_jni_resolve("fr57/NativeHost", "nativeFoo", "(J)Z", 1, &cache_fooj);
    CHECK(fn_fooj == reinterpret_cast<void*>(impl_foo_j));
    CHECK(cache_fooj == fn_fooj);
    CHECK(g_resolves.size() == 2 && g_resolves[1].symbol == "Java_fr57_NativeHost_nativeFoo__J");

    // Non-overloaded `nativeBar(I)I` with only short export -> falls back to short
    void* cache_bar = nullptr;
    void* fn_bar = mcjc_jni_resolve("fr57/NativeHost", "nativeBar", "(I)I", 1, &cache_bar);
    CHECK(fn_bar == reinterpret_cast<void*>(impl_bar));
    CHECK(cache_bar == fn_bar);
    CHECK(g_resolves.size() == 4);
    CHECK(g_resolves[2].symbol == "Java_fr57_NativeHost_nativeBar__I");
    CHECK(g_resolves[3].symbol == "Java_fr57_NativeHost_nativeBar");

    // Instance native method (is_static == 0)
    void* cache_inst = nullptr;
    void* fn_inst = mcjc_jni_resolve("fr57/NativeHost", "instFn", "(I)I", 0, &cache_inst);
    CHECK(fn_inst == reinterpret_cast<void*>(impl_inst_fn));
    CHECK(g_resolves.back().is_static == 0);

    // Missing 0-arg symbol probes trailing `__` then short, then throws UnsatisfiedLinkError
    size_t before_missing = g_resolves.size();
    caught = false;
    try {
        (void)mcjc_jni_resolve("fr57/NativeHost", "missing", "()V", 1, nullptr);
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
    }
    CHECK(caught && g_resolves.size() == before_missing + 2);
    CHECK(g_resolves[before_missing].symbol == "Java_fr57_NativeHost_missing__");
    CHECK(g_resolves[before_missing + 1].symbol == "Java_fr57_NativeHost_missing");

    // 8. Clearing hooks with nullptr bypasses hooks
    size_t loads_before_clear = g_loads.size();
    size_t res_before_clear = g_resolves.size();
    mcj_jni_set_library_hooks(nullptr, nullptr);
    caught = false;
    try {
        mcjc_jni_load_library(mcj_str_from_utf8("virtual_lib"));
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
    }
    CHECK(caught && g_loads.size() == loads_before_clear);
    caught = false;
    try {
        (void)mcjc_jni_resolve("fr57/NativeHost", "missing", "()V", 1, nullptr);
    } catch (McjObj* ex) {
        caught = (ex->klass->cls_id == MCJ_CID_UNSATISFIED_LINK_ERROR);
    }
    CHECK(caught && g_resolves.size() == res_before_clear);
}

jobject call_new_object_v(JNIEnv* env, jclass cls, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jobject r = env->NewObjectV(cls, mid, ap);
    va_end(ap);
    return r;
}

jobject call_obj_v(JNIEnv* env, jobject obj, jmethodID mid, ...) {
    va_list ap;
    va_start(ap, mid);
    jobject r = env->CallObjectMethodV(obj, mid, ap);
    va_end(ap);
    return r;
}

void test_builtin_method_ids() {
    auto* env = static_cast<JNIEnv*>(mcjc_jni_env());
    CHECK(env != nullptr);
    CHECK(env->PushLocalFrame(128) == 0);

    // 1. ClassLoader.loadClass & Class.getName
    jclass cl_cls = env->FindClass("java/lang/ClassLoader");
    jclass cls_cls = env->FindClass("java/lang/Class");
    CHECK_NO_EXC(env);
    jmethodID get_sys_cl = env->GetStaticMethodID(cl_cls, "getSystemClassLoader", "()Ljava/lang/ClassLoader;");
    jmethodID load_cls = env->GetMethodID(cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jmethodID get_name = env->GetMethodID(cls_cls, "getName", "()Ljava/lang/String;");
    CHECK(get_sys_cl && load_cls && get_name);
    jobject sys_cl = env->CallStaticObjectMethod(cl_cls, get_sys_cl);
    jobject loaded = env->CallObjectMethod(sys_cl, load_cls, env->NewStringUTF("java.lang.String"));
    CHECK_NO_EXC(env);
    auto name_s = static_cast<jstring>(env->CallObjectMethod(loaded, get_name));
    CHECK(jstr_to_utf8(env, name_s) == "java.lang.String");
    jmethodID is_iface = env->GetMethodID(cls_cls, "isInterface", "()Z");
    jmethodID is_array = env->GetMethodID(cls_cls, "isArray", "()Z");
    CHECK(env->CallBooleanMethod(loaded, is_iface) == JNI_FALSE);
    CHECK(env->CallBooleanMethod(loaded, is_array) == JNI_FALSE);
    jclass list_cls = env->FindClass("java/util/List");
    CHECK(env->CallBooleanMethod(list_cls, is_iface) == JNI_TRUE);

    // 2. Builtin no-arg <init>()V via NewObject / NewObjectV / NewObjectA
    jclass al_cls = env->FindClass("java/util/ArrayList");
    jclass hm_cls = env->FindClass("java/util/HashMap");
    jclass hs_cls = env->FindClass("java/util/HashSet");
    jclass obj_cls = env->FindClass("java/lang/Object");
    jclass re_cls = env->FindClass("java/lang/RuntimeException");
    jclass ex_cls = env->FindClass("java/lang/Exception");
    jclass th_cls = env->FindClass("java/lang/Throwable");
    jclass sb_cls = env->FindClass("java/lang/StringBuilder");
    CHECK_NO_EXC(env);

    jmethodID al_init = env->GetMethodID(al_cls, "<init>", "()V");
    jmethodID hm_init = env->GetMethodID(hm_cls, "<init>", "()V");
    jmethodID hs_init = env->GetMethodID(hs_cls, "<init>", "()V");
    jmethodID obj_init = env->GetMethodID(obj_cls, "<init>", "()V");
    jmethodID re_init = env->GetMethodID(re_cls, "<init>", "()V");
    jmethodID ex_init = env->GetMethodID(ex_cls, "<init>", "()V");
    jmethodID th_init = env->GetMethodID(th_cls, "<init>", "()V");
    jmethodID sb_init = env->GetMethodID(sb_cls, "<init>", "()V");
    CHECK(al_init && hm_init && hs_init && obj_init && re_init && ex_init && th_init && sb_init);

    jobject al = env->NewObject(al_cls, al_init);
    jobject hm = call_new_object_v(env, hm_cls, hm_init);
    jobject hs = env->NewObjectA(hs_cls, hs_init, nullptr);
    jobject obj = env->NewObject(obj_cls, obj_init);
    jobject re = env->NewObject(re_cls, re_init);
    jobject ex = env->NewObject(ex_cls, ex_init);
    jobject th = env->NewObject(th_cls, th_init);
    jobject sb = env->NewObject(sb_cls, sb_init);
    CHECK_NO_EXC(env);
    CHECK(al && hm && hs && obj && re && ex && th && sb);

    // Constructors are NOT inherited by user subclass without no-arg ctor.
    jclass sub_list_cls = env->FindClass("fr57/NoDefaultList");
    CHECK(env->GetMethodID(sub_list_cls, "<init>", "()V") == nullptr);
    CHECK_EXC(env, "java/lang/NoSuchMethodError");

    // Throwable message ctor & getMessage
    jmethodID re_init_s = env->GetMethodID(re_cls, "<init>", "(Ljava/lang/String;)V");
    jmethodID th_get_msg = env->GetMethodID(th_cls, "getMessage", "()Ljava/lang/String;");
    jobject re2 = env->NewObject(re_cls, re_init_s, env->NewStringUTF("boom"));
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(re2, th_get_msg))) == "boom");

    // StringBuilder append / length / toString
    jmethodID sb_app_s = env->GetMethodID(sb_cls, "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;");
    jmethodID sb_app_i = env->GetMethodID(sb_cls, "append", "(I)Ljava/lang/StringBuilder;");
    jmethodID sb_len = env->GetMethodID(sb_cls, "length", "()I");
    jmethodID sb_str = env->GetMethodID(sb_cls, "toString", "()Ljava/lang/String;");
    env->CallObjectMethod(sb, sb_app_s, env->NewStringUTF("v="));
    env->CallObjectMethod(sb, sb_app_i, 42);
    CHECK(env->CallIntMethod(sb, sb_len) == 4);
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(sb, sb_str))) == "v=42");

    // 3. Collection.* & List.*
    jclass col_cls = env->FindClass("java/util/Collection");
    jmethodID col_add = env->GetMethodID(col_cls, "add", "(Ljava/lang/Object;)Z");
    jmethodID col_size = env->GetMethodID(col_cls, "size", "()I");
    jmethodID col_empty = env->GetMethodID(col_cls, "isEmpty", "()Z");
    jmethodID col_contains = env->GetMethodID(col_cls, "contains", "(Ljava/lang/Object;)Z");
    jmethodID col_remove = env->GetMethodID(col_cls, "remove", "(Ljava/lang/Object;)Z");
    jmethodID col_clear = env->GetMethodID(col_cls, "clear", "()V");
    jmethodID col_iter = env->GetMethodID(col_cls, "iterator", "()Ljava/util/Iterator;");
    jmethodID col_to_arr = env->GetMethodID(col_cls, "toArray", "()[Ljava/lang/Object;");
    CHECK(col_add && col_size && col_empty && col_contains && col_remove && col_clear && col_iter && col_to_arr);

    // Also verify lookup directly on concrete ArrayList / HashSet inherits Collection/List
    CHECK(env->GetMethodID(al_cls, "add", "(Ljava/lang/Object;)Z") != nullptr);
    CHECK(env->GetMethodID(hs_cls, "add", "(Ljava/lang/Object;)Z") != nullptr);

    jstring s_a = env->NewStringUTF("a");
    jstring s_b = env->NewStringUTF("b");
    jstring s_c = env->NewStringUTF("c");
    CHECK(env->CallBooleanMethod(al, col_empty) == JNI_TRUE);
    CHECK(env->CallBooleanMethod(al, col_add, s_a) == JNI_TRUE);
    CHECK(env->CallBooleanMethod(al, col_add, s_c) == JNI_TRUE);
    CHECK(env->CallBooleanMethod(hs, col_add, s_a) == JNI_TRUE);
    CHECK(env->CallBooleanMethod(hs, col_add, s_a) == JNI_FALSE);
    CHECK(env->CallIntMethod(hs, col_size) == 1);

    jmethodID list_add_i = env->GetMethodID(list_cls, "add", "(ILjava/lang/Object;)V");
    jmethodID list_get = env->GetMethodID(list_cls, "get", "(I)Ljava/lang/Object;");
    jmethodID list_set = env->GetMethodID(list_cls, "set", "(ILjava/lang/Object;)Ljava/lang/Object;");
    jmethodID list_rem_i = env->GetMethodID(list_cls, "remove", "(I)Ljava/lang/Object;");
    jmethodID list_idx = env->GetMethodID(list_cls, "indexOf", "(Ljava/lang/Object;)I");
    jmethodID list_last = env->GetMethodID(list_cls, "lastIndexOf", "(Ljava/lang/Object;)I");
    jmethodID list_sub = env->GetMethodID(list_cls, "subList", "(II)Ljava/util/List;");
    CHECK(list_add_i && list_get && list_set && list_rem_i && list_idx && list_last && list_sub);

    env->CallVoidMethod(al, list_add_i, 1, s_b);
    CHECK(env->CallIntMethod(al, col_size) == 3);
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(al, list_get, 1))) == "b");
    jobject prev = env->CallObjectMethod(al, list_set, 1, s_a);
    CHECK(jstr_to_utf8(env, static_cast<jstring>(prev)) == "b");
    CHECK(env->CallIntMethod(al, list_idx, s_a) == 0);
    CHECK(env->CallIntMethod(al, list_last, s_a) == 1);
    jobject sub = env->CallObjectMethod(al, list_sub, 1, 3);
    CHECK(env->CallIntMethod(sub, col_size) == 2);
    CHECK(env->CallBooleanMethod(al, col_contains, s_c) == JNI_TRUE);
    env->CallObjectMethod(al, list_rem_i, 1);
    CHECK(env->CallBooleanMethod(al, col_remove, s_a) == JNI_TRUE);
    CHECK(env->CallIntMethod(al, col_size) == 1);
    auto arr_obj = static_cast<jobjectArray>(env->CallObjectMethod(al, col_to_arr));
    CHECK(env->GetArrayLength(arr_obj) == 1);
    jobject it = env->CallObjectMethod(al, col_iter);
    jclass it_cls = env->FindClass("java/util/Iterator");
    jmethodID it_has = env->GetMethodID(it_cls, "hasNext", "()Z");
    jmethodID it_next = env->GetMethodID(it_cls, "next", "()Ljava/lang/Object;");
    CHECK(env->CallBooleanMethod(it, it_has) == JNI_TRUE);
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(it, it_next))) == "c");
    env->CallVoidMethod(al, col_clear);
    CHECK(env->CallBooleanMethod(al, col_empty) == JNI_TRUE);

    // Static interface methods on List must NOT be inherited by ArrayList.
    CHECK(env->GetStaticMethodID(list_cls, "of", "()Ljava/util/List;") != nullptr);
    CHECK(env->GetStaticMethodID(al_cls, "of", "()Ljava/util/List;") == nullptr);
    CHECK_EXC(env, "java/lang/NoSuchMethodError");

    // 4. Map.*
    jclass map_cls = env->FindClass("java/util/Map");
    jmethodID map_put = env->GetMethodID(map_cls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    jmethodID map_get = env->GetMethodID(map_cls, "get", "(Ljava/lang/Object;)Ljava/lang/Object;");
    jmethodID map_god = env->GetMethodID(map_cls, "getOrDefault", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    jmethodID map_pia = env->GetMethodID(map_cls, "putIfAbsent", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    jmethodID map_size = env->GetMethodID(map_cls, "size", "()I");
    jmethodID map_ck = env->GetMethodID(map_cls, "containsKey", "(Ljava/lang/Object;)Z");
    jmethodID map_cv = env->GetMethodID(map_cls, "containsValue", "(Ljava/lang/Object;)Z");
    jmethodID map_ks = env->GetMethodID(map_cls, "keySet", "()Ljava/util/Set;");
    jmethodID map_vals = env->GetMethodID(map_cls, "values", "()Ljava/util/Collection;");
    jmethodID map_es = env->GetMethodID(map_cls, "entrySet", "()Ljava/util/Set;");
    jmethodID map_rem = env->GetMethodID(map_cls, "remove", "(Ljava/lang/Object;)Ljava/lang/Object;");
    jmethodID map_clear = env->GetMethodID(map_cls, "clear", "()V");
    CHECK(map_put && map_get && map_god && map_pia && map_size && map_ck && map_cv &&
          map_ks && map_vals && map_es && map_rem && map_clear);

    CHECK(env->CallObjectMethod(hm, map_put, s_a, s_b) == nullptr);
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(hm, map_pia, s_a, s_c))) == "b");
    CHECK(jstr_to_utf8(env, static_cast<jstring>(call_obj_v(env, hm, map_get, s_a))) == "b");
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(hm, map_god, s_c, s_a))) == "a");
    CHECK(env->CallIntMethod(hm, map_size) == 1);
    CHECK(env->CallBooleanMethod(hm, map_ck, s_a) == JNI_TRUE);
    CHECK(env->CallBooleanMethod(hm, map_cv, s_b) == JNI_TRUE);
    CHECK(env->CallIntMethod(env->CallObjectMethod(hm, map_ks), col_size) == 1);
    CHECK(env->CallIntMethod(env->CallObjectMethod(hm, map_vals), col_size) == 1);
    jobject es = env->CallObjectMethod(hm, map_es);
    jobject entry = env->CallObjectMethod(env->CallObjectMethod(es, col_iter), it_next);
    jclass me_cls = env->FindClass("java/util/Map$Entry");
    jmethodID me_k = env->GetMethodID(me_cls, "getKey", "()Ljava/lang/Object;");
    jmethodID me_v = env->GetMethodID(me_cls, "getValue", "()Ljava/lang/Object;");
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(entry, me_k))) == "a");
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(entry, me_v))) == "b");
    env->CallObjectMethod(hm, map_rem, s_a);
    CHECK(env->CallIntMethod(hm, map_size) == 0);
    env->CallVoidMethod(hm, map_clear);

    // 5. Arrays.asList
    jclass arrays_cls = env->FindClass("java/util/Arrays");
    jmethodID as_list = env->GetStaticMethodID(arrays_cls, "asList", "([Ljava/lang/Object;)Ljava/util/List;");
    CHECK(as_list != nullptr);
    jobjectArray oa = env->NewObjectArray(2, obj_cls, nullptr);
    env->SetObjectArrayElement(oa, 0, s_a);
    env->SetObjectArrayElement(oa, 1, s_b);
    jobject asl = env->CallStaticObjectMethod(arrays_cls, as_list, oa);
    CHECK(env->CallIntMethod(asl, col_size) == 2);
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(asl, list_get, 1))) == "b");

    // 6. Runnable.run & Object.toString (including virtual dispatch to user override)
    jclass run_cls = env->FindClass("java/lang/Runnable");
    jmethodID run_mid = env->GetMethodID(run_cls, "run", "()V");
    jmethodID to_str_mid = env->GetMethodID(obj_cls, "toString", "()Ljava/lang/String;");
    jmethodID eq_mid = env->GetMethodID(obj_cls, "equals", "(Ljava/lang/Object;)Z");
    jmethodID hc_mid = env->GetMethodID(obj_cls, "hashCode", "()I");
    CHECK(run_mid && to_str_mid && eq_mid && hc_mid);

    auto* cust = mcj_alloc<CustomObj>(&kCustomCls);
    McjGcKeep _kc(cust);
    jobject cust_ref = env->NewLocalRef(reinterpret_cast<jobject>(cust));
    env->CallVoidMethod(cust_ref, run_mid);
    CHECK(cust->runs == 10);
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(cust_ref, to_str_mid))) == "custom-override");
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(s_a, to_str_mid))) == "a");
    CHECK(env->CallBooleanMethod(obj, eq_mid, obj) == JNI_TRUE);
    (void)env->CallIntMethod(obj, hc_mid);

    // 7. ByteBuffer.allocateDirect
    jclass bb_cls = env->FindClass("java/nio/ByteBuffer");
    jmethodID alloc_dir = env->GetStaticMethodID(bb_cls, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
    jmethodID is_dir = env->GetMethodID(bb_cls, "isDirect", "()Z");
    jmethodID cap_mid = env->GetMethodID(bb_cls, "capacity", "()I");
    CHECK(alloc_dir && is_dir && cap_mid);
    jobject db = env->CallStaticObjectMethod(bb_cls, alloc_dir, 64);
    CHECK_NO_EXC(env);
    CHECK(db != nullptr);
    CHECK(env->GetDirectBufferAddress(db) != nullptr);
    CHECK(env->GetDirectBufferCapacity(db) == 64);
    CHECK(env->CallBooleanMethod(db, is_dir) == JNI_TRUE);
    CHECK(env->CallIntMethod(db, cap_mid) == 64);

    // 8. Boxed valueOf / *Value (including CallStaticObjectMethodA and signed/unsigned edges)
    auto check_box = [&](const char* cname, const char* vof_desc, jvalue arg,
                         const char* unbox_name, const char* unbox_desc) -> jobject {
        jclass c = env->FindClass(cname);
        jmethodID sm = env->GetStaticMethodID(c, "valueOf", vof_desc);
        CHECK(sm != nullptr);
        jobject b = env->CallStaticObjectMethodA(c, sm, &arg);
        CHECK_NO_EXC(env);
        CHECK(b != nullptr);
        CHECK(env->GetMethodID(c, unbox_name, unbox_desc) != nullptr);
        return b;
    };

    jvalue v{};
    v.z = JNI_TRUE;
    jobject bz = check_box("java/lang/Boolean", "(Z)Ljava/lang/Boolean;", v, "booleanValue", "()Z");
    CHECK(env->CallBooleanMethod(bz, env->GetMethodID(env->FindClass("java/lang/Boolean"), "booleanValue", "()Z")) == JNI_TRUE);

    v.b = static_cast<jbyte>(-42);
    jobject bb = check_box("java/lang/Byte", "(B)Ljava/lang/Byte;", v, "byteValue", "()B");
    CHECK(env->CallByteMethod(bb, env->GetMethodID(env->FindClass("java/lang/Byte"), "byteValue", "()B")) == -42);

    v.s = static_cast<jshort>(-1234);
    jobject bs = check_box("java/lang/Short", "(S)Ljava/lang/Short;", v, "shortValue", "()S");
    CHECK(env->CallShortMethod(bs, env->GetMethodID(env->FindClass("java/lang/Short"), "shortValue", "()S")) == -1234);

    v.c = static_cast<jchar>(0x03B1); // Greek alpha
    jobject bc = check_box("java/lang/Character", "(C)Ljava/lang/Character;", v, "charValue", "()C");
    CHECK(env->CallCharMethod(bc, env->GetMethodID(env->FindClass("java/lang/Character"), "charValue", "()C")) == 0x03B1);

    v.i = -100000;
    jobject bi = check_box("java/lang/Integer", "(I)Ljava/lang/Integer;", v, "intValue", "()I");
    CHECK(env->CallIntMethod(bi, env->GetMethodID(env->FindClass("java/lang/Integer"), "intValue", "()I")) == -100000);
    // Inherited Number.*Value on Integer
    jclass num_cls = env->FindClass("java/lang/Number");
    CHECK(env->CallLongMethod(bi, env->GetMethodID(num_cls, "longValue", "()J")) == -100000LL);

    v.j = 0x123456789ABCLL;
    jobject bj = check_box("java/lang/Long", "(J)Ljava/lang/Long;", v, "longValue", "()J");
    CHECK(env->CallLongMethod(bj, env->GetMethodID(env->FindClass("java/lang/Long"), "longValue", "()J")) == 0x123456789ABCLL);

    v.f = 3.25f;
    jobject bf = check_box("java/lang/Float", "(F)Ljava/lang/Float;", v, "floatValue", "()F");
    CHECK(std::fabs(env->CallFloatMethod(bf, env->GetMethodID(env->FindClass("java/lang/Float"), "floatValue", "()F")) - 3.25f) < 1e-6f);

    v.d = -2.75;
    jobject bd = check_box("java/lang/Double", "(D)Ljava/lang/Double;", v, "doubleValue", "()D");
    CHECK(std::fabs(env->CallDoubleMethod(bd, env->GetMethodID(env->FindClass("java/lang/Double"), "doubleValue", "()D")) - (-2.75)) < 1e-12);

    // Wrong static-ness must return NULL + NoSuchMethodError.
    CHECK(env->GetMethodID(env->FindClass("java/lang/Integer"), "valueOf", "(I)Ljava/lang/Integer;") == nullptr);
    CHECK_EXC(env, "java/lang/NoSuchMethodError");

    // 9. Verify GC safety while JNI locals are live.
    mcj_gc_collect();
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(sb, sb_str))) == "v=42");
    CHECK(jstr_to_utf8(env, static_cast<jstring>(env->CallObjectMethod(cust_ref, to_str_mid))) == "custom-override");

    env->PopLocalFrame(nullptr);
    CHECK_NO_EXC(env);
    mcjc_jni_check_exception();
}

void test_dlsym_overload_so(const char* so_path) {
    mcjc_jni_load(mcj_str_from_utf8(so_path));
    auto* env = static_cast<JNIEnv*>(mcjc_jni_env());
    void* c_foo0 = nullptr;
    auto foo0 = reinterpret_cast<jboolean (JNICALL*)(JNIEnv*, jclass)>(
        mcjc_jni_resolve("fr60/DlsymHost", "nativeFoo", "()Z", 1, &c_foo0));
    CHECK(foo0 != nullptr && foo0(env, nullptr) == JNI_TRUE);

    void* c_fooj = nullptr;
    auto fooj = reinterpret_cast<jboolean (JNICALL*)(JNIEnv*, jclass, jlong)>(
        mcjc_jni_resolve("fr60/DlsymHost", "nativeFoo", "(J)Z", 1, &c_fooj));
    CHECK(fooj != nullptr && fooj != reinterpret_cast<void*>(foo0));
    CHECK(fooj(env, nullptr, 7) == JNI_TRUE && fooj(env, nullptr, 8) == JNI_FALSE);

    void* c_bar = nullptr;
    auto bar = reinterpret_cast<jint (JNICALL*)(JNIEnv*, jclass, jint)>(
        mcjc_jni_resolve("fr60/DlsymHost", "nativeBar", "(I)I", 1, &c_bar));
    CHECK(bar != nullptr && bar(env, nullptr, 5) == 15);
}

} // namespace

int main(int argc, char** argv) {
    mcj_rt_init(argc, argv);
    mcj_register_class(&kCustomCls);
    mcj_register_class(&kSubListCls);
    mcj_register_class(&kNativeHostCls);
    mcj_register_class(&kDlsymHostCls);

    test_library_and_resolve_hooks();
    if (argc >= 3 && std::strcmp(argv[1], "--dlsym-so") == 0) {
        test_dlsym_overload_so(argv[2]);
    }
    test_builtin_method_ids();

    std::printf("FR57_JNI_OK checks=%d gc=%d\n", g_checks, MCJ_GC_MODE);
    mcj_rt_shutdown();
    return 0;
}
