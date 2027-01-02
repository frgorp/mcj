#include "native/aot_dispatch.h"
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

size_t aot_jvm_insn_len(const std::vector<uint8_t>& bc, size_t pc) {
    if (pc >= bc.size()) return 0;
    auto rd_i4 = [&](size_t p) -> int32_t {
        if (p + 4 > bc.size()) return 0;
        return (int32_t(bc[p]) << 24) | (int32_t(bc[p + 1]) << 16) |
               (int32_t(bc[p + 2]) << 8) | int32_t(bc[p + 3]);
    };
    uint8_t op = bc[pc];
    switch (op) {
        case 0x10: case 0x12: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19:
        case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0xA9: case 0xBC:
            return 2;
        case 0x11: case 0x13: case 0x14: case 0x84:
        case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
        case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
        case 0xA5: case 0xA6: case 0xA7: case 0xA8:
        case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: case 0xB8:
        case 0xBB: case 0xBD: case 0xC0: case 0xC1: case 0xC6: case 0xC7:
            return 3;
        case 0xC5: return 4;
        case 0xB9: case 0xBA: case 0xC8: case 0xC9: return 5;
        case 0xAA: {
            size_t p = (pc + 4) & ~size_t(3);
            if (p + 12 > bc.size()) return bc.size() - pc;
            int32_t lo = rd_i4(p + 4), hi = rd_i4(p + 8);
            if (hi < lo) return (p - pc) + 12;
            return (p - pc) + 12 + size_t(int64_t(hi) - int64_t(lo) + 1) * 4;
        }
        case 0xAB: {
            size_t p = (pc + 4) & ~size_t(3);
            if (p + 8 > bc.size()) return bc.size() - pc;
            int32_t np = rd_i4(p + 4);
            if (np < 0) return (p - pc) + 8;
            return (p - pc) + 8 + size_t(np) * 8;
        }
        case 0xC4:
            if (pc + 1 >= bc.size()) return 1;
            return (bc[pc + 1] == 0x84) ? 6 : 4;
        default:
            return 1;
    }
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


std::string aot_ci_name(const std::string& owner) {
    return "g_ci_" + aot_mangle(owner);
}



std::string aot_lambda_ci_name(int32_t id) {
    return "g_ci_McjLambda_" + std::to_string(id);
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







// ============================================================================
// AotContext Implementation
// ============================================================================

AotContext::AotContext(const AotProgram& program, AotOptFlags flags) : opts(flags), program_(program) {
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

    // Number the class forest in preorder without changing metadata or
    // initialization order. In a sealed world, no subclass can be added later.
    std::unordered_map<std::string, std::vector<const ParsedClass*>> children;
    for (const auto* c : topo_order_) children[c->super_name].push_back(c);
    std::function<void(const ParsedClass*)> number = [&](const ParsedClass* c) {
        auto [it, fresh] = class_ranges_.try_emplace(c->name);
        if (!fresh) return;
        auto& range = it->second;
        range.first = next_cid_++;
        if (auto ch = children.find(c->name); ch != children.end())
            for (auto* sub : ch->second) number(sub);
        range.count = next_cid_ - range.first;
    };
    for (const auto* c : topo_order_) {
        if (opts.devirt) number(c);
        else class_ranges_[c->name] = {next_cid_++, 0};
    }

    init_builtins();
}

void AotContext::enable_plugin_builtins() {
    builtin_classes_.at("java/net/URLClassLoader").cpp_struct = "McjUrlClassLoaderObj";
    auto add = [&](const char* cls, const char* name, const char* desc, const char* sym, uint32_t flags) {
        builtin_methods_by_sig_[std::string(name) + "#" + desc].push_back(builtin_methods_.size());
        builtin_methods_.push_back({cls, name, desc, sym, flags});
    };
    add("java/lang/ClassLoader", "defineClass", "(Ljava/lang/String;[BII)Ljava/lang/Class;",
        "rt_ClassLoader_defineClass", MCJ_BM_VIRTUAL);
    add("java/net/URLClassLoader", "addURL", "(Ljava/net/URL;)V", "rt_URLClassLoader_addURL", MCJ_BM_VIRTUAL);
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
    // Available unconditionally (not only in open-world plugin hosts) so closed-world
    // ClassLoader subclasses (e.g. annotation-processor delegating loaders) work.
    add_method("java/lang/ClassLoader", "<init>", "()V", "rt_ClassLoader_init", MCJ_BM_CTOR);
    add_method("java/lang/ClassLoader", "<init>", "(Ljava/lang/ClassLoader;)V", "rt_ClassLoader_init_CL", MCJ_BM_CTOR);
    add_method("java/lang/ClassLoader", "getParent", "()Ljava/lang/ClassLoader;", "rt_ClassLoader_getParent", MCJ_BM_VIRTUAL);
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
    auto it = class_ranges_.find(internal_name);
    return it != class_ranges_.end() ? it->second.first : 0;
}

bool AotContext::is_sealed(const ParsedClass& cls) const {
    // Proxies may implement any interface, including interfaces outside the
    // plugin package allowlist, but cannot extend arbitrary concrete classes.
    if (dynamic_dispatch() && (cls.access_flags & ACC_INTERFACE)) return false;
    if (!open_world || (cls.access_flags & ACC_FINAL)) return true;
    // Plugin classes may be extended by another loader and their local IDs
    // are not runtime IDs. Keep all non-final types open there.
    return !is_plugin() && !open_packages.empty() && !open_types_.contains(cls.name);
}

AotContext::ClassRange AotContext::class_range(const std::string& name) const {
    const auto* c = find_class(name);
    // Runtime classes and arrays have their own IDs; interfaces may also be
    // implemented by generated lambdas and annotation mirrors.
    if (!c || (c->access_flags & ACC_INTERFACE) || find_builtin_class(name)) return {};
    // For open classes use the bitmap, whose out-of-range edge consults the
    // runtime even for instanceof. An interval miss cannot prove non-membership.
    if (!is_sealed(*c)) return {};
    return class_ranges_.at(name);
}

AotContext::CallTargets AotContext::virtual_targets(const std::string& owner,
        const std::string& name, const std::string& desc) const {
    auto it = call_targets_.find({owner, name, desc});
    return it != call_targets_.end() ? it->second : CallTargets{};
}

AotContext::CallTargets AotContext::analyze_virtual_targets(const std::string& owner,
        const std::string& name, const std::string& desc, const std::string& scope) const {
    const auto* declared = find_class(owner);
    if (!declared || find_builtin_class(owner)) return {};
    const bool sealed = is_sealed(*declared);
    if (!sealed) {
        // A final method is safe even on an abstract or extensible receiver.
        // Nestmate/private calls are lowered directly before virtual dispatch.
        if (const auto* impl = resolve_virtual_impl(owner, scope, name, desc)) {
            for (const auto& m : impl->methods) {
                if (m.name == name && m.descriptor == desc && (m.access_flags & ACC_FINAL) &&
                    is_method_compiled(*impl, m)) return {impl};
            }
        }
        if (is_plugin()) return {};
    }
    if (declared->access_flags & ACC_INTERFACE) {
        MethodSigKey key{name, desc};
        if ((declared->access_flags & ACC_ANNOTATION) || sig_indy_lambdas_.count(key) ||
            sig_indy_defaults_.count(key) || sig_anno_attrs_.count(key)) return {};
        // A JDK interface loaded via --jdk-home may be implemented at runtime by a
        // libmcj_rt.a builtin class that does not list MCJ_BUILTIN_IFACE for it
        // (e.g. DataInputStream -> java/io/DataInput). Keep dynamic vdisp whenever
        // any builtin defines the same signature.
        if ((starts_with(owner, "java/") || starts_with(owner, "javax/") ||
             starts_with(owner, "jdk/") || starts_with(owner, "sun/") ||
             starts_with(owner, "org/w3c/") || starts_with(owner, "org/xml/") ||
             starts_with(owner, "com/sun/")) &&
            builtin_methods_by_sig_.count(name + "#" + desc)) {
            return {};
        }
    }
    auto found = concrete_subtypes_of_.find(owner);
    if (found == concrete_subtypes_of_.end() || found->second.empty()) return {};
    // Consider all retained concrete classes, even those reached only through
    // reflection. Missing or uncompiled targets require the normal dispatcher.
    const auto& candidates = found->second;
    // For tiny monomorphic host calls a single exact-ID guard lets us inline
    // getters and use a direct call on hits. Unknown receivers still route to
    // the normal shared dispatcher, including any later plugin overrides.
    if (!sealed) {
        if (candidates.size() != 1) return {};
        const auto* c = candidates.front();
        const auto* impl = resolve_virtual_impl(c->name, scope, name, desc);
        if (!impl) return {};
        for (const auto& m : impl->methods) {
            if (m.name == name && m.descriptor == desc && m.has_code &&
                m.code.bytecode.size() <= 16 && is_method_compiled(*impl, m))
                return {impl, nullptr, 0, 1, user_cid(c->name)};
        }
        return {};
    }
    const ParsedClass *impl0 = nullptr, *impl1 = nullptr;
    size_t cnt0 = 0, cnt1 = 0;
    int32_t min0 = INT32_MAX, max0 = INT32_MIN, min1 = INT32_MAX, max1 = INT32_MIN;
    for (const auto* c : candidates) {
        auto* impl = resolve_virtual_impl(c->name, scope, name, desc);
        if (!is_sig_compiled(impl, name, desc)) return {};
        int32_t cid = user_cid(c->name);
        if (cid <= 0) return {};
        if (!impl0 || impl == impl0) {
            impl0 = impl; ++cnt0; min0 = std::min(min0, cid); max0 = std::max(max0, cid);
        } else if (!impl1 || impl == impl1) {
            impl1 = impl; ++cnt1; min1 = std::min(min1, cid); max1 = std::max(max1, cid);
        } else {
            return {};
        }
    }
    if (!impl0) return {};
    if (!impl1) return {impl0};
    // Emit a single CID-range guard only when no candidate of the other impl falls inside [lo, hi].
    const bool disjoint = (max0 < min1 || max1 < min0);
    auto is_clean_range = [&](const ParsedClass* target_impl, int32_t lo, int32_t hi, size_t cnt) {
        if (disjoint || cnt == 1) return true;
        for (const auto* c : candidates) {
            int32_t cid = user_cid(c->name);
            if (cid >= lo && cid <= hi && resolve_virtual_impl(c->name, scope, name, desc) != target_impl) return false;
        }
        return true;
    };
    bool ok1 = is_clean_range(impl1, min1, max1, cnt1);
    bool ok0 = is_clean_range(impl0, min0, max0, cnt0);
    if (ok1 && (!ok0 || cnt1 <= cnt0)) return {impl0, impl1, min1, max1 - min1 + 1, 0};
    if (ok0) return {impl1, impl0, min0, max0 - min0 + 1, 0};
    return {};
}

// User native methods have a generated body despite having no Code attribute.
// Only an exact builtin can replace it, not e.g. an inherited Object.hashCode.
static bool has_aot_body(const AotContext& ctx, const ParsedClass& c, const ParsedMethod& m) {
    if (m.has_code) return true;
    if (!(m.access_flags & ACC_NATIVE)) return false;
    const auto* bm = ctx.find_builtin_method(c.name, m.name, m.descriptor, m.access_flags & ACC_STATIC, false);
    return !bm || bm->owner != c.name;
}

bool AotContext::is_method_compiled(const ParsedClass& c, const ParsedMethod& m) const {
    if (!has_aot_body(*this, c, m)) return false;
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
    bool is_poly_sig =
        (owner == "java/lang/invoke/VarHandle") ||
        (owner == "java/lang/invoke/MethodHandle" && (name == "invoke" || name == "invokeExact"));
    if (it == builtin_methods_by_sig_.end() && is_poly_sig && !is_static && !is_ctor) {
        // @PolymorphicSignature: erase reference/array types to Ljava/lang/Object;
        // (all reference and array values share the opaque `ptr` LLVM ABI).
        std::string erased;
        erased.reserve(desc.size());
        bool ok = true;
        for (size_t i = 0; i < desc.size(); ) {
            if (desc[i] == 'L') {
                size_t semi = desc.find(';', i);
                if (semi == std::string::npos) { ok = false; break; }
                erased += "Ljava/lang/Object;";
                i = semi + 1;
            } else if (desc[i] == '[') {
                while (i < desc.size() && desc[i] == '[') ++i;
                if (i < desc.size() && desc[i] == 'L') {
                    size_t semi = desc.find(';', i);
                    if (semi == std::string::npos) { ok = false; break; }
                    i = semi + 1;
                } else if (i < desc.size()) {
                    ++i;
                } else {
                    ok = false;
                    break;
                }
                erased += "Ljava/lang/Object;";
            } else {
                erased += desc[i++];
            }
        }
        if (ok) it = builtin_methods_by_sig_.find(name + "#" + erased);
    }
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
        // Open-world virtual calls include builtin-only signatures. Ensure
        // URLClassLoader.loadClass precedes ClassLoader.loadClass, etc.
        int rank = 2;
        if (dynamic_dispatch()) {
            for (auto* c = find_builtin_class(bm->owner); c && !c->super_internal.empty();
                 c = find_builtin_class(c->super_internal)) ++rank;
        }
        return rank;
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
                if (has_aot_body(*this, *c, m)) return c;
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
                if (has_aot_body(*this, *c, m)) return c;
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
            if (m.name == name && m.descriptor == desc && (m.access_flags & ACC_STATIC) && has_aot_body(*this, *c, m)) {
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
            !(m.access_flags & ACC_STATIC) && has_aot_body(*this, *c, m)) {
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
    call_targets_.clear();
    vdisp_list_.clear();
    vdisp_declared_owner_.clear();
    open_types_.clear();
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
        // A new subclass of an exposed API is also a subtype of each of its
        // internal bases and superinterfaces, even when the API is abstract.
        if (open_world && !(c->access_flags & ACC_FINAL)) {
            for (const auto& pkg : open_packages) {
                if (c->name.starts_with(pkg) && c->name.size() > pkg.size() && c->name[pkg.size()] == '/') {
                    open_types_.insert(cls_vis.begin(), cls_vis.end());
                    open_types_.insert(ifaces.begin(), ifaces.end());
                    break;
                }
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
        if (is_plugin() && imports.contains(c->name)) continue;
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
                        // Nestmate invokevirtual is bound directly before dispatch in the
                        // emitter. Do not retain a redundant open-world dispatcher for it.
                        if (open_world && find_private_method_owner(o, n, dc)) {
                            pc += len;
                            continue;
                        }
                        MethodSigKey sig{n, dc};
                        std::string pp_owner = resolve_declared_pkg_private_owner(o, n, dc);
                        // Analyze once per declared receiver, not once per use in every TU.
                        // A shared dispatcher is still generated if *any* unresolved site,
                        // lambda body or annotation needs it.
                        if (opts.devirt && find_class(o)) {
                            auto [it, fresh] = call_targets_.try_emplace(ScopedVdispKey{o, n, dc});
                            if (fresh) it->second = analyze_virtual_targets(o, n, dc, pp_owner);
                            if (it->second.primary && !it->second.guard_cid) {
                                pc += len;
                                continue;
                            }
                        }
                        if (!pp_owner.empty()) {
                            // Scope by exact package-private declaring class so unrelated classes in the
                            // same package with identical signatures (e.g. apksig v4 SigningInfo/HashingInfo
                            // toByteArray) never collide, while public/interface calls stay unscoped.
                            ScopedVdispKey sk{pp_owner, n, dc};
                            vdisp_keys_.insert(sk);
                            vdisp_declared_owner_[sk] = pp_owner;
                        } else if (dynamic_dispatch() || user_virtual_sigs_.count(sig) || find_class(o) != nullptr) {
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
            if (opts.devirt && !find_private_method_owner(lam.impl_owner, lam.impl_name, lam.impl_desc) &&
                find_class(lam.impl_owner)) {
                auto [it, fresh] = call_targets_.try_emplace(ScopedVdispKey{lam.impl_owner, lam.impl_name, lam.impl_desc});
                if (fresh) it->second = analyze_virtual_targets(lam.impl_owner, lam.impl_name, lam.impl_desc, pp_owner);
                if (it->second.primary && !it->second.guard_cid) continue;
            }
            if (!pp_owner.empty()) {
                ScopedVdispKey sk{pp_owner, lam.impl_name, lam.impl_desc};
                vdisp_keys_.insert(sk);
                vdisp_declared_owner_[sk] = pp_owner;
            } else if (dynamic_dispatch() || user_virtual_sigs_.count(sig) || find_class(lam.impl_owner)) {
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
    if (opts.flat_vtable && !is_plugin()) plan_flat_tables();
    if (opts.subtype_bitmap && !is_plugin()) build_subtype_bitmap();
    analyze_clinit_noop();
    if (opts.ir_meta && !open_world) analyze_assertion_disabled_fields();
    if (opts.nothrow_frame) {
        analyze_nothrow();
        if (opts.lazy_frame && !opts.unwind_frames && !open_world) analyze_lazy_frame();
    }
    if (opts.unwind_frames && !open_world) analyze_unwind_frames();
    if (opts.escape_analysis && !open_world) analyze_escape_params();
}

// Reserve a deterministic upper bound per selector in the sorted dispatch
// order, not in the order parallel LLVM workers happen to finish. The emitter
// can omit receivers (e.g. an abstract override), so its actual span may be
// narrower. Never generate more slots than reserved, even if the sets change.
void AotContext::plan_flat_tables() {
    constexpr size_t kMaxSpan = 32768;
    size_t remaining = (64u << 20) / 8; // 64-bit pointers on all AOT targets
    flat_slot_limits_.assign(vdisp_list_.size(), 0);
    for (size_t i = 0; i < vdisp_list_.size() && remaining; ++i) {
        const auto& vk = vdisp_list_[i];
        MethodSigKey sig{vk.name, vk.desc};
        int32_t lo = class_id_limit(), hi = 0;
        size_t targets = 0;
        auto include = [&](int32_t cid) { lo = std::min(lo, cid); hi = std::max(hi, cid); };
        if (auto defs = sig_defining_classes_.find(sig); defs != sig_defining_classes_.end()) {
            targets += defs->second.size();
            for (auto* def : defs->second) {
                auto subs = concrete_subtypes_of_.find(def->name);
                if (subs != concrete_subtypes_of_.end())
                    for (auto* sub : subs->second) include(user_cid(sub->name));
            }
        }
        auto include_lambdas = [&](const auto& index) {
            if (auto it = index.find(sig); it != index.end()) {
                targets += it->second.size();
                for (const auto& item : it->second) include(indy_lambdas_[item.first].cls_id);
            }
        };
        if (vk.scope_pkg.empty()) {
            include_lambdas(sig_indy_lambdas_);
            include_lambdas(sig_indy_defaults_);
        }
        if (targets < 4 || hi < lo) continue;
        size_t span = size_t(hi - lo) + 1;
        if (span > kMaxSpan || span > remaining || !flat_table_dense(span, targets)) continue;
        flat_slot_limits_[i] = uint32_t(span);
        remaining -= span;
    }
}

// Rows and columns cover retained user classes only. Additional runtime IDs
// (including lambda/annotation implementations) must use the runtime check.
void AotContext::build_subtype_bitmap() {
    const size_t count = topo_order_.size();
    constexpr size_t kMaxBytes = 32u << 20;
    const size_t stride = subtype_stride();
    // Empty means fall back to interval or runtime type checks. The largest
    // fitting square matrix is 16,384 classes (32 MiB vs 512 MiB at 65,536).
    if (!count || stride > kMaxBytes / count) return;
    subtype_bits_.assign(count * stride, 0);
    for (const auto* cls : topo_order_) {
        auto* row = subtype_bits_.data() + (user_cid(cls->name) - first_user_cid) * stride;
        if (int32_t parent = user_cid(cls->super_name)) {
            // Topological order guarantees the superclass row is complete.
            const auto* inherited = subtype_bits_.data() + (parent - first_user_cid) * stride;
            if (row != inherited) std::memcpy(row, inherited, stride);
        }
        auto set = [&](const std::string& name) {
            if (int32_t cid = user_cid(name)) {
                size_t col = cid - first_user_cid;
                row[col / 8] |= uint8_t(1u << (col % 8));
            }
        };
        set(cls->name);
        for (const auto& iface : all_superifaces_.at(cls->name)) set(iface);
    }
}

bool AotContext::is_pure_nothrow_static_builtin(std::string_view owner, std::string_view name,
                                                std::string_view /*desc*/) {
    if (owner == "java/lang/System") return name == "identityHashCode";
    if (owner == "java/lang/Math" || owner == "java/lang/StrictMath") {
        return name == "min" || name == "max" || name == "abs" || name == "signum" ||
               name == "copySign" || name == "floor" || name == "ceil" || name == "rint";
    }
    if (owner == "java/lang/Integer" || owner == "java/lang/Long") {
        return name == "numberOfLeadingZeros" || name == "numberOfTrailingZeros" ||
               name == "bitCount" || name == "highestOneBit" || name == "lowestOneBit" ||
               name == "rotateLeft" || name == "rotateRight" || name == "reverse" ||
               name == "reverseBytes" || name == "signum" || name == "compare" ||
               name == "compareUnsigned" || name == "hashCode";
    }
    if (owner == "java/lang/Float") {
        return name == "floatToIntBits" || name == "floatToRawIntBits" ||
               name == "intBitsToFloat" || name == "isNaN" || name == "isInfinite" ||
               name == "isFinite" || name == "compare" || name == "hashCode";
    }
    if (owner == "java/lang/Double") {
        return name == "doubleToLongBits" || name == "doubleToRawLongBits" ||
               name == "longBitsToDouble" || name == "isNaN" || name == "isInfinite" ||
               name == "isFinite" || name == "compare" || name == "hashCode";
    }
    return false;
}

uint64_t AotContext::builtin_method_noescape_mask(std::string_view owner, std::string_view name,
                                                  std::string_view desc, bool is_static, bool is_ctor) {
    // Strictly non-capturing, non-returning, non-synchronizing, non-pinning builtins.
    // Note: in LLVM IR, returning a parameter counts as capturing it, so methods like
    // StringBuilder.append (returning `this`) or Objects.requireNonNull never mark `this`/arg0.
    if (is_ctor) {
        if (desc == "()V" && (owner == "java/lang/Object" || owner == "java/lang/Number" ||
                              owner == "java/lang/Record")) {
            return 0x1ULL;
        }
        if (owner == "java/lang/StringBuilder") {
            if (desc == "()V" || desc == "(I)V") return 0x1ULL;
            if (desc == "(Ljava/lang/String;)V") return 0x3ULL;
        }
        if (owner == "java/lang/StringBuffer" && desc == "(Ljava/lang/String;)V") {
            return 0x2ULL;
        }
        if (owner == "java/lang/String") {
            if (desc == "([C)V" || desc == "([CII)V" || desc == "([B)V" || desc == "([BII)V" ||
                desc == "(Ljava/lang/String;)V") {
                return 0x3ULL;
            }
        }
        return 0ULL;
    }
    if (is_static) {
        if (owner == "java/lang/String" && (name == "valueOf" || name == "copyValueOf") &&
            (desc == "([C)Ljava/lang/String;" || desc == "([CII)Ljava/lang/String;")) {
            return 0x1ULL;
        }
        if (owner == "java/lang/String" && name == "format") {
            if (desc == "(Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;") return 0x2ULL;
            if (desc == "(Ljava/util/Locale;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;") return 0x4ULL;
        }
        if (owner == "java/util/Objects" && name == "hash" && desc == "([Ljava/lang/Object;)I") {
            return 0x1ULL;
        }
        if ((owner == "java/nio/file/Paths" && name == "get") ||
            (owner == "java/nio/file/Path" && name == "of")) {
            if (desc == "(Ljava/lang/String;[Ljava/lang/String;)Ljava/nio/file/Path;") return 0x3ULL;
        }
        if (owner == "java/nio/file/Files" && name == "exists" &&
            desc == "(Ljava/nio/file/Path;[Ljava/nio/file/LinkOption;)Z") {
            return 0x3ULL;
        }
        if (owner == "java/util/Collections" && name == "addAll" &&
            desc == "(Ljava/util/Collection;[Ljava/lang/Object;)Z") {
            return 0x2ULL; // elems array is only read; elements are added to col
        }
        if (owner == "java/util/Arrays") {
            if ((name == "fill" || name == "sort" || name == "hashCode") &&
                desc.size() >= 3 && desc[1] == '[' &&
                std::string_view("ZBCSIJFD").find(desc[2]) != std::string_view::npos) {
                return 0x1ULL;
            }
            if ((name == "sort" &&
                 (desc == "([Ljava/lang/Object;)V" || desc == "([Ljava/lang/Object;II)V" ||
                  desc == "([Ljava/lang/Object;Ljava/util/Comparator;)V" ||
                  desc == "([Ljava/lang/Object;IILjava/util/Comparator;)V")) ||
                (name == "hashCode" && desc == "([Ljava/lang/Object;)I")) {
                return 0x1ULL;
            }
            if (name == "equals" && desc.size() >= 6 && desc[1] == '[' && desc[3] == '[' &&
                std::string_view("ZBCSIJFD").find(desc[2]) != std::string_view::npos) {
                return 0x3ULL;
            }
        }
        return 0ULL;
    }
    if (owner == "java/lang/Object") {
        if (name == "getClass" && desc == "()Ljava/lang/Class;") return 0x1ULL;
        return 0ULL;
    }
    if (owner == "java/lang/String") {
        if (name == "length" || name == "isEmpty" || name == "isBlank" || name == "charAt" ||
            name == "codePointAt" || name == "codePointBefore" || name == "codePointCount" ||
            name == "offsetByCodePoints" || name == "hashCode" ||
            ((name == "indexOf" || name == "lastIndexOf") && (desc == "(I)I" || desc == "(II)I")) ||
            (name == "equals" && desc == "(Ljava/lang/Object;)Z")) {
            return 0x1ULL;
        }
        if (((name == "indexOf" || name == "lastIndexOf") &&
             (desc == "(Ljava/lang/String;)I" || desc == "(Ljava/lang/String;I)I")) ||
            (name == "startsWith" && (desc == "(Ljava/lang/String;)Z" || desc == "(Ljava/lang/String;I)Z")) ||
            (name == "endsWith" && desc == "(Ljava/lang/String;)Z") ||
            (name == "equalsIgnoreCase" && desc == "(Ljava/lang/String;)Z") ||
            ((name == "compareTo" || name == "compareToIgnoreCase") && desc == "(Ljava/lang/String;)I")) {
            return 0x3ULL;
        }
        if (name == "formatted" && desc == "([Ljava/lang/Object;)Ljava/lang/String;") return 0x2ULL;
        return 0ULL;
    }
    if (owner == "java/lang/Class" && (name == "getMethod" || name == "getDeclaredMethod") &&
        desc == "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;") {
        return 0x6ULL; // name is copied and paramTypes array is only indexed
    }
    if (owner == "java/lang/StringBuilder") {
        if (name == "length" || name == "isEmpty" || name == "capacity" || name == "ensureCapacity" ||
            name == "setLength" || name == "charAt" || name == "setCharAt" ||
            (name == "toString" && desc == "()Ljava/lang/String;")) {
            return 0x1ULL;
        }
    }
    if (owner == "java/lang/StringBuilder" || owner == "java/lang/StringBuffer") {
        if (name == "append" &&
            (starts_with(desc, "(Ljava/lang/String;)") || starts_with(desc, "([C)") ||
             starts_with(desc, "([CII)"))) {
            return 0x2ULL; // arg1 copied; arg0 (this) is returned
        }
        if (name == "insert" &&
            (starts_with(desc, "(ILjava/lang/String;)") || starts_with(desc, "(I[C)") ||
             starts_with(desc, "(I[CII)"))) {
            return 0x4ULL; // arg2 copied; arg0 (this) is returned
        }
        return 0ULL;
    }
    if ((owner == "java/lang/Integer" && name == "intValue" && desc == "()I") ||
        (owner == "java/lang/Long" && name == "longValue" && desc == "()J") ||
        (owner == "java/lang/Float" && name == "floatValue" && desc == "()F") ||
        (owner == "java/lang/Double" && name == "doubleValue" && desc == "()D") ||
        (owner == "java/lang/Boolean" && name == "booleanValue" && desc == "()Z") ||
        (owner == "java/lang/Byte" && name == "byteValue" && desc == "()B") ||
        (owner == "java/lang/Short" && name == "shortValue" && desc == "()S") ||
        (owner == "java/lang/Character" && name == "charValue" && desc == "()C")) {
        return 0x1ULL;
    }
    if (owner == "java/util/Optional" &&
        ((name == "isPresent" && desc == "()Z") || (name == "isEmpty" && desc == "()Z") ||
         (name == "get" && desc == "()Ljava/lang/Object;"))) {
        return 0x1ULL;
    }
    // Callers gate instance builtins on !needs_vdisp, so no user override can run.
    if (owner == "java/util/Map$Entry" &&
        ((name == "getKey" || name == "getValue") && desc == "()Ljava/lang/Object;")) {
        return 0x1ULL;
    }
    // Only mark receiver `self` (0x1) for collection/map read queries: arg1 may be passed
    // to user equals()/hashCode()/Comparator.compare() (and getOrDefault may return arg2).
    if (owner == "java/util/Collection" || owner == "java/util/Set" || owner == "java/util/List" ||
        owner == "java/util/Queue" || owner == "java/util/Deque" ||
        owner == "java/util/SortedSet" || owner == "java/util/NavigableSet" ||
        owner == "java/util/AbstractCollection" || owner == "java/util/AbstractList" ||
        owner == "java/util/AbstractSet" || owner == "java/util/ArrayList" ||
        owner == "java/util/LinkedList" || owner == "java/util/ArrayDeque" ||
        owner == "java/util/HashSet" || owner == "java/util/LinkedHashSet" ||
        owner == "java/util/TreeSet" || owner == "java/util/EnumSet" ||
        owner == "java/util/Vector" || owner == "java/util/Stack" ||
        owner == "java/util/concurrent/CopyOnWriteArrayList" ||
        owner == "java/util/concurrent/CopyOnWriteArraySet") {
        if ((name == "size" && desc == "()I") || (name == "isEmpty" && desc == "()Z") ||
            (name == "contains" && desc == "(Ljava/lang/Object;)Z") ||
            (name == "remove" && (desc == "(Ljava/lang/Object;)Z" || desc == "(I)Ljava/lang/Object;")) ||
            (name == "get" && desc == "(I)Ljava/lang/Object;") ||
            ((name == "indexOf" || name == "lastIndexOf") && desc == "(Ljava/lang/Object;)I")) {
            return 0x1ULL;
        }
        return 0ULL;
    }
    if (owner == "java/util/Map" || owner == "java/util/SortedMap" || owner == "java/util/NavigableMap" ||
        owner == "java/util/AbstractMap" || owner == "java/util/HashMap" ||
        owner == "java/util/LinkedHashMap" || owner == "java/util/IdentityHashMap" ||
        owner == "java/util/TreeMap" || owner == "java/util/WeakHashMap" ||
        owner == "java/util/EnumMap" || owner == "java/util/Hashtable" ||
        owner == "java/util/concurrent/ConcurrentMap" ||
        owner == "java/util/concurrent/ConcurrentHashMap") {
        if ((name == "size" && desc == "()I") || (name == "isEmpty" && desc == "()Z") ||
            ((name == "containsKey" || name == "containsValue") && desc == "(Ljava/lang/Object;)Z") ||
            (name == "get" && desc == "(Ljava/lang/Object;)Ljava/lang/Object;") ||
            (name == "getOrDefault" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;") ||
            (name == "remove" && (desc == "(Ljava/lang/Object;)Ljava/lang/Object;" ||
                                  desc == "(Ljava/lang/Object;Ljava/lang/Object;)Z"))) {
            return 0x1ULL;
        }
        return 0ULL;
    }
    if (owner == "java/util/Iterator" || owner == "java/util/ListIterator") {
        if ((name == "hasNext" && desc == "()Z") ||
            (name == "next" && desc == "()Ljava/lang/Object;") ||
            (name == "remove" && desc == "()V")) {
            return 0x1ULL;
        }
        if (owner == "java/util/ListIterator" &&
            ((name == "hasPrevious" && desc == "()Z") ||
             (name == "previous" && desc == "()Ljava/lang/Object;") ||
             (name == "nextIndex" && desc == "()I") ||
             (name == "previousIndex" && desc == "()I") ||
             (name == "set" && desc == "(Ljava/lang/Object;)V") ||
             (name == "add" && desc == "(Ljava/lang/Object;)V"))) {
            return 0x1ULL;
        }
        return 0ULL;
    }
    return 0ULL;
}

bool AotContext::is_passthrough_arg0_builtin(uint8_t op, std::string_view owner,
                                             std::string_view name, std::string_view desc) {
    if (op == 0xB8 && owner == "java/util/Objects" && name == "requireNonNull" &&
        (desc == "(Ljava/lang/Object;)Ljava/lang/Object;" ||
         desc == "(Ljava/lang/Object;Ljava/lang/String;)Ljava/lang/Object;" ||
         desc == "(Ljava/lang/Object;Ljava/util/function/Supplier;)Ljava/lang/Object;")) {
        return true;
    }
    if (op == 0xB6 && owner == "java/lang/StringBuilder" && (name == "append" || name == "insert") &&
        desc.size() > 26 && desc.substr(desc.size() - 26) == ")Ljava/lang/StringBuilder;") {
        return true;
    }
    return false;
}

bool AotContext::is_std_lambda_iface(std::string_view iface) {
    return iface == "java/lang/Runnable" || iface == "java/util/concurrent/Callable" ||
           iface == "java/util/Comparator" || iface == "java/util/function/Function" ||
           iface == "java/util/function/UnaryOperator" || iface == "java/util/function/BiFunction" ||
           iface == "java/util/function/BinaryOperator" || iface == "java/util/function/Consumer" ||
           iface == "java/util/function/BiConsumer" || iface == "java/util/function/Predicate" ||
           iface == "java/util/function/BiPredicate" || iface == "java/util/function/Supplier" ||
           iface == "java/util/function/BooleanSupplier" || iface == "java/util/function/IntSupplier" ||
           iface == "java/util/function/LongSupplier" || iface == "java/util/function/DoubleSupplier" ||
           iface == "java/util/function/IntConsumer" || iface == "java/util/function/LongConsumer" ||
           iface == "java/util/function/DoubleConsumer" || iface == "java/util/function/IntPredicate" ||
           iface == "java/util/function/LongPredicate" || iface == "java/util/function/DoublePredicate" ||
           iface == "java/util/function/IntFunction" || iface == "java/util/function/LongFunction" ||
           iface == "java/util/function/DoubleFunction" || iface == "java/util/function/ToIntFunction" ||
           iface == "java/util/function/ToLongFunction" || iface == "java/util/function/ToDoubleFunction" ||
           iface == "java/util/function/IntUnaryOperator" || iface == "java/util/function/LongUnaryOperator" ||
           iface == "java/util/function/DoubleUnaryOperator" || iface == "java/util/function/IntBinaryOperator" ||
           iface == "java/util/function/LongBinaryOperator" || iface == "java/util/function/DoubleBinaryOperator" ||
           iface == "java/util/function/ObjIntConsumer" || iface == "java/util/function/ObjLongConsumer" ||
           iface == "java/util/function/ObjDoubleConsumer" || iface == "java/util/function/ToIntBiFunction" ||
           iface == "java/util/function/ToLongBiFunction" || iface == "java/util/function/ToDoubleBiFunction";
}

bool AotContext::is_std_lambda_sam(std::string_view owner, std::string_view name, std::string_view desc) {
    if (!is_std_lambda_iface(owner)) return false;
    return (owner == "java/lang/Runnable" && name == "run" && desc == "()V") ||
           (owner == "java/util/concurrent/Callable" && name == "call" && desc == "()Ljava/lang/Object;") ||
           (owner == "java/util/Comparator" && name == "compare" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)I") ||
           ((owner == "java/util/function/Function" || owner == "java/util/function/UnaryOperator") &&
            name == "apply" && desc == "(Ljava/lang/Object;)Ljava/lang/Object;") ||
           ((owner == "java/util/function/BiFunction" || owner == "java/util/function/BinaryOperator") &&
            name == "apply" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;") ||
           (owner == "java/util/function/Consumer" && name == "accept" && desc == "(Ljava/lang/Object;)V") ||
           (owner == "java/util/function/BiConsumer" && name == "accept" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)V") ||
           (owner == "java/util/function/Predicate" && name == "test" && desc == "(Ljava/lang/Object;)Z") ||
           (owner == "java/util/function/BiPredicate" && name == "test" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)Z") ||
           (owner == "java/util/function/Supplier" && name == "get" && desc == "()Ljava/lang/Object;") ||
           (owner == "java/util/function/BooleanSupplier" && name == "getAsBoolean" && desc == "()Z") ||
           (owner == "java/util/function/IntSupplier" && name == "getAsInt" && desc == "()I") ||
           (owner == "java/util/function/LongSupplier" && name == "getAsLong" && desc == "()J") ||
           (owner == "java/util/function/DoubleSupplier" && name == "getAsDouble" && desc == "()D") ||
           (owner == "java/util/function/IntConsumer" && name == "accept" && desc == "(I)V") ||
           (owner == "java/util/function/LongConsumer" && name == "accept" && desc == "(J)V") ||
           (owner == "java/util/function/DoubleConsumer" && name == "accept" && desc == "(D)V") ||
           (owner == "java/util/function/IntPredicate" && name == "test" && desc == "(I)Z") ||
           (owner == "java/util/function/LongPredicate" && name == "test" && desc == "(J)Z") ||
           (owner == "java/util/function/DoublePredicate" && name == "test" && desc == "(D)Z") ||
           (owner == "java/util/function/IntFunction" && name == "apply" && desc == "(I)Ljava/lang/Object;") ||
           (owner == "java/util/function/LongFunction" && name == "apply" && desc == "(J)Ljava/lang/Object;") ||
           (owner == "java/util/function/DoubleFunction" && name == "apply" && desc == "(D)Ljava/lang/Object;") ||
           (owner == "java/util/function/ToIntFunction" && name == "applyAsInt" && desc == "(Ljava/lang/Object;)I") ||
           (owner == "java/util/function/ToLongFunction" && name == "applyAsLong" && desc == "(Ljava/lang/Object;)J") ||
           (owner == "java/util/function/ToDoubleFunction" && name == "applyAsDouble" && desc == "(Ljava/lang/Object;)D") ||
           (owner == "java/util/function/IntUnaryOperator" && name == "applyAsInt" && desc == "(I)I") ||
           (owner == "java/util/function/LongUnaryOperator" && name == "applyAsLong" && desc == "(J)J") ||
           (owner == "java/util/function/DoubleUnaryOperator" && name == "applyAsDouble" && desc == "(D)D") ||
           (owner == "java/util/function/IntBinaryOperator" && name == "applyAsInt" && desc == "(II)I") ||
           (owner == "java/util/function/LongBinaryOperator" && name == "applyAsLong" && desc == "(JJ)J") ||
           (owner == "java/util/function/DoubleBinaryOperator" && name == "applyAsDouble" && desc == "(DD)D") ||
           (owner == "java/util/function/ObjIntConsumer" && name == "accept" && desc == "(Ljava/lang/Object;I)V") ||
           (owner == "java/util/function/ObjLongConsumer" && name == "accept" && desc == "(Ljava/lang/Object;J)V") ||
           (owner == "java/util/function/ObjDoubleConsumer" && name == "accept" && desc == "(Ljava/lang/Object;D)V") ||
           (owner == "java/util/function/ToIntBiFunction" && name == "applyAsInt" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)I") ||
           (owner == "java/util/function/ToLongBiFunction" && name == "applyAsLong" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)J") ||
           (owner == "java/util/function/ToDoubleBiFunction" && name == "applyAsDouble" && desc == "(Ljava/lang/Object;Ljava/lang/Object;)D");
}

uint64_t AotContext::builtin_method_lambda_safe_mask(std::string_view owner, std::string_view name,
                                                     std::string_view desc, bool is_static) {
    // Strictly synchronous callbacks that invoke only the callback's standard SAM and never store/return it.
    if (is_static) {
        if (owner == "java/util/Objects" && name == "requireNonNull" &&
            desc == "(Ljava/lang/Object;Ljava/util/function/Supplier;)Ljava/lang/Object;") {
            return 0x2ULL;
        }
        if (owner == "java/util/Arrays" && name == "sort") {
            if (desc == "([Ljava/lang/Object;Ljava/util/Comparator;)V") return 0x2ULL;
            if (desc == "([Ljava/lang/Object;IILjava/util/Comparator;)V") return 0x8ULL;
        }
        return 0ULL;
    }
    if (owner == "java/util/Optional") {
        if ((name == "ifPresent" && desc == "(Ljava/util/function/Consumer;)V") ||
            (name == "orElseGet" && desc == "(Ljava/util/function/Supplier;)Ljava/lang/Object;") ||
            (name == "filter" && desc == "(Ljava/util/function/Predicate;)Ljava/util/Optional;") ||
            (name == "map" && desc == "(Ljava/util/function/Function;)Ljava/util/Optional;") ||
            (name == "flatMap" && desc == "(Ljava/util/function/Function;)Ljava/util/Optional;") ||
            (name == "orElseThrow" && desc == "(Ljava/util/function/Supplier;)Ljava/lang/Object;")) {
            return 0x2ULL;
        }
        if (name == "ifPresentOrElse" && desc == "(Ljava/util/function/Consumer;Ljava/lang/Runnable;)V") {
            return 0x6ULL;
        }
        return 0ULL;
    }
    // Callers gate instance builtins on !needs_vdisp.
    if (owner == "java/lang/Iterable" || owner == "java/util/Collection" || owner == "java/util/Set" ||
        owner == "java/util/List" || owner == "java/util/Queue" || owner == "java/util/Deque" ||
        owner == "java/util/AbstractCollection" || owner == "java/util/AbstractList" ||
        owner == "java/util/AbstractSet" || owner == "java/util/ArrayList" ||
        owner == "java/util/LinkedList" || owner == "java/util/ArrayDeque" ||
        owner == "java/util/HashSet" || owner == "java/util/LinkedHashSet" ||
        owner == "java/util/TreeSet" || owner == "java/util/Vector" || owner == "java/util/Stack") {
        if (name == "forEach" && desc == "(Ljava/util/function/Consumer;)V") return 0x2ULL;
        if (name == "removeIf" && desc == "(Ljava/util/function/Predicate;)Z") return 0x2ULL;
        if (name == "sort" && desc == "(Ljava/util/Comparator;)V") return 0x2ULL;
        if (name == "replaceAll" && desc == "(Ljava/util/function/UnaryOperator;)V") return 0x2ULL;
        return 0ULL;
    }
    if (owner == "java/util/Map" || owner == "java/util/SortedMap" || owner == "java/util/NavigableMap" ||
        owner == "java/util/AbstractMap" || owner == "java/util/HashMap" ||
        owner == "java/util/LinkedHashMap" || owner == "java/util/IdentityHashMap" ||
        owner == "java/util/TreeMap" || owner == "java/util/Hashtable" ||
        owner == "java/util/concurrent/ConcurrentMap" ||
        owner == "java/util/concurrent/ConcurrentHashMap") {
        if (name == "forEach" && desc == "(Ljava/util/function/BiConsumer;)V") return 0x2ULL;
        if (name == "computeIfAbsent" &&
            desc == "(Ljava/lang/Object;Ljava/util/function/Function;)Ljava/lang/Object;") {
            return 0x4ULL;
        }
        if ((name == "computeIfPresent" || name == "compute") &&
            desc == "(Ljava/lang/Object;Ljava/util/function/BiFunction;)Ljava/lang/Object;") {
            return 0x4ULL;
        }
        if (name == "merge" &&
            desc == "(Ljava/lang/Object;Ljava/lang/Object;Ljava/util/function/BiFunction;)Ljava/lang/Object;") {
            return 0x8ULL;
        }
        if (name == "replaceAll" && desc == "(Ljava/util/function/BiFunction;)V") return 0x2ULL;
        return 0ULL;
    }
    return 0ULL;
}

bool AotContext::collect_virtual_noescape_targets(const std::string& owner, const std::string& name,
                                                  const std::string& desc,
                                                  std::vector<const ParsedMethod*>& out) const {
    if (open_world || owner.empty() || owner[0] == '[' || owner == "java/lang/Object") return false;
    const ParsedClass* declared = find_class(owner);
    if (!declared || find_builtin_class(owner)) return false;
    auto find_compiled = [&](const ParsedClass* impl) -> const ParsedMethod* {
        if (!impl) return nullptr;
        for (const auto& m : impl->methods) {
            if (m.name == name && m.descriptor == desc && is_method_compiled(*impl, m) &&
                m.has_code && !(m.access_flags & ACC_NATIVE)) {
                return &m;
            }
        }
        return nullptr;
    };
    if (!(declared->access_flags & ACC_INTERFACE)) {
        std::string scope = resolve_declared_pkg_private_owner(owner, name, desc);
        if (scope.empty()) scope = owner;
        const ParsedMethod* fm = find_compiled(resolve_virtual_impl(owner, scope, name, desc));
        if (fm && (fm->access_flags & ACC_FINAL)) {
            out.push_back(fm);
            return true;
        }
    }
    if (!is_sealed(*declared)) return false;
    MethodSigKey key{name, desc};
    if (sig_indy_lambdas_.count(key) || sig_indy_defaults_.count(key) || sig_anno_attrs_.count(key)) {
        if (declared->access_flags & ACC_INTERFACE) return false;
    }
    if (declared->access_flags & ACC_INTERFACE) {
        if (declared->access_flags & ACC_ANNOTATION) return false;
        if ((starts_with(owner, "java/") || starts_with(owner, "javax/") ||
             starts_with(owner, "jdk/") || starts_with(owner, "sun/") ||
             starts_with(owner, "org/w3c/") || starts_with(owner, "org/xml/") ||
             starts_with(owner, "com/sun/")) &&
            builtin_methods_by_sig_.count(name + "#" + desc)) {
            return false;
        }
    }
    auto found = concrete_subtypes_of_.find(owner);
    if (found == concrete_subtypes_of_.end() || found->second.empty()) return false;
    if (found->second.size() > 64u) return false;
    std::string scope = resolve_declared_pkg_private_owner(owner, name, desc);
    if (scope.empty()) scope = owner;
    for (const ParsedClass* sub : found->second) {
        const ParsedMethod* tm = find_compiled(resolve_virtual_impl(sub->name, scope, name, desc));
        if (!tm) return false;
        if (std::find(out.begin(), out.end(), tm) == out.end()) out.push_back(tm);
    }
    return !out.empty();
}

uint64_t AotContext::callee_noescape_mask(const ParsedClass& caller, uint8_t op,
                                          const std::string& owner, const std::string& name,
                                          const std::string& desc,
                                          const std::string* exact_recv_cls,
                                          bool for_std_lambda) const {
    if (open_world || (allow_unsupported_define_class && is_forbidden_api(owner, name, desc))) {
        return 0ULL;
    }
    const bool is_static = (op == 0xB8);
    if (aot_jni_loader(owner, name, desc)) return 0ULL;
    auto param_mask = [&](const ParsedMethod* tm) -> uint64_t {
        if (!tm) return 0ULL;
        return for_std_lambda ? lambda_safe_params(*tm) : noescape_params(*tm);
    };
    auto bi_mask = [&](std::string_view bo, bool st, bool ic) -> uint64_t {
        uint64_t m = builtin_method_noescape_mask(bo, name, desc, st, ic);
        if (for_std_lambda && !ic) m |= builtin_method_lambda_safe_mask(bo, name, desc, st);
        return m;
    };
    auto find_compiled = [&](const ParsedClass* impl) -> const ParsedMethod* {
        if (!impl) return nullptr;
        for (const auto& m : impl->methods) {
            if (m.name == name && m.descriptor == desc && is_method_compiled(*impl, m) &&
                m.has_code && !(m.access_flags & ACC_NATIVE)) {
                return &m;
            }
        }
        return nullptr;
    };
    if (is_static) {
        if (const ParsedClass* impl = resolve_static_impl(owner, name, desc)) {
            return param_mask(find_compiled(impl));
        }
        if (const auto* bm = find_builtin_method(owner, name, desc, true, false)) {
            return bi_mask(bm->owner, true, false);
        }
        return 0ULL;
    }
    if (op == 0xB7) {
        const bool is_ctor = (name == "<init>");
        if (const ParsedClass* impl = resolve_special_impl(caller, owner, name, desc)) {
            return param_mask(find_compiled(impl));
        }
        if (const auto* bm = find_builtin_method(owner, name, desc, false, is_ctor)) {
            return bi_mask(bm->owner, false, is_ctor);
        }
        return 0ULL;
    }
    if (!owner.empty() && owner[0] == '[') {
        if (name == "getClass" && desc == "()Ljava/lang/Class;") return 0x1ULL;
        return 0ULL;
    }
    if (exact_recv_cls && !exact_recv_cls->empty()) {
        if ((*exact_recv_cls)[0] == '[') {
            if (name == "getClass" && desc == "()Ljava/lang/Class;") return 0x1ULL;
            return 0ULL;
        }
        if (*exact_recv_cls == owner) {
            if (const ParsedClass* priv = find_private_method_owner(owner, name, desc)) {
                return param_mask(find_compiled(priv));
            }
        }
        std::string scope = resolve_declared_pkg_private_owner(owner, name, desc);
        if (scope.empty()) scope = owner;
        if (const ParsedClass* impl = resolve_virtual_impl(*exact_recv_cls, scope, name, desc)) {
            return param_mask(find_compiled(impl));
        }
        if (const auto* bm = find_builtin_method("java/lang/Object", name, desc, false, false)) {
            return bi_mask(bm->owner, false, false);
        }
        return 0ULL;
    }
    if (const ParsedClass* priv = find_private_method_owner(owner, name, desc)) {
        return param_mask(find_compiled(priv));
    }
    uint64_t sam_bit = (for_std_lambda && (op == 0xB6 || op == 0xB9) && is_std_lambda_sam(owner, name, desc))
                           ? 0x1ULL : 0ULL;
    std::vector<const ParsedMethod*> targets;
    if (collect_virtual_noescape_targets(owner, name, desc, targets)) {
        uint64_t mask = ~0ULL;
        for (const ParsedMethod* tm : targets) mask &= param_mask(tm);
        return mask | sam_bit;
    }
    std::string scope_pkg;
    if (!needs_vdisp(owner, name, desc, scope_pkg)) {
        if (const auto* bm = find_builtin_method(owner, name, desc, false, false)) {
            return bi_mask(bm->owner, false, false) | sam_bit;
        }
    }
    return sam_bit;
}

void AotContext::analyze_escape_params() {
    noescape_params_.clear();
    lambda_safe_params_.clear();
    noescape_params_by_sym_.clear();
    if (open_world || is_plugin()) return;

    auto rd_u2 = [](const std::vector<uint8_t>& b, size_t p) -> uint16_t {
        return static_cast<uint16_t>((uint16_t(b[p]) << 8) | b[p + 1]);
    };
    auto rd_s2 = [](const std::vector<uint8_t>& b, size_t p) -> int16_t {
        return static_cast<int16_t>((uint16_t(b[p]) << 8) | b[p + 1]);
    };
    auto rd_s4 = [](const std::vector<uint8_t>& b, size_t p) -> int32_t {
        return static_cast<int32_t>((uint32_t(b[p]) << 24) | (uint32_t(b[p + 1]) << 16) |
                                    (uint32_t(b[p + 2]) << 8) | uint32_t(b[p + 3]));
    };
    auto is_wide = [](std::string_view d) { return d == "J" || d == "D"; };
    auto is_ref = [](std::string_view d) { return !d.empty() && (d[0] == 'L' || d[0] == '['); };

    struct DepEdge {
        const ParsedMethod* callee;
        uint8_t callee_param;
        uint64_t caller_mask;
    };
    struct MethodSummary {
        const ParsedClass* cls;
        const ParsedMethod* m;
        std::vector<DepEdge> deps;
        std::vector<DepEdge> lam_deps;
    };
    std::vector<MethodSummary> summaries;

    auto find_compiled = [&](const ParsedClass* impl, const std::string& name,
                             const std::string& desc) -> const ParsedMethod* {
        if (!impl) return nullptr;
        for (const auto& mm : impl->methods) {
            if (mm.name == name && mm.descriptor == desc && is_method_compiled(*impl, mm) &&
                mm.has_code && !(mm.access_flags & ACC_NATIVE)) {
                return &mm;
            }
        }
        return nullptr;
    };

    for (const ParsedClass* cls : topo_order_) {
        for (const auto& m : cls->methods) {
            if (!is_method_compiled(*cls, m) || !m.has_code || m.code.bytecode.empty() ||
                (m.access_flags & (ACC_NATIVE | ACC_ABSTRACT))) {
                continue;
            }
            const bool is_static = (m.access_flags & ACC_STATIC) != 0;
            const auto params = parse_method_param_descs(m.descriptor);
            const size_t total_params = (is_static ? 0u : 1u) + params.size();
            uint64_t ref_param_mask = 0ULL;
            if (!is_static && !(m.access_flags & ACC_SYNCHRONIZED)) ref_param_mask |= 0x1ULL;
            for (size_t i = 0; i < params.size(); ++i) {
                size_t pi = (is_static ? 0u : 1u) + i;
                if (pi < 64u && is_ref(params[i])) ref_param_mask |= (1ULL << pi);
            }
            if (ref_param_mask == 0ULL || total_params == 0u) continue;

            const auto& bc = m.code.bytecode;
            const int nloc = std::max<int>(m.code.max_locals, 1) + 2;
            const int nstack = std::max<int>(m.code.max_stack, 1) + 4;
            if (nloc > 256 || nstack > 256) continue;

            std::vector<uint8_t> is_lbl(bc.size(), 0);
            is_lbl[0] = 1;
            bool malformed = false;
            auto mark_rel = [&](size_t base_pc, int64_t off) {
                int64_t t = static_cast<int64_t>(base_pc) + off;
                if (t >= 0 && static_cast<size_t>(t) < bc.size()) is_lbl[static_cast<size_t>(t)] = 1;
                else malformed = true;
            };
            for (size_t pc = 0; pc < bc.size();) {
                size_t len = aot_jvm_insn_len(bc, pc);
                if (!len || pc + len > bc.size()) { malformed = true; break; }
                uint8_t op = bc[pc];
                if (op == 0xA8 || op == 0xA9 || op == 0xC9 ||
                    (op == 0xC4 && pc + 1 < bc.size() && bc[pc + 1] == 0xA9)) {
                    malformed = true; break;
                }
                if ((op >= 0x99 && op <= 0xA7) || op == 0xC6 || op == 0xC7) {
                    mark_rel(pc, rd_s2(bc, pc + 1));
                    if (op != 0xA7 && pc + len < bc.size()) is_lbl[pc + len] = 1;
                } else if (op == 0xC8) {
                    mark_rel(pc, rd_s4(bc, pc + 1));
                } else if (op == 0xAA) {
                    size_t p = (pc + 4u) & ~size_t(3u);
                    if (p + 12u > bc.size()) { malformed = true; break; }
                    mark_rel(pc, rd_s4(bc, p));
                    int32_t lo = rd_s4(bc, p + 4u), hi = rd_s4(bc, p + 8u);
                    int64_t cnt = int64_t(hi) - int64_t(lo) + 1;
                    if (cnt < 0 || p + 12u + size_t(cnt) * 4u > bc.size()) { malformed = true; break; }
                    for (int64_t k = 0; k < cnt; ++k) mark_rel(pc, rd_s4(bc, p + 12u + size_t(k) * 4u));
                } else if (op == 0xAB) {
                    size_t p = (pc + 4u) & ~size_t(3u);
                    if (p + 8u > bc.size()) { malformed = true; break; }
                    mark_rel(pc, rd_s4(bc, p));
                    int32_t np = rd_s4(bc, p + 4u);
                    if (np < 0 || p + 8u + size_t(np) * 8u > bc.size()) { malformed = true; break; }
                    for (int32_t k = 0; k < np; ++k) mark_rel(pc, rd_s4(bc, p + 8u + size_t(k) * 8u + 4u));
                }
                pc += len;
            }
            for (const auto& ex : m.code.exceptions) {
                if (ex.handler_pc < bc.size()) is_lbl[ex.handler_pc] = 1;
                else malformed = true;
            }
            if (malformed) continue;

            size_t lbl_cnt = 0;
            for (uint8_t b : is_lbl) lbl_cnt += b;
            if (size_t(nloc + nstack) * lbl_cnt > 1000000u) continue;

            struct BState {
                std::vector<uint64_t> loc, stk;
                int sp = -1;
                bool in_q = false;
            };
            std::unordered_map<size_t, BState> states;
            states.reserve(lbl_cnt);
            std::vector<size_t> work;
            size_t qh = 0;
            auto merge_into = [&](size_t t, int sp, const std::vector<uint64_t>& loc,
                                  const std::vector<uint64_t>& stk, bool is_ex) -> bool {
                if (t >= bc.size() || sp < 0 || sp > nstack) return false;
                auto [it, ins] = states.try_emplace(t);
                BState& st = it->second;
                bool chg = ins;
                if (ins) {
                    st.sp = sp;
                    st.loc = loc;
                    st.stk.assign(size_t(sp), 0ULL);
                    if (!is_ex) {
                        for (int i = 0; i < sp; ++i) st.stk[size_t(i)] = stk[size_t(i)];
                    }
                } else {
                    if (st.sp != sp) return false;
                    for (int i = 0; i < nloc; ++i) {
                        uint64_t j = st.loc[size_t(i)] | loc[size_t(i)];
                        if (j != st.loc[size_t(i)]) { st.loc[size_t(i)] = j; chg = true; }
                    }
                    if (!is_ex) {
                        for (int i = 0; i < sp; ++i) {
                            uint64_t j = st.stk[size_t(i)] | stk[size_t(i)];
                            if (j != st.stk[size_t(i)]) { st.stk[size_t(i)] = j; chg = true; }
                        }
                    }
                }
                if (chg && !st.in_q) { st.in_q = true; work.push_back(t); }
                return true;
            };

            std::vector<uint64_t> init_loc(size_t(nloc), 0ULL);
            int li = 0;
            if (!is_static) {
                if (!(m.access_flags & ACC_SYNCHRONIZED) && li < nloc) init_loc[size_t(li)] = 0x1ULL;
                ++li;
            }
            for (size_t i = 0; i < params.size(); ++i) {
                size_t pi = (is_static ? 0u : 1u) + i;
                bool w = is_wide(params[i]);
                if (!w && pi < 64u && is_ref(params[i]) && li < nloc) init_loc[size_t(li)] = (1ULL << pi);
                li += w ? 2 : 1;
            }
            std::vector<uint64_t> empty_stk;
            merge_into(0, 0, init_loc, empty_stk, false);

            std::vector<uint64_t> loc(static_cast<size_t>(nloc), 0ULL), stk(static_cast<size_t>(nstack), 0ULL);
            uint64_t escaped = 0ULL;
            uint64_t lam_escaped = 0ULL;
            std::vector<DepEdge> deps;
            std::vector<DepEdge> lam_deps;
            bool ok = true;
            size_t steps = 0;
            const size_t max_steps = std::max<size_t>(bc.size() * 16u, 8192u);
            const bool has_ex = !m.code.exceptions.empty();

            while (qh < work.size() && ok) {
                size_t pc = work[qh++];
                BState& st = states[pc];
                st.in_q = false;
                int sp = st.sp;
                loc = st.loc;
                for (int i = 0; i < sp; ++i) stk[size_t(i)] = st.stk[size_t(i)];
                bool first = true;
                auto push1 = [&](uint64_t v) -> bool { if (sp >= nstack) return false; stk[size_t(sp++)] = v; return true; };
                auto pop1 = [&](uint64_t& v) -> bool { if (sp <= 0) return false; v = stk[size_t(--sp)]; return true; };
                auto popn = [&](int k) -> bool { if (sp < k) return false; sp -= k; return true; };

                while (pc < bc.size() && ok) {
                    if (!first && is_lbl[pc]) {
                        ok = merge_into(pc, sp, loc, stk, false);
                        break;
                    }
                    first = false;
                    if (++steps > max_steps) { ok = false; break; }
                    uint8_t op = bc[pc];
                    size_t len = aot_jvm_insn_len(bc, pc);
                    if (has_ex && ((op >= 0x2E && op <= 0x35) || (op >= 0x4F && op <= 0x56) ||
                                   op == 0x6C || op == 0x6D || op == 0x70 || op == 0x71 ||
                                   (op >= 0xB2 && op <= 0xC3) || op == 0xC5 || (op >= 0x12 && op <= 0x14))) {
                        for (const auto& ex : m.code.exceptions) {
                            if (pc >= ex.start_pc && pc < ex.end_pc) {
                                if (!merge_into(ex.handler_pc, 1, loc, empty_stk, true)) { ok = false; break; }
                            }
                        }
                        if (!ok) break;
                    }
                    bool ft = true;
                    uint64_t a = 0, b = 0, c = 0, d = 0;
                    switch (op) {
                        case 0x00: case 0x84: break;
                        case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                        case 0x0B: case 0x0C: case 0x0D: case 0x10: case 0x11: case 0x12: case 0x13:
                            ok = push1(0); break;
                        case 0x09: case 0x0A: case 0x0E: case 0x0F: case 0x14:
                            ok = push1(0) && push1(0); break;
                        case 0x15: case 0x17: ok = push1(0); break;
                        case 0x16: case 0x18: ok = push1(0) && push1(0); break;
                        case 0x19: ok = bc[pc + 1] < nloc && push1(loc[bc[pc + 1]]); break;
                        case 0x1A: case 0x1B: case 0x1C: case 0x1D:
                        case 0x22: case 0x23: case 0x24: case 0x25: ok = push1(0); break;
                        case 0x1E: case 0x1F: case 0x20: case 0x21:
                        case 0x26: case 0x27: case 0x28: case 0x29: ok = push1(0) && push1(0); break;
                        case 0x2A: case 0x2B: case 0x2C: case 0x2D:
                            ok = (op - 0x2A) < nloc && push1(loc[op - 0x2A]); break;
                        case 0x2E: case 0x30: case 0x32: case 0x33: case 0x34: case 0x35:
                            ok = popn(2) && push1(0); break;
                        case 0x2F: case 0x31:
                            ok = popn(2) && push1(0) && push1(0); break;
                        case 0x36: case 0x38: ok = popn(1) && bc[pc + 1] < nloc; if (ok) loc[bc[pc + 1]] = 0; break;
                        case 0x37: case 0x39: ok = popn(2) && bc[pc + 1] + 1 < nloc; if (ok) loc[bc[pc + 1]] = loc[bc[pc + 1] + 1] = 0; break;
                        case 0x3A: ok = pop1(a) && bc[pc + 1] < nloc; if (ok) loc[bc[pc + 1]] = a; break;
                        case 0x3B: case 0x3C: case 0x3D: case 0x3E:
                            ok = popn(1) && (op - 0x3B) < nloc; if (ok) loc[op - 0x3B] = 0; break;
                        case 0x3F: case 0x40: case 0x41: case 0x42:
                            ok = popn(2) && (op - 0x3F + 1) < nloc; if (ok) loc[op - 0x3F] = loc[op - 0x3F + 1] = 0; break;
                        case 0x43: case 0x44: case 0x45: case 0x46:
                            ok = popn(1) && (op - 0x43) < nloc; if (ok) loc[op - 0x43] = 0; break;
                        case 0x47: case 0x48: case 0x49: case 0x4A:
                            ok = popn(2) && (op - 0x47 + 1) < nloc; if (ok) loc[op - 0x47] = loc[op - 0x47 + 1] = 0; break;
                        case 0x4B: case 0x4C: case 0x4D: case 0x4E:
                            ok = pop1(a) && (op - 0x4B) < nloc; if (ok) loc[op - 0x4B] = a; break;
                        case 0x4F: case 0x51: case 0x54: case 0x55: case 0x56: ok = popn(3); break;
                        case 0x50: case 0x52: ok = popn(4); break;
                        case 0x53: ok = pop1(a) && popn(2); escaped |= a; lam_escaped |= a; break; // aastore value escapes
                        case 0x57: ok = popn(1); break;
                        case 0x58: ok = popn(2); break;
                        case 0x59: ok = pop1(a) && push1(a) && push1(a); break;
                        case 0x5A: ok = pop1(a) && pop1(b) && push1(a) && push1(b) && push1(a); break;
                        case 0x5B: ok = pop1(a) && pop1(b) && pop1(c) && push1(a) && push1(c) && push1(b) && push1(a); break;
                        case 0x5C: ok = pop1(a) && pop1(b) && push1(b) && push1(a) && push1(b) && push1(a); break;
                        case 0x5D: ok = pop1(a) && pop1(b) && pop1(c) && push1(b) && push1(a) && push1(c) && push1(b) && push1(a); break;
                        case 0x5E: ok = pop1(a) && pop1(b) && pop1(c) && pop1(d) && push1(b) && push1(a) && push1(d) && push1(c) && push1(b) && push1(a); break;
                        case 0x5F: ok = pop1(a) && pop1(b) && push1(a) && push1(b); break;
                        case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
                        case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
                        case 0x7C: case 0x7E: case 0x80: case 0x82:
                            ok = popn(2) && push1(0); break;
                        case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
                        case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83:
                            ok = popn(4) && push1(0) && push1(0); break;
                        case 0x74: case 0x76: ok = popn(1) && push1(0); break;
                        case 0x75: case 0x77: ok = popn(2) && push1(0) && push1(0); break;
                        case 0x79: case 0x7B: case 0x7D: ok = popn(3) && push1(0) && push1(0); break;
                        case 0x85: case 0x87: case 0x8C: case 0x8D: ok = popn(1) && push1(0) && push1(0); break;
                        case 0x88: case 0x89: case 0x8E: case 0x90: ok = popn(2) && push1(0); break;
                        case 0x8A: case 0x8F: ok = popn(2) && push1(0) && push1(0); break;
                        case 0x86: case 0x8B: case 0x91: case 0x92: case 0x93: ok = popn(1) && push1(0); break;
                        case 0x94: case 0x97: case 0x98: ok = popn(4) && push1(0); break;
                        case 0x95: case 0x96: ok = popn(2) && push1(0); break;
                        case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
                        case 0xC6: case 0xC7:
                            ok = popn(1) && merge_into(size_t(int64_t(pc) + rd_s2(bc, pc + 1)), sp, loc, stk, false);
                            break;
                        case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
                            ok = popn(2) && merge_into(size_t(int64_t(pc) + rd_s2(bc, pc + 1)), sp, loc, stk, false);
                            break;
                        case 0xA5: case 0xA6:
                            ok = pop1(a) && pop1(b);
                            escaped |= (a | b);
                            lam_escaped |= (a | b);
                            if (ok) ok = merge_into(size_t(int64_t(pc) + rd_s2(bc, pc + 1)), sp, loc, stk, false);
                            break;
                        case 0xA7:
                            ok = merge_into(size_t(int64_t(pc) + rd_s2(bc, pc + 1)), sp, loc, stk, false);
                            ft = false; break;
                        case 0xC8:
                            ok = merge_into(size_t(int64_t(pc) + rd_s4(bc, pc + 1)), sp, loc, stk, false);
                            ft = false; break;
                        case 0xAA: {
                            ok = popn(1);
                            size_t p = (pc + 4u) & ~size_t(3u);
                            int32_t lo = rd_s4(bc, p + 4u), hi = rd_s4(bc, p + 8u);
                            if (ok) ok = merge_into(size_t(int64_t(pc) + rd_s4(bc, p)), sp, loc, stk, false);
                            for (int64_t k = 0; ok && k <= int64_t(hi) - int64_t(lo); ++k) {
                                ok = merge_into(size_t(int64_t(pc) + rd_s4(bc, p + 12u + size_t(k) * 4u)), sp, loc, stk, false);
                            }
                            ft = false; break;
                        }
                        case 0xAB: {
                            ok = popn(1);
                            size_t p = (pc + 4u) & ~size_t(3u);
                            int32_t np = rd_s4(bc, p + 4u);
                            if (ok) ok = merge_into(size_t(int64_t(pc) + rd_s4(bc, p)), sp, loc, stk, false);
                            for (int32_t k = 0; ok && k < np; ++k) {
                                ok = merge_into(size_t(int64_t(pc) + rd_s4(bc, p + 8u + size_t(k) * 8u + 4u)), sp, loc, stk, false);
                            }
                            ft = false; break;
                        }
                        case 0xAC: case 0xAE: ok = popn(1); ft = false; break;
                        case 0xAD: case 0xAF: ok = popn(2); ft = false; break;
                        case 0xB0: ok = pop1(a); escaped |= a; lam_escaped |= a; ft = false; break;
                        case 0xB1: ft = false; break;
                        case 0xB2: {
                            auto ref = cls->cp_member_ref(rd_u2(bc, pc + 1));
                            ok = is_wide(ref.desc) ? (push1(0) && push1(0)) : push1(0);
                            break;
                        }
                        case 0xB3: {
                            auto ref = cls->cp_member_ref(rd_u2(bc, pc + 1));
                            if (is_wide(ref.desc)) ok = popn(2);
                            else { ok = pop1(a); escaped |= a; lam_escaped |= a; }
                            break;
                        }
                        case 0xB4: {
                            auto ref = cls->cp_member_ref(rd_u2(bc, pc + 1));
                            ok = popn(1) && (is_wide(ref.desc) ? (push1(0) && push1(0)) : push1(0));
                            break;
                        }
                        case 0xB5: {
                            auto ref = cls->cp_member_ref(rd_u2(bc, pc + 1));
                            if (is_wide(ref.desc)) ok = popn(3);
                            else { ok = pop1(a) && popn(1); escaped |= a; lam_escaped |= a; }
                            break;
                        }
                        case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                            auto ref = cls->cp_member_ref(rd_u2(bc, pc + 1));
                            auto mp = parse_method_param_descs(ref.desc);
                            std::string ret = parse_method_return_desc(ref.desc);
                            bool st_call = (op == 0xB8);
                            int slots = st_call ? 0 : 1;
                            for (const auto& pd : mp) slots += is_wide(pd) ? 2 : 1;
                            if (sp < slots) { ok = false; break; }
                            int base = sp - slots;
                            std::vector<uint64_t> arg_masks;
                            arg_masks.reserve((st_call ? 0u : 1u) + mp.size());
                            int cur = base;
                            if (!st_call) arg_masks.push_back(stk[size_t(cur++)]);
                            for (const auto& pd : mp) {
                                arg_masks.push_back(is_wide(pd) ? 0ULL : stk[size_t(cur)]);
                                cur += is_wide(pd) ? 2 : 1;
                            }
                            sp = base;
                            const bool passthrough0 = is_passthrough_arg0_builtin(op, ref.owner, ref.name, ref.desc) &&
                                                      !arg_masks.empty();
                            bool any_tracked = false;
                            for (uint64_t am : arg_masks) if (am) { any_tracked = true; break; }
                            if (any_tracked) {
                                std::vector<const ParsedMethod*> targets;
                                uint64_t builtin_mask = 0ULL;
                                uint64_t builtin_lam_mask = 0ULL;
                                bool has_user_targets = false;
                                const bool sam_recv = (op == 0xB6 || op == 0xB9) &&
                                                      is_std_lambda_sam(ref.owner, ref.name, ref.desc);
                                if (!aot_jni_loader(ref.owner, ref.name, ref.desc) &&
                                    !(allow_unsupported_define_class && is_forbidden_api(ref.owner, ref.name, ref.desc))) {
                                    if (st_call) {
                                        if (const ParsedClass* impl = resolve_static_impl(ref.owner, ref.name, ref.desc)) {
                                            if (const ParsedMethod* tm = find_compiled(impl, ref.name, ref.desc)) {
                                                targets.push_back(tm); has_user_targets = true;
                                            }
                                        } else if (const auto* bm = find_builtin_method(ref.owner, ref.name, ref.desc, true, false)) {
                                            builtin_mask = builtin_method_noescape_mask(bm->owner, ref.name, ref.desc, true, false);
                                            builtin_lam_mask = builtin_method_lambda_safe_mask(bm->owner, ref.name, ref.desc, true);
                                        }
                                    } else if (op == 0xB7) {
                                        bool ic = (ref.name == "<init>");
                                        if (const ParsedClass* impl = resolve_special_impl(*cls, ref.owner, ref.name, ref.desc)) {
                                            if (const ParsedMethod* tm = find_compiled(impl, ref.name, ref.desc)) {
                                                targets.push_back(tm); has_user_targets = true;
                                            }
                                        } else if (const auto* bm = find_builtin_method(ref.owner, ref.name, ref.desc, false, ic)) {
                                            builtin_mask = builtin_method_noescape_mask(bm->owner, ref.name, ref.desc, false, ic);
                                            if (!ic) builtin_lam_mask = builtin_method_lambda_safe_mask(bm->owner, ref.name, ref.desc, false);
                                        }
                                    } else if (!ref.owner.empty() && ref.owner[0] == '[') {
                                        if (ref.name == "getClass" && ref.desc == "()Ljava/lang/Class;") builtin_mask = 0x1ULL;
                                    } else if (const ParsedClass* priv = find_private_method_owner(ref.owner, ref.name, ref.desc)) {
                                        if (const ParsedMethod* tm = find_compiled(priv, ref.name, ref.desc)) {
                                            targets.push_back(tm); has_user_targets = true;
                                        }
                                    } else if (collect_virtual_noescape_targets(ref.owner, ref.name, ref.desc, targets)) {
                                        has_user_targets = true;
                                    } else {
                                        std::string spkg;
                                        if (!needs_vdisp(ref.owner, ref.name, ref.desc, spkg)) {
                                            if (const auto* bm = find_builtin_method(ref.owner, ref.name, ref.desc, false, false)) {
                                                builtin_mask = builtin_method_noescape_mask(bm->owner, ref.name, ref.desc, false, false);
                                                builtin_lam_mask = builtin_method_lambda_safe_mask(bm->owner, ref.name, ref.desc, false);
                                            }
                                        }
                                    }
                                }
                                for (size_t k = 0; k < arg_masks.size(); ++k) {
                                    uint64_t am = arg_masks[k];
                                    if (!am) continue;
                                    if (passthrough0 && k == 0) continue;
                                    if (k >= 64u) { escaped |= am; lam_escaped |= am; continue; }
                                    const uint64_t kb = 1ULL << k;
                                    if (has_user_targets) {
                                        for (const ParsedMethod* tm : targets) {
                                            deps.push_back({tm, static_cast<uint8_t>(k), am});
                                            if (!(sam_recv && k == 0)) {
                                                lam_deps.push_back({tm, static_cast<uint8_t>(k), am});
                                            }
                                        }
                                    } else {
                                        if (!(builtin_mask & kb)) escaped |= am;
                                        if (!((builtin_mask | builtin_lam_mask) & kb) && !(sam_recv && k == 0)) {
                                            lam_escaped |= am;
                                        }
                                    }
                                }
                            }
                            if (ret != "V") {
                                if (is_wide(ret)) ok = push1(0) && push1(0);
                                else ok = push1(passthrough0 ? arg_masks[0] : 0ULL);
                            }
                            break;
                        }
                        case 0xBA: {
                            uint16_t idx = rd_u2(bc, pc + 1);
                            std::string idesc;
                            if (idx < cls->cp.size() && cls->cp[idx].tag == 18) {
                                uint16_t nt = cls->cp[idx].idx2;
                                if (nt < cls->cp.size() && cls->cp[nt].tag == 12) idesc = cls->cp_utf8(cls->cp[nt].idx2);
                            }
                            auto mp = parse_method_param_descs(idesc);
                            std::string ret = parse_method_return_desc(idesc);
                            int slots = 0;
                            for (const auto& pd : mp) slots += is_wide(pd) ? 2 : 1;
                            if (sp < slots) { ok = false; break; }
                            for (int k = 0; k < slots; ++k) {
                                uint64_t v = stk[size_t(sp - slots + k)];
                                escaped |= v;
                                lam_escaped |= v;
                            }
                            sp -= slots;
                            if (ret != "V") ok = is_wide(ret) ? (push1(0) && push1(0)) : push1(0);
                            break;
                        }
                        case 0xBB: ok = push1(0); break;
                        case 0xBC: case 0xBD: case 0xBE: case 0xC1: ok = popn(1) && push1(0); break;
                        case 0xBF: ok = pop1(a); escaped |= a; lam_escaped |= a; ft = false; break;
                        case 0xC0: break; // checkcast preserves alias mask on TOS
                        case 0xC2: case 0xC3: ok = pop1(a); escaped |= a; lam_escaped |= a; break;
                        case 0xC4: {
                            uint8_t sub = bc[pc + 1];
                            uint16_t idx = rd_u2(bc, pc + 2);
                            if (sub == 0x15 || sub == 0x17) ok = push1(0);
                            else if (sub == 0x16 || sub == 0x18) ok = push1(0) && push1(0);
                            else if (sub == 0x19) ok = idx < nloc && push1(loc[idx]);
                            else if (sub == 0x36 || sub == 0x38) { ok = popn(1) && idx < nloc; if (ok) loc[idx] = 0; }
                            else if (sub == 0x37 || sub == 0x39) { ok = popn(2) && idx + 1 < nloc; if (ok) loc[idx] = loc[idx + 1] = 0; }
                            else if (sub == 0x3A) { ok = pop1(a) && idx < nloc; if (ok) loc[idx] = a; }
                            else if (sub == 0x84) {}
                            else ok = false;
                            break;
                        }
                        case 0xC5: ok = popn(bc[pc + 3]) && push1(0); break;
                        default: ok = false; break;
                    }
                    if (!ft) break;
                    pc += len;
                }
            }
            if (!ok) continue;
            uint64_t init_ne = ref_param_mask & ~escaped;
            uint64_t init_lam = ref_param_mask & ~lam_escaped;
            if (init_ne == 0ULL && init_lam == 0ULL) continue;
            if (init_ne) noescape_params_[&m] = init_ne;
            if (init_lam) lambda_safe_params_[&m] = init_lam;
            // Drop edges that cannot clear any remaining bit.
            std::vector<DepEdge> kept;
            kept.reserve(deps.size());
            for (const auto& e : deps) {
                uint64_t cm = e.caller_mask & init_ne;
                if (!cm) continue;
                kept.push_back({e.callee, e.callee_param, cm});
            }
            std::vector<DepEdge> kept_lam;
            kept_lam.reserve(lam_deps.size());
            for (const auto& e : lam_deps) {
                uint64_t cm = e.caller_mask & init_lam;
                if (!cm) continue;
                kept_lam.push_back({e.callee, e.callee_param, cm});
            }
            summaries.push_back({cls, &m, std::move(kept), std::move(kept_lam)});
        }
    }

    // Monotone greatest fixed point: shrink noescape_params_ and lambda_safe_params_ whenever a callee param escapes.
    bool changed = true;
    int iter = 0;
    constexpr int kMaxIters = 128;
    while (changed && iter++ < kMaxIters) {
        changed = false;
        for (const auto& s : summaries) {
            if (auto it = noescape_params_.find(s.m); it != noescape_params_.end() && it->second != 0ULL) {
                uint64_t cur = it->second;
                for (const auto& e : s.deps) {
                    if ((cur & e.caller_mask) == 0ULL) continue;
                    uint64_t cne = noescape_params(*e.callee);
                    if (!(cne & (1ULL << e.callee_param))) {
                        cur &= ~e.caller_mask;
                        if (cur == 0ULL) break;
                    }
                }
                if (cur != it->second) {
                    it->second = cur;
                    changed = true;
                }
            }
            if (auto it = lambda_safe_params_.find(s.m); it != lambda_safe_params_.end() && it->second != 0ULL) {
                uint64_t cur = it->second;
                for (const auto& e : s.lam_deps) {
                    if ((cur & e.caller_mask) == 0ULL) continue;
                    uint64_t cne = lambda_safe_params(*e.callee);
                    if (!(cne & (1ULL << e.callee_param))) {
                        cur &= ~e.caller_mask;
                        if (cur == 0ULL) break;
                    }
                }
                if (cur != it->second) {
                    it->second = cur;
                    changed = true;
                }
            }
        }
    }
    if (changed) {
        noescape_params_.clear();
        lambda_safe_params_.clear();
        return;
    }
    for (const auto& s : summaries) {
        auto it = noescape_params_.find(s.m);
        if (it != noescape_params_.end() && it->second != 0ULL) {
            noescape_params_by_sym_[aot_fn_name(s.cls->name, s.m->name, s.m->descriptor)] = it->second;
        }
    }
}

void AotContext::analyze_clinit_noop() {
    clinit_noop_.clear();
    has_own_clinit_.clear();
    if (is_plugin() || open_world) return;
    for (const auto* c : topo_order_) {
        for (const auto& m : c->methods) {
            if (m.name == "<clinit>" && m.descriptor == "()V" && is_method_compiled(*c, m)) {
                has_own_clinit_.insert(c->name);
                break;
            }
        }
    }
    std::unordered_map<std::string, bool> memo;
    std::unordered_set<std::string> visiting;
    std::function<bool(const std::string&)> is_noop = [&](const std::string& name) -> bool {
        if (auto it = memo.find(name); it != memo.end()) return it->second;
        const ParsedClass* c = find_class(name);
        if (!c) return true;
        if (!visiting.insert(name).second) return false;
        bool ok = true;
        for (const auto& m : c->methods) {
            if (m.name == "<clinit>" && m.descriptor == "()V" && is_method_compiled(*c, m)) {
                ok = false;
                break;
            }
        }
        if (ok && !(c->access_flags & ACC_INTERFACE)) {
            if (!c->super_name.empty() && find_class(c->super_name) && !is_noop(c->super_name)) {
                ok = false;
            }
            if (ok) {
                for (const auto& def_if : default_method_superinterfaces(*c)) {
                    if (!is_noop(def_if)) { ok = false; break; }
                }
            }
        }
        visiting.erase(name);
        memo[name] = ok;
        return ok;
    };
    for (const auto* c : topo_order_) {
        if (is_noop(c->name)) clinit_noop_.insert(c->name);
    }
}

bool AotContext::clinit_covered_by(const ParsedClass& caller, const std::string& target_name) const {
    if (clinit_is_noop(target_name)) return true;
    if (open_world || is_plugin() || (caller.access_flags & ACC_INTERFACE)) return false;
    if (target_name == caller.name || is_subclass_of(caller.name, target_name)) return true;
    // Also skip if target (e.g. a concrete subclass instantiated by a superclass
    // factory) has no own <clinit> or non-noop default-method superinterfaces
    // before reaching caller or an ancestor of caller.
    std::string cur = target_name;
    for (int depth = 0; depth < 64 && !cur.empty(); ++depth) {
        if (clinit_is_noop(cur) || cur == caller.name || is_subclass_of(caller.name, cur)) return true;
        const ParsedClass* tc = find_class(cur);
        if (!tc || (tc->access_flags & ACC_INTERFACE)) return false;
        if (has_own_clinit_.contains(cur)) return false;
        for (const auto& def_if : default_method_superinterfaces(*tc)) {
            if (!clinit_is_noop(def_if)) return false;
        }
        cur = tc->super_name;
    }
    return false;
}

void AotContext::analyze_assertion_disabled_fields() {
    assertion_disabled_fields_.clear();
    if (open_world || is_plugin()) return;
    auto is_static_final_bool = [](const ParsedClass& c, const std::string& name) -> bool {
        for (const auto& f : c.fields) {
            if (f.name == name && f.descriptor == "Z" &&
                (f.access_flags & (ACC_STATIC | ACC_FINAL)) == (ACC_STATIC | ACC_FINAL)) {
                return true;
            }
        }
        return false;
    };
    for (const auto* c : topo_order_) {
        if (!has_own_clinit_.contains(c->name)) continue;
        for (const auto& m : c->methods) {
            if (m.name != "<clinit>" || m.descriptor != "()V" || !m.has_code) continue;
            const auto& bc = m.code.bytecode;
            for (size_t pc = 0; pc + 3 < bc.size();) {
                size_t len = aot_jvm_insn_len(bc, pc);
                if (!len || pc + len > bc.size()) break;
                if (bc[pc] == 0xB6 && len == 3) {
                    auto ref = c->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    if (ref.owner == "java/lang/Class" &&
                        ref.name == "desiredAssertionStatus" && ref.desc == "()Z") {
                        size_t p = pc + 3;
                        size_t put_pc = SIZE_MAX;
                        // R8/D8: iconst_1; ixor; putstatic
                        if (p + 5 <= bc.size() && bc[p] == 0x04 && bc[p + 1] == 0x82 && bc[p + 2] == 0xB3) {
                            put_pc = p + 2;
                        }
                        // javac: ifne +7; iconst_1; goto +4; iconst_0; putstatic
                        else if (p + 11 <= bc.size() && bc[p] == 0x9A && bc[p + 1] == 0 && bc[p + 2] == 7 &&
                                 bc[p + 3] == 0x04 && bc[p + 4] == 0xA7 && bc[p + 5] == 0 && bc[p + 6] == 4 &&
                                 bc[p + 7] == 0x03 && bc[p + 8] == 0xB3) {
                            put_pc = p + 8;
                        }
                        if (put_pc != SIZE_MAX) {
                            auto fref = c->cp_member_ref((uint16_t(bc[put_pc + 1]) << 8) | bc[put_pc + 2]);
                            if (fref.owner == c->name && fref.desc == "Z" &&
                                is_static_final_bool(*c, fref.name)) {
                                assertion_disabled_fields_.insert(c->name + "#" + fref.name);
                            }
                        }
                    }
                }
                pc += len;
            }
            break;
        }
    }
}

bool AotContext::is_assertion_disabled_field(const std::string& owner, const std::string& name) const {
    if (assertion_disabled_fields_.empty()) return false;
    return assertion_disabled_fields_.contains(owner + "#" + name);
}

bool AotContext::is_guarded_vdisp(const std::string& scope_pkg, const std::string& name,
                                  const std::string& desc) const {
    if (guarded_vdisp_.empty()) return false;
    ScopedVdispKey key{scope_pkg, name, desc};
    auto it = std::lower_bound(vdisp_list_.begin(), vdisp_list_.end(), key);
    if (it == vdisp_list_.end() ||
        it->scope_pkg != scope_pkg || it->name != name || it->desc != desc) {
        return false;
    }
    return is_guarded_vdisp(static_cast<size_t>(it - vdisp_list_.begin()));
}

bool AotContext::is_split_vdisp_target(const ParsedClass& cls, std::string_view name,
                                       std::string_view desc) const {
    if (split_vdisp_targets_.empty()) return false;
    for (const auto& cm : cls.methods) {
        if (cm.name == name && cm.descriptor == desc) {
            return split_vdisp_targets_.contains(&cm);
        }
    }
    return false;
}

const char* AotContext::callback_interface_sig(std::string_view pd, const char*& desc_out) {
    if (pd.size() < 4 || pd.front() != 'L' || pd.back() != ';') return nullptr;
    std::string_view iname = pd.substr(1, pd.size() - 2);
    if (iname == "java/lang/Runnable") { desc_out = "()V"; return "run"; }
    if (iname == "java/util/concurrent/Callable") { desc_out = "()Ljava/lang/Object;"; return "call"; }
    if (iname == "java/util/Comparator") { desc_out = "(Ljava/lang/Object;Ljava/lang/Object;)I"; return "compare"; }
    if (iname == "java/util/function/Function" || iname == "java/util/function/UnaryOperator") {
        desc_out = "(Ljava/lang/Object;)Ljava/lang/Object;"; return "apply";
    }
    if (iname == "java/util/function/BiFunction" || iname == "java/util/function/BinaryOperator") {
        desc_out = "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"; return "apply";
    }
    if (iname == "java/util/function/Consumer") { desc_out = "(Ljava/lang/Object;)V"; return "accept"; }
    if (iname == "java/util/function/BiConsumer") { desc_out = "(Ljava/lang/Object;Ljava/lang/Object;)V"; return "accept"; }
    if (iname == "java/util/function/Predicate") { desc_out = "(Ljava/lang/Object;)Z"; return "test"; }
    if (iname == "java/util/function/BiPredicate") { desc_out = "(Ljava/lang/Object;Ljava/lang/Object;)Z"; return "test"; }
    if (iname == "java/util/function/Supplier") { desc_out = "()Ljava/lang/Object;"; return "get"; }
    if (iname == "java/nio/file/FileVisitor") {
        desc_out = "(Ljava/lang/Object;Ljava/nio/file/attribute/BasicFileAttributes;)Ljava/nio/file/FileVisitResult;";
        return "visitFile";
    }
    if (iname == "java/util/concurrent/ThreadFactory") {
        desc_out = "(Ljava/lang/Runnable;)Ljava/lang/Thread;";
        return "newThread";
    }
    if (iname == "java/util/concurrent/RejectedExecutionHandler") {
        desc_out = "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V";
        return "rejectedExecution";
    }
    return nullptr;
}

// Conservative non-throwing proof via least fixed point (cycles are never trusted,
// so recursive methods always retain McjStackFrame for StackOverflowError checks).
// McjStackFrame is a diagnostic chain; STW scans native stacks separately.
void AotContext::analyze_nothrow() {
    struct Candidate { const ParsedMethod* method; std::vector<const ParsedMethod*> dependencies; };
    std::vector<Candidate> pending;
    auto rd_s16 = [](const std::vector<uint8_t>& b, size_t p) -> int32_t {
        return static_cast<int16_t>((uint16_t(b[p]) << 8) | b[p + 1]);
    };
    auto rd_s32 = [](const std::vector<uint8_t>& b, size_t p) -> int32_t {
        return static_cast<int32_t>((uint32_t(b[p]) << 24) | (uint32_t(b[p + 1]) << 16) |
                                    (uint32_t(b[p + 2]) << 8) | b[p + 3]);
    };
    auto is_pure_push = [](const ParsedClass& cls, const std::vector<uint8_t>& bc, size_t p) -> bool {
        uint8_t op = bc[p];
        if ((op >= 0x01 && op <= 0x11) || (op >= 0x15 && op <= 0x2d)) return true;
        if (op >= 0x12 && op <= 0x14) {
            size_t idx = op == 0x12 ? bc[p + 1] : ((size_t(bc[p + 1]) << 8) | bc[p + 2]);
            return idx < cls.cp.size() && cls.cp[idx].tag >= CP_INTEGER && cls.cp[idx].tag <= CP_DOUBLE;
        }
        return false;
    };
    for (const auto* cls : topo_order_) {
        const bool is_iface = (cls->access_flags & ACC_INTERFACE) != 0;
        for (const auto& m : cls->methods) {
            if (!m.has_code || m.code.bytecode.empty() || !m.code.exceptions.empty() ||
                (m.access_flags & (ACC_SYNCHRONIZED | ACC_NATIVE)) || m.name == "<clinit>" ||
                !is_method_compiled(*cls, m)) continue;
            const auto& bc = m.code.bytecode;
            const bool is_static = (m.access_flags & ACC_STATIC) != 0;

            // Collect branch targets and detect any write to local 0 (`this`).
            std::vector<uint8_t> is_target(bc.size(), 0);
            bool writes_local0 = false;
            bool malformed = false;
            for (size_t pc = 0; pc < bc.size();) {
                size_t len = aot_jvm_insn_len(bc, pc);
                if (!len || pc + len > bc.size()) { malformed = true; break; }
                uint8_t op = bc[pc];
                auto mark_rel = [&](int32_t off) {
                    int64_t t = static_cast<int64_t>(pc) + off;
                    if (t >= 0 && static_cast<size_t>(t) < bc.size()) is_target[static_cast<size_t>(t)] = 1;
                };
                if ((op >= 0x99 && op <= 0xa7) || op == 0xc6 || op == 0xc7) {
                    mark_rel(rd_s16(bc, pc + 1));
                } else if (op == 0xc8) {
                    mark_rel(rd_s32(bc, pc + 1));
                } else if (op == 0xaa) {
                    size_t p = (pc + 4) & ~size_t(3);
                    if (p + 12 > bc.size()) { malformed = true; break; }
                    mark_rel(rd_s32(bc, p));
                    int32_t lo = rd_s32(bc, p + 4), hi = rd_s32(bc, p + 8);
                    int64_t cnt = (hi >= lo) ? (int64_t(hi) - int64_t(lo) + 1) : 0;
                    if (p + 12 + size_t(cnt) * 4 > bc.size()) { malformed = true; break; }
                    for (int64_t k = 0; k < cnt; ++k) mark_rel(rd_s32(bc, p + 12 + size_t(k) * 4));
                } else if (op == 0xab) {
                    size_t p = (pc + 4) & ~size_t(3);
                    if (p + 8 > bc.size()) { malformed = true; break; }
                    mark_rel(rd_s32(bc, p));
                    int32_t np = rd_s32(bc, p + 4);
                    if (np < 0 || p + 8 + size_t(np) * 8 > bc.size()) { malformed = true; break; }
                    for (int32_t k = 0; k < np; ++k) mark_rel(rd_s32(bc, p + 8 + size_t(k) * 8 + 4));
                } else if (!is_static) {
                    if ((op >= 0x36 && op <= 0x3a && bc[pc + 1] == 0) ||
                        op == 0x3b || op == 0x3f || op == 0x43 || op == 0x47 || op == 0x4b ||
                        (op == 0x84 && bc[pc + 1] == 0)) {
                        writes_local0 = true;
                    } else if (op == 0xc4 && len >= 4) {
                        uint8_t sub = bc[pc + 1];
                        uint16_t idx = (uint16_t(bc[pc + 2]) << 8) | bc[pc + 3];
                        if (idx == 0 && ((sub >= 0x36 && sub <= 0x3a) || sub == 0x84)) writes_local0 = true;
                    }
                }
                pc += len;
            }
            if (malformed) continue;

            Candidate candidate{&m, {}};
            bool safe = true;
            uint8_t prev = 0, prev2 = 0;
            size_t prev_pc = 0;
            for (size_t pc = 0; safe && pc < bc.size();) {
                size_t len = aot_jvm_insn_len(bc, pc);
                uint8_t op = bc[pc];
                bool on_this = !is_static && !writes_local0 && prev == 0x2a && !is_target[pc];
                bool putfield_this = !is_static && !writes_local0 && prev2 == 0x2a &&
                                     !is_target[pc] && !is_target[prev_pc] && is_pure_push(*cls, bc, prev_pc);
                if (op <= 0x11 || (op >= 0x15 && op <= 0x2d) || (op >= 0x36 && op <= 0x4e) ||
                    (op >= 0x57 && op <= 0x84 && op != 0x6c && op != 0x6d && op != 0x70 && op != 0x71) ||
                    (op >= 0x85 && op <= 0xa7) || op == 0xaa || op == 0xab ||
                    (op >= 0xac && op <= 0xb1) || op == 0xc6 || op == 0xc7 || op == 0xc8) {
                    // Pure loads/stores, constants, stack ops, non-div arithmetic, branches, returns.
                } else if (op == 0xc4 && len >= 4) {
                    uint8_t sub = bc[pc + 1];
                    safe = (sub >= 0x15 && sub <= 0x19) || (sub >= 0x36 && sub <= 0x3a) || sub == 0x84;
                } else if (op >= 0x12 && op <= 0x14) {
                    size_t idx = op == 0x12 ? bc[pc + 1] : ((size_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    safe = idx < cls->cp.size() && cls->cp[idx].tag >= CP_INTEGER && cls->cp[idx].tag <= CP_DOUBLE;
                } else if (op == 0xc1) {
                    std::string cn = cls->cp_class((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    safe = !open_world && find_class(cn) != nullptr;
                } else if (op == 0xb2 || op == 0xb3) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    std::string resolved;
                    safe = resolve_field(ref.owner, ref.name, ref.desc, true, resolved) &&
                           (clinit_is_noop(resolved) || (!is_static && !is_iface && resolved == cls->name));
                } else if (op == 0xb4 && on_this) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    std::string resolved;
                    safe = resolve_field(ref.owner, ref.name, ref.desc, false, resolved);
                } else if (op == 0xb5 && putfield_this) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    std::string resolved;
                    safe = resolve_field(ref.owner, ref.name, ref.desc, false, resolved);
                } else if (op == 0xb8) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    if (is_forbidden_api(ref.owner, ref.name, ref.desc)) {
                        safe = false;
                    } else if (const ParsedClass* target = resolve_static_impl(ref.owner, ref.name, ref.desc)) {
                        safe = false;
                        if (clinit_is_noop(target->name) || (!is_static && !is_iface && target->name == cls->name)) {
                            for (const auto& called : target->methods) {
                                if (called.name == ref.name && called.descriptor == ref.desc) {
                                    candidate.dependencies.push_back(&called);
                                    safe = true;
                                    break;
                                }
                            }
                        }
                    } else if (find_builtin_method(ref.owner, ref.name, ref.desc, true, false) &&
                               is_pure_nothrow_static_builtin(ref.owner, ref.name, ref.desc)) {
                        safe = true;
                    } else {
                        safe = false;
                    }
                } else if (on_this && (op == 0xb6 || op == 0xb7 || op == 0xb9)) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    if (is_forbidden_api(ref.owner, ref.name, ref.desc)) {
                        safe = false;
                    } else if (op == 0xb7 && ref.owner == "java/lang/Object" &&
                        ref.name == "<init>" && ref.desc == "()V") {
                        safe = true;
                    } else if (!ref.desc.starts_with("()")) {
                        safe = false;
                    } else {
                        const ParsedClass* target = op == 0xb7
                            ? resolve_special_impl(*cls, ref.owner, ref.name, ref.desc)
                            : find_private_method_owner(ref.owner, ref.name, ref.desc);
                        if (!target && op != 0xb7) {
                            auto targets = virtual_targets(ref.owner, ref.name, ref.desc);
                            if (!targets.secondary && !targets.guard_cid) target = targets.primary;
                        }
                        safe = false;
                        if (target) for (const auto& called : target->methods) {
                            if (called.name == ref.name && called.descriptor == ref.desc) {
                                candidate.dependencies.push_back(&called);
                                safe = true;
                                break;
                            }
                        }
                    }
                } else {
                    safe = false;
                }
                prev2 = prev;
                prev = op;
                prev_pc = pc;
                pc += len;
            }
            if (!safe) continue;
            if (candidate.dependencies.empty()) nothrow_.insert(&m);
            else pending.push_back(std::move(candidate));
        }
    }
    // Least fixed point: cycles never become trusted by assuming themselves.
    size_t previous;
    do {
        previous = nothrow_.size();
        for (const auto& method : pending) {
            if (std::all_of(method.dependencies.begin(), method.dependencies.end(),
                            [&](auto* fn) { return nothrow_.contains(fn); }))
                nothrow_.insert(method.method);
        }
    } while (previous != nothrow_.size());
}

// Identify methods that only invoke proven non-throwing targets (never inserting
// them into nothrow_, so lazy-frame methods cannot chain without a frame and
// recursion stays bounded by StackOverflowError). Their McjStackFrame is pushed
// only on cold throw or slow-path calls in llvm_emit_call.
void AotContext::analyze_lazy_frame() {
    lazy_frame_.clear();
    if (open_world) return;
    auto rd_s32 = [](const std::vector<uint8_t>& b, size_t p) -> int32_t {
        return static_cast<int32_t>((uint32_t(b[p]) << 24) | (uint32_t(b[p + 1]) << 16) |
                                    (uint32_t(b[p + 2]) << 8) | b[p + 3]);
    };
    auto has_direct_ci = [&](const std::string& cn) -> bool {
        if (cn.empty() || find_class(cn) != nullptr) return true;
        if (cn.size() == 1 && std::string_view("ZBCSIJFDV").find(cn[0]) != std::string_view::npos) return true;
        if (cn.size() == 2 && cn[0] == '[' &&
            std::string_view("ZBCSIJFD").find(cn[1]) != std::string_view::npos) return true;
        if (const auto* bc_spec = find_builtin_class(cn)) return !bc_spec->ci_sym.empty();
        return false;
    };
    auto is_nothrow_target = [&](const ParsedClass* target, const std::string& name,
                                 const std::string& desc) -> bool {
        if (!target) return false;
        for (const auto& called : target->methods) {
            if (called.name == name && called.descriptor == desc) return nothrow_.contains(&called);
        }
        return false;
    };
    for (const auto* cls : topo_order_) {
        for (const auto& m : cls->methods) {
            if (nothrow_.contains(&m) || !m.has_code || m.code.bytecode.empty() || !m.code.exceptions.empty() ||
                (m.access_flags & (ACC_SYNCHRONIZED | ACC_NATIVE)) || m.name == "<clinit>" ||
                !is_method_compiled(*cls, m)) continue;
            const auto& bc = m.code.bytecode;
            bool safe = true;
            for (size_t pc = 0; safe && pc < bc.size();) {
                size_t len = aot_jvm_insn_len(bc, pc);
                if (!len || pc + len > bc.size()) { safe = false; break; }
                uint8_t op = bc[pc];
                if (op <= 0x11 || (op >= 0x15 && op <= 0x2d) || (op >= 0x36 && op <= 0x4e) ||
                    (op >= 0x57 && op <= 0xa7) || (op >= 0xac && op <= 0xb1) ||
                    op == 0xc6 || op == 0xc7 || op == 0xc8 ||
                    (op >= 0x2e && op <= 0x35) || (op >= 0x4f && op <= 0x56) || op == 0xbe) {
                    // Pure ops, branches, returns, div/rem, and inline-checked array ops.
                } else if (op == 0xaa) {
                    size_t p = (pc + 4) & ~size_t(3);
                    if (p + 12 > bc.size()) { safe = false; break; }
                    int32_t lo = rd_s32(bc, p + 4), hi = rd_s32(bc, p + 8);
                    int64_t cnt = (hi >= lo) ? (int64_t(hi) - int64_t(lo) + 1) : 0;
                    if (p + 12 + size_t(cnt) * 4 > bc.size()) safe = false;
                } else if (op == 0xab) {
                    size_t p = (pc + 4) & ~size_t(3);
                    if (p + 8 > bc.size()) { safe = false; break; }
                    int32_t np = rd_s32(bc, p + 4);
                    if (np < 0 || p + 8 + size_t(np) * 8 > bc.size()) safe = false;
                } else if (op == 0xc4 && len >= 4) {
                    uint8_t sub = bc[pc + 1];
                    safe = (sub >= 0x15 && sub <= 0x19) || (sub >= 0x36 && sub <= 0x3a) || sub == 0x84;
                } else if (op >= 0x12 && op <= 0x14) {
                    size_t idx = op == 0x12 ? bc[pc + 1] : ((size_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    safe = idx < cls->cp.size() &&
                           ((cls->cp[idx].tag >= CP_INTEGER && cls->cp[idx].tag <= CP_DOUBLE) ||
                            (op != 0x14 && cls->cp[idx].tag == CP_STRING));
                } else if (op == 0xc0 || op == 0xc1) {
                    std::string cn = cls->cp_class((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    safe = has_direct_ci(cn);
                } else if (op == 0xb2 || op == 0xb3) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    std::string resolved;
                    safe = resolve_field(ref.owner, ref.name, ref.desc, true, resolved);
                } else if (op == 0xb4 || op == 0xb5) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    std::string resolved;
                    safe = resolve_field(ref.owner, ref.name, ref.desc, false, resolved);
                } else if (op == 0xb8) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    if (aot_jni_loader(ref.owner, ref.name, ref.desc) ||
                        is_forbidden_api(ref.owner, ref.name, ref.desc)) {
                        safe = false;
                    } else if (const ParsedClass* target = resolve_static_impl(ref.owner, ref.name, ref.desc)) {
                        safe = is_nothrow_target(target, ref.name, ref.desc);
                    } else {
                        safe = find_builtin_method(ref.owner, ref.name, ref.desc, true, false) != nullptr &&
                               is_pure_nothrow_static_builtin(ref.owner, ref.name, ref.desc);
                    }
                } else if (op == 0xb6 || op == 0xb7 || op == 0xb9) {
                    auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    if (aot_jni_loader(ref.owner, ref.name, ref.desc) ||
                        is_forbidden_api(ref.owner, ref.name, ref.desc) ||
                        (!ref.owner.empty() && ref.owner[0] == '[')) {
                        safe = false;
                    } else if (op == 0xb7) {
                        if (const ParsedClass* target = resolve_special_impl(*cls, ref.owner, ref.name, ref.desc)) {
                            safe = is_nothrow_target(target, ref.name, ref.desc);
                        } else {
                            safe = ref.owner == "java/lang/Object" && ref.name == "<init>" && ref.desc == "()V" &&
                                   find_builtin_method(ref.owner, ref.name, ref.desc, false, true) != nullptr;
                        }
                    } else if (const ParsedClass* priv = find_private_method_owner(ref.owner, ref.name, ref.desc)) {
                        safe = is_nothrow_target(priv, ref.name, ref.desc);
                    } else {
                        auto targets = virtual_targets(ref.owner, ref.name, ref.desc);
                        safe = targets.primary && !targets.guard_cid &&
                               is_nothrow_target(targets.primary, ref.name, ref.desc) &&
                               (!targets.secondary || is_nothrow_target(targets.secondary, ref.name, ref.desc));
                    }
                } else {
                    safe = false;
                }
                pc += len;
            }
            if (safe) lazy_frame_.insert(&m);
        }
    }
}

// Compute recursive strongly connected components (with virtual dispatch nodes
// so the graph stays O(E)), mark DFS back-edge targets for stack-limit guards,
// and mark caller-sensitive methods noinline when using native unwind frames.
void AotContext::analyze_unwind_frames() {
    recursive_scc_.clear();
    stack_guard_.clear();
    reflective_callers_.clear();
    stack_sensitive_.clear();
    guarded_vdisp_.clear();
    split_vdisp_.clear();
    split_vdisp_targets_.clear();
    split_vdisp_lambdas_.clear();
    if (open_world) return;

    std::vector<const ParsedClass*> m_cls;
    std::vector<const ParsedMethod*> m_ptr;
    std::unordered_map<const ParsedMethod*, uint32_t> m_id;
    for (const auto* cls : topo_order_) {
        for (const auto& m : cls->methods) {
            if (!is_method_compiled(*cls, m)) continue;
            uint32_t id = static_cast<uint32_t>(m_ptr.size());
            m_cls.push_back(cls);
            m_ptr.push_back(&m);
            m_id.emplace(&m, id);
        }
    }
    const uint32_t n_methods = static_cast<uint32_t>(m_ptr.size());
    const uint32_t n_vdisp = static_cast<uint32_t>(vdisp_list_.size());
    const uint32_t n_nodes = n_methods + n_vdisp;
    if (n_nodes == 0) return;

    std::vector<std::vector<uint32_t>> adj(n_nodes);

    auto find_method_id = [&](const ParsedClass* target, const std::string& name,
                              const std::string& desc) -> uint32_t {
        if (!target) return UINT32_MAX;
        for (const auto& cm : target->methods) {
            if (cm.name == name && cm.descriptor == desc) {
                auto it = m_id.find(&cm);
                return it != m_id.end() ? it->second : UINT32_MAX;
            }
        }
        return UINT32_MAX;
    };

    auto find_vdisp_node = [&](const std::string& scope_pkg, const std::string& name,
                               const std::string& desc) -> uint32_t {
        ScopedVdispKey key{scope_pkg, name, desc};
        auto it = std::lower_bound(vdisp_list_.begin(), vdisp_list_.end(), key);
        if (it == vdisp_list_.end() ||
            it->scope_pkg != scope_pkg || it->name != name || it->desc != desc) {
            return UINT32_MAX;
        }
        return n_methods + static_cast<uint32_t>(it - vdisp_list_.begin());
    };

    auto add_method_edge = [&](uint32_t u, const ParsedClass* target,
                               const std::string& name, const std::string& desc) {
        uint32_t v = find_method_id(target, name, desc);
        if (v != UINT32_MAX) adj[u].push_back(v);
    };

    // Returns true only when the call resolved exhaustively to non-builtin
    // compiled targets (not routed through a shared vdisp or unresolved).
    auto add_virtual_edge = [&](uint32_t u, const std::string& owner,
                                const std::string& name, const std::string& desc) -> bool {
        if (const ParsedClass* priv = find_private_method_owner(owner, name, desc)) {
            add_method_edge(u, priv, name, desc);
            return true;
        }
        if (opts.devirt) {
            auto vt = virtual_targets(owner, name, desc);
            if (vt.primary && !vt.guard_cid) {
                add_method_edge(u, vt.primary, name, desc);
                if (vt.secondary) add_method_edge(u, vt.secondary, name, desc);
                return true;
            }
            // Speculative guard_cid dispatches directly to vt.primary, bypassing
            // vdisp on the fast path; include that direct edge so removing
            // guarded vdisps cannot hide a speculative-path cycle.
            if (vt.primary && vt.guard_cid) {
                add_method_edge(u, vt.primary, name, desc);
            }
        }
        std::string scope;
        if (needs_vdisp(owner, name, desc, scope)) {
            uint32_t vn = find_vdisp_node(scope, name, desc);
            if (vn != UINT32_MAX) adj[u].push_back(vn);
        }
        return false;
    };

    auto add_lambda_edge = [&](uint32_t u, size_t li, const ParsedClass* caller_cls) {
        if (li >= indy_lambdas_.size()) return;
        const auto& lam = indy_lambdas_[li];
        const ParsedClass* ctx_cls = caller_cls ? caller_cls : find_class(lam.owner_class);
        if (lam.impl_ref_kind == 6) {
            add_method_edge(u, resolve_static_impl(lam.impl_owner, lam.impl_name, lam.impl_desc),
                            lam.impl_name, lam.impl_desc);
        } else if (lam.impl_ref_kind == 7 || lam.impl_ref_kind == 8) {
            if (ctx_cls) {
                add_method_edge(u, resolve_special_impl(*ctx_cls, lam.impl_owner, lam.impl_name, lam.impl_desc),
                                lam.impl_name, lam.impl_desc);
            } else {
                add_method_edge(u, resolve_class_method_in_chain(lam.impl_owner, lam.impl_name, lam.impl_desc, true),
                                lam.impl_name, lam.impl_desc);
            }
        } else if (lam.impl_ref_kind == 5 || lam.impl_ref_kind == 9) {
            add_virtual_edge(u, lam.impl_owner, lam.impl_name, lam.impl_desc);
        }
    };

    // Connect callback-taking builtin invocations (e.g. Comparator, Function)
    // to the corresponding global dispatch node — creating a synthetic graph
    // node when the callback is invoked solely from C++ hooks (so no Java
    // vdisp exists for it, e.g. Consumer.accept under Iterable.forEach).
    std::map<MethodSigKey, uint32_t> extra_cb_nodes;
    std::vector<MethodSigKey> extra_cb_sigs;
    auto add_builtin_callback_edges = [&](uint32_t u, const std::string& desc) {
        auto add_cb = [&](const char* cn, const char* cd) {
            uint32_t vn = find_vdisp_node("", cn, cd);
            if (vn == UINT32_MAX) {
                MethodSigKey sig{cn, cd};
                auto it = extra_cb_nodes.find(sig);
                if (it != extra_cb_nodes.end()) {
                    vn = it->second;
                } else {
                    vn = static_cast<uint32_t>(adj.size());
                    adj.emplace_back();
                    extra_cb_nodes.emplace(sig, vn);
                    extra_cb_sigs.push_back(std::move(sig));
                }
            }
            adj[u].push_back(vn);
        };
        for (const auto& pd : parse_method_param_descs(desc)) {
            const char* cd = nullptr;
            if (const char* cn = callback_interface_sig(pd, cd)) add_cb(cn, cd);
        }
    };

    // 1. Outgoing edges from compiled methods + caller-sensitive detection.
    std::vector<uint32_t> reflective_callers;
    std::vector<uint8_t> caller_sensitive(n_methods, 0);
    for (uint32_t u = 0; u < n_methods; ++u) {
        const ParsedClass* cls = m_cls[u];
        const ParsedMethod& m = *m_ptr[u];
        for (const auto& an : m.annotations) {
            if (an.type_desc == "Ljdk/internal/reflect/CallerSensitive;" ||
                an.type_desc == "Lsun/reflect/CallerSensitive;") {
                stack_sensitive_.insert(&m);
                caller_sensitive[u] = 1;
                break;
            }
        }
        if (!m.has_code || m.code.bytecode.empty() || (m.access_flags & ACC_NATIVE)) continue;
        const auto& bc = m.code.bytecode;
        bool is_reflective = false;
        for (size_t pc = 0; pc < bc.size();) {
            size_t len = aot_jvm_insn_len(bc, pc);
            if (!len || pc + len > bc.size()) break;
            uint8_t op = bc[pc];
            if (op == 0xB6 || op == 0xB7 || op == 0xB8 || op == 0xB9) {
                auto ref = cls->cp_member_ref((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                if (op == 0xB8) {
                    if (ref.name == "getCallerClass" &&
                        (ref.owner == "jdk/internal/reflect/Reflection" ||
                         ref.owner == "sun/reflect/Reflection")) {
                        stack_sensitive_.insert(&m);
                        caller_sensitive[u] = 1;
                    }
                    const ParsedClass* target = resolve_static_impl(ref.owner, ref.name, ref.desc);
                    if (target) {
                        add_method_edge(u, target, ref.name, ref.desc);
                    } else if (find_builtin_method(ref.owner, ref.name, ref.desc, true, false)) {
                        add_builtin_callback_edges(u, ref.desc);
                    }
                } else if (op == 0xB7) {
                    const ParsedClass* target = resolve_special_impl(*cls, ref.owner, ref.name, ref.desc);
                    if (target) {
                        add_method_edge(u, target, ref.name, ref.desc);
                    } else if (find_builtin_method(ref.owner, ref.name, ref.desc, false, ref.name == "<init>")) {
                        add_builtin_callback_edges(u, ref.desc);
                    }
                } else {
                    if (ref.owner == "java/lang/StackWalker" &&
                        (ref.name == "walk" || ref.name == "forEach" || ref.name == "getCallerClass")) {
                        stack_sensitive_.insert(&m);
                        if (ref.name == "getCallerClass") caller_sensitive[u] = 1;
                    }
                    if ((ref.owner == "java/lang/reflect/Method" && ref.name == "invoke") ||
                        (ref.owner == "java/lang/reflect/Constructor" && ref.name == "newInstance") ||
                        (ref.owner == "java/lang/invoke/MethodHandle" &&
                         (ref.name == "invoke" || ref.name == "invokeExact" || ref.name == "invokeWithArguments"))) {
                        is_reflective = true;
                    }
                    if (!add_virtual_edge(u, ref.owner, ref.name, ref.desc) &&
                        find_builtin_method(ref.owner, ref.name, ref.desc, false, false)) {
                        add_builtin_callback_edges(u, ref.desc);
                    }
                }
            } else if (op == 0xBA) {
                std::string key = cls->name + "#" + m.name + "#" + m.descriptor + "@" + std::to_string(pc);
                auto it = indy_site_map_.find(key);
                if (it != indy_site_map_.end() && it->second >= 0) {
                    add_lambda_edge(u, static_cast<size_t>(it->second), cls);
                }
            }
            pc += len;
        }
        if (is_reflective) reflective_callers.push_back(u);
    }

    // 2. Outgoing edges from vdisp (and synthetic callback) virtual nodes.
    const uint32_t proxy_invoke_node = uses_proxy_
        ? find_vdisp_node("", "invoke", "(Ljava/lang/Object;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;")
        : UINT32_MAX;
    auto populate_virtual_node = [&](uint32_t vn, const MethodSigKey& sig, bool is_global) {
        if (auto it = sig_defining_classes_.find(sig); it != sig_defining_classes_.end()) {
            for (const ParsedClass* def : it->second) {
                add_method_edge(vn, def, sig.name, sig.desc);
            }
        }
        if (is_global) {
            if (auto it = sig_indy_lambdas_.find(sig); it != sig_indy_lambdas_.end()) {
                for (const auto& [li, bi] : it->second) {
                    (void)bi;
                    add_lambda_edge(vn, li, nullptr);
                }
            }
            if (auto it = sig_indy_defaults_.find(sig); it != sig_indy_defaults_.end()) {
                for (const auto& [li, def_cls] : it->second) {
                    (void)li;
                    add_method_edge(vn, def_cls, sig.name, sig.desc);
                }
            }
            if (proxy_invoke_node != UINT32_MAX && vn != proxy_invoke_node) {
                adj[vn].push_back(proxy_invoke_node);
            }
        }
    };
    for (uint32_t vi = 0; vi < n_vdisp; ++vi) {
        const auto& vk = vdisp_list_[vi];
        populate_virtual_node(n_methods + vi, MethodSigKey{vk.name, vk.desc}, vk.scope_pkg.empty());
    }
    for (uint32_t ci = 0; ci < extra_cb_sigs.size(); ++ci) {
        populate_virtual_node(n_methods + n_vdisp + ci, extra_cb_sigs[ci], true);
    }

    const uint32_t n_virtual = static_cast<uint32_t>(adj.size()) - n_methods;
    const uint32_t n_all_nodes = n_methods + n_virtual;

    // Deduplicate adjacency lists for faster, deterministic traversal.
    for (auto& nb : adj) {
        if (nb.size() > 1) {
            std::sort(nb.begin(), nb.end());
            nb.erase(std::unique(nb.begin(), nb.end()), nb.end());
        }
    }

    // 2b. Propagate stack_sensitive_ one hop backward from @CallerSensitive /
    // getCallerClass-calling methods so their immediate callers are neither
    // inlined nor sibcall-eliminated (which would shift frame 1's class).
    std::vector<uint8_t> cs_vdisp(n_virtual, 0);
    for (uint32_t vi = 0; vi < n_virtual; ++vi) {
        for (uint32_t v : adj[n_methods + vi]) {
            if (v < n_methods && caller_sensitive[v]) {
                cs_vdisp[vi] = 1;
                break;
            }
        }
    }
    for (uint32_t u = 0; u < n_methods; ++u) {
        for (uint32_t v : adj[u]) {
            if ((v < n_methods && caller_sensitive[v]) ||
                (v >= n_methods && cs_vdisp[v - n_methods])) {
                stack_sensitive_.insert(m_ptr[u]);
                break;
            }
        }
    }

    // 3. Pass 1: Iterative Tarjan SCC on the full graph G.
    // Every real vdisp node participating in a recursive SCC is guarded at its
    // own entry (and marked noinline, with notail at all callers), shattering
    // the giant hub-induced SCC without placing guards on acyclic methods.
    struct Frame { uint32_t u; size_t ei; };
    std::vector<uint32_t> dfn(n_all_nodes, 0), low(n_all_nodes, 0);
    std::vector<uint8_t> on_stack(n_all_nodes, 0), self_loop(n_all_nodes, 0);
    std::vector<uint32_t> tstack, scc;
    std::vector<Frame> dfs;
    tstack.reserve(256);
    dfs.reserve(256);
    guarded_vdisp_.assign(n_vdisp, 0);
    std::vector<uint32_t> scc1(n_all_nodes, 0);
    uint32_t timer = 0;
    uint32_t next_scc1_id = 0;

    for (uint32_t start = 0; start < n_all_nodes; ++start) {
        if (dfn[start] != 0) continue;
        dfn[start] = low[start] = ++timer;
        tstack.push_back(start);
        on_stack[start] = 1;
        dfs.push_back({start, 0});
        while (!dfs.empty()) {
            auto& fr = dfs.back();
            uint32_t u = fr.u;
            if (fr.ei < adj[u].size()) {
                uint32_t v = adj[u][fr.ei++];
                if (dfn[v] == 0) {
                    dfn[v] = low[v] = ++timer;
                    tstack.push_back(v);
                    on_stack[v] = 1;
                    dfs.push_back({v, 0});
                } else if (on_stack[v]) {
                    if (dfn[v] < low[u]) low[u] = dfn[v];
                    if (v == u) self_loop[u] = 1;
                }
            } else {
                dfs.pop_back();
                if (!dfs.empty()) {
                    uint32_t p = dfs.back().u;
                    if (low[u] < low[p]) low[p] = low[u];
                }
                if (low[u] == dfn[u]) {
                    scc.clear();
                    while (true) {
                        uint32_t w = tstack.back();
                        tstack.pop_back();
                        on_stack[w] = 0;
                        scc.push_back(w);
                        if (w == u) break;
                    }
                    if (scc.size() > 1 || self_loop[u]) {
                        uint32_t sid1 = ++next_scc1_id;
                        for (uint32_t w : scc) {
                            scc1[w] = sid1;
                            if (w >= n_methods && w < n_methods + n_vdisp) {
                                guarded_vdisp_[w - n_methods] = 1;
                            }
                        }
                    }
                }
            }
        }
    }

    // 3b. Split callback-free, non-caller-sensitive vdisp hubs with bounded
    // intra-SCC user fan-out (builtin-backed hubs, including wider cap for
    // Object.hashCode/equals, plus high-fan-in/small-fan-out pure-user hubs,
    // and at most a small number of lambda SAM targets, e.g. Iterable.iterator(),
    // excluding large functional-interface hubs like accept/apply). Leaving the
    // hub inlineable and unguarded avoids a call + stack check on every builtin
    // or leaf fast-path hit, while placing stack guards on each intra-SCC
    // compiled user target and lambda SAM/bridge target and calling them with
    // call-site `notail call ... noinline` from the hub (including flat-vtable
    // indirect calls, so devirtualization cannot inline them) ensures every
    // cycle crossing the hub executes a guard with a real frame regardless of
    // inlining — without blocking LLVM from inlining those targets at direct
    // call sites. Both guarded and split hubs are removed from G'.
    constexpr size_t kMaxSplitOut = 128;
    constexpr size_t kMaxObjSplitOut = 512;
    constexpr size_t kMaxUserSplitOut = 16;
    constexpr size_t kMinUserSplitIn = 16;
    constexpr size_t kMaxSplitLambdas = 32;
    std::vector<uint32_t> vdisp_in_deg(n_vdisp, 0);
    for (uint32_t u = 0; u < n_methods; ++u) {
        for (uint32_t v : adj[u]) {
            if (v >= n_methods && v < n_methods + n_vdisp) {
                ++vdisp_in_deg[v - n_methods];
            }
        }
    }
    split_vdisp_.assign(n_vdisp, 0);
    if (!uses_proxy_) {
        std::vector<uint32_t> intra_m;
        for (uint32_t vi = 0; vi < n_vdisp; ++vi) {
            if (!guarded_vdisp_[vi] || cs_vdisp[vi]) continue;
            const auto& vk = vdisp_list_[vi];
            if (vk.name == "getCallerClass" && vk.desc == "()Ljava/lang/Class;") continue;
            const bool is_builtin = !find_all_builtin_virtuals(vk.name, vk.desc).empty();
            if (!is_builtin && vdisp_in_deg[vi] < kMinUserSplitIn) continue;
            bool has_cb = false;
            for (const auto& pd : parse_method_param_descs(vk.desc)) {
                const char* cd = nullptr;
                if (callback_interface_sig(pd, cd)) { has_cb = true; break; }
            }
            if (has_cb) continue;
            MethodSigKey sig{vk.name, vk.desc};
            const std::vector<std::pair<size_t, size_t>>* lams = nullptr;
            if (vk.scope_pkg.empty()) {
                if (auto lit = sig_indy_lambdas_.find(sig); lit != sig_indy_lambdas_.end()) {
                    lams = &lit->second;
                }
            }
            const size_t n_lams = lams ? lams->size() : 0;
            const size_t max_lams = is_builtin ? kMaxSplitLambdas : kMaxUserSplitOut;
            if (n_lams > max_lams) continue;
            const bool is_obj_hash_eq = is_builtin && vk.scope_pkg.empty() &&
                ((vk.name == "hashCode" && vk.desc == "()I") ||
                 (vk.name == "equals" && vk.desc == "(Ljava/lang/Object;)Z"));
            const size_t max_out = !is_builtin ? kMaxUserSplitOut
                                 : (is_obj_hash_eq ? kMaxObjSplitOut : kMaxSplitOut);
            const uint32_t vn = n_methods + vi;
            const uint32_t sid1 = scc1[vn];
            intra_m.clear();
            bool ok = true;
            auto consider_cls = [&](const ParsedClass* def) {
                if (!ok) return;
                uint32_t v = find_method_id(def, sig.name, sig.desc);
                if (v == UINT32_MAX || scc1[v] != sid1) return;
                if (std::find(intra_m.begin(), intra_m.end(), v) != intra_m.end()) return;
                if (intra_m.size() + n_lams >= max_out) {
                    ok = false;
                    return;
                }
                intra_m.push_back(v);
            };
            if (auto sdit = sig_defining_classes_.find(sig); sdit != sig_defining_classes_.end()) {
                for (const ParsedClass* def : sdit->second) consider_cls(def);
            }
            if (vk.scope_pkg.empty()) {
                if (auto ldit = sig_indy_defaults_.find(sig); ldit != sig_indy_defaults_.end()) {
                    for (const auto& [li, def_cls] : ldit->second) {
                        (void)li;
                        consider_cls(def_cls);
                    }
                }
            }
            if (!ok || (intra_m.empty() && n_lams == 0)) continue;
            guarded_vdisp_[vi] = 0;
            split_vdisp_[vi] = 1;
            for (uint32_t v : intra_m) {
                stack_guard_.insert(m_ptr[v]);
                split_vdisp_targets_.insert(m_ptr[v]);
            }
            if (lams) {
                for (const auto& [li, bi] : *lams) {
                    split_vdisp_lambdas_.insert(split_lambda_key(li, bi));
                }
            }
        }
    }

    // 4. Pass 2: Iterative Tarjan SCC on residual G' = G \ (guarded ∪ split).
    // Remaining cycles lie strictly inside methods + extra_cb nodes.
    auto is_removed = [&](uint32_t x) -> bool {
        if (x < n_methods || x >= n_methods + n_vdisp) return false;
        uint32_t vi = x - n_methods;
        return guarded_vdisp_[vi] != 0 || split_vdisp_[vi] != 0;
    };
    std::fill(dfn.begin(), dfn.end(), 0);
    std::fill(low.begin(), low.end(), 0);
    std::fill(on_stack.begin(), on_stack.end(), 0);
    std::fill(self_loop.begin(), self_loop.end(), 0);
    std::vector<uint8_t> backedge(n_methods, 0), extra_be(extra_cb_sigs.size(), 0);
    timer = 0;
    uint32_t next_scc_id = 0;

    for (uint32_t start = 0; start < n_all_nodes; ++start) {
        if (is_removed(start) || dfn[start] != 0) continue;
        dfn[start] = low[start] = ++timer;
        tstack.push_back(start);
        on_stack[start] = 1;
        dfs.push_back({start, 0});
        while (!dfs.empty()) {
            auto& fr = dfs.back();
            uint32_t u = fr.u;
            if (fr.ei < adj[u].size()) {
                uint32_t v = adj[u][fr.ei++];
                if (is_removed(v)) continue;
                if (dfn[v] == 0) {
                    dfn[v] = low[v] = ++timer;
                    tstack.push_back(v);
                    on_stack[v] = 1;
                    dfs.push_back({v, 0});
                } else if (on_stack[v]) {
                    if (dfn[v] < low[u]) low[u] = dfn[v];
                    if (v == u) self_loop[u] = 1;
                    if (v < n_methods) backedge[v] = 1;
                    else if (u < n_methods) backedge[u] = 1;
                    else if (v >= n_methods + n_vdisp) extra_be[v - n_methods - n_vdisp] = 1;
                }
            } else {
                dfs.pop_back();
                if (!dfs.empty()) {
                    uint32_t p = dfs.back().u;
                    if (low[u] < low[p]) low[p] = low[u];
                }
                if (low[u] == dfn[u]) {
                    scc.clear();
                    bool any_ebe = false;
                    while (true) {
                        uint32_t w = tstack.back();
                        tstack.pop_back();
                        on_stack[w] = 0;
                        scc.push_back(w);
                        if (w >= n_methods + n_vdisp && extra_be[w - n_methods - n_vdisp]) any_ebe = true;
                        if (w == u) break;
                    }
                    if (scc.size() > 1 || self_loop[u]) {
                        uint32_t sid = ++next_scc_id;
                        for (uint32_t w : scc) {
                            if (w < n_methods) {
                                recursive_scc_.emplace(m_ptr[w], sid);
                                if (backedge[w] || any_ebe) stack_guard_.insert(m_ptr[w]);
                            }
                        }
                    }
                }
            }
        }
    }

    // Conservatively guard reflective invocation callers against indirect cycles.
    for (uint32_t u : reflective_callers) {
        stack_guard_.insert(m_ptr[u]);
        reflective_callers_.insert(m_ptr[u]);
    }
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
    if (is_final_builtin_class(owner) || owner == "java/lang/invoke/VarHandle" ||
        (owner == "java/lang/invoke/MethodHandle" && (name == "invoke" || name == "invokeExact"))) return false;
    std::string pp_owner = resolve_declared_pkg_private_owner(owner, name, desc);
    if (!pp_owner.empty()) {
        scope_pkg_out = pp_owner;
        if (vdisp_keys_.count({scope_pkg_out, name, desc})) return true;
        scope_pkg_out.clear();
    }
    if (vdisp_keys_.count({"", name, desc})) return true;
    return false;
}

bool AotContext::is_forbidden_api(const std::string& owner, const std::string& name,
                                  const std::string& desc) const {
    if (name == "defineClass" && ends_with(desc, ")Ljava/lang/Class;")) {
        if (owner == "java/lang/ClassLoader" ||
            owner == "java/security/SecureClassLoader" ||
            owner == "java/net/URLClassLoader" ||
            is_subclass_of(owner, "java/lang/ClassLoader") ||
            is_subclass_of(owner, "java/security/SecureClassLoader") ||
            is_subclass_of(owner, "java/net/URLClassLoader")) {
            return !open_world || desc != "(Ljava/lang/String;[BII)Ljava/lang/Class;";
        }
    }
    if (owner == "java/lang/invoke/MethodHandles$Lookup" &&
        (name == "defineClass" || name == "defineHiddenClass" || name == "defineHiddenClassWithClassData")) {
        return true;
    }
    if ((owner == "sun/misc/Unsafe" || owner == "jdk/internal/misc/Unsafe") &&
        (name == "defineClass" || name == "defineAnonymousClass")) {
        return true;
    }
    return false;
}

bool AotContext::check_forbidden_apis(std::string& err_out) {
    auto proxy_type = [](std::string_view cls) {
        return cls == "java/lang/reflect/Proxy" || cls == "java/lang/reflect/InvocationHandler";
    };
    auto is_forbidden = [&](const std::string& owner, const std::string& name, const std::string& desc) -> bool {
        return is_forbidden_api(owner, name, desc);
    };

    std::vector<std::string> hits;
    std::unordered_set<std::string> seen;
    constexpr size_t kMaxShown = 10;

    auto record_hit = [&](const std::string& caller, const std::string& owner,
                          const std::string& name, const std::string& desc) {
        std::string line = slash_to_dot(caller) + " -> " + slash_to_dot(owner) + "." + name + desc;
        if (seen.insert(line).second) {
            hits.push_back(std::move(line));
        }
    };

    uses_proxy_ = false;
    for (const ParsedClass* c : topo_order_) {
        if (proxy_type(c->super_name) || std::any_of(c->interfaces.begin(), c->interfaces.end(), proxy_type))
            uses_proxy_ = true;
        for (const auto& m : c->methods) {
            if (!is_method_compiled(*c, m) || !m.has_code || m.code.bytecode.empty()) continue;
            const auto& bc = m.code.bytecode;
            for (size_t pc = 0; pc < bc.size(); ) {
                uint8_t op = bc[pc];
                size_t len = aot_jvm_insn_len(bc, pc);
                if (len == 0) break;
                if ((op == 0xB6 || op == 0xB7 || op == 0xB8 || op == 0xB9) && pc + 3 <= bc.size()) {
                    uint16_t idx = (uint16_t(bc[pc + 1]) << 8) | bc[pc + 2];
                    CpMemberRef ref = c->cp_member_ref(idx);
                    if (proxy_type(ref.owner)) uses_proxy_ = true;
                    if (ref.valid() && is_forbidden(ref.owner, ref.name, ref.desc)) {
                        record_hit(c->name + "." + m.name + m.descriptor, ref.owner, ref.name, ref.desc);
                    }
                } else if (!uses_proxy_ && (op == 0x12 || op == 0x13 || op == 0xbb || op == 0xbd ||
                                             op == 0xc0 || op == 0xc1) && pc + len <= bc.size()) {
                    // ldc(_w) class literals, new/anewarray, checkcast and instanceof.
                    uint16_t idx = op == 0x12 ? bc[pc+1] : (uint16_t(bc[pc+1]) << 8) | bc[pc+2];
                    if (idx < c->cp.size() && c->cp[idx].tag == CP_CLASS && proxy_type(c->cp_class(idx)))
                        uses_proxy_ = true;
                }
                pc += len;
            }
        }
    }

    for (const auto& lam : indy_lambdas_) {
        if (proxy_type(lam.impl_owner) || proxy_type(lam.iface_internal)) uses_proxy_ = true;
        if (is_forbidden(lam.impl_owner, lam.impl_name, lam.impl_desc)) {
            record_hit(lam.owner_class + " (lambda)", lam.impl_owner, lam.impl_name, lam.impl_desc);
        }
    }

    if (hits.empty()) return true;

    if (allow_unsupported_define_class) {
        std::ostringstream oss;
        oss << "warning: allowing " << hits.size() << " unsupported dynamic classloading call"
            << (hits.size() == 1 ? "" : "s")
            << " (will throw java.lang.UnsupportedOperationException if executed):\n";
        size_t shown = std::min(hits.size(), kMaxShown);
        for (size_t i = 0; i < shown; ++i) {
            oss << "  - " << hits[i] << "\n";
        }
        if (hits.size() > shown) {
            oss << "  ... and " << (hits.size() - shown) << " more\n";
        }
        err_out = oss.str();
        return true;
    }

    std::ostringstream oss;
    oss << "closed-world AOT compilation refused: reachable bytecode invokes unsupported dynamic classloading API"
        << (hits.size() == 1 ? "" : "s") << ":\n";
    size_t shown = std::min(hits.size(), kMaxShown);
    for (size_t i = 0; i < shown; ++i) {
        oss << "  - " << hits[i] << "\n";
    }
    if (hits.size() > shown) {
        oss << "  ... and " << (hits.size() - shown) << " more\n";
    }
    oss << "Runtime bytecode generation (ClassLoader.defineClass, Lookup.defineClass, Unsafe.defineClass) "
        << "is not supported for these calls in mcj's AOT compiler. "
        << "Pass --allow-unsupported-define-class to warn and throw UnsupportedOperationException at runtime.";
    err_out = oss.str();
    return false;
}

bool AotContext::uses_openssl_crypto() const {
    auto is_openssl_class = [](std::string_view cls) -> bool {
        if (starts_with(cls, "javax/crypto/")) return true;
        if (starts_with(cls, "java/security/cert/")) return true;
        if (starts_with(cls, "org/conscrypt/")) return true;
        if (cls == "javax/security/auth/x500/X500Principal") return true;
        if (starts_with(cls, "java/security/MessageDigest") ||
            starts_with(cls, "java/security/Signature") ||
            starts_with(cls, "java/security/KeyFactory") ||
            starts_with(cls, "java/security/KeyStore") ||
            starts_with(cls, "java/security/KeyPairGenerator") ||
            cls == "java/security/SecureRandom" ||
            cls == "java/security/Security" ||
            cls == "java/security/Provider") {
            return true;
        }
        return false;
    };

    auto is_openssl_string = [](std::string_view s) -> bool {
        return starts_with(s, "javax.crypto.") ||
               starts_with(s, "java.security.cert.") ||
               starts_with(s, "org.conscrypt.") ||
               s == "java.security.MessageDigest" ||
               s == "java.security.Signature" ||
               s == "java.security.KeyFactory" ||
               s == "java.security.KeyStore" ||
               s == "java.security.KeyPairGenerator" ||
               s == "javax.security.auth.x500.X500Principal";
    };

    for (const ParsedClass* c : topo_order_) {
        if (is_openssl_class(c->super_name)) return true;
        for (const auto& iface : c->interfaces) {
            if (is_openssl_class(iface)) return true;
        }
        for (const auto& m : c->methods) {
            if (!is_method_compiled(*c, m) || !m.has_code || m.code.bytecode.empty()) continue;
            const auto& bc = m.code.bytecode;
            for (size_t pc = 0; pc < bc.size(); ) {
                uint8_t op = bc[pc];
                size_t len = aot_jvm_insn_len(bc, pc);
                if (len == 0) break;
                if ((op >= 0xB2 && op <= 0xB9) && pc + 3 <= bc.size()) {
                    uint16_t idx = (uint16_t(bc[pc + 1]) << 8) | bc[pc + 2];
                    CpMemberRef ref = c->cp_member_ref(idx);
                    if (ref.valid() && is_openssl_class(ref.owner)) return true;
                } else if ((op == 0xBB || op == 0xBD || op == 0xC0 || op == 0xC1) && pc + 3 <= bc.size()) {
                    uint16_t idx = (uint16_t(bc[pc + 1]) << 8) | bc[pc + 2];
                    if (is_openssl_class(c->cp_class(idx))) return true;
                } else if ((op == 0x12 && pc + 2 <= bc.size()) || ((op == 0x13 || op == 0x14) && pc + 3 <= bc.size())) {
                    uint16_t idx = (op == 0x12) ? bc[pc + 1] : ((uint16_t(bc[pc + 1]) << 8) | bc[pc + 2]);
                    if (idx < c->cp.size()) {
                        if (c->cp[idx].tag == CP_CLASS && is_openssl_class(c->cp_class(idx))) return true;
                        if (c->cp[idx].tag == CP_STRING && is_openssl_string(c->cp_string(idx))) return true;
                    }
                }
                pc += len;
            }
        }
    }
    for (const auto& lam : indy_lambdas_) {
        if (is_openssl_class(lam.impl_owner)) return true;
    }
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

} // namespace mcj
