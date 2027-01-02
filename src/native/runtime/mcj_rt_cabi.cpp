#include "mcj_rt.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <typeinfo>

// Pure LLVM IR C-ABI shims (zero security/OpenSSL dependencies so libcrypto stays lazy-linked).

extern "C" void mcj_map_put_all_noevict(McjObj* self, McjObj* other);

namespace {

inline size_t align_up_8(size_t n) { return (n + 7u) & ~size_t(7u); }

#if MCJ_GC_MODE != 0
// Constant-size-class specialization for plain McjObj subclasses (<= 128 B):
// lets LLVM fold mcj_gc_size_class/div_class to constants, lower the tail
// zero-init to inline stores, and keep mcjc_new_obj_24..128 leaf / spill-free
// by tail-calling the slow slab refill path on TLS miss.
template <size_t kSlot>
[[gnu::noinline, gnu::cold]] McjObj* alloc_plain_obj_sz_slow(const McjClassInfo* ci) {
    constexpr uint32_t kSc = mcj_gc_size_class(kSlot);
    McjGcDeferGuard defer_guard;
    void* mem = mcj_gc_alloc_slow(kSlot);
    auto* obj = ::new (mem) McjObj(ci);
    if constexpr (kSlot > sizeof(McjObj)) {
        std::memset(reinterpret_cast<uint8_t*>(mem) + sizeof(McjObj), 0, kSlot - sizeof(McjObj));
    }
    obj->gc_bits_set_init(MCJ_GC_MANAGED | MCJ_GC_UNSIZED_ALLOC);
    mcj_gc_publish_small_sc(obj, kSc, false);
    return obj;
}

template <size_t kSlot>
inline McjObj* alloc_plain_obj_sz(const McjClassInfo* ci) {
    constexpr uint32_t kSc = mcj_gc_size_class(kSlot);
    static_assert(kMcjGcClassSizes[kSc] == kSlot && kSlot >= sizeof(McjObj) &&
                  kSlot <= kMcjGcMaxSmall,
                  "invalid object size class");
    {
        McjGcDeferGuard defer_guard;
        if (void* mem = mcj_gc_try_alloc_tls_sc(kSc)) [[likely]] {
            auto* obj = ::new (mem) McjObj(ci);
            if constexpr (kSlot > sizeof(McjObj)) {
                std::memset(reinterpret_cast<uint8_t*>(mem) + sizeof(McjObj), 0, kSlot - sizeof(McjObj));
            }
            obj->gc_bits_set_init(MCJ_GC_MANAGED | MCJ_GC_UNSIZED_ALLOC);
            mcj_gc_publish_small_sc(obj, kSc, false);
            return obj;
        }
    }
    return alloc_plain_obj_sz_slow<kSlot>(ci);
}
#else
template <size_t kSlot>
inline McjObj* alloc_plain_obj_sz(const McjClassInfo* ci) {
    static_assert(kSlot >= sizeof(McjObj) && (kSlot % alignof(McjObj)) == 0u,
                  "invalid object size class");
    void* mem = mcj_tlab_alloc(kSlot, 16u);
    auto* obj = ::new (mem) McjObj(ci);
    if constexpr (kSlot > sizeof(McjObj)) {
        std::memset(reinterpret_cast<uint8_t*>(mem) + sizeof(McjObj), 0, kSlot - sizeof(McjObj));
    }
    return obj;
}
#endif

template <typename Base>
McjObj* alloc_subobj_impl(const McjClassInfo* ci, size_t total_size) {
    size_t sz = total_size > sizeof(Base) ? total_size : sizeof(Base);
    if constexpr (alignof(Base) > 8u) {
        sz = (sz + alignof(Base) - 1u) & ~(alignof(Base) - 1u);
    }
#if MCJ_GC_MODE == 0
    constexpr size_t kAlign = alignof(Base) > 16 ? alignof(Base) : 16;
    void* mem = mcj_tlab_alloc(sz, kAlign);
    auto* obj = ::new (mem) Base(ci);
    if (sz > sizeof(Base)) {
        std::memset(reinterpret_cast<uint8_t*>(mem) + sizeof(Base), 0, sz - sizeof(Base));
    }
    return obj;
#else
    McjGcDeferGuard defer_guard;
    const bool is_small = (sz <= kMcjGcMaxSmall);
    uint32_t sc = 0;
    void* mem = nullptr;
    if (is_small) [[likely]] {
        sc = mcj_gc_size_class(sz);
        mem = mcj_gc_alloc_fast_sc(sc, sz);
    } else {
        mem = mcj_gc_alloc_slow(sz);
    }
    Base* obj = nullptr;
    if constexpr (std::is_nothrow_constructible_v<Base, const McjClassInfo*>) {
        obj = ::new (mem) Base(ci);
    } else {
        try {
            obj = ::new (mem) Base(ci);
        } catch (...) {
            mcj_gc_abort_raw(mem, sz);
            throw;
        }
    }
    if (sz > sizeof(Base)) {
        size_t tail = sz - sizeof(Base);
        uint8_t* dst = reinterpret_cast<uint8_t*>(mem) + sizeof(Base);
        if constexpr ((sizeof(Base) & 7u) == 0u) {
            if (tail <= 128u && (tail & 7u) == 0u) [[likely]] {
                for (size_t off = 0; off < tail; off += 8u) {
                    uint64_t zero = 0;
                    std::memcpy(dst + off, &zero, sizeof(zero));
                }
            } else {
                std::memset(dst, 0, tail);
            }
        } else {
            std::memset(dst, 0, tail);
        }
    }
    obj->gc_bits_fetch_or(MCJ_GC_MANAGED | MCJ_GC_UNSIZED_ALLOC, std::memory_order_relaxed);
    bool needs_dtor = !McjGcTrivialPayload<Base>::value;
    if constexpr (McjGcDynamicDtor<Base>::value) {
        needs_dtor = obj->gc_needs_dtor();
    }
    if (is_small) [[likely]] {
        mcj_gc_publish_small_sc(obj, sc, needs_dtor);
    } else {
        mcj_gc_publish_large(obj, sz, needs_dtor);
    }
    return obj;
#endif
}

template <typename Base>
McjObj* clone_subobj_copyable(const McjObj* src) {
    const McjClassInfo* ci = src->klass;
    size_t sz = ci->instance_size > sizeof(Base) ? ci->instance_size : sizeof(Base);
    if constexpr (alignof(Base) > 8u) {
        sz = (sz + alignof(Base) - 1u) & ~(alignof(Base) - 1u);
    }
    const auto* sbase = static_cast<const Base*>(src);
#if MCJ_GC_MODE == 0
    constexpr size_t kAlign = alignof(Base) > 16 ? alignof(Base) : 16;
    void* mem = mcj_tlab_alloc(sz, kAlign);
    auto* obj = ::new (mem) Base(*sbase);
#else
    McjGcDeferGuard defer_guard;
    void* mem = mcj_gc_alloc_fast(sz);
    Base* obj = nullptr;
    try {
        obj = ::new (mem) Base(*sbase);
    } catch (...) {
        mcj_gc_abort_raw(mem, sz);
        throw;
    }
#endif
    if (sz > sizeof(Base)) {
        std::memset(reinterpret_cast<uint8_t*>(mem) + sizeof(Base), 0, sz - sizeof(Base));
    }
    size_t tail_off = align_up_8(sizeof(Base));
    if (sz > tail_off) {
        std::memcpy(reinterpret_cast<uint8_t*>(mem) + tail_off,
                    reinterpret_cast<const uint8_t*>(src) + tail_off,
                    sz - tail_off);
    }
#if MCJ_GC_MODE != 0
    obj->gc_bits_fetch_or(MCJ_GC_MANAGED | MCJ_GC_UNSIZED_ALLOC, std::memory_order_relaxed);
    constexpr bool kNeedsDtor = !std::is_same_v<Base, McjObj>;
    if (sz <= kMcjGcMaxSmall) {
        mcj_gc_publish_small(obj, sz, kNeedsDtor);
    } else {
        mcj_gc_publish_large(obj, sz, kNeedsDtor);
    }
#endif
    return obj;
}

McjObj* clone_subobj_map(const McjObj* src) {
    const McjClassInfo* ci = src->klass;
    size_t sz = ci->instance_size > sizeof(McjMapBase) ? ci->instance_size : sizeof(McjMapBase);
    McjObj* dst = alloc_subobj_impl<McjMapBase>(ci, sz);
    mcj_map_put_all_noevict(dst, const_cast<McjObj*>(src));
    size_t tail_off = align_up_8(sizeof(McjMapBase));
    if (sz > tail_off) {
        std::memcpy(reinterpret_cast<uint8_t*>(dst) + tail_off,
                    reinterpret_cast<const uint8_t*>(src) + tail_off,
                    sz - tail_off);
    }
    return dst;
}

} // namespace

extern "C" {

// Lifecycle & metadata
void mcjc_rt_init(int32_t argc, char** argv) { mcj_rt_init(static_cast<int>(argc), argv); }
void mcjc_rt_shutdown() { mcj_rt_shutdown(); }
McjObj* mcjc_make_main_args(int32_t argc, char** argv) { return mcj_make_main_args(static_cast<int>(argc), argv); }
void mcjc_print_uncaught_exception(McjObj* ex) { mcj_print_uncaught_exception(ex); }
void mcjc_register_class(const McjClassInfo* ci) { mcj_register_class(ci); }
void mcjc_register_static_root(McjObj** root_ptr) { mcj_register_static_root(root_ptr); }
void mcjc_register_resources(const McjResourceEntry* entries, size_t count) { mcj_register_resources(entries, count); }
void mcjc_register_inherited_annotation(const McjClassInfo* ann_type) { mcj_register_inherited_annotation(ann_type); }
const void* mcjc_mcjobj_ptr_typeinfo() { return &typeid(McjObj*); }

// Alloc / Clone
McjObj* mcjc_new_obj_24(const McjClassInfo* ci) { return alloc_plain_obj_sz<24>(ci); }
McjObj* mcjc_new_obj_32(const McjClassInfo* ci) { return alloc_plain_obj_sz<32>(ci); }
McjObj* mcjc_new_obj_40(const McjClassInfo* ci) { return alloc_plain_obj_sz<40>(ci); }
McjObj* mcjc_new_obj_48(const McjClassInfo* ci) { return alloc_plain_obj_sz<48>(ci); }
McjObj* mcjc_new_obj_56(const McjClassInfo* ci) { return alloc_plain_obj_sz<56>(ci); }
McjObj* mcjc_new_obj_64(const McjClassInfo* ci) { return alloc_plain_obj_sz<64>(ci); }
McjObj* mcjc_new_obj_80(const McjClassInfo* ci) { return alloc_plain_obj_sz<80>(ci); }
McjObj* mcjc_new_obj_96(const McjClassInfo* ci) { return alloc_plain_obj_sz<96>(ci); }
McjObj* mcjc_new_obj_112(const McjClassInfo* ci) { return alloc_plain_obj_sz<112>(ci); }
McjObj* mcjc_new_obj_128(const McjClassInfo* ci) { return alloc_plain_obj_sz<128>(ci); }

[[gnu::noinline, gnu::cold]] static McjObj* new_subobj_large_slow(const McjClassInfo* ci, size_t total_size) {
    return alloc_subobj_impl<McjObj>(ci, total_size);
}

[[gnu::noinline, gnu::cold]] static McjObj* new_subobj_kind_slow(
    const McjClassInfo* ci, int32_t base_kind, size_t total_size) {
    switch (base_kind) {
#ifdef MCJ_PLUGIN_HOST
        case MCJ_BASE_URL_LOADER:           return alloc_subobj_impl<McjUrlClassLoaderObj>(ci, total_size);
#endif
        case MCJ_BASE_OBJ:                  return alloc_subobj_impl<McjObj>(ci, total_size);
        case MCJ_BASE_THROWABLE:            return alloc_subobj_impl<McjThrowable>(ci, total_size);
        case MCJ_BASE_ENUM:                 return alloc_subobj_impl<McjEnumBase>(ci, total_size);
        case MCJ_BASE_NUMBER:               return alloc_subobj_impl<McjNumber>(ci, total_size);
        case MCJ_BASE_INPUT_STREAM:         return alloc_subobj_impl<McjInputStream>(ci, total_size);
        case MCJ_BASE_FILTER_INPUT_STREAM:  return alloc_subobj_impl<McjFilterInputStream>(ci, total_size);
        case MCJ_BASE_OUTPUT_STREAM:        return alloc_subobj_impl<McjOutputStream>(ci, total_size);
        case MCJ_BASE_FILTER_OUTPUT_STREAM: return alloc_subobj_impl<McjFilterOutputStream>(ci, total_size);
        case MCJ_BASE_DATA_OUTPUT_STREAM:   return alloc_subobj_impl<McjDataOutputStream>(ci, total_size);
        case MCJ_BASE_PRINT_STREAM:         return alloc_subobj_impl<McjPrintStream>(ci, total_size);
        case MCJ_BASE_READER:               return alloc_subobj_impl<McjReader>(ci, total_size);
        case MCJ_BASE_WRITER:               return alloc_subobj_impl<McjWriter>(ci, total_size);
        case MCJ_BASE_RANDOM:               return alloc_subobj_impl<McjRandom>(ci, total_size);
        case MCJ_BASE_LIST:                 return alloc_subobj_impl<McjListBase>(ci, total_size);
        case MCJ_BASE_SET:                  return alloc_subobj_impl<McjSetBase>(ci, total_size);
        case MCJ_BASE_MAP:                  return alloc_subobj_impl<McjMapBase>(ci, total_size);
        case MCJ_BASE_THREAD:               return alloc_subobj_impl<McjThread>(ci, total_size);
        case MCJ_BASE_REF:                     return alloc_subobj_impl<McjRefObj>(ci, total_size);
        case MCJ_BASE_BYTEARRAY_INPUT_STREAM:  return alloc_subobj_impl<McjByteArrayIS>(ci, total_size);
        case MCJ_BASE_BYTEARRAY_OUTPUT_STREAM: return alloc_subobj_impl<McjByteArrayOS>(ci, total_size);
        case MCJ_BASE_MAP_ENTRY:               return alloc_subobj_impl<McjMapEntryObj>(ci, total_size);
        case MCJ_BASE_THREAD_LOCAL:            return alloc_subobj_impl<McjThreadLocalObj>(ci, total_size);
        case MCJ_BASE_ATOMIC_REF:              return alloc_subobj_impl<McjAtomicRefObj>(ci, total_size);
        case MCJ_BASE_REENTRANT_LOCK:          return alloc_subobj_impl<McjReentrantLockObj>(ci, total_size);
        case MCJ_BASE_EXECUTOR:                return alloc_subobj_impl<McjExecutorObj>(ci, total_size);
        case MCJ_BASE_FUTURE_TASK:             return alloc_subobj_impl<McjFutureTaskObj>(ci, total_size);
        default:                               return alloc_subobj_impl<McjObj>(ci, total_size);
    }
}

McjObj* mcjc_new_subobj(const McjClassInfo* ci, int32_t base_kind, size_t total_size) {
    if (base_kind != MCJ_BASE_OBJ) [[unlikely]] {
        return new_subobj_kind_slow(ci, base_kind, total_size);
    }
#if MCJ_GC_MODE != 0
    if (total_size <= 128u) [[likely]] {
        using NewObjFn = McjObj* (*)(const McjClassInfo*);
        static constexpr NewObjFn kPlainNewObj[10] = {
            mcjc_new_obj_24,  mcjc_new_obj_32, mcjc_new_obj_40, mcjc_new_obj_48, mcjc_new_obj_56,
            mcjc_new_obj_64,  mcjc_new_obj_80, mcjc_new_obj_96, mcjc_new_obj_112, mcjc_new_obj_128,
        };
        static_assert(mcj_gc_size_class(128u) == 9u, "plain new-obj table size mismatch");
        return kPlainNewObj[mcj_gc_size_class(total_size)](ci);
    }
#endif
    return new_subobj_large_slow(ci, total_size);
}

McjObj* mcjc_clone_subobj(const McjObj* src) {
    mcj_check_null(src);
    const McjClassInfo* ci = src->klass;
    int32_t bk = (ci && ci->hooks) ? ci->hooks->base_kind : MCJ_BASE_OBJ;
    switch (bk) {
        case MCJ_BASE_OBJ:                  return clone_subobj_copyable<McjObj>(src);
        case MCJ_BASE_THROWABLE:            return clone_subobj_copyable<McjThrowable>(src);
        case MCJ_BASE_ENUM:                 return clone_subobj_copyable<McjEnumBase>(src);
        case MCJ_BASE_NUMBER:               return clone_subobj_copyable<McjNumber>(src);
        case MCJ_BASE_INPUT_STREAM:            return clone_subobj_copyable<McjInputStream>(src);
        case MCJ_BASE_BYTEARRAY_INPUT_STREAM:  return clone_subobj_copyable<McjByteArrayIS>(src);
        case MCJ_BASE_FILTER_INPUT_STREAM:     return clone_subobj_copyable<McjFilterInputStream>(src);
        case MCJ_BASE_OUTPUT_STREAM:           return clone_subobj_copyable<McjOutputStream>(src);
        case MCJ_BASE_BYTEARRAY_OUTPUT_STREAM: return clone_subobj_copyable<McjByteArrayOS>(src);
        case MCJ_BASE_FILTER_OUTPUT_STREAM: return clone_subobj_copyable<McjFilterOutputStream>(src);
        case MCJ_BASE_DATA_OUTPUT_STREAM:   return clone_subobj_copyable<McjDataOutputStream>(src);
        case MCJ_BASE_PRINT_STREAM:         return clone_subobj_copyable<McjPrintStream>(src);
        case MCJ_BASE_READER:               return clone_subobj_copyable<McjReader>(src);
        case MCJ_BASE_WRITER:               return clone_subobj_copyable<McjWriter>(src);
        case MCJ_BASE_LIST:                 return clone_subobj_copyable<McjListBase>(src);
        case MCJ_BASE_SET:                  return clone_subobj_copyable<McjSetBase>(src);
        case MCJ_BASE_MAP:                  return clone_subobj_map(src);
        case MCJ_BASE_MAP_ENTRY:            return clone_subobj_copyable<McjMapEntryObj>(src);
        case MCJ_BASE_RANDOM:
        case MCJ_BASE_THREAD:
        case MCJ_BASE_REF:
        case MCJ_BASE_THREAD_LOCAL:
        case MCJ_BASE_ATOMIC_REF:
        case MCJ_BASE_REENTRANT_LOCK:
        case MCJ_BASE_EXECUTOR:
        case MCJ_BASE_FUTURE_TASK:
        default:
            mcj_throw_clone_not_supported(ci ? ci->dot_name : nullptr);
    }
}

// Stack frames
void mcjc_frame_push(McjStackFrame* f, const McjMethodMeta* meta, const int32_t* pc) {
    ::new (f) McjStackFrame(meta, pc);
}
void mcjc_frame_pop(McjStackFrame* f) { f->~McjStackFrame(); }
void mcjc_register_unwind_table(const McjUnwindEntry* entries, size_t count) {
    mcj_register_unwind_table(entries, count);
}
void mcjc_stack_check(const void* sp) {
    if (__builtin_expect(reinterpret_cast<uintptr_t>(sp) < mcj_tl_stack_limit, 0)) {
        mcj_stack_check_slow(sp);
    }
}

// Clinit & Monitors
void mcjc_clinit_exec(McjClinitState* st, const McjClassInfo* ci, void (*body)()) {
    mcj_clinit_exec(st, ci, body);
}
void mcjc_clinit_exec_slow(McjClinitState* st, const McjClassInfo* ci, void (*body)()) {
    mcj_clinit_exec_slow(st, ci, body);
}
void mcjc_monitorenter(McjObj* obj) { mcj_monitorenter(obj); }
void mcjc_monitorexit(McjObj* obj) { mcj_monitorexit(obj); }

// Throws
void mcjc_throw(McjObj* ex) { mcj_throw(ex); }
void mcjc_throw_npe(const char* detail) { mcj_throw_npe(detail); }
void mcjc_throw_arith(const char* detail) { mcj_throw_arith(detail ? detail : "/ by zero"); }
void mcjc_throw_class_cast(const char* detail) {
    McjObj* ex = mcj_new_ClassCastException();
    if (detail) rt_Throwable_init_S(ex, mcj_str_from_utf8(detail));
    else rt_Throwable_init(ex);
    mcj_throw(ex);
}
void mcjc_throw_abstract_method(const char* detail) { mcj_throw_abstract_method(detail); }
void mcjc_throw_no_such_method(const char* detail) { mcj_throw_no_such_method(detail); }
void mcjc_throw_icce(const char* detail) { mcj_throw_icce(detail); }
void mcjc_throw_unsatisfied_link(const char* detail) { mcj_throw_unsatisfied_link(detail); }
void mcjc_throw_clone_not_supported(const char* detail) { mcj_throw_clone_not_supported(detail); }
void mcjc_throw_aioobe(int32_t idx, int32_t len) { mcj_throw_aioobe(idx, len); }
void mcjc_throw_negative_array_size(int32_t size) { mcj_throw_neg_array_size(size); }

// Type / Reflect / Indy
int32_t mcjc_instanceof(McjObj* obj, const McjClassInfo* ci) {
    if (__builtin_expect(!obj, 0)) return 0;
    if (__builtin_expect(obj->klass == ci, 1)) return 1;
    return mcj_instanceof(obj, ci);
}
McjObj* mcjc_checkcast(McjObj* obj, const McjClassInfo* ci) {
    if (__builtin_expect(!obj || obj->klass == ci, 1)) return obj;
    return mcj_checkcast(obj, ci);
}
McjObj* mcjc_get_class_obj(const McjClassInfo* ci) { return mcj_get_class_obj(ci); }
const McjClassInfo* mcjc_array_class(const McjClassInfo* comp) { return mcj_array_class(comp); }
const McjClassInfo* mcjc_find_class_info(const char* internal_name) { return mcj_find_class_info(internal_name); }
McjObj* mcjc_make_method_type(const char* desc) { return mcj_make_method_type(desc); }
McjObj* mcjc_make_method_handle(uint8_t ref_kind, const char* owner, const char* name,
                                const char* desc, McjTrampolineFn fn) {
    return mcj_make_method_handle(ref_kind, owner, name, desc, fn);
}

// Strings
McjObj* mcjc_str_literal(const char* mutf8, size_t len) { return mcj_str_literal(mutf8, len); }
McjObj* mcjc_str_concat(McjObj* const* parts, int32_t n) {
    return mcj_str_concat(reinterpret_cast<McjString* const*>(parts), n);
}
McjObj* mcjc_val_str_i(int32_t v) { return mcj_val_str_i(v); }
McjObj* mcjc_val_str_j(int64_t v) { return mcj_val_str_j(v); }
McjObj* mcjc_val_str_f(float v) { return mcj_val_str_f(v); }
McjObj* mcjc_val_str_d(double v) { return mcj_val_str_d(v); }
McjObj* mcjc_val_str_z(int32_t v) { return mcj_val_str_z(v); }
McjObj* mcjc_val_str_c(int32_t v) { return mcj_val_str_c(v); }
McjObj* mcjc_val_str_b(int32_t v) { return mcj_val_str_b(v); }
McjObj* mcjc_val_str_s(int32_t v) { return mcj_val_str_s(v); }
McjObj* mcjc_val_str_r(McjObj* o) { return mcj_val_str_r(o); }

// Arrays
McjObj* mcjc_new_prim_array(uint8_t atype, int32_t len) { return mcj_new_prim_array(atype, len); }
McjObj* mcjc_new_obj_array(const McjClassInfo* comp, int32_t len) { return mcj_new_obj_array(comp, len); }
McjObj* mcjc_multianewarray(const McjClassInfo* arr_cls, const int32_t* dims, int32_t ndims) {
    return mcj_multianewarray(arr_cls, dims, ndims);
}
int32_t mcjc_array_length(McjObj* arr) { return mcj_array_length(arr); }
McjObj* mcjc_array_clone(McjObj* arr) { return mcj_array_clone(arr); }
int32_t mcjc_iaload(McjObj* arr, int32_t idx) { return mcj_iaload(arr, idx); }
int64_t mcjc_laload(McjObj* arr, int32_t idx) { return mcj_laload(arr, idx); }
float mcjc_faload(McjObj* arr, int32_t idx) { return mcj_faload(arr, idx); }
double mcjc_daload(McjObj* arr, int32_t idx) { return mcj_daload(arr, idx); }
McjObj* mcjc_aaload(McjObj* arr, int32_t idx) { return mcj_aaload(arr, idx); }
int32_t mcjc_baload(McjObj* arr, int32_t idx) { return mcj_baload(arr, idx); }
int32_t mcjc_caload(McjObj* arr, int32_t idx) { return mcj_caload(arr, idx); }
int32_t mcjc_saload(McjObj* arr, int32_t idx) { return mcj_saload(arr, idx); }
void mcjc_iastore(McjObj* arr, int32_t idx, int32_t val) { mcj_iastore(arr, idx, val); }
void mcjc_lastore(McjObj* arr, int32_t idx, int64_t val) { mcj_lastore(arr, idx, val); }
void mcjc_fastore(McjObj* arr, int32_t idx, float val) { mcj_fastore(arr, idx, val); }
void mcjc_dastore(McjObj* arr, int32_t idx, double val) { mcj_dastore(arr, idx, val); }
void mcjc_aastore(McjObj* arr, int32_t idx, McjObj* val) { mcj_aastore(arr, idx, val); }
void mcjc_bastore(McjObj* arr, int32_t idx, int32_t val) { mcj_bastore(arr, idx, val); }
void mcjc_castore(McjObj* arr, int32_t idx, int32_t val) { mcj_castore(arr, idx, val); }
void mcjc_sastore(McjObj* arr, int32_t idx, int32_t val) { mcj_sastore(arr, idx, val); }

// Box / Unbox / Util
McjObj* mcjc_box_bool(int32_t v) { return rt_Boolean_valueOf_Z(v); }
McjObj* mcjc_box_byte(int32_t v) { return rt_Byte_valueOf_B(v); }
McjObj* mcjc_box_char(int32_t v) { return rt_Character_valueOf(v); }
McjObj* mcjc_box_short(int32_t v) { return rt_Short_valueOf_S(v); }
McjObj* mcjc_box_int(int32_t v) { return rt_Integer_valueOf_I(v); }
McjObj* mcjc_box_long(int64_t v) { return rt_Long_valueOf_J(v); }
McjObj* mcjc_box_float(float v) { return rt_Float_valueOf_F(v); }
McjObj* mcjc_box_double(double v) { return rt_Double_valueOf_D(v); }
int32_t mcjc_unbox_bool(McjObj* o) { return rt_Boolean_booleanValue(o); }
int32_t mcjc_unbox_byte(McjObj* o) { return rt_Number_byteValue(o); }
int32_t mcjc_unbox_char(McjObj* o) { return rt_Character_charValue(o); }
int32_t mcjc_unbox_short(McjObj* o) { return rt_Number_shortValue(o); }
int32_t mcjc_unbox_int(McjObj* o) { return rt_Number_intValue(o); }
int64_t mcjc_unbox_long(McjObj* o) { return rt_Number_longValue(o); }
float mcjc_unbox_float(McjObj* o) { return rt_Number_floatValue(o); }
double mcjc_unbox_double(McjObj* o) { return rt_Number_doubleValue(o); }
int32_t mcjc_Objects_equals(McjObj* a, McjObj* b) { return rt_Objects_equals(a, b); }
int32_t mcjc_Objects_hashCode(McjObj* o) { return rt_Objects_hashCode(o); }
float mcjc_frem(float a, float b) { return mcj_frem(a, b); }
double mcjc_drem(double a, double b) { return mcj_drem(a, b); }

// Object virtual dispatch vs non-recursing java.lang.Object default calls (for invokespecial super.*)
McjObj* mcjc_obj_virt_toString(McjObj* o) { return mcj_check_null(o)->j_toString(); }
int32_t mcjc_obj_virt_equals(McjObj* a, McjObj* b) { return mcj_check_null(a)->j_equals(b) ? 1 : 0; }
int32_t mcjc_obj_virt_hashCode(McjObj* o) { return mcj_check_null(o)->j_hashCode(); }
McjObj* mcjc_obj_virt_clone(McjObj* o) { return mcj_check_null(o)->j_clone(); }

McjObj* mcjc_obj_base_toString(McjObj* o) {
    mcj_check_null(o);
    const char* cname = (o->klass && o->klass->dot_name) ? o->klass->dot_name : "java.lang.Object";
    uint32_t h = static_cast<uint32_t>(o->j_hashCode());
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s@%x", cname, h);
    return mcj_str_from_utf8(buf);
}
int32_t mcjc_obj_base_equals(McjObj* a, McjObj* b) {
    mcj_check_null(a);
    return a == b ? 1 : 0;
}
int32_t mcjc_obj_base_hashCode(McjObj* o) {
    mcj_check_null(o);
    return static_cast<int32_t>(mcj_identity_hash_ptr(o));
}
McjObj* mcjc_obj_base_clone(McjObj* o) {
    mcj_check_null(o);
    if (!o->klass || !mcj_is_assignable_from(&MCJ_CLS_java_lang_Cloneable, o->klass)) {
        mcj_throw_clone_not_supported(o->klass ? o->klass->dot_name : nullptr);
    }
    if (o->klass->clone_fn) return o->klass->clone_fn(o);
    if (o->klass->hooks) return mcjc_clone_subobj(o);
    mcj_throw_clone_not_supported(o->klass->dot_name);
}

} // extern "C"
