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

extern "C" const uint32_t mcj_rt_layout_info[45] = {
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
};

#pragma GCC diagnostic pop
