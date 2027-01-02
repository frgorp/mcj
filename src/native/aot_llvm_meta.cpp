#include "native/aot_llvm.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <sstream>
#include <unordered_set>

namespace mcj {

namespace {

// Match McjObjHooks 46 function pointer slots (indices 0..45 correspond to struct fields [3..48])
enum HookSlot : int {
    HK_TO_STRING = 0,
    HK_EQUALS,
    HK_HASH_CODE,
    HK_CLONE,
    HK_COMPARE_TO,
    HK_COMPARE,
    HK_RUN,
    HK_CLOSE,
    HK_ITERATOR,
    HK_HAS_NEXT,
    HK_NEXT,
    HK_CS_LENGTH,
    HK_CS_CHAR_AT,
    HK_APPLY,
    HK_BI_APPLY,
    HK_TEST,
    HK_ACCEPT,
    HK_BI_ACCEPT,
    HK_GET,
    HK_REMOVE_ELDEST,
    HK_NUM_INT,
    HK_NUM_LONG,
    HK_NUM_FLOAT,
    HK_NUM_DOUBLE,
    HK_IS_READ,
    HK_IS_READ_BUF,
    HK_IS_SKIP,
    HK_IS_AVAILABLE,
    HK_IS_CLOSE,
    HK_IS_MARK,
    HK_IS_RESET,
    HK_IS_MARK_SUPP,
    HK_OS_WRITE,
    HK_OS_WRITE_BUF,
    HK_OS_FLUSH,
    HK_OS_CLOSE,
    HK_RDR_READ,
    HK_RDR_READ_BUF,
    HK_RDR_READY,
    HK_RDR_CLOSE,
    HK_WR_WRITE_CHAR,
    HK_WR_WRITE_BUF,
    HK_WR_WRITE_STR,
    HK_WR_FLUSH,
    HK_WR_CLOSE,
    HK_RND_NEXT,
    HK_SLOT_COUNT = 46,
};

struct DirectObjHookSpec {
    HookSlot slot;
    const char* jname;
    const char* jdesc;
    bool requires_charseq;
};

constexpr DirectObjHookSpec kDirectObjHooks[] = {
    {HK_TO_STRING,  "toString",  "()Ljava/lang/String;", false},
    {HK_EQUALS,     "equals",    "(Ljava/lang/Object;)Z", false},
    {HK_HASH_CODE,  "hashCode",  "()I", false},
    {HK_CLONE,      "clone",     "()Ljava/lang/Object;", false},
    {HK_COMPARE_TO, "compareTo", "(Ljava/lang/Object;)I", false},
    {HK_COMPARE,    "compare",   "(Ljava/lang/Object;Ljava/lang/Object;)I", false},
    {HK_RUN,        "run",       "()V", false},
    {HK_CLOSE,      "close",     "()V", false},
    {HK_ITERATOR,   "iterator",  "()Ljava/util/Iterator;", false},
    {HK_HAS_NEXT,   "hasNext",   "()Z", false},
    {HK_NEXT,       "next",      "()Ljava/lang/Object;", false},
    {HK_CS_LENGTH,  "length",    "()I", true},
    {HK_CS_CHAR_AT, "charAt",    "(I)C", true},
    {HK_APPLY,      "apply",     "(Ljava/lang/Object;)Ljava/lang/Object;", false},
    {HK_BI_APPLY,   "apply",     "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", false},
    {HK_TEST,       "test",      "(Ljava/lang/Object;)Z", false},
    {HK_ACCEPT,     "accept",    "(Ljava/lang/Object;)V", false},
    {HK_BI_ACCEPT,  "accept",    "(Ljava/lang/Object;Ljava/lang/Object;)V", false},
    {HK_GET,        "get",       "()Ljava/lang/Object;", false},
};

struct BaseHookMapping {
    HookSlot slot;
    const char* java_base;
    int32_t min_bk;
    int32_t max_bk; // inclusive, or checked specially
    const char* jname;
    const char* jdesc;
};

bool base_kind_matches_family(int32_t bk, const char* java_base) {
    std::string_view jb(java_base);
    if (jb == "java/io/InputStream") {
        return bk == MCJ_BK_INPUT_STREAM || bk == MCJ_BK_FILTER_INPUT_STREAM ||
               bk == MCJ_BK_BYTEARRAY_INPUT_STREAM;
    }
    if (jb == "java/io/OutputStream") {
        return bk == MCJ_BK_OUTPUT_STREAM || bk == MCJ_BK_FILTER_OUTPUT_STREAM ||
               bk == MCJ_BK_DATA_OUTPUT_STREAM || bk == MCJ_BK_PRINT_STREAM ||
               bk == MCJ_BK_BYTEARRAY_OUTPUT_STREAM;
    }
    if (jb == "java/io/Reader") return bk == MCJ_BK_READER;
    if (jb == "java/io/Writer") return bk == MCJ_BK_WRITER;
    if (jb == "java/util/Random") return bk == MCJ_BK_RANDOM;
    if (jb == "java/util/LinkedHashMap") return bk == MCJ_BK_MAP;
    if (jb == "java/lang/Number") return bk == MCJ_BK_NUMBER;
    return false;
}

constexpr BaseHookMapping kBaseHookMappings[] = {
    {HK_NUM_INT,       "java/lang/Number",        0, 0, "intValue",          "()I"},
    {HK_NUM_LONG,      "java/lang/Number",        0, 0, "longValue",         "()J"},
    {HK_NUM_FLOAT,     "java/lang/Number",        0, 0, "floatValue",        "()F"},
    {HK_NUM_DOUBLE,    "java/lang/Number",        0, 0, "doubleValue",       "()D"},
    {HK_IS_READ,       "java/io/InputStream",     0, 0, "read",              "()I"},
    {HK_IS_READ_BUF,   "java/io/InputStream",     0, 0, "read",              "([BII)I"},
    {HK_IS_SKIP,       "java/io/InputStream",     0, 0, "skip",              "(J)J"},
    {HK_IS_AVAILABLE,  "java/io/InputStream",     0, 0, "available",         "()I"},
    {HK_IS_CLOSE,      "java/io/InputStream",     0, 0, "close",             "()V"},
    {HK_IS_MARK,       "java/io/InputStream",     0, 0, "mark",              "(I)V"},
    {HK_IS_RESET,      "java/io/InputStream",     0, 0, "reset",             "()V"},
    {HK_IS_MARK_SUPP,  "java/io/InputStream",     0, 0, "markSupported",     "()Z"},
    {HK_OS_WRITE,      "java/io/OutputStream",    0, 0, "write",             "(I)V"},
    {HK_OS_WRITE_BUF,  "java/io/OutputStream",    0, 0, "write",             "([BII)V"},
    {HK_OS_FLUSH,      "java/io/OutputStream",    0, 0, "flush",             "()V"},
    {HK_OS_CLOSE,      "java/io/OutputStream",    0, 0, "close",             "()V"},
    {HK_RDR_READ,      "java/io/Reader",          0, 0, "read",              "()I"},
    {HK_RDR_READ_BUF,  "java/io/Reader",          0, 0, "read",              "([CII)I"},
    {HK_RDR_READY,     "java/io/Reader",          0, 0, "ready",             "()Z"},
    {HK_RDR_CLOSE,     "java/io/Reader",          0, 0, "close",             "()V"},
    {HK_WR_WRITE_CHAR, "java/io/Writer",          0, 0, "write",             "(I)V"},
    {HK_WR_WRITE_BUF,  "java/io/Writer",          0, 0, "write",             "([CII)V"},
    {HK_WR_WRITE_STR,  "java/io/Writer",          0, 0, "write",             "(Ljava/lang/String;II)V"},
    {HK_WR_FLUSH,      "java/io/Writer",          0, 0, "flush",             "()V"},
    {HK_WR_CLOSE,      "java/io/Writer",          0, 0, "close",             "()V"},
    {HK_RND_NEXT,      "java/util/Random",        0, 0, "next",              "(I)I"},
    {HK_REMOVE_ELDEST, "java/util/LinkedHashMap", 0, 0, "removeEldestEntry", "(Ljava/util/Map$Entry;)Z"},
};

struct PrimFuncAdapterSpec {
    const char* iface;
    HookSlot slot;
    const char* jname;
    const char* jdesc;
    const char* hook_ret;     // "ptr", "i32", "void"
    int hook_nargs;           // 0, 1, 2 (all ptr besides self)
    const char* unbox0;       // nullptr, "mcjc_unbox_int", "mcjc_unbox_long", "mcjc_unbox_double"
    const char* arg0_ty;      // nullptr, "ptr", "i32", "i64", "double"
    const char* unbox1;       // nullptr or unbox fn
    const char* arg1_ty;      // nullptr or ty
    const char* box_ret;      // nullptr, "mcjc_box_int", "mcjc_box_long", "mcjc_box_double", "mcjc_box_bool"
    const char* call_ret_ty;  // "ptr", "i32", "i64", "double", "void"
};

constexpr PrimFuncAdapterSpec kPrimAdapters[] = {
    {"java/util/function/IntPredicate",        HK_TEST,      "test",          "(I)Z",                  "i32",  1, "mcjc_unbox_int",    "i32",    nullptr,             nullptr,  nullptr,           "i32"},
    {"java/util/function/LongPredicate",       HK_TEST,      "test",          "(J)Z",                  "i32",  1, "mcjc_unbox_long",   "i64",    nullptr,             nullptr,  nullptr,           "i32"},
    {"java/util/function/DoublePredicate",     HK_TEST,      "test",          "(D)Z",                  "i32",  1, "mcjc_unbox_double", "double", nullptr,             nullptr,  nullptr,           "i32"},
    {"java/util/function/IntConsumer",         HK_ACCEPT,    "accept",        "(I)V",                  "void", 1, "mcjc_unbox_int",    "i32",    nullptr,             nullptr,  nullptr,           "void"},
    {"java/util/function/LongConsumer",        HK_ACCEPT,    "accept",        "(J)V",                  "void", 1, "mcjc_unbox_long",   "i64",    nullptr,             nullptr,  nullptr,           "void"},
    {"java/util/function/DoubleConsumer",      HK_ACCEPT,    "accept",        "(D)V",                  "void", 1, "mcjc_unbox_double", "double", nullptr,             nullptr,  nullptr,           "void"},
    {"java/util/function/ObjIntConsumer",      HK_BI_ACCEPT, "accept",        "(Ljava/lang/Object;I)V","void", 2, nullptr,             "ptr",    "mcjc_unbox_int",    "i32",    nullptr,           "void"},
    {"java/util/function/ObjLongConsumer",     HK_BI_ACCEPT, "accept",        "(Ljava/lang/Object;J)V","void", 2, nullptr,             "ptr",    "mcjc_unbox_long",   "i64",    nullptr,           "void"},
    {"java/util/function/ObjDoubleConsumer",   HK_BI_ACCEPT, "accept",        "(Ljava/lang/Object;D)V","void", 2, nullptr,             "ptr",    "mcjc_unbox_double", "double", nullptr,           "void"},
    {"java/util/function/IntUnaryOperator",    HK_APPLY,     "applyAsInt",    "(I)I",                  "ptr",  1, "mcjc_unbox_int",    "i32",    nullptr,             nullptr,  "mcjc_box_int",    "i32"},
    {"java/util/function/IntFunction",         HK_APPLY,     "apply",         "(I)Ljava/lang/Object;", "ptr",  1, "mcjc_unbox_int",    "i32",    nullptr,             nullptr,  nullptr,           "ptr"},
    {"java/util/function/ToIntFunction",       HK_APPLY,     "applyAsInt",    "(Ljava/lang/Object;)I", "ptr",  1, nullptr,             "ptr",    nullptr,             nullptr,  "mcjc_box_int",    "i32"},
    {"java/util/function/LongUnaryOperator",   HK_APPLY,     "applyAsLong",   "(J)J",                  "ptr",  1, "mcjc_unbox_long",   "i64",    nullptr,             nullptr,  "mcjc_box_long",   "i64"},
    {"java/util/function/LongFunction",        HK_APPLY,     "apply",         "(J)Ljava/lang/Object;", "ptr",  1, "mcjc_unbox_long",   "i64",    nullptr,             nullptr,  nullptr,           "ptr"},
    {"java/util/function/ToLongFunction",      HK_APPLY,     "applyAsLong",   "(Ljava/lang/Object;)J", "ptr",  1, nullptr,             "ptr",    nullptr,             nullptr,  "mcjc_box_long",   "i64"},
    {"java/util/function/DoubleUnaryOperator", HK_APPLY,     "applyAsDouble", "(D)D",                  "ptr",  1, "mcjc_unbox_double", "double", nullptr,             nullptr,  "mcjc_box_double", "double"},
    {"java/util/function/DoubleFunction",      HK_APPLY,     "apply",         "(D)Ljava/lang/Object;", "ptr",  1, "mcjc_unbox_double", "double", nullptr,             nullptr,  nullptr,           "ptr"},
    {"java/util/function/ToDoubleFunction",    HK_APPLY,     "applyAsDouble", "(Ljava/lang/Object;)D", "ptr",  1, nullptr,             "ptr",    nullptr,             nullptr,  "mcjc_box_double", "double"},
    {"java/util/function/IntToLongFunction",   HK_APPLY,     "applyAsLong",   "(I)J",                  "ptr",  1, "mcjc_unbox_int",    "i32",    nullptr,             nullptr,  "mcjc_box_long",   "i64"},
    {"java/util/function/IntToDoubleFunction", HK_APPLY,     "applyAsDouble", "(I)D",                  "ptr",  1, "mcjc_unbox_int",    "i32",    nullptr,             nullptr,  "mcjc_box_double", "double"},
    {"java/util/function/LongToIntFunction",   HK_APPLY,     "applyAsInt",    "(J)I",                  "ptr",  1, "mcjc_unbox_long",   "i64",    nullptr,             nullptr,  "mcjc_box_int",    "i32"},
    {"java/util/function/LongToDoubleFunction",HK_APPLY,     "applyAsDouble", "(J)D",                  "ptr",  1, "mcjc_unbox_long",   "i64",    nullptr,             nullptr,  "mcjc_box_double", "double"},
    {"java/util/function/DoubleToIntFunction", HK_APPLY,     "applyAsInt",    "(D)I",                  "ptr",  1, "mcjc_unbox_double", "double", nullptr,             nullptr,  "mcjc_box_int",    "i32"},
    {"java/util/function/DoubleToLongFunction",HK_APPLY,     "applyAsLong",   "(D)J",                  "ptr",  1, "mcjc_unbox_double", "double", nullptr,             nullptr,  "mcjc_box_long",   "i64"},
    {"java/util/function/IntBinaryOperator",   HK_BI_APPLY,  "applyAsInt",    "(II)I",                 "ptr",  2, "mcjc_unbox_int",    "i32",    "mcjc_unbox_int",    "i32",    "mcjc_box_int",    "i32"},
    {"java/util/function/LongBinaryOperator",  HK_BI_APPLY,  "applyAsLong",   "(JJ)J",                 "ptr",  2, "mcjc_unbox_long",   "i64",    "mcjc_unbox_long",   "i64",    "mcjc_box_long",   "i64"},
    {"java/util/function/DoubleBinaryOperator",HK_BI_APPLY,  "applyAsDouble", "(DD)D",                 "ptr",  2, "mcjc_unbox_double", "double", "mcjc_unbox_double", "double", "mcjc_box_double", "double"},
    {"java/util/function/IntSupplier",         HK_GET,       "getAsInt",      "()I",                   "ptr",  0, nullptr,             nullptr,  nullptr,             nullptr,  "mcjc_box_int",    "i32"},
    {"java/util/function/LongSupplier",        HK_GET,       "getAsLong",     "()J",                   "ptr",  0, nullptr,             nullptr,  nullptr,             nullptr,  "mcjc_box_long",   "i64"},
    {"java/util/function/DoubleSupplier",      HK_GET,       "getAsDouble",   "()D",                   "ptr",  0, nullptr,             nullptr,  nullptr,             nullptr,  "mcjc_box_double", "double"},
    {"java/util/function/BooleanSupplier",     HK_GET,       "getAsBoolean",  "()Z",                   "ptr",  0, nullptr,             nullptr,  nullptr,             nullptr,  "mcjc_box_bool",   "i32"},
};

std::string emit_prim_hook_adapter(LlvmTuEmitter& em, const std::string& adapter_name,
                                   const PrimFuncAdapterSpec& pa, const std::string& target_fn) {
    em.reset_regs();
    em.mark_defined_fn(adapter_name);

    std::string target_params = "ptr";
    if (pa.arg0_ty) target_params += std::string(", ") + pa.arg0_ty;
    if (pa.arg1_ty) target_params += std::string(", ") + pa.arg1_ty;
    em.decl_fn(target_fn, pa.call_ret_ty, target_params);

    em.body() << "define internal " << pa.hook_ret << " @" << adapter_name << "(ptr %self";
    if (pa.hook_nargs >= 1) em.body() << ", ptr %a0";
    if (pa.hook_nargs >= 2) em.body() << ", ptr %a1";
    em.body() << ") uwtable {\nentry:\n";

    std::string call_args = "ptr %self";
    if (pa.arg0_ty) {
        if (pa.unbox0) {
            em.decl_fn(pa.unbox0, pa.arg0_ty, "ptr");
            std::string u0 = em.next_reg();
            em.body() << "  " << u0 << " = call " << pa.arg0_ty << " @" << pa.unbox0 << "(ptr %a0)\n";
            call_args += std::string(", ") + pa.arg0_ty + " " + u0;
        } else {
            call_args += ", ptr %a0";
        }
    }
    if (pa.arg1_ty) {
        if (pa.unbox1) {
            em.decl_fn(pa.unbox1, pa.arg1_ty, "ptr");
            std::string u1 = em.next_reg();
            em.body() << "  " << u1 << " = call " << pa.arg1_ty << " @" << pa.unbox1 << "(ptr %a1)\n";
            call_args += std::string(", ") + pa.arg1_ty + " " + u1;
        } else {
            call_args += ", ptr %a1";
        }
    }

    if (std::string_view(pa.call_ret_ty) == "void") {
        em.body() << "  call void @" << target_fn << "(" << call_args << ")\n  ret void\n}\n\n";
    } else {
        std::string r = em.next_reg();
        em.body() << "  " << r << " = call " << pa.call_ret_ty << " @" << target_fn << "(" << call_args << ")\n";
        if (pa.box_ret) {
            em.decl_fn(pa.box_ret, "ptr", pa.call_ret_ty);
            std::string b = em.next_reg();
            em.body() << "  " << b << " = call ptr @" << pa.box_ret << "(" << pa.call_ret_ty << " " << r << ")\n"
                      << "  ret ptr " << b << "\n}\n\n";
        } else {
            em.body() << "  ret " << pa.hook_ret << " " << r << "\n}\n\n";
        }
    }
    return "@" + adapter_name;
}

std::string emit_hooks_struct_global(LlvmTuEmitter& em, const std::string& hooks_sym,
                                     int32_t base_kind, const std::vector<uint32_t>& ref_offsets,
                                     const std::array<std::string, HK_SLOT_COUNT>& slots) {
    std::string refs_sym = "null";
    if (!ref_offsets.empty()) {
        refs_sym = "@.refs." + std::to_string(em.next_tu_id());
        std::ostringstream rd;
        rd << refs_sym << " = private unnamed_addr constant [" << ref_offsets.size() << " x i32] [";
        for (size_t i = 0; i < ref_offsets.size(); ++i) {
            if (i) rd << ", ";
            rd << "i32 " << ref_offsets[i];
        }
        rd << "], align 4";
        em.add_module_global(rd.str());
    }
    em.mark_defined_global(hooks_sym);
    em.body() << "@" << hooks_sym << " = internal constant %McjObjHooks { i32 " << base_kind
              << ", i32 " << ref_offsets.size() << ", ptr " << refs_sym;
    for (int i = 0; i < HK_SLOT_COUNT; ++i) {
        em.body() << ", ptr " << (slots[i].empty() ? "null" : slots[i]);
    }
    em.body() << " }, align 8\n";
    return "@" + hooks_sym;
}

std::string anno_desc_to_internal_ll(const std::string& desc) {
    if (desc.size() >= 2 && desc.front() == 'L' && desc.back() == ';') return desc.substr(1, desc.size() - 2);
    return desc;
}

std::string infer_anno_val_desc_ll(const ParsedAnnoValue& v) {
    switch (v.kind) {
        case ParsedAnnoValue::BOOLEAN: return "Z";
        case ParsedAnnoValue::BYTE: return "B";
        case ParsedAnnoValue::CHAR: return "C";
        case ParsedAnnoValue::SHORT: return "S";
        case ParsedAnnoValue::INT: return "I";
        case ParsedAnnoValue::LONG: return "J";
        case ParsedAnnoValue::FLOAT: return "F";
        case ParsedAnnoValue::DOUBLE: return "D";
        case ParsedAnnoValue::STRING: return "Ljava/lang/String;";
        case ParsedAnnoValue::CLASS: return "Ljava/lang/Class;";
        case ParsedAnnoValue::ENUM: return v.s1;
        case ParsedAnnoValue::ANNOTATION: return v.nested.empty() ? "Ljava/lang/Object;" : v.nested[0].type_desc;
        case ParsedAnnoValue::ARRAY:
            return v.array.empty() ? "[Ljava/lang/Object;" : ("[" + infer_anno_val_desc_ll(v.array[0]));
    }
    return "Ljava/lang/Object;";
}

// Convert McjSlot[] to native arguments, then pack the result in a single slot.
// Both ordinary methods and SAMs may escape into an independently compiled DSO.
void emit_trampoline_call(LlvmTuEmitter& em, const std::string& fn, const std::string& desc, bool is_stat) {
    auto mp = parse_method_param_descs(desc);
    std::string ret = parse_method_return_desc(desc);
    std::string rty = llvm_type_for_desc(ret);
    em.decl_fn(fn, rty, llvm_params_sig(mp, !is_stat));
    std::string args_ir;
    bool first = true;
    if (!is_stat) { args_ir = "ptr %self"; first = false; }
    for (size_t pi = 0; pi < mp.size(); ++pi) {
        if (!first) args_ir += ", ";
        std::string pty = llvm_type_for_desc(mp[pi]);
        std::string ap = em.next_reg(), av = em.next_reg();
        em.body() << "  " << ap << " = getelementptr inbounds i64, ptr %args, i64 " << pi << "\n"
                  << "  " << av << " = load " << pty << ", ptr " << ap
                  << ", align " << llvm_align_for_desc(mp[pi]) << "\n";
        args_ir += pty + " " + av;
        first = false;
    }
    if (ret == "V") {
        em.body() << "  call void @" << fn << "(" << args_ir << ")\n  ret i64 0\n}\n\n";
    } else {
        std::string rv = em.next_reg();
        em.body() << "  " << rv << " = call " << rty << " @" << fn << "(" << args_ir << ")\n";
        if (rty == "i64") {
            em.body() << "  ret i64 " << rv << "\n}\n\n";
        } else if (rty == "i32") {
            std::string r64 = em.next_reg();
            em.body() << "  " << r64 << " = zext i32 " << rv << " to i64\n  ret i64 " << r64 << "\n}\n\n";
        } else if (rty == "float") {
            std::string ri = em.next_reg(), r64 = em.next_reg();
            em.body() << "  " << ri << " = bitcast float " << rv << " to i32\n"
                      << "  " << r64 << " = zext i32 " << ri << " to i64\n  ret i64 " << r64 << "\n}\n\n";
        } else if (rty == "double") {
            std::string r64 = em.next_reg();
            em.body() << "  " << r64 << " = bitcast double " << rv << " to i64\n  ret i64 " << r64 << "\n}\n\n";
        } else {
            std::string r64 = em.next_reg();
            em.body() << "  " << r64 << " = ptrtoint ptr " << rv << " to i64\n  ret i64 " << r64 << "\n}\n\n";
        }
    }
}

} // namespace

// ============================================================================
// Per-Class Pure LLVM IR Metadata, Hooks, Clinit, Static Fields & Trampolines
// ============================================================================

void llvm_emit_class_metadata(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                              const ParsedClass& cls) {
    const ParsedClass* c = &cls;
    std::string cm = aot_mangle(c->name);
    const ClassLayout* cl = lay.find_class_layout(c->name);
    int32_t bk = cl ? cl->base_kind : MCJ_BK_OBJ;
    uint32_t total_sz = cl ? cl->total_size : lay.target().base_user_offset[MCJ_BK_OBJ];

    // 1. Static field globals
    std::vector<std::pair<std::string, std::string>> str_sfield_inits;
    std::vector<std::string> ref_sfields;
    for (const auto& f : c->fields) {
        if (!(f.access_flags & ACC_STATIC)) continue;
        std::string sf = aot_sfield_name(c->name, f.name, f.descriptor);
        std::string ty = llvm_type_for_desc(f.descriptor);
        em.mark_defined_global(sf);
        em.body() << "@" << sf << " = global " << ty << " ";
        if (f.const_value.kind == ConstValue::INT) {
            em.body() << static_cast<int32_t>(f.const_value.i);
        } else if (f.const_value.kind == ConstValue::LONG) {
            em.body() << f.const_value.i;
        } else if (f.const_value.kind == ConstValue::FLOAT) {
            em.body() << llvm_float_bits_const(static_cast<uint32_t>(f.const_value.raw_bits));
        } else if (f.const_value.kind == ConstValue::DOUBLE) {
            em.body() << llvm_double_bits_const(f.const_value.raw_bits);
        } else {
            em.body() << llvm_zero_for_desc(f.descriptor);
        }
        em.body() << ", align " << llvm_align_for_desc(f.descriptor) << "\n";
        if (f.const_value.kind == ConstValue::STRING) {
            str_sfield_inits.push_back({sf, f.const_value.s});
        }
        if (is_ref_desc(f.descriptor)) {
            ref_sfields.push_back(sf);
        }
    }

    // 2. McjClinitState + clinit_body_<cls> + fast-path inline-atomic clinit_<cls>
    std::string st_sym = aot_clinit_state_name(c->name);
    std::string body_sym = aot_clinit_body_name(c->name);
    std::string clinit_sym = aot_clinit_name(c->name);
    std::string ci_sym = aot_ci_name(c->name);

    const bool clinit_noop = ctx.clinit_is_noop(c->name);
    em.mark_defined_global(st_sym);
    em.body() << "@" << st_sym << " = global %McjClinitState "
              << (clinit_noop ? "{ i32 2, i64 0 }" : "zeroinitializer") << ", align 8\n";

    if (clinit_noop) {
        em.mark_defined_fn(clinit_sym);
        em.body() << "define void @" << clinit_sym << "() uwtable nounwind {\nentry:\n  ret void\n}\n\n";
    } else {
        em.mark_defined_fn(body_sym);
        em.body() << "define internal void @" << body_sym << "() uwtable {\nentry:\n";
        if (!(c->access_flags & ACC_INTERFACE) && !c->super_name.empty() && ctx.find_class(c->super_name) &&
            !ctx.clinit_is_noop(c->super_name)) {
            std::string sup_cl = aot_clinit_name(c->super_name);
            em.decl_fn(sup_cl, "void", "");
            em.body() << "  call void @" << sup_cl << "()\n";
        }
        if (!(c->access_flags & ACC_INTERFACE)) {
            for (const auto& def_if : ctx.default_method_superinterfaces(*c)) {
                if (ctx.clinit_is_noop(def_if)) continue;
                std::string if_cl = aot_clinit_name(def_if);
                em.decl_fn(if_cl, "void", "");
                em.body() << "  call void @" << if_cl << "()\n";
            }
        }
        for (const auto& m : c->methods) {
            if (m.name == "<clinit>" && m.descriptor == "()V" && ctx.is_method_compiled(*c, m)) {
                std::string fn = aot_fn_name(c->name, m.name, m.descriptor);
                em.decl_fn(fn, "void", "");
                em.body() << "  call void @" << fn << "()\n";
                break;
            }
        }
        em.body() << "  ret void\n}\n\n";

        em.mark_defined_fn(clinit_sym);
        em.decl_fn("mcjc_clinit_exec_slow", "void", "ptr, ptr, ptr");
        em.body() << "define void @" << clinit_sym << "() uwtable {\nentry:\n"
                  << "  %st = load atomic i32, ptr @" << st_sym << " acquire, align 4\n"
                  << "  %done = icmp eq i32 %st, 2\n"
                  << "  br i1 %done, label %r, label %slow" << em.cold_edge(false) << "\n"
                  << "r:\n"
                  << "  ret void\n"
                  << "slow:\n"
                  << "  call void @mcjc_clinit_exec_slow(ptr @" << st_sym << ", ptr @" << ci_sym
                  << ", ptr @" << body_sym << ")\n"
                  << "  ret void\n}\n\n";
    }

    // 3. McjObjHooks (all 49 slots: base_kind, ref_offsets, direct hooks, prim-func adapters, base hooks)
    std::array<std::string, HK_SLOT_COUNT> hook_slots;
    bool is_charseq = ctx.class_has_superiface(c->name, "java/lang/CharSequence");
    for (const auto& hk : kDirectObjHooks) {
        if (hk.requires_charseq && !is_charseq) continue;
        if (!ctx.has_defining_class_for_sig(hk.jname, hk.jdesc)) continue;
        const ParsedClass* impl = ctx.resolve_virtual_impl(c->name, c->name, hk.jname, hk.jdesc);
        if (!impl || !ctx.is_sig_compiled(impl, hk.jname, hk.jdesc)) continue;
        std::string fn = aot_fn_name(impl->name, hk.jname, hk.jdesc);
        auto ps = parse_method_param_descs(hk.jdesc);
        std::string rt = parse_method_return_desc(hk.jdesc);
        em.decl_fn(fn, llvm_type_for_desc(rt), llvm_params_sig(ps, true));
        hook_slots[hk.slot] = "@" + fn;
    }
    if (hook_slots[HK_GET].empty() && ctx.class_has_superiface(c->name, "java/util/concurrent/Callable") &&
        ctx.has_defining_class_for_sig("call", "()Ljava/lang/Object;")) {
        const ParsedClass* impl = ctx.resolve_virtual_impl(c->name, c->name, "call", "()Ljava/lang/Object;");
        if (impl && ctx.is_sig_compiled(impl, "call", "()Ljava/lang/Object;")) {
            std::string fn = aot_fn_name(impl->name, "call", "()Ljava/lang/Object;");
            em.decl_fn(fn, "ptr", "ptr");
            hook_slots[HK_GET] = "@" + fn;
        }
    }
    if (hook_slots[HK_GET].empty() &&
        (ctx.class_has_superiface(c->name, "java/security/PrivilegedAction") ||
         ctx.class_has_superiface(c->name, "java/security/PrivilegedExceptionAction")) &&
        ctx.has_defining_class_for_sig("run", "()Ljava/lang/Object;")) {
        const ParsedClass* impl = ctx.resolve_virtual_impl(c->name, c->name, "run", "()Ljava/lang/Object;");
        if (impl && ctx.is_sig_compiled(impl, "run", "()Ljava/lang/Object;")) {
            std::string fn = aot_fn_name(impl->name, "run", "()Ljava/lang/Object;");
            em.decl_fn(fn, "ptr", "ptr");
            hook_slots[HK_GET] = "@" + fn;
        }
    }
    if (hook_slots[HK_APPLY].empty() && ctx.class_has_superiface(c->name, "java/util/concurrent/ThreadFactory") &&
        ctx.has_defining_class_for_sig("newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;")) {
        const ParsedClass* impl =
            ctx.resolve_virtual_impl(c->name, c->name, "newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;");
        if (impl && ctx.is_sig_compiled(impl, "newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;")) {
            std::string fn = aot_fn_name(impl->name, "newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;");
            em.decl_fn(fn, "ptr", "ptr, ptr");
            hook_slots[HK_APPLY] = "@" + fn;
        }
    }
    if (hook_slots[HK_BI_ACCEPT].empty() &&
        ctx.class_has_superiface(c->name, "java/util/concurrent/RejectedExecutionHandler") &&
        ctx.has_defining_class_for_sig("rejectedExecution",
                                       "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V")) {
        const ParsedClass* impl = ctx.resolve_virtual_impl(
            c->name, c->name, "rejectedExecution",
            "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V");
        if (impl && ctx.is_sig_compiled(
                        impl, "rejectedExecution",
                        "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V")) {
            std::string fn = aot_fn_name(
                impl->name, "rejectedExecution",
                "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V");
            em.decl_fn(fn, "void", "ptr, ptr, ptr");
            hook_slots[HK_BI_ACCEPT] = "@" + fn;
        }
    }
    if (hook_slots[HK_COMPARE].empty() && ctx.class_has_superiface(c->name, "java/io/FilenameFilter") &&
        !ctx.class_has_superiface(c->name, "java/util/Comparator") &&
        ctx.has_defining_class_for_sig("accept", "(Ljava/io/File;Ljava/lang/String;)Z")) {
        const ParsedClass* impl =
            ctx.resolve_virtual_impl(c->name, c->name, "accept", "(Ljava/io/File;Ljava/lang/String;)Z");
        if (impl && ctx.is_sig_compiled(impl, "accept", "(Ljava/io/File;Ljava/lang/String;)Z")) {
            std::string fn = aot_fn_name(impl->name, "accept", "(Ljava/io/File;Ljava/lang/String;)Z");
            em.decl_fn(fn, "i32", "ptr, ptr, ptr");
            hook_slots[HK_COMPARE] = "@" + fn;
        }
    }
    for (const auto& pa : kPrimAdapters) {
        if (!hook_slots[pa.slot].empty()) continue; // boxed override wins
        if (!ctx.has_defining_class_for_sig(pa.jname, pa.jdesc)) continue;
        if (!ctx.class_has_superiface(c->name, pa.iface)) continue;
        const ParsedClass* impl = ctx.resolve_virtual_impl(c->name, c->name, pa.jname, pa.jdesc);
        if (!impl || !ctx.is_sig_compiled(impl, pa.jname, pa.jdesc)) continue;
        std::string fn = aot_fn_name(impl->name, pa.jname, pa.jdesc);
        std::string aname = "hk_pf_" + cm + "_" + std::to_string(int(pa.slot));
        hook_slots[pa.slot] = emit_prim_hook_adapter(em, aname, pa, fn);
    }
    for (const auto& bh : kBaseHookMappings) {
        if (!base_kind_matches_family(bk, bh.java_base)) continue;
        if (!ctx.has_defining_class_for_sig(bh.jname, bh.jdesc)) continue;
        if (!ctx.is_subclass_of(c->name, bh.java_base)) continue;
        const ParsedClass* impl = ctx.resolve_virtual_impl(c->name, c->name, bh.jname, bh.jdesc);
        if (!impl || !ctx.is_sig_compiled(impl, bh.jname, bh.jdesc)) continue;
        std::string fn = aot_fn_name(impl->name, bh.jname, bh.jdesc);
        auto ps = parse_method_param_descs(bh.jdesc);
        std::string rt = parse_method_return_desc(bh.jdesc);
        em.decl_fn(fn, llvm_type_for_desc(rt), llvm_params_sig(ps, true));
        hook_slots[bh.slot] = "@" + fn;
    }
    std::vector<uint32_t> empty_refs;
    std::string hooks_ptr = emit_hooks_struct_global(em, "g_hooks_" + cm, bk,
                                                     cl ? cl->ref_offsets : empty_refs, hook_slots);

    // 4. Concrete newInstance helper (clone uses shared @mcjc_clone_subobj!)
    bool is_concrete = !(c->access_flags & (ACC_INTERFACE | ACC_ABSTRACT));
    std::string clone_ptr = "null";
    std::string newinst_ptr = "null";
    if (is_concrete) {
        em.decl_fn("mcjc_clone_subobj", "ptr", "ptr");
        clone_ptr = "@mcjc_clone_subobj";
        std::string ni_sym = "newinst_" + cm;
        em.mark_defined_fn(ni_sym);
        em.decl_fn("mcjc_new_subobj", "ptr", "ptr, i32, i64");
        em.body() << "define internal ptr @" << ni_sym << "() uwtable {\nentry:\n"
                  << "  call void @" << clinit_sym << "()\n"
                  << "  %o = call ptr @mcjc_new_subobj(ptr @" << ci_sym << ", i32 " << bk
                  << ", i64 " << total_sz << ")\n"
                  << "  ret ptr %o\n}\n\n";
        newinst_ptr = "@" + ni_sym;
    }

    // 5. Interfaces array
    std::string ifaces_ptr = "null";
    std::string ifaces_sym;
    std::vector<std::pair<size_t, std::string>> dyn_ifaces;
    if (!c->interfaces.empty()) {
        ifaces_sym = "g_ifaces_" + cm;
        em.mark_defined_global(ifaces_sym);
        em.body() << "@" << ifaces_sym << " = internal global [" << c->interfaces.size() << " x ptr] [";
        for (size_t i = 0; i < c->interfaces.size(); ++i) {
            if (i) em.body() << ", ";
            std::string dsym = llvm_direct_ci_sym(ctx, c->interfaces[i]);
            if (!dsym.empty()) {
                em.decl_global(dsym, "%McjClassInfo", !ctx.find_class(c->interfaces[i]));
                em.body() << "ptr @" << dsym;
            } else {
                em.body() << "ptr null";
                dyn_ifaces.push_back({i, c->interfaces[i]});
            }
        }
        em.body() << "], align 8\n";
        ifaces_ptr = "@" + ifaces_sym;
    }

    // 6. Reflection McjFieldInfo table (with exact precomputed byte offsets!)
    std::string fields_ptr = "null";
    std::string fields_sym;
    if (!c->fields.empty()) {
        fields_sym = "g_fields_" + cm;
        em.mark_defined_global(fields_sym);
        em.body() << "@" << fields_sym << " = internal constant [" << c->fields.size() << " x %McjFieldInfo] [\n";
        for (size_t fi = 0; fi < c->fields.size(); ++fi) {
            const auto& f = c->fields[fi];
            bool is_stat = (f.access_flags & ACC_STATIC) != 0;
            std::string fn_s = em.intern_cstr(f.name);
            std::string fd_s = em.intern_cstr(f.descriptor);
            uint64_t off = (!is_stat && !(c->access_flags & ACC_INTERFACE))
                ? lay.field_offset(c->name, f.name, f.descriptor) : 0;
            std::string saddr = is_stat ? ("@" + aot_sfield_name(c->name, f.name, f.descriptor)) : "null";
            em.body() << "  %McjFieldInfo { ptr " << fn_s << ", ptr " << fd_s
                      << ", i32 " << f.access_flags << ", i64 " << off << ", ptr " << saddr << " }"
                      << (fi + 1 < c->fields.size() ? "," : "") << "\n";
        }
        em.body() << "], align 8\n";
        fields_ptr = "@" + fields_sym;
    }

    // 7. Reflection McjMethodInfo table + i64(ptr, ptr, i32) trampolines (exact McjSlot ABI!)
    std::string methods_ptr = "null";
    std::string methods_sym;
    if (!c->methods.empty()) {
        std::vector<std::string> tr_ptrs(c->methods.size(), "null");
        for (size_t mi = 0; mi < c->methods.size(); ++mi) {
            const auto& m = c->methods[mi];
            if (!ctx.is_method_compiled(*c, m)) continue;
            bool is_stat = (m.access_flags & ACC_STATIC) != 0;
            std::string tsym = "tr_" + cm + "_" + std::to_string(mi);
            em.mark_defined_fn(tsym);
            em.reset_regs();
            em.body() << "define internal i64 @" << tsym << "(ptr %self, ptr %args, i32 %argc) uwtable {\nentry:\n";
            if (is_stat && m.name == "<clinit>" && m.descriptor == "()V") {
                em.body() << "  call void @" << clinit_sym << "()\n  ret i64 0\n}\n\n";
            } else {
                if (is_stat) em.body() << "  call void @" << clinit_sym << "()\n";
                emit_trampoline_call(em, aot_fn_name(c->name, m.name, m.descriptor), m.descriptor, is_stat);
            }
            tr_ptrs[mi] = "@" + tsym;
        }
        methods_sym = "g_methods_" + cm;
        em.mark_defined_global(methods_sym);
        em.body() << "@" << methods_sym << " = internal constant [" << c->methods.size() << " x %McjMethodInfo] [\n";
        for (size_t mi = 0; mi < c->methods.size(); ++mi) {
            const auto& m = c->methods[mi];
            std::string mn_s = em.intern_cstr(m.name);
            std::string md_s = em.intern_cstr(m.descriptor);
            em.body() << "  %McjMethodInfo { ptr " << mn_s << ", ptr " << md_s
                      << ", i32 " << m.access_flags << ", ptr " << tr_ptrs[mi] << " }"
                      << (mi + 1 < c->methods.size() ? "," : "") << "\n";
        }
        em.body() << "], align 8\n";
        methods_ptr = "@" + methods_sym;
    }

    // 8. McjClassInfo definition (20 fields incl. hooks!)
    std::string super_ptr = "null";
    std::string dyn_super;
    if (!c->super_name.empty()) {
        std::string dsym = llvm_direct_ci_sym(ctx, c->super_name);
        if (!dsym.empty()) {
            em.decl_global(dsym, "%McjClassInfo", !ctx.find_class(c->super_name));
            super_ptr = "@" + dsym;
        } else {
            dyn_super = c->super_name;
        }
    } else if (c->name != "java/lang/Object") {
        em.decl_global("MCJ_CLS_java_lang_Object", "%McjClassInfo", true);
        super_ptr = "@MCJ_CLS_java_lang_Object";
    }

    uint32_t cls_flags = c->access_flags & ~0x0020u;
    for (const auto& ic : c->inner_classes) {
        if (ic.inner_class == c->name) {
            cls_flags = (ic.access_flags & 0x761Fu) | (c->access_flags & 0x7600u);
            break;
        }
    }
    std::string name_s = em.intern_cstr(c->name);
    std::string dot_s = em.intern_cstr(slash_to_dot(c->name));
    em.mark_defined_global(ci_sym);
    em.body() << "@" << ci_sym << " = global %McjClassInfo {\n"
              << "  i32 " << (!ctx.is_plugin() ? ctx.user_cid(c->name) : 0) << ", ptr " << name_s << ", ptr " << dot_s
              << ", i32 " << cls_flags << ",\n"
              << "  ptr " << super_ptr << ", ptr " << ifaces_ptr << ", i32 " << c->interfaces.size() << ",\n"
              << "  ptr null, ptr null, i8 0, i8 0,\n"
              << "  i64 " << total_sz << ", ptr " << clone_ptr << ", ptr " << newinst_ptr << ",\n"
              << "  ptr " << fields_ptr << ", i32 " << c->fields.size() << ",\n"
              << "  ptr " << methods_ptr << ", i32 " << c->methods.size() << ",\n"
              << "  ptr null, ptr " << hooks_ptr << "\n"
              << "}, align 8\n\n";

    // 9. Per-class startup initializer mcj_init_cls_<cls>()
    std::string init_fn = "mcj_init_cls_" + cm;
    em.mark_defined_fn(init_fn);
    em.reset_regs();
    em.body() << "define void @" << init_fn << "() uwtable {\nentry:\n";
    if (!dyn_super.empty()) {
        std::string sp = llvm_emit_ci_ptr(em, ctx, dyn_super, "");
        std::string gep = em.next_reg();
        em.body() << "  " << gep << " = getelementptr inbounds %McjClassInfo, ptr @" << ci_sym << ", i32 0, i32 4\n"
                  << "  store ptr " << sp << ", ptr " << gep << ", align 8\n";
    }
    for (const auto& [idx, inf_name] : dyn_ifaces) {
        std::string ip = llvm_emit_ci_ptr(em, ctx, inf_name, "");
        std::string gep = em.next_reg();
        em.body() << "  " << gep << " = getelementptr inbounds ptr, ptr @" << ifaces_sym << ", i64 " << idx << "\n"
                  << "  store ptr " << ip << ", ptr " << gep << ", align 8\n";
    }
    for (const auto& sf : ref_sfields) {
        em.decl_fn("mcjc_register_static_root", "void", "ptr", false, false, true);
        em.body() << "  call void @mcjc_register_static_root(ptr @" << sf << ")\n";
    }
    for (const auto& [sf, sval] : str_sfield_inits) {
        std::string cs = em.intern_cstr(sval);
        em.decl_fn("mcjc_str_literal", "ptr", "ptr, i64");
        std::string sr = llvm_emit_call(em, "ptr", "mcjc_str_literal",
                                        "ptr " + cs + ", i64 " + std::to_string(sval.size()), "");
        em.body() << "  store ptr " << sr << ", ptr @" << sf << ", align 8\n";
    }
    const char* reg = !ctx.is_plugin() ? "mcjc_register_class" : "mcjc_register_dynamic_class";
    em.decl_fn(reg, "void", "ptr");
    em.body() << "  call void @" << reg << "(ptr @" << ci_sym << ")\n";

    auto bit = ctx.anno_bindings_by_class().find(c->name);
    if (bit != ctx.anno_bindings_by_class().end() && !bit->second.empty()) {
        em.decl_fn("mcj_register_annotation", "void", "ptr, ptr, ptr");
        for (size_t bi : bit->second) {
            const auto& b = ctx.anno_bindings()[bi];
            std::string tkey;
            if (b.kind == 0) {
                tkey = "@" + ci_sym;
            } else if (b.kind == 1) {
                tkey = em.next_reg();
                em.body() << "  " << tkey << " = getelementptr inbounds %McjFieldInfo, ptr @"
                          << fields_sym << ", i64 " << b.member_idx << "\n";
            } else {
                tkey = em.next_reg();
                em.body() << "  " << tkey << " = getelementptr inbounds %McjMethodInfo, ptr @"
                          << methods_sym << ", i64 " << b.member_idx << "\n";
            }
            int32_t tid = ctx.anno_instances()[b.inst_id].type_id;
            std::string tci_g = "g_anno_target_ci_" + std::to_string(tid);
            std::string inst_fn = "anno_inst_" + std::to_string(b.inst_id);
            em.decl_global(tci_g, "ptr", false);
            em.decl_fn(inst_fn, "ptr", "");
            std::string tci = em.next_reg();
            em.body() << "  " << tci << " = load ptr, ptr @" << tci_g << ", align 8\n"
                      << "  call void @mcj_register_annotation(ptr " << tkey << ", ptr " << tci
                      << ", ptr @" << inst_fn << ")\n";
        }
    }
    em.body() << "  ret void\n}\n\n";
}

// ============================================================================
// Dispatch Preamble: Synthetic IndyLambdas + Annotation Proxies
// ============================================================================

void llvm_emit_indy_lambdas_range(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                                  size_t begin, size_t end) {
    // 1. Synthetic IndyLambda classes, factories, SAM bodies, bridges & hooks [begin, end)
    const auto& lams = ctx.indy_lambdas();
    size_t lim = std::min(end, lams.size());
    for (size_t li = begin; li < lim; ++li) {
        const auto& lam = lams[li];
        const auto& ll = lay.lambda_layout(lam.id);
        std::vector<std::string> all_ifaces;
        if (!lam.iface_internal.empty()) all_ifaces.push_back(lam.iface_internal);
        for (const auto& ei : lam.extra_ifaces) all_ifaces.push_back(ei);

        std::string ifaces_ptr = "null";
        std::string ifaces_sym;
        std::vector<std::pair<size_t, std::string>> dyn_ifaces;
        if (!all_ifaces.empty()) {
            ifaces_sym = "g_lam_ifaces_" + std::to_string(lam.id);
            em.mark_defined_global(ifaces_sym);
            em.body() << "@" << ifaces_sym << " = internal global [" << all_ifaces.size() << " x ptr] [";
            for (size_t i = 0; i < all_ifaces.size(); ++i) {
                if (i) em.body() << ", ";
                std::string dsym = llvm_direct_ci_sym(ctx, all_ifaces[i]);
                if (!dsym.empty()) {
                    em.decl_global(dsym, "%McjClassInfo", !ctx.find_class(all_ifaces[i]));
                    em.body() << "ptr @" << dsym;
                } else {
                    em.body() << "ptr null";
                    dyn_ifaces.push_back({i, all_ifaces[i]});
                }
            }
            em.body() << "], align 8\n";
            ifaces_ptr = "@" + ifaces_sym;
        }

        // Emit SAM method and bridges FIRST so hooks can reference them
        auto emit_sam = [&](const std::string& fn, const std::string& call_desc, size_t bridge_idx) {
            em.mark_defined_fn(fn);
            em.reset_regs();
            auto call_params = parse_method_param_descs(call_desc);
            std::string call_ret = parse_method_return_desc(call_desc);
            auto inst_params = parse_method_param_descs(lam.instantiated_desc);
            auto impl_params = parse_method_param_descs(lam.impl_desc);
            bool impl_has_recv = (lam.impl_ref_kind == 5 || lam.impl_ref_kind == 7 || lam.impl_ref_kind == 9);
            bool guard_sam = ctx.opts.unwind_frames && !ctx.open_world &&
                             ctx.is_split_vdisp_lambda(li, bridge_idx);

            em.body() << "define " << (!ctx.open_world && em.emit_hidden_vis() ? "hidden " : "")
                      << llvm_type_for_desc(call_ret) << " @" << fn
                      << (ctx.opts.ir_meta ? "(ptr nonnull nocapture %self" : "(ptr %self");
            for (size_t i = 0; i < call_params.size(); ++i) {
                em.body() << ", " << llvm_type_for_desc(call_params[i]) << " %a" << i;
            }
            em.body() << ") " << (!ctx.open_world ? "local_unnamed_addr " : "") << "uwtable {\nentry:\n";
            if (guard_sam) {
                em.emit_stack_check();
                ctx.stats.unwind_guards.fetch_add(1, std::memory_order_relaxed);
            }

            std::vector<std::string> raw_regs;
            std::vector<std::string> raw_descs;
            for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
                std::string fp = em.next_reg(), fv = em.next_reg();
                em.body() << "  " << fp << " = getelementptr inbounds i8, ptr %self, i64 " << ll.cap_offsets[i] << "\n"
                          << "  " << fv << " = load " << llvm_type_for_desc(lam.cap_descs[i]) << ", ptr " << fp
                          << ", align " << llvm_align_for_desc(lam.cap_descs[i]) << "\n";
                raw_regs.push_back(fv);
                raw_descs.push_back(lam.cap_descs[i]);
            }
            for (size_t i = 0; i < call_params.size(); ++i) {
                std::string r = "%a" + std::to_string(i);
                std::string cur_d = call_params[i];
                if (i < inst_params.size() && inst_params[i] != cur_d) {
                    r = llvm_emit_type_adapt(em, ctx, r, cur_d, inst_params[i], "");
                    cur_d = inst_params[i];
                }
                raw_regs.push_back(r);
                raw_descs.push_back(cur_d);
            }

            std::vector<std::string> target_descs;
            if (impl_has_recv) target_descs.push_back("L" + lam.impl_owner + ";");
            for (const auto& pd : impl_params) target_descs.push_back(pd);

            std::vector<std::string> adapted;
            for (size_t i = 0; i < target_descs.size() && i < raw_regs.size(); ++i) {
                adapted.push_back(llvm_emit_type_adapt(em, ctx, raw_regs[i], raw_descs[i], target_descs[i], ""));
            }

            std::string res = llvm_emit_direct_mh_call(em, ctx, lay, lam.impl_ref_kind, lam.impl_owner,
                                                       lam.impl_name, lam.impl_desc, adapted, call_ret, "");
            if (call_ret == "V") em.body() << "  ret void\n}\n\n";
            else em.body() << "  ret " << llvm_type_for_desc(call_ret) << " " << res << "\n}\n\n";
        };

        emit_sam(aot_lambda_sam_fn_name(lam.id, SIZE_MAX), lam.sam_desc, SIZE_MAX);
        for (size_t bi = 0; bi < lam.bridges.size(); ++bi) {
            emit_sam(aot_lambda_sam_fn_name(lam.id, bi), lam.bridges[bi].desc, bi);
        }

        // Hook table for IndyLambda (supports direct hooks, Callable/PrivilegedAction, and
        // boxed/primitive j.u.f.* — resolving SAM, bridges, and inherited interface default
        // methods such as Guava Predicate.test(Object) or Callable.call() on sub-interfaces).
        auto lam_has_superiface = [&](const char* target) -> bool {
            for (const auto& inf : all_ifaces) {
                if (inf == target || ctx.class_has_superiface(inf, target)) return true;
            }
            return false;
        };
        auto lam_hook_fn = [&](const char* hn, const char* hd, bool check_defaults = true) -> std::string {
            if (lam.sam_name == hn && lam.sam_desc == hd) return aot_lambda_sam_fn_name(lam.id, SIZE_MAX);
            for (size_t bi = 0; bi < lam.bridges.size(); ++bi) {
                if (lam.bridges[bi].name == hn && lam.bridges[bi].desc == hd) return aot_lambda_sam_fn_name(lam.id, bi);
            }
            if (!check_defaults || all_ifaces.empty() || !ctx.has_defining_class_for_sig(hn, hd)) return "";
            std::vector<const ParsedClass*> cands;
            for (const auto& inf : all_ifaces) {
                const ParsedClass* impl = ctx.resolve_virtual_impl(inf, inf, hn, hd);
                if (impl && ctx.is_sig_compiled(impl, hn, hd)) cands.push_back(impl);
            }
            if (cands.empty()) return "";
            const ParsedClass* winner = cands[0];
            if (cands.size() > 1) {
                for (const ParsedClass* cand : cands) {
                    bool dominated = false;
                    for (const ParsedClass* other : cands) {
                        if (other != cand && ctx.class_has_superiface(other->name, cand->name)) {
                            dominated = true;
                            break;
                        }
                    }
                    if (!dominated) { winner = cand; break; }
                }
            }
            std::string fn = aot_fn_name(winner->name, hn, hd);
            auto ps = parse_method_param_descs(hd);
            std::string rt = parse_method_return_desc(hd);
            em.decl_fn(fn, llvm_type_for_desc(rt), llvm_params_sig(ps, true));
            return fn;
        };
        std::array<std::string, HK_SLOT_COUNT> lslots;
        bool lam_is_charseq = lam_has_superiface("java/lang/CharSequence");
        for (const auto& hk : kDirectObjHooks) {
            if (hk.requires_charseq && !lam_is_charseq) continue;
            if (hk.slot == HK_TO_STRING || hk.slot == HK_EQUALS ||
                hk.slot == HK_HASH_CODE || hk.slot == HK_CLONE) {
                continue; // interfaces cannot declare default Object methods (JLS 9.4.1.2)
            }
            if (auto f = lam_hook_fn(hk.jname, hk.jdesc); !f.empty()) lslots[hk.slot] = "@" + f;
        }
        if (lslots[HK_GET].empty()) {
            bool is_callable = lam_has_superiface("java/util/concurrent/Callable");
            if (auto f = lam_hook_fn("call", "()Ljava/lang/Object;", is_callable); !f.empty()) {
                lslots[HK_GET] = "@" + f;
            }
        }
        if (lslots[HK_GET].empty() &&
            (lam_has_superiface("java/security/PrivilegedAction") ||
             lam_has_superiface("java/security/PrivilegedExceptionAction"))) {
            if (auto f = lam_hook_fn("run", "()Ljava/lang/Object;"); !f.empty()) lslots[HK_GET] = "@" + f;
        }
        if (lslots[HK_APPLY].empty() && lam_has_superiface("java/util/concurrent/ThreadFactory")) {
            if (auto f = lam_hook_fn("newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;"); !f.empty()) {
                lslots[HK_APPLY] = "@" + f;
            }
        }
        if (lslots[HK_BI_ACCEPT].empty() && lam_has_superiface("java/util/concurrent/RejectedExecutionHandler")) {
            if (auto f = lam_hook_fn("rejectedExecution",
                                     "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V");
                !f.empty()) {
                lslots[HK_BI_ACCEPT] = "@" + f;
            }
        }
        if (lslots[HK_COMPARE].empty() && lam_has_superiface("java/io/FilenameFilter") &&
            !lam_has_superiface("java/util/Comparator")) {
            if (auto f = lam_hook_fn("accept", "(Ljava/io/File;Ljava/lang/String;)Z"); !f.empty()) {
                lslots[HK_COMPARE] = "@" + f;
            }
        }
        for (const auto& pa : kPrimAdapters) {
            if (!lslots[pa.slot].empty()) continue;
            if (auto f = lam_hook_fn(pa.jname, pa.jdesc, lam_has_superiface(pa.iface)); !f.empty()) {
                std::string aname = "hk_lam_" + std::to_string(lam.id) + "_" + std::to_string(int(pa.slot));
                lslots[pa.slot] = emit_prim_hook_adapter(em, aname, pa, f);
            }
        }
        std::string lhooks = emit_hooks_struct_global(em, "g_hooks_lam_" + std::to_string(lam.id),
                                                      MCJ_BK_OBJ, ll.ref_offsets, lslots);

        std::string methods = "null";
        size_t method_count = 0;
        if (ctx.dynamic_dispatch()) {
            method_count = 1 + lam.bridges.size();
            methods = "@g_methods_lam_" + std::to_string(lam.id);
            std::ostringstream entries;
            for (size_t mi = 0; mi < method_count; ++mi) {
                const auto& name = mi ? lam.bridges[mi - 1].name : lam.sam_name;
                const auto& desc = mi ? lam.bridges[mi - 1].desc : lam.sam_desc;
                const auto fn = aot_lambda_sam_fn_name(lam.id, mi ? mi - 1 : SIZE_MAX);
                const auto tr = "tr_lam_" + std::to_string(lam.id) + "_" + std::to_string(mi);
                em.reset_regs();
                em.body() << "define internal i64 @" << tr << "(ptr %self, ptr %args, i32 %argc) uwtable {\nentry:\n";
                emit_trampoline_call(em, fn, desc, false);
                if (mi) entries << ", ";
                entries << "%McjMethodInfo { ptr " << em.intern_cstr(name) << ", ptr " << em.intern_cstr(desc)
                        << ", i32 " << (ACC_PUBLIC | ACC_FINAL) << ", ptr @" << tr << " }";
            }
            em.body() << methods << " = internal constant [" << method_count << " x %McjMethodInfo] ["
                      << entries.str() << "], align 8\n";
        }
        std::string lci = aot_lambda_ci_name(lam.id);
        std::string lname_s = em.intern_cstr(lam.synthetic_name);
        std::string ldot_s = em.intern_cstr(slash_to_dot(lam.synthetic_name));
        em.decl_global("MCJ_CLS_java_lang_Object", "%McjClassInfo", true);
        em.mark_defined_global(lci);
        em.body() << "@" << lci << " = global %McjClassInfo {\n"
                  << "  i32 " << (!ctx.is_plugin() ? lam.cls_id : 0) << ", ptr " << lname_s << ", ptr " << ldot_s
                  << ", i32 " << (ACC_PUBLIC | ACC_FINAL | ACC_SYNTHETIC) << ",\n"
                  << "  ptr @MCJ_CLS_java_lang_Object, ptr " << ifaces_ptr << ", i32 " << all_ifaces.size() << ",\n"
                  << "  ptr null, ptr null, i8 0, i8 0,\n"
                  << "  i64 " << ll.total_size << ", ptr null, ptr null,\n"
                  << "  ptr null, i32 0, ptr " << methods << ", i32 " << method_count << ",\n"
                  << "  ptr null, ptr " << lhooks << "\n"
                  << "}, align 8\n";

        // Factory function
        std::string fac = aot_lambda_factory_name(lam.id);
        em.mark_defined_fn(fac);
        em.reset_regs();
        em.decl_fn("mcjc_new_subobj", "ptr", "ptr, i32, i64");
        em.body() << "define ptr @" << fac << "(";
        for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
            if (i) em.body() << ", ";
            em.body() << llvm_type_for_desc(lam.cap_descs[i]) << " %c" << i;
        }
        em.body() << ") uwtable {\nentry:\n";
        for (const auto& [idx, inf_name] : dyn_ifaces) {
            std::string id = std::to_string(em.next_tu_id());
            std::string gp = em.next_reg(), cur = em.next_reg(), is_n = em.next_reg();
            em.body() << "  " << gp << " = getelementptr inbounds ptr, ptr @" << ifaces_sym << ", i64 " << idx << "\n"
                      << "  " << cur << " = load ptr, ptr " << gp << ", align 8\n"
                      << "  " << is_n << " = icmp eq ptr " << cur << ", null\n"
                      << "  br i1 " << is_n << ", label %li_i_" << id << ", label %li_d_" << id << em.cold_edge(true) << "\n"
                      << "li_i_" << id << ":\n";
            std::string ip = llvm_emit_ci_ptr(em, ctx, inf_name, "");
            em.body() << "  store ptr " << ip << ", ptr " << gp << ", align 8\n"
                      << "  br label %li_d_" << id << "\n"
                      << "li_d_" << id << ":\n";
        }
        if (lam.cap_descs.empty()) {
            std::string sg = "@.lam_sing." + std::to_string(lam.id);
            em.add_module_global(sg + " = internal global ptr null, align 8");
            std::string v0 = em.next_reg(), ok = em.next_reg();
            em.body() << "  " << v0 << " = load atomic ptr, ptr " << sg << " acquire, align 8\n"
                      << "  " << ok << " = icmp ne ptr " << v0 << ", null\n"
                      << "  br i1 " << ok << ", label %done, label %init" << em.cold_edge(false) << "\n"
                      << "init:\n";
            // Register static root BEFORE allocating/publishing so STW GC can never observe
            // an unregistered singleton in @.lam_sing.* (closes the post-cmpxchg GC race).
            em.decl_fn("mcjc_register_static_root", "void", "ptr", false, false, true);
            em.body() << "  call void @mcjc_register_static_root(ptr " << sg << ")\n";
            std::string v1 = llvm_emit_call(em, "ptr", "mcjc_new_subobj",
                                            "ptr @" + lci + ", i32 0, i64 " + std::to_string(ll.total_size), "");
            std::string cx = em.next_reg();
            em.body() << "  " << cx << " = cmpxchg ptr " << sg << ", ptr null, ptr " << v1 << " acq_rel acquire\n"
                      << "  br label %done\n"
                      << "done:\n";
            std::string vf = em.next_reg();
            em.body() << "  " << vf << " = load atomic ptr, ptr " << sg << " acquire, align 8\n"
                      << "  ret ptr " << vf << "\n}\n\n";
        } else {
            std::string o = llvm_emit_call(em, "ptr", "mcjc_new_subobj",
                                           "ptr @" + lci + ", i32 0, i64 " + std::to_string(ll.total_size), "");
            for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
                std::string fp = em.next_reg();
                em.body() << "  " << fp << " = getelementptr inbounds i8, ptr " << o << ", i64 " << ll.cap_offsets[i] << "\n"
                          << "  store " << llvm_type_for_desc(lam.cap_descs[i]) << " %c" << i
                          << ", ptr " << fp << ", align " << llvm_align_for_desc(lam.cap_descs[i]) << "\n";
            }
            em.body() << "  ret ptr " << o << "\n}\n\n";
        }
    }
}

void llvm_emit_anno_preamble(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay) {
    // 2. Synthetic @Retention(RUNTIME) annotation proxy classes & hooks
    for (const auto& at : ctx.anno_types()) {
        const auto& al = lay.anno_layout(at.id);
        std::string dot = slash_to_dot(at.internal_name);
        std::string synth_name = at.internal_name + "$$McjAnno";

        std::string tci_sym = "g_anno_target_ci_" + std::to_string(at.id);
        std::string aif_sym = "g_anno_ifaces_" + std::to_string(at.id);
        std::string aci_sym = "g_ci_anno_" + std::to_string(at.id);
        em.mark_defined_global(tci_sym);
        em.mark_defined_global(aif_sym);
        em.body() << "@" << tci_sym << " = global ptr null, align 8\n"
                  << "@" << aif_sym << " = global [2 x ptr] zeroinitializer, align 8\n";

        // toString hook
        std::string ts_fn = "anno_toString_" + std::to_string(at.id);
        std::string ts_lit = "@" + dot + "()";
        std::string ts_s = em.intern_cstr(ts_lit);
        em.mark_defined_fn(ts_fn);
        em.decl_fn("mcjc_str_literal", "ptr", "ptr, i64");
        em.body() << "define internal ptr @" << ts_fn << "(ptr %self) uwtable {\nentry:\n"
                  << "  %r = call ptr @mcjc_str_literal(ptr " << ts_s << ", i64 " << ts_lit.size() << ")\n"
                  << "  ret ptr %r\n}\n\n";

        // equals hook
        std::string eq_fn = "anno_equals_" + std::to_string(at.id);
        em.mark_defined_fn(eq_fn);
        em.reset_regs();
        em.body() << "define internal i32 @" << eq_fn << "(ptr %self, ptr %other) uwtable {\nentry:\n"
                  << "  %same = icmp eq ptr %self, %other\n"
                  << "  br i1 %same, label %ret1, label %chk_nn\n"
                  << "chk_nn:\n"
                  << "  %nn = icmp ne ptr %other, null\n"
                  << "  br i1 %nn, label %chk_k, label %ret0" << em.cold_edge(false) << "\n"
                  << "chk_k:\n"
                  << "  %kp1 = getelementptr inbounds i8, ptr %self, i64 " << lay.target().off_obj_klass << "\n"
                  << "  %k1 = load ptr, ptr %kp1, align 8\n"
                  << "  %kp2 = getelementptr inbounds i8, ptr %other, i64 " << lay.target().off_obj_klass << "\n"
                  << "  %k2 = load ptr, ptr %kp2, align 8\n"
                  << "  %keq = icmp eq ptr %k1, %k2\n"
                  << "  br i1 %keq, label %cmp_attrs, label %ret0\n"
                  << "cmp_attrs:\n";
        for (size_t ai = 0; ai < at.attrs.size(); ++ai) {
            const auto& attr = at.attrs[ai];
            uint32_t off = al.attr_offsets[ai];
            std::string ty = llvm_type_for_desc(attr.ret_desc);
            uint32_t aln = llvm_align_for_desc(attr.ret_desc);
            std::string p1 = em.next_reg(), v1 = em.next_reg(), p2 = em.next_reg(), v2 = em.next_reg();
            em.body() << "  " << p1 << " = getelementptr inbounds i8, ptr %self, i64 " << off << "\n"
                      << "  " << v1 << " = load " << ty << ", ptr " << p1 << ", align " << aln << "\n"
                      << "  " << p2 << " = getelementptr inbounds i8, ptr %other, i64 " << off << "\n"
                      << "  " << v2 << " = load " << ty << ", ptr " << p2 << ", align " << aln << "\n";
            std::string ok;
            if (is_ref_desc(attr.ret_desc)) {
                em.decl_fn("mcjc_Objects_equals", "i32", "ptr, ptr");
                std::string eq = llvm_emit_call(em, "i32", "mcjc_Objects_equals", "ptr " + v1 + ", ptr " + v2, "");
                ok = em.next_reg();
                em.body() << "  " << ok << " = icmp ne i32 " << eq << ", 0\n";
            } else if (attr.ret_desc == "F" || attr.ret_desc == "D") {
                ok = em.next_reg();
                em.body() << "  " << ok << " = fcmp oeq " << ty << " " << v1 << ", " << v2 << "\n";
            } else {
                ok = em.next_reg();
                em.body() << "  " << ok << " = icmp eq " << ty << " " << v1 << ", " << v2 << "\n";
            }
            std::string nxt = "aeq_n_" + std::to_string(ai);
            em.body() << "  br i1 " << ok << ", label %" << nxt << ", label %ret0\n"
                      << nxt << ":\n";
        }
        em.body() << "  br label %ret1\n"
                  << "ret1:\n  ret i32 1\n"
                  << "ret0:\n  ret i32 0\n}\n\n";

        std::array<std::string, HK_SLOT_COUNT> aslots;
        aslots[HK_TO_STRING] = "@" + ts_fn;
        aslots[HK_EQUALS] = "@" + eq_fn;
        std::string ahooks = emit_hooks_struct_global(em, "g_hooks_anno_" + std::to_string(at.id),
                                                      MCJ_BK_OBJ, al.ref_offsets, aslots);

        std::string sn_s = em.intern_cstr(synth_name);
        std::string sd_s = em.intern_cstr(slash_to_dot(synth_name));
        em.decl_global("MCJ_CLS_java_lang_Object", "%McjClassInfo", true);
        em.mark_defined_global(aci_sym);
        em.body() << "@" << aci_sym << " = global %McjClassInfo {\n"
                  << "  i32 " << (!ctx.is_plugin() ? at.cls_id : 0) << ", ptr " << sn_s << ", ptr " << sd_s
                  << ", i32 " << (ACC_PUBLIC | ACC_FINAL | ACC_SYNTHETIC) << ",\n"
                  << "  ptr @MCJ_CLS_java_lang_Object, ptr @" << aif_sym << ", i32 2,\n"
                  << "  ptr null, ptr null, i8 0, i8 0,\n"
                  << "  i64 " << al.total_size << ", ptr null, ptr null,\n"
                  << "  ptr null, i32 0, ptr null, i32 0,\n"
                  << "  ptr null, ptr " << ahooks << "\n"
                  << "}, align 8\n\n";
    }
}

void llvm_emit_dispatch_preamble(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay) {
    llvm_emit_indy_lambdas_range(em, ctx, lay, 0, ctx.indy_lambdas().size());
    llvm_emit_anno_preamble(em, ctx, lay);
}

// ============================================================================
// Sharded Virtual Dispatchers (vdisp_*)
// ============================================================================

namespace {

struct VdispCase {
    int32_t cid;
    std::string label;
    std::string target_fn; // non-empty for normal call
    int kind = 0;          // 0=normal fn call, 1=anno annotationType(), 2=anno attr getter
    int32_t synthetic_id = 0; // lambda or annotation index
    uint32_t attr_off = 0;
    bool attr_is_array = false;
    std::string anno_internal;
    bool notail = false;
};

// Attach call-site `noinline` whenever `notail` is set (split-vdisp cut edges,
// including indirect flat-vtable calls so devirtualization cannot inline the
// target and drop `notail` into a tail-call loop) while leaving targets
// inlineable at direct call sites outside the dispatcher.
void emit_dispatch_tail(LlvmTuEmitter& em, const std::string& rty, const std::string& callee,
                        const std::string& args, bool notail = false) {
    const char* kind = notail ? "notail call " : "tail call ";
    const char* attr = notail ? " noinline" : "";
    if (rty == "void") {
        em.body() << "  " << kind << "void " << callee << "(" << args << ")" << attr << "\n  ret void\n";
    } else {
        std::string rv = em.next_reg();
        em.body() << "  " << rv << " = " << kind << rty << " " << callee << "(" << args << ")" << attr << "\n"
                  << "  ret " << rty << " " << rv << "\n";
    }
}

// A dynamic receiver may override a user or builtin method. Use the reflection
// ABI (one 8-byte slot per argument, not per JVM stack word). A proxy only
// forwards interface methods and Object.equals/hashCode/toString.
bool proxy_dispatchable(const ScopedVdispKey& vk) {
    if (!vk.scope_pkg.empty()) return false;
    if (vk.name == "getClass" && vk.desc == "()Ljava/lang/Class;") return false;
    if (vk.name == "clone" && vk.desc == "()Ljava/lang/Object;") return false;
    if ((vk.name == "notify" || vk.name == "notifyAll" || vk.name == "finalize") && vk.desc == "()V") return false;
    return vk.name != "wait" || (vk.desc != "()V" && vk.desc != "(J)V" && vk.desc != "(JI)V");
}

void emit_dynamic_fallback(LlvmTuEmitter& em, const AotContext& ctx, const ScopedVdispKey& vk,
                           const std::vector<std::string>& params, const std::string& rty) {
    const bool proxy = proxy_dispatchable(vk);
    if (!ctx.open_world && !proxy) return;
    constexpr int32_t first_proxy_cid = 1 << 30; // reserved by the Proxy runtime
    const int32_t limit = !ctx.open_world ? first_proxy_cid :
                          ctx.is_plugin() ? AotContext::first_user_cid : ctx.class_id_limit();
    // Keep the test on the default edge, after every compiled host case.
    em.body() << "  %dynamic = icmp sge i32 %cid, " << limit << "\n"
              << "  br i1 %dynamic, label %dynamic_call, label %builtin"
              << (ctx.is_plugin() ? "" : em.cold_edge(true)) << "\ndynamic_call:\n";
    if (!params.empty()) {
        em.body() << "  %args = alloca i64, i32 " << params.size() << ", align 8\n";
        for (size_t i = 0; i < params.size(); ++i) {
            auto p = em.next_reg();
            em.body() << "  " << p << " = getelementptr inbounds i64, ptr %args, i32 " << i << "\n"
                      << "  store " << llvm_type_for_desc(params[i]) << " %a" << i << ", ptr " << p << ", align 8\n";
        }
    }
    const auto sig = "ptr %self, ptr " + em.intern_cstr(vk.name) + ", ptr " + em.intern_cstr(vk.desc);
    const auto args = std::string("ptr ") + (params.empty() ? "null" : "%args") + ", i32 " + std::to_string(params.size());
    if (proxy) {
        em.decl_fn("mcjc_proxy_invoke", "i64", "ptr, ptr, ptr, ptr, i32");
        if (ctx.open_world) {
            em.body() << "  %proxy = icmp sge i32 %cid, " << first_proxy_cid << "\n"
                      << "  br i1 %proxy, label %proxy_call, label %plugin_lookup\nproxy_call:\n";
        }
        em.body() << (ctx.open_world ? "  %proxy_raw" : "  %raw") << " = call i64 @mcjc_proxy_invoke("
                  << sig << ", " << args << ")\n";
        if (ctx.open_world) em.body() << "  br label %converted\nplugin_lookup:\n";
    }
    if (ctx.open_world) {
        em.decl_fn("mcjc_plugin_lookup", "ptr", "ptr, ptr, ptr");
        em.body() << "  %trampoline = call ptr @mcjc_plugin_lookup(" << sig << ")\n"
                  << "  %resolved = icmp ne ptr %trampoline, null\n"
                  << "  br i1 %resolved, label %plugin_call, label %builtin\nplugin_call:\n"
                  << (proxy ? "  %plugin_raw" : "  %raw") << " = call i64 %trampoline(ptr %self, " << args << ")\n";
        if (proxy) {
            em.body() << "  br label %converted\nconverted:\n"
                      << "  %raw = phi i64 [ %proxy_raw, %proxy_call ], [ %plugin_raw, %plugin_call ]\n";
        }
    }
    if (rty == "void") em.body() << "  ret void\n";
    else if (rty == "i64") em.body() << "  ret i64 %raw\n";
    else {
        if (rty == "ptr") em.body() << "  %res = inttoptr i64 %raw to ptr\n";
        else if (rty == "double") em.body() << "  %res = bitcast i64 %raw to double\n";
        else if (rty == "float") em.body() << "  %bits = trunc i64 %raw to i32\n  %res = bitcast i32 %bits to float\n";
        else em.body() << "  %res = trunc i64 %raw to i32\n";
        em.body() << "  ret " << rty << " %res\n";
    }
    em.body() << "builtin:\n";
}

// Only ordinary calls have a uniform ABI. Leave annotation proxy actions in
// the switch, reached on either an out-of-range ID or a hole in the table.
bool try_emit_flat_vtable(LlvmTuEmitter& em, const AotContext& ctx, size_t vi,
                          const std::vector<VdispCase>& cases, const std::string& rty,
                          const std::string& args, bool notail_call = false) {
    constexpr size_t kMinTargets = 4;
    if (!ctx.opts.flat_vtable || cases.size() < kMinTargets) return false;
    // Inherited implementations may cover many classes with one target.
    std::unordered_set<std::string_view> targets;
    int32_t lo = cases.front().cid, hi = lo;
    for (const auto& ci : cases) {
        targets.insert(ci.target_fn);
        lo = std::min(lo, ci.cid);
        hi = std::max(hi, ci.cid);
    }
    if (targets.size() < kMinTargets) return false;

    size_t span = size_t(hi - lo) + 1;
    if (!ctx.flat_table_fits(vi, span, targets.size())) {
        ctx.stats.flat_capped.fetch_add(1, std::memory_order_relaxed);
        return false; // Keep the ordinary switch, including all fallback paths.
    }
    std::vector<std::string_view> slots(span);
    for (const auto& ci : cases) slots[ci.cid - lo] = ci.target_fn;
    std::string table = "@.vtable." + std::to_string(vi);
    std::ostringstream def;
    def << table << " = private unnamed_addr constant [" << slots.size() << " x ptr] [";
    for (size_t i = 0; i < slots.size(); ++i) {
        if (i) def << ", ";
        if (slots[i].empty()) def << "ptr null";
        else def << "ptr @" << slots[i];
    }
    def << "], align 8";
    em.add_module_global(def.str());
    ctx.stats.flat_tables.fetch_add(1, std::memory_order_relaxed);
    ctx.stats.flat_bytes.fetch_add(slots.size() * 8, std::memory_order_relaxed);

    // Wrapping subtraction and an unsigned compare reject both ends before GEP.
    em.body() << "  %slot = sub i32 %cid, " << lo << "\n"
              << "  %in_range = icmp ult i32 %slot, " << slots.size() << "\n"
              << "  br i1 %in_range, label %flat_load, label %fallback\n"
              << "flat_load:\n"
              << "  %slot_ptr = getelementptr inbounds ptr, ptr " << table << ", i32 %slot\n"
              << "  %target = load ptr, ptr %slot_ptr, align 8\n"
              << "  %found = icmp ne ptr %target, null\n"
              << "  br i1 %found, label %flat_call, label %fallback" << em.cold_edge(false) << "\n"
              << "flat_call:\n";
    emit_dispatch_tail(em, rty, "%target", args, notail_call);
    if (notail_call) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
    em.body() << "fallback:\n";
    return true;
}

struct BuiltinVdispArm { const char* fn; int32_t base; uint64_t mask; int32_t extra; };

// Direct builtin-CID tail calls before the TLS .dispatch_cache for hot public
// virtuals (closed world; matches McjBuiltinCid in mcj_rt.h and the first match
// in find_all_builtin_virtuals). Excludes Scanner/StringTokenizer/PriorityQueue/
// AbstractList and all user CIDs.
void emit_builtin_vdisp_fast(LlvmTuEmitter& em, const ScopedVdispKey& vk,
                             const std::vector<const BuiltinMethodSpec*>& bms,
                             const std::string& rty, const std::string& param_sig,
                             const std::string& call_args) {
    constexpr auto b = [](int32_t c, int32_t lo) { return uint64_t{1} << unsigned(c - lo); };
    constexpr uint64_t kIter = b(231, 231) | b(232, 231); // Iterator, ListIterator
    constexpr uint64_t kCol = b(220, 220) | b(221, 220) | b(222, 220) | b(240, 220) |
                              b(241, 220) | b(242, 220) | b(253, 220) | b(254, 220) | b(255, 220);
    constexpr uint64_t kList = b(221, 221) | b(240, 221) | b(241, 221);
    constexpr uint64_t kMap = b(227, 227) | b(246, 227) | b(247, 227) | b(248, 227) | b(251, 227);
    constexpr int32_t kSing = 669, kChm = 367; // SingletonList, ConcurrentHashMap
    static constexpr struct { std::string_view nm, dc; BuiltinVdispArm arm; } kRules[] = {
        {"hasNext", "()Z", {"rt_Iterator_hasNext", 231, kIter, -1}},
        {"next", "()Ljava/lang/Object;", {"rt_Iterator_next", 231, kIter, -1}},
        {"iterator", "()Ljava/util/Iterator;", {"rt_Iterable_iterator", 220, kCol, kSing}},
        {"contains", "(Ljava/lang/Object;)Z", {"rt_Collection_contains", 220, kCol, kSing}},
        {"add", "(Ljava/lang/Object;)Z", {"rt_Collection_add", 220, kCol, -1}},
        {"get", "(I)Ljava/lang/Object;", {"rt_List_get", 221, kList, kSing}},
        {"get", "(Ljava/lang/Object;)Ljava/lang/Object;", {"rt_Map_get", 227, kMap, kChm}},
        {"size", "()I", {"rt_Collection_size", 220, kCol, kSing}},
        {"size", "()I", {"rt_Map_size", 227, kMap, kChm}},
        {"isEmpty", "()Z", {"rt_Collection_isEmpty", 220, kCol, kSing}},
        {"isEmpty", "()Z", {"rt_Map_isEmpty", 227, kMap, kChm}},
    };
    const BuiltinVdispArm* arms[2]{};
    size_t n = 0;
    for (const auto& r : kRules) if (r.nm == vk.name && r.dc == vk.desc && n < 2) arms[n++] = &r.arm;
    for (size_t i = 0; i < n; ++i) {
        const auto& a = *arms[i];
        if (std::none_of(bms.begin(), bms.end(), [&](auto* bm) { return bm->cpp_fn == a.fn; })) continue;
        em.decl_fn(a.fn, rty, param_sig);
        std::string off = em.next_reg(), hit = em.next_reg();
        em.body() << "  " << off << " = sub i32 %cid, " << a.base << "\n";
        if (a.mask != UINT64_MAX && (a.mask & (a.mask + uint64_t{1})) == 0u) {
            uint32_t span = 0; for (uint64_t t = a.mask; t; t >>= 1) ++span;
            em.body() << "  " << hit << " = icmp ult i32 " << off << ", " << span << "\n";
        } else {
            auto r0 = em.next_reg(), r1 = em.next_reg(), r2 = em.next_reg(), r3 = em.next_reg(), r4 = em.next_reg();
            em.body() << "  " << r0 << " = icmp ult i32 " << off << ", 64\n  " << r1 << " = and i32 " << off << ", 63\n  "
                      << r2 << " = zext i32 " << r1 << " to i64\n  " << r3 << " = lshr i64 " << a.mask << ", " << r2 << "\n  "
                      << r4 << " = trunc i64 " << r3 << " to i1\n  " << hit << " = select i1 " << r0 << ", i1 " << r4 << ", i1 false\n";
        }
        if (a.extra >= 0) {
            auto ex = em.next_reg(), both = em.next_reg();
            em.body() << "  " << ex << " = icmp eq i32 %cid, " << a.extra << "\n  " << both << " = or i1 " << hit << ", " << ex << "\n";
            hit = both;
        }
        std::string bh = "bf_h_" + std::to_string(i), bml = "bf_m_" + std::to_string(i);
        em.body() << "  br i1 " << hit << ", label %" << bh << ", label %" << bml << (i + 1 == n ? em.cold_edge(false) : "") << "\n" << bh << ":\n";
        emit_dispatch_tail(em, rty, std::string("@") + a.fn, call_args);
        em.body() << bml << ":\n";
    }
}

} // namespace

void llvm_emit_vdisp_range(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                           size_t begin, size_t end) {
    const auto& vlist = ctx.vdisp_list();
    size_t lim = std::min(end, vlist.size());
    for (size_t vi = begin; vi < lim; ++vi) {
        const auto& vk = vlist[vi];
        std::string ret = parse_method_return_desc(vk.desc);
        std::string rty = llvm_type_for_desc(ret);
        auto params = parse_method_param_descs(vk.desc);
        std::string vd_sym = aot_vdisp_name(vk.scope_pkg, vk.name, vk.desc);

        em.mark_defined_fn(vd_sym);
        em.reset_regs();
        const bool plugin = ctx.is_plugin();
        const bool guard_vd = ctx.is_guarded_vdisp(vi);
        const bool split_vd = ctx.is_split_vdisp(vi);
        if (split_vd) ctx.stats.unwind_split_vdisps.fetch_add(1, std::memory_order_relaxed);
        // Dispatchers are implementation-local wrappers and never exported.
        em.body() << "define " << (em.emit_hidden_vis() ? "hidden " : "") << rty << " @" << vd_sym << "(ptr %self";
        for (size_t i = 0; i < params.size(); ++i) {
            em.body() << ", " << llvm_type_for_desc(params[i]) << " %a" << i;
        }
        // Guarded vdisps are marked noinline so callers' notail calls cannot
        // be inlined away into a constant-stack tail-call cycle.
        em.body() << ") " << (!ctx.open_world ? "local_unnamed_addr " : "") << "uwtable"
                  << (guard_vd ? " noinline" : "") << " {\nentry:\n";

        // Null check on receiver
        std::string npe_s = em.intern_cstr("Null receiver in virtual call " + vk.name);
        em.decl_fn("mcjc_throw_npe", "void", "ptr", false, true, false);
        em.body() << "  %isnull = icmp eq ptr %self, null\n"
                  << "  br i1 %isnull, label %npe, label %disp" << em.cold_edge(true) << "\n"
                  << "npe:\n"
                  << "  call void @mcjc_throw_npe(ptr " << npe_s << ")\n"
                  << "  unreachable\n"
                  << "disp:\n";
        if (guard_vd) {
            em.emit_stack_check();
            ctx.stats.unwind_vdisp_guards.fetch_add(1, std::memory_order_relaxed);
        }
        em.body() << "  %kp = getelementptr inbounds i8, ptr %self, i64 " << lay.target().off_obj_klass << "\n"
                  << "  %klass = load ptr, ptr %kp, align 8\n"
                  << "  %cidp = getelementptr inbounds i8, ptr %klass, i64 " << lay.target().off_ci_cls_id << "\n"
                  << "  %cid = load i32, ptr %cidp, align 4" << em.immutable_load() << "\n";

        std::string call_args = "ptr %self";
        for (size_t i = 0; i < params.size(); ++i) {
            call_args += ", " + llvm_type_for_desc(params[i]) + " %a" + std::to_string(i);
        }
        std::string param_sig = llvm_params_sig(params, true);

        std::string decl_owner;
        if (auto dit = ctx.vdisp_declared_owner().find(vk); dit != ctx.vdisp_declared_owner().end()) {
            decl_owner = dit->second;
        }

        // Collect all dispatch cases (cid -> action).
        std::vector<VdispCase> cases;
        std::unordered_set<int32_t> seen_cids;

        MethodSigKey sig_key{vk.name, vk.desc};
        if (auto sdit = ctx.sig_defining_classes().find(sig_key); !plugin && sdit != ctx.sig_defining_classes().end()) {
            std::vector<const ParsedClass*> cand_classes;
            const auto& csub_map = ctx.concrete_subtypes_of();
            if (sdit->second.size() == 1) {
                auto csub = csub_map.find(sdit->second[0]->name);
                if (csub != csub_map.end()) cand_classes = csub->second;
            } else {
                std::unordered_set<const ParsedClass*> seen_c;
                for (const ParsedClass* dc : sdit->second) {
                    auto csub = csub_map.find(dc->name);
                    if (csub == csub_map.end()) continue;
                    for (const ParsedClass* sub : csub->second) {
                        if (seen_c.insert(sub).second) cand_classes.push_back(sub);
                    }
                }
                std::sort(cand_classes.begin(), cand_classes.end(), [&](const ParsedClass* a, const ParsedClass* b) {
                    return ctx.user_cid(a->name) < ctx.user_cid(b->name);
                });
            }
            for (const ParsedClass* c : cand_classes) {
                const ParsedClass* impl = ctx.resolve_virtual_impl(c->name, decl_owner, vk.name, vk.desc);
                if (!impl || !ctx.is_sig_compiled(impl, vk.name, vk.desc)) continue;
                int32_t cid = ctx.user_cid(c->name);
                if (!seen_cids.insert(cid).second) continue;
                std::string fn = aot_fn_name(impl->name, vk.name, vk.desc);
                em.decl_fn(fn, rty, param_sig);
                bool nt = split_vd && ctx.is_split_vdisp_target(*impl, vk.name, vk.desc);
                cases.push_back({cid, "c_" + std::to_string(cid), fn, 0, 0, 0, false, "", nt});
            }
        }

        if (vk.scope_pkg.empty()) {
            if (auto lit = ctx.sig_indy_lambdas().find(sig_key); lit != ctx.sig_indy_lambdas().end()) {
                for (const auto& [li, bi] : lit->second) {
                    const auto& lam = ctx.indy_lambdas()[li];
                    if (!seen_cids.insert(lam.cls_id).second) continue;
                    std::string fn = aot_lambda_sam_fn_name(lam.id, bi);
                    em.decl_fn(fn, rty, param_sig);
                    bool nt = split_vd && ctx.is_split_vdisp_lambda(li, bi);
                    cases.push_back({lam.cls_id, "c_" + std::to_string(lam.cls_id), fn, 0, lam.id, 0, false, "", nt});
                }
            }
            if (auto ldit = ctx.sig_indy_defaults().find(sig_key); ldit != ctx.sig_indy_defaults().end()) {
                for (const auto& [li, def_impl] : ldit->second) {
                    const auto& lam = ctx.indy_lambdas()[li];
                    if (!seen_cids.insert(lam.cls_id).second) continue;
                    std::string fn = aot_fn_name(def_impl->name, vk.name, vk.desc);
                    em.decl_fn(fn, rty, param_sig);
                    bool nt = split_vd && ctx.is_split_vdisp_target(*def_impl, vk.name, vk.desc);
                    cases.push_back({lam.cls_id, "c_" + std::to_string(lam.cls_id), fn, 0, lam.id, 0, false, "", nt});
                }
            }
        }

        if (!plugin && try_emit_flat_vtable(em, ctx, vi, cases, rty, call_args, split_vd)) cases.clear();

        if (vk.scope_pkg.empty()) {
            if (!ctx.anno_types().empty()) {
                if (vk.name == "annotationType" && vk.desc == "()Ljava/lang/Class;") {
                    for (const auto& at : ctx.anno_types()) {
                        if (!seen_cids.insert(at.cls_id).second) continue;
                        cases.push_back({at.cls_id, "c_" + std::to_string(at.cls_id), "", 1, at.id, 0, false, at.internal_name, false});
                    }
                } else if (auto ait = ctx.sig_anno_attrs().find(sig_key); ait != ctx.sig_anno_attrs().end()) {
                    for (const auto& [ati, ai] : ait->second) {
                        const auto& at = ctx.anno_types()[ati];
                        const auto& attr = at.attrs[ai];
                        if (!seen_cids.insert(at.cls_id).second) continue;
                        uint32_t off = lay.anno_layout(at.id).attr_offsets[ai];
                        bool is_arr = !attr.ret_desc.empty() && attr.ret_desc[0] == '[';
                        cases.push_back({at.cls_id, "c_" + std::to_string(at.cls_id), "", 2, at.id, off, is_arr, "", false});
                    }
                }
            }
        }

        if (plugin && !cases.empty()) {
            // Annotation proxies lack reflection trampolines. Identify local
            // lambdas and annotation proxies by address, never compile-time ID.
            for (const auto& ci : cases) {
                auto sym = ci.kind == 0 ? aot_lambda_ci_name(ci.synthetic_id)
                                       : "g_ci_anno_" + std::to_string(ci.synthetic_id);
                em.decl_global(sym, "%McjClassInfo");
                auto hit = em.next_reg();
                em.body() << "  " << hit << " = icmp eq ptr %klass, @" << sym << "\n"
                          << "  br i1 " << hit << ", label %" << ci.label << ", label %next_" << ci.label << "\n"
                          << "next_" << ci.label << ":\n";
            }
            em.body() << "  br label %def\n";
        } else if (!cases.empty()) {
            em.body() << "  switch i32 %cid, label %def [\n";
            for (const auto& ci : cases) {
                em.body() << "    i32 " << ci.cid << ", label %" << ci.label << "\n";
            }
            em.body() << "  ]\n";
        }

        for (const auto& ci : cases) {
            em.body() << ci.label << ":\n";
            if (ci.kind == 0) {
                emit_dispatch_tail(em, rty, "@" + ci.target_fn, call_args, ci.notail);
                if (ci.notail) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
            } else if (ci.kind == 1) {
                std::string tg = "g_anno_target_ci_" + std::to_string(ci.synthetic_id);
                em.decl_global(tg, "ptr", false);
                em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
                std::string t0 = em.next_reg(), is_n = em.next_reg();
                std::string fb = ci.label + "_fb", go = ci.label + "_go";
                em.body() << "  " << t0 << " = load ptr, ptr @" << tg << ", align 8\n"
                          << "  " << is_n << " = icmp eq ptr " << t0 << ", null\n"
                          << "  br i1 " << is_n << ", label %" << fb << ", label %" << go << em.cold_edge(true) << "\n"
                          << fb << ":\n";
                std::string t1 = llvm_emit_ci_ptr(em, ctx, ci.anno_internal, "");
                std::string co1 = em.next_reg();
                em.body() << "  " << co1 << " = call ptr @mcjc_get_class_obj(ptr " << t1 << ")\n"
                          << "  ret ptr " << co1 << "\n"
                          << go << ":\n";
                std::string co0 = em.next_reg();
                em.body() << "  " << co0 << " = call ptr @mcjc_get_class_obj(ptr " << t0 << ")\n"
                          << "  ret ptr " << co0 << "\n";
            } else {
                std::string fp = em.next_reg(), fv = em.next_reg();
                em.body() << "  " << fp << " = getelementptr inbounds i8, ptr %self, i64 " << ci.attr_off << "\n"
                          << "  " << fv << " = load " << rty << ", ptr " << fp
                          << ", align " << llvm_align_for_desc(ret) << "\n";
                if (ci.attr_is_array) {
                    em.decl_fn("mcjc_obj_virt_clone", "ptr", "ptr");
                    std::string nn = em.next_reg();
                    std::string bb_cl = ci.label + "_cl", bb_nu = ci.label + "_nu";
                    em.body() << "  " << nn << " = icmp ne ptr " << fv << ", null\n"
                              << "  br i1 " << nn << ", label %" << bb_cl << ", label %" << bb_nu << em.cold_edge(false) << "\n"
                              << bb_cl << ":\n";
                    std::string clv = em.next_reg();
                    em.body() << "  " << clv << " = call ptr @mcjc_obj_virt_clone(ptr " << fv << ")\n"
                              << "  ret ptr " << clv << "\n"
                              << bb_nu << ":\n"
                              << "  ret ptr null\n";
                } else {
                    em.body() << "  ret " << rty << " " << fv << "\n";
                }
            }
        }

        // Default: builtin polymorphic fallbacks
        if (!cases.empty()) em.body() << "def:\n";
        if (ctx.dynamic_dispatch()) emit_dynamic_fallback(em, ctx, vk, params, rty);
        auto bms = ctx.find_all_builtin_virtuals(vk.name, vk.desc);
        // Overloaded builtin signatures (e.g. hasNext, get, size, iterator) otherwise
        // probe mcj_is_assignable_from on every call and force callee-saved spills in the
        // vdisp prologue. Cache winning (klass -> fn) pairs per thread and outline the
        // miss probe into a noinline cold helper so the fast path stays 0-spill.
        const bool only_object_bm = (bms.size() == 1 && bms[0]->owner == "java/lang/Object");
        const bool cache_builtin = ctx.opts.devirt && !bms.empty() && !only_object_bm;
        if (cache_builtin && !ctx.open_world && !plugin && vk.scope_pkg.empty()) {
            emit_builtin_vdisp_fast(em, vk, bms, rty, param_sig, call_args);
        }
        const bool outline_slow = cache_builtin;
        std::string cache;
        size_t cache_slots = 8;
        if (cache_builtin) {
            ctx.stats.cached_dispatchers.fetch_add(1, std::memory_order_relaxed);
            cache_slots = (bms.size() >= 8) ? 16 : ((bms.size() >= 4) ? 8 : 4);
            cache = "@.dispatch_cache." + std::to_string(vi);
            em.add_module_global(cache + " = internal thread_local global [" +
                                 std::to_string(cache_slots) + " x {ptr, ptr}] zeroinitializer, align 8");
            if (cache_slots >= 8) {
                em.body() << "  %cid_hi = lshr i32 %cid, 3\n"
                          << "  %cid_mix = xor i32 %cid, %cid_hi\n"
                          << "  %index = and i32 %cid_mix, " << (cache_slots - 1) << "\n";
            } else {
                em.body() << "  %index = and i32 %cid, " << (cache_slots - 1) << "\n";
            }
            em.body() << "  %entry_ptr = getelementptr inbounds [" << cache_slots
                      << " x {ptr, ptr}], ptr " << cache << ", i32 0, i32 %index\n"
                      << "  %fn_ptr = getelementptr inbounds {ptr, ptr}, ptr %entry_ptr, i32 0, i32 1\n"
                      << "  %cached_class = load ptr, ptr %entry_ptr, align 8\n"
                      << "  %hit = icmp eq ptr %klass, %cached_class\n"
                      << "  br i1 %hit, label %cached, label %lookup" << em.cold_edge(false) << "\n"
                      << "cached:\n"
                      << "  %fn = load ptr, ptr %fn_ptr, align 8\n";
            emit_dispatch_tail(em, rty, "%fn", call_args);
            em.body() << "lookup:\n";
        }
        std::string slow_sym;
        if (outline_slow) {
            slow_sym = vd_sym + "__slow";
            emit_dispatch_tail(em, rty, "@" + slow_sym, call_args);
            em.body() << "}\n\n";
            em.mark_defined_fn(slow_sym);
            em.reset_regs();
            em.body() << "define internal " << rty << " @" << slow_sym << "(ptr %self";
            for (size_t i = 0; i < params.size(); ++i) {
                em.body() << ", " << llvm_type_for_desc(params[i]) << " %a" << i;
            }
            em.body() << ") noinline cold uwtable {\nentry:\n"
                      << "  %kp = getelementptr inbounds i8, ptr %self, i64 " << lay.target().off_obj_klass << "\n"
                      << "  %klass = load ptr, ptr %kp, align 8\n"
                      << "  %cidp = getelementptr inbounds i8, ptr %klass, i64 " << lay.target().off_ci_cls_id << "\n"
                      << "  %cid = load i32, ptr %cidp, align 4" << em.immutable_load() << "\n";
            if (cache_slots >= 8) {
                em.body() << "  %cid_hi = lshr i32 %cid, 3\n"
                          << "  %cid_mix = xor i32 %cid, %cid_hi\n"
                          << "  %index = and i32 %cid_mix, " << (cache_slots - 1) << "\n";
            } else {
                em.body() << "  %index = and i32 %cid, " << (cache_slots - 1) << "\n";
            }
            em.body() << "  %entry_ptr = getelementptr inbounds [" << cache_slots
                      << " x {ptr, ptr}], ptr " << cache << ", i32 0, i32 %index\n"
                      << "  %fn_ptr = getelementptr inbounds {ptr, ptr}, ptr %entry_ptr, i32 0, i32 1\n";
        }
        bool emitted_uncond = false;
        std::unordered_set<std::string> emitted_owners;
        for (const auto* bm : bms) {
            if (!emitted_owners.insert(bm->owner).second) continue;
            em.decl_fn(bm->cpp_fn, rty, param_sig);
            if (bm->owner == "java/lang/Object") {
                if (cache_builtin) {
                    em.body() << "  store ptr @" << bm->cpp_fn << ", ptr %fn_ptr, align 8\n"
                              << "  store ptr %klass, ptr %entry_ptr, align 8\n";
                }
                emit_dispatch_tail(em, rty, "@" + bm->cpp_fn, call_args);
                emitted_uncond = true;
                break;
            } else {
                std::string ci_p = llvm_emit_ci_ptr(em, ctx, bm->owner, "");
                em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr");
                std::string inst = llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr %self, ptr " + ci_p, "");
                if (ctx.dynamic_dispatch() && bm->owner == "java/util/Enumeration") {
                    // The runtime represents ZipFile.entries(), Hashtable.keys(),
                    // etc. with an Iterator, and the Enumeration adapters consume
                    // precisely that representation. It lacks an Enumeration CI.
                    auto it = llvm_emit_ci_ptr(em, ctx, "java/util/Iterator", "");
                    auto match = llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr %self, ptr " + it, "");
                    auto either = em.next_reg();
                    em.body() << "  " << either << " = or i32 " << inst << ", " << match << "\n";
                    inst = either;
                }
                std::string ok = em.next_reg();
                std::string id = std::to_string(em.next_tu_id());
                std::string bb_hit = "bm_h_" + id, bb_nxt = "bm_n_" + id;
                em.body() << "  " << ok << " = icmp ne i32 " << inst << ", 0\n"
                          << "  br i1 " << ok << ", label %" << bb_hit << ", label %" << bb_nxt << "\n"
                          << bb_hit << ":\n";
                if (cache_builtin) {
                    em.body() << "  store ptr @" << bm->cpp_fn << ", ptr %fn_ptr, align 8\n"
                              << "  store ptr %klass, ptr %entry_ptr, align 8\n";
                }
                emit_dispatch_tail(em, rty, "@" + bm->cpp_fn, call_args);
                em.body() << bb_nxt << ":\n";
            }
        }
        if (!emitted_uncond) {
            if (vk.name == "clone" && vk.desc == "()Ljava/lang/Object;") {
                em.decl_fn("mcjc_array_clone", "ptr", "ptr");
                em.decl_fn("rt_Object_clone", "ptr", "ptr");
                std::string adp = em.next_reg(), ad = em.next_reg(), isa = em.next_reg();
                em.body() << "  " << adp << " = getelementptr inbounds i8, ptr %klass, i64 " << lay.target().off_ci_array_dims << "\n"
                          << "  " << ad << " = load i8, ptr " << adp << ", align 1\n"
                          << "  " << isa << " = icmp ne i8 " << ad << ", 0\n"
                          << "  br i1 " << isa << ", label %cl_arr, label %cl_obj\n"
                          << "cl_arr:\n"
                          << "  %ca = tail call ptr @mcjc_array_clone(ptr %self)\n  ret ptr %ca\n"
                          << "cl_obj:\n"
                          << "  %co = tail call ptr @rt_Object_clone(ptr %self)\n  ret ptr %co\n";
            } else if (vk.name == "toString" && vk.desc == "()Ljava/lang/String;") {
                em.decl_fn("mcjc_obj_virt_toString", "ptr", "ptr");
                em.body() << "  %ts = tail call ptr @mcjc_obj_virt_toString(ptr %self)\n  ret ptr %ts\n";
            } else if (vk.name == "equals" && vk.desc == "(Ljava/lang/Object;)Z") {
                em.decl_fn("mcjc_obj_virt_equals", "i32", "ptr, ptr");
                em.body() << "  %eq = tail call i32 @mcjc_obj_virt_equals(ptr %self, ptr %a0)\n  ret i32 %eq\n";
            } else if (vk.name == "hashCode" && vk.desc == "()I") {
                em.decl_fn("mcjc_obj_virt_hashCode", "i32", "ptr");
                em.body() << "  %hc = tail call i32 @mcjc_obj_virt_hashCode(ptr %self)\n  ret i32 %hc\n";
            } else {
                std::string ms = em.intern_cstr(vk.name + vk.desc);
                em.decl_fn("mcjc_throw_abstract_method", "void", "ptr", false, true, false);
                em.body() << "  call void @mcjc_throw_abstract_method(ptr " << ms << ")\n  unreachable\n";
            }
        }
        em.body() << "}\n\n";
    }
}

// ============================================================================
// Meta Unit: Anno Factories, Resources, mcj_program_init, main / mcj_aot_main
// ============================================================================

void llvm_emit_meta_unit(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                         const std::string& main_cls, bool emit_exe_main,
                         bool embed_resources, bool emit_per_class_meta, bool no_main) {
    const auto& bits = ctx.subtype_bits();
    if (!bits.empty()) {
        em.mark_defined_global("mcj_subtypes");
        em.body() << "@mcj_subtypes = " << (em.emit_hidden_vis() ? "hidden " : "") << "constant [" << bits.size() << " x i8] "
                  << llvm_escape_bytes(bits.data(), bits.size()) << ", align 64\n";
    }
    if (emit_per_class_meta) {
        for (const auto* c : ctx.topo_order()) {
            if (!ctx.is_plugin() || !ctx.imports.count(c->name)) llvm_emit_class_metadata(em, ctx, lay, *c);
        }
    }

    // 1. Annotation instance factories & repeatable extractors
    std::vector<std::pair<int32_t, int32_t>> repeatable_pairs; // (elem_tid, container_tid)
    if (!ctx.anno_types().empty()) {
        std::function<std::string(const ParsedAnnoValue&, const std::string&)> emit_anno_val;
        emit_anno_val = [&](const ParsedAnnoValue& v, const std::string& exp_desc) -> std::string {
            switch (v.kind) {
                case ParsedAnnoValue::BOOLEAN: return v.i ? "1" : "0";
                case ParsedAnnoValue::BYTE:
                case ParsedAnnoValue::SHORT:
                case ParsedAnnoValue::CHAR:
                case ParsedAnnoValue::INT: return std::to_string(static_cast<int32_t>(v.i));
                case ParsedAnnoValue::LONG: return std::to_string(v.i);
                case ParsedAnnoValue::FLOAT: return llvm_float_const(static_cast<float>(v.d));
                case ParsedAnnoValue::DOUBLE: return llvm_double_const(v.d);
                case ParsedAnnoValue::STRING: {
                    std::string cs = em.intern_cstr(v.s1);
                    em.decl_fn("mcjc_str_literal", "ptr", "ptr, i64");
                    return llvm_emit_call(em, "ptr", "mcjc_str_literal",
                                          "ptr " + cs + ", i64 " + std::to_string(v.s1.size()), "");
                }
                case ParsedAnnoValue::CLASS: {
                    std::string cn = anno_desc_to_internal_ll(v.s1);
                    std::string ci = llvm_emit_ci_ptr(em, ctx, cn, "");
                    em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
                    return llvm_emit_call(em, "ptr", "mcjc_get_class_obj", "ptr " + ci, "");
                }
                case ParsedAnnoValue::ENUM: {
                    std::string en = anno_desc_to_internal_ll(v.s1);
                    std::string fo;
                    if (ctx.resolve_field(en, v.s2, v.s1, true, fo)) {
                        if (!ctx.clinit_is_noop(fo)) {
                            std::string cln = aot_clinit_name(fo);
                            em.decl_fn(cln, "void", "");
                            em.body() << "  call void @" << cln << "()\n";
                        }
                        std::string sf = aot_sfield_name(fo, v.s2, v.s1);
                        em.decl_global(sf, "ptr", false);
                        std::string r = em.next_reg();
                        em.body() << "  " << r << " = load ptr, ptr @" << sf << ", align 8\n";
                        return r;
                    }
                    return "null";
                }
                case ParsedAnnoValue::ANNOTATION: {
                    if (!v.nested.empty()) {
                        auto it = ctx.anno_inst_map().find(&v.nested[0]);
                        if (it != ctx.anno_inst_map().end()) {
                            std::string fn = "anno_inst_" + std::to_string(it->second);
                            em.decl_fn(fn, "ptr", "");
                            return llvm_emit_call(em, "ptr", fn, "", "");
                        }
                    }
                    return "null";
                }
                case ParsedAnnoValue::ARRAY: {
                    std::string ed = (!exp_desc.empty() && exp_desc[0] == '[')
                        ? exp_desc.substr(1)
                        : (v.array.empty() ? std::string("Ljava/lang/Object;") : infer_anno_val_desc_ll(v.array[0]));
                    int atype = 0;
                    const char* st_fn = nullptr;
                    if (ed == "Z") { atype = 4; st_fn = "mcjc_bastore"; }
                    else if (ed == "C") { atype = 5; st_fn = "mcjc_castore"; }
                    else if (ed == "F") { atype = 6; st_fn = "mcjc_fastore"; }
                    else if (ed == "D") { atype = 7; st_fn = "mcjc_dastore"; }
                    else if (ed == "B") { atype = 8; st_fn = "mcjc_bastore"; }
                    else if (ed == "S") { atype = 9; st_fn = "mcjc_sastore"; }
                    else if (ed == "I") { atype = 10; st_fn = "mcjc_iastore"; }
                    else if (ed == "J") { atype = 11; st_fn = "mcjc_lastore"; }
                    std::string arr;
                    if (atype != 0) {
                        em.decl_fn("mcjc_new_prim_array", "ptr", "i8, i32");
                        arr = llvm_emit_call(em, "ptr", "mcjc_new_prim_array",
                                             "i8 " + std::to_string(atype) + ", i32 " + std::to_string(v.array.size()), "");
                        std::string vty = llvm_type_for_desc(ed);
                        em.decl_fn(st_fn, "void", "ptr, i32, " + vty);
                        for (size_t i = 0; i < v.array.size(); ++i) {
                            std::string ev = emit_anno_val(v.array[i], ed);
                            em.body() << "  call void @" << st_fn << "(ptr " << arr << ", i32 " << i
                                      << ", " << vty << " " << ev << ")\n";
                        }
                    } else {
                        std::string eci = llvm_emit_ci_ptr(em, ctx, anno_desc_to_internal_ll(ed), "");
                        em.decl_fn("mcjc_new_obj_array", "ptr", "ptr, i32");
                        arr = llvm_emit_call(em, "ptr", "mcjc_new_obj_array",
                                             "ptr " + eci + ", i32 " + std::to_string(v.array.size()), "");
                        em.decl_fn("mcjc_aastore", "void", "ptr, i32, ptr");
                        for (size_t i = 0; i < v.array.size(); ++i) {
                            std::string ev = emit_anno_val(v.array[i], ed);
                            em.body() << "  call void @mcjc_aastore(ptr " << arr << ", i32 " << i
                                      << ", ptr " << ev << ")\n";
                        }
                    }
                    return arr;
                }
            }
            return "null";
        };

        for (const auto& inst : ctx.anno_instances()) {
            const auto& at = ctx.anno_types()[inst.type_id];
            const auto& al = lay.anno_layout(at.id);
            std::string fn = "anno_inst_" + std::to_string(inst.id);
            std::string aci = "g_ci_anno_" + std::to_string(at.id);
            em.mark_defined_fn(fn);
            em.decl_global(aci, "%McjClassInfo", false);
            em.decl_fn("mcjc_new_subobj", "ptr", "ptr, i32, i64");
            em.reset_regs();
            em.body() << "define ptr @" << fn << "() uwtable {\nentry:\n";
            std::string a = llvm_emit_call(em, "ptr", "mcjc_new_subobj",
                                           "ptr @" + aci + ", i32 0, i64 " + std::to_string(al.total_size), "");
            for (size_t ai = 0; ai < at.attrs.size(); ++ai) {
                const auto& attr = at.attrs[ai];
                const ParsedAnnoValue* val = attr.default_val;
                for (const auto& [en, ev] : inst.anno->elements) {
                    if (en == attr.name) { val = &ev; break; }
                }
                if (val) {
                    std::string rv = emit_anno_val(*val, attr.ret_desc);
                    std::string fp = em.next_reg();
                    em.body() << "  " << fp << " = getelementptr inbounds i8, ptr " << a
                              << ", i64 " << al.attr_offsets[ai] << "\n"
                              << "  store " << llvm_type_for_desc(attr.ret_desc) << " " << rv
                              << ", ptr " << fp << ", align " << llvm_align_for_desc(attr.ret_desc) << "\n";
                }
            }
            em.body() << "  ret ptr " << a << "\n}\n\n";
        }

        for (const auto& at : ctx.anno_types()) {
            if (!at.repeatable_container.empty()) {
                auto cit = ctx.anno_type_map().find(at.repeatable_container);
                if (cit != ctx.anno_type_map().end()) {
                    const auto& cat = ctx.anno_types()[cit->second];
                    const auto& cal = lay.anno_layout(cat.id);
                    for (size_t ai = 0; ai < cat.attrs.size(); ++ai) {
                        if (cat.attrs[ai].name == "value" && !cat.attrs[ai].ret_desc.empty() &&
                            cat.attrs[ai].ret_desc[0] == '[') {
                            std::string efn = "anno_extract_" + std::to_string(at.id);
                            em.mark_defined_fn(efn);
                            em.body() << "define internal ptr @" << efn << "(ptr %c) uwtable {\nentry:\n"
                                      << "  %nn = icmp ne ptr %c, null\n"
                                      << "  br i1 %nn, label %rd, label %nu" << em.cold_edge(false) << "\n"
                                      << "rd:\n"
                                      << "  %fp = getelementptr inbounds i8, ptr %c, i64 " << cal.attr_offsets[ai] << "\n"
                                      << "  %v = load ptr, ptr %fp, align 8\n"
                                      << "  ret ptr %v\n"
                                      << "nu:\n"
                                      << "  ret ptr null\n}\n\n";
                            repeatable_pairs.push_back({at.id, cat.id});
                            break;
                        }
                    }
                }
            }
        }
    }

    // 2. Embedded JAR resources
    std::string res_sym;
    if (embed_resources && !ctx.program().resources.empty()) {
        std::vector<std::string> data_syms;
        data_syms.reserve(ctx.program().resources.size());
        for (const auto& r : ctx.program().resources) {
            data_syms.push_back(em.intern_bytes(r.data.data(), r.data.size()));
        }
        res_sym = "g_mcj_resources";
        em.mark_defined_global(res_sym);
        em.body() << "@" << res_sym << " = internal constant [" << ctx.program().resources.size()
                  << " x %McjResourceEntry] [\n";
        for (size_t i = 0; i < ctx.program().resources.size(); ++i) {
            const auto& r = ctx.program().resources[i];
            std::string ps = em.intern_cstr(r.path);
            em.body() << "  %McjResourceEntry { ptr " << ps << ", ptr " << data_syms[i]
                      << ", i64 " << r.data.size() << " }"
                      << (i + 1 < ctx.program().resources.size() ? "," : "") << "\n";
        }
        em.body() << "], align 8\n\n";
    }

    // 2b. Class generic signatures (emitted strictly when Class.getTypeParameters is referenced)
    bool need_cls_sigs = false;
    for (const auto* c : ctx.topo_order()) {
        if (ctx.is_plugin() && ctx.imports.count(c->name)) continue;
        for (size_t i = 1; i < c->cp.size(); ++i) {
            uint8_t tag = c->cp[i].tag;
            if (tag == CP_METHODREF || tag == CP_INTERFACE_METHODREF) {
                std::string owner, mname, mdesc;
                c->cp_member(static_cast<uint16_t>(i), owner, mname, mdesc);
                if (mname == "getTypeParameters" && mdesc == "()[Ljava/lang/reflect/TypeVariable;") {
                    need_cls_sigs = true;
                    break;
                }
            }
        }
        if (need_cls_sigs) break;
    }
    std::string cls_sig_sym;
    size_t cls_sig_count = 0;
    if (need_cls_sigs) {
        std::vector<std::pair<std::string, std::string>> entries;
        for (const auto* c : ctx.topo_order()) {
            if (ctx.is_plugin() && ctx.imports.count(c->name)) continue;
            if (c->signature.empty() || c->signature[0] != '<') continue;
            std::string ci = aot_ci_name(c->name);
            em.decl_global(ci, "%McjClassInfo", false);
            entries.emplace_back(std::move(ci), em.intern_cstr(c->signature));
        }
        if (!entries.empty()) {
            cls_sig_sym = "g_mcj_cls_sigs";
            cls_sig_count = entries.size();
            em.mark_defined_global(cls_sig_sym);
            em.body() << "@" << cls_sig_sym << " = internal constant [" << cls_sig_count
                      << " x { ptr, ptr }] [\n";
            for (size_t i = 0; i < cls_sig_count; ++i) {
                em.body() << "  { ptr, ptr } { ptr @" << entries[i].first << ", ptr " << entries[i].second << " }"
                          << (i + 1 < cls_sig_count ? "," : "") << "\n";
            }
            em.body() << "], align 8\n\n";
        }
    }

    // 2c. Native unwind frame table (closed-world --aot-opt=+unwind-frames)
    std::string unwind_sym;
    size_t unwind_count = 0;
    if (ctx.opts.unwind_frames && !ctx.open_world) {
        std::vector<std::pair<std::string, std::string>> entries;
        for (const auto* c : ctx.topo_order()) {
            if (ctx.is_plugin() && ctx.imports.count(c->name)) continue;
            std::string dot_s;
            std::string file_s;
            for (const auto& m : c->methods) {
                if (!ctx.is_method_compiled(*c, m)) continue;
                bool is_sync = (m.access_flags & ACC_SYNCHRONIZED) != 0;
                if (ctx.opts.nothrow_frame && ctx.nothrow_method(m) &&
                    !is_sync && m.code.exceptions.empty() &&
                    !ctx.needs_stack_guard(m) && !ctx.is_stack_sensitive(m)) {
                    continue;
                }
                if (dot_s.empty()) {
                    dot_s = em.intern_cstr(slash_to_dot(c->name));
                    file_s = c->source_file.empty() ? "null" : em.intern_cstr(c->source_file);
                }
                std::string fn_sym = aot_fn_name(c->name, m.name, m.descriptor);
                std::string ret_ty = llvm_type_for_desc(parse_method_return_desc(m.descriptor));
                auto params = parse_method_param_descs(m.descriptor);
                std::string params_ty;
                if (!(m.access_flags & ACC_STATIC)) params_ty = "ptr";
                for (const auto& pd : params) {
                    if (!params_ty.empty()) params_ty += ", ";
                    params_ty += llvm_type_for_desc(pd);
                }
                em.decl_fn(fn_sym, ret_ty, params_ty);
                std::string mname_s = em.intern_cstr(m.name);
                std::string meta_sym = "@.umeta." + std::to_string(em.next_tu_id());
                em.add_module_global(
                    meta_sym + " = private unnamed_addr constant %McjMethodMeta { ptr " + dot_s +
                    ", ptr " + mname_s + ", ptr " + file_s + ", ptr null, i32 0 }, align 8");
                entries.emplace_back(std::move(fn_sym), std::move(meta_sym));
            }
        }
        if (!entries.empty()) {
            unwind_sym = "g_mcj_unwind_table";
            unwind_count = entries.size();
            em.mark_defined_global(unwind_sym);
            em.body() << "@" << unwind_sym << " = internal constant [" << unwind_count
                      << " x { ptr, ptr }] [\n";
            for (size_t i = 0; i < unwind_count; ++i) {
                em.body() << "  { ptr, ptr } { ptr @" << entries[i].first << ", ptr " << entries[i].second << " }"
                          << (i + 1 < unwind_count ? "," : "") << "\n";
            }
            em.body() << "], align 8\n\n";
        }
    }

    // 3. mcj_program_init()
    em.mark_defined_fn("mcj_program_init");
    em.reset_regs();
    em.body() << "define void @mcj_program_init() uwtable {\nentry:\n";
    if (!res_sym.empty()) {
        em.decl_fn("mcjc_register_resources", "void", "ptr, i64");
        em.body() << "  call void @mcjc_register_resources(ptr @" << res_sym
                  << ", i64 " << ctx.program().resources.size() << ")\n";
    }
    if (!cls_sig_sym.empty()) {
        em.decl_fn("mcj_register_class_signatures", "void", "ptr, i64");
        em.body() << "  call void @mcj_register_class_signatures(ptr @" << cls_sig_sym
                  << ", i64 " << cls_sig_count << ")\n";
    }
    if (!unwind_sym.empty()) {
        em.decl_fn("mcjc_register_unwind_table", "void", "ptr, i64");
        em.body() << "  call void @mcjc_register_unwind_table(ptr @" << unwind_sym
                  << ", i64 " << unwind_count << ")\n";
    }
    const char* reg = !ctx.is_plugin() ? "mcjc_register_class" : "mcjc_register_dynamic_class";
    em.decl_fn(reg, "void", "ptr");
    for (const auto& lam : ctx.indy_lambdas()) {
        std::string lci = aot_lambda_ci_name(lam.id);
        em.decl_global(lci, "%McjClassInfo", false);
        em.body() << "  call void @" << reg << "(ptr @" << lci << ")\n";
    }
    if (!ctx.anno_types().empty()) {
        for (const auto& at : ctx.anno_types()) {
            std::string tci_g = "g_anno_target_ci_" + std::to_string(at.id);
            std::string aif_g = "g_anno_ifaces_" + std::to_string(at.id);
            std::string aci_g = "g_ci_anno_" + std::to_string(at.id);
            em.decl_global(tci_g, "ptr", false);
            em.decl_global(aif_g, "[2 x ptr]", false);
            em.decl_global(aci_g, "%McjClassInfo", false);
            std::string ci_val = llvm_emit_ci_ptr(em, ctx, at.internal_name, "");
            std::string ann_ci = llvm_emit_ci_ptr(em, ctx, "java/lang/annotation/Annotation", "");
            std::string gp1 = em.next_reg();
            em.body() << "  store ptr " << ci_val << ", ptr @" << tci_g << ", align 8\n"
                      << "  store ptr " << ci_val << ", ptr @" << aif_g << ", align 8\n"
                      << "  " << gp1 << " = getelementptr inbounds ptr, ptr @" << aif_g << ", i64 1\n"
                      << "  store ptr " << ann_ci << ", ptr " << gp1 << ", align 8\n"
                      << "  call void @" << reg << "(ptr @" << aci_g << ")\n";
        }
        for (const auto& at : ctx.anno_types()) {
            if (at.has_inherited) {
                em.decl_fn("mcjc_register_inherited_annotation", "void", "ptr");
                std::string tci = em.next_reg();
                em.body() << "  " << tci << " = load ptr, ptr @g_anno_target_ci_" << at.id << ", align 8\n"
                          << "  call void @mcjc_register_inherited_annotation(ptr " << tci << ")\n";
            }
        }
        for (const auto& [etid, ctid] : repeatable_pairs) {
            em.decl_fn("mcj_register_repeatable_annotation", "void", "ptr, ptr, ptr");
            std::string eci = em.next_reg(), cci = em.next_reg();
            em.body() << "  " << eci << " = load ptr, ptr @g_anno_target_ci_" << etid << ", align 8\n"
                      << "  " << cci << " = load ptr, ptr @g_anno_target_ci_" << ctid << ", align 8\n"
                      << "  call void @mcj_register_repeatable_annotation(ptr " << eci << ", ptr " << cci
                      << ", ptr @anno_extract_" << etid << ")\n";
        }
    }
    for (const auto* c : ctx.topo_order()) {
        if (ctx.is_plugin() && ctx.imports.count(c->name)) continue;
        std::string ifn = "mcj_init_cls_" + aot_mangle(c->name);
        em.decl_fn(ifn, "void", "");
        em.body() << "  call void @" << ifn << "()\n";
    }
    em.body() << "  ret void\n}\n\n";

    if (ctx.is_plugin()) {
        // Keep the DSO resident: the host retains static roots and method pointers.
        em.body() << "@mcj_plugin_register = alias void (), ptr @mcj_program_init\n";
        const auto n = ctx.topo_order().size() - ctx.imports.size();
        em.body() << "@plugin_classes = internal constant [" << n + 1 << " x ptr] [";
        for (const auto* c : ctx.topo_order()) {
            if (ctx.is_plugin() && ctx.imports.count(c->name)) continue;
            auto ci = aot_ci_name(c->name);
            em.decl_global(ci, "%McjClassInfo", false);
            em.body() << "ptr @" << ci << ", ";
        }
        em.body() << "ptr null]\ndefine ptr @mcj_plugin_classes() { ret ptr @plugin_classes }\n";
        return;
    }

    // 4. Program entry point: main(i32, ptr) or dso_local mcj_aot_main()
    if (!main_cls.empty()) {
        em.decl_fn("mcjc_rt_init", "void", "i32, ptr");
        em.decl_fn("mcjc_rt_shutdown", "void", "");
        em.decl_fn("mcjc_print_uncaught_exception", "void", "ptr");
        em.decl_fn("mcjc_mcjobj_ptr_typeinfo", "ptr", ""); // anchor @_ZTIP6McjObj in libmcj_rt.a
        em.decl_fn(em.personality_sym(), "i32", "", true);
        em.decl_global("_ZTIP6McjObj", "ptr", true);
        em.decl_fn("llvm.eh.typeid.for", "i32", "ptr", false, false, true);
        em.decl_fn("__cxa_begin_catch", "ptr", "ptr", false, false, true);
        em.decl_fn("__cxa_end_catch", "void", "");

        std::string main_clinit = aot_clinit_name(main_cls);
        std::string main_fn = aot_fn_name(main_cls, "main", "([Ljava/lang/String;)V");
        em.decl_fn(main_clinit, "void", "");
        em.decl_fn(main_fn, "void", "ptr");

        em.mark_defined_fn("mcj_host_post_init");
        em.body() << "define weak " << (em.is_no_link() ? "" : "dso_local ")
                  << "void @mcj_host_post_init(i32 %argc, ptr %argv) {\nentry:\n"
                  << "  ret void\n"
                  << "}\n\n";

        if (emit_exe_main || no_main) {
            const char* entry_sym = no_main ? "mcj_aot_main" : "main";
            em.mark_defined_fn(entry_sym);
            em.decl_fn("mcjc_make_main_args", "ptr", "i32, ptr");
            em.body() << "define " << (no_main && !em.is_no_link() ? "dso_local " : "")
                      << (no_main && em.is_windows() ? "dllexport " : "")
                      << "i32 @" << entry_sym << "(i32 %argc, ptr %argv) uwtable personality ptr @"
                      << em.personality_sym() << " {\nentry:\n"
                      << "  %ti = call ptr @mcjc_mcjobj_ptr_typeinfo()\n"
                      << "  call void @mcjc_rt_init(i32 %argc, ptr %argv)\n"
                      << "  call void @mcj_program_init()\n"
                      << "  call void @mcj_host_post_init(i32 %argc, ptr %argv)\n"
                      << "  invoke void @" << main_clinit << "() to label %mkargs unwind label %lpad\n"
                      << "mkargs:\n"
                      << "  %args = invoke ptr @mcjc_make_main_args(i32 %argc, ptr %argv) to label %runmain unwind label %lpad\n"
                      << "runmain:\n"
                      << "  invoke void @" << main_fn << "(ptr %args) to label %ok unwind label %lpad\n"
                      << "ok:\n"
                      << "  call void @mcjc_rt_shutdown()\n"
                      << "  ret i32 0\n"
                      << "lpad:\n"
                      << "  %lp = landingpad { ptr, i32 }\n"
                      << "          catch ptr @_ZTIP6McjObj\n"
                      << "  %exn = extractvalue { ptr, i32 } %lp, 0\n"
                      << "  %sel = extractvalue { ptr, i32 } %lp, 1\n"
                      << "  %tid = call i32 @llvm.eh.typeid.for(ptr @_ZTIP6McjObj)\n"
                      << "  %is_mcj = icmp eq i32 %sel, %tid\n"
                      << "  br i1 %is_mcj, label %caught, label %rethrow" << em.cold_edge(false) << "\n"
                      << "caught:\n"
                      << "  %ex = call ptr @__cxa_begin_catch(ptr %exn)\n"
                      << "  call void @__cxa_end_catch()\n"
                      << "  call void @mcjc_print_uncaught_exception(ptr %ex)\n"
                      << "  call void @mcjc_rt_shutdown()\n"
                      << "  ret i32 1\n"
                      << "rethrow:\n"
                      << "  resume { ptr, i32 } %lp\n"
                      << "}\n";
        } else {
            em.mark_defined_fn("mcj_aot_main");
            em.decl_global("MCJ_CLS_java_lang_String", "%McjClassInfo", true);
            em.decl_fn("mcjc_new_obj_array", "ptr", "ptr, i32");
            std::string arg0 = em.intern_cstr("mcj_aot");
            em.add_module_global("@.empty_argv = private unnamed_addr constant [1 x ptr] [ptr " + arg0 + "], align 8");
            em.body() << "define dso_local " << (em.is_windows() ? "dllexport " : "")
                      << "i32 @mcj_aot_main() uwtable personality ptr @" << em.personality_sym() << " {\nentry:\n"
                      << "  %ti = call ptr @mcjc_mcjobj_ptr_typeinfo()\n"
                      << "  call void @mcjc_rt_init(i32 1, ptr @.empty_argv)\n"
                      << "  call void @mcj_program_init()\n"
                      << "  call void @mcj_host_post_init(i32 1, ptr @.empty_argv)\n"
                      << "  invoke void @" << main_clinit << "() to label %mkargs unwind label %lpad\n"
                      << "mkargs:\n"
                      << "  %args = invoke ptr @mcjc_new_obj_array(ptr @MCJ_CLS_java_lang_String, i32 0) to label %runmain unwind label %lpad\n"
                      << "runmain:\n"
                      << "  invoke void @" << main_fn << "(ptr %args) to label %ok unwind label %lpad\n"
                      << "ok:\n"
                      << "  call void @mcjc_rt_shutdown()\n"
                      << "  ret i32 0\n"
                      << "lpad:\n"
                      << "  %lp = landingpad { ptr, i32 }\n"
                      << "          catch ptr @_ZTIP6McjObj\n"
                      << "  %exn = extractvalue { ptr, i32 } %lp, 0\n"
                      << "  %sel = extractvalue { ptr, i32 } %lp, 1\n"
                      << "  %tid = call i32 @llvm.eh.typeid.for(ptr @_ZTIP6McjObj)\n"
                      << "  %is_mcj = icmp eq i32 %sel, %tid\n"
                      << "  br i1 %is_mcj, label %caught, label %rethrow" << em.cold_edge(false) << "\n"
                      << "caught:\n"
                      << "  %ex = call ptr @__cxa_begin_catch(ptr %exn)\n"
                      << "  call void @__cxa_end_catch()\n"
                      << "  call void @mcjc_print_uncaught_exception(ptr %ex)\n"
                      << "  call void @mcjc_rt_shutdown()\n"
                      << "  ret i32 1\n"
                      << "rethrow:\n"
                      << "  resume { ptr, i32 } %lp\n"
                      << "}\n";
        }
    }
}

} // namespace mcj
