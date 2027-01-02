// JNI 1.8 for the sealed, non-moving AOT runtime. Native DSOs see the standard
// C ABI; Java callbacks use the same McjSlot trampolines as reflection.
#include "mcj_rt_jni.h"
#include "mcj_rt.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif
#include <memory>
#include <mutex>
#include <unordered_map>

// Like Class.forName, never synthesize a placeholder class for a missing type.
const McjClassInfo* mcj_find_class_info_exact(const char* name);
extern "C" void* mcjc_direct_buffer_address(McjObj*);
extern "C" McjObj* mcjc_wrap_direct_buffer(void*, int32_t);

namespace mcj_jni {
namespace {
using Obj = McjObj*;
using Class = const McjClassInfo*;
using Field = const McjFieldInfo*;
using Method = const McjMethodInfo*;
using Bool = uint8_t;
using Char = uint16_t;
using Int = int32_t;
using Long = int64_t;
constexpr Int Version = 0x00010008;
constexpr Int Error = -1, Detached = -2, BadVersion = -3;
struct Env { const NativeTable* functions; };
struct VM { const InvokeTable* functions; };
const NativeTable& table();
VM* machine();

// Root addresses registered with the collector must never move or disappear.
// Keep slots (not Java objects) for the process lifetime; recycle at frame
// pop/thread detach/global deletion. Weak globals root java.lang.ref.WeakReference.
struct Root {
    Obj object = nullptr;
    Root* next = nullptr;
};
struct RootPool {
    std::mutex mu;
    Root* free = nullptr;
    Root* acquire() {
        {
            std::lock_guard lock(mu);
            if (free) {
                Root* slot = free;
                free = slot->next;
                return slot;
            }
        }
        auto slot = std::make_unique<Root>();
        mcj_register_static_root(&slot->object);
        return slot.release();
    }
    void release(Root* slot) {
        slot->object = nullptr;
        std::lock_guard lock(mu);
        slot->next = free;
        free = slot;
    }
};
RootPool& roots() {
    static auto* pool = new RootPool;
    return *pool;
}

// A local jobject is the actual non-moving object. Tag only global handles,
// so NewGlobalRef can be distinguished from a local referring to the same object.
constexpr uintptr_t Strong = 1, Weak = 3, TagMask = 3;
Root* untag(Obj ref) {
    return reinterpret_cast<Root*>(reinterpret_cast<uintptr_t>(ref) & ~TagMask);
}
Obj deref(Obj ref) {
    auto tag = reinterpret_cast<uintptr_t>(ref) & TagMask;
    if (!tag) return ref;
    Obj value = untag(ref)->object;
    return tag == Weak ? rt_Reference_get(value) : value;
}
Obj global(Obj ref, bool weak) {
    Obj value = deref(ref);
    if (!value) return nullptr;
    if (weak) {
        Obj wrapper = mcj_new_WeakReference();
        rt_Reference_init_O(wrapper, value);
        value = wrapper;
    }
    Root* slot = roots().acquire();
    slot->object = value;
    return reinterpret_cast<Obj>(reinterpret_cast<uintptr_t>(slot) | (weak ? Weak : Strong));
}
void delete_global(Env*, Obj ref) {
    if (ref && (reinterpret_cast<uintptr_t>(ref) & TagMask)) roots().release(untag(ref));
}

struct Context {
    Env env{};
    Root* exception = nullptr;
    std::vector<Root*> slots;
    size_t used = 0;
    // A native entry with only primitive values needs no local frame storage.
    // Materialize a frame only on the first reference at a given call depth.
    size_t depth = 0;
    struct Frame { size_t base, depth; bool explicit_push; };
    std::vector<Frame> frames;
    ~Context() { reset(); }
    void reset() {
        for (auto* r : slots) roots().release(r);
        slots.clear();
        frames.clear();
        used = depth = 0;
        if (exception) roots().release(exception);
        exception = nullptr;
        env.functions = nullptr;
    }
    void attach() {
        if (!exception) exception = roots().acquire();
        env.functions = &table();
    }
    Obj& pending() { return exception->object; }
    void ensure(Int count) {
        if (count < 0) mcj_throw_iae("negative JNI local capacity");
        slots.reserve(used + count);
        while (slots.size() < used + count) slots.push_back(roots().acquire());
    }
    Obj keep(Obj obj) {
        if (!obj) return nullptr;
        if (depth && (frames.empty() || frames.back().depth != depth))
            frames.push_back({used, depth, false});
        if (used == slots.size()) ensure(16);
        slots[used++]->object = obj;
        return obj;
    }
    void pop() {
        while (used > frames.back().base) slots[--used]->object = nullptr;
        frames.pop_back();
    }
};
thread_local Context ctx;

// Only the AOT caller may unwind a Java exception. No exception crosses a C
// JNI frame, including callbacks from an attached thread or JNI_OnLoad.
template<class F>
auto protect(F&& fn, Int error = 0) noexcept -> decltype(fn()) {
    try {
        return fn();
    } catch (Obj err) {
        ctx.pending() = err;
    } catch (...) {
        try { mcj_throw_oom("native JNI allocation"); }
        catch (Obj err) { ctx.pending() = err; }
        catch (...) { std::abort(); }
    }
    using R = decltype(fn());
    if constexpr (std::is_same_v<R, Int>) return error;
    else if constexpr (!std::is_void_v<R>) return R{};
}
template<auto Fn, Int Err = 0> struct Entry;
template<class R, class... Args, R (*Fn)(Args...), Int Err>
struct Entry<Fn, Err> {
    static R call(Args... args) noexcept {
        return protect([&] { return Fn(args...); }, Err);
    }
};

Int push_frame(Env*, Int capacity) {
    ctx.ensure(capacity);
    ctx.frames.push_back({ctx.used, ctx.depth, true});
    return 0;
}
Obj pop_frame(Env*, Obj result) {
    if (ctx.frames.empty() || ctx.frames.back().depth != ctx.depth || !ctx.frames.back().explicit_push)
        mcj_throw_ise("unmatched PopLocalFrame");
    Obj obj = deref(result);
    ctx.pop();
    return ctx.keep(obj);
}
void delete_local(Env*, Obj ref) {
    if (!ref) return;
    if (ctx.depth && (ctx.frames.empty() || ctx.frames.back().depth != ctx.depth)) return;
    size_t base = ctx.frames.empty() ? 0 : ctx.frames.back().base;
    for (size_t i = ctx.used; i > base; --i) {
        if (ctx.slots[i-1]->object != ref) continue;
        ctx.slots[i-1]->object = ctx.slots[ctx.used-1]->object;
        ctx.slots[--ctx.used]->object = nullptr;
        return;
    }
}
Int ref_type(Env*, Obj ref) {
    if (!ref) return 0;
    auto tag = reinterpret_cast<uintptr_t>(ref) & TagMask;
    return tag == Weak ? 3 : tag == Strong ? 2 : 1;
}

Class info(Obj cls) {
    auto* mirror = mcj_check_null(deref(cls));
    if (mirror->klass != &MCJ_CLS_java_lang_Class) mcj_throw_iae("not a Class");
    return static_cast<McjClass*>(mirror)->target;
}
Obj mirror(Class ci) { return ci ? ctx.keep(mcj_get_class_obj(ci)) : nullptr; }
Obj find_class(Env*, const char* name) {
    Class ci = mcj_find_class_info_exact(name);
    if (!ci) mcj_throw_no_class_def(name);
    return mirror(ci);
}
Obj define_class(Env*, const char*, Obj, const int8_t*, Int) {
    mcj_throw_uoe("DefineClass unavailable in closed-world AOT");
}
Int throw_new(Env*, Obj cls, const char* message) {
    Class ci = info(cls);
    if (!mcj_is_assignable_from(&MCJ_CLS_java_lang_Throwable, ci)) mcj_throw_iae("not Throwable");
    auto* ex = ci->new_instance_fn ? static_cast<McjThrowable*>(ci->new_instance_fn()) :
                                      mcj_alloc<McjThrowable>(ci);
    if (message) ex->detail_message = mcj_str_from_mutf8(message, std::strlen(message));
    ex->capture_stack_trace();
    ctx.pending() = ex;
    return 0;
}

Method declared(Class ci, const char* name, const char* desc) {
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        const auto& m = ci->methods[i];
        if (!std::strcmp(name, m.name) && !std::strcmp(desc, m.desc)) return &m;
    }
    return nullptr;
}
void initialize(Class ci) {
    if (auto init = declared(ci, "<clinit>", "()V"); init && init->invoke)
        init->invoke(nullptr, nullptr, 0);
    else if (ci->super_class) initialize(ci->super_class);
}
Method lookup(Class ci, const char* name, const char* desc, bool stat) {
    for (Class c = ci; c; c = c->super_class) {
        Method m = declared(c, name, desc);
        if (m && bool(m->flags & MCJ_ACC_STATIC) == stat) return m;
        if (*name == '<') return nullptr;
    }
    if (!stat) for (Class c = ci; c; c = c->super_class)
        for (uint32_t i = 0; i < c->interface_count; ++i)
            if (Method m = lookup(c->interfaces[i], name, desc, false)) return m;
    return nullptr;
}
template<bool Static>
Method method_id(Env*, Obj cls, const char* name, const char* desc) {
    Class ci = info(cls);
    initialize(ci);
    Method m = lookup(ci, name, desc, Static);
    if (!m) mcj_throw_no_such_method(name);
    return m;
}
template<bool Static>
Field field_id(Env*, Obj cls, const char* name, const char* desc) {
    Class ci = info(cls);
    initialize(ci);
    for (Class c = ci; c; c = c->super_class) {
        for (uint32_t i = 0; i < c->field_count; ++i) {
            const auto& f = c->fields[i];
            if (bool(f.flags & MCJ_ACC_STATIC) == Static && !std::strcmp(name, f.name) &&
                !std::strcmp(desc, f.desc)) return &f;
        }
    }
    mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_NoSuchFieldError, mcj_str_from_utf8(name)));
}
Obj allocate(Env*, Obj cls) {
    Class ci = info(cls);
    if (!ci->new_instance_fn || (ci->flags & (MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT | MCJ_CLS_ARRAY)))
        mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_InstantiationException));
    initialize(ci);
    return ctx.keep(ci->new_instance_fn());
}

// Byte, short, char and boolean fields occupy full JVM int slots in AOT IR.
template<class T> using Storage = std::conditional_t<(sizeof(T) < sizeof(Int)), Int, T>;
template<class T, bool Static>
Storage<T>* address(Obj obj, Field f) {
    if (!f || bool(f->flags & MCJ_ACC_STATIC) != Static) mcj_throw_iae("bad field ID");
    if constexpr (Static) return static_cast<Storage<T>*>(mcj_check_null(f->static_addr));
    return reinterpret_cast<Storage<T>*>(reinterpret_cast<char*>(mcj_check_null(deref(obj))) + f->offset);
}
template<class T, bool Static>
T get_field(Env*, Obj obj, Field f) {
    auto* ptr = address<T, Static>(obj, f);
    Storage<T> value;
    if (f->flags & MCJ_ACC_VOLATILE) __atomic_load(ptr, &value, __ATOMIC_SEQ_CST);
    else std::memcpy(&value, ptr, sizeof value);
    if constexpr (std::is_same_v<T, Obj>) return ctx.keep(value);
    else return static_cast<T>(value);
}
template<class T, bool Static>
void set_field(Env*, Obj obj, Field f, T v) {
    auto* ptr = address<T, Static>(obj, f);
    Storage<T> value = v;
    if constexpr (std::is_same_v<T, Obj>) value = deref(v);
    if (f->flags & MCJ_ACC_VOLATILE) __atomic_store(ptr, &value, __ATOMIC_SEQ_CST);
    else std::memcpy(ptr, &value, sizeof value);
}

// Metadata and the arrays returned by Class.getDeclared* share declaration
// order. Use the runtime's actual reflection objects, not layout imitations.
template<class Id>
Obj reflect(Env*, Obj cls, Id id, Bool) {
    constexpr bool field = std::is_same_v<Id, Field>;
    for (Class c = info(cls); c; c = c->super_class) {
        auto* m = mcj_get_class_obj(c);
        if constexpr (field) {
            for (uint32_t i = 0; i < c->field_count; ++i)
                if (&c->fields[i] == id) return ctx.keep(mcj_aaload(rt_Class_getDeclaredFields(m), i));
        } else {
            bool ctor = !std::strcmp(id->name, "<init>");
            int j = 0;
            for (uint32_t i = 0; i < c->method_count; ++i) {
                auto& method = c->methods[i];
                if (&method == id) {
                    Obj list = ctor ? rt_Class_getDeclaredConstructors(m) : rt_Class_getDeclaredMethods(m);
                    return ctx.keep(mcj_aaload(list, j));
                }
                j += ctor ? !std::strcmp(method.name, "<init>") : method.name[0] != '<';
            }
        }
    }
    mcj_throw_iae("invalid JNI member");
}
template<class Id>
Id unreflect(Env*, Obj ref) {
    Obj o = mcj_check_null(deref(ref));
    if constexpr (std::is_same_v<Id, Field>) {
        Obj cls = rt_Field_getDeclaringClass(o);
        auto* ci = info(cls);
        auto* list = static_cast<McjObjArray*>(rt_Class_getDeclaredFields(cls));
        for (int i = 0; i < list->length; ++i)
            if (o->j_equals(list->elems[i])) return ci->fields + i;
    } else {
        bool ctor = o->klass == &MCJ_CLS_java_lang_reflect_Constructor;
        Obj cls = ctor ? rt_Constructor_getDeclaringClass(o) : rt_Method_getDeclaringClass(o);
        auto* ci = info(cls);
        Obj list = ctor ? rt_Class_getDeclaredConstructors(cls) : rt_Class_getDeclaredMethods(cls);
        int j = 0;
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (ctor ? std::strcmp(m.name, "<init>") != 0 : m.name[0] == '<') continue;
            if (o->j_equals(mcj_aaload(list, j++))) return &m;
        }
    }
    mcj_throw_iae("not a reflected JNI member");
}

// jvalue holds small scalars at their C width. In a varargs call the C
// promotions instead turn all sub-int types into int and float into double.
union Value {
    Obj l; Bool z; int8_t b; Char c; int16_t s; Int i; Long j; float f; double d;
};
static_assert(sizeof(Value) == sizeof(McjSlot));
struct Packed {
    const Value* p;
    McjSlot next(char type) {
        McjSlot v{};
        switch (type) {
            case 'Z': v.i = p->z; break;
            case 'B': v.i = p->b; break;
            case 'C': v.i = p->c; break;
            case 'S': v.i = p->s; break;
            case 'I': v.i = p->i; break;
            case 'J': v.j = p->j; break;
            case 'F': v.f = p->f; break;
            case 'D': v.d = p->d; break;
            default: v.r = deref(p->l);
        }
        ++p;
        return v;
    }
};
struct Variadic {
    va_list args;
    explicit Variadic(va_list src) { va_copy(args, src); }
    ~Variadic() { va_end(args); }
    McjSlot next(char type) {
        McjSlot v{};
        switch (type) {
            case '[': case 'L': v.r = deref(va_arg(args, Obj)); break;
            case 'J': v.j = va_arg(args, Long); break;
            case 'F': v.f = static_cast<float>(va_arg(args, double)); break;
            case 'D': v.d = va_arg(args, double); break;
            default: v.i = va_arg(args, Int);
        }
        return v;
    }
};
enum Dispatch { Virtual, Nonvirtual, Static, Constructor };
template<class R, Dispatch Mode, class... Extra>
struct Calls {
    template<class Reader>
    static R invoke(Obj self, Method m, Reader& reader) {
        if (!m || bool(m->flags & MCJ_ACC_STATIC) != (Mode == Static)) mcj_throw_iae("bad method ID");
        Obj receiver = nullptr;
        if constexpr (Mode == Constructor) receiver = allocate(nullptr, self);
        else if constexpr (Mode != Static) receiver = mcj_check_null(deref(self));
        if constexpr (Mode == Virtual) {
            if (!(m->flags & (MCJ_ACC_PRIVATE | MCJ_ACC_FINAL))) {
                if (auto actual = lookup(receiver->klass, m->name, m->desc, false)) m = actual;
            }
        }
        if (!m->invoke) mcj_throw_abstract_method(m->name);
        // JVMS 4.3.3 limits arguments to 255 units; no heap allocation here.
        McjSlot args[255];
        int n = 0;
        for (auto p = m->desc + 1; *p && *p != ')';) {
            if (n == 255) mcj_throw_iae("too many JNI arguments");
            args[n++] = reader.next(*p);
            while (*p == '[') ++p;
            if (*p == 'L') p = std::strchr(p, ';');
            ++p;
        }
        McjSlot value = m->invoke(receiver, args, n);
        if constexpr (Mode == Constructor) return receiver;
        else if constexpr (std::is_same_v<R, Obj>) return ctx.keep(value.r);
        else if constexpr (std::is_same_v<R, Long>) return value.j;
        else if constexpr (std::is_same_v<R, float>) return value.f;
        else if constexpr (std::is_same_v<R, double>) return value.d;
        else if constexpr (!std::is_void_v<R>) return static_cast<R>(value.i);
    }
    static R array(Env*, Obj self, Extra..., Method m, const Value* args) {
        Packed reader{args};
        return invoke(self, m, reader);
    }
    static R list(Env*, Obj self, Extra..., Method m, va_list src) {
        Variadic reader(src);
        return invoke(self, m, reader);
    }
    static R plain(Env*, Obj self, Extra..., Method m, ...) noexcept {
        va_list src;
        va_start(src, m);
        Variadic reader(src);
        va_end(src);
        return protect([&] { return invoke(self, m, reader); });
    }
    static void install(NativeTable& t, int base) {
        t.slots[base] = reinterpret_cast<void*>(plain);
        t.slots[base + 1] = reinterpret_cast<void*>(Entry<list>::call);
        t.slots[base + 2] = reinterpret_cast<void*>(Entry<array>::call);
    }
};

McjString* string(Obj ref) {
    return static_cast<McjString*>(mcj_check_null(deref(ref)));
}
const Char* chars(Env*, Obj ref, Bool* copy) {
    if (copy) *copy = false;
    return reinterpret_cast<const Char*>(string(ref)->data.data());
}
void release_chars(Env*, Obj, const Char*) {}
std::u16string_view region(Obj ref, Int start, Int len) {
    auto* s = string(ref);
    if (start < 0 || len < 0 || start > s->length() - len) mcj_throw_sioobe_range(start, len, s->length());
    return std::u16string_view(s->data).substr(start, len);
}
// JNI modified UTF-8 encodes NUL as C0 80 and encodes each UTF-16 surrogate
// separately. GetStringUTFRegion does not append a terminator.
size_t mutf8(std::u16string_view s, char* out) {
    size_t n = 0;
    auto put = [&](int byte) { if (out) out[n] = static_cast<char>(byte); ++n; };
    for (Char c : s) {
        if (c && c < 128) { put(c); continue; }
        if (c < 2048) put(0xc0 | (c >> 6));
        else {
            put(0xe0 | (c >> 12));
            put(0x80 | ((c >> 6) & 63));
        }
        put(0x80 | (c & 63));
    }
    return n;
}
const char* utf_chars(Env*, Obj ref, Bool* copy) {
    const auto& s = string(ref)->data;
    auto data = new char[mutf8(s, nullptr) + 1];
    data[mutf8(s, data)] = 0;
    if (copy) *copy = true;
    return data;
}
Obj object_array(Env*, Int n, Obj cls, Obj initial) {
    auto* a = mcj_new_obj_array(info(cls), n);
    if (initial) {
        Obj elem = deref(initial);
        if (n) mcj_aastore(a, 0, elem);
        std::fill(a->elems.begin(), a->elems.end(), elem);
    }
    return ctx.keep(a);
}
template<class T>
struct Primitive {
    using Element = std::conditional_t<std::is_same_v<T, Bool>, int8_t, T>;
    static T* data(Obj raw) {
        auto& values = static_cast<McjPrimArray<Element>*>(raw)->elems;
        // JNI distinguishes an empty array from a failed acquisition.
        static T empty;
        return values.size() ? reinterpret_cast<T*>(values.data()) : &empty;
    }
    static T* elements(Env*, Obj array, Bool* copy) {
        if (copy) *copy = false;
        return data(mcj_check_null(deref(array)));
    }
    static void release(Env*, Obj, T*, Int) {} // only pinned, never copied
    static T* checked(Obj ref, Int start, Int count) {
        Obj a = deref(ref);
        Int length = mcj_array_length(a);
        if (start < 0 || count < 0 || start > length - count) mcj_throw_aioobe(start, length);
        return data(a) + start;
    }
    static void get(Env*, Obj a, Int start, Int n, T* dest) {
        auto p = checked(a, start, n);
        if (n) std::memmove(dest, p, n * sizeof(T));
    }
    static void set(Env*, Obj a, Int start, Int n, const T* source) {
        auto p = checked(a, start, n);
        if (n) std::memmove(p, source, n * sizeof(T));
    }
};
void* critical(Env*, Obj ref, Bool* copy) {
    if (copy) *copy = false;
    Obj obj = mcj_check_null(deref(ref));
    Class comp = obj->klass->component_type;
    if (!comp) mcj_throw_iae("not an array");
    switch (comp->prim_kind) {
        case MCJ_PRIM_BYTE: case MCJ_PRIM_BOOL: return Primitive<int8_t>::data(obj);
        case MCJ_PRIM_CHAR: return Primitive<Char>::data(obj);
        case MCJ_PRIM_SHORT: return Primitive<int16_t>::data(obj);
        case MCJ_PRIM_INT: return Primitive<Int>::data(obj);
        case MCJ_PRIM_LONG: return Primitive<Long>::data(obj);
        case MCJ_PRIM_FLOAT: return Primitive<float>::data(obj);
        case MCJ_PRIM_DOUBLE: return Primitive<double>::data(obj);
        default: mcj_throw_iae("not a primitive array");
    }
}

// AOT owns a single VM for the lifetime of main. It cannot be destroyed
// underneath running Java frames by an attached native library.
bool compatible(Int v) {
    return v == 0x10001 || v == 0x10002 || v == 0x10004 || v == 0x10006 || v == Version;
}
Int get_env(VM*, void** out, Int version) noexcept {
    if (!out) return Error;
    *out = nullptr;
    if (!compatible(version)) return BadVersion;
    if (!ctx.env.functions) return Detached;
    *out = &ctx.env;
    return 0;
}
Int attach(VM*, void** out, void*) noexcept {
    if (!out) return Error;
    *out = nullptr;
    try {
#if MCJ_GC_MODE
        mcj_gc_register_current_thread();
#endif
        ctx.attach();
        *out = &ctx.env;
        return 0;
    } catch (...) { return Error; }
}
Int detach(VM*) noexcept {
    if (!ctx.env.functions) return Detached;
    if (ctx.depth) return Error;
    ctx.reset();
#if MCJ_GC_MODE
    mcj_gc_unregister_current_thread();
#endif
    return 0;
}
Int destroy(VM*) noexcept { return Error; }
VM* machine() {
    static const InvokeTable ops{{nullptr, nullptr, nullptr,
        reinterpret_cast<void*>(destroy), reinterpret_cast<void*>(attach),
        reinterpret_cast<void*>(detach), reinterpret_cast<void*>(get_env),
        reinterpret_cast<void*>(attach)}};
    static VM vm{&ops};
    return &vm;
}

// Each compiled wrapper owns a single atomic cache slot. Registration updates
// a previously populated slot, including when a library replaces a binding.
struct Binding {
    void* target = nullptr;
    void** cache = nullptr;
    void set(void* fn) {
        target = fn;
        if (cache) __atomic_store_n(cache, fn, __ATOMIC_RELEASE);
    }
};
struct Registry {
    std::recursive_mutex load_mu;
    std::mutex mu;
    std::unordered_map<Method, Binding> bindings;
    std::vector<void*> handles;
};
Registry& registry() {
    static Registry value;
    return value;
}
struct NativeMethod { const char* name; const char* desc; void* fn; };
using Updates = std::vector<std::pair<Method, void*>>;
// Do not publish function pointers from a JNI_OnLoad that rejects the VM.
thread_local Updates* loading = nullptr;
void bind_methods(const Updates& methods) {
    if (loading) {
        loading->insert(loading->end(), methods.begin(), methods.end());
        return;
    }
    auto& r = registry();
    std::lock_guard lock(r.mu);
    for (auto [m, fn] : methods) r.bindings[m].set(fn);
}
Int register_natives(Env*, Obj cls, const NativeMethod* methods, Int count) {
    if (count < 0 || (count && !methods)) mcj_throw_iae("invalid JNI registration");
    Class ci = info(cls);
    Updates updates;
    for (Int i = 0; i < count; ++i) {
        const auto& entry = methods[i];
        Method m = declared(ci, entry.name, entry.desc);
        if (!m || !(m->flags & MCJ_ACC_NATIVE)) mcj_throw_no_such_method(entry.name);
        updates.emplace_back(m, entry.fn);
    }
    bind_methods(updates);
    return 0;
}
Int unregister_natives(Env*, Obj cls) {
    Class ci = info(cls);
    Updates updates;
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        Method m = ci->methods + i;
        if (m->flags & MCJ_ACC_NATIVE) updates.emplace_back(m, nullptr);
    }
    bind_methods(updates);
    return 0;
}
std::string escape(std::string_view s) {
    // Classfile names use modified UTF-8. JNI escapes each UTF-16 unit, not
    // each input byte or each Unicode code point.
    std::string out;
    auto* units = mcj_str_from_mutf8(s.data(), s.size());
    for (Char c : units->data) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            out += static_cast<char>(c);
        else if (c == '/') out += '_';
        else if (c == '_') out += "_1";
        else if (c == ';') out += "_2";
        else if (c == '[') out += "_3";
        else {
            char buf[7];
            std::snprintf(buf, sizeof buf, "_0%04x", static_cast<unsigned>(c));
            out += buf;
        }
    }
    return out;
}
#ifdef _WIN32
bool win32_is_abs_path(const std::string& p) {
    if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' &&
        (p[2] == '\\' || p[2] == '/')) {
        return true;
    }
    if (p.size() >= 2 && ((p[0] == '\\' && p[1] == '\\') || (p[0] == '/' && p[1] == '/'))) {
        return true;
    }
    return false;
}

std::string win32_error_msg(DWORD err) {
    char* buf = nullptr;
    DWORD n = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPSTR>(&buf), 0, nullptr);
    if (n > 0 && buf) {
        std::string s(buf, n);
        LocalFree(buf);
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
        if (!s.empty()) return s;
    }
    return "Win32 error " + std::to_string(err);
}

void* win32_dlsym_default(const char* sym) {
    if (HMODULE self = GetModuleHandleA(nullptr)) {
        if (FARPROC p = GetProcAddress(self, sym)) {
            return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(p));
        }
    }
    HANDLE proc = GetCurrentProcess();
    std::vector<HMODULE> mods(128);
    DWORD needed = 0;
    for (;;) {
        DWORD cap = static_cast<DWORD>(mods.size() * sizeof(HMODULE));
        if (!EnumProcessModules(proc, mods.data(), cap, &needed)) return nullptr;
        if (needed <= cap) break;
        mods.resize(needed / sizeof(HMODULE) + 16);
    }
    size_t count = needed / sizeof(HMODULE);
    for (size_t i = 0; i < count; ++i) {
        if (FARPROC p = GetProcAddress(mods[i], sym)) {
            return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(p));
        }
    }
    return nullptr;
}

void* jni_dlsym(void* handle, const char* sym) {
    if (!handle) return win32_dlsym_default(sym);
    FARPROC p = GetProcAddress(static_cast<HMODULE>(handle), sym);
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(p));
}

void* jni_dlopen(const char* path) {
    return static_cast<void*>(LoadLibraryA(path));
}

void jni_dlclose(void* handle) {
    if (handle) FreeLibrary(static_cast<HMODULE>(handle));
}

std::string jni_exe_dir() {
    std::string buf(MAX_PATH, '\0');
    for (;;) {
        DWORD n = GetModuleFileNameA(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
    size_t sl = buf.find_last_of("\\/");
    return (sl == std::string::npos) ? std::string() : buf.substr(0, sl + 1);
}
#else
void* jni_dlsym(void* handle, const char* sym) {
    return dlsym(handle ? handle : RTLD_DEFAULT, sym);
}

void* jni_dlopen(const char* path) {
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

void jni_dlclose(void* handle) {
    if (handle) dlclose(handle);
}
#endif

void* resolve(const char* owner, const char* name, const char* desc, Int stat, void** cache) {
    Class cls = mcj_find_class_info_exact(owner);
    Method m = cls ? declared(cls, name, desc) : nullptr;
    if (!m || !(m->flags & MCJ_ACC_NATIVE) || bool(m->flags & MCJ_ACC_STATIC) != bool(stat))
        mcj_throw_unsatisfied_link(name);
    if (loading) for (auto it = loading->rbegin(); it != loading->rend(); ++it)
        if (it->first == m && it->second) return it->second;
    auto& r = registry();
    std::string symbol = "Java_" + escape(owner) + "_" + escape(name);
    auto end = std::strchr(desc, ')');
    std::string overload = symbol + "__" + escape(std::string_view(desc + 1, end - desc - 1));
    {
        std::lock_guard lock(r.mu);
        Binding& binding = r.bindings[m];
        binding.cache = cache;
        if (!binding.target) {
            for (const auto* candidate : {symbol.c_str(), overload.c_str()}) {
                for (auto handle : r.handles) {
                    binding.target = jni_dlsym(handle, candidate);
                    if (binding.target) break;
                }
                if (!binding.target) binding.target = jni_dlsym(nullptr, candidate);
                if (binding.target) break;
            }
        }
        if (binding.target) {
            __atomic_store_n(cache, binding.target, __ATOMIC_RELEASE);
            return binding.target;
        }
    }
    mcj_throw_unsatisfied_link((std::string(owner) + "." + name + desc).c_str());
}

void load(std::string name, bool by_name) {
    std::vector<std::string> paths;
#ifdef _WIN32
    if (by_name) {
        if (name.empty() || name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
            mcj_throw_unsatisfied_link(name.c_str());
        }
        name += ".dll";
        auto append = [&](const std::string& list) {
            for (size_t i = 0; i < list.size();) {
                size_t j = list.find(';', i);
                size_t len = (j == std::string::npos) ? (list.size() - i) : (j - i);
                if (len > 0) {
                    std::string dir = list.substr(i, len);
                    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/') dir.push_back('\\');
                    paths.push_back(dir + name);
                }
                if (j == std::string::npos) break;
                i = j + 1;
            }
        };
        auto* path = rt_System_getProperty(mcj_str_from_utf8("java.library.path"));
        if (path) append(mcj_obj_to_utf8(path));
        std::string ed = jni_exe_dir();
        if (!ed.empty()) paths.push_back(ed + name);
    } else if (!win32_is_abs_path(name)) {
        mcj_throw_unsatisfied_link("System.load requires an absolute path");
    }
#else
    if (by_name) {
        if (name.empty() || name.find('/') != std::string::npos) mcj_throw_unsatisfied_link(name.c_str());
        name = "lib" + name + ".so";
        auto append = [&](std::string list) {
            for (size_t i = 0; i < list.size();) {
                size_t j = list.find(':', i);
                if (j != i) paths.push_back(list.substr(i, j-i) + "/" + name);
                if (j == std::string::npos) break;
                i = j + 1;
            }
        };
        auto* path = rt_System_getProperty(mcj_str_from_utf8("java.library.path"));
        if (path) append(mcj_obj_to_utf8(path));
        if (auto ld = std::getenv("LD_LIBRARY_PATH")) append(ld);
        char exe[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe);
        if (n > 0 && n < ssize_t(sizeof exe)) {
            std::string file(exe, n);
            paths.push_back(file.substr(0, file.rfind('/') + 1) + name);
        }
    } else if (name.empty() || name[0] != '/') {
        mcj_throw_unsatisfied_link("System.load requires an absolute path");
    }
#endif
    paths.push_back(name);
    auto& r = registry();
    std::lock_guard serial(r.load_mu);
    void* handle = nullptr;
#ifdef _WIN32
    DWORD last_err = 0;
#endif
    for (const auto& file : paths) {
        handle = jni_dlopen(file.c_str());
        if (handle) break;
#ifdef _WIN32
        last_err = GetLastError();
#endif
    }
    if (!handle) {
#ifdef _WIN32
        mcj_throw_unsatisfied_link(win32_error_msg(last_err).c_str());
#else
        mcj_throw_unsatisfied_link(dlerror());
#endif
    }
    {
        std::lock_guard lock(r.mu);
        if (std::find(r.handles.begin(), r.handles.end(), handle) != r.handles.end()) {
            jni_dlclose(handle);
            return;
        }
    }
    using Loader = Int (*)(VM*, void*);
    auto on_load = reinterpret_cast<Loader>(jni_dlsym(handle, "JNI_OnLoad"));
    Updates updates;
    if (on_load) {
        mcjc_jni_env();
        Updates* parent = std::exchange(loading, &updates);
        Int version = on_load(machine(), nullptr);
        loading = parent;
        if (!compatible(version) || ctx.pending()) {
            jni_dlclose(handle);
            mcjc_jni_check_exception();
            mcj_throw_unsatisfied_link("unsupported JNI_OnLoad version");
        }
        mcjc_jni_check_exception();
    }
    std::lock_guard lock(r.mu);
    r.handles.push_back(handle);
    for (auto [m, fn] : updates) r.bindings[m].set(fn);
}

Obj direct_buffer(Env*, void* address, Long capacity) {
    if (capacity < 0 || capacity > INT_MAX) mcj_throw_iae("invalid DirectByteBuffer capacity");
    return ctx.keep(mcjc_wrap_direct_buffer(address, static_cast<Int>(capacity)));
}

// Slot numbers follow the JNI 1.8 interface table. One template family per
// repeated block keeps the C signatures and the ABI offsets in lockstep.
template<class T>
void install_methods(NativeTable& t, int i) {
    Calls<T, Virtual>::install(t, 34 + 3*i);
    Calls<T, Nonvirtual, Obj>::install(t, 64 + 3*i);
    Calls<T, Static>::install(t, 114 + 3*i);
    if constexpr (!std::is_void_v<T>) {
        t.slots[95 + i] = reinterpret_cast<void*>(Entry<get_field<T, false>>::call);
        t.slots[104 + i] = reinterpret_cast<void*>(Entry<set_field<T, false>>::call);
        t.slots[145 + i] = reinterpret_cast<void*>(Entry<get_field<T, true>>::call);
        t.slots[154 + i] = reinterpret_cast<void*>(Entry<set_field<T, true>>::call);
    }
}
template<class T, int Atype>
void install_primitive(NativeTable& t, int i) {
    install_methods<T>(t, i);
    using P = Primitive<T>;
    t.slots[174+i] = reinterpret_cast<void*>(Entry<+[](Env*, Int n) {
        return ctx.keep(mcj_new_prim_array(Atype, n));
    }>::call);
    t.slots[182+i] = reinterpret_cast<void*>(Entry<P::elements>::call);
    t.slots[190+i] = reinterpret_cast<void*>(Entry<P::release>::call);
    t.slots[198+i] = reinterpret_cast<void*>(Entry<P::get>::call);
    t.slots[206+i] = reinterpret_cast<void*>(Entry<P::set>::call);
}
uintptr_t unimplemented(Env*, ...) noexcept {
    return protect([]() -> uintptr_t { mcj_throw_uoe("unsupported JNI function"); });
}
const NativeTable& table() {
    static const NativeTable ops = [] {
        NativeTable t{};
        std::fill(std::begin(t.slots), std::end(t.slots), reinterpret_cast<void*>(unimplemented));
#define JNI_SLOT(i, ...) t.slots[i] = reinterpret_cast<void*>(Entry<__VA_ARGS__>::call)
        JNI_SLOT(4, +[](Env*) { return Version; });
        JNI_SLOT(5, define_class);
        JNI_SLOT(6, find_class);
        JNI_SLOT(7, unreflect<Method>);
        JNI_SLOT(8, unreflect<Field>);
        JNI_SLOT(9, reflect<Method>);
        JNI_SLOT(10, +[](Env*, Obj c) -> Obj {
            Class ci = info(c);
            return ci->flags & MCJ_ACC_INTERFACE ? nullptr : mirror(ci->super_class);
        });
        JNI_SLOT(11, +[](Env*, Obj sub, Obj base) -> Bool { return mcj_is_assignable_from(info(base), info(sub)); });
        JNI_SLOT(12, reflect<Field>);
        JNI_SLOT(13, +[](Env*, Obj ex) -> Int { ctx.pending() = mcj_check_null(deref(ex)); return 0; }, Error);
        JNI_SLOT(14, throw_new, Error);
        JNI_SLOT(15, +[](Env*) { return ctx.keep(ctx.pending()); });
        JNI_SLOT(16, +[](Env*) {
            if (Obj ex = std::exchange(ctx.pending(), nullptr)) mcj_print_uncaught_exception(ex);
        });
        JNI_SLOT(17, +[](Env*) { ctx.pending() = nullptr; });
        JNI_SLOT(18, +[](Env*, const char* msg) {
            std::fprintf(stderr, "Fatal JNI error: %s\n", msg ? msg : "");
            std::abort();
        });
        JNI_SLOT(19, push_frame, Error);
        JNI_SLOT(20, pop_frame);
        JNI_SLOT(21, +[](Env*, Obj o) { return global(o, false); });
        JNI_SLOT(22, delete_global);
        JNI_SLOT(23, delete_local);
        JNI_SLOT(24, +[](Env*, Obj a, Obj b) -> Bool { return deref(a) == deref(b); });
        JNI_SLOT(25, +[](Env*, Obj o) { return ctx.keep(deref(o)); });
        JNI_SLOT(26, +[](Env*, Int n) { ctx.ensure(n); return 0; }, Error);
        JNI_SLOT(27, allocate);
        Calls<Obj, Constructor>::install(t, 28);
        JNI_SLOT(31, +[](Env*, Obj o) { return mirror(mcj_check_null(deref(o))->klass); });
        JNI_SLOT(32, +[](Env*, Obj o, Obj c) -> Bool { return !deref(o) || mcj_instanceof(deref(o), info(c)); });
        JNI_SLOT(33, method_id<false>);
        JNI_SLOT(94, field_id<false>);
        JNI_SLOT(113, method_id<true>);
        JNI_SLOT(144, field_id<true>);
        install_methods<Obj>(t, 0);
        install_primitive<Bool, 4>(t, 1);
        install_primitive<int8_t, 8>(t, 2);
        install_primitive<Char, 5>(t, 3);
        install_primitive<int16_t, 9>(t, 4);
        install_primitive<Int, 10>(t, 5);
        install_primitive<Long, 11>(t, 6);
        install_primitive<float, 6>(t, 7);
        install_primitive<double, 7>(t, 8);
        install_methods<void>(t, 9);
        JNI_SLOT(163, +[](Env*, const Char* data, Int n) {
            if (n < 0) mcj_throw_iae("negative string length");
            return ctx.keep(mcj_str_from_utf16(data, n));
        });
        JNI_SLOT(164, +[](Env*, Obj s) { return string(s)->length(); });
        JNI_SLOT(165, chars);
        JNI_SLOT(166, release_chars);
        JNI_SLOT(167, +[](Env*, const char* p) -> Obj {
            return p ? ctx.keep(mcj_str_from_mutf8(p, std::strlen(p))) : nullptr;
        });
        JNI_SLOT(168, +[](Env*, Obj s) { return static_cast<Int>(mutf8(string(s)->data, nullptr)); });
        JNI_SLOT(169, utf_chars);
        JNI_SLOT(170, +[](Env*, Obj, const char* data) { delete[] data; });
        JNI_SLOT(171, +[](Env*, Obj a) { return mcj_array_length(deref(a)); });
        JNI_SLOT(172, object_array);
        JNI_SLOT(173, +[](Env*, Obj a, Int i) { return ctx.keep(mcj_aaload(deref(a), i)); });
        JNI_SLOT(174, +[](Env*, Obj a, Int i, Obj o) { mcj_aastore(deref(a), i, deref(o)); });
        JNI_SLOT(215, register_natives, Error);
        JNI_SLOT(216, unregister_natives, Error);
        JNI_SLOT(217, +[](Env*, Obj o) { mcj_monitorenter(deref(o)); return 0; }, Error);
        JNI_SLOT(218, +[](Env*, Obj o) { mcj_monitorexit(deref(o)); return 0; }, Error);
        JNI_SLOT(219, +[](Env*, VM** vm) { *vm = machine(); return 0; });
        JNI_SLOT(220, +[](Env*, Obj s, Int i, Int n, Char* out) {
            auto part = region(s, i, n);
            if (n) std::memcpy(out, part.data(), n * sizeof(Char));
        });
        JNI_SLOT(221, +[](Env*, Obj s, Int i, Int n, char* out) { mutf8(region(s, i, n), out); });
        JNI_SLOT(222, critical);
        JNI_SLOT(223, +[](Env*, Obj, void*, Int) {});
        JNI_SLOT(224, chars);
        JNI_SLOT(225, release_chars);
        JNI_SLOT(226, +[](Env*, Obj o) { return global(o, true); });
        JNI_SLOT(227, delete_global);
        JNI_SLOT(228, +[](Env*) -> Bool { return ctx.pending() != nullptr; });
        JNI_SLOT(229, direct_buffer);
        JNI_SLOT(230, +[](Env*, Obj o) { return mcjc_direct_buffer_address(deref(o)); });
        JNI_SLOT(231, +[](Env*, Obj o) -> Long {
            Obj b = deref(o);
            if (!b || !mcj_instanceof(b, &MCJ_CLS_java_nio_ByteBuffer) || !rt_Buffer_isDirect(b)) return -1;
            return rt_Buffer_capacity(b);
        });
        JNI_SLOT(232, ref_type);
#undef JNI_SLOT
        return t;
    }();
    return ops;
}
} // namespace
} // namespace mcj_jni

using namespace mcj_jni;
extern "C" void* mcjc_jni_env() {
    auto& c = ctx;
    if (!c.env.functions) [[unlikely]] c.attach();
    ++c.depth;
    return &c.env;
}
extern "C" void mcjc_jni_local(Obj arg) noexcept {
    protect([&] { ctx.keep(arg); });
}
extern "C" void mcjc_jni_check_exception() {
    // Unwind any PushLocalFrame the native method didn't explicitly pop.
    auto& c = ctx;
    while (!c.frames.empty() && c.frames.back().depth == c.depth) c.pop();
    --c.depth;
    if (c.pending()) [[unlikely]] mcj_throw(std::exchange(c.pending(), nullptr));
}
extern "C" Obj mcjc_jni_return(Obj ref) {
    Obj result = ctx.pending() ? nullptr : deref(ref);
    mcjc_jni_check_exception();
    return result;
}
extern "C" void* mcjc_jni_resolve(const char* owner, const char* name, const char* desc,
                                   Int is_static, void** slot) {
    return resolve(owner, name, desc, is_static, slot);
}
extern "C" void mcjc_jni_load(Obj path) { load(string(path)->to_utf8(), false); }
extern "C" void mcjc_jni_load_library(Obj name) { load(string(name)->to_utf8(), true); }
