#include "mcj_rt.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#ifdef MCJ_PROXY
#include <map>
#endif
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

const McjClassInfo* mcj_find_class_info_exact(const char* name);
#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
bool mcj_plugin_services(McjObj* cl, const std::string& path, std::string& text);
#endif
#ifdef MCJ_PROXY
McjTrampolineFn mcj_proxy_lookup(const McjClassInfo* ci, const char* name, const char* desc);
#endif

namespace mcj_rt_internal {
struct ResourceStore {
    std::mutex mu;
    std::unordered_map<std::string, std::pair<const uint8_t*, size_t>> entries;
};
ResourceStore& resource_store();
McjObj* make_resource_url(const std::string& resource_path);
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
    McjGcKeep k_arr(arr);
    McjObj* bais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(bais, arr);
    return bais;
}

bool is_url_classloader(McjObj* obj) {
    return obj && obj->klass && mcj_is_assignable_from(&MCJ_CLS_java_net_URLClassLoader, obj->klass);
}

bool is_safe_relative_resource(std::string_view key) {
    if (key.empty() || key.find('\0') != std::string_view::npos) return false;
    size_t pos = 0;
    while (pos < key.size()) {
        size_t slash = key.find('/', pos);
        std::string_view seg = (slash == std::string_view::npos)
            ? key.substr(pos)
            : key.substr(pos, slash - pos);
        if (seg == "..") return false;
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return true;
}

McjObj* make_url_from_spec(const std::string& spec) {
    McjObj* s = mcj_str_from_utf8(spec);
    McjGcKeep k_s(s);
    McjObj* uri = rt_URI_create(s);
    McjGcKeep k_uri(uri);
    return rt_URI_toURL(uri);
}

McjObj* read_file_as_bais(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    if (!in) return nullptr;
    std::streamoff end_pos = in.tellg();
    if (end_pos < 0 || static_cast<uint64_t>(end_pos) > static_cast<uint64_t>(INT32_MAX)) return nullptr;
    size_t sz = static_cast<size_t>(end_pos);
    in.seekg(0, std::ios::beg);
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(sz)));
    if (sz > 0) {
        in.read(reinterpret_cast<char*>(arr->elems.data()), static_cast<std::streamsize>(sz));
        if (!in || static_cast<size_t>(in.gcount()) != sz) return nullptr;
    }
    McjGcKeep k_arr(arr);
    McjObj* bais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(bais, arr);
    return bais;
}

// Search URLClassLoader (and any parent URLClassLoaders in parent-first order)
// for a resource before falling back to embedded host resources.
McjObj* lookup_url_classloader_resource(McjObj* self, const std::string& raw_path, bool as_stream,
                                        McjObj* all_urls = nullptr) {
    if (!is_url_classloader(self)) return nullptr;
    McjGcKeep k_self(self);
    std::string key = raw_path;
    while (!key.empty() && key[0] == '/') key.erase(key.begin());
    if (key.empty() || key.find('\0') != std::string::npos) return nullptr;

    std::vector<McjObj*> chain;
    chain.push_back(self);
#ifdef MCJ_PLUGIN_HOST
    for (McjObj* cur = self; cur; ) {
        auto* ucl = dynamic_cast<McjUrlClassLoaderObj*>(cur);
        if (!ucl || !ucl->parent) break;
        McjObj* par = ucl->parent;
        if (std::find(chain.begin(), chain.end(), par) != chain.end()) break;
        chain.push_back(par);
        cur = par;
    }
    std::reverse(chain.begin(), chain.end());
#endif

    namespace fs = std::filesystem;
    for (McjObj* loader : chain) {
        if (!is_url_classloader(loader)) continue;
        McjGcKeep k_loader(loader);
#ifdef MCJ_PLUGIN_HOST
        if (auto* ucl = dynamic_cast<McjUrlClassLoaderObj*>(loader); ucl && ucl->closed.load()) {
            continue;
        }
#endif
        McjObj* urls_obj = nullptr;
        try {
            urls_obj = rt_URLClassLoader_getURLs(loader);
        } catch (...) {
            continue;
        }
        if (!urls_obj) continue;
        McjGcKeep k_urls(urls_obj);
        auto* urls = static_cast<McjObjArray*>(urls_obj);
        for (size_t i = 0; i < urls->elems.size(); ++i) {
            McjObj* elem = urls->elems[i];
            if (!elem) continue;
            McjGcKeep k_elem(elem);
            std::string prot;
            std::string path;
            try {
                McjObj* ps = rt_URL_getProtocol(elem);
                if (!ps) continue;
                McjGcKeep k_ps(ps);
                prot = static_cast<McjString*>(ps)->to_utf8();
                if (prot != "file") continue;
                McjObj* pth = rt_URL_getPath(elem);
                if (!pth) continue;
                McjGcKeep k_pth(pth);
                path = static_cast<McjString*>(pth)->to_utf8();
            } catch (...) {
                continue;
            }
            if (path.empty() || path.find('\0') != std::string::npos) continue;

            std::error_code ec;
            fs::file_status st = fs::status(path, ec);
            if (ec) continue;

            if (fs::is_directory(st)) {
                if (!is_safe_relative_resource(key)) continue;
                fs::path target = (fs::path(path) / key).lexically_normal();
                if (!fs::is_regular_file(target, ec)) continue;
                if (as_stream) {
                    if (McjObj* is = read_file_as_bais(target)) return is;
                } else {
                    fs::path abs_p = fs::absolute(target, ec);
                    std::string s = ec ? target.string() : abs_p.string();
                    try {
                        auto* url = make_url_from_spec("file://" + s);
                        if (!all_urls) return url;
                        rt_Collection_add(all_urls, url);
                    } catch (...) {
                        continue;
                    }
                }
            } else if (fs::is_regular_file(st)) {
                try {
                    McjObj* zip = mcj_new_ZipFile();
                    McjGcKeep k_zip(zip);
                    McjObj* pstr = mcj_str_from_utf8(path);
                    McjGcKeep k_pstr(pstr);
                    rt_ZipFile_init_S(zip, pstr);
                    struct CloseZip {
                        McjObj* z;
                        ~CloseZip() {
                            try { rt_ZipFile_close(z); } catch (...) {}
                        }
                    } close_guard{zip};
                    McjObj* kstr = mcj_str_from_utf8(key);
                    McjGcKeep k_kstr(kstr);
                    McjObj* entry = rt_ZipFile_getEntry(zip, kstr);
                    if (!entry) continue;
                    McjGcKeep k_entry(entry);
                    if (as_stream) {
                        if (McjObj* is = rt_ZipFile_getInputStream(zip, entry)) return is;
                    } else {
                        fs::path abs_p = fs::absolute(path, ec);
                        std::string s = ec ? path : abs_p.string();
                        auto* url = make_url_from_spec("jar:file://" + s + "!/" + key);
                        if (!all_urls) return url;
                        rt_Collection_add(all_urls, url);
                    }
                } catch (...) {
                    continue;
                }
            }
        }
    }
    return nullptr;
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
    bool j_equals(McjObj* o) override {
        auto* r = dynamic_cast<McjReflectFieldObj*>(o);
        return r && owner == r->owner && info == r->info;
    }
    int32_t j_hashCode() override {
        uintptr_t h = reinterpret_cast<uintptr_t>(owner) ^ (reinterpret_cast<uintptr_t>(info) * 31u);
        return static_cast<int32_t>(h ^ (h >> 32));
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
    bool j_equals(McjObj* o) override {
        auto* r = dynamic_cast<McjReflectMethodObj*>(o);
        return r && owner == r->owner && info == r->info;
    }
    int32_t j_hashCode() override {
        uintptr_t h = reinterpret_cast<uintptr_t>(owner) ^ (reinterpret_cast<uintptr_t>(info) * 31u);
        return static_cast<int32_t>(h ^ (h >> 32));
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
    if (rf->info->offset == 0) {
        mcj_throw_uoe("Reflective instance field offset unavailable (AOT emitted offset=0)");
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

#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
static McjObj* registered_class(McjObj* name) {
#else
McjObj* rt_Class_forName(McjObj* name) {
#endif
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

#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
McjObj* rt_Class_forName(McjObj* name) {
    return rt_Class_forName_ZCL(name, 1, nullptr);
}

McjObj* rt_Class_forName_ZCL(McjObj* name, int32_t init, McjObj* cl) {
    auto* cls = rt_ClassLoader_loadClass(cl, name);
    if (init) {
        // Generated <clinit> trampolines run the thread-safe one-time guard.
        auto* ci = as_ci(cls);
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && !std::strcmp(m.name, "<clinit>") && !std::strcmp(m.desc, "()V")) {
                m.invoke(nullptr, nullptr, 0);
                break;
            }
        }
    }
    return cls;
}
#else
McjObj* rt_Class_forName_ZCL(McjObj* name, int32_t /*init*/, McjObj* /*cl*/) {
    return rt_Class_forName(name);
}
#endif

McjObj* rt_Class_forName_MS(McjObj* mod, McjObj* name) {
    mcj_check_null(mod);
    mcj_check_null(name);
    std::string internal = static_cast<McjString*>(name)->to_utf8();
    if (internal.empty() || internal[0] == '[' || internal.find('/') != std::string::npos) {
        return nullptr;
    }
    for (char& c : internal) {
        if (c == '.') c = '/';
    }
    const McjClassInfo* ci = mcj_find_class_info_exact(internal.c_str());
    if (!ci) return nullptr;
    return mcj_get_class_obj(ci);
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
static int classify_nested_class(const McjClassInfo* ci, std::string* outer_out = nullptr) {
    // 0=top-level, 1=anonymous, 2=local, 3=member
    if (!ci || !ci->name || ci->array_dims > 0 || ci->prim_kind != MCJ_PRIM_REF) return 0;
    std::string_view sv(ci->name);
    size_t pos = sv.rfind('$');
    if (pos == std::string_view::npos || pos == 0 || pos + 1 >= sv.size()) return 0;
    if (outer_out) *outer_out = std::string(sv.substr(0, pos));
    std::string_view suf = sv.substr(pos + 1);
    if (suf[0] >= '0' && suf[0] <= '9') {
        for (char c : suf) {
            if (c < '0' || c > '9') return 2; // local (e.g. Foo$1Local)
        }
        return 1; // anonymous (e.g. Foo$1)
    }
    return 3; // member (e.g. Foo$Bar)
}
int32_t rt_Class_isAnonymousClass(McjObj* self) { return classify_nested_class(as_ci(self)) == 1 ? 1 : 0; }
int32_t rt_Class_isLocalClass(McjObj* self) { return classify_nested_class(as_ci(self)) == 2 ? 1 : 0; }
int32_t rt_Class_isMemberClass(McjObj* self) { return classify_nested_class(as_ci(self)) == 3 ? 1 : 0; }
McjObj* rt_Class_getEnclosingClass(McjObj* self) {
    std::string outer;
    if (classify_nested_class(as_ci(self), &outer) == 0) return nullptr;
    const McjClassInfo* oci = mcj_find_class_info_exact(outer.c_str());
    return oci ? mcj_get_class_obj(oci) : nullptr;
}
McjObj* rt_Class_getDeclaringClass(McjObj* self) {
    std::string outer;
    if (classify_nested_class(as_ci(self), &outer) != 3) return nullptr;
    const McjClassInfo* oci = mcj_find_class_info_exact(outer.c_str());
    return oci ? mcj_get_class_obj(oci) : nullptr;
}
McjObj* rt_Method_getExceptionTypes(McjObj* self) {
    mcj_check_null(self);
    return mcj_new_obj_array(&MCJ_CLS_java_lang_Class, 0);
}
McjObj* rt_Type_getTypeName(McjObj* self) {
    mcj_check_null(self);
    if (auto* c = dynamic_cast<McjClass*>(self)) {
        return mcj_str_from_utf8(c->target && c->target->dot_name ? c->target->dot_name : "");
    }
    return self->j_toString();
}
static McjObj* lookup_resource_url(const std::string& raw) {
    std::string p = raw;
    while (!p.empty() && p[0] == '/') p.erase(p.begin());
    auto& st = mcj_rt_internal::resource_store();
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.entries.find(p) == st.entries.end()) return nullptr;
    return mcj_rt_internal::make_resource_url(p);
}
McjObj* rt_Class_getResource(McjObj* self, McjObj* name_obj) {
    const McjClassInfo* ci = as_ci(self);
    std::string nm = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    if (!nm.empty() && nm[0] == '/') return lookup_resource_url(nm);
    std::string base = ci->name ? ci->name : "";
    size_t slash = base.rfind('/');
    return lookup_resource_url((slash != std::string::npos ? base.substr(0, slash + 1) : "") + nm);
}
McjObj* rt_ClassLoader_getResource(McjObj* self, McjObj* name_obj) {
    mcj_check_null(self);
    std::string nm = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    if (McjObj* url = lookup_url_classloader_resource(self, nm, /*as_stream=*/false)) {
        return url;
    }
    return lookup_resource_url(nm);
}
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
    const McjClassInfo* ci = as_ci(self);
    uint32_t m = ci->flags & 0xFFFFu;
    if (ci->flags & MCJ_CLS_ARRAY) {
        // JLS/JVMS: array class modifiers are (component element public/protected/private) | FINAL | ABSTRACT
        uint32_t elem_vis = ci->element_type ? (ci->element_type->flags & (MCJ_ACC_PUBLIC | MCJ_ACC_PROTECTED | MCJ_ACC_PRIVATE)) : MCJ_ACC_PUBLIC;
        m = elem_vis | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT;
    } else if (ci->flags & MCJ_CLS_PRIMITIVE) {
        m = MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT;
    }
    return static_cast<int32_t>(m);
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

#ifdef MCJ_PROXY
namespace {
bool is_proxy(const McjClassInfo* ci) {
    return ci->cls_id >= (1 << 30) && ci->super_class == &MCJ_CLS_java_lang_reflect_Proxy;
}
McjObj* proxy_loader(const McjClassInfo* ci);
} // namespace
#endif

McjObj* rt_Class_getClassLoader(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
#ifdef MCJ_PROXY
    if (is_proxy(ci)) return proxy_loader(ci);
#endif
    if (ci->cls_id < MCJ_CID_USER_BASE) return nullptr;
#ifdef MCJ_PLUGIN_HOST
    if (auto* loader = mcj_plugin_defining_loader(ci)) return loader;
#endif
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

int32_t rt_Class_desiredAssertionStatus(McjObj* /*self*/) {
    static const int32_t enabled = []() -> int32_t {
        const char* e = std::getenv("MCJ_ENABLE_ASSERTIONS");
        return (e && e[0] == '1') ? 1 : 0;
    }();
    return enabled;
}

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

McjObj* rt_ClassLoader_getResources(McjObj* self, McjObj* name_obj) {
    McjGcKeep keep_loader(mcj_check_null(self));
    auto name = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    auto* urls = mcj_new_ArrayList();
    McjGcKeep keep_urls(urls);
    lookup_url_classloader_resource(self, name, false, urls);
    if (static_cast<McjListBase*>(urls)->items.empty()) {
        if (auto* url = lookup_resource_url(name)) rt_Collection_add(urls, url);
    }
    return mcj_wrap_enumeration(rt_Iterable_iterator(urls));
}

namespace {
// Iteration uses the existing instance cache. A stream must discover provider
// *types* before construction: an injector may choose a non-default constructor.
struct McjServiceDiscovery final : McjListBase {
    McjObj *service, *loader, *instances = nullptr;
    McjServiceDiscovery(McjObj* s, McjObj* cl)
        : McjListBase(&MCJ_CLS_java_util_ServiceLoader), service(s), loader(cl) {}
    McjObj* j_iterator() override {
        McjGcKeep keep(this);
        if (!instances) instances = rt_ServiceLoader_load_2(service, loader);
        return rt_Iterable_iterator(instances);
    }
    void mcj_trace(McjGcVisitor& v) override {
        McjListBase::mcj_trace(v);
        v.visit(service); v.visit(loader); v.visit(instances);
    }
};

struct McjServiceProvider final : McjObj {
    const McjClassInfo* type;
    explicit McjServiceProvider(const McjClassInfo* ci) : McjObj(&MCJ_CLS_java_util_ServiceLoader_Provider), type(ci) {}
    McjObj* j_get() override {
        auto* cls = mcj_get_class_obj(type);
        McjGcKeep keep_cls(cls);
        auto* ctor = rt_Class_getDeclaredConstructor(cls, nullptr);
        McjGcKeep keep_ctor(ctor);
        return rt_Constructor_newInstance(ctor, nullptr);
    }
};
} // namespace

McjObj* rt_ServiceLoader_discover_CL(McjObj* service, McjObj* loader) {
    McjGcKeep keep_service(mcj_check_null(service)), keep_loader(loader);
    return mcj_alloc<McjServiceDiscovery>(service, loader);
}
McjObj* rt_ServiceLoader_discover(McjObj* service) {
    return rt_ServiceLoader_discover_CL(service, nullptr);
}
// A sealed executable has one flat service registry, not distinct JPMS layers.
McjObj* rt_ServiceLoader_load_layer(McjObj* /*layer*/, McjObj* service) {
    return rt_ServiceLoader_discover(service);
}
McjObj* rt_ServiceLoader_findFirst(McjObj* self) {
    auto* it = rt_Iterable_iterator(self);
    McjGcKeep keep(it);
    return rt_Optional_ofNullable(rt_Iterator_hasNext(it) ? rt_Iterator_next(it) : nullptr);
}
McjObj* rt_ServiceProvider_type(McjObj* self) {
    return mcj_get_class_obj(static_cast<McjServiceProvider*>(mcj_check_null(self))->type);
}
McjObj* rt_ServiceLoader_stream(McjObj* self) {
    McjGcKeep keep(mcj_check_null(self));
    auto* services = static_cast<McjServiceDiscovery*>(self);
    std::string path = std::string("META-INF/services/") + as_ci(services->service)->dot_name;
    std::string text;
#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
    if (!mcj_plugin_services(services->loader, path, text))
#endif
    {
        auto& store = mcj_rt_internal::resource_store();
        std::lock_guard<std::mutex> lk(store.mu);
        auto it = store.entries.find(path);
        if (it != store.entries.end() && it->second.second)
            text.assign(reinterpret_cast<const char*>(it->second.first), it->second.second);
    }
    auto* providers = mcj_new_ArrayList();
    McjGcKeep keep_providers(providers);
    std::istringstream lines(text);
    std::unordered_set<std::string> seen;
    for (std::string name; std::getline(lines, name); ) {
        if (auto end = name.find_first_of("#\r"); end != std::string::npos) name.resize(end);
        auto first = name.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        name = name.substr(first, name.find_last_not_of(" \t") - first + 1);
        if (!seen.insert(name).second) continue;
        auto* cls = rt_Class_forName_ZCL(mcj_str_from_utf8(name), 0, services->loader);
        if (rt_Class_isAssignableFrom(services->service, cls)) {
            auto* provider = mcj_alloc<McjServiceProvider>(as_ci(cls));
            McjGcKeep keep_provider(provider);
            rt_Collection_add(providers, provider);
        }
    }
    return rt_Collection_stream(providers);
}

McjObj* rt_ClassLoader_getResourceAsStream(McjObj* self, McjObj* name_obj) {
    std::string nm = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    if (self) {
        if (McjObj* is = lookup_url_classloader_resource(self, nm, /*as_stream=*/true)) {
            return is;
        }
    }
    return lookup_resource_stream(nm);
}

McjObj* rt_ClassLoader_getSystemResourceAsStream(McjObj* name_obj) {
    return rt_ClassLoader_getResourceAsStream(nullptr, name_obj);
}

#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
McjObj* rt_ClassLoader_loadClass(McjObj* self, McjObj* name_obj) {
#ifdef MCJ_PLUGIN_HOST
    if (dynamic_cast<McjUrlClassLoaderObj*>(self) || mcj_has_plugin_classes(self))
#else
    if (self && self->klass == &MCJ_CLS_java_net_URLClassLoader)
#endif
        return rt_URLClassLoader_loadClass(self, name_obj);
    return registered_class(name_obj);
}
#else
McjObj* rt_ClassLoader_loadClass(McjObj* /*self*/, McjObj* name_obj) {
    return rt_Class_forName(name_obj);
}
#endif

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
    int32_t cid = arr->klass->cls_id;
    if (cid >= MCJ_CID_ARR_Z && cid <= MCJ_CID_ARR_D) {
        if (!val) mcj_throw_iae("Attempt to set null into primitive array");
        switch (val->klass->cls_id) {
            case MCJ_CID_BOOLEAN: rt_ReflectArray_setBoolean(arr, idx, static_cast<McjBoxBool*>(val)->value); return;
            case MCJ_CID_BYTE:    rt_ReflectArray_setByte(arr, idx, static_cast<McjBoxByte*>(val)->value); return;
            case MCJ_CID_CHARACTER: rt_ReflectArray_setChar(arr, idx, static_cast<McjBoxChar*>(val)->value); return;
            case MCJ_CID_SHORT:   rt_ReflectArray_setShort(arr, idx, static_cast<McjBoxShort*>(val)->value); return;
            case MCJ_CID_INTEGER: rt_ReflectArray_setInt(arr, idx, static_cast<McjBoxInt*>(val)->value); return;
            case MCJ_CID_LONG:    rt_ReflectArray_setLong(arr, idx, static_cast<McjBoxLong*>(val)->value); return;
            case MCJ_CID_FLOAT:   rt_ReflectArray_setFloat(arr, idx, static_cast<McjBoxFloat*>(val)->value); return;
            case MCJ_CID_DOUBLE:  rt_ReflectArray_setDouble(arr, idx, static_cast<McjBoxDouble*>(val)->value); return;
            default: mcj_throw_iae("argument type mismatch");
        }
    }
    if (val && !mcj_is_assignable_from(arr->klass->component_type, val->klass)) {
        mcj_throw_iae("argument type mismatch");
    }
    mcj_aastore(arr, idx, val);
}

int32_t rt_ReflectArray_getBoolean(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    if (arr->klass->cls_id != MCJ_CID_ARR_Z) mcj_throw_iae("argument type mismatch");
    return mcj_baload(arr, idx) ? 1 : 0;
}
void rt_ReflectArray_setBoolean(McjObj* arr, int32_t idx, int32_t val) {
    mcj_check_null(arr);
    if (arr->klass->cls_id != MCJ_CID_ARR_Z) mcj_throw_iae("argument type mismatch");
    mcj_bastore(arr, idx, val ? 1 : 0);
}
int32_t rt_ReflectArray_getByte(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    if (arr->klass->cls_id != MCJ_CID_ARR_B) mcj_throw_iae("argument type mismatch");
    return mcj_baload(arr, idx);
}
void rt_ReflectArray_setByte(McjObj* arr, int32_t idx, int32_t val) {
    mcj_check_null(arr);
    int8_t b = static_cast<int8_t>(val);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_B: mcj_bastore(arr, idx, b); break;
        case MCJ_CID_ARR_S: mcj_sastore(arr, idx, b); break;
        case MCJ_CID_ARR_I: mcj_iastore(arr, idx, b); break;
        case MCJ_CID_ARR_J: mcj_lastore(arr, idx, b); break;
        case MCJ_CID_ARR_F: mcj_fastore(arr, idx, static_cast<float>(b)); break;
        case MCJ_CID_ARR_D: mcj_dastore(arr, idx, static_cast<double>(b)); break;
        default: mcj_throw_iae("argument type mismatch");
    }
}
int32_t rt_ReflectArray_getChar(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    if (arr->klass->cls_id != MCJ_CID_ARR_C) mcj_throw_iae("argument type mismatch");
    return mcj_caload(arr, idx);
}
void rt_ReflectArray_setChar(McjObj* arr, int32_t idx, int32_t val) {
    mcj_check_null(arr);
    uint16_t c = static_cast<uint16_t>(val);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_C: mcj_castore(arr, idx, c); break;
        case MCJ_CID_ARR_I: mcj_iastore(arr, idx, c); break;
        case MCJ_CID_ARR_J: mcj_lastore(arr, idx, c); break;
        case MCJ_CID_ARR_F: mcj_fastore(arr, idx, static_cast<float>(c)); break;
        case MCJ_CID_ARR_D: mcj_dastore(arr, idx, static_cast<double>(c)); break;
        default: mcj_throw_iae("argument type mismatch");
    }
}
int32_t rt_ReflectArray_getShort(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_B: return mcj_baload(arr, idx);
        case MCJ_CID_ARR_S: return mcj_saload(arr, idx);
        default: mcj_throw_iae("argument type mismatch");
    }
}
void rt_ReflectArray_setShort(McjObj* arr, int32_t idx, int32_t val) {
    mcj_check_null(arr);
    int16_t s = static_cast<int16_t>(val);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_S: mcj_sastore(arr, idx, s); break;
        case MCJ_CID_ARR_I: mcj_iastore(arr, idx, s); break;
        case MCJ_CID_ARR_J: mcj_lastore(arr, idx, s); break;
        case MCJ_CID_ARR_F: mcj_fastore(arr, idx, static_cast<float>(s)); break;
        case MCJ_CID_ARR_D: mcj_dastore(arr, idx, static_cast<double>(s)); break;
        default: mcj_throw_iae("argument type mismatch");
    }
}
int32_t rt_ReflectArray_getInt(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_B: return mcj_baload(arr, idx);
        case MCJ_CID_ARR_C: return mcj_caload(arr, idx);
        case MCJ_CID_ARR_S: return mcj_saload(arr, idx);
        case MCJ_CID_ARR_I: return mcj_iaload(arr, idx);
        default: mcj_throw_iae("argument type mismatch");
    }
}
void rt_ReflectArray_setInt(McjObj* arr, int32_t idx, int32_t val) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_I: mcj_iastore(arr, idx, val); break;
        case MCJ_CID_ARR_J: mcj_lastore(arr, idx, val); break;
        case MCJ_CID_ARR_F: mcj_fastore(arr, idx, static_cast<float>(val)); break;
        case MCJ_CID_ARR_D: mcj_dastore(arr, idx, static_cast<double>(val)); break;
        default: mcj_throw_iae("argument type mismatch");
    }
}
int64_t rt_ReflectArray_getLong(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_B: return mcj_baload(arr, idx);
        case MCJ_CID_ARR_C: return mcj_caload(arr, idx);
        case MCJ_CID_ARR_S: return mcj_saload(arr, idx);
        case MCJ_CID_ARR_I: return mcj_iaload(arr, idx);
        case MCJ_CID_ARR_J: return mcj_laload(arr, idx);
        default: mcj_throw_iae("argument type mismatch");
    }
}
void rt_ReflectArray_setLong(McjObj* arr, int32_t idx, int64_t val) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_J: mcj_lastore(arr, idx, val); break;
        case MCJ_CID_ARR_F: mcj_fastore(arr, idx, static_cast<float>(val)); break;
        case MCJ_CID_ARR_D: mcj_dastore(arr, idx, static_cast<double>(val)); break;
        default: mcj_throw_iae("argument type mismatch");
    }
}
float rt_ReflectArray_getFloat(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_B: return static_cast<float>(mcj_baload(arr, idx));
        case MCJ_CID_ARR_C: return static_cast<float>(mcj_caload(arr, idx));
        case MCJ_CID_ARR_S: return static_cast<float>(mcj_saload(arr, idx));
        case MCJ_CID_ARR_I: return static_cast<float>(mcj_iaload(arr, idx));
        case MCJ_CID_ARR_J: return static_cast<float>(mcj_laload(arr, idx));
        case MCJ_CID_ARR_F: return mcj_faload(arr, idx);
        default: mcj_throw_iae("argument type mismatch");
    }
}
void rt_ReflectArray_setFloat(McjObj* arr, int32_t idx, float val) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_F: mcj_fastore(arr, idx, val); break;
        case MCJ_CID_ARR_D: mcj_dastore(arr, idx, static_cast<double>(val)); break;
        default: mcj_throw_iae("argument type mismatch");
    }
}
double rt_ReflectArray_getDouble(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_B: return static_cast<double>(mcj_baload(arr, idx));
        case MCJ_CID_ARR_C: return static_cast<double>(mcj_caload(arr, idx));
        case MCJ_CID_ARR_S: return static_cast<double>(mcj_saload(arr, idx));
        case MCJ_CID_ARR_I: return static_cast<double>(mcj_iaload(arr, idx));
        case MCJ_CID_ARR_J: return static_cast<double>(mcj_laload(arr, idx));
        case MCJ_CID_ARR_F: return static_cast<double>(mcj_faload(arr, idx));
        case MCJ_CID_ARR_D: return mcj_daload(arr, idx);
        default: mcj_throw_iae("argument type mismatch");
    }
}
void rt_ReflectArray_setDouble(McjObj* arr, int32_t idx, double val) {
    mcj_check_null(arr);
    if (arr->klass->cls_id != MCJ_CID_ARR_D) mcj_throw_iae("argument type mismatch");
    mcj_dastore(arr, idx, val);
}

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
namespace mcj_rt_internal {
size_t reflect_field_offset(McjObj* f) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(f));
    return rf->info ? rf->info->offset : 0;
}
} // namespace mcj_rt_internal
void rt_Field_setAccessible(McjObj* self, int32_t flag) {
    static_cast<McjReflectFieldObj*>(mcj_check_null(self))->accessible = (flag != 0);
}
McjObj* rt_Field_get(McjObj* self, McjObj* obj) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    void* ptr = resolve_field_ptr(rf, obj);
    if (!ptr) return nullptr;
    switch (rf->info->desc[0]) {
        case 'Z': return rt_Boolean_valueOf_Z(*reinterpret_cast<const int32_t*>(ptr));
        case 'B': return rt_Byte_valueOf_B(static_cast<int8_t>(*reinterpret_cast<const int32_t*>(ptr)));
        case 'C': return rt_Character_valueOf(static_cast<uint16_t>(*reinterpret_cast<const int32_t*>(ptr)));
        case 'S': return rt_Short_valueOf_S(static_cast<int16_t>(*reinterpret_cast<const int32_t*>(ptr)));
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
        case 'B': *reinterpret_cast<int32_t*>(ptr) = static_cast<int32_t>(static_cast<int8_t>(rt_Number_byteValue(val))); break;
        case 'C': *reinterpret_cast<int32_t*>(ptr) = static_cast<int32_t>(static_cast<uint16_t>(rt_Character_charValue(val))); break;
        case 'S': *reinterpret_cast<int32_t*>(ptr) = static_cast<int32_t>(static_cast<int16_t>(rt_Number_shortValue(val))); break;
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
void rt_Field_setBoolean(McjObj* self, McjObj* obj, int32_t val) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    void* ptr = resolve_field_ptr(rf, obj);
    if (!ptr) return;
    if (!rf->info || !rf->info->desc || rf->info->desc[0] != 'Z') {
        mcj_throw_iae("Can not set non-boolean field to boolean");
    }
    *reinterpret_cast<int32_t*>(ptr) = val ? 1 : 0;
}
int64_t rt_Field_getLong(McjObj* self, McjObj* obj) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    void* ptr = resolve_field_ptr(rf, obj);
    if (!ptr) return 0;
    switch (rf->info->desc[0]) {
        case 'B': return static_cast<int64_t>(static_cast<int8_t>(*reinterpret_cast<const int32_t*>(ptr)));
        case 'C': return static_cast<int64_t>(static_cast<uint16_t>(*reinterpret_cast<const int32_t*>(ptr)));
        case 'S': return static_cast<int64_t>(static_cast<int16_t>(*reinterpret_cast<const int32_t*>(ptr)));
        case 'I': return static_cast<int64_t>(*reinterpret_cast<const int32_t*>(ptr));
        case 'J': {
            int64_t v = 0;
            std::memcpy(&v, ptr, sizeof(v));
            return v;
        }
        default: mcj_throw_iae("Can not get long value from non-integral field");
    }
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

#ifdef MCJ_PROXY
// java.lang.reflect.Proxy. No generated bytecode: synthetic classes carry the
// normal reflection/assignability metadata; vdisp's cold arm carries the call
// signature and the same one-slot-per-argument buffer as reflection trampolines.
namespace {
McjSlot proxy_call(McjObj* self, const char* name, const char* desc, const McjSlot* args, int32_t argc);

struct McjProxyObj final : McjObj {
    McjObj* handler;
    McjProxyObj(const McjClassInfo* ci, McjObj* h) : McjObj(ci), handler(mcj_check_null(h)) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(handler); }

    // Runtime code (e.g., string concatenation and collections) can call the
    // virtual C++ hooks without a bytecode invoke instruction.
    McjString* j_toString() override {
        return static_cast<McjString*>(proxy_call(this, "toString", "()Ljava/lang/String;", nullptr, 0).r);
    }
    bool j_equals(McjObj* o) override {
        McjSlot arg{.r = o};
        return proxy_call(this, "equals", "(Ljava/lang/Object;)Z", &arg, 1).i;
    }
    int32_t j_hashCode() override { return proxy_call(this, "hashCode", "()I", nullptr, 0).i; }
    void j_run() override { proxy_call(this, "run", "()V", nullptr, 0); }
    void j_close() override { proxy_call(this, "close", "()V", nullptr, 0); }
    McjObj* j_iterator() override { return proxy_call(this, "iterator", "()Ljava/util/Iterator;", nullptr, 0).r; }
    bool j_hasNext() override { return proxy_call(this, "hasNext", "()Z", nullptr, 0).i; }
    McjObj* j_next() override { return proxy_call(this, "next", "()Ljava/lang/Object;", nullptr, 0).r; }
    McjObj* j_get() override { return proxy_call(this, "get", "()Ljava/lang/Object;", nullptr, 0).r; }
    McjSlot unary(const char* name, const char* desc, McjObj* arg) {
        McjSlot a{.r = arg};
        return proxy_call(this, name, desc, &a, 1);
    }
    McjSlot binary(const char* name, const char* desc, McjObj* a, McjObj* b) {
        McjSlot args[] = {{.r = a}, {.r = b}};
        return proxy_call(this, name, desc, args, 2);
    }
    McjObj* j_apply(McjObj* a) override { return unary("apply", "(Ljava/lang/Object;)Ljava/lang/Object;", a).r; }
    bool j_test(McjObj* a) override { return unary("test", "(Ljava/lang/Object;)Z", a).i; }
    void j_accept(McjObj* a) override { unary("accept", "(Ljava/lang/Object;)V", a); }
    int32_t j_compareTo(McjObj* a) override { return unary("compareTo", "(Ljava/lang/Object;)I", a).i; }
    int32_t j_compare(McjObj* a, McjObj* b) override {
        return binary("compare", "(Ljava/lang/Object;Ljava/lang/Object;)I", a, b).i;
    }
    McjObj* j_biApply(McjObj* a, McjObj* b) override {
        return binary("apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", a, b).r;
    }
    void j_biAccept(McjObj* a, McjObj* b) override {
        binary("accept", "(Ljava/lang/Object;Ljava/lang/Object;)V", a, b);
    }
};

struct ProxyMethod {
    const McjClassInfo* owner;
    const McjMethodInfo* info;
};

// Builtins have no reflection table. Take their signatures from the same
// manifest as the compiler instead of guessing which interface owns a call.
struct BuiltinMethod { const char* owner; McjMethodInfo info; };
constexpr BuiltinMethod builtin_virtuals[] = {
#define PROXY_MCJ_BM_VIRTUAL(owner, name, desc) {owner, {name, desc, MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, nullptr}},
#define PROXY_MCJ_BM_STATIC(owner, name, desc)
#define PROXY_MCJ_BM_CTOR(owner, name, desc)
#define MCJ_BUILTIN_METHOD(owner, name, desc, fn, flags) PROXY_##flags(owner, name, desc)
#include "mcj_rt_builtins.def"
#undef MCJ_BUILTIN_METHOD
#undef PROXY_MCJ_BM_VIRTUAL
#undef PROXY_MCJ_BM_STATIC
#undef PROXY_MCJ_BM_CTOR
};

struct ProxyClass final : McjClassInfo {
    McjObj* loader;
    std::string class_name;
    std::vector<McjMethodInfo> members;
    std::vector<ProxyMethod> declarations;

    // Preserve the first declaring interface in the caller's interface order.
    const ProxyMethod* find(std::string_view name, std::string_view desc) const {
        for (auto& m : declarations) {
            if (name == m.info->name && desc == m.info->desc) return &m;
        }
        return nullptr;
    }
    void add(const McjClassInfo* owner, const McjMethodInfo& m) {
        if (!(m.flags & MCJ_ACC_PUBLIC) || (m.flags & MCJ_ACC_STATIC) || *m.name == '<' || find(m.name, m.desc)) return;
        declarations.push_back({owner, &m});
        members.push_back({m.name, m.desc, MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, nullptr});
    }
    void collect(const McjClassInfo* iface, std::unordered_set<const McjClassInfo*>& seen) {
        if (!seen.insert(iface).second) return;
        for (uint32_t i = 0; i < iface->method_count; ++i) add(iface, iface->methods[i]);
        if (iface->cls_id < MCJ_CID_USER_BASE) {
            for (const auto& m : builtin_virtuals) {
                if (!std::strcmp(m.owner, iface->name)) add(iface, m.info);
            }
        }
        for (uint32_t i = 0; i < iface->interface_count; ++i) collect(iface->interfaces[i], seen);
    }

    ProxyClass() : McjClassInfo{}, loader(nullptr) {}
    void init(McjObj* cl, const std::vector<const McjClassInfo*>& ifaces, int32_t index) {
        // Must match the high CID range reserved in LLVM virtual dispatch.
        cls_id = (1 << 30) + index;
        class_name = "$Proxy" + std::to_string(index);
        name = dot_name = class_name.c_str();
        flags = MCJ_ACC_FINAL | MCJ_ACC_PUBLIC;
        super_class = &MCJ_CLS_java_lang_reflect_Proxy;
        instance_size = sizeof(McjProxyObj);
        interfaces = ifaces.data();
        interface_count = static_cast<uint32_t>(ifaces.size());
        members.push_back({"<init>", "(Ljava/lang/reflect/InvocationHandler;)V", MCJ_ACC_PUBLIC, nullptr});
        static constexpr McjMethodInfo object_methods[] = {
            {"toString", "()Ljava/lang/String;", MCJ_ACC_PUBLIC, nullptr},
            {"equals", "(Ljava/lang/Object;)Z", MCJ_ACC_PUBLIC, nullptr},
            {"hashCode", "()I", MCJ_ACC_PUBLIC, nullptr},
        };
        for (auto& m : object_methods) add(&MCJ_CLS_java_lang_Object, m);
        std::unordered_set<const McjClassInfo*> seen;
        for (auto iface : ifaces) {
            if (!(iface->flags & MCJ_ACC_PUBLIC)) flags &= ~MCJ_ACC_PUBLIC;
            collect(iface, seen);
        }
        methods = members.data();
        method_count = static_cast<uint32_t>(members.size());
        loader = cl;
        if (loader) mcj_register_static_root(&loader);
        mcj_get_class_obj(this); // publish the mirror before exposing this metadata
        mcj_register_class(this);
    }
};

McjObj* proxy_loader(const McjClassInfo* ci) { return static_cast<const ProxyClass*>(ci)->loader; }

const ProxyClass* proxy_class(McjObj* loader, McjObj* interfaces) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(interfaces));
    if (arr->length > 65535) mcj_throw_iae("interface limit exceeded");
    using Key = std::pair<McjObj*, std::vector<const McjClassInfo*>>;
    Key key{loader, {}};
    std::unordered_set<const McjClassInfo*> seen;
    for (auto* c : arr->elems) {
        auto* iface = as_ci(c);
        if (!(iface->flags & MCJ_ACC_INTERFACE)) mcj_throw_iae("not an interface");
        if (!seen.insert(iface).second) mcj_throw_iae("repeated interface");
        key.second.push_back(iface);
    }
    // Like ordinary AOT classes, mirrors and their defining loaders have
    // process lifetime. Map nodes own stable storage for both key and value.
    static std::mutex mu;
    static std::map<Key, ProxyClass> cache;
    std::lock_guard lock(mu);
    auto [it, inserted] = cache.try_emplace(std::move(key));
    if (inserted) it->second.init(loader, it->first.second, static_cast<int32_t>(cache.size() - 1));
    return &it->second;
}

// Proxy return conversions are casts, not Method.invoke's widening conversions.
McjSlot proxy_result(McjObj* value, const char* type) {
    const McjClassInfo* expected;
    char tc = *type;
    switch (tc) {
        case 'V': return {};
        case 'Z': expected = &MCJ_CLS_java_lang_Boolean; break;
        case 'B': expected = &MCJ_CLS_java_lang_Byte; break;
        case 'C': expected = &MCJ_CLS_java_lang_Character; break;
        case 'S': expected = &MCJ_CLS_java_lang_Short; break;
        case 'I': expected = &MCJ_CLS_java_lang_Integer; break;
        case 'J': expected = &MCJ_CLS_java_lang_Long; break;
        case 'F': expected = &MCJ_CLS_java_lang_Float; break;
        case 'D': expected = &MCJ_CLS_java_lang_Double; break;
        default: return {.r = mcj_checkcast(value, parse_type_desc(type))};
    }
    return unbox_to_slot(mcj_checkcast(mcj_check_null(value), expected), tc);
}

McjSlot proxy_call(McjObj* self, const char* name, const char* desc, const McjSlot* args, int32_t argc) {
    auto* method = static_cast<const ProxyClass*>(self->klass)->find(name, desc);
    if (!method) throw_ex(&MCJ_CLS_java_lang_AbstractMethodError, name);
    auto* handler = static_cast<McjProxyObj*>(self)->handler;
    McjGcKeep keep_self(self), keep_handler(handler);
    auto* boxed = argc ? mcj_new_obj_array(&MCJ_CLS_java_lang_Object, argc) : nullptr;
    McjGcKeep keep_boxed(boxed);
    if (argc) {
        char ret;
        auto params = parse_param_type_chars(desc, ret);
        if (params.size() != static_cast<size_t>(argc)) mcj_throw_iae("wrong number of proxy arguments");
        for (int32_t i = 0; i < argc; ++i) boxed->elems[i] = box_from_slot(args[i], params[i]);
    }
    auto* mirror = mcj_alloc<McjReflectMethodObj>(method->owner, method->info);
    McjSlot argv[] = {{.r = self}, {.r = mirror}, {.r = boxed}};
    auto invoke = mcj_proxy_lookup(handler->klass, "invoke",
        "(Ljava/lang/Object;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;");
    if (!invoke) throw_ex(&MCJ_CLS_java_lang_AbstractMethodError, "InvocationHandler.invoke");
    auto result = invoke(handler, argv, 3);
    return proxy_result(result.r, std::strchr(desc, ')') + 1);
}
} // namespace

extern "C" int64_t mcjc_proxy_invoke(McjObj* self, const char* name, const char* desc,
                                      const McjSlot* args, int32_t argc) {
    return proxy_call(self, name, desc, args, argc).j;
}

McjObj* rt_Proxy_newProxyInstance(McjObj* loader, McjObj* interfaces, McjObj* handler) {
    mcj_check_null(handler);
    return mcj_alloc<McjProxyObj>(proxy_class(loader, interfaces), handler);
}
McjObj* rt_Proxy_getProxyClass(McjObj* loader, McjObj* interfaces) {
    return mcj_get_class_obj(proxy_class(loader, interfaces));
}
int32_t rt_Proxy_isProxyClass(McjObj* cls) { return is_proxy(as_ci(cls)); }
McjObj* rt_Proxy_getInvocationHandler(McjObj* proxy) {
    if (!is_proxy(mcj_check_null(proxy)->klass)) mcj_throw_iae("not a proxy instance");
    return static_cast<McjProxyObj*>(proxy)->handler;
}
#endif

McjObj* rt_Method_invoke(McjObj* self, McjObj* obj, McjObj* args_obj) {
    auto* rm = static_cast<McjReflectMethodObj*>(mcj_check_null(self));
#ifdef MCJ_PROXY
    // The C++ vector of slots below is not traced by STW. Keep the original
    // Java array alive across allocation and recursive handler invocations.
    McjGcKeep keep_args(args_obj), keep_target(obj), keep_method(self);
    bool is_static = (rm->info->flags & MCJ_ACC_STATIC) != 0;
    auto invoke = rm->info->invoke;
    bool receiver = !is_static && obj && mcj_is_assignable_from(rm->owner, obj->klass);
    bool forward = receiver && is_proxy(obj->klass);
    // A handler may delegate the original interface Method to a real receiver.
    if (receiver && !forward && (rm->owner->flags & MCJ_ACC_INTERFACE)) {
        invoke = mcj_proxy_lookup(obj->klass, rm->info->name, rm->info->desc);
    }
    if (!forward && !invoke) mcj_throw_uoe("Method has no AOT invoke trampoline");
#else
    if (!rm->info->invoke) mcj_throw_uoe("Method has no AOT invoke trampoline");
    bool is_static = (rm->info->flags & MCJ_ACC_STATIC) != 0;
#endif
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
#ifdef MCJ_PROXY
        if (forward) return box_from_slot(proxy_call(obj, rm->info->name, rm->info->desc, slots.data(), argc), ret_c);
        McjSlot res = invoke(is_static ? nullptr : obj, slots.empty() ? nullptr : slots.data(), argc);
#else
        McjSlot res = rm->info->invoke(is_static ? nullptr : obj,
                                       slots.empty() ? nullptr : slots.data(), argc);
#endif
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

// ===========================================================================
// 7. Milestone 2: Package, ObjectStreamClass, Constructor, EnumConstants, etc.
// ===========================================================================
namespace {
struct McjPackageObj : McjObj {
    std::string name;
    explicit McjPackageObj(std::string n) : McjObj(&MCJ_CLS_java_lang_Package), name(std::move(n)) {}
    McjString* j_toString() override { return mcj_str_from_utf8("package " + name); }
    bool j_equals(McjObj* o) override { return o && o->klass->cls_id == MCJ_CID_PACKAGE && static_cast<McjPackageObj*>(o)->name == name; }
    int32_t j_hashCode() override { return static_cast<int32_t>(std::hash<std::string>{}(name)); }
};

struct McjObjectStreamClassObj : McjObj {
    const McjClassInfo* target = nullptr;
    explicit McjObjectStreamClassObj(const McjClassInfo* t)
        : McjObj(&MCJ_CLS_java_io_ObjectStreamClass), target(t) {}
    McjString* j_toString() override {
        return mcj_str_from_utf8(std::string(target ? target->dot_name : "null") + ": static final long serialVersionUID = 0L;");
    }
};

struct McjReflectCtorObj : McjObj {
    const McjClassInfo* owner = nullptr;
    const McjMethodInfo* info = nullptr;
    bool accessible = false;
    McjReflectCtorObj(const McjClassInfo* o, const McjMethodInfo* m)
        : McjObj(&MCJ_CLS_java_lang_reflect_Constructor), owner(o), info(m) {}
    bool j_equals(McjObj* o) override {
        auto* r = dynamic_cast<McjReflectCtorObj*>(o);
        return r && owner == r->owner && info == r->info;
    }
    int32_t j_hashCode() override {
        uintptr_t h = reinterpret_cast<uintptr_t>(owner) ^ (reinterpret_cast<uintptr_t>(info) * 31u);
        return static_cast<int32_t>(h ^ (h >> 32));
    }
};

std::string ci_to_desc(const McjClassInfo* ci) {
    if (!ci) return "Ljava/lang/Object;";
    switch (ci->prim_kind) {
        case MCJ_PRIM_BOOL: return "Z";
        case MCJ_PRIM_BYTE: return "B";
        case MCJ_PRIM_CHAR: return "C";
        case MCJ_PRIM_SHORT: return "S";
        case MCJ_PRIM_INT: return "I";
        case MCJ_PRIM_LONG: return "J";
        case MCJ_PRIM_FLOAT: return "F";
        case MCJ_PRIM_DOUBLE: return "D";
        case MCJ_PRIM_VOID: return "V";
        default: break;
    }
    if (ci->flags & MCJ_CLS_ARRAY) return ci->name;
    return std::string("L") + ci->name + ";";
}
} // namespace

McjObj* rt_Class_getPackage(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if ((ci->flags & MCJ_CLS_PRIMITIVE) || (ci->flags & MCJ_CLS_ARRAY)) return nullptr;
    std::string_view n = ci->dot_name;
    size_t dot = n.rfind('.');
    if (dot == std::string_view::npos) return nullptr;
    return mcj_alloc<McjPackageObj>(std::string(n.substr(0, dot)));
}
McjObj* rt_Package_getName(McjObj* self) { return mcj_str_from_utf8(static_cast<McjPackageObj*>(mcj_check_null(self))->name); }
McjObj* rt_Package_getImplementationTitle(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_Package_getImplementationVersion(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_Package_getImplementationVendor(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_Package_getSpecificationTitle(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_Package_getSpecificationVersion(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_Package_getSpecificationVendor(McjObj* self) { mcj_check_null(self); return nullptr; }

McjObj* rt_ObjectStreamClass_lookupAny(McjObj* cls) {
    if (!cls) return nullptr;
    const McjClassInfo* ci = as_ci(cls);
    return mcj_alloc<McjObjectStreamClassObj>(ci);
}
McjObj* rt_ObjectStreamClass_lookup(McjObj* cls) {
    if (!cls) return nullptr;
    const McjClassInfo* ci = as_ci(cls);
    if (!mcj_is_assignable_from(&MCJ_CLS_java_io_Serializable, ci)) return nullptr;
    return mcj_alloc<McjObjectStreamClassObj>(ci);
}
McjObj* rt_ObjectStreamClass_getName(McjObj* self) {
    const McjClassInfo* t = static_cast<McjObjectStreamClassObj*>(mcj_check_null(self))->target;
    return mcj_str_from_utf8(t ? t->dot_name : "");
}
McjObj* rt_ObjectStreamClass_forClass(McjObj* self) {
    const McjClassInfo* t = static_cast<McjObjectStreamClassObj*>(mcj_check_null(self))->target;
    return t ? mcj_get_class_obj(t) : nullptr;
}
int64_t rt_ObjectStreamClass_getSerialVersionUID(McjObj* self) {
    mcj_check_null(self);
    return 0;
}

McjObj* rt_Class_getEnumConstants(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    if (!rt_Class_isEnum(self)) return nullptr;
    if (ci->cls_id == MCJ_CID_ROUNDING_MODE) {
        auto* arr = mcj_new_obj_array(ci, 8);
        for (int32_t i = 0; i < 8; ++i) arr->elems[static_cast<size_t>(i)] = mcj_rounding_mode(i);
        return arr;
    }
    if (ci->cls_id == MCJ_CID_TIME_UNIT) {
        auto* arr = mcj_new_obj_array(ci, 7);
        for (int32_t i = 0; i < 7; ++i) arr->elems[static_cast<size_t>(i)] = mcj_time_unit(i);
        return arr;
    }
    // Ensure enum <clinit>()V has run before reading static enum constant fields
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        const auto& m = ci->methods[i];
        if (m.invoke && std::strcmp(m.name, "<clinit>") == 0 && std::strcmp(m.desc, "()V") == 0) {
            m.invoke(nullptr, nullptr, 0);
            break;
        }
    }
    std::string self_desc = ci_to_desc(ci);
    std::vector<McjObj*> vals;
    for (uint32_t i = 0; i < ci->field_count; ++i) {
        const auto& f = ci->fields[i];
        if ((f.flags & (MCJ_ACC_STATIC | MCJ_ACC_ENUM)) == (MCJ_ACC_STATIC | MCJ_ACC_ENUM) &&
            f.static_addr && self_desc == f.desc) {
            vals.push_back(*reinterpret_cast<McjObj* const*>(f.static_addr));
        }
    }
    auto* arr = mcj_new_obj_array(ci, static_cast<int32_t>(vals.size()));
    for (size_t i = 0; i < vals.size(); ++i) arr->elems[i] = vals[i];
    return arr;
}

McjObj* rt_Class_getDeclaredConstructors(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    std::vector<const McjMethodInfo*> cs;
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        if (std::strcmp(ci->methods[i].name, "<init>") == 0) cs.push_back(&ci->methods[i]);
    }
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Constructor, static_cast<int32_t>(cs.size()));
    for (size_t i = 0; i < cs.size(); ++i) arr->elems[i] = mcj_alloc<McjReflectCtorObj>(ci, cs[i]);
    return arr;
}
McjObj* rt_Class_getConstructors(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    std::vector<const McjMethodInfo*> cs;
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        if ((ci->methods[i].flags & MCJ_ACC_PUBLIC) && std::strcmp(ci->methods[i].name, "<init>") == 0) {
            cs.push_back(&ci->methods[i]);
        }
    }
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Constructor, static_cast<int32_t>(cs.size()));
    for (size_t i = 0; i < cs.size(); ++i) arr->elems[i] = mcj_alloc<McjReflectCtorObj>(ci, cs[i]);
    return arr;
}
McjObj* rt_Class_getDeclaredConstructor(McjObj* self, McjObj* param_types) {
    const McjClassInfo* ci = as_ci(self);
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        if (std::strcmp(ci->methods[i].name, "<init>") == 0 && params_match(&ci->methods[i], param_types)) {
            return mcj_alloc<McjReflectCtorObj>(ci, &ci->methods[i]);
        }
    }
    throw_ex(&MCJ_CLS_java_lang_NoSuchMethodException, "<init>");
}
McjObj* rt_Class_getConstructor(McjObj* self, McjObj* param_types) {
    const McjClassInfo* ci = as_ci(self);
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        if ((ci->methods[i].flags & MCJ_ACC_PUBLIC) &&
            std::strcmp(ci->methods[i].name, "<init>") == 0 && params_match(&ci->methods[i], param_types)) {
            return mcj_alloc<McjReflectCtorObj>(ci, &ci->methods[i]);
        }
    }
    throw_ex(&MCJ_CLS_java_lang_NoSuchMethodException, "<init>");
}
namespace {
struct AnnEntry {
    const McjClassInfo* ann_type = nullptr;
    McjObj* (*factory)() = nullptr;
};
struct RepeatableInfo {
    const McjClassInfo* container_ann = nullptr;
    McjObj* (*extract_arr)(McjObj* container) = nullptr;
};
struct AnnotationRegistry {
    std::mutex mu;
    std::unordered_map<const void*, std::vector<AnnEntry>> by_target;
    std::unordered_set<const McjClassInfo*> inherited;
    std::unordered_map<const McjClassInfo*, RepeatableInfo> repeatable;
};
AnnotationRegistry& ann_registry() {
    static auto* reg = new AnnotationRegistry();
    return *reg;
}

std::vector<AnnEntry> snapshot_declared_anns(const void* target_key) {
    auto& reg = ann_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.by_target.find(target_key);
    if (it == reg.by_target.end()) return {};
    return it->second;
}

bool is_ann_inherited(const McjClassInfo* ann_type) {
    auto& reg = ann_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    return reg.inherited.count(ann_type) != 0;
}

bool get_repeatable_info(const McjClassInfo* elem_ann, RepeatableInfo& out) {
    auto& reg = ann_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.repeatable.find(elem_ann);
    if (it == reg.repeatable.end()) return false;
    out = it->second;
    return true;
}

McjObj* find_declared_ann(const void* target_key, const McjClassInfo* want) {
    McjObj* (*fn)() = nullptr;
    {
        auto& reg = ann_registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_target.find(target_key);
        if (it != reg.by_target.end()) {
            for (const auto& e : it->second) {
                if (e.ann_type == want) { fn = e.factory; break; }
            }
        }
    }
    return fn ? fn() : nullptr;
}

McjObj* collect_declared_anns_arr(const void* target_key) {
    auto entries = snapshot_declared_anns(target_key);
    std::vector<McjObj*> out;
    out.reserve(entries.size());
    for (const auto& e : entries) {
        if (e.factory) {
            if (McjObj* obj = e.factory()) out.push_back(obj);
        }
    }
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_annotation_Annotation, static_cast<int32_t>(out.size()));
    for (size_t i = 0; i < out.size(); ++i) arr->elems[i] = out[i];
    return arr;
}

std::vector<McjObj*> collect_declared_by_type_vec(const void* target_key, const McjClassInfo* want) {
    auto entries = snapshot_declared_anns(target_key);
    RepeatableInfo rep{};
    bool has_rep = get_repeatable_info(want, rep);
    std::vector<McjObj*> out;
    for (const auto& e : entries) {
        if (!e.factory) continue;
        if (e.ann_type == want) {
            if (McjObj* obj = e.factory()) out.push_back(obj);
        } else if (has_rep && e.ann_type == rep.container_ann && rep.extract_arr) {
            McjObj* cont = e.factory();
            if (cont) {
                McjObj* sub = rep.extract_arr(cont);
                if (auto* sa = dynamic_cast<McjObjArray*>(sub)) {
                    for (int32_t i = 0; i < sa->length; ++i) {
                        if (sa->elems[static_cast<size_t>(i)]) out.push_back(sa->elems[static_cast<size_t>(i)]);
                    }
                }
            }
        }
    }
    return out;
}

McjObj* wrap_ann_vec(const McjClassInfo* comp_ci, const std::vector<McjObj*>& items) {
    auto* arr = mcj_new_obj_array(comp_ci, static_cast<int32_t>(items.size()));
    for (size_t i = 0; i < items.size(); ++i) arr->elems[i] = items[i];
    return arr;
}
} // namespace

void mcj_register_annotation(const void* target_key, const McjClassInfo* ann_type, McjObj* (*factory)()) {
    if (!target_key || !ann_type || !factory) return;
    auto& reg = ann_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto& vec = reg.by_target[target_key];
    for (const auto& e : vec) {
        if (e.ann_type == ann_type) return;
    }
    vec.push_back(AnnEntry{ann_type, factory});
}

void mcj_register_inherited_annotation(const McjClassInfo* ann_type) {
    if (!ann_type) return;
    auto& reg = ann_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.inherited.insert(ann_type);
}

void mcj_register_repeatable_annotation(const McjClassInfo* elem_ann, const McjClassInfo* container_ann,
                                        McjObj* (*extract_arr)(McjObj* container)) {
    if (!elem_ann || !container_ann || !extract_arr) return;
    auto& reg = ann_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.repeatable[elem_ann] = RepeatableInfo{container_ann, extract_arr};
}

McjObj* rt_Annotation_annotationType(McjObj* self) {
    const McjClassInfo* ci = mcj_check_null(self)->klass;
    if (ci && ci->interface_count > 0 && ci->interfaces) {
        for (uint32_t i = 0; i < ci->interface_count; ++i) {
            if (ci->interfaces[i] && ci->interfaces[i] != &MCJ_CLS_java_lang_annotation_Annotation) {
                return mcj_get_class_obj(ci->interfaces[i]);
            }
        }
    }
    return mcj_get_class_obj(ci);
}

McjObj* rt_Class_getDeclaredAnnotation(McjObj* self, McjObj* ann_cls) {
    return find_declared_ann(as_ci(self), as_ci(ann_cls));
}
McjObj* rt_Class_getAnnotation(McjObj* self, McjObj* ann_cls) {
    const McjClassInfo* ci = as_ci(self);
    const McjClassInfo* want = as_ci(ann_cls);
    if (McjObj* direct = find_declared_ann(ci, want)) return direct;
    if ((ci->flags & MCJ_ACC_INTERFACE) != 0 || !is_ann_inherited(want)) return nullptr;
    for (const McjClassInfo* s = ci->super_class; s; s = s->super_class) {
        if (McjObj* inh = find_declared_ann(s, want)) return inh;
    }
    return nullptr;
}
int32_t rt_Class_isAnnotationPresent(McjObj* self, McjObj* ann_cls) {
    return rt_Class_getAnnotation(self, ann_cls) != nullptr ? 1 : 0;
}
McjObj* rt_Class_getDeclaredAnnotations(McjObj* self) {
    return collect_declared_anns_arr(as_ci(self));
}
McjObj* rt_Class_getAnnotations(McjObj* self) {
    const McjClassInfo* ci = as_ci(self);
    std::vector<AnnEntry> chosen;
    std::unordered_set<const McjClassInfo*> seen;
    {
        auto& reg = ann_registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_target.find(ci);
        if (it != reg.by_target.end()) {
            for (const auto& e : it->second) {
                if (seen.insert(e.ann_type).second) chosen.push_back(e);
            }
        }
        if ((ci->flags & MCJ_ACC_INTERFACE) == 0) {
            for (const McjClassInfo* s = ci->super_class; s; s = s->super_class) {
                auto sit = reg.by_target.find(s);
                if (sit == reg.by_target.end()) continue;
                for (const auto& e : sit->second) {
                    if (reg.inherited.count(e.ann_type) && seen.insert(e.ann_type).second) {
                        chosen.push_back(e);
                    }
                }
            }
        }
    }
    std::vector<McjObj*> out;
    out.reserve(chosen.size());
    for (const auto& e : chosen) {
        if (e.factory) {
            if (McjObj* obj = e.factory()) out.push_back(obj);
        }
    }
    return wrap_ann_vec(&MCJ_CLS_java_lang_annotation_Annotation, out);
}

int32_t rt_Field_isSynthetic(McjObj* self) {
    return (static_cast<McjReflectFieldObj*>(mcj_check_null(self))->info->flags & MCJ_ACC_SYNTHETIC) ? 1 : 0;
}
int32_t rt_Field_isEnumConstant(McjObj* self) {
    return (static_cast<McjReflectFieldObj*>(mcj_check_null(self))->info->flags & MCJ_ACC_ENUM) ? 1 : 0;
}
McjObj* rt_Field_getAnnotation(McjObj* self, McjObj* ann_cls) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    return find_declared_ann(rf->info, as_ci(ann_cls));
}
McjObj* rt_Field_getDeclaredAnnotation(McjObj* self, McjObj* ann_cls) { return rt_Field_getAnnotation(self, ann_cls); }
int32_t rt_Field_isAnnotationPresent(McjObj* self, McjObj* ann_cls) { return rt_Field_getAnnotation(self, ann_cls) != nullptr ? 1 : 0; }
McjObj* rt_Field_getDeclaredAnnotations(McjObj* self) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    return collect_declared_anns_arr(rf->info);
}
McjObj* rt_Field_getAnnotations(McjObj* self) { return rt_Field_getDeclaredAnnotations(self); }
McjObj* rt_Field_getDeclaredAnnotationsByType(McjObj* self, McjObj* ann_cls) {
    auto* rf = static_cast<McjReflectFieldObj*>(mcj_check_null(self));
    const McjClassInfo* want = as_ci(ann_cls);
    return wrap_ann_vec(want, collect_declared_by_type_vec(rf->info, want));
}
McjObj* rt_Field_getAnnotationsByType(McjObj* self, McjObj* ann_cls) { return rt_Field_getDeclaredAnnotationsByType(self, ann_cls); }

int32_t rt_Method_isDefault(McjObj* self) {
    auto* rm = static_cast<McjReflectMethodObj*>(mcj_check_null(self));
    uint32_t fl = rm->info->flags;
    return ((rm->owner->flags & MCJ_ACC_INTERFACE) &&
            (fl & (MCJ_ACC_ABSTRACT | MCJ_ACC_STATIC | MCJ_ACC_PUBLIC)) == MCJ_ACC_PUBLIC) ? 1 : 0;
}
int32_t rt_Method_isSynthetic(McjObj* self) {
    return (static_cast<McjReflectMethodObj*>(mcj_check_null(self))->info->flags & MCJ_ACC_SYNTHETIC) ? 1 : 0;
}
int32_t rt_Method_isBridge(McjObj* self) {
    return (static_cast<McjReflectMethodObj*>(mcj_check_null(self))->info->flags & 0x0040u) ? 1 : 0;
}
int32_t rt_Method_isVarArgs(McjObj* self) {
    return (static_cast<McjReflectMethodObj*>(mcj_check_null(self))->info->flags & 0x0080u) ? 1 : 0;
}
McjObj* rt_Method_getAnnotation(McjObj* self, McjObj* ann_cls) {
    auto* rm = static_cast<McjReflectMethodObj*>(mcj_check_null(self));
    return find_declared_ann(rm->info, as_ci(ann_cls));
}
int32_t rt_Method_isAnnotationPresent(McjObj* self, McjObj* ann_cls) { return rt_Method_getAnnotation(self, ann_cls) != nullptr ? 1 : 0; }
McjObj* rt_Method_getDeclaredAnnotations(McjObj* self) {
    auto* rm = static_cast<McjReflectMethodObj*>(mcj_check_null(self));
    return collect_declared_anns_arr(rm->info);
}
McjObj* rt_Method_getAnnotations(McjObj* self) { return rt_Method_getDeclaredAnnotations(self); }

McjObj* rt_Constructor_getName(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjReflectCtorObj*>(mcj_check_null(self))->owner->dot_name);
}
int32_t rt_Constructor_getModifiers(McjObj* self) {
    return static_cast<int32_t>(static_cast<McjReflectCtorObj*>(mcj_check_null(self))->info->flags & 0xFFFFu);
}
McjObj* rt_Constructor_getParameterTypes(McjObj* self) {
    std::vector<const McjClassInfo*> params;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(static_cast<McjReflectCtorObj*>(mcj_check_null(self))->info->desc, params, ret);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Class, static_cast<int32_t>(params.size()));
    for (size_t i = 0; i < params.size(); ++i) arr->elems[i] = params[i] ? mcj_get_class_obj(params[i]) : nullptr;
    return arr;
}
namespace {
struct McjReflectParameter final : McjObj {
    const McjClassInfo* type;
    size_t index;
    McjReflectParameter(const McjClassInfo* t, size_t i)
        : McjObj(&MCJ_CLS_java_lang_reflect_Parameter), type(t), index(i) {}
};
} // namespace

McjObj* rt_Executable_getParameters(McjObj* self) {
    mcj_check_null(self);
    auto* ctor = dynamic_cast<McjReflectCtorObj*>(self);
    const auto* method = ctor ? ctor->info : static_cast<McjReflectMethodObj*>(self)->info;
    std::vector<const McjClassInfo*> types;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(method->desc, types, ret);
    auto* params = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Parameter, static_cast<int32_t>(types.size()));
    McjGcKeep keep(params);
    for (size_t i = 0; i < types.size(); ++i) params->elems[i] = mcj_alloc<McjReflectParameter>(types[i], i);
    return params;
}
McjObj* rt_Parameter_getType(McjObj* self) {
    return mcj_get_class_obj(static_cast<McjReflectParameter*>(mcj_check_null(self))->type);
}
// AOT method metadata currently carries descriptors but not parameter names or annotations.
McjObj* rt_Parameter_getName(McjObj* self) {
    return mcj_str_from_utf8("arg" + std::to_string(static_cast<McjReflectParameter*>(mcj_check_null(self))->index));
}
McjObj* rt_Parameter_getAnnotations(McjObj* self) {
    mcj_check_null(self);
    return mcj_new_obj_array(&MCJ_CLS_java_lang_annotation_Annotation, 0);
}
McjObj* rt_Parameter_getAnnotation(McjObj* self, McjObj* annotation) {
    mcj_check_null(self);
    mcj_check_null(annotation);
    return nullptr;
}

McjObj* rt_Constructor_getDeclaringClass(McjObj* self) {
    return mcj_get_class_obj(static_cast<McjReflectCtorObj*>(mcj_check_null(self))->owner);
}
void rt_Constructor_setAccessible(McjObj* self, int32_t flag) {
    static_cast<McjReflectCtorObj*>(mcj_check_null(self))->accessible = (flag != 0);
}
static bool* accessible_flag_ptr(McjObj* self) {
    if (!self) return nullptr;
    if (auto* f = dynamic_cast<McjReflectFieldObj*>(self)) return &f->accessible;
    if (auto* m = dynamic_cast<McjReflectMethodObj*>(self)) return &m->accessible;
    if (auto* c = dynamic_cast<McjReflectCtorObj*>(self)) return &c->accessible;
    return nullptr;
}
void rt_AccessibleObject_init(McjObj* self) { (void)mcj_check_null(self); }
void rt_AccessibleObject_setAccessible(McjObj* self, int32_t flag) {
    if (bool* p = accessible_flag_ptr(mcj_check_null(self))) *p = (flag != 0);
}
int32_t rt_AccessibleObject_isAccessible(McjObj* self) {
    bool* p = accessible_flag_ptr(mcj_check_null(self));
    return (p && *p) ? 1 : 0;
}
int32_t rt_AccessibleObject_trySetAccessible(McjObj* self) {
    bool* p = accessible_flag_ptr(mcj_check_null(self));
    if (!p) return 0;
    *p = true;
    return 1;
}
void rt_AccessibleObject_setAccessible_Arr(McjObj* array_obj, int32_t flag) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(array_obj));
    McjGcKeep _ka(arr);
    for (int32_t i = 0; i < arr->length; ++i) {
        McjObj* item = mcj_check_null(arr->elems[static_cast<size_t>(i)]);
        if (bool* p = accessible_flag_ptr(item)) *p = (flag != 0);
    }
}
McjObj* rt_AccessibleObject_getRoot(McjObj* self) { return mcj_check_null(self); }
void rt_AccessibleObject_checkPermission() {}
McjObj* rt_Constructor_newInstance(McjObj* self, McjObj* args_obj) {
    auto* rc = static_cast<McjReflectCtorObj*>(mcj_check_null(self));
#ifdef MCJ_PROXY
    if (is_proxy(rc->owner)) {
        auto* args = static_cast<McjObjArray*>(args_obj);
        if (!args || args->length != 1) mcj_throw_iae("expected a single invocation handler");
        if (!mcj_instanceof(args->elems[0], &MCJ_CLS_java_lang_reflect_InvocationHandler)) {
            mcj_throw_iae("expected invocation handler");
        }
        return mcj_alloc<McjProxyObj>(rc->owner, args->elems[0]);
    }
#endif
    if (!rc->owner->new_instance_fn || (rc->owner->flags & (MCJ_ACC_ABSTRACT | MCJ_ACC_INTERFACE))) {
        throw_ex(&MCJ_CLS_java_lang_InstantiationException, rc->owner->dot_name);
    }
    if (!rc->info->invoke) mcj_throw_uoe("Constructor has no AOT invoke trampoline");
    char ret_c = 'V';
    auto pchars = parse_param_type_chars(rc->info->desc, ret_c);
    auto* args_arr = static_cast<McjObjArray*>(args_obj);
    int32_t argc = args_arr ? args_arr->length : 0;
    if (static_cast<size_t>(argc) != pchars.size()) mcj_throw_iae("wrong number of arguments");
    std::vector<McjSlot> slots(static_cast<size_t>(argc));
    for (int32_t i = 0; i < argc; ++i) {
        slots[static_cast<size_t>(i)] = unbox_to_slot(args_arr->elems[static_cast<size_t>(i)], pchars[static_cast<size_t>(i)]);
    }
    McjObj* inst = rc->owner->new_instance_fn();
    try {
        rc->info->invoke(inst, slots.empty() ? nullptr : slots.data(), argc);
    } catch (McjObj* ex) {
        McjObj* ite = mcj_new_InvocationTargetException();
        rt_InvocationTargetException_init_T(ite, ex);
        mcj_throw(ite);
    }
    return inst;
}

McjObj* rt_MethodType_methodType_C(McjObj* rtype) {
    return mcj_make_method_type(("()" + ci_to_desc(as_ci(rtype))).c_str());
}
McjObj* rt_MethodType_methodType_CC(McjObj* rtype, McjObj* ptype0) {
    return mcj_make_method_type(("(" + ci_to_desc(as_ci(ptype0)) + ")" + ci_to_desc(as_ci(rtype))).c_str());
}
McjObj* rt_MethodType_methodType_CA(McjObj* rtype, McjObj* ptypes) {
    std::string d = "(";
    if (ptypes) {
        auto* arr = static_cast<McjObjArray*>(ptypes);
        for (int32_t i = 0; i < arr->length; ++i) d += ci_to_desc(as_ci(arr->elems[static_cast<size_t>(i)]));
    }
    d += ")" + ci_to_desc(as_ci(rtype));
    return mcj_make_method_type(d.c_str());
}
McjObj* rt_MethodType_methodType_CCA(McjObj* rtype, McjObj* ptype0, McjObj* ptypes) {
    std::string d = "(" + ci_to_desc(as_ci(ptype0));
    if (ptypes) {
        auto* arr = static_cast<McjObjArray*>(ptypes);
        for (int32_t i = 0; i < arr->length; ++i) d += ci_to_desc(as_ci(arr->elems[static_cast<size_t>(i)]));
    }
    d += ")" + ci_to_desc(as_ci(rtype));
    return mcj_make_method_type(d.c_str());
}
McjObj* rt_MethodType_returnType(McjObj* self) {
    std::vector<const McjClassInfo*> params;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(static_cast<McjMethodTypeObj*>(mcj_check_null(self))->desc.c_str(), params, ret);
    return ret ? mcj_get_class_obj(ret) : nullptr;
}
int32_t rt_MethodType_parameterCount(McjObj* self) {
    std::vector<const McjClassInfo*> params;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(static_cast<McjMethodTypeObj*>(mcj_check_null(self))->desc.c_str(), params, ret);
    return static_cast<int32_t>(params.size());
}
McjObj* rt_MethodType_parameterType(McjObj* self, int32_t idx) {
    std::vector<const McjClassInfo*> params;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(static_cast<McjMethodTypeObj*>(mcj_check_null(self))->desc.c_str(), params, ret);
    if (idx < 0 || static_cast<size_t>(idx) >= params.size()) mcj_throw_ioobe();
    return mcj_get_class_obj(params[static_cast<size_t>(idx)]);
}
McjObj* rt_MethodType_parameterArray(McjObj* self) {
    std::vector<const McjClassInfo*> params;
    const McjClassInfo* ret = nullptr;
    parse_method_desc(static_cast<McjMethodTypeObj*>(mcj_check_null(self))->desc.c_str(), params, ret);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Class, static_cast<int32_t>(params.size()));
    for (size_t i = 0; i < params.size(); ++i) arr->elems[i] = mcj_get_class_obj(params[i]);
    return arr;
}
McjObj* rt_MethodHandles_lookup() {
    static McjObj lookup(&MCJ_CLS_java_lang_invoke_MethodHandles_Lookup);
    return &lookup;
}

McjObj* rt_Class_getDeclaredAnnotationsByType(McjObj* self, McjObj* ann_cls) {
    const McjClassInfo* ci = as_ci(self);
    const McjClassInfo* want = as_ci(ann_cls);
    return wrap_ann_vec(want, collect_declared_by_type_vec(ci, want));
}
McjObj* rt_Class_getAnnotationsByType(McjObj* self, McjObj* ann_cls) {
    const McjClassInfo* ci = as_ci(self);
    const McjClassInfo* want = as_ci(ann_cls);
    auto items = collect_declared_by_type_vec(ci, want);
    if (items.empty() && (ci->flags & MCJ_ACC_INTERFACE) == 0 && is_ann_inherited(want)) {
        for (const McjClassInfo* s = ci->super_class; s; s = s->super_class) {
            items = collect_declared_by_type_vec(s, want);
            if (!items.empty()) break;
        }
    }
    return wrap_ann_vec(want, items);
}
McjObj* rt_Method_getDeclaredAnnotation(McjObj* self, McjObj* ann_cls) {
    return rt_Method_getAnnotation(self, ann_cls);
}
McjObj* rt_Method_getDeclaredAnnotationsByType(McjObj* self, McjObj* ann_cls) {
    auto* rm = static_cast<McjReflectMethodObj*>(mcj_check_null(self));
    const McjClassInfo* want = as_ci(ann_cls);
    return wrap_ann_vec(want, collect_declared_by_type_vec(rm->info, want));
}
McjObj* rt_Method_getAnnotationsByType(McjObj* self, McjObj* ann_cls) {
    return rt_Method_getDeclaredAnnotationsByType(self, ann_cls);
}
McjObj* rt_Constructor_getAnnotation(McjObj* self, McjObj* ann_cls) {
    auto* rc = static_cast<McjReflectCtorObj*>(mcj_check_null(self));
    return find_declared_ann(rc->info, as_ci(ann_cls));
}
McjObj* rt_Constructor_getDeclaredAnnotation(McjObj* self, McjObj* ann_cls) { return rt_Constructor_getAnnotation(self, ann_cls); }
int32_t rt_Constructor_isAnnotationPresent(McjObj* self, McjObj* ann_cls) { return rt_Constructor_getAnnotation(self, ann_cls) != nullptr ? 1 : 0; }
McjObj* rt_Constructor_getDeclaredAnnotations(McjObj* self) {
    auto* rc = static_cast<McjReflectCtorObj*>(mcj_check_null(self));
    return collect_declared_anns_arr(rc->info);
}
McjObj* rt_Constructor_getAnnotations(McjObj* self) { return rt_Constructor_getDeclaredAnnotations(self); }
McjObj* rt_Constructor_getDeclaredAnnotationsByType(McjObj* self, McjObj* ann_cls) {
    auto* rc = static_cast<McjReflectCtorObj*>(mcj_check_null(self));
    const McjClassInfo* want = as_ci(ann_cls);
    return wrap_ann_vec(want, collect_declared_by_type_vec(rc->info, want));
}
McjObj* rt_Constructor_getAnnotationsByType(McjObj* self, McjObj* ann_cls) { return rt_Constructor_getDeclaredAnnotationsByType(self, ann_cls); }
McjObj* rt_ObjectStreamClass_getFields(McjObj* self) {
    mcj_check_null(self);
    return mcj_new_obj_array(&MCJ_CLS_java_io_ObjectStreamField, 0);
}
McjObj* rt_ObjectStreamClass_getField(McjObj* self, McjObj* name) {
    mcj_check_null(self);
    mcj_check_null(name);
    return nullptr;
}
McjObj* rt_MethodType_parameterList(McjObj* self) {
    return rt_Arrays_asList(rt_MethodType_parameterArray(self));
}
namespace {
struct McjSystemLoggerObj : McjObj {
    McjString* name = nullptr;
    explicit McjSystemLoggerObj(McjString* n) : McjObj(&MCJ_CLS_java_lang_System_Logger), name(n) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(name); }
};
} // namespace
McjObj* rt_System_getLogger(McjObj* name) {
    return mcj_alloc<McjSystemLoggerObj>(static_cast<McjString*>(mcj_check_null(name)));
}
McjObj* rt_System_getLogger_RB(McjObj* name, McjObj* /*bundle*/) { return rt_System_getLogger(name); }
McjObj* rt_SystemLogger_getName(McjObj* self) { return static_cast<McjSystemLoggerObj*>(mcj_check_null(self))->name; }
int32_t rt_SystemLogger_isLoggable(McjObj* self, McjObj* level) { mcj_check_null(self); mcj_check_null(level); return 0; }
void rt_SystemLogger_log_LS(McjObj* s, McjObj* l, McjObj*) { mcj_check_null(s); mcj_check_null(l); }
void rt_SystemLogger_log_LO(McjObj* s, McjObj* l, McjObj*) { mcj_check_null(s); mcj_check_null(l); }
void rt_SystemLogger_log_LSup(McjObj* s, McjObj* l, McjObj*) { mcj_check_null(s); mcj_check_null(l); }
void rt_SystemLogger_log_LST(McjObj* s, McjObj* l, McjObj*, McjObj*) { mcj_check_null(s); mcj_check_null(l); }
void rt_SystemLogger_log_LSO(McjObj* s, McjObj* l, McjObj*, McjObj*) { mcj_check_null(s); mcj_check_null(l); }
