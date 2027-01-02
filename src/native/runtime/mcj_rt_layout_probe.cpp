#include "mcj_rt.h"

#include <cstddef>
#include <cstdint>

// Target-ABI layout probe compiled with `<target-clang++> -std=c++20 -O1 -S -emit-llvm`
// (works for both host x86_64 and cross-compiled NDK aarch64 without running target code).
// Excluded from libmcj_rt.a by `*_probe.cpp` suffix (and safe even if compiled standalone).

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"

namespace {
constexpr uint32_t ru8(size_t n) { return static_cast<uint32_t>((n + 7u) & ~size_t(7u)); }
} // namespace

static_assert(alignof(McjObj) <= 16);
static_assert(alignof(McjThrowable) <= 16);
static_assert(alignof(McjEnumBase) <= 16);
static_assert(alignof(McjNumber) <= 16);
static_assert(alignof(McjInputStream) <= 16);
static_assert(alignof(McjFilterInputStream) <= 16);
static_assert(alignof(McjOutputStream) <= 16);
static_assert(alignof(McjFilterOutputStream) <= 16);
static_assert(alignof(McjDataOutputStream) <= 16);
static_assert(alignof(McjPrintStream) <= 16);
static_assert(alignof(McjReader) <= 16);
static_assert(alignof(McjWriter) <= 16);
static_assert(alignof(McjRandom) <= 16);
static_assert(alignof(McjListBase) <= 16);
static_assert(alignof(McjSetBase) <= 16);
static_assert(alignof(McjMapBase) <= 16);
static_assert(alignof(McjThread) <= 16);
static_assert(alignof(McjRefObj) <= 16);
static_assert(alignof(McjByteArrayIS) <= 16);
static_assert(alignof(McjByteArrayOS) <= 16);
static_assert(alignof(McjExecutorObj) <= 16);
static_assert(alignof(McjFutureTaskObj) <= 16);
static_assert(offsetof(McjByteArrayIS, buf) == sizeof(McjInputStream));
static_assert(offsetof(McjByteArrayIS, pos) == offsetof(McjByteArrayIS, buf) + sizeof(McjByteArray*));
static_assert(offsetof(McjByteArrayIS, mark_pos) == offsetof(McjByteArrayIS, pos) + sizeof(int32_t));
static_assert(offsetof(McjByteArrayIS, count) == offsetof(McjByteArrayIS, mark_pos) + sizeof(int32_t));
static_assert(sizeof(McjByteArrayIS) == sizeof(McjInputStream) + 24);
static_assert(offsetof(McjByteArrayOS, buf) == sizeof(McjOutputStream));
static_assert(offsetof(McjByteArrayOS, count) == offsetof(McjByteArrayOS, buf) + sizeof(McjByteArray*));
static_assert(sizeof(McjByteArrayOS) == sizeof(McjOutputStream) + 16);

static_assert(sizeof(McjSlot) == 8);
static_assert(sizeof(void*) == 8);
static_assert(sizeof(McjObjHooks) == 384);
static_assert(offsetof(McjObjHooks, ref_offsets) == 8);
static_assert(offsetof(McjObjHooks, j_toString) == 16);
static_assert(offsetof(McjObjHooks, rnd_next) == 47 * 8);
static_assert(offsetof(McjClassInfo, hooks) == offsetof(McjClassInfo, java_class_obj) + sizeof(McjClass*));
static_assert(offsetof(McjClassInfo, hooks) + sizeof(const McjObjHooks*) == sizeof(McjClassInfo));
static_assert(offsetof(McjFieldInfo, offset) == 24);
static_assert(offsetof(McjMethodInfo, invoke) == 24);
static_assert(alignof(McjObjArray) <= 16);
static_assert(sizeof(McjBoolArray) == sizeof(McjIntArray));
static_assert(sizeof(McjByteArray) == sizeof(McjIntArray));
static_assert(sizeof(McjCharArray) == sizeof(McjIntArray));
static_assert(sizeof(McjShortArray) == sizeof(McjIntArray));
static_assert(sizeof(McjLongArray) == sizeof(McjIntArray));
static_assert(sizeof(McjFloatArray) == sizeof(McjIntArray));
static_assert(sizeof(McjDoubleArray) == sizeof(McjIntArray));
static_assert(offsetof(McjObjArray, elems) == offsetof(McjIntArray, elems));
static_assert(offsetof(McjArrayStorage<int32_t>, ptr) == 0);
static_assert(offsetof(McjArrayStorage<int32_t>, count) == 8);
static_assert(offsetof(McjArrayStorage<McjObj*>, ptr) == 0);
static_assert(offsetof(McjArrayStorage<McjObj*>, count) == 8);

static_assert(sizeof(McjObj) == 24u);
static_assert(offsetof(McjObj, klass) == 8u);
static_assert(offsetof(McjObj, monitor_bits) == 16u);
static_assert(sizeof(decltype(McjObj::monitor_bits)) == sizeof(uint64_t));
#if MCJ_GC_MODE != 0
static_assert(alignof(McjGcTlsFast) == 8u);
static_assert(sizeof(McjGcTlsFast::defer_depth) == 4u);
static_assert(sizeof(McjGcTlsFast::bump_cur[0]) == sizeof(void*));
static_assert(sizeof(McjGcTlsFast::bump_end[0]) == sizeof(void*));
static_assert(sizeof(McjGcTlsFast::free_head[0]) == sizeof(void*));
static_assert((offsetof(McjGcTlsFast, defer_depth) & 3u) == 0u);
static_assert((offsetof(McjGcTlsFast, bump_cur) & 7u) == 0u);
static_assert((offsetof(McjGcTlsFast, bump_end) & 7u) == 0u);
static_assert((offsetof(McjGcTlsFast, free_head) & 7u) == 0u);
static_assert(kMcjGcSlabSize >= 4096u && kMcjGcSlabSize < 0x80000000u &&
              (kMcjGcSlabSize & (kMcjGcSlabSize - 1u)) == 0u);
static_assert(kMcjGcSlabDataOff < kMcjGcSlabSize && (kMcjGcSlabDataOff & 7u) == 0u);
static_assert(kMcjGcAllocBitsOff < kMcjGcSlabDataOff && (kMcjGcAllocBitsOff & 7u) == 0u);
static_assert(mcj_gc_size_class(24u) == 0u && kMcjGcClassSizes[0] == 24u);
static_assert(mcj_gc_size_class(32u) == 1u && kMcjGcClassSizes[1] == 32u);
static_assert(mcj_gc_size_class(40u) == 2u && kMcjGcClassSizes[2] == 40u);
static_assert(mcj_gc_size_class(48u) == 3u && kMcjGcClassSizes[3] == 48u);
static_assert(kMcjGcClassRecips[0] < 0x80000000u && kMcjGcClassRecips[1] < 0x80000000u &&
              kMcjGcClassRecips[2] < 0x80000000u && kMcjGcClassRecips[3] < 0x80000000u);
static_assert(((MCJ_GC_MANAGED | MCJ_GC_UNSIZED_ALLOC) & McjObj::kGcBitsMask) == 9u);
#else
static_assert(alignof(McjTlab) == 8u);
static_assert(sizeof(McjTlab::cur) == sizeof(void*));
static_assert(sizeof(McjTlab::end) == sizeof(void*));
static_assert((offsetof(McjTlab, cur) & 7u) == 0u);
static_assert((offsetof(McjTlab, end) & 7u) == 0u);
#endif

extern "C" const uint32_t mcj_rt_layout_info[71] = {
    ru8(sizeof(McjObj)),                  // [0]  MCJ_BASE_OBJ
    ru8(sizeof(McjThrowable)),            // [1]  MCJ_BASE_THROWABLE
    ru8(sizeof(McjEnumBase)),             // [2]  MCJ_BASE_ENUM
    ru8(sizeof(McjNumber)),               // [3]  MCJ_BASE_NUMBER
    ru8(sizeof(McjInputStream)),          // [4]  MCJ_BASE_INPUT_STREAM
    ru8(sizeof(McjFilterInputStream)),    // [5]  MCJ_BASE_FILTER_INPUT_STREAM
    ru8(sizeof(McjOutputStream)),         // [6]  MCJ_BASE_OUTPUT_STREAM
    ru8(sizeof(McjFilterOutputStream)),   // [7]  MCJ_BASE_FILTER_OUTPUT_STREAM
    ru8(sizeof(McjDataOutputStream)),     // [8]  MCJ_BASE_DATA_OUTPUT_STREAM
    ru8(sizeof(McjPrintStream)),          // [9]  MCJ_BASE_PRINT_STREAM
    ru8(sizeof(McjReader)),               // [10] MCJ_BASE_READER
    ru8(sizeof(McjWriter)),               // [11] MCJ_BASE_WRITER
    ru8(sizeof(McjRandom)),               // [12] MCJ_BASE_RANDOM
    ru8(sizeof(McjListBase)),             // [13] MCJ_BASE_LIST
    ru8(sizeof(McjSetBase)),              // [14] MCJ_BASE_SET
    ru8(sizeof(McjMapBase)),              // [15] MCJ_BASE_MAP
    ru8(sizeof(McjThread)),               // [16] MCJ_BASE_THREAD
    static_cast<uint32_t>(offsetof(McjObj, klass)),            // [17]
    static_cast<uint32_t>(offsetof(McjClassInfo, cls_id)),     // [18]
    static_cast<uint32_t>(offsetof(McjClassInfo, array_dims)), // [19]
    static_cast<uint32_t>(sizeof(McjClassInfo)),               // [20]
    static_cast<uint32_t>(sizeof(McjObjHooks)),                // [21]
    static_cast<uint32_t>(sizeof(McjFieldInfo)),               // [22]
    static_cast<uint32_t>(sizeof(McjMethodInfo)),              // [23]
    static_cast<uint32_t>(sizeof(McjClinitState)),             // [24]
    static_cast<uint32_t>(offsetof(McjClinitState, state)),    // [25]
    static_cast<uint32_t>(sizeof(McjStackFrame)),              // [26]
    static_cast<uint32_t>(sizeof(McjResourceEntry)),           // [27]
    static_cast<uint32_t>(sizeof(McjMethodMeta)),              // [28]
    static_cast<uint32_t>(sizeof(McjLineEntry)),               // [29]
#ifdef MCJ_PLUGIN_HOST
    ru8(sizeof(McjUrlClassLoaderObj)),                        // [30] MCJ_BASE_URL_LOADER
#else
    0,
#endif
    ru8(sizeof(McjRefObj)),                                   // [31] MCJ_BASE_REF
    ru8(sizeof(McjByteArrayIS)),                              // [32] MCJ_BASE_BYTEARRAY_INPUT_STREAM
    ru8(sizeof(McjByteArrayOS)),                              // [33] MCJ_BASE_BYTEARRAY_OUTPUT_STREAM
    ru8(sizeof(McjMapEntryObj)),                              // [34] MCJ_BASE_MAP_ENTRY
    ru8(sizeof(McjThreadLocalObj)),                           // [35] MCJ_BASE_THREAD_LOCAL
    ru8(sizeof(McjAtomicRefObj)),                             // [36] MCJ_BASE_ATOMIC_REF
    ru8(sizeof(McjReentrantLockObj)),                         // [37] MCJ_BASE_REENTRANT_LOCK
    ru8(sizeof(McjExecutorObj)),                              // [38] MCJ_BASE_EXECUTOR
    ru8(sizeof(McjObjArray)),                                 // [39] McjObjArray header size
    ru8(sizeof(McjIntArray)),                                 // [40] McjPrimArray<T> header size
    static_cast<uint32_t>(offsetof(McjArrayBase, length)),    // [41]
    static_cast<uint32_t>(offsetof(McjObjArray, elems)),      // [42] elems.ptr (elems.count is +8)
    static_cast<uint32_t>(offsetof(McjObj, monitor_bits)),    // [43]
    ru8(sizeof(McjFutureTaskObj)),                            // [44] MCJ_BASE_FUTURE_TASK
#if MCJ_GC_MODE != 0
    1u,                                                       // [45] gc_mode (stw)
    static_cast<uint32_t>(sizeof(McjGcTlsFast)),              // [46] gc_tls_size
    static_cast<uint32_t>(offsetof(McjGcTlsFast, defer_depth)), // [47] off_gc_defer_depth
    static_cast<uint32_t>(offsetof(McjGcTlsFast, bump_cur)),  // [48] off_gc_bump_cur
    static_cast<uint32_t>(offsetof(McjGcTlsFast, bump_end)),  // [49] off_gc_bump_end
    static_cast<uint32_t>(offsetof(McjGcTlsFast, free_head)), // [50] off_gc_free_head
    static_cast<uint32_t>(sizeof(void*)),                     // [51] gc_tls_elem_stride
    static_cast<uint32_t>(kMcjGcSlabSize),                    // [52] gc_slab_size
    static_cast<uint32_t>(kMcjGcSlabDataOff),                 // [53] gc_slab_data_off
    static_cast<uint32_t>(kMcjGcAllocBitsOff),                // [54] gc_alloc_bits_off
    mcj_gc_size_class(24u),                                   // [55] gc_sc_idx[0]
    mcj_gc_size_class(32u),                                   // [56] gc_sc_idx[1]
    mcj_gc_size_class(40u),                                   // [57] gc_sc_idx[2]
    mcj_gc_size_class(48u),                                   // [58] gc_sc_idx[3]
    static_cast<uint32_t>(kMcjGcClassSizes[0]),               // [59] gc_sc_size[0]
    static_cast<uint32_t>(kMcjGcClassSizes[1]),               // [60] gc_sc_size[1]
    static_cast<uint32_t>(kMcjGcClassSizes[2]),               // [61] gc_sc_size[2]
    static_cast<uint32_t>(kMcjGcClassSizes[3]),               // [62] gc_sc_size[3]
    kMcjGcClassRecips[0],                                     // [63] gc_sc_recip[0]
    kMcjGcClassRecips[1],                                     // [64] gc_sc_recip[1]
    kMcjGcClassRecips[2],                                     // [65] gc_sc_recip[2]
    kMcjGcClassRecips[3],                                     // [66] gc_sc_recip[3]
    static_cast<uint32_t>((MCJ_GC_MANAGED | MCJ_GC_UNSIZED_ALLOC) & McjObj::kGcBitsMask), // [67] gc_monitor_bits_init
    0u,                                                       // [68] tlab_size
    0u,                                                       // [69] off_tlab_cur
    0u,                                                       // [70] off_tlab_end
#else
    0u,                                                       // [45] gc_mode (none)
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,                       // [46..54] STW GC unused
    0u, 0u, 0u, 0u,                                           // [55..58] gc_sc_idx unused
    24u, 32u, 40u, 48u,                                       // [59..62] gc_sc_size
    0u, 0u, 0u, 0u,                                           // [63..66] gc_sc_recip unused
    0u,                                                       // [67] gc_monitor_bits_init
    static_cast<uint32_t>(sizeof(McjTlab)),                   // [68] tlab_size
    static_cast<uint32_t>(offsetof(McjTlab, cur)),            // [69] off_tlab_cur
    static_cast<uint32_t>(offsetof(McjTlab, end)),            // [70] off_tlab_end
#endif
};

#pragma GCC diagnostic pop
