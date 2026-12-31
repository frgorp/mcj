#include "mcj_rt.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>
#include <unordered_set>

// ===========================================================================
// 1. Array Allocation, Cloning & Checked Element Access
// ===========================================================================
void McjObjArray::mcj_trace(McjGcVisitor& v) {
    for (McjObj* e : elems) v.visit(e);
}

McjObj* McjArrayBase::j_clone() {
    return mcj_array_clone(this);
}

McjObj* mcj_new_prim_array(uint8_t atype, int32_t len) {
    if (len < 0) [[unlikely]] mcj_throw_neg_array_size(len);
    size_t n = static_cast<size_t>(len);
    switch (atype) {
        case 4:  { if (n >= 4096u) mcj_gc_record_external_bytes(n); return mcj_alloc<McjBoolArray>(&MCJ_CLS_ARR_Z, len); }
        case 5:  { if (n >= 2048u) mcj_gc_record_external_bytes(n * 2u); return mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, len); }
        case 6:  { if (n >= 1024u) mcj_gc_record_external_bytes(n * 4u); return mcj_alloc<McjFloatArray>(&MCJ_CLS_ARR_F, len); }
        case 7:  { if (n >= 512u)  mcj_gc_record_external_bytes(n * 8u); return mcj_alloc<McjDoubleArray>(&MCJ_CLS_ARR_D, len); }
        case 8:  { if (n >= 4096u) mcj_gc_record_external_bytes(n); return mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, len); }
        case 9:  { if (n >= 2048u) mcj_gc_record_external_bytes(n * 2u); return mcj_alloc<McjShortArray>(&MCJ_CLS_ARR_S, len); }
        case 10: { if (n >= 1024u) mcj_gc_record_external_bytes(n * 4u); return mcj_alloc<McjIntArray>(&MCJ_CLS_ARR_I, len); }
        case 11: { if (n >= 512u)  mcj_gc_record_external_bytes(n * 8u); return mcj_alloc<McjLongArray>(&MCJ_CLS_ARR_J, len); }
        default: mcj_throw_iae("Invalid primitive array type");
    }
}

McjObjArray* mcj_new_obj_array(const McjClassInfo* comp, int32_t len) {
    if (len < 0) [[unlikely]] mcj_throw_neg_array_size(len);
    const McjClassInfo* arr_cls = mcj_array_class(comp ? comp : &MCJ_CLS_java_lang_Object);
    if (static_cast<size_t>(len) >= 512u) mcj_gc_record_external_bytes(static_cast<size_t>(len) * sizeof(McjObj*));
    return mcj_alloc<McjObjArray>(arr_cls, len);
}

static McjObj* alloc_1d_by_array_class(const McjClassInfo* arr_cls, int32_t len) {
    if (!arr_cls || !arr_cls->component_type) return mcj_new_obj_array(&MCJ_CLS_java_lang_Object, len);
    const McjClassInfo* comp = arr_cls->component_type;
    switch (comp->prim_kind) {
        case MCJ_PRIM_BOOL:   return mcj_alloc<McjBoolArray>(&MCJ_CLS_ARR_Z, len);
        case MCJ_PRIM_BYTE:   return mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, len);
        case MCJ_PRIM_CHAR:   return mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, len);
        case MCJ_PRIM_SHORT:  return mcj_alloc<McjShortArray>(&MCJ_CLS_ARR_S, len);
        case MCJ_PRIM_INT:    return mcj_alloc<McjIntArray>(&MCJ_CLS_ARR_I, len);
        case MCJ_PRIM_LONG:   return mcj_alloc<McjLongArray>(&MCJ_CLS_ARR_J, len);
        case MCJ_PRIM_FLOAT:  return mcj_alloc<McjFloatArray>(&MCJ_CLS_ARR_F, len);
        case MCJ_PRIM_DOUBLE: return mcj_alloc<McjDoubleArray>(&MCJ_CLS_ARR_D, len);
        default:              return mcj_alloc<McjObjArray>(arr_cls, len);
    }
}

static McjObj* multi_alloc_rec(const McjClassInfo* arr_cls, const int32_t* dims, int32_t ndims) {
    int32_t len = dims[0];
    if (ndims == 1) {
        return alloc_1d_by_array_class(arr_cls, len);
    }
    auto* outer = mcj_alloc<McjObjArray>(arr_cls, len);
    const McjClassInfo* sub_cls = arr_cls->component_type;
    for (int32_t i = 0; i < len; ++i) {
        outer->elems[static_cast<size_t>(i)] = multi_alloc_rec(sub_cls, dims + 1, ndims - 1);
    }
    return outer;
}

McjObj* mcj_multianewarray(const McjClassInfo* arr_cls, const int32_t* dims, int32_t ndims) {
    if (ndims <= 0) mcj_throw_iae("multianewarray dimensions <= 0");
    // JVMS §6.5: check ALL dimensions for negative size BEFORE allocating anything!
    for (int32_t i = 0; i < ndims; ++i) {
        if (dims[i] < 0) mcj_throw_neg_array_size(dims[i]);
    }
    return multi_alloc_rec(arr_cls, dims, ndims);
}

int32_t mcj_array_length(McjObj* arr) {
    mcj_check_null(arr);
    return static_cast<McjArrayBase*>(arr)->length;
}

McjObj* mcj_array_clone(McjObj* arr) {
    if (!arr) mcj_throw_npe();
    switch (arr->klass->cls_id) {
        case MCJ_CID_ARR_Z: {
            auto* a = static_cast<McjBoolArray*>(arr);
            auto* c = mcj_alloc<McjBoolArray>(&MCJ_CLS_ARR_Z, a->length);
            c->elems = a->elems;
            return c;
        }
        case MCJ_CID_ARR_B: {
            auto* a = static_cast<McjByteArray*>(arr);
            auto* c = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, a->length);
            c->elems = a->elems;
            return c;
        }
        case MCJ_CID_ARR_C: {
            auto* a = static_cast<McjCharArray*>(arr);
            auto* c = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, a->length);
            c->elems = a->elems;
            return c;
        }
        case MCJ_CID_ARR_S: {
            auto* a = static_cast<McjShortArray*>(arr);
            auto* c = mcj_alloc<McjShortArray>(&MCJ_CLS_ARR_S, a->length);
            c->elems = a->elems;
            return c;
        }
        case MCJ_CID_ARR_I: {
            auto* a = static_cast<McjIntArray*>(arr);
            auto* c = mcj_alloc<McjIntArray>(&MCJ_CLS_ARR_I, a->length);
            c->elems = a->elems;
            return c;
        }
        case MCJ_CID_ARR_J: {
            auto* a = static_cast<McjLongArray*>(arr);
            auto* c = mcj_alloc<McjLongArray>(&MCJ_CLS_ARR_J, a->length);
            c->elems = a->elems;
            return c;
        }
        case MCJ_CID_ARR_F: {
            auto* a = static_cast<McjFloatArray*>(arr);
            auto* c = mcj_alloc<McjFloatArray>(&MCJ_CLS_ARR_F, a->length);
            c->elems = a->elems;
            return c;
        }
        case MCJ_CID_ARR_D: {
            auto* a = static_cast<McjDoubleArray*>(arr);
            auto* c = mcj_alloc<McjDoubleArray>(&MCJ_CLS_ARR_D, a->length);
            c->elems = a->elems;
            return c;
        }
        default: {
            auto* a = static_cast<McjObjArray*>(arr);
            McjGcKeep _ka(a);
            auto* c = mcj_alloc<McjObjArray>(a->klass, a->length);
            { McjGcDeferGuard _gd; c->elems = a->elems; }
            return c;
        }
    }
}

static inline void check_bounds(int32_t idx, int32_t len) {
    if (static_cast<uint32_t>(idx) >= static_cast<uint32_t>(len)) [[unlikely]] {
        mcj_throw_aioobe(idx, len);
    }
}

int32_t mcj_iaload(McjObj* arr, int32_t idx) {
    auto* a = static_cast<McjIntArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    return a->elems[static_cast<size_t>(idx)];
}
int64_t mcj_laload(McjObj* arr, int32_t idx) {
    auto* a = static_cast<McjLongArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    return a->elems[static_cast<size_t>(idx)];
}
float mcj_faload(McjObj* arr, int32_t idx) {
    auto* a = static_cast<McjFloatArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    return a->elems[static_cast<size_t>(idx)];
}
double mcj_daload(McjObj* arr, int32_t idx) {
    auto* a = static_cast<McjDoubleArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    return a->elems[static_cast<size_t>(idx)];
}
McjObj* mcj_aaload(McjObj* arr, int32_t idx) {
    auto* a = static_cast<McjObjArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    return a->elems[static_cast<size_t>(idx)];
}
int32_t mcj_baload(McjObj* arr, int32_t idx) {
    mcj_check_null(arr);
    if (arr->klass->cls_id == MCJ_CID_ARR_Z) {
        auto* a = static_cast<McjBoolArray*>(arr);
        check_bounds(idx, a->length);
        return a->elems[static_cast<size_t>(idx)] ? 1 : 0;
    }
    auto* a = static_cast<McjByteArray*>(arr);
    check_bounds(idx, a->length);
    return static_cast<int32_t>(a->elems[static_cast<size_t>(idx)]);
}
int32_t mcj_caload(McjObj* arr, int32_t idx) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    return static_cast<int32_t>(a->elems[static_cast<size_t>(idx)]);
}
int32_t mcj_saload(McjObj* arr, int32_t idx) {
    auto* a = static_cast<McjShortArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    return static_cast<int32_t>(a->elems[static_cast<size_t>(idx)]);
}

void mcj_iastore(McjObj* arr, int32_t idx, int32_t val) {
    auto* a = static_cast<McjIntArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    a->elems[static_cast<size_t>(idx)] = val;
}
void mcj_lastore(McjObj* arr, int32_t idx, int64_t val) {
    auto* a = static_cast<McjLongArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    a->elems[static_cast<size_t>(idx)] = val;
}
void mcj_fastore(McjObj* arr, int32_t idx, float val) {
    auto* a = static_cast<McjFloatArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    a->elems[static_cast<size_t>(idx)] = val;
}
void mcj_dastore(McjObj* arr, int32_t idx, double val) {
    auto* a = static_cast<McjDoubleArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    a->elems[static_cast<size_t>(idx)] = val;
}
void mcj_aastore(McjObj* arr, int32_t idx, McjObj* val) {
    auto* a = static_cast<McjObjArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    if (val && a->klass && a->klass->component_type) {
        if (!mcj_is_assignable_from(a->klass->component_type, val->klass)) [[unlikely]] {
            mcj_throw_array_store(val->klass, a->klass->component_type);
        }
    }
    a->elems[static_cast<size_t>(idx)] = val;
}
void mcj_bastore(McjObj* arr, int32_t idx, int32_t val) {
    mcj_check_null(arr);
    if (arr->klass->cls_id == MCJ_CID_ARR_Z) {
        auto* a = static_cast<McjBoolArray*>(arr);
        check_bounds(idx, a->length);
        a->elems[static_cast<size_t>(idx)] = static_cast<int8_t>(val & 1);
        return;
    }
    auto* a = static_cast<McjByteArray*>(arr);
    check_bounds(idx, a->length);
    a->elems[static_cast<size_t>(idx)] = static_cast<int8_t>(val);
}
void mcj_castore(McjObj* arr, int32_t idx, int32_t val) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    a->elems[static_cast<size_t>(idx)] = static_cast<uint16_t>(val);
}
void mcj_sastore(McjObj* arr, int32_t idx, int32_t val) {
    auto* a = static_cast<McjShortArray*>(mcj_check_null(arr));
    check_bounds(idx, a->length);
    a->elems[static_cast<size_t>(idx)] = static_cast<int16_t>(val);
}

// ===========================================================================
// 2. System.arraycopy (exact Java SE / ART exception ordering & covariance)
// ===========================================================================
void rt_System_arraycopy(McjObj* src, int32_t src_pos, McjObj* dst, int32_t dst_pos, int32_t len) {
    if (!src || !dst) mcj_throw_npe();
    if (!src->klass || src->klass->array_dims == 0 || !dst->klass || dst->klass->array_dims == 0) {
        mcj_throw_array_store(src->klass, dst->klass);
    }
    const McjClassInfo* sc = src->klass->component_type;
    const McjClassInfo* dc = dst->klass->component_type;
    bool src_prim = (sc && sc->prim_kind != MCJ_PRIM_REF);
    bool dst_prim = (dc && dc->prim_kind != MCJ_PRIM_REF);
    if (src_prim != dst_prim || (src_prim && sc->prim_kind != dc->prim_kind)) {
        mcj_throw_array_store(src->klass, dst->klass);
    }

    int32_t slen = static_cast<McjArrayBase*>(src)->length;
    int32_t dlen = static_cast<McjArrayBase*>(dst)->length;
    if (src_pos < 0 || dst_pos < 0 || len < 0 ||
        static_cast<int64_t>(src_pos) + len > slen ||
        static_cast<int64_t>(dst_pos) + len > dlen) {
        mcj_throw_aioobe(src_pos < 0 ? src_pos : dst_pos, slen);
    }
    if (len == 0) return;

    if (src_prim) {
        auto copy_prim = [&](auto* s_arr, auto* d_arr) {
            using E = typename std::remove_reference_t<decltype(s_arr->elems)>::value_type;
            std::memmove(d_arr->elems.data() + dst_pos,
                         s_arr->elems.data() + src_pos,
                         static_cast<size_t>(len) * sizeof(E));
        };
        switch (sc->prim_kind) {
            case MCJ_PRIM_BOOL:   copy_prim(static_cast<McjBoolArray*>(src), static_cast<McjBoolArray*>(dst)); break;
            case MCJ_PRIM_BYTE:   copy_prim(static_cast<McjByteArray*>(src), static_cast<McjByteArray*>(dst)); break;
            case MCJ_PRIM_CHAR:   copy_prim(static_cast<McjCharArray*>(src), static_cast<McjCharArray*>(dst)); break;
            case MCJ_PRIM_SHORT:  copy_prim(static_cast<McjShortArray*>(src), static_cast<McjShortArray*>(dst)); break;
            case MCJ_PRIM_INT:    copy_prim(static_cast<McjIntArray*>(src), static_cast<McjIntArray*>(dst)); break;
            case MCJ_PRIM_LONG:   copy_prim(static_cast<McjLongArray*>(src), static_cast<McjLongArray*>(dst)); break;
            case MCJ_PRIM_FLOAT:  copy_prim(static_cast<McjFloatArray*>(src), static_cast<McjFloatArray*>(dst)); break;
            case MCJ_PRIM_DOUBLE: copy_prim(static_cast<McjDoubleArray*>(src), static_cast<McjDoubleArray*>(dst)); break;
            default: break;
        }
        return;
    }

    auto* sa = static_cast<McjObjArray*>(src);
    auto* da = static_cast<McjObjArray*>(dst);
    if (mcj_is_assignable_from(dc, sc)) {
        std::memmove(da->elems.data() + dst_pos,
                     sa->elems.data() + src_pos,
                     static_cast<size_t>(len) * sizeof(McjObj*));
    } else {
        for (int32_t i = 0; i < len; ++i) {
            McjObj* elem = sa->elems[static_cast<size_t>(src_pos + i)];
            if (elem && !mcj_is_assignable_from(dc, elem->klass)) {
                mcj_throw_array_store(elem->klass, dc);
            }
            da->elems[static_cast<size_t>(dst_pos + i)] = elem;
        }
    }
}

// ===========================================================================
// 3. java.util.Arrays
// ===========================================================================
namespace {

static void check_range(int32_t arr_len, int32_t from, int32_t to) {
    if (from > to) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "fromIndex(%d) > toIndex(%d)", from, to);
        mcj_throw_iae(buf);
    }
    if (from < 0) mcj_throw_aioobe(from, arr_len);
    if (to > arr_len) mcj_throw_aioobe(to, arr_len);
}

static void check_copy_range(int32_t orig_len, int32_t from, int32_t to) {
    if (from > to) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%d > %d", from, to);
        mcj_throw_iae(buf);
    }
    if (from < 0 || from > orig_len) mcj_throw_aioobe(from, orig_len);
}

template <typename ArrT>
McjObj* prim_copy_of(McjObj* orig, const McjClassInfo* ci, int32_t new_len) {
    auto* a = static_cast<ArrT*>(mcj_check_null(orig));
    if (new_len < 0) mcj_throw_neg_array_size(new_len);
    auto* out = mcj_alloc<ArrT>(ci, new_len);
    int32_t n = std::min(a->length, new_len);
    for (int32_t i = 0; i < n; ++i) out->elems[static_cast<size_t>(i)] = a->elems[static_cast<size_t>(i)];
    return out;
}

template <typename ArrT>
McjObj* prim_copy_of_range(McjObj* orig, const McjClassInfo* ci, int32_t from, int32_t to) {
    auto* a = static_cast<ArrT*>(mcj_check_null(orig));
    check_copy_range(a->length, from, to);
    int32_t new_len = to - from;
    auto* out = mcj_alloc<ArrT>(ci, new_len);
    int32_t n = std::min(a->length - from, new_len);
    for (int32_t i = 0; i < n; ++i) out->elems[static_cast<size_t>(i)] = a->elems[static_cast<size_t>(from + i)];
    return out;
}

static inline bool java_float_eq(float a, float b) {
    return rt_Float_floatToIntBits(a) == rt_Float_floatToIntBits(b);
}
static inline bool java_double_eq(double a, double b) {
    return rt_Double_doubleToLongBits(a) == rt_Double_doubleToLongBits(b);
}
static inline bool java_float_lt(float a, float b) {
    return rt_Float_compare(a, b) < 0;
}
static inline bool java_double_lt(double a, double b) {
    return rt_Double_compare(a, b) < 0;
}

static bool deep_equals_elem(McjObj* e1, McjObj* e2) {
    if (e1 == e2) return true;
    if (!e1 || !e2) return false;
    if (e1->klass->array_dims > 0 && e2->klass->array_dims > 0) {
        if (e1->klass->cls_id == MCJ_CID_ARR_Z && e2->klass->cls_id == MCJ_CID_ARR_Z) return rt_Arrays_equals_Z(e1, e2) != 0;
        if (e1->klass->cls_id == MCJ_CID_ARR_B && e2->klass->cls_id == MCJ_CID_ARR_B) return rt_Arrays_equals_B(e1, e2) != 0;
        if (e1->klass->cls_id == MCJ_CID_ARR_C && e2->klass->cls_id == MCJ_CID_ARR_C) return rt_Arrays_equals_C(e1, e2) != 0;
        if (e1->klass->cls_id == MCJ_CID_ARR_S && e2->klass->cls_id == MCJ_CID_ARR_S) return rt_Arrays_equals_S(e1, e2) != 0;
        if (e1->klass->cls_id == MCJ_CID_ARR_I && e2->klass->cls_id == MCJ_CID_ARR_I) return rt_Arrays_equals_I(e1, e2) != 0;
        if (e1->klass->cls_id == MCJ_CID_ARR_J && e2->klass->cls_id == MCJ_CID_ARR_J) return rt_Arrays_equals_J(e1, e2) != 0;
        if (e1->klass->cls_id == MCJ_CID_ARR_F && e2->klass->cls_id == MCJ_CID_ARR_F) return rt_Arrays_equals_F(e1, e2) != 0;
        if (e1->klass->cls_id == MCJ_CID_ARR_D && e2->klass->cls_id == MCJ_CID_ARR_D) return rt_Arrays_equals_D(e1, e2) != 0;
        if (e1->klass->component_type->prim_kind == MCJ_PRIM_REF &&
            e2->klass->component_type->prim_kind == MCJ_PRIM_REF) {
            return rt_Arrays_deepEquals(e1, e2) != 0;
        }
        return false;
    }
    return e1->j_equals(e2);
}

static void deep_to_string_rec(McjObjArray* a, std::string& out, std::unordered_set<McjObj*>& seen) {
    if (!a) { out += "null"; return; }
    if (!seen.insert(a).second) { out += "[...]"; return; }
    out.push_back('[');
    for (int32_t i = 0; i < a->length; ++i) {
        if (i > 0) out += ", ";
        McjObj* e = a->elems[static_cast<size_t>(i)];
        if (!e) {
            out += "null";
        } else if (e->klass->array_dims > 0) {
            switch (e->klass->cls_id) {
                case MCJ_CID_ARR_Z: out += static_cast<McjString*>(rt_Arrays_toString_Z(e))->to_utf8(); break;
                case MCJ_CID_ARR_B: out += static_cast<McjString*>(rt_Arrays_toString_B(e))->to_utf8(); break;
                case MCJ_CID_ARR_C: out += static_cast<McjString*>(rt_Arrays_toString_C(e))->to_utf8(); break;
                case MCJ_CID_ARR_S: out += static_cast<McjString*>(rt_Arrays_toString_S(e))->to_utf8(); break;
                case MCJ_CID_ARR_I: out += static_cast<McjString*>(rt_Arrays_toString_I(e))->to_utf8(); break;
                case MCJ_CID_ARR_J: out += static_cast<McjString*>(rt_Arrays_toString_J(e))->to_utf8(); break;
                case MCJ_CID_ARR_F: out += static_cast<McjString*>(rt_Arrays_toString_F(e))->to_utf8(); break;
                case MCJ_CID_ARR_D: out += static_cast<McjString*>(rt_Arrays_toString_D(e))->to_utf8(); break;
                default: deep_to_string_rec(static_cast<McjObjArray*>(e), out, seen); break;
            }
        } else {
            out += mcj_obj_to_utf8(e);
        }
    }
    out.push_back(']');
    seen.erase(a);
}

} // namespace

McjObj* rt_Arrays_copyOf_Z(McjObj* o, int32_t n) { return prim_copy_of<McjBoolArray>(o, &MCJ_CLS_ARR_Z, n); }
McjObj* rt_Arrays_copyOf_B(McjObj* o, int32_t n) { return prim_copy_of<McjByteArray>(o, &MCJ_CLS_ARR_B, n); }
McjObj* rt_Arrays_copyOf_C(McjObj* o, int32_t n) { return prim_copy_of<McjCharArray>(o, &MCJ_CLS_ARR_C, n); }
McjObj* rt_Arrays_copyOf_S(McjObj* o, int32_t n) { return prim_copy_of<McjShortArray>(o, &MCJ_CLS_ARR_S, n); }
McjObj* rt_Arrays_copyOf_I(McjObj* o, int32_t n) { return prim_copy_of<McjIntArray>(o, &MCJ_CLS_ARR_I, n); }
McjObj* rt_Arrays_copyOf_J(McjObj* o, int32_t n) { return prim_copy_of<McjLongArray>(o, &MCJ_CLS_ARR_J, n); }
McjObj* rt_Arrays_copyOf_F(McjObj* o, int32_t n) { return prim_copy_of<McjFloatArray>(o, &MCJ_CLS_ARR_F, n); }
McjObj* rt_Arrays_copyOf_D(McjObj* o, int32_t n) { return prim_copy_of<McjDoubleArray>(o, &MCJ_CLS_ARR_D, n); }
McjObj* rt_Arrays_copyOf_Obj(McjObj* orig, int32_t new_len) {
    auto* a = static_cast<McjObjArray*>(mcj_check_null(orig));
    if (new_len < 0) mcj_throw_neg_array_size(new_len);
    auto* out = mcj_alloc<McjObjArray>(a->klass, new_len);
    int32_t n = std::min(a->length, new_len);
    for (int32_t i = 0; i < n; ++i) out->elems[static_cast<size_t>(i)] = a->elems[static_cast<size_t>(i)];
    return out;
}
McjObj* rt_Arrays_copyOf_Obj_Cls(McjObj* orig, int32_t new_len, McjObj* new_type) {
    mcj_check_null(orig);
    mcj_check_null(new_type);
    if (new_len < 0) mcj_throw_neg_array_size(new_len);
    auto* a = static_cast<McjObjArray*>(orig);
    const McjClassInfo* target_arr_cls = static_cast<McjClass*>(new_type)->target;
    auto* out = mcj_alloc<McjObjArray>(target_arr_cls, new_len);
    int32_t n = std::min(a->length, new_len);
    rt_System_arraycopy(a, 0, out, 0, n);
    return out;
}

McjObj* rt_Arrays_copyOfRange_Z(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjBoolArray>(o, &MCJ_CLS_ARR_Z, f, t); }
McjObj* rt_Arrays_copyOfRange_B(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjByteArray>(o, &MCJ_CLS_ARR_B, f, t); }
McjObj* rt_Arrays_copyOfRange_C(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjCharArray>(o, &MCJ_CLS_ARR_C, f, t); }
McjObj* rt_Arrays_copyOfRange_S(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjShortArray>(o, &MCJ_CLS_ARR_S, f, t); }
McjObj* rt_Arrays_copyOfRange_I(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjIntArray>(o, &MCJ_CLS_ARR_I, f, t); }
McjObj* rt_Arrays_copyOfRange_J(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjLongArray>(o, &MCJ_CLS_ARR_J, f, t); }
McjObj* rt_Arrays_copyOfRange_F(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjFloatArray>(o, &MCJ_CLS_ARR_F, f, t); }
McjObj* rt_Arrays_copyOfRange_D(McjObj* o, int32_t f, int32_t t) { return prim_copy_of_range<McjDoubleArray>(o, &MCJ_CLS_ARR_D, f, t); }
McjObj* rt_Arrays_copyOfRange_Obj(McjObj* orig, int32_t from, int32_t to) {
    auto* a = static_cast<McjObjArray*>(mcj_check_null(orig));
    check_copy_range(a->length, from, to);
    int32_t new_len = to - from;
    auto* out = mcj_alloc<McjObjArray>(a->klass, new_len);
    int32_t n = std::min(a->length - from, new_len);
    for (int32_t i = 0; i < n; ++i) out->elems[static_cast<size_t>(i)] = a->elems[static_cast<size_t>(from + i)];
    return out;
}
McjObj* rt_Arrays_copyOfRange_Obj_Cls(McjObj* orig, int32_t from, int32_t to, McjObj* new_type) {
    auto* a = static_cast<McjObjArray*>(mcj_check_null(orig));
    mcj_check_null(new_type);
    check_copy_range(a->length, from, to);
    int32_t new_len = to - from;
    const McjClassInfo* target_arr_cls = static_cast<McjClass*>(new_type)->target;
    auto* out = mcj_alloc<McjObjArray>(target_arr_cls, new_len);
    int32_t n = std::min(a->length - from, new_len);
    rt_System_arraycopy(a, from, out, 0, n);
    return out;
}

#define MCJ_ARRAYS_FILL(suf, ArrT, ValT, cast_expr) \
    void rt_Arrays_fill_##suf(McjObj* a, ValT val) { \
        auto* arr = static_cast<ArrT*>(mcj_check_null(a)); \
        std::fill(arr->elems.begin(), arr->elems.end(), cast_expr); \
    } \
    void rt_Arrays_fill_##suf##_range(McjObj* a, int32_t from, int32_t to, ValT val) { \
        auto* arr = static_cast<ArrT*>(mcj_check_null(a)); \
        check_range(arr->length, from, to); \
        std::fill(arr->elems.begin() + from, arr->elems.begin() + to, cast_expr); \
    }

MCJ_ARRAYS_FILL(Z, McjBoolArray, int32_t, static_cast<int8_t>(val ? 1 : 0))
MCJ_ARRAYS_FILL(B, McjByteArray, int32_t, static_cast<int8_t>(val))
MCJ_ARRAYS_FILL(C, McjCharArray, int32_t, static_cast<uint16_t>(val))
MCJ_ARRAYS_FILL(S, McjShortArray, int32_t, static_cast<int16_t>(val))
MCJ_ARRAYS_FILL(I, McjIntArray, int32_t, val)
MCJ_ARRAYS_FILL(J, McjLongArray, int64_t, val)
MCJ_ARRAYS_FILL(F, McjFloatArray, float, val)
MCJ_ARRAYS_FILL(D, McjDoubleArray, double, val)
#undef MCJ_ARRAYS_FILL

void rt_Arrays_fill_Obj(McjObj* a, McjObj* val) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    if (val && arr->klass->component_type && !mcj_is_assignable_from(arr->klass->component_type, val->klass)) {
        mcj_throw_array_store(val->klass, arr->klass->component_type);
    }
    std::fill(arr->elems.begin(), arr->elems.end(), val);
}
void rt_Arrays_fill_Obj_range(McjObj* a, int32_t from, int32_t to, McjObj* val) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(arr->length, from, to);
    if (from < to && val && arr->klass->component_type && !mcj_is_assignable_from(arr->klass->component_type, val->klass)) {
        mcj_throw_array_store(val->klass, arr->klass->component_type);
    }
    std::fill(arr->elems.begin() + from, arr->elems.begin() + to, val);
}

template <typename ArrT>
static int32_t prim_equals_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    auto* aa = static_cast<ArrT*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<ArrT*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af;
    if (al != bt - bf) return 0;
    if (al == 0 || (aa == bb && af == bf)) return 1;
    const auto* pa = aa->elems.data() + af;
    const auto* pb = bb->elems.data() + bf;
    return std::memcmp(pa, pb, static_cast<size_t>(al) * sizeof(*pa)) == 0 ? 1 : 0;
}

#define MCJ_ARRAYS_EQ(suf, ArrT) \
    int32_t rt_Arrays_equals_##suf(McjObj* a, McjObj* b) { \
        if (a == b) return 1; \
        if (!a || !b) return 0; \
        auto* aa = static_cast<ArrT*>(a); \
        auto* bb = static_cast<ArrT*>(b); \
        return aa->elems == bb->elems ? 1 : 0; \
    } \
    int32_t rt_Arrays_equals_##suf##_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) { \
        return prim_equals_range<ArrT>(a, af, at, b, bf, bt); \
    }

MCJ_ARRAYS_EQ(Z, McjBoolArray)
MCJ_ARRAYS_EQ(B, McjByteArray)
MCJ_ARRAYS_EQ(C, McjCharArray)
MCJ_ARRAYS_EQ(S, McjShortArray)
MCJ_ARRAYS_EQ(I, McjIntArray)
MCJ_ARRAYS_EQ(J, McjLongArray)
#undef MCJ_ARRAYS_EQ

int32_t rt_Arrays_equals_F(McjObj* a, McjObj* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    auto* aa = static_cast<McjFloatArray*>(a);
    auto* bb = static_cast<McjFloatArray*>(b);
    if (aa->length != bb->length) return 0;
    const float* pa = aa->elems.data();
    const float* pb = bb->elems.data();
    for (int32_t i = 0; i < aa->length; ++i) {
        if (!java_float_eq(pa[i], pb[i])) return 0;
    }
    return 1;
}
int32_t rt_Arrays_equals_F_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    auto* aa = static_cast<McjFloatArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjFloatArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af;
    if (al != bt - bf) return 0;
    if (al == 0 || (aa == bb && af == bf)) return 1;
    const float* pa = aa->elems.data() + af;
    const float* pb = bb->elems.data() + bf;
    for (int32_t i = 0; i < al; ++i) {
        if (!java_float_eq(pa[i], pb[i])) return 0;
    }
    return 1;
}
int32_t rt_Arrays_equals_D(McjObj* a, McjObj* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    auto* aa = static_cast<McjDoubleArray*>(a);
    auto* bb = static_cast<McjDoubleArray*>(b);
    if (aa->length != bb->length) return 0;
    const double* pa = aa->elems.data();
    const double* pb = bb->elems.data();
    for (int32_t i = 0; i < aa->length; ++i) {
        if (!java_double_eq(pa[i], pb[i])) return 0;
    }
    return 1;
}
int32_t rt_Arrays_equals_D_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    auto* aa = static_cast<McjDoubleArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjDoubleArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af;
    if (al != bt - bf) return 0;
    if (al == 0 || (aa == bb && af == bf)) return 1;
    const double* pa = aa->elems.data() + af;
    const double* pb = bb->elems.data() + bf;
    for (int32_t i = 0; i < al; ++i) {
        if (!java_double_eq(pa[i], pb[i])) return 0;
    }
    return 1;
}
int32_t rt_Arrays_equals_Obj(McjObj* a, McjObj* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    auto* aa = static_cast<McjObjArray*>(a);
    auto* bb = static_cast<McjObjArray*>(b);
    if (aa->length != bb->length) return 0;
    for (int32_t i = 0; i < aa->length; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(i)];
        if (e1 == e2) continue;
        if (!e1 || !e2 || !e1->j_equals(e2)) return 0;
    }
    return 1;
}
int32_t rt_Arrays_equals_Obj_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af;
    if (al != bt - bf) return 0;
    if (al == 0 || (aa == bb && af == bf)) return 1;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    for (int32_t i = 0; i < al; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(af + i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(bf + i)];
        if (e1 == e2) continue;
        if (!e1 || !e2 || !e1->j_equals(e2)) return 0;
    }
    return 1;
}
int32_t rt_Arrays_equals_Obj_Cmp(McjObj* a, McjObj* b, McjObj* cmp) {
    mcj_check_null(cmp);
    if (a == b) return 1;
    if (!a || !b) return 0;
    auto* aa = static_cast<McjObjArray*>(a);
    auto* bb = static_cast<McjObjArray*>(b);
    if (aa->length != bb->length) return 0;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    McjGcKeep _kc(cmp);
    // OpenJDK 17 does NOT skip cmp.compare when a[i] == b[i] (including null == null).
    for (int32_t i = 0; i < aa->length; ++i) {
        if (cmp->j_compare(aa->elems[static_cast<size_t>(i)], bb->elems[static_cast<size_t>(i)]) != 0) return 0;
    }
    return 1;
}
int32_t rt_Arrays_equals_Obj_range_Cmp(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt, McjObj* cmp) {
    mcj_check_null(cmp);
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af;
    if (al != bt - bf) return 0;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    McjGcKeep _kc(cmp);
    // OpenJDK 17 does NOT short-circuit a == b && af == bf or e1 == e2 here.
    for (int32_t i = 0; i < al; ++i) {
        if (cmp->j_compare(aa->elems[static_cast<size_t>(af + i)], bb->elems[static_cast<size_t>(bf + i)]) != 0) return 0;
    }
    return 1;
}
int32_t rt_Arrays_deepEquals(McjObj* a, McjObj* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    auto* aa = static_cast<McjObjArray*>(a);
    auto* bb = static_cast<McjObjArray*>(b);
    if (aa->length != bb->length) return 0;
    for (int32_t i = 0; i < aa->length; ++i) {
        if (!deep_equals_elem(aa->elems[static_cast<size_t>(i)], bb->elems[static_cast<size_t>(i)])) return 0;
    }
    return 1;
}

int32_t rt_Arrays_hashCode_Z(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (int8_t v : static_cast<McjBoolArray*>(a)->elems) r = 31u * r + (v ? 1231u : 1237u);
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_B(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (int8_t v : static_cast<McjByteArray*>(a)->elems) r = 31u * r + static_cast<uint32_t>(int32_t(v));
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_C(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (uint16_t v : static_cast<McjCharArray*>(a)->elems) r = 31u * r + static_cast<uint32_t>(v);
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_S(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (int16_t v : static_cast<McjShortArray*>(a)->elems) r = 31u * r + static_cast<uint32_t>(int32_t(v));
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_I(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (int32_t v : static_cast<McjIntArray*>(a)->elems) r = 31u * r + static_cast<uint32_t>(v);
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_J(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (int64_t v : static_cast<McjLongArray*>(a)->elems) {
        uint64_t u = static_cast<uint64_t>(v);
        r = 31u * r + static_cast<uint32_t>(u ^ (u >> 32));
    }
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_F(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (float v : static_cast<McjFloatArray*>(a)->elems) r = 31u * r + static_cast<uint32_t>(rt_Float_floatToIntBits(v));
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_D(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (double v : static_cast<McjDoubleArray*>(a)->elems) {
        uint64_t u = static_cast<uint64_t>(rt_Double_doubleToLongBits(v));
        r = 31u * r + static_cast<uint32_t>(u ^ (u >> 32));
    }
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_hashCode_Obj(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (McjObj* e : static_cast<McjObjArray*>(a)->elems) r = 31u * r + (e ? static_cast<uint32_t>(e->j_hashCode()) : 0u);
    return static_cast<int32_t>(r);
}
int32_t rt_Arrays_deepHashCode(McjObj* a) {
    if (!a) return 0;
    uint32_t r = 1;
    for (McjObj* e : static_cast<McjObjArray*>(a)->elems) {
        int32_t h = 0;
        if (e) {
            if (e->klass->array_dims > 0) {
                switch (e->klass->cls_id) {
                    case MCJ_CID_ARR_Z: h = rt_Arrays_hashCode_Z(e); break;
                    case MCJ_CID_ARR_B: h = rt_Arrays_hashCode_B(e); break;
                    case MCJ_CID_ARR_C: h = rt_Arrays_hashCode_C(e); break;
                    case MCJ_CID_ARR_S: h = rt_Arrays_hashCode_S(e); break;
                    case MCJ_CID_ARR_I: h = rt_Arrays_hashCode_I(e); break;
                    case MCJ_CID_ARR_J: h = rt_Arrays_hashCode_J(e); break;
                    case MCJ_CID_ARR_F: h = rt_Arrays_hashCode_F(e); break;
                    case MCJ_CID_ARR_D: h = rt_Arrays_hashCode_D(e); break;
                    default: h = rt_Arrays_deepHashCode(e); break;
                }
            } else {
                h = e->j_hashCode();
            }
        }
        r = 31u * r + static_cast<uint32_t>(h);
    }
    return static_cast<int32_t>(r);
}

McjObj* rt_Arrays_toString_Z(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjBoolArray*>(a);
    std::string s = "[";
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) s += ", ";
        s += arr->elems[static_cast<size_t>(i)] ? "true" : "false";
    }
    s += "]";
    return mcj_str_from_utf8(s);
}
McjObj* rt_Arrays_toString_B(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjByteArray*>(a);
    std::string s = "[";
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) s += ", ";
        s += std::to_string(int(arr->elems[static_cast<size_t>(i)]));
    }
    s += "]";
    return mcj_str_from_utf8(s);
}
McjObj* rt_Arrays_toString_C(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjCharArray*>(a);
    std::u16string s;
    s.push_back(u'[');
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) { s.push_back(u','); s.push_back(u' '); }
        s.push_back(static_cast<char16_t>(arr->elems[static_cast<size_t>(i)]));
    }
    s.push_back(u']');
    return mcj_str_from_u16(std::move(s));
}
McjObj* rt_Arrays_toString_S(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjShortArray*>(a);
    std::string s = "[";
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) s += ", ";
        s += std::to_string(int(arr->elems[static_cast<size_t>(i)]));
    }
    s += "]";
    return mcj_str_from_utf8(s);
}
McjObj* rt_Arrays_toString_I(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjIntArray*>(a);
    std::string s = "[";
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) s += ", ";
        s += std::to_string(arr->elems[static_cast<size_t>(i)]);
    }
    s += "]";
    return mcj_str_from_utf8(s);
}
McjObj* rt_Arrays_toString_J(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjLongArray*>(a);
    std::string s = "[";
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) s += ", ";
        s += std::to_string(arr->elems[static_cast<size_t>(i)]);
    }
    s += "]";
    return mcj_str_from_utf8(s);
}
McjObj* rt_Arrays_toString_F(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjFloatArray*>(a);
    std::string s = "[";
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) s += ", ";
        s += mcj_val_str_f(arr->elems[static_cast<size_t>(i)])->to_utf8();
    }
    s += "]";
    return mcj_str_from_utf8(s);
}
McjObj* rt_Arrays_toString_D(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjDoubleArray*>(a);
    std::string s = "[";
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) s += ", ";
        s += mcj_val_str_d(arr->elems[static_cast<size_t>(i)])->to_utf8();
    }
    s += "]";
    return mcj_str_from_utf8(s);
}
McjObj* rt_Arrays_toString_Obj(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    auto* arr = static_cast<McjObjArray*>(a);
    std::u16string s;
    s.push_back(u'[');
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i) { s.push_back(u','); s.push_back(u' '); }
        McjString* es = mcj_val_str_r(arr->elems[static_cast<size_t>(i)]);
        s += es->data;
    }
    s.push_back(u']');
    return mcj_str_from_u16(std::move(s));
}
McjObj* rt_Arrays_deepToString(McjObj* a) {
    if (!a) return mcj_str_from_utf8("null");
    std::string out;
    std::unordered_set<McjObj*> seen;
    deep_to_string_rec(static_cast<McjObjArray*>(a), out, seen);
    return mcj_str_from_utf8(out);
}

#define MCJ_ARRAYS_SORT(suf, ArrT) \
    void rt_Arrays_sort_##suf(McjObj* a) { \
        auto* arr = static_cast<ArrT*>(mcj_check_null(a)); \
        std::sort(arr->elems.begin(), arr->elems.end()); \
    } \
    void rt_Arrays_sort_##suf##_range(McjObj* a, int32_t from, int32_t to) { \
        auto* arr = static_cast<ArrT*>(mcj_check_null(a)); \
        check_range(arr->length, from, to); \
        std::sort(arr->elems.begin() + from, arr->elems.begin() + to); \
    }

MCJ_ARRAYS_SORT(B, McjByteArray)
MCJ_ARRAYS_SORT(C, McjCharArray)
MCJ_ARRAYS_SORT(S, McjShortArray)
MCJ_ARRAYS_SORT(I, McjIntArray)
MCJ_ARRAYS_SORT(J, McjLongArray)
#undef MCJ_ARRAYS_SORT

void rt_Arrays_sort_F(McjObj* a) {
    auto* arr = static_cast<McjFloatArray*>(mcj_check_null(a));
    std::sort(arr->elems.begin(), arr->elems.end(), java_float_lt);
}
void rt_Arrays_sort_F_range(McjObj* a, int32_t from, int32_t to) {
    auto* arr = static_cast<McjFloatArray*>(mcj_check_null(a));
    check_range(arr->length, from, to);
    std::sort(arr->elems.begin() + from, arr->elems.begin() + to, java_float_lt);
}
void rt_Arrays_sort_D(McjObj* a) {
    auto* arr = static_cast<McjDoubleArray*>(mcj_check_null(a));
    std::sort(arr->elems.begin(), arr->elems.end(), java_double_lt);
}
void rt_Arrays_sort_D_range(McjObj* a, int32_t from, int32_t to) {
    auto* arr = static_cast<McjDoubleArray*>(mcj_check_null(a));
    check_range(arr->length, from, to);
    std::sort(arr->elems.begin() + from, arr->elems.begin() + to, java_double_lt);
}
void rt_Arrays_sort_Obj(McjObj* a) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    rt_Arrays_sort_Obj_range(arr, 0, arr->length);
}
void rt_Arrays_sort_Obj_range(McjObj* a, int32_t from, int32_t to) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(arr->length, from, to);
    McjGcKeep _ka(arr);
#if MCJ_GC_MODE != 0
    McjObjArray* keep_arr = nullptr;
    if (to - from > 1) {
        keep_arr = static_cast<McjObjArray*>(mcj_new_obj_array(&MCJ_CLS_java_lang_Object, to - from));
        std::copy(arr->elems.begin() + from, arr->elems.begin() + to, keep_arr->elems.begin());
    }
    McjGcKeep _kk(keep_arr);
#endif
    std::stable_sort(arr->elems.begin() + from, arr->elems.begin() + to,
                     [](McjObj* x, McjObj* y) {
                         mcj_check_null(x);
                         return x->j_compareTo(y) < 0;
                     });
}
void rt_Arrays_sort_Obj_Cmp(McjObj* a, McjObj* cmp) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    rt_Arrays_sort_Obj_range_Cmp(arr, 0, arr->length, cmp);
}
void rt_Arrays_sort_Obj_range_Cmp(McjObj* a, int32_t from, int32_t to, McjObj* cmp) {
    if (!cmp) {
        rt_Arrays_sort_Obj_range(a, from, to);
        return;
    }
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(arr->length, from, to);
    McjGcKeep _ka(arr), _kc(cmp);
#if MCJ_GC_MODE != 0
    McjObjArray* keep_arr = nullptr;
    if (to - from > 1) {
        keep_arr = static_cast<McjObjArray*>(mcj_new_obj_array(&MCJ_CLS_java_lang_Object, to - from));
        std::copy(arr->elems.begin() + from, arr->elems.begin() + to, keep_arr->elems.begin());
    }
    McjGcKeep _kk(keep_arr);
#endif
    std::stable_sort(arr->elems.begin() + from, arr->elems.begin() + to,
                     [cmp](McjObj* x, McjObj* y) {
                         return cmp->j_compare(x, y) < 0;
                     });
}

template <typename T, typename Cmp>
static int32_t bsearch_impl(const T* data, int32_t from, int32_t to, T key, Cmp cmp) {
    int32_t lo = from, hi = to - 1;
    while (lo <= hi) {
        int32_t mid = static_cast<int32_t>(static_cast<uint32_t>(lo + hi) >> 1);
        int32_t c = cmp(data[mid], key);
        if (c < 0) lo = mid + 1;
        else if (c > 0) hi = mid - 1;
        else return mid;
    }
    return -(lo + 1);
}

int32_t rt_Arrays_binarySearch_B(McjObj* a, int32_t key) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, static_cast<int8_t>(key),
                        [](int8_t x, int8_t y) { return int32_t(x) - int32_t(y); });
}
int32_t rt_Arrays_binarySearch_C(McjObj* a, int32_t key) {
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, static_cast<uint16_t>(key),
                        [](uint16_t x, uint16_t y) { return int32_t(x) - int32_t(y); });
}
int32_t rt_Arrays_binarySearch_S(McjObj* a, int32_t key) {
    auto* arr = static_cast<McjShortArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, static_cast<int16_t>(key),
                        [](int16_t x, int16_t y) { return int32_t(x) - int32_t(y); });
}
int32_t rt_Arrays_binarySearch_I(McjObj* a, int32_t key) {
    auto* arr = static_cast<McjIntArray*>(mcj_check_null(a));
    return rt_Arrays_binarySearch_I_range(arr, 0, arr->length, key);
}
int32_t rt_Arrays_binarySearch_I_range(McjObj* a, int32_t from, int32_t to, int32_t key) {
    auto* arr = static_cast<McjIntArray*>(mcj_check_null(a));
    check_range(arr->length, from, to);
    return bsearch_impl(arr->elems.data(), from, to, key,
                        [](int32_t x, int32_t y) { return (x < y) ? -1 : ((x > y) ? 1 : 0); });
}
int32_t rt_Arrays_binarySearch_J(McjObj* a, int64_t key) {
    auto* arr = static_cast<McjLongArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, key,
                        [](int64_t x, int64_t y) { return (x < y) ? -1 : ((x > y) ? 1 : 0); });
}
int32_t rt_Arrays_binarySearch_F(McjObj* a, float key) {
    auto* arr = static_cast<McjFloatArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, key,
                        [](float x, float y) { return rt_Float_compare(x, y); });
}
int32_t rt_Arrays_binarySearch_D(McjObj* a, double key) {
    auto* arr = static_cast<McjDoubleArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, key,
                        [](double x, double y) { return rt_Double_compare(x, y); });
}
int32_t rt_Arrays_binarySearch_Obj(McjObj* a, McjObj* key) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, key,
                        [](McjObj* x, McjObj* y) { mcj_check_null(x); return x->j_compareTo(y); });
}
int32_t rt_Arrays_binarySearch_Obj_Cmp(McjObj* a, McjObj* key, McjObj* cmp) {
    if (!cmp) return rt_Arrays_binarySearch_Obj(a, key);
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    return bsearch_impl(arr->elems.data(), 0, arr->length, key,
                        [cmp](McjObj* x, McjObj* y) { return cmp->j_compare(x, y); });
}

McjObj* rt_Arrays_asList(McjObj* a) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(a));
    auto* list = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    { McjGcDeferGuard _gd; list->items = arr->elems; }
    return list;
}

template <typename ArrT, typename EqFn>
static int32_t prim_mismatch_impl(McjObj* a, McjObj* b, EqFn eq) {
    auto* aa = static_cast<ArrT*>(mcj_check_null(a));
    auto* bb = static_cast<ArrT*>(mcj_check_null(b));
    if (aa == bb) return -1;
    int32_t n = std::min(aa->length, bb->length);
    const auto* pa = aa->elems.data();
    const auto* pb = bb->elems.data();
    for (int32_t i = 0; i < n; ++i) {
        if (!eq(pa[i], pb[i])) return i;
    }
    return (aa->length != bb->length) ? n : -1;
}

template <typename ArrT, typename EqFn>
static int32_t prim_mismatch_range_impl(McjObj* a, int32_t af, int32_t at,
                                        McjObj* b, int32_t bf, int32_t bt, EqFn eq) {
    auto* aa = static_cast<ArrT*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<ArrT*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af, bl = bt - bf, n = std::min(al, bl);
    if (aa == bb && af == bf) return (al != bl) ? n : -1;
    const auto* pa = aa->elems.data() + af;
    const auto* pb = bb->elems.data() + bf;
    for (int32_t i = 0; i < n; ++i) {
        if (!eq(pa[i], pb[i])) return i;
    }
    return (al != bl) ? n : -1;
}

template <typename ArrT>
static int32_t prim_mismatch(McjObj* a, McjObj* b) {
    return prim_mismatch_impl<ArrT>(a, b, [](auto x, auto y) { return x == y; });
}

template <typename ArrT>
static int32_t prim_mismatch_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    return prim_mismatch_range_impl<ArrT>(a, af, at, b, bf, bt, [](auto x, auto y) { return x == y; });
}

#define MCJ_ARRAYS_MISMATCH(suf, ArrT) \
    int32_t rt_Arrays_mismatch_##suf(McjObj* a, McjObj* b) { return prim_mismatch<ArrT>(a, b); } \
    int32_t rt_Arrays_mismatch_##suf##_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) { \
        return prim_mismatch_range<ArrT>(a, af, at, b, bf, bt); \
    }

MCJ_ARRAYS_MISMATCH(Z, McjBoolArray)
MCJ_ARRAYS_MISMATCH(B, McjByteArray)
MCJ_ARRAYS_MISMATCH(C, McjCharArray)
MCJ_ARRAYS_MISMATCH(S, McjShortArray)
MCJ_ARRAYS_MISMATCH(I, McjIntArray)
MCJ_ARRAYS_MISMATCH(J, McjLongArray)
#undef MCJ_ARRAYS_MISMATCH

int32_t rt_Arrays_mismatch_F(McjObj* a, McjObj* b) {
    return prim_mismatch_impl<McjFloatArray>(a, b, java_float_eq);
}
int32_t rt_Arrays_mismatch_F_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    return prim_mismatch_range_impl<McjFloatArray>(a, af, at, b, bf, bt, java_float_eq);
}
int32_t rt_Arrays_mismatch_D(McjObj* a, McjObj* b) {
    return prim_mismatch_impl<McjDoubleArray>(a, b, java_double_eq);
}
int32_t rt_Arrays_mismatch_D_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    return prim_mismatch_range_impl<McjDoubleArray>(a, af, at, b, bf, bt, java_double_eq);
}
int32_t rt_Arrays_mismatch_Obj(McjObj* a, McjObj* b) {
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    if (aa == bb) return -1;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    int32_t n = std::min(aa->length, bb->length);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(i)];
        if (e1 == e2) continue;
        if (!e1 || !e2 || !e1->j_equals(e2)) return i;
    }
    return (aa->length != bb->length) ? n : -1;
}
int32_t rt_Arrays_mismatch_Obj_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af, bl = bt - bf, n = std::min(al, bl);
    if (aa == bb && af == bf) return (al != bl) ? n : -1;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(af + i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(bf + i)];
        if (e1 == e2) continue;
        if (!e1 || !e2 || !e1->j_equals(e2)) return i;
    }
    return (al != bl) ? n : -1;
}
int32_t rt_Arrays_mismatch_Obj_Cmp(McjObj* a, McjObj* b, McjObj* cmp) {
    mcj_check_null(cmp);
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    if (aa == bb) return -1;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    McjGcKeep _kc(cmp);
    int32_t n = std::min(aa->length, bb->length);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(i)];
        if (e1 != e2 && cmp->j_compare(e1, e2) != 0) return i;
    }
    return (aa->length != bb->length) ? n : -1;
}
int32_t rt_Arrays_mismatch_Obj_range_Cmp(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt, McjObj* cmp) {
    mcj_check_null(cmp);
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af, bl = bt - bf, n = std::min(al, bl);
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    McjGcKeep _kc(cmp);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(af + i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(bf + i)];
        if (e1 != e2 && cmp->j_compare(e1, e2) != 0) return i;
    }
    return (al != bl) ? n : -1;
}

template <typename ArrT, typename CmpFn>
static int32_t prim_compare_impl(McjObj* a, McjObj* b, CmpFn cmp) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    auto* aa = static_cast<ArrT*>(a);
    auto* bb = static_cast<ArrT*>(b);
    int32_t n = std::min(aa->length, bb->length);
    const auto* pa = aa->elems.data();
    const auto* pb = bb->elems.data();
    for (int32_t i = 0; i < n; ++i) {
        int32_t c = cmp(pa[i], pb[i]);
        if (c != 0) return c;
    }
    return aa->length - bb->length;
}

template <typename ArrT, typename CmpFn>
static int32_t prim_compare_range_impl(McjObj* a, int32_t af, int32_t at,
                                       McjObj* b, int32_t bf, int32_t bt, CmpFn cmp) {
    auto* aa = static_cast<ArrT*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<ArrT*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af, bl = bt - bf, n = std::min(al, bl);
    if (aa == bb && af == bf) return al - bl;
    const auto* pa = aa->elems.data() + af;
    const auto* pb = bb->elems.data() + bf;
    for (int32_t i = 0; i < n; ++i) {
        int32_t c = cmp(pa[i], pb[i]);
        if (c != 0) return c;
    }
    return al - bl;
}

#define MCJ_ARRAYS_CMP(name, ArrT, expr) \
    int32_t rt_Arrays_##name(McjObj* a, McjObj* b) { \
        return prim_compare_impl<ArrT>(a, b, [](auto x, auto y) -> int32_t { return (expr); }); \
    } \
    int32_t rt_Arrays_##name##_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) { \
        return prim_compare_range_impl<ArrT>(a, af, at, b, bf, bt, [](auto x, auto y) -> int32_t { return (expr); }); \
    }

MCJ_ARRAYS_CMP(compare_Z, McjBoolArray, static_cast<int32_t>(x != 0) - static_cast<int32_t>(y != 0))
MCJ_ARRAYS_CMP(compare_B, McjByteArray, static_cast<int32_t>(x) - static_cast<int32_t>(y))
MCJ_ARRAYS_CMP(compare_C, McjCharArray, static_cast<int32_t>(x) - static_cast<int32_t>(y))
MCJ_ARRAYS_CMP(compare_S, McjShortArray, static_cast<int32_t>(x) - static_cast<int32_t>(y))
MCJ_ARRAYS_CMP(compare_I, McjIntArray, (x < y) ? -1 : ((x == y) ? 0 : 1))
MCJ_ARRAYS_CMP(compare_J, McjLongArray, (x < y) ? -1 : ((x == y) ? 0 : 1))
MCJ_ARRAYS_CMP(compare_F, McjFloatArray, rt_Float_compare(x, y))
MCJ_ARRAYS_CMP(compare_D, McjDoubleArray, rt_Double_compare(x, y))
MCJ_ARRAYS_CMP(compareUnsigned_B, McjByteArray, static_cast<int32_t>(static_cast<uint8_t>(x)) - static_cast<int32_t>(static_cast<uint8_t>(y)))
MCJ_ARRAYS_CMP(compareUnsigned_S, McjShortArray, static_cast<int32_t>(static_cast<uint16_t>(x)) - static_cast<int32_t>(static_cast<uint16_t>(y)))
MCJ_ARRAYS_CMP(compareUnsigned_I, McjIntArray, (static_cast<uint32_t>(x) < static_cast<uint32_t>(y)) ? -1 : ((x == y) ? 0 : 1))
MCJ_ARRAYS_CMP(compareUnsigned_J, McjLongArray, (static_cast<uint64_t>(x) < static_cast<uint64_t>(y)) ? -1 : ((x == y) ? 0 : 1))
#undef MCJ_ARRAYS_CMP

int32_t rt_Arrays_compare_Obj(McjObj* a, McjObj* b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    auto* aa = static_cast<McjObjArray*>(a);
    auto* bb = static_cast<McjObjArray*>(b);
    int32_t n = std::min(aa->length, bb->length);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(i)];
        if (e1 == e2) continue;
        if (!e1) return -1;
        if (!e2) return 1;
        int32_t c = e1->j_compareTo(e2);
        if (c != 0) return c;
    }
    return aa->length - bb->length;
}
int32_t rt_Arrays_compare_Obj_range(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt) {
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af, bl = bt - bf, n = std::min(al, bl);
    if (aa == bb && af == bf) return al - bl;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(af + i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(bf + i)];
        if (e1 == e2) continue;
        if (!e1) return -1;
        if (!e2) return 1;
        int32_t c = e1->j_compareTo(e2);
        if (c != 0) return c;
    }
    return al - bl;
}
int32_t rt_Arrays_compare_Obj_Cmp(McjObj* a, McjObj* b, McjObj* cmp) {
    mcj_check_null(cmp);
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    McjGcKeep _kc(cmp);
    auto* aa = static_cast<McjObjArray*>(a);
    auto* bb = static_cast<McjObjArray*>(b);
    int32_t n = std::min(aa->length, bb->length);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(i)];
        if (e1 != e2) {
            int32_t c = cmp->j_compare(e1, e2);
            if (c != 0) return c;
        }
    }
    return aa->length - bb->length;
}
int32_t rt_Arrays_compare_Obj_range_Cmp(McjObj* a, int32_t af, int32_t at, McjObj* b, int32_t bf, int32_t bt, McjObj* cmp) {
    mcj_check_null(cmp);
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    check_range(aa->length, af, at);
    auto* bb = static_cast<McjObjArray*>(mcj_check_null(b));
    check_range(bb->length, bf, bt);
    int32_t al = at - af, bl = bt - bf, n = std::min(al, bl);
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    McjGcKeep _kc(cmp);
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e1 = aa->elems[static_cast<size_t>(af + i)];
        McjObj* e2 = bb->elems[static_cast<size_t>(bf + i)];
        if (e1 != e2) {
            int32_t c = cmp->j_compare(e1, e2);
            if (c != 0) return c;
        }
    }
    return al - bl;
}
McjObj* rt_Arrays_stream_Obj(McjObj* a) { return rt_Stream_of_arr(a); }
McjObj* rt_Arrays_stream_I(McjObj* a) { return rt_IntStream_of_arr(a); }
McjObj* rt_Arrays_stream_Obj_II(McjObj* a, int32_t start, int32_t end) {
    auto* aa = static_cast<McjObjArray*>(mcj_check_null(a));
    if (start > end) mcj_throw_iae();
    if (start < 0 || end > aa->length) mcj_throw_aioobe(start < 0 ? start : end, aa->length);
    auto* sub = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, end - start);
    for (int32_t i = start; i < end; ++i) sub->elems[static_cast<size_t>(i - start)] = aa->elems[static_cast<size_t>(i)];
    return rt_Stream_of_arr(sub);
}
McjObj* rt_Arrays_stream_I_II(McjObj* a, int32_t start, int32_t end) {
    auto* aa = static_cast<McjIntArray*>(mcj_check_null(a));
    if (start > end) mcj_throw_iae();
    if (start < 0 || end > aa->length) mcj_throw_aioobe(start < 0 ? start : end, aa->length);
    auto* sub = static_cast<McjIntArray*>(mcj_new_prim_array(10, end - start));
    for (int32_t i = start; i < end; ++i) sub->elems[static_cast<size_t>(i - start)] = aa->elems[static_cast<size_t>(i)];
    return rt_IntStream_of_arr(sub);
}
