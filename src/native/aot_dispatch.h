#pragma once

#include "classpath/class_reader.h"
#include "native/aot_types.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcj {

// Builtin method flags matching src/native/runtime/mcj_rt_builtins.def
constexpr uint32_t MCJ_BM_STATIC  = 1u << 0;
constexpr uint32_t MCJ_BM_CTOR    = 1u << 1;
constexpr uint32_t MCJ_BM_VIRTUAL = 1u << 2;

struct BuiltinClassSpec {
    std::string internal_name;
    std::string cpp_struct;
    std::string ci_sym;
    std::string super_internal;
    std::string alloc_fn;
    std::vector<std::string> interfaces;
};

struct BuiltinMethodSpec {
    std::string owner;
    std::string name;
    std::string desc;
    std::string cpp_fn;
    uint32_t flags = 0;
};

struct BuiltinSFieldSpec {
    std::string owner;
    std::string name;
    std::string desc;
    std::string cpp_expr;
};

struct BuiltinFieldSpec {
    std::string owner;
    std::string name;
    std::string desc;
    std::string getter_fn;
    std::string setter_fn;
};

struct MethodSigKey {
    std::string name;
    std::string desc;
    bool operator<(const MethodSigKey& o) const {
        return name != o.name ? name < o.name : desc < o.desc;
    }
    bool operator==(const MethodSigKey& o) const {
        return name == o.name && desc == o.desc;
    }
};

struct MethodSigKeyHash {
    size_t operator()(const MethodSigKey& k) const noexcept {
        size_t h1 = std::hash<std::string>{}(k.name);
        size_t h2 = std::hash<std::string>{}(k.desc);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

struct ScopedVdispKey {
    std::string scope_pkg; // empty for public/protected global dispatch; package name for package-private dispatch
    std::string name;
    std::string desc;
    bool operator<(const ScopedVdispKey& o) const {
        if (scope_pkg != o.scope_pkg) return scope_pkg < o.scope_pkg;
        if (name != o.name) return name < o.name;
        return desc < o.desc;
    }
};

// Synthetic concrete class synthesized for an invokedynamic LambdaMetafactory call site.
struct IndyLambdaBridge {
    std::string name;
    std::string desc;
};

struct IndyLambdaClass {
    int32_t id = 0;                        // 0, 1, 2, ...
    int32_t cls_id = 0;                    // unique McjClassInfo cls_id (>= 1000)
    std::string owner_class;               // enclosing class containing the indy instruction
    std::string synthetic_name;            // e.g. "com/foo/Bar$$McjLambda$0"
    std::string iface_internal;            // return type of invokedType (functional interface)
    std::vector<std::string> extra_ifaces; // FLAG_MARKERS + Serializable if FLAG_SERIALIZABLE
    std::vector<std::string> cap_descs;    // captured field descriptors (params of invokedType)

    std::string sam_name;                  // invokedName
    std::string sam_desc;                  // samMethodType descriptor
    std::string instantiated_desc;         // instantiatedMethodType descriptor
    std::vector<IndyLambdaBridge> bridges; // FLAG_BRIDGES extra methods

    uint8_t impl_ref_kind = 0;             // 5=virtual, 6=static, 7=special, 8=newSpecial, 9=interface
    std::string impl_owner;
    std::string impl_name;
    std::string impl_desc;
};

// Synthetic concrete proxy metadata for @Retention(RUNTIME) annotations.
struct AnnoAttrSpec {
    std::string name;
    std::string ret_desc;
    const ParsedAnnoValue* default_val = nullptr;
};

struct AnnoTypeSpec {
    int32_t id = 0;
    int32_t cls_id = 0;
    std::string internal_name;
    std::vector<AnnoAttrSpec> attrs;
    bool has_inherited = false;
    std::string repeatable_container;
};

struct AnnoInstanceSpec {
    int32_t id = 0;
    int32_t type_id = 0;
    const ParsedAnnotation* anno = nullptr;
};

struct AnnoBindingSpec {
    std::string owner_class;
    int32_t kind = 0; // 0 = class, 1 = field, 2 = method
    size_t member_idx = 0;
    int32_t inst_id = 0;
};

// Collision-free injective symbol mangling & JVM bytecode length helpers.
size_t aot_jvm_insn_len(const std::vector<uint8_t>& bc, size_t pc);
std::string aot_mangle(std::string_view s);
std::string aot_desc_hash(std::string_view desc);
std::string aot_package_of(std::string_view internal_name);

std::string aot_fn_name(const std::string& owner, const std::string& name, const std::string& desc);
std::string aot_vdisp_name(const std::string& scope_pkg, const std::string& name, const std::string& desc);
std::string aot_sfield_name(const std::string& owner, const std::string& name, const std::string& desc);
std::string aot_clinit_name(const std::string& owner);
std::string aot_clinit_body_name(const std::string& owner);
std::string aot_clinit_state_name(const std::string& owner);
std::string aot_ci_name(const std::string& owner);
std::string aot_lambda_ci_name(int32_t id);
std::string aot_lambda_factory_name(int32_t id);
std::string aot_lambda_sam_fn_name(int32_t id, size_t bridge_idx_or_max);

// Only the counters are mutable during parallel IR emission.
struct AotPassStats {
    std::atomic<size_t> direct{0}, bimorphic{0}, getters{0}, intervals{0}, cached_dispatchers{0};
    std::atomic<size_t> nonnull_this{0}, alloc_returns{0}, cold_edges{0};
    std::atomic<size_t> frames_elided{0}, frames_lazy{0}, bitmap_sites{0}, flat_tables{0}, flat_bytes{0}, flat_capped{0};
    std::atomic<size_t> inline_arrays{0}, inline_divs{0}, inline_casts{0}, inline_instanceofs{0};
    std::atomic<size_t> unwind_guards{0}, unwind_vdisp_guards{0}, unwind_split_vdisps{0}, unwind_notail{0}, unwind_noinline{0};
};

// Whole-program AOT analysis & dispatch context shared across aot_compiler, aot_dispatch, aot_indy, aot_llvm*.
class AotContext {
public:
    explicit AotContext(const AotProgram& program, AotOptFlags flags = {});
    const AotOptFlags opts;
    // Set before analysis. Imported host classes are available for resolution,
    // but the plugin's local numbering is never a runtime class ID.
    bool open_world = false;
    bool allow_unsupported_define_class = false;
    std::vector<std::string> open_packages; // slash-separated prefixes, empty means all
    bool is_sealed(const ParsedClass& cls) const;
    std::unordered_set<std::string> imports;
    bool is_plugin() const { return open_world && !imports.empty(); }
    int32_t class_id_limit() const { return next_cid_; } // exclusive, includes synthetic types
    mutable AotPassStats stats;
    static constexpr int32_t first_user_cid = 1000;
    size_t subtype_stride() const { return (topo_order_.size() + 7) / 8; }
    const std::vector<uint8_t>& subtype_bits() const { return subtype_bits_; }
    bool nothrow_method(const ParsedMethod& method) const { return nothrow_.contains(&method); }
    bool lazy_frame_method(const ParsedMethod& method) const { return lazy_frame_.contains(&method); }
    uint32_t recursive_scc_id(const ParsedMethod& method) const {
        auto it = recursive_scc_.find(&method);
        return it != recursive_scc_.end() ? it->second : 0;
    }
    bool needs_stack_guard(const ParsedMethod& method) const { return stack_guard_.contains(&method); }
    bool is_reflective_caller(const ParsedMethod& method) const { return reflective_callers_.contains(&method); }
    bool is_stack_sensitive(const ParsedMethod& method) const { return stack_sensitive_.contains(&method); }
    bool is_guarded_vdisp(size_t vi) const { return vi < guarded_vdisp_.size() && guarded_vdisp_[vi] != 0; }
    bool is_guarded_vdisp(const std::string& scope_pkg, const std::string& name, const std::string& desc) const;
    bool is_split_vdisp(size_t vi) const { return vi < split_vdisp_.size() && split_vdisp_[vi] != 0; }
    bool is_split_vdisp_target(const ParsedClass& cls, std::string_view name, std::string_view desc) const;
    bool is_split_vdisp_lambda(size_t li, size_t bi) const {
        return split_vdisp_lambdas_.contains(split_lambda_key(li, bi));
    }
    bool clinit_is_noop(const std::string& cls_name) const { return clinit_noop_.contains(cls_name); }
    bool clinit_covered_by(const ParsedClass& caller, const std::string& target_name) const;
    bool is_assertion_disabled_field(const std::string& owner, const std::string& name) const;
    static const char* callback_interface_sig(std::string_view param_desc, const char*& desc_out);
    static bool is_pure_nothrow_static_builtin(std::string_view owner, std::string_view name, std::string_view desc);
    static uint64_t builtin_method_noescape_mask(std::string_view owner, std::string_view name,
                                                 std::string_view desc, bool is_static, bool is_ctor);
    static uint64_t builtin_method_lambda_safe_mask(std::string_view owner, std::string_view name,
                                                    std::string_view desc, bool is_static);
    static bool is_passthrough_arg0_builtin(uint8_t op, std::string_view owner,
                                            std::string_view name, std::string_view desc);
    static bool is_std_lambda_iface(std::string_view iface);
    static bool is_std_lambda_sam(std::string_view owner, std::string_view name, std::string_view desc);
    uint64_t noescape_params(const ParsedMethod& method) const {
        auto it = noescape_params_.find(&method);
        return it != noescape_params_.end() ? it->second : 0ULL;
    }
    uint64_t lambda_safe_params(const ParsedMethod& method) const {
        auto it = lambda_safe_params_.find(&method);
        return it != lambda_safe_params_.end() ? it->second : 0ULL;
    }
    uint64_t noescape_params_by_sym(const std::string& sym) const {
        auto it = noescape_params_by_sym_.find(sym);
        return it != noescape_params_by_sym_.end() ? it->second : 0ULL;
    }
    uint64_t callee_noescape_mask(const ParsedClass& caller, uint8_t op,
                                  const std::string& owner, const std::string& name,
                                  const std::string& desc,
                                  const std::string* exact_recv_cls = nullptr,
                                  bool for_std_lambda = false) const;

    const AotProgram& program() const { return program_; }
    const std::vector<const ParsedClass*>& topo_order() const { return topo_order_; }
    const ParsedClass* find_class(const std::string& internal_name) const;
    int32_t user_cid(const std::string& internal_name) const;
    int32_t next_cid() { return next_cid_++; }
    // A nonempty interval covers exactly this user class and its subclasses.
    struct ClassRange { int32_t first = 0, count = 0; };
    ClassRange class_range(const std::string& name) const;

    struct CallTargets {
        const ParsedClass* primary = nullptr;
        const ParsedClass* secondary = nullptr;
        int32_t secondary_cid = 0;
        int32_t secondary_count = 1;
        int32_t guard_cid = 0; // speculative single-receiver target, else dispatch
    };
    CallTargets virtual_targets(const std::string& owner, const std::string& name,
                                const std::string& desc) const;

    // Method reachability filter (honors program.reachable_methods when non-empty).
    bool is_method_compiled(const ParsedClass& c, const ParsedMethod& m) const;
    bool is_sig_compiled(const ParsedClass* c, const std::string& name, const std::string& desc) const;

    // Builtin runtime registry (auto-loaded from mcj_rt_builtins.def if present).
    const BuiltinClassSpec* find_builtin_class(const std::string& internal_name) const;
    const BuiltinMethodSpec* find_builtin_method(const std::string& owner,
                                                 const std::string& name,
                                                 const std::string& desc,
                                                 bool is_static,
                                                 bool is_ctor) const;
    const BuiltinSFieldSpec* find_builtin_sfield(const std::string& owner,
                                                 const std::string& name,
                                                 const std::string& desc) const;
    const BuiltinFieldSpec* find_builtin_field(const std::string& owner,
                                               const std::string& name,
                                               const std::string& desc) const;
    std::vector<const BuiltinMethodSpec*> find_all_builtin_virtuals(const std::string& name,
                                                                    const std::string& desc) const;
    bool is_final_builtin_class(const std::string& internal_name) const;

    // Determine nearest runtime C++ base struct name for a user class (for McjBaseKind mapping).
    std::string cpp_base_struct_for(const ParsedClass& c) const;

    // JVMS 5.4.3.2 field resolution (searches class, superinterfaces, then superclass).
    bool resolve_field(const std::string& start_cls,
                       const std::string& name,
                       const std::string& desc,
                       bool is_static,
                       std::string& owner_out,
                       const ParsedField** field_out = nullptr) const;

    // JVMS 5.4.3.3 / 5.4.3.4 / 5.4.5 method resolution.
    bool is_subclass_of(const std::string& sub, const std::string& sup) const;
    bool is_subinterface_of(const std::string& sub, const std::string& sup) const;
    bool class_has_superiface(const std::string& cls_name, const std::string& target_iface) const;
    bool has_defining_class_for_sig(const char* name, const char* desc) const;
    bool method_overrides(const ParsedClass& sub_cls, const ParsedMethod& sub_m,
                          const ParsedClass& sup_cls, const ParsedMethod& sup_m) const;

    // Find concrete implementation for virtual/interface call on concrete class `concrete_cls`
    // given declared call target `declared_owner` (handles package-private overriding & default methods!).
    const ParsedClass* resolve_virtual_impl(const std::string& concrete_cls,
                                            const std::string& declared_owner,
                                            const std::string& name,
                                            const std::string& desc) const;

    // Find direct implementation for invokespecial (constructors, private, super.m, Interface.super.m).
    const ParsedClass* resolve_special_impl(const ParsedClass& caller,
                                            const std::string& target_owner,
                                            const std::string& name,
                                            const std::string& desc) const;

    // Find implementation for invokestatic.
    const ParsedClass* resolve_static_impl(const std::string& target_owner,
                                           const std::string& name,
                                           const std::string& desc) const;

    // Check if (owner, name, desc) refers to a private method in a user class (Java 11 nestmate invokevirtual!).
    const ParsedClass* find_private_method_owner(const std::string& owner,
                                                 const std::string& name,
                                                 const std::string& desc) const;

    // Collect direct superinterfaces of a class that have default methods (for JVMS 5.5 <clinit>).
    std::vector<std::string> default_method_superinterfaces(const ParsedClass& c) const;

    void enable_plugin_builtins();

    // Dispatch tracking & synthetic IndyLambda classes.
    std::vector<IndyLambdaClass>& indy_lambdas() { return indy_lambdas_; }
    const std::vector<IndyLambdaClass>& indy_lambdas() const { return indy_lambdas_; }

    // Map (owner_class, pc) -> indy lambda id (for LambdaMetafactory call sites).
    std::unordered_map<std::string, int32_t>& indy_site_map() { return indy_site_map_; }
    const std::unordered_map<std::string, int32_t>& indy_site_map() const { return indy_site_map_; }

    // Finalize dispatch tables after Pass 1 (indy discovery).
    void build_dispatch_tables();

    // Determine which vdisp scope to use for a virtual/interface call site (empty = global, owner = pkg-private declaring class).
    std::string resolve_declared_pkg_private_owner(const std::string& owner,
                                                   const std::string& name,
                                                   const std::string& desc) const;
    bool needs_vdisp(const std::string& owner, const std::string& name, const std::string& desc,
                     std::string& scope_pkg_out) const;

    const std::set<ScopedVdispKey>& vdisp_keys() const { return vdisp_keys_; }
    const std::vector<ScopedVdispKey>& vdisp_list() const { return vdisp_list_; }
    const std::map<ScopedVdispKey, std::string>& vdisp_declared_owner() const { return vdisp_declared_owner_; }
    size_t vdisp_count() const { return vdisp_list_.size(); }
    bool flat_table_fits(size_t vi, size_t span, size_t targets) const {
        return span <= flat_slot_limits_[vi] && flat_table_dense(span, targets);
    }

    const std::unordered_map<std::string, std::vector<const ParsedClass*>>& concrete_subtypes_of() const { return concrete_subtypes_of_; }
    const std::unordered_map<MethodSigKey, std::vector<const ParsedClass*>, MethodSigKeyHash>& sig_defining_classes() const { return sig_defining_classes_; }
    const std::unordered_map<MethodSigKey, std::vector<std::pair<size_t, size_t>>, MethodSigKeyHash>& sig_indy_lambdas() const { return sig_indy_lambdas_; }
    const std::unordered_map<MethodSigKey, std::vector<std::pair<size_t, const ParsedClass*>>, MethodSigKeyHash>& sig_indy_defaults() const { return sig_indy_defaults_; }
    const std::unordered_map<MethodSigKey, std::vector<std::pair<size_t, size_t>>, MethodSigKeyHash>& sig_anno_attrs() const { return sig_anno_attrs_; }

    bool uses_annotations() const { return uses_annotations_; }
    const std::vector<AnnoTypeSpec>& anno_types() const { return anno_types_; }
    const std::unordered_map<std::string, int32_t>& anno_type_map() const { return anno_type_map_; }
    const std::vector<AnnoInstanceSpec>& anno_instances() const { return anno_instances_; }
    const std::unordered_map<const ParsedAnnotation*, int32_t>& anno_inst_map() const { return anno_inst_map_; }
    const std::vector<AnnoBindingSpec>& anno_bindings() const { return anno_bindings_; }
    const std::unordered_map<std::string, std::vector<size_t>>& anno_bindings_by_class() const { return anno_bindings_by_class_; }

    // Reject unsupported dynamic class generation (or warn when
    // allow_unsupported_define_class is set) and discover proxy support
    // before runtime selection and dispatch planning.
    bool is_forbidden_api(const std::string& owner, const std::string& name, const std::string& desc) const;
    bool check_forbidden_apis(std::string& err_out);
    bool uses_proxy() const { return uses_proxy_; }
    bool dynamic_dispatch() const { return open_world || uses_proxy_; }

    // Detect whether reachable program bytecode references OpenSSL-backed JCA/crypto APIs
    // (MessageDigest, Signature, KeyFactory, KeyStore, X509Certificate, javax.crypto, etc.).
    bool uses_openssl_crypto() const;

    // Main class resolution.
    std::string resolve_main_class(const std::string& explicit_main) const;

private:
    const AotProgram& program_;
    std::unordered_map<std::string, const ParsedClass*> cls_map_;
    std::vector<const ParsedClass*> topo_order_;
    std::unordered_map<std::string, ClassRange> class_ranges_;
    int32_t next_cid_ = first_user_cid;
    std::vector<uint8_t> subtype_bits_;
    std::unordered_set<std::string> open_types_; // includes ancestors of exposed types
    std::unordered_set<const ParsedMethod*> nothrow_;
    std::unordered_set<const ParsedMethod*> lazy_frame_;
    std::unordered_map<const ParsedMethod*, uint64_t> noescape_params_;
    std::unordered_map<const ParsedMethod*, uint64_t> lambda_safe_params_;
    std::unordered_map<std::string, uint64_t> noescape_params_by_sym_;
    std::unordered_map<const ParsedMethod*, uint32_t> recursive_scc_;
    std::unordered_set<const ParsedMethod*> stack_guard_;
    std::unordered_set<const ParsedMethod*> reflective_callers_;
    std::unordered_set<const ParsedMethod*> stack_sensitive_;
    std::vector<uint8_t> guarded_vdisp_;
    std::vector<uint8_t> split_vdisp_;
    std::unordered_set<const ParsedMethod*> split_vdisp_targets_;
    std::unordered_set<uint64_t> split_vdisp_lambdas_;
    static uint64_t split_lambda_key(size_t li, size_t bi) {
        return (static_cast<uint64_t>(li) << 32) | (bi == SIZE_MAX ? UINT32_MAX : static_cast<uint32_t>(bi));
    }
    std::unordered_set<std::string> clinit_noop_;
    std::unordered_set<std::string> has_own_clinit_;
    std::unordered_set<std::string> assertion_disabled_fields_;
    void build_subtype_bitmap();
    void analyze_clinit_noop();
    void analyze_assertion_disabled_fields();
    void analyze_nothrow();
    void analyze_lazy_frame();
    void analyze_unwind_frames();
    void analyze_escape_params();
    bool collect_virtual_noescape_targets(const std::string& owner, const std::string& name,
                                          const std::string& desc,
                                          std::vector<const ParsedMethod*>& out) const;

    std::unordered_map<std::string, BuiltinClassSpec> builtin_classes_;
    std::vector<BuiltinMethodSpec> builtin_methods_;
    std::unordered_map<std::string, std::vector<size_t>> builtin_methods_by_sig_; // "name#desc" -> indices
    std::vector<BuiltinSFieldSpec> builtin_sfields_;
    std::vector<BuiltinFieldSpec> builtin_fields_;

    std::vector<IndyLambdaClass> indy_lambdas_;
    std::unordered_map<std::string, int32_t> indy_site_map_;

    bool uses_proxy_ = false;
    bool uses_annotations_ = false;
    std::vector<AnnoTypeSpec> anno_types_;
    std::unordered_map<std::string, int32_t> anno_type_map_;
    std::vector<AnnoInstanceSpec> anno_instances_;
    std::unordered_map<const ParsedAnnotation*, int32_t> anno_inst_map_;
    std::vector<AnnoBindingSpec> anno_bindings_;
    std::unordered_map<std::string, std::vector<size_t>> anno_bindings_by_class_;

    void collect_annotations();

    // Populated by build_dispatch_tables()
    std::unordered_set<MethodSigKey, MethodSigKeyHash> user_virtual_sigs_;
    std::unordered_set<MethodSigKey, MethodSigKeyHash> pkg_private_sigs_;
    CallTargets analyze_virtual_targets(const std::string& owner, const std::string& name,
                                        const std::string& desc, const std::string& scope) const;
    std::map<ScopedVdispKey, CallTargets> call_targets_; // keyed by declared receiver, not package
    std::set<ScopedVdispKey> vdisp_keys_;
    std::vector<ScopedVdispKey> vdisp_list_;
    std::vector<uint32_t> flat_slot_limits_;
    void plan_flat_tables();
    bool flat_table_dense(size_t span, size_t targets) const {
        // Small SDK tools can have >8K IDs after adding SAMs. Preserve their
        // tables, but always enforce both the hard span and global limits.
        return topo_order_.size() <= 8192 || span <= 8192 || targets * 16 >= span;
    }
    std::map<ScopedVdispKey, std::string> vdisp_declared_owner_; // representative owner for package-private scope

    // Fast O(1) precomputed dispatch & hierarchy indices (eliminates O(|V|*|C|) scans on huge JARs like d8.jar)
    std::unordered_map<std::string, std::vector<std::string>> all_superifaces_;
    std::unordered_map<std::string, std::unordered_set<std::string>> all_superifaces_set_;
    std::unordered_map<std::string, std::vector<const ParsedClass*>> concrete_subtypes_of_;
    std::unordered_map<MethodSigKey, std::vector<const ParsedClass*>, MethodSigKeyHash> sig_defining_classes_;
    std::unordered_map<MethodSigKey, std::vector<std::pair<size_t, size_t>>, MethodSigKeyHash> sig_indy_lambdas_;
    std::unordered_map<MethodSigKey, std::vector<std::pair<size_t, const ParsedClass*>>, MethodSigKeyHash> sig_indy_defaults_;
    std::unordered_map<MethodSigKey, std::vector<std::pair<size_t, size_t>>, MethodSigKeyHash> sig_anno_attrs_;

    void init_builtins();
    bool has_default_methods_recursive(const std::string& iface_name, std::unordered_set<std::string>& vis) const;
    void collect_all_superinterfaces(const std::string& cls_name, std::vector<std::string>& out,
                                     std::unordered_set<std::string>& vis) const;
    const ParsedClass* resolve_class_method_in_chain(const std::string& start_cls,
                                                     const std::string& name,
                                                     const std::string& desc,
                                                     bool allow_private) const;
    const ParsedClass* resolve_default_interface_method(const std::string& cls_name,
                                                        const std::string& name,
                                                        const std::string& desc) const;
};

} // namespace mcj
