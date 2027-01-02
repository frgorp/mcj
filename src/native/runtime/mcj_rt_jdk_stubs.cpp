// Minimal closed-world JDK builtin stubs supporting --jdk-home AOT tools (e.g. javac).
// Compiled into libmcj_rt.a alongside the other runtime units.
// Reserved builtin cls_ids: 607..625 (605..606 reserved separately).

#include "mcj_rt.h"

#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr uint8_t kJvmTByte = 8;

const McjClassInfo* const kStubSerIfaces[] = { &MCJ_CLS_java_io_Serializable };
const McjClassInfo* const kStubSerCloneIfaces[] = { &MCJ_CLS_java_io_Serializable, &MCJ_CLS_java_lang_Cloneable };

#define MCJ_STUB_CLASS_INFO(sym, cid, iname, dname, flgs, sup, ifaces, niface, isz, nfn) \
    const McjClassInfo sym = {                                                           \
        cid, iname, dname, flgs, sup, ifaces, niface, nullptr, nullptr, 0, MCJ_PRIM_REF, \
        isz, nullptr, nfn, nullptr, 0, nullptr, 0, nullptr, nullptr                      \
    }

std::string str_to_utf8(McjObj* obj) {
    return static_cast<McjString*>(mcj_check_null(obj))->to_utf8();
}

std::string dot_to_slash_str(std::string s) {
    for (char& c : s) {
        if (c == '.') c = '/';
    }
    return s;
}

const McjMethodInfo* find_method_hierarchy(const McjClassInfo* ci, const char* name, const char* desc) {
    for (const McjClassInfo* cur = ci; cur != nullptr; cur = cur->super_class) {
        for (uint32_t i = 0; i < cur->method_count; ++i) {
            const McjMethodInfo& m = cur->methods[i];
            if (m.invoke && std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) {
                return &m;
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 1. java.lang.Module
// ---------------------------------------------------------------------------
struct McjModuleObj : McjObj {
    std::string name; // empty => unnamed module
    bool named = false;

    explicit McjModuleObj(std::string n, bool is_named)
        : McjObj(&MCJ_CLS_java_lang_Module), name(std::move(n)), named(is_named) {}

    McjString* j_toString() override {
        return named ? mcj_str_from_utf8("module " + name) : mcj_str_from_utf8("unnamed module");
    }
};

McjModuleObj* get_module_singleton(const std::string& name, bool named) {
    static std::mutex mu;
    static McjModuleObj* unnamed_mod = nullptr;
    static std::unordered_map<std::string, McjModuleObj*> named_mods;
    std::lock_guard<std::mutex> lk(mu);
    if (!named) {
        if (!unnamed_mod) {
            unnamed_mod = new McjModuleObj("", false);
            mcj_gc_pin_object(unnamed_mod);
        }
        return unnamed_mod;
    }
    auto it = named_mods.find(name);
    if (it != named_mods.end()) return it->second;
    auto* m = new McjModuleObj(name, true);
    mcj_gc_pin_object(m);
    named_mods.emplace(name, m);
    return m;
}

// ---------------------------------------------------------------------------
// 2. java.util.MissingResourceException & java.net.UnknownHostException
// ---------------------------------------------------------------------------
struct McjMissingResourceExObj : McjThrowable {
    McjString* class_name = nullptr;
    McjString* key = nullptr;

    McjMissingResourceExObj() : McjThrowable(&MCJ_CLS_java_util_MissingResourceException) {}

    void mcj_trace(McjGcVisitor& v) override {
        McjThrowable::mcj_trace(v);
        v.visit(class_name);
        v.visit(key);
    }
};

[[noreturn]] void throw_missing_resource(const std::string& msg, const std::string& cls_name, const std::string& key) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    McjString* cs = mcj_str_from_utf8(cls_name);
    McjGcKeep _kc(cs);
    McjString* ks = mcj_str_from_utf8(key);
    McjGcKeep _kk(ks);
    auto* ex = mcj_alloc<McjMissingResourceExObj>();
    ex->detail_message = ms;
    ex->class_name = cs;
    ex->key = ks;
    ex->capture_stack_trace();
    mcj_throw(ex);
}

[[noreturn]] void throw_unknown_host(const std::string& msg) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    auto* ex = mcj_alloc<McjThrowable>(&MCJ_CLS_java_net_UnknownHostException, ms);
    ex->capture_stack_trace();
    mcj_throw(ex);
}

// ---------------------------------------------------------------------------
// 3. java.util.ResourceBundle / ListResourceBundle / PropertyResourceBundle
// ---------------------------------------------------------------------------
struct McjPropertyResourceBundleObj : McjObj {
    McjObj* props = nullptr;

    McjPropertyResourceBundleObj() : McjObj(&MCJ_CLS_java_util_PropertyResourceBundle) {}

    void mcj_trace(McjGcVisitor& v) override { v.visit(props); }
};

struct RbMeta {
    McjObj* parent = nullptr;
    McjObj* locale = nullptr;
    McjObj* name = nullptr;
};

struct RbCache {
    std::mutex mu;
    std::unordered_map<std::string, McjObj*> by_key;
    std::unordered_set<McjObj*> cached_objs;
    std::unordered_map<const McjClassInfo*, McjObj*> list_maps;
    std::unordered_map<McjObj*, RbMeta> meta_by_obj;
};

RbCache& rb_cache() {
    static auto* c = new RbCache();
    return *c;
}

McjObj* build_list_bundle_map(McjObj* self) {
    const McjMethodInfo* gc = find_method_hierarchy(self->klass, "getContents", "()[[Ljava/lang/Object;");
    if (!gc) return nullptr;
    McjGcKeep _ks(self);
    McjSlot res = gc->invoke(self, nullptr, 0);
    McjObj* outer_obj = res.r;
    if (!outer_obj) mcj_throw_npe("ListResourceBundle.getContents() returned null");
    McjGcKeep _ko(outer_obj);
    auto* outer = static_cast<McjObjArray*>(outer_obj);
    McjObj* map = mcj_new_HashMap();
    McjGcKeep _km(map);
    int64_t cap = static_cast<int64_t>(outer->elems.size()) +
                  static_cast<int64_t>(outer->elems.size()) / 3 + 4;
    if (cap > 1073741824LL) cap = 1073741824LL;
    rt_Map_init_I(map, static_cast<int32_t>(cap));
    for (McjObj* row_obj : outer->elems) {
        if (!row_obj) mcj_throw_npe("ListResourceBundle.getContents() contains null row");
        auto* row = static_cast<McjObjArray*>(row_obj);
        if (row->elems.size() < 2) mcj_throw_iae("ListResourceBundle row length < 2");
        McjObj* k = row->elems[0];
        McjObj* v = row->elems[1];
        if (!k || !v) mcj_throw_npe("ListResourceBundle key or value is null");
        rt_Map_put(map, k, v);
    }
    return map;
}

McjObj* rb_get_map(McjObj* self) {
    if (self->klass == &MCJ_CLS_java_util_PropertyResourceBundle) {
        return static_cast<McjPropertyResourceBundleObj*>(self)->props;
    }
    if (!mcj_is_assignable_from(&MCJ_CLS_java_util_ListResourceBundle, self->klass)) {
        return nullptr;
    }
    const McjClassInfo* self_cls = self->klass;
    bool is_cached_singleton = false;
    {
        auto& rc = rb_cache();
        std::lock_guard<std::mutex> lk(rc.mu);
        is_cached_singleton = (rc.cached_objs.find(self) != rc.cached_objs.end());
        if (is_cached_singleton) {
            auto it = rc.list_maps.find(self_cls);
            if (it != rc.list_maps.end()) return it->second;
        }
    }
    McjGcKeep _ks(self);
    McjObj* map = build_list_bundle_map(self);
    if (map && is_cached_singleton) {
        McjGcKeep _km(map);
        McjObj* unmod = rt_Collections_unmodifiableMap(map);
        McjGcKeep _ku(unmod);
        auto& rc = rb_cache();
        std::lock_guard<std::mutex> lk(rc.mu);
        if (rc.cached_objs.find(self) == rc.cached_objs.end()) {
            return unmod;
        }
        auto [it, inserted] = rc.list_maps.emplace(self_cls, unmod);
        if (inserted) {
            mcj_gc_pin_object(unmod);
            return unmod;
        }
        return it->second;
    }
    return map;
}

McjObj* try_load_single_bundle(const std::string& cand_dot, McjObj* cl) {
    std::string internal = dot_to_slash_str(cand_dot);
    if (const McjClassInfo* ci = mcj_find_class_info(internal.c_str())) {
        if (mcj_is_assignable_from(&MCJ_CLS_java_util_ResourceBundle, ci) && ci->new_instance_fn &&
            !(ci->flags & (MCJ_ACC_ABSTRACT | MCJ_ACC_INTERFACE))) {
            McjObj* inst = ci->new_instance_fn();
            McjGcKeep _ki(inst);
            if (const McjMethodInfo* ctor = find_method_hierarchy(ci, "<init>", "()V")) {
                ctor->invoke(inst, nullptr, 0);
            }
            return inst;
        }
    }
    std::string prop_path = internal + ".properties";
    McjString* ps = mcj_str_from_utf8(prop_path);
    McjGcKeep _kp(ps);
    McjObj* is = cl ? rt_ClassLoader_getResourceAsStream(cl, ps)
                    : rt_ClassLoader_getSystemResourceAsStream(ps);
    if (!is) return nullptr;
    McjGcKeep _kis(is);
    auto* prb = static_cast<McjPropertyResourceBundleObj*>(mcj_new_PropertyResourceBundle());
    McjGcKeep _kb(prb);
    try {
        rt_Properties_load_IS(prb->props, is);
    } catch (...) {
        try { rt_InputStream_close(is); } catch (...) {}
        throw;
    }
    rt_InputStream_close(is);
    return prb;
}

// ---------------------------------------------------------------------------
// 4. java.util.TimeZone
// ---------------------------------------------------------------------------
struct McjTimeZoneObj : McjObj {
    std::string id;
    int32_t raw_offset_ms = 0;

    McjTimeZoneObj(std::string i, int32_t off)
        : McjObj(&MCJ_CLS_java_util_TimeZone), id(std::move(i)), raw_offset_ms(off) {}

    McjString* j_toString() override {
        return mcj_str_from_utf8("TimeZone[id=\"" + id + "\",offset=" + std::to_string(raw_offset_ms) + "]");
    }
    bool j_equals(McjObj* o) override {
        auto* t = dynamic_cast<McjTimeZoneObj*>(o);
        return t && t->id == id && t->raw_offset_ms == raw_offset_ms;
    }
    int32_t j_hashCode() override { return raw_offset_ms ^ static_cast<int32_t>(std::hash<std::string>{}(id)); }
};

bool parse_gmt_offset(const std::string& id, std::string& norm_id, int32_t& out_ms) {
    if (id == "UTC" || id == "GMT" || id == "Z" || id == "UCT" || id == "Etc/UTC" || id == "Etc/GMT") {
        norm_id = (id == "Z") ? "UTC" : id;
        out_ms = 0;
        return true;
    }
    size_t pos = 0;
    if (id.rfind("GMT", 0) == 0 || id.rfind("UTC", 0) == 0) {
        pos = 3;
    } else if (!id.empty() && (id[0] == '+' || id[0] == '-')) {
        pos = 0;
    } else {
        return false;
    }
    if (pos >= id.size() || (id[pos] != '+' && id[pos] != '-')) return false;
    int sign = (id[pos] == '+') ? 1 : -1;
    ++pos;
    auto read_digits = [&](size_t max_d, int& val) -> size_t {
        size_t cnt = 0;
        val = 0;
        while (pos < id.size() && cnt < max_d && std::isdigit(static_cast<unsigned char>(id[pos]))) {
            val = val * 10 + (id[pos] - '0');
            ++pos;
            ++cnt;
        }
        return cnt;
    };
    int hh = 0, mm = 0;
    size_t hd = read_digits(2, hh);
    if (hd == 0) return false;
    if (pos < id.size()) {
        if (id[pos] == ':') ++pos;
        if (read_digits(2, mm) != 2) return false;
    }
    if (pos != id.size() || hh > 23 || mm > 59) return false;
    out_ms = sign * (hh * 3600 + mm * 60) * 1000;
    char buf[16];
    std::snprintf(buf, sizeof(buf), "GMT%c%02d:%02d", sign >= 0 ? '+' : '-', hh, mm);
    norm_id = buf;
    return true;
}

std::mutex& tz_mutex() {
    static auto* m = new std::mutex();
    return *m;
}

McjTimeZoneObj*& tz_default_slot() {
    static McjTimeZoneObj* def = nullptr;
    return def;
}

McjTimeZoneObj* get_default_tz() {
    std::lock_guard<std::mutex> lk(tz_mutex());
    McjTimeZoneObj*& def = tz_default_slot();
    if (!def) {
        std::string want;
        if (McjObj* prop = rt_System_getProperty(mcj_str_from_utf8("user.timezone"))) {
            want = str_to_utf8(prop);
        } else if (const char* env_tz = std::getenv("TZ"); env_tz && *env_tz) {
            want = env_tz;
        }
        std::string norm = "UTC";
        int32_t off = 0;
        if (!want.empty()) {
            std::string n2;
            int32_t o2 = 0;
            if (parse_gmt_offset(want, n2, o2)) {
                norm = std::move(n2);
                off = o2;
            }
        }
        def = new McjTimeZoneObj(norm, off);
        mcj_gc_pin_object(def);
    }
    return def;
}

// ---------------------------------------------------------------------------
// 5. java.net.InetAddress
// ---------------------------------------------------------------------------
struct McjInetAddressObj : McjObj {
    std::string host;
    uint8_t addr[16] = {};
    int32_t len = 4;

    McjInetAddressObj(std::string h, const uint8_t* bytes, int32_t n)
        : McjObj(&MCJ_CLS_java_net_InetAddress), host(std::move(h)), len(n) {
        if (bytes && n > 0 && n <= 16) std::memcpy(addr, bytes, static_cast<size_t>(n));
    }

    std::string ip_string() const {
        if (len == 4) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", addr[0], addr[1], addr[2], addr[3]);
            return buf;
        }
        char buf[64];
        size_t pos = 0;
        for (int i = 0; i < 16; i += 2) {
            uint16_t w = static_cast<uint16_t>((addr[i] << 8) | addr[i + 1]);
            pos += static_cast<size_t>(std::snprintf(buf + pos, sizeof(buf) - pos, i == 0 ? "%x" : ":%x", w));
        }
        return std::string(buf, pos);
    }

    McjString* j_toString() override { return mcj_str_from_utf8(host + "/" + ip_string()); }

    bool j_equals(McjObj* o) override {
        auto* a = dynamic_cast<McjInetAddressObj*>(o);
        return a && a->len == len && std::memcmp(a->addr, addr, static_cast<size_t>(len)) == 0;
    }

    int32_t j_hashCode() override {
        if (len == 4) {
            return (static_cast<int32_t>(addr[0]) << 24) | (static_cast<int32_t>(addr[1]) << 16) |
                   (static_cast<int32_t>(addr[2]) << 8) | static_cast<int32_t>(addr[3]);
        }
        uint32_t h = 0;
        for (int i = 0; i < len; ++i) h = h * 31u + addr[i];
        return static_cast<int32_t>(h);
    }
};

bool parse_ipv4(const std::string& s, uint8_t out[4]) {
    size_t pos = 0;
    for (int part = 0; part < 4; ++part) {
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
        int val = 0;
        int digits = 0;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
            val = val * 10 + (s[pos] - '0');
            if (val > 255) return false;
            ++pos;
            ++digits;
        }
        if (digits == 0) return false;
        out[part] = static_cast<uint8_t>(val);
        if (part < 3) {
            if (pos >= s.size() || s[pos] != '.') return false;
            ++pos;
        }
    }
    return pos == s.size();
}

McjInetAddressObj* loopback_inet() {
    static std::once_flag once;
    static McjInetAddressObj* inst = nullptr;
    std::call_once(once, []() {
        const uint8_t lo[4] = { 127, 0, 0, 1 };
        inst = new McjInetAddressObj("localhost", lo, 4);
        mcj_gc_pin_object(inst);
    });
    return inst;
}

} // namespace

// ---------------------------------------------------------------------------
// Builtin McjClassInfo definitions (cls_ids 607..619; 605..606 reserved)
// ---------------------------------------------------------------------------
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_lang_Module, 607, "java/lang/Module", "java.lang.Module",
                    MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0,
                    sizeof(McjModuleObj), nullptr);
static McjSlot rb_clinit_tramp(McjObj*, const McjSlot*, int32_t) {
    static std::once_flag once;
    std::call_once(once, []() {
        const McjClassInfo* ci1 = mcj_find_class_info("java/util/ResourceBundle$1");
        const McjClassInfo* cis = mcj_find_class_info("jdk/internal/access/SharedSecrets");
        if (!ci1 || !cis || !ci1->new_instance_fn) return;
        const McjMethodInfo* ctor = find_method_hierarchy(ci1, "<init>", "()V");
        const McjMethodInfo* setter = find_method_hierarchy(
            cis, "setJavaUtilResourceBundleAccess",
            "(Ljdk/internal/access/JavaUtilResourceBundleAccess;)V");
        if (!ctor || !setter) return;
        McjObj* inst = ci1->new_instance_fn();
        McjGcKeep _ki(inst);
        ctor->invoke(inst, nullptr, 0);
        mcj_gc_pin_object(inst);
        McjSlot arg{};
        arg.r = inst;
        setter->invoke(nullptr, &arg, 1);
    });
    return McjSlot{};
}
static const McjMethodInfo kResourceBundleMethods[] = {
    { "<clinit>", "()V", MCJ_ACC_STATIC, rb_clinit_tramp },
};
const McjClassInfo MCJ_CLS_java_util_ResourceBundle = {
    608, "java/util/ResourceBundle", "java.util.ResourceBundle",
    MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0,
    nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr,
    nullptr, 0, kResourceBundleMethods, 1, nullptr, nullptr
};
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_util_ListResourceBundle, 609, "java/util/ListResourceBundle", "java.util.ListResourceBundle",
                    MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_ResourceBundle, nullptr, 0,
                    sizeof(McjObj), nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_util_PropertyResourceBundle, 610, "java/util/PropertyResourceBundle", "java.util.PropertyResourceBundle",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_ResourceBundle, nullptr, 0,
                    sizeof(McjPropertyResourceBundleObj), mcj_new_PropertyResourceBundle);
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_util_MissingResourceException, 611, "java/util/MissingResourceException", "java.util.MissingResourceException",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_RuntimeException, kStubSerIfaces, 1,
                    sizeof(McjMissingResourceExObj), mcj_new_MissingResourceException);
MCJ_STUB_CLASS_INFO(MCJ_CLS_sun_security_util_Debug, 612, "sun/security/util/Debug", "sun.security.util.Debug",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0,
                    sizeof(McjObj), nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_lang_module_ModuleFinder, 613, "java/lang/module/ModuleFinder", "java.lang.module.ModuleFinder",
                    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0,
                    0, nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_util_TimeZone, 614, "java/util/TimeZone", "java.util.TimeZone",
                    MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kStubSerCloneIfaces, 2,
                    sizeof(McjTimeZoneObj), nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_jdk_internal_misc_VM, 615, "jdk/internal/misc/VM", "jdk.internal.misc.VM",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0,
                    0, nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_jdk_internal_misc_CDS, 616, "jdk/internal/misc/CDS", "jdk.internal.misc.CDS",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0,
                    0, nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_jdk_internal_loader_BootLoader, 617, "jdk/internal/loader/BootLoader", "jdk.internal.loader.BootLoader",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0,
                    0, nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_net_InetAddress, 618, "java/net/InetAddress", "java.net.InetAddress",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kStubSerIfaces, 1,
                    sizeof(McjInetAddressObj), nullptr);
MCJ_STUB_CLASS_INFO(MCJ_CLS_java_net_UnknownHostException, 619, "java/net/UnknownHostException", "java.net.UnknownHostException",
                    MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_IOException, kStubSerIfaces, 1,
                    sizeof(McjThrowable), mcj_new_UnknownHostException);

#undef MCJ_STUB_CLASS_INFO

extern "C" {

// Factories
McjObj* mcj_new_PropertyResourceBundle() {
    auto* prb = mcj_alloc<McjPropertyResourceBundleObj>();
    McjGcKeep _kp(prb);
    prb->props = mcj_new_Properties();
    return prb;
}
McjObj* mcj_new_MissingResourceException() { return mcj_alloc<McjMissingResourceExObj>(); }
McjObj* mcj_new_UnknownHostException() { return mcj_alloc<McjThrowable>(&MCJ_CLS_java_net_UnknownHostException); }

// java.lang.Module & Class/ClassLoader module helpers
McjObj* rt_Class_getModule(McjObj* self) {
    const McjClassInfo* ci = static_cast<McjClass*>(mcj_check_null(self))->target;
    if (ci && ci->name) {
        std::string_view nm(ci->name);
        if (nm.rfind("com/sun/tools/javac/", 0) == 0 || nm.rfind("com/sun/source/", 0) == 0 ||
            nm.rfind("com/sun/tools/doclint/", 0) == 0) {
            return get_module_singleton("jdk.compiler", true);
        }
    }
    return get_module_singleton("", false);
}
McjObj* rt_ClassLoader_getUnnamedModule(McjObj* /*self*/) { return get_module_singleton("", false); }
int32_t rt_ClassLoader_registerAsParallelCapable() { return 1; }
int32_t rt_Module_isNamed(McjObj* self) { return static_cast<McjModuleObj*>(mcj_check_null(self))->named ? 1 : 0; }
McjObj* rt_Module_getName(McjObj* self) {
    auto* m = static_cast<McjModuleObj*>(mcj_check_null(self));
    return m->named ? mcj_str_from_utf8(m->name) : nullptr;
}
McjObj* rt_Module_getClassLoader(McjObj* self) {
    mcj_check_null(self);
    return rt_ClassLoader_getSystemClassLoader();
}
McjObj* rt_Module_getResourceAsStream(McjObj* self, McjObj* name) {
    mcj_check_null(self);
    return rt_ClassLoader_getSystemResourceAsStream(name);
}
McjObj* rt_Module_addReads(McjObj* self, McjObj* /*other*/) { return mcj_check_null(self); }
McjObj* rt_Module_addExports(McjObj* self, McjObj* /*pn*/, McjObj* /*other*/) { return mcj_check_null(self); }
McjObj* rt_Module_addOpens(McjObj* self, McjObj* /*pn*/, McjObj* /*other*/) { return mcj_check_null(self); }
McjObj* rt_Module_addUses(McjObj* self, McjObj* /*svc*/) { return mcj_check_null(self); }
int32_t rt_Module_canRead(McjObj* self, McjObj* /*other*/) { mcj_check_null(self); return 1; }
int32_t rt_Module_isExported_S(McjObj* self, McjObj* /*pn*/) { mcj_check_null(self); return 1; }
int32_t rt_Module_isExported_SM(McjObj* self, McjObj* /*pn*/, McjObj* /*other*/) { mcj_check_null(self); return 1; }
int32_t rt_Module_isOpen_S(McjObj* self, McjObj* /*pn*/) { mcj_check_null(self); return 1; }
int32_t rt_Module_isOpen_SM(McjObj* self, McjObj* /*pn*/, McjObj* /*other*/) { mcj_check_null(self); return 1; }

// java.util.ResourceBundle / ListResourceBundle / PropertyResourceBundle / MissingResourceException
void rt_ResourceBundle_init(McjObj* /*self*/) {}
void rt_ListResourceBundle_init(McjObj* /*self*/) {}
void rt_PropertyResourceBundle_init_IS(McjObj* self, McjObj* is) {
    mcj_check_null(self);
    mcj_check_null(is);
    if (self->klass == &MCJ_CLS_java_util_PropertyResourceBundle) {
        rt_Properties_load_IS(static_cast<McjPropertyResourceBundleObj*>(self)->props, is);
    }
}
void rt_PropertyResourceBundle_init_Rdr(McjObj* self, McjObj* rdr) {
    mcj_check_null(self);
    mcj_check_null(rdr);
    if (self->klass == &MCJ_CLS_java_util_PropertyResourceBundle) {
        rt_Properties_load_Rdr(static_cast<McjPropertyResourceBundleObj*>(self)->props, rdr);
    }
}
McjObj* rt_ResourceBundle_getBundle_1(McjObj* base_name) {
    McjGcKeep _kb(base_name);
    return rt_ResourceBundle_getBundle_3(base_name, rt_Locale_getDefault(), nullptr);
}
McjObj* rt_ResourceBundle_getBundle_2(McjObj* base_name, McjObj* locale) {
    return rt_ResourceBundle_getBundle_3(base_name, locale, nullptr);
}
McjObj* rt_ResourceBundle_getBundle_3(McjObj* base_name, McjObj* locale, McjObj* cl) {
    std::string base = str_to_utf8(base_name);
    mcj_check_null(locale);
    McjGcKeep _kl(locale);
    McjGcKeep _kc(cl);
    std::string lang = str_to_utf8(rt_Locale_getLanguage(locale));
    std::string country = str_to_utf8(rt_Locale_getCountry(locale));

    bool use_cache = (cl == nullptr || cl == rt_ClassLoader_getSystemClassLoader());
    std::string cache_key;
    if (use_cache) {
        cache_key = base + "|" + lang + "|" + country;
        auto& rc = rb_cache();
        std::lock_guard<std::mutex> lk(rc.mu);
        auto it = rc.by_key.find(cache_key);
        if (it != rc.by_key.end()) return it->second;
    }

    std::vector<std::string> cands;
    if (!lang.empty() && !country.empty()) cands.push_back(base + "_" + lang + "_" + country);
    if (!lang.empty()) cands.push_back(base + "_" + lang);
    cands.push_back(base);

    McjObj* found = nullptr;
    for (const std::string& cand : cands) {
        found = try_load_single_bundle(cand, cl);
        if (found) break;
    }
    if (!found) {
        throw_missing_resource("Can't find bundle for base name " + base + ", locale " + lang +
                                   (country.empty() ? "" : "_" + country),
                               base + "_" + lang, "");
    }
    if (use_cache) {
        McjGcKeep _kf(found);
        auto& rc = rb_cache();
        std::lock_guard<std::mutex> lk(rc.mu);
        auto [it, inserted] = rc.by_key.emplace(cache_key, found);
        if (inserted) {
            mcj_gc_pin_object(found);
            rc.cached_objs.insert(found);
        } else {
            found = it->second;
        }
    }
    return found;
}
McjObj* rt_ResourceBundle_handleGetObject(McjObj* self, McjObj* key) {
    mcj_check_null(self);
    mcj_check_null(key);
    McjGcKeep _ks(self);
    McjGcKeep _kk(key);
    if (McjObj* map = rb_get_map(self)) {
        return rt_Map_get(map, key);
    }
    if (const McjMethodInfo* m = find_method_hierarchy(self->klass, "handleGetObject", "(Ljava/lang/String;)Ljava/lang/Object;")) {
        McjSlot arg{};
        arg.r = key;
        return m->invoke(self, &arg, 1).r;
    }
    return nullptr;
}
static void rb_set_meta(McjObj* self, McjObj* val, McjObj* RbMeta::* field) {
    mcj_check_null(self);
    McjGcKeep _ks(self), _kv(val);
    mcj_gc_pin_object(self);
    if (val) mcj_gc_pin_object(val);
    auto& rc = rb_cache();
    std::lock_guard<std::mutex> lk(rc.mu);
    rc.meta_by_obj[self].*field = val;
}
McjObj* rt_ResourceBundle_get_parent(McjObj* self) {
    mcj_check_null(self);
    auto& rc = rb_cache();
    std::lock_guard<std::mutex> lk(rc.mu);
    auto it = rc.meta_by_obj.find(self);
    return it != rc.meta_by_obj.end() ? it->second.parent : nullptr;
}
void rt_ResourceBundle_set_parent(McjObj* self, McjObj* parent) {
    rb_set_meta(self, parent, &RbMeta::parent);
}
McjObj* rt_ResourceBundle_get_locale(McjObj* self) {
    mcj_check_null(self);
    auto& rc = rb_cache();
    std::lock_guard<std::mutex> lk(rc.mu);
    auto it = rc.meta_by_obj.find(self);
    return it != rc.meta_by_obj.end() ? it->second.locale : nullptr;
}
void rt_ResourceBundle_set_locale(McjObj* self, McjObj* locale) {
    rb_set_meta(self, locale, &RbMeta::locale);
}
McjObj* rt_ResourceBundle_get_name(McjObj* self) {
    mcj_check_null(self);
    auto& rc = rb_cache();
    std::lock_guard<std::mutex> lk(rc.mu);
    auto it = rc.meta_by_obj.find(self);
    return it != rc.meta_by_obj.end() ? it->second.name : nullptr;
}
void rt_ResourceBundle_set_name(McjObj* self, McjObj* name) {
    rb_set_meta(self, name, &RbMeta::name);
}
void rt_ResourceBundle_uncheckedThrow(McjObj* t) {
    mcj_throw(t ? t : mcj_new_NullPointerException());
}
McjObj* rt_ResourceBundle_getObject(McjObj* self, McjObj* key) {
    mcj_check_null(self);
    mcj_check_null(key);
    McjGcKeep _ks(self);
    McjGcKeep _kk(key);
    for (McjObj* cur = self; cur != nullptr; cur = rt_ResourceBundle_get_parent(cur)) {
        McjGcKeep _kc(cur);
        McjObj* val = rt_ResourceBundle_handleGetObject(cur, key);
        if (val != nullptr) return val;
    }
    std::string ks = str_to_utf8(key);
    std::string cn = self->klass && self->klass->dot_name ? self->klass->dot_name : "java.util.ResourceBundle";
    throw_missing_resource("Can't find resource for bundle " + cn + ", key " + ks, cn, ks);
}
McjObj* rt_ResourceBundle_getString(McjObj* self, McjObj* key) {
    McjObj* val = rt_ResourceBundle_getObject(self, key);
    if (!mcj_instanceof(val, &MCJ_CLS_java_lang_String)) {
        mcj_throw_class_cast(val->klass, &MCJ_CLS_java_lang_String);
    }
    return val;
}
McjObj* rt_ResourceBundle_getStringArray(McjObj* self, McjObj* key) {
    McjObj* val = rt_ResourceBundle_getObject(self, key);
    if (!mcj_instanceof(val, &MCJ_CLS_ARR_STRING)) {
        mcj_throw_class_cast(val->klass, &MCJ_CLS_ARR_STRING);
    }
    return val;
}
int32_t rt_ResourceBundle_containsKey(McjObj* self, McjObj* key) {
    mcj_check_null(self);
    mcj_check_null(key);
    McjGcKeep _ks(self);
    McjGcKeep _kk(key);
    for (McjObj* cur = self; cur != nullptr; cur = rt_ResourceBundle_get_parent(cur)) {
        McjGcKeep _kc(cur);
        if (McjObj* map = rb_get_map(cur)) {
            if (rt_Map_containsKey(map, key)) return 1;
        } else if (rt_ResourceBundle_handleGetObject(cur, key) != nullptr) {
            return 1;
        }
    }
    return 0;
}
static McjObj* rb_dispatch_handleKeySet(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    if (const McjMethodInfo* m = find_method_hierarchy(self->klass, "handleKeySet", "()Ljava/util/Set;")) {
        return m->invoke(self, nullptr, 0).r;
    }
    return rt_ResourceBundle_handleKeySet(self);
}
McjObj* rt_ResourceBundle_handleKeySet(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    if (McjObj* map = rb_get_map(self)) {
        McjGcKeep _km(map);
        return rt_Map_keySet(map);
    }
    return rt_Collections_emptySet();
}
McjObj* rt_ResourceBundle_keySet(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    McjObj* parent = rt_ResourceBundle_get_parent(self);
    if (!parent) {
        if (McjObj* map = rb_get_map(self)) {
            McjGcKeep _km(map);
            McjObj* ks = rt_Map_keySet(map);
            McjGcKeep _kks(ks);
            return rt_Collections_unmodifiableSet(ks);
        }
        return rb_dispatch_handleKeySet(self);
    }
    McjObj* out = mcj_new_HashSet();
    McjGcKeep _ko(out);
    for (McjObj* cur = self; cur != nullptr; cur = rt_ResourceBundle_get_parent(cur)) {
        McjGcKeep _kc(cur);
        McjObj* ks = rb_dispatch_handleKeySet(cur);
        if (ks) {
            McjGcKeep _kks(ks);
            rt_Collection_addAll(out, ks);
        }
    }
    return rt_Collections_unmodifiableSet(out);
}
McjObj* rt_ResourceBundle_getKeys(McjObj* self) {
    mcj_check_null(self);
    McjObj* ks = rt_ResourceBundle_keySet(self);
    McjGcKeep _kks(ks);
    return rt_Collections_enumeration(ks);
}
void rt_ResourceBundle_clearCache() {
    auto& rc = rb_cache();
    std::lock_guard<std::mutex> lk(rc.mu);
    rc.by_key.clear();
    rc.cached_objs.clear();
    rc.list_maps.clear();
}
void rt_ResourceBundle_clearCache_CL(McjObj* /*cl*/) { rt_ResourceBundle_clearCache(); }
void rt_MissingResourceException_init(McjObj* self, McjObj* msg, McjObj* cls_name, McjObj* key) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_util_MissingResourceException) {
        rt_Throwable_init_S(self, msg);
        return;
    }
    McjGcKeep _ks(self), _km(msg), _kc(cls_name), _kk(key);
    auto* ex = static_cast<McjMissingResourceExObj*>(self);
    ex->detail_message = static_cast<McjString*>(msg);
    ex->class_name = static_cast<McjString*>(cls_name);
    ex->key = static_cast<McjString*>(key);
    ex->capture_stack_trace();
}
McjObj* rt_MissingResourceException_getClassName(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_util_MissingResourceException) return nullptr;
    return static_cast<McjMissingResourceExObj*>(self)->class_name;
}
McjObj* rt_MissingResourceException_getKey(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_util_MissingResourceException) return nullptr;
    return static_cast<McjMissingResourceExObj*>(self)->key;
}

// sun.security.util.Debug
McjObj* rt_SunDebug_getInstance_1(McjObj* /*opt*/) { return nullptr; }
McjObj* rt_SunDebug_getInstance_2(McjObj* /*opt*/, McjObj* /*pfx*/) { return nullptr; }
int32_t rt_SunDebug_isOn(McjObj* /*opt*/) { return 0; }
int32_t rt_SunDebug_isVerbose() { return 0; }
void rt_SunDebug_println_0(McjObj* /*self*/) {}
void rt_SunDebug_println_S(McjObj* /*self*/, McjObj* /*msg*/) {}
void rt_SunDebug_println_O(McjObj* /*self*/, McjObj* /*obj*/, McjObj* /*msg*/) {}
void rt_SunDebug_println_static(McjObj* /*pfx*/, McjObj* /*msg*/) {}

// java.lang.module.ModuleFinder
static McjObj* empty_module_finder() {
    static std::once_flag once;
    static McjObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjObj(&MCJ_CLS_java_lang_module_ModuleFinder);
        mcj_gc_pin_object(inst);
    });
    return inst;
}
McjObj* rt_ModuleFinder_of(McjObj* entries) {
    mcj_check_null(entries);
    return empty_module_finder();
}
McjObj* rt_ModuleFinder_ofSystem() { return empty_module_finder(); }
McjObj* rt_ModuleFinder_compose(McjObj* finders) {
    mcj_check_null(finders);
    return empty_module_finder();
}
McjObj* rt_ModuleFinder_find(McjObj* self, McjObj* name) {
    mcj_check_null(self);
    mcj_check_null(name);
    return rt_Optional_empty();
}
McjObj* rt_ModuleFinder_findAll(McjObj* self) {
    mcj_check_null(self);
    return rt_Collections_emptySet();
}

// java.util.TimeZone
static McjTimeZoneObj* as_tz(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_util_TimeZone) {
        mcj_throw_uoe("TimeZone subclass not supported");
    }
    return static_cast<McjTimeZoneObj*>(self);
}
McjObj* rt_TimeZone_getDefault() {
    McjTimeZoneObj* def = get_default_tz();
    std::string id = def->id;
    int32_t off = def->raw_offset_ms;
    return mcj_alloc<McjTimeZoneObj>(std::move(id), off);
}
void rt_TimeZone_setDefault(McjObj* tz_obj) {
    if (!tz_obj) {
        std::lock_guard<std::mutex> lk(tz_mutex());
        tz_default_slot() = nullptr;
        return;
    }
    McjTimeZoneObj* tz = as_tz(tz_obj);
    std::string id = tz->id;
    int32_t off = tz->raw_offset_ms;
    auto* copy = new McjTimeZoneObj(std::move(id), off);
    mcj_gc_pin_object(copy);
    std::lock_guard<std::mutex> lk(tz_mutex());
    tz_default_slot() = copy;
}
McjObj* rt_TimeZone_getTimeZone_S(McjObj* id_obj) {
    std::string id = str_to_utf8(id_obj);
    std::string norm = "GMT";
    int32_t off = 0;
    parse_gmt_offset(id, norm, off);
    return mcj_alloc<McjTimeZoneObj>(std::move(norm), off);
}
McjObj* rt_TimeZone_getID(McjObj* self) {
    std::string id = as_tz(self)->id;
    return mcj_str_from_utf8(id);
}
void rt_TimeZone_setID(McjObj* self, McjObj* id_obj) {
    as_tz(self)->id = str_to_utf8(id_obj);
}
int32_t rt_TimeZone_getRawOffset(McjObj* self) {
    return as_tz(self)->raw_offset_ms;
}
void rt_TimeZone_setRawOffset(McjObj* self, int32_t off) {
    as_tz(self)->raw_offset_ms = off;
}
int32_t rt_TimeZone_getOffset_J(McjObj* self, int64_t /*date*/) {
    return as_tz(self)->raw_offset_ms;
}
int32_t rt_TimeZone_getOffset_6I(McjObj* self, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) {
    return as_tz(self)->raw_offset_ms;
}
int32_t rt_TimeZone_getOffsets(McjObj* self, int64_t /*date*/, McjObj* offsets) {
    int32_t raw = as_tz(self)->raw_offset_ms;
    int32_t dst = 0;
    if (offsets) {
        auto* ia = static_cast<McjIntArray*>(offsets);
        if (ia->elems.size() < 2) {
            mcj_throw_aioobe(ia->elems.empty() ? 0 : 1, static_cast<int32_t>(ia->elems.size()));
        }
        ia->elems[0] = raw;
        ia->elems[1] = dst;
    }
    return raw + dst;
}
int32_t rt_TimeZone_hasSameRules(McjObj* self, McjObj* other) {
    McjTimeZoneObj* a = as_tz(self);
    return (other && other->klass == &MCJ_CLS_java_util_TimeZone &&
            a->raw_offset_ms == static_cast<McjTimeZoneObj*>(other)->raw_offset_ms) ? 1 : 0;
}
int32_t rt_TimeZone_getDSTSavings(McjObj* self) { mcj_check_null(self); return 0; }
int32_t rt_TimeZone_useDaylightTime(McjObj* self) { mcj_check_null(self); return 0; }
int32_t rt_TimeZone_inDaylightTime(McjObj* self, McjObj* /*date*/) { mcj_check_null(self); return 0; }
McjObj* rt_TimeZone_getAvailableIDs() {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, 2);
    McjGcKeep _ka(arr);
    arr->elems[0] = mcj_str_from_utf8("GMT");
    arr->elems[1] = mcj_str_from_utf8("UTC");
    return arr;
}
McjObj* rt_TimeZone_clone(McjObj* self) {
    McjTimeZoneObj* tz = as_tz(self);
    std::string id = tz->id;
    int32_t off = tz->raw_offset_ms;
    return mcj_alloc<McjTimeZoneObj>(std::move(id), off);
}

// jdk.internal.misc.VM
int32_t rt_VM_isBooted() { return 1; }
int32_t rt_VM_isModuleSystemInited() { return 1; }
int32_t rt_VM_initLevel() { return 4; }
McjObj* rt_VM_getSavedProperty(McjObj* key) { return rt_System_getProperty(key); }
McjObj* rt_VM_getSavedProperties() { return rt_System_getProperties(); }
McjObj* rt_VM_getRuntimeArguments() { return mcj_new_obj_array(&MCJ_CLS_java_lang_String, 0); }
void rt_VM_initialize() {}
int64_t rt_VM_getNanoTimeAdjustment(int64_t offset_in_seconds) {
#ifdef _WIN32
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
    auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs);
    int64_t sec_val = secs.count();
    int64_t nsec_val = nsecs.count();
    if (nsec_val < 0) {
        --sec_val;
        nsec_val += 1000000000LL;
    }
#else
    struct timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    int64_t sec_val = static_cast<int64_t>(ts.tv_sec);
    int64_t nsec_val = static_cast<int64_t>(ts.tv_nsec);
#endif
    __extension__ using i128 = __int128;
    i128 diff = static_cast<i128>(sec_val) - static_cast<i128>(offset_in_seconds);
    if (diff < -static_cast<i128>(4294967296LL) || diff > static_cast<i128>(4294967295LL)) {
        return -1;
    }
    return static_cast<int64_t>(diff * 1000000000LL + static_cast<i128>(nsec_val));
}
McjObj* rt_VM_latestUserDefinedLoader() { return rt_ClassLoader_getSystemClassLoader(); }
int32_t rt_VM_isDirectMemoryPageAligned() { return 0; }
int64_t rt_VM_maxDirectMemory() { return 64LL << 20; }

// jdk.internal.misc.CDS
int32_t rt_CDS_false() { return 0; }
int32_t rt_CDS_getCDSConfigStatus() { return 0; }
void rt_CDS_initializeFromArchive(McjObj* /*cls*/) {}
int64_t rt_CDS_getRandomSeedForDumping() { return 0; }
void rt_CDS_defineArchivedModules(McjObj* /*pl*/, McjObj* /*sl*/) {}
void rt_CDS_logLambdaFormInvoker(McjObj* /*line*/) {}

// jdk.internal.loader.BootLoader
McjObj* rt_BootLoader_getUnnamedModule() { return get_module_singleton("", false); }
McjObj* rt_BootLoader_getSystemPackageNames() { return mcj_new_obj_array(&MCJ_CLS_java_lang_String, 0); }
McjObj* rt_BootLoader_getSystemPackageLocation(McjObj* /*name*/) { return nullptr; }
void rt_BootLoader_loadLibrary(McjObj* name) { rt_System_loadLibrary(name); }
McjObj* rt_BootLoader_findResourceAsStream(McjObj* /*mn*/, McjObj* /*name*/) { return nullptr; }
int32_t rt_BootLoader_hasClassPath() { return 0; }

// java.net.InetAddress & UnknownHostException
McjObj* rt_InetAddress_getLoopbackAddress() { return loopback_inet(); }
McjObj* rt_InetAddress_getLocalHost() { return loopback_inet(); }
McjObj* rt_InetAddress_getByName(McjObj* host_obj) {
    if (!host_obj) return loopback_inet();
    std::string h = str_to_utf8(host_obj);
    if (h.empty() || h == "localhost") return loopback_inet();
    if (h == "::1") {
        uint8_t lo6[16] = {};
        lo6[15] = 1;
        return mcj_alloc<McjInetAddressObj>("", lo6, 16);
    }
    uint8_t v4[4] = {};
    if (parse_ipv4(h, v4)) {
        return mcj_alloc<McjInetAddressObj>("", v4, 4);
    }
    throw_unknown_host(h);
}
McjObj* rt_InetAddress_getAllByName(McjObj* host_obj) {
    McjObj* addr = rt_InetAddress_getByName(host_obj);
    McjGcKeep _ka(addr);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_net_InetAddress, 1);
    arr->elems[0] = addr;
    return arr;
}
McjObj* rt_InetAddress_getByAddress_B(McjObj* bytes_obj) {
    return rt_InetAddress_getByAddress_SB(nullptr, bytes_obj);
}
McjObj* rt_InetAddress_getByAddress_SB(McjObj* host_obj, McjObj* bytes_obj) {
    if (!bytes_obj) throw_unknown_host("addr is of illegal length");
    auto* ba = static_cast<McjByteArray*>(bytes_obj);
    if (ba->elems.size() != 4 && ba->elems.size() != 16) {
        throw_unknown_host("addr is of illegal length");
    }
    uint8_t tmp[16];
    int32_t n = static_cast<int32_t>(ba->elems.size());
    std::memcpy(tmp, ba->elems.data(), static_cast<size_t>(n));
    std::string h = host_obj ? str_to_utf8(host_obj) : "";
    return mcj_alloc<McjInetAddressObj>(std::move(h), tmp, n);
}
McjObj* rt_InetAddress_getHostAddress(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjInetAddressObj*>(mcj_check_null(self))->ip_string());
}
McjObj* rt_InetAddress_getHostName(McjObj* self) {
    auto* a = static_cast<McjInetAddressObj*>(mcj_check_null(self));
    return mcj_str_from_utf8(a->host.empty() ? a->ip_string() : a->host);
}
McjObj* rt_InetAddress_getAddress(McjObj* self) {
    auto* a = static_cast<McjInetAddressObj*>(mcj_check_null(self));
    McjGcKeep _ka(a);
    auto* ba = static_cast<McjByteArray*>(mcj_new_prim_array(kJvmTByte, a->len));
    std::memcpy(ba->elems.data(), a->addr, static_cast<size_t>(a->len));
    return ba;
}
int32_t rt_InetAddress_isLoopbackAddress(McjObj* self) {
    auto* a = static_cast<McjInetAddressObj*>(mcj_check_null(self));
    if (a->len == 4) return a->addr[0] == 127 ? 1 : 0;
    for (int i = 0; i < 15; ++i) {
        if (a->addr[i] != 0) return 0;
    }
    return a->addr[15] == 1 ? 1 : 0;
}
int32_t rt_InetAddress_isAnyLocalAddress(McjObj* self) {
    auto* a = static_cast<McjInetAddressObj*>(mcj_check_null(self));
    for (int i = 0; i < a->len; ++i) {
        if (a->addr[i] != 0) return 0;
    }
    return 1;
}

// Small collection/stream/locale wrappers (kept out of mcj_rt_util.cpp)
McjObj* rt_HashMap_newHashMap(int32_t num_mappings) {
    if (num_mappings < 0) mcj_throw_iae("Negative number of mappings");
    int64_t cap = (static_cast<int64_t>(num_mappings) * 4 + 2) / 3;
    if (cap > 1073741824LL) cap = 1073741824LL;
    McjObj* m = mcj_new_HashMap();
    McjGcKeep _km(m);
    rt_Map_init_I(m, static_cast<int32_t>(cap));
    return m;
}
McjObj* rt_HashSet_newHashSet(int32_t num_elements) {
    if (num_elements < 0) mcj_throw_iae("Negative number of elements");
    int64_t cap = (static_cast<int64_t>(num_elements) * 4 + 2) / 3;
    if (cap > 1073741824LL) cap = 1073741824LL;
    McjObj* s = mcj_new_HashSet();
    McjGcKeep _ks(s);
    rt_Set_init_I(s, static_cast<int32_t>(cap));
    return s;
}
McjObj* rt_Map_ofEntries(McjObj* entries_obj) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(entries_obj));
    McjGcKeep _ka(arr);
    McjObj* m = rt_HashMap_newHashMap(static_cast<int32_t>(arr->elems.size()));
    McjGcKeep _km(m);
    for (McjObj* entry : arr->elems) {
        mcj_check_null(entry);
        McjObj* k = mcj_check_null(rt_MapEntry_getKey(entry));
        McjGcKeep _kk(k);
        McjObj* v = mcj_check_null(rt_MapEntry_getValue(entry));
        McjGcKeep _kv(v);
        if (rt_Map_containsKey(m, k)) mcj_throw_iae("duplicate key");
        rt_Map_put(m, k, v);
    }
    return rt_Collections_unmodifiableMap(m);
}
McjObj* rt_EnumSet_of_4(McjObj* e1, McjObj* e2, McjObj* e3, McjObj* e4) {
    McjGcKeep _k4(e4);
    McjObj* s = rt_EnumSet_of_3(e1, e2, e3);
    McjGcKeep _ks(s);
    rt_Collection_add(s, e4);
    return s;
}
McjObj* rt_EnumSet_of_5(McjObj* e1, McjObj* e2, McjObj* e3, McjObj* e4, McjObj* e5) {
    McjGcKeep _k4(e4);
    McjGcKeep _k5(e5);
    McjObj* s = rt_EnumSet_of_3(e1, e2, e3);
    McjGcKeep _ks(s);
    rt_Collection_add(s, e4);
    rt_Collection_add(s, e5);
    return s;
}
McjObj* rt_Stream_findAny(McjObj* self) { return rt_Stream_findFirst(self); }
McjObj* rt_Locale_getDefault_Cat(McjObj* cat) {
    mcj_check_null(cat);
    return rt_Locale_getDefault();
}
McjObj* rt_Locale_forLanguageTag(McjObj* tag_obj) {
    std::string tag = str_to_utf8(tag_obj);
    if (tag.empty() || tag == "und") return mcj_locale_root();
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < tag.size()) {
        size_t sep = tag.find_first_of("-_", pos);
        if (sep == std::string::npos) {
            parts.push_back(tag.substr(pos));
            break;
        }
        parts.push_back(tag.substr(pos, sep - pos));
        pos = sep + 1;
    }
    std::string lang = parts.empty() ? std::string() : parts[0];
    std::string script, country, variant;
    size_t i = 1;
    if (i < parts.size() && parts[i].size() == 4 &&
        std::isalpha(static_cast<unsigned char>(parts[i][0]))) {
        script = parts[i++];
    }
    if (i < parts.size() &&
        ((parts[i].size() == 2 && std::isalpha(static_cast<unsigned char>(parts[i][0]))) ||
         (parts[i].size() == 3 && std::isdigit(static_cast<unsigned char>(parts[i][0]))))) {
        country = parts[i++];
    }
    if (i < parts.size() && parts[i].size() >= 4) {
        variant = parts[i];
    }
    McjString* ls = mcj_str_from_utf8(lang);
    McjGcKeep _k0(ls);
    McjString* ss = mcj_str_from_utf8(script);
    McjGcKeep _k1(ss);
    McjString* cs = mcj_str_from_utf8(country);
    McjGcKeep _k2(cs);
    McjString* vs = mcj_str_from_utf8(variant);
    McjGcKeep _k3(vs);
    return rt_Locale_getInstance_5(ls, ss, cs, vs, nullptr);
}
int32_t rt_Locale_hasExtensions(McjObj* self) { mcj_check_null(self); return 0; }
McjObj* rt_Locale_getUnicodeLocaleType(McjObj* self, McjObj* key) {
    mcj_check_null(self);
    mcj_check_null(key);
    return nullptr;
}
McjObj* rt_Locale_getDisplayName(McjObj* self) { return mcj_check_null(self)->j_toString(); }
McjObj* rt_TimeZone_getDisplayName_ZIL(McjObj* self, int32_t, int32_t, McjObj* loc) {
    mcj_check_null(loc);
    return rt_TimeZone_getID(self);
}
McjObj* mcj_no_timezone() { return nullptr; }
McjObj* rt_Set_of_8(McjObj* a, McjObj* b, McjObj* c, McjObj* d, McjObj* e, McjObj* f, McjObj* g, McjObj* h) {
    McjObj* raw[8] = { a, b, c, d, e, f, g, h };
    McjGcKeep _k0(a), _k1(b), _k2(c), _k3(d), _k4(e), _k5(f), _k6(g), _k7(h);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 8);
    for (int i = 0; i < 8; ++i) arr->elems[i] = raw[i];
    return rt_Set_of_arr(arr);
}
McjObj* rt_Set_of_9(McjObj* a, McjObj* b, McjObj* c, McjObj* d, McjObj* e, McjObj* f, McjObj* g, McjObj* h, McjObj* i0) {
    McjObj* raw[9] = { a, b, c, d, e, f, g, h, i0 };
    McjGcKeep _k0(a), _k1(b), _k2(c), _k3(d), _k4(e), _k5(f), _k6(g), _k7(h), _k8(i0);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 9);
    for (int i = 0; i < 9; ++i) arr->elems[i] = raw[i];
    return rt_Set_of_arr(arr);
}
void rt_LinkedHashSet_init_IF(McjObj* self, int32_t cap, float /*lf*/) { rt_Set_init_I(self, cap); }
McjObj* rt_EnumSet_clone(McjObj* self) { return rt_EnumSet_copyOf(self); }
McjObj* rt_UncheckedIOException_getCause(McjObj* self) { return rt_Throwable_getCause(self); }
void rt_AIOOBE_init_I(McjObj* self, int32_t idx) {
    McjGcKeep _ks(self);
    rt_Throwable_init_S(self, mcj_str_from_utf8("Array index out of range: " + std::to_string(idx)));
}
McjObj* rt_Class_getProtectionDomain(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_Lookup_ensureInitialized(McjObj* self, McjObj* target) {
    mcj_check_null(self);
    mcj_check_null(target);
    McjGcKeep _kt(target);
    const McjClassInfo* ci = static_cast<McjClass*>(target)->target;
    if (ci) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const McjMethodInfo& m = ci->methods[i];
            if (m.invoke && std::strcmp(m.name, "<clinit>") == 0 && std::strcmp(m.desc, "()V") == 0) {
                m.invoke(nullptr, nullptr, 0);
                break;
            }
        }
    }
    return target;
}
McjObj* rt_AccessController_getContext() { return nullptr; }
void rt_ServiceLoader_reload(McjObj* self) { mcj_check_null(self); }
McjObj* rt_Stream_reduce_1(McjObj* self, McjObj* op) {
    mcj_check_null(self);
    mcj_check_null(op);
    McjGcKeep _ko(op);
    McjObj* it = rt_Stream_iterator(self);
    McjGcKeep _ki(it);
    if (!rt_Iterator_hasNext(it)) return rt_Optional_empty();
    McjObj* acc = rt_Iterator_next(it);
    while (rt_Iterator_hasNext(it)) {
        McjGcKeep _ka(acc);
        McjObj* next = rt_Iterator_next(it);
        McjGcKeep _kn(next);
        acc = op->j_biApply(acc, next);
    }
    return rt_Optional_of(acc);
}

// java.util.AbstractQueue default methods for Java subclasses (e.g. javac Todo)
int32_t rt_AbstractQueue_add(McjObj* self, McjObj* e) {
    mcj_check_null(self);
    if (self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (const McjMethodInfo* offer = find_method_hierarchy(self->klass, "offer", "(Ljava/lang/Object;)Z")) {
            McjSlot arg{};
            arg.r = e;
            if (offer->invoke(self, &arg, 1).i != 0) return 1;
            mcj_throw_ise("Queue full");
        }
    }
    return rt_Collection_add(self, e);
}
McjObj* rt_AbstractQueue_remove(McjObj* self) {
    mcj_check_null(self);
    McjObj* x = nullptr;
    if (self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (const McjMethodInfo* poll = find_method_hierarchy(self->klass, "poll", "()Ljava/lang/Object;")) {
            x = poll->invoke(self, nullptr, 0).r;
            if (!x) mcj_throw_nsee();
            return x;
        }
    }
    x = rt_Deque_poll(self);
    if (!x) mcj_throw_nsee();
    return x;
}
McjObj* rt_AbstractQueue_element(McjObj* self) {
    mcj_check_null(self);
    if (self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (const McjMethodInfo* peek = find_method_hierarchy(self->klass, "peek", "()Ljava/lang/Object;")) {
            McjObj* x = peek->invoke(self, nullptr, 0).r;
            if (!x) mcj_throw_nsee();
            return x;
        }
    }
    McjObj* x = rt_Deque_peek(self);
    if (!x) mcj_throw_nsee();
    return x;
}
void rt_AbstractQueue_clear(McjObj* self) {
    mcj_check_null(self);
    if (self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (const McjMethodInfo* poll = find_method_hierarchy(self->klass, "poll", "()Ljava/lang/Object;")) {
            McjGcKeep _ks(self);
            while (poll->invoke(self, nullptr, 0).r != nullptr) {}
            return;
        }
    }
    rt_Collection_clear(self);
}

} // extern "C"
