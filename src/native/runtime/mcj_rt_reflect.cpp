#include "mcj_rt.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

const McjClassInfo* mcj_find_class_info_exact(const char* name);

namespace mcj_rt_internal {
struct ResourceStore {
    std::mutex mu;
    std::unordered_map<std::string, std::pair<const uint8_t*, size_t>> entries;
};
ResourceStore& resource_store();
} // namespace mcj_rt_internal

namespace {

[[noreturn]] void throw_ex(const McjClassInfo* cls, const char* msg) {
    auto* ex = mcj_alloc<McjThrowable>(cls, msg ? mcj_str_from_utf8(msg) : nullptr, nullptr);
    mcj_throw(ex);
}

inline const McjClassInfo* as_ci(McjObj* cls_obj) {
    auto* c = static_cast<McjClass*>(mcj_check_null(cls_obj));
    if (!c->target) mcj_throw_npe("Class target is null");
    return c->target;
}

const McjClassInfo* parse_type_desc(const char*& p) {
    if (!p || !*p) return &MCJ_CLS_PRIM_V;
    char c = *p++;
    switch (c) {
        case 'Z': return &MCJ_CLS_PRIM_Z;
        case 'B': return &MCJ_CLS_PRIM_B;
        case 'C': return &MCJ_CLS_PRIM_C;
        case 'S': return &MCJ_CLS_PRIM_S;
        case 'I': return &MCJ_CLS_PRIM_I;
        case 'J': return &MCJ_CLS_PRIM_J;
        case 'F': return &MCJ_CLS_PRIM_F;
        case 'D': return &MCJ_CLS_PRIM_D;
        case 'V': return &MCJ_CLS_PRIM_V;
        case 'L': {
            const char* start = p;
            while (*p && *p != ';') ++p;
            std::string name(start, static_cast<size_t>(p - start));
            if (*p == ';') ++p;
            return mcj_find_class_info(name.c_str());
        }
        case '[': {
            const McjClassInfo* comp = parse_type_desc(p);
            return comp ? mcj_array_class(comp) : nullptr;
        }
        default:
            return &MCJ_CLS_java_lang_Object;
    }
}

void parse_method_desc(const char* desc, std::vector<const McjClassInfo*>& params,
                       const McjClassInfo*& ret) {
    params.clear();
    ret = &MCJ_CLS_PRIM_V;
    if (!desc || *desc != '(') return;
    const char* p = desc + 1;
    while (*p && *p != ')') {
        params.push_back(parse_type_desc(p));
    }
    if (*p == ')') ++p;
    ret = parse_type_desc(p);
}

uint8_t prim_kind_to_atype(uint8_t pk) {
    switch (pk) {
        case MCJ_PRIM_BOOL: return 4;
        case MCJ_PRIM_CHAR: return 5;
        case MCJ_PRIM_FLOAT: return 6;
        case MCJ_PRIM_DOUBLE: return 7;
        case MCJ_PRIM_BYTE: return 8;
        case MCJ_PRIM_SHORT: return 9;
        case MCJ_PRIM_INT: return 10;
        case MCJ_PRIM_LONG: return 11;
        default: return 0;
    }
}

McjObj* lookup_resource_stream(const std::string& raw_path) {
    std::string key = raw_path;
    while (!key.empty() && key[0] == '/') key.erase(key.begin());
    const uint8_t* data = nullptr;
    size_t sz = 0;
    {
        auto& st = mcj_rt_internal::resource_store();
        std::lock_guard<std::mutex> lk(st.mu);
        auto it = st.entries.find(key);
        if (it == st.entries.end()) return nullptr;
        data = it->second.first;
        sz = it->second.second;
    }
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(sz)));
    if (sz > 0 && data) std::memcpy(arr->elems.data(), data, sz);
    McjObj* bais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(bais, arr);
    return bais;
}

struct McjClassLoaderObj : McjObj {
    McjClassLoaderObj() : McjObj(&MCJ_CLS_java_lang_ClassLoader) {}
};

struct McjReflectFieldObj : McjObj {
    const McjClassInfo* owner = nullptr;
    const McjFieldInfo* info = nullptr;
    bool accessible = false;
    McjReflectFieldObj(const McjClassInfo* o, const McjFieldInfo* f)
        : McjObj(&MCJ_CLS_java_lang_reflect_Field), owner(o), info(f) {}
    McjString* j_toString() override {
        if (!owner || !info) return mcj_str_from_utf8("Field");
        return mcj_str_from_utf8(std::string(owner->dot_name) + "." + info->name);
    }
};

struct McjReflectMethodObj : McjObj {
    const McjClassInfo* owner = nullptr;
    const McjMethodInfo* info = nullptr;
    bool accessible = false;
    McjReflectMethodObj(const McjClassInfo* o, const McjMethodInfo* m)
        : McjObj(&MCJ_CLS_java_lang_reflect_Method), owner(o), info(m) {}
    McjString* j_toString() override {
        if (!owner || !info) return mcj_str_from_utf8("Method");
        return mcj_str_from_utf8(std::string(owner->dot_name) + "." + info->name + info->desc);
    }
};

struct McjMethodTypeObj : McjObj {
    std::string desc;
    explicit McjMethodTypeObj(std::string d)
        : McjObj(&MCJ_CLS_java_lang_invoke_MethodType), desc(std::move(d)) {}
    McjString* j_toString() override { return mcj_str_from_utf8(desc); }
    bool j_equals(McjObj* other) override {
        return other && other->klass->cls_id == MCJ_CID_METHOD_TYPE &&
               desc == static_cast<McjMethodTypeObj*>(other)->desc;
    }
    int32_t j_hashCode() override {
        return static_cast<int32_t>(std::hash<std::string>{}(desc));
    }
};

struct McjMethodHandleObj : McjObj {
    uint8_t ref_kind = 0;
    std::string owner;
    std::string name;
    std::string desc;
    McjTrampolineFn fn = nullptr;
    McjMethodHandleObj(uint8_t rk, std::string o, std::string n, std::string d, McjTrampolineFn f)
        : McjObj(&MCJ_CLS_java_lang_invoke_MethodHandle),
          ref_kind(rk), owner(std::move(o)), name(std::move(n)), desc(std::move(d)), fn(f) {}
    McjString* j_toString() override {
        return mcj_str_from_utf8("MethodHandle" + desc);
    }
};

bool params_match(const McjMethodInfo* m, McjObj* param_types_obj) {
    std::vector<const McjClassInfo*> expected;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(m->desc, expected, ret);
    if (!param_types_obj) return expected.empty();
    auto* arr = static_cast<McjObjArray*>(param_types_obj);
    if (static_cast<size_t>(arr->length) != expected.size()) return false;
    for (int32_t i = 0; i < arr->length; ++i) {
        McjObj* elem = arr->elems[static_cast<size_t>(i)];
        if (!elem || static_cast<McjClass*>(elem)->target != expected[static_cast<size_t>(i)]) {
            return false;
        }
    }
    return true;
}

void* resolve_field_ptr(const McjReflectFieldObj* rf, McjObj* obj) {
    if (rf->info->flags & MCJ_ACC_STATIC) {
        return rf->info->static_addr;
    }
    mcj_check_null(obj);
    if (!mcj_is_assignable_from(rf->owner, obj->klass)) {
        mcj_throw_iae("Can not access field on incompatible receiver");
    }
    return reinterpret_cast<uint8_t*>(obj) + rf->info->offset;
}

McjSlot unbox_to_slot(McjObj* val, char tc) {
    McjSlot s{};
    switch (tc) {
        case 'Z': s.i = rt_Boolean_booleanValue(val); break;
        case 'B': s.i = rt_Number_byteValue(val); break;
        case 'C': s.i = rt_Character_charValue(val); break;
        case 'S': s.i = rt_Number_shortValue(val); break;
        case 'I': s.i = rt_Number_intValue(val); break;
        case 'J': s.j = rt_Number_longValue(val); break;
        case 'F': s.f = rt_Number_floatValue(val); break;
        case 'D': s.d = rt_Number_doubleValue(val); break;
        default: s.r = val; break;
    }
    return s;
}

McjObj* box_from_slot(McjSlot s, char tc) {
    switch (tc) {
        case 'V': return nullptr;
        case 'Z': return rt_Boolean_valueOf_Z(s.i);
        case 'B': return rt_Byte_valueOf_B(s.i);
        case 'C': return rt_Character_valueOf(s.i);
        case 'S': return rt_Short_valueOf_S(s.i);
        case 'I': return rt_Integer_valueOf_I(s.i);
        case 'J': return rt_Long_valueOf_J(s.j);
        case 'F': return rt_Float_valueOf_F(s.f);
        case 'D': return rt_Double_valueOf_D(s.d);
        default: return s.r;
    }
}

void collect_public_fields(const McjClassInfo* ci,
                           std::vector<std::pair<const McjClassInfo*, const McjFieldInfo*>>& out) {
    for (uint32_t i = 0; i < ci->field_count; ++i) {
        if (ci->fields[i].flags & MCJ_ACC_PUBLIC) out.emplace_back(ci, &ci->fields[i]);
    }
    for (uint32_t i = 0; i < ci->interface_count; ++i) {
        collect_public_fields(ci->interfaces[i], out);
    }
    if (ci->super_class) collect_public_fields(ci->super_class, out);
}

void collect_public_methods(const McjClassInfo* ci,
                            std::vector<std::pair<const McjClassInfo*, const McjMethodInfo*>>& out) {
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        const auto& m = ci->methods[i];
        if ((m.flags & MCJ_ACC_PUBLIC) && m.name[0] != '<') out.emplace_back(ci, &m);
    }
    if (ci->super_class) collect_public_methods(ci->super_class, out);
    for (uint32_t i = 0; i < ci->interface_count; ++i) {
        collect_public_methods(ci->interfaces[i], out);
    }
}

} // namespace

// ===========================================================================
// 1. java.lang.Class
// ===========================================================================
McjString* McjClass::j_toString() {
    if (!target) return mcj_str_from_utf8("class null");
    if (target->flags & MCJ_CLS_PRIMITIVE) return mcj_str_from_utf8(target->dot_name);
    if (target->flags & MCJ_ACC_INTERFACE) {
        return mcj_str_from_utf8(std::string("interface ") + target->dot_name);
    }
    return mcj_str_from_utf8(std::string("class ") + target->dot_name);
}

McjObj* rt_Class_forName(McjObj* name) {
    mcj_check_null(name);
    std::string dot = static_cast<McjString*>(name)->to_utf8();
    std::string internal = dot;
    for (char& c : internal) {
        if (c == '.') c = '/';
    }
    const McjClassInfo* ci = mcj_find_class_info_exact(internal.c_str());
    if (!ci) mcj_throw_cnfe(dot.c_str());
    return mcj_get_class_obj(ci);
}

McjObj* rt_Class_forName_ZCL(McjObj* name, int32_t /*init*/, McjObj* /*cl*/) {
    return rt_Class_forName(name);
}

McjObj* rt_Class_getName(McjObj* self) {
    return mcj_str_from_utf8(as_ci(self)->dot_name);
}

McjObj* rt_Class_getSimpleName(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if (ci->flags & MCJ_CLS_ARRAY) {
        std::string base = static_cast<McjString*>(rt_Class_getSimpleName(mcj_get_class_obj(ci->component_type)))->to_utf8();
        return mcj_str_from_utf8(base + "[]");
    }
    std::string_view n = ci->dot_name;
    size_t pos = n.find_last_of(".$");
    if (pos != std::string_view::npos) n = n.substr(pos + 1);
    return mcj_str_from_utf8(n);
}

McjObj* rt_Class_getCanonicalName(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if (ci->flags & MCJ_CLS_ARRAY) {
        McjObj* comp = rt_Class_getCanonicalName(mcj_get_class_obj(ci->component_type));
        if (!comp) return nullptr;
        return mcj_str_from_utf8(static_cast<McjString*>(comp)->to_utf8() + "[]");
    }
    std::string n = ci->dot_name;
    for (char& c : n) {
        if (c == '$') c = '.';
    }
    return mcj_str_from_utf8(n);
}

McjObj* rt_Class_getTypeName(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if (ci->flags & MCJ_CLS_ARRAY) {
        std::string base = static_cast<McjString*>(rt_Class_getTypeName(mcj_get_class_obj(ci->component_type)))->to_utf8();
        return mcj_str_from_utf8(base + "[]");
    }
    return mcj_str_from_utf8(ci->dot_name);
}

McjObj* rt_Class_getSuperclass(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if ((ci->flags & MCJ_ACC_INTERFACE) || (ci->flags & MCJ_CLS_PRIMITIVE) || !ci->super_class) {
        return nullptr;
    }
    return mcj_get_class_obj(ci->super_class);
}

McjObj* rt_Class_getInterfaces(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Class, static_cast<int32_t>(ci->interface_count));
    for (uint32_t i = 0; i < ci->interface_count; ++i) {
        arr->elems[i] = mcj_get_class_obj(ci->interfaces[i]);
    }
    return arr;
}

McjObj* rt_Class_getComponentType(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    return ci->component_type ? mcj_get_class_obj(ci->component_type) : nullptr;
}

int32_t rt_Class_isInterface(McjObj* self) { return (as_ci(self)->flags & MCJ_ACC_INTERFACE) ? 1 : 0; }
int32_t rt_Class_isArray(McjObj* self) { return (as_ci(self)->flags & MCJ_CLS_ARRAY) ? 1 : 0; }
int32_t rt_Class_isPrimitive(McjObj* self) { return (as_ci(self)->flags & MCJ_CLS_PRIMITIVE) ? 1 : 0; }
int32_t rt_Class_isEnum(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    return ((ci->flags & MCJ_ACC_ENUM) && ci->super_class == &MCJ_CLS_java_lang_Enum) ? 1 : 0;
}
int32_t rt_Class_isAnnotation(McjObj* self) { return (as_ci(self)->flags & MCJ_ACC_ANNOTATION) ? 1 : 0; }
int32_t rt_Class_isSynthetic(McjObj* self) { return (as_ci(self)->flags & MCJ_ACC_SYNTHETIC) ? 1 : 0; }
int32_t rt_Class_isInstance(McjObj* self, McjObj* obj) { return mcj_instanceof(obj, as_ci(self)); }
int32_t rt_Class_isAssignableFrom(McjObj* self, McjObj* cls) {
    return mcj_is_assignable_from(as_ci(self), as_ci(cls)) ? 1 : 0;
}
McjObj* rt_Class_cast(McjObj* self, McjObj* obj) { return mcj_checkcast(obj, as_ci(self)); }
McjObj* rt_Class_asSubclass(McjObj* self, McjObj* cls) {
    const McjClassInfo* me = as_ci(self);
    const McjClassInfo* target = as_ci(cls);
    if (!mcj_is_assignable_from(target, me)) mcj_throw_class_cast(me, target);
    return self;
}
int32_t rt_Class_getModifiers(McjObj* self) {
    return static_cast<int32_t>(as_ci(self)->flags & 0xFFFFu);
}

McjObj* rt_Class_newInstance(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if (!ci->new_instance_fn || (ci->flags & (MCJ_ACC_ABSTRACT | MCJ_ACC_INTERFACE))) {
        throw_ex(&MCJ_CLS_java_lang_InstantiationException, ci->dot_name);
    }
    McjObj* inst = ci->new_instance_fn();
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        const auto& m = ci->methods[i];
        if (m.invoke && std::strcmp(m.name, "<init>") == 0 && std::strcmp(m.desc, "()V") == 0) {
            m.invoke(inst, nullptr, 0);
            break;
        }
    }
    return inst;
}

McjObj* rt_Class_getResourceAsStream(McjObj* self, McjObj* name_obj) {
    const McjClassInfo* ci = as_ci(self);
    mcj_check_null(name_obj);
    std::string nm = static_cast<McjString*>(name_obj)->to_utf8();
    if (!nm.empty() && nm[0] == '/') {
        return lookup_resource_stream(nm);
    }
    std::string base = ci->name;
    size_t slash = base.rfind('/');
    if (slash != std::string::npos) {
        return lookup_resource_stream(base.substr(0, slash + 1) + nm);
    }
    return lookup_resource_stream(nm);
}

McjObj* rt_Class_getClassLoader(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if (ci->cls_id < MCJ_CID_USER_BASE) return nullptr;
    return rt_ClassLoader_getSystemClassLoader();
}

McjObj* rt_Class_getFields(McjObj* self) {
    std::vector<std::pair<const McjClassInfo*, const McjFieldInfo*>> fs;
    collect_public_fields(as_ci(self), fs);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Field, static_cast<int32_t>(fs.size()));
    for (size_t i = 0; i < fs.size(); ++i) {
        arr->elems[i] = mcj_alloc<McjReflectFieldObj>(fs[i].first, fs[i].second);
    }
    return arr;
}

McjObj* rt_Class_getDeclaredFields(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Field, static_cast<int32_t>(ci->field_count));
    for (uint32_t i = 0; i < ci->field_count; ++i) {
        arr->elems[i] = mcj_alloc<McjReflectFieldObj>(ci, &ci->fields[i]);
    }
    return arr;
}

McjObj* rt_Class_getField(McjObj* self, McjObj* name_obj) {
    mcj_check_null(name_obj);
    std::string nm = static_cast<McjString*>(name_obj)->to_utf8();
    std::vector<std::pair<const McjClassInfo*, const McjFieldInfo*>> fs;
    collect_public_fields(as_ci(self), fs);
    for (const auto& [owner, f] : fs) {
        if (nm == f->name) return mcj_alloc<McjReflectFieldObj>(owner, f);
    }
    throw_ex(&MCJ_CLS_java_lang_NoSuchFieldException, nm.c_str());
}

McjObj* rt_Class_getDeclaredField(McjObj* self, McjObj* name_obj) {
    const McjClassInfo* ci = as_ci(self);
    mcj_check_null(name_obj);
    std::string nm = static_cast<McjString*>(name_obj)->to_utf8();
    for (uint32_t i = 0; i < ci->field_count; ++i) {
        if (nm == ci->fields[i].name) return mcj_alloc<McjReflectFieldObj>(ci, &ci->fields[i]);
    }
    throw_ex(&MCJ_CLS_java_lang_NoSuchFieldException, nm.c_str());
}

McjObj* rt_Class_getMethods(McjObj* self) {
    std::vector<std::pair<const McjClassInfo*, const McjMethodInfo*>> ms;
    collect_public_methods(as_ci(self), ms);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Method, static_cast<int32_t>(ms.size()));
    for (size_t i = 0; i < ms.size(); ++i) {
        arr->elems[i] = mcj_alloc<McjReflectMethodObj>(ms[i].first, ms[i].second);
    }
    return arr;
}

McjObj* rt_Class_getDeclaredMethods(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    std::vector<const McjMethodInfo*> ms;
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        if (ci->methods[i].name[0] != '<') ms.push_back(&ci->methods[i]);
    }
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Method, static_cast<int32_t>(ms.size()));
    for (size_t i = 0; i < ms.size(); ++i) {
        arr->elems[i] = mcj_alloc<McjReflectMethodObj>(ci, ms[i]);
    }
    return arr;
}

McjObj* rt_Class_getMethod(McjObj* self, McjObj* name_obj, McjObj* param_types) {
    mcj_check_null(name_obj);
    std::string nm = static_cast<McjString*>(name_obj)->to_utf8();
    std::vector<std::pair<const McjClassInfo*, const McjMethodInfo*>> ms;
    collect_public_methods(as_ci(self), ms);
    for (const auto& [owner, m] : ms) {
        if (nm == m->name && params_match(m, param_types)) {
            return mcj_alloc<McjReflectMethodObj>(owner, m);
        }
    }
    throw_ex(&MCJ_CLS_java_lang_NoSuchMethodException, nm.c_str());
}

McjObj* rt_Class_getDeclaredMethod(McjObj* self, McjObj* name_obj, McjObj* param_types) {
    const McjClassInfo* ci = as_ci(self);
    mcj_check_null(name_obj);
    std::string nm = static_cast<McjString*>(name_obj)->to_utf8();
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        if (nm == ci->methods[i].name && params_match(&ci->methods[i], param_types)) {
            return mcj_alloc<McjReflectMethodObj>(ci, &ci->methods[i]);
        }
    }
    throw_ex(&MCJ_CLS_java_lang_NoSuchMethodException, nm.c_str());
}

int32_t rt_Class_desiredAssertionStatus(McjObj* /*self*/) { return 1; }

McjObj* rt_Class_getPackageName(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if (ci->flags & MCJ_CLS_ARRAY) return rt_Class_getPackageName(mcj_get_class_obj(ci->element_type));
    if (ci->flags & MCJ_CLS_PRIMITIVE) return mcj_str_from_utf8("java.lang");
    std::string_view n = ci->dot_name;
    size_t dot = n.rfind('.');
    if (dot == std::string_view::npos) return mcj_str_from_utf8("");
    return mcj_str_from_utf8(n.substr(0, dot));
}

// ===========================================================================
// 2. java.lang.ClassLoader
// ===========================================================================
McjObj* rt_ClassLoader_getSystemClassLoader() {
    static McjClassLoaderObj* cl = nullptr;
    if (!cl) cl = new McjClassLoaderObj();
    return cl;
}

McjObj* rt_ClassLoader_getResourceAsStream(McjObj* /*self*/, McjObj* name_obj) {
    mcj_check_null(name_obj);
    return lookup_resource_stream(static_cast<McjString*>(name_obj)->to_utf8());
}

McjObj* rt_ClassLoader_getSystemResourceAsStream(McjObj* name_obj) {
    return rt_ClassLoader_getResourceAsStream(nullptr, name_obj);
}

McjObj* rt_ClassLoader_loadClass(McjObj* /*self*/, McjObj* name_obj) {
    return rt_Class_forName(name_obj);
}

// ===========================================================================
// 3. java.lang.reflect.Array
// ===========================================================================
McjObj* rt_ReflectArray_newInstance_I(McjObj* comp_type, int32_t len) {
    const McjClassInfo* ci = as_ci(comp_type);
    if (ci->prim_kind == MCJ_PRIM_VOID) mcj_throw_iae("Cannot create void array");
    if (ci->flags & MCJ_CLS_PRIMITIVE) {
        return mcj_new_prim_array(prim_kind_to_atype(ci->prim_kind), len);
    }
    return mcj_new_obj_array(ci, len);
}

McjObj* rt_ReflectArray_newInstance_I_arr(McjObj* comp_type, McjObj* dims_obj) {
    const McjClassInfo* ci = as_ci(comp_type);
    auto* dims = static_cast<McjIntArray*>(mcj_check_null(dims_obj));
    if (dims->length <= 0 || dims->length > 255) mcj_throw_iae("Invalid dimensions");
    if (ci->prim_kind == MCJ_PRIM_VOID) mcj_throw_iae("Cannot create void array");
    const McjClassInfo* arr_cls = ci;
    for (int32_t i = 0; i < dims->length; ++i) arr_cls = mcj_array_class(arr_cls);
    return mcj_multianewarray(arr_cls, dims->elems.data(), dims->length);
}

int32_t rt_ReflectArray_getLength(McjObj* arr) { return mcj_array_length(arr); }

McjObj* rt_ReflectArray_get(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    if (!(arr->klass->flags & MCJ_CLS_ARRAY)) mcj_throw_iae("Argument is not an array");
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_Z: return rt_Boolean_valueOf_Z(mcj_baload(arr, idx));
        case MCJ_CID_ARR_B: return rt_Byte_valueOf_B(mcj_baload(arr, idx));
        case MCJ_CID_ARR_C: return rt_Character_valueOf(mcj_caload(arr, idx));
        case MCJ_CID_ARR_S: return rt_Short_valueOf_S(mcj_saload(arr, idx));
        case MCJ_CID_ARR_I: return rt_Integer_valueOf_I(mcj_iaload(arr, idx));
        case MCJ_CID_ARR_J: return rt_Long_valueOf_J(mcj_laload(arr, idx));
        case MCJ_CID_ARR_F: return rt_Float_valueOf_F(mcj_faload(arr, idx));
        case MCJ_CID_ARR_D: return rt_Double_valueOf_D(mcj_daload(arr, idx));
        default: return mcj_aaload(arr, idx);
    }
}

void rt_ReflectArray_set(McjObj* arr, int32_t idx, McjObj* val) {
    mcj_check_null(arr);
    if (!(arr->klass->flags & MCJ_CLS_ARRAY)) mcj_throw_iae("Argument is not an array");
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_Z: mcj_bastore(arr, idx, rt_Boolean_booleanValue(val)); break;
        case MCJ_CID_ARR_B: mcj_bastore(arr, idx, rt_Number_byteValue(val)); break;
        case MCJ_CID_ARR_C: mcj_castore(arr, idx, rt_Character_charValue(val)); break;
        case MCJ_CID_ARR_S: mcj_sastore(arr, idx, rt_Number_shortValue(val)); break;
        case MCJ_CID_ARR_I: mcj_iastore(arr, idx, rt_Number_intValue(val)); break;
        case MCJ_CID_ARR_J: mcj_lastore(arr, idx, rt_Number_longValue(val)); break;
        case MCJ_CID_ARR_F: mcj_fastore(arr, idx, rt_Number_floatValue(val)); break;
        case MCJ_CID_ARR_D: mcj_dastore(arr, idx, rt_Number_doubleValue(val)); break;
        default: mcj_aastore(arr, idx, val); break;
    }
}

int32_t rt_ReflectArray_getInt(McjObj* arr, int32_t idx) { return mcj_iaload(arr, idx); }
void rt_ReflectArray_setInt(McjObj* arr, int32_t idx, int32_t val) { mcj_iastore(arr, idx, val); }
int64_t rt_ReflectArray_getLong(McjObj* arr, int32_t idx) { return mcj_laload(arr, idx); }
void rt_ReflectArray_setLong(McjObj* arr, int32_t idx, int64_t val) { mcj_lastore(arr, idx, val); }
int32_t rt_ReflectArray_getBoolean(McjObj* arr, int32_t idx) { return mcj_baload(arr, idx) ? 1 : 0; }
void rt_ReflectArray_setBoolean(McjObj* arr, int32_t idx, int32_t val) { mcj_bastore(arr, idx, val ? 1 : 0); }
int32_t rt_ReflectArray_getByte(McjObj* arr, int32_t idx) { return mcj_baload(arr, idx); }
void rt_ReflectArray_setByte(McjObj* arr, int32_t idx, int32_t val) { mcj_bastore(arr, idx, val); }
int32_t rt_ReflectArray_getChar(McjObj* arr, int32_t idx) { return mcj_caload(arr, idx); }
void rt_ReflectArray_setChar(McjObj* arr, int32_t idx, int32_t val) { mcj_castore(arr, idx, val); }
int32_t rt_ReflectArray_getShort(McjObj* arr, int32_t idx) { return mcj_saload(arr, idx); }
void rt_ReflectArray_setShort(McjObj* arr, int32_t idx, int32_t val) { mcj_sastore(arr, idx, val); }
float rt_ReflectArray_getFloat(McjObj* arr, int32_t idx) { return mcj_faload(arr, idx); }
void rt_ReflectArray_setFloat(McjObj* arr, int32_t idx, float val) { mcj_fastore(arr, idx, val); }
double rt_ReflectArray_getDouble(McjObj* arr, int32_t idx) { return mcj_daload(arr, idx); }
void rt_ReflectArray_setDouble(McjObj* arr, int32_t idx, double val) { mcj_dastore(arr, idx, val); }

// ===========================================================================
// 4. java.lang.reflect.Modifier
// ===========================================================================
int32_t rt_Modifier_isPublic(int32_t m) { return (m & 0x0001) ? 1 : 0; }
int32_t rt_Modifier_isPrivate(int32_t m) { return (m & 0x0002) ? 1 : 0; }
int32_t rt_Modifier_isProtected(int32_t m) { return (m & 0x0004) ? 1 : 0; }
int32_t rt_Modifier_isStatic(int32_t m) { return (m & 0x0008) ? 1 : 0; }
int32_t rt_Modifier_isFinal(int32_t m) { return (m & 0x0010) ? 1 : 0; }
int32_t rt_Modifier_isSynchronized(int32_t m) { return (m & 0x0020) ? 1 : 0; }
int32_t rt_Modifier_isVolatile(int32_t m) { return (m & 0x0040) ? 1 : 0; }
int32_t rt_Modifier_isTransient(int32_t m) { return (m & 0x0080) ? 1 : 0; }
int32_t rt_Modifier_isNative(int32_t m) { return (m & 0x0100) ? 1 : 0; }
int32_t rt_Modifier_isInterface(int32_t m) { return (m & 0x0200) ? 1 : 0; }
int32_t rt_Modifier_isAbstract(int32_t m) { return (m & 0x0400) ? 1 : 0; }

McjObj* rt_Modifier_toString(int32_t m) {
    static const std::pair<int32_t, const char*> BITS[] = {
        {0x0001, "public"}, {0x0004, "protected"}, {0x0002, "private"},
        {0x0400, "abstract"}, {0x0008, "static"}, {0x0010, "final"},
        {0x0080, "transient"}, {0x0040, "volatile"}, {0x0020, "synchronized"},
        {0x0100, "native"}, {0x0800, "strictfp"}, {0x0200, "interface"}
    };
    std::string out;
    for (auto [bit, label] : BITS) {
        if (m & bit) {
            if (!out.empty()) out.push_back(' ');
            out += label;
        }
    }
    return mcj_str_from_utf8(out);
}

// ===========================================================================
// 5. java.lang.reflect.Field & Method
// ===========================================================================
McjObj* rt_Field_getName(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjReflectFieldObj*>(mcj_check_null(self))->info->name);
}
int32_t rt_Field_getModifiers(McjObj* self) {
    return static_cast<int32_t>(static_cast<McjReflectFieldObj*>(mcj_check_null(self))->info->flags & 0xFFFFu);
}
McjObj* rt_Field_getType(McjObj* self) {
    const char* p = static_cast<McjReflectFieldObj*>(mcj_check_null(self))->info->desc;
    const McjClassInfo* ci = parse_type_desc(p);
    return ci ? mcj_get_class_obj(ci) : nullptr;
}
McjObj* rt_Field_getDeclaringClass(McjObj* self) {
    return mcj_get_class_obj(static_cast<McjReflectFieldObj*>(mcj_check_null(self))->owner);
}
void rt_Field_setAccessible(McjObj* self, int32_t flag) {
    static_cast<McjReflectFieldObj*>(mcj_check_null(self))->accessible = (flag != 0);
}
McjObj* rt_Field_get(McjObj* self, McjObj* obj) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    void* ptr = resolve_field_ptr(rf, obj);
    if (!ptr) return nullptr;
    switch (rf->info->desc[0]) {
        case 'Z': return rt_Boolean_valueOf_Z(*reinterpret_cast<const int32_t*>(ptr));
        case 'B': return rt_Byte_valueOf_B(*reinterpret_cast<const int8_t*>(ptr));
        case 'C': return rt_Character_valueOf(*reinterpret_cast<const uint16_t*>(ptr));
        case 'S': return rt_Short_valueOf_S(*reinterpret_cast<const int16_t*>(ptr));
        case 'I': return rt_Integer_valueOf_I(*reinterpret_cast<const int32_t*>(ptr));
        case 'J': return rt_Long_valueOf_J(*reinterpret_cast<const int64_t*>(ptr));
        case 'F': return rt_Float_valueOf_F(*reinterpret_cast<const float*>(ptr));
        case 'D': return rt_Double_valueOf_D(*reinterpret_cast<const double*>(ptr));
        default: return *reinterpret_cast<McjObj* const*>(ptr);
    }
}
void rt_Field_set(McjObj* self, McjObj* obj, McjObj* val) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    void* ptr = resolve_field_ptr(rf, obj);
    if (!ptr) return;
    switch (rf->info->desc[0]) {
        case 'Z': *reinterpret_cast<int32_t*>(ptr) = rt_Boolean_booleanValue(val); break;
        case 'B': *reinterpret_cast<int8_t*>(ptr) = static_cast<int8_t>(rt_Number_byteValue(val)); break;
        case 'C': *reinterpret_cast<uint16_t*>(ptr) = static_cast<uint16_t>(rt_Character_charValue(val)); break;
        case 'S': *reinterpret_cast<int16_t*>(ptr) = static_cast<int16_t>(rt_Number_shortValue(val)); break;
        case 'I': *reinterpret_cast<int32_t*>(ptr) = rt_Number_intValue(val); break;
        case 'J': *reinterpret_cast<int64_t*>(ptr) = rt_Number_longValue(val); break;
        case 'F': *reinterpret_cast<float*>(ptr) = rt_Number_floatValue(val); break;
        case 'D': *reinterpret_cast<double*>(ptr) = rt_Number_doubleValue(val); break;
        default: *reinterpret_cast<McjObj**>(ptr) = val; break;
    }
}
int32_t rt_Field_getInt(McjObj* self, McjObj* obj) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    void* ptr = resolve_field_ptr(rf, obj);
    if (!ptr) return 0;
    return *reinterpret_cast<const int32_t*>(ptr);
}
void rt_Field_setInt(McjObj* self, McjObj* obj, int32_t val) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    void* ptr = resolve_field_ptr(rf, obj);
    if (!ptr) return;
    *reinterpret_cast<int32_t*>(ptr) = val;
}

McjObj* rt_Method_getName(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjReflectMethodObj*>(mcj_check_null(self))->info->name);
}
int32_t rt_Method_getModifiers(McjObj* self) {
    return static_cast<int32_t>(static_cast<McjReflectMethodObj*>(mcj_check_null(self))->info->flags & 0xFFFFu);
}
McjObj* rt_Method_getReturnType(McjObj* self) {
    std::vector<const McjClassInfo*> params;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(static_cast<McjReflectMethodObj*>(mcj_check_null(self))->info->desc, params, ret);
    return ret ? mcj_get_class_obj(ret) : nullptr;
}
McjObj* rt_Method_getParameterTypes(McjObj* self) {
    std::vector<const McjClassInfo*> params;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(static_cast<McjReflectMethodObj*>(mcj_check_null(self))->info->desc, params, ret);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Class, static_cast<int32_t>(params.size()));
    for (size_t i = 0; i < params.size(); ++i) {
        arr->elems[i] = params[i] ? mcj_get_class_obj(params[i]) : nullptr;
    }
    return arr;
}
McjObj* rt_Method_getDeclaringClass(McjObj* self) {
    return mcj_get_class_obj(static_cast<McjReflectMethodObj*>(mcj_check_null(self))->owner);
}
void rt_Method_setAccessible(McjObj* self, int32_t flag) {
    static_cast<McjReflectMethodObj*>(mcj_check_null(self))->accessible = (flag != 0);
}

static std::vector<char> parse_param_type_chars(const char* desc, char& ret_char) {
    std::vector<char> out;
    ret_char = 'V';
    if (!desc || *desc != '(') return out;
    const char* p = desc + 1;
    while (*p && *p != ')') {
        char c = *p++;
        if (c == 'L') {
            out.push_back('L');
            while (*p && *p != ';') ++p;
            if (*p == ';') ++p;
        } else if (c == '[') {
            out.push_back('[');
            while (*p == '[') ++p;
            if (*p == 'L') {
                while (*p && *p != ';') ++p;
                if (*p == ';') ++p;
            } else if (*p) {
                ++p;
            }
        } else {
            out.push_back(c);
        }
    }
    if (*p == ')') ++p;
    if (*p) ret_char = *p;
    return out;
}

McjObj* rt_Method_invoke(McjObj* self, McjObj* obj, McjObj* args_obj) {
    auto* rm = static_cast<McjReflectMethodObj*>(mcj_check_null(self));
    if (!rm->info->invoke) mcj_throw_uoe("Method has no AOT invoke trampoline");
    bool is_static = (rm->info->flags & MCJ_ACC_STATIC) != 0;
    if (!is_static) mcj_check_null(obj);

    char ret_c = 'V';
    auto pchars = parse_param_type_chars(rm->info->desc, ret_c);
    auto* args_arr = static_cast<McjObjArray*>(args_obj);
    int32_t argc = args_arr ? args_arr->length : 0;
    if (static_cast<size_t>(argc) != pchars.size()) {
        mcj_throw_iae("wrong number of arguments");
    }
    std::vector<McjSlot> slots(static_cast<size_t>(argc));
    for (int32_t i = 0; i < argc; ++i) {
        slots[static_cast<size_t>(i)] = unbox_to_slot(args_arr->elems[static_cast<size_t>(i)],
                                                      pchars[static_cast<size_t>(i)]);
    }
    try {
        McjSlot res = rm->info->invoke(is_static ? nullptr : obj,
                                       slots.empty() ? nullptr : slots.data(), argc);
        return box_from_slot(res, ret_c);
    } catch (McjObj* ex) {
        McjObj* ite = mcj_new_InvocationTargetException();
        rt_InvocationTargetException_init_T(ite, ex);
        mcj_throw(ite);
    }
}

// ===========================================================================
// 6. java.lang.invoke.MethodType & MethodHandle
// ===========================================================================
McjObj* mcj_make_method_type(const char* desc) {
    return mcj_alloc<McjMethodTypeObj>(desc ? desc : "()V");
}

McjObj* mcj_make_method_handle(uint8_t ref_kind, const char* owner, const char* name,
                               const char* desc, McjTrampolineFn fn) {
    return mcj_alloc<McjMethodHandleObj>(ref_kind, owner ? owner : "", name ? name : "",
                                         desc ? desc : "()V", fn);
}

McjObj* rt_MethodType_toMethodDescriptorString(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjMethodTypeObj*>(mcj_check_null(self))->desc);
}

McjObj* rt_MethodHandle_type(McjObj* self) {
    auto* mh = static_cast<McjMethodHandleObj*>(mcj_check_null(self));
    return mcj_make_method_type(mh->desc.c_str());
}

McjObj* rt_MethodHandle_invokeWithArguments(McjObj* self, McjObj* args_obj) {
    auto* mh = static_cast<McjMethodHandleObj*>(mcj_check_null(self));
    if (!mh->fn) mcj_throw_uoe("MethodHandle has no trampoline");
    char ret_c = 'V';
    auto pchars = parse_param_type_chars(mh->desc.c_str(), ret_c);
    auto* args_arr = static_cast<McjObjArray*>(args_obj);
    int32_t argc = args_arr ? args_arr->length : 0;
    bool has_receiver = (mh->ref_kind != 6 /* REF_invokeStatic */ &&
                         mh->ref_kind != 2 /* REF_getStatic */ &&
                         mh->ref_kind != 4 /* REF_putStatic */);
    McjObj* recv = nullptr;
    int32_t start = 0;
    if (has_receiver && argc > 0 && static_cast<size_t>(argc) == pchars.size() + 1) {
        recv = args_arr->elems[0];
        start = 1;
    }
    int32_t pass_n = argc - start;
    if (static_cast<size_t>(pass_n) != pchars.size()) {
        mcj_throw_iae("wrong number of arguments");
    }
    std::vector<McjSlot> slots(static_cast<size_t>(pass_n));
    for (int32_t i = 0; i < pass_n; ++i) {
        slots[static_cast<size_t>(i)] = unbox_to_slot(args_arr->elems[static_cast<size_t>(start + i)],
                                                      pchars[static_cast<size_t>(i)]);
    }
    McjSlot res = mh->fn(recv, slots.empty() ? nullptr : slots.data(), pass_n);
    return box_from_slot(res, ret_c);
}
