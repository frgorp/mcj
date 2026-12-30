#pragma once

#include "classpath/class_reader.h"
#include "native/aot_types.h"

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

// Collision-free injective C++ identifier mangling and formatting helpers.
std::string aot_mangle(std::string_view s);
std::string aot_desc_hash(std::string_view desc);
std::string aot_octal_str_lit(std::string_view bytes);
std::string aot_cpp_type(std::string_view desc);
char aot_slot_field(std::string_view desc);
std::string aot_package_of(std::string_view internal_name);

std::string aot_fn_name(const std::string& owner, const std::string& name, const std::string& desc);
std::string aot_vdisp_name(const std::string& scope_pkg, const std::string& name, const std::string& desc);
std::string aot_field_name(const std::string& owner, const std::string& name, const std::string& desc);
std::string aot_sfield_name(const std::string& owner, const std::string& name, const std::string& desc);
std::string aot_clinit_name(const std::string& owner);
std::string aot_clinit_body_name(const std::string& owner);
std::string aot_clinit_state_name(const std::string& owner);
std::string aot_struct_name(const std::string& owner);
std::string aot_ci_name(const std::string& owner);
std::string aot_cid_name(const std::string& owner);
std::string aot_lambda_struct_name(int32_t id);
std::string aot_lambda_ci_name(int32_t id);
std::string aot_lambda_cid_name(int32_t id);
std::string aot_lambda_factory_name(int32_t id);
std::string aot_lambda_sam_fn_name(int32_t id, size_t bridge_idx_or_max);

// Emit exact C++ literal for an integer/long/float/double constant without UB/rounding.
std::string aot_int_lit(int32_t v);
std::string aot_long_lit(int64_t v);
std::string aot_float_bits_expr(float f);
std::string aot_double_bits_expr(double d);
std::string aot_float_raw_expr(uint32_t bits);
std::string aot_double_raw_expr(uint64_t bits);

// Whole-program AOT compilation context shared across aot_compiler, aot_dispatch, aot_indy, aot_bytecode.
class AotContext {
public:
    explicit AotContext(const AotProgram& program);

    const AotProgram& program() const { return program_; }
    const std::vector<const ParsedClass*>& topo_order() const { return topo_order_; }
    const ParsedClass* find_class(const std::string& internal_name) const;
    int32_t user_cid(const std::string& internal_name) const;
    int32_t next_cid() { return next_cid_++; }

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

    // Determine C++ base struct & McjClassInfo expression for a class/type name.
    std::string cpp_base_struct_for(const ParsedClass& c) const;
    std::string class_info_expr(const std::string& internal_or_array_name) const;
    bool has_direct_ci_symbol(const std::string& internal_name) const;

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

    // Main class resolution.
    std::string resolve_main_class(const std::string& explicit_main) const;

    // Code emission for headers, per-class metadata, sharded dispatchers, and hooks.
    void emit_common_header(std::ostream& out, bool include_rt_header, bool emit_pragma_once = true) const;
    void emit_class_metadata(std::ostream& out, const ParsedClass& c) const;
    void emit_meta_unit(std::ostream& out, const std::string& main_cls, bool emit_exe_main,
                        bool embed_resources, bool emit_per_class_meta = true) const;
    void emit_dispatch_preamble(std::ostream& out) const;
    void emit_vdisp_range(std::ostream& out, size_t begin, size_t end) const;
    void emit_dispatch_unit(std::ostream& out) const;
    void emit_class_clinit_and_hooks(std::ostream& out, const ParsedClass& c) const;

private:
    const AotProgram& program_;
    std::unordered_map<std::string, const ParsedClass*> cls_map_;
    std::vector<const ParsedClass*> topo_order_;
    std::unordered_map<std::string, int32_t> user_cid_;
    int32_t next_cid_ = 1000;

    std::unordered_map<std::string, BuiltinClassSpec> builtin_classes_;
    std::vector<BuiltinMethodSpec> builtin_methods_;
    std::unordered_map<std::string, std::vector<size_t>> builtin_methods_by_sig_; // "name#desc" -> indices
    std::vector<BuiltinSFieldSpec> builtin_sfields_;
    std::vector<BuiltinFieldSpec> builtin_fields_;

    std::vector<IndyLambdaClass> indy_lambdas_;
    std::unordered_map<std::string, int32_t> indy_site_map_;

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
    std::set<ScopedVdispKey> vdisp_keys_;
    std::vector<ScopedVdispKey> vdisp_list_;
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
