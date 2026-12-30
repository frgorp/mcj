#include "native/aot_indy.h"
#include "native/aot_bytecode.h"
#include "common/util.h"
#include "java/sema.h"

#include <cstring>
#include <sstream>
#include <unordered_set>

namespace mcj {

namespace {

uint16_t rd_u2(const std::vector<uint8_t>& bc, size_t pc) {
    return (uint16_t(bc[pc]) << 8) | bc[pc + 1];
}

// Inspect CONSTANT_InvokeDynamic (tag 18) or CONSTANT_Dynamic (tag 17) directly from cls.cp
bool decode_indy_or_condy(const ParsedClass& cls, uint16_t cp_idx, uint8_t expected_tag,
                          uint16_t& bsm_idx, std::string& name, std::string& desc) {
    if (cp_idx == 0 || cp_idx >= cls.cp.size()) return false;
    const auto& e = cls.cp[cp_idx];
    if (e.tag != expected_tag) return false;
    bsm_idx = e.idx1;
    uint16_t nt_idx = e.idx2;
    if (nt_idx == 0 || nt_idx >= cls.cp.size() || cls.cp[nt_idx].tag != 12) return false;
    name = cls.cp_utf8(cls.cp[nt_idx].idx1);
    desc = cls.cp_utf8(cls.cp[nt_idx].idx2);
    return bsm_idx < cls.bootstrap_methods.size();
}

bool decode_method_handle(const ParsedClass& cls, uint16_t idx,
                          uint8_t& ref_kind, std::string& owner, std::string& name, std::string& desc) {
    if (idx == 0 || idx >= cls.cp.size() || cls.cp[idx].tag != 15) return false;
    ref_kind = cls.cp[idx].ref_kind;
    cls.cp_member(cls.cp[idx].idx1, owner, name, desc);
    return !owner.empty() && !name.empty();
}

std::string decode_method_type(const ParsedClass& cls, uint16_t idx) {
    if (idx == 0 || idx >= cls.cp.size() || cls.cp[idx].tag != 16) return "";
    return cls.cp_utf8(cls.cp[idx].idx1);
}

std::string site_key(const std::string& owner, const std::string& mname, const std::string& mdesc, size_t pc) {
    return owner + "#" + mname + "#" + mdesc + "@" + std::to_string(pc);
}

std::string val_to_str_expr(const std::string& desc, const std::string& expr) {
    if (desc == "I") return "mcj_val_str_i(" + expr + ")";
    if (desc == "J") return "mcj_val_str_j(" + expr + ")";
    if (desc == "F") return "mcj_val_str_f(" + expr + ")";
    if (desc == "D") return "mcj_val_str_d(" + expr + ")";
    if (desc == "Z") return "mcj_val_str_z(" + expr + ")";
    if (desc == "C") return "mcj_val_str_c(" + expr + ")";
    if (desc == "B") return "mcj_val_str_b(" + expr + ")";
    if (desc == "S") return "mcj_val_str_s(" + expr + ")";
    return "mcj_val_str_r(" + expr + ")";
}

std::string box_expr(const std::string& prim_desc, const std::string& expr) {
    if (prim_desc == "I") return "mcj_box_int(" + expr + ")";
    if (prim_desc == "J") return "mcj_box_long(" + expr + ")";
    if (prim_desc == "F") return "mcj_box_float(" + expr + ")";
    if (prim_desc == "D") return "mcj_box_double(" + expr + ")";
    if (prim_desc == "Z") return "mcj_box_bool(" + expr + ")";
    if (prim_desc == "B") return "mcj_box_byte(" + expr + ")";
    if (prim_desc == "S") return "mcj_box_short(" + expr + ")";
    if (prim_desc == "C") return "mcj_box_char(" + expr + ")";
    return expr;
}

std::string unbox_expr(const std::string& prim_desc, const std::string& expr) {
    if (prim_desc == "I") return "mcj_unbox_int(" + expr + ")";
    if (prim_desc == "J") return "mcj_unbox_long(" + expr + ")";
    if (prim_desc == "F") return "mcj_unbox_float(" + expr + ")";
    if (prim_desc == "D") return "mcj_unbox_double(" + expr + ")";
    if (prim_desc == "Z") return "mcj_unbox_bool(" + expr + ")";
    if (prim_desc == "B") return "mcj_unbox_byte(" + expr + ")";
    if (prim_desc == "S") return "mcj_unbox_short(" + expr + ")";
    if (prim_desc == "C") return "mcj_unbox_char(" + expr + ")";
    return expr;
}

std::string desc_to_internal_type(const std::string& desc) {
    if (desc.size() >= 2 && desc.front() == 'L' && desc.back() == ';') {
        return desc.substr(1, desc.size() - 2);
    }
    return desc;
}

// Emit direct call to an arbitrary target method (user or builtin) for LambdaMetafactory / condy.
void emit_direct_mh_call(std::ostream& out,
                         const AotContext& ctx,
                         uint8_t ref_kind,
                         const std::string& owner,
                         const std::string& name,
                         const std::string& desc,
                         const std::vector<std::string>& arg_exprs,
                         const std::string& res_var,
                         const std::string& res_desc) {
    auto mp = parse_method_param_descs(desc);
    std::string ret = parse_method_return_desc(desc);
    bool is_static = (ref_kind == 6);
    bool is_ctor = (ref_kind == 8);

    auto assign_ret = [&](const std::string& call_expr) {
        if (!res_var.empty() && res_desc != "V") {
            out << "    " << aot_cpp_type(ret) << " __raw_ret = " << call_expr << ";\n";
            out << "    " << res_var << " = " << aot_emit_type_adapt(ctx, "__raw_ret", ret, res_desc) << ";\n";
        } else {
            out << "    " << call_expr << ";\n";
        }
    };

    if (is_ctor) {
        // REF_newInvokeSpecial: allocate object + invoke <init>
        std::string obj_expr;
        if (ctx.find_class(owner)) {
            out << "    " << aot_clinit_name(owner) << "();\n";
            obj_expr = "mcj_alloc<" + aot_struct_name(owner) + ">()";
        } else if (const auto* bc = ctx.find_builtin_class(owner); bc && !bc->alloc_fn.empty()) {
            obj_expr = bc->alloc_fn + "()";
        } else {
            obj_expr = "mcj_alloc<McjObj>(" + ctx.class_info_expr(owner) + ")";
        }
        out << "    McjObj* __new_obj = " << obj_expr << ";\n";
        // Call <init>
        if (const ParsedClass* impl = ctx.find_class(owner)) {
            bool has_init = false;
            for (const auto& m : impl->methods) {
                if (m.name == "<init>" && m.descriptor == desc && m.has_code) { has_init = true; break; }
            }
            if (has_init) {
                std::ostringstream call;
                call << aot_fn_name(owner, "<init>", desc) << "(__new_obj";
                for (const auto& a : arg_exprs) call << ", " << a;
                call << ")";
                out << "    " << call.str() << ";\n";
            }
        } else if (const auto* bm = ctx.find_builtin_method(owner, "<init>", desc, false, true)) {
            std::ostringstream call;
            call << bm->cpp_fn << "(__new_obj";
            for (const auto& a : arg_exprs) call << ", " << a;
            call << ")";
            out << "    " << call.str() << ";\n";
        }
        if (!res_var.empty() && res_desc != "V") {
            out << "    " << res_var << " = "
                << aot_emit_type_adapt(ctx, "__new_obj", "L" + owner + ";", res_desc) << ";\n";
        }
        return;
    }

    if (is_static) {
        if (const ParsedClass* impl = ctx.resolve_static_impl(owner, name, desc)) {
            out << "    " << aot_clinit_name(impl->name) << "();\n";
            std::ostringstream call;
            call << aot_fn_name(impl->name, name, desc) << "(";
            for (size_t i = 0; i < arg_exprs.size(); ++i) {
                if (i) call << ", ";
                call << arg_exprs[i];
            }
            call << ")";
            assign_ret(call.str());
            return;
        }
        if (const auto* bm = ctx.find_builtin_method(owner, name, desc, true, false)) {
            std::ostringstream call;
            call << bm->cpp_fn << "(";
            for (size_t i = 0; i < arg_exprs.size(); ++i) {
                if (i) call << ", ";
                call << arg_exprs[i];
            }
            call << ")";
            assign_ret(call.str());
            return;
        }
        out << "    mcj_throw_no_such_method(" << aot_octal_str_lit(owner + "." + name + desc) << ");\n";
        return;
    }

    // Instance method (REF_invokeVirtual=5, REF_invokeSpecial=7, REF_invokeInterface=9)
    if (arg_exprs.empty()) {
        out << "    mcj_throw_npe(\"Missing receiver in MethodHandle\");\n";
        return;
    }
    std::string recv = arg_exprs[0];
    if (ref_kind == 7 || ctx.find_private_method_owner(owner, name, desc)) {
        // Direct invokespecial or private method
        const ParsedClass* impl = ctx.find_private_method_owner(owner, name, desc);
        if (!impl && ctx.find_class(owner)) {
            impl = ctx.resolve_virtual_impl(owner, owner, name, desc);
        }
        if (impl) {
            out << "    mcj_check_null(" << recv << ");\n";
            std::ostringstream call;
            call << aot_fn_name(impl->name, name, desc) << "(" << recv;
            for (size_t i = 1; i < arg_exprs.size(); ++i) call << ", " << arg_exprs[i];
            call << ")";
            assign_ret(call.str());
            return;
        }
        if (const auto* bm = ctx.find_builtin_method(owner, name, desc, false, false)) {
            out << "    mcj_check_null(" << recv << ");\n";
            std::ostringstream call;
            call << bm->cpp_fn << "(" << recv;
            for (size_t i = 1; i < arg_exprs.size(); ++i) call << ", " << arg_exprs[i];
            call << ")";
            assign_ret(call.str());
            return;
        }
    }

    // Virtual / interface dispatch
    std::string scope_pkg;
    if (ctx.needs_vdisp(owner, name, desc, scope_pkg)) {
        std::ostringstream call;
        call << aot_vdisp_name(scope_pkg, name, desc) << "(" << recv;
        for (size_t i = 1; i < arg_exprs.size(); ++i) call << ", " << arg_exprs[i];
        call << ")";
        assign_ret(call.str());
        return;
    }
    if (const auto* bm = ctx.find_builtin_method(owner, name, desc, false, false)) {
        out << "    mcj_check_null(" << recv << ");\n";
        std::ostringstream call;
        call << bm->cpp_fn << "(" << recv;
        for (size_t i = 1; i < arg_exprs.size(); ++i) call << ", " << arg_exprs[i];
        call << ")";
        assign_ret(call.str());
        return;
    }
    out << "    mcj_throw_no_such_method(" << aot_octal_str_lit(owner + "." + name + desc) << ");\n";
}

} // namespace

std::string aot_emit_type_adapt(const AotContext& ctx,
                                const std::string& expr,
                                const std::string& from_desc,
                                const std::string& to_desc) {
    if (from_desc == to_desc || to_desc == "V") return expr;
    bool from_prim = is_primitive_desc(from_desc);
    bool to_prim = is_primitive_desc(to_desc);

    if (from_prim && !to_prim) {
        // Box primitive -> Object / boxed wrapper
        return box_expr(from_desc, expr);
    }
    if (!from_prim && to_prim) {
        // Unbox wrapper -> primitive
        return unbox_expr(to_desc, expr);
    }
    if (from_prim && to_prim) {
        // Primitive widening/narrowing
        if (to_desc == "J") return "static_cast<int64_t>(" + expr + ")";
        if (to_desc == "F") return "static_cast<float>(" + expr + ")";
        if (to_desc == "D") return "static_cast<double>(" + expr + ")";
        if (to_desc == "B") return "static_cast<int32_t>(static_cast<int8_t>(" + expr + "))";
        if (to_desc == "S") return "static_cast<int32_t>(static_cast<int16_t>(" + expr + "))";
        if (to_desc == "C") return "static_cast<int32_t>(static_cast<uint16_t>(" + expr + "))";
        if (to_desc == "Z") return "((" + expr + ") != 0 ? 1 : 0)";
        return "static_cast<int32_t>(" + expr + ")";
    }
    // Reference -> Reference
    if (to_desc == "Ljava/lang/Object;") return expr;
    std::string target = desc_to_internal_type(to_desc);
    return "mcj_checkcast(" + expr + ", " + ctx.class_info_expr(target) + ")";
}

// ============================================================================
// Pass 1: Discover all invokedynamic sites & synthesize IndyLambda classes
// ============================================================================

void aot_discover_indy_sites(AotContext& ctx) {
    for (const auto* c : ctx.topo_order()) {
        for (const auto& m : c->methods) {
            if (!ctx.is_method_compiled(*c, m)) continue;
            const auto& bc = m.code.bytecode;
            for (size_t pc = 0; pc < bc.size(); ) {
                size_t len = aot_jvm_insn_len(bc, pc);
                if (len == 0 || pc + len > bc.size()) break;
                if (bc[pc] == 0xBA && pc + 5 <= bc.size()) {
                    uint16_t cp_idx = rd_u2(bc, pc + 1);
                    uint16_t bsm_idx = 0;
                    std::string inv_name, inv_desc;
                    if (decode_indy_or_condy(*c, cp_idx, 18, bsm_idx, inv_name, inv_desc)) {
                        const auto& bm = c->bootstrap_methods[bsm_idx];
                        if (bm.owner == "java/lang/invoke/LambdaMetafactory" &&
                            (bm.name == "metafactory" || bm.name == "altMetafactory") &&
                            bm.args.size() >= 3) {
                            IndyLambdaClass lam;
                            lam.id = static_cast<int32_t>(ctx.indy_lambdas().size());
                            lam.cls_id = ctx.next_cid();
                            lam.owner_class = c->name;
                            lam.synthetic_name = c->name + "$$McjLambda$" + std::to_string(lam.id);
                            lam.cap_descs = parse_method_param_descs(inv_desc);
                            lam.iface_internal = desc_to_internal_type(parse_method_return_desc(inv_desc));
                            lam.sam_name = inv_name;
                            lam.sam_desc = decode_method_type(*c, bm.args[0]);
                            decode_method_handle(*c, bm.args[1], lam.impl_ref_kind,
                                                 lam.impl_owner, lam.impl_name, lam.impl_desc);
                            lam.instantiated_desc = decode_method_type(*c, bm.args[2]);
                            if (lam.instantiated_desc.empty()) lam.instantiated_desc = lam.sam_desc;

                            if (bm.name == "altMetafactory" && bm.args.size() >= 4) {
                                int32_t flags = (bm.args[3] < c->cp.size()) ? c->cp[bm.args[3]].int_val : 0;
                                size_t pos = 4;
                                if (flags & 1) { // FLAG_SERIALIZABLE
                                    lam.extra_ifaces.push_back("java/io/Serializable");
                                }
                                if ((flags & 2) && pos < bm.args.size()) { // FLAG_MARKERS
                                    int32_t nm = (bm.args[pos] < c->cp.size()) ? c->cp[bm.args[pos]].int_val : 0;
                                    ++pos;
                                    for (int32_t k = 0; k < nm && pos < bm.args.size(); ++k, ++pos) {
                                        std::string mi = c->cp_class(bm.args[pos]);
                                        if (!mi.empty()) lam.extra_ifaces.push_back(mi);
                                    }
                                }
                                if ((flags & 4) && pos < bm.args.size()) { // FLAG_BRIDGES
                                    int32_t nb = (bm.args[pos] < c->cp.size()) ? c->cp[bm.args[pos]].int_val : 0;
                                    ++pos;
                                    for (int32_t k = 0; k < nb && pos < bm.args.size(); ++k, ++pos) {
                                        std::string bd = decode_method_type(*c, bm.args[pos]);
                                        if (!bd.empty() && bd != lam.sam_desc) {
                                            lam.bridges.push_back({lam.sam_name, bd});
                                        }
                                    }
                                }
                            }

                            ctx.indy_site_map()[site_key(c->name, m.name, m.descriptor, pc)] = lam.id;
                            ctx.indy_lambdas().push_back(std::move(lam));
                        }
                    }
                }
                pc += len;
            }
        }
    }
}

// ============================================================================
// Emit Synthetic IndyLambda Struct Declarations & Implementations
// ============================================================================

void aot_emit_indy_lambda_decls(std::ostream& out, const AotContext& ctx) {
    if (ctx.indy_lambdas().empty()) return;
    for (const auto& lam : ctx.indy_lambdas()) {
        out << "extern McjClassInfo " << aot_lambda_ci_name(lam.id) << ";\n";
        out << "struct " << aot_lambda_struct_name(lam.id) << " : McjObj {\n";
        for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
            out << "    " << aot_cpp_type(lam.cap_descs[i]) << " cap_" << i << " = {};\n";
        }
        out << "    explicit " << aot_lambda_struct_name(lam.id)
            << "(const McjClassInfo* ci = &" << aot_lambda_ci_name(lam.id) << ") : McjObj(ci) {}\n";

        // Bridge standard McjObj virtual hooks so Thread / Collections / Function / Predicate / Consumer / Supplier work on lambdas!
        auto lam_matches_hook = [&](const char* hn, const char* hd, std::string* fn_out) -> bool {
            if (lam.sam_name == hn && lam.sam_desc == hd) {
                if (fn_out) *fn_out = aot_lambda_sam_fn_name(lam.id, SIZE_MAX);
                return true;
            }
            for (size_t bi = 0; bi < lam.bridges.size(); ++bi) {
                if (lam.bridges[bi].name == hn && lam.bridges[bi].desc == hd) {
                    if (fn_out) *fn_out = aot_lambda_sam_fn_name(lam.id, bi);
                    return true;
                }
            }
            return false;
        };
        // Virtual hook overrides (Object/Runnable/Comparator/Comparable/Closeable + boxed & primitive java.util.function.*)
        auto lam_has_any = [&](std::initializer_list<std::pair<const char*, const char*>> sigs) {
            for (auto [hn, hd] : sigs) {
                if (lam_matches_hook(hn, hd, nullptr)) return true;
            }
            return false;
        };
        if (lam_matches_hook("run", "()V", nullptr)) out << "    void j_run() override;\n";
        if (lam_matches_hook("compare", "(Ljava/lang/Object;Ljava/lang/Object;)I", nullptr)) out << "    int32_t j_compare(McjObj* a0, McjObj* a1) override;\n";
        if (lam_matches_hook("compareTo", "(Ljava/lang/Object;)I", nullptr)) out << "    int32_t j_compareTo(McjObj* a0) override;\n";
        if (lam_matches_hook("close", "()V", nullptr)) out << "    void j_close() override;\n";
        if (lam_has_any({
                {"apply", "(Ljava/lang/Object;)Ljava/lang/Object;"},
                {"applyAsInt", "(I)I"}, {"apply", "(I)Ljava/lang/Object;"}, {"applyAsInt", "(Ljava/lang/Object;)I"},
                {"applyAsLong", "(J)J"}, {"apply", "(J)Ljava/lang/Object;"}, {"applyAsLong", "(Ljava/lang/Object;)J"},
                {"applyAsDouble", "(D)D"}, {"apply", "(D)Ljava/lang/Object;"}, {"applyAsDouble", "(Ljava/lang/Object;)D"},
                {"applyAsLong", "(I)J"}, {"applyAsDouble", "(I)D"},
                {"applyAsInt", "(J)I"}, {"applyAsDouble", "(J)D"},
                {"applyAsInt", "(D)I"}, {"applyAsLong", "(D)J"},
            })) out << "    McjObj* j_apply(McjObj* a0) override;\n";
        if (lam_has_any({
                {"apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"},
                {"applyAsInt", "(II)I"}, {"applyAsLong", "(JJ)J"}, {"applyAsDouble", "(DD)D"},
            })) out << "    McjObj* j_biApply(McjObj* a0, McjObj* a1) override;\n";
        if (lam_has_any({
                {"test", "(Ljava/lang/Object;)Z"}, {"test", "(I)Z"}, {"test", "(J)Z"}, {"test", "(D)Z"},
            })) out << "    bool j_test(McjObj* a0) override;\n";
        if (lam_has_any({
                {"accept", "(Ljava/lang/Object;)V"}, {"accept", "(I)V"}, {"accept", "(J)V"}, {"accept", "(D)V"},
            })) out << "    void j_accept(McjObj* a0) override;\n";
        if (lam_has_any({
                {"accept", "(Ljava/lang/Object;Ljava/lang/Object;)V"},
                {"accept", "(Ljava/lang/Object;I)V"}, {"accept", "(Ljava/lang/Object;J)V"}, {"accept", "(Ljava/lang/Object;D)V"},
            })) out << "    void j_biAccept(McjObj* a0, McjObj* a1) override;\n";
        if (lam_has_any({
                {"get", "()Ljava/lang/Object;"}, {"getAsInt", "()I"}, {"getAsLong", "()J"},
                {"getAsDouble", "()D"}, {"getAsBoolean", "()Z"},
            })) out << "    McjObj* j_get() override;\n";

        bool has_ref_cap = false;
        for (const auto& d : lam.cap_descs) if (is_ref_desc(d)) { has_ref_cap = true; break; }
        if (has_ref_cap) {
            out << "    void mcj_trace(McjGcVisitor& v) override {\n";
            for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
                if (is_ref_desc(lam.cap_descs[i])) out << "        v.visit(cap_" << i << ");\n";
            }
            out << "    }\n";
        }
        out << "};\n";

        // Factory function prototype
        out << "McjObj* " << aot_lambda_factory_name(lam.id) << "(";
        for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
            if (i) out << ", ";
            out << aot_cpp_type(lam.cap_descs[i]) << " c" << i;
        }
        out << ");\n";

        // SAM method & bridge prototypes
        auto emit_sam_proto = [&](const std::string& fn, const std::string& desc) {
            auto ps = parse_method_param_descs(desc);
            std::string rt = parse_method_return_desc(desc);
            out << aot_cpp_type(rt) << " " << fn << "(McjObj* self";
            for (size_t i = 0; i < ps.size(); ++i) out << ", " << aot_cpp_type(ps[i]) << " a" << i;
            out << ");\n";
        };
        emit_sam_proto(aot_lambda_sam_fn_name(lam.id, SIZE_MAX), lam.sam_desc);
        for (size_t bi = 0; bi < lam.bridges.size(); ++bi) {
            emit_sam_proto(aot_lambda_sam_fn_name(lam.id, bi), lam.bridges[bi].desc);
        }
        out << "\n";
    }
}

void aot_emit_indy_lambda_defs(std::ostream& out, const AotContext& ctx) {
    for (const auto& lam : ctx.indy_lambdas()) {
        // Interfaces array
        std::vector<std::string> all_ifaces;
        if (!lam.iface_internal.empty()) all_ifaces.push_back(lam.iface_internal);
        for (const auto& ei : lam.extra_ifaces) all_ifaces.push_back(ei);

        std::string ifaces_sym = "nullptr";
        if (!all_ifaces.empty()) {
            ifaces_sym = "g_lam_ifaces_" + std::to_string(lam.id);
            out << "static const McjClassInfo* " << ifaces_sym << "[" << all_ifaces.size() << "] = {\n";
            for (const auto& inf : all_ifaces) {
                out << "    " << (ctx.has_direct_ci_symbol(inf) ? ctx.class_info_expr(inf) : "nullptr") << ",\n";
            }
            out << "};\n";
        }
        std::string dot = slash_to_dot(lam.synthetic_name);
        out << "McjClassInfo " << aot_lambda_ci_name(lam.id) << " = {\n"
            << "    " << aot_lambda_cid_name(lam.id) << ", "
            << aot_octal_str_lit(lam.synthetic_name) << ", "
            << aot_octal_str_lit(dot) << ", "
            << (ACC_PUBLIC | ACC_FINAL | ACC_SYNTHETIC) << "u,\n"
            << "    &g_rt_cls_Object, " << ifaces_sym << ", " << all_ifaces.size() << "u,\n"
            << "    nullptr, nullptr, 0, 0,\n"
            << "    sizeof(" << aot_lambda_struct_name(lam.id) << "), nullptr, nullptr,\n"
            << "    nullptr, 0u, nullptr, 0u, nullptr\n"
            << "};\n";

        // Factory function (caches stateless lambdas, initializes dynamic interface pointers on first call)
        out << "McjObj* " << aot_lambda_factory_name(lam.id) << "(";
        for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
            if (i) out << ", ";
            out << aot_cpp_type(lam.cap_descs[i]) << " c" << i;
        }
        out << ") {\n";
        for (size_t i = 0; i < all_ifaces.size(); ++i) {
            if (!ctx.has_direct_ci_symbol(all_ifaces[i])) {
                out << "    if (!" << ifaces_sym << "[" << i << "]) " << ifaces_sym << "[" << i << "] = "
                    << ctx.class_info_expr(all_ifaces[i]) << ";\n";
            }
        }
        if (lam.cap_descs.empty()) {
            out << "    static McjObj* __singleton = nullptr;\n"
                << "    if (!__singleton) { __singleton = mcj_alloc<" << aot_lambda_struct_name(lam.id)
                << ">(); mcj_register_static_root(&__singleton); }\n"
                << "    return __singleton;\n";
        } else {
            out << "    auto* __o = mcj_alloc<" << aot_lambda_struct_name(lam.id) << ">();\n";
            for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
                out << "    __o->cap_" << i << " = c" << i << ";\n";
            }
            out << "    return __o;\n";
        }
        out << "}\n";

        // Emit SAM body (and any bridges)
        auto emit_method_impl = [&](const std::string& fn, const std::string& call_desc) {
            auto call_params = parse_method_param_descs(call_desc);
            std::string call_ret = parse_method_return_desc(call_desc);
            auto inst_params = parse_method_param_descs(lam.instantiated_desc);
            std::string inst_ret = parse_method_return_desc(lam.instantiated_desc);
            auto impl_params = parse_method_param_descs(lam.impl_desc);
            bool impl_has_recv = (lam.impl_ref_kind == 5 || lam.impl_ref_kind == 7 || lam.impl_ref_kind == 9);

            out << aot_cpp_type(call_ret) << " " << fn << "(McjObj* self";
            for (size_t i = 0; i < call_params.size(); ++i) {
                out << ", " << aot_cpp_type(call_params[i]) << " a" << i;
            }
            out << ") {\n";
            if (!lam.cap_descs.empty()) {
                out << "    auto* __self = static_cast<" << aot_lambda_struct_name(lam.id) << "*>(self);\n";
            }

            // Build combined incoming args: [cap_0.., a0..] with their source descriptors
            std::vector<std::string> raw_exprs;
            std::vector<std::string> raw_descs;
            for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
                raw_exprs.push_back("__self->cap_" + std::to_string(i));
                raw_descs.push_back(lam.cap_descs[i]);
            }
            for (size_t i = 0; i < call_params.size(); ++i) {
                std::string expr = "a" + std::to_string(i);
                std::string cur_desc = call_params[i];
                if (i < inst_params.size() && inst_params[i] != cur_desc) {
                    expr = aot_emit_type_adapt(ctx, expr, cur_desc, inst_params[i]);
                    cur_desc = inst_params[i];
                }
                raw_exprs.push_back(expr);
                raw_descs.push_back(cur_desc);
            }

            // Adapt combined args to impl target parameter descriptors
            std::vector<std::string> target_descs;
            if (impl_has_recv) target_descs.push_back("L" + lam.impl_owner + ";");
            for (const auto& pd : impl_params) target_descs.push_back(pd);

            std::vector<std::string> adapted;
            for (size_t i = 0; i < target_descs.size() && i < raw_exprs.size(); ++i) {
                std::string vname = "__arg_" + std::to_string(i);
                out << "    " << aot_cpp_type(target_descs[i]) << " " << vname << " = "
                    << aot_emit_type_adapt(ctx, raw_exprs[i], raw_descs[i], target_descs[i]) << ";\n";
                adapted.push_back(vname);
            }

            if (call_ret != "V") {
                out << "    " << aot_cpp_type(call_ret) << " __final_ret = {};\n";
                emit_direct_mh_call(out, ctx, lam.impl_ref_kind, lam.impl_owner, lam.impl_name, lam.impl_desc,
                                    adapted, "__final_ret", call_ret);
                out << "    return __final_ret;\n";
            } else {
                emit_direct_mh_call(out, ctx, lam.impl_ref_kind, lam.impl_owner, lam.impl_name, lam.impl_desc,
                                    adapted, "", "V");
            }
            out << "}\n";
        };

        emit_method_impl(aot_lambda_sam_fn_name(lam.id, SIZE_MAX), lam.sam_desc);
        for (size_t bi = 0; bi < lam.bridges.size(); ++bi) {
            emit_method_impl(aot_lambda_sam_fn_name(lam.id, bi), lam.bridges[bi].desc);
        }

        // Virtual hook overrides
        auto lam_hook_fn = [&](const char* hn, const char* hd) -> std::string {
            if (lam.sam_name == hn && lam.sam_desc == hd) return aot_lambda_sam_fn_name(lam.id, SIZE_MAX);
            for (size_t bi = 0; bi < lam.bridges.size(); ++bi) {
                if (lam.bridges[bi].name == hn && lam.bridges[bi].desc == hd) return aot_lambda_sam_fn_name(lam.id, bi);
            }
            return "";
        };
        std::string ls = aot_lambda_struct_name(lam.id);
        if (auto f = lam_hook_fn("run", "()V"); !f.empty()) out << "void " << ls << "::j_run() { " << f << "(this); }\n";
        if (auto f = lam_hook_fn("compare", "(Ljava/lang/Object;Ljava/lang/Object;)I"); !f.empty()) out << "int32_t " << ls << "::j_compare(McjObj* a0, McjObj* a1) { return " << f << "(this, a0, a1); }\n";
        if (auto f = lam_hook_fn("compareTo", "(Ljava/lang/Object;)I"); !f.empty()) out << "int32_t " << ls << "::j_compareTo(McjObj* a0) { return " << f << "(this, a0); }\n";
        if (auto f = lam_hook_fn("close", "()V"); !f.empty()) out << "void " << ls << "::j_close() { " << f << "(this); }\n";
        if (auto f = lam_hook_fn("apply", "(Ljava/lang/Object;)Ljava/lang/Object;"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return " << f << "(this, a0); }\n";
        else if (auto f = lam_hook_fn("applyAsInt", "(I)I"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_int(" << f << "(this, mcj_unbox_int(a0))); }\n";
        else if (auto f = lam_hook_fn("apply", "(I)Ljava/lang/Object;"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return " << f << "(this, mcj_unbox_int(a0)); }\n";
        else if (auto f = lam_hook_fn("applyAsInt", "(Ljava/lang/Object;)I"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_int(" << f << "(this, a0)); }\n";
        else if (auto f = lam_hook_fn("applyAsLong", "(J)J"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_long(" << f << "(this, mcj_unbox_long(a0))); }\n";
        else if (auto f = lam_hook_fn("apply", "(J)Ljava/lang/Object;"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return " << f << "(this, mcj_unbox_long(a0)); }\n";
        else if (auto f = lam_hook_fn("applyAsLong", "(Ljava/lang/Object;)J"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_long(" << f << "(this, a0)); }\n";
        else if (auto f = lam_hook_fn("applyAsDouble", "(D)D"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_double(" << f << "(this, mcj_unbox_double(a0))); }\n";
        else if (auto f = lam_hook_fn("apply", "(D)Ljava/lang/Object;"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return " << f << "(this, mcj_unbox_double(a0)); }\n";
        else if (auto f = lam_hook_fn("applyAsDouble", "(Ljava/lang/Object;)D"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_double(" << f << "(this, a0)); }\n";
        else if (auto f = lam_hook_fn("applyAsLong", "(I)J"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_long(" << f << "(this, mcj_unbox_int(a0))); }\n";
        else if (auto f = lam_hook_fn("applyAsDouble", "(I)D"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_double(" << f << "(this, mcj_unbox_int(a0))); }\n";
        else if (auto f = lam_hook_fn("applyAsInt", "(J)I"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_int(" << f << "(this, mcj_unbox_long(a0))); }\n";
        else if (auto f = lam_hook_fn("applyAsDouble", "(J)D"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_double(" << f << "(this, mcj_unbox_long(a0))); }\n";
        else if (auto f = lam_hook_fn("applyAsInt", "(D)I"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_int(" << f << "(this, mcj_unbox_double(a0))); }\n";
        else if (auto f = lam_hook_fn("applyAsLong", "(D)J"); !f.empty()) out << "McjObj* " << ls << "::j_apply(McjObj* a0) { return mcj_box_long(" << f << "(this, mcj_unbox_double(a0))); }\n";

        if (auto f = lam_hook_fn("apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"); !f.empty()) out << "McjObj* " << ls << "::j_biApply(McjObj* a0, McjObj* a1) { return " << f << "(this, a0, a1); }\n";
        else if (auto f = lam_hook_fn("applyAsInt", "(II)I"); !f.empty()) out << "McjObj* " << ls << "::j_biApply(McjObj* a0, McjObj* a1) { return mcj_box_int(" << f << "(this, mcj_unbox_int(a0), mcj_unbox_int(a1))); }\n";
        else if (auto f = lam_hook_fn("applyAsLong", "(JJ)J"); !f.empty()) out << "McjObj* " << ls << "::j_biApply(McjObj* a0, McjObj* a1) { return mcj_box_long(" << f << "(this, mcj_unbox_long(a0), mcj_unbox_long(a1))); }\n";
        else if (auto f = lam_hook_fn("applyAsDouble", "(DD)D"); !f.empty()) out << "McjObj* " << ls << "::j_biApply(McjObj* a0, McjObj* a1) { return mcj_box_double(" << f << "(this, mcj_unbox_double(a0), mcj_unbox_double(a1))); }\n";

        if (auto f = lam_hook_fn("test", "(Ljava/lang/Object;)Z"); !f.empty()) out << "bool " << ls << "::j_test(McjObj* a0) { return " << f << "(this, a0) != 0; }\n";
        else if (auto f = lam_hook_fn("test", "(I)Z"); !f.empty()) out << "bool " << ls << "::j_test(McjObj* a0) { return " << f << "(this, mcj_unbox_int(a0)) != 0; }\n";
        else if (auto f = lam_hook_fn("test", "(J)Z"); !f.empty()) out << "bool " << ls << "::j_test(McjObj* a0) { return " << f << "(this, mcj_unbox_long(a0)) != 0; }\n";
        else if (auto f = lam_hook_fn("test", "(D)Z"); !f.empty()) out << "bool " << ls << "::j_test(McjObj* a0) { return " << f << "(this, mcj_unbox_double(a0)) != 0; }\n";

        if (auto f = lam_hook_fn("accept", "(Ljava/lang/Object;)V"); !f.empty()) out << "void " << ls << "::j_accept(McjObj* a0) { " << f << "(this, a0); }\n";
        else if (auto f = lam_hook_fn("accept", "(I)V"); !f.empty()) out << "void " << ls << "::j_accept(McjObj* a0) { " << f << "(this, mcj_unbox_int(a0)); }\n";
        else if (auto f = lam_hook_fn("accept", "(J)V"); !f.empty()) out << "void " << ls << "::j_accept(McjObj* a0) { " << f << "(this, mcj_unbox_long(a0)); }\n";
        else if (auto f = lam_hook_fn("accept", "(D)V"); !f.empty()) out << "void " << ls << "::j_accept(McjObj* a0) { " << f << "(this, mcj_unbox_double(a0)); }\n";

        if (auto f = lam_hook_fn("accept", "(Ljava/lang/Object;Ljava/lang/Object;)V"); !f.empty()) out << "void " << ls << "::j_biAccept(McjObj* a0, McjObj* a1) { " << f << "(this, a0, a1); }\n";
        else if (auto f = lam_hook_fn("accept", "(Ljava/lang/Object;I)V"); !f.empty()) out << "void " << ls << "::j_biAccept(McjObj* a0, McjObj* a1) { " << f << "(this, a0, mcj_unbox_int(a1)); }\n";
        else if (auto f = lam_hook_fn("accept", "(Ljava/lang/Object;J)V"); !f.empty()) out << "void " << ls << "::j_biAccept(McjObj* a0, McjObj* a1) { " << f << "(this, a0, mcj_unbox_long(a1)); }\n";
        else if (auto f = lam_hook_fn("accept", "(Ljava/lang/Object;D)V"); !f.empty()) out << "void " << ls << "::j_biAccept(McjObj* a0, McjObj* a1) { " << f << "(this, a0, mcj_unbox_double(a1)); }\n";

        if (auto f = lam_hook_fn("get", "()Ljava/lang/Object;"); !f.empty()) out << "McjObj* " << ls << "::j_get() { return " << f << "(this); }\n";
        else if (auto f = lam_hook_fn("getAsInt", "()I"); !f.empty()) out << "McjObj* " << ls << "::j_get() { return mcj_box_int(" << f << "(this)); }\n";
        else if (auto f = lam_hook_fn("getAsLong", "()J"); !f.empty()) out << "McjObj* " << ls << "::j_get() { return mcj_box_long(" << f << "(this)); }\n";
        else if (auto f = lam_hook_fn("getAsDouble", "()D"); !f.empty()) out << "McjObj* " << ls << "::j_get() { return mcj_box_double(" << f << "(this)); }\n";
        else if (auto f = lam_hook_fn("getAsBoolean", "()Z"); !f.empty()) out << "McjObj* " << ls << "::j_get() { return mcj_box_bool(" << f << "(this)); }\n";
        out << "\n";
    }
}

// ============================================================================
// Emit inline C++ for invokedynamic (0xBA)
// ============================================================================

void aot_emit_invokedynamic(std::ostream& out,
                            const AotContext& ctx,
                            const ParsedClass& cls,
                            const ParsedMethod& method,
                            size_t pc,
                            uint16_t cp_idx,
                            int sp) {
    uint16_t bsm_idx = 0;
    std::string inv_name, inv_desc;
    if (!decode_indy_or_condy(cls, cp_idx, 18, bsm_idx, inv_name, inv_desc)) {
        out << "    mcj_throw_icce(\"Invalid invokedynamic constant pool entry\");\n";
        return;
    }

    auto mp = parse_method_param_descs(inv_desc);
    std::string ret = parse_method_return_desc(inv_desc);
    int total_slots = 0;
    for (const auto& pd : mp) total_slots += is_wide_desc(pd) ? 2 : 1;
    int base = sp - total_slots;
    std::vector<int> arg_slots;
    int cur = base;
    for (const auto& pd : mp) {
        arg_slots.push_back(cur);
        cur += is_wide_desc(pd) ? 2 : 1;
    }

    const auto& bm = cls.bootstrap_methods[bsm_idx];

    // 1. java/lang/invoke/StringConcatFactory
    if (bm.owner == "java/lang/invoke/StringConcatFactory") {
        std::vector<std::string> parts;
        if (bm.name == "makeConcatWithConstants" && !bm.args.empty()) {
            uint16_t rec_idx = bm.args[0];
            std::string recipe;
            if (rec_idx < cls.cp.size()) {
                if (cls.cp[rec_idx].tag == 8) recipe = cls.cp_utf8(cls.cp[rec_idx].idx1);
                else if (cls.cp[rec_idx].tag == 1) recipe = cls.cp_utf8(rec_idx);
            }
            size_t dyn_i = 0;
            size_t const_i = 1;
            std::string lit_buf;
            auto flush_lit = [&]() {
                if (!lit_buf.empty()) {
                    parts.push_back("mcj_str_literal(" + aot_octal_str_lit(lit_buf) + ", " +
                                    std::to_string(lit_buf.size()) + ")");
                    lit_buf.clear();
                }
            };
            for (size_t i = 0; i < recipe.size(); ++i) {
                unsigned char ch = static_cast<unsigned char>(recipe[i]);
                if (ch == 0x01) {
                    flush_lit();
                    if (dyn_i < mp.size()) {
                        std::string se = "S[" + std::to_string(arg_slots[dyn_i]) + "]." + aot_slot_field(mp[dyn_i]);
                        parts.push_back(val_to_str_expr(mp[dyn_i], se));
                        ++dyn_i;
                    }
                } else if (ch == 0x02) {
                    flush_lit();
                    if (const_i < bm.args.size()) {
                        uint16_t ci = bm.args[const_i++];
                        if (ci < cls.cp.size()) {
                            const auto& ce = cls.cp[ci];
                            if (ce.tag == 8) {
                                std::string s = cls.cp_utf8(ce.idx1);
                                parts.push_back("mcj_str_literal(" + aot_octal_str_lit(s) + ", " + std::to_string(s.size()) + ")");
                            } else if (ce.tag == 3) {
                                parts.push_back("mcj_val_str_i(" + aot_int_lit(ce.int_val) + ")");
                            } else if (ce.tag == 5) {
                                parts.push_back("mcj_val_str_j(" + aot_long_lit(ce.long_val) + ")");
                            } else if (ce.tag == 4) {
                                parts.push_back("mcj_val_str_f(" + aot_float_bits_expr(ce.float_val) + ")");
                            } else if (ce.tag == 6) {
                                parts.push_back("mcj_val_str_d(" + aot_double_bits_expr(ce.double_val) + ")");
                            } else if (ce.tag == 7) {
                                std::string cn = cls.cp_utf8(ce.idx1);
                                parts.push_back("mcj_val_str_r(mcj_get_class_obj(" + ctx.class_info_expr(cn) + "))");
                            }
                        }
                    }
                } else {
                    lit_buf.push_back(static_cast<char>(ch));
                }
            }
            flush_lit();
        } else {
            // makeConcat: concatenate all dynamic args in order
            for (size_t i = 0; i < mp.size(); ++i) {
                std::string se = "S[" + std::to_string(arg_slots[i]) + "]." + aot_slot_field(mp[i]);
                parts.push_back(val_to_str_expr(mp[i], se));
            }
        }
        if (parts.empty()) {
            out << "    S[" << base << "].r = mcj_str_literal(\"\", 0);\n";
        } else {
            out << "    { McjString* __parts[" << parts.size() << "] = {\n";
            for (size_t i = 0; i < parts.size(); ++i) {
                out << "        " << parts[i] << (i + 1 < parts.size() ? "," : "") << "\n";
            }
            out << "    }; S[" << base << "].r = mcj_str_concat(__parts, " << parts.size() << "); }\n";
        }
        return;
    }

    // 2. java/lang/invoke/LambdaMetafactory
    if (bm.owner == "java/lang/invoke/LambdaMetafactory") {
        auto it = ctx.indy_site_map().find(site_key(cls.name, method.name, method.descriptor, pc));
        if (it != ctx.indy_site_map().end()) {
            int32_t lid = it->second;
            out << "    S[" << base << "].r = " << aot_lambda_factory_name(lid) << "(";
            for (size_t i = 0; i < mp.size(); ++i) {
                if (i) out << ", ";
                out << "S[" << arg_slots[i] << "]." << aot_slot_field(mp[i]);
            }
            out << ");\n";
            return;
        }
    }

    // 3. java/lang/runtime/ObjectMethods.bootstrap (Java 16+ record toString / hashCode / equals)
    if (bm.owner == "java/lang/runtime/ObjectMethods" && bm.name == "bootstrap" && bm.args.size() >= 2) {
        std::string rec_cls = cls.cp_class(bm.args[0]);
        std::string field_names_str;
        if (bm.args[1] < cls.cp.size() && cls.cp[bm.args[1]].tag == 8) {
            field_names_str = cls.cp_utf8(cls.cp[bm.args[1]].idx1);
        }
        std::vector<std::string> comp_names;
        if (!field_names_str.empty()) comp_names = split_string(field_names_str, ';');

        struct RecComp { std::string name, owner, field_name, desc; };
        std::vector<RecComp> comps;
        for (size_t i = 2; i < bm.args.size(); ++i) {
            uint8_t rk = 0;
            std::string fo, fn, fd;
            if (decode_method_handle(cls, bm.args[i], rk, fo, fn, fd)) {
                std::string resolved_o = fo;
                ctx.resolve_field(fo, fn, fd, false, resolved_o);
                std::string cname = (i - 2 < comp_names.size()) ? comp_names[i - 2] : fn;
                comps.push_back({cname, resolved_o, fn, fd});
            }
        }

        if (inv_name == "toString") {
            std::string simple = rec_cls;
            auto sl = simple.rfind('/');
            if (sl != std::string::npos) simple = simple.substr(sl + 1);
            auto dl = simple.rfind('$');
            if (dl != std::string::npos) simple = simple.substr(dl + 1);
            out << "    {\n"
                << "        auto* __rc = static_cast<" << aot_struct_name(rec_cls) << "*>(mcj_check_null(S[" << arg_slots[0] << "].r));\n";
            std::vector<std::string> parts;
            std::string prefix = simple + "[";
            parts.push_back("mcj_str_literal(" + aot_octal_str_lit(prefix) + ", " + std::to_string(prefix.size()) + ")");
            for (size_t i = 0; i < comps.size(); ++i) {
                std::string label = (i > 0 ? ", " : "") + comps[i].name + "=";
                parts.push_back("mcj_str_literal(" + aot_octal_str_lit(label) + ", " + std::to_string(label.size()) + ")");
                std::string fexpr = "__rc->" + aot_field_name(comps[i].owner, comps[i].field_name, comps[i].desc);
                parts.push_back(val_to_str_expr(comps[i].desc, fexpr));
            }
            parts.push_back("mcj_str_literal(\"]\", 1)");
            out << "        McjString* __parts[" << parts.size() << "] = {\n";
            for (size_t i = 0; i < parts.size(); ++i) {
                out << "            " << parts[i] << (i + 1 < parts.size() ? "," : "") << "\n";
            }
            out << "        };\n"
                << "        S[" << base << "].r = mcj_str_concat(__parts, " << parts.size() << ");\n"
                << "    }\n";
            return;
        }
        if (inv_name == "hashCode") {
            out << "    {\n"
                << "        auto* __rc = static_cast<" << aot_struct_name(rec_cls) << "*>(mcj_check_null(S[" << arg_slots[0] << "].r));\n"
                << "        uint32_t __h = 0;\n";
            for (const auto& cp : comps) {
                std::string fexpr = "__rc->" + aot_field_name(cp.owner, cp.field_name, cp.desc);
                std::string ch;
                if (cp.desc == "Z") ch = "(" + fexpr + " ? 1231u : 1237u)";
                else if (cp.desc == "J") ch = "static_cast<uint32_t>(static_cast<uint64_t>(" + fexpr + ") ^ (static_cast<uint64_t>(" + fexpr + ") >> 32))";
                else if (cp.desc == "F") ch = "static_cast<uint32_t>(mcj_Float_floatToIntBits(" + fexpr + "))";
                else if (cp.desc == "D") ch = "([](int64_t b){ return static_cast<uint32_t>(static_cast<uint64_t>(b) ^ (static_cast<uint64_t>(b) >> 32)); }(mcj_Double_doubleToLongBits(" + fexpr + ")))";
                else if (is_ref_desc(cp.desc)) ch = "static_cast<uint32_t>(" + fexpr + " ? " + fexpr + "->j_hashCode() : 0)";
                else ch = "static_cast<uint32_t>(" + fexpr + ")";
                out << "        __h = __h * 31u + " << ch << ";\n";
            }
            out << "        S[" << base << "].i = static_cast<int32_t>(__h);\n"
                << "    }\n";
            return;
        }
        if (inv_name == "equals" && arg_slots.size() >= 2) {
            out << "    {\n"
                << "        McjObj* __o1 = mcj_check_null(S[" << arg_slots[0] << "].r);\n"
                << "        McjObj* __o2 = S[" << arg_slots[1] << "].r;\n"
                << "        int32_t __eq = 0;\n"
                << "        if (__o2 != nullptr && __o1->klass == __o2->klass) {\n"
                << "            auto* __a = static_cast<" << aot_struct_name(rec_cls) << "*>(__o1);\n"
                << "            auto* __b = static_cast<" << aot_struct_name(rec_cls) << "*>(__o2);\n"
                << "            __eq = 1;\n";
            for (const auto& cp : comps) {
                std::string fa = "__a->" + aot_field_name(cp.owner, cp.field_name, cp.desc);
                std::string fb = "__b->" + aot_field_name(cp.owner, cp.field_name, cp.desc);
                if (cp.desc == "F") {
                    out << "            if (mcj_Float_compare(" << fa << ", " << fb << ") != 0) __eq = 0;\n";
                } else if (cp.desc == "D") {
                    out << "            if (mcj_Double_compare(" << fa << ", " << fb << ") != 0) __eq = 0;\n";
                } else if (is_ref_desc(cp.desc)) {
                    out << "            if (!mcj_Objects_equals(" << fa << ", " << fb << ")) __eq = 0;\n";
                } else {
                    out << "            if (" << fa << " != " << fb << ") __eq = 0;\n";
                }
            }
            out << "        }\n"
                << "        S[" << base << "].i = __eq;\n"
                << "    }\n";
            return;
        }
    }

    // 4. java/lang/runtime/SwitchBootstraps (Java 21+ typeSwitch / enumSwitch)
    if (bm.owner == "java/lang/runtime/SwitchBootstraps" && arg_slots.size() >= 2) {
        // Helper to decode ConstantDynamic ClassDesc.of / ClassDesc.ofDescriptor / Enum$EnumDesc.of
        auto resolve_class_desc = [&](uint16_t idx) -> std::string {
            uint16_t cd_bsm = 0;
            std::string cd_name, cd_desc;
            if (!decode_indy_or_condy(cls, idx, 17, cd_bsm, cd_name, cd_desc)) return "";
            const auto& cbm = cls.bootstrap_methods[cd_bsm];
            if (cbm.owner == "java/lang/invoke/ConstantBootstraps" && cbm.name == "invoke" && cbm.args.size() >= 2) {
                uint8_t rk = 0;
                std::string mo, mn, md;
                if (decode_method_handle(cls, cbm.args[0], rk, mo, mn, md) && mo == "java/lang/constant/ClassDesc") {
                    if (mn == "of" && cbm.args.size() == 2 && cbm.args[1] < cls.cp.size() && cls.cp[cbm.args[1]].tag == 8) {
                        return dot_to_slash(cls.cp_utf8(cls.cp[cbm.args[1]].idx1));
                    }
                    if (mn == "of" && cbm.args.size() == 3 &&
                        cbm.args[1] < cls.cp.size() && cls.cp[cbm.args[1]].tag == 8 &&
                        cbm.args[2] < cls.cp.size() && cls.cp[cbm.args[2]].tag == 8) {
                        std::string pkg = dot_to_slash(cls.cp_utf8(cls.cp[cbm.args[1]].idx1));
                        std::string nm = cls.cp_utf8(cls.cp[cbm.args[2]].idx1);
                        return pkg.empty() ? nm : (pkg + "/" + nm);
                    }
                    if (mn == "ofDescriptor" && cbm.args.size() == 2 && cbm.args[1] < cls.cp.size() && cls.cp[cbm.args[1]].tag == 8) {
                        return desc_to_internal_type(cls.cp_utf8(cls.cp[cbm.args[1]].idx1));
                    }
                }
            }
            return "";
        };

        out << "    {\n"
            << "        McjObj* __tgt = S[" << arg_slots[0] << "].r;\n"
            << "        int32_t __idx = S[" << arg_slots[1] << "].i;\n"
            << "        int32_t __res = " << bm.args.size() << ";\n"
            << "        if (__tgt == nullptr) {\n"
            << "            __res = -1;\n"
            << "        } else {\n";
        for (size_t i = 0; i < bm.args.size(); ++i) {
            uint16_t li = bm.args[i];
            if (li >= cls.cp.size()) continue;
            const auto& le = cls.cp[li];
            out << "            if (__res == " << bm.args.size() << " && __idx <= " << i << ") {\n";
            if (le.tag == 7) { // Class label
                std::string cn = cls.cp_utf8(le.idx1);
                out << "                if (mcj_instanceof(__tgt, " << ctx.class_info_expr(cn) << ")) __res = " << i << ";\n";
            } else if (le.tag == 8) { // String or Enum constant name
                std::string sv = cls.cp_utf8(le.idx1);
                if (bm.name == "enumSwitch") {
                    out << "                if (mcj_String_equals(mcj_Enum_name(__tgt), mcj_str_literal("
                        << aot_octal_str_lit(sv) << ", " << sv.size() << "))) __res = " << i << ";\n";
                } else {
                    out << "                if (__tgt->j_equals(mcj_str_literal("
                        << aot_octal_str_lit(sv) << ", " << sv.size() << "))) __res = " << i << ";\n";
                }
            } else if (le.tag == 3) { // Integer label (matches Integer, Byte, Short, Character per JLS!)
                std::string lit = aot_int_lit(le.int_val);
                out << "                if ((mcj_instanceof(__tgt, &g_rt_cls_Integer) && mcj_unbox_int(__tgt) == " << lit << ") ||\n"
                    << "                    (mcj_instanceof(__tgt, &g_rt_cls_Byte) && mcj_unbox_byte(__tgt) == " << lit << ") ||\n"
                    << "                    (mcj_instanceof(__tgt, &g_rt_cls_Short) && mcj_unbox_short(__tgt) == " << lit << ") ||\n"
                    << "                    (mcj_instanceof(__tgt, &g_rt_cls_Character) && mcj_unbox_char(__tgt) == " << lit << ")) __res = " << i << ";\n";
            } else if (le.tag == 17) { // ConstantDynamic (e.g. Enum$EnumDesc.of(ClassDesc, name)!)
                uint16_t e_bsm = 0;
                std::string e_name, e_desc;
                if (decode_indy_or_condy(cls, li, 17, e_bsm, e_name, e_desc)) {
                    const auto& ebm = cls.bootstrap_methods[e_bsm];
                    if (ebm.owner == "java/lang/invoke/ConstantBootstraps" && ebm.name == "invoke" && ebm.args.size() >= 3) {
                        uint8_t rk = 0;
                        std::string mo, mn, md;
                        if (decode_method_handle(cls, ebm.args[0], rk, mo, mn, md) &&
                            mo == "java/lang/Enum$EnumDesc" && mn == "of") {
                            std::string enum_cls = resolve_class_desc(ebm.args[1]);
                            std::string enum_const;
                            if (ebm.args[2] < cls.cp.size() && cls.cp[ebm.args[2]].tag == 8) {
                                enum_const = cls.cp_utf8(cls.cp[ebm.args[2]].idx1);
                            }
                            if (!enum_cls.empty() && !enum_const.empty()) {
                                out << "                if (mcj_instanceof(__tgt, " << ctx.class_info_expr(enum_cls)
                                    << ") && mcj_String_equals(mcj_Enum_name(__tgt), mcj_str_literal("
                                    << aot_octal_str_lit(enum_const) << ", " << enum_const.size()
                                    << "))) __res = " << i << ";\n";
                            }
                        }
                    }
                }
            }
            out << "            }\n";
        }
        out << "        }\n"
            << "        S[" << base << "].i = __res;\n"
            << "    }\n";
        return;
    }

    // Unsupported custom bootstrap method: fail loudly at runtime instead of silent corruption!
    out << "    mcj_throw_icce("
        << aot_octal_str_lit("Unsupported invokedynamic bootstrap: " + bm.owner + "." + bm.name) << ");\n";
}

// ============================================================================
// Emit inline C++ for ConstantDynamic (CP tag 17 in ldc/ldc_w/ldc2_w)
// ============================================================================

void aot_emit_condy_ldc(std::ostream& out,
                        const AotContext& ctx,
                        const ParsedClass& cls,
                        size_t pc,
                        uint16_t cp_idx,
                        int sp) {
    uint16_t bsm_idx = 0;
    std::string name, desc;
    if (!decode_indy_or_condy(cls, cp_idx, 17, bsm_idx, name, desc)) {
        out << "    mcj_throw_icce(\"Invalid ConstantDynamic entry\");\n";
        return;
    }
    const auto& bm = cls.bootstrap_methods[bsm_idx];
    if (bm.owner == "java/lang/invoke/ConstantBootstraps") {
        if (bm.name == "nullConstant") {
            out << "    S[" << sp << "].r = nullptr;\n";
            return;
        }
        if (bm.name == "primitiveClass" && !name.empty()) {
            out << "    S[" << sp << "].r = mcj_get_class_obj(" << ctx.class_info_expr(name) << ");\n";
            return;
        }
        if ((bm.name == "enumConstant" || bm.name == "getStaticFinal") && !desc.empty()) {
            std::string target_cls;
            if (bm.name == "getStaticFinal" && !bm.args.empty()) {
                target_cls = cls.cp_class(bm.args[0]);
            } else {
                target_cls = desc_to_internal_type(desc);
            }
            std::string fo;
            if (ctx.resolve_field(target_cls, name, desc, true, fo)) {
                out << "    " << aot_clinit_name(fo) << "(); S[" << sp << "]." << aot_slot_field(desc)
                    << " = " << aot_sfield_name(fo, name, desc) << ";\n";
                return;
            }
            if (const auto* bsf = ctx.find_builtin_sfield(target_cls, name, desc)) {
                out << "    S[" << sp << "]." << aot_slot_field(desc) << " = " << bsf->cpp_expr << ";\n";
                return;
            }
        }
    }
    out << "    mcj_throw_icce("
        << aot_octal_str_lit("Unsupported ConstantDynamic bootstrap: " + bm.owner + "." + bm.name) << ");\n";
}

} // namespace mcj
