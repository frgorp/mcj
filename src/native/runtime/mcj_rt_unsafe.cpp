// Closed-world Unsafe, VarHandle, Reflection, LockSupport, ThreadLocalRandom,
// StackWalker, FilePermission, Inet4/6Address.init, and ToolProvider builtins
// for --jdk-home AOT compilation (compiled into libmcj_rt.a).
// Reserved builtin cls_ids: 620..628, 631..634 (629..630 in mcj_rt_io.cpp).

#include "mcj_rt.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mcj_rt_internal {
McjObj* make_stream_from_list(McjObj* list);
} // namespace mcj_rt_internal

namespace {

constexpr int64_t kUnsafeArrBase = 64;

const McjClassInfo* const kUnsafeSerIfaces[] = { &MCJ_CLS_java_io_Serializable };

#define MCJ_UNSAFE_CLASS_INFO(sym, cid, iname, dname, flgs, sup, ifaces, niface, isz, nfn, flds, nfld) \
    const McjClassInfo sym = {                                                                          \
        cid, iname, dname, flgs, sup, ifaces, niface, nullptr, nullptr, 0, MCJ_PRIM_REF,                \
        isz, nullptr, nfn, flds, nfld, nullptr, 0, nullptr, nullptr                                     \
    }

inline bool is_host_big_endian() noexcept {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return true;
#else
    return false;
#endif
}

inline uint16_t bswap16(uint16_t v) noexcept { return __builtin_bswap16(v); }
inline uint32_t bswap32(uint32_t v) noexcept { return __builtin_bswap32(v); }
inline uint64_t bswap64(uint64_t v) noexcept { return __builtin_bswap64(v); }

std::string u_str(McjObj* obj) {
    return static_cast<McjString*>(mcj_check_null(obj))->to_utf8();
}

std::string u_dot_to_slash(std::string s) {
    for (char& c : s) {
        if (c == '.') c = '/';
    }
    return s;
}

[[noreturn]] void throw_internal_error(const std::string& msg) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    McjObj* ex = mcj_new_InternalError();
    McjGcKeep _ke(ex);
    rt_Throwable_init_S(ex, ms);
    mcj_throw(ex);
}

[[noreturn]] void throw_instantiation(const std::string& msg) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    McjObj* ex = mcj_new_InstantiationException();
    McjGcKeep _ke(ex);
    rt_Throwable_init_S(ex, ms);
    mcj_throw(ex);
}

[[noreturn]] void throw_no_such_field(const std::string& msg) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    McjObj* ex = mcj_new_NoSuchFieldException();
    McjGcKeep _ke(ex);
    rt_Throwable_init_S(ex, ms);
    mcj_throw(ex);
}

[[noreturn]] void throw_no_such_method(const std::string& msg) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    McjObj* ex = mcj_new_NoSuchMethodException();
    McjGcKeep _ke(ex);
    rt_Throwable_init_S(ex, ms);
    mcj_throw(ex);
}

[[noreturn]] void throw_oom_msg(const char* msg) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    McjObj* ex = mcj_new_OutOfMemoryError();
    McjGcKeep _ke(ex);
    rt_Throwable_init_S(ex, ms);
    mcj_throw(ex);
}

[[noreturn]] void throw_wrong_method_type(const char* msg) {
    if (const McjClassInfo* wmte = mcj_find_class_info("java/lang/invoke/WrongMethodTypeException")) {
        if (wmte->new_instance_fn) {
            McjString* ms = mcj_str_from_utf8(msg);
            McjGcKeep _km(ms);
            McjObj* ex = wmte->new_instance_fn();
            McjGcKeep _ke(ex);
            rt_Throwable_init_S(ex, ms);
            mcj_throw(ex);
        }
    }
    mcj_throw_iae(msg);
}

McjObj* static_field_base_sentinel() {
    static std::once_flag once;
    static McjObj* sentinel = nullptr;
    std::call_once(once, []() {
        sentinel = new McjObj(&MCJ_CLS_java_lang_Object);
        mcj_gc_pin_object(sentinel);
    });
    return sentinel;
}

uint8_t* u_array_data(McjObj* o) {
    const McjClassInfo* comp = o->klass->component_type;
    if (comp && o->klass->array_dims == 1) {
        switch (comp->prim_kind) {
            case MCJ_PRIM_BOOL:
            case MCJ_PRIM_BYTE:   return reinterpret_cast<uint8_t*>(static_cast<McjByteArray*>(o)->elems.data());
            case MCJ_PRIM_CHAR:   return reinterpret_cast<uint8_t*>(static_cast<McjCharArray*>(o)->elems.data());
            case MCJ_PRIM_SHORT:  return reinterpret_cast<uint8_t*>(static_cast<McjShortArray*>(o)->elems.data());
            case MCJ_PRIM_INT:    return reinterpret_cast<uint8_t*>(static_cast<McjIntArray*>(o)->elems.data());
            case MCJ_PRIM_LONG:   return reinterpret_cast<uint8_t*>(static_cast<McjLongArray*>(o)->elems.data());
            case MCJ_PRIM_FLOAT:  return reinterpret_cast<uint8_t*>(static_cast<McjFloatArray*>(o)->elems.data());
            case MCJ_PRIM_DOUBLE: return reinterpret_cast<uint8_t*>(static_cast<McjDoubleArray*>(o)->elems.data());
            default:              return reinterpret_cast<uint8_t*>(static_cast<McjObjArray*>(o)->elems.data());
        }
    }
    return reinterpret_cast<uint8_t*>(static_cast<McjObjArray*>(o)->elems.data());
}

int32_t u_array_length(McjObj* o) {
    const McjClassInfo* comp = o->klass->component_type;
    if (comp && o->klass->array_dims == 1) {
        switch (comp->prim_kind) {
            case MCJ_PRIM_BOOL:
            case MCJ_PRIM_BYTE:   return static_cast<McjByteArray*>(o)->length;
            case MCJ_PRIM_CHAR:   return static_cast<McjCharArray*>(o)->length;
            case MCJ_PRIM_SHORT:  return static_cast<McjShortArray*>(o)->length;
            case MCJ_PRIM_INT:    return static_cast<McjIntArray*>(o)->length;
            case MCJ_PRIM_LONG:   return static_cast<McjLongArray*>(o)->length;
            case MCJ_PRIM_FLOAT:  return static_cast<McjFloatArray*>(o)->length;
            case MCJ_PRIM_DOUBLE: return static_cast<McjDoubleArray*>(o)->length;
            default:              return static_cast<McjObjArray*>(o)->length;
        }
    }
    return static_cast<McjObjArray*>(o)->length;
}

uint8_t* u_ptr(McjObj* o, int64_t off) {
    if (!o || o == static_field_base_sentinel()) {
        return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(off));
    }
    if (o->klass && o->klass->array_dims > 0) {
        return u_array_data(o) + (off - kUnsafeArrBase);
    }
    return reinterpret_cast<uint8_t*>(o) + off;
}

bool is_subword_instance_field(McjObj* o, int64_t off, char expected_desc) {
    if (!o || o == static_field_base_sentinel() || off < 0) return false;
    const McjClassInfo* ci = o->klass;
    if (!ci || ci->array_dims > 0) return false;
    size_t uoff = static_cast<size_t>(off);
    for (const McjClassInfo* cur = ci; cur != nullptr; cur = cur->super_class) {
        for (uint32_t i = 0; i < cur->field_count; ++i) {
            const McjFieldInfo& f = cur->fields[i];
            if ((f.flags & MCJ_ACC_STATIC) == 0 && f.offset == uoff &&
                f.desc && f.desc[0] == expected_desc) {
                return true;
            }
        }
    }
    return false;
}

int32_t prim_scale(uint8_t pk) {
    switch (pk) {
        case MCJ_PRIM_BOOL:
        case MCJ_PRIM_BYTE:   return 1;
        case MCJ_PRIM_CHAR:
        case MCJ_PRIM_SHORT:  return 2;
        case MCJ_PRIM_INT:
        case MCJ_PRIM_FLOAT:  return 4;
        case MCJ_PRIM_LONG:
        case MCJ_PRIM_DOUBLE: return 8;
        default:              return static_cast<int32_t>(sizeof(McjObj*));
    }
}

uint8_t desc_to_prim(const char* desc) {
    if (!desc) return MCJ_PRIM_REF;
    switch (desc[0]) {
        case 'Z': return MCJ_PRIM_BOOL;
        case 'B': return MCJ_PRIM_BYTE;
        case 'C': return MCJ_PRIM_CHAR;
        case 'S': return MCJ_PRIM_SHORT;
        case 'I': return MCJ_PRIM_INT;
        case 'J': return MCJ_PRIM_LONG;
        case 'F': return MCJ_PRIM_FLOAT;
        case 'D': return MCJ_PRIM_DOUBLE;
        default:  return MCJ_PRIM_REF;
    }
}

void ensure_class_initialized(const McjClassInfo* ci) {
    if (!ci) return;
    std::vector<const McjClassInfo*> chain;
    for (const McjClassInfo* cur = ci; cur != nullptr; cur = cur->super_class) {
        chain.push_back(cur);
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const McjClassInfo* cur = *it;
        for (uint32_t i = 0; i < cur->method_count; ++i) {
            const McjMethodInfo& m = cur->methods[i];
            if (m.invoke && std::strcmp(m.name, "<clinit>") == 0 && std::strcmp(m.desc, "()V") == 0) {
                m.invoke(nullptr, nullptr, 0);
                break;
            }
        }
    }
}

const McjFieldInfo* find_field_in_hierarchy(const McjClassInfo* ci, const std::string& name,
                                            bool want_static, bool check_static) {
    for (const McjClassInfo* cur = ci; cur != nullptr; cur = cur->super_class) {
        for (uint32_t i = 0; i < cur->field_count; ++i) {
            const McjFieldInfo& f = cur->fields[i];
            if (!f.name || name != f.name) continue;
            if (check_static) {
                bool is_st = (f.flags & MCJ_ACC_STATIC) != 0;
                if (is_st != want_static) continue;
            }
            return &f;
        }
    }
    return nullptr;
}

const McjFieldInfo* lookup_reflect_field(McjObj* field_obj) {
    mcj_check_null(field_obj);
    McjGcKeep _kf(field_obj);
    McjObj* cls_obj = rt_Field_getDeclaringClass(field_obj);
    McjGcKeep _kc(cls_obj);
    McjObj* name_obj = rt_Field_getName(field_obj);
    const McjClassInfo* ci = cls_obj ? static_cast<McjClass*>(cls_obj)->target : nullptr;
    if (!ci) return nullptr;
    std::string nm = u_str(name_obj);
    return find_field_in_hierarchy(ci, nm, false, false);
}

const McjMethodInfo* find_method_in_hierarchy(const McjClassInfo* ci, const char* name, const char* desc) {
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
// Per-thread park/unpark state shared by Unsafe.park/unpark and LockSupport.
// ---------------------------------------------------------------------------
struct ParkState {
    std::mutex mu;
    std::condition_variable cv;
    bool permit = false;
};

struct ParkRegistry {
    std::mutex mu;
    std::unordered_map<int64_t, std::shared_ptr<ParkState>> states;
    McjObj* blockers = nullptr; // pinned HashMap<Long, Object>
};

ParkRegistry& park_registry() {
    static auto* r = new ParkRegistry();
    return *r;
}

std::shared_ptr<ParkState> get_park_state(int64_t tid) {
    auto& reg = park_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto& sp = reg.states[tid];
    if (!sp) sp = std::make_shared<ParkState>();
    return sp;
}

void set_thread_blocker(int64_t tid, McjObj* blocker) {
    McjGcKeep _kb(blocker);
    McjObj* key = rt_Long_valueOf_J(tid);
    McjGcKeep _kk(key);
    McjObj* map = nullptr;
    {
        auto& reg = park_registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        map = reg.blockers;
    }
    if (!map) {
        if (!blocker) return;
        McjObj* fresh = mcj_new_HashMap();
        McjGcKeep _kf(fresh);
        auto& reg = park_registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        if (!reg.blockers) {
            mcj_gc_pin_object(fresh);
            reg.blockers = fresh;
        }
        map = reg.blockers;
    }
    auto& reg = park_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    if (blocker) {
        rt_Map_put(map, key, blocker);
    } else {
        rt_Map_remove(map, key);
    }
}

McjObj* get_thread_blocker(int64_t tid) {
    McjObj* map = nullptr;
    {
        auto& reg = park_registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        map = reg.blockers;
    }
    if (!map) return nullptr;
    McjObj* key = rt_Long_valueOf_J(tid);
    McjGcKeep _kk(key);
    auto& reg = park_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    return rt_Map_get(map, key);
}

void do_park(bool is_absolute, int64_t time, McjObj* blocker) {
    McjObj* cur = rt_Thread_currentThread();
    McjGcKeep _kt(cur);
    McjGcKeep _kb(blocker);
    int64_t tid = rt_Thread_getId(cur);
    if (rt_Thread_isInterrupted(cur)) return;
    if (is_absolute && time <= 0) return;
    auto ps = get_park_state(tid);
    if (blocker) set_thread_blocker(tid, blocker);
    struct BlockerClear {
        int64_t tid;
        bool active;
        ~BlockerClear() {
            if (active) set_thread_blocker(tid, nullptr);
        }
    } clear_guard{tid, blocker != nullptr};

    std::unique_lock<std::mutex> lk(ps->mu);
    if (ps->permit) {
        ps->permit = false;
        return;
    }
    if (!is_absolute && time == 0) {
        while (!ps->permit && !rt_Thread_isInterrupted(cur)) {
            ps->cv.wait_for(lk, std::chrono::milliseconds(20));
        }
    } else if (!is_absolute) {
        if (time <= 0) return;
        auto now0 = std::chrono::steady_clock::now();
        constexpr auto kMaxSteady = std::chrono::steady_clock::time_point::max();
        bool indefinite = (time >= (INT64_MAX / 2)) ||
                          (now0.time_since_epoch() >= std::chrono::steady_clock::duration::zero() &&
                           std::chrono::duration_cast<std::chrono::nanoseconds>(kMaxSteady - now0).count() <= time);
        if (indefinite) {
            while (!ps->permit && !rt_Thread_isInterrupted(cur)) {
                ps->cv.wait_for(lk, std::chrono::milliseconds(20));
            }
        } else {
            auto deadline = now0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                       std::chrono::nanoseconds(time));
            while (!ps->permit && !rt_Thread_isInterrupted(cur)) {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                auto step = std::min(deadline - now,
                                     std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                         std::chrono::milliseconds(20)));
                ps->cv.wait_for(lk, step);
            }
        }
    } else {
        constexpr int64_t kMaxSysMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::time_point::max().time_since_epoch()).count();
        constexpr int64_t kMinSysMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::time_point::min().time_since_epoch()).count();
        if (time <= kMinSysMs) {
            return;
        }
        if (time >= kMaxSysMs) {
            while (!ps->permit && !rt_Thread_isInterrupted(cur)) {
                ps->cv.wait_for(lk, std::chrono::milliseconds(20));
            }
        } else {
            auto deadline = std::chrono::system_clock::time_point(
                std::chrono::duration_cast<std::chrono::system_clock::duration>(
                    std::chrono::milliseconds(time)));
            while (!ps->permit && !rt_Thread_isInterrupted(cur)) {
                if (std::chrono::system_clock::now() >= deadline) break;
                ps->cv.wait_for(lk, std::chrono::milliseconds(20));
            }
        }
    }
    if (ps->permit) ps->permit = false;
}

void do_unpark(McjObj* thread_obj) {
    if (!thread_obj) return;
    int64_t tid = rt_Thread_getId(thread_obj);
    auto ps = get_park_state(tid);
    {
        std::lock_guard<std::mutex> lk(ps->mu);
        ps->permit = true;
    }
    ps->cv.notify_one();
}

// ---------------------------------------------------------------------------
// jdk.internal.misc.UnsafeConstants static fields
// ---------------------------------------------------------------------------
int32_t g_uc_addr_size = static_cast<int32_t>(sizeof(void*));
int32_t g_uc_page_size = 4096;
int32_t g_uc_big_endian =
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    1;
#else
    0;
#endif
int32_t g_uc_unaligned = 1;
int32_t g_uc_cache_line_flush = 0;

const McjFieldInfo kUnsafeConstantsFields[] = {
    {"ADDRESS_SIZE0", "I", MCJ_ACC_STATIC | MCJ_ACC_FINAL, 0, &g_uc_addr_size},
    {"PAGE_SIZE", "I", MCJ_ACC_STATIC | MCJ_ACC_FINAL, 0, &g_uc_page_size},
    {"BIG_ENDIAN", "Z", MCJ_ACC_STATIC | MCJ_ACC_FINAL, 0, &g_uc_big_endian},
    {"UNALIGNED_ACCESS", "Z", MCJ_ACC_STATIC | MCJ_ACC_FINAL, 0, &g_uc_unaligned},
    {"DATA_CACHE_LINE_FLUSH_SIZE", "I", MCJ_ACC_STATIC | MCJ_ACC_FINAL, 0, &g_uc_cache_line_flush},
};

// ---------------------------------------------------------------------------
// java.lang.invoke.VarHandle
// ---------------------------------------------------------------------------
struct McjVarHandleObj : McjObj {
    enum class Kind : uint8_t { INSTANCE_FIELD, STATIC_FIELD, ARRAY_ELEM, BYTE_ARRAY_VIEW };
    Kind kind = Kind::INSTANCE_FIELD;
    uint8_t prim_kind = MCJ_PRIM_REF;
    bool big_endian = false;
    bool is_final = false;
    int32_t scale = static_cast<int32_t>(sizeof(McjObj*));
    size_t offset = 0;
    void* static_addr = nullptr;
    const McjClassInfo* owner = nullptr;
    const McjClassInfo* value_type = nullptr;

    McjVarHandleObj() : McjObj(&MCJ_CLS_java_lang_invoke_VarHandle) {}
};

enum class VhSlot : uint8_t { INT, LONG, REF };

void vh_check_slot(const McjVarHandleObj* vh, VhSlot slot) {
    bool ok = false;
    switch (slot) {
        case VhSlot::INT:
            ok = (vh->prim_kind == MCJ_PRIM_BOOL || vh->prim_kind == MCJ_PRIM_BYTE ||
                  vh->prim_kind == MCJ_PRIM_CHAR || vh->prim_kind == MCJ_PRIM_SHORT ||
                  vh->prim_kind == MCJ_PRIM_INT);
            break;
        case VhSlot::LONG:
            ok = (vh->prim_kind == MCJ_PRIM_LONG);
            break;
        case VhSlot::REF:
            ok = (vh->prim_kind == MCJ_PRIM_REF);
            break;
    }
    if (!ok) throw_wrong_method_type("VarHandle access mode type mismatch");
}

// Widening checks for @PolymorphicSignature VarHandle access modes (JLS 5.1.2 /
// MethodHandle.asType). Note: mcj_rt_builtins.def collapses Z/B/C/S/I call-site
// descriptors onto the same int32_t entry points (B/S sign-extended, C zero-extended
// per JVMS), so static_cast<int64_t>(x) preserves numeric values; rejecting boolean-to-
// numeric or sub-word narrowing at those sites requires splitting the builtin entries.
void vh_check_store_i32(const McjVarHandleObj* vh) {
    switch (vh->prim_kind) {
        case MCJ_PRIM_BOOL:
        case MCJ_PRIM_BYTE:
        case MCJ_PRIM_CHAR:
        case MCJ_PRIM_SHORT:
        case MCJ_PRIM_INT:
        case MCJ_PRIM_LONG:
        case MCJ_PRIM_FLOAT:
        case MCJ_PRIM_DOUBLE:
            return;
        default:
            throw_wrong_method_type("VarHandle access mode type mismatch");
    }
}

void vh_check_store_i64(const McjVarHandleObj* vh) {
    switch (vh->prim_kind) {
        case MCJ_PRIM_LONG:
        case MCJ_PRIM_FLOAT:
        case MCJ_PRIM_DOUBLE:
            return;
        default:
            throw_wrong_method_type("VarHandle access mode type mismatch");
    }
}

void vh_check_load_as_i64(const McjVarHandleObj* vh) {
    switch (vh->prim_kind) {
        case MCJ_PRIM_BYTE:
        case MCJ_PRIM_CHAR:
        case MCJ_PRIM_SHORT:
        case MCJ_PRIM_INT:
        case MCJ_PRIM_LONG:
            return;
        default:
            throw_wrong_method_type("VarHandle access mode type mismatch");
    }
}

void vh_check_prim(const McjVarHandleObj* vh, uint8_t expected, const char* msg) {
    if (vh->prim_kind != expected) throw_wrong_method_type(msg);
}

void vh_check_int_or_bool(const McjVarHandleObj* vh) {
    if (vh->prim_kind != MCJ_PRIM_INT && vh->prim_kind != MCJ_PRIM_BOOL) {
        throw_wrong_method_type("VarHandle atomic op requires int or boolean field");
    }
}

void vh_check_writable(const McjVarHandleObj* vh) {
    if (vh->is_final) mcj_throw_uoe("Cannot write to final field via VarHandle");
}

void vh_check_field_store(const McjVarHandleObj* vh, McjObj* val) {
    if (!val || !vh->value_type || vh->value_type == &MCJ_CLS_java_lang_Object) return;
    if (!mcj_instanceof(val, vh->value_type)) {
        mcj_throw_class_cast(val->klass, vh->value_type);
    }
}

bool class_matches_field_desc(const McjClassInfo* ci, const char* desc) {
    if (!ci || !desc || !*desc) return false;
    if (desc_to_prim(desc) != ci->prim_kind) return false;
    if (ci->prim_kind != MCJ_PRIM_REF) return desc[1] == '\0';
    if (!ci->name) return false;
    if (desc[0] == 'L') {
        size_t n = std::strlen(desc);
        return n >= 2 && desc[n - 1] == ';' &&
               std::string_view(ci->name) == std::string_view(desc + 1, n - 2);
    }
    if (desc[0] == '[') return std::strcmp(ci->name, desc) == 0;
    return false;
}

McjVarHandleObj* as_vh(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_lang_invoke_VarHandle) {
        mcj_throw_uoe("VarHandle subclass not supported");
    }
    return static_cast<McjVarHandleObj*>(self);
}

uint8_t* vh_static_ptr(McjVarHandleObj* vh) {
    if (vh->kind != McjVarHandleObj::Kind::STATIC_FIELD) {
        throw_wrong_method_type("VarHandle requires a static field handle");
    }
    ensure_class_initialized(vh->owner);
    if (!vh->static_addr) throw_internal_error("VarHandle static field has no storage");
    return reinterpret_cast<uint8_t*>(vh->static_addr);
}

uint8_t* vh_instance_ptr(McjVarHandleObj* vh, McjObj* obj) {
    if (vh->kind != McjVarHandleObj::Kind::INSTANCE_FIELD) {
        throw_wrong_method_type("VarHandle requires an instance field handle");
    }
    mcj_check_null(obj);
    if (!vh->owner || !mcj_instanceof(obj, vh->owner)) {
        mcj_throw_class_cast(obj->klass, vh->owner);
    }
    return reinterpret_cast<uint8_t*>(obj) + vh->offset;
}

uint8_t* vh_array_ptr(McjVarHandleObj* vh, McjObj* arr, int32_t idx) {
    if (vh->kind != McjVarHandleObj::Kind::ARRAY_ELEM &&
        vh->kind != McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        throw_wrong_method_type("VarHandle requires an array or byte-array-view handle");
    }
    mcj_check_null(arr);
    if (vh->kind == McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        if (arr->klass != &MCJ_CLS_ARR_B) {
            mcj_throw_class_cast(arr->klass, &MCJ_CLS_ARR_B);
        }
        auto* ba = static_cast<McjByteArray*>(arr);
        if (idx < 0 || static_cast<int64_t>(idx) + vh->scale > ba->length) {
            mcj_throw_ioobe("VarHandle byte array view index out of bounds");
        }
        return reinterpret_cast<uint8_t*>(ba->elems.data()) + idx;
    }
    if (!arr->klass || arr->klass->array_dims == 0) {
        mcj_throw_class_cast(arr->klass, vh->owner);
    }
    const McjClassInfo* comp = (arr->klass->array_dims == 1) ? arr->klass->component_type
                                                             : &MCJ_CLS_java_lang_Object;
    uint8_t arr_pk = comp ? comp->prim_kind : MCJ_PRIM_REF;
    if (arr_pk != vh->prim_kind) {
        mcj_throw_class_cast(arr->klass, vh->owner);
    }
    if (vh->prim_kind == MCJ_PRIM_REF && vh->owner && !mcj_instanceof(arr, vh->owner)) {
        mcj_throw_class_cast(arr->klass, vh->owner);
    }
    int32_t len = u_array_length(arr);
    if (idx < 0 || idx >= len) mcj_throw_aioobe(idx, len);
    return u_array_data(arr) + static_cast<size_t>(idx) * static_cast<size_t>(vh->scale);
}

int32_t vh_load_i32(McjVarHandleObj* vh, uint8_t* p, int mo) {
    if (vh->kind == McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        if (mo == __ATOMIC_SEQ_CST || mo == __ATOMIC_ACQUIRE) __atomic_thread_fence(mo);
        if (vh->scale == 2) {
            uint16_t raw = 0;
            std::memcpy(&raw, p, 2);
            if (vh->big_endian != is_host_big_endian()) raw = bswap16(raw);
            return vh->prim_kind == MCJ_PRIM_CHAR ? static_cast<int32_t>(raw)
                                                  : static_cast<int32_t>(static_cast<int16_t>(raw));
        }
        uint32_t raw = 0;
        std::memcpy(&raw, p, 4);
        if (vh->big_endian != is_host_big_endian()) raw = bswap32(raw);
        return static_cast<int32_t>(raw);
    }
    if (vh->kind == McjVarHandleObj::Kind::ARRAY_ELEM) {
        if (vh->scale == 1) {
            uint8_t v = (mo == __ATOMIC_RELAXED) ? __atomic_load_n(p, __ATOMIC_RELAXED)
                                                 : __atomic_load_n(p, mo);
            return vh->prim_kind == MCJ_PRIM_BOOL ? (v != 0 ? 1 : 0)
                                                  : static_cast<int32_t>(static_cast<int8_t>(v));
        }
        if (vh->scale == 2) {
            uint16_t v = __atomic_load_n(reinterpret_cast<uint16_t*>(p), mo);
            return vh->prim_kind == MCJ_PRIM_CHAR ? static_cast<int32_t>(v)
                                                  : static_cast<int32_t>(static_cast<int16_t>(v));
        }
    }
    int32_t v = __atomic_load_n(reinterpret_cast<int32_t*>(p), mo);
    switch (vh->prim_kind) {
        case MCJ_PRIM_BOOL:  return v != 0 ? 1 : 0;
        case MCJ_PRIM_BYTE:  return static_cast<int32_t>(static_cast<int8_t>(v));
        case MCJ_PRIM_CHAR:  return static_cast<int32_t>(static_cast<uint16_t>(v));
        case MCJ_PRIM_SHORT: return static_cast<int32_t>(static_cast<int16_t>(v));
        default:             return v;
    }
}

void vh_store_i32(McjVarHandleObj* vh, uint8_t* p, int32_t v, int mo) {
    if (vh->kind == McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        if (mo == __ATOMIC_SEQ_CST || mo == __ATOMIC_RELEASE) __atomic_thread_fence(mo);
        if (vh->scale == 2) {
            uint16_t raw = static_cast<uint16_t>(v);
            if (vh->big_endian != is_host_big_endian()) raw = bswap16(raw);
            std::memcpy(p, &raw, 2);
        } else {
            uint32_t raw = static_cast<uint32_t>(v);
            if (vh->big_endian != is_host_big_endian()) raw = bswap32(raw);
            std::memcpy(p, &raw, 4);
        }
        if (mo == __ATOMIC_SEQ_CST) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return;
    }
    if (vh->kind == McjVarHandleObj::Kind::ARRAY_ELEM) {
        if (vh->scale == 1) {
            uint8_t b = (vh->prim_kind == MCJ_PRIM_BOOL) ? (v != 0 ? 1 : 0) : static_cast<uint8_t>(v);
            __atomic_store_n(p, b, mo);
            return;
        }
        if (vh->scale == 2) {
            uint16_t s = static_cast<uint16_t>(v);
            __atomic_store_n(reinterpret_cast<uint16_t*>(p), s, mo);
            return;
        }
    }
    int32_t norm = v;
    switch (vh->prim_kind) {
        case MCJ_PRIM_BOOL:  norm = v != 0 ? 1 : 0; break;
        case MCJ_PRIM_BYTE:  norm = static_cast<int32_t>(static_cast<int8_t>(v)); break;
        case MCJ_PRIM_CHAR:  norm = static_cast<int32_t>(static_cast<uint16_t>(v)); break;
        case MCJ_PRIM_SHORT: norm = static_cast<int32_t>(static_cast<int16_t>(v)); break;
        default: break;
    }
    __atomic_store_n(reinterpret_cast<int32_t*>(p), norm, mo);
}

int64_t vh_load_i64(McjVarHandleObj* vh, uint8_t* p, int mo) {
    if (vh->kind == McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        if (mo == __ATOMIC_SEQ_CST || mo == __ATOMIC_ACQUIRE) __atomic_thread_fence(mo);
        uint64_t raw = 0;
        std::memcpy(&raw, p, 8);
        if (vh->big_endian != is_host_big_endian()) raw = bswap64(raw);
        return static_cast<int64_t>(raw);
    }
    return __atomic_load_n(reinterpret_cast<int64_t*>(p), mo);
}

void vh_store_i64(McjVarHandleObj* vh, uint8_t* p, int64_t v, int mo) {
    if (vh->kind == McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        if (mo == __ATOMIC_SEQ_CST || mo == __ATOMIC_RELEASE) __atomic_thread_fence(mo);
        uint64_t raw = static_cast<uint64_t>(v);
        if (vh->big_endian != is_host_big_endian()) raw = bswap64(raw);
        std::memcpy(p, &raw, 8);
        if (mo == __ATOMIC_SEQ_CST) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return;
    }
    __atomic_store_n(reinterpret_cast<int64_t*>(p), v, mo);
}

void vh_store_from_i32(McjVarHandleObj* vh, uint8_t* p, int32_t v, int mo) {
    if (vh->prim_kind == MCJ_PRIM_LONG) {
        vh_store_i64(vh, p, static_cast<int64_t>(v), mo);
        return;
    }
    if (vh->prim_kind == MCJ_PRIM_FLOAT) {
        float f = static_cast<float>(v);
        int32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        vh_store_i32(vh, p, bits, mo);
        return;
    }
    if (vh->prim_kind == MCJ_PRIM_DOUBLE) {
        double d = static_cast<double>(v);
        int64_t bits = 0;
        std::memcpy(&bits, &d, sizeof(bits));
        vh_store_i64(vh, p, bits, mo);
        return;
    }
    vh_store_i32(vh, p, v, mo);
}

void vh_store_from_i64(McjVarHandleObj* vh, uint8_t* p, int64_t v, int mo) {
    if (vh->prim_kind == MCJ_PRIM_FLOAT) {
        float f = static_cast<float>(v);
        int32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        vh_store_i32(vh, p, bits, mo);
        return;
    }
    if (vh->prim_kind == MCJ_PRIM_DOUBLE) {
        double d = static_cast<double>(v);
        int64_t bits = 0;
        std::memcpy(&bits, &d, sizeof(bits));
        vh_store_i64(vh, p, bits, mo);
        return;
    }
    vh_store_i64(vh, p, v, mo);
}

int64_t vh_load_as_i64(McjVarHandleObj* vh, uint8_t* p, int mo) {
    if (vh->prim_kind == MCJ_PRIM_LONG) return vh_load_i64(vh, p, mo);
    return static_cast<int64_t>(vh_load_i32(vh, p, mo));
}

void vh_check_array_store(McjVarHandleObj* vh, McjObj* arr, McjObj* val) {
    if (!val || !arr->klass || arr->klass->array_dims == 0) return;
    if (vh->value_type && vh->value_type != &MCJ_CLS_java_lang_Object &&
        !mcj_instanceof(val, vh->value_type)) {
        mcj_throw_class_cast(val->klass, vh->value_type);
    }
    if (arr->klass->component_type &&
        arr->klass->component_type != &MCJ_CLS_java_lang_Object) {
        if (!mcj_instanceof(val, arr->klass->component_type)) {
            mcj_throw_array_store(val->klass, arr->klass->component_type);
        }
    }
}

// ---------------------------------------------------------------------------
// java.util.concurrent.ThreadLocalRandom
// ---------------------------------------------------------------------------
std::atomic<uint64_t> g_tlr_seeder{0x243f6a8885a308d3ULL};
std::atomic<int32_t> g_tlr_probe_gen{0};

constexpr uint64_t kGoldenGamma = 0x9e3779b97f4a7c15ULL;
constexpr uint32_t kProbeIncrement = 0x9e3779b9U;

uint64_t mix64(uint64_t z) noexcept {
    z = (z ^ (z >> 33)) * 0xff51afd7ed558ccdULL;
    z = (z ^ (z >> 33)) * 0xc4ceb9fe1a85ec53ULL;
    return z ^ (z >> 33);
}

int32_t mix32(uint64_t z) noexcept {
    z = (z ^ (z >> 33)) * 0xff51afd7ed558ccdULL;
    return static_cast<int32_t>(((z ^ (z >> 33)) * 0xc4ceb9fe1a85ec53ULL) >> 32);
}

struct TlrState {
    uint64_t seed = 0;
    int32_t probe = 0;
    int32_t secondary = 0;
    bool inited = false;
    bool have_gauss = false;
    double next_gauss = 0.0;
};

thread_local TlrState tl_tlr;

void tlr_ensure_init() noexcept {
    if (!tl_tlr.inited) {
        uint64_t s = g_tlr_seeder.fetch_add(0xbb67ae8584caa73bULL, std::memory_order_relaxed);
        tl_tlr.seed = mix64(s + 0x9e3779b97f4a7c15ULL);
        int32_t p = static_cast<int32_t>(
            static_cast<uint32_t>(g_tlr_probe_gen.fetch_add(static_cast<int32_t>(kProbeIncrement),
                                                            std::memory_order_relaxed)) +
            kProbeIncrement);
        tl_tlr.probe = (p == 0) ? 1 : p;
        tl_tlr.inited = true;
    }
}

uint64_t tlr_next_seed() noexcept {
    tlr_ensure_init();
    tl_tlr.seed += kGoldenGamma;
    return tl_tlr.seed;
}

struct McjThreadLocalRandomObj : McjRandom {
    McjThreadLocalRandomObj() : McjRandom(&MCJ_CLS_java_util_concurrent_ThreadLocalRandom) {}
    int32_t rnd_next(int32_t bits) override {
        return static_cast<int32_t>(static_cast<uint32_t>(mix32(tlr_next_seed())) >> (32 - bits));
    }
};

McjObj* tlr_singleton() {
    static std::once_flag once;
    static McjObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjThreadLocalRandomObj();
        mcj_gc_pin_object(inst);
    });
    return inst;
}

// ---------------------------------------------------------------------------
// java.lang.StackWalker & StackFrame
// ---------------------------------------------------------------------------
struct McjStackFrameObj : McjObj {
    std::string class_name;
    std::string method_name;
    std::string file_name;
    int32_t line_number = -1;

    McjStackFrameObj(std::string cn, std::string mn, std::string fn, int32_t ln)
        : McjObj(&MCJ_CLS_java_lang_StackWalker_StackFrame),
          class_name(std::move(cn)),
          method_name(std::move(mn)),
          file_name(std::move(fn)),
          line_number(ln) {}
};

McjStackFrameObj* as_stack_frame(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_lang_StackWalker_StackFrame) {
        mcj_throw_uoe("StackFrame implementation not supported");
    }
    return static_cast<McjStackFrameObj*>(self);
}

McjObj* stack_walker_singleton() {
    static std::once_flag once;
    static McjObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjObj(&MCJ_CLS_java_lang_StackWalker);
        mcj_gc_pin_object(inst);
    });
    return inst;
}

// ---------------------------------------------------------------------------
// java.security.Permission & java.io.FilePermission
// ---------------------------------------------------------------------------
struct McjPermissionObj : McjObj {
    std::string name;
    std::string actions;

    McjPermissionObj(const McjClassInfo* k, std::string n, std::string a)
        : McjObj(k), name(std::move(n)), actions(std::move(a)) {}
};

bool is_perm_layout(const McjObj* self) {
    return self && (self->klass == &MCJ_CLS_java_security_Permission ||
                    self->klass == &MCJ_CLS_java_io_FilePermission);
}

// ---------------------------------------------------------------------------
// Nestmate helper for jdk.internal.reflect.Reflection
// ---------------------------------------------------------------------------
std::string_view nest_host_name(const McjClassInfo* ci) {
    if (!ci || !ci->name) return {};
    std::string_view nm(ci->name);
    size_t dollar = nm.find('$');
    return dollar == std::string_view::npos ? nm : nm.substr(0, dollar);
}

const McjClassInfo* const kEnumIfaces[] = { &MCJ_CLS_java_lang_Comparable, &MCJ_CLS_java_io_Serializable };

} // namespace

// ---------------------------------------------------------------------------
// ClassInfo definitions (cls_ids 620..628, 631..632; 629..630 in mcj_rt_io.cpp)
// ---------------------------------------------------------------------------
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_lang_invoke_VarHandle, 620,
                      "java/lang/invoke/VarHandle", "java.lang.invoke.VarHandle",
                      MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
                      nullptr, 0, sizeof(McjVarHandleObj), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_lang_StackWalker, 621,
                      "java/lang/StackWalker", "java.lang.StackWalker",
                      MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object,
                      nullptr, 0, sizeof(McjObj), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_lang_StackWalker_Option, 622,
                      "java/lang/StackWalker$Option", "java.lang.StackWalker$Option",
                      MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum,
                      kEnumIfaces, 2, sizeof(McjEnumBase), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_lang_StackWalker_StackFrame, 623,
                      "java/lang/StackWalker$StackFrame", "java.lang.StackWalker$StackFrame",
                      MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
                      nullptr, 0, sizeof(McjStackFrameObj), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_lang_StackWalker_ExtendedOption, 624,
                      "java/lang/StackWalker$ExtendedOption", "java.lang.StackWalker$ExtendedOption",
                      MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum,
                      kEnumIfaces, 2, sizeof(McjEnumBase), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_security_Permission, 625,
                      "java/security/Permission", "java.security.Permission",
                      MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
                      kUnsafeSerIfaces, 1, sizeof(McjPermissionObj), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_io_FilePermission, 626,
                      "java/io/FilePermission", "java.io.FilePermission",
                      MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_security_Permission,
                      kUnsafeSerIfaces, 1, sizeof(McjPermissionObj), mcj_new_FilePermission, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ThreadLocalRandom, 627,
                      "java/util/concurrent/ThreadLocalRandom", "java.util.concurrent.ThreadLocalRandom",
                      MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_util_Random,
                      nullptr, 0, sizeof(McjThreadLocalRandomObj), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_LockSupport, 628,
                      "java/util/concurrent/locks/LockSupport", "java.util.concurrent.locks.LockSupport",
                      MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object,
                      nullptr, 0, sizeof(McjObj), nullptr, nullptr, 0);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_jdk_internal_misc_UnsafeConstants, 631,
                      "jdk/internal/misc/UnsafeConstants", "jdk.internal.misc.UnsafeConstants",
                      MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object,
                      nullptr, 0, sizeof(McjObj), nullptr, kUnsafeConstantsFields, 5);
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_javax_tools_ToolProvider, 632,
                      "javax/tools/ToolProvider", "javax.tools.ToolProvider",
                      MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object,
                      nullptr, 0, sizeof(McjObj), nullptr, nullptr, 0);
static const McjClassInfo* const kJarFileIfaces[] = {
    &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_lang_AutoCloseable
};
MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_util_jar_JarFile, 633,
                      "java/util/jar/JarFile", "java.util.jar.JarFile",
                      MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_zip_ZipFile,
                      kJarFileIfaces, 2, sizeof(McjObj), mcj_new_JarFile, nullptr, 0);

extern "C" {

// ---------------------------------------------------------------------------
// 1. Unsafe (jdk.internal.misc.Unsafe & sun.misc.Unsafe)
// ---------------------------------------------------------------------------
void rt_Unsafe2_registerNatives() {}
void rt_Inet4Address_init() {}
void rt_Inet6Address_init() {}
int32_t rt_PortConfig_getLower0() { return 32768; }
int32_t rt_PortConfig_getUpper0() { return 60999; }

McjObj* rt_SunUnsafe_getUnsafe() {
    if (MCJ_CLS_sun_misc_Unsafe.field_count > 0 && MCJ_CLS_sun_misc_Unsafe.fields[0].static_addr) {
        return *reinterpret_cast<McjObj**>(MCJ_CLS_sun_misc_Unsafe.fields[0].static_addr);
    }
    static McjObj inst(&MCJ_CLS_sun_misc_Unsafe);
    return &inst;
}

int32_t rt_Unsafe2_getBoolean(McjObj* /*s*/, McjObj* o, int64_t off) {
    uint8_t v = 0;
    std::memcpy(&v, u_ptr(o, off), 1);
    return v != 0 ? 1 : 0;
}
void rt_Unsafe2_putBoolean(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    int32_t b32 = v != 0 ? 1 : 0;
    if (is_subword_instance_field(o, off, 'Z')) {
        std::memcpy(u_ptr(o, off), &b32, 4);
    } else {
        uint8_t b = static_cast<uint8_t>(b32);
        std::memcpy(u_ptr(o, off), &b, 1);
    }
}
int32_t rt_Unsafe2_getByte(McjObj* /*s*/, McjObj* o, int64_t off) {
    int8_t v = 0;
    std::memcpy(&v, u_ptr(o, off), 1);
    return v;
}
void rt_Unsafe2_putByte(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    int8_t b = static_cast<int8_t>(v);
    if (is_subword_instance_field(o, off, 'B')) {
        int32_t b32 = static_cast<int32_t>(b);
        std::memcpy(u_ptr(o, off), &b32, 4);
    } else {
        std::memcpy(u_ptr(o, off), &b, 1);
    }
}
int32_t rt_Unsafe2_getByte_J(McjObj* /*s*/, int64_t addr) {
    int8_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), 1);
    return v;
}
void rt_Unsafe2_putByte_JB(McjObj* /*s*/, int64_t addr, int32_t v) {
    int8_t b = static_cast<int8_t>(v);
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &b, 1);
}
int32_t rt_Unsafe2_getShort(McjObj* /*s*/, McjObj* o, int64_t off) {
    int16_t v = 0;
    std::memcpy(&v, u_ptr(o, off), 2);
    return v;
}
void rt_Unsafe2_putShort(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    int16_t s = static_cast<int16_t>(v);
    if (is_subword_instance_field(o, off, 'S')) {
        int32_t s32 = static_cast<int32_t>(s);
        std::memcpy(u_ptr(o, off), &s32, 4);
    } else {
        std::memcpy(u_ptr(o, off), &s, 2);
    }
}
int32_t rt_Unsafe2_getChar(McjObj* /*s*/, McjObj* o, int64_t off) {
    uint16_t v = 0;
    std::memcpy(&v, u_ptr(o, off), 2);
    return v;
}
void rt_Unsafe2_putChar(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    uint16_t c = static_cast<uint16_t>(v);
    if (is_subword_instance_field(o, off, 'C')) {
        int32_t c32 = static_cast<int32_t>(c);
        std::memcpy(u_ptr(o, off), &c32, 4);
    } else {
        std::memcpy(u_ptr(o, off), &c, 2);
    }
}
int32_t rt_Unsafe2_getInt(McjObj* /*s*/, McjObj* o, int64_t off) {
    int32_t v = 0;
    std::memcpy(&v, u_ptr(o, off), 4);
    return v;
}
void rt_Unsafe2_putInt(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    std::memcpy(u_ptr(o, off), &v, 4);
}
int32_t rt_Unsafe2_getInt_J(McjObj* /*s*/, int64_t addr) {
    int32_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), 4);
    return v;
}
void rt_Unsafe2_putInt_JI(McjObj* /*s*/, int64_t addr, int32_t v) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &v, 4);
}
int64_t rt_Unsafe2_getLong(McjObj* /*s*/, McjObj* o, int64_t off) {
    int64_t v = 0;
    std::memcpy(&v, u_ptr(o, off), 8);
    return v;
}
void rt_Unsafe2_putLong(McjObj* /*s*/, McjObj* o, int64_t off, int64_t v) {
    std::memcpy(u_ptr(o, off), &v, 8);
}
int64_t rt_Unsafe2_getLong_J(McjObj* /*s*/, int64_t addr) {
    int64_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), 8);
    return v;
}
void rt_Unsafe2_putLong_JJ(McjObj* /*s*/, int64_t addr, int64_t v) {
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &v, 8);
}
float rt_Unsafe2_getFloat(McjObj* /*s*/, McjObj* o, int64_t off) {
    float v = 0.0f;
    std::memcpy(&v, u_ptr(o, off), 4);
    return v;
}
void rt_Unsafe2_putFloat(McjObj* /*s*/, McjObj* o, int64_t off, float v) {
    std::memcpy(u_ptr(o, off), &v, 4);
}
double rt_Unsafe2_getDouble(McjObj* /*s*/, McjObj* o, int64_t off) {
    double v = 0.0;
    std::memcpy(&v, u_ptr(o, off), 8);
    return v;
}
void rt_Unsafe2_putDouble(McjObj* /*s*/, McjObj* o, int64_t off, double v) {
    std::memcpy(u_ptr(o, off), &v, 8);
}
McjObj* rt_Unsafe2_getReference(McjObj* /*s*/, McjObj* o, int64_t off) {
    McjObj* v = nullptr;
    std::memcpy(&v, u_ptr(o, off), sizeof(McjObj*));
    return v;
}
void rt_Unsafe2_putReference(McjObj* /*s*/, McjObj* o, int64_t off, McjObj* v) {
    std::memcpy(u_ptr(o, off), &v, sizeof(McjObj*));
}

int32_t rt_Unsafe2_getBooleanVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    return __atomic_load_n(u_ptr(o, off), __ATOMIC_SEQ_CST) != 0 ? 1 : 0;
}
void rt_Unsafe2_putBooleanVolatile(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    int32_t b32 = v != 0 ? 1 : 0;
    if (is_subword_instance_field(o, off, 'Z')) {
        __atomic_store_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), b32, __ATOMIC_SEQ_CST);
    } else {
        __atomic_store_n(u_ptr(o, off), static_cast<uint8_t>(b32), __ATOMIC_SEQ_CST);
    }
}
int32_t rt_Unsafe2_getByteVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    return static_cast<int8_t>(__atomic_load_n(u_ptr(o, off), __ATOMIC_SEQ_CST));
}
void rt_Unsafe2_putByteVolatile(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    int8_t b = static_cast<int8_t>(v);
    if (is_subword_instance_field(o, off, 'B')) {
        __atomic_store_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), static_cast<int32_t>(b), __ATOMIC_SEQ_CST);
    } else {
        __atomic_store_n(u_ptr(o, off), static_cast<uint8_t>(b), __ATOMIC_SEQ_CST);
    }
}
int32_t rt_Unsafe2_getShortVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    return static_cast<int16_t>(__atomic_load_n(reinterpret_cast<uint16_t*>(u_ptr(o, off)), __ATOMIC_SEQ_CST));
}
void rt_Unsafe2_putShortVolatile(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    int16_t s = static_cast<int16_t>(v);
    if (is_subword_instance_field(o, off, 'S')) {
        __atomic_store_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), static_cast<int32_t>(s), __ATOMIC_SEQ_CST);
    } else {
        __atomic_store_n(reinterpret_cast<uint16_t*>(u_ptr(o, off)), static_cast<uint16_t>(s), __ATOMIC_SEQ_CST);
    }
}
int32_t rt_Unsafe2_getCharVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    return __atomic_load_n(reinterpret_cast<uint16_t*>(u_ptr(o, off)), __ATOMIC_SEQ_CST);
}
void rt_Unsafe2_putCharVolatile(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    uint16_t c = static_cast<uint16_t>(v);
    if (is_subword_instance_field(o, off, 'C')) {
        __atomic_store_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), static_cast<int32_t>(c), __ATOMIC_SEQ_CST);
    } else {
        __atomic_store_n(reinterpret_cast<uint16_t*>(u_ptr(o, off)), c, __ATOMIC_SEQ_CST);
    }
}
int32_t rt_Unsafe2_getIntVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    return __atomic_load_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), __ATOMIC_SEQ_CST);
}
void rt_Unsafe2_putIntVolatile(McjObj* /*s*/, McjObj* o, int64_t off, int32_t v) {
    __atomic_store_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), v, __ATOMIC_SEQ_CST);
}
int64_t rt_Unsafe2_getLongVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    return __atomic_load_n(reinterpret_cast<int64_t*>(u_ptr(o, off)), __ATOMIC_SEQ_CST);
}
void rt_Unsafe2_putLongVolatile(McjObj* /*s*/, McjObj* o, int64_t off, int64_t v) {
    __atomic_store_n(reinterpret_cast<int64_t*>(u_ptr(o, off)), v, __ATOMIC_SEQ_CST);
}
float rt_Unsafe2_getFloatVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    uint32_t bits = __atomic_load_n(reinterpret_cast<uint32_t*>(u_ptr(o, off)), __ATOMIC_SEQ_CST);
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    return f;
}
void rt_Unsafe2_putFloatVolatile(McjObj* /*s*/, McjObj* o, int64_t off, float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, 4);
    __atomic_store_n(reinterpret_cast<uint32_t*>(u_ptr(o, off)), bits, __ATOMIC_SEQ_CST);
}
double rt_Unsafe2_getDoubleVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    uint64_t bits = __atomic_load_n(reinterpret_cast<uint64_t*>(u_ptr(o, off)), __ATOMIC_SEQ_CST);
    double d = 0.0;
    std::memcpy(&d, &bits, 8);
    return d;
}
void rt_Unsafe2_putDoubleVolatile(McjObj* /*s*/, McjObj* o, int64_t off, double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, 8);
    __atomic_store_n(reinterpret_cast<uint64_t*>(u_ptr(o, off)), bits, __ATOMIC_SEQ_CST);
}
McjObj* rt_Unsafe2_getReferenceVolatile(McjObj* /*s*/, McjObj* o, int64_t off) {
    return reinterpret_cast<McjObj*>(__atomic_load_n(reinterpret_cast<uintptr_t*>(u_ptr(o, off)), __ATOMIC_SEQ_CST));
}
void rt_Unsafe2_putReferenceVolatile(McjObj* /*s*/, McjObj* o, int64_t off, McjObj* v) {
    __atomic_store_n(reinterpret_cast<uintptr_t*>(u_ptr(o, off)), reinterpret_cast<uintptr_t>(v), __ATOMIC_SEQ_CST);
}

int32_t rt_Unsafe2_compareAndSetInt(McjObj* /*s*/, McjObj* o, int64_t off, int32_t expected, int32_t x) {
    return __atomic_compare_exchange_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), &expected, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_Unsafe2_compareAndExchangeInt(McjObj* /*s*/, McjObj* o, int64_t off, int32_t expected, int32_t x) {
    __atomic_compare_exchange_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), &expected, x,
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
int32_t rt_Unsafe2_compareAndSetLong(McjObj* /*s*/, McjObj* o, int64_t off, int64_t expected, int64_t x) {
    return __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(u_ptr(o, off)), &expected, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int64_t rt_Unsafe2_compareAndExchangeLong(McjObj* /*s*/, McjObj* o, int64_t off, int64_t expected, int64_t x) {
    __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(u_ptr(o, off)), &expected, x,
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
int32_t rt_Unsafe2_compareAndSetReference(McjObj* /*s*/, McjObj* o, int64_t off, McjObj* expected, McjObj* x) {
    uintptr_t exp = reinterpret_cast<uintptr_t>(expected);
    return __atomic_compare_exchange_n(reinterpret_cast<uintptr_t*>(u_ptr(o, off)), &exp,
                                       reinterpret_cast<uintptr_t>(x),
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
McjObj* rt_Unsafe2_compareAndExchangeReference(McjObj* /*s*/, McjObj* o, int64_t off, McjObj* expected, McjObj* x) {
    uintptr_t exp = reinterpret_cast<uintptr_t>(expected);
    __atomic_compare_exchange_n(reinterpret_cast<uintptr_t*>(u_ptr(o, off)), &exp,
                                reinterpret_cast<uintptr_t>(x),
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return reinterpret_cast<McjObj*>(exp);
}
McjObj* rt_Unsafe2_getAndSetReference(McjObj* /*s*/, McjObj* o, int64_t off, McjObj* x) {
    return reinterpret_cast<McjObj*>(__atomic_exchange_n(reinterpret_cast<uintptr_t*>(u_ptr(o, off)),
                                                         reinterpret_cast<uintptr_t>(x), __ATOMIC_SEQ_CST));
}
int32_t rt_Unsafe2_getAndSetInt(McjObj* /*s*/, McjObj* o, int64_t off, int32_t x) {
    return __atomic_exchange_n(reinterpret_cast<int32_t*>(u_ptr(o, off)), x, __ATOMIC_SEQ_CST);
}
int64_t rt_Unsafe2_getAndSetLong(McjObj* /*s*/, McjObj* o, int64_t off, int64_t x) {
    return __atomic_exchange_n(reinterpret_cast<int64_t*>(u_ptr(o, off)), x, __ATOMIC_SEQ_CST);
}
int32_t rt_Unsafe2_getAndAddInt(McjObj* /*s*/, McjObj* o, int64_t off, int32_t delta) {
    return __atomic_fetch_add(reinterpret_cast<int32_t*>(u_ptr(o, off)), delta, __ATOMIC_SEQ_CST);
}
int64_t rt_Unsafe2_getAndAddLong(McjObj* /*s*/, McjObj* o, int64_t off, int64_t delta) {
    return __atomic_fetch_add(reinterpret_cast<int64_t*>(u_ptr(o, off)), delta, __ATOMIC_SEQ_CST);
}

void rt_Unsafe2_loadFence(McjObj* /*s*/) { __atomic_thread_fence(__ATOMIC_ACQUIRE); }
void rt_Unsafe2_storeFence(McjObj* /*s*/) { __atomic_thread_fence(__ATOMIC_RELEASE); }
void rt_Unsafe2_fullFence(McjObj* /*s*/) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

void rt_Unsafe2_park(McjObj* /*s*/, int32_t is_absolute, int64_t time) {
    do_park(is_absolute != 0, time, nullptr);
}
void rt_Unsafe2_unpark(McjObj* /*s*/, McjObj* thread_obj) {
    do_unpark(thread_obj);
}

int64_t rt_Unsafe2_allocateMemory0(McjObj* /*s*/, int64_t bytes) {
    if (bytes < 0) mcj_throw_iae("Negative allocation size");
    if (bytes == 0) return 0;
    void* p = std::malloc(static_cast<size_t>(bytes));
    if (!p) throw_oom_msg("Unable to allocate native memory");
    return static_cast<int64_t>(reinterpret_cast<uintptr_t>(p));
}
int64_t rt_Unsafe2_reallocateMemory0(McjObj* /*s*/, int64_t addr, int64_t bytes) {
    if (bytes < 0) mcj_throw_iae("Negative allocation size");
    void* old_p = reinterpret_cast<void*>(static_cast<uintptr_t>(addr));
    if (bytes == 0) {
        std::free(old_p);
        return 0;
    }
    void* p = std::realloc(old_p, static_cast<size_t>(bytes));
    if (!p) throw_oom_msg("Unable to reallocate native memory");
    return static_cast<int64_t>(reinterpret_cast<uintptr_t>(p));
}
void rt_Unsafe2_freeMemory0(McjObj* /*s*/, int64_t addr) {
    std::free(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)));
}
void rt_Unsafe2_copyMemory0(McjObj* /*s*/, McjObj* src_base, int64_t src_off,
                            McjObj* dst_base, int64_t dst_off, int64_t bytes) {
    if (bytes < 0) mcj_throw_iae("Negative copy size");
    if (bytes == 0) return;
    std::memmove(u_ptr(dst_base, dst_off), u_ptr(src_base, src_off), static_cast<size_t>(bytes));
}
void rt_Unsafe2_setMemory0(McjObj* /*s*/, McjObj* o, int64_t off, int64_t bytes, int32_t val) {
    if (bytes < 0) mcj_throw_iae("Negative set size");
    if (bytes == 0) return;
    std::memset(u_ptr(o, off), val & 0xFF, static_cast<size_t>(bytes));
}

int64_t rt_Unsafe2_objectFieldOffset1(McjObj* /*s*/, McjObj* cls_obj, McjObj* name_obj) {
    mcj_check_null(cls_obj);
    std::string nm = u_str(name_obj);
    const McjClassInfo* ci = static_cast<McjClass*>(cls_obj)->target;
    const McjFieldInfo* f = find_field_in_hierarchy(ci, nm, false, true);
    if (!f) {
        std::string cn = (ci && ci->dot_name) ? ci->dot_name : "<null>";
        throw_internal_error("No such instance field: " + cn + "." + nm);
    }
    return static_cast<int64_t>(f->offset);
}
McjObj* rt_Unsafe2_staticFieldBase0(McjObj* /*s*/, McjObj* field_obj) {
    const McjFieldInfo* f = lookup_reflect_field(field_obj);
    if (!f || !(f->flags & MCJ_ACC_STATIC)) mcj_throw_iae("Field is not static");
    McjObj* cls_obj = rt_Field_getDeclaringClass(field_obj);
    if (cls_obj) ensure_class_initialized(static_cast<McjClass*>(cls_obj)->target);
    return static_field_base_sentinel();
}
int64_t rt_Unsafe2_staticFieldOffset0(McjObj* /*s*/, McjObj* field_obj) {
    const McjFieldInfo* f = lookup_reflect_field(field_obj);
    if (!f || !(f->flags & MCJ_ACC_STATIC) || !f->static_addr) {
        mcj_throw_iae("Field is not static or has no storage");
    }
    return static_cast<int64_t>(reinterpret_cast<uintptr_t>(f->static_addr));
}
int32_t rt_Unsafe2_shouldBeInitialized0(McjObj* /*s*/, McjObj* cls_obj) {
    mcj_check_null(cls_obj);
    return 0;
}
void rt_Unsafe2_ensureClassInitialized0(McjObj* /*s*/, McjObj* cls_obj) {
    mcj_check_null(cls_obj);
    ensure_class_initialized(static_cast<McjClass*>(cls_obj)->target);
}
McjObj* rt_Unsafe2_allocateInstance(McjObj* /*s*/, McjObj* cls_obj) {
    mcj_check_null(cls_obj);
    const McjClassInfo* ci = static_cast<McjClass*>(cls_obj)->target;
    if (!ci || (ci->flags & (MCJ_ACC_ABSTRACT | MCJ_ACC_INTERFACE)) ||
        ci->array_dims > 0 || ci->prim_kind != MCJ_PRIM_REF || !ci->new_instance_fn) {
        std::string cn = (ci && ci->dot_name) ? ci->dot_name : "<null>";
        throw_instantiation("Cannot allocate instance of " + cn);
    }
    ensure_class_initialized(ci);
    return ci->new_instance_fn();
}

// ---------------------------------------------------------------------------
// 2. jdk.internal.reflect.Reflection
// ---------------------------------------------------------------------------
McjObj* rt_Reflection_getCallerClass() {
    McjThrowable tmp(&MCJ_CLS_java_lang_Throwable);
    tmp.capture_stack_trace();
    // Skip any Reflection frame and the immediate @CallerSensitive method frame.
    size_t idx = 0;
    while (idx < tmp.stack_trace.size() &&
           tmp.stack_trace[idx].class_name == "jdk.internal.reflect.Reflection") {
        ++idx;
    }
    if (idx < tmp.stack_trace.size()) ++idx; // skip @CallerSensitive frame
    if (idx < tmp.stack_trace.size()) {
        std::string internal = u_dot_to_slash(tmp.stack_trace[idx].class_name);
        if (const McjClassInfo* ci = mcj_find_class_info(internal.c_str())) {
            return mcj_get_class_obj(ci);
        }
    }
    return mcj_get_class_obj(&MCJ_CLS_java_lang_Object);
}

int32_t rt_Reflection_getClassAccessFlags(McjObj* cls_obj) {
    mcj_check_null(cls_obj);
    const McjClassInfo* ci = static_cast<McjClass*>(cls_obj)->target;
    return ci ? static_cast<int32_t>(ci->flags & 0xFFFFu) : 0;
}

int32_t rt_Reflection_areNestMates(McjObj* a_obj, McjObj* b_obj) {
    mcj_check_null(a_obj);
    mcj_check_null(b_obj);
    const McjClassInfo* a = static_cast<McjClass*>(a_obj)->target;
    const McjClassInfo* b = static_cast<McjClass*>(b_obj)->target;
    if (a == b) return 1;
    std::string_view ha = nest_host_name(a);
    std::string_view hb = nest_host_name(b);
    return (!ha.empty() && ha == hb) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// 3. java.lang.invoke.MethodHandles & VarHandle
// ---------------------------------------------------------------------------
McjObj* rt_MethodHandles_privateLookupIn(McjObj* target, McjObj* lookup) {
    mcj_check_null(target);
    mcj_check_null(lookup);
    return rt_MethodHandles_lookup();
}

McjObj* rt_MethodHandles_arrayElementVarHandle(McjObj* arr_cls_obj) {
    mcj_check_null(arr_cls_obj);
    const McjClassInfo* ci = static_cast<McjClass*>(arr_cls_obj)->target;
    if (!ci || ci->array_dims == 0) mcj_throw_iae("Not an array class");
    auto* vh = mcj_alloc<McjVarHandleObj>();
    vh->kind = McjVarHandleObj::Kind::ARRAY_ELEM;
    const McjClassInfo* comp = (ci->array_dims == 1) ? ci->component_type : &MCJ_CLS_java_lang_Object;
    vh->prim_kind = comp ? comp->prim_kind : MCJ_PRIM_REF;
    vh->scale = prim_scale(vh->prim_kind);
    vh->owner = ci;
    vh->value_type = ci->component_type ? ci->component_type : &MCJ_CLS_java_lang_Object;
    return vh;
}

McjObj* rt_MethodHandles_byteArrayViewVarHandle(McjObj* view_cls_obj, McjObj* byte_order) {
    mcj_check_null(view_cls_obj);
    mcj_check_null(byte_order);
    const McjClassInfo* ci = static_cast<McjClass*>(view_cls_obj)->target;
    if (!ci || ci->array_dims != 1 || !ci->component_type) {
        mcj_throw_iae("Unsupported view array class");
    }
    uint8_t pk = ci->component_type->prim_kind;
    if (pk != MCJ_PRIM_SHORT && pk != MCJ_PRIM_CHAR && pk != MCJ_PRIM_INT &&
        pk != MCJ_PRIM_LONG && pk != MCJ_PRIM_FLOAT && pk != MCJ_PRIM_DOUBLE) {
        mcj_throw_iae("Unsupported byteArrayViewVarHandle component type");
    }
    bool be = (byte_order == mcj_byte_order_big());
    auto* vh = mcj_alloc<McjVarHandleObj>();
    vh->kind = McjVarHandleObj::Kind::BYTE_ARRAY_VIEW;
    vh->prim_kind = pk;
    vh->scale = prim_scale(pk);
    vh->big_endian = be;
    vh->value_type = ci->component_type;
    return vh;
}

static McjObj* make_field_vh(McjObj* recv_obj, McjObj* name_obj, McjObj* type_obj, bool is_static) {
    mcj_check_null(recv_obj);
    mcj_check_null(type_obj);
    McjGcKeep _kr(recv_obj), _kt(type_obj);
    std::string nm = u_str(name_obj);
    const McjClassInfo* ci = static_cast<McjClass*>(recv_obj)->target;
    const McjFieldInfo* f = find_field_in_hierarchy(ci, nm, is_static, true);
    if (!f) {
        std::string cn = (ci && ci->dot_name) ? ci->dot_name : "<null>";
        throw_no_such_field(cn + "." + nm);
    }
    const McjClassInfo* vtype = static_cast<McjClass*>(type_obj)->target;
    if (!class_matches_field_desc(vtype, f->desc)) {
        std::string cn = (ci && ci->dot_name) ? ci->dot_name : "<null>";
        throw_no_such_field(cn + "." + nm);
    }
    uint8_t pk = desc_to_prim(f->desc);
    auto* vh = mcj_alloc<McjVarHandleObj>();
    vh->kind = is_static ? McjVarHandleObj::Kind::STATIC_FIELD : McjVarHandleObj::Kind::INSTANCE_FIELD;
    vh->prim_kind = pk;
    vh->is_final = (f->flags & MCJ_ACC_FINAL) != 0;
    vh->scale = prim_scale(pk);
    vh->offset = f->offset;
    vh->static_addr = f->static_addr;
    vh->owner = ci;
    vh->value_type = vtype;
    return vh;
}

McjObj* rt_Lookup_findVarHandle(McjObj* self, McjObj* recv, McjObj* name, McjObj* type) {
    mcj_check_null(self);
    return make_field_vh(recv, name, type, false);
}
McjObj* rt_Lookup_findStaticVarHandle(McjObj* self, McjObj* decl, McjObj* name, McjObj* type) {
    mcj_check_null(self);
    return make_field_vh(decl, name, type, true);
}
struct MhCtorInfo {
    const McjClassInfo* ci = nullptr;
    const McjMethodInfo* m = nullptr;
    std::vector<char> pchars;
};
static std::mutex& mh_ctor_mu() {
    static std::mutex mu;
    return mu;
}
static std::unordered_map<const McjObj*, MhCtorInfo>& mh_ctor_map() {
    static std::unordered_map<const McjObj*, MhCtorInfo> m;
    return m;
}
static McjObj* mh_ctor_refs() {
    static std::once_flag once;
    static McjObj* list = nullptr;
    std::call_once(once, []() {
        list = mcj_new_ArrayList();
        mcj_gc_pin_object(list);
    });
    return list;
}
static std::vector<char> parse_mh_params(const char* desc) {
    std::vector<char> out;
    if (!desc || *desc != '(') return out;
    const char* p = desc + 1;
    while (*p && *p != ')') {
        if (*p == 'L') {
            out.push_back('L');
            while (*p && *p != ';') ++p;
            if (*p == ';') ++p;
        } else if (*p == '[') {
            out.push_back('L');
            while (*p == '[') ++p;
            if (*p == 'L') { while (*p && *p != ';') ++p; if (*p == ';') ++p; }
            else if (*p) ++p;
        } else {
            out.push_back(*p++);
        }
    }
    return out;
}
static void mh_ctor_register(McjObj* mh, const McjClassInfo* ci, const McjMethodInfo* m) {
    McjGcKeep _km(mh);
    auto* list = static_cast<McjListBase*>(mh_ctor_refs());
    McjObj* wr = mcj_new_WeakReference();
    McjGcKeep _kw(wr);
    rt_Reference_init_O(wr, mh);
    MhCtorInfo info{ci, m, parse_mh_params(m->desc)};
    std::lock_guard<std::mutex> lk(mh_ctor_mu());
    auto& mp = mh_ctor_map();
    for (size_t i = 0; i < list->items.size(); ) {
        McjObj* cur_wr = list->items[i];
        if (!rt_Reference_get(cur_wr)) {
            mp.erase(cur_wr);
            list->items[i] = list->items.back();
            list->items.pop_back();
            continue;
        }
        ++i;
    }
    { McjGcDeferGuard _gd; list->items.push_back(wr); }
    mp.emplace(wr, std::move(info));
}
static bool mh_ctor_lookup(McjObj* mh, MhCtorInfo& out) {
    McjGcKeep _km(mh);
    auto* list = static_cast<McjListBase*>(mh_ctor_refs());
    std::lock_guard<std::mutex> lk(mh_ctor_mu());
    auto& mp = mh_ctor_map();
    for (size_t i = 0; i < list->items.size(); ) {
        McjObj* cur_wr = list->items[i];
        McjObj* ref = rt_Reference_get(cur_wr);
        if (!ref) {
            mp.erase(cur_wr);
            list->items[i] = list->items.back();
            list->items.pop_back();
            continue;
        }
        if (ref == mh) {
            auto it = mp.find(cur_wr);
            if (it != mp.end()) { out = it->second; return true; }
        }
        ++i;
    }
    return false;
}
McjObj* rt_Lookup_findConstructor(McjObj* self, McjObj* refc, McjObj* mt) {
    mcj_check_null(self);
    mcj_check_null(refc);
    mcj_check_null(mt);
    McjGcKeep _kr(refc), _km(mt);
    std::string desc = u_str(rt_MethodType_toMethodDescriptorString(mt));
    const McjClassInfo* ci = static_cast<McjClass*>(refc)->target;
    std::string cn = (ci && ci->dot_name) ? ci->dot_name : "<null>";
    if (!ci || (ci->flags & (MCJ_ACC_ABSTRACT | MCJ_ACC_INTERFACE)) ||
        ci->array_dims > 0 || ci->prim_kind != MCJ_PRIM_REF) {
        throw_no_such_method(cn + ".<init>" + desc);
    }
    const McjMethodInfo* m = nullptr;
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        const McjMethodInfo& cand = ci->methods[i];
        if (cand.invoke && cand.name && cand.desc &&
            std::strcmp(cand.name, "<init>") == 0 &&
            std::strcmp(cand.desc, desc.c_str()) == 0) {
            m = &cand;
            break;
        }
    }
    if (!m) throw_no_such_method(cn + ".<init>" + desc);
    McjObj* mh = mcj_make_method_handle(8, ci->name, "<init>", desc.c_str(), m->invoke);
    mh_ctor_register(mh, ci, m);
    return mh;
}
McjObj* rt_Lookup_findVirtual(McjObj* self, McjObj* refc, McjObj* name, McjObj* mt) {
    mcj_check_null(self);
    mcj_check_null(refc);
    mcj_check_null(mt);
    McjGcKeep _kr(refc), _km(mt);
    std::string nm = u_str(name);
    std::string desc = u_str(rt_MethodType_toMethodDescriptorString(mt));
    const McjClassInfo* ci = static_cast<McjClass*>(refc)->target;
    const McjMethodInfo* m = find_method_in_hierarchy(ci, nm.c_str(), desc.c_str());
    if (!m) {
        std::string cn = (ci && ci->dot_name) ? ci->dot_name : "<null>";
        throw_no_such_method(cn + "." + nm + desc);
    }
    return mcj_make_method_handle(5, ci->name, nm.c_str(), desc.c_str(), m->invoke);
}

void rt_VarHandle_fullFence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
void rt_VarHandle_acquireFence() { __atomic_thread_fence(__ATOMIC_ACQUIRE); }
void rt_VarHandle_releaseFence() { __atomic_thread_fence(__ATOMIC_RELEASE); }

#define DEF_VH_GET_SET(suffix, mo_load, mo_store)                                                              \
    int32_t rt_VH_get_##suffix##_I0(McjObj* s) { auto* v = as_vh(s); McjGcKeep _ks(s); vh_check_slot(v, VhSlot::INT); return vh_load_i32(v, vh_static_ptr(v), mo_load); } \
    int64_t rt_VH_get_##suffix##_J0(McjObj* s) { auto* v = as_vh(s); McjGcKeep _ks(s); vh_check_load_as_i64(v); return vh_load_as_i64(v, vh_static_ptr(v), mo_load); } \
    McjObj* rt_VH_get_##suffix##_L0(McjObj* s) { auto* v = as_vh(s); McjGcKeep _ks(s); vh_check_slot(v, VhSlot::REF); return reinterpret_cast<McjObj*>(__atomic_load_n(reinterpret_cast<uintptr_t*>(vh_static_ptr(v)), mo_load)); } \
    int32_t rt_VH_get_##suffix##_LI(McjObj* s, McjObj* o) { auto* v = as_vh(s); vh_check_slot(v, VhSlot::INT); return vh_load_i32(v, vh_instance_ptr(v, o), mo_load); } \
    int64_t rt_VH_get_##suffix##_LJ(McjObj* s, McjObj* o) { auto* v = as_vh(s); vh_check_load_as_i64(v); return vh_load_as_i64(v, vh_instance_ptr(v, o), mo_load); } \
    McjObj* rt_VH_get_##suffix##_LL(McjObj* s, McjObj* o) { auto* v = as_vh(s); vh_check_slot(v, VhSlot::REF); return reinterpret_cast<McjObj*>(__atomic_load_n(reinterpret_cast<uintptr_t*>(vh_instance_ptr(v, o)), mo_load)); } \
    int32_t rt_VH_get_##suffix##_LII(McjObj* s, McjObj* a, int32_t i) { auto* v = as_vh(s); vh_check_slot(v, VhSlot::INT); return vh_load_i32(v, vh_array_ptr(v, a, i), mo_load); } \
    int64_t rt_VH_get_##suffix##_LIJ(McjObj* s, McjObj* a, int32_t i) { auto* v = as_vh(s); vh_check_load_as_i64(v); return vh_load_as_i64(v, vh_array_ptr(v, a, i), mo_load); } \
    McjObj* rt_VH_get_##suffix##_LIL(McjObj* s, McjObj* a, int32_t i) { auto* v = as_vh(s); vh_check_slot(v, VhSlot::REF); return reinterpret_cast<McjObj*>(__atomic_load_n(reinterpret_cast<uintptr_t*>(vh_array_ptr(v, a, i)), mo_load)); } \
    void rt_VH_set_##suffix##_I0(McjObj* s, int32_t x) { auto* v = as_vh(s); McjGcKeep _ks(s); vh_check_store_i32(v); vh_check_writable(v); vh_store_from_i32(v, vh_static_ptr(v), x, mo_store); } \
    void rt_VH_set_##suffix##_J0(McjObj* s, int64_t x) { auto* v = as_vh(s); McjGcKeep _ks(s); vh_check_store_i64(v); vh_check_writable(v); vh_store_from_i64(v, vh_static_ptr(v), x, mo_store); } \
    void rt_VH_set_##suffix##_L0(McjObj* s, McjObj* x) { auto* v = as_vh(s); McjGcKeep _ks(s), _kx(x); vh_check_slot(v, VhSlot::REF); vh_check_writable(v); vh_check_field_store(v, x); __atomic_store_n(reinterpret_cast<uintptr_t*>(vh_static_ptr(v)), reinterpret_cast<uintptr_t>(x), mo_store); } \
    void rt_VH_set_##suffix##_LI(McjObj* s, McjObj* o, int32_t x) { auto* v = as_vh(s); vh_check_store_i32(v); vh_check_writable(v); vh_store_from_i32(v, vh_instance_ptr(v, o), x, mo_store); } \
    void rt_VH_set_##suffix##_LJ(McjObj* s, McjObj* o, int64_t x) { auto* v = as_vh(s); vh_check_store_i64(v); vh_check_writable(v); vh_store_from_i64(v, vh_instance_ptr(v, o), x, mo_store); } \
    void rt_VH_set_##suffix##_LL(McjObj* s, McjObj* o, McjObj* x) { auto* v = as_vh(s); vh_check_slot(v, VhSlot::REF); vh_check_writable(v); uint8_t* p = vh_instance_ptr(v, o); vh_check_field_store(v, x); __atomic_store_n(reinterpret_cast<uintptr_t*>(p), reinterpret_cast<uintptr_t>(x), mo_store); } \
    void rt_VH_set_##suffix##_LII(McjObj* s, McjObj* a, int32_t i, int32_t x) { auto* v = as_vh(s); vh_check_store_i32(v); vh_store_from_i32(v, vh_array_ptr(v, a, i), x, mo_store); } \
    void rt_VH_set_##suffix##_LIJ(McjObj* s, McjObj* a, int32_t i, int64_t x) { auto* v = as_vh(s); vh_check_store_i64(v); vh_store_from_i64(v, vh_array_ptr(v, a, i), x, mo_store); } \
    void rt_VH_set_##suffix##_LIL(McjObj* s, McjObj* a, int32_t i, McjObj* x) { auto* v = as_vh(s); vh_check_slot(v, VhSlot::REF); uint8_t* p = vh_array_ptr(v, a, i); vh_check_array_store(v, a, x); __atomic_store_n(reinterpret_cast<uintptr_t*>(p), reinterpret_cast<uintptr_t>(x), mo_store); }

DEF_VH_GET_SET(plain, __ATOMIC_RELAXED, __ATOMIC_RELAXED)
DEF_VH_GET_SET(acqrel, __ATOMIC_ACQUIRE, __ATOMIC_RELEASE)
DEF_VH_GET_SET(vol, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
#undef DEF_VH_GET_SET

int32_t rt_VH_cas_II(McjObj* s, int32_t e, int32_t x) {
    auto* v = as_vh(s); McjGcKeep _ks(s);
    if (v->prim_kind == MCJ_PRIM_LONG) {
        vh_check_writable(v);
        int64_t el = static_cast<int64_t>(e);
        return __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(vh_static_ptr(v)), &el,
                                           static_cast<int64_t>(x),
                                           false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
    }
    vh_check_int_or_bool(v); vh_check_writable(v);
    if (v->prim_kind == MCJ_PRIM_BOOL) { e = e != 0 ? 1 : 0; x = x != 0 ? 1 : 0; }
    return __atomic_compare_exchange_n(reinterpret_cast<int32_t*>(vh_static_ptr(v)), &e, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_JJ(McjObj* s, int64_t e, int64_t x) {
    auto* v = as_vh(s); McjGcKeep _ks(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(vh_static_ptr(v)), &e, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_LL(McjObj* s, McjObj* e, McjObj* x) {
    auto* v = as_vh(s); McjGcKeep _ks(s), _ke(e), _kx(x);
    vh_check_slot(v, VhSlot::REF); vh_check_writable(v);
    vh_check_field_store(v, e);
    vh_check_field_store(v, x);
    uintptr_t eu = reinterpret_cast<uintptr_t>(e);
    return __atomic_compare_exchange_n(reinterpret_cast<uintptr_t*>(vh_static_ptr(v)), &eu,
                                       reinterpret_cast<uintptr_t>(x),
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_LII(McjObj* s, McjObj* o, int32_t e, int32_t x) {
    auto* v = as_vh(s);
    if (v->prim_kind == MCJ_PRIM_LONG) {
        vh_check_writable(v);
        int64_t el = static_cast<int64_t>(e);
        return __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), &el,
                                           static_cast<int64_t>(x),
                                           false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
    }
    vh_check_int_or_bool(v); vh_check_writable(v);
    if (v->prim_kind == MCJ_PRIM_BOOL) { e = e != 0 ? 1 : 0; x = x != 0 ? 1 : 0; }
    return __atomic_compare_exchange_n(reinterpret_cast<int32_t*>(vh_instance_ptr(v, o)), &e, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_LJJ(McjObj* s, McjObj* o, int64_t e, int64_t x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), &e, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_LLL(McjObj* s, McjObj* o, McjObj* e, McjObj* x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::REF); vh_check_writable(v);
    uint8_t* p = vh_instance_ptr(v, o);
    vh_check_field_store(v, e);
    vh_check_field_store(v, x);
    uintptr_t eu = reinterpret_cast<uintptr_t>(e);
    return __atomic_compare_exchange_n(reinterpret_cast<uintptr_t*>(p), &eu,
                                       reinterpret_cast<uintptr_t>(x),
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_LIII(McjObj* s, McjObj* a, int32_t i, int32_t e, int32_t x) {
    auto* v = as_vh(s);
    if (v->kind == McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        mcj_throw_uoe("compareAndSet");
    }
    if (v->prim_kind == MCJ_PRIM_LONG) {
        uint8_t* p = vh_array_ptr(v, a, i);
        int64_t el = static_cast<int64_t>(e);
        return __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(p), &el,
                                           static_cast<int64_t>(x),
                                           false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
    }
    vh_check_prim(v, MCJ_PRIM_INT, "VarHandle atomic array CAS requires int handle");
    uint8_t* p = vh_array_ptr(v, a, i);
    return __atomic_compare_exchange_n(reinterpret_cast<int32_t*>(p), &e, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_LIJJ(McjObj* s, McjObj* a, int32_t i, int64_t e, int64_t x) {
    auto* v = as_vh(s);
    if (v->kind == McjVarHandleObj::Kind::BYTE_ARRAY_VIEW) {
        mcj_throw_uoe("compareAndSet");
    }
    vh_check_prim(v, MCJ_PRIM_LONG, "VarHandle atomic array CAS requires long handle");
    uint8_t* p = vh_array_ptr(v, a, i);
    return __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(p), &e, x,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cas_LILL(McjObj* s, McjObj* a, int32_t i, McjObj* e, McjObj* x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::REF);
    uint8_t* p = vh_array_ptr(v, a, i);
    vh_check_field_store(v, e);
    vh_check_array_store(v, a, x);
    uintptr_t eu = reinterpret_cast<uintptr_t>(e);
    return __atomic_compare_exchange_n(reinterpret_cast<uintptr_t*>(p), &eu,
                                       reinterpret_cast<uintptr_t>(x),
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_VH_cae_LII(McjObj* s, McjObj* o, int32_t e, int32_t x) {
    auto* v = as_vh(s);
    vh_check_prim(v, MCJ_PRIM_INT, "VarHandle compareAndExchange requires int field");
    vh_check_writable(v);
    __atomic_compare_exchange_n(reinterpret_cast<int32_t*>(vh_instance_ptr(v, o)), &e, x,
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return e;
}
int64_t rt_VH_cae_LJJ(McjObj* s, McjObj* o, int64_t e, int64_t x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    __atomic_compare_exchange_n(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), &e, x,
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return e;
}
McjObj* rt_VH_cae_LLL(McjObj* s, McjObj* o, McjObj* e, McjObj* x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::REF); vh_check_writable(v);
    uint8_t* p = vh_instance_ptr(v, o);
    vh_check_field_store(v, e);
    vh_check_field_store(v, x);
    uintptr_t eu = reinterpret_cast<uintptr_t>(e);
    __atomic_compare_exchange_n(reinterpret_cast<uintptr_t*>(p), &eu,
                                reinterpret_cast<uintptr_t>(x),
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return reinterpret_cast<McjObj*>(eu);
}
int32_t rt_VH_gas_I(McjObj* s, int32_t x) {
    auto* v = as_vh(s); McjGcKeep _ks(s);
    vh_check_int_or_bool(v); vh_check_writable(v);
    if (v->prim_kind == MCJ_PRIM_BOOL) x = x != 0 ? 1 : 0;
    return __atomic_exchange_n(reinterpret_cast<int32_t*>(vh_static_ptr(v)), x, __ATOMIC_SEQ_CST);
}
int64_t rt_VH_gas_J(McjObj* s, int64_t x) {
    auto* v = as_vh(s); McjGcKeep _ks(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_exchange_n(reinterpret_cast<int64_t*>(vh_static_ptr(v)), x, __ATOMIC_SEQ_CST);
}
McjObj* rt_VH_gas_L(McjObj* s, McjObj* x) {
    auto* v = as_vh(s); McjGcKeep _ks(s), _kx(x);
    vh_check_slot(v, VhSlot::REF); vh_check_writable(v);
    vh_check_field_store(v, x);
    return reinterpret_cast<McjObj*>(__atomic_exchange_n(reinterpret_cast<uintptr_t*>(vh_static_ptr(v)),
                                                         reinterpret_cast<uintptr_t>(x), __ATOMIC_SEQ_CST));
}
int32_t rt_VH_gas_LI(McjObj* s, McjObj* o, int32_t x) {
    auto* v = as_vh(s);
    vh_check_int_or_bool(v); vh_check_writable(v);
    if (v->prim_kind == MCJ_PRIM_BOOL) x = x != 0 ? 1 : 0;
    return __atomic_exchange_n(reinterpret_cast<int32_t*>(vh_instance_ptr(v, o)), x, __ATOMIC_SEQ_CST);
}
int64_t rt_VH_gas_LJ(McjObj* s, McjObj* o, int64_t x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_exchange_n(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), x, __ATOMIC_SEQ_CST);
}
McjObj* rt_VH_gas_LL(McjObj* s, McjObj* o, McjObj* x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::REF); vh_check_writable(v);
    uint8_t* p = vh_instance_ptr(v, o);
    vh_check_field_store(v, x);
    return reinterpret_cast<McjObj*>(__atomic_exchange_n(reinterpret_cast<uintptr_t*>(p),
                                                         reinterpret_cast<uintptr_t>(x), __ATOMIC_SEQ_CST));
}
McjObj* rt_VH_gas_LIL(McjObj* s, McjObj* a, int32_t i, McjObj* x) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::REF);
    uint8_t* p = vh_array_ptr(v, a, i);
    vh_check_array_store(v, a, x);
    return reinterpret_cast<McjObj*>(__atomic_exchange_n(reinterpret_cast<uintptr_t*>(p),
                                                         reinterpret_cast<uintptr_t>(x), __ATOMIC_SEQ_CST));
}
int32_t rt_VH_gaa_LI(McjObj* s, McjObj* o, int32_t d) {
    auto* v = as_vh(s);
    vh_check_prim(v, MCJ_PRIM_INT, "VarHandle getAndAdd requires int field");
    vh_check_writable(v);
    return __atomic_fetch_add(reinterpret_cast<int32_t*>(vh_instance_ptr(v, o)), d, __ATOMIC_SEQ_CST);
}
int64_t rt_VH_gaa_LJ(McjObj* s, McjObj* o, int64_t d) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_fetch_add(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), d, __ATOMIC_SEQ_CST);
}
int32_t rt_VH_gaa_I(McjObj* s, int32_t d) {
    auto* v = as_vh(s); McjGcKeep _ks(s);
    vh_check_prim(v, MCJ_PRIM_INT, "VarHandle getAndAdd requires int field");
    vh_check_writable(v);
    return __atomic_fetch_add(reinterpret_cast<int32_t*>(vh_static_ptr(v)), d, __ATOMIC_SEQ_CST);
}
int64_t rt_VH_gaa_J(McjObj* s, int64_t d) {
    auto* v = as_vh(s); McjGcKeep _ks(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_fetch_add(reinterpret_cast<int64_t*>(vh_static_ptr(v)), d, __ATOMIC_SEQ_CST);
}
int32_t rt_VH_gabor_LI(McjObj* s, McjObj* o, int32_t m) {
    auto* v = as_vh(s);
    vh_check_prim(v, MCJ_PRIM_INT, "VarHandle bitwise op requires int field");
    vh_check_writable(v);
    return __atomic_fetch_or(reinterpret_cast<int32_t*>(vh_instance_ptr(v, o)), m, __ATOMIC_SEQ_CST);
}
int64_t rt_VH_gabor_LJ(McjObj* s, McjObj* o, int64_t m) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_fetch_or(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), m, __ATOMIC_SEQ_CST);
}
int32_t rt_VH_gaband_LI(McjObj* s, McjObj* o, int32_t m) {
    auto* v = as_vh(s);
    vh_check_prim(v, MCJ_PRIM_INT, "VarHandle bitwise op requires int field");
    vh_check_writable(v);
    return __atomic_fetch_and(reinterpret_cast<int32_t*>(vh_instance_ptr(v, o)), m, __ATOMIC_SEQ_CST);
}
int64_t rt_VH_gaband_LJ(McjObj* s, McjObj* o, int64_t m) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_fetch_and(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), m, __ATOMIC_SEQ_CST);
}
int32_t rt_VH_gabxor_LI(McjObj* s, McjObj* o, int32_t m) {
    auto* v = as_vh(s);
    vh_check_prim(v, MCJ_PRIM_INT, "VarHandle bitwise op requires int field");
    vh_check_writable(v);
    return __atomic_fetch_xor(reinterpret_cast<int32_t*>(vh_instance_ptr(v, o)), m, __ATOMIC_SEQ_CST);
}
int64_t rt_VH_gabxor_LJ(McjObj* s, McjObj* o, int64_t m) {
    auto* v = as_vh(s);
    vh_check_slot(v, VhSlot::LONG); vh_check_writable(v);
    return __atomic_fetch_xor(reinterpret_cast<int64_t*>(vh_instance_ptr(v, o)), m, __ATOMIC_SEQ_CST);
}

// ---------------------------------------------------------------------------
// 4. java.util.concurrent.locks.LockSupport
// ---------------------------------------------------------------------------
void rt_LockSupport_park_0() { do_park(false, 0, nullptr); }
void rt_LockSupport_park_O(McjObj* blocker) { do_park(false, 0, blocker); }
void rt_LockSupport_parkNanos_J(int64_t nanos) { if (nanos > 0) do_park(false, nanos, nullptr); }
void rt_LockSupport_parkNanos_OJ(McjObj* blocker, int64_t nanos) { if (nanos > 0) do_park(false, nanos, blocker); }
void rt_LockSupport_parkUntil_J(int64_t deadline) { do_park(true, deadline, nullptr); }
void rt_LockSupport_parkUntil_OJ(McjObj* blocker, int64_t deadline) { do_park(true, deadline, blocker); }
void rt_LockSupport_unpark(McjObj* thread_obj) { do_unpark(thread_obj); }
McjObj* rt_LockSupport_getBlocker(McjObj* thread_obj) {
    mcj_check_null(thread_obj);
    return get_thread_blocker(rt_Thread_getId(thread_obj));
}
void rt_LockSupport_setCurrentBlocker(McjObj* blocker) {
    McjObj* cur = rt_Thread_currentThread();
    set_thread_blocker(rt_Thread_getId(cur), blocker);
}
int64_t rt_LockSupport_getThreadId(McjObj* thread_obj) {
    mcj_check_null(thread_obj);
    return rt_Thread_getId(thread_obj);
}

// ---------------------------------------------------------------------------
// 5. java.util.concurrent.ThreadLocalRandom
// ---------------------------------------------------------------------------
void rt_TLR_localInit() { tlr_ensure_init(); }
McjObj* rt_TLR_current() {
    tlr_ensure_init();
    return tlr_singleton();
}
void rt_TLR_setSeed(McjObj* /*s*/, int64_t /*seed*/) { mcj_throw_uoe(); }
int64_t rt_TLR_nextSeed(McjObj* /*s*/) { return static_cast<int64_t>(tlr_next_seed()); }
int32_t rt_TLR_next(McjObj* /*s*/, int32_t bits) {
    return static_cast<int32_t>(static_cast<uint32_t>(mix32(tlr_next_seed())) >> (32 - bits));
}
int32_t rt_TLR_getProbe() { return tl_tlr.inited ? tl_tlr.probe : 0; }
int32_t rt_TLR_advanceProbe(int32_t probe) {
    uint32_t p = static_cast<uint32_t>(probe);
    p ^= p << 13;
    p ^= p >> 17;
    p ^= p << 5;
    tl_tlr.probe = static_cast<int32_t>(p);
    tl_tlr.inited = true;
    return tl_tlr.probe;
}
int32_t rt_TLR_nextSecondarySeed() {
    uint32_t r = static_cast<uint32_t>(tl_tlr.secondary);
    if (r != 0) {
        r ^= r << 13;
        r ^= r >> 17;
        r ^= r << 5;
    } else {
        r = static_cast<uint32_t>(mix32(g_tlr_seeder.fetch_add(0xbb67ae8584caa73bULL, std::memory_order_relaxed)));
        if (r == 0) r = 1;
    }
    tl_tlr.secondary = static_cast<int32_t>(r);
    return tl_tlr.secondary;
}
int32_t rt_TLR_nextInt_0(McjObj* /*s*/) { return mix32(tlr_next_seed()); }
int32_t rt_TLR_nextInt_I(McjObj* /*s*/, int32_t bound) {
    if (bound <= 0) mcj_throw_iae("bound must be positive");
    uint32_t b = static_cast<uint32_t>(bound);
    uint32_t m = b - 1;
    uint32_t r = static_cast<uint32_t>(mix32(tlr_next_seed()));
    if ((b & m) == 0) return static_cast<int32_t>(r & m);
    for (uint32_t u = r >> 1; static_cast<int32_t>(u + m - (r = u % b)) < 0; u = static_cast<uint32_t>(mix32(tlr_next_seed())) >> 1) {}
    return static_cast<int32_t>(r);
}
int32_t rt_TLR_nextInt_II(McjObj* s, int32_t origin, int32_t bound) {
    if (origin >= bound) mcj_throw_iae("bound must be greater than origin");
    uint32_t n = static_cast<uint32_t>(bound) - static_cast<uint32_t>(origin);
    if (n <= 0x7fffffffU) return origin + rt_TLR_nextInt_I(s, static_cast<int32_t>(n));
    int32_t r;
    do { r = mix32(tlr_next_seed()); } while (r < origin || r >= bound);
    return r;
}
int64_t rt_TLR_nextLong_0(McjObj* /*s*/) { return static_cast<int64_t>(mix64(tlr_next_seed())); }
int64_t rt_TLR_nextLong_J(McjObj* /*s*/, int64_t bound) {
    if (bound <= 0) mcj_throw_iae("bound must be positive");
    uint64_t b = static_cast<uint64_t>(bound);
    uint64_t m = b - 1;
    uint64_t r = mix64(tlr_next_seed());
    if ((b & m) == 0) return static_cast<int64_t>(r & m);
    for (uint64_t u = r >> 1; static_cast<int64_t>(u + m - (r = u % b)) < 0; u = mix64(tlr_next_seed()) >> 1) {}
    return static_cast<int64_t>(r);
}
int64_t rt_TLR_nextLong_JJ(McjObj* s, int64_t origin, int64_t bound) {
    if (origin >= bound) mcj_throw_iae("bound must be greater than origin");
    uint64_t n = static_cast<uint64_t>(bound) - static_cast<uint64_t>(origin);
    if (n <= 0x7fffffffffffffffULL) return origin + rt_TLR_nextLong_J(s, static_cast<int64_t>(n));
    int64_t r;
    do { r = static_cast<int64_t>(mix64(tlr_next_seed())); } while (r < origin || r >= bound);
    return r;
}
double rt_TLR_nextDouble_0(McjObj* /*s*/) {
    return static_cast<double>(mix64(tlr_next_seed()) >> 11) * (1.0 / static_cast<double>(1ULL << 53));
}
double rt_TLR_nextDouble_D(McjObj* s, double bound) {
    if (!(bound > 0.0)) mcj_throw_iae("bound must be positive");
    double r = rt_TLR_nextDouble_0(s) * bound;
    return (r < bound) ? r : std::nextafter(bound, -INFINITY);
}
double rt_TLR_nextDouble_DD(McjObj* s, double origin, double bound) {
    if (!(origin < bound)) mcj_throw_iae("bound must be greater than origin");
    double r = origin + rt_TLR_nextDouble_0(s) * (bound - origin);
    return (r < bound) ? r : std::nextafter(bound, -INFINITY);
}
int32_t rt_TLR_nextBoolean(McjObj* /*s*/) { return mix32(tlr_next_seed()) < 0 ? 1 : 0; }
float rt_TLR_nextFloat(McjObj* /*s*/) {
    return static_cast<float>(static_cast<uint32_t>(mix32(tlr_next_seed())) >> 8) * (1.0f / static_cast<float>(1U << 24));
}
double rt_TLR_nextGaussian(McjObj* s) {
    if (tl_tlr.have_gauss) {
        tl_tlr.have_gauss = false;
        return tl_tlr.next_gauss;
    }
    double v1, v2, sq;
    do {
        v1 = 2.0 * rt_TLR_nextDouble_0(s) - 1.0;
        v2 = 2.0 * rt_TLR_nextDouble_0(s) - 1.0;
        sq = v1 * v1 + v2 * v2;
    } while (sq >= 1.0 || sq == 0.0);
    double mult = std::sqrt(-2.0 * std::log(sq) / sq);
    tl_tlr.next_gauss = v2 * mult;
    tl_tlr.have_gauss = true;
    return v1 * mult;
}
void rt_TLR_eraseThreadLocals(McjObj* /*t*/) {}
void rt_TLR_setInheritedACC(McjObj* /*t*/, McjObj* /*acc*/) {}

// ---------------------------------------------------------------------------
// 6. java.lang.StackWalker
// ---------------------------------------------------------------------------
McjObj* mcj_stack_walker_option(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* vals[4] = {};
    std::call_once(once, []() {
        static const char* kNames[4] = {
            "RETAIN_CLASS_REFERENCE", "DROP_METHOD_INFO", "SHOW_REFLECT_FRAMES", "SHOW_HIDDEN_FRAMES"
        };
        for (int i = 0; i < 4; ++i) {
            auto* e = new McjEnumBase(&MCJ_CLS_java_lang_StackWalker_Option);
            e->enum_name = mcj_str_literal(kNames[i], std::strlen(kNames[i]));
            e->enum_ordinal = i;
            mcj_gc_pin_object(e);
            vals[i] = e;
        }
    });
    return vals[(ord >= 0 && ord < 4) ? ord : 0];
}
McjObj* mcj_stack_walker_ext_option() {
    static std::once_flag once;
    static McjEnumBase* val = nullptr;
    std::call_once(once, []() {
        val = new McjEnumBase(&MCJ_CLS_java_lang_StackWalker_ExtendedOption);
        val->enum_name = mcj_str_literal("LOCALS_AND_OPERANDS", 19);
        val->enum_ordinal = 0;
        mcj_gc_pin_object(val);
    });
    return val;
}
McjObj* rt_StackWalker_getInstance_0() { return stack_walker_singleton(); }
McjObj* rt_StackWalker_getInstance_1(McjObj* opt) { mcj_check_null(opt); return stack_walker_singleton(); }
McjObj* rt_StackWalker_getInstance_2(McjObj* opts, int32_t est) {
    mcj_check_null(opts);
    if (est <= 0) mcj_throw_iae("estimateDepth <= 0");
    return stack_walker_singleton();
}
McjObj* rt_StackWalker_newInstance_2(McjObj* opts, McjObj* /*ext*/) {
    mcj_check_null(opts);
    return stack_walker_singleton();
}
McjObj* rt_StackWalker_walk(McjObj* self, McjObj* fn) {
    mcj_check_null(self);
    mcj_check_null(fn);
    McjGcKeep _kf(fn);
    McjThrowable tmp(&MCJ_CLS_java_lang_Throwable);
    tmp.capture_stack_trace();
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    for (const auto& e : tmp.stack_trace) {
        McjObj* sf = mcj_alloc<McjStackFrameObj>(e.class_name, e.method_name, e.file_name, e.line_number);
        rt_Collection_add(list, sf);
    }
    McjObj* stream = mcj_rt_internal::make_stream_from_list(list);
    McjGcKeep _ks(stream);
    return fn->j_apply(stream);
}
void rt_StackWalker_forEach(McjObj* self, McjObj* action) {
    mcj_check_null(self);
    mcj_check_null(action);
    McjGcKeep _ka(action);
    McjThrowable tmp(&MCJ_CLS_java_lang_Throwable);
    tmp.capture_stack_trace();
    for (const auto& e : tmp.stack_trace) {
        McjObj* sf = mcj_alloc<McjStackFrameObj>(e.class_name, e.method_name, e.file_name, e.line_number);
        McjGcKeep _ks(sf);
        action->j_accept(sf);
    }
}
McjObj* rt_StackWalker_getCallerClass(McjObj* self) {
    mcj_check_null(self);
    return rt_Reflection_getCallerClass();
}
McjObj* rt_StackFrame_getClassName(McjObj* self) {
    std::string s = as_stack_frame(self)->class_name;
    return mcj_str_from_utf8(s);
}
McjObj* rt_StackFrame_getMethodName(McjObj* self) {
    std::string s = as_stack_frame(self)->method_name;
    return mcj_str_from_utf8(s);
}
McjObj* rt_StackFrame_getDeclaringClass(McjObj* self) {
    std::string internal = u_dot_to_slash(as_stack_frame(self)->class_name);
    if (const McjClassInfo* ci = mcj_find_class_info(internal.c_str())) {
        return mcj_get_class_obj(ci);
    }
    return mcj_get_class_obj(&MCJ_CLS_java_lang_Object);
}
int32_t rt_StackFrame_getByteCodeIndex(McjObj* self) { mcj_check_null(self); return 0; }
McjObj* rt_StackFrame_getFileName(McjObj* self) {
    std::string s = as_stack_frame(self)->file_name;
    return s.empty() ? nullptr : mcj_str_from_utf8(s);
}
int32_t rt_StackFrame_getLineNumber(McjObj* self) { return as_stack_frame(self)->line_number; }
int32_t rt_StackFrame_isNativeMethod(McjObj* self) { return as_stack_frame(self)->line_number == -2 ? 1 : 0; }
McjObj* rt_StackFrame_toStackTraceElement(McjObj* self) {
    McjStackFrameObj* sf = as_stack_frame(self);
    std::string cn = sf->class_name;
    std::string mn = sf->method_name;
    std::string fn = sf->file_name;
    int32_t ln = sf->line_number;
    McjString* cns = mcj_str_from_utf8(cn);
    McjGcKeep _kc(cns);
    McjString* mns = mcj_str_from_utf8(mn);
    McjGcKeep _km(mns);
    McjString* fns = fn.empty() ? nullptr : mcj_str_from_utf8(fn);
    McjGcKeep _kf(fns);
    McjObj* ste = mcj_new_StackTraceElement();
    McjGcKeep _ks(ste);
    rt_StackTraceElement_init(ste, cns, mns, fns, ln);
    return ste;
}

// ---------------------------------------------------------------------------
// 7. java.security.Permission & java.io.FilePermission
// ---------------------------------------------------------------------------
McjObj* mcj_new_FilePermission() {
    return mcj_alloc<McjPermissionObj>(&MCJ_CLS_java_io_FilePermission, "", "");
}
static std::mutex& perm_sub_mu() {
    static std::mutex mu;
    return mu;
}
static McjObj* perm_sub_refs() {
    static std::once_flag once;
    static McjObj* list = nullptr;
    std::call_once(once, []() {
        list = mcj_new_ArrayList();
        mcj_gc_pin_object(list);
    });
    return list;
}
static std::unordered_map<McjObj*, std::string>& perm_sub_names() {
    static std::unordered_map<McjObj*, std::string> m;
    return m;
}
static void perm_sub_set_name(McjObj* self, const std::string& val) {
    McjGcKeep _ks(self);
    auto* list = static_cast<McjListBase*>(perm_sub_refs());
    McjObj* wr = mcj_new_WeakReference();
    McjGcKeep _kw(wr);
    rt_Reference_init_O(wr, self);
    std::lock_guard<std::mutex> lk(perm_sub_mu());
    auto& names = perm_sub_names();
    for (size_t i = 0; i < list->items.size(); ) {
        McjObj* cur_wr = list->items[i];
        McjObj* ref = rt_Reference_get(cur_wr);
        if (!ref) {
            names.erase(cur_wr);
            list->items[i] = list->items.back();
            list->items.pop_back();
            continue;
        }
        if (ref == self) {
            names[cur_wr] = val;
            return;
        }
        ++i;
    }
    { McjGcDeferGuard _gd; list->items.push_back(wr); }
    names.emplace(wr, val);
}
static std::string perm_sub_get_name(McjObj* self) {
    McjGcKeep _ks(self);
    auto* list = static_cast<McjListBase*>(perm_sub_refs());
    std::lock_guard<std::mutex> lk(perm_sub_mu());
    auto& names = perm_sub_names();
    for (size_t i = 0; i < list->items.size(); ) {
        McjObj* cur_wr = list->items[i];
        McjObj* ref = rt_Reference_get(cur_wr);
        if (!ref) {
            names.erase(cur_wr);
            list->items[i] = list->items.back();
            list->items.pop_back();
            continue;
        }
        if (ref == self) {
            auto it = names.find(cur_wr);
            return it != names.end() ? it->second : std::string();
        }
        ++i;
    }
    return {};
}
void rt_Permission_init_S(McjObj* self, McjObj* name) {
    mcj_check_null(self);
    std::string val = name ? u_str(name) : std::string();
    if (!is_perm_layout(self)) {
        perm_sub_set_name(self, val);
        return;
    }
    static_cast<McjPermissionObj*>(self)->name = std::move(val);
}
McjObj* rt_Permission_getName(McjObj* self) {
    mcj_check_null(self);
    if (!is_perm_layout(self)) {
        std::string s = perm_sub_get_name(self);
        return mcj_str_from_utf8(s);
    }
    std::string s = static_cast<McjPermissionObj*>(self)->name;
    return mcj_str_from_utf8(s);
}
void rt_Permission_checkGuard(McjObj* self, McjObj* /*obj*/) { mcj_check_null(self); }
McjObj* rt_Permission_newPermissionCollection(McjObj* self) { mcj_check_null(self); return nullptr; }
void rt_FilePermission_init_SS(McjObj* self, McjObj* path, McjObj* actions) {
    mcj_check_null(self);
    if (!is_perm_layout(self)) return;
    auto* p = static_cast<McjPermissionObj*>(self);
    p->name = path ? u_str(path) : "";
    p->actions = actions ? u_str(actions) : "";
}
McjObj* rt_FilePermission_getActions(McjObj* self) {
    mcj_check_null(self);
    if (!is_perm_layout(self)) return mcj_str_from_utf8("");
    std::string s = static_cast<McjPermissionObj*>(self)->actions;
    return mcj_str_from_utf8(s);
}
int32_t rt_FilePermission_implies(McjObj* self, McjObj* other) {
    mcj_check_null(self);
    return other ? 1 : 0;
}

// ---------------------------------------------------------------------------
// 8. javax.tools.ToolProvider & remaining List/Set/Map.of arities (up to 10)
// ---------------------------------------------------------------------------
static McjObj* make_list_of_n(McjObj* const* raw, int32_t n) {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, n);
    for (int32_t i = 0; i < n; ++i) arr->elems[static_cast<size_t>(i)] = raw[i];
    return rt_List_of_arr(arr);
}
static McjObj* make_set_of_n(McjObj* const* raw, int32_t n) {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, n);
    for (int32_t i = 0; i < n; ++i) arr->elems[static_cast<size_t>(i)] = raw[i];
    return rt_Set_of_arr(arr);
}
static McjObj* make_map_of_pairs(McjObj* const* kv, int32_t pairs) {
    McjObj* m = rt_HashMap_newHashMap(pairs);
    McjGcKeep _km(m);
    for (int32_t i = 0; i < pairs; ++i) {
        McjObj* k = mcj_check_null(kv[i * 2]);
        McjObj* v = mcj_check_null(kv[i * 2 + 1]);
        if (rt_Map_containsKey(m, k)) mcj_throw_iae("duplicate key");
        rt_Map_put(m, k, v);
    }
    return rt_Collections_unmodifiableMap(m);
}
McjObj* rt_List_of_9(McjObj* a0, McjObj* a1, McjObj* a2, McjObj* a3, McjObj* a4,
                     McjObj* a5, McjObj* a6, McjObj* a7, McjObj* a8) {
    McjObj* r[9] = { a0, a1, a2, a3, a4, a5, a6, a7, a8 };
    McjGcKeep _k0(a0), _k1(a1), _k2(a2), _k3(a3), _k4(a4), _k5(a5), _k6(a6), _k7(a7), _k8(a8);
    return make_list_of_n(r, 9);
}
McjObj* rt_List_of_10(McjObj* a0, McjObj* a1, McjObj* a2, McjObj* a3, McjObj* a4,
                      McjObj* a5, McjObj* a6, McjObj* a7, McjObj* a8, McjObj* a9) {
    McjObj* r[10] = { a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 };
    McjGcKeep _k0(a0), _k1(a1), _k2(a2), _k3(a3), _k4(a4), _k5(a5), _k6(a6), _k7(a7), _k8(a8), _k9(a9);
    return make_list_of_n(r, 10);
}
McjObj* rt_Set_of_6(McjObj* a0, McjObj* a1, McjObj* a2, McjObj* a3, McjObj* a4, McjObj* a5) {
    McjObj* r[6] = { a0, a1, a2, a3, a4, a5 };
    McjGcKeep _k0(a0), _k1(a1), _k2(a2), _k3(a3), _k4(a4), _k5(a5);
    return make_set_of_n(r, 6);
}
McjObj* rt_Set_of_7(McjObj* a0, McjObj* a1, McjObj* a2, McjObj* a3, McjObj* a4, McjObj* a5, McjObj* a6) {
    McjObj* r[7] = { a0, a1, a2, a3, a4, a5, a6 };
    McjGcKeep _k0(a0), _k1(a1), _k2(a2), _k3(a3), _k4(a4), _k5(a5), _k6(a6);
    return make_set_of_n(r, 7);
}
McjObj* rt_Set_of_10(McjObj* a0, McjObj* a1, McjObj* a2, McjObj* a3, McjObj* a4,
                     McjObj* a5, McjObj* a6, McjObj* a7, McjObj* a8, McjObj* a9) {
    McjObj* r[10] = { a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 };
    McjGcKeep _k0(a0), _k1(a1), _k2(a2), _k3(a3), _k4(a4), _k5(a5), _k6(a6), _k7(a7), _k8(a8), _k9(a9);
    return make_set_of_n(r, 10);
}
McjObj* rt_Map_of_5(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3,
                    McjObj* k4, McjObj* v4, McjObj* k5, McjObj* v5) {
    McjObj* kv[10] = { k1, v1, k2, v2, k3, v3, k4, v4, k5, v5 };
    McjGcKeep _k1(k1), _v1(v1), _k2(k2), _v2(v2), _k3(k3), _v3(v3), _k4(k4), _v4(v4), _k5(k5), _v5(v5);
    return make_map_of_pairs(kv, 5);
}
McjObj* rt_Map_of_6(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3,
                    McjObj* k4, McjObj* v4, McjObj* k5, McjObj* v5, McjObj* k6, McjObj* v6) {
    McjObj* kv[12] = { k1, v1, k2, v2, k3, v3, k4, v4, k5, v5, k6, v6 };
    McjGcKeep _k1(k1), _v1(v1), _k2(k2), _v2(v2), _k3(k3), _v3(v3), _k4(k4), _v4(v4), _k5(k5), _v5(v5), _k6(k6), _v6(v6);
    return make_map_of_pairs(kv, 6);
}
McjObj* rt_Map_of_7(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3,
                    McjObj* k4, McjObj* v4, McjObj* k5, McjObj* v5, McjObj* k6, McjObj* v6,
                    McjObj* k7, McjObj* v7) {
    McjObj* kv[14] = { k1, v1, k2, v2, k3, v3, k4, v4, k5, v5, k6, v6, k7, v7 };
    McjGcKeep _k1(k1), _v1(v1), _k2(k2), _v2(v2), _k3(k3), _v3(v3), _k4(k4), _v4(v4), _k5(k5), _v5(v5), _k6(k6), _v6(v6), _k7(k7), _v7(v7);
    return make_map_of_pairs(kv, 7);
}
McjObj* rt_Map_of_8(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3,
                    McjObj* k4, McjObj* v4, McjObj* k5, McjObj* v5, McjObj* k6, McjObj* v6,
                    McjObj* k7, McjObj* v7, McjObj* k8, McjObj* v8) {
    McjObj* kv[16] = { k1, v1, k2, v2, k3, v3, k4, v4, k5, v5, k6, v6, k7, v7, k8, v8 };
    McjGcKeep _k1(k1), _v1(v1), _k2(k2), _v2(v2), _k3(k3), _v3(v3), _k4(k4), _v4(v4), _k5(k5), _v5(v5), _k6(k6), _v6(v6), _k7(k7), _v7(v7), _k8(k8), _v8(v8);
    return make_map_of_pairs(kv, 8);
}
McjObj* rt_Map_of_9(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3,
                    McjObj* k4, McjObj* v4, McjObj* k5, McjObj* v5, McjObj* k6, McjObj* v6,
                    McjObj* k7, McjObj* v7, McjObj* k8, McjObj* v8, McjObj* k9, McjObj* v9) {
    McjObj* kv[18] = { k1, v1, k2, v2, k3, v3, k4, v4, k5, v5, k6, v6, k7, v7, k8, v8, k9, v9 };
    McjGcKeep _k1(k1), _v1(v1), _k2(k2), _v2(v2), _k3(k3), _v3(v3), _k4(k4), _v4(v4), _k5(k5), _v5(v5), _k6(k6), _v6(v6), _k7(k7), _v7(v7), _k8(k8), _v8(v8), _k9(k9), _v9(v9);
    return make_map_of_pairs(kv, 9);
}
McjObj* rt_Map_of_10(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3,
                     McjObj* k4, McjObj* v4, McjObj* k5, McjObj* v5, McjObj* k6, McjObj* v6,
                     McjObj* k7, McjObj* v7, McjObj* k8, McjObj* v8, McjObj* k9, McjObj* v9,
                     McjObj* k10, McjObj* v10) {
    McjObj* kv[20] = { k1, v1, k2, v2, k3, v3, k4, v4, k5, v5, k6, v6, k7, v7, k8, v8, k9, v9, k10, v10 };
    McjGcKeep _k1(k1), _v1(v1), _k2(k2), _v2(v2), _k3(k3), _v3(v3), _k4(k4), _v4(v4), _k5(k5), _v5(v5), _k6(k6), _v6(v6), _k7(k7), _v7(v7), _k8(k8), _v8(v8), _k9(k9), _v9(v9), _k10(k10), _v10(v10);
    return make_map_of_pairs(kv, 10);
}

McjObj* rt_ToolProvider_getSystemJavaCompiler() {
    const McjClassInfo* ci = mcj_find_class_info("com/sun/tools/javac/api/JavacTool");
    if (!ci || !ci->new_instance_fn) return nullptr;
    McjObj* inst = ci->new_instance_fn();
    McjGcKeep _ki(inst);
    if (const McjMethodInfo* ctor = find_method_in_hierarchy(ci, "<init>", "()V")) {
        ctor->invoke(inst, nullptr, 0);
    }
    return inst;
}

// ---------------------------------------------------------------------------
// 9. java.util.jar.JarFile (reuses McjZipFileObj backing safely)
// ---------------------------------------------------------------------------
static McjObj* check_jar_file(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_util_jar_JarFile) {
        mcj_throw_uoe("JarFile subclass not supported");
    }
    return self;
}
McjObj* mcj_new_JarFile() {
    McjObj* z = mcj_new_ZipFile();
    z->klass = &MCJ_CLS_java_util_jar_JarFile;
    return z;
}
void rt_JarFile_init_S(McjObj* self, McjObj* name) { rt_ZipFile_init_S(check_jar_file(self), name); }
void rt_JarFile_init_SZ(McjObj* self, McjObj* name, int32_t /*verify*/) { rt_ZipFile_init_S(check_jar_file(self), name); }
void rt_JarFile_init_F(McjObj* self, McjObj* file) { rt_ZipFile_init_F(check_jar_file(self), file); }
void rt_JarFile_init_FZ(McjObj* self, McjObj* file, int32_t /*verify*/) { rt_ZipFile_init_F(check_jar_file(self), file); }
void rt_JarFile_init_FZI(McjObj* self, McjObj* file, int32_t /*verify*/, int32_t mode) { rt_ZipFile_init_FI(check_jar_file(self), file, mode); }
void rt_JarFile_init_FZIV(McjObj* self, McjObj* file, int32_t /*verify*/, int32_t mode, McjObj* /*ver*/) { rt_ZipFile_init_FI(check_jar_file(self), file, mode); }
McjObj* rt_JarFile_getManifest(McjObj* self) {
    check_jar_file(self);
    McjGcKeep _ks(self);
    McjObj* mname = mcj_str_from_utf8("META-INF/MANIFEST.MF");
    McjGcKeep _kmn(mname);
    McjObj* ze = rt_ZipFile_getEntry(self, mname);
    if (!ze) return nullptr;
    McjGcKeep _kz(ze);
    McjObj* is = rt_ZipFile_getInputStream(self, ze);
    if (!is) return nullptr;
    McjGcKeep _ki(is);
    McjObj* mf = mcj_new_JarManifest();
    McjGcKeep _km(mf);
    try {
        rt_JarManifest_init_IS(mf, is);
    } catch (...) {
        rt_InputStream_close(is);
        throw;
    }
    rt_InputStream_close(is);
    return mf;
}
static McjObj* wrap_jar_entry(McjObj* ze) {
    if (!ze) return nullptr;
    McjGcKeep _kz(ze);
    McjObj* je = mcj_new_JarEntry();
    McjGcKeep _kj(je);
    rt_ZipEntry_init_ZE(je, ze);
    return je;
}
McjObj* rt_JarFile_getEntry(McjObj* self, McjObj* name) {
    check_jar_file(self);
    return wrap_jar_entry(rt_ZipFile_getEntry(self, name));
}
McjObj* rt_JarFile_getJarEntry(McjObj* self, McjObj* name) {
    return rt_JarFile_getEntry(self, name);
}
McjObj* rt_JarFile_entries(McjObj* self) {
    check_jar_file(self);
    McjGcKeep _ks(self);
    McjObj* en = rt_ZipFile_entries(self);
    McjGcKeep _ke(en);
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    while (rt_Enumeration_hasMoreElements(en)) {
        McjObj* je = wrap_jar_entry(rt_Enumeration_nextElement(en));
        if (je) rt_Collection_add(list, je);
    }
    return mcj_wrap_enumeration(list->j_iterator());
}
McjObj* rt_JarFile_stream(McjObj* self) {
    check_jar_file(self);
    McjGcKeep _ks(self);
    McjObj* en = rt_ZipFile_entries(self);
    McjGcKeep _ke(en);
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    while (rt_Enumeration_hasMoreElements(en)) {
        McjObj* je = wrap_jar_entry(rt_Enumeration_nextElement(en));
        if (je) rt_Collection_add(list, je);
    }
    return mcj_rt_internal::make_stream_from_list(list);
}
int32_t rt_JarFile_isMultiRelease(McjObj* self) {
    McjObj* mf = rt_JarFile_getManifest(self);
    if (!mf) return 0;
    McjGcKeep _km(mf);
    McjObj* attrs = rt_JarManifest_getMainAttributes(mf);
    if (!attrs) return 0;
    McjGcKeep _ka(attrs);
    McjObj* key = mcj_str_from_utf8("Multi-Release");
    McjGcKeep _kk(key);
    McjObj* val = rt_JarAttributes_getValue_S(attrs, key);
    if (!val) return 0;
    McjGcKeep _kv(val);
    return rt_String_equalsIgnoreCase(val, mcj_str_from_utf8("true"));
}
McjObj* rt_JarFile_getVersion(McjObj* self) {
    check_jar_file(self);
    return rt_Runtime_version();
}
McjObj* rt_JarFile_runtimeVersion() { return rt_Runtime_version(); }
McjObj* rt_JarFile_baseVersion() { return rt_RuntimeVersion_parse(mcj_str_from_utf8("8")); }
McjObj* rt_SimpleImmutableEntry_setValue(McjObj* self, McjObj* /*v*/) {
    mcj_check_null(self);
    mcj_throw_uoe();
}
McjObj* rt_AccessController_doPrivileged_2(McjObj* action, McjObj* /*ctx*/) {
    return rt_AccessController_doPrivileged(action);
}
McjObj* rt_AccessController_doPrivileged_3(McjObj* action, McjObj* /*ctx*/, McjObj* /*perms*/) {
    return rt_AccessController_doPrivileged(action);
}
void rt_Thread_onSpinWait() {}

// ===========================================================================
// java.lang.reflect.TypeVariable & Class.getTypeParameters (cls_id 634)
// ===========================================================================
} // extern "C"

namespace {
struct McjTypeVariableObj : McjObj {
    const McjClassInfo* owner = nullptr;
    std::string name;
    McjTypeVariableObj(const McjClassInfo* o, std::string n)
        : McjObj(&MCJ_CLS_java_lang_reflect_TypeVariable), owner(o), name(std::move(n)) {}
    bool j_equals(McjObj* other) override {
        if (!other || other->klass != &MCJ_CLS_java_lang_reflect_TypeVariable) return false;
        auto* tv = static_cast<McjTypeVariableObj*>(other);
        return owner == tv->owner && name == tv->name;
    }
    int32_t j_hashCode() override {
        const McjClassInfo* o = owner;
        std::string n = name;
        int32_t h1 = o ? rt_System_identityHashCode(mcj_get_class_obj(o)) : 0;
        int32_t h2 = mcj_str_from_utf8(n)->j_hashCode();
        return h1 ^ h2;
    }
    McjString* j_toString() override {
        std::string n = name;
        return mcj_str_from_utf8(n);
    }
};

std::mutex& cls_sig_mu() {
    static std::mutex mu;
    return mu;
}
std::unordered_map<const McjClassInfo*, const char*>& cls_sig_map() {
    static std::unordered_map<const McjClassInfo*, const char*> m;
    return m;
}

// JVMS §4.7.9.1 ReferenceTypeSignature skipper (tracks nested <...> depth).
void skip_ref_type_sig(std::string_view s, size_t& i) {
    while (i < s.size() && s[i] == '[') ++i;
    if (i >= s.size()) return;
    if (s[i] == 'T') {
        ++i;
        while (i < s.size() && s[i] != ';') ++i;
        if (i < s.size()) ++i;
        return;
    }
    if (s[i] == 'L') {
        ++i;
        int depth = 0;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '<') {
                ++depth;
            } else if (c == '>') {
                if (depth > 0) --depth;
            } else if (c == ';' && depth == 0) {
                break;
            }
        }
        return;
    }
    ++i; // primitive element inside array signature
}

// JVMS §4.7.9.1 TypeParameters: '<' (Identifier ':' [RefTypeSig] (':' RefTypeSig)*)+ '>'
std::vector<std::string> parse_type_param_names(std::string_view sig) {
    std::vector<std::string> names;
    size_t i = 0;
    if (sig.empty() || sig[0] != '<') return names;
    ++i;
    while (i < sig.size() && sig[i] != '>') {
        size_t start = i;
        while (i < sig.size() && sig[i] != ':' && sig[i] != '>') ++i;
        if (i >= sig.size() || sig[i] != ':' || i == start) break;
        names.emplace_back(sig.substr(start, i - start));
        while (i < sig.size() && sig[i] == ':') {
            ++i;
            if (i < sig.size() && (sig[i] == 'L' || sig[i] == 'T' || sig[i] == '[')) {
                skip_ref_type_sig(sig, i);
            }
        }
    }
    return names;
}

const char* lookup_builtin_type_param_sig(std::string_view n) {
    if (n == "java/lang/Enum") return "<E:>";
    if (n == "java/lang/Class") return "<T:>";
    if (n == "java/lang/Comparable") return "<T:>";
    if (n == "java/lang/Iterable") return "<T:>";
    if (n == "java/lang/ThreadLocal") return "<T:>";
    if (n == "java/lang/ref/Reference" || n == "java/lang/ref/WeakReference" ||
        n == "java/lang/ref/SoftReference" || n == "java/lang/ref/PhantomReference") return "<T:>";
    if (n == "java/lang/reflect/Constructor") return "<T:>";
    if (n == "java/lang/reflect/TypeVariable") return "<D:>";
    if (n == "java/nio/file/WatchEvent") return "<T:>";
    if (n == "java/security/PrivilegedAction" || n == "java/security/PrivilegedExceptionAction") return "<T:>";
    if (n == "java/util/Optional" || n == "java/util/Comparator" || n == "java/util/Spliterator" ||
        n == "java/util/stream/Stream" || n == "java/util/function/Supplier" ||
        n == "java/util/function/Consumer" || n == "java/util/function/Predicate" ||
        n == "java/util/function/UnaryOperator" || n == "java/util/function/BinaryOperator" ||
        n == "java/util/function/ToIntFunction" || n == "java/util/function/ToLongFunction" ||
        n == "java/util/concurrent/CompletableFuture" ||
        n == "java/util/concurrent/atomic/AtomicIntegerFieldUpdater" ||
        n == "java/util/concurrent/atomic/AtomicLongFieldUpdater") return "<T:>";
    if (n == "java/util/Collection" || n == "java/util/List" || n == "java/util/Set" ||
        n == "java/util/Queue" || n == "java/util/Deque" || n == "java/util/SortedSet" ||
        n == "java/util/NavigableSet" || n == "java/util/ArrayList" || n == "java/util/LinkedList" ||
        n == "java/util/HashSet" || n == "java/util/LinkedHashSet" || n == "java/util/TreeSet" ||
        n == "java/util/EnumSet" || n == "java/util/Vector" || n == "java/util/Stack" ||
        n == "java/util/ArrayDeque" || n == "java/util/PriorityQueue" || n == "java/util/Iterator" ||
        n == "java/util/ListIterator" || n == "java/util/Enumeration" ||
        n == "java/util/AbstractCollection" || n == "java/util/AbstractList" ||
        n == "java/util/AbstractSequentialList" || n == "java/util/AbstractSet" ||
        n == "java/util/AbstractQueue" || n == "java/util/concurrent/CopyOnWriteArrayList" ||
        n == "java/util/concurrent/CopyOnWriteArraySet" ||
        n == "java/util/concurrent/ConcurrentLinkedQueue" ||
        n == "java/util/concurrent/ConcurrentLinkedDeque" ||
        n == "java/util/concurrent/LinkedBlockingQueue" ||
        n == "java/util/concurrent/LinkedBlockingDeque" ||
        n == "java/util/concurrent/PriorityBlockingQueue") return "<E:>";
    if (n == "java/util/Map" || n == "java/util/SortedMap" || n == "java/util/NavigableMap" ||
        n == "java/util/AbstractMap" || n == "java/util/HashMap" || n == "java/util/LinkedHashMap" ||
        n == "java/util/TreeMap" || n == "java/util/EnumMap" || n == "java/util/Hashtable" ||
        n == "java/util/WeakHashMap" || n == "java/util/IdentityHashMap" ||
        n == "java/util/Map$Entry" || n == "java/util/AbstractMap$SimpleEntry" ||
        n == "java/util/AbstractMap$SimpleImmutableEntry" ||
        n == "java/util/concurrent/ConcurrentMap" || n == "java/util/concurrent/ConcurrentHashMap") return "<K:V:>";
    if (n == "java/util/concurrent/Future" || n == "java/util/concurrent/Callable" ||
        n == "java/util/concurrent/atomic/AtomicReference") return "<V:>";
    if (n == "java/util/concurrent/atomic/AtomicReferenceFieldUpdater") return "<T:V:>";
    if (n == "java/util/function/Function") return "<T:R:>";
    if (n == "java/util/function/BiFunction") return "<T:U:R:>";
    if (n == "java/util/function/BiConsumer" || n == "java/util/function/BiPredicate") return "<T:U:>";
    if (n == "java/util/function/IntFunction" || n == "java/util/function/LongFunction") return "<R:>";
    if (n == "java/util/stream/Collector") return "<T:A:R:>";
    if (n == "java/util/stream/BaseStream") return "<T:S:>";
    if (n == "java/util/ServiceLoader" || n == "java/util/ServiceLoader$Provider") return "<S:>";
    return nullptr;
}

McjTypeVariableObj* as_type_var(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_lang_reflect_TypeVariable) {
        mcj_throw_uoe("TypeVariable subclass not supported");
    }
    return static_cast<McjTypeVariableObj*>(self);
}

const McjClassInfo* const kTypeVarIfaces[] = { &MCJ_CLS_java_lang_reflect_Type };
} // namespace

MCJ_UNSAFE_CLASS_INFO(MCJ_CLS_java_lang_reflect_TypeVariable, 634,
                      "java/lang/reflect/TypeVariable", "java.lang.reflect.TypeVariable",
                      MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT,
                      &MCJ_CLS_java_lang_Object, kTypeVarIfaces, 1,
                      sizeof(McjTypeVariableObj), nullptr, nullptr, 0);

extern "C" {
void mcj_register_class_signatures(const McjClassSigEntry* entries, size_t count) {
    if (!entries || count == 0) return;
    std::lock_guard<std::mutex> lk(cls_sig_mu());
    auto& m = cls_sig_map();
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].ci && entries[i].sig) m[entries[i].ci] = entries[i].sig;
    }
}

McjObj* rt_Class_getTypeParameters(McjObj* self) {
    const McjClassInfo* ci = static_cast<McjClass*>(mcj_check_null(self))->target;
    const char* sig = nullptr;
    if (ci) {
        {
            std::lock_guard<std::mutex> lk(cls_sig_mu());
            auto it = cls_sig_map().find(ci);
            if (it != cls_sig_map().end()) sig = it->second;
        }
        if (!sig && ci->name && ci->cls_id < MCJ_CID_USER_BASE) {
            sig = lookup_builtin_type_param_sig(ci->name);
        }
    }
    std::vector<std::string> names = sig ? parse_type_param_names(sig) : std::vector<std::string>{};
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_TypeVariable, static_cast<int32_t>(names.size()));
    McjGcKeep _ka(arr);
    for (size_t i = 0; i < names.size(); ++i) {
        auto* tv = mcj_alloc<McjTypeVariableObj>(ci, std::move(names[i]));
        arr->elems[i] = tv;
    }
    return arr;
}

McjObj* rt_Class_getGenericSuperclass(McjObj* self) {
    const McjClassInfo* ci = static_cast<McjClass*>(mcj_check_null(self))->target;
    if (!ci || !ci->super_class || (ci->flags & MCJ_ACC_INTERFACE)) return nullptr;
    return mcj_get_class_obj(ci->super_class);
}

McjObj* rt_Class_getEnclosingConstructor(McjObj* self) {
    mcj_check_null(self);
    return nullptr;
}
McjObj* rt_Class_getEnclosingMethod(McjObj* self) {
    mcj_check_null(self);
    return nullptr;
}

McjObj* rt_Class_getSigners(McjObj* self) {
    mcj_check_null(self);
    return nullptr;
}

McjObj* rt_Class_forPrimitiveName(McjObj* name_obj) {
    std::string s = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    if (s == "boolean") return mcj_get_class_obj(&MCJ_CLS_PRIM_Z);
    if (s == "byte") return mcj_get_class_obj(&MCJ_CLS_PRIM_B);
    if (s == "char") return mcj_get_class_obj(&MCJ_CLS_PRIM_C);
    if (s == "short") return mcj_get_class_obj(&MCJ_CLS_PRIM_S);
    if (s == "int") return mcj_get_class_obj(&MCJ_CLS_PRIM_I);
    if (s == "long") return mcj_get_class_obj(&MCJ_CLS_PRIM_J);
    if (s == "float") return mcj_get_class_obj(&MCJ_CLS_PRIM_F);
    if (s == "double") return mcj_get_class_obj(&MCJ_CLS_PRIM_D);
    if (s == "void") return mcj_get_class_obj(&MCJ_CLS_PRIM_V);
    return nullptr;
}

McjObj* rt_TypeVariable_getName(McjObj* self) {
    std::string n = as_type_var(self)->name;
    return mcj_str_from_utf8(n);
}

McjObj* rt_TypeVariable_getGenericDeclaration(McjObj* self) {
    const McjClassInfo* o = as_type_var(self)->owner;
    return o ? mcj_get_class_obj(o) : nullptr;
}

McjObj* rt_TypeVariable_getBounds(McjObj* self) {
    as_type_var(self);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_reflect_Type, 1);
    McjGcKeep _ka(arr);
    arr->elems[0] = mcj_get_class_obj(&MCJ_CLS_java_lang_Object);
    return arr;
}

McjObj* mcj_instant_const(int32_t which) {
    static std::once_flag once;
    static McjObj* vals[3] = {};
    std::call_once(once, []() {
        vals[0] = rt_Instant_ofEpochSecond_JJ(0, 0);
        mcj_gc_pin_object(vals[0]);
        vals[1] = rt_Instant_ofEpochSecond_JJ(-31557014167219200LL, 0);
        mcj_gc_pin_object(vals[1]);
        vals[2] = rt_Instant_ofEpochSecond_JJ(31556889864403199LL, 999999999);
        mcj_gc_pin_object(vals[2]);
    });
    return vals[(which >= 0 && which < 3) ? which : 0];
}

McjObj* mcj_ldt_const(int32_t which) {
    static std::once_flag once;
    static McjObj* vals[2] = {};
    std::call_once(once, []() {
        vals[0] = rt_LocalDateTime_of_7(-999999999, 1, 1, 0, 0, 0, 0);
        mcj_gc_pin_object(vals[0]);
        vals[1] = rt_LocalDateTime_of_7(999999999, 12, 31, 23, 59, 59, 999999999);
        mcj_gc_pin_object(vals[1]);
    });
    return vals[which == 1 ? 1 : 0];
}

static McjObj* duration_mul_checked(int64_t v, int64_t factor) {
    __int128 prod = static_cast<__int128>(v) * static_cast<__int128>(factor);
    if (prod < INT64_MIN || prod > INT64_MAX) mcj_throw_arith("long overflow");
    return rt_Duration_ofSeconds(static_cast<int64_t>(prod));
}
McjObj* rt_Duration_ofDays(int64_t days) { return duration_mul_checked(days, 86400LL); }
McjObj* rt_Duration_ofHours(int64_t hours) { return duration_mul_checked(hours, 3600LL); }
McjObj* rt_Duration_ofMinutes(int64_t minutes) { return duration_mul_checked(minutes, 60LL); }

} // extern "C"

namespace {
struct McjEqualPredicateObj : McjObj {
    McjObj* target = nullptr;
    explicit McjEqualPredicateObj(McjObj* t)
        : McjObj(&MCJ_CLS_java_util_function_Predicate), target(t) {}
    bool j_test(McjObj* arg) override {
        if (target == nullptr) return arg == nullptr;
        return arg != nullptr && target->j_equals(arg);
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(target); }
};

struct McjNullsComparatorObj : McjObj {
    McjObj* real = nullptr;
    bool null_first = true;
    McjNullsComparatorObj(McjObj* r, bool nf)
        : McjObj(&MCJ_CLS_java_util_Comparator), real(r), null_first(nf) {}
    int32_t j_compare(McjObj* a, McjObj* b) override {
        if (a == nullptr) return (b == nullptr) ? 0 : (null_first ? -1 : 1);
        if (b == nullptr) return null_first ? 1 : -1;
        return real ? real->j_compare(a, b) : 0;
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(real); }
};

struct McjPatternPredicateObj : McjObj {
    McjObj* pat = nullptr;
    bool full_match = false;
    McjPatternPredicateObj(McjObj* p, bool fm)
        : McjObj(&MCJ_CLS_java_util_function_Predicate), pat(p), full_match(fm) {}
    bool j_test(McjObj* arg) override {
        McjGcKeep _kp(pat); McjGcKeep _ka(arg);
        McjObj* m = rt_Pattern_matcher(pat, arg);
        return (full_match ? rt_Matcher_matches(m) : rt_Matcher_find(m)) != 0;
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(pat); }
};

McjSlot invoke_time_method(McjObj* obj, const char* name, const char* desc,
                           const McjSlot* args = nullptr, int nargs = 0, bool* found_out = nullptr) {
    if (found_out) *found_out = false;
    if (!obj || !obj->klass) return McjSlot{};
    for (const McjClassInfo* ci = obj->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const McjMethodInfo& m = ci->methods[i];
            if (m.invoke && std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) {
                if (found_out) *found_out = true;
                return m.invoke(obj, args, nargs);
            }
        }
    }
    return McjSlot{};
}

McjSlot invoke_time_static(const char* cls_name, const char* name, const char* desc,
                           const McjSlot* args, int nargs, bool* found_out = nullptr) {
    if (found_out) *found_out = false;
    const McjClassInfo* ci = mcj_find_class_info(cls_name);
    if (!ci) return McjSlot{};
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        const McjMethodInfo& m = ci->methods[i];
        if (m.invoke && std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) {
            if (found_out) *found_out = true;
            return m.invoke(nullptr, args, nargs);
        }
    }
    return McjSlot{};
}

// Hinnant proleptic Gregorian calendar algorithms (exact across full ISO year range).
int64_t days_from_civil(int64_t y, int32_t m, int32_t d) {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const uint64_t yoe = static_cast<uint64_t>(y - era * 400);
    const uint64_t doy = (153u * static_cast<uint64_t>(m + (m > 2 ? -3 : 9)) + 2u) / 5u + static_cast<uint64_t>(d - 1);
    const uint64_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void civil_from_days(int64_t z, int32_t& y_out, int32_t& m_out, int32_t& d_out) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint64_t doe = static_cast<uint64_t>(z - era * 146097);
    const uint64_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const uint64_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint64_t mp = (5u * doy + 2u) / 153u;
    const uint64_t d = doy - (153u * mp + 2u) / 5u + 1u;
    const uint64_t m = mp + (mp < 10u ? 3u : static_cast<uint64_t>(-9));
    y += (m <= 2u) ? 1 : 0;
    y_out = static_cast<int32_t>(y);
    m_out = static_cast<int32_t>(m);
    d_out = static_cast<int32_t>(d);
}

McjObj* ldt_from_local_epoch_sec(__int128 local_sec, int32_t nano) {
    __int128 epoch_day = local_sec / 86400;
    __int128 sod = local_sec % 86400;
    if (sod < 0) { sod += 86400; --epoch_day; }
    constexpr __int128 kMinEpochDay = -365243219162LL; // -999999999-01-01
    constexpr __int128 kMaxEpochDay =  365241780471LL; // +999999999-12-31
    if (epoch_day < kMinEpochDay || epoch_day > kMaxEpochDay) {
        return rt_LocalDateTime_of_7(epoch_day < 0 ? -1000000000 : 1000000000, 1, 1, 0, 0, 0, 0);
    }
    int32_t y = 0, mo = 0, d = 0;
    civil_from_days(static_cast<int64_t>(epoch_day), y, mo, d);
    int32_t s = static_cast<int32_t>(sod);
    return rt_LocalDateTime_of_7(y, mo, d, s / 3600, (s % 3600) / 60, s % 60, nano);
}

int64_t ldt_to_local_epoch_sec(McjObj* self) {
    int32_t y = rt_LocalDateTime_getYear(self);
    int32_t mo = rt_LocalDateTime_getMonthValue(self);
    int32_t d = rt_LocalDateTime_getDayOfMonth(self);
    int32_t h = rt_LocalDateTime_getHour(self);
    int32_t mi = rt_LocalDateTime_getMinute(self);
    int32_t s = rt_LocalDateTime_getSecond(self);
    return days_from_civil(y, mo, d) * 86400LL + int64_t(h) * 3600LL + int64_t(mi) * 60LL + int64_t(s);
}
} // namespace

extern "C" {
McjObj* rt_Predicate_isEqual(McjObj* target) {
    McjGcKeep _kt(target);
    return mcj_alloc<McjEqualPredicateObj>(target);
}
McjObj* rt_Comparator_nullsFirst(McjObj* cmp) {
    McjGcKeep _kc(cmp);
    return mcj_alloc<McjNullsComparatorObj>(cmp, true);
}
McjObj* rt_Comparator_nullsLast(McjObj* cmp) {
    McjGcKeep _kc(cmp);
    return mcj_alloc<McjNullsComparatorObj>(cmp, false);
}
McjObj* rt_Pattern_asPredicate(McjObj* self) {
    mcj_check_null(self); McjGcKeep _ks(self);
    return mcj_alloc<McjPatternPredicateObj>(self, false);
}
McjObj* rt_Pattern_asMatchPredicate(McjObj* self) {
    mcj_check_null(self); McjGcKeep _ks(self);
    return mcj_alloc<McjPatternPredicateObj>(self, true);
}
McjObj* rt_Pattern_splitAsStream(McjObj* self, McjObj* input) {
    McjObj* arr = rt_Pattern_split(self, input);
    return rt_Stream_of_arr(arr);
}
int64_t rt_Spliterator_getExactSizeIfKnown(McjObj* self) {
    mcj_check_null(self); McjGcKeep _ks(self);
    return (rt_Spliterator_characteristics(self) & 0x00000040) == 0 ? -1LL : rt_Spliterator_estimateSize(self);
}
McjObj* rt_Spliterator_getComparator(McjObj* self) {
    mcj_check_null(self);
    mcj_throw_ise("Spliterator is not SORTED");
}

McjObj* rt_LocalDateTime_ofEpochSecond(int64_t epoch_sec, int32_t nano, McjObj* offset_obj) {
    mcj_check_null(offset_obj);
    int32_t off_sec = invoke_time_method(offset_obj, "getTotalSeconds", "()I").i;
    return ldt_from_local_epoch_sec(static_cast<__int128>(epoch_sec) + static_cast<__int128>(off_sec), nano);
}

McjObj* rt_LocalDateTime_of_LD_LT(McjObj* ld, McjObj* lt) {
    mcj_check_null(ld); mcj_check_null(lt);
    McjGcKeep _kd(ld); McjGcKeep _kt(lt);
    int32_t y = invoke_time_method(ld, "getYear", "()I").i;
    int32_t mo = invoke_time_method(ld, "getMonthValue", "()I").i;
    int32_t d = invoke_time_method(ld, "getDayOfMonth", "()I").i;
    int32_t h = invoke_time_method(lt, "getHour", "()I").i;
    int32_t mi = invoke_time_method(lt, "getMinute", "()I").i;
    int32_t s = invoke_time_method(lt, "getSecond", "()I").i;
    int32_t n = invoke_time_method(lt, "getNano", "()I").i;
    return rt_LocalDateTime_of_7(y, mo, d, h, mi, s, n);
}

McjObj* rt_LocalDateTime_now_ZoneId(McjObj* zone) {
    mcj_check_null(zone);
    McjGcKeep _kz(zone);
    McjObj* inst = rt_Instant_now();
    McjGcKeep _ki(inst);
    bool found = false;
    McjObj* rules = invoke_time_method(zone, "getRules", "()Ljava/time/zone/ZoneRules;", nullptr, 0, &found).r;
    if (found && rules) {
        McjGcKeep _kr(rules);
        McjSlot a{}; a.r = inst;
        McjObj* off = invoke_time_method(rules, "getOffset", "(Ljava/time/Instant;)Ljava/time/ZoneOffset;", &a, 1, &found).r;
        if (found && off) {
            return rt_LocalDateTime_ofEpochSecond(rt_Instant_getEpochSecond(inst), rt_Instant_getNano(inst), off);
        }
    }
    return rt_LocalDateTime_now();
}

int64_t rt_LocalDateTime_toEpochSecond(McjObj* self, McjObj* offset_obj) {
    mcj_check_null(self); mcj_check_null(offset_obj);
    int64_t local_sec = ldt_to_local_epoch_sec(self);
    int32_t off_sec = invoke_time_method(offset_obj, "getTotalSeconds", "()I").i;
    return local_sec - int64_t(off_sec);
}

McjObj* rt_LocalDateTime_toInstant(McjObj* self, McjObj* offset_obj) {
    mcj_check_null(self); mcj_check_null(offset_obj);
    int32_t nano = rt_LocalDateTime_getNano(self);
    return rt_Instant_ofEpochSecond_JJ(rt_LocalDateTime_toEpochSecond(self, offset_obj), nano);
}

McjObj* rt_LocalDateTime_plusSeconds(McjObj* self, int64_t secs) {
    mcj_check_null(self);
    if (secs == 0) return self;
    int32_t nano = rt_LocalDateTime_getNano(self);
    return ldt_from_local_epoch_sec(static_cast<__int128>(ldt_to_local_epoch_sec(self)) + static_cast<__int128>(secs), nano);
}

int32_t rt_LocalDateTime_isAfter(McjObj* self, McjObj* other) {
    return rt_Comparable_compareTo(self, other) > 0 ? 1 : 0;
}

int32_t rt_LocalDateTime_isBefore(McjObj* self, McjObj* other) {
    return rt_Comparable_compareTo(self, other) < 0 ? 1 : 0;
}

McjObj* rt_LocalDateTime_toLocalDate(McjObj* self) {
    mcj_check_null(self);
    McjSlot args[3]{};
    args[0].i = rt_LocalDateTime_getYear(self);
    args[1].i = rt_LocalDateTime_getMonthValue(self);
    args[2].i = rt_LocalDateTime_getDayOfMonth(self);
    return invoke_time_static("java/time/LocalDate", "of", "(III)Ljava/time/LocalDate;", args, 3).r;
}

McjObj* rt_LocalDateTime_toLocalTime(McjObj* self) {
    mcj_check_null(self);
    McjSlot args[4]{};
    args[0].i = rt_LocalDateTime_getHour(self);
    args[1].i = rt_LocalDateTime_getMinute(self);
    args[2].i = rt_LocalDateTime_getSecond(self);
    args[3].i = rt_LocalDateTime_getNano(self);
    return invoke_time_static("java/time/LocalTime", "of", "(IIII)Ljava/time/LocalTime;", args, 4).r;
}

int32_t rt_Instant_isSupported(McjObj* self, McjObj* field) {
    mcj_check_null(self);
    if (!field) return 0;
    if (field->klass && field->klass->name &&
        std::strcmp(field->klass->name, "java/time/temporal/ChronoField") == 0) {
        std::string nm = static_cast<McjEnumBase*>(field)->enum_name->to_utf8();
        return (nm == "INSTANT_SECONDS" || nm == "NANO_OF_SECOND" ||
                nm == "MICRO_OF_SECOND" || nm == "MILLI_OF_SECOND") ? 1 : 0;
    }
    McjSlot a{}; a.r = self;
    return invoke_time_method(field, "isSupportedBy", "(Ljava/time/temporal/TemporalAccessor;)Z", &a, 1).i ? 1 : 0;
}

int32_t rt_LocalDateTime_isSupported(McjObj* self, McjObj* field) {
    mcj_check_null(self);
    if (!field) return 0;
    if (field->klass && field->klass->name &&
        std::strcmp(field->klass->name, "java/time/temporal/ChronoField") == 0) {
        std::string nm = static_cast<McjEnumBase*>(field)->enum_name->to_utf8();
        return (nm != "INSTANT_SECONDS" && nm != "OFFSET_SECONDS") ? 1 : 0;
    }
    McjSlot a{}; a.r = self;
    return invoke_time_method(field, "isSupportedBy", "(Ljava/time/temporal/TemporalAccessor;)Z", &a, 1).i ? 1 : 0;
}

McjObj* rt_LocalDateTime_atOffset(McjObj* self, McjObj* offset_obj) {
    mcj_check_null(self); mcj_check_null(offset_obj);
    McjSlot args[2]{};
    args[0].r = self;
    args[1].r = offset_obj;
    return invoke_time_static("java/time/OffsetDateTime", "of",
                              "(Ljava/time/LocalDateTime;Ljava/time/ZoneOffset;)Ljava/time/OffsetDateTime;",
                              args, 2).r;
}

McjObj* rt_LocalDateTime_atZone(McjObj* self, McjObj* zone_obj) {
    mcj_check_null(self); mcj_check_null(zone_obj);
    McjSlot args[2]{};
    args[0].r = self;
    args[1].r = zone_obj;
    return invoke_time_static("java/time/ZonedDateTime", "of",
                              "(Ljava/time/LocalDateTime;Ljava/time/ZoneId;)Ljava/time/ZonedDateTime;",
                              args, 2).r;
}

McjObj* rt_Instant_atOffset(McjObj* self, McjObj* offset_obj) {
    mcj_check_null(self); mcj_check_null(offset_obj);
    McjSlot args[2]{};
    args[0].r = self;
    args[1].r = offset_obj;
    return invoke_time_static("java/time/OffsetDateTime", "ofInstant",
                              "(Ljava/time/Instant;Ljava/time/ZoneId;)Ljava/time/OffsetDateTime;",
                              args, 2).r;
}

McjObj* rt_Instant_atZone(McjObj* self, McjObj* zone_obj) {
    mcj_check_null(self); mcj_check_null(zone_obj);
    McjSlot args[2]{};
    args[0].r = self;
    args[1].r = zone_obj;
    return invoke_time_static("java/time/ZonedDateTime", "ofInstant",
                              "(Ljava/time/Instant;Ljava/time/ZoneId;)Ljava/time/ZonedDateTime;",
                              args, 2).r;
}

McjObj* rt_Instant_minusNanos(McjObj* self, int64_t nanos) {
    mcj_check_null(self);
    if (nanos == 0) return self;
    __int128 s = static_cast<__int128>(rt_Instant_getEpochSecond(self));
    __int128 tot_ns = static_cast<__int128>(rt_Instant_getNano(self)) - static_cast<__int128>(nanos);
    __int128 ds = tot_ns / 1000000000;
    __int128 rn = tot_ns % 1000000000;
    if (rn < 0) { rn += 1000000000; --ds; }
    __int128 total = s + ds;
    constexpr __int128 kMinSecond = -31557014167219200LL;
    constexpr __int128 kMaxSecond =  31556889864403199LL;
    if (total < kMinSecond || total > kMaxSecond) {
        McjString* ms = mcj_str_from_utf8("Instant exceeds minimum or maximum instant");
        McjGcKeep _km(ms);
        McjObj* ex = mcj_new_DateTimeException();
        McjGcKeep _ke(ex);
        rt_Throwable_init_S(ex, ms);
        mcj_throw(ex);
    }
    return rt_Instant_ofEpochSecond_JJ(static_cast<int64_t>(total), static_cast<int64_t>(rn));
}

McjObj* rt_LocalDateTime_getMonth(McjObj* self) {
    mcj_check_null(self);
    McjSlot a{}; a.i = rt_LocalDateTime_getMonthValue(self);
    return invoke_time_static("java/time/Month", "of", "(I)Ljava/time/Month;", &a, 1).r;
}

McjObj* rt_LocalDateTime_getDayOfWeek(McjObj* self) {
    mcj_check_null(self);
    int64_t d = days_from_civil(rt_LocalDateTime_getYear(self), rt_LocalDateTime_getMonthValue(self), rt_LocalDateTime_getDayOfMonth(self));
    int32_t dow = static_cast<int32_t>(((d + 3) % 7 + 7) % 7) + 1; // 1970-01-01 was Thursday (4)
    McjSlot a{}; a.i = dow;
    return invoke_time_static("java/time/DayOfWeek", "of", "(I)Ljava/time/DayOfWeek;", &a, 1).r;
}

int32_t rt_LocalDateTime_getDayOfYear(McjObj* self) {
    mcj_check_null(self);
    int32_t y = rt_LocalDateTime_getYear(self);
    return static_cast<int32_t>(days_from_civil(y, rt_LocalDateTime_getMonthValue(self), rt_LocalDateTime_getDayOfMonth(self)) - days_from_civil(y, 1, 1)) + 1;
}

static McjObj* ldt_plus_scaled_seconds(McjObj* self, int64_t v, int64_t factor) {
    mcj_check_null(self);
    if (v == 0) return self;
    int32_t nano = rt_LocalDateTime_getNano(self);
    __int128 delta = static_cast<__int128>(v) * static_cast<__int128>(factor);
    return ldt_from_local_epoch_sec(static_cast<__int128>(ldt_to_local_epoch_sec(self)) + delta, nano);
}
McjObj* rt_LocalDateTime_plusDays(McjObj* self, int64_t v) { return ldt_plus_scaled_seconds(self, v, 86400LL); }
McjObj* rt_LocalDateTime_plusHours(McjObj* self, int64_t v) { return ldt_plus_scaled_seconds(self, v, 3600LL); }
McjObj* rt_LocalDateTime_plusMinutes(McjObj* self, int64_t v) { return ldt_plus_scaled_seconds(self, v, 60LL); }
McjObj* rt_LocalDateTime_plusNanos(McjObj* self, int64_t nanos) {
    mcj_check_null(self);
    if (nanos == 0) return self;
    __int128 tot_ns = static_cast<__int128>(rt_LocalDateTime_getNano(self)) + static_cast<__int128>(nanos);
    __int128 ds = tot_ns / 1000000000;
    __int128 rn = tot_ns % 1000000000;
    if (rn < 0) { rn += 1000000000; --ds; }
    return ldt_from_local_epoch_sec(static_cast<__int128>(ldt_to_local_epoch_sec(self)) + ds, static_cast<int32_t>(rn));
}

McjObj* mcj_sys_logger_level(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* vals[7] = {};
    std::call_once(once, []() {
        static const char* const kNames[7] = { "ALL", "TRACE", "DEBUG", "INFO", "WARNING", "ERROR", "OFF" };
        for (int i = 0; i < 7; ++i) {
            auto* e = new McjEnumBase(&MCJ_CLS_java_lang_System_Logger_Level);
            e->enum_name = mcj_str_literal(kNames[i], std::strlen(kNames[i]));
            e->enum_ordinal = i;
            mcj_gc_pin_object(e);
            vals[i] = e;
        }
    });
    return vals[(ord >= 0 && ord < 7) ? ord : 0];
}
McjObj* rt_SystemLoggerLevel_getName(McjObj* self) {
    return static_cast<McjEnumBase*>(mcj_check_null(self))->enum_name;
}
int32_t rt_SystemLoggerLevel_getSeverity(McjObj* self) {
    static const int32_t kSev[7] = { INT32_MIN, 400, 500, 800, 900, 1000, INT32_MAX };
    int32_t ord = static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal;
    return (ord >= 0 && ord < 7) ? kSev[ord] : INT32_MAX;
}
McjObj* rt_SystemLoggerLevel_values() {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_System_Logger_Level, 7);
    McjGcKeep _ka(arr);
    for (int i = 0; i < 7; ++i) arr->elems[i] = mcj_sys_logger_level(i);
    return arr;
}
McjObj* rt_SystemLoggerLevel_valueOf(McjObj* name_obj) {
    std::string s = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    static const char* const kNames[7] = { "ALL", "TRACE", "DEBUG", "INFO", "WARNING", "ERROR", "OFF" };
    for (int i = 0; i < 7; ++i) {
        if (s == kNames[i]) return mcj_sys_logger_level(i);
    }
    mcj_throw_iae(("No enum constant java.lang.System.Logger.Level." + s).c_str());
}

static McjObj* mh_invoke_boxed(McjObj* self, McjObj* arr) {
    mcj_check_null(self);
    McjGcKeep _ks(self); McjGcKeep _ka(arr);
    MhCtorInfo cinfo;
    if (mh_ctor_lookup(self, cinfo)) {
        if (!cinfo.ci || !cinfo.ci->new_instance_fn || !cinfo.m || !cinfo.m->invoke) {
            mcj_throw_uoe("Constructor MethodHandle has no trampoline");
        }
        auto* oa = static_cast<McjObjArray*>(arr);
        int32_t n = oa ? oa->length : 0;
        if (static_cast<size_t>(n) != cinfo.pchars.size()) mcj_throw_iae("wrong number of arguments");
        ensure_class_initialized(cinfo.ci);
        McjObj* inst = cinfo.ci->new_instance_fn();
        McjGcKeep _ki(inst);
        std::vector<McjSlot> slots(static_cast<size_t>(n));
        for (int32_t i = 0; i < n; ++i) {
            McjObj* a = oa->elems[static_cast<size_t>(i)];
            switch (cinfo.pchars[static_cast<size_t>(i)]) {
                case 'Z': slots[static_cast<size_t>(i)].i = a ? rt_Boolean_booleanValue(a) : 0; break;
                case 'B': slots[static_cast<size_t>(i)].i = a ? rt_Number_byteValue(a) : 0; break;
                case 'S': slots[static_cast<size_t>(i)].i = a ? rt_Number_shortValue(a) : 0; break;
                case 'C': slots[static_cast<size_t>(i)].i = a ? rt_Character_charValue(a) : 0; break;
                case 'I': slots[static_cast<size_t>(i)].i = a ? rt_Number_intValue(a) : 0; break;
                case 'J': slots[static_cast<size_t>(i)].j = a ? rt_Number_longValue(a) : 0; break;
                case 'F': slots[static_cast<size_t>(i)].f = a ? rt_Number_floatValue(a) : 0.0f; break;
                case 'D': slots[static_cast<size_t>(i)].d = a ? rt_Number_doubleValue(a) : 0.0; break;
                default:  slots[static_cast<size_t>(i)].r = a; break;
            }
        }
        cinfo.m->invoke(inst, slots.empty() ? nullptr : slots.data(), n);
        return inst;
    }
    return rt_MethodHandle_invokeWithArguments(self, arr);
}
McjObj* rt_MH_invoke_0(McjObj* s) { return mh_invoke_boxed(s, nullptr); }
McjObj* rt_MH_invoke_L(McjObj* s, McjObj* a0) {
    McjGcKeep _ks(s), _k0(a0);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 1);
    arr->elems[0] = a0;
    return mh_invoke_boxed(s, arr);
}
McjObj* rt_MH_invoke_LL(McjObj* s, McjObj* a0, McjObj* a1) {
    McjGcKeep _ks(s), _k0(a0), _k1(a1);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 2);
    arr->elems[0] = a0; arr->elems[1] = a1;
    return mh_invoke_boxed(s, arr);
}
McjObj* rt_MH_invoke_LLL(McjObj* s, McjObj* a0, McjObj* a1, McjObj* a2) {
    McjGcKeep _ks(s), _k0(a0), _k1(a1), _k2(a2);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 3);
    arr->elems[0] = a0; arr->elems[1] = a1; arr->elems[2] = a2;
    return mh_invoke_boxed(s, arr);
}
McjObj* rt_MH_invoke_LLZ(McjObj* s, McjObj* a0, McjObj* a1, int32_t a2) {
    McjGcKeep _ks(s), _k0(a0), _k1(a1);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 3);
    arr->elems[0] = a0; arr->elems[1] = a1; arr->elems[2] = a2 ? mcj_bool_true() : mcj_bool_false();
    return mh_invoke_boxed(s, arr);
}
McjObj* rt_MH_invoke_LLI(McjObj* s, McjObj* a0, McjObj* a1, int32_t a2) {
    McjGcKeep _ks(s), _k0(a0), _k1(a1);
    McjObj* b2 = rt_Integer_valueOf_I(a2);
    McjGcKeep _k2(b2);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 3);
    arr->elems[0] = a0; arr->elems[1] = a1; arr->elems[2] = b2;
    return mh_invoke_boxed(s, arr);
}
McjObj* rt_MH_invoke_LI(McjObj* s, McjObj* a0, int32_t a1) {
    McjGcKeep _ks(s), _k0(a0);
    McjObj* b1 = rt_Integer_valueOf_I(a1);
    McjGcKeep _k1(b1);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 2);
    arr->elems[0] = a0; arr->elems[1] = b1;
    return mh_invoke_boxed(s, arr);
}
McjObj* rt_MH_invoke_LLLL(McjObj* s, McjObj* a0, McjObj* a1, McjObj* a2, McjObj* a3) {
    McjGcKeep _ks(s), _k0(a0), _k1(a1), _k2(a2), _k3(a3);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 4);
    arr->elems[0] = a0; arr->elems[1] = a1; arr->elems[2] = a2; arr->elems[3] = a3;
    return mh_invoke_boxed(s, arr);
}
void rt_MH_invoke_0V(McjObj* s) { (void)rt_MH_invoke_0(s); }
void rt_MH_invoke_LV(McjObj* s, McjObj* a0) { (void)rt_MH_invoke_L(s, a0); }
void rt_MH_invoke_LLV(McjObj* s, McjObj* a0, McjObj* a1) { (void)rt_MH_invoke_LL(s, a0, a1); }
void rt_MH_invoke_LLLV(McjObj* s, McjObj* a0, McjObj* a1, McjObj* a2) { (void)rt_MH_invoke_LLL(s, a0, a1, a2); }
void rt_MH_invoke_LLLLV(McjObj* s, McjObj* a0, McjObj* a1, McjObj* a2, McjObj* a3) { (void)rt_MH_invoke_LLLL(s, a0, a1, a2, a3); }

int32_t rt_Executable_getParameterCount(McjObj* self) {
    mcj_check_null(self);
    McjObj* arr = nullptr;
    if (self->klass == &MCJ_CLS_java_lang_reflect_Constructor) {
        arr = rt_Constructor_getParameterTypes(self);
    } else if (self->klass == &MCJ_CLS_java_lang_reflect_Method) {
        arr = rt_Method_getParameterTypes(self);
    } else {
        mcj_throw_class_cast(self->klass, &MCJ_CLS_java_lang_reflect_Method);
    }
    return static_cast<McjArrayBase*>(arr)->length;
}

} // extern "C"
