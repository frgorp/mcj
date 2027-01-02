#pragma once

#include "native/aot_dispatch.h"

#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcj {

// Inheritable runtime C++ base class kinds matching McjBaseKind in src/native/runtime/mcj_rt.h.
enum McjBaseKindId : int32_t {
    MCJ_BK_OBJ                 = 0,  // McjObj
    MCJ_BK_THROWABLE           = 1,  // McjThrowable
    MCJ_BK_ENUM                = 2,  // McjEnumBase
    MCJ_BK_NUMBER              = 3,  // McjNumber
    MCJ_BK_INPUT_STREAM        = 4,  // McjInputStream
    MCJ_BK_FILTER_INPUT_STREAM = 5,  // McjFilterInputStream
    MCJ_BK_OUTPUT_STREAM       = 6,  // McjOutputStream
    MCJ_BK_FILTER_OUTPUT_STREAM= 7,  // McjFilterOutputStream
    MCJ_BK_DATA_OUTPUT_STREAM  = 8,  // McjDataOutputStream
    MCJ_BK_PRINT_STREAM        = 9,  // McjPrintStream
    MCJ_BK_READER              = 10, // McjReader
    MCJ_BK_WRITER              = 11, // McjWriter
    MCJ_BK_RANDOM              = 12, // McjRandom
    MCJ_BK_LIST                = 13, // McjListBase
    MCJ_BK_SET                 = 14, // McjSetBase
    MCJ_BK_MAP                 = 15, // McjMapBase
    MCJ_BK_THREAD              = 16, // McjThread
    MCJ_BK_URL_LOADER          = 17,
    MCJ_BK_REF                     = 18, // McjRefObj
    MCJ_BK_BYTEARRAY_INPUT_STREAM  = 19, // McjByteArrayIS
    MCJ_BK_BYTEARRAY_OUTPUT_STREAM = 20, // McjByteArrayOS
    MCJ_BK_MAP_ENTRY               = 21, // McjMapEntryObj
    MCJ_BK_THREAD_LOCAL            = 22, // McjThreadLocalObj
    MCJ_BK_ATOMIC_REF              = 23, // McjAtomicRefObj
    MCJ_BK_REENTRANT_LOCK          = 24, // McjReentrantLockObj
    MCJ_BK_EXECUTOR                = 25, // McjExecutorObj
    MCJ_BK_FUTURE_TASK             = 26, // McjFutureTaskObj
    MCJ_BK_COUNT                   = 27,
};

// Target ABI struct sizes & offsets parsed from cached mcj_rt_layout_probe.cpp LLVM IR.
struct TargetLayout {
    uint32_t base_user_offset[MCJ_BK_COUNT] = {};
    uint32_t off_obj_klass = 8;
    uint32_t off_ci_cls_id = 0;
    uint32_t off_ci_array_dims = 64;
    uint32_t sz_class_info = 136;
    uint32_t sz_obj_hooks = 384;
    uint32_t sz_field_info = 40;
    uint32_t sz_method_info = 32;
    uint32_t sz_clinit_state = 16;
    uint32_t off_clinit_state = 0;
    uint32_t sz_stack_frame = 24;
    uint32_t sz_resource_entry = 24;
    uint32_t sz_method_meta = 40;
    uint32_t sz_line_entry = 4;
    uint32_t sz_obj_array = 56;
    uint32_t sz_prim_array = 56;
    uint32_t off_arr_len = 24;
    uint32_t off_arr_elems = 32;
    uint32_t off_obj_monitor = 16;
    // Inline TLS allocator layout (probed at [45..70] per MCJ_GC_MODE).
    uint32_t gc_mode = 1;
    uint32_t gc_tls_size = 0;
    uint32_t off_gc_defer_depth = 0;
    uint32_t off_gc_bump_cur = 0;
    uint32_t off_gc_bump_end = 0;
    uint32_t off_gc_free_head = 0;
    uint32_t gc_tls_elem_stride = 8;
    uint32_t gc_slab_size = 0;
    uint32_t gc_slab_data_off = 0;
    uint32_t gc_alloc_bits_off = 0;
    uint32_t gc_sc_idx[4] = {0, 1, 2, 3};
    uint32_t gc_sc_size[4] = {24, 32, 40, 48};
    uint32_t gc_sc_recip[4] = {0, 0, 0, 0};
    uint32_t gc_monitor_bits_init = 0;
    uint32_t tlab_size = 0;
    uint32_t off_tlab_cur = 0;
    uint32_t off_tlab_end = 0;
};

struct ClassLayout {
    int32_t base_kind = MCJ_BK_OBJ;
    uint32_t total_size = 24;
    // Keyed by "owner_internal#field_name#field_desc" -> exact byte offset in object
    std::unordered_map<std::string, uint32_t> field_offsets;
    // Sorted byte offsets of all McjObj* instance fields across superclasses + self
    std::vector<uint32_t> ref_offsets;
};

struct LambdaLayout {
    uint32_t total_size = 24;
    std::vector<uint32_t> cap_offsets;
    std::vector<uint32_t> ref_offsets;
};

struct AnnoLayout {
    uint32_t total_size = 24;
    std::vector<uint32_t> attr_offsets;
    std::vector<uint32_t> ref_offsets;
};

// Precomputed exact field/object layouts for all user classes, IndyLambdas, and Anno proxies.
class LlvmLayoutTable {
public:
    LlvmLayoutTable(const AotContext& ctx, const TargetLayout& target);

    const TargetLayout& target() const { return target_; }
    const ClassLayout* find_class_layout(const std::string& internal_name) const;
    uint32_t field_offset(const std::string& owner_internal,
                          const std::string& field_name,
                          const std::string& field_desc) const;
    const LambdaLayout& lambda_layout(int32_t lam_id) const { return lambda_layouts_[lam_id]; }
    const AnnoLayout& anno_layout(int32_t anno_type_id) const { return anno_layouts_[anno_type_id]; }

    static int32_t base_kind_from_cpp_struct(std::string_view cpp_struct);

private:
    TargetLayout target_;
    std::unordered_map<std::string, ClassLayout> class_layouts_;
    std::vector<LambdaLayout> lambda_layouts_;
    std::vector<AnnoLayout> anno_layouts_;
};

// Self-contained per-TU opaque-pointer LLVM IR emitter (thread-safe: one instance per worker TU).
class LlvmTuEmitter {
public:
    LlvmTuEmitter(std::string target_triple, const AotContext& ctx, bool no_link = false);
    const char* cold_edge(bool true_is_cold) const {
        if (!ctx_.opts.ir_meta) return "";
        ctx_.stats.cold_edges.fetch_add(1, std::memory_order_relaxed);
        return true_is_cold ? ", !prof !0" : ", !prof !1";
    }
    // Only valid for static read-only metadata globals (McjClassInfo fields and
    // @mcj_subtypes) in closed-world builds. Do NOT attach to heap-object loads
    // (klass, array length/elems.ptr, lambda captures): runtime constructors and
    // allocators write an initial placeholder (e.g. nullptr/0/memset/base klass)
    // before the final store, which LLVM treats as UB under !invariant.load when
    // ThinLTO inlines the constructor.
    const char* immutable_load() const {
        return (ctx_.opts.ir_meta && !ctx_.open_world) ? ", !invariant.load !2" : "";
    }

    std::ostringstream& body() { return body_; }

    // Intern a NUL-terminated C string constant; returns "@.str.N" (usable as `ptr`).
    std::string intern_cstr(std::string_view s);
    // Intern raw byte array (no trailing NUL unless included); returns "@.bin.N".
    std::string intern_bytes(const uint8_t* data, size_t len);

    // Register an external function declaration (deduplicated by symbol name).
    void decl_fn(const std::string& name, const std::string& ret_ty, const std::string& params_ty,
                 bool is_vararg = false, bool is_noreturn = false, bool is_nounwind = false);
    // Register an external global variable/constant (deduplicated by symbol name).
    void decl_global(const std::string& name, const std::string& ll_ty, bool is_const = false);
    // Register a symbol as defined in this TU (suppresses any matching external decl).
    void mark_defined_fn(const std::string& name) { defined_fns_.insert(name); }
    void mark_defined_global(const std::string& name) { defined_globals_.insert(name); }
    // Append a module-level internal global definition (e.g. cached ldc string slot, method meta).
    void add_module_global(std::string def_line) { module_globals_.push_back(std::move(def_line)); }
    // Allocate a unique TU-wide ID for internal globals/helpers.
    uint32_t next_tu_id() { return tu_counter_++; }

    bool has_jni() const {
        return fn_decls_.count("mcjc_jni_env") || fn_decls_.count("mcjc_jni_load") ||
               fn_decls_.count("mcjc_jni_load_library");
    }
    bool is_x86_64() const { return triple_.starts_with("x86_64"); }
    bool is_windows() const { return triple_.find("windows") != std::string::npos; }
    bool is_no_link() const { return no_link_; }
    bool emit_hidden_vis() const { return !is_windows() && !no_link_; }
    const char* personality_sym() const {
        return is_windows() ? "__gxx_personality_seh0" : "__gxx_personality_v0";
    }
    bool supports_inline_stack_check() const {
        return !no_link_ && (triple_.starts_with("x86_64") || triple_.starts_with("aarch64")) &&
               triple_.find("android") == std::string::npos && !is_windows();
    }

    // Emit an entry stack-overflow guard (inline TLS compare + preserve_mostcc slow
    // path on supported targets when inline_fast_ops is enabled; else mcjc_stack_check).
    void emit_stack_check();

    // Request emission of internal JVMS div/rem helpers in this TU (only emitted if used).
    void need_idiv() { need_idiv_ = true; }
    void need_irem() { need_irem_ = true; }
    void need_ldiv() { need_ldiv_ = true; }
    void need_lrem() { need_lrem_ = true; }

    // Request emission of inline TLS allocator externs and preserve_mostcc slow wrappers.
    void need_gc_tls(uint32_t sz) {
        if (sz > gc_tls_size_) gc_tls_size_ = sz;
    }
    void need_tlab_tls(uint32_t sz) {
        if (sz > tlab_size_) tlab_size_ = sz;
    }
    void need_new_obj_pm(uint32_t slot_idx) {
        if (slot_idx < 4u) need_new_obj_pm_mask_ |= static_cast<uint8_t>(1u << slot_idx);
    }

    // Allocate a fresh SSA register or label suffix inside the current function.
    std::string next_reg() { return "%r" + std::to_string(reg_counter_++); }
    void reset_regs() { reg_counter_ = 0; }

    // Active lazy-frame metadata for llvm_emit_call inside a deferred-frame method.
    void set_lazy_frame(std::string_view meta_sym, size_t pc) {
        lazy_meta_sym_.assign(meta_sym.data(), meta_sym.size());
        lazy_pc_ = pc;
    }
    void clear_lazy_frame() {
        lazy_meta_sym_.clear();
        lazy_pc_ = 0;
    }
    const std::string& lazy_meta_sym() const { return lazy_meta_sym_; }
    size_t lazy_pc() const { return lazy_pc_; }

    // Assemble final complete .ll module text.
    std::string finish() const;

private:
    const AotContext& ctx_;
    std::string triple_;
    bool no_link_ = false;
    uint32_t reg_counter_ = 0;
    uint32_t tu_counter_ = 0;
    std::vector<std::string> module_globals_;

    std::unordered_map<std::string, std::string> cstr_map_;
    std::vector<std::pair<std::string, std::string>> cstr_list_; // (sym, raw_bytes_with_nul)
    std::vector<std::pair<std::string, std::vector<uint8_t>>> bin_list_;

    struct FnDecl {
        std::string ret_ty;
        std::string params_ty;
        bool is_vararg = false;
        bool is_noreturn = false;
        bool is_nounwind = false;
    };
    std::map<std::string, FnDecl> fn_decls_;
    std::unordered_set<std::string> defined_fns_;

    struct GlobalDecl {
        std::string ll_ty;
        bool is_const = false;
    };
    std::map<std::string, GlobalDecl> global_decls_;
    std::unordered_set<std::string> defined_globals_;

    bool need_idiv_ = false;
    bool need_irem_ = false;
    bool need_ldiv_ = false;
    bool need_lrem_ = false;
    bool need_stack_check_pm_ = false;
    uint32_t gc_tls_size_ = 0;
    uint32_t tlab_size_ = 0;
    uint8_t need_new_obj_pm_mask_ = 0;

    std::string lazy_meta_sym_;
    size_t lazy_pc_ = 0;

    std::ostringstream body_;
};

// Shared LLVM IR type & literal formatting helpers
std::string llvm_type_for_desc(std::string_view desc);
std::string llvm_zero_for_desc(std::string_view desc);
uint32_t llvm_align_for_desc(std::string_view desc);
std::string llvm_escape_bytes(const uint8_t* data, size_t len);
std::string llvm_float_bits_const(uint32_t bits);
std::string llvm_double_bits_const(uint64_t bits);
std::string llvm_float_const(float f);
std::string llvm_double_const(double d);
std::string llvm_params_sig(const std::vector<std::string>& param_descs, bool with_self);

// Direct ELF symbol name for a builtin or user McjClassInfo (empty if dynamic e.g. "[L...;" or unknown).
std::string llvm_direct_ci_sym(const AotContext& ctx, const std::string& internal_name);

// Emit LLVM IR computing a `ptr` to McjClassInfo* for any internal/array/primitive name.
// If `unwind_lpad` is non-empty, throwing runtime calls use `invoke ... unwind label %<unwind_lpad>`.
std::string llvm_emit_ci_ptr(LlvmTuEmitter& em, const AotContext& ctx,
                             const std::string& internal_or_array_name,
                             const std::string& unwind_lpad = "");

// Emit an invoke or call in LLVM IR (using invoke when unwind_lpad is non-empty and !is_nounwind).
std::string llvm_emit_call(LlvmTuEmitter& em,
                           const std::string& ret_ty,
                           const std::string& fn_sym,
                           const std::string& args_ir,
                           const std::string& unwind_lpad,
                           bool is_noreturn = false,
                           bool is_nounwind = false,
                           bool is_preserve_most = false);

// Emit LLVM IR adapting `val` from `from_desc` to `to_desc` (boxing, unboxing, widening/narrowing, checkcast).
std::string llvm_emit_type_adapt(LlvmTuEmitter& em, const AotContext& ctx,
                                 const std::string& val_reg,
                                 const std::string& from_desc,
                                 const std::string& to_desc,
                                 const std::string& unwind_lpad);

// Emit direct MethodHandle target call in LLVM IR (used by IndyLambda SAM bodies).
std::string llvm_emit_direct_mh_call(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                                     uint8_t ref_kind, const std::string& owner,
                                     const std::string& name, const std::string& desc,
                                     const std::vector<std::string>& arg_regs,
                                     const std::string& res_desc,
                                     const std::string& unwind_lpad);

// Parse mcj_rt_layout_info[71] from clang++ -S -emit-llvm output of mcj_rt_layout_probe.cpp.
bool parse_target_layout_from_ll(const std::string& ll_text, TargetLayout& out, std::string& err_out);

// Top-level pure LLVM IR unit emitters
void llvm_emit_method_body(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                           const ParsedClass& cls, const ParsedMethod& m);
void llvm_emit_class_metadata(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                              const ParsedClass& cls);
void llvm_emit_indy_lambdas_range(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                                  size_t begin, size_t end);
void llvm_emit_anno_preamble(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay);
void llvm_emit_dispatch_preamble(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay);
void llvm_emit_vdisp_range(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                           size_t begin, size_t end);
void llvm_emit_meta_unit(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                         const std::string& main_cls, bool emit_exe_main,
                         bool embed_resources, bool emit_per_class_meta,
                         bool no_main = false);

} // namespace mcj
