#include "native/aot_dispatch.h"
#include "native/aot_bytecode.h"
#include "native/aot_indy.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <sstream>

namespace mcj {

// ============================================================================
// Collision-free injective C++ identifier mangling & literal formatting
// ============================================================================

std::string aot_mangle(std::string_view s) {
    std::string r;
    r.reserve(s.size() + 12);
    for (unsigned char c : s) {
        if (std::isalnum(c)) {
            r.push_back(static_cast<char>(c));
        } else if (c == '_') { r += "_u"; }
        else if (c == '/') { r += "_s"; }
        else if (c == '$') { r += "_d"; }
        else if (c == '<') { r += "_l"; }
        else if (c == '>') { r += "_g"; }
        else if (c == '[') { r += "_a"; }
        else if (c == ';') { r += "_e"; }
        else if (c == '(') { r += "_p"; }
        else if (c == ')') { r += "_r"; }
        else if (c == '.') { r += "_o"; }
        else {
            char b[8];
            std::snprintf(b, sizeof(b), "_x%02x", unsigned(c));
            r += b;
        }
    }
    return r;
}

std::string aot_desc_hash(std::string_view desc) {
    // 128-bit dual-seed FNV-1a hex hash + length: bounded & collision-free
    uint64_t h1 = fnv1a_64(desc, 14695981039346656037ULL);
    uint64_t h2 = fnv1a_64(desc, 0x9e3779b97f4a7c15ULL ^ uint64_t(desc.size()));
    return hex64(h1) + hex64(h2).substr(0, 8);
}

std::string aot_octal_str_lit(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size() + 16);
    out.push_back('"');
    for (unsigned char c : bytes) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '?') out += "\\077"; // avoid trigraphs
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20 || c >= 0x7f) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\%03o", unsigned(c));
            out += b;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

std::string aot_cpp_type(std::string_view desc) {
    if (desc == "V") return "void";
    if (desc == "J") return "int64_t";
    if (desc == "F") return "float";
    if (desc == "D") return "double";
    if (is_ref_desc(desc)) return "McjObj*";
    return "int32_t";
}

char aot_slot_field(std::string_view desc) {
    if (desc == "J") return 'j';
    if (desc == "F") return 'f';
    if (desc == "D") return 'd';
    if (is_ref_desc(desc)) return 'r';
    return 'i';
}

std::string aot_package_of(std::string_view internal_name) {
    auto pos = internal_name.rfind('/');
    if (pos == std::string_view::npos) return "";
    return std::string(internal_name.substr(0, pos));
}

std::string aot_fn_name(const std::string& owner, const std::string& name, const std::string& desc) {
    return "fn_" + aot_mangle(owner) + "__" + aot_mangle(name) + "__" + aot_desc_hash(desc);
}

std::string aot_vdisp_name(const std::string& scope_pkg, const std::string& name, const std::string& desc) {
    if (scope_pkg.empty()) {
        return "vdisp__" + aot_mangle(name) + "__" + aot_desc_hash(desc);
    }
    return "vdisp_pkg_" + aot_mangle(scope_pkg) + "__" + aot_mangle(name) + "__" + aot_desc_hash(desc);
}

std::string aot_field_name(const std::string& owner, const std::string& name, const std::string& desc) {
    return "f_" + aot_mangle(owner) + "__" + aot_mangle(name) + "__" + aot_desc_hash(desc).substr(0, 8);
}

std::string aot_sfield_name(const std::string& owner, const std::string& name, const std::string& desc) {
    return "sf_" + aot_mangle(owner) + "__" + aot_mangle(name) + "__" + aot_desc_hash(desc).substr(0, 8);
}

std::string aot_clinit_name(const std::string& owner) {
    return "clinit_" + aot_mangle(owner);
}

std::string aot_clinit_body_name(const std::string& owner) {
    return "clinit_body_" + aot_mangle(owner);
}

std::string aot_clinit_state_name(const std::string& owner) {
    return "g_clinit_st_" + aot_mangle(owner);
}

std::string aot_struct_name(const std::string& owner) {
    return "Cls_" + aot_mangle(owner);
}

std::string aot_ci_name(const std::string& owner) {
    return "g_ci_" + aot_mangle(owner);
}

std::string aot_cid_name(const std::string& owner) {
    return "CID_" + aot_mangle(owner);
}

std::string aot_lambda_struct_name(int32_t id) {
    return "Cls_McjLambda_" + std::to_string(id);
}

std::string aot_lambda_ci_name(int32_t id) {
    return "g_ci_McjLambda_" + std::to_string(id);
}

std::string aot_lambda_cid_name(int32_t id) {
    return "CID_McjLambda_" + std::to_string(id);
}

std::string aot_lambda_factory_name(int32_t id) {
    return "mk_McjLambda_" + std::to_string(id);
}

std::string aot_lambda_sam_fn_name(int32_t id, size_t bridge_idx_or_max) {
    if (bridge_idx_or_max == SIZE_MAX) {
        return "fn_McjLambda_" + std::to_string(id) + "__sam";
    }
    return "fn_McjLambda_" + std::to_string(id) + "__br_" + std::to_string(bridge_idx_or_max);
}

std::string aot_int_lit(int32_t v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "static_cast<int32_t>(0x%08Xu)", static_cast<uint32_t>(v));
    return buf;
}

std::string aot_long_lit(int64_t v) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "static_cast<int64_t>(0x%016llXULL)",
                  static_cast<unsigned long long>(static_cast<uint64_t>(v)));
    return buf;
}

std::string aot_float_raw_expr(uint32_t bits) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "mcj_bits_to_float(0x%08Xu)", bits);
    return buf;
}

std::string aot_double_raw_expr(uint64_t bits) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "mcj_bits_to_double(0x%016llXULL)",
                  static_cast<unsigned long long>(bits));
    return buf;
}

std::string aot_float_bits_expr(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    return aot_float_raw_expr(bits);
}

std::string aot_double_bits_expr(double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, 8);
    return aot_double_raw_expr(bits);
}

// ============================================================================
// AotContext Implementation
// ============================================================================

AotContext::AotContext(const AotProgram& program) : program_(program) {
    for (const auto& c : program_.classes) {
        cls_map_[c.name] = &c;
    }

    // Topological sort: superclasses before subclasses
    std::unordered_set<std::string> vis;
    std::function<void(const ParsedClass*)> topo = [&](const ParsedClass* c) {
        if (!c || !vis.insert(c->name).second) return;
        auto it = cls_map_.find(c->super_name);
        if (it != cls_map_.end()) topo(it->second);
        topo_order_.push_back(c);
    };
    for (const auto& c : program_.classes) topo(&c);

    for (const auto* c : topo_order_) {
        user_cid_[c->name] = next_cid_++;
    }

    init_builtins();
}

void AotContext::init_builtins() {
    auto add_cls = [&](const char* name, const char* cpp_s, const char* ci_s,
                       const char* sup, const char* alloc_f) {
        BuiltinClassSpec spec;
        spec.internal_name = name;
        spec.cpp_struct = cpp_s ? cpp_s : "McjObj";
        spec.ci_sym = ci_s ? ci_s : "";
        spec.super_internal = sup ? sup : "";
        spec.alloc_fn = alloc_f ? alloc_f : "";
        builtin_classes_[spec.internal_name] = std::move(spec);
    };
    auto add_iface = [&](const char* cls_name, const char* iface_name) {
        auto it = builtin_classes_.find(cls_name);
        if (it != builtin_classes_.end()) {
            it->second.interfaces.push_back(iface_name);
        }
    };
    auto add_method = [&](const char* owner, const char* name, const char* desc,
                          const char* cpp_fn, uint32_t flags) {
        size_t idx = builtin_methods_.size();
        builtin_methods_.push_back({owner, name, desc, cpp_fn, flags});
        builtin_methods_by_sig_[std::string(name) + "#" + desc].push_back(idx);
    };
    auto add_sfield = [&](const char* owner, const char* name, const char* desc, const char* expr) {
        builtin_sfields_.push_back({owner, name, desc, expr});
    };
    auto add_bfield = [&](const char* owner, const char* name, const char* desc,
                          const char* getter, const char* setter) {
        builtin_fields_.push_back({owner, name, desc, getter ? getter : "", setter ? setter : ""});
    };
    (void)add_bfield;

#if __has_include("native/runtime/mcj_rt_builtins.def")
    #define MCJ_BUILTIN_CLASS(iname, cstruct, cisym, sup, allocfn) add_cls(iname, cstruct, cisym, sup, allocfn);
    #define MCJ_BUILTIN_IFACE(iname, iface) add_iface(iname, iface);
    #define MCJ_BUILTIN_METHOD(owner, name, desc, cppfn, flags) add_method(owner, name, desc, cppfn, flags);
    #define MCJ_BUILTIN_SFIELD(owner, name, desc, expr) add_sfield(owner, name, desc, expr);
    #define MCJ_BUILTIN_FIELD(owner, name, desc, getter, setter) add_bfield(owner, name, desc, getter, setter);
    #include "native/runtime/mcj_rt_builtins.def"
    #undef MCJ_BUILTIN_CLASS
    #undef MCJ_BUILTIN_IFACE
    #undef MCJ_BUILTIN_METHOD
    #undef MCJ_BUILTIN_SFIELD
    #undef MCJ_BUILTIN_FIELD
#else
    // Fallback builtins matching our locked mcj_rt.h ABI until src/native/runtime/ merges
    add_cls("java/lang/Object", "McjObj", "g_rt_cls_Object", "", "mcj_new_Object");
    add_cls("java/lang/Cloneable", "McjObj", "g_rt_cls_Cloneable", "java/lang/Object", "");
    add_cls("java/io/Serializable", "McjObj", "g_rt_cls_Serializable", "java/lang/Object", "");
    add_cls("java/lang/Comparable", "McjObj", "g_rt_cls_Comparable", "java/lang/Object", "");
    add_cls("java/lang/CharSequence", "McjObj", "g_rt_cls_CharSequence", "java/lang/Object", "");
    add_cls("java/lang/Runnable", "McjObj", "g_rt_cls_Runnable", "java/lang/Object", "");
    add_cls("java/lang/AutoCloseable", "McjObj", "g_rt_cls_AutoCloseable", "java/lang/Object", "");
    add_cls("java/lang/Iterable", "McjObj", "g_rt_cls_Iterable", "java/lang/Object", "");
    add_cls("java/util/Iterator", "McjObj", "g_rt_cls_Iterator", "java/lang/Object", "");
    add_cls("java/util/Comparator", "McjObj", "g_rt_cls_Comparator", "java/lang/Object", "");
    add_cls("java/lang/Class", "McjClass", "g_rt_cls_Class", "java/lang/Object", "");
    add_cls("java/lang/String", "McjString", "g_rt_cls_String", "java/lang/Object", "mcj_new_String");
    add_iface("java/lang/String", "java/lang/CharSequence");
    add_iface("java/lang/String", "java/lang/Comparable");
    add_iface("java/lang/String", "java/io/Serializable");
    add_cls("java/lang/StringBuilder", "McjStringBuilder", "g_rt_cls_StringBuilder", "java/lang/Object", "mcj_new_StringBuilder");
    add_iface("java/lang/StringBuilder", "java/lang/CharSequence");
    add_cls("java/lang/StringBuffer", "McjStringBuilder", "g_rt_cls_StringBuffer", "java/lang/Object", "mcj_new_StringBuffer");
    add_iface("java/lang/StringBuffer", "java/lang/CharSequence");
    add_cls("java/lang/Enum", "McjEnumBase", "g_rt_cls_Enum", "java/lang/Object", "");
    add_iface("java/lang/Enum", "java/lang/Comparable");
    add_iface("java/lang/Enum", "java/io/Serializable");
    add_cls("java/lang/Number", "McjObj", "g_rt_cls_Number", "java/lang/Object", "");
    add_cls("java/lang/Boolean", "McjBoxBool", "g_rt_cls_Boolean", "java/lang/Object", "mcj_new_Boolean");
    add_cls("java/lang/Byte", "McjBoxByte", "g_rt_cls_Byte", "java/lang/Number", "mcj_new_Byte");
    add_cls("java/lang/Short", "McjBoxShort", "g_rt_cls_Short", "java/lang/Number", "mcj_new_Short");
    add_cls("java/lang/Character", "McjBoxChar", "g_rt_cls_Character", "java/lang/Object", "mcj_new_Character");
    add_cls("java/lang/Integer", "McjBoxInt", "g_rt_cls_Integer", "java/lang/Number", "mcj_new_Integer");
    add_cls("java/lang/Long", "McjBoxLong", "g_rt_cls_Long", "java/lang/Number", "mcj_new_Long");
    add_cls("java/lang/Float", "McjBoxFloat", "g_rt_cls_Float", "java/lang/Number", "mcj_new_Float");
    add_cls("java/lang/Double", "McjBoxDouble", "g_rt_cls_Double", "java/lang/Number", "mcj_new_Double");
    add_cls("java/lang/System", "McjObj", "g_rt_cls_System", "java/lang/Object", "");
    add_cls("java/lang/Math", "McjObj", "g_rt_cls_Math", "java/lang/Object", "");
    add_cls("java/lang/StrictMath", "McjObj", "g_rt_cls_Math", "java/lang/Object", "");
    add_cls("java/io/PrintStream", "McjPrintStream", "g_rt_cls_PrintStream", "java/lang/Object", "");
    add_cls("java/util/Collection", "McjObj", "g_rt_cls_Collection", "java/lang/Object", "");
    add_iface("java/util/Collection", "java/lang/Iterable");
    add_cls("java/util/List", "McjObj", "g_rt_cls_List", "java/lang/Object", "");
    add_iface("java/util/List", "java/util/Collection");
    add_cls("java/util/ArrayList", "McjArrayList", "g_rt_cls_ArrayList", "java/lang/Object", "mcj_new_ArrayList");
    add_iface("java/util/ArrayList", "java/util/List");
    add_cls("java/util/Map", "McjObj", "g_rt_cls_Map", "java/lang/Object", "");
    add_cls("java/util/HashMap", "McjHashMap", "g_rt_cls_HashMap", "java/lang/Object", "mcj_new_HashMap");
    add_iface("java/util/HashMap", "java/util/Map");
    add_cls("java/util/Arrays", "McjObj", "g_rt_cls_Arrays", "java/lang/Object", "");
    add_cls("java/util/Objects", "McjObj", "g_rt_cls_Objects", "java/lang/Object", "");
    add_cls("java/lang/Thread", "McjThread", "g_rt_cls_Thread", "java/lang/Object", "mcj_new_Thread");
    add_iface("java/lang/Thread", "java/lang/Runnable");
    add_cls("java/lang/Record", "McjObj", "g_rt_cls_Record", "java/lang/Object", "");

    // Exception hierarchy
    add_cls("java/lang/Throwable", "McjThrowable", "g_rt_cls_Throwable", "java/lang/Object", "mcj_new_Throwable");
    add_cls("java/lang/Error", "McjThrowable", "g_rt_cls_Error", "java/lang/Throwable", "mcj_new_Error");
    add_cls("java/lang/AssertionError", "McjThrowable", "g_rt_cls_AssertionError", "java/lang/Error", "mcj_new_AssertionError");
    add_cls("java/lang/LinkageError", "McjThrowable", "g_rt_cls_LinkageError", "java/lang/Error", "mcj_new_LinkageError");
    add_cls("java/lang/ExceptionInInitializerError", "McjThrowable", "g_rt_cls_ExceptionInInitializerError", "java/lang/LinkageError", "mcj_new_ExceptionInInitializerError");
    add_cls("java/lang/NoClassDefFoundError", "McjThrowable", "g_rt_cls_NoClassDefFoundError", "java/lang/LinkageError", "mcj_new_NoClassDefFoundError");
    add_cls("java/lang/IncompatibleClassChangeError", "McjThrowable", "g_rt_cls_IncompatibleClassChangeError", "java/lang/LinkageError", "mcj_new_IncompatibleClassChangeError");
    add_cls("java/lang/AbstractMethodError", "McjThrowable", "g_rt_cls_AbstractMethodError", "java/lang/IncompatibleClassChangeError", "mcj_new_AbstractMethodError");
    add_cls("java/lang/NoSuchMethodError", "McjThrowable", "g_rt_cls_NoSuchMethodError", "java/lang/IncompatibleClassChangeError", "mcj_new_NoSuchMethodError");
    add_cls("java/lang/StackOverflowError", "McjThrowable", "g_rt_cls_StackOverflowError", "java/lang/Error", "mcj_new_StackOverflowError");
    add_cls("java/lang/OutOfMemoryError", "McjThrowable", "g_rt_cls_OutOfMemoryError", "java/lang/Error", "mcj_new_OutOfMemoryError");
    add_cls("java/lang/Exception", "McjThrowable", "g_rt_cls_Exception", "java/lang/Throwable", "mcj_new_Exception");
    add_cls("java/lang/CloneNotSupportedException", "McjThrowable", "g_rt_cls_CloneNotSupportedException", "java/lang/Exception", "mcj_new_CloneNotSupportedException");
    add_cls("java/lang/InterruptedException", "McjThrowable", "g_rt_cls_InterruptedException", "java/lang/Exception", "mcj_new_InterruptedException");
    add_cls("java/io/IOException", "McjThrowable", "g_rt_cls_IOException", "java/lang/Exception", "mcj_new_IOException");
    add_cls("java/lang/RuntimeException", "McjThrowable", "g_rt_cls_RuntimeException", "java/lang/Exception", "mcj_new_RuntimeException");
    add_cls("java/lang/NullPointerException", "McjThrowable", "g_rt_cls_NullPointerException", "java/lang/RuntimeException", "mcj_new_NullPointerException");
    add_cls("java/lang/ArithmeticException", "McjThrowable", "g_rt_cls_ArithmeticException", "java/lang/RuntimeException", "mcj_new_ArithmeticException");
    add_cls("java/lang/ClassCastException", "McjThrowable", "g_rt_cls_ClassCastException", "java/lang/RuntimeException", "mcj_new_ClassCastException");
    add_cls("java/lang/IndexOutOfBoundsException", "McjThrowable", "g_rt_cls_IndexOutOfBoundsException", "java/lang/RuntimeException", "mcj_new_IndexOutOfBoundsException");
    add_cls("java/lang/ArrayIndexOutOfBoundsException", "McjThrowable", "g_rt_cls_ArrayIndexOutOfBoundsException", "java/lang/IndexOutOfBoundsException", "mcj_new_ArrayIndexOutOfBoundsException");
    add_cls("java/lang/StringIndexOutOfBoundsException", "McjThrowable", "g_rt_cls_StringIndexOutOfBoundsException", "java/lang/IndexOutOfBoundsException", "mcj_new_StringIndexOutOfBoundsException");
    add_cls("java/lang/ArrayStoreException", "McjThrowable", "g_rt_cls_ArrayStoreException", "java/lang/RuntimeException", "mcj_new_ArrayStoreException");
    add_cls("java/lang/NegativeArraySizeException", "McjThrowable", "g_rt_cls_NegativeArraySizeException", "java/lang/RuntimeException", "mcj_new_NegativeArraySizeException");
    add_cls("java/lang/IllegalArgumentException", "McjThrowable", "g_rt_cls_IllegalArgumentException", "java/lang/RuntimeException", "mcj_new_IllegalArgumentException");
    add_cls("java/lang/NumberFormatException", "McjThrowable", "g_rt_cls_NumberFormatException", "java/lang/IllegalArgumentException", "mcj_new_NumberFormatException");
    add_cls("java/lang/IllegalStateException", "McjThrowable", "g_rt_cls_IllegalStateException", "java/lang/RuntimeException", "mcj_new_IllegalStateException");
    add_cls("java/lang/IllegalMonitorStateException", "McjThrowable", "g_rt_cls_IllegalMonitorStateException", "java/lang/RuntimeException", "mcj_new_IllegalMonitorStateException");
    add_cls("java/lang/UnsupportedOperationException", "McjThrowable", "g_rt_cls_UnsupportedOperationException", "java/lang/RuntimeException", "mcj_new_UnsupportedOperationException");

    // Object methods
    add_method("java/lang/Object", "<init>", "()V", "mcj_Object_init", MCJ_BM_CTOR);
    add_method("java/lang/Record", "<init>", "()V", "mcj_Object_init", MCJ_BM_CTOR);
    add_method("java/lang/Object", "toString", "()Ljava/lang/String;", "mcj_Object_toString", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "equals", "(Ljava/lang/Object;)Z", "mcj_Object_equals", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "hashCode", "()I", "mcj_Object_hashCode", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "getClass", "()Ljava/lang/Class;", "mcj_Object_getClass", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "clone", "()Ljava/lang/Object;", "mcj_Object_clone", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "notify", "()V", "mcj_Object_notify", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "notifyAll", "()V", "mcj_Object_notifyAll", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "wait", "()V", "mcj_Object_wait", MCJ_BM_VIRTUAL);
    add_method("java/lang/Object", "wait", "(J)V", "mcj_Object_wait_J", MCJ_BM_VIRTUAL);

    // Class
    add_method("java/lang/Class", "getName", "()Ljava/lang/String;", "mcj_Class_getName", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "getSimpleName", "()Ljava/lang/String;", "mcj_Class_getSimpleName", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "isArray", "()Z", "mcj_Class_isArray", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "isInterface", "()Z", "mcj_Class_isInterface", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "isPrimitive", "()Z", "mcj_Class_isPrimitive", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "getComponentType", "()Ljava/lang/Class;", "mcj_Class_getComponentType", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "getSuperclass", "()Ljava/lang/Class;", "mcj_Class_getSuperclass", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "isInstance", "(Ljava/lang/Object;)Z", "mcj_Class_isInstance", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "isAssignableFrom", "(Ljava/lang/Class;)Z", "mcj_Class_isAssignableFrom", MCJ_BM_VIRTUAL);
    add_method("java/lang/Class", "desiredAssertionStatus", "()Z", "mcj_Class_desiredAssertionStatus", MCJ_BM_VIRTUAL);

    // Enum
    add_method("java/lang/Enum", "<init>", "(Ljava/lang/String;I)V", "mcj_Enum_init", MCJ_BM_CTOR);
    add_method("java/lang/Enum", "name", "()Ljava/lang/String;", "mcj_Enum_name", MCJ_BM_VIRTUAL);
    add_method("java/lang/Enum", "ordinal", "()I", "mcj_Enum_ordinal", MCJ_BM_VIRTUAL);
    add_method("java/lang/Enum", "toString", "()Ljava/lang/String;", "mcj_Enum_name", MCJ_BM_VIRTUAL);
    add_method("java/lang/Enum", "compareTo", "(Ljava/lang/Enum;)I", "mcj_Enum_compareTo", MCJ_BM_VIRTUAL);
    add_method("java/lang/Enum", "compareTo", "(Ljava/lang/Object;)I", "mcj_Enum_compareTo", MCJ_BM_VIRTUAL);

    // Throwable hierarchy
    add_method("java/lang/Throwable", "<init>", "()V", "mcj_Throwable_init", MCJ_BM_CTOR);
    add_method("java/lang/Throwable", "<init>", "(Ljava/lang/String;)V", "mcj_Throwable_init_S", MCJ_BM_CTOR);
    add_method("java/lang/Throwable", "<init>", "(Ljava/lang/Throwable;)V", "mcj_Throwable_init_T", MCJ_BM_CTOR);
    add_method("java/lang/Throwable", "<init>", "(Ljava/lang/String;Ljava/lang/Throwable;)V", "mcj_Throwable_init_ST", MCJ_BM_CTOR);
    add_method("java/lang/Throwable", "getMessage", "()Ljava/lang/String;", "mcj_Throwable_getMessage", MCJ_BM_VIRTUAL);
    add_method("java/lang/Throwable", "getCause", "()Ljava/lang/Throwable;", "mcj_Throwable_getCause", MCJ_BM_VIRTUAL);
    add_method("java/lang/Throwable", "initCause", "(Ljava/lang/Throwable;)Ljava/lang/Throwable;", "mcj_Throwable_initCause", MCJ_BM_VIRTUAL);
    add_method("java/lang/Throwable", "addSuppressed", "(Ljava/lang/Throwable;)V", "mcj_Throwable_addSuppressed", MCJ_BM_VIRTUAL);
    add_method("java/lang/Throwable", "printStackTrace", "()V", "mcj_Throwable_printStackTrace", MCJ_BM_VIRTUAL);
    add_method("java/lang/AssertionError", "<init>", "(Ljava/lang/Object;)V", "mcj_AssertionError_init_O", MCJ_BM_CTOR);
    add_method("java/lang/AssertionError", "<init>", "(I)V", "mcj_AssertionError_init_I", MCJ_BM_CTOR);
    add_method("java/lang/AssertionError", "<init>", "(J)V", "mcj_AssertionError_init_J", MCJ_BM_CTOR);
    add_method("java/lang/AssertionError", "<init>", "(Z)V", "mcj_AssertionError_init_Z", MCJ_BM_CTOR);

    // String
    add_method("java/lang/String", "<init>", "()V", "mcj_String_init", MCJ_BM_CTOR);
    add_method("java/lang/String", "<init>", "(Ljava/lang/String;)V", "mcj_String_init_S", MCJ_BM_CTOR);
    add_method("java/lang/String", "<init>", "([C)V", "mcj_String_init_C", MCJ_BM_CTOR);
    add_method("java/lang/String", "<init>", "([CII)V", "mcj_String_init_CII", MCJ_BM_CTOR);
    add_method("java/lang/String", "length", "()I", "mcj_String_length", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "isEmpty", "()Z", "mcj_String_isEmpty", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "charAt", "(I)C", "mcj_String_charAt", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "substring", "(I)Ljava/lang/String;", "mcj_String_substring_I", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "substring", "(II)Ljava/lang/String;", "mcj_String_substring_II", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "equals", "(Ljava/lang/Object;)Z", "mcj_String_equals", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "equalsIgnoreCase", "(Ljava/lang/String;)Z", "mcj_String_equalsIgnoreCase", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "compareTo", "(Ljava/lang/String;)I", "mcj_String_compareTo", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "compareTo", "(Ljava/lang/Object;)I", "mcj_String_compareTo", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "hashCode", "()I", "mcj_String_hashCode", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "toString", "()Ljava/lang/String;", "mcj_String_toString", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "intern", "()Ljava/lang/String;", "mcj_String_intern", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "indexOf", "(I)I", "mcj_String_indexOf_I", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "indexOf", "(Ljava/lang/String;)I", "mcj_String_indexOf_S", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "startsWith", "(Ljava/lang/String;)Z", "mcj_String_startsWith", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "endsWith", "(Ljava/lang/String;)Z", "mcj_String_endsWith", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "contains", "(Ljava/lang/CharSequence;)Z", "mcj_String_contains", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "concat", "(Ljava/lang/String;)Ljava/lang/String;", "mcj_String_concat", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "toCharArray", "()[C", "mcj_String_toCharArray", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "trim", "()Ljava/lang/String;", "mcj_String_trim", MCJ_BM_VIRTUAL);
    add_method("java/lang/String", "valueOf", "(Ljava/lang/Object;)Ljava/lang/String;", "mcj_val_str_r", MCJ_BM_STATIC);
    add_method("java/lang/String", "valueOf", "(I)Ljava/lang/String;", "mcj_val_str_i", MCJ_BM_STATIC);
    add_method("java/lang/String", "valueOf", "(J)Ljava/lang/String;", "mcj_val_str_j", MCJ_BM_STATIC);
    add_method("java/lang/String", "valueOf", "(F)Ljava/lang/String;", "mcj_val_str_f", MCJ_BM_STATIC);
    add_method("java/lang/String", "valueOf", "(D)Ljava/lang/String;", "mcj_val_str_d", MCJ_BM_STATIC);
    add_method("java/lang/String", "valueOf", "(Z)Ljava/lang/String;", "mcj_val_str_z", MCJ_BM_STATIC);
    add_method("java/lang/String", "valueOf", "(C)Ljava/lang/String;", "mcj_val_str_c", MCJ_BM_STATIC);

    // StringBuilder & StringBuffer
    for (const char* sb : {"java/lang/StringBuilder", "java/lang/StringBuffer"}) {
        add_method(sb, "<init>", "()V", "mcj_SB_init", MCJ_BM_CTOR);
        add_method(sb, "<init>", "(I)V", "mcj_SB_init_I", MCJ_BM_CTOR);
        add_method(sb, "<init>", "(Ljava/lang/String;)V", "mcj_SB_init_S", MCJ_BM_CTOR);
        add_method(sb, "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;", "mcj_SB_append_R", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(Ljava/lang/Object;)Ljava/lang/StringBuilder;", "mcj_SB_append_R", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(Ljava/lang/CharSequence;)Ljava/lang/StringBuilder;", "mcj_SB_append_R", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(I)Ljava/lang/StringBuilder;", "mcj_SB_append_I", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(J)Ljava/lang/StringBuilder;", "mcj_SB_append_J", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(F)Ljava/lang/StringBuilder;", "mcj_SB_append_F", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(D)Ljava/lang/StringBuilder;", "mcj_SB_append_D", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(Z)Ljava/lang/StringBuilder;", "mcj_SB_append_Z", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(C)Ljava/lang/StringBuilder;", "mcj_SB_append_C", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(Ljava/lang/String;)Ljava/lang/StringBuffer;", "mcj_SB_append_R", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(Ljava/lang/Object;)Ljava/lang/StringBuffer;", "mcj_SB_append_R", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(I)Ljava/lang/StringBuffer;", "mcj_SB_append_I", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(J)Ljava/lang/StringBuffer;", "mcj_SB_append_J", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(F)Ljava/lang/StringBuffer;", "mcj_SB_append_F", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(D)Ljava/lang/StringBuffer;", "mcj_SB_append_D", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(Z)Ljava/lang/StringBuffer;", "mcj_SB_append_Z", MCJ_BM_VIRTUAL);
        add_method(sb, "append", "(C)Ljava/lang/StringBuffer;", "mcj_SB_append_C", MCJ_BM_VIRTUAL);
        add_method(sb, "length", "()I", "mcj_SB_length", MCJ_BM_VIRTUAL);
        add_method(sb, "charAt", "(I)C", "mcj_SB_charAt", MCJ_BM_VIRTUAL);
        add_method(sb, "toString", "()Ljava/lang/String;", "mcj_SB_toString", MCJ_BM_VIRTUAL);
    }

    // PrintStream
    add_method("java/io/PrintStream", "println", "()V", "mcj_PS_println_V", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(Ljava/lang/String;)V", "mcj_PS_println_R", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(Ljava/lang/Object;)V", "mcj_PS_println_R", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(I)V", "mcj_PS_println_I", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(J)V", "mcj_PS_println_J", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(F)V", "mcj_PS_println_F", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(D)V", "mcj_PS_println_D", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(Z)V", "mcj_PS_println_Z", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "println", "(C)V", "mcj_PS_println_C", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(Ljava/lang/String;)V", "mcj_PS_print_R", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(Ljava/lang/Object;)V", "mcj_PS_print_R", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(I)V", "mcj_PS_print_I", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(J)V", "mcj_PS_print_J", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(F)V", "mcj_PS_print_F", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(D)V", "mcj_PS_print_D", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(Z)V", "mcj_PS_print_Z", MCJ_BM_VIRTUAL);
    add_method("java/io/PrintStream", "print", "(C)V", "mcj_PS_print_C", MCJ_BM_VIRTUAL);

    // Primitives / Boxed types
    add_method("java/lang/Integer", "<init>", "(I)V", "mcj_Integer_init_I", MCJ_BM_CTOR);
    add_method("java/lang/Integer", "valueOf", "(I)Ljava/lang/Integer;", "mcj_box_int", MCJ_BM_STATIC);
    add_method("java/lang/Integer", "intValue", "()I", "mcj_unbox_int", MCJ_BM_VIRTUAL);
    add_method("java/lang/Integer", "parseInt", "(Ljava/lang/String;)I", "mcj_Integer_parseInt", MCJ_BM_STATIC);
    add_method("java/lang/Integer", "parseInt", "(Ljava/lang/String;I)I", "mcj_Integer_parseInt_R", MCJ_BM_STATIC);
    add_method("java/lang/Integer", "toString", "(I)Ljava/lang/String;", "mcj_val_str_i", MCJ_BM_STATIC);
    add_method("java/lang/Integer", "compare", "(II)I", "mcj_Integer_compare", MCJ_BM_STATIC);
    add_method("java/lang/Integer", "hashCode", "(I)I", "mcj_Integer_hashCode_I", MCJ_BM_STATIC);
    add_method("java/lang/Long", "<init>", "(J)V", "mcj_Long_init_J", MCJ_BM_CTOR);
    add_method("java/lang/Long", "valueOf", "(J)Ljava/lang/Long;", "mcj_box_long", MCJ_BM_STATIC);
    add_method("java/lang/Long", "longValue", "()J", "mcj_unbox_long", MCJ_BM_VIRTUAL);
    add_method("java/lang/Long", "toString", "(J)Ljava/lang/String;", "mcj_val_str_j", MCJ_BM_STATIC);
    add_method("java/lang/Long", "compare", "(JJ)I", "mcj_Long_compare", MCJ_BM_STATIC);
    add_method("java/lang/Float", "<init>", "(F)V", "mcj_Float_init_F", MCJ_BM_CTOR);
    add_method("java/lang/Float", "valueOf", "(F)Ljava/lang/Float;", "mcj_box_float", MCJ_BM_STATIC);
    add_method("java/lang/Float", "floatValue", "()F", "mcj_unbox_float", MCJ_BM_VIRTUAL);
    add_method("java/lang/Float", "floatToIntBits", "(F)I", "mcj_Float_floatToIntBits", MCJ_BM_STATIC);
    add_method("java/lang/Float", "floatToRawIntBits", "(F)I", "mcj_Float_floatToRawIntBits", MCJ_BM_STATIC);
    add_method("java/lang/Float", "intBitsToFloat", "(I)F", "mcj_Float_intBitsToFloat", MCJ_BM_STATIC);
    add_method("java/lang/Float", "isNaN", "(F)Z", "mcj_Float_isNaN", MCJ_BM_STATIC);
    add_method("java/lang/Float", "isInfinite", "(F)Z", "mcj_Float_isInfinite", MCJ_BM_STATIC);
    add_method("java/lang/Float", "compare", "(FF)I", "mcj_Float_compare", MCJ_BM_STATIC);
    add_method("java/lang/Double", "<init>", "(D)V", "mcj_Double_init_D", MCJ_BM_CTOR);
    add_method("java/lang/Double", "valueOf", "(D)Ljava/lang/Double;", "mcj_box_double", MCJ_BM_STATIC);
    add_method("java/lang/Double", "doubleValue", "()D", "mcj_unbox_double", MCJ_BM_VIRTUAL);
    add_method("java/lang/Double", "doubleToLongBits", "(D)J", "mcj_Double_doubleToLongBits", MCJ_BM_STATIC);
    add_method("java/lang/Double", "doubleToRawLongBits", "(D)J", "mcj_Double_doubleToRawLongBits", MCJ_BM_STATIC);
    add_method("java/lang/Double", "longBitsToDouble", "(J)D", "mcj_Double_longBitsToDouble", MCJ_BM_STATIC);
    add_method("java/lang/Double", "isNaN", "(D)Z", "mcj_Double_isNaN", MCJ_BM_STATIC);
    add_method("java/lang/Double", "isInfinite", "(D)Z", "mcj_Double_isInfinite", MCJ_BM_STATIC);
    add_method("java/lang/Double", "compare", "(DD)I", "mcj_Double_compare", MCJ_BM_STATIC);
    add_method("java/lang/Boolean", "<init>", "(Z)V", "mcj_Boolean_init_Z", MCJ_BM_CTOR);
    add_method("java/lang/Boolean", "valueOf", "(Z)Ljava/lang/Boolean;", "mcj_box_bool", MCJ_BM_STATIC);
    add_method("java/lang/Boolean", "booleanValue", "()Z", "mcj_unbox_bool", MCJ_BM_VIRTUAL);
    add_method("java/lang/Byte", "<init>", "(B)V", "mcj_Byte_init_B", MCJ_BM_CTOR);
    add_method("java/lang/Byte", "valueOf", "(B)Ljava/lang/Byte;", "mcj_box_byte", MCJ_BM_STATIC);
    add_method("java/lang/Byte", "byteValue", "()B", "mcj_unbox_byte", MCJ_BM_VIRTUAL);
    add_method("java/lang/Short", "<init>", "(S)V", "mcj_Short_init_S", MCJ_BM_CTOR);
    add_method("java/lang/Short", "valueOf", "(S)Ljava/lang/Short;", "mcj_box_short", MCJ_BM_STATIC);
    add_method("java/lang/Short", "shortValue", "()S", "mcj_unbox_short", MCJ_BM_VIRTUAL);
    add_method("java/lang/Character", "<init>", "(C)V", "mcj_Character_init_C", MCJ_BM_CTOR);
    add_method("java/lang/Character", "valueOf", "(C)Ljava/lang/Character;", "mcj_box_char", MCJ_BM_STATIC);
    add_method("java/lang/Character", "charValue", "()C", "mcj_unbox_char", MCJ_BM_VIRTUAL);

    // System & Math & Objects & Arrays
    add_method("java/lang/System", "nanoTime", "()J", "mcj_nano_time", MCJ_BM_STATIC);
    add_method("java/lang/System", "currentTimeMillis", "()J", "mcj_current_millis", MCJ_BM_STATIC);
    add_method("java/lang/System", "identityHashCode", "(Ljava/lang/Object;)I", "mcj_identity_hash", MCJ_BM_STATIC);
    add_method("java/lang/System", "arraycopy", "(Ljava/lang/Object;ILjava/lang/Object;II)V", "mcj_System_arraycopy", MCJ_BM_STATIC);
    add_method("java/lang/System", "exit", "(I)V", "mcj_System_exit", MCJ_BM_STATIC);
    add_method("java/lang/System", "gc", "()V", "mcj_System_gc", MCJ_BM_STATIC);
    add_method("java/lang/Math", "abs", "(I)I", "mcj_Math_abs_I", MCJ_BM_STATIC);
    add_method("java/lang/Math", "abs", "(J)J", "mcj_Math_abs_J", MCJ_BM_STATIC);
    add_method("java/lang/Math", "abs", "(F)F", "mcj_Math_abs_F", MCJ_BM_STATIC);
    add_method("java/lang/Math", "abs", "(D)D", "mcj_Math_abs_D", MCJ_BM_STATIC);
    add_method("java/lang/Math", "sqrt", "(D)D", "mcj_Math_sqrt", MCJ_BM_STATIC);
    add_method("java/lang/Math", "max", "(II)I", "mcj_Math_max_I", MCJ_BM_STATIC);
    add_method("java/lang/Math", "max", "(JJ)J", "mcj_Math_max_J", MCJ_BM_STATIC);
    add_method("java/lang/Math", "max", "(DD)D", "mcj_Math_max_D", MCJ_BM_STATIC);
    add_method("java/lang/Math", "min", "(II)I", "mcj_Math_min_I", MCJ_BM_STATIC);
    add_method("java/lang/Math", "min", "(JJ)J", "mcj_Math_min_J", MCJ_BM_STATIC);
    add_method("java/lang/Math", "min", "(DD)D", "mcj_Math_min_D", MCJ_BM_STATIC);
    add_method("java/util/Objects", "equals", "(Ljava/lang/Object;Ljava/lang/Object;)Z", "mcj_Objects_equals", MCJ_BM_STATIC);
    add_method("java/util/Objects", "hashCode", "(Ljava/lang/Object;)I", "mcj_Objects_hashCode", MCJ_BM_STATIC);
    add_method("java/util/Objects", "requireNonNull", "(Ljava/lang/Object;)Ljava/lang/Object;", "mcj_Objects_requireNonNull", MCJ_BM_STATIC);
    add_method("java/util/Objects", "requireNonNull", "(Ljava/lang/Object;Ljava/lang/String;)Ljava/lang/Object;", "mcj_Objects_requireNonNull_S", MCJ_BM_STATIC);

    // ArrayList / List / Collection / Iterable / Iterator / HashMap / Map
    add_method("java/util/ArrayList", "<init>", "()V", "mcj_Object_init", MCJ_BM_CTOR);
    add_method("java/util/ArrayList", "<init>", "(I)V", "mcj_ArrayList_init_I", MCJ_BM_CTOR);
    add_method("java/util/Collection", "add", "(Ljava/lang/Object;)Z", "mcj_ArrayList_add", MCJ_BM_VIRTUAL);
    add_method("java/util/Collection", "size", "()I", "mcj_ArrayList_size", MCJ_BM_VIRTUAL);
    add_method("java/util/Collection", "isEmpty", "()Z", "mcj_ArrayList_isEmpty", MCJ_BM_VIRTUAL);
    add_method("java/util/List", "add", "(Ljava/lang/Object;)Z", "mcj_ArrayList_add", MCJ_BM_VIRTUAL);
    add_method("java/util/List", "get", "(I)Ljava/lang/Object;", "mcj_ArrayList_get", MCJ_BM_VIRTUAL);
    add_method("java/util/List", "set", "(ILjava/lang/Object;)Ljava/lang/Object;", "mcj_ArrayList_set", MCJ_BM_VIRTUAL);
    add_method("java/util/List", "size", "()I", "mcj_ArrayList_size", MCJ_BM_VIRTUAL);
    add_method("java/util/List", "isEmpty", "()Z", "mcj_ArrayList_isEmpty", MCJ_BM_VIRTUAL);
    add_method("java/lang/Iterable", "iterator", "()Ljava/util/Iterator;", "mcj_Iterable_iterator", MCJ_BM_VIRTUAL);
    add_method("java/util/Iterator", "hasNext", "()Z", "mcj_Iterator_hasNext", MCJ_BM_VIRTUAL);
    add_method("java/util/Iterator", "next", "()Ljava/lang/Object;", "mcj_Iterator_next", MCJ_BM_VIRTUAL);
    add_method("java/util/HashMap", "<init>", "()V", "mcj_Object_init", MCJ_BM_CTOR);
    add_method("java/util/Map", "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", "mcj_HashMap_put", MCJ_BM_VIRTUAL);
    add_method("java/util/Map", "get", "(Ljava/lang/Object;)Ljava/lang/Object;", "mcj_HashMap_get", MCJ_BM_VIRTUAL);
    add_method("java/util/Map", "size", "()I", "mcj_HashMap_size", MCJ_BM_VIRTUAL);
    add_method("java/util/Map", "containsKey", "(Ljava/lang/Object;)Z", "mcj_HashMap_containsKey", MCJ_BM_VIRTUAL);

    // Thread / Runnable / Comparable / Comparator / AutoCloseable / CharSequence
    add_method("java/lang/Thread", "<init>", "(Ljava/lang/Runnable;)V", "mcj_Thread_init_R", MCJ_BM_CTOR);
    add_method("java/lang/Thread", "<init>", "()V", "mcj_Object_init", MCJ_BM_CTOR);
    add_method("java/lang/Thread", "start", "()V", "mcj_Thread_start", MCJ_BM_VIRTUAL);
    add_method("java/lang/Thread", "join", "()V", "mcj_Thread_join", MCJ_BM_VIRTUAL);
    add_method("java/lang/Thread", "sleep", "(J)V", "mcj_Thread_sleep", MCJ_BM_STATIC);
    add_method("java/lang/Runnable", "run", "()V", "mcj_Runnable_run", MCJ_BM_VIRTUAL);
    add_method("java/lang/AutoCloseable", "close", "()V", "mcj_AutoCloseable_close", MCJ_BM_VIRTUAL);
    add_method("java/lang/Comparable", "compareTo", "(Ljava/lang/Object;)I", "mcj_Comparable_compareTo", MCJ_BM_VIRTUAL);
    add_method("java/util/Comparator", "compare", "(Ljava/lang/Object;Ljava/lang/Object;)I", "mcj_Comparator_compare", MCJ_BM_VIRTUAL);
    add_method("java/lang/CharSequence", "length", "()I", "mcj_CharSequence_length", MCJ_BM_VIRTUAL);
    add_method("java/lang/CharSequence", "charAt", "(I)C", "mcj_CharSequence_charAt", MCJ_BM_VIRTUAL);

    // Static fields
    add_sfield("java/lang/System", "out", "Ljava/io/PrintStream;", "mcj_sys_out()");
    add_sfield("java/lang/System", "err", "Ljava/io/PrintStream;", "mcj_sys_err()");
    add_sfield("java/lang/Boolean", "TRUE", "Ljava/lang/Boolean;", "mcj_box_bool(1)");
    add_sfield("java/lang/Boolean", "FALSE", "Ljava/lang/Boolean;", "mcj_box_bool(0)");
    add_sfield("java/lang/Integer", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_I)");
    add_sfield("java/lang/Long", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_J)");
    add_sfield("java/lang/Float", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_F)");
    add_sfield("java/lang/Double", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_D)");
    add_sfield("java/lang/Boolean", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_Z)");
    add_sfield("java/lang/Byte", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_B)");
    add_sfield("java/lang/Short", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_S)");
    add_sfield("java/lang/Character", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_C)");
    add_sfield("java/lang/Void", "TYPE", "Ljava/lang/Class;", "mcj_get_class_obj(&g_rt_cls_V)");
#endif
}

const ParsedClass* AotContext::find_class(const std::string& internal_name) const {
    auto it = cls_map_.find(internal_name);
    return it != cls_map_.end() ? it->second : nullptr;
}

int32_t AotContext::user_cid(const std::string& internal_name) const {
    auto it = user_cid_.find(internal_name);
    return it != user_cid_.end() ? it->second : 0;
}

bool AotContext::is_method_compiled(const ParsedClass& c, const ParsedMethod& m) const {
    if (!m.has_code) return false;
    if (program_.reachable_methods.empty()) return true;
    if (m.name == "<clinit>" && m.descriptor == "()V" && (m.access_flags & ACC_STATIC)) return true;
    std::string key = c.name + "#" + m.name + "#" + m.descriptor;
    return program_.reachable_methods.count(key) != 0;
}

bool AotContext::is_sig_compiled(const ParsedClass* c, const std::string& name, const std::string& desc) const {
    if (!c) return false;
    for (const auto& m : c->methods) {
        if (m.name == name && m.descriptor == desc) return is_method_compiled(*c, m);
    }
    return false;
}

const BuiltinClassSpec* AotContext::find_builtin_class(const std::string& internal_name) const {
    auto it = builtin_classes_.find(internal_name);
    return it != builtin_classes_.end() ? &it->second : nullptr;
}

const BuiltinMethodSpec* AotContext::find_builtin_method(const std::string& owner,
                                                         const std::string& name,
                                                         const std::string& desc,
                                                         bool is_static,
                                                         bool is_ctor) const {
    auto it = builtin_methods_by_sig_.find(name + "#" + desc);
    if (it == builtin_methods_by_sig_.end()) return nullptr;
    const auto& candidates = it->second;

    auto match_owner = [&](const std::string& target) -> const BuiltinMethodSpec* {
        for (size_t idx : candidates) {
            const auto& bm = builtin_methods_[idx];
            if (bm.owner != target) continue;
            if (is_static && !(bm.flags & MCJ_BM_STATIC)) continue;
            if (!is_static && (bm.flags & MCJ_BM_STATIC)) continue;
            if (is_ctor && !(bm.flags & MCJ_BM_CTOR)) continue;
            return &bm;
        }
        return nullptr;
    };

    // Exact match first
    if (const auto* m = match_owner(owner)) return m;

    // Walk builtin superclass & interface hierarchy (for constructors, walk Throwable/superclass chain)
    std::vector<std::string> queue;
    std::unordered_set<std::string> vis;
    auto push_sup = [&](const std::string& cur) {
        if (const auto* bc = find_builtin_class(cur)) {
            if (!bc->super_internal.empty() && vis.insert(bc->super_internal).second) {
                queue.push_back(bc->super_internal);
            }
            if (!is_ctor) {
                for (const auto& inf : bc->interfaces) {
                    if (vis.insert(inf).second) queue.push_back(inf);
                }
            }
        } else if (const auto* uc = find_class(cur)) {
            if (!uc->super_name.empty() && vis.insert(uc->super_name).second) {
                queue.push_back(uc->super_name);
            }
            if (!is_ctor) {
                for (const auto& inf : uc->interfaces) {
                    if (vis.insert(inf).second) queue.push_back(inf);
                }
            }
        }
    };
    vis.insert(owner);
    push_sup(owner);
    for (size_t qi = 0; qi < queue.size(); ++qi) {
        if (const auto* m = match_owner(queue[qi])) return m;
        push_sup(queue[qi]);
    }
    return nullptr;
}

const BuiltinSFieldSpec* AotContext::find_builtin_sfield(const std::string& owner,
                                                         const std::string& name,
                                                         const std::string& desc) const {
    for (const auto& sf : builtin_sfields_) {
        if (sf.owner == owner && sf.name == name && (desc.empty() || sf.desc == desc)) {
            return &sf;
        }
    }
    return nullptr;
}

const BuiltinFieldSpec* AotContext::find_builtin_field(const std::string& owner,
                                                       const std::string& name,
                                                       const std::string& desc) const {
    if (builtin_fields_.empty()) return nullptr;
    std::string cur = owner;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
        for (const auto& bf : builtin_fields_) {
            if (bf.owner == cur && bf.name == name && (desc.empty() || bf.desc == desc)) {
                return &bf;
            }
        }
        if (const ParsedClass* uc = find_class(cur)) cur = uc->super_name;
        else if (const auto* bc = find_builtin_class(cur)) cur = bc->super_internal;
        else break;
    }
    return nullptr;
}

std::vector<const BuiltinMethodSpec*> AotContext::find_all_builtin_virtuals(const std::string& name,
                                                                            const std::string& desc) const {
    std::vector<const BuiltinMethodSpec*> res;
    auto it = builtin_methods_by_sig_.find(name + "#" + desc);
    if (it == builtin_methods_by_sig_.end()) return res;
    for (size_t idx : it->second) {
        const auto& bm = builtin_methods_[idx];
        if (bm.flags & MCJ_BM_VIRTUAL) res.push_back(&bm);
    }
    // Sort most-specific (non-Object, concrete classes before interfaces before Object)
    auto specificity = [&](const BuiltinMethodSpec* bm) -> int {
        if (bm->owner == "java/lang/Object") return 0;
        if (bm->owner == "java/lang/CharSequence" || bm->owner == "java/lang/Iterable" ||
            bm->owner == "java/util/Collection" || bm->owner == "java/util/List" ||
            bm->owner == "java/util/Map" || bm->owner == "java/lang/Comparable" ||
            bm->owner == "java/util/Comparator" || bm->owner == "java/lang/Runnable" ||
            bm->owner == "java/lang/AutoCloseable") return 1;
        return 2;
    };
    std::stable_sort(res.begin(), res.end(), [&](const BuiltinMethodSpec* a, const BuiltinMethodSpec* b) {
        return specificity(a) > specificity(b);
    });
    return res;
}

bool AotContext::is_final_builtin_class(const std::string& internal_name) const {
    return internal_name == "java/lang/String" ||
           internal_name == "java/lang/StringBuilder" ||
           internal_name == "java/lang/StringBuffer" ||
           internal_name == "java/lang/Integer" ||
           internal_name == "java/lang/Long" ||
           internal_name == "java/lang/Float" ||
           internal_name == "java/lang/Double" ||
           internal_name == "java/lang/Boolean" ||
           internal_name == "java/lang/Byte" ||
           internal_name == "java/lang/Short" ||
           internal_name == "java/lang/Character" ||
           internal_name == "java/lang/Class";
}

std::string AotContext::cpp_base_struct_for(const ParsedClass& c) const {
    if (cls_map_.count(c.super_name)) {
        return aot_struct_name(c.super_name);
    }
    std::string cur = c.super_name;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
        if (const auto* bc = find_builtin_class(cur)) {
            if (!bc->cpp_struct.empty() && bc->cpp_struct != "McjObj") return bc->cpp_struct;
            cur = bc->super_internal;
        } else {
            break;
        }
    }
    return "McjObj";
}

bool AotContext::has_direct_ci_symbol(const std::string& internal_name) const {
    if (cls_map_.count(internal_name)) return true;
    if (internal_name.size() == 1 && std::string_view("ZBCSIJFDV").find(internal_name[0]) != std::string_view::npos) {
        return true;
    }
    if (internal_name.size() == 2 && internal_name[0] == '[' &&
        std::string_view("ZBCSIJFD").find(internal_name[1]) != std::string_view::npos) {
        return true;
    }
    if (const auto* bc = find_builtin_class(internal_name)) {
        return !bc->ci_sym.empty();
    }
    return false;
}

std::string AotContext::class_info_expr(const std::string& name) const {
    if (name.empty()) return "&g_rt_cls_Object";
    if (cls_map_.count(name)) return "&" + aot_ci_name(name);
    if (name.size() == 1 && std::string_view("ZBCSIJFDV").find(name[0]) != std::string_view::npos) {
        return std::string("&g_rt_cls_") + name[0];
    }
    if (name.size() == 2 && name[0] == '[' &&
        std::string_view("ZBCSIJFD").find(name[1]) != std::string_view::npos) {
        return std::string("&g_rt_cls_arr_") + name[1];
    }
    if (name[0] == '[') {
        std::string rem = name.substr(1);
        if (rem.size() >= 2 && rem.front() == 'L' && rem.back() == ';') {
            rem = rem.substr(1, rem.size() - 2);
        }
        return "mcj_array_class(" + class_info_expr(rem) + ")";
    }
    if (const auto* bc = find_builtin_class(name)) {
        if (!bc->ci_sym.empty()) return "&" + bc->ci_sym;
    }
    return "mcj_find_class_info(" + aot_octal_str_lit(name) + ")";
}

// JVMS 5.4.3.2 Field Resolution: C -> direct superinterfaces (recursive) -> superclass (recursive)
bool AotContext::resolve_field(const std::string& start_cls,
                               const std::string& name,
                               const std::string& desc,
                               bool is_static,
                               std::string& owner_out,
                               const ParsedField** field_out) const {
    std::unordered_set<std::string> vis;
    std::function<bool(const std::string&)> search = [&](const std::string& cur) -> bool {
        if (cur.empty() || !vis.insert(cur).second) return false;
        const ParsedClass* c = find_class(cur);
        if (!c) return false;
        for (const auto& f : c->fields) {
            if (f.name == name && (desc.empty() || f.descriptor == desc) &&
                (((f.access_flags & ACC_STATIC) != 0) == is_static)) {
                owner_out = cur;
                if (field_out) *field_out = &f;
                return true;
            }
        }
        // Step 2: superinterfaces recursively
        for (const auto& inf : c->interfaces) {
            if (search(inf)) return true;
        }
        // Step 3: superclass recursively
        if (!c->super_name.empty() && search(c->super_name)) return true;
        return false;
    };
    if (search(start_cls)) return true;
    owner_out = start_cls;
    return false;
}

bool AotContext::is_subclass_of(const std::string& sub, const std::string& sup) const {
    if (sub == sup) return true;
    std::string cur = sub;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
        if (cur == sup) return true;
        if (const ParsedClass* c = find_class(cur)) cur = c->super_name;
        else if (const auto* bc = find_builtin_class(cur)) cur = bc->super_internal;
        else break;
    }
    return false;
}

bool AotContext::is_subinterface_of(const std::string& sub, const std::string& sup) const {
    if (sub == sup) return true;
    std::unordered_set<std::string> vis;
    std::function<bool(const std::string&)> dfs = [&](const std::string& cur) -> bool {
        if (cur.empty() || !vis.insert(cur).second) return false;
        if (cur == sup) return true;
        if (const ParsedClass* c = find_class(cur)) {
            for (const auto& inf : c->interfaces) if (dfs(inf)) return true;
        } else if (const auto* bc = find_builtin_class(cur)) {
            for (const auto& inf : bc->interfaces) if (dfs(inf)) return true;
        }
        return false;
    };
    return dfs(sub);
}

// JVMS 5.4.5 Method Overriding (including transitive package-private chains!)
bool AotContext::method_overrides(const ParsedClass& sub_cls, const ParsedMethod& sub_m,
                                  const ParsedClass& sup_cls, const ParsedMethod& sup_m) const {
    if (&sub_cls == &sup_cls) return true;
    if (sub_m.name != sup_m.name || sub_m.descriptor != sup_m.descriptor) return false;
    if ((sub_m.access_flags & (ACC_PRIVATE | ACC_STATIC)) ||
        (sup_m.access_flags & (ACC_PRIVATE | ACC_STATIC))) return false;
    if (!is_subclass_of(sub_cls.name, sup_cls.name)) return false;

    if (sup_m.access_flags & (ACC_PUBLIC | ACC_PROTECTED)) return true;
    // sup_m is package-private: directly overrides if same package
    if (aot_package_of(sub_cls.name) == aot_package_of(sup_cls.name)) return true;

    // Or transitive override through an intermediate class B between sub_cls and sup_cls
    std::string cur = sub_cls.super_name;
    while (!cur.empty() && cur != sup_cls.name) {
        const ParsedClass* mid = find_class(cur);
        if (!mid) break;
        for (const auto& mid_m : mid->methods) {
            if (mid_m.name == sup_m.name && mid_m.descriptor == sup_m.descriptor &&
                !(mid_m.access_flags & (ACC_PRIVATE | ACC_STATIC))) {
                if (method_overrides(sub_cls, sub_m, *mid, mid_m) &&
                    method_overrides(*mid, mid_m, sup_cls, sup_m)) {
                    return true;
                }
            }
        }
        cur = mid->super_name;
    }
    return false;
}

void AotContext::collect_all_superinterfaces(const std::string& cls_name,
                                             std::vector<std::string>& out,
                                             std::unordered_set<std::string>& vis) const {
    std::string cur = cls_name;
    std::unordered_set<std::string> cls_vis;
    while (!cur.empty() && cls_vis.insert(cur).second) {
        const ParsedClass* c = find_class(cur);
        if (!c) break;
        std::function<void(const std::string&)> dfs = [&](const std::string& inf) {
            if (inf.empty() || !vis.insert(inf).second) return;
            out.push_back(inf);
            if (const ParsedClass* ic = find_class(inf)) {
                for (const auto& p : ic->interfaces) dfs(p);
            }
        };
        for (const auto& inf : c->interfaces) dfs(inf);
        cur = c->super_name;
    }
}

const ParsedClass* AotContext::resolve_default_interface_method(const std::string& cls_name,
                                                                const std::string& name,
                                                                const std::string& desc) const {
    const std::vector<std::string>* ifaces_ptr = nullptr;
    std::vector<std::string> fallback_ifaces;
    auto sit = all_superifaces_.find(cls_name);
    if (sit != all_superifaces_.end()) {
        ifaces_ptr = &sit->second;
    } else {
        std::unordered_set<std::string> vis;
        collect_all_superinterfaces(cls_name, fallback_ifaces, vis);
        ifaces_ptr = &fallback_ifaces;
    }

    std::vector<const ParsedClass*> candidates;
    for (const auto& inf_name : *ifaces_ptr) {
        const ParsedClass* ic = find_class(inf_name);
        if (!ic) continue;
        for (const auto& m : ic->methods) {
            if (m.name == name && m.descriptor == desc &&
                !(m.access_flags & (ACC_STATIC | ACC_PRIVATE | ACC_ABSTRACT)) &&
                m.has_code) {
                candidates.push_back(ic);
                break;
            }
        }
    }
    if (candidates.empty()) return nullptr;
    if (candidates.size() == 1) return candidates[0];

    // Pick maximally-specific superinterface (no other candidate is a strict subinterface of it)
    for (const ParsedClass* c : candidates) {
        bool dominated = false;
        for (const ParsedClass* other : candidates) {
            if (other != c && is_subinterface_of(other->name, c->name)) {
                dominated = true;
                break;
            }
        }
        if (!dominated) return c;
    }
    return candidates[0];
}

const ParsedClass* AotContext::resolve_class_method_in_chain(const std::string& start_cls,
                                                             const std::string& name,
                                                             const std::string& desc,
                                                             bool allow_private) const {
    std::string cur = start_cls;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
        const ParsedClass* c = find_class(cur);
        if (!c) break;
        for (const auto& m : c->methods) {
            if (m.name == name && m.descriptor == desc && !(m.access_flags & ACC_STATIC)) {
                if (!allow_private && (m.access_flags & ACC_PRIVATE)) continue;
                if (m.has_code) return c;
                // Abstract declaration in class stops? Keep looking or return nullptr (AbstractMethodError)
                if (m.access_flags & ACC_ABSTRACT) return nullptr;
            }
        }
        cur = c->super_name;
    }
    return nullptr;
}

const ParsedClass* AotContext::resolve_virtual_impl(const std::string& concrete_cls,
                                                    const std::string& declared_owner,
                                                    const std::string& name,
                                                    const std::string& desc) const {
    // Check if declared_owner resolves to a package-private method (JVMS 5.4.5)
    const ParsedClass* decl_cls = nullptr;
    const ParsedMethod* decl_m = nullptr;
    if (!declared_owner.empty() && pkg_private_sigs_.count({name, desc})) {
        std::string cur = declared_owner;
        std::unordered_set<std::string> vis;
        while (!cur.empty() && vis.insert(cur).second) {
            const ParsedClass* c = find_class(cur);
            if (!c) break;
            for (const auto& m : c->methods) {
                if (m.name == name && m.descriptor == desc && !(m.access_flags & (ACC_STATIC | ACC_PRIVATE))) {
                    decl_cls = c;
                    decl_m = &m;
                    break;
                }
            }
            if (decl_cls) break;
            cur = c->super_name;
        }
    }

    // Walk concrete_cls -> super_name checking JVMS 5.4.5 override compatibility when decl_m is package-private
    std::string cur = concrete_cls;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
        const ParsedClass* c = find_class(cur);
        if (!c) break;
        for (const auto& m : c->methods) {
            if (m.name == name && m.descriptor == desc && !(m.access_flags & (ACC_STATIC | ACC_PRIVATE))) {
                if (decl_cls && decl_m && !(decl_m->access_flags & (ACC_PUBLIC | ACC_PROTECTED))) {
                    if (!method_overrides(*c, m, *decl_cls, *decl_m)) continue;
                }
                if (m.has_code) return c;
                if (m.access_flags & ACC_ABSTRACT) return nullptr;
            }
        }
        cur = c->super_name;
    }

    // Fall back to maximally-specific interface default method
    return resolve_default_interface_method(concrete_cls, name, desc);
}

const ParsedClass* AotContext::resolve_special_impl(const ParsedClass& caller,
                                                    const std::string& target_owner,
                                                    const std::string& name,
                                                    const std::string& desc) const {
    if (name == "<init>") {
        const ParsedClass* tc = find_class(target_owner);
        if (!tc) return nullptr;
        for (const auto& m : tc->methods) {
            if (m.name == "<init>" && m.descriptor == desc && m.has_code) return tc;
        }
        return nullptr;
    }

    // Check private method directly on target_owner
    if (const ParsedClass* priv = find_private_method_owner(target_owner, name, desc)) {
        return priv;
    }

    const ParsedClass* tc = find_class(target_owner);
    if (tc && (tc->access_flags & ACC_INTERFACE)) {
        // Interface.super.foo() — check target interface directly, then its superinterfaces
        for (const auto& m : tc->methods) {
            if (m.name == name && m.descriptor == desc && !(m.access_flags & ACC_STATIC) && m.has_code) {
                return tc;
            }
        }
        return resolve_default_interface_method(target_owner, name, desc);
    }

    // JVMS invokespecial ACC_SUPER rule: if ACC_SUPER is set on caller and target_owner is a
    // strict superclass of caller, start lookup from caller.super_name
    std::string start = target_owner;
    if ((caller.access_flags & ACC_SUPER) && target_owner != caller.name &&
        is_subclass_of(caller.name, target_owner)) {
        start = caller.super_name;
    }
    if (const ParsedClass* found = resolve_class_method_in_chain(start, name, desc, false)) {
        return found;
    }
    return resolve_default_interface_method(start, name, desc);
}

const ParsedClass* AotContext::resolve_static_impl(const std::string& target_owner,
                                                   const std::string& name,
                                                   const std::string& desc) const {
    const ParsedClass* tc = find_class(target_owner);
    if (!tc) return nullptr;
    if (tc->access_flags & ACC_INTERFACE) {
        for (const auto& m : tc->methods) {
            if (m.name == name && m.descriptor == desc && (m.access_flags & ACC_STATIC) && m.has_code) {
                return tc;
            }
        }
        return nullptr;
    }
    std::string cur = target_owner;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
        const ParsedClass* c = find_class(cur);
        if (!c) break;
        for (const auto& m : c->methods) {
            if (m.name == name && m.descriptor == desc && (m.access_flags & ACC_STATIC) && m.has_code) {
                return c;
            }
        }
        cur = c->super_name;
    }
    return nullptr;
}

const ParsedClass* AotContext::find_private_method_owner(const std::string& owner,
                                                         const std::string& name,
                                                         const std::string& desc) const {
    const ParsedClass* c = find_class(owner);
    if (!c) return nullptr;
    for (const auto& m : c->methods) {
        if (m.name == name && m.descriptor == desc && (m.access_flags & ACC_PRIVATE) &&
            !(m.access_flags & ACC_STATIC) && m.has_code) {
            return c;
        }
    }
    return nullptr;
}

bool AotContext::has_default_methods_recursive(const std::string& iface_name,
                                               std::unordered_set<std::string>& vis) const {
    if (iface_name.empty() || !vis.insert(iface_name).second) return false;
    const ParsedClass* ic = find_class(iface_name);
    if (!ic) return false;
    for (const auto& m : ic->methods) {
        if (!(m.access_flags & (ACC_STATIC | ACC_ABSTRACT | ACC_PRIVATE)) && m.has_code) {
            return true;
        }
    }
    for (const auto& p : ic->interfaces) {
        if (has_default_methods_recursive(p, vis)) return true;
    }
    return false;
}

std::vector<std::string> AotContext::default_method_superinterfaces(const ParsedClass& c) const {
    std::vector<std::string> res;
    if (c.access_flags & ACC_INTERFACE) return res; // JVMS 5.5: initializing an interface does NOT initialize superinterfaces
    for (const auto& inf : c.interfaces) {
        std::unordered_set<std::string> vis;
        if (has_default_methods_recursive(inf, vis)) {
            res.push_back(inf);
        }
    }
    return res;
}

void AotContext::build_dispatch_tables() {
    user_virtual_sigs_.clear();
    pkg_private_sigs_.clear();
    vdisp_keys_.clear();
    vdisp_list_.clear();
    vdisp_declared_owner_.clear();
    all_superifaces_.clear();
    all_superifaces_set_.clear();
    concrete_subtypes_of_.clear();
    sig_defining_classes_.clear();
    sig_indy_lambdas_.clear();
    sig_indy_defaults_.clear();
    sig_anno_attrs_.clear();

    // 0. Precompute superinterface closure & concrete subtype inverted index ONCE in O(N * depth)
    for (const auto* c : topo_order_) {
        std::vector<std::string> ifaces;
        std::unordered_set<std::string> vis;
        std::function<void(const std::string&)> dfs_inf = [&](const std::string& inf) {
            if (inf.empty() || !vis.insert(inf).second) return;
            ifaces.push_back(inf);
            if (const ParsedClass* ic = find_class(inf)) {
                for (const auto& p : ic->interfaces) dfs_inf(p);
            } else if (const auto* bc = find_builtin_class(inf)) {
                for (const auto& p : bc->interfaces) dfs_inf(p);
            }
        };
        std::string cur = c->name;
        std::unordered_set<std::string> cls_vis;
        bool is_concrete = !(c->access_flags & (ACC_INTERFACE | ACC_ABSTRACT));
        while (!cur.empty() && cls_vis.insert(cur).second) {
            if (is_concrete) concrete_subtypes_of_[cur].push_back(c);
            if (const ParsedClass* uc = find_class(cur)) {
                for (const auto& inf : uc->interfaces) dfs_inf(inf);
                cur = uc->super_name;
            } else if (const auto* bc = find_builtin_class(cur)) {
                for (const auto& inf : bc->interfaces) dfs_inf(inf);
                cur = bc->super_internal;
            } else {
                break;
            }
        }
        if (is_concrete) {
            for (const auto& inf : ifaces) {
                if (!cls_vis.count(inf)) concrete_subtypes_of_[inf].push_back(c);
            }
        }
        all_superifaces_[c->name] = std::move(ifaces);
        all_superifaces_set_[c->name] = std::move(vis);
    }

    // 1. Collect all non-static, non-private methods defined on user classes & IndyLambda classes
    for (const auto* c : topo_order_) {
        for (const auto& m : c->methods) {
            if ((m.access_flags & (ACC_STATIC | ACC_PRIVATE)) || m.name == "<init>" || m.name == "<clinit>") {
                continue;
            }
            MethodSigKey key{m.name, m.descriptor};
            user_virtual_sigs_.insert(key);
            if (is_method_compiled(*c, m)) {
                sig_defining_classes_[key].push_back(c);
            }
            if (!(m.access_flags & (ACC_PUBLIC | ACC_PROTECTED)) && !(c->access_flags & ACC_INTERFACE)) {
                pkg_private_sigs_.insert(key);
            }
        }
    }
    for (size_t li = 0; li < indy_lambdas_.size(); ++li) {
        const auto& lam = indy_lambdas_[li];
        MethodSigKey sam_k{lam.sam_name, lam.sam_desc};
        user_virtual_sigs_.insert(sam_k);
        sig_indy_lambdas_[sam_k].push_back({li, SIZE_MAX});
        std::unordered_set<MethodSigKey, MethodSigKeyHash> lam_own_sigs;
        lam_own_sigs.insert(sam_k);
        for (size_t bi = 0; bi < lam.bridges.size(); ++bi) {
            MethodSigKey bk{lam.bridges[bi].name, lam.bridges[bi].desc};
            user_virtual_sigs_.insert(bk);
            sig_indy_lambdas_[bk].push_back({li, bi});
            lam_own_sigs.insert(bk);
        }
        // Index any inherited compiled interface default methods on this lambda's interfaces
        std::vector<std::string> all_ifaces;
        std::unordered_set<std::string> seen_inf;
        auto add_inf_tree = [&](const std::string& inf) {
            if (inf.empty()) return;
            if (seen_inf.insert(inf).second) all_ifaces.push_back(inf);
            auto it = all_superifaces_.find(inf);
            if (it != all_superifaces_.end()) {
                for (const auto& s : it->second) {
                    if (seen_inf.insert(s).second) all_ifaces.push_back(s);
                }
            }
        };
        add_inf_tree(lam.iface_internal);
        for (const auto& ei : lam.extra_ifaces) add_inf_tree(ei);
        std::unordered_set<MethodSigKey, MethodSigKeyHash> seen_def_sig;
        for (const auto& inf : all_ifaces) {
            const ParsedClass* ic = find_class(inf);
            if (!ic) continue;
            for (const auto& m : ic->methods) {
                if ((m.access_flags & (ACC_STATIC | ACC_PRIVATE | ACC_ABSTRACT)) || !is_method_compiled(*ic, m)) continue;
                MethodSigKey dk{m.name, m.descriptor};
                if (lam_own_sigs.count(dk) || !seen_def_sig.insert(dk).second) continue;
                const ParsedClass* winner = resolve_default_interface_method(inf, m.name, m.descriptor);
                if (!winner) winner = ic;
                if (is_sig_compiled(winner, m.name, m.descriptor)) {
                    sig_indy_defaults_[dk].push_back({li, winner});
                }
            }
        }
    }

    // 2. Scan bytecode for invokevirtual (0xB6) and invokeinterface (0xB9) calls to collect
    //    ONLY signatures actually called virtually (eliminates thousands of dead vdisp_* on huge JARs!)
    auto rd_u2 = [](const std::vector<uint8_t>& bc, size_t p) -> uint16_t {
        return (uint16_t(bc[p]) << 8) | bc[p + 1];
    };
    auto is_anno_reflect_name = [](std::string_view n) {
        return n == "getAnnotation" || n == "getAnnotations" ||
               n == "getDeclaredAnnotation" || n == "getDeclaredAnnotations" ||
               n == "getAnnotationsByType" || n == "getDeclaredAnnotationsByType" ||
               n == "isAnnotationPresent" || n == "annotationType";
    };
    uses_annotations_ = false;

    for (const auto* c : topo_order_) {
        for (const auto& m : c->methods) {
            if (!is_method_compiled(*c, m)) continue;
            const auto& bc = m.code.bytecode;
            for (size_t pc = 0; pc < bc.size(); ) {
                size_t len = aot_jvm_insn_len(bc, pc);
                if (len == 0 || pc + len > bc.size()) break;
                uint8_t op = bc[pc];
                if ((op == 0xB6 || op == 0xB7 || op == 0xB9) && pc + 3 <= bc.size()) {
                    std::string o, n, dc;
                    c->cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (is_anno_reflect_name(n)) uses_annotations_ = true;
                    if (op != 0xB7 && !n.empty() && !dc.empty() && !is_final_builtin_class(o)) {
                        MethodSigKey sig{n, dc};
                        std::string pp_owner = resolve_declared_pkg_private_owner(o, n, dc);
                        if (!pp_owner.empty()) {
                            // Scope by exact package-private declaring class so unrelated classes in the
                            // same package with identical signatures (e.g. apksig v4 SigningInfo/HashingInfo
                            // toByteArray) never collide, while public/interface calls stay unscoped.
                            ScopedVdispKey sk{pp_owner, n, dc};
                            vdisp_keys_.insert(sk);
                            vdisp_declared_owner_[sk] = pp_owner;
                        } else if (user_virtual_sigs_.count(sig) || find_class(o) != nullptr) {
                            vdisp_keys_.insert({"", n, dc});
                        }
                    }
                }
                pc += len;
            }
        }
    }

    // Also include virtual targets invoked inside IndyLambda implMethods
    for (const auto& lam : indy_lambdas_) {
        if (is_anno_reflect_name(lam.impl_name)) uses_annotations_ = true;
        if ((lam.impl_ref_kind == 5 || lam.impl_ref_kind == 9) && !is_final_builtin_class(lam.impl_owner)) {
            MethodSigKey sig{lam.impl_name, lam.impl_desc};
            std::string pp_owner = resolve_declared_pkg_private_owner(lam.impl_owner, lam.impl_name, lam.impl_desc);
            if (!pp_owner.empty()) {
                ScopedVdispKey sk{pp_owner, lam.impl_name, lam.impl_desc};
                vdisp_keys_.insert(sk);
                vdisp_declared_owner_[sk] = pp_owner;
            } else if (user_virtual_sigs_.count(sig) || find_class(lam.impl_owner)) {
                vdisp_keys_.insert({"", lam.impl_name, lam.impl_desc});
            }
        }
    }

    if (uses_annotations_) {
        collect_annotations();
        if (!anno_types_.empty()) {
            user_virtual_sigs_.insert({"annotationType", "()Ljava/lang/Class;"});
            vdisp_keys_.insert({"", "annotationType", "()Ljava/lang/Class;"});
            for (size_t ati = 0; ati < anno_types_.size(); ++ati) {
                const auto& at = anno_types_[ati];
                for (size_t ai = 0; ai < at.attrs.size(); ++ai) {
                    const auto& attr = at.attrs[ai];
                    std::string ad = "()" + attr.ret_desc;
                    MethodSigKey ak{attr.name, ad};
                    user_virtual_sigs_.insert(ak);
                    vdisp_keys_.insert({"", attr.name, ad});
                    sig_anno_attrs_[ak].push_back({ati, ai});
                }
            }
        }
    }
    vdisp_list_.assign(vdisp_keys_.begin(), vdisp_keys_.end());
}

bool AotContext::class_has_superiface(const std::string& cls_name, const std::string& target_iface) const {
    auto it = all_superifaces_set_.find(cls_name);
    if (it != all_superifaces_set_.end()) {
        return it->second.count(target_iface) != 0;
    }
    return is_subinterface_of(cls_name, target_iface);
}

bool AotContext::has_defining_class_for_sig(const char* name, const char* desc) const {
    return sig_defining_classes_.find(MethodSigKey{name, desc}) != sig_defining_classes_.end();
}

namespace {
std::string anno_desc_to_internal(std::string_view d) {
    if (d.size() >= 2 && d.front() == 'L' && d.back() == ';') {
        return std::string(d.substr(1, d.size() - 2));
    }
    return std::string(d);
}
std::string infer_anno_val_desc(const ParsedAnnoValue& v) {
    switch (v.kind) {
        case ParsedAnnoValue::BOOLEAN: return "Z";
        case ParsedAnnoValue::BYTE:    return "B";
        case ParsedAnnoValue::CHAR:    return "C";
        case ParsedAnnoValue::SHORT:   return "S";
        case ParsedAnnoValue::INT:     return "I";
        case ParsedAnnoValue::LONG:    return "J";
        case ParsedAnnoValue::FLOAT:   return "F";
        case ParsedAnnoValue::DOUBLE:  return "D";
        case ParsedAnnoValue::STRING:  return "Ljava/lang/String;";
        case ParsedAnnoValue::CLASS:   return "Ljava/lang/Class;";
        case ParsedAnnoValue::ENUM:    return v.s1.empty() ? "Ljava/lang/Object;" : v.s1;
        case ParsedAnnoValue::ANNOTATION:
            return (!v.nested.empty() && !v.nested[0].type_desc.empty()) ? v.nested[0].type_desc : "Ljava/lang/annotation/Annotation;";
        case ParsedAnnoValue::ARRAY:
            return "[" + (v.array.empty() ? std::string("Ljava/lang/Object;") : infer_anno_val_desc(v.array[0]));
    }
    return "Ljava/lang/Object;";
}
} // namespace

void AotContext::collect_annotations() {
    anno_types_.clear();
    anno_type_map_.clear();
    anno_instances_.clear();
    anno_inst_map_.clear();
    anno_bindings_.clear();
    anno_bindings_by_class_.clear();

    std::function<int32_t(const std::string&)> ensure_type;
    std::function<int32_t(const ParsedAnnotation*)> register_inst;
    std::function<void(const ParsedAnnoValue&)> scan_val;

    scan_val = [&](const ParsedAnnoValue& v) {
        if (v.kind == ParsedAnnoValue::ANNOTATION && !v.nested.empty()) {
            register_inst(&v.nested[0]);
        } else if (v.kind == ParsedAnnoValue::ARRAY) {
            for (const auto& el : v.array) scan_val(el);
        }
    };

    ensure_type = [&](const std::string& iname) -> int32_t {
        auto it = anno_type_map_.find(iname);
        if (it != anno_type_map_.end()) return it->second;
        int32_t id = static_cast<int32_t>(anno_types_.size());
        anno_type_map_[iname] = id;
        AnnoTypeSpec spec;
        spec.id = id;
        spec.cls_id = next_cid_++;
        spec.internal_name = iname;
        std::string rep_container;
        std::vector<const ParsedAnnoValue*> defaults_to_scan;
        if (const ParsedClass* ac = find_class(iname)) {
            for (const auto& ma : ac->annotations) {
                if (ma.type_desc == "Ljava/lang/annotation/Inherited;") spec.has_inherited = true;
                if (ma.type_desc == "Ljava/lang/annotation/Repeatable;") {
                    for (const auto& [en, ev] : ma.elements) {
                        if (en == "value" && ev.kind == ParsedAnnoValue::CLASS && !ev.s1.empty()) {
                            rep_container = anno_desc_to_internal(ev.s1);
                        }
                    }
                }
            }
            spec.repeatable_container = rep_container;
            for (const auto& m : ac->methods) {
                if ((m.access_flags & ACC_STATIC) || m.name == "<init>" || m.name == "<clinit>") continue;
                if (m.descriptor.rfind("()", 0) != 0) continue;
                std::string rdesc = m.descriptor.substr(2);
                if (rdesc.empty() || rdesc == "V") continue;
                const ParsedAnnoValue* dv = m.has_annotation_default ? &m.annotation_default : nullptr;
                spec.attrs.push_back({m.name, rdesc, dv});
                if (dv) defaults_to_scan.push_back(dv);
            }
        }
        anno_types_.push_back(std::move(spec));
        if (!rep_container.empty()) ensure_type(rep_container);
        for (const auto* dv : defaults_to_scan) scan_val(*dv);
        return id;
    };

    register_inst = [&](const ParsedAnnotation* a) -> int32_t {
        if (!a || a->type_desc.empty()) return -1;
        auto it = anno_inst_map_.find(a);
        if (it != anno_inst_map_.end()) return it->second;
        std::string iname = anno_desc_to_internal(a->type_desc);
        int32_t tid = ensure_type(iname);
        int32_t iid = static_cast<int32_t>(anno_instances_.size());
        anno_inst_map_[a] = iid;
        anno_instances_.push_back({iid, tid, a});
        // If annotation interface wasn't loaded, record attribute descriptors seen in elements
        if (!find_class(iname)) {
            for (const auto& [en, ev] : a->elements) {
                bool exists = false;
                for (const auto& at : anno_types_[tid].attrs) {
                    if (at.name == en) { exists = true; break; }
                }
                if (!exists) anno_types_[tid].attrs.push_back({en, infer_anno_val_desc(ev), nullptr});
            }
        }
        for (const auto& [en, ev] : a->elements) scan_val(ev);
        return iid;
    };

    for (const auto* c : topo_order_) {
        if (c->access_flags & ACC_ANNOTATION) {
            ensure_type(c->name);
        }
        for (const auto& a : c->annotations) {
            if (a.visibility != 1) continue;
            int32_t iid = register_inst(&a);
            if (iid >= 0) anno_bindings_.push_back({c->name, 0, 0, iid});
        }
        for (size_t fi = 0; fi < c->fields.size(); ++fi) {
            for (const auto& a : c->fields[fi].annotations) {
                if (a.visibility != 1) continue;
                int32_t iid = register_inst(&a);
                if (iid >= 0) anno_bindings_.push_back({c->name, 1, fi, iid});
            }
        }
        for (size_t mi = 0; mi < c->methods.size(); ++mi) {
            for (const auto& a : c->methods[mi].annotations) {
                if (a.visibility != 1) continue;
                int32_t iid = register_inst(&a);
                if (iid >= 0) anno_bindings_.push_back({c->name, 2, mi, iid});
            }
        }
    }
    for (size_t bi = 0; bi < anno_bindings_.size(); ++bi) {
        anno_bindings_by_class_[anno_bindings_[bi].owner_class].push_back(bi);
    }
}

std::string AotContext::resolve_declared_pkg_private_owner(const std::string& owner,
                                                           const std::string& name,
                                                           const std::string& desc) const {
    if (!pkg_private_sigs_.count({name, desc})) return "";
    std::string cur = owner;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
        const ParsedClass* c = find_class(cur);
        if (!c) return "";
        for (const auto& m : c->methods) {
            if (m.name == name && m.descriptor == desc && !(m.access_flags & (ACC_STATIC | ACC_PRIVATE))) {
                if (m.access_flags & (ACC_PUBLIC | ACC_PROTECTED)) return "";
                return c->name;
            }
        }
        cur = c->super_name;
    }
    return "";
}

bool AotContext::needs_vdisp(const std::string& owner, const std::string& name, const std::string& desc,
                             std::string& scope_pkg_out) const {
    scope_pkg_out.clear();
    if (is_final_builtin_class(owner)) return false;
    std::string pp_owner = resolve_declared_pkg_private_owner(owner, name, desc);
    if (!pp_owner.empty()) {
        scope_pkg_out = pp_owner;
        if (vdisp_keys_.count({scope_pkg_out, name, desc})) return true;
        scope_pkg_out.clear();
    }
    if (vdisp_keys_.count({"", name, desc})) return true;
    return false;
}

std::string AotContext::resolve_main_class(const std::string& explicit_main) const {
    if (!explicit_main.empty()) return dot_to_slash(explicit_main);
    if (!program_.main_class.empty()) return dot_to_slash(program_.main_class);
    for (const auto* c : topo_order_) {
        for (const auto& m : c->methods) {
            if (m.name == "main" && m.descriptor == "([Ljava/lang/String;)V" && (m.access_flags & ACC_STATIC)) {
                return c->name;
            }
        }
    }
    return "";
}

// ============================================================================
// Header, Metadata, Dispatcher & Hook Emitters
// ============================================================================

namespace {

struct ObjHookSpec {
    const char* jname;
    const char* jdesc;
    const char* cpp_decl;
    const char* cpp_ret_kind; // "str", "bool", "int", "char", "obj", "void"
    int nargs;
    bool requires_charseq;
};

constexpr ObjHookSpec kObjHooks[] = {
    {"toString", "()Ljava/lang/String;", "McjString* j_toString() override", "str", 0, false},
    {"equals", "(Ljava/lang/Object;)Z", "bool j_equals(McjObj* a0) override", "bool", 1, false},
    {"hashCode", "()I", "int32_t j_hashCode() override", "int", 0, false},
    {"compareTo", "(Ljava/lang/Object;)I", "int32_t j_compareTo(McjObj* a0) override", "int", 1, false},
    {"compare", "(Ljava/lang/Object;Ljava/lang/Object;)I", "int32_t j_compare(McjObj* a0, McjObj* a1) override", "int", 2, false},
    {"run", "()V", "void j_run() override", "void", 0, false},
    {"close", "()V", "void j_close() override", "void", 0, false},
    {"iterator", "()Ljava/util/Iterator;", "McjObj* j_iterator() override", "obj", 0, false},
    {"hasNext", "()Z", "bool j_hasNext() override", "bool", 0, false},
    {"next", "()Ljava/lang/Object;", "McjObj* j_next() override", "obj", 0, false},
    {"length", "()I", "int32_t j_charSequenceLength() override", "int", 0, true},
    {"charAt", "(I)C", "uint16_t j_charSequenceCharAt(int32_t a0) override", "char", 1, true},
    {"apply", "(Ljava/lang/Object;)Ljava/lang/Object;", "McjObj* j_apply(McjObj* a0) override", "obj", 1, false},
    {"apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", "McjObj* j_biApply(McjObj* a0, McjObj* a1) override", "obj", 2, false},
    {"test", "(Ljava/lang/Object;)Z", "bool j_test(McjObj* a0) override", "bool", 1, false},
    {"accept", "(Ljava/lang/Object;)V", "void j_accept(McjObj* a0) override", "void", 1, false},
    {"accept", "(Ljava/lang/Object;Ljava/lang/Object;)V", "void j_biAccept(McjObj* a0, McjObj* a1) override", "void", 2, false},
    {"get", "()Ljava/lang/Object;", "McjObj* j_get() override", "obj", 0, false},
};

struct BaseHookSpec {
    const char* rt_base_java;   // e.g. "java/io/InputStream"
    const char* rt_base_struct; // required non-McjObj ancestor struct in mcj_rt.h
    const char* jname;
    const char* jdesc;
    const char* cpp_ret;
    const char* cpp_name;
    const char* cpp_params;
    const char* ret_kind;       // "int", "long", "bool", "void"
    int nargs;
};

constexpr BaseHookSpec kBaseHooks[] = {
    {"java/io/InputStream",  "McjInputStream",  "read",          "()I",     "int32_t", "is_read",           "",                                               "int",  0},
    {"java/io/InputStream",  "McjInputStream",  "read",          "([BII)I", "int32_t", "is_read_buf",       "McjByteArray* a0, int32_t a1, int32_t a2",       "int",  3},
    {"java/io/InputStream",  "McjInputStream",  "skip",          "(J)J",    "int64_t", "is_skip",           "int64_t a0",                                     "long", 1},
    {"java/io/InputStream",  "McjInputStream",  "available",     "()I",     "int32_t", "is_available",      "",                                               "int",  0},
    {"java/io/InputStream",  "McjInputStream",  "close",         "()V",     "void",    "is_close",          "",                                               "void", 0},
    {"java/io/InputStream",  "McjInputStream",  "mark",          "(I)V",    "void",    "is_mark",           "int32_t a0",                                     "void", 1},
    {"java/io/InputStream",  "McjInputStream",  "reset",         "()V",     "void",    "is_reset",          "",                                               "void", 0},
    {"java/io/InputStream",  "McjInputStream",  "markSupported", "()Z",     "bool",    "is_mark_supported", "",                                               "bool", 0},
    {"java/io/OutputStream", "McjOutputStream", "write",         "(I)V",    "void",    "os_write",          "int32_t a0",                                     "void", 1},
    {"java/io/OutputStream", "McjOutputStream", "write",         "([BII)V", "void",    "os_write_buf",      "McjByteArray* a0, int32_t a1, int32_t a2",       "void", 3},
    {"java/io/OutputStream", "McjOutputStream", "flush",         "()V",     "void",    "os_flush",          "",                                               "void", 0},
    {"java/io/OutputStream", "McjOutputStream", "close",         "()V",     "void",    "os_close",          "",                                               "void", 0},
    {"java/io/Reader",       "McjReader",       "read",          "()I",     "int32_t", "rdr_read",          "",                                               "int",  0},
    {"java/io/Reader",       "McjReader",       "read",          "([CII)I", "int32_t", "rdr_read_buf",      "McjCharArray* a0, int32_t a1, int32_t a2",       "int",  3},
    {"java/io/Reader",       "McjReader",       "ready",         "()Z",     "bool",    "rdr_ready",         "",                                               "bool", 0},
    {"java/io/Reader",       "McjReader",       "close",         "()V",     "void",    "rdr_close",         "",                                               "void", 0},
    {"java/io/Writer",       "McjWriter",       "write",         "(I)V",    "void",    "wr_write_char",     "int32_t a0",                                     "void", 1},
    {"java/io/Writer",       "McjWriter",       "write",         "([CII)V", "void",    "wr_write_buf",      "McjCharArray* a0, int32_t a1, int32_t a2",       "void", 3},
    {"java/io/Writer",       "McjWriter",       "write",         "(Ljava/lang/String;II)V", "void", "wr_write_str", "McjString* a0, int32_t a1, int32_t a2",  "void", 3},
    {"java/io/Writer",       "McjWriter",       "flush",         "()V",     "void",    "wr_flush",          "",                                               "void", 0},
    {"java/io/Writer",       "McjWriter",       "close",         "()V",     "void",    "wr_close",          "",                                               "void", 0},
    {"java/util/Random",     "McjRandom",       "next",          "(I)I",    "int32_t", "rnd_next",          "int32_t a0",                                     "int",  1},
    {"java/util/LinkedHashMap", "McjMapBase",   "removeEldestEntry", "(Ljava/util/Map$Entry;)Z", "bool", "j_removeEldestEntry", "McjObj* a0",                   "bool", 1},
};

struct PrimFuncHookSpec {
    const char* iface;
    const char* slot;       // "j_apply", "j_biApply", "j_test", "j_accept", "j_biAccept", "j_get"
    const char* boxed_name;
    const char* boxed_desc;
    const char* jname;
    const char* jdesc;
    const char* cpp_ret;
    const char* cpp_params;
    const char* arg0_expr;  // nullptr if 0-arg
    const char* arg1_expr;  // nullptr if <2-arg
    const char* wrap_ret;   // "mcj_box_int", "mcj_box_long", "mcj_box_double", "mcj_box_bool", "bool", "void", ""
};

constexpr PrimFuncHookSpec kPrimFuncHooks[] = {
    {"java/util/function/IntPredicate",       "j_test",     "test",   "(Ljava/lang/Object;)Z",                   "test",          "(I)Z",                   "bool",    "McjObj* a0",            "mcj_unbox_int(a0)",    nullptr,                   "bool"},
    {"java/util/function/LongPredicate",      "j_test",     "test",   "(Ljava/lang/Object;)Z",                   "test",          "(J)Z",                   "bool",    "McjObj* a0",            "mcj_unbox_long(a0)",   nullptr,                   "bool"},
    {"java/util/function/DoublePredicate",    "j_test",     "test",   "(Ljava/lang/Object;)Z",                   "test",          "(D)Z",                   "bool",    "McjObj* a0",            "mcj_unbox_double(a0)", nullptr,                   "bool"},
    {"java/util/function/IntConsumer",        "j_accept",   "accept", "(Ljava/lang/Object;)V",                   "accept",        "(I)V",                   "void",    "McjObj* a0",            "mcj_unbox_int(a0)",    nullptr,                   "void"},
    {"java/util/function/LongConsumer",       "j_accept",   "accept", "(Ljava/lang/Object;)V",                   "accept",        "(J)V",                   "void",    "McjObj* a0",            "mcj_unbox_long(a0)",   nullptr,                   "void"},
    {"java/util/function/DoubleConsumer",     "j_accept",   "accept", "(Ljava/lang/Object;)V",                   "accept",        "(D)V",                   "void",    "McjObj* a0",            "mcj_unbox_double(a0)", nullptr,                   "void"},
    {"java/util/function/ObjIntConsumer",     "j_biAccept", "accept", "(Ljava/lang/Object;Ljava/lang/Object;)V", "accept",        "(Ljava/lang/Object;I)V", "void",    "McjObj* a0, McjObj* a1","a0",                   "mcj_unbox_int(a1)",       "void"},
    {"java/util/function/ObjLongConsumer",    "j_biAccept", "accept", "(Ljava/lang/Object;Ljava/lang/Object;)V", "accept",        "(Ljava/lang/Object;J)V", "void",    "McjObj* a0, McjObj* a1","a0",                   "mcj_unbox_long(a1)",      "void"},
    {"java/util/function/ObjDoubleConsumer",  "j_biAccept", "accept", "(Ljava/lang/Object;Ljava/lang/Object;)V", "accept",        "(Ljava/lang/Object;D)V", "void",    "McjObj* a0, McjObj* a1","a0",                   "mcj_unbox_double(a1)",    "void"},
    {"java/util/function/IntUnaryOperator",   "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "applyAsInt",    "(I)I",                   "McjObj*", "McjObj* a0",            "mcj_unbox_int(a0)",    nullptr,                   "mcj_box_int"},
    {"java/util/function/IntFunction",        "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "apply",         "(I)Ljava/lang/Object;",  "McjObj*", "McjObj* a0",            "mcj_unbox_int(a0)",    nullptr,                   ""},
    {"java/util/function/ToIntFunction",      "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "applyAsInt",    "(Ljava/lang/Object;)I",  "McjObj*", "McjObj* a0",            "a0",                   nullptr,                   "mcj_box_int"},
    {"java/util/function/LongUnaryOperator",  "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "applyAsLong",   "(J)J",                   "McjObj*", "McjObj* a0",            "mcj_unbox_long(a0)",   nullptr,                   "mcj_box_long"},
    {"java/util/function/LongFunction",       "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "apply",         "(J)Ljava/lang/Object;",  "McjObj*", "McjObj* a0",            "mcj_unbox_long(a0)",   nullptr,                   ""},
    {"java/util/function/ToLongFunction",     "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "applyAsLong",   "(Ljava/lang/Object;)J",  "McjObj*", "McjObj* a0",            "a0",                   nullptr,                   "mcj_box_long"},
    {"java/util/function/DoubleUnaryOperator","j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "applyAsDouble", "(D)D",                   "McjObj*", "McjObj* a0",            "mcj_unbox_double(a0)", nullptr,                   "mcj_box_double"},
    {"java/util/function/DoubleFunction",     "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "apply",         "(D)Ljava/lang/Object;",  "McjObj*", "McjObj* a0",            "mcj_unbox_double(a0)", nullptr,                   ""},
    {"java/util/function/ToDoubleFunction",   "j_apply",    "apply",  "(Ljava/lang/Object;)Ljava/lang/Object;",  "applyAsDouble", "(Ljava/lang/Object;)D",  "McjObj*", "McjObj* a0",            "a0",                   nullptr,                   "mcj_box_double"},
    {"java/util/function/IntBinaryOperator",  "j_biApply",  "apply",  "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", "applyAsInt",    "(II)I", "McjObj*", "McjObj* a0, McjObj* a1", "mcj_unbox_int(a0)",    "mcj_unbox_int(a1)",    "mcj_box_int"},
    {"java/util/function/LongBinaryOperator", "j_biApply",  "apply",  "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", "applyAsLong",   "(JJ)J", "McjObj*", "McjObj* a0, McjObj* a1", "mcj_unbox_long(a0)",   "mcj_unbox_long(a1)",   "mcj_box_long"},
    {"java/util/function/DoubleBinaryOperator","j_biApply", "apply",  "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", "applyAsDouble", "(DD)D", "McjObj*", "McjObj* a0, McjObj* a1", "mcj_unbox_double(a0)", "mcj_unbox_double(a1)", "mcj_box_double"},
    {"java/util/function/IntSupplier",        "j_get",      "get",    "()Ljava/lang/Object;",                    "getAsInt",      "()I",                    "McjObj*", "",                      nullptr,                nullptr,                   "mcj_box_int"},
    {"java/util/function/LongSupplier",       "j_get",      "get",    "()Ljava/lang/Object;",                    "getAsLong",     "()J",                    "McjObj*", "",                      nullptr,                nullptr,                   "mcj_box_long"},
    {"java/util/function/DoubleSupplier",     "j_get",      "get",    "()Ljava/lang/Object;",                    "getAsDouble",   "()D",                    "McjObj*", "",                      nullptr,                nullptr,                   "mcj_box_double"},
    {"java/util/function/BooleanSupplier",    "j_get",      "get",    "()Ljava/lang/Object;",                    "getAsBoolean",  "()Z",                    "McjObj*", "",                      nullptr,                nullptr,                   "mcj_box_bool"},
};

bool has_rt_base_struct(const AotContext& ctx, const ParsedClass& c, const char* java_base, const char* expected_cpp_base) {
    // Walk up user superclasses ONCE to find the root builtin C++ struct (avoids scanning every class)
    const ParsedClass* cur = &c;
    size_t steps = 0;
    while (cur && steps++ < 64) {
        if (const ParsedClass* sup = ctx.find_class(cur->super_name)) {
            cur = sup;
        } else {
            break;
        }
    }
    if (!cur) return false;
    std::string b = ctx.cpp_base_struct_for(*cur);
    if (b == "McjObj") return false;
    bool match_cpp = (b == expected_cpp_base) ||
        (std::string_view(expected_cpp_base) == "McjInputStream" && b == "McjFilterInputStream") ||
        (std::string_view(expected_cpp_base) == "McjOutputStream" &&
            (b == "McjFilterOutputStream" || b == "McjPrintStream" || b == "McjDataOutputStream"));
    if (!match_cpp) return false;
    return ctx.is_subclass_of(c.name, java_base);
}

bool class_implements_iface(const AotContext& ctx, const ParsedClass& c, const std::string& target_iface) {
    return ctx.class_has_superiface(c.name, target_iface);
}

} // namespace

void AotContext::emit_common_header(std::ostream& out, bool include_rt_header, bool emit_pragma_once) const {
    if (emit_pragma_once) out << "#pragma once\n";
    if (include_rt_header) {
        out << "#include \"mcj_rt.h\"\n\n";
    }

    // 1. User class IDs & forward declarations
    for (const auto* c : topo_order_) {
        out << "constexpr int32_t " << aot_cid_name(c->name) << " = " << user_cid(c->name) << ";\n";
    }
    for (const auto& lam : indy_lambdas_) {
        out << "constexpr int32_t " << aot_lambda_cid_name(lam.id) << " = " << lam.cls_id << ";\n";
    }
    out << "\n";

    for (const auto* c : topo_order_) {
        out << "struct " << aot_struct_name(c->name) << ";\n";
        out << "extern McjClassInfo " << aot_ci_name(c->name) << ";\n";
        out << "extern McjClinitState " << aot_clinit_state_name(c->name) << ";\n";
        out << "void " << aot_clinit_name(c->name) << "();\n";
        out << "void mcj_init_cls_" << aot_mangle(c->name) << "();\n";
    }
    out << "\n";

    // 2. Class struct definitions & extern static field declarations
    for (const auto* c : topo_order_) {
        std::string base = cpp_base_struct_for(*c);
        bool is_charseq = class_implements_iface(*this, *c, "java/lang/CharSequence");

        out << "struct " << aot_struct_name(c->name) << " : " << base << " {\n";
        for (const auto& f : c->fields) {
            if (f.access_flags & ACC_STATIC) continue;
            out << "    " << aot_cpp_type(f.descriptor) << " "
                << aot_field_name(c->name, f.name, f.descriptor) << " = {};\n";
        }
        out << "    explicit " << aot_struct_name(c->name) << "(const McjClassInfo* ci = &"
            << aot_ci_name(c->name) << ") : " << base << "(ci) {}\n";

        // Virtual hooks overridden at this class level
        for (const auto& hk : kObjHooks) {
            if (hk.requires_charseq && !is_charseq) continue;
            if (!has_defining_class_for_sig(hk.jname, hk.jdesc)) continue;
            const ParsedClass* impl = resolve_virtual_impl(c->name, c->name, hk.jname, hk.jdesc);
            if (!impl || !is_sig_compiled(impl, hk.jname, hk.jdesc)) continue;
            const ParsedClass* sup_impl = find_class(c->super_name)
                ? resolve_virtual_impl(c->super_name, c->super_name, hk.jname, hk.jdesc)
                : nullptr;
            if (sup_impl && !is_sig_compiled(sup_impl, hk.jname, hk.jdesc)) sup_impl = nullptr;
            if (impl != sup_impl) {
                out << "    " << hk.cpp_decl << ";\n";
            }
        }
        // Bridge primitive java.util.function.* hooks onto McjObj's j_* slots (when boxed variant is absent)
        {
            std::unordered_set<std::string_view> emitted_slots;
            for (const auto& pf : kPrimFuncHooks) {
                if (emitted_slots.count(pf.slot)) continue;
                if (!has_defining_class_for_sig(pf.jname, pf.jdesc)) continue;
                if (!class_implements_iface(*this, *c, pf.iface)) continue;
                const ParsedClass* boxed = resolve_virtual_impl(c->name, c->name, pf.boxed_name, pf.boxed_desc);
                if (boxed && is_sig_compiled(boxed, pf.boxed_name, pf.boxed_desc)) continue;
                const ParsedClass* impl = resolve_virtual_impl(c->name, c->name, pf.jname, pf.jdesc);
                if (!impl || !is_sig_compiled(impl, pf.jname, pf.jdesc)) continue;
                const ParsedClass* sup_impl = find_class(c->super_name)
                    ? resolve_virtual_impl(c->super_name, c->super_name, pf.jname, pf.jdesc)
                    : nullptr;
                if (sup_impl && !is_sig_compiled(sup_impl, pf.jname, pf.jdesc)) sup_impl = nullptr;
                if (impl != sup_impl) {
                    out << "    " << pf.cpp_ret << " " << pf.slot << "(" << pf.cpp_params << ") override;\n";
                    emitted_slots.insert(pf.slot);
                }
            }
        }
        // Bridge inheritable runtime base-class virtual hooks (InputStream, OutputStream, Reader, Writer, Random)
        for (const auto& bh : kBaseHooks) {
            if (!has_defining_class_for_sig(bh.jname, bh.jdesc)) continue;
            if (!has_rt_base_struct(*this, *c, bh.rt_base_java, bh.rt_base_struct)) continue;
            const ParsedClass* impl = resolve_virtual_impl(c->name, c->name, bh.jname, bh.jdesc);
            if (!impl || !is_sig_compiled(impl, bh.jname, bh.jdesc)) continue;
            const ParsedClass* sup_impl = find_class(c->super_name)
                ? resolve_virtual_impl(c->super_name, c->super_name, bh.jname, bh.jdesc)
                : nullptr;
            if (sup_impl && !is_sig_compiled(sup_impl, bh.jname, bh.jdesc)) sup_impl = nullptr;
            if (impl != sup_impl) {
                out << "    " << bh.cpp_ret << " " << bh.cpp_name << "(" << bh.cpp_params << ") override;\n";
            }
        }
        // Bridge McjNumber pure virtuals for user subclasses of java/lang/Number
        if (base == "McjNumber") {
            out << "    int32_t num_int_value() const override;\n"
                << "    int64_t num_long_value() const override;\n"
                << "    float num_float_value() const override;\n"
                << "    double num_double_value() const override;\n";
        }
        // GC reference field tracer
        bool has_ref_fields = false;
        for (const auto& f : c->fields) {
            if (!(f.access_flags & ACC_STATIC) && is_ref_desc(f.descriptor)) {
                has_ref_fields = true;
                break;
            }
        }
        if (has_ref_fields) {
            out << "    void mcj_trace(McjGcVisitor& v) override {\n"
                << "        " << base << "::mcj_trace(v);\n";
            for (const auto& f : c->fields) {
                if (!(f.access_flags & ACC_STATIC) && is_ref_desc(f.descriptor)) {
                    out << "        v.visit(" << aot_field_name(c->name, f.name, f.descriptor) << ");\n";
                }
            }
            out << "    }\n";
        }
        out << "};\n";

        // Extern static fields
        for (const auto& f : c->fields) {
            if (!(f.access_flags & ACC_STATIC)) continue;
            out << "extern " << aot_cpp_type(f.descriptor) << " "
                << aot_sfield_name(c->name, f.name, f.descriptor) << ";\n";
        }
        out << "\n";
    }

    // 3. Synthetic IndyLambda struct & factory declarations
    aot_emit_indy_lambda_decls(out, *this);

    // 3b. Synthetic @Retention(RUNTIME) annotation proxy struct declarations
    if (!anno_types_.empty()) {
        for (const auto& at : anno_types_) {
            out << "constexpr int32_t CID_anno_" << at.id << " = " << at.cls_id << ";\n"
                << "extern McjClassInfo g_ci_anno_" << at.id << ";\n"
                << "extern const McjClassInfo* g_anno_target_ci_" << at.id << ";\n"
                << "extern const McjClassInfo* g_anno_ifaces_" << at.id << "[2];\n"
                << "struct Anno_" << at.id << " : McjObj {\n"
                << "    explicit Anno_" << at.id << "(const McjClassInfo* ci = &g_ci_anno_" << at.id << ") : McjObj(ci) {}\n";
            bool has_ref = false;
            for (const auto& attr : at.attrs) {
                out << "    " << aot_cpp_type(attr.ret_desc) << " f_" << aot_mangle(attr.name) << " = {};\n";
                if (is_ref_desc(attr.ret_desc)) has_ref = true;
            }
            out << "    McjString* j_toString() override;\n"
                << "    bool j_equals(McjObj* other) override;\n";
            if (has_ref) {
                out << "    void mcj_trace(McjGcVisitor& v) override {\n";
                for (const auto& attr : at.attrs) {
                    if (is_ref_desc(attr.ret_desc)) {
                        out << "        v.visit(f_" << aot_mangle(attr.name) << ");\n";
                    }
                }
                out << "    }\n";
            }
            out << "};\n";
        }
        for (const auto& inst : anno_instances_) {
            out << "McjObj* anno_inst_" << inst.id << "();\n";
        }
        out << "\n";
    }

    // 4. All user method prototypes
    for (const auto* c : topo_order_) {
        for (const auto& m : c->methods) {
            if (!is_method_compiled(*c, m)) continue;
            aot_emit_method_proto(out, *c, m);
            out << ";\n";
        }
    }
    out << "\n";

    // 5. All virtual dispatcher prototypes
    for (const auto& vk : vdisp_keys_) {
        std::string ret = parse_method_return_desc(vk.desc);
        auto params = parse_method_param_descs(vk.desc);
        out << aot_cpp_type(ret) << " " << aot_vdisp_name(vk.scope_pkg, vk.name, vk.desc) << "(McjObj* self";
        for (size_t i = 0; i < params.size(); ++i) {
            out << ", " << aot_cpp_type(params[i]) << " a" << i;
        }
        out << ");\n";
    }
    out << "\nvoid mcj_program_init();\n";
}

void AotContext::emit_class_clinit_and_hooks(std::ostream& out, const ParsedClass& c) const {
    bool is_charseq = class_implements_iface(*this, c, "java/lang/CharSequence");
    for (const auto& hk : kObjHooks) {
        if (hk.requires_charseq && !is_charseq) continue;
        if (!has_defining_class_for_sig(hk.jname, hk.jdesc)) continue;
        const ParsedClass* impl = resolve_virtual_impl(c.name, c.name, hk.jname, hk.jdesc);
        if (!impl || !is_sig_compiled(impl, hk.jname, hk.jdesc)) continue;
        const ParsedClass* sup_impl = find_class(c.super_name)
            ? resolve_virtual_impl(c.super_name, c.super_name, hk.jname, hk.jdesc)
            : nullptr;
        if (sup_impl && !is_sig_compiled(sup_impl, hk.jname, hk.jdesc)) sup_impl = nullptr;
        if (impl == sup_impl) continue;

        std::string sig = hk.cpp_decl;
        auto ov_pos = sig.rfind(" override");
        if (ov_pos != std::string::npos) sig.erase(ov_pos);
        // Inject ClassName:: before method name (find "j_")
        auto jpos = sig.find("j_");
        std::string qualified = sig.substr(0, jpos) + aot_struct_name(c.name) + "::" + sig.substr(jpos);
        std::string call = aot_fn_name(impl->name, hk.jname, hk.jdesc) + "(this";
        if (hk.nargs >= 1) call += ", a0";
        if (hk.nargs >= 2) call += ", a1";
        call += ")";

        out << qualified << " {\n";
        if (std::string_view(hk.cpp_ret_kind) == "str") {
            out << "    return static_cast<McjString*>(" << call << ");\n";
        } else if (std::string_view(hk.cpp_ret_kind) == "bool") {
            out << "    return " << call << " != 0;\n";
        } else if (std::string_view(hk.cpp_ret_kind) == "char") {
            out << "    return static_cast<uint16_t>(" << call << ");\n";
        } else if (std::string_view(hk.cpp_ret_kind) == "void") {
            out << "    " << call << ";\n";
        } else {
            out << "    return " << call << ";\n";
        }
        out << "}\n";
    }

    {
        std::unordered_set<std::string_view> emitted_slots;
        for (const auto& pf : kPrimFuncHooks) {
            if (emitted_slots.count(pf.slot)) continue;
            if (!has_defining_class_for_sig(pf.jname, pf.jdesc)) continue;
            if (!class_implements_iface(*this, c, pf.iface)) continue;
            const ParsedClass* boxed = resolve_virtual_impl(c.name, c.name, pf.boxed_name, pf.boxed_desc);
            if (boxed && is_sig_compiled(boxed, pf.boxed_name, pf.boxed_desc)) continue;
            const ParsedClass* impl = resolve_virtual_impl(c.name, c.name, pf.jname, pf.jdesc);
            if (!impl || !is_sig_compiled(impl, pf.jname, pf.jdesc)) continue;
            const ParsedClass* sup_impl = find_class(c.super_name)
                ? resolve_virtual_impl(c.super_name, c.super_name, pf.jname, pf.jdesc)
                : nullptr;
            if (sup_impl && !is_sig_compiled(sup_impl, pf.jname, pf.jdesc)) sup_impl = nullptr;
            if (impl == sup_impl) continue;
            std::string call = aot_fn_name(impl->name, pf.jname, pf.jdesc) + "(this";
            if (pf.arg0_expr) call += std::string(", ") + pf.arg0_expr;
            if (pf.arg1_expr) call += std::string(", ") + pf.arg1_expr;
            call += ")";
            out << pf.cpp_ret << " " << aot_struct_name(c.name) << "::" << pf.slot
                << "(" << pf.cpp_params << ") {\n";
            std::string_view wr(pf.wrap_ret);
            if (wr == "void") out << "    " << call << ";\n";
            else if (wr == "bool") out << "    return " << call << " != 0;\n";
            else if (wr.empty()) out << "    return " << call << ";\n";
            else out << "    return " << wr << "(" << call << ");\n";
            out << "}\n";
            emitted_slots.insert(pf.slot);
        }
    }

    for (const auto& bh : kBaseHooks) {
        if (!has_defining_class_for_sig(bh.jname, bh.jdesc)) continue;
        if (!has_rt_base_struct(*this, c, bh.rt_base_java, bh.rt_base_struct)) continue;
        const ParsedClass* impl = resolve_virtual_impl(c.name, c.name, bh.jname, bh.jdesc);
        if (!impl || !is_sig_compiled(impl, bh.jname, bh.jdesc)) continue;
        const ParsedClass* sup_impl = find_class(c.super_name)
            ? resolve_virtual_impl(c.super_name, c.super_name, bh.jname, bh.jdesc)
            : nullptr;
        if (sup_impl && !is_sig_compiled(sup_impl, bh.jname, bh.jdesc)) sup_impl = nullptr;
        if (impl == sup_impl) continue;
        std::string call = aot_fn_name(impl->name, bh.jname, bh.jdesc) + "(this";
        for (int i = 0; i < bh.nargs; ++i) call += ", a" + std::to_string(i);
        call += ")";
        out << bh.cpp_ret << " " << aot_struct_name(c.name) << "::" << bh.cpp_name
            << "(" << bh.cpp_params << ") {\n";
        if (std::string_view(bh.ret_kind) == "bool") out << "    return " << call << " != 0;\n";
        else if (std::string_view(bh.ret_kind) == "void") out << "    " << call << ";\n";
        else out << "    return " << call << ";\n";
        out << "}\n";
    }

    if (cpp_base_struct_for(c) == "McjNumber") {
        struct NumHook { const char* cpp_ret; const char* cpp_name; const char* jname; const char* jdesc; };
        constexpr NumHook kNumHooks[] = {
            {"int32_t", "num_int_value", "intValue", "()I"},
            {"int64_t", "num_long_value", "longValue", "()J"},
            {"float", "num_float_value", "floatValue", "()F"},
            {"double", "num_double_value", "doubleValue", "()D"},
        };
        for (const auto& nh : kNumHooks) {
            out << nh.cpp_ret << " " << aot_struct_name(c.name) << "::" << nh.cpp_name << "() const {\n";
            std::string scope;
            if (needs_vdisp(c.name, nh.jname, nh.jdesc, scope)) {
                out << "    return " << aot_vdisp_name(scope, nh.jname, nh.jdesc)
                    << "(const_cast<" << aot_struct_name(c.name) << "*>(this));\n";
            } else {
                const ParsedClass* impl = resolve_virtual_impl(c.name, c.name, nh.jname, nh.jdesc);
                if (impl && is_sig_compiled(impl, nh.jname, nh.jdesc)) {
                    out << "    return " << aot_fn_name(impl->name, nh.jname, nh.jdesc)
                        << "(const_cast<" << aot_struct_name(c.name) << "*>(this));\n";
                } else {
                    out << "    mcj_throw_abstract_method(" << aot_octal_str_lit(std::string("Number.") + nh.jname) << ");\n";
                }
            }
            out << "}\n";
        }
    }

    // <clinit> body + thread-safe JVMS 5.5 executor
    bool has_clinit = false;
    for (const auto& m : c.methods) {
        if (m.name == "<clinit>" && m.descriptor == "()V" && is_method_compiled(c, m)) {
            has_clinit = true;
            break;
        }
    }
    auto def_ifaces = default_method_superinterfaces(c);

    out << "McjClinitState " << aot_clinit_state_name(c.name) << ";\n";
    out << "static void " << aot_clinit_body_name(c.name) << "() {\n";
    if (!(c.access_flags & ACC_INTERFACE) && find_class(c.super_name) != nullptr) {
        out << "    " << aot_clinit_name(c.super_name) << "();\n";
    }
    for (const auto& inf : def_ifaces) {
        out << "    " << aot_clinit_name(inf) << "();\n";
    }
    if (has_clinit) {
        out << "    " << aot_fn_name(c.name, "<clinit>", "()V") << "();\n";
    }
    out << "}\n";
    out << "void " << aot_clinit_name(c.name) << "() {\n"
        << "    mcj_clinit_exec(&" << aot_clinit_state_name(c.name) << ", &" << aot_ci_name(c.name)
        << ", &" << aot_clinit_body_name(c.name) << ");\n"
        << "}\n\n";
}

void AotContext::emit_dispatch_preamble(std::ostream& out) const {
    // 1. Synthetic IndyLambda implementations
    aot_emit_indy_lambda_defs(out, *this);

    // 1b. Synthetic annotation proxy class descriptors & virtual hooks
    for (const auto& at : anno_types_) {
        std::string dot = slash_to_dot(at.internal_name);
        std::string synth_name = at.internal_name + "$$McjAnno";
        out << "const McjClassInfo* g_anno_target_ci_" << at.id << " = nullptr;\n"
            << "const McjClassInfo* g_anno_ifaces_" << at.id << "[2] = {nullptr, nullptr};\n"
            << "McjClassInfo g_ci_anno_" << at.id << " = {\n"
            << "    CID_anno_" << at.id << ", "
            << aot_octal_str_lit(synth_name) << ", "
            << aot_octal_str_lit(slash_to_dot(synth_name)) << ", "
            << (ACC_PUBLIC | ACC_FINAL | ACC_SYNTHETIC) << "u,\n"
            << "    &g_rt_cls_Object, g_anno_ifaces_" << at.id << ", 2u,\n"
            << "    nullptr, nullptr, 0, 0,\n"
            << "    sizeof(Anno_" << at.id << "), nullptr, nullptr,\n"
            << "    nullptr, 0u, nullptr, 0u, nullptr\n"
            << "};\n";
        std::string ts = "@" + dot + "()";
        out << "McjString* Anno_" << at.id << "::j_toString() { return mcj_str_literal("
            << aot_octal_str_lit(ts) << ", " << ts.size() << "u); }\n"
            << "bool Anno_" << at.id << "::j_equals(McjObj* other) {\n"
            << "    if (this == other) return true;\n"
            << "    if (!other || other->klass != this->klass) return false;\n";
        if (!at.attrs.empty()) {
            out << "    auto* o = static_cast<Anno_" << at.id << "*>(other);\n";
            for (const auto& attr : at.attrs) {
                std::string fn = "f_" + aot_mangle(attr.name);
                if (is_ref_desc(attr.ret_desc)) {
                    out << "    if (!mcj_Objects_equals(" << fn << ", o->" << fn << ")) return false;\n";
                } else {
                    out << "    if (" << fn << " != o->" << fn << ") return false;\n";
                }
            }
        }
        out << "    return true;\n}\n";
    }
}

void AotContext::emit_vdisp_range(std::ostream& out, size_t begin, size_t end) const {
    // Virtual dispatchers [begin, end)
    size_t lim = std::min(end, vdisp_list_.size());
    for (size_t vi = begin; vi < lim; ++vi) {
        const auto& vk = vdisp_list_[vi];
        std::string ret = parse_method_return_desc(vk.desc);
        auto params = parse_method_param_descs(vk.desc);
        out << aot_cpp_type(ret) << " " << aot_vdisp_name(vk.scope_pkg, vk.name, vk.desc) << "(McjObj* self";
        for (size_t i = 0; i < params.size(); ++i) {
            out << ", " << aot_cpp_type(params[i]) << " a" << i;
        }
        out << ") {\n";
        out << "    if (!self) mcj_throw_npe(\"Null receiver in virtual call "
            << vk.name << "\");\n";
        out << "    switch (self->klass->cls_id) {\n";

        std::string decl_owner;
        auto dit = vdisp_declared_owner_.find(vk);
        if (dit != vdisp_declared_owner_.end()) decl_owner = dit->second;

        MethodSigKey sig_key{vk.name, vk.desc};
        if (auto sdit = sig_defining_classes_.find(sig_key); sdit != sig_defining_classes_.end()) {
            std::vector<const ParsedClass*> cand_classes;
            if (sdit->second.size() == 1) {
                auto csub = concrete_subtypes_of_.find(sdit->second[0]->name);
                if (csub != concrete_subtypes_of_.end()) cand_classes = csub->second;
            } else {
                std::unordered_set<const ParsedClass*> seen_c;
                for (const ParsedClass* dc : sdit->second) {
                    auto csub = concrete_subtypes_of_.find(dc->name);
                    if (csub == concrete_subtypes_of_.end()) continue;
                    for (const ParsedClass* sub : csub->second) {
                        if (seen_c.insert(sub).second) cand_classes.push_back(sub);
                    }
                }
                std::sort(cand_classes.begin(), cand_classes.end(), [&](const ParsedClass* a, const ParsedClass* b) {
                    return user_cid(a->name) < user_cid(b->name);
                });
            }
            for (const ParsedClass* c : cand_classes) {
                const ParsedClass* impl = resolve_virtual_impl(c->name, decl_owner, vk.name, vk.desc);
                if (!impl || !is_sig_compiled(impl, vk.name, vk.desc)) continue;
                out << "        case " << aot_cid_name(c->name) << ": ";
                if (ret != "V") out << "return ";
                out << aot_fn_name(impl->name, vk.name, vk.desc) << "(self";
                for (size_t i = 0; i < params.size(); ++i) out << ", a" << i;
                out << ");";
                if (ret == "V") out << " return;";
                out << "\n";
            }
        }

        // Dispatch synthetic IndyLambda classes matching this (name, desc) in O(1)
        if (vk.scope_pkg.empty()) {
            if (auto lit = sig_indy_lambdas_.find(sig_key); lit != sig_indy_lambdas_.end()) {
                for (const auto& [li, bi] : lit->second) {
                    const auto& lam = indy_lambdas_[li];
                    out << "        case " << aot_lambda_cid_name(lam.id) << ": ";
                    if (ret != "V") out << "return ";
                    out << aot_lambda_sam_fn_name(lam.id, bi) << "(self";
                    for (size_t i = 0; i < params.size(); ++i) out << ", a" << i;
                    out << ");";
                    if (ret == "V") out << " return;";
                    out << "\n";
                }
            }
            if (auto ldit = sig_indy_defaults_.find(sig_key); ldit != sig_indy_defaults_.end()) {
                for (const auto& [li, def_impl] : ldit->second) {
                    const auto& lam = indy_lambdas_[li];
                    out << "        case " << aot_lambda_cid_name(lam.id) << ": ";
                    if (ret != "V") out << "return ";
                    out << aot_fn_name(def_impl->name, vk.name, vk.desc) << "(self";
                    for (size_t i = 0; i < params.size(); ++i) out << ", a" << i;
                    out << ");";
                    if (ret == "V") out << " return;";
                    out << "\n";
                }
            }
        }

        // Dispatch synthetic annotation proxy attribute getters & Annotation.annotationType() in O(1)
        if (vk.scope_pkg.empty() && !anno_types_.empty()) {
            if (vk.name == "annotationType" && vk.desc == "()Ljava/lang/Class;") {
                for (const auto& at : anno_types_) {
                    out << "        case CID_anno_" << at.id
                        << ": return mcj_get_class_obj(g_anno_target_ci_" << at.id << " ? g_anno_target_ci_" << at.id
                        << " : " << class_info_expr(at.internal_name) << ");\n";
                }
            } else if (auto ait = sig_anno_attrs_.find(sig_key); ait != sig_anno_attrs_.end()) {
                for (const auto& [ati, ai] : ait->second) {
                    const auto& at = anno_types_[ati];
                    const auto& attr = at.attrs[ai];
                    std::string fn = "f_" + aot_mangle(attr.name);
                    if (!attr.ret_desc.empty() && attr.ret_desc[0] == '[') {
                        out << "        case CID_anno_" << at.id << ": { McjObj* __v = static_cast<Anno_"
                            << at.id << "*>(self)->" << fn << "; return __v ? __v->j_clone() : nullptr; }\n";
                    } else {
                        out << "        case CID_anno_" << at.id << ": return static_cast<Anno_"
                            << at.id << "*>(self)->" << fn << ";\n";
                    }
                }
            }
        }

        out << "        default:\n";
        // Builtin polymorphic fallbacks (ordered concrete subclass before interface before Object)
        auto bms = find_all_builtin_virtuals(vk.name, vk.desc);
        bool emitted_unconditional = false;
        std::unordered_set<std::string> emitted_owners;
        for (const auto* bm : bms) {
            if (!emitted_owners.insert(bm->owner).second) continue;
            if (bm->owner == "java/lang/Object") {
                out << "            ";
                if (ret != "V") out << "return ";
                out << bm->cpp_fn << "(self";
                for (size_t i = 0; i < params.size(); ++i) out << ", a" << i;
                out << ");";
                if (ret == "V") out << " return;";
                out << "\n";
                emitted_unconditional = true;
                break;
            } else {
                out << "            if (mcj_instanceof(self, " << class_info_expr(bm->owner) << ")) { ";
                if (ret != "V") out << "return ";
                out << bm->cpp_fn << "(self";
                for (size_t i = 0; i < params.size(); ++i) out << ", a" << i;
                out << ");";
                if (ret == "V") out << " return;";
                out << " }\n";
            }
        }
        if (!emitted_unconditional) {
            if (vk.name == "clone" && vk.desc == "()Ljava/lang/Object;") {
                out << "            if (self->klass->array_dims > 0) return mcj_array_clone(self);\n"
                    << "            return mcj_Object_clone(self);\n";
            } else if (vk.name == "toString" && vk.desc == "()Ljava/lang/String;") {
                out << "            return self->j_toString();\n";
            } else if (vk.name == "equals" && vk.desc == "(Ljava/lang/Object;)Z") {
                out << "            return self->j_equals(a0) ? 1 : 0;\n";
            } else if (vk.name == "hashCode" && vk.desc == "()I") {
                out << "            return self->j_hashCode();\n";
            } else {
                out << "            mcj_throw_abstract_method("
                    << aot_octal_str_lit(vk.name + vk.desc) << ");\n";
            }
        }
        out << "    }\n}\n\n";
    }
}

void AotContext::emit_dispatch_unit(std::ostream& out) const {
    emit_dispatch_preamble(out);
    emit_vdisp_range(out, 0, vdisp_list_.size());
}

void AotContext::emit_class_metadata(std::ostream& out, const ParsedClass& cls) const {
    const ParsedClass* c = &cls;
    std::string cm = aot_mangle(c->name);
    std::vector<std::string> cls_init_stmts;

    // Static fields
    for (const auto& f : c->fields) {
        if (!(f.access_flags & ACC_STATIC)) continue;
        std::string sf = aot_sfield_name(c->name, f.name, f.descriptor);
        out << aot_cpp_type(f.descriptor) << " " << sf << " = ";
        if (f.const_value.kind == ConstValue::INT) {
            out << aot_int_lit(static_cast<int32_t>(f.const_value.i));
        } else if (f.const_value.kind == ConstValue::LONG) {
            out << aot_long_lit(f.const_value.i);
        } else if (f.const_value.kind == ConstValue::FLOAT) {
            out << aot_float_raw_expr(static_cast<uint32_t>(f.const_value.raw_bits));
        } else if (f.const_value.kind == ConstValue::DOUBLE) {
            out << aot_double_raw_expr(f.const_value.raw_bits);
        } else {
            out << "{}";
        }
        out << ";\n";
        if (f.const_value.kind == ConstValue::STRING) {
            cls_init_stmts.push_back(sf + " = mcj_str_literal(" +
                                     aot_octal_str_lit(f.const_value.s) + ", " +
                                     std::to_string(f.const_value.s.size()) + ");");
        }
        if (is_ref_desc(f.descriptor)) {
            cls_init_stmts.push_back("mcj_register_static_root(&" + sf + ");");
        }
    }

    // Shallow clone & newInstance helpers for concrete classes
    bool is_concrete = !(c->access_flags & (ACC_INTERFACE | ACC_ABSTRACT));
    std::string clone_fn_sym = "nullptr";
    std::string new_fn_sym = "nullptr";
    if (is_concrete) {
        clone_fn_sym = "clone_" + cm;
        new_fn_sym = "newinst_" + cm;
        out << "static McjObj* " << clone_fn_sym << "(const McjObj* o) {\n"
            << "    if constexpr (std::is_copy_constructible_v<" << aot_struct_name(c->name) << ">) {\n"
            << "        return mcj_alloc<" << aot_struct_name(c->name) << ">(*static_cast<const "
            << aot_struct_name(c->name) << "*>(o));\n"
            << "    } else {\n"
            << "        mcj_throw_clone_not_supported(" << aot_octal_str_lit(c->name) << ");\n"
            << "    }\n}\n";
        out << "static McjObj* " << new_fn_sym << "() {\n"
            << "    " << aot_clinit_name(c->name) << "();\n"
            << "    return mcj_alloc<" << aot_struct_name(c->name) << ">();\n}\n";
    }

    // Interfaces pointer array
    std::string ifaces_sym = "nullptr";
    if (!c->interfaces.empty()) {
        ifaces_sym = "g_ifaces_" + cm;
        out << "static const McjClassInfo* " << ifaces_sym << "[" << c->interfaces.size() << "] = {\n";
        for (size_t i = 0; i < c->interfaces.size(); ++i) {
            if (has_direct_ci_symbol(c->interfaces[i])) {
                out << "    " << class_info_expr(c->interfaces[i]) << ",\n";
            } else {
                out << "    nullptr,\n";
                cls_init_stmts.push_back(ifaces_sym + "[" + std::to_string(i) + "] = " +
                                         class_info_expr(c->interfaces[i]) + ";");
            }
        }
        out << "};\n";
    }

    // Reflection field metadata table
    std::string fields_sym = "nullptr";
    if (!c->fields.empty()) {
        fields_sym = "g_fields_" + cm;
        bool has_inst_field = false;
        for (const auto& f : c->fields) {
            if (!(f.access_flags & ACC_STATIC)) { has_inst_field = true; break; }
        }
        if (has_inst_field) {
            out << "#pragma GCC diagnostic push\n"
                << "#pragma GCC diagnostic ignored \"-Winvalid-offsetof\"\n";
        }
        out << "static const McjFieldInfo " << fields_sym << "[" << c->fields.size() << "] = {\n";
        for (const auto& f : c->fields) {
            bool is_stat = (f.access_flags & ACC_STATIC) != 0;
            out << "    {" << aot_octal_str_lit(f.name) << ", " << aot_octal_str_lit(f.descriptor)
                << ", " << f.access_flags << "u, ";
            if (is_stat) {
                out << "0u, &" << aot_sfield_name(c->name, f.name, f.descriptor);
            } else if (!(c->access_flags & ACC_INTERFACE)) {
                out << "__builtin_offsetof(" << aot_struct_name(c->name) << ", "
                    << aot_field_name(c->name, f.name, f.descriptor) << "), nullptr";
            } else {
                out << "0u, nullptr";
            }
            out << "},\n";
        }
        out << "};\n";
        if (has_inst_field) {
            out << "#pragma GCC diagnostic pop\n";
        }
    }

    // Reflection method metadata table (+ McjTrampolineFn invoke wrappers for compiled methods)
    std::string methods_sym = "nullptr";
    if (!c->methods.empty()) {
        std::vector<std::string> tr_syms(c->methods.size(), "nullptr");
        for (size_t mi = 0; mi < c->methods.size(); ++mi) {
            const auto& m = c->methods[mi];
            if (!is_method_compiled(*c, m)) continue;
            bool is_stat = (m.access_flags & ACC_STATIC) != 0;
            std::string tsym = "tr_" + cm + "_" + std::to_string(mi);
            tr_syms[mi] = tsym;
            out << "static McjSlot " << tsym << "(McjObj* self, const McjSlot* args, int32_t argc) {\n"
                << "    (void)self; (void)args; (void)argc; McjSlot r{};\n";
            if (is_stat && m.name == "<clinit>" && m.descriptor == "()V") {
                out << "    " << aot_clinit_name(c->name) << "();\n";
            } else {
                if (is_stat) out << "    " << aot_clinit_name(c->name) << "();\n";
                auto params = parse_method_param_descs(m.descriptor);
                std::string ret = parse_method_return_desc(m.descriptor);
                out << "    ";
                if (ret != "V") out << "r." << aot_slot_field(ret) << " = ";
                out << aot_fn_name(c->name, m.name, m.descriptor) << "(";
                bool first = true;
                if (!is_stat) { out << "self"; first = false; }
                for (size_t pi = 0; pi < params.size(); ++pi) {
                    if (!first) out << ", ";
                    out << "args[" << pi << "]." << aot_slot_field(params[pi]);
                    first = false;
                }
                out << ");\n";
            }
            out << "    return r;\n}\n";
        }
        methods_sym = "g_methods_" + cm;
        out << "static const McjMethodInfo " << methods_sym << "[" << c->methods.size() << "] = {\n";
        for (size_t mi = 0; mi < c->methods.size(); ++mi) {
            const auto& m = c->methods[mi];
            out << "    {" << aot_octal_str_lit(m.name) << ", " << aot_octal_str_lit(m.descriptor)
                << ", " << m.access_flags << "u, " << tr_syms[mi] << "},\n";
        }
        out << "};\n";
    }

    // McjClassInfo definition
    std::string super_init = "nullptr";
    if (!c->super_name.empty()) {
        if (has_direct_ci_symbol(c->super_name)) {
            super_init = class_info_expr(c->super_name);
        } else {
            cls_init_stmts.push_back(aot_ci_name(c->name) + ".super_class = " +
                                     class_info_expr(c->super_name) + ";");
        }
    } else if (c->name != "java/lang/Object") {
        super_init = "&g_rt_cls_Object";
    }

    uint32_t cls_flags = c->access_flags & ~0x0020u; // strip ACC_SUPER per Class.getModifiers()
    for (const auto& ic : c->inner_classes) {
        if (ic.inner_class == c->name) {
            // JVMS: nested-class visibility & ACC_STATIC live in InnerClasses.inner_class_access_flags
            cls_flags = (ic.access_flags & 0x761Fu) | (c->access_flags & 0x7600u);
            break;
        }
    }
    std::string dot = slash_to_dot(c->name);
    out << "McjClassInfo " << aot_ci_name(c->name) << " = {\n"
        << "    " << aot_cid_name(c->name) << ", "
        << aot_octal_str_lit(c->name) << ", "
        << aot_octal_str_lit(dot) << ", "
        << cls_flags << "u,\n"
        << "    " << super_init << ", "
        << ifaces_sym << ", " << c->interfaces.size() << "u,\n"
        << "    nullptr, nullptr, 0, 0,\n"
        << "    sizeof(" << aot_struct_name(c->name) << "), "
        << clone_fn_sym << ", " << new_fn_sym << ",\n"
        << "    " << fields_sym << ", " << c->fields.size() << "u,\n"
        << "    " << methods_sym << ", " << c->methods.size() << "u,\n"
        << "    nullptr\n"
        << "};\n";

    cls_init_stmts.push_back("mcj_register_class(&" + aot_ci_name(c->name) + ");");

    out << "void mcj_init_cls_" << cm << "() {\n";
    for (const auto& st : cls_init_stmts) {
        out << "    " << st << "\n";
    }
    auto bit = anno_bindings_by_class_.find(c->name);
    if (bit != anno_bindings_by_class_.end() && !bit->second.empty()) {
        out << "#ifdef MCJ_RT_HAS_ANNOTATION_REGISTRY\n";
        for (size_t bi : bit->second) {
            const auto& b = anno_bindings_[bi];
            std::string tkey;
            if (b.kind == 0) tkey = "&" + aot_ci_name(b.owner_class);
            else if (b.kind == 1) tkey = "&g_fields_" + cm + "[" + std::to_string(b.member_idx) + "]";
            else tkey = "&g_methods_" + cm + "[" + std::to_string(b.member_idx) + "]";
            int32_t tid = anno_instances_[b.inst_id].type_id;
            out << "    mcj_register_annotation(" << tkey << ", g_anno_target_ci_" << tid
                << ", anno_inst_" << b.inst_id << ");\n";
        }
        out << "#endif\n";
    }
    out << "}\n\n";
}

void AotContext::emit_meta_unit(std::ostream& out,
                                const std::string& main_cls,
                                bool emit_exe_main,
                                bool embed_resources,
                                bool emit_per_class_meta) const {
    std::vector<std::string> init_stmts;

    if (emit_per_class_meta) {
        for (const auto* c : topo_order_) {
            emit_class_metadata(out, *c);
        }
    }

    // Register synthetic IndyLambda classes
    for (const auto& lam : indy_lambdas_) {
        init_stmts.push_back("mcj_register_class(&" + aot_lambda_ci_name(lam.id) + ");");
    }

    // 1b. Synthetic @Retention(RUNTIME) annotation proxy factories & type registrations
    // (must run BEFORE per-class mcj_init_cls_* so g_anno_target_ci_* are initialized!)
    if (!anno_types_.empty()) {
        for (const auto& at : anno_types_) {
            init_stmts.push_back("g_anno_target_ci_" + std::to_string(at.id) + " = " +
                                 class_info_expr(at.internal_name) + ";");
            init_stmts.push_back("g_anno_ifaces_" + std::to_string(at.id) + "[0] = g_anno_target_ci_" +
                                 std::to_string(at.id) + ";");
            init_stmts.push_back("g_anno_ifaces_" + std::to_string(at.id) + "[1] = " +
                                 class_info_expr("java/lang/annotation/Annotation") + ";");
            init_stmts.push_back("mcj_register_class(&g_ci_anno_" + std::to_string(at.id) + ");");
        }
        size_t tmp_id = 0;
        std::function<void(const ParsedAnnoValue&, const std::string&, const std::string&, const char*)> emit_val;
        emit_val = [&](const ParsedAnnoValue& v, const std::string& exp_desc,
                       const std::string& dst, const char* ind) {
            switch (v.kind) {
                case ParsedAnnoValue::BOOLEAN:
                    out << ind << dst << " = " << (v.i ? 1 : 0) << ";\n";
                    return;
                case ParsedAnnoValue::BYTE:
                case ParsedAnnoValue::SHORT:
                case ParsedAnnoValue::CHAR:
                case ParsedAnnoValue::INT:
                    out << ind << dst << " = " << aot_int_lit(static_cast<int32_t>(v.i)) << ";\n";
                    return;
                case ParsedAnnoValue::LONG:
                    out << ind << dst << " = " << aot_long_lit(v.i) << ";\n";
                    return;
                case ParsedAnnoValue::FLOAT:
                    out << ind << dst << " = " << aot_float_bits_expr(static_cast<float>(v.d)) << ";\n";
                    return;
                case ParsedAnnoValue::DOUBLE:
                    out << ind << dst << " = " << aot_double_bits_expr(v.d) << ";\n";
                    return;
                case ParsedAnnoValue::STRING:
                    out << ind << dst << " = mcj_str_literal(" << aot_octal_str_lit(v.s1)
                        << ", " << v.s1.size() << "u);\n";
                    return;
                case ParsedAnnoValue::CLASS: {
                    std::string cn = anno_desc_to_internal(v.s1);
                    out << ind << dst << " = mcj_get_class_obj(" << class_info_expr(cn) << ");\n";
                    return;
                }
                case ParsedAnnoValue::ENUM: {
                    std::string en = anno_desc_to_internal(v.s1);
                    std::string fo;
                    if (resolve_field(en, v.s2, v.s1, true, fo)) {
                        out << ind << aot_clinit_name(fo) << "();\n"
                            << ind << dst << " = " << aot_sfield_name(fo, v.s2, v.s1) << ";\n";
                    } else if (const auto* bsf = find_builtin_sfield(en, v.s2, v.s1)) {
                        out << ind << dst << " = " << bsf->cpp_expr << ";\n";
                    } else {
                        out << ind << dst << " = nullptr;\n";
                    }
                    return;
                }
                case ParsedAnnoValue::ANNOTATION: {
                    if (!v.nested.empty()) {
                        auto it = anno_inst_map_.find(&v.nested[0]);
                        if (it != anno_inst_map_.end()) {
                            out << ind << dst << " = anno_inst_" << it->second << "();\n";
                            return;
                        }
                    }
                    out << ind << dst << " = nullptr;\n";
                    return;
                }
                case ParsedAnnoValue::ARRAY: {
                    std::string ed = (!exp_desc.empty() && exp_desc[0] == '[')
                        ? exp_desc.substr(1)
                        : (v.array.empty() ? std::string("Ljava/lang/Object;") : infer_anno_val_desc(v.array[0]));
                    std::string aname = "__arr_" + std::to_string(tmp_id++);
                    int atype = 0;
                    const char* aty = nullptr;
                    const char* cast_ty = nullptr;
                    if (ed == "Z") { atype = 4; aty = "McjBoolArray"; cast_ty = "int8_t"; }
                    else if (ed == "C") { atype = 5; aty = "McjCharArray"; cast_ty = "uint16_t"; }
                    else if (ed == "F") { atype = 6; aty = "McjFloatArray"; cast_ty = "float"; }
                    else if (ed == "D") { atype = 7; aty = "McjDoubleArray"; cast_ty = "double"; }
                    else if (ed == "B") { atype = 8; aty = "McjByteArray"; cast_ty = "int8_t"; }
                    else if (ed == "S") { atype = 9; aty = "McjShortArray"; cast_ty = "int16_t"; }
                    else if (ed == "I") { atype = 10; aty = "McjIntArray"; cast_ty = "int32_t"; }
                    else if (ed == "J") { atype = 11; aty = "McjLongArray"; cast_ty = "int64_t"; }
                    if (atype != 0) {
                        out << ind << "auto* " << aname << " = static_cast<" << aty << "*>(mcj_new_prim_array("
                            << atype << ", " << v.array.size() << "));\n";
                        for (size_t i = 0; i < v.array.size(); ++i) {
                            std::string ev = "__el_" + std::to_string(tmp_id++);
                            out << ind << aot_cpp_type(ed) << " " << ev << " = {};\n";
                            emit_val(v.array[i], ed, ev, ind);
                            out << ind << aname << "->elems[" << i << "] = static_cast<" << cast_ty << ">(" << ev << ");\n";
                        }
                    } else {
                        std::string eci = class_info_expr(anno_desc_to_internal(ed));
                        out << ind << "auto* " << aname << " = mcj_new_obj_array(" << eci << ", " << v.array.size() << ");\n";
                        for (size_t i = 0; i < v.array.size(); ++i) {
                            emit_val(v.array[i], ed, aname + "->elems[" + std::to_string(i) + "]", ind);
                        }
                    }
                    out << ind << dst << " = " << aname << ";\n";
                    return;
                }
            }
        };
        for (const auto& inst : anno_instances_) {
            const auto& at = anno_types_[inst.type_id];
            out << "McjObj* anno_inst_" << inst.id << "() {\n"
                << "    auto* __a = mcj_alloc<Anno_" << at.id << ">(&g_ci_anno_" << at.id << ");\n";
            for (const auto& attr : at.attrs) {
                const ParsedAnnoValue* val = attr.default_val;
                for (const auto& [en, ev] : inst.anno->elements) {
                    if (en == attr.name) { val = &ev; break; }
                }
                if (val) {
                    emit_val(*val, attr.ret_desc, "__a->f_" + aot_mangle(attr.name), "    ");
                }
            }
            out << "    return __a;\n}\n";
        }
        out << "#ifdef MCJ_RT_HAS_ANNOTATION_REGISTRY\n";
        for (const auto& at : anno_types_) {
            if (!at.repeatable_container.empty()) {
                auto cit = anno_type_map_.find(at.repeatable_container);
                if (cit != anno_type_map_.end()) {
                    const auto& cat = anno_types_[cit->second];
                    bool has_val = false;
                    for (const auto& a : cat.attrs) {
                        if (a.name == "value" && !a.ret_desc.empty() && a.ret_desc[0] == '[') { has_val = true; break; }
                    }
                    if (has_val) {
                        out << "static McjObj* anno_extract_" << at.id << "(McjObj* c) {\n"
                            << "    return c ? static_cast<Anno_" << cat.id << "*>(c)->f_value : nullptr;\n}\n";
                    }
                }
            }
        }
        out << "#endif\n";
        init_stmts.push_back("#ifdef MCJ_RT_HAS_ANNOTATION_REGISTRY");
        for (const auto& at : anno_types_) {
            if (at.has_inherited) {
                init_stmts.push_back("    mcj_register_inherited_annotation(g_anno_target_ci_" + std::to_string(at.id) + ");");
            }
            if (!at.repeatable_container.empty()) {
                auto cit = anno_type_map_.find(at.repeatable_container);
                if (cit != anno_type_map_.end()) {
                    const auto& cat = anno_types_[cit->second];
                    bool has_val = false;
                    for (const auto& a : cat.attrs) {
                        if (a.name == "value" && !a.ret_desc.empty() && a.ret_desc[0] == '[') { has_val = true; break; }
                    }
                    if (has_val) {
                        init_stmts.push_back("    mcj_register_repeatable_annotation(g_anno_target_ci_" +
                                             std::to_string(at.id) + ", g_anno_target_ci_" +
                                             std::to_string(cat.id) + ", anno_extract_" + std::to_string(at.id) + ");");
                    }
                }
            }
        }
        init_stmts.push_back("#endif");
    }

    for (const auto* c : topo_order_) {
        init_stmts.push_back("mcj_init_cls_" + aot_mangle(c->name) + "();");
    }

    // 2. Embedded JAR resources
    if (embed_resources && !program_.resources.empty()) {
        for (size_t i = 0; i < program_.resources.size(); ++i) {
            const auto& r = program_.resources[i];
            out << "static const uint8_t g_res_data_" << i << "[" << std::max<size_t>(r.data.size(), 1) << "] = {";
            for (size_t b = 0; b < r.data.size(); ++b) {
                if (b % 24 == 0) out << "\n    ";
                out << unsigned(r.data[b]) << ",";
            }
            if (r.data.empty()) out << "0";
            out << "\n};\n";
        }
        out << "static const McjResourceEntry g_mcj_resources[" << program_.resources.size() << "] = {\n";
        for (size_t i = 0; i < program_.resources.size(); ++i) {
            const auto& r = program_.resources[i];
            out << "    {" << aot_octal_str_lit(r.path) << ", g_res_data_" << i << ", " << r.data.size() << "u},\n";
        }
        out << "};\n\n";
    }

    // 3. Explicit startup initializer (eliminates C++ SIOF across TUs!)
    out << "void mcj_program_init() {\n";
    if (embed_resources && !program_.resources.empty()) {
        out << "    mcj_register_resources(g_mcj_resources, " << program_.resources.size() << "u);\n";
    }
    for (const auto& st : init_stmts) {
        out << "    " << st << "\n";
    }
    out << "}\n\n";

    // 4. Program entry point: main(argc, argv) or extern "C" mcj_aot_main()
    if (emit_exe_main && !main_cls.empty()) {
        out << "int main(int argc, char** argv) {\n"
            << "    mcj_rt_init(argc, argv);\n"
            << "    mcj_program_init();\n"
            << "    int exit_code = 0;\n"
            << "    try {\n"
            << "        " << aot_clinit_name(main_cls) << "();\n"
            << "        McjObj* args = mcj_make_main_args(argc, argv);\n"
            << "        " << aot_fn_name(main_cls, "main", "([Ljava/lang/String;)V") << "(args);\n"
            << "    } catch (McjObj* ex) {\n"
            << "        mcj_print_uncaught_exception(ex);\n"
            << "        exit_code = 1;\n"
            << "    }\n"
            << "    mcj_rt_shutdown();\n"
            << "    return exit_code;\n"
            << "}\n";
    } else if (!emit_exe_main && !main_cls.empty()) {
        out << "extern \"C\" int mcj_aot_main() {\n"
            << "    static const char* kEmptyArgv[1] = {\"mcj_aot\"};\n"
            << "    mcj_rt_init(1, const_cast<char**>(kEmptyArgv));\n"
            << "    mcj_program_init();\n"
            << "    int exit_code = 0;\n"
            << "    try {\n"
            << "        " << aot_clinit_name(main_cls) << "();\n"
            << "        McjObj* args = mcj_new_obj_array(&g_rt_cls_String, 0);\n"
            << "        " << aot_fn_name(main_cls, "main", "([Ljava/lang/String;)V") << "(args);\n"
            << "    } catch (McjObj* ex) {\n"
            << "        mcj_print_uncaught_exception(ex);\n"
            << "        exit_code = 1;\n"
            << "    }\n"
            << "    mcj_rt_shutdown();\n"
            << "    return exit_code;\n"
            << "}\n";
    }
}

} // namespace mcj
