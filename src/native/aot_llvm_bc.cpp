#include "native/aot_llvm.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <queue>
#include <set>

namespace mcj {

namespace {

inline uint16_t rd_u2(const std::vector<uint8_t>& bc, size_t pc) {
    if (pc + 2 > bc.size()) return 0;
    return (uint16_t(bc[pc]) << 8) | bc[pc + 1];
}
inline int16_t rd_i2(const std::vector<uint8_t>& bc, size_t pc) {
    return static_cast<int16_t>(rd_u2(bc, pc));
}
inline int32_t rd_i4(const std::vector<uint8_t>& bc, size_t pc) {
    if (pc + 4 > bc.size()) return 0;
    return (int32_t(bc[pc]) << 24) | (int32_t(bc[pc + 1]) << 16) |
           (int32_t(bc[pc + 2]) << 8) | int32_t(bc[pc + 3]);
}

inline uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + (a - 1)) & ~(a - 1);
}

inline uint32_t field_size_for_desc(std::string_view desc) {
    if (desc == "J" || desc == "D") return 8;
    if (!desc.empty() && (desc[0] == 'L' || desc[0] == '[')) return 8;
    return 4;
}

std::string field_layout_key(const std::string& owner, const std::string& name, const std::string& desc) {
    return owner + "#" + name + "#" + desc;
}

void emit_clinit_if_needed(LlvmTuEmitter& em, const AotContext& ctx,
                           const std::string& cls_name, const std::string& unwind_lpad) {
    if (ctx.clinit_is_noop(cls_name)) return;
    std::string cln = aot_clinit_name(cls_name);
    em.decl_fn(cln, "void", "");
    if (!em.lazy_meta_sym().empty() && ctx.find_class(cls_name) != nullptr) {
        // Keep McjStackFrame push/pop on the cold initialization slow path.
        std::string st = aot_clinit_state_name(cls_name);
        em.decl_global(st, "%McjClinitState");
        std::string gid = std::to_string(em.next_tu_id());
        std::string v = em.next_reg(), done = em.next_reg();
        std::string bb_slow = "cl_s_" + gid, bb_done = "cl_d_" + gid;
        em.body() << "  " << v << " = load atomic i32, ptr @" << st << " acquire, align 4\n"
                  << "  " << done << " = icmp eq i32 " << v << ", 2\n"
                  << "  br i1 " << done << ", label %" << bb_done << ", label %" << bb_slow
                  << em.cold_edge(false) << "\n"
                  << bb_slow << ":\n";
        llvm_emit_call(em, "void", cln, "", unwind_lpad);
        em.body() << "  br label %" << bb_done << "\n"
                  << bb_done << ":\n";
        return;
    }
    llvm_emit_call(em, "void", cln, "", unwind_lpad);
}

bool is_compiled_method_nothrow(const AotContext& ctx, const ParsedClass& impl,
                                std::string_view name, std::string_view desc) {
    if (!ctx.opts.nothrow_frame) return false;
    for (const auto& m : impl.methods) {
        if (m.name == name && m.descriptor == desc) {
            return ctx.nothrow_method(m) && !ctx.needs_stack_guard(m);
        }
    }
    return false;
}

bool opcode_can_throw(uint8_t op) {
    if (op >= 0x2E && op <= 0x35) return true;
    if (op >= 0x4F && op <= 0x56) return true;
    if (op == 0x6C || op == 0x6D || op == 0x70 || op == 0x71) return true;
    if (op >= 0xB2 && op <= 0xC3) return true;
    if (op == 0xC5) return true;
    if (op == 0x12 || op == 0x13 || op == 0x14) return true;
    return false;
}

std::string cp_indy_desc(const ParsedClass& cls, uint16_t idx) {
    if (idx == 0 || idx >= cls.cp.size()) return "";
    const auto& e = cls.cp[idx];
    if (e.tag != 18) return "";
    uint16_t nt = e.idx2;
    if (nt == 0 || nt >= cls.cp.size() || cls.cp[nt].tag != 12) return "";
    return cls.cp_utf8(cls.cp[nt].idx2);
}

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

std::string desc_to_internal_type(const std::string& desc) {
    if (desc.size() >= 2 && desc.front() == 'L' && desc.back() == ';') {
        return desc.substr(1, desc.size() - 2);
    }
    return desc;
}

std::string indy_site_key(const std::string& owner, const std::string& mname,
                          const std::string& mdesc, size_t pc) {
    return owner + "#" + mname + "#" + mdesc + "@" + std::to_string(pc);
}

// Emit a null check on `ptr_reg`; throws NullPointerException via `unwind_lpad` if null.
void emit_null_check_impl(LlvmTuEmitter& em, const std::string& ptr_reg,
                          const std::string& msg_ir, const std::string& unwind_lpad) {
    std::string is_null = em.next_reg();
    std::string id = std::to_string(em.next_tu_id());
    std::string bb_npe = "npe_" + id;
    std::string bb_ok = "ok_" + id;
    em.body() << "  " << is_null << " = icmp eq ptr " << ptr_reg << ", null\n"
              << "  br i1 " << is_null << ", label %" << bb_npe << ", label %" << bb_ok << em.cold_edge(true) << "\n"
              << bb_npe << ":\n";
    em.decl_fn("mcjc_throw_npe", "void", "ptr", false, true, false);
    llvm_emit_call(em, "void", "mcjc_throw_npe", "ptr " + msg_ir, unwind_lpad, /*is_noreturn=*/true, false);
    em.body() << bb_ok << ":\n";
}

void emit_null_check(LlvmTuEmitter& em, const std::string& ptr_reg,
                     const std::string& msg, const std::string& unwind_lpad) {
    emit_null_check_impl(em, ptr_reg, em.intern_cstr(msg), unwind_lpad);
}

void emit_null_check_nomsg(LlvmTuEmitter& em, const std::string& ptr_reg,
                           const std::string& unwind_lpad) {
    emit_null_check_impl(em, ptr_reg, "null", unwind_lpad);
}

// Load a slot value from %S_<idx> or %L_<idx>
std::string load_slot(LlvmTuEmitter& em, const std::string& slot_ptr, std::string_view desc) {
    std::string r = em.next_reg();
    em.body() << "  " << r << " = load " << llvm_type_for_desc(desc) << ", ptr " << slot_ptr
              << ", align " << llvm_align_for_desc(desc) << "\n";
    return r;
}

void store_slot(LlvmTuEmitter& em, const std::string& slot_ptr, std::string_view desc, const std::string& val) {
    em.body() << "  store " << llvm_type_for_desc(desc) << " " << val << ", ptr " << slot_ptr
              << ", align " << llvm_align_for_desc(desc) << "\n";
}

// Convert a value of descriptor `desc` to a McjString* (ptr) via mcjc_val_str_*.
std::string emit_val_to_str(LlvmTuEmitter& em, std::string_view desc, const std::string& val_reg,
                            const std::string& unwind_lpad) {
    std::string fn;
    std::string arg_ty;
    if (desc == "I") { fn = "mcjc_val_str_i"; arg_ty = "i32"; }
    else if (desc == "J") { fn = "mcjc_val_str_j"; arg_ty = "i64"; }
    else if (desc == "F") { fn = "mcjc_val_str_f"; arg_ty = "float"; }
    else if (desc == "D") { fn = "mcjc_val_str_d"; arg_ty = "double"; }
    else if (desc == "Z") { fn = "mcjc_val_str_z"; arg_ty = "i32"; }
    else if (desc == "C") { fn = "mcjc_val_str_c"; arg_ty = "i32"; }
    else if (desc == "B") { fn = "mcjc_val_str_b"; arg_ty = "i32"; }
    else if (desc == "S") { fn = "mcjc_val_str_s"; arg_ty = "i32"; }
    else { fn = "mcjc_val_str_r"; arg_ty = "ptr"; }
    em.decl_fn(fn, "ptr", arg_ty);
    return llvm_emit_call(em, "ptr", fn, arg_ty + " " + val_reg, unwind_lpad);
}

bool parse_c_int_or_char_literal(std::string_view sv, int64_t& out) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    if (sv.empty()) return false;

    // Single-quoted C char literal (e.g. '/', ':', '\n', '\\', '\'', '\0', '\x2f')
    if (sv.size() >= 3 && sv.front() == '\'' && sv.back() == '\'') {
        std::string_view body = sv.substr(1, sv.size() - 2);
        if (body.size() == 1 && body[0] != '\\') {
            out = static_cast<unsigned char>(body[0]);
            return true;
        }
        if (body.size() == 2 && body[0] == '\\') {
            switch (body[1]) {
                case 'n':  out = '\n'; return true;
                case 'r':  out = '\r'; return true;
                case 't':  out = '\t'; return true;
                case '0':  out = '\0'; return true;
                case '\\': out = '\\'; return true;
                case '\'': out = '\''; return true;
                case '"':  out = '"';  return true;
                default: return false;
            }
        }
        if (body.size() >= 3 && body[0] == '\\' && body[1] == 'x') {
            std::string hex(body.substr(2));
            char* endp = nullptr;
            long long v = std::strtoll(hex.c_str(), &endp, 16);
            if (endp && *endp == '\0') { out = v; return true; }
        }
        return false;
    }

    std::string s(sv);
    char* endp = nullptr;
    unsigned long long uv = 0;
    long long sv_val = 0;
    if (s[0] == '-') {
        sv_val = std::strtoll(s.c_str(), &endp, 0);
        out = static_cast<int64_t>(sv_val);
    } else {
        uv = std::strtoull(s.c_str(), &endp, 0);
        out = static_cast<int64_t>(uv);
    }
    if (!endp || endp == s.c_str()) return false;
    // Allow optional C integer suffixes (u, U, l, L, ll, LL, ull, ULL)
    std::string_view suf(endp);
    for (char c : suf) {
        if (c != 'u' && c != 'U' && c != 'l' && c != 'L') return false;
    }
    return true;
}

std::string emit_cached_str_literal(LlvmTuEmitter& em, const std::string& s, const std::string& unwind_lpad) {
    // Thread-safe lazy cached string literal (atomic load fast path + register-before-publish).
    std::string cs = em.intern_cstr(s);
    std::string gid = std::to_string(em.next_tu_id());
    std::string gsym = "@.sc." + gid;
    em.add_module_global(gsym + " = internal global ptr null, align 8");
    std::string v0 = em.next_reg(), ok = em.next_reg();
    std::string bb_entry = "sc_e_" + gid, bb_init = "sc_i_" + gid;
    std::string bb_pub = "sc_p_" + gid, bb_done = "sc_d_" + gid;
    em.body() << "  br label %" << bb_entry << "\n"
              << bb_entry << ":\n"
              << "  " << v0 << " = load atomic ptr, ptr " << gsym << " acquire, align 8\n"
              << "  " << ok << " = icmp ne ptr " << v0 << ", null\n"
              << "  br i1 " << ok << ", label %" << bb_done << ", label %" << bb_init << em.cold_edge(false) << "\n"
              << bb_init << ":\n";
    em.decl_fn("mcjc_str_literal", "ptr", "ptr, i64");
    em.decl_fn("mcjc_register_static_root", "void", "ptr", false, false, true);
    em.body() << "  call void @mcjc_register_static_root(ptr " << gsym << ")\n";
    std::string v1 = llvm_emit_call(em, "ptr", "mcjc_str_literal",
                                    "ptr " + cs + ", i64 " + std::to_string(s.size()), unwind_lpad);
    std::string cx = em.next_reg(), prev = em.next_reg(), won = em.next_reg(), vpub = em.next_reg();
    em.body() << "  " << cx << " = cmpxchg ptr " << gsym << ", ptr null, ptr " << v1 << " acq_rel acquire\n"
              << "  " << prev << " = extractvalue { ptr, i1 } " << cx << ", 0\n"
              << "  " << won << " = extractvalue { ptr, i1 } " << cx << ", 1\n"
              << "  " << vpub << " = select i1 " << won << ", ptr " << v1 << ", ptr " << prev << "\n"
              << "  br label %" << bb_pub << "\n"
              << bb_pub << ":\n"
              << "  br label %" << bb_done << "\n"
              << bb_done << ":\n";
    std::string vf = em.next_reg();
    em.body() << "  " << vf << " = phi ptr [ " << v0 << ", %" << bb_entry
              << " ], [ " << vpub << ", %" << bb_pub << " ]\n";
    return vf;
}

std::string emit_new_subobj_call(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                                 const std::string& ci, int32_t base_kind, uint32_t total_size,
                                 const std::string& unwind_lpad) {
    const TargetLayout& tl = lay.target();
    if (base_kind == MCJ_BK_OBJ && total_size <= 48u &&
        em.supports_inline_stack_check() && ctx.opts.inline_fast_ops &&
        !ctx.open_world && !ctx.is_plugin() &&
        tl.base_user_offset[MCJ_BK_OBJ] == 24u &&
        (tl.gc_mode != 0u ? (tl.gc_tls_size != 0u && tl.gc_slab_size != 0u) : (tl.tlab_size != 0u))) {
        const uint32_t sc_slot =
            (total_size <= 24u) ? 0u :
            (total_size <= 32u) ? 1u :
            (total_size <= 40u) ? 2u : 3u;
        const uint32_t slot_sz = tl.gc_sc_size[sc_slot];
        static constexpr const char* kPmFns[4] = {
            "mcjc_new_obj_24_pm", "mcjc_new_obj_32_pm", "mcjc_new_obj_40_pm", "mcjc_new_obj_48_pm"
        };
        em.need_new_obj_pm(sc_slot);
        em.decl_global("_ZTV6McjObj", "[0 x ptr]", true);

        const std::string id = std::to_string(em.next_tu_id());
        const std::string bb_init = "na_i_" + id;
        const std::string bb_slow = "na_s_" + id;
        const std::string bb_done = "na_d_" + id;

        std::string p_reg;
        if (tl.gc_mode != 0u) {
            em.need_gc_tls(tl.gc_tls_size);
            const uint32_t sc = tl.gc_sc_idx[sc_slot];
            const uint32_t recip = tl.gc_sc_recip[sc_slot];
            const uint32_t off_bcur = tl.off_gc_bump_cur + sc * tl.gc_tls_elem_stride;
            const uint32_t off_bend = tl.off_gc_bump_end + sc * tl.gc_tls_elem_stride;
            const uint32_t off_free = tl.off_gc_free_head + sc * tl.gc_tls_elem_stride;
            const int64_t slab_mask = -static_cast<int64_t>(tl.gc_slab_size);
            const uint64_t slab_off_mask = static_cast<uint64_t>(tl.gc_slab_size - 1u);

            const std::string bb_bump = "na_b_" + id;
            const std::string bb_free = "na_f_" + id;
            const std::string bb_fhit = "na_fh_" + id;
            std::string dp = "@g_mcj_gc_tls";
            if (tl.off_gc_defer_depth != 0u) {
                dp = em.next_reg();
                em.body() << "  " << dp << " = getelementptr inbounds i8, ptr @g_mcj_gc_tls, i64 "
                          << tl.off_gc_defer_depth << "\n";
            }
            std::string d = em.next_reg(), d1 = em.next_reg();
            std::string bcp = em.next_reg(), bep = em.next_reg(), fhp = em.next_reg();
            std::string cur = em.next_reg(), end = em.next_reg();
            std::string curi = em.next_reg(), endi = em.next_reg(), rem = em.next_reg(), bok = em.next_reg();
            std::string next = em.next_reg(), fh = em.next_reg(), fok = em.next_reg(), fnxt = em.next_reg();
            p_reg = em.next_reg();
            std::string kp = em.next_reg(), mp = em.next_reg();
            std::string w = em.next_reg(), hdr = em.next_reg(), rel0 = em.next_reg(), rel = em.next_reg();
            std::string prod = em.next_reg(), idx = em.next_reg(), wi = em.next_reg(), bi = em.next_reg();
            std::string bit = em.next_reg(), hdra = em.next_reg(), hdrp = em.next_reg(), abp = em.next_reg();
            std::string oldb = em.next_reg(), newb = em.next_reg();

            // Mirror McjGcDeferGuard + mcj_gc_try_alloc_tls_sc + mcj_gc_publish_small_sc.
            em.body() << "  " << d << " = load atomic i32, ptr " << dp << " monotonic, align 4\n"
                      << "  " << d1 << " = add i32 " << d << ", 1\n"
                      << "  store atomic i32 " << d1 << ", ptr " << dp << " monotonic, align 4\n"
                      << "  fence syncscope(\"singlethread\") seq_cst\n"
                      << "  " << bcp << " = getelementptr inbounds i8, ptr @g_mcj_gc_tls, i64 " << off_bcur << "\n"
                      << "  " << bep << " = getelementptr inbounds i8, ptr @g_mcj_gc_tls, i64 " << off_bend << "\n"
                      << "  " << cur << " = load ptr, ptr " << bcp << ", align 8\n"
                      << "  " << end << " = load ptr, ptr " << bep << ", align 8\n"
                      << "  " << curi << " = ptrtoint ptr " << cur << " to i64\n"
                      << "  " << endi << " = ptrtoint ptr " << end << " to i64\n"
                      << "  " << rem << " = sub i64 " << endi << ", " << curi << "\n"
                      << "  " << bok << " = icmp uge i64 " << rem << ", " << slot_sz << "\n"
                      << "  br i1 " << bok << ", label %" << bb_bump << ", label %" << bb_free << "\n"
                      << bb_bump << ":\n"
                      << "  " << next << " = getelementptr inbounds i8, ptr " << cur << ", i64 " << slot_sz << "\n"
                      << "  store ptr " << next << ", ptr " << bcp << ", align 8\n"
                      << "  br label %" << bb_init << "\n"
                      << bb_free << ":\n"
                      << "  " << fhp << " = getelementptr inbounds i8, ptr @g_mcj_gc_tls, i64 " << off_free << "\n"
                      << "  " << fh << " = load ptr, ptr " << fhp << ", align 8\n"
                      << "  " << fok << " = icmp ne ptr " << fh << ", null\n"
                      << "  br i1 " << fok << ", label %" << bb_fhit << ", label %" << bb_slow
                      << em.cold_edge(false) << "\n"
                      << bb_fhit << ":\n"
                      << "  " << fnxt << " = load ptr, ptr " << fh << ", align 8\n"
                      << "  store ptr " << fnxt << ", ptr " << fhp << ", align 8\n"
                      << "  br label %" << bb_init << "\n"
                      << bb_init << ":\n"
                      << "  " << p_reg << " = phi ptr [ " << cur << ", %" << bb_bump
                      << " ], [ " << fh << ", %" << bb_fhit << " ]\n"
                      << "  store ptr getelementptr inbounds (ptr, ptr @_ZTV6McjObj, i64 2), ptr "
                      << p_reg << ", align 8\n"
                      << "  " << kp << " = getelementptr inbounds i8, ptr " << p_reg << ", i64 "
                      << tl.off_obj_klass << "\n"
                      << "  store ptr " << ci << ", ptr " << kp << ", align 8\n"
                      << "  " << mp << " = getelementptr inbounds i8, ptr " << p_reg << ", i64 "
                      << tl.off_obj_monitor << "\n"
                      << "  store atomic i64 " << tl.gc_monitor_bits_init << ", ptr " << mp
                      << " monotonic, align 8\n";
            for (uint32_t off = 24u; off < slot_sz; off += 8u) {
                std::string tp = em.next_reg();
                em.body() << "  " << tp << " = getelementptr inbounds i8, ptr " << p_reg << ", i64 " << off << "\n"
                          << "  store i64 0, ptr " << tp << ", align 8\n";
            }
            em.body() << "  " << w << " = ptrtoint ptr " << p_reg << " to i64\n"
                      << "  " << hdr << " = and i64 " << w << ", " << slab_mask << "\n"
                      << "  " << rel0 << " = and i64 " << w << ", " << slab_off_mask << "\n"
                      << "  " << rel << " = sub nuw nsw i64 " << rel0 << ", " << tl.gc_slab_data_off << "\n"
                      << "  " << prod << " = mul nuw i64 " << rel << ", " << recip << "\n"
                      << "  " << idx << " = lshr i64 " << prod << ", 32\n"
                      << "  " << wi << " = lshr i64 " << idx << ", 6\n"
                      << "  " << bi << " = and i64 " << idx << ", 63\n"
                      << "  " << bit << " = shl nuw i64 1, " << bi << "\n"
                      << "  " << hdra << " = add i64 " << hdr << ", " << tl.gc_alloc_bits_off << "\n"
                      << "  " << hdrp << " = inttoptr i64 " << hdra << " to ptr\n"
                      << "  " << abp << " = getelementptr inbounds i64, ptr " << hdrp << ", i64 " << wi << "\n"
                      << "  " << oldb << " = load i64, ptr " << abp << ", align 8\n"
                      << "  " << newb << " = or i64 " << oldb << ", " << bit << "\n"
                      << "  store i64 " << newb << ", ptr " << abp << ", align 8\n"
                      << "  fence syncscope(\"singlethread\") seq_cst\n"
                      << "  store atomic i32 " << d << ", ptr " << dp << " monotonic, align 4\n"
                      << "  br label %" << bb_done << "\n"
                      << bb_slow << ":\n"
                      << "  fence syncscope(\"singlethread\") seq_cst\n"
                      << "  store atomic i32 " << d << ", ptr " << dp << " monotonic, align 4\n";
        } else {
            em.need_tlab_tls(tl.tlab_size);
            const uint32_t rounded = (slot_sz + 15u) & ~15u;
            std::string cp = "@g_mcj_tlab";
            if (tl.off_tlab_cur != 0u) {
                cp = em.next_reg();
                em.body() << "  " << cp << " = getelementptr inbounds i8, ptr @g_mcj_tlab, i64 "
                          << tl.off_tlab_cur << "\n";
            }
            std::string ep = em.next_reg();
            std::string cur = em.next_reg(), end = em.next_reg(), nn = em.next_reg();
            std::string ci0 = em.next_reg(), pa0 = em.next_reg(), pa = em.next_reg();
            std::string nxi = em.next_reg(), ei = em.next_reg(), nw = em.next_reg();
            std::string fit = em.next_reg(), ok0 = em.next_reg(), ok = em.next_reg();
            p_reg = em.next_reg();
            std::string nxp = em.next_reg(), kp = em.next_reg(), mp = em.next_reg();

            // Mirror mcj_tlab_alloc(slot_sz, 16) + McjObj(ci) + tail zero-init.
            em.body() << "  " << ep << " = getelementptr inbounds i8, ptr @g_mcj_tlab, i64 "
                      << tl.off_tlab_end << "\n"
                      << "  " << cur << " = load ptr, ptr " << cp << ", align 8\n"
                      << "  " << end << " = load ptr, ptr " << ep << ", align 8\n"
                      << "  " << nn << " = icmp ne ptr " << cur << ", null\n"
                      << "  " << ci0 << " = ptrtoint ptr " << cur << " to i64\n"
                      << "  " << pa0 << " = add i64 " << ci0 << ", 15\n"
                      << "  " << pa << " = and i64 " << pa0 << ", -16\n"
                      << "  " << nxi << " = add i64 " << pa << ", " << rounded << "\n"
                      << "  " << ei << " = ptrtoint ptr " << end << " to i64\n"
                      << "  " << nw << " = icmp uge i64 " << nxi << ", " << ci0 << "\n"
                      << "  " << fit << " = icmp ule i64 " << nxi << ", " << ei << "\n"
                      << "  " << ok0 << " = and i1 " << nn << ", " << nw << "\n"
                      << "  " << ok << " = and i1 " << ok0 << ", " << fit << "\n"
                      << "  br i1 " << ok << ", label %" << bb_init << ", label %" << bb_slow
                      << em.cold_edge(false) << "\n"
                      << bb_init << ":\n"
                      << "  " << p_reg << " = inttoptr i64 " << pa << " to ptr\n"
                      << "  " << nxp << " = inttoptr i64 " << nxi << " to ptr\n"
                      << "  store ptr " << nxp << ", ptr " << cp << ", align 8\n"
                      << "  store ptr getelementptr inbounds (ptr, ptr @_ZTV6McjObj, i64 2), ptr "
                      << p_reg << ", align 8\n"
                      << "  " << kp << " = getelementptr inbounds i8, ptr " << p_reg << ", i64 "
                      << tl.off_obj_klass << "\n"
                      << "  store ptr " << ci << ", ptr " << kp << ", align 8\n"
                      << "  " << mp << " = getelementptr inbounds i8, ptr " << p_reg << ", i64 "
                      << tl.off_obj_monitor << "\n"
                      << "  store atomic i64 0, ptr " << mp << " monotonic, align 8\n";
            for (uint32_t off = 24u; off < slot_sz; off += 8u) {
                std::string tp = em.next_reg();
                em.body() << "  " << tp << " = getelementptr inbounds i8, ptr " << p_reg << ", i64 " << off << "\n"
                          << "  store i64 0, ptr " << tp << ", align 8\n";
            }
            em.body() << "  br label %" << bb_done << "\n"
                      << bb_slow << ":\n";
        }

        std::string sp = llvm_emit_call(em, "ptr", kPmFns[sc_slot], "ptr " + ci, unwind_lpad,
                                        false, false, /*is_preserve_most=*/true);
        std::string slow_pred = bb_slow;
        if (!unwind_lpad.empty()) {
            std::string bb_sd = "na_sd_" + id;
            em.body() << "  br label %" << bb_sd << "\n"
                      << bb_sd << ":\n";
            slow_pred = bb_sd;
        }
        std::string res = em.next_reg();
        em.body() << "  br label %" << bb_done << "\n"
                  << bb_done << ":\n"
                  << "  " << res << " = phi ptr [ " << p_reg << ", %" << bb_init
                  << " ], [ " << sp << ", %" << slow_pred << " ]\n";
        return res;
    }
    if (base_kind == MCJ_BK_OBJ && total_size <= 128u) {
        const char* fn =
            (total_size <= 24u) ? "mcjc_new_obj_24" :
            (total_size <= 32u) ? "mcjc_new_obj_32" :
            (total_size <= 40u) ? "mcjc_new_obj_40" :
            (total_size <= 48u) ? "mcjc_new_obj_48" :
            (total_size <= 56u) ? "mcjc_new_obj_56" :
            (total_size <= 64u) ? "mcjc_new_obj_64" :
            (total_size <= 80u) ? "mcjc_new_obj_80" :
            (total_size <= 96u) ? "mcjc_new_obj_96" :
            (total_size <= 112u) ? "mcjc_new_obj_112" : "mcjc_new_obj_128";
        em.decl_fn(fn, "ptr", "ptr");
        return llvm_emit_call(em, "ptr", fn, "ptr " + ci, unwind_lpad);
    }
    em.decl_fn("mcjc_new_subobj", "ptr", "ptr, i32, i64");
    return llvm_emit_call(em, "ptr", "mcjc_new_subobj",
                          "ptr " + ci + ", i32 " + std::to_string(base_kind) +
                          ", i64 " + std::to_string(total_size), unwind_lpad);
}

void emit_throw_no_such_field(LlvmTuEmitter& em, const std::string& detail, const std::string& unwind_lpad) {
    em.decl_fn("mcj_new_NoSuchFieldError", "ptr", "");
    em.decl_fn("mcjc_str_literal", "ptr", "ptr, i64");
    em.decl_fn("rt_Throwable_init_S", "void", "ptr, ptr");
    em.decl_fn("mcjc_throw", "void", "ptr", false, true, false);
    std::string ex = llvm_emit_call(em, "ptr", "mcj_new_NoSuchFieldError", "", unwind_lpad);
    std::string cs = em.intern_cstr(detail);
    std::string ms = llvm_emit_call(em, "ptr", "mcjc_str_literal",
                                    "ptr " + cs + ", i64 " + std::to_string(detail.size()), unwind_lpad);
    llvm_emit_call(em, "void", "rt_Throwable_init_S", "ptr " + ex + ", ptr " + ms, unwind_lpad);
    llvm_emit_call(em, "void", "mcjc_throw", "ptr " + ex, unwind_lpad, true, false);
}

void emit_throw_unsupported_op(LlvmTuEmitter& em, const std::string& detail, const std::string& unwind_lpad) {
    em.decl_fn("mcj_new_UnsupportedOperationException", "ptr", "");
    em.decl_fn("mcjc_str_literal", "ptr", "ptr, i64");
    em.decl_fn("rt_Throwable_init_S", "void", "ptr, ptr");
    em.decl_fn("mcjc_throw", "void", "ptr", false, true, false);
    std::string ex = llvm_emit_call(em, "ptr", "mcj_new_UnsupportedOperationException", "", unwind_lpad);
    std::string cs = em.intern_cstr(detail);
    std::string ms = llvm_emit_call(em, "ptr", "mcjc_str_literal",
                                    "ptr " + cs + ", i64 " + std::to_string(detail.size()), unwind_lpad);
    llvm_emit_call(em, "void", "rt_Throwable_init_S", "ptr " + ex + ", ptr " + ms, unwind_lpad);
    llvm_emit_call(em, "void", "mcjc_throw", "ptr " + ex, unwind_lpad, true, false);
}

// Evaluate a MCJ_BUILTIN_SFIELD expression directly into an LLVM value register/constant.
std::string emit_builtin_sfield_val(LlvmTuEmitter& em, const AotContext& ctx,
                                    const BuiltinSFieldSpec& bsf, const std::string& unwind_lpad) {
    std::string expr = bsf.cpp_expr;
    // Trim whitespace
    while (!expr.empty() && std::isspace(static_cast<unsigned char>(expr.front()))) expr.erase(expr.begin());
    while (!expr.empty() && std::isspace(static_cast<unsigned char>(expr.back()))) expr.pop_back();

    // 1. Float/Double special constants
    if (expr == "std::numeric_limits<float>::infinity()") return llvm_float_bits_const(0x7F800000u);
    if (expr == "-std::numeric_limits<float>::infinity()") return llvm_float_bits_const(0xFF800000u);
    if (expr == "std::numeric_limits<float>::quiet_NaN()") return llvm_float_bits_const(0x7FC00000u);
    if (expr == "std::numeric_limits<double>::infinity()") return llvm_double_bits_const(0x7FF0000000000000ULL);
    if (expr == "-std::numeric_limits<double>::infinity()") return llvm_double_bits_const(0xFFF0000000000000ULL);
    if (expr == "std::numeric_limits<double>::quiet_NaN()") return llvm_double_bits_const(0x7FF8000000000000ULL);

    // 2. int32_t(...)
    if (starts_with(expr, "int32_t(") && expr.back() == ')') {
        std::string inner = expr.substr(8, expr.size() - 9);
        if (inner == "INT32_MIN" || inner == "-2147483648" || inner == "-2147483647 - 1" || inner == "(-2147483647 - 1)") {
            return "-2147483648";
        }
        int64_t v = 0;
        if (parse_c_int_or_char_literal(inner, v)) {
            return std::to_string(static_cast<int32_t>(v));
        }
        std::cerr << "[mcj aot] internal error: cannot parse MCJ_BUILTIN_SFIELD int32_t expression '"
                  << expr << "' for " << bsf.owner << "." << bsf.name << ":" << bsf.desc << "\n";
        std::abort();
    }
    // 3. int64_t(...)
    if (starts_with(expr, "int64_t(") && expr.back() == ')') {
        std::string inner = expr.substr(8, expr.size() - 9);
        if (inner.find("INT64_MIN") != std::string::npos || inner.find("-9223372036854775807") != std::string::npos ||
            inner.find("0x8000000000000000") != std::string::npos) {
            return "-9223372036854775808";
        }
        int64_t v = 0;
        if (parse_c_int_or_char_literal(inner, v)) {
            return std::to_string(v);
        }
        std::cerr << "[mcj aot] internal error: cannot parse MCJ_BUILTIN_SFIELD int64_t expression '"
                  << expr << "' for " << bsf.owner << "." << bsf.name << ":" << bsf.desc << "\n";
        std::abort();
    }
    // 4. mcj_get_class_obj(&MCJ_CLS_...)
    if (starts_with(expr, "mcj_get_class_obj(&") && expr.back() == ')') {
        std::string sym = expr.substr(19, expr.size() - 20);
        em.decl_global(sym, "%McjClassInfo", true);
        em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
        return llvm_emit_call(em, "ptr", "mcjc_get_class_obj", "ptr @" + sym, unwind_lpad);
    }
    // 5. Function call: fn() or fn(int)
    auto lp = expr.find('(');
    if (lp != std::string::npos && expr.back() == ')') {
        std::string fn = expr.substr(0, lp);
        std::string arg = expr.substr(lp + 1, expr.size() - lp - 2);
        std::string ret_ty = llvm_type_for_desc(bsf.desc);
        if (arg.empty()) {
            em.decl_fn(fn, ret_ty, "");
            return llvm_emit_call(em, ret_ty, fn, "", unwind_lpad);
        }
        // Single integer/char argument (e.g. mcj_rounding_mode(0), mcj_time_unit(3))
        int64_t k = 0;
        if (!parse_c_int_or_char_literal(arg, k)) {
            std::cerr << "[mcj aot] internal error: cannot parse MCJ_BUILTIN_SFIELD call arg '"
                      << expr << "' for " << bsf.owner << "." << bsf.name << ":" << bsf.desc << "\n";
            std::abort();
        }
        em.decl_fn(fn, ret_ty, "i32");
        return llvm_emit_call(em, ret_ty, fn, "i32 " + std::to_string(static_cast<int32_t>(k)), unwind_lpad);
    }
    // 6. Numeric / char literals (float / double / int)
    if (bsf.desc == "F") {
        char* endp = nullptr;
        float fv = std::strtof(expr.c_str(), &endp);
        if (endp && endp != expr.c_str() && (*endp == '\0' || *endp == 'f' || *endp == 'F')) {
            return llvm_float_const(fv);
        }
    } else if (bsf.desc == "D") {
        char* endp = nullptr;
        double dv = std::strtod(expr.c_str(), &endp);
        if (endp && endp != expr.c_str() && *endp == '\0') {
            return llvm_double_const(dv);
        }
    } else if (bsf.desc == "J") {
        int64_t v = 0;
        if (parse_c_int_or_char_literal(expr, v)) return std::to_string(v);
    } else if (is_primitive_desc(bsf.desc)) {
        int64_t v = 0;
        if (parse_c_int_or_char_literal(expr, v)) return std::to_string(static_cast<int32_t>(v));
    }
    (void)ctx;
    std::cerr << "[mcj aot] internal error: unsupported MCJ_BUILTIN_SFIELD expression '"
              << expr << "' for " << bsf.owner << "." << bsf.name << ":" << bsf.desc << "\n";
    std::abort();
}

} // namespace

// ============================================================================
// LlvmLayoutTable
// ============================================================================

int32_t LlvmLayoutTable::base_kind_from_cpp_struct(std::string_view s) {
    if (s == "McjThrowable") return MCJ_BK_THROWABLE;
    if (s == "McjEnumBase") return MCJ_BK_ENUM;
    if (s == "McjNumber") return MCJ_BK_NUMBER;
    if (s == "McjInputStream") return MCJ_BK_INPUT_STREAM;
    if (s == "McjFilterInputStream") return MCJ_BK_FILTER_INPUT_STREAM;
    if (s == "McjOutputStream") return MCJ_BK_OUTPUT_STREAM;
    if (s == "McjFilterOutputStream") return MCJ_BK_FILTER_OUTPUT_STREAM;
    if (s == "McjDataOutputStream") return MCJ_BK_DATA_OUTPUT_STREAM;
    if (s == "McjPrintStream") return MCJ_BK_PRINT_STREAM;
    if (s == "McjReader") return MCJ_BK_READER;
    if (s == "McjWriter") return MCJ_BK_WRITER;
    if (s == "McjRandom") return MCJ_BK_RANDOM;
    if (s == "McjListBase") return MCJ_BK_LIST;
    if (s == "McjSetBase") return MCJ_BK_SET;
    if (s == "McjMapBase") return MCJ_BK_MAP;
    if (s == "McjThread") return MCJ_BK_THREAD;
    if (s == "McjUrlClassLoaderObj") return MCJ_BK_URL_LOADER;
    if (s == "McjRefObj") return MCJ_BK_REF;
    if (s == "McjByteArrayIS") return MCJ_BK_BYTEARRAY_INPUT_STREAM;
    if (s == "McjByteArrayOS") return MCJ_BK_BYTEARRAY_OUTPUT_STREAM;
    if (s == "McjMapEntryObj") return MCJ_BK_MAP_ENTRY;
    if (s == "McjThreadLocalObj") return MCJ_BK_THREAD_LOCAL;
    if (s == "McjAtomicRefObj") return MCJ_BK_ATOMIC_REF;
    if (s == "McjReentrantLockObj") return MCJ_BK_REENTRANT_LOCK;
    if (s == "McjExecutorObj") return MCJ_BK_EXECUTOR;
    if (s == "McjFutureTaskObj") return MCJ_BK_FUTURE_TASK;
    return MCJ_BK_OBJ;
}

LlvmLayoutTable::LlvmLayoutTable(const AotContext& ctx, const TargetLayout& target) : target_(target) {
    // 1. User classes in topological order (superclasses before subclasses)
    for (const auto* c : ctx.topo_order()) {
        ClassLayout cl;
        uint32_t cur_off = 0;
        if (const auto* sup = ctx.find_class(c->super_name)) {
            const auto& sup_cl = class_layouts_.at(sup->name);
            cl.base_kind = sup_cl.base_kind;
            cl.field_offsets = sup_cl.field_offsets;
            cl.ref_offsets = sup_cl.ref_offsets;
            cur_off = sup_cl.total_size;
        } else {
            std::string bstruct = ctx.cpp_base_struct_for(*c);
            cl.base_kind = base_kind_from_cpp_struct(bstruct);
            cur_off = target_.base_user_offset[cl.base_kind];
        }
        for (const auto& f : c->fields) {
            if (f.access_flags & ACC_STATIC) continue;
            uint32_t sz = field_size_for_desc(f.descriptor);
            cur_off = align_up(cur_off, sz);
            cl.field_offsets[field_layout_key(c->name, f.name, f.descriptor)] = cur_off;
            if (is_ref_desc(f.descriptor)) cl.ref_offsets.push_back(cur_off);
            cur_off += sz;
        }
        cl.total_size = align_up(cur_off, 8);
        class_layouts_[c->name] = std::move(cl);
    }

    // 2. IndyLambda synthetic classes (inherit directly from McjObj)
    lambda_layouts_.resize(ctx.indy_lambdas().size());
    for (size_t i = 0; i < ctx.indy_lambdas().size(); ++i) {
        const auto& lam = ctx.indy_lambdas()[i];
        LambdaLayout ll;
        uint32_t cur_off = target_.base_user_offset[MCJ_BK_OBJ];
        ll.cap_offsets.reserve(lam.cap_descs.size());
        for (const auto& cd : lam.cap_descs) {
            uint32_t sz = field_size_for_desc(cd);
            cur_off = align_up(cur_off, sz);
            ll.cap_offsets.push_back(cur_off);
            if (is_ref_desc(cd)) ll.ref_offsets.push_back(cur_off);
            cur_off += sz;
        }
        ll.total_size = align_up(cur_off, 8);
        lambda_layouts_[i] = std::move(ll);
    }

    // 3. Annotation proxy classes (inherit directly from McjObj)
    anno_layouts_.resize(ctx.anno_types().size());
    for (size_t i = 0; i < ctx.anno_types().size(); ++i) {
        const auto& at = ctx.anno_types()[i];
        AnnoLayout al;
        uint32_t cur_off = target_.base_user_offset[MCJ_BK_OBJ];
        al.attr_offsets.reserve(at.attrs.size());
        for (const auto& attr : at.attrs) {
            uint32_t sz = field_size_for_desc(attr.ret_desc);
            cur_off = align_up(cur_off, sz);
            al.attr_offsets.push_back(cur_off);
            if (is_ref_desc(attr.ret_desc)) al.ref_offsets.push_back(cur_off);
            cur_off += sz;
        }
        al.total_size = align_up(cur_off, 8);
        anno_layouts_[i] = std::move(al);
    }
}

const ClassLayout* LlvmLayoutTable::find_class_layout(const std::string& internal_name) const {
    auto it = class_layouts_.find(internal_name);
    return it == class_layouts_.end() ? nullptr : &it->second;
}

uint32_t LlvmLayoutTable::field_offset(const std::string& owner_internal,
                                       const std::string& field_name,
                                       const std::string& field_desc) const {
    auto it = class_layouts_.find(owner_internal);
    if (it == class_layouts_.end()) return target_.base_user_offset[MCJ_BK_OBJ];
    auto fit = it->second.field_offsets.find(field_layout_key(owner_internal, field_name, field_desc));
    if (fit != it->second.field_offsets.end()) return fit->second;
    return target_.base_user_offset[MCJ_BK_OBJ];
}

// ============================================================================
// Target layout probe parser
// ============================================================================

bool parse_target_layout_from_ll(const std::string& ll_text, TargetLayout& out, std::string& err_out) {
    // Locate `@mcj_rt_layout_info = ... [71 x i32] [ ... ]`
    constexpr size_t kLayoutCount = 71;
    constexpr std::string_view kArrTag = "[71 x i32]";
    size_t pos = ll_text.find("@mcj_rt_layout_info");
    if (pos == std::string::npos) {
        err_out = "mcj_rt_layout_info symbol not found in layout probe LLVM IR";
        return false;
    }
    size_t arr_pos = ll_text.find(kArrTag, pos);
    if (arr_pos == std::string::npos) {
        err_out = "[71 x i32] initializer not found in layout probe LLVM IR";
        return false;
    }
    size_t lb = ll_text.find('[', arr_pos + kArrTag.size());
    size_t rb = (lb != std::string::npos) ? ll_text.find(']', lb + 1) : std::string::npos;
    if (lb == std::string::npos || rb == std::string::npos) {
        err_out = "malformed mcj_rt_layout_info array in layout probe LLVM IR";
        return false;
    }
    std::string inner = ll_text.substr(lb + 1, rb - lb - 1);
    std::vector<uint32_t> vals;
    size_t p = 0;
    while (p < inner.size()) {
        size_t i32p = inner.find("i32", p);
        if (i32p == std::string::npos) break;
        p = i32p + 3;
        while (p < inner.size() && std::isspace(static_cast<unsigned char>(inner[p]))) ++p;
        char* endp = nullptr;
        unsigned long v = std::strtoul(inner.c_str() + p, &endp, 10);
        if (endp == inner.c_str() + p) break;
        vals.push_back(static_cast<uint32_t>(v));
        p = static_cast<size_t>(endp - inner.c_str());
    }
    if (vals.size() != kLayoutCount) {
        err_out = "expected " + std::to_string(kLayoutCount) +
                  " values in mcj_rt_layout_info, parsed " + std::to_string(vals.size());
        return false;
    }
    for (int i = 0; i < MCJ_BK_URL_LOADER; ++i) out.base_user_offset[i] = vals[i];
    out.base_user_offset[MCJ_BK_URL_LOADER] = vals[30];
    out.base_user_offset[MCJ_BK_REF] = vals[31];
    out.base_user_offset[MCJ_BK_BYTEARRAY_INPUT_STREAM] = vals[32];
    out.base_user_offset[MCJ_BK_BYTEARRAY_OUTPUT_STREAM] = vals[33];
    out.base_user_offset[MCJ_BK_MAP_ENTRY] = vals[34];
    out.base_user_offset[MCJ_BK_THREAD_LOCAL] = vals[35];
    out.base_user_offset[MCJ_BK_ATOMIC_REF] = vals[36];
    out.base_user_offset[MCJ_BK_REENTRANT_LOCK] = vals[37];
    out.base_user_offset[MCJ_BK_EXECUTOR] = vals[38];
    out.off_obj_klass     = vals[17];
    out.off_ci_cls_id     = vals[18];
    out.off_ci_array_dims = vals[19];
    out.sz_class_info     = vals[20];
    out.sz_obj_hooks      = vals[21];
    out.sz_field_info     = vals[22];
    out.sz_method_info    = vals[23];
    out.sz_clinit_state   = vals[24];
    out.off_clinit_state  = vals[25];
    out.sz_stack_frame    = vals[26];
    out.sz_resource_entry = vals[27];
    out.sz_method_meta    = vals[28];
    out.sz_line_entry     = vals[29];
    out.sz_obj_array      = vals[39];
    out.sz_prim_array     = vals[40];
    out.off_arr_len       = vals[41];
    out.off_arr_elems     = vals[42];
    out.off_obj_monitor   = vals[43];
    out.base_user_offset[MCJ_BK_FUTURE_TASK] = vals[44];
    out.gc_mode              = vals[45];
    out.gc_tls_size          = vals[46];
    out.off_gc_defer_depth   = vals[47];
    out.off_gc_bump_cur      = vals[48];
    out.off_gc_bump_end      = vals[49];
    out.off_gc_free_head     = vals[50];
    out.gc_tls_elem_stride   = vals[51];
    out.gc_slab_size         = vals[52];
    out.gc_slab_data_off     = vals[53];
    out.gc_alloc_bits_off    = vals[54];
    for (int i = 0; i < 4; ++i) {
        out.gc_sc_idx[i]   = vals[55 + i];
        out.gc_sc_size[i]  = vals[59 + i];
        out.gc_sc_recip[i] = vals[63 + i];
    }
    out.gc_monitor_bits_init = vals[67];
    out.tlab_size            = vals[68];
    out.off_tlab_cur         = vals[69];
    out.off_tlab_end         = vals[70];
    if (out.gc_mode != 0u) {
        const bool pow2 = out.gc_slab_size >= 4096u && (out.gc_slab_size & (out.gc_slab_size - 1u)) == 0u;
        const bool sc_ok = out.gc_sc_size[0] == 24u && out.gc_sc_size[1] == 32u &&
                           out.gc_sc_size[2] == 40u && out.gc_sc_size[3] == 48u &&
                           out.gc_sc_recip[0] != 0u && out.gc_sc_recip[1] != 0u &&
                           out.gc_sc_recip[2] != 0u && out.gc_sc_recip[3] != 0u;
        bool tls_ok = out.gc_tls_size >= 8u && out.gc_tls_elem_stride == 8u &&
                      out.off_gc_defer_depth <= out.gc_tls_size - 4u;
        for (int i = 0; i < 4 && tls_ok; ++i) {
            uint64_t span = (static_cast<uint64_t>(out.gc_sc_idx[i]) + 1u) * out.gc_tls_elem_stride;
            if (span > out.gc_tls_size ||
                out.off_gc_bump_cur > out.gc_tls_size - span ||
                out.off_gc_bump_end > out.gc_tls_size - span ||
                out.off_gc_free_head > out.gc_tls_size - span) {
                tls_ok = false;
            }
        }
        if (!pow2 || !sc_ok || !tls_ok || out.gc_slab_data_off >= out.gc_slab_size ||
            out.gc_alloc_bits_off >= out.gc_slab_data_off) {
            err_out = "invalid STW GC allocator layout constants in mcj_rt_layout_info";
            return false;
        }
    } else {
        out.gc_sc_size[0] = 24u;
        out.gc_sc_size[1] = 32u;
        out.gc_sc_size[2] = 40u;
        out.gc_sc_size[3] = 48u;
        if (out.tlab_size < 16u || out.off_tlab_cur > out.tlab_size - 8u ||
            out.off_tlab_end > out.tlab_size - 8u) {
            err_out = "invalid TLAB layout constants in mcj_rt_layout_info";
            return false;
        }
    }
    return true;
}

// ============================================================================
// Formatting & Type Helpers
// ============================================================================

std::string llvm_type_for_desc(std::string_view desc) {
    if (desc == "V") return "void";
    if (desc == "J") return "i64";
    if (desc == "F") return "float";
    if (desc == "D") return "double";
    if (desc == "I" || desc == "Z" || desc == "B" || desc == "C" || desc == "S") return "i32";
    return "ptr";
}

std::string llvm_zero_for_desc(std::string_view desc) {
    if (desc == "F") return "0.0";
    if (desc == "D") return "0.0";
    if (desc == "I" || desc == "J" || desc == "Z" || desc == "B" || desc == "C" || desc == "S") return "0";
    return "null";
}

uint32_t llvm_align_for_desc(std::string_view desc) {
    if (desc == "J" || desc == "D") return 8;
    if (!desc.empty() && (desc[0] == 'L' || desc[0] == '[')) return 8;
    return 4;
}

std::string llvm_escape_bytes(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(len + 16);
    out.push_back('c');
    out.push_back('"');
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = data[i];
        if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('\\');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    out.push_back('"');
    return out;
}

std::string llvm_float_bits_const(uint32_t bits) {
    return "bitcast (i32 " + std::to_string(static_cast<int32_t>(bits)) + " to float)";
}

std::string llvm_double_bits_const(uint64_t bits) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
    return buf;
}

std::string llvm_float_const(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    return llvm_float_bits_const(bits);
}

std::string llvm_double_const(double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, 8);
    return llvm_double_bits_const(bits);
}

std::string llvm_params_sig(const std::vector<std::string>& param_descs, bool with_self) {
    std::string s;
    bool first = true;
    if (with_self) {
        s = "ptr";
        first = false;
    }
    for (const auto& pd : param_descs) {
        if (!first) s += ", ";
        s += llvm_type_for_desc(pd);
        first = false;
    }
    return s;
}

std::string llvm_direct_ci_sym(const AotContext& ctx, const std::string& name) {
    if (name.empty()) return "MCJ_CLS_java_lang_Object";
    if (ctx.find_class(name)) return aot_ci_name(name);
    if (name.size() == 1 && std::string_view("ZBCSIJFDV").find(name[0]) != std::string_view::npos) {
        return std::string("MCJ_CLS_PRIM_") + name[0];
    }
    if (name.size() == 2 && name[0] == '[' &&
        std::string_view("ZBCSIJFD").find(name[1]) != std::string_view::npos) {
        return std::string("MCJ_CLS_ARR_") + name[1];
    }
    if (name == "[Ljava/lang/Object;") return "MCJ_CLS_ARR_OBJECT";
    if (name == "[Ljava/lang/String;") return "MCJ_CLS_ARR_STRING";
    if (const auto* bc = ctx.find_builtin_class(name)) {
        if (!bc->ci_sym.empty()) return bc->ci_sym;
    }
    return "";
}

std::string llvm_emit_ci_ptr(LlvmTuEmitter& em, const AotContext& ctx,
                             const std::string& name, const std::string& unwind_lpad) {
    std::string direct = llvm_direct_ci_sym(ctx, name);
    if (!direct.empty()) {
        em.decl_global(direct, "%McjClassInfo", !ctx.find_class(name));
        return "@" + direct;
    }
    if (!name.empty() && name[0] == '[') {
        std::string rem = name.substr(1);
        if (rem.size() >= 2 && rem.front() == 'L' && rem.back() == ';') {
            rem = rem.substr(1, rem.size() - 2);
        }
        std::string comp = llvm_emit_ci_ptr(em, ctx, rem, unwind_lpad);
        em.decl_fn("mcjc_array_class", "ptr", "ptr");
        return llvm_emit_call(em, "ptr", "mcjc_array_class", "ptr " + comp, unwind_lpad);
    }
    std::string s = em.intern_cstr(name);
    em.decl_fn("mcjc_find_class_info", "ptr", "ptr");
    return llvm_emit_call(em, "ptr", "mcjc_find_class_info", "ptr " + s, unwind_lpad);
}

namespace {
thread_local bool g_notail_calls = false;
thread_local uint32_t g_caller_scc = 0;
thread_local bool g_force_notail = false;
struct NotailCallScope {
    bool prev;
    explicit NotailCallScope(bool enable) : prev(g_notail_calls) { g_notail_calls = enable; }
    ~NotailCallScope() { g_notail_calls = prev; }
};
struct NotailMethodScope {
    uint32_t prev_scc;
    bool prev_force;
    NotailMethodScope(uint32_t scc, bool force) : prev_scc(g_caller_scc), prev_force(g_force_notail) {
        g_caller_scc = scc;
        g_force_notail = force;
    }
    ~NotailMethodScope() {
        g_caller_scc = prev_scc;
        g_force_notail = prev_force;
    }
};
bool direct_call_needs_notail(const AotContext& ctx, const ParsedClass& impl,
                              std::string_view name, std::string_view desc) {
    if (g_force_notail) return true;
    if (g_caller_scc == 0) return false;
    for (const auto& cm : impl.methods) {
        if (cm.name == name && cm.descriptor == desc) {
            return ctx.recursive_scc_id(cm) == g_caller_scc;
        }
    }
    return false;
}
bool builtin_call_needs_notail(const std::vector<std::string>& params) {
    if (g_force_notail) return true;
    if (g_caller_scc == 0) return false;
    for (const auto& pd : params) {
        const char* cd = nullptr;
        if (AotContext::callback_interface_sig(pd, cd)) return true;
    }
    return false;
}
} // namespace

std::string llvm_emit_call(LlvmTuEmitter& em,
                           const std::string& ret_ty,
                           const std::string& fn_sym,
                           const std::string& args_ir,
                           const std::string& unwind_lpad,
                           bool is_noreturn,
                           bool is_nounwind,
                           bool is_preserve_most) {
    bool use_invoke = !unwind_lpad.empty() && !is_nounwind;
    const char* cc = is_preserve_most ? "preserve_mostcc " : "";
    std::string res;
    if (ret_ty != "void") res = em.next_reg();

    if (use_invoke) {
        const bool lazy_push = !em.lazy_meta_sym().empty();
        if (lazy_push) {
            // Use `call`, not `invoke`, for mcjc_frame_push: on StackOverflowError
            // McjStackFrame leaves tl_stack_top unchanged and must skip lpad_cleanup.
            em.body() << "  store i32 " << em.lazy_pc() << ", ptr %__pc, align 4\n"
                      << "  call void @mcjc_frame_push(ptr %__frame, ptr " << em.lazy_meta_sym()
                      << ", ptr %__pc)\n";
        }
        std::string cont = "cont_" + std::to_string(em.next_tu_id());
        em.body() << "  ";
        if (ret_ty != "void") em.body() << res << " = ";
        em.body() << "invoke " << cc << ret_ty << " @" << fn_sym << "(" << args_ir << ")\n"
                  << "          to label %" << cont << " unwind label %" << unwind_lpad << "\n"
                  << cont << ":\n";
        if (is_noreturn) {
            em.body() << "  unreachable\n";
        } else if (lazy_push) {
            em.body() << "  call void @mcjc_frame_pop(ptr %__frame)\n";
        }
    } else {
        em.body() << "  ";
        if (ret_ty != "void") em.body() << res << " = ";
        if (g_notail_calls && !is_noreturn && !fn_sym.starts_with("llvm.")) em.body() << "notail ";
        em.body() << "call " << cc << ret_ty << " @" << fn_sym << "(" << args_ir << ")\n";
        if (is_noreturn) {
            em.body() << "  unreachable\n";
        }
    }
    return res;
}

// ============================================================================
// LlvmTuEmitter
// ============================================================================

LlvmTuEmitter::LlvmTuEmitter(std::string target_triple, const AotContext& ctx, bool no_link)
    : ctx_(ctx), triple_(std::move(target_triple)), no_link_(no_link) {}

std::string LlvmTuEmitter::intern_cstr(std::string_view s) {
    std::string key(s.data(), s.size());
    auto it = cstr_map_.find(key);
    if (it != cstr_map_.end()) return it->second;
    std::string sym = "@.str." + std::to_string(cstr_list_.size());
    std::string with_nul = key;
    with_nul.push_back('\0');
    cstr_map_[key] = sym;
    cstr_list_.push_back({sym, std::move(with_nul)});
    return sym;
}

std::string LlvmTuEmitter::intern_bytes(const uint8_t* data, size_t len) {
    std::string sym = "@.bin." + std::to_string(bin_list_.size());
    std::vector<uint8_t> copy;
    if (len > 0) {
        copy.assign(data, data + len);
    } else {
        copy.push_back(0);
    }
    bin_list_.push_back({sym, std::move(copy)});
    return sym;
}

void LlvmTuEmitter::decl_fn(const std::string& name, const std::string& ret_ty,
                            const std::string& params_ty, bool is_vararg,
                            bool is_noreturn, bool is_nounwind) {
    auto it = fn_decls_.find(name);
    if (it != fn_decls_.end()) {
        if (is_nounwind) it->second.is_nounwind = true;
        if (is_noreturn) it->second.is_noreturn = true;
        return;
    }
    fn_decls_[name] = {ret_ty, params_ty, is_vararg, is_noreturn, is_nounwind};
}

void LlvmTuEmitter::decl_global(const std::string& name, const std::string& ll_ty, bool is_const) {
    auto it = global_decls_.find(name);
    if (it != global_decls_.end()) return;
    global_decls_[name] = {ll_ty, is_const};
}

void LlvmTuEmitter::emit_stack_check() {
    decl_fn("llvm.stacksave.p0", "ptr", "", false, false, true);
    std::string sp_reg = next_reg();
    body_ << "  " << sp_reg << " = call ptr @llvm.stacksave.p0()\n";
    if (ctx_.opts.inline_fast_ops && !ctx_.open_world && supports_inline_stack_check()) {
        need_stack_check_pm_ = true;
        std::string id = std::to_string(next_tu_id());
        std::string spi = next_reg(), lim = next_reg(), bad = next_reg();
        body_ << "  " << spi << " = ptrtoint ptr " << sp_reg << " to i64\n"
              << "  " << lim << " = load i64, ptr @mcj_tl_stack_limit, align 8\n"
              << "  " << bad << " = icmp ult i64 " << spi << ", " << lim << "\n"
              << "  br i1 " << bad << ", label %sc_s_" << id << ", label %sc_ok_" << id << cold_edge(true) << "\n"
              << "sc_s_" << id << ":\n"
              << "  call preserve_mostcc void @mcj_stack_check_slow_pm()\n"
              << "  br label %sc_ok_" << id << "\n"
              << "sc_ok_" << id << ":\n";
        return;
    }
    decl_fn("mcjc_stack_check", "void", "ptr");
    body_ << "  call void @mcjc_stack_check(ptr " << sp_reg << ")\n";
}

std::string LlvmTuEmitter::finish() const {
    std::ostringstream out;
    out << "; mcj AOT LLVM IR (opaque pointers)\n";
    if (is_windows()) {
        out << "target datalayout = \"e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n";
    }
    if (!triple_.empty()) {
        out << "target triple = \"" << triple_ << "\"\n";
    }
    out << "\n"
        << "%McjFieldInfo = type { ptr, ptr, i32, i64, ptr }\n"
        << "%McjMethodInfo = type { ptr, ptr, i32, ptr }\n"
        << "%McjObjHooks = type { i32, i32, ptr,"
           " ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr,"
           " ptr, ptr, ptr, ptr,"
           " ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr,"
           " ptr, ptr, ptr, ptr,"
           " ptr, ptr, ptr, ptr,"
           " ptr, ptr, ptr, ptr, ptr,"
           " ptr }\n"
        << "%McjClassInfo = type { i32, ptr, ptr, i32, ptr, ptr, i32, ptr, ptr, i8, i8, i64, ptr, ptr, ptr, i32, ptr, i32, ptr, ptr }\n"
        << "%McjClinitState = type { i32, i64 }\n"
        << "%McjLineEntry = type { i16, i16 }\n"
        << "%McjMethodMeta = type { ptr, ptr, ptr, ptr, i32 }\n"
        << "%McjStackFrame = type { ptr, ptr, ptr }\n"
        << "%McjResourceEntry = type { ptr, ptr, i64 }\n\n";

    // String & byte constants
    for (const auto& [sym, raw] : cstr_list_) {
        out << sym << " = private unnamed_addr constant [" << raw.size() << " x i8] "
            << llvm_escape_bytes(reinterpret_cast<const uint8_t*>(raw.data()), raw.size()) << ", align 1\n";
    }
    for (const auto& [sym, raw] : bin_list_) {
        out << sym << " = private unnamed_addr constant [" << raw.size() << " x i8] "
            << llvm_escape_bytes(raw.data(), raw.size()) << ", align 1\n";
    }
    if (!cstr_list_.empty() || !bin_list_.empty()) out << "\n";

    // TU-internal globals (string ldc caches, line tables, method metas)
    for (const auto& g : module_globals_) {
        out << g << "\n";
    }
    if (!module_globals_.empty()) out << "\n";

    // External globals (skip anything defined in this TU)
    for (const auto& [name, gd] : global_decls_) {
        if (defined_globals_.count(name)) continue;
        out << "@" << name << " = external " << (gd.is_const ? "constant " : "global ") << gd.ll_ty << "\n";
    }
    if (need_stack_check_pm_) {
        out << "@mcj_tl_stack_limit = external thread_local global i64\n";
    }
    if (gc_tls_size_ != 0u) {
        out << "@g_mcj_gc_tls = external thread_local global [" << gc_tls_size_ << " x i8], align 8\n";
    }
    if (tlab_size_ != 0u) {
        out << "@g_mcj_tlab = external thread_local global [" << tlab_size_ << " x i8], align 8\n";
    }
    if (!global_decls_.empty() || need_stack_check_pm_ || gc_tls_size_ != 0u || tlab_size_ != 0u) out << "\n";

    // External function declarations (skip anything defined in this TU)
    if (need_stack_check_pm_) {
        out << "declare preserve_mostcc void @mcj_stack_check_slow_pm()"
            << (ctx_.opts.ir_meta ? " cold" : "") << "\n";
    }
    static constexpr uint32_t kInlineAllocSizes[4] = {24u, 32u, 40u, 48u};
    for (uint32_t i = 0; i < 4u; ++i) {
        if ((need_new_obj_pm_mask_ & (1u << i)) == 0u) continue;
        const uint32_t sz = kInlineAllocSizes[i];
        const std::string sym = "mcjc_new_obj_" + std::to_string(sz) + "_pm";
        if (defined_fns_.count(sym)) continue;
        out << "declare preserve_mostcc ";
        if (ctx_.opts.ir_meta) {
            out << "noalias nonnull dereferenceable(" << sz << ") ";
            ctx_.stats.alloc_returns.fetch_add(1, std::memory_order_relaxed);
        }
        out << "ptr @" << sym << "(ptr)" << (ctx_.opts.ir_meta ? " cold" : "") << "\n";
    }
    bool need_throw_arith = (need_idiv_ || need_irem_ || need_ldiv_ || need_lrem_) && !fn_decls_.count("mcjc_throw_arith");
    if (need_throw_arith) {
        out << "declare void @mcjc_throw_arith(ptr) noreturn" << (ctx_.opts.ir_meta ? " cold" : "") << "\n";
    }
    auto runtime_fn_nocapture_mask = [](std::string_view name) -> uint64_t {
        if (name.starts_with("llvm.")) return 0ULL;
        if (name == "mcjc_array_length" || name == "mcjc_instanceof" || name == "rt_Object_getClass" ||
            name == "mcjc_iaload" || name == "mcjc_laload" || name == "mcjc_faload" || name == "mcjc_daload" ||
            name == "mcjc_aaload" || name == "mcjc_baload" || name == "mcjc_caload" || name == "mcjc_saload" ||
            name == "mcjc_iastore" || name == "mcjc_lastore" || name == "mcjc_fastore" || name == "mcjc_dastore" ||
            name == "mcjc_aastore" || name == "mcjc_bastore" || name == "mcjc_castore" || name == "mcjc_sastore" ||
            name == "rt_String_length" || name == "rt_String_isEmpty" || name == "rt_String_charAt" ||
            name == "rt_String_codePointAt" || name == "rt_String_hashCode" ||
            name == "rt_String_indexOf_I" || name == "rt_String_indexOf_II" ||
            name == "rt_String_lastIndexOf_I" || name == "rt_String_lastIndexOf_II" ||
            name == "rt_String_toCharArray" || name == "rt_String_getBytes" ||
            name == "rt_String_valueOf_C_arr" || name == "rt_String_valueOf_C_arr_II" ||
            name == "rt_String_equals" || name == "rt_SB_length" || name == "rt_SB_toString" ||
            name == "rt_Objects_hash" || name == "rt_Arrays_hashCode_Obj" ||
            name == "rt_Arrays_sort_Obj" || name == "rt_Arrays_sort_Obj_range" ||
            name == "rt_Arrays_sort_Obj_Cmp" || name == "rt_Arrays_sort_Obj_range_Cmp") {
            return 0x1ULL;
        }
        if (name == "rt_String_equalsIgnoreCase" || name == "rt_String_compareTo" ||
            name == "rt_String_compareToIgnoreCase" || name == "rt_String_startsWith" ||
            name == "rt_String_startsWith_I" || name == "rt_String_endsWith" ||
            name == "rt_String_indexOf_S" || name == "rt_String_indexOf_SI" ||
            name == "rt_String_lastIndexOf_S" || name == "rt_String_lastIndexOf_SI" ||
            name == "rt_Paths_get" || name == "rt_Path_of" || name == "rt_Files_exists") {
            return 0x3ULL;
        }
        // StringBuilder append/insert return `this`, so only the copied source argument is nocapture.
        if (name == "rt_SB_append_S" || name == "rt_SB_append_C_arr" || name == "rt_SB_append_C_arr_II" ||
            name == "rt_String_format" || name == "rt_String_formatted" ||
            name == "rt_Collections_addAll") {
            return 0x2ULL;
        }
        if (name == "rt_SB_insert_I_S" || name == "rt_SB_insert_I_C_arr" || name == "rt_SB_insert_I_C_arr_II" ||
            name == "rt_String_format_L") {
            return 0x4ULL;
        }
        if (name == "rt_Class_getMethod" || name == "rt_Class_getDeclaredMethod") {
            return 0x6ULL;
        }
        return 0ULL;
    };
    auto is_nonnull_cached_factory = [](std::string_view name) -> bool {
        return name == "mcjc_str_literal" ||
               name == "mcjc_box_bool" || name == "mcjc_box_byte" || name == "mcjc_box_char" ||
               name == "mcjc_box_short" || name == "mcjc_box_int" || name == "mcjc_box_long" ||
               name == "mcjc_box_float" || name == "mcjc_box_double" ||
               name == "rt_Boolean_valueOf_Z" || name == "rt_Byte_valueOf_B" ||
               name == "rt_Short_valueOf_S" || name == "rt_Character_valueOf" ||
               name == "rt_Integer_valueOf_I" || name == "rt_Long_valueOf_J" ||
               name == "rt_Float_valueOf_F" || name == "rt_Double_valueOf_D" ||
               name == "rt_Optional_of" || name == "rt_Optional_ofNullable";
    };
    for (const auto& [name, fd] : fn_decls_) {
        if (defined_fns_.count(name)) continue;
        out << "declare ";
        // Only these helpers allocate a new object on every successful call.
        // Builtin factories may intern or cache their results (nonnull only, never noalias).
        if (ctx_.opts.ir_meta && (name == "mcjc_new_subobj" || name.starts_with("mcjc_new_obj_") ||
                                 name == "mcjc_new_prim_array" ||
                                 name == "mcjc_new_obj_array" || name == "mcjc_multianewarray")) {
            out << "noalias nonnull ";
            if (name.size() > 13 && name.starts_with("mcjc_new_obj_") &&
                std::isdigit(static_cast<unsigned char>(name[13]))) {
                bool all_digits = true;
                for (size_t k = 13; k < name.size(); ++k) {
                    if (!std::isdigit(static_cast<unsigned char>(name[k]))) { all_digits = false; break; }
                }
                if (all_digits) {
                    unsigned long nbytes = std::strtoul(name.c_str() + 13, nullptr, 10);
                    if (nbytes > 0) out << "dereferenceable(" << nbytes << ") ";
                }
            }
            ctx_.stats.alloc_returns.fetch_add(1, std::memory_order_relaxed);
        } else if (ctx_.opts.ir_meta && fd.ret_ty == "ptr" && is_nonnull_cached_factory(name)) {
            out << "nonnull ";
        }
        uint64_t nc_mask = 0ULL;
        if (ctx_.opts.ir_meta && !name.starts_with("llvm.")) {
            nc_mask = runtime_fn_nocapture_mask(name);
            if (nc_mask == 0ULL && ctx_.opts.escape_analysis && !ctx_.open_world) {
                nc_mask = ctx_.noescape_params_by_sym(name);
            }
        }
        out << fd.ret_ty << " @" << name << "(";
        if (nc_mask == 0ULL || fd.params_ty.empty()) {
            out << fd.params_ty;
        } else {
            size_t start = 0;
            size_t pi = 0;
            while (start <= fd.params_ty.size()) {
                size_t comma = fd.params_ty.find(',', start);
                std::string_view tok = (comma == std::string::npos)
                                           ? std::string_view(fd.params_ty).substr(start)
                                           : std::string_view(fd.params_ty).substr(start, comma - start);
                while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.front()))) tok.remove_prefix(1);
                while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.back()))) tok.remove_suffix(1);
                if (pi > 0) out << ", ";
                if (tok == "ptr" && pi < 64u && (nc_mask & (1ULL << pi))) {
                    out << "ptr nocapture";
                } else {
                    out << tok;
                }
                if (comma == std::string::npos) break;
                start = comma + 1;
                ++pi;
            }
        }
        if (fd.is_vararg) {
            if (!fd.params_ty.empty()) out << ", ";
            out << "...";
        }
        out << ")";
        if (ctx_.opts.ir_meta && (name.starts_with("mcjc_throw") || name == "mcjc_clinit_exec_slow"))
            out << " cold";
        if (fd.is_noreturn) out << " noreturn";
        if (fd.is_nounwind) out << " nounwind";
        out << "\n";
    }
    out << "\n";

    // Internal JVMS exact div/rem helpers (zero-UB on /0 and MIN_VALUE / -1)
    if (need_idiv_ || need_irem_ || need_ldiv_ || need_lrem_) {
        out << "@.str_div0 = private unnamed_addr constant [10 x i8] c\"/ by zero\\00\", align 1\n";
    }
    if (need_idiv_) {
        out << "define private i32 @__mcj_idiv(i32 %a, i32 %b) uwtable {\n"
            << "entry:\n"
            << "  %z = icmp eq i32 %b, 0\n"
            << "  br i1 %z, label %dz, label %chk" << cold_edge(true) << "\n"
            << "dz:\n"
            << "  call void @mcjc_throw_arith(ptr @.str_div0)\n"
            << "  unreachable\n"
            << "chk:\n"
            << "  %m1 = icmp eq i32 %b, -1\n"
            << "  %mn = icmp eq i32 %a, -2147483648\n"
            << "  %ov = and i1 %m1, %mn\n"
            << "  br i1 %ov, label %retmin, label %do\n"
            << "retmin:\n"
            << "  ret i32 -2147483648\n"
            << "do:\n"
            << "  %q = sdiv i32 %a, %b\n"
            << "  ret i32 %q\n"
            << "}\n\n";
    }
    if (need_irem_) {
        out << "define private i32 @__mcj_irem(i32 %a, i32 %b) uwtable {\n"
            << "entry:\n"
            << "  %z = icmp eq i32 %b, 0\n"
            << "  br i1 %z, label %dz, label %chk" << cold_edge(true) << "\n"
            << "dz:\n"
            << "  call void @mcjc_throw_arith(ptr @.str_div0)\n"
            << "  unreachable\n"
            << "chk:\n"
            << "  %m1 = icmp eq i32 %b, -1\n"
            << "  br i1 %m1, label %ret0, label %do\n"
            << "ret0:\n"
            << "  ret i32 0\n"
            << "do:\n"
            << "  %r = srem i32 %a, %b\n"
            << "  ret i32 %r\n"
            << "}\n\n";
    }
    if (need_ldiv_) {
        out << "define private i64 @__mcj_ldiv(i64 %a, i64 %b) uwtable {\n"
            << "entry:\n"
            << "  %z = icmp eq i64 %b, 0\n"
            << "  br i1 %z, label %dz, label %chk" << cold_edge(true) << "\n"
            << "dz:\n"
            << "  call void @mcjc_throw_arith(ptr @.str_div0)\n"
            << "  unreachable\n"
            << "chk:\n"
            << "  %m1 = icmp eq i64 %b, -1\n"
            << "  %mn = icmp eq i64 %a, -9223372036854775808\n"
            << "  %ov = and i1 %m1, %mn\n"
            << "  br i1 %ov, label %retmin, label %do\n"
            << "retmin:\n"
            << "  ret i64 -9223372036854775808\n"
            << "do:\n"
            << "  %q = sdiv i64 %a, %b\n"
            << "  ret i64 %q\n"
            << "}\n\n";
    }
    if (need_lrem_) {
        out << "define private i64 @__mcj_lrem(i64 %a, i64 %b) uwtable {\n"
            << "entry:\n"
            << "  %z = icmp eq i64 %b, 0\n"
            << "  br i1 %z, label %dz, label %chk" << cold_edge(true) << "\n"
            << "dz:\n"
            << "  call void @mcjc_throw_arith(ptr @.str_div0)\n"
            << "  unreachable\n"
            << "chk:\n"
            << "  %m1 = icmp eq i64 %b, -1\n"
            << "  br i1 %m1, label %ret0, label %do\n"
            << "ret0:\n"
            << "  ret i64 0\n"
            << "do:\n"
            << "  %r = srem i64 %a, %b\n"
            << "  ret i64 %r\n"
            << "}\n\n";
    }

    out << body_.str();
    if (ctx_.opts.ir_meta) {
        out << "\n!0 = !{!\"branch_weights\", i32 1, i32 2000}\n"
            << "!1 = !{!\"branch_weights\", i32 2000, i32 1}\n"
            << "!2 = !{}\n";
    }
    return out.str();
}

// ============================================================================
// Type Adaptation & Direct MethodHandle Calls (for IndyLambda / condy)
// ============================================================================

namespace {

constexpr uint32_t kDefaultOffObjKlass = 8; // offsetof(McjObj, klass) on LP64 targets
constexpr uint32_t kDefaultOffCiClsId = 0;  // offsetof(McjClassInfo, cls_id)

std::string emit_class_id_at(LlvmTuEmitter& em, uint32_t off_obj_klass, uint32_t off_ci_cls_id,
                             const std::string& obj) {
    auto kp = em.next_reg(), klass = em.next_reg(), cp = em.next_reg(), id = em.next_reg();
    em.body() << "  " << kp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off_obj_klass << "\n"
              << "  " << klass << " = load ptr, ptr " << kp << ", align 8\n"
              << "  " << cp << " = getelementptr inbounds i8, ptr " << klass << ", i64 " << off_ci_cls_id << "\n"
              << "  " << id << " = load i32, ptr " << cp << ", align 4" << em.immutable_load() << "\n";
    return id;
}

// User classes occupy a contiguous ID range. The matrix includes interfaces,
// but not arrays, runtime objects, generated lambdas, or annotation proxies.
// Such receivers must still take the general runtime path, not return false.
// When `cast` is true, `slot` is unused and `obj` is verified in place.
bool emit_class_test_at(LlvmTuEmitter& em, const AotContext& ctx,
                        uint32_t off_obj_klass, uint32_t off_ci_cls_id,
                        const std::string& name, const std::string& obj, const std::string& ci,
                        const std::string& slot, bool cast, const std::string& lp) {
    // A plugin's class IDs are assigned at registration, not by this TU.
    if (ctx.is_plugin()) return false;
    auto range = ctx.class_range(name);
    int32_t target = ctx.user_cid(name);
    bool builtin_jmod_iface = (name == "java/time/temporal/TemporalAccessor" ||
                               name == "java/time/temporal/Temporal" ||
                               name == "java/time/temporal/TemporalAdjuster" ||
                               name == "java/time/temporal/TemporalAmount" ||
                               name == "java/time/chrono/ChronoLocalDateTime");
    bool bitmap = !ctx.subtype_bits().empty() && target && !ctx.find_builtin_class(name) && !builtin_jmod_iface;
    if (!range.count && !bitmap) return false;
    auto suffix = std::to_string(em.next_tu_id());
    auto done = "type_done_" + suffix, test = "type_test_" + suffix;
    auto miss = "type_miss_" + suffix, in_range = "type_row_" + suffix;
    if (!cast) store_slot(em, slot, "I", "0");
    auto is_null = em.next_reg();
    em.body() << "  " << is_null << " = icmp eq ptr " << obj << ", null\n"
              << "  br i1 " << is_null << ", label %" << done << ", label %" << test << "\n"
              << test << ":\n";
    auto match = em.next_reg();
    if (range.count == 1 && !ci.empty()) {
        // Sealed leaf user class has a unique McjClassInfo; skip loading klass->cls_id.
        ctx.stats.intervals.fetch_add(1, std::memory_order_relaxed);
        auto kp = em.next_reg(), klass = em.next_reg();
        em.body() << "  " << kp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off_obj_klass << "\n"
                  << "  " << klass << " = load ptr, ptr " << kp << ", align 8\n"
                  << "  " << match << " = icmp eq ptr " << klass << ", " << ci << "\n";
    } else if (range.count) {
        // Preorder intervals are cheaper for classes and cover both bounds
        // with one unsigned comparison. Interfaces have no such interval.
        auto id = emit_class_id_at(em, off_obj_klass, off_ci_cls_id, obj);
        auto offset = em.next_reg();
        ctx.stats.intervals.fetch_add(1, std::memory_order_relaxed);
        em.body() << "  " << offset << " = sub i32 " << id << ", " << range.first << "\n"
                  << "  " << match << " = icmp ult i32 " << offset << ", " << range.count << "\n";
    } else {
        auto id = emit_class_id_at(em, off_obj_klass, off_ci_cls_id, obj);
        auto offset = em.next_reg();
        ctx.stats.bitmap_sites.fetch_add(1, std::memory_order_relaxed);
        size_t col = target - AotContext::first_user_cid;
        auto bound = em.next_reg(), row = em.next_reg(), index = em.next_reg();
        auto ptr = em.next_reg(), byte = em.next_reg(), bit = em.next_reg();
        em.decl_global("mcj_subtypes", "[" + std::to_string(ctx.subtype_bits().size()) + " x i8]", true);
        em.body() << "  " << offset << " = sub i32 " << id << ", " << AotContext::first_user_cid << "\n"
                  << "  " << bound << " = icmp ult i32 " << offset << ", " << ctx.topo_order().size() << "\n"
                  << "  br i1 " << bound << ", label %" << in_range << ", label %" << miss << "\n"
                  << in_range << ":\n"
                  << "  " << row << " = mul i32 " << offset << ", " << ctx.subtype_stride() << "\n"
                  << "  " << index << " = add i32 " << row << ", " << col / 8 << "\n"
                  << "  " << ptr << " = getelementptr inbounds i8, ptr @mcj_subtypes, i32 " << index << "\n"
                  << "  " << byte << " = load i8, ptr " << ptr << ", align 1" << em.immutable_load() << "\n"
                  << "  " << bit << " = and i8 " << byte << ", " << (1u << (col % 8)) << "\n"
                  << "  " << match << " = icmp ne i8 " << bit << ", 0\n";
    }
    if (cast) {
        // In a sealed world, a nonempty preorder interval covers every possible
        // subtype of `name`, so a non-null miss always throws ClassCastException.
        const bool exact_miss = !ctx.open_world && range.count > 0;
        em.body() << "  br i1 " << match << ", label %" << done << ", label %" << miss
                  << em.cold_edge(false) << "\n" << miss << ":\n";
        em.decl_fn("mcjc_checkcast", "ptr", "ptr, ptr");
        llvm_emit_call(em, "ptr", "mcjc_checkcast", "ptr " + obj + ", ptr " + ci, lp, exact_miss, false);
        if (!exact_miss) em.body() << "  br label %" << done << "\n";
        em.body() << done << ":\n";
        return true;
    } else {
        auto result = em.next_reg();
        em.body() << "  " << result << " = zext i1 " << match << " to i32\n";
        store_slot(em, slot, "I", result);
        if (!range.count) {
            em.body() << "  br label %" << done << "\n" << miss << ":\n";
            em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr", false, false, true);
            store_slot(em, slot, "I",
                       llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr " + obj + ", ptr " + ci, lp, false, true));
        }
    }
    em.body() << "  br label %" << done << "\n" << done << ":\n";
    return true;
}

// Verified positive-only MCJ_CID_* bitsets for common builtin interfaces
// (matching McjBuiltinCid in src/native/runtime/mcj_rt.h). Misses still fall
// back to mcjc_checkcast / mcjc_instanceof for user subclasses or mismatches.
bool builtin_iface_cid_set(std::string_view cn, int32_t& base_out, uint64_t& mask_out,
                           int32_t& extra1_out, int32_t& extra2_out) {
    constexpr auto b = [](int32_t cid, int32_t base) -> uint64_t {
        return uint64_t{1} << static_cast<unsigned>(cid - base);
    };
    extra1_out = -1;
    extra2_out = -1;
    if (cn == "java/util/Set") {
        base_out = 222;
        mask_out = b(222, 222) | b(223, 222) | b(224, 222) |
                   b(253, 222) | b(254, 222) | b(255, 222);
        extra1_out = 421; // MCJ_CID_ENUM_SET
        extra2_out = 557; // MCJ_CID_CHM_KEY_SET_VIEW
        return true;
    }
    if (cn == "java/util/List") {
        base_out = 221;
        mask_out = b(221, 221) | b(240, 221) | b(241, 221) | b(243, 221) | b(244, 221);
        return true;
    }
    if (cn == "java/util/Map") {
        base_out = 227;
        mask_out = b(227, 227) | b(228, 227) | b(229, 227) |
                   b(246, 227) | b(247, 227) | b(248, 227) | b(249, 227) |
                   b(250, 227) | b(251, 227) | b(252, 227);
        extra1_out = 367; // MCJ_CID_CONCURRENT_HASHMAP
        extra2_out = 453; // MCJ_CID_ENUM_MAP
        return true;
    }
    if (cn == "java/util/Collection") {
        base_out = 220;
        mask_out = b(220, 220) | b(221, 220) | b(222, 220) | b(223, 220) |
                   b(224, 220) | b(225, 220) | b(226, 220) |
                   b(240, 220) | b(241, 220) | b(242, 220) | b(243, 220) |
                   b(244, 220) | b(245, 220) | b(253, 220) | b(254, 220) | b(255, 220);
        extra1_out = 421; // MCJ_CID_ENUM_SET
        extra2_out = 557; // MCJ_CID_CHM_KEY_SET_VIEW
        return true;
    }
    if (cn == "java/util/Map$Entry") {
        base_out = 230;
        mask_out = b(230, 230) | b(256, 230);
        extra1_out = 550; // MCJ_CID_SIMPLE_IMMUTABLE_ENTRY
        return true;
    }
    return false;
}

std::string emit_cid_set_match(LlvmTuEmitter& em, const std::string& cid,
                               int32_t base, uint64_t mask, int32_t extra1, int32_t extra2) {
    std::string off = em.next_reg(), in_r = em.next_reg(), sh32 = em.next_reg();
    std::string sh64 = em.next_reg(), shifted = em.next_reg(), bit = em.next_reg(), hit = em.next_reg();
    em.body() << "  " << off << " = sub i32 " << cid << ", " << base << "\n"
              << "  " << in_r << " = icmp ult i32 " << off << ", 64\n"
              << "  " << sh32 << " = and i32 " << off << ", 63\n"
              << "  " << sh64 << " = zext i32 " << sh32 << " to i64\n"
              << "  " << shifted << " = lshr i64 " << mask << ", " << sh64 << "\n"
              << "  " << bit << " = trunc i64 " << shifted << " to i1\n"
              << "  " << hit << " = select i1 " << in_r << ", i1 " << bit << ", i1 false\n";
    if (extra1 >= 0) {
        std::string e1 = em.next_reg(), h1 = em.next_reg();
        em.body() << "  " << e1 << " = icmp eq i32 " << cid << ", " << extra1 << "\n"
                  << "  " << h1 << " = or i1 " << hit << ", " << e1 << "\n";
        hit = h1;
    }
    if (extra2 >= 0) {
        std::string e2 = em.next_reg(), h2 = em.next_reg();
        em.body() << "  " << e2 << " = icmp eq i32 " << cid << ", " << extra2 << "\n"
                  << "  " << h2 << " = or i1 " << hit << ", " << e2 << "\n";
        hit = h2;
    }
    return hit;
}

// Inline 1-D object-array checkcast/instanceof using obj->klass->component_type
// so mcjc_array_class stays off the hot path (and Object[] matches all ref arrays).
bool emit_array_class_test_at(LlvmTuEmitter& em, const AotContext& ctx,
                              uint32_t off_obj_klass, const std::string& cn,
                              const std::string& obj, const std::string& slot,
                              bool cast, const std::string& lp) {
    if (ctx.is_plugin() || cn.size() < 4 || cn[0] != '[' || cn[1] != 'L' || cn.back() != ';') return false;
    if (cn == "[Ljava/lang/String;") return false; // handled via single-load MCJ_CLS_ARR_STRING
    std::string elem = cn.substr(2, cn.size() - 3);
    std::string elem_sym = llvm_direct_ci_sym(ctx, elem);
    if (elem_sym.empty()) return false;
    std::string id = std::to_string(em.next_tu_id());
    std::string bb_chk = "act_chk_" + id, bb_miss = "act_miss_" + id, bb_done = "act_done_" + id;
    if (!cast) store_slot(em, slot, "I", "0");
    std::string is_null = em.next_reg();
    em.body() << "  " << is_null << " = icmp eq ptr " << obj << ", null\n"
              << "  br i1 " << is_null << ", label %" << bb_done << ", label %" << bb_chk << "\n"
              << bb_chk << ":\n";
    std::string kp = em.next_reg(), klass = em.next_reg(), cp = em.next_reg(), comp = em.next_reg();
    em.body() << "  " << kp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off_obj_klass << "\n"
              << "  " << klass << " = load ptr, ptr " << kp << ", align 8\n"
              << "  " << cp << " = getelementptr inbounds %McjClassInfo, ptr " << klass << ", i32 0, i32 7\n"
              << "  " << comp << " = load ptr, ptr " << cp << ", align 8" << em.immutable_load() << "\n";
    if (elem == "java/lang/Object") {
        std::string bb_pk = "act_pk_" + id;
        std::string has_comp = em.next_reg(), pkp = em.next_reg(), pk = em.next_reg(), is_ref = em.next_reg();
        em.body() << "  " << has_comp << " = icmp ne ptr " << comp << ", null\n"
                  << "  br i1 " << has_comp << ", label %" << bb_pk << ", label %" << (cast ? bb_miss : bb_done) << "\n"
                  << bb_pk << ":\n"
                  << "  " << pkp << " = getelementptr inbounds %McjClassInfo, ptr " << comp << ", i32 0, i32 10\n"
                  << "  " << pk << " = load i8, ptr " << pkp << ", align 1" << em.immutable_load() << "\n"
                  << "  " << is_ref << " = icmp eq i8 " << pk << ", 0\n";
        if (cast) {
            em.body() << "  br i1 " << is_ref << ", label %" << bb_done << ", label %" << bb_miss
                      << em.cold_edge(false) << "\n" << bb_miss << ":\n";
            std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
            em.decl_fn("mcjc_checkcast", "ptr", "ptr, ptr");
            llvm_emit_call(em, "ptr", "mcjc_checkcast", "ptr " + obj + ", ptr " + ci, lp, true, false);
            em.body() << bb_done << ":\n";
        } else {
            std::string r = em.next_reg();
            em.body() << "  " << r << " = zext i1 " << is_ref << " to i32\n";
            store_slot(em, slot, "I", r);
            em.body() << "  br label %" << bb_done << "\n" << bb_done << ":\n";
        }
        return true;
    }
    em.decl_global(elem_sym, "%McjClassInfo", !ctx.find_class(elem));
    std::string eq = em.next_reg();
    em.body() << "  " << eq << " = icmp eq ptr " << comp << ", @" << elem_sym << "\n";
    const bool exact = (!ctx.open_world && ctx.class_range(elem).count == 1) ||
                       ctx.is_final_builtin_class(elem);
    if (cast) {
        em.body() << "  br i1 " << eq << ", label %" << bb_done << ", label %" << bb_miss
                  << em.cold_edge(false) << "\n" << bb_miss << ":\n";
        std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
        em.decl_fn("mcjc_checkcast", "ptr", "ptr, ptr");
        llvm_emit_call(em, "ptr", "mcjc_checkcast", "ptr " + obj + ", ptr " + ci, lp, exact, false);
        if (!exact) em.body() << "  br label %" << bb_done << "\n";
        em.body() << bb_done << ":\n";
        return true;
    } else {
        if (exact) {
            std::string r = em.next_reg();
            em.body() << "  " << r << " = zext i1 " << eq << " to i32\n";
            store_slot(em, slot, "I", r);
        } else {
            store_slot(em, slot, "I", "1");
            em.body() << "  br i1 " << eq << ", label %" << bb_done << ", label %" << bb_miss << "\n"
                      << bb_miss << ":\n";
            std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
            em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr", false, false, true);
            store_slot(em, slot, "I",
                       llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr " + obj + ", ptr " + ci, lp, false, true));
        }
    }
    em.body() << "  br label %" << bb_done << "\n" << bb_done << ":\n";
    return true;
}

// Inline null / exact-class (or builtin-interface CID-bitset) checkcast fast path;
// mcjc_checkcast returns obj unchanged on success.
void emit_direct_checkcast(LlvmTuEmitter& em, const AotContext& ctx,
                           uint32_t off_obj_klass, uint32_t off_ci_cls_id,
                           const std::string& cn, const std::string& obj,
                           const std::string& ci, const std::string& lp) {
    std::string id = std::to_string(em.next_tu_id());
    std::string bb_chk = "cc_chk_" + id, bb_miss = "cc_miss_" + id, bb_done = "cc_done_" + id;
    std::string is_null = em.next_reg();
    em.body() << "  " << is_null << " = icmp eq ptr " << obj << ", null\n"
              << "  br i1 " << is_null << ", label %" << bb_done << ", label %" << bb_chk << "\n"
              << bb_chk << ":\n";
    const bool is_final = ctx.is_final_builtin_class(cn) || (cn.size() == 2 && cn[0] == '[') ||
                          cn == "[Ljava/lang/String;";
    int32_t base = 0, extra1 = -1, extra2 = -1;
    uint64_t mask = 0;
    bool used_bitset = false;
    if (!is_final && !ctx.is_plugin() && builtin_iface_cid_set(cn, base, mask, extra1, extra2)) {
        used_bitset = true;
        std::string cid = emit_class_id_at(em, off_obj_klass, off_ci_cls_id, obj);
        std::string hit = emit_cid_set_match(em, cid, base, mask, extra1, extra2);
        em.body() << "  br i1 " << hit << ", label %" << bb_done << ", label %" << bb_miss << "\n"
                  << bb_miss << ":\n";
    } else {
        std::string kp = em.next_reg(), klass = em.next_reg(), eq = em.next_reg();
        em.body() << "  " << kp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off_obj_klass << "\n"
                  << "  " << klass << " = load ptr, ptr " << kp << ", align 8\n"
                  << "  " << eq << " = icmp eq ptr " << klass << ", " << ci << "\n"
                  << "  br i1 " << eq << ", label %" << bb_done << ", label %" << bb_miss
                  << em.cold_edge(false) << "\n"
                  << bb_miss << ":\n";
    }
    const bool exact_miss = !used_bitset && !ctx.is_plugin() && !ctx.open_world && is_final;
    em.decl_fn("mcjc_checkcast", "ptr", "ptr, ptr");
    llvm_emit_call(em, "ptr", "mcjc_checkcast", "ptr " + obj + ", ptr " + ci, lp, exact_miss, false);
    if (!exact_miss) em.body() << "  br label %" << bb_done << "\n";
    em.body() << bb_done << ":\n";
}

void emit_direct_instanceof(LlvmTuEmitter& em, const AotContext& ctx,
                            uint32_t off_obj_klass, uint32_t off_ci_cls_id,
                            const std::string& cn, const std::string& obj,
                            const std::string& ci, const std::string& slot,
                            const std::string& lp) {
    if (cn == "java/lang/Object") {
        std::string nn = em.next_reg(), r = em.next_reg();
        em.body() << "  " << nn << " = icmp ne ptr " << obj << ", null\n"
                  << "  " << r << " = zext i1 " << nn << " to i32\n";
        store_slot(em, slot, "I", r);
        return;
    }
    const bool is_final = ctx.is_final_builtin_class(cn) || (cn.size() == 2 && cn[0] == '[') ||
                          cn == "[Ljava/lang/String;";
    std::string id = std::to_string(em.next_tu_id());
    std::string bb_chk = "iof_chk_" + id, bb_done = "iof_done_" + id;
    store_slot(em, slot, "I", "0");
    std::string is_null = em.next_reg();
    em.body() << "  " << is_null << " = icmp eq ptr " << obj << ", null\n"
              << "  br i1 " << is_null << ", label %" << bb_done << ", label %" << bb_chk << "\n"
              << bb_chk << ":\n";
    int32_t base = 0, extra1 = -1, extra2 = -1;
    uint64_t mask = 0;
    if (!is_final && !ctx.is_plugin() && builtin_iface_cid_set(cn, base, mask, extra1, extra2)) {
        std::string cid = emit_class_id_at(em, off_obj_klass, off_ci_cls_id, obj);
        std::string hit = emit_cid_set_match(em, cid, base, mask, extra1, extra2);
        std::string bb_miss = "iof_miss_" + id;
        store_slot(em, slot, "I", "1");
        em.body() << "  br i1 " << hit << ", label %" << bb_done << ", label %" << bb_miss << "\n"
                  << bb_miss << ":\n";
        em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr", false, false, true);
        store_slot(em, slot, "I",
                   llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr " + obj + ", ptr " + ci, lp, false, true));
        em.body() << "  br label %" << bb_done << "\n"
                  << bb_done << ":\n";
        return;
    }
    std::string kp = em.next_reg(), klass = em.next_reg(), eq = em.next_reg();
    em.body() << "  " << kp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off_obj_klass << "\n"
              << "  " << klass << " = load ptr, ptr " << kp << ", align 8\n"
              << "  " << eq << " = icmp eq ptr " << klass << ", " << ci << "\n";
    if (is_final) {
        std::string r = em.next_reg();
        em.body() << "  " << r << " = zext i1 " << eq << " to i32\n";
        store_slot(em, slot, "I", r);
    } else {
        std::string bb_miss = "iof_miss_" + id;
        store_slot(em, slot, "I", "1");
        em.body() << "  br i1 " << eq << ", label %" << bb_done << ", label %" << bb_miss << "\n"
                  << bb_miss << ":\n";
        em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr", false, false, true);
        store_slot(em, slot, "I",
                   llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr " + obj + ", ptr " + ci, lp, false, true));
    }
    em.body() << "  br label %" << bb_done << "\n"
              << bb_done << ":\n";
}

} // namespace

std::string llvm_emit_type_adapt(LlvmTuEmitter& em, const AotContext& ctx,
                                 const std::string& val_reg,
                                 const std::string& from_desc,
                                 const std::string& to_desc,
                                 const std::string& unwind_lpad) {
    if (from_desc == to_desc || to_desc == "V") return val_reg;
    bool from_prim = is_primitive_desc(from_desc);
    bool to_prim = is_primitive_desc(to_desc);

    if (from_prim && !to_prim) {
        std::string fn;
        std::string ty = llvm_type_for_desc(from_desc);
        if (from_desc == "I") fn = "mcjc_box_int";
        else if (from_desc == "J") fn = "mcjc_box_long";
        else if (from_desc == "F") fn = "mcjc_box_float";
        else if (from_desc == "D") fn = "mcjc_box_double";
        else if (from_desc == "Z") fn = "mcjc_box_bool";
        else if (from_desc == "B") fn = "mcjc_box_byte";
        else if (from_desc == "S") fn = "mcjc_box_short";
        else if (from_desc == "C") fn = "mcjc_box_char";
        else return val_reg;
        em.decl_fn(fn, "ptr", ty);
        return llvm_emit_call(em, "ptr", fn, ty + " " + val_reg, unwind_lpad);
    }
    if (!from_prim && to_prim) {
        std::string fn;
        std::string ty = llvm_type_for_desc(to_desc);
        if (to_desc == "I") fn = "mcjc_unbox_int";
        else if (to_desc == "J") fn = "mcjc_unbox_long";
        else if (to_desc == "F") fn = "mcjc_unbox_float";
        else if (to_desc == "D") fn = "mcjc_unbox_double";
        else if (to_desc == "Z") fn = "mcjc_unbox_bool";
        else if (to_desc == "B") fn = "mcjc_unbox_byte";
        else if (to_desc == "S") fn = "mcjc_unbox_short";
        else if (to_desc == "C") fn = "mcjc_unbox_char";
        else return val_reg;
        em.decl_fn(fn, ty, "ptr");
        return llvm_emit_call(em, ty, fn, "ptr " + val_reg, unwind_lpad);
    }
    if (from_prim && to_prim) {
        std::string ft = llvm_type_for_desc(from_desc);
        std::string tt = llvm_type_for_desc(to_desc);
        if (ft == tt) {
            if (to_desc == "B") {
                std::string t1 = em.next_reg(), t2 = em.next_reg();
                em.body() << "  " << t1 << " = trunc i32 " << val_reg << " to i8\n"
                          << "  " << t2 << " = sext i8 " << t1 << " to i32\n";
                return t2;
            }
            if (to_desc == "S") {
                std::string t1 = em.next_reg(), t2 = em.next_reg();
                em.body() << "  " << t1 << " = trunc i32 " << val_reg << " to i16\n"
                          << "  " << t2 << " = sext i16 " << t1 << " to i32\n";
                return t2;
            }
            if (to_desc == "C") {
                std::string t1 = em.next_reg();
                em.body() << "  " << t1 << " = and i32 " << val_reg << ", 65535\n";
                return t1;
            }
            if (to_desc == "Z") {
                std::string c = em.next_reg(), r = em.next_reg();
                em.body() << "  " << c << " = icmp ne i32 " << val_reg << ", 0\n"
                          << "  " << r << " = zext i1 " << c << " to i32\n";
                return r;
            }
            return val_reg;
        }
        std::string r = em.next_reg();
        if (ft == "i32" && tt == "i64") em.body() << "  " << r << " = sext i32 " << val_reg << " to i64\n";
        else if (ft == "i32" && tt == "float") em.body() << "  " << r << " = sitofp i32 " << val_reg << " to float\n";
        else if (ft == "i32" && tt == "double") em.body() << "  " << r << " = sitofp i32 " << val_reg << " to double\n";
        else if (ft == "i64" && tt == "i32") em.body() << "  " << r << " = trunc i64 " << val_reg << " to i32\n";
        else if (ft == "i64" && tt == "float") em.body() << "  " << r << " = sitofp i64 " << val_reg << " to float\n";
        else if (ft == "i64" && tt == "double") em.body() << "  " << r << " = sitofp i64 " << val_reg << " to double\n";
        else if (ft == "float" && tt == "double") em.body() << "  " << r << " = fpext float " << val_reg << " to double\n";
        else if (ft == "double" && tt == "float") em.body() << "  " << r << " = fptrunc double " << val_reg << " to float\n";
        else if (ft == "float" && tt == "i32") {
            em.decl_fn("llvm.fptosi.sat.i32.f32", "i32", "float", false, false, true);
            em.body() << "  " << r << " = call i32 @llvm.fptosi.sat.i32.f32(float " << val_reg << ")\n";
        } else if (ft == "float" && tt == "i64") {
            em.decl_fn("llvm.fptosi.sat.i64.f32", "i64", "float", false, false, true);
            em.body() << "  " << r << " = call i64 @llvm.fptosi.sat.i64.f32(float " << val_reg << ")\n";
        } else if (ft == "double" && tt == "i32") {
            em.decl_fn("llvm.fptosi.sat.i32.f64", "i32", "double", false, false, true);
            em.body() << "  " << r << " = call i32 @llvm.fptosi.sat.i32.f64(double " << val_reg << ")\n";
        } else if (ft == "double" && tt == "i64") {
            em.decl_fn("llvm.fptosi.sat.i64.f64", "i64", "double", false, false, true);
            em.body() << "  " << r << " = call i64 @llvm.fptosi.sat.i64.f64(double " << val_reg << ")\n";
        } else {
            return val_reg;
        }
        return r;
    }

    // Reference -> Reference
    if (to_desc == "Ljava/lang/Object;") return val_reg;
    std::string target = desc_to_internal_type(to_desc);
    if (ctx.opts.inline_fast_ops && !ctx.open_world &&
        emit_array_class_test_at(em, ctx, kDefaultOffObjKlass, target, val_reg, "", true, unwind_lpad)) {
        ctx.stats.inline_casts.fetch_add(1, std::memory_order_relaxed);
        return val_reg;
    }
    if (ctx.opts.inline_fast_ops && !ctx.open_world && !llvm_direct_ci_sym(ctx, target).empty()) {
        std::string from_cls = desc_to_internal_type(from_desc);
        if (!from_cls.empty() && from_cls[0] != '[' &&
            (ctx.is_subclass_of(from_cls, target) || ctx.is_subinterface_of(from_cls, target) ||
             ctx.class_has_superiface(from_cls, target))) {
            ctx.stats.inline_casts.fetch_add(1, std::memory_order_relaxed);
            return val_reg;
        }
        std::string ci = llvm_emit_ci_ptr(em, ctx, target, unwind_lpad);
        ctx.stats.inline_casts.fetch_add(1, std::memory_order_relaxed);
        if (!emit_class_test_at(em, ctx, kDefaultOffObjKlass, kDefaultOffCiClsId,
                                target, val_reg, ci, "", true, unwind_lpad)) {
            emit_direct_checkcast(em, ctx, kDefaultOffObjKlass, kDefaultOffCiClsId,
                                  target, val_reg, ci, unwind_lpad);
        }
        return val_reg;
    }
    std::string ci = llvm_emit_ci_ptr(em, ctx, target, unwind_lpad);
    em.decl_fn("mcjc_checkcast", "ptr", "ptr, ptr");
    return llvm_emit_call(em, "ptr", "mcjc_checkcast", "ptr " + val_reg + ", ptr " + ci, unwind_lpad);
}

std::string llvm_emit_direct_mh_call(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                                     uint8_t ref_kind, const std::string& owner,
                                     const std::string& name, const std::string& desc,
                                     const std::vector<std::string>& arg_regs,
                                     const std::string& res_desc,
                                     const std::string& unwind_lpad) {
    auto mp = parse_method_param_descs(desc);
    std::string ret = parse_method_return_desc(desc);
    std::string ret_ty = llvm_type_for_desc(ret);
    bool is_static = (ref_kind == 6);
    bool is_ctor = (ref_kind == 8);

    if (ctx.allow_unsupported_define_class && ctx.is_forbidden_api(owner, name, desc)) {
        emit_throw_unsupported_op(em, "Unsupported dynamic classloading API in AOT mode: " +
                                          slash_to_dot(owner) + "." + name + desc, unwind_lpad);
        em.body() << "dead_uoe_" << em.next_tu_id() << ":\n";
        return res_desc == "V" ? "" : llvm_zero_for_desc(res_desc);
    }

    if (const char* loader = aot_jni_loader(owner, name, desc);
        loader && is_static == (owner == "java/lang/System") && arg_regs.size() == (is_static ? 1u : 2u)) {
        if (!is_static) emit_null_check(em, arg_regs.front(), "Null Runtime", unwind_lpad);
        em.decl_fn(loader, "void", "ptr");
        return llvm_emit_call(em, "void", loader, "ptr " + arg_regs.back(), unwind_lpad);
    }

    auto build_args = [&](const std::string& first_recv, size_t start_idx) {
        std::string s;
        bool first = true;
        if (!first_recv.empty()) {
            s = "ptr " + first_recv;
            first = false;
        }
        for (size_t i = 0; i < mp.size() && (start_idx + i) < arg_regs.size(); ++i) {
            if (!first) s += ", ";
            s += llvm_type_for_desc(mp[i]) + " " + arg_regs[start_idx + i];
            first = false;
        }
        return s;
    };

    if (is_ctor) {
        std::string obj_reg;
        if (const auto* cl = lay.find_class_layout(owner)) {
            emit_clinit_if_needed(em, ctx, owner, unwind_lpad);
            std::string ci = llvm_emit_ci_ptr(em, ctx, owner, unwind_lpad);
            obj_reg = emit_new_subobj_call(em, ctx, lay, ci, cl->base_kind, cl->total_size, unwind_lpad);
        } else if (const auto* bc = ctx.find_builtin_class(owner); bc && !bc->alloc_fn.empty()) {
            em.decl_fn(bc->alloc_fn, "ptr", "");
            obj_reg = llvm_emit_call(em, "ptr", bc->alloc_fn, "", unwind_lpad);
        } else {
            std::string ci = llvm_emit_ci_ptr(em, ctx, owner, unwind_lpad);
            obj_reg = emit_new_subobj_call(em, ctx, lay, ci, MCJ_BK_OBJ, lay.target().base_user_offset[MCJ_BK_OBJ], unwind_lpad);
        }
        if (const ParsedClass* impl = ctx.find_class(owner)) {
            bool has_init = false;
            for (const auto& m : impl->methods) {
                if (m.name == "<init>" && m.descriptor == desc && m.has_code) { has_init = true; break; }
            }
            if (has_init) {
                std::string fn = aot_fn_name(owner, "<init>", desc);
                em.decl_fn(fn, "void", llvm_params_sig(mp, true));
                llvm_emit_call(em, "void", fn, build_args(obj_reg, 0), unwind_lpad);
            } else {
                std::string ms = em.intern_cstr(owner + ".<init>" + desc);
                em.decl_fn("mcjc_throw_no_such_method", "void", "ptr", false, true, false);
                llvm_emit_call(em, "void", "mcjc_throw_no_such_method", "ptr " + ms, unwind_lpad, true, false);
                return "";
            }
        } else if (const auto* bm = ctx.find_builtin_method(owner, "<init>", desc, false, true)) {
            em.decl_fn(bm->cpp_fn, "void", llvm_params_sig(mp, true));
            llvm_emit_call(em, "void", bm->cpp_fn, build_args(obj_reg, 0), unwind_lpad);
        } else {
            std::string ms = em.intern_cstr(owner + ".<init>" + desc);
            em.decl_fn("mcjc_throw_no_such_method", "void", "ptr", false, true, false);
            llvm_emit_call(em, "void", "mcjc_throw_no_such_method", "ptr " + ms, unwind_lpad, true, false);
            return "";
        }
        if (res_desc != "V") {
            return llvm_emit_type_adapt(em, ctx, obj_reg, "L" + owner + ";", res_desc, unwind_lpad);
        }
        return "";
    }

    auto finish_ret = [&](const std::string& raw) -> std::string {
        if (res_desc == "V") return "";
        return llvm_emit_type_adapt(em, ctx, raw, ret, res_desc, unwind_lpad);
    };

    if (is_static) {
        if (const ParsedClass* impl = ctx.resolve_static_impl(owner, name, desc)) {
            emit_clinit_if_needed(em, ctx, impl->name, unwind_lpad);
            std::string fn = aot_fn_name(impl->name, name, desc);
            bool nw = is_compiled_method_nothrow(ctx, *impl, name, desc);
            em.decl_fn(fn, ret_ty, llvm_params_sig(mp, false), false, false, nw);
            return finish_ret(llvm_emit_call(em, ret_ty, fn, build_args("", 0), unwind_lpad, false, nw));
        }
        if (const auto* bm = ctx.find_builtin_method(owner, name, desc, true, false)) {
            em.decl_fn(bm->cpp_fn, ret_ty, llvm_params_sig(mp, false));
            return finish_ret(llvm_emit_call(em, ret_ty, bm->cpp_fn, build_args("", 0), unwind_lpad));
        }
        std::string ms = em.intern_cstr(owner + "." + name + desc);
        em.decl_fn("mcjc_throw_no_such_method", "void", "ptr", false, true, false);
        llvm_emit_call(em, "void", "mcjc_throw_no_such_method", "ptr " + ms, unwind_lpad, true, false);
        return res_desc == "V" ? "" : llvm_zero_for_desc(res_desc);
    }

    if (arg_regs.empty()) {
        std::string ms = em.intern_cstr("Missing receiver in MethodHandle");
        em.decl_fn("mcjc_throw_npe", "void", "ptr", false, true, false);
        llvm_emit_call(em, "void", "mcjc_throw_npe", "ptr " + ms, unwind_lpad, true, false);
        return res_desc == "V" ? "" : llvm_zero_for_desc(res_desc);
    }
    const std::string& recv = arg_regs[0];
    if (ref_kind == 7 || ctx.find_private_method_owner(owner, name, desc)) {
        const ParsedClass* impl = ctx.find_private_method_owner(owner, name, desc);
        if (!impl && ctx.find_class(owner)) impl = ctx.resolve_virtual_impl(owner, owner, name, desc);
        if (impl) {
            emit_null_check(em, recv, "Null receiver", unwind_lpad);
            std::string fn = aot_fn_name(impl->name, name, desc);
            em.decl_fn(fn, ret_ty, llvm_params_sig(mp, true));
            return finish_ret(llvm_emit_call(em, ret_ty, fn, build_args(recv, 1), unwind_lpad));
        }
        if (const auto* bm = ctx.find_builtin_method(owner, name, desc, false, false)) {
            emit_null_check(em, recv, "Null receiver", unwind_lpad);
            em.decl_fn(bm->cpp_fn, ret_ty, llvm_params_sig(mp, true));
            return finish_ret(llvm_emit_call(em, ret_ty, bm->cpp_fn, build_args(recv, 1), unwind_lpad));
        }
    }

    if (ctx.opts.devirt && !ctx.is_final_builtin_class(owner)) {
        if (auto targets = ctx.virtual_targets(owner, name, desc); targets.primary) {
            emit_null_check(em, recv, "Null receiver", unwind_lpad);
            auto args = build_args(recv, 1);
            auto param_sig = llvm_params_sig(mp, true);
            (targets.secondary ? ctx.stats.bimorphic : ctx.stats.direct).fetch_add(1, std::memory_order_relaxed);
            auto call_impl = [&](const ParsedClass* impl) -> std::string {
                std::string fn = aot_fn_name(impl->name, name, desc);
                bool nw = is_compiled_method_nothrow(ctx, *impl, name, desc);
                em.decl_fn(fn, ret_ty, param_sig, false, false, nw);
                return llvm_emit_call(em, ret_ty, fn, args, unwind_lpad, false, nw);
            };
            if (!targets.guard_cid && !targets.secondary) {
                return finish_ret(call_impl(targets.primary));
            }
            auto cid = emit_class_id_at(em, lay.target().off_obj_klass, lay.target().off_ci_cls_id, recv);
            auto match = em.next_reg();
            auto id = std::to_string(em.next_tu_id());
            std::string p_bb = "mh_p_" + id, pe_bb = "mh_pe_" + id;
            std::string a_bb = "mh_a_" + id, ae_bb = "mh_ae_" + id, j_bb = "mh_j_" + id;
            if (targets.guard_cid) {
                em.body() << "  " << match << " = icmp eq i32 " << cid << ", " << targets.guard_cid << "\n"
                          << "  br i1 " << match << ", label %" << p_bb << ", label %" << a_bb
                          << em.cold_edge(false) << "\n";
            } else if (targets.secondary_count <= 1) {
                em.body() << "  " << match << " = icmp eq i32 " << cid << ", " << targets.secondary_cid << "\n"
                          << "  br i1 " << match << ", label %" << a_bb << ", label %" << p_bb << "\n";
            } else {
                auto off = em.next_reg();
                em.body() << "  " << off << " = sub i32 " << cid << ", " << targets.secondary_cid << "\n"
                          << "  " << match << " = icmp ult i32 " << off << ", " << targets.secondary_count << "\n"
                          << "  br i1 " << match << ", label %" << a_bb << ", label %" << p_bb << "\n";
            }
            em.body() << p_bb << ":\n";
            std::string vp = call_impl(targets.primary);
            em.body() << "  br label %" << pe_bb << "\n" << pe_bb << ":\n  br label %" << j_bb << "\n"
                      << a_bb << ":\n";
            std::string va;
            if (targets.guard_cid) {
                std::string scope = ctx.resolve_declared_pkg_private_owner(owner, name, desc);
                auto vd = aot_vdisp_name(scope, name, desc);
                em.decl_fn(vd, ret_ty, param_sig);
                bool nt = g_force_notail || ctx.is_guarded_vdisp(scope, name, desc);
                NotailCallScope nt_scope(nt);
                if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
                va = llvm_emit_call(em, ret_ty, vd, args, unwind_lpad);
            } else {
                va = call_impl(targets.secondary);
            }
            em.body() << "  br label %" << ae_bb << "\n" << ae_bb << ":\n  br label %" << j_bb << "\n"
                      << j_bb << ":\n";
            if (ret_ty == "void") return "";
            auto joined = em.next_reg();
            em.body() << "  " << joined << " = phi " << ret_ty << " [ " << vp << ", %" << pe_bb
                      << " ], [ " << va << ", %" << ae_bb << " ]\n";
            return finish_ret(joined);
        }
    }

    std::string scope_pkg;
    if (ctx.needs_vdisp(owner, name, desc, scope_pkg)) {
        std::string vd = aot_vdisp_name(scope_pkg, name, desc);
        em.decl_fn(vd, ret_ty, llvm_params_sig(mp, true));
        bool nt = g_force_notail || ctx.is_guarded_vdisp(scope_pkg, name, desc);
        NotailCallScope nt_scope(nt);
        if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
        return finish_ret(llvm_emit_call(em, ret_ty, vd, build_args(recv, 1), unwind_lpad));
    }
    if (const auto* bm = ctx.find_builtin_method(owner, name, desc, false, false)) {
        emit_null_check(em, recv, "Null receiver", unwind_lpad);
        em.decl_fn(bm->cpp_fn, ret_ty, llvm_params_sig(mp, true));
        return finish_ret(llvm_emit_call(em, ret_ty, bm->cpp_fn, build_args(recv, 1), unwind_lpad));
    }
    std::string ms = em.intern_cstr(owner + "." + name + desc);
    em.decl_fn("mcjc_throw_no_such_method", "void", "ptr", false, true, false);
    llvm_emit_call(em, "void", "mcjc_throw_no_such_method", "ptr " + ms, unwind_lpad, true, false);
    return res_desc == "V" ? "" : llvm_zero_for_desc(res_desc);
}

// ============================================================================
// Method Body Bytecode -> Pure LLVM IR Lowering
// ============================================================================

namespace {

// A resolved, nonvolatile load of a field on `this` cannot throw. Recognize
// only an exact getter: no stores to local 0, alternate entries or handlers.
uint32_t getter_offset(const AotContext& ctx, const LlvmLayoutTable& lay,
                       const ParsedClass& cls, const ParsedMethod& m) {
    const auto& code = m.code.bytecode;
    if (code.size() != 5 || code[0] != 0x2a || code[1] != 0xb4 ||
        code[4] < 0xac || code[4] > 0xb0 || (m.access_flags & (ACC_STATIC | ACC_SYNCHRONIZED)) ||
        !m.code.exceptions.empty()) return 0;
    auto field = cls.cp_member_ref(rd_u2(code, 2));
    std::string owner;
    const ParsedField* def = nullptr;
    if (m.descriptor != "()" + field.desc ||
        !ctx.resolve_field(field.owner, field.name, field.desc, false, owner, &def) ||
        !def || (def->access_flags & ACC_VOLATILE)) return 0;
    return lay.field_offset(owner, field.name, field.desc);
}

std::string emit_class_id(LlvmTuEmitter& em, const LlvmLayoutTable& lay, const std::string& obj) {
    return emit_class_id_at(em, lay.target().off_obj_klass, lay.target().off_ci_cls_id, obj);
}

bool emit_class_test(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                     const std::string& name, const std::string& obj, const std::string& ci,
                     const std::string& slot, bool cast, const std::string& lp) {
    return emit_class_test_at(em, ctx, lay.target().off_obj_klass, lay.target().off_ci_cls_id,
                              name, obj, ci, slot, cast, lp);
}

// Emit an invoke opcode (0xB6..0xB9); returns true if instruction terminated the block (always-throw).
bool emit_llvm_invoke_op(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                         const ParsedClass& caller_cls,
                         uint8_t op, int sp, const std::string& o, const std::string& n,
                         const std::string& dc, const std::string& unwind_lpad,
                         bool is_caller_static, bool is_caller_iface) {
    auto mp = parse_method_param_descs(dc);
    std::string ret = parse_method_return_desc(dc);
    std::string ret_ty = llvm_type_for_desc(ret);
    bool is_static = (op == 0xB8);

    int total_slots = is_static ? 0 : 1;
    for (const auto& pd : mp) total_slots += is_wide_desc(pd) ? 2 : 1;
    int base = sp - total_slots;
    std::vector<int> arg_slots;
    int cur = is_static ? base : base + 1;
    for (const auto& pd : mp) {
        arg_slots.push_back(cur);
        cur += is_wide_desc(pd) ? 2 : 1;
    }

    auto load_args_ir = [&](bool with_recv, bool check_recv_null) {
        std::string s;
        bool first = true;
        if (with_recv) {
            std::string recv = load_slot(em, "%S_" + std::to_string(base), "Ljava/lang/Object;");
            if (check_recv_null) emit_null_check(em, recv, "Null receiver in " + o + "." + n, unwind_lpad);
            s = "ptr " + recv;
            first = false;
        }
        for (size_t i = 0; i < mp.size(); ++i) {
            if (!first) s += ", ";
            std::string av = load_slot(em, "%S_" + std::to_string(arg_slots[i]), mp[i]);
            s += llvm_type_for_desc(mp[i]) + " " + av;
            first = false;
        }
        return s;
    };

    auto store_ret = [&](const std::string& r) {
        if (ret != "V") store_slot(em, "%S_" + std::to_string(base), ret, r);
    };

    if (ctx.allow_unsupported_define_class && ctx.is_forbidden_api(o, n, dc)) {
        emit_throw_unsupported_op(em, "Unsupported dynamic classloading API in AOT mode: " +
                                          slash_to_dot(o) + "." + n + dc, unwind_lpad);
        return true;
    }

    if (const char* loader = aot_jni_loader(o, n, dc); loader && is_static == (o == "java/lang/System")) {
        if (!is_static) {
            auto recv = load_slot(em, "%S_" + std::to_string(base), "Ljava/lang/Runtime;");
            emit_null_check(em, recv, "Null Runtime", unwind_lpad);
        }
        em.decl_fn(loader, "void", "ptr");
        llvm_emit_call(em, "void", loader, load_args_ir(false, false), unwind_lpad);
        return false;
    }

    // Array .clone() and Object methods on array types
    if (!is_static && !o.empty() && o[0] == '[') {
        if (n == "clone" && dc == "()Ljava/lang/Object;") {
            std::string recv = load_slot(em, "%S_" + std::to_string(base), "Ljava/lang/Object;");
            emit_null_check(em, recv, "Null array in clone()", unwind_lpad);
            em.decl_fn("mcjc_array_clone", "ptr", "ptr");
            store_ret(llvm_emit_call(em, "ptr", "mcjc_array_clone", "ptr " + recv, unwind_lpad));
            return false;
        }
        if (const auto* bm = ctx.find_builtin_method("java/lang/Object", n, dc, false, false)) {
            em.decl_fn(bm->cpp_fn, ret_ty, llvm_params_sig(mp, true));
            store_ret(llvm_emit_call(em, ret_ty, bm->cpp_fn, load_args_ir(true, true), unwind_lpad));
            return false;
        }
    }

    // 1. invokestatic
    if (is_static) {
        if (const ParsedClass* impl = ctx.resolve_static_impl(o, n, dc)) {
            if (!ctx.clinit_covered_by(caller_cls, impl->name)) {
                emit_clinit_if_needed(em, ctx, impl->name, unwind_lpad);
            }
            std::string fn = aot_fn_name(impl->name, n, dc);
            bool nw = is_compiled_method_nothrow(ctx, *impl, n, dc);
            em.decl_fn(fn, ret_ty, llvm_params_sig(mp, false), false, false, nw);
            bool nt = direct_call_needs_notail(ctx, *impl, n, dc);
            NotailCallScope nt_scope(nt);
            if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
            store_ret(llvm_emit_call(em, ret_ty, fn, load_args_ir(false, false), unwind_lpad, false, nw));
            return false;
        }
        if (const auto* bm = ctx.find_builtin_method(o, n, dc, true, false)) {
            bool nw = AotContext::is_pure_nothrow_static_builtin(o, n, dc);
            em.decl_fn(bm->cpp_fn, ret_ty, llvm_params_sig(mp, false), false, false, nw);
            bool nt = builtin_call_needs_notail(mp);
            NotailCallScope nt_scope(nt);
            if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
            store_ret(llvm_emit_call(em, ret_ty, bm->cpp_fn, load_args_ir(false, false), unwind_lpad, false, nw));
            return false;
        }
        std::string ms = em.intern_cstr(o + "." + n + dc);
        em.decl_fn("mcjc_throw_no_such_method", "void", "ptr", false, true, false);
        llvm_emit_call(em, "void", "mcjc_throw_no_such_method", "ptr " + ms, unwind_lpad, true, false);
        return true;
    }

    // 2. invokespecial
    if (op == 0xB7) {
        if (const ParsedClass* impl = ctx.resolve_special_impl(caller_cls, o, n, dc)) {
            std::string fn = aot_fn_name(impl->name, n, dc);
            bool nw = is_compiled_method_nothrow(ctx, *impl, n, dc);
            em.decl_fn(fn, ret_ty, llvm_params_sig(mp, true), false, false, nw);
            bool nt = direct_call_needs_notail(ctx, *impl, n, dc);
            NotailCallScope nt_scope(nt);
            if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
            store_ret(llvm_emit_call(em, ret_ty, fn, load_args_ir(true, true), unwind_lpad, false, nw));
            return false;
        }
        if (const auto* bm = ctx.find_builtin_method(o, n, dc, false, n == "<init>")) {
            if (bm->owner == "java/lang/Object") {
                if (n == "hashCode" && dc == "()I") {
                    em.decl_fn("mcjc_obj_base_hashCode", "i32", "ptr");
                    store_ret(llvm_emit_call(em, "i32", "mcjc_obj_base_hashCode", load_args_ir(true, true), unwind_lpad));
                    return false;
                }
                if (n == "equals" && dc == "(Ljava/lang/Object;)Z") {
                    em.decl_fn("mcjc_obj_base_equals", "i32", "ptr, ptr");
                    store_ret(llvm_emit_call(em, "i32", "mcjc_obj_base_equals", load_args_ir(true, true), unwind_lpad));
                    return false;
                }
                if (n == "toString" && dc == "()Ljava/lang/String;") {
                    em.decl_fn("mcjc_obj_base_toString", "ptr", "ptr");
                    store_ret(llvm_emit_call(em, "ptr", "mcjc_obj_base_toString", load_args_ir(true, true), unwind_lpad));
                    return false;
                }
                if (n == "clone" && dc == "()Ljava/lang/Object;") {
                    em.decl_fn("mcjc_obj_base_clone", "ptr", "ptr");
                    store_ret(llvm_emit_call(em, "ptr", "mcjc_obj_base_clone", load_args_ir(true, true), unwind_lpad));
                    return false;
                }
            }
            if (bm->owner == "java/io/OutputStream" && n == "flush" && dc == "()V") {
                // OutputStream.flush() is a no-op; avoid re-entering hooks->os_flush on super.flush()
                // when invokespecial targets the declaring OutputStream class directly.
                em.decl_fn("rt_BAOS_flush", "void", "ptr");
                llvm_emit_call(em, "void", "rt_BAOS_flush", load_args_ir(true, true), unwind_lpad);
                return false;
            }
            bool nw = (bm->owner == "java/lang/Object" && n == "<init>" && dc == "()V");
            em.decl_fn(bm->cpp_fn, ret_ty, llvm_params_sig(mp, true), false, false, nw);
            bool nt = builtin_call_needs_notail(mp);
            NotailCallScope nt_scope(nt);
            if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
            store_ret(llvm_emit_call(em, ret_ty, bm->cpp_fn, load_args_ir(true, true), unwind_lpad, false, nw));
            return false;
        }
        std::string ms = em.intern_cstr(o + "." + n + dc);
        em.decl_fn("mcjc_throw_no_such_method", "void", "ptr", false, true, false);
        llvm_emit_call(em, "void", "mcjc_throw_no_such_method", "ptr " + ms, unwind_lpad, true, false);
        return true;
    }

    // 3. invokevirtual / invokeinterface
    if (const ParsedClass* priv_impl = ctx.find_private_method_owner(o, n, dc)) {
        std::string fn = aot_fn_name(priv_impl->name, n, dc);
        bool nw = is_compiled_method_nothrow(ctx, *priv_impl, n, dc);
        em.decl_fn(fn, ret_ty, llvm_params_sig(mp, true), false, false, nw);
        bool nt = direct_call_needs_notail(ctx, *priv_impl, n, dc);
        NotailCallScope nt_scope(nt);
        if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
        store_ret(llvm_emit_call(em, ret_ty, fn, load_args_ir(true, true), unwind_lpad, false, nw));
        return false;
    }

    if (auto targets = ctx.virtual_targets(o, n, dc); targets.primary) {
        std::string recv = load_slot(em, "%S_" + std::to_string(base), "Ljava/lang/Object;");
        emit_null_check(em, recv, "Null receiver in virtual call " + n, unwind_lpad);
        auto args = load_args_ir(true, false);
        (targets.secondary ? ctx.stats.bimorphic : ctx.stats.direct).fetch_add(1, std::memory_order_relaxed);
        auto direct = [&](const ParsedClass* impl) {
            if (mp.empty()) {
                for (const auto& method : impl->methods) {
                    if (method.name != n || method.descriptor != dc) continue;
                    if (uint32_t off = getter_offset(ctx, lay, *impl, method)) {
                        ctx.stats.getters.fetch_add(1, std::memory_order_relaxed);
                        auto field = em.next_reg();
                        em.body() << "  " << field << " = getelementptr inbounds i8, ptr " << recv
                                  << ", i64 " << off << "\n";
                        store_ret(load_slot(em, field, ret));
                        return;
                    }
                    break;
                }
            }
            std::string fn = aot_fn_name(impl->name, n, dc);
            bool nw = is_compiled_method_nothrow(ctx, *impl, n, dc);
            em.decl_fn(fn, ret_ty, llvm_params_sig(mp, true), false, false, nw);
            bool nt = direct_call_needs_notail(ctx, *impl, n, dc);
            NotailCallScope nt_scope(nt);
            if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
            store_ret(llvm_emit_call(em, ret_ty, fn, args, unwind_lpad, false, nw));
        };
        if (targets.guard_cid) {
            auto cid = emit_class_id(em, lay, recv), match = em.next_reg();
            auto id = std::to_string(em.next_tu_id());
            em.body() << "  " << match << " = icmp eq i32 " << cid << ", " << targets.guard_cid << "\n"
                      << "  br i1 " << match << ", label %primary_" << id << ", label %slow_" << id
                      << em.cold_edge(false) << "\nprimary_" << id << ":\n";
            direct(targets.primary);
            em.body() << "  br label %join_" << id << "\nslow_" << id << ":\n";
            std::string scope = ctx.resolve_declared_pkg_private_owner(o, n, dc);
            auto vd = aot_vdisp_name(scope, n, dc);
            em.decl_fn(vd, ret_ty, llvm_params_sig(mp, true));
            bool nt = g_force_notail || ctx.is_guarded_vdisp(scope, n, dc) ||
                      (builtin_call_needs_notail(mp) &&
                       ctx.find_builtin_method(o, n, dc, false, false) != nullptr);
            NotailCallScope nt_scope(nt);
            if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
            store_ret(llvm_emit_call(em, ret_ty, vd, args, unwind_lpad));
            em.body() << "  br label %join_" << id << "\njoin_" << id << ":\n";
        } else if (!targets.secondary) {
            direct(targets.primary);
        } else {
            auto cid = emit_class_id(em, lay, recv), match = em.next_reg();
            auto id = std::to_string(em.next_tu_id());
            if (targets.secondary_count <= 1) {
                em.body() << "  " << match << " = icmp eq i32 " << cid << ", " << targets.secondary_cid << "\n";
            } else {
                auto off = em.next_reg();
                em.body() << "  " << off << " = sub i32 " << cid << ", " << targets.secondary_cid << "\n"
                          << "  " << match << " = icmp ult i32 " << off << ", " << targets.secondary_count << "\n";
            }
            em.body() << "  br i1 " << match << ", label %alt_" << id << ", label %primary_" << id << "\n"
                      << "primary_" << id << ":\n";
            direct(targets.primary);
            em.body() << "  br label %join_" << id << "\nalt_" << id << ":\n";
            direct(targets.secondary);
            em.body() << "  br label %join_" << id << "\njoin_" << id << ":\n";
        }
        return false;
    }

    std::string scope_pkg;
    if (ctx.needs_vdisp(o, n, dc, scope_pkg)) {
        std::string vd = aot_vdisp_name(scope_pkg, n, dc);
        em.decl_fn(vd, ret_ty, llvm_params_sig(mp, true));
        bool nt = g_force_notail || ctx.is_guarded_vdisp(scope_pkg, n, dc) ||
                  (builtin_call_needs_notail(mp) &&
                   ctx.find_builtin_method(o, n, dc, false, false) != nullptr);
        NotailCallScope nt_scope(nt);
        if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
        store_ret(llvm_emit_call(em, ret_ty, vd, load_args_ir(true, false), unwind_lpad));
        return false;
    }

    if (const auto* bm = ctx.find_builtin_method(o, n, dc, false, false)) {
        em.decl_fn(bm->cpp_fn, ret_ty, llvm_params_sig(mp, true));
        bool nt = builtin_call_needs_notail(mp);
        NotailCallScope nt_scope(nt);
        if (nt) ctx.stats.unwind_notail.fetch_add(1, std::memory_order_relaxed);
        store_ret(llvm_emit_call(em, ret_ty, bm->cpp_fn, load_args_ir(true, true), unwind_lpad));
        return false;
    }

    std::string ms = em.intern_cstr(o + "." + n + dc);
    em.decl_fn("mcjc_throw_no_such_method", "void", "ptr", false, true, false);
    llvm_emit_call(em, "void", "mcjc_throw_no_such_method", "ptr " + ms, unwind_lpad, true, false);
    return true;
}

// Emit invokedynamic (0xBA); returns true if terminated block (unsupported bootstrap).
bool emit_llvm_invokedynamic(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                             const ParsedClass& cls, const ParsedMethod& method,
                             size_t pc, uint16_t cp_idx, int sp,
                             const std::string& unwind_lpad,
                             std::ostringstream& entry_allocas) {
    uint16_t bsm_idx = 0;
    std::string inv_name, inv_desc;
    if (!decode_indy_or_condy(cls, cp_idx, 18, bsm_idx, inv_name, inv_desc)) {
        std::string ms = em.intern_cstr("Invalid invokedynamic constant pool entry");
        em.decl_fn("mcjc_throw_icce", "void", "ptr", false, true, false);
        llvm_emit_call(em, "void", "mcjc_throw_icce", "ptr " + ms, unwind_lpad, true, false);
        return true;
    }

    auto mp = parse_method_param_descs(inv_desc);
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
        std::vector<std::string> part_regs;
        auto push_str_lit = [&](const std::string& s) {
            part_regs.push_back(emit_cached_str_literal(em, s, unwind_lpad));
        };

        if (bm.name == "makeConcatWithConstants" && !bm.args.empty()) {
            uint16_t rec_idx = bm.args[0];
            std::string recipe;
            if (rec_idx < cls.cp.size()) {
                if (cls.cp[rec_idx].tag == 8) recipe = cls.cp_utf8(cls.cp[rec_idx].idx1);
                else if (cls.cp[rec_idx].tag == 1) recipe = cls.cp_utf8(rec_idx);
            }
            size_t dyn_i = 0, const_i = 1;
            std::string lit_buf;
            auto flush_lit = [&]() {
                if (!lit_buf.empty()) { push_str_lit(lit_buf); lit_buf.clear(); }
            };
            for (size_t i = 0; i < recipe.size(); ++i) {
                unsigned char ch = static_cast<unsigned char>(recipe[i]);
                if (ch == 0x01) {
                    flush_lit();
                    if (dyn_i < mp.size()) {
                        std::string v = load_slot(em, "%S_" + std::to_string(arg_slots[dyn_i]), mp[dyn_i]);
                        part_regs.push_back(emit_val_to_str(em, mp[dyn_i], v, unwind_lpad));
                        ++dyn_i;
                    }
                } else if (ch == 0x02) {
                    flush_lit();
                    if (const_i < bm.args.size()) {
                        uint16_t ci = bm.args[const_i++];
                        if (ci < cls.cp.size()) {
                            const auto& ce = cls.cp[ci];
                            if (ce.tag == 8) push_str_lit(cls.cp_utf8(ce.idx1));
                            else if (ce.tag == 3) part_regs.push_back(emit_val_to_str(em, "I", std::to_string(ce.int_val), unwind_lpad));
                            else if (ce.tag == 5) part_regs.push_back(emit_val_to_str(em, "J", std::to_string(ce.long_val), unwind_lpad));
                            else if (ce.tag == 4) part_regs.push_back(emit_val_to_str(em, "F", llvm_float_bits_const(static_cast<uint32_t>(ce.raw_bits)), unwind_lpad));
                            else if (ce.tag == 6) part_regs.push_back(emit_val_to_str(em, "D", llvm_double_bits_const(ce.raw_bits), unwind_lpad));
                            else if (ce.tag == 7) {
                                std::string cptr = llvm_emit_ci_ptr(em, ctx, cls.cp_utf8(ce.idx1), unwind_lpad);
                                em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
                                std::string cobj = llvm_emit_call(em, "ptr", "mcjc_get_class_obj", "ptr " + cptr, unwind_lpad);
                                part_regs.push_back(emit_val_to_str(em, "Ljava/lang/Object;", cobj, unwind_lpad));
                            }
                        }
                    }
                } else {
                    lit_buf.push_back(static_cast<char>(ch));
                }
            }
            flush_lit();
        } else {
            for (size_t i = 0; i < mp.size(); ++i) {
                std::string v = load_slot(em, "%S_" + std::to_string(arg_slots[i]), mp[i]);
                part_regs.push_back(emit_val_to_str(em, mp[i], v, unwind_lpad));
            }
        }

        if (part_regs.empty()) {
            std::string r = emit_cached_str_literal(em, "", unwind_lpad);
            store_slot(em, "%S_" + std::to_string(base), "Ljava/lang/String;", r);
        } else {
            std::string buf = "%sc_parts_" + std::to_string(em.next_tu_id());
            entry_allocas << "  " << buf << " = alloca [" << part_regs.size() << " x ptr], align 8\n";
            for (size_t i = 0; i < part_regs.size(); ++i) {
                std::string gp = em.next_reg();
                em.body() << "  " << gp << " = getelementptr inbounds ptr, ptr " << buf << ", i64 " << i << "\n"
                          << "  store ptr " << part_regs[i] << ", ptr " << gp << ", align 8\n";
            }
            em.decl_fn("mcjc_str_concat", "ptr", "ptr, i32");
            std::string r = llvm_emit_call(em, "ptr", "mcjc_str_concat",
                                           "ptr " + buf + ", i32 " + std::to_string(part_regs.size()), unwind_lpad);
            store_slot(em, "%S_" + std::to_string(base), "Ljava/lang/String;", r);
        }
        return false;
    }

    // 2. java/lang/invoke/LambdaMetafactory
    if (bm.owner == "java/lang/invoke/LambdaMetafactory") {
        auto it = ctx.indy_site_map().find(indy_site_key(cls.name, method.name, method.descriptor, pc));
        if (it != ctx.indy_site_map().end()) {
            int32_t lid = it->second;
            std::string fn = aot_lambda_factory_name(lid);
            em.decl_fn(fn, "ptr", llvm_params_sig(mp, false));
            std::string args_ir;
            for (size_t i = 0; i < mp.size(); ++i) {
                if (i) args_ir += ", ";
                std::string av = load_slot(em, "%S_" + std::to_string(arg_slots[i]), mp[i]);
                args_ir += llvm_type_for_desc(mp[i]) + " " + av;
            }
            std::string r = llvm_emit_call(em, "ptr", fn, args_ir, unwind_lpad);
            store_slot(em, "%S_" + std::to_string(base), "Ljava/lang/Object;", r);
            return false;
        }
    }

    // 3. java/lang/runtime/ObjectMethods.bootstrap (records)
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

        auto load_rec_field = [&](const std::string& obj, const RecComp& rc) {
            uint32_t off = lay.field_offset(rc.owner, rc.field_name, rc.desc);
            std::string fp = em.next_reg(), fv = em.next_reg();
            em.body() << "  " << fp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off << "\n"
                      << "  " << fv << " = load " << llvm_type_for_desc(rc.desc) << ", ptr " << fp
                      << ", align " << llvm_align_for_desc(rc.desc) << "\n";
            return fv;
        };

        if (inv_name == "toString") {
            std::string rc = load_slot(em, "%S_" + std::to_string(arg_slots[0]), "Ljava/lang/Object;");
            emit_null_check(em, rc, "Null record in toString", unwind_lpad);
            std::string simple = rec_cls;
            if (auto sl = simple.rfind('/'); sl != std::string::npos) simple = simple.substr(sl + 1);
            if (auto dl = simple.rfind('$'); dl != std::string::npos) simple = simple.substr(dl + 1);
            std::vector<std::string> part_regs;
            auto push_lit = [&](const std::string& s) {
                part_regs.push_back(emit_cached_str_literal(em, s, unwind_lpad));
            };
            push_lit(simple + "[");
            for (size_t i = 0; i < comps.size(); ++i) {
                push_lit((i > 0 ? ", " : "") + comps[i].name + "=");
                std::string fv = load_rec_field(rc, comps[i]);
                part_regs.push_back(emit_val_to_str(em, comps[i].desc, fv, unwind_lpad));
            }
            push_lit("]");
            std::string buf = "%rec_parts_" + std::to_string(em.next_tu_id());
            entry_allocas << "  " << buf << " = alloca [" << part_regs.size() << " x ptr], align 8\n";
            for (size_t i = 0; i < part_regs.size(); ++i) {
                std::string gp = em.next_reg();
                em.body() << "  " << gp << " = getelementptr inbounds ptr, ptr " << buf << ", i64 " << i << "\n"
                          << "  store ptr " << part_regs[i] << ", ptr " << gp << ", align 8\n";
            }
            em.decl_fn("mcjc_str_concat", "ptr", "ptr, i32");
            std::string r = llvm_emit_call(em, "ptr", "mcjc_str_concat",
                                           "ptr " + buf + ", i32 " + std::to_string(part_regs.size()), unwind_lpad);
            store_slot(em, "%S_" + std::to_string(base), "Ljava/lang/String;", r);
            return false;
        }
        if (inv_name == "hashCode") {
            std::string rc = load_slot(em, "%S_" + std::to_string(arg_slots[0]), "Ljava/lang/Object;");
            emit_null_check(em, rc, "Null record in hashCode", unwind_lpad);
            std::string h_reg = "0";
            for (const auto& cp : comps) {
                std::string fv = load_rec_field(rc, cp);
                std::string ch;
                if (cp.desc == "Z") {
                    std::string c = em.next_reg();
                    ch = em.next_reg();
                    em.body() << "  " << c << " = icmp ne i32 " << fv << ", 0\n"
                              << "  " << ch << " = select i1 " << c << ", i32 1231, i32 1237\n";
                } else if (cp.desc == "J") {
                    std::string sh = em.next_reg(), xr = em.next_reg();
                    ch = em.next_reg();
                    em.body() << "  " << sh << " = lshr i64 " << fv << ", 32\n"
                              << "  " << xr << " = xor i64 " << fv << ", " << sh << "\n"
                              << "  " << ch << " = trunc i64 " << xr << " to i32\n";
                } else if (cp.desc == "F") {
                    em.decl_fn("rt_Float_floatToIntBits", "i32", "float");
                    ch = llvm_emit_call(em, "i32", "rt_Float_floatToIntBits", "float " + fv, unwind_lpad);
                } else if (cp.desc == "D") {
                    em.decl_fn("rt_Double_doubleToLongBits", "i64", "double");
                    std::string b = llvm_emit_call(em, "i64", "rt_Double_doubleToLongBits", "double " + fv, unwind_lpad);
                    std::string sh = em.next_reg(), xr = em.next_reg();
                    ch = em.next_reg();
                    em.body() << "  " << sh << " = lshr i64 " << b << ", 32\n"
                              << "  " << xr << " = xor i64 " << b << ", " << sh << "\n"
                              << "  " << ch << " = trunc i64 " << xr << " to i32\n";
                } else if (is_ref_desc(cp.desc)) {
                    em.decl_fn("mcjc_Objects_hashCode", "i32", "ptr");
                    ch = llvm_emit_call(em, "i32", "mcjc_Objects_hashCode", "ptr " + fv, unwind_lpad);
                } else {
                    ch = fv;
                }
                std::string m = em.next_reg(), nx = em.next_reg();
                em.body() << "  " << m << " = mul i32 " << h_reg << ", 31\n"
                          << "  " << nx << " = add i32 " << m << ", " << ch << "\n";
                h_reg = nx;
            }
            store_slot(em, "%S_" + std::to_string(base), "I", h_reg);
            return false;
        }
        if (inv_name == "equals" && arg_slots.size() >= 2) {
            std::string o1 = load_slot(em, "%S_" + std::to_string(arg_slots[0]), "Ljava/lang/Object;");
            emit_null_check(em, o1, "Null record in equals", unwind_lpad);
            std::string o2 = load_slot(em, "%S_" + std::to_string(arg_slots[1]), "Ljava/lang/Object;");
            std::string eq_slot = "%rec_eq_" + std::to_string(em.next_tu_id());
            entry_allocas << "  " << eq_slot << " = alloca i32, align 4\n";
            em.body() << "  store i32 0, ptr " << eq_slot << ", align 4\n";
            std::string id = std::to_string(em.next_tu_id());
            std::string bb_nn = "req_nn_" + id, bb_cmp = "req_cmp_" + id, bb_done = "req_done_" + id;
            std::string nn = em.next_reg();
            em.body() << "  " << nn << " = icmp ne ptr " << o2 << ", null\n"
                      << "  br i1 " << nn << ", label %" << bb_nn << ", label %" << bb_done << "\n"
                      << bb_nn << ":\n";
            std::string kp1 = em.next_reg(), k1 = em.next_reg(), kp2 = em.next_reg(), k2 = em.next_reg(), keq = em.next_reg();
            em.body() << "  " << kp1 << " = getelementptr inbounds i8, ptr " << o1 << ", i64 " << lay.target().off_obj_klass << "\n"
                      << "  " << k1 << " = load ptr, ptr " << kp1 << ", align 8\n"
                      << "  " << kp2 << " = getelementptr inbounds i8, ptr " << o2 << ", i64 " << lay.target().off_obj_klass << "\n"
                      << "  " << k2 << " = load ptr, ptr " << kp2 << ", align 8\n"
                      << "  " << keq << " = icmp eq ptr " << k1 << ", " << k2 << "\n"
                      << "  br i1 " << keq << ", label %" << bb_cmp << ", label %" << bb_done << "\n"
                      << bb_cmp << ":\n";
            for (const auto& cp : comps) {
                std::string fa = load_rec_field(o1, cp);
                std::string fb = load_rec_field(o2, cp);
                std::string ok;
                if (cp.desc == "F") {
                    em.decl_fn("rt_Float_compare", "i32", "float, float");
                    std::string c = llvm_emit_call(em, "i32", "rt_Float_compare", "float " + fa + ", float " + fb, unwind_lpad);
                    ok = em.next_reg();
                    em.body() << "  " << ok << " = icmp eq i32 " << c << ", 0\n";
                } else if (cp.desc == "D") {
                    em.decl_fn("rt_Double_compare", "i32", "double, double");
                    std::string c = llvm_emit_call(em, "i32", "rt_Double_compare", "double " + fa + ", double " + fb, unwind_lpad);
                    ok = em.next_reg();
                    em.body() << "  " << ok << " = icmp eq i32 " << c << ", 0\n";
                } else if (is_ref_desc(cp.desc)) {
                    em.decl_fn("mcjc_Objects_equals", "i32", "ptr, ptr");
                    std::string c = llvm_emit_call(em, "i32", "mcjc_Objects_equals", "ptr " + fa + ", ptr " + fb, unwind_lpad);
                    ok = em.next_reg();
                    em.body() << "  " << ok << " = icmp ne i32 " << c << ", 0\n";
                } else {
                    ok = em.next_reg();
                    em.body() << "  " << ok << " = icmp eq " << llvm_type_for_desc(cp.desc) << " " << fa << ", " << fb << "\n";
                }
                std::string nxt = "req_f_" + std::to_string(em.next_tu_id());
                em.body() << "  br i1 " << ok << ", label %" << nxt << ", label %" << bb_done << "\n"
                          << nxt << ":\n";
            }
            em.body() << "  store i32 1, ptr " << eq_slot << ", align 4\n"
                      << "  br label %" << bb_done << "\n"
                      << bb_done << ":\n";
            std::string eqv = em.next_reg();
            em.body() << "  " << eqv << " = load i32, ptr " << eq_slot << ", align 4\n";
            store_slot(em, "%S_" + std::to_string(base), "I", eqv);
            return false;
        }
    }

    // 4. java/lang/runtime/SwitchBootstraps (Java 21+ typeSwitch / enumSwitch)
    if (bm.owner == "java/lang/runtime/SwitchBootstraps" && arg_slots.size() >= 2) {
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

        std::string tgt = load_slot(em, "%S_" + std::to_string(arg_slots[0]), "Ljava/lang/Object;");
        std::string idx_reg = load_slot(em, "%S_" + std::to_string(arg_slots[1]), "I");
        std::string res_slot = "%sw_res_" + std::to_string(em.next_tu_id());
        entry_allocas << "  " << res_slot << " = alloca i32, align 4\n";
        em.body() << "  store i32 " << bm.args.size() << ", ptr " << res_slot << ", align 4\n";

        std::string sid = std::to_string(em.next_tu_id());
        std::string bb_null = "sw_null_" + sid, bb_nonnull = "sw_nn_" + sid, bb_done = "sw_done_" + sid;
        std::string is_null = em.next_reg();
        em.body() << "  " << is_null << " = icmp eq ptr " << tgt << ", null\n"
                  << "  br i1 " << is_null << ", label %" << bb_null << ", label %" << bb_nonnull << "\n"
                  << bb_null << ":\n"
                  << "  store i32 -1, ptr " << res_slot << ", align 4\n"
                  << "  br label %" << bb_done << "\n"
                  << bb_nonnull << ":\n";

        for (size_t i = 0; i < bm.args.size(); ++i) {
            uint16_t li = bm.args[i];
            if (li >= cls.cp.size()) continue;
            const auto& le = cls.cp[li];
            std::string cid = std::to_string(em.next_tu_id());
            std::string bb_chk = "sw_chk_" + cid, bb_hit = "sw_hit_" + cid, bb_nxt = "sw_nxt_" + cid;
            std::string le_idx = em.next_reg();
            em.body() << "  " << le_idx << " = icmp sle i32 " << idx_reg << ", " << i << "\n"
                      << "  br i1 " << le_idx << ", label %" << bb_chk << ", label %" << bb_nxt << "\n"
                      << bb_chk << ":\n";

            if (le.tag == 7) {
                std::string ci = llvm_emit_ci_ptr(em, ctx, cls.cp_utf8(le.idx1), unwind_lpad);
                em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr");
                std::string m = llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr " + tgt + ", ptr " + ci, unwind_lpad);
                std::string ok = em.next_reg();
                em.body() << "  " << ok << " = icmp ne i32 " << m << ", 0\n"
                          << "  br i1 " << ok << ", label %" << bb_hit << ", label %" << bb_nxt << "\n";
            } else if (le.tag == 8) {
                std::string ls = emit_cached_str_literal(em, cls.cp_utf8(le.idx1), unwind_lpad);
                std::string eq;
                if (bm.name == "enumSwitch") {
                    em.decl_fn("rt_Enum_name", "ptr", "ptr");
                    std::string en = llvm_emit_call(em, "ptr", "rt_Enum_name", "ptr " + tgt, unwind_lpad);
                    em.decl_fn("rt_String_equals", "i32", "ptr, ptr");
                    eq = llvm_emit_call(em, "i32", "rt_String_equals", "ptr " + en + ", ptr " + ls, unwind_lpad);
                } else {
                    em.decl_fn("mcjc_obj_virt_equals", "i32", "ptr, ptr");
                    eq = llvm_emit_call(em, "i32", "mcjc_obj_virt_equals", "ptr " + tgt + ", ptr " + ls, unwind_lpad);
                }
                std::string ok = em.next_reg();
                em.body() << "  " << ok << " = icmp ne i32 " << eq << ", 0\n"
                          << "  br i1 " << ok << ", label %" << bb_hit << ", label %" << bb_nxt << "\n";
            } else if (le.tag == 3) {
                struct BoxSpec { const char* ci; const char* unbox; };
                constexpr BoxSpec kBoxes[] = {
                    {"MCJ_CLS_java_lang_Integer", "mcjc_unbox_int"},
                    {"MCJ_CLS_java_lang_Byte", "mcjc_unbox_byte"},
                    {"MCJ_CLS_java_lang_Short", "mcjc_unbox_short"},
                    {"MCJ_CLS_java_lang_Character", "mcjc_unbox_char"},
                };
                em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr");
                for (int bi = 0; bi < 4; ++bi) {
                    em.decl_global(kBoxes[bi].ci, "%McjClassInfo", true);
                    em.decl_fn(kBoxes[bi].unbox, "i32", "ptr");
                    std::string inst = llvm_emit_call(em, "i32", "mcjc_instanceof",
                                                      std::string("ptr ") + tgt + ", ptr @" + kBoxes[bi].ci, unwind_lpad);
                    std::string is_b = em.next_reg();
                    std::string bb_ub = "sw_ub_" + std::to_string(em.next_tu_id());
                    std::string bb_nb = (bi == 3) ? bb_nxt : ("sw_nb_" + std::to_string(em.next_tu_id()));
                    em.body() << "  " << is_b << " = icmp ne i32 " << inst << ", 0\n"
                              << "  br i1 " << is_b << ", label %" << bb_ub << ", label %" << bb_nb << "\n"
                              << bb_ub << ":\n";
                    std::string uv = llvm_emit_call(em, "i32", kBoxes[bi].unbox, "ptr " + tgt, unwind_lpad);
                    std::string eq = em.next_reg();
                    em.body() << "  " << eq << " = icmp eq i32 " << uv << ", " << le.int_val << "\n"
                              << "  br i1 " << eq << ", label %" << bb_hit << ", label %" << bb_nb << "\n";
                    if (bi < 3) em.body() << bb_nb << ":\n";
                }
            } else if (le.tag == 17) {
                bool handled = false;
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
                                handled = true;
                                std::string eci = llvm_emit_ci_ptr(em, ctx, enum_cls, unwind_lpad);
                                em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr");
                                std::string inst = llvm_emit_call(em, "i32", "mcjc_instanceof",
                                                                  "ptr " + tgt + ", ptr " + eci, unwind_lpad);
                                std::string is_e = em.next_reg();
                                std::string bb_en = "sw_en_" + std::to_string(em.next_tu_id());
                                em.body() << "  " << is_e << " = icmp ne i32 " << inst << ", 0\n"
                                          << "  br i1 " << is_e << ", label %" << bb_en << ", label %" << bb_nxt << "\n"
                                          << bb_en << ":\n";
                                em.decl_fn("rt_Enum_name", "ptr", "ptr");
                                std::string en = llvm_emit_call(em, "ptr", "rt_Enum_name", "ptr " + tgt, unwind_lpad);
                                std::string ls = emit_cached_str_literal(em, enum_const, unwind_lpad);
                                em.decl_fn("rt_String_equals", "i32", "ptr, ptr");
                                std::string eq = llvm_emit_call(em, "i32", "rt_String_equals",
                                                                "ptr " + en + ", ptr " + ls, unwind_lpad);
                                std::string ok = em.next_reg();
                                em.body() << "  " << ok << " = icmp ne i32 " << eq << ", 0\n"
                                          << "  br i1 " << ok << ", label %" << bb_hit << ", label %" << bb_nxt << "\n";
                            }
                        }
                    }
                }
                if (!handled) em.body() << "  br label %" << bb_nxt << "\n";
            } else {
                em.body() << "  br label %" << bb_nxt << "\n";
            }

            em.body() << bb_hit << ":\n"
                      << "  store i32 " << i << ", ptr " << res_slot << ", align 4\n"
                      << "  br label %" << bb_done << "\n"
                      << bb_nxt << ":\n";
        }
        em.body() << "  br label %" << bb_done << "\n"
                  << bb_done << ":\n";
        std::string rv = em.next_reg();
        em.body() << "  " << rv << " = load i32, ptr " << res_slot << ", align 4\n";
        store_slot(em, "%S_" + std::to_string(base), "I", rv);
        return false;
    }

    std::string ms = em.intern_cstr("Unsupported invokedynamic bootstrap: " + bm.owner + "." + bm.name);
    em.decl_fn("mcjc_throw_icce", "void", "ptr", false, true, false);
    llvm_emit_call(em, "void", "mcjc_throw_icce", "ptr " + ms, unwind_lpad, true, false);
    return true;
}

bool emit_llvm_condy_ldc(LlvmTuEmitter& em, const AotContext& ctx, const ParsedClass& cls,
                         uint16_t cp_idx, int sp, const std::string& unwind_lpad) {
    uint16_t bsm_idx = 0;
    std::string name, desc;
    if (!decode_indy_or_condy(cls, cp_idx, 17, bsm_idx, name, desc)) {
        std::string ms = em.intern_cstr("Invalid ConstantDynamic entry");
        em.decl_fn("mcjc_throw_icce", "void", "ptr", false, true, false);
        llvm_emit_call(em, "void", "mcjc_throw_icce", "ptr " + ms, unwind_lpad, true, false);
        return true;
    }
    const auto& bm = cls.bootstrap_methods[bsm_idx];
    if (bm.owner == "java/lang/invoke/ConstantBootstraps") {
        if (bm.name == "nullConstant") {
            store_slot(em, "%S_" + std::to_string(sp), "Ljava/lang/Object;", "null");
            return false;
        }
        if (bm.name == "primitiveClass" && !name.empty()) {
            std::string ci = llvm_emit_ci_ptr(em, ctx, name, unwind_lpad);
            em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
            std::string co = llvm_emit_call(em, "ptr", "mcjc_get_class_obj", "ptr " + ci, unwind_lpad);
            store_slot(em, "%S_" + std::to_string(sp), "Ljava/lang/Class;", co);
            return false;
        }
        if ((bm.name == "enumConstant" || bm.name == "getStaticFinal") && !desc.empty()) {
            std::string target_cls = (bm.name == "getStaticFinal" && !bm.args.empty())
                ? cls.cp_class(bm.args[0]) : desc_to_internal_type(desc);
            std::string fo;
            if (ctx.resolve_field(target_cls, name, desc, true, fo)) {
                emit_clinit_if_needed(em, ctx, fo, unwind_lpad);
                std::string sf = aot_sfield_name(fo, name, desc);
                std::string ty = llvm_type_for_desc(desc);
                em.decl_global(sf, ty, false);
                std::string v = em.next_reg();
                em.body() << "  " << v << " = load " << ty << ", ptr @" << sf
                          << ", align " << llvm_align_for_desc(desc) << "\n";
                store_slot(em, "%S_" + std::to_string(sp), desc, v);
                return false;
            }
            if (const auto* bsf = ctx.find_builtin_sfield(target_cls, name, desc)) {
                std::string v = emit_builtin_sfield_val(em, ctx, *bsf, unwind_lpad);
                store_slot(em, "%S_" + std::to_string(sp), desc, v);
                return false;
            }
        }
    }
    std::string ms = em.intern_cstr("Unsupported ConstantDynamic bootstrap: " + bm.owner + "." + bm.name);
    em.decl_fn("mcjc_throw_icce", "void", "ptr", false, true, false);
    llvm_emit_call(em, "void", "mcjc_throw_icce", "ptr " + ms, unwind_lpad, true, false);
    return true;
}

// Java uses i32 for all narrow primitives. JNI uses the C ABI, including
// narrow integer extension attributes on SysV x86-64 (not AAPCS64 or Win64).
struct JniType {
    std::string ty;
    const char* ext = "";
    const char* attr = "";
};

JniType jni_type(const LlvmTuEmitter& em, const std::string& desc) {
    if (desc == "Z" || desc == "C" || desc == "B" || desc == "S") {
        bool sign = desc == "B" || desc == "S";
        return {desc == "Z" || desc == "B" ? "i8" : "i16", sign ? "sext" : "zext",
                (em.is_x86_64() && !em.is_windows()) ? (sign ? "signext " : "zeroext ") : ""};
    }
    return {llvm_type_for_desc(desc)};
}

// Use the ordinary method prologue/epilogue, including synchronized monitor
// cleanup on Java exceptions. Resolution precedes entry into the JNI frame.
std::string emit_jni_call(LlvmTuEmitter& em, const AotContext& ctx, const ParsedClass& cls,
                          const ParsedMethod& m, const std::string& fn_sym,
                          const std::vector<std::string>& params, const std::string& ret_desc,
                          const std::string& lp) {
    const bool is_static = m.access_flags & ACC_STATIC;
    std::string slot = "@.jni_fn." + fn_sym;
    em.add_module_global(slot + " = internal global ptr null, align 8");
    em.decl_fn("mcjc_jni_resolve", "ptr", "ptr, ptr, ptr, i32, ptr");
    em.body() << "  br label %jni_lookup\n"
              << "jni_lookup:\n"
              << "  %cached = load atomic ptr, ptr " << slot << " acquire, align 8\n"
              << "  %missing = icmp eq ptr %cached, null\n"
              << "  br i1 %missing, label %jni_slow, label %jni_call" << em.cold_edge(true) << "\n"
              << "jni_slow:\n";
    std::string resolve_args = "ptr " + em.intern_cstr(cls.name) + ", ptr " + em.intern_cstr(m.name) +
                               ", ptr " + em.intern_cstr(m.descriptor) + ", i32 " + (is_static ? "1" : "0") +
                               ", ptr " + slot;
    auto fn = llvm_emit_call(em, "ptr", "mcjc_jni_resolve", resolve_args, lp);
    em.body() << "  br label %jni_found\n"
              << "jni_found:\n"
              << "  br label %jni_call\n"
              << "jni_call:\n"
              << "  %native = phi ptr [ %cached, %jni_lookup ], [ " << fn << ", %jni_found ]\n";

    std::string receiver = "%p_this";
    if (is_static) {
        auto ci = llvm_emit_ci_ptr(em, ctx, cls.name, lp);
        em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
        receiver = llvm_emit_call(em, "ptr", "mcjc_get_class_obj", "ptr " + ci, lp);
    }
    em.decl_fn("mcjc_jni_env", "ptr", "");
    auto env = llvm_emit_call(em, "ptr", "mcjc_jni_env", "", lp);
    auto local = [&](const std::string& arg) {
        em.decl_fn("mcjc_jni_local", "void", "ptr");
        llvm_emit_call(em, "void", "mcjc_jni_local", "ptr " + arg, lp);
    };
    if (!is_static) local(receiver); // Class mirrors are already pinned.
    std::string args = "ptr " + env + ", ptr " + receiver;
    for (size_t i = 0; i < params.size(); ++i) {
        auto type = jni_type(em, params[i]);
        std::string arg = "%p_" + std::to_string(i);
        if (is_ref_desc(params[i])) local(arg);
        if (*type.ext) {
            auto narrow = em.next_reg();
            em.body() << "  " << narrow << " = trunc i32 " << arg << " to " << type.ty << "\n";
            arg = narrow;
        }
        args += ", " + type.ty + " " + type.attr + arg;
    }
    auto ret = jni_type(em, ret_desc);
    em.body() << "  " << (ret_desc == "V" ? "" : "%result = ") << "call " << ret.attr << ret.ty
              << " %native(" << args << ")\n";
    // The reference path also unwraps global/weak handles before frame pop.
    if (is_ref_desc(ret_desc)) {
        em.decl_fn("mcjc_jni_return", "ptr", "ptr");
        return llvm_emit_call(em, "ptr", "mcjc_jni_return", "ptr %result", lp);
    }
    em.decl_fn("mcjc_jni_check_exception", "void", "");
    llvm_emit_call(em, "void", "mcjc_jni_check_exception", "", lp);
    if (!*ret.ext) return "%result";
    em.body() << "  %extended = " << ret.ext << " " << ret.ty << " %result to i32\n";
    return "%extended";
}

// Inline array and div/rem helpers used by lazy-frame and inline-fast-ops
// methods so null, bounds, divide-by-zero, and slow array-store paths stay cold.
constexpr int32_t kMcjCidArrZ = 40; // MCJ_CID_ARR_Z in src/native/runtime/mcj_rt.h

enum class PrimArrKind : uint8_t { Uninit = 0, Null = 1, Byte = 2, Bool = 3, Conflict = 4 };

PrimArrKind join_prim_arr(PrimArrKind a, PrimArrKind b) {
    if (a == b) return a;
    if (a == PrimArrKind::Uninit) return b;
    if (b == PrimArrKind::Uninit) return a;
    if (a == PrimArrKind::Null) return b;
    if (b == PrimArrKind::Null) return a;
    return PrimArrKind::Conflict;
}

PrimArrKind desc_prim_arr(std::string_view d) {
    if (d == "[B") return PrimArrKind::Byte;
    if (d == "[Z") return PrimArrKind::Bool;
    return PrimArrKind::Conflict;
}

// Intra-method forward dataflow distinguishing statically known byte[] vs boolean[]
// for shared baload (0x33) and bastore (0x54) opcodes. Returns empty on bailout or
// when no baload/bastore exists; callers treat missing/Uninit/Null/Conflict as unknown.
std::vector<PrimArrKind> analyze_prim_array_kinds(const ParsedClass& cls,
                                                  const ParsedMethod& m,
                                                  const std::vector<std::string>& params,
                                                  const std::vector<int>& depth,
                                                  const std::set<size_t>& label_pcs,
                                                  int nloc, int nstack) {
    const auto& bc = m.code.bytecode;
    bool has_ba = false;
    for (size_t pc = 0; pc < bc.size();) {
        size_t len = aot_jvm_insn_len(bc, pc);
        if (!len || pc + len > bc.size()) return {};
        if (depth[pc] >= 0) {
            uint8_t op = bc[pc];
            if (op == 0x33 || op == 0x54) has_ba = true;
            if (op == 0xA8 || op == 0xA9 || op == 0xC9 ||
                (op == 0xC4 && pc + 1 < bc.size() && bc[pc + 1] == 0xA9)) {
                return {};
            }
        }
        pc += len;
    }
    if (!has_ba || nloc <= 0 || nstack <= 0) return {};
    const size_t stride = static_cast<size_t>(nloc + nstack);
    if (stride * label_pcs.size() > 4000000u) return {};

    struct BlockState {
        std::vector<PrimArrKind> locals;
        std::vector<PrimArrKind> stack;
        int sp = 0;
        bool in_q = false;
    };
    std::unordered_map<size_t, BlockState> states;
    states.reserve(label_pcs.size());
    std::queue<size_t> work;
    std::vector<PrimArrKind> arr_kind(bc.size(), PrimArrKind::Uninit);

    auto merge_into = [&](size_t target, int sp, const std::vector<PrimArrKind>& loc,
                          const std::vector<PrimArrKind>& stk, bool is_ex) -> bool {
        if (target >= bc.size() || depth[target] != sp || sp < 0 || sp > nstack) return false;
        auto [it, inserted] = states.try_emplace(target);
        BlockState& st = it->second;
        bool changed = inserted;
        if (inserted) {
            st.sp = sp;
            st.locals = loc;
            st.stack.assign(static_cast<size_t>(sp), PrimArrKind::Conflict);
            if (!is_ex) {
                for (int i = 0; i < sp; ++i) st.stack[static_cast<size_t>(i)] = stk[static_cast<size_t>(i)];
            }
        } else {
            for (int i = 0; i < nloc; ++i) {
                PrimArrKind j = join_prim_arr(st.locals[static_cast<size_t>(i)], loc[static_cast<size_t>(i)]);
                if (j != st.locals[static_cast<size_t>(i)]) {
                    st.locals[static_cast<size_t>(i)] = j;
                    changed = true;
                }
            }
            if (!is_ex) {
                for (int i = 0; i < sp; ++i) {
                    PrimArrKind j = join_prim_arr(st.stack[static_cast<size_t>(i)], stk[static_cast<size_t>(i)]);
                    if (j != st.stack[static_cast<size_t>(i)]) {
                        st.stack[static_cast<size_t>(i)] = j;
                        changed = true;
                    }
                }
            }
        }
        if (changed && !st.in_q) {
            st.in_q = true;
            work.push(target);
        }
        return true;
    };

    std::vector<PrimArrKind> init_loc(static_cast<size_t>(nloc), PrimArrKind::Uninit);
    int li = 0;
    if (!(m.access_flags & ACC_STATIC)) {
        if (li < nloc) init_loc[static_cast<size_t>(li)] = PrimArrKind::Conflict;
        ++li;
    }
    for (const auto& pd : params) {
        bool wide = is_wide_desc(pd);
        if (li < nloc) init_loc[static_cast<size_t>(li)] = wide ? PrimArrKind::Conflict : desc_prim_arr(pd);
        if (wide && li + 1 < nloc) init_loc[static_cast<size_t>(li + 1)] = PrimArrKind::Conflict;
        li += wide ? 2 : 1;
    }
    std::vector<PrimArrKind> empty_stk;
    if (!merge_into(0, 0, init_loc, empty_stk, false)) return {};

    std::vector<PrimArrKind> loc(static_cast<size_t>(nloc));
    std::vector<PrimArrKind> stk(static_cast<size_t>(nstack));
    const bool has_ex = !m.code.exceptions.empty();
    size_t steps = 0;
    const size_t max_steps = std::max<size_t>(bc.size() * 64u, 65536u);

    auto set_loc = [&](int idx, PrimArrKind k) -> bool {
        if (idx < 0 || idx >= nloc) return false;
        loc[static_cast<size_t>(idx)] = k;
        return true;
    };
    auto get_loc = [&](int idx, PrimArrKind& out) -> bool {
        if (idx < 0 || idx >= nloc) return false;
        out = loc[static_cast<size_t>(idx)];
        return true;
    };

    while (!work.empty()) {
        size_t bpc = work.front();
        work.pop();
        auto& st = states[bpc];
        st.in_q = false;
        int sp = st.sp;
        std::copy(st.locals.begin(), st.locals.end(), loc.begin());
        for (int i = 0; i < sp; ++i) stk[static_cast<size_t>(i)] = st.stack[static_cast<size_t>(i)];

        size_t pc = bpc;
        while (pc < bc.size()) {
            if (++steps > max_steps) return {};
            if (pc != bpc && label_pcs.contains(pc)) {
                if (!merge_into(pc, sp, loc, stk, false)) return {};
                break;
            }
            if (depth[pc] != sp) return {};
            size_t len = aot_jvm_insn_len(bc, pc);
            if (!len || pc + len > bc.size()) return {};
            if (has_ex) {
                for (const auto& ex : m.code.exceptions) {
                    if (pc >= ex.start_pc && pc < ex.end_pc) {
                        if (!merge_into(ex.handler_pc, 1, loc, empty_stk, true)) return {};
                    }
                }
            }
            uint8_t op = bc[pc];
            auto push1 = [&](PrimArrKind k) -> bool {
                if (sp >= nstack) return false;
                stk[static_cast<size_t>(sp++)] = k;
                return true;
            };
            auto push2_c = [&]() -> bool {
                if (sp + 1 >= nstack) return false;
                stk[static_cast<size_t>(sp++)] = PrimArrKind::Conflict;
                stk[static_cast<size_t>(sp++)] = PrimArrKind::Conflict;
                return true;
            };
            auto pop_n = [&](int n) -> bool {
                if (sp < n) return false;
                sp -= n;
                return true;
            };
            bool ft = true;
            switch (op) {
                case 0x00: break;
                case 0x01: if (!push1(PrimArrKind::Null)) return {}; break;
                case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                case 0x0B: case 0x0C: case 0x0D: case 0x10: case 0x11: case 0x12: case 0x13:
                case 0x15: case 0x17:
                case 0x1A: case 0x1B: case 0x1C: case 0x1D:
                case 0x22: case 0x23: case 0x24: case 0x25: case 0xBB:
                    if (!push1(PrimArrKind::Conflict)) return {};
                    break;
                case 0x09: case 0x0A: case 0x0E: case 0x0F: case 0x14:
                case 0x16: case 0x18:
                case 0x1E: case 0x1F: case 0x20: case 0x21:
                case 0x26: case 0x27: case 0x28: case 0x29:
                    if (!push2_c()) return {};
                    break;
                case 0x19: {
                    PrimArrKind k;
                    if (!get_loc(bc[pc + 1], k) || !push1(k)) return {};
                    break;
                }
                case 0x2A: case 0x2B: case 0x2C: case 0x2D: {
                    PrimArrKind k;
                    if (!get_loc(op - 0x2A, k) || !push1(k)) return {};
                    break;
                }
                case 0x33:
                    if (sp < 2) return {};
                    arr_kind[pc] = join_prim_arr(arr_kind[pc], stk[static_cast<size_t>(sp - 2)]);
                    [[fallthrough]];
                case 0x2E: case 0x30: case 0x32: case 0x34: case 0x35:
                    if (!pop_n(2) || !push1(PrimArrKind::Conflict)) return {};
                    break;
                case 0x2F: case 0x31:
                    if (!pop_n(2) || !push2_c()) return {};
                    break;
                case 0x36: case 0x38:
                    if (!pop_n(1) || !set_loc(bc[pc + 1], PrimArrKind::Conflict)) return {};
                    break;
                case 0x37: case 0x39:
                    if (!pop_n(2) || !set_loc(bc[pc + 1], PrimArrKind::Conflict) ||
                        !set_loc(bc[pc + 1] + 1, PrimArrKind::Conflict)) return {};
                    break;
                case 0x3A:
                    if (sp < 1 || !set_loc(bc[pc + 1], stk[static_cast<size_t>(sp - 1)])) return {};
                    --sp; break;
                case 0x3B: case 0x3C: case 0x3D: case 0x3E:
                    if (!pop_n(1) || !set_loc(op - 0x3B, PrimArrKind::Conflict)) return {};
                    break;
                case 0x3F: case 0x40: case 0x41: case 0x42:
                    if (!pop_n(2) || !set_loc(op - 0x3F, PrimArrKind::Conflict) ||
                        !set_loc(op - 0x3F + 1, PrimArrKind::Conflict)) return {};
                    break;
                case 0x43: case 0x44: case 0x45: case 0x46:
                    if (!pop_n(1) || !set_loc(op - 0x43, PrimArrKind::Conflict)) return {};
                    break;
                case 0x47: case 0x48: case 0x49: case 0x4A:
                    if (!pop_n(2) || !set_loc(op - 0x47, PrimArrKind::Conflict) ||
                        !set_loc(op - 0x47 + 1, PrimArrKind::Conflict)) return {};
                    break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E:
                    if (sp < 1 || !set_loc(op - 0x4B, stk[static_cast<size_t>(sp - 1)])) return {};
                    --sp; break;
                case 0x54:
                    if (sp < 3) return {};
                    arr_kind[pc] = join_prim_arr(arr_kind[pc], stk[static_cast<size_t>(sp - 3)]);
                    [[fallthrough]];
                case 0x4F: case 0x51: case 0x53: case 0x55: case 0x56:
                    if (!pop_n(3)) return {};
                    break;
                case 0x50: case 0x52:
                    if (!pop_n(4)) return {};
                    break;
                case 0x57: if (!pop_n(1)) return {}; break;
                case 0x58: if (!pop_n(2)) return {}; break;
                case 0x59:
                    if (sp < 1 || !push1(stk[static_cast<size_t>(sp - 1)])) return {};
                    break;
                case 0x5A: {
                    if (sp < 2 || sp >= nstack) return {};
                    PrimArrKind a = stk[sp - 2], b = stk[sp - 1];
                    stk[sp - 2] = b; stk[sp - 1] = a; stk[sp] = b; ++sp; break;
                }
                case 0x5B: {
                    if (sp < 3 || sp >= nstack) return {};
                    PrimArrKind a = stk[sp - 3], b = stk[sp - 2], c = stk[sp - 1];
                    stk[sp - 3] = c; stk[sp - 2] = a; stk[sp - 1] = b; stk[sp] = c; ++sp; break;
                }
                case 0x5C: {
                    if (sp < 2 || sp + 1 >= nstack) return {};
                    PrimArrKind a = stk[sp - 2], b = stk[sp - 1];
                    stk[sp] = a; stk[sp + 1] = b; sp += 2; break;
                }
                case 0x5D: {
                    if (sp < 3 || sp + 1 >= nstack) return {};
                    PrimArrKind a = stk[sp - 3], b = stk[sp - 2], c = stk[sp - 1];
                    stk[sp - 3] = b; stk[sp - 2] = c; stk[sp - 1] = a; stk[sp] = b; stk[sp + 1] = c; sp += 2; break;
                }
                case 0x5E: {
                    if (sp < 4 || sp + 1 >= nstack) return {};
                    PrimArrKind a = stk[sp - 4], b = stk[sp - 3], c = stk[sp - 2], d = stk[sp - 1];
                    stk[sp - 4] = c; stk[sp - 3] = d; stk[sp - 2] = a; stk[sp - 1] = b; stk[sp] = c; stk[sp + 1] = d;
                    sp += 2; break;
                }
                case 0x5F:
                    if (sp < 2) return {};
                    std::swap(stk[sp - 2], stk[sp - 1]); break;
                case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
                case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
                case 0x7C: case 0x7E: case 0x80: case 0x82:
                case 0x88: case 0x89: case 0x8E: case 0x90: case 0x95: case 0x96:
                    if (!pop_n(2) || !push1(PrimArrKind::Conflict)) return {};
                    break;
                case 0x79: case 0x7B: case 0x7D:
                    if (!pop_n(3) || !push2_c()) return {};
                    break;
                case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
                case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83:
                    if (!pop_n(4) || !push2_c()) return {};
                    break;
                case 0x74: case 0x76: case 0x86: case 0x8B: case 0x91: case 0x92: case 0x93:
                case 0xBD: case 0xBE: case 0xC1:
                    if (!pop_n(1) || !push1(PrimArrKind::Conflict)) return {};
                    break;
                case 0x75: case 0x77: case 0x8A: case 0x8F:
                    if (!pop_n(2) || !push2_c()) return {};
                    break;
                case 0x84:
                    if (!set_loc(bc[pc + 1], PrimArrKind::Conflict)) return {};
                    break;
                case 0x85: case 0x87: case 0x8C: case 0x8D:
                    if (!pop_n(1) || !push2_c()) return {};
                    break;
                case 0x94: case 0x97: case 0x98:
                    if (!pop_n(4) || !push1(PrimArrKind::Conflict)) return {};
                    break;
                case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
                case 0xC6: case 0xC7: {
                    if (!pop_n(1)) return {};
                    size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                    if (!merge_into(t, sp, loc, stk, false)) return {};
                    break;
                }
                case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
                case 0xA5: case 0xA6: {
                    if (!pop_n(2)) return {};
                    size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                    if (!merge_into(t, sp, loc, stk, false)) return {};
                    break;
                }
                case 0xA7: {
                    size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                    if (!merge_into(t, sp, loc, stk, false)) return {};
                    ft = false; break;
                }
                case 0xC8: {
                    size_t t = size_t(int32_t(pc) + rd_i4(bc, pc + 1));
                    if (!merge_into(t, sp, loc, stk, false)) return {};
                    ft = false; break;
                }
                case 0xAA: {
                    if (!pop_n(1)) return {};
                    size_t p = (pc + 4) & ~size_t(3);
                    if (!merge_into(size_t(int32_t(pc) + rd_i4(bc, p)), sp, loc, stk, false)) return {};
                    int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
                    for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k) {
                        if (!merge_into(size_t(int32_t(pc) + rd_i4(bc, p + 12 + size_t(k) * 4)),
                                        sp, loc, stk, false)) return {};
                    }
                    ft = false; break;
                }
                case 0xAB: {
                    if (!pop_n(1)) return {};
                    size_t p = (pc + 4) & ~size_t(3);
                    if (!merge_into(size_t(int32_t(pc) + rd_i4(bc, p)), sp, loc, stk, false)) return {};
                    int32_t np = rd_i4(bc, p + 4);
                    for (int32_t k = 0; k < np; ++k) {
                        if (!merge_into(size_t(int32_t(pc) + rd_i4(bc, p + 8 + size_t(k) * 8 + 4)),
                                        sp, loc, stk, false)) return {};
                    }
                    ft = false; break;
                }
                case 0xAC: case 0xAD: case 0xAE: case 0xAF: case 0xB0: case 0xB1: case 0xBF:
                    ft = false; break;
                case 0xB2: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (is_wide_desc(dc)) { if (!push2_c()) return {}; }
                    else { if (!push1(desc_prim_arr(dc))) return {}; }
                    break;
                }
                case 0xB3: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (!pop_n(is_wide_desc(dc) ? 2 : 1)) return {};
                    break;
                }
                case 0xB4: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (!pop_n(1)) return {};
                    if (is_wide_desc(dc)) { if (!push2_c()) return {}; }
                    else { if (!push1(desc_prim_arr(dc))) return {}; }
                    break;
                }
                case 0xB5: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (!pop_n(is_wide_desc(dc) ? 3 : 2)) return {};
                    break;
                }
                case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    int pops = (op != 0xB8) ? 1 : 0;
                    for (const auto& pd : parse_method_param_descs(dc)) pops += is_wide_desc(pd) ? 2 : 1;
                    if (!pop_n(pops)) return {};
                    std::string rt = parse_method_return_desc(dc);
                    if (rt != "V") {
                        if (is_wide_desc(rt)) { if (!push2_c()) return {}; }
                        else { if (!push1(desc_prim_arr(rt))) return {}; }
                    }
                    break;
                }
                case 0xBA: {
                    std::string dc = cp_indy_desc(cls, rd_u2(bc, pc + 1));
                    int pops = 0;
                    for (const auto& pd : parse_method_param_descs(dc)) pops += is_wide_desc(pd) ? 2 : 1;
                    if (!pop_n(pops)) return {};
                    std::string rt = parse_method_return_desc(dc);
                    if (rt != "V") {
                        if (is_wide_desc(rt)) { if (!push2_c()) return {}; }
                        else { if (!push1(PrimArrKind::Conflict)) return {}; }
                    }
                    break;
                }
                case 0xBC: {
                    uint8_t at = bc[pc + 1];
                    PrimArrKind k = (at == 4) ? PrimArrKind::Bool
                                  : (at == 8) ? PrimArrKind::Byte : PrimArrKind::Conflict;
                    if (!pop_n(1) || !push1(k)) return {};
                    break;
                }
                case 0xC0: {
                    std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                    if (!pop_n(1) || !push1(desc_prim_arr(cn))) return {};
                    break;
                }
                case 0xC2: case 0xC3:
                    if (!pop_n(1)) return {};
                    break;
                case 0xC4: {
                    uint8_t sub = bc[pc + 1];
                    int idx = rd_u2(bc, pc + 2);
                    if (sub == 0x15 || sub == 0x17) { if (!push1(PrimArrKind::Conflict)) return {}; }
                    else if (sub == 0x16 || sub == 0x18) { if (!push2_c()) return {}; }
                    else if (sub == 0x19) { PrimArrKind k; if (!get_loc(idx, k) || !push1(k)) return {}; }
                    else if (sub == 0x36 || sub == 0x38) {
                        if (!pop_n(1) || !set_loc(idx, PrimArrKind::Conflict)) return {};
                    } else if (sub == 0x37 || sub == 0x39) {
                        if (!pop_n(2) || !set_loc(idx, PrimArrKind::Conflict) ||
                            !set_loc(idx + 1, PrimArrKind::Conflict)) return {};
                    } else if (sub == 0x3A) {
                        if (sp < 1 || !set_loc(idx, stk[static_cast<size_t>(sp - 1)])) return {};
                        --sp;
                    } else if (sub == 0x84) {
                        if (!set_loc(idx, PrimArrKind::Conflict)) return {};
                    } else {
                        return {};
                    }
                    break;
                }
                case 0xC5:
                    if (!pop_n(bc[pc + 3]) || !push1(PrimArrKind::Conflict)) return {};
                    break;
                default:
                    return {};
            }
            if (!ft) break;
            pc += len;
        }
    }
    return arr_kind;
}

enum class EaKind : uint8_t { Obj, PrimArray, ObjArray, Lambda, Iter };

enum class EaIterKind : uint8_t { None, Iterable, ListIter0, ListIterIdx, MapKeys, MapEntries, MapValues };

struct EaFusedMapIter {
    EaIterKind kind = EaIterKind::None;
    uint8_t skip_len = 0; // byte length of the fused trailing iterator() instruction
};

struct EaSlot {
    uint32_t slot_id = 0;
    uint32_t alloc_bytes = 0;
    EaKind kind = EaKind::Obj;
    uint8_t atype = 0;
    int32_t arr_len = 0;
    uint32_t hdr_sz = 0;
    int32_t lam_id = -1;
    EaIterKind iter_kind = EaIterKind::None;
};

struct MethodEscapePlan {
    std::unordered_map<size_t, EaSlot> by_pc;
    std::unordered_map<size_t, EaFusedMapIter> fused_map_iter;
    std::vector<EaSlot> slots;
    std::unordered_set<size_t> stack_array_access_pcs;
};

struct EaLocBits {
    uint64_t w[4] = {};
    bool test(int i) const { return (w[static_cast<unsigned>(i) >> 6] & (1ULL << (static_cast<unsigned>(i) & 63u))) != 0ULL; }
    void set(int i) { w[static_cast<unsigned>(i) >> 6] |= (1ULL << (static_cast<unsigned>(i) & 63u)); }
    void or_with(const EaLocBits& o) {
        w[0] |= o.w[0]; w[1] |= o.w[1]; w[2] |= o.w[2]; w[3] |= o.w[3];
    }
    bool operator!=(const EaLocBits& o) const {
        return w[0] != o.w[0] || w[1] != o.w[1] || w[2] != o.w[2] || w[3] != o.w[3];
    }
};

MethodEscapePlan analyze_method_escape(const AotContext& ctx, const LlvmLayoutTable& lay,
                                       const ParsedClass& cls, const ParsedMethod& m,
                                       const std::vector<std::string>& params,
                                       const std::vector<int>& depth,
                                       const std::set<size_t>& label_pcs,
                                       int nloc, int nstack) {
    constexpr uint32_t kEaMaxObjBytes = 256u;
    constexpr uint32_t kEaMaxMethodBytes = 1024u;
    constexpr size_t kEaMaxCandidates = 63u;
    constexpr uint64_t kOtherRef = 1ULL << 63;
    constexpr uint64_t kCandMask = ~kOtherRef;

    const auto& bc = m.code.bytecode;
    if (ctx.open_world || !ctx.opts.escape_analysis || bc.empty() || nloc <= 0 || nloc > 256 || nstack <= 0) {
        return {};
    }

    auto is_ref = [](std::string_view d) { return !d.empty() && (d[0] == 'L' || d[0] == '['); };
    auto ctz64 = [](uint64_t v) -> size_t {
        size_t n = 0;
        while ((v & 1ULL) == 0ULL) { v >>= 1; ++n; }
        return n;
    };
    auto is_single_cand = [&](uint64_t v) -> bool {
        return (v & kCandMask) != 0ULL && (v & (v - 1ULL)) == 0ULL;
    };

    struct EaCand {
        size_t pc = 0;
        EaKind kind = EaKind::Obj;
        uint8_t atype = 0;
        int32_t arr_len = 0;
        uint32_t hdr_sz = 0;
        uint32_t alloc_bytes = 0;
        int32_t lam_id = -1;
        bool is_std_lambda = false;
        std::string type_name;
        EaIterKind iter_kind = EaIterKind::None;
    };

    constexpr uint32_t kEaStackIterBytes = 48u;
    const bool allow_iter_ea = !ctx.is_plugin();
    auto is_iter_owner = [](std::string_view o) -> bool {
        return o == "java/lang/Iterable" || o == "java/util/Collection" || o == "java/util/Set" ||
               o == "java/util/List" || o == "java/util/Queue" || o == "java/util/Deque" ||
               o == "java/util/SortedSet" || o == "java/util/NavigableSet" ||
               o == "java/util/SequencedCollection" || o == "java/util/SequencedSet" ||
               o == "java/util/AbstractCollection" || o == "java/util/AbstractList" ||
               o == "java/util/AbstractSequentialList" || o == "java/util/AbstractSet" ||
               o == "java/util/AbstractQueue" || o == "java/util/ArrayList" ||
               o == "java/util/LinkedList" || o == "java/util/ArrayDeque" ||
               o == "java/util/HashSet" || o == "java/util/LinkedHashSet" ||
               o == "java/util/TreeSet" || o == "java/util/EnumSet" ||
               o == "java/util/Vector" || o == "java/util/Stack" ||
               o == "java/util/PriorityQueue" || o == "java/util/ServiceLoader" ||
               o == "java/util/concurrent/CopyOnWriteArrayList" ||
               o == "java/util/concurrent/CopyOnWriteArraySet" ||
               o == "java/util/concurrent/ConcurrentLinkedQueue" ||
               o == "java/util/concurrent/ConcurrentLinkedDeque" ||
               o == "java/util/concurrent/ConcurrentSkipListSet" ||
               o == "java/util/concurrent/LinkedBlockingQueue" ||
               o == "java/util/concurrent/PriorityBlockingQueue" ||
               o == "java/util/concurrent/ConcurrentHashMap$KeySetView";
    };
    auto is_list_iter_owner = [](std::string_view o) -> bool {
        return o == "java/util/List" || o == "java/util/AbstractList" ||
               o == "java/util/AbstractSequentialList" || o == "java/util/ArrayList" ||
               o == "java/util/LinkedList" || o == "java/util/Vector" ||
               o == "java/util/Stack" || o == "java/util/concurrent/CopyOnWriteArrayList";
    };
    auto is_map_view_owner = [](std::string_view o) -> bool {
        return o == "java/util/Map" || o == "java/util/SortedMap" || o == "java/util/NavigableMap" ||
               o == "java/util/SequencedMap" || o == "java/util/AbstractMap" ||
               o == "java/util/HashMap" || o == "java/util/LinkedHashMap" ||
               o == "java/util/IdentityHashMap" || o == "java/util/TreeMap" ||
               o == "java/util/WeakHashMap" || o == "java/util/EnumMap" ||
               o == "java/util/Hashtable" || o == "java/util/Properties" ||
               o == "java/util/concurrent/ConcurrentMap" ||
               o == "java/util/concurrent/ConcurrentHashMap" ||
               o == "java/util/concurrent/ConcurrentSkipListMap" ||
               o == "java/util/jar/Attributes";
    };
    auto is_view_iter_owner = [](std::string_view o) -> bool {
        return o == "java/lang/Iterable" || o == "java/util/Collection" || o == "java/util/Set" ||
               o == "java/util/SortedSet" || o == "java/util/NavigableSet" ||
               o == "java/util/SequencedCollection" || o == "java/util/SequencedSet";
    };
    auto is_safe_iter_op = [](std::string_view o, std::string_view n, std::string_view dc) -> bool {
        if (n == "getClass" && dc == "()Ljava/lang/Class;") return true;
        if (o == "java/util/Iterator" || o == "java/util/ListIterator") {
            if ((n == "hasNext" && dc == "()Z") ||
                (n == "next" && dc == "()Ljava/lang/Object;") ||
                (n == "remove" && dc == "()V")) {
                return true;
            }
        }
        if (o == "java/util/ListIterator") {
            return (n == "hasPrevious" && dc == "()Z") ||
                   (n == "previous" && dc == "()Ljava/lang/Object;") ||
                   (n == "nextIndex" && dc == "()I") ||
                   (n == "previousIndex" && dc == "()I") ||
                   (n == "set" && dc == "(Ljava/lang/Object;)V") ||
                   (n == "add" && dc == "(Ljava/lang/Object;)V");
        }
        return false;
    };
    auto same_ex_handlers = [&](size_t a, size_t b) -> bool {
        for (const auto& ex : m.code.exceptions) {
            if ((a >= ex.start_pc && a < ex.end_pc) != (b >= ex.start_pc && b < ex.end_pc)) {
                return false;
            }
        }
        return true;
    };

    std::vector<EaCand> cands;
    std::unordered_map<size_t, size_t> cand_idx;
    std::unordered_map<size_t, EaFusedMapIter> fused_map_iter;
    std::vector<size_t> insn_pcs;
    insn_pcs.reserve(bc.size() / 2 + 1);

    bool have_prev_int = false;
    int32_t prev_int = 0;
    for (size_t pc = 0; pc < bc.size();) {
        size_t len = aot_jvm_insn_len(bc, pc);
        if (!len || pc + len > bc.size()) return {};
        uint8_t op = bc[pc];
        if (op == 0xA8 || op == 0xA9 || op == 0xC9 ||
            (op == 0xC4 && pc + 1 < bc.size() && bc[pc + 1] == 0xA9)) {
            return {};
        }
        if (label_pcs.contains(pc) || pc >= depth.size() || depth[pc] < 0) {
            have_prev_int = false;
        }
        if (pc < depth.size() && depth[pc] >= 0) {
            insn_pcs.push_back(pc);
            if (op == 0xBB && cands.size() < kEaMaxCandidates) {
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                const ParsedClass* tc = ctx.find_class(cn);
                const auto* cl = lay.find_class_layout(cn);
                if (tc && !(tc->access_flags & (ACC_INTERFACE | ACC_ABSTRACT)) &&
                    !ctx.find_builtin_class(cn) && cl && cl->base_kind == MCJ_BK_OBJ &&
                    cl->total_size > 0 && cl->total_size <= kEaMaxObjBytes) {
                    cand_idx[pc] = cands.size();
                    cands.push_back({pc, EaKind::Obj, 0, 0, lay.target().base_user_offset[MCJ_BK_OBJ],
                                     align_up(cl->total_size, 16u), -1, false, std::move(cn)});
                }
            } else if (op == 0xBC && have_prev_int && prev_int >= 0 && !label_pcs.contains(pc) &&
                       cands.size() < kEaMaxCandidates) {
                uint8_t at = bc[pc + 1];
                uint32_t esz = (at == 4 || at == 8) ? 1u
                             : (at == 5 || at == 9) ? 2u
                             : (at == 6 || at == 10) ? 4u
                             : (at == 7 || at == 11) ? 8u : 0u;
                uint32_t hdr = lay.target().sz_prim_array;
                uint64_t total = uint64_t(hdr) + uint64_t(prev_int) * esz;
                if (esz > 0 && hdr > 0 && total <= kEaMaxObjBytes) {
                    cand_idx[pc] = cands.size();
                    cands.push_back({pc, EaKind::PrimArray, at, prev_int, hdr,
                                     align_up(static_cast<uint32_t>(total), 16u), -1, false, ""});
                }
            } else if (op == 0xBD && have_prev_int && prev_int >= 0 && !label_pcs.contains(pc) &&
                       cands.size() < kEaMaxCandidates) {
                uint32_t hdr = lay.target().sz_obj_array;
                uint64_t total = uint64_t(hdr) + uint64_t(prev_int) * 8u;
                if (hdr > 0 && total <= kEaMaxObjBytes) {
                    std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                    cand_idx[pc] = cands.size();
                    cands.push_back({pc, EaKind::ObjArray, 0, prev_int, hdr,
                                     align_up(static_cast<uint32_t>(total), 16u), -1, false, std::move(cn)});
                }
            } else if (op == 0xBA && cands.size() < kEaMaxCandidates) {
                auto iit = ctx.indy_site_map().find(indy_site_key(cls.name, m.name, m.descriptor, pc));
                if (iit != ctx.indy_site_map().end()) {
                    const auto& lam = ctx.indy_lambdas()[static_cast<size_t>(iit->second)];
                    const auto& ll = lay.lambda_layout(lam.id);
                    // Only capturing, non-serializable lambdas with no extra marker interfaces and
                    // a direct McjClassInfo symbol (so no lazy dyn_ifaces init is needed).
                    if (!lam.cap_descs.empty() && lam.extra_ifaces.empty() &&
                        !llvm_direct_ci_sym(ctx, lam.iface_internal).empty() &&
                        ll.total_size > 0 && ll.total_size <= kEaMaxObjBytes &&
                        ll.cap_offsets.size() == lam.cap_descs.size()) {
                        cand_idx[pc] = cands.size();
                        cands.push_back({pc, EaKind::Lambda, 0, 0, lay.target().base_user_offset[MCJ_BK_OBJ],
                                         align_up(ll.total_size, 16u), lam.id,
                                         AotContext::is_std_lambda_iface(lam.iface_internal),
                                         lam.iface_internal});
                    }
                }
            } else if (allow_iter_ea && (op == 0xB6 || op == 0xB9)) {
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                EaIterKind map_ik = EaIterKind::None;
                if (is_map_view_owner(o)) {
                    if (n == "keySet" && dc == "()Ljava/util/Set;") map_ik = EaIterKind::MapKeys;
                    else if (n == "entrySet" && dc == "()Ljava/util/Set;") map_ik = EaIterKind::MapEntries;
                    else if (n == "values" && dc == "()Ljava/util/Collection;") map_ik = EaIterKind::MapValues;
                }
                bool fused = false;
                if (map_ik != EaIterKind::None) {
                    size_t pc2 = pc + len;
                    if (pc2 < bc.size() && pc2 < depth.size() && depth[pc2] >= 0 &&
                        !label_pcs.contains(pc2) && same_ex_handlers(pc, pc2)) {
                        uint8_t op2 = bc[pc2];
                        size_t len2 = aot_jvm_insn_len(bc, pc2);
                        if ((op2 == 0xB6 || op2 == 0xB9) && len2 > 0 && pc2 + len2 <= bc.size()) {
                            std::string o2, n2, dc2; cls.cp_member(rd_u2(bc, pc2 + 1), o2, n2, dc2);
                            if (n2 == "iterator" && dc2 == "()Ljava/util/Iterator;" && is_view_iter_owner(o2)) {
                                fused_map_iter[pc] = {map_ik, static_cast<uint8_t>(len2)};
                                if (cands.size() < kEaMaxCandidates) {
                                    cand_idx[pc] = cands.size();
                                    cands.push_back({pc, EaKind::Iter, 0, 0, 0, kEaStackIterBytes,
                                                     -1, false, "", map_ik});
                                }
                                len += len2;
                                fused = true;
                            }
                        }
                    }
                }
                if (!fused && cands.size() < kEaMaxCandidates) {
                    EaIterKind ik = EaIterKind::None;
                    if (n == "iterator" && dc == "()Ljava/util/Iterator;" && is_iter_owner(o)) {
                        ik = EaIterKind::Iterable;
                    } else if (is_list_iter_owner(o)) {
                        if (n == "listIterator" && dc == "()Ljava/util/ListIterator;") ik = EaIterKind::ListIter0;
                        else if (n == "listIterator" && dc == "(I)Ljava/util/ListIterator;") ik = EaIterKind::ListIterIdx;
                    }
                    if (ik != EaIterKind::None) {
                        cand_idx[pc] = cands.size();
                        cands.push_back({pc, EaKind::Iter, 0, 0, 0, kEaStackIterBytes,
                                         -1, false, "", ik});
                    }
                }
            }
            if (op >= 0x02 && op <= 0x08) {
                prev_int = int32_t(op) - 0x03;
                have_prev_int = true;
            } else if (op == 0x10) {
                prev_int = int32_t(static_cast<int8_t>(bc[pc + 1]));
                have_prev_int = true;
            } else if (op == 0x11) {
                prev_int = int32_t(rd_i2(bc, pc + 1));
                have_prev_int = true;
            } else {
                have_prev_int = false;
            }
        }
        pc += len;
    }
    if (cands.empty()) {
        if (fused_map_iter.empty()) return {};
        MethodEscapePlan plan;
        plan.fused_map_iter = std::move(fused_map_iter);
        return plan;
    }

    // Backward local-variable liveness (prevents dead loop locals from poisoning backedges).
    std::vector<EaLocBits> live_in(bc.size());
    const bool has_ex = !m.code.exceptions.empty();
    auto set_bit = [&](EaLocBits& mask, int idx) -> bool {
        if (idx < 0 || idx >= nloc) return false;
        mask.set(idx);
        return true;
    };
    auto add_succ = [&](EaLocBits& out, int64_t t) -> bool {
        if (t < 0 || static_cast<size_t>(t) >= bc.size()) return false;
        out.or_with(live_in[static_cast<size_t>(t)]);
        return true;
    };
    bool live_changed = true;
    int live_iter = 0;
    constexpr int kMaxLiveIters = 256;
    while (live_changed && live_iter++ < kMaxLiveIters) {
        live_changed = false;
        for (auto it = insn_pcs.rbegin(); it != insn_pcs.rend(); ++it) {
            size_t pc = *it;
            size_t len = aot_jvm_insn_len(bc, pc);
            if (auto fit = fused_map_iter.find(pc); fit != fused_map_iter.end()) {
                len += fit->second.skip_len;
            }
            uint8_t op = bc[pc];
            EaLocBits use, def;
            if (op == 0x15 || op == 0x17 || op == 0x19) {
                if (!set_bit(use, bc[pc + 1])) return {};
            } else if (op == 0x16 || op == 0x18) {
                if (!set_bit(use, bc[pc + 1]) || !set_bit(use, bc[pc + 1] + 1)) return {};
            } else if (op >= 0x1A && op <= 0x1D) {
                if (!set_bit(use, op - 0x1A)) return {};
            } else if (op >= 0x1E && op <= 0x21) {
                if (!set_bit(use, op - 0x1E) || !set_bit(use, op - 0x1E + 1)) return {};
            } else if (op >= 0x22 && op <= 0x25) {
                if (!set_bit(use, op - 0x22)) return {};
            } else if (op >= 0x26 && op <= 0x29) {
                if (!set_bit(use, op - 0x26) || !set_bit(use, op - 0x26 + 1)) return {};
            } else if (op >= 0x2A && op <= 0x2D) {
                if (!set_bit(use, op - 0x2A)) return {};
            } else if (op == 0x36 || op == 0x38 || op == 0x3A) {
                if (!set_bit(def, bc[pc + 1])) return {};
            } else if (op == 0x37 || op == 0x39) {
                if (!set_bit(def, bc[pc + 1]) || !set_bit(def, bc[pc + 1] + 1)) return {};
            } else if (op >= 0x3B && op <= 0x3E) {
                if (!set_bit(def, op - 0x3B)) return {};
            } else if (op >= 0x3F && op <= 0x42) {
                if (!set_bit(def, op - 0x3F) || !set_bit(def, op - 0x3F + 1)) return {};
            } else if (op >= 0x43 && op <= 0x46) {
                if (!set_bit(def, op - 0x43)) return {};
            } else if (op >= 0x47 && op <= 0x4A) {
                if (!set_bit(def, op - 0x47) || !set_bit(def, op - 0x47 + 1)) return {};
            } else if (op >= 0x4B && op <= 0x4E) {
                if (!set_bit(def, op - 0x4B)) return {};
            } else if (op == 0x84) {
                if (!set_bit(use, bc[pc + 1]) || !set_bit(def, bc[pc + 1])) return {};
            } else if (op == 0xC4) {
                uint8_t sub = bc[pc + 1];
                int idx = rd_u2(bc, pc + 2);
                if (sub == 0x15 || sub == 0x17 || sub == 0x19) {
                    if (!set_bit(use, idx)) return {};
                } else if (sub == 0x16 || sub == 0x18) {
                    if (!set_bit(use, idx) || !set_bit(use, idx + 1)) return {};
                } else if (sub == 0x36 || sub == 0x38 || sub == 0x3A) {
                    if (!set_bit(def, idx)) return {};
                } else if (sub == 0x37 || sub == 0x39) {
                    if (!set_bit(def, idx) || !set_bit(def, idx + 1)) return {};
                } else if (sub == 0x84) {
                    if (!set_bit(use, idx) || !set_bit(def, idx)) return {};
                } else {
                    return {};
                }
            }
            EaLocBits out;
            if ((op >= 0x99 && op <= 0xA6) || op == 0xC6 || op == 0xC7) {
                if (!add_succ(out, int64_t(pc) + rd_i2(bc, pc + 1)) ||
                    !add_succ(out, int64_t(pc + len))) return {};
            } else if (op == 0xA7) {
                if (!add_succ(out, int64_t(pc) + rd_i2(bc, pc + 1))) return {};
            } else if (op == 0xC8) {
                if (!add_succ(out, int64_t(pc) + rd_i4(bc, pc + 1))) return {};
            } else if (op == 0xAA) {
                size_t p = (pc + 4u) & ~size_t(3u);
                if (!add_succ(out, int64_t(pc) + rd_i4(bc, p))) return {};
                int32_t lo = rd_i4(bc, p + 4u), hi = rd_i4(bc, p + 8u);
                for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k) {
                    if (!add_succ(out, int64_t(pc) + rd_i4(bc, p + 12u + size_t(k) * 4u))) return {};
                }
            } else if (op == 0xAB) {
                size_t p = (pc + 4u) & ~size_t(3u);
                if (!add_succ(out, int64_t(pc) + rd_i4(bc, p))) return {};
                int32_t np = rd_i4(bc, p + 4u);
                for (int32_t k = 0; k < np; ++k) {
                    if (!add_succ(out, int64_t(pc) + rd_i4(bc, p + 8u + size_t(k) * 8u + 4u))) return {};
                }
            } else if ((op >= 0xAC && op <= 0xB1) || op == 0xBF) {
                // No normal fallthrough.
            } else if (pc + len < bc.size()) {
                out.or_with(live_in[pc + len]);
            }
            if (has_ex) {
                for (const auto& ex : m.code.exceptions) {
                    if (pc >= ex.start_pc && pc < ex.end_pc && ex.handler_pc < bc.size()) {
                        out.or_with(live_in[ex.handler_pc]);
                    }
                }
            }
            EaLocBits in;
            for (int wi = 0; wi < 4; ++wi) in.w[wi] = use.w[wi] | (out.w[wi] & ~def.w[wi]);
            if (in != live_in[pc]) {
                live_in[pc] = in;
                live_changed = true;
            }
        }
    }
    if (live_changed) return {};

    // Forward may-alias dataflow (bits 0..62 = candidates, bit 63 = non-candidate refs).
    const size_t ncands = cands.size();
    if (size_t(nloc + nstack + int(ncands)) * std::max<size_t>(label_pcs.size(), 1u) > 1000000u) return {};
    struct EaState {
        std::vector<uint64_t> loc, stk, celems;
        int sp = -1;
        bool in_q = false;
    };
    std::unordered_map<size_t, EaState> states;
    states.reserve(label_pcs.size() + 2);
    std::vector<size_t> work;
    size_t qh = 0;
    uint64_t escaped = 0ULL;
    uint64_t stores_into[64] = {};

    auto close_reachable = [&](uint64_t roots, const std::vector<uint64_t>& ce) -> uint64_t {
        uint64_t reach = roots & kCandMask;
        uint64_t frontier = reach;
        while (frontier) {
            size_t cid = ctz64(frontier);
            frontier &= (frontier - 1ULL);
            uint64_t nxt = (ce[cid] & kCandMask) & ~reach;
            reach |= nxt;
            frontier |= nxt;
        }
        return reach;
    };
    auto note_merge = [&](uint64_t j) {
        if ((j & kCandMask) && (j & (j - 1ULL)) != 0ULL) {
            escaped |= (j & kCandMask);
        }
    };
    auto merge_into = [&](size_t t, int sp, const std::vector<uint64_t>& loc,
                          const std::vector<uint64_t>& stk, const std::vector<uint64_t>& ce,
                          bool is_ex) -> bool {
        if (t >= bc.size() || sp < 0 || sp > nstack) return false;
        auto [it, ins] = states.try_emplace(t);
        EaState& st = it->second;
        const EaLocBits& live = live_in[t];
        uint64_t inc_roots = 0ULL;
        for (int i = 0; i < nloc; ++i) {
            if (live.test(i)) inc_roots |= loc[size_t(i)];
        }
        if (!is_ex) {
            for (int i = 0; i < sp; ++i) inc_roots |= stk[size_t(i)];
        }
        uint64_t inc_live_c = close_reachable(inc_roots, ce);
        bool chg = ins;
        if (ins) {
            st.sp = sp;
            st.loc.assign(size_t(nloc), 0ULL);
            for (int i = 0; i < nloc; ++i) {
                st.loc[size_t(i)] = live.test(i) ? loc[size_t(i)] : 0ULL;
            }
            st.stk.assign(size_t(sp), 0ULL);
            if (is_ex) {
                if (sp >= 1) st.stk[0] = kOtherRef;
            } else {
                for (int i = 0; i < sp; ++i) st.stk[size_t(i)] = stk[size_t(i)];
            }
            st.celems.assign(ncands, 0ULL);
            for (size_t c = 0; c < ncands; ++c) {
                if (inc_live_c & (1ULL << c)) st.celems[c] = ce[c];
            }
        } else {
            if (st.sp != sp) return false;
            for (int i = 0; i < nloc; ++i) {
                uint64_t inc = live.test(i) ? loc[size_t(i)] : 0ULL;
                uint64_t j = st.loc[size_t(i)] | inc;
                note_merge(j);
                if (j != st.loc[size_t(i)]) { st.loc[size_t(i)] = j; chg = true; }
            }
            if (is_ex) {
                if (sp >= 1) {
                    uint64_t j = st.stk[0] | kOtherRef;
                    note_merge(j);
                    if (j != st.stk[0]) { st.stk[0] = j; chg = true; }
                }
            } else {
                for (int i = 0; i < sp; ++i) {
                    uint64_t j = st.stk[size_t(i)] | stk[size_t(i)];
                    note_merge(j);
                    if (j != st.stk[size_t(i)]) { st.stk[size_t(i)] = j; chg = true; }
                }
            }
            for (size_t c = 0; c < ncands; ++c) {
                if (!(inc_live_c & (1ULL << c))) continue;
                uint64_t j = st.celems[c] | ce[c];
                if (j != st.celems[c]) { st.celems[c] = j; chg = true; }
            }
        }
        if (chg && !st.in_q) {
            st.in_q = true;
            work.push_back(t);
        }
        return true;
    };

    std::vector<uint64_t> init_loc(size_t(nloc), 0ULL);
    int pslot = 0;
    if (!(m.access_flags & ACC_STATIC)) {
        if (pslot < nloc) init_loc[size_t(pslot)] = kOtherRef;
        pslot = 1;
    }
    for (const auto& pd : params) {
        if (is_ref(pd) && pslot < nloc) init_loc[size_t(pslot)] = kOtherRef;
        pslot += is_wide_desc(pd) ? 2 : 1;
    }
    std::vector<uint64_t> empty_stk;
    std::vector<uint64_t> celems(ncands, 0ULL);
    if (!merge_into(0, 0, init_loc, empty_stk, celems, false)) return {};

    std::vector<uint64_t> arr_access_cand(bc.size(), 0ULL);
    std::vector<uint64_t> loc(size_t(nloc), 0ULL);
    std::vector<uint64_t> stk(size_t(nstack), 0ULL);
    const size_t max_steps = std::max<size_t>(bc.size() * 64u, 8192u);
    size_t steps = 0;
    const uint64_t all_cands_mask = (1ULL << ncands) - 1ULL;

    while (qh < work.size()) {
        size_t bpc = work[qh++];
        EaState& st = states[bpc];
        st.in_q = false;
        int sp = st.sp;
        std::copy(st.loc.begin(), st.loc.end(), loc.begin());
        for (int i = 0; i < sp; ++i) stk[size_t(i)] = st.stk[size_t(i)];
        std::copy(st.celems.begin(), st.celems.end(), celems.begin());

        auto push1 = [&](uint64_t v) -> bool { if (sp >= nstack) return false; stk[size_t(sp++)] = v; return true; };
        auto pop1 = [&](uint64_t& v) -> bool { if (sp <= 0) return false; v = stk[size_t(--sp)]; return true; };
        auto popn = [&](int k) -> bool { if (sp < k) return false; sp -= k; return true; };
        bool celems_poisoned = false;
        auto poison_celems = [&](uint64_t mask) {
            for (uint64_t pm = mask & kCandMask; pm;) {
                size_t cid = ctz64(pm);
                pm &= (pm - 1ULL);
                if (!(celems[cid] & kOtherRef)) {
                    celems[cid] |= kOtherRef;
                    celems_poisoned = true;
                }
            }
        };
        auto escape_contents_of = [&](uint64_t roots) {
            // Seed with 1-step children so cyclic candidates (>= 1 hop back to themselves) escape too,
            // and poison celems with kOtherRef on roots and all reachable children so no untracked
            // callee/concurrent write can later alias a pure single-candidate mask.
            uint64_t seed = 0ULL;
            for (uint64_t rm = roots & kCandMask; rm;) {
                size_t cid = ctz64(rm);
                rm &= (rm - 1ULL);
                seed |= (celems[cid] & kCandMask);
                if (!(celems[cid] & kOtherRef)) {
                    celems[cid] |= kOtherRef;
                    celems_poisoned = true;
                }
            }
            if (seed) {
                uint64_t reach = close_reachable(seed, celems);
                escaped |= reach;
                poison_celems(reach);
            }
        };
        auto check_self_live = [&](size_t apc, uint64_t bit) {
            uint64_t roots = 0ULL;
            for (int i = 0; i < sp; ++i) roots |= stk[size_t(i)];
            const EaLocBits& live = live_in[apc];
            for (int k = 0; k < nloc; ++k) {
                if (live.test(k)) roots |= loc[size_t(k)];
            }
            if (close_reachable(roots, celems) & bit) escaped |= bit;
        };

        size_t pc = bpc;
        while (pc < bc.size()) {
            if (++steps > max_steps) return {};
            if (pc != bpc && label_pcs.contains(pc)) {
                if (!merge_into(pc, sp, loc, stk, celems, false)) return {};
                break;
            }
            if (pc >= depth.size() || depth[pc] != sp) return {};
            size_t len = aot_jvm_insn_len(bc, pc);
            if (!len || pc + len > bc.size()) return {};
            uint8_t op = bc[pc];
            auto merge_ex_edges = [&]() -> bool {
                for (const auto& ex : m.code.exceptions) {
                    if (pc >= ex.start_pc && pc < ex.end_pc) {
                        if (!merge_into(ex.handler_pc, 1, loc, empty_stk, celems, true)) return false;
                    }
                }
                return true;
            };
            const bool can_throw = has_ex && opcode_can_throw(op);
            if (can_throw && !merge_ex_edges()) return {};
            celems_poisoned = false;
            bool ft = true;
            uint64_t a = 0, b = 0, c = 0, d = 0;
            switch (op) {
                case 0x00: break;
                case 0x84: if (bc[pc + 1] < nloc) loc[bc[pc + 1]] = 0ULL; break;
                case 0x01: if (!push1(kOtherRef)) return {}; break;
                case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                case 0x0B: case 0x0C: case 0x0D: case 0x10: case 0x11:
                case 0x15: case 0x17:
                case 0x1A: case 0x1B: case 0x1C: case 0x1D:
                case 0x22: case 0x23: case 0x24: case 0x25:
                    if (!push1(0ULL)) return {};
                    break;
                case 0x09: case 0x0A: case 0x0E: case 0x0F: case 0x14:
                case 0x16: case 0x18:
                case 0x1E: case 0x1F: case 0x20: case 0x21:
                case 0x26: case 0x27: case 0x28: case 0x29:
                    if (!push1(0ULL) || !push1(0ULL)) return {};
                    break;
                case 0x12: case 0x13: {
                    uint16_t idx = (op == 0x12) ? bc[pc + 1] : rd_u2(bc, pc + 1);
                    bool prim = (idx < cls.cp.size() && (cls.cp[idx].tag == 3 || cls.cp[idx].tag == 4));
                    if (!push1(prim ? 0ULL : kOtherRef)) return {};
                    break;
                }
                case 0x19:
                    if (bc[pc + 1] >= nloc || !push1(loc[bc[pc + 1]])) return {};
                    break;
                case 0x2A: case 0x2B: case 0x2C: case 0x2D:
                    if ((op - 0x2A) >= nloc || !push1(loc[size_t(op - 0x2A)])) return {};
                    break;
                case 0x2E: case 0x30: case 0x33: case 0x34: case 0x35:
                    if (!pop1(a) || !pop1(b)) return {};
                    arr_access_cand[pc] |= b;
                    if (!push1(0ULL)) return {};
                    break;
                case 0x32: {
                    if (!pop1(a) || !pop1(b)) return {};
                    arr_access_cand[pc] |= b;
                    uint64_t res = kOtherRef;
                    if (is_single_cand(b)) {
                        uint64_t ev = celems[ctz64(b)];
                        res = ev ? ev : kOtherRef;
                    } else if (b & kCandMask) {
                        escape_contents_of(b);
                    }
                    if (!push1(res)) return {};
                    break;
                }
                case 0x2F: case 0x31:
                    if (!pop1(a) || !pop1(b)) return {};
                    arr_access_cand[pc] |= b;
                    if (!push1(0ULL) || !push1(0ULL)) return {};
                    break;
                case 0x36: case 0x38:
                    if (!popn(1) || bc[pc + 1] >= nloc) return {};
                    loc[bc[pc + 1]] = 0ULL; break;
                case 0x37: case 0x39:
                    if (!popn(2) || bc[pc + 1] + 1 >= nloc) return {};
                    loc[bc[pc + 1]] = loc[bc[pc + 1] + 1] = 0ULL; break;
                case 0x3A:
                    if (!pop1(a) || bc[pc + 1] >= nloc) return {};
                    loc[bc[pc + 1]] = a; break;
                case 0x3B: case 0x3C: case 0x3D: case 0x3E:
                    if (!popn(1) || (op - 0x3B) >= nloc) return {};
                    loc[size_t(op - 0x3B)] = 0ULL; break;
                case 0x3F: case 0x40: case 0x41: case 0x42:
                    if (!popn(2) || (op - 0x3F + 1) >= nloc) return {};
                    loc[size_t(op - 0x3F)] = loc[size_t(op - 0x3F + 1)] = 0ULL; break;
                case 0x43: case 0x44: case 0x45: case 0x46:
                    if (!popn(1) || (op - 0x43) >= nloc) return {};
                    loc[size_t(op - 0x43)] = 0ULL; break;
                case 0x47: case 0x48: case 0x49: case 0x4A:
                    if (!popn(2) || (op - 0x47 + 1) >= nloc) return {};
                    loc[size_t(op - 0x47)] = loc[size_t(op - 0x47 + 1)] = 0ULL; break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E:
                    if (!pop1(a) || (op - 0x4B) >= nloc) return {};
                    loc[size_t(op - 0x4B)] = a; break;
                case 0x4F: case 0x51: case 0x54: case 0x55: case 0x56:
                    if (!popn(2) || !pop1(b)) return {};
                    arr_access_cand[pc] |= b; break;
                case 0x50: case 0x52:
                    if (!popn(3) || !pop1(b)) return {};
                    arr_access_cand[pc] |= b; break;
                case 0x53:
                    if (!pop1(a) || !popn(1) || !pop1(b)) return {};
                    arr_access_cand[pc] |= b;
                    if (is_single_cand(b)) {
                        size_t cid = ctz64(b);
                        celems[cid] |= a;
                        stores_into[cid] |= (a & kCandMask);
                    } else {
                        escaped |= (a & kCandMask);
                        escape_contents_of(a);
                        poison_celems(b);
                    }
                    break;
                case 0x57: if (!popn(1)) return {}; break;
                case 0x58: if (!popn(2)) return {}; break;
                case 0x59: if (!pop1(a) || !push1(a) || !push1(a)) return {}; break;
                case 0x5A: if (!pop1(a) || !pop1(b) || !push1(a) || !push1(b) || !push1(a)) return {}; break;
                case 0x5B:
                    if (!pop1(a) || !pop1(b) || !pop1(c) || !push1(a) || !push1(c) || !push1(b) || !push1(a)) return {};
                    break;
                case 0x5C:
                    if (!pop1(a) || !pop1(b) || !push1(b) || !push1(a) || !push1(b) || !push1(a)) return {};
                    break;
                case 0x5D:
                    if (!pop1(a) || !pop1(b) || !pop1(c) || !push1(b) || !push1(a) || !push1(c) || !push1(b) || !push1(a)) return {};
                    break;
                case 0x5E:
                    if (!pop1(a) || !pop1(b) || !pop1(c) || !pop1(d) ||
                        !push1(b) || !push1(a) || !push1(d) || !push1(c) || !push1(b) || !push1(a)) return {};
                    break;
                case 0x5F: if (!pop1(a) || !pop1(b) || !push1(a) || !push1(b)) return {}; break;
                case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
                case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
                case 0x7C: case 0x7E: case 0x80: case 0x82:
                    if (!popn(2) || !push1(0ULL)) return {};
                    break;
                case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
                case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83:
                    if (!popn(4) || !push1(0ULL) || !push1(0ULL)) return {};
                    break;
                case 0x74: case 0x76: case 0x86: case 0x8B: case 0x91: case 0x92: case 0x93:
                    if (!popn(1) || !push1(0ULL)) return {};
                    break;
                case 0x75: case 0x77: case 0x8A: case 0x8F:
                    if (!popn(2) || !push1(0ULL) || !push1(0ULL)) return {};
                    break;
                case 0x79: case 0x7B: case 0x7D:
                    if (!popn(3) || !push1(0ULL) || !push1(0ULL)) return {};
                    break;
                case 0x85: case 0x87: case 0x8C: case 0x8D:
                    if (!popn(1) || !push1(0ULL) || !push1(0ULL)) return {};
                    break;
                case 0x88: case 0x89: case 0x8E: case 0x90: case 0x95: case 0x96:
                    if (!popn(2) || !push1(0ULL)) return {};
                    break;
                case 0x94: case 0x97: case 0x98:
                    if (!popn(4) || !push1(0ULL)) return {};
                    break;
                case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
                case 0xC6: case 0xC7:
                    if (!popn(1) || !merge_into(size_t(int64_t(pc) + rd_i2(bc, pc + 1)), sp, loc, stk, celems, false)) return {};
                    break;
                case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
                    if (!popn(2) || !merge_into(size_t(int64_t(pc) + rd_i2(bc, pc + 1)), sp, loc, stk, celems, false)) return {};
                    break;
                case 0xA5: case 0xA6:
                    if (!pop1(a) || !pop1(b)) return {};
                    escaped |= ((a | b) & kCandMask);
                    escape_contents_of(a | b);
                    if (!merge_into(size_t(int64_t(pc) + rd_i2(bc, pc + 1)), sp, loc, stk, celems, false)) return {};
                    break;
                case 0xA7:
                    if (!merge_into(size_t(int64_t(pc) + rd_i2(bc, pc + 1)), sp, loc, stk, celems, false)) return {};
                    ft = false; break;
                case 0xC8:
                    if (!merge_into(size_t(int64_t(pc) + rd_i4(bc, pc + 1)), sp, loc, stk, celems, false)) return {};
                    ft = false; break;
                case 0xAA: {
                    if (!popn(1)) return {};
                    size_t p = (pc + 4u) & ~size_t(3u);
                    if (!merge_into(size_t(int64_t(pc) + rd_i4(bc, p)), sp, loc, stk, celems, false)) return {};
                    int32_t lo = rd_i4(bc, p + 4u), hi = rd_i4(bc, p + 8u);
                    for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k) {
                        if (!merge_into(size_t(int64_t(pc) + rd_i4(bc, p + 12u + size_t(k) * 4u)),
                                        sp, loc, stk, celems, false)) return {};
                    }
                    ft = false; break;
                }
                case 0xAB: {
                    if (!popn(1)) return {};
                    size_t p = (pc + 4u) & ~size_t(3u);
                    if (!merge_into(size_t(int64_t(pc) + rd_i4(bc, p)), sp, loc, stk, celems, false)) return {};
                    int32_t np = rd_i4(bc, p + 4u);
                    for (int32_t k = 0; k < np; ++k) {
                        if (!merge_into(size_t(int64_t(pc) + rd_i4(bc, p + 8u + size_t(k) * 8u + 4u)),
                                        sp, loc, stk, celems, false)) return {};
                    }
                    ft = false; break;
                }
                case 0xAC: case 0xAE: if (!popn(1)) return {}; ft = false; break;
                case 0xAD: case 0xAF: if (!popn(2)) return {}; ft = false; break;
                case 0xB0:
                    if (!pop1(a)) return {};
                    escaped |= (a & kCandMask);
                    ft = false; break;
                case 0xB1: ft = false; break;
                case 0xB2: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (is_wide_desc(dc)) { if (!push1(0ULL) || !push1(0ULL)) return {}; }
                    else if (!push1(is_ref(dc) ? kOtherRef : 0ULL)) return {};
                    break;
                }
                case 0xB3: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (is_wide_desc(dc)) { if (!popn(2)) return {}; }
                    else { if (!pop1(a)) return {}; escaped |= (a & kCandMask); escape_contents_of(a); }
                    break;
                }
                case 0xB4: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (!pop1(b)) return {};
                    if (is_wide_desc(dc)) { if (!push1(0ULL) || !push1(0ULL)) return {}; }
                    else if (!is_ref(dc)) { if (!push1(0ULL)) return {}; }
                    else {
                        uint64_t res = kOtherRef;
                        if (is_single_cand(b)) {
                            uint64_t ev = celems[ctz64(b)];
                            res = ev ? ev : kOtherRef;
                        } else if (b & kCandMask) {
                            escape_contents_of(b);
                        }
                        if (!push1(res)) return {};
                    }
                    break;
                }
                case 0xB5: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (is_wide_desc(dc)) { if (!popn(3)) return {}; }
                    else {
                        if (!pop1(a) || !pop1(b)) return {};
                        if (is_ref(dc)) {
                            if (is_single_cand(b)) {
                                size_t cid = ctz64(b);
                                celems[cid] |= a;
                                stores_into[cid] |= (a & kCandMask);
                            } else {
                                escaped |= (a & kCandMask);
                                escape_contents_of(a);
                                poison_celems(b);
                            }
                        } else {
                            escaped |= (a & kCandMask);
                            escape_contents_of(a);
                        }
                    }
                    break;
                }
                case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    auto mp = parse_method_param_descs(dc);
                    std::string rt = parse_method_return_desc(dc);
                    bool st_call = (op == 0xB8);
                    int slots = st_call ? 0 : 1;
                    for (const auto& pd : mp) slots += is_wide_desc(pd) ? 2 : 1;
                    if (sp < slots) return {};
                    int base = sp - slots;
                    int cur = base;
                    std::vector<uint64_t> arg_masks;
                    arg_masks.reserve((st_call ? 0u : 1u) + mp.size());
                    if (!st_call) arg_masks.push_back(stk[size_t(cur++)]);
                    for (const auto& pd : mp) {
                        arg_masks.push_back(is_wide_desc(pd) ? 0ULL : stk[size_t(cur)]);
                        cur += is_wide_desc(pd) ? 2 : 1;
                    }
                    auto cit = cand_idx.find(pc);
                    const bool is_iter_cand = (cit != cand_idx.end() && cands[cit->second].kind == EaKind::Iter);
                    if (is_iter_cand) {
                        check_self_live(pc, 1ULL << cit->second);
                    }
                    sp = base;
                    const bool passthrough0 = AotContext::is_passthrough_arg0_builtin(op, o, n, dc) &&
                                              !arg_masks.empty();
                    bool any_cand = false;
                    for (uint64_t am : arg_masks) if (am & kCandMask) { any_cand = true; break; }
                    if (any_cand) {
                        static const std::string kArrCls = "[";
                        const std::string* exact_recv = nullptr;
                        bool direct_lam_sam = false;
                        bool direct_iter_op = false;
                        if (!st_call && !arg_masks.empty() && is_single_cand(arg_masks[0])) {
                            size_t cid = ctz64(arg_masks[0]);
                            if (cands[cid].kind == EaKind::Obj) {
                                exact_recv = &cands[cid].type_name;
                            } else if (cands[cid].kind == EaKind::Lambda) {
                                if (op == 0xB6 || op == 0xB9) {
                                    const auto& lam = ctx.indy_lambdas()[static_cast<size_t>(cands[cid].lam_id)];
                                    if ((n == lam.sam_name && dc == lam.sam_desc) ||
                                        (n == "getClass" && dc == "()Ljava/lang/Class;")) {
                                        direct_lam_sam = true;
                                    } else {
                                        for (const auto& br : lam.bridges) {
                                            if (br.name == n && br.desc == dc) { direct_lam_sam = true; break; }
                                        }
                                    }
                                }
                            } else if (cands[cid].kind == EaKind::Iter) {
                                // Stack-allocated iterators are strictly McjFastIter/McjSingletonIterObj;
                                // custom user Iterators fall back to the heap, so these ops never capture buf.
                                direct_iter_op = (op == 0xB6 || op == 0xB9) && is_safe_iter_op(o, n, dc);
                            } else {
                                exact_recv = &kArrCls;
                            }
                        }
                        uint64_t cm = ctx.callee_noescape_mask(cls, op, o, n, dc, exact_recv, false);
                        bool have_lcm = false;
                        uint64_t lcm = 0ULL;
                        for (size_t k = 0; k < arg_masks.size(); ++k) {
                            uint64_t cmk = arg_masks[k] & kCandMask;
                            if (!cmk) continue;
                            if (passthrough0 && k == 0) continue;
                            bool is_lam_arg = is_single_cand(arg_masks[k]) &&
                                              cands[ctz64(arg_masks[k])].kind == EaKind::Lambda;
                            bool is_std_lam = is_lam_arg && cands[ctz64(arg_masks[k])].is_std_lambda;
                            bool safe = ((direct_lam_sam || direct_iter_op) && k == 0) ||
                                        (k < 64u && (cm & (1ULL << k)) != 0ULL);
                            if (!safe && is_std_lam && k < 64u) {
                                if (!have_lcm) {
                                    lcm = ctx.callee_noescape_mask(cls, op, o, n, dc, exact_recv, true);
                                    have_lcm = true;
                                }
                                safe = (lcm & (1ULL << k)) != 0ULL;
                            }
                            if (!safe) {
                                escaped |= cmk;
                                escape_contents_of(cmk);
                            } else if (!is_lam_arg) {
                                // Callee may read/write fields/elements of a non-lambda container.
                                bool no_field_access =
                                    (k == 0 && ((op == 0xB7 && n == "<init>" && dc == "()V" &&
                                                 (o == "java/lang/Object" || o == "java/lang/Record")) ||
                                                (n == "getClass" && dc == "()Ljava/lang/Class;")));
                                if (!no_field_access) escape_contents_of(cmk);
                            } else {
                                // Invoking a lambda (directly or via a lambda_safe callee) can read/write
                                // fields of captured candidates, including stores made after 0xBA.
                                if (!(k == 0 && n == "getClass" && dc == "()Ljava/lang/Class;")) {
                                    if (uint64_t caps = celems[ctz64(cmk)] & kCandMask) {
                                        escape_contents_of(caps);
                                    }
                                }
                            }
                        }
                    }
                    if (is_iter_cand) {
                        celems[cit->second] = 0ULL;
                        if (!push1(1ULL << cit->second)) return {};
                    } else if (rt != "V") {
                        if (is_wide_desc(rt)) { if (!push1(0ULL) || !push1(0ULL)) return {}; }
                        else if (passthrough0) { if (!push1(arg_masks[0])) return {}; }
                        else if (!push1(is_ref(rt) ? kOtherRef : 0ULL)) return {};
                    }
                    if (auto fit = fused_map_iter.find(pc); fit != fused_map_iter.end()) {
                        len += fit->second.skip_len;
                    }
                    break;
                }
                case 0xBA: {
                    std::string dc = cp_indy_desc(cls, rd_u2(bc, pc + 1));
                    auto mp = parse_method_param_descs(dc);
                    std::string rt = parse_method_return_desc(dc);
                    int slots = 0;
                    for (const auto& pd : mp) slots += is_wide_desc(pd) ? 2 : 1;
                    if (sp < slots) return {};
                    int base = sp - slots;
                    auto cit = cand_idx.find(pc);
                    if (cit != cand_idx.end() && cands[cit->second].kind == EaKind::Lambda &&
                        mp.size() == ctx.indy_lambdas()[static_cast<size_t>(cands[cit->second].lam_id)].cap_descs.size()) {
                        const size_t cid = cit->second;
                        const auto& lam = ctx.indy_lambdas()[static_cast<size_t>(cands[cid].lam_id)];
                        uint8_t impl_op = (lam.impl_ref_kind == 5) ? 0xB6
                                        : (lam.impl_ref_kind == 6) ? 0xB8
                                        : (lam.impl_ref_kind == 7) ? 0xB7
                                        : (lam.impl_ref_kind == 9) ? 0xB9 : 0;
                        uint64_t impl_ne = impl_op
                            ? ctx.callee_noescape_mask(cls, impl_op, lam.impl_owner, lam.impl_name, lam.impl_desc)
                            : 0ULL;
                        std::vector<uint64_t> cap_masks;
                        cap_masks.reserve(mp.size());
                        int cur = base;
                        for (const auto& pd : mp) {
                            cap_masks.push_back(is_wide_desc(pd) ? 0ULL : stk[size_t(cur)]);
                            cur += is_wide_desc(pd) ? 2 : 1;
                        }
                        uint64_t bit = 1ULL << cid;
                        check_self_live(pc, bit);
                        sp = base;
                        celems[cid] = 0ULL;
                        for (size_t i = 0; i < cap_masks.size(); ++i) {
                            uint64_t cmk = cap_masks[i] & kCandMask;
                            if (!cmk) continue;
                            if (i < 64u && (impl_ne & (1ULL << i))) {
                                celems[cid] |= cmk;
                                stores_into[cid] |= cmk;
                                escape_contents_of(cmk);
                            } else {
                                escaped |= cmk;
                                escape_contents_of(cmk);
                            }
                        }
                        if (!push1(bit)) return {};
                    } else {
                        for (int k = 0; k < slots; ++k) {
                            uint64_t v = stk[size_t(base + k)];
                            escaped |= (v & kCandMask);
                            escape_contents_of(v);
                        }
                        sp = base;
                        if (rt != "V") {
                            if (is_wide_desc(rt)) { if (!push1(0ULL) || !push1(0ULL)) return {}; }
                            else if (!push1(is_ref(rt) ? kOtherRef : 0ULL)) return {};
                        }
                    }
                    break;
                }
                case 0xBB: {
                    auto cit = cand_idx.find(pc);
                    if (cit != cand_idx.end()) {
                        uint64_t bit = 1ULL << cit->second;
                        check_self_live(pc, bit);
                        celems[cit->second] = 0ULL;
                        if (!push1(bit)) return {};
                    } else if (!push1(kOtherRef)) return {};
                    break;
                }
                case 0xBC: case 0xBD: {
                    if (!popn(1)) return {};
                    auto cit = cand_idx.find(pc);
                    if (cit != cand_idx.end()) {
                        uint64_t bit = 1ULL << cit->second;
                        check_self_live(pc, bit);
                        celems[cit->second] = 0ULL;
                        if (!push1(bit)) return {};
                    } else if (!push1(kOtherRef)) return {};
                    break;
                }
                case 0xBE:
                    if (!pop1(b)) return {};
                    arr_access_cand[pc] |= b;
                    if (!push1(0ULL)) return {};
                    break;
                case 0xBF:
                    if (!pop1(a)) return {};
                    escaped |= (a & kCandMask);
                    ft = false; break;
                case 0xC0:
                    if (sp < 1) return {};
                    break;
                case 0xC1:
                    if (!popn(1) || !push1(0ULL)) return {};
                    break;
                case 0xC2: case 0xC3:
                    if (!pop1(a)) return {};
                    escaped |= (a & kCandMask);
                    escape_contents_of(a);
                    break;
                case 0xC4: {
                    uint8_t sub = bc[pc + 1];
                    int idx = rd_u2(bc, pc + 2);
                    if (sub == 0x15 || sub == 0x17) { if (!push1(0ULL)) return {}; }
                    else if (sub == 0x16 || sub == 0x18) { if (!push1(0ULL) || !push1(0ULL)) return {}; }
                    else if (sub == 0x19) { if (idx >= nloc || !push1(loc[size_t(idx)])) return {}; }
                    else if (sub == 0x36 || sub == 0x38) { if (!popn(1) || idx >= nloc) return {}; loc[size_t(idx)] = 0ULL; }
                    else if (sub == 0x37 || sub == 0x39) {
                        if (!popn(2) || idx + 1 >= nloc) return {};
                        loc[size_t(idx)] = loc[size_t(idx + 1)] = 0ULL;
                    } else if (sub == 0x3A) { if (!pop1(a) || idx >= nloc) return {}; loc[size_t(idx)] = a; }
                    else if (sub == 0x84) { if (idx < nloc) loc[size_t(idx)] = 0ULL; }
                    else return {};
                    break;
                }
                case 0xC5:
                    if (!popn(bc[pc + 3]) || !push1(kOtherRef)) return {};
                    break;
                default:
                    return {};
            }
            if ((escaped & all_cands_mask) == all_cands_mask) {
                if (fused_map_iter.empty()) return {};
                qh = work.size();
                break;
            }
            if (can_throw && celems_poisoned && !merge_ex_edges()) return {};
            if (!ft) break;
            pc += len;
        }
    }

    // Propagate escapes transitively through container-local stores (aastore/putfield/lambda captures).
    {
        uint64_t frontier = escaped & all_cands_mask;
        while (frontier) {
            size_t cid = ctz64(frontier);
            frontier &= (frontier - 1ULL);
            uint64_t nxt = (stores_into[cid] & all_cands_mask) & ~escaped;
            escaped |= nxt;
            frontier |= nxt;
        }
    }

    uint64_t accepted_mask = 0ULL;
    uint32_t total_bytes = 0u;
    for (size_t i = 0; i < ncands; ++i) {
        if (escaped & (1ULL << i)) continue;
        if (total_bytes + cands[i].alloc_bytes > kEaMaxMethodBytes) continue;
        total_bytes += cands[i].alloc_bytes;
        accepted_mask |= (1ULL << i);
    }
    // Never let a cap-demoted heap container hold a pointer to a stack-allocated child.
    {
        uint64_t demoted = (~escaped & all_cands_mask) & ~accepted_mask;
        uint64_t frontier = demoted;
        while (frontier) {
            size_t cid = ctz64(frontier);
            frontier &= (frontier - 1ULL);
            uint64_t nxt = (stores_into[cid] & accepted_mask);
            accepted_mask &= ~nxt;
            frontier |= nxt;
        }
    }
    MethodEscapePlan plan;
    plan.fused_map_iter = std::move(fused_map_iter);
    uint32_t next_id = 0u;
    for (size_t i = 0; i < ncands; ++i) {
        if (!(accepted_mask & (1ULL << i))) continue;
        EaSlot slot{next_id++, cands[i].alloc_bytes, cands[i].kind,
                    cands[i].atype, cands[i].arr_len, cands[i].hdr_sz, cands[i].lam_id,
                    cands[i].iter_kind};
        plan.by_pc[cands[i].pc] = slot;
        plan.slots.push_back(slot);
    }
    if (plan.slots.empty() && plan.fused_map_iter.empty()) return {};
    for (size_t pc : insn_pcs) {
        uint64_t am = arr_access_cand[pc];
        if (am != 0ULL && (am & (am - 1ULL)) == 0ULL && (am & accepted_mask) != 0ULL) {
            size_t cid = ctz64(am);
            if (cands[cid].kind == EaKind::PrimArray || cands[cid].kind == EaKind::ObjArray) {
                plan.stack_array_access_pcs.insert(pc);
            }
        }
    }
    return plan;
}

// Keep the owning array object pointer live in a register past the element access so
// LLVM cannot drop it while iterating a calloc-backed elems.ptr under STW GC.
// Using memory(inaccessiblemem: readwrite) + willreturn lets LLVM hoist invariant loads
// (such as length/data/fields) out of loops; threading the loaded value (or argmem: read
// on the element pointer for stores) prevents sinking the access past the keep barrier.
void emit_gc_keep_load(LlvmTuEmitter& em, const std::string& arr,
                       const char* val_ty, const std::string& val) {
    const bool is_fp = (std::string_view(val_ty) == "float" || std::string_view(val_ty) == "double");
    const char* vc = is_fp ? (em.is_x86_64() ? "x" : "w") : "r";
    em.body() << "  call void asm sideeffect \"\", \"r," << vc << "\"(ptr " << arr
              << ", " << val_ty << " " << val << ") nounwind willreturn memory(inaccessiblemem: readwrite)\n";
}

void emit_gc_keep_store(LlvmTuEmitter& em, const std::string& arr, const std::string& elem_ptr) {
    em.body() << "  call void asm sideeffect \"\", \"r,r\"(ptr " << arr
              << ", ptr " << elem_ptr << ") nounwind willreturn memory(inaccessiblemem: readwrite, argmem: read)\n";
}

void emit_inline_array_bounds(LlvmTuEmitter& em, const LlvmLayoutTable& lay,
                              const std::string& arr, const std::string& idx,
                              const std::string& lp, std::string& data_out,
                              std::string& idx64_out) {
    const uint32_t len_off = lay.target().off_arr_len;
    const uint32_t data_off = lay.target().off_arr_elems;
    emit_null_check(em, arr, "Null array", lp);
    std::string id = std::to_string(em.next_tu_id());
    std::string len_p = em.next_reg(), len = em.next_reg(), dp = em.next_reg(), oob = em.next_reg();
    data_out = em.next_reg();
    std::string bb_oob = "oob_" + id, bb_ok = "ab_ok_" + id;
    // Load elems.ptr alongside length before the bounds branch so LICM can hoist
    // both out of loops (Mcj*Array always contains elems.ptr even when length == 0;
    // it is never dereferenced on the OOB path). Omit !invariant.load because
    // runtime constructors/helpers store nullptr/0 before writing the final ptr/length.
    em.body() << "  " << len_p << " = getelementptr inbounds i8, ptr " << arr << ", i64 " << len_off << "\n"
              << "  " << len << " = load i32, ptr " << len_p << ", align 4\n"
              << "  " << dp << " = getelementptr inbounds i8, ptr " << arr << ", i64 " << data_off << "\n"
              << "  " << data_out << " = load ptr, ptr " << dp << ", align 8\n"
              << "  " << oob << " = icmp uge i32 " << idx << ", " << len << "\n"
              << "  br i1 " << oob << ", label %" << bb_oob << ", label %" << bb_ok << em.cold_edge(true) << "\n"
              << bb_oob << ":\n";
    em.decl_fn("mcjc_throw_aioobe", "void", "i32, i32", false, true, false);
    llvm_emit_call(em, "void", "mcjc_throw_aioobe", "i32 " + idx + ", i32 " + len, lp, /*is_noreturn=*/true, false);
    em.body() << bb_ok << ":\n";
    idx64_out = em.next_reg();
    em.body() << "  " << idx64_out << " = zext i32 " << idx << " to i64\n";
}

std::string emit_inline_class_id(LlvmTuEmitter& em, const LlvmLayoutTable& lay, const std::string& obj) {
    return emit_class_id_at(em, lay.target().off_obj_klass, lay.target().off_ci_cls_id, obj);
}

std::string emit_inline_array_load(LlvmTuEmitter& em, const LlvmLayoutTable& lay, uint8_t op,
                                   const std::string& arr, const std::string& idx,
                                   const std::string& lp,
                                   PrimArrKind ba_kind = PrimArrKind::Conflict,
                                   bool skip_gc_keep = false) {
    std::string data, idx64;
    emit_inline_array_bounds(em, lay, arr, idx, lp, data, idx64);
    if (op == 0x33) { // baload: shared between boolean[] (0/1) and byte[] (sign-extended)
        std::string ep = em.next_reg(), raw = em.next_reg();
        if (ba_kind == PrimArrKind::Byte) {
            em.body() << "  " << ep << " = getelementptr inbounds i8, ptr " << data << ", i64 " << idx64 << "\n"
                      << "  " << raw << " = load i8, ptr " << ep << ", align 1\n";
            if (!skip_gc_keep) emit_gc_keep_load(em, arr, "i8", raw);
            std::string sv = em.next_reg();
            em.body() << "  " << sv << " = sext i8 " << raw << " to i32\n";
            return sv;
        }
        if (ba_kind == PrimArrKind::Bool) {
            em.body() << "  " << ep << " = getelementptr inbounds i8, ptr " << data << ", i64 " << idx64 << "\n"
                      << "  " << raw << " = load i8, ptr " << ep << ", align 1\n";
            if (!skip_gc_keep) emit_gc_keep_load(em, arr, "i8", raw);
            std::string nz = em.next_reg(), zv = em.next_reg();
            em.body() << "  " << nz << " = icmp ne i8 " << raw << ", 0\n"
                      << "  " << zv << " = zext i1 " << nz << " to i32\n";
            return zv;
        }
        std::string cid = emit_inline_class_id(em, lay, arr);
        em.body() << "  " << ep << " = getelementptr inbounds i8, ptr " << data << ", i64 " << idx64 << "\n"
                  << "  " << raw << " = load i8, ptr " << ep << ", align 1\n";
        if (!skip_gc_keep) emit_gc_keep_load(em, arr, "i8", raw);
        std::string is_bool = em.next_reg(), nz = em.next_reg();
        std::string zv = em.next_reg(), sv = em.next_reg(), res = em.next_reg();
        em.body() << "  " << is_bool << " = icmp eq i32 " << cid << ", " << kMcjCidArrZ << "\n"
                  << "  " << nz << " = icmp ne i8 " << raw << ", 0\n"
                  << "  " << zv << " = zext i1 " << nz << " to i32\n"
                  << "  " << sv << " = sext i8 " << raw << " to i32\n"
                  << "  " << res << " = select i1 " << is_bool << ", i32 " << zv << ", i32 " << sv << "\n";
        return res;
    }
    const char* elem_ty = nullptr;
    const char* ext_op = nullptr;
    uint32_t align = 4;
    switch (op) {
        case 0x2E: elem_ty = "i32"; align = 4; break;
        case 0x2F: elem_ty = "i64"; align = 8; break;
        case 0x30: elem_ty = "float"; align = 4; break;
        case 0x31: elem_ty = "double"; align = 8; break;
        case 0x32: elem_ty = "ptr"; align = 8; break;
        case 0x34: elem_ty = "i16"; align = 2; ext_op = "zext"; break;
        case 0x35: elem_ty = "i16"; align = 2; ext_op = "sext"; break;
        default: elem_ty = "i32"; break;
    }
    std::string ep = em.next_reg(), raw = em.next_reg();
    em.body() << "  " << ep << " = getelementptr inbounds " << elem_ty << ", ptr " << data << ", i64 " << idx64 << "\n"
              << "  " << raw << " = load " << elem_ty << ", ptr " << ep << ", align " << align << "\n";
    if (!skip_gc_keep) emit_gc_keep_load(em, arr, elem_ty, raw);
    if (!ext_op) return raw;
    std::string res = em.next_reg();
    em.body() << "  " << res << " = " << ext_op << " " << elem_ty << " " << raw << " to i32\n";
    return res;
}

void emit_inline_array_store(LlvmTuEmitter& em, const LlvmLayoutTable& lay, uint8_t op,
                             const std::string& arr, const std::string& idx,
                             const std::string& val, const std::string& lp,
                             PrimArrKind ba_kind = PrimArrKind::Conflict,
                             bool skip_gc_keep = false) {
    std::string data, idx64;
    emit_inline_array_bounds(em, lay, arr, idx, lp, data, idx64);
    if (op == 0x53) { // aastore: null / Object[] / exact component fast path
        std::string id = std::to_string(em.next_tu_id());
        std::string bb_chk = "aas_chk_" + id, bb_store = "aas_st_" + id;
        std::string bb_slow = "aas_slow_" + id, bb_done = "aas_done_" + id;
        std::string is_null = em.next_reg();
        em.body() << "  " << is_null << " = icmp eq ptr " << val << ", null\n"
                  << "  br i1 " << is_null << ", label %" << bb_store << ", label %" << bb_chk << "\n"
                  << bb_chk << ":\n";
        em.decl_global("MCJ_CLS_java_lang_Object", "%McjClassInfo", true);
        std::string akp = em.next_reg(), ak = em.next_reg(), cp = em.next_reg(), comp = em.next_reg();
        std::string vkp = em.next_reg(), vk = em.next_reg();
        std::string is_obj = em.next_reg(), is_eq = em.next_reg(), ok = em.next_reg();
        em.body() << "  " << akp << " = getelementptr inbounds i8, ptr " << arr
                  << ", i64 " << lay.target().off_obj_klass << "\n"
                  << "  " << ak << " = load ptr, ptr " << akp << ", align 8\n"
                  << "  " << cp << " = getelementptr inbounds %McjClassInfo, ptr " << ak << ", i32 0, i32 7\n"
                  << "  " << comp << " = load ptr, ptr " << cp << ", align 8" << em.immutable_load() << "\n"
                  << "  " << vkp << " = getelementptr inbounds i8, ptr " << val
                  << ", i64 " << lay.target().off_obj_klass << "\n"
                  << "  " << vk << " = load ptr, ptr " << vkp << ", align 8\n"
                  << "  " << is_obj << " = icmp eq ptr " << comp << ", @MCJ_CLS_java_lang_Object\n"
                  << "  " << is_eq << " = icmp eq ptr " << comp << ", " << vk << "\n"
                  << "  " << ok << " = or i1 " << is_obj << ", " << is_eq << "\n"
                  << "  br i1 " << ok << ", label %" << bb_store << ", label %" << bb_slow << em.cold_edge(false) << "\n"
                  << bb_slow << ":\n";
        em.decl_fn("mcjc_aastore", "void", "ptr, i32, ptr");
        llvm_emit_call(em, "void", "mcjc_aastore", "ptr " + arr + ", i32 " + idx + ", ptr " + val, lp);
        em.body() << "  br label %" << bb_done << "\n"
                  << bb_store << ":\n";
        std::string ep = em.next_reg();
        em.body() << "  " << ep << " = getelementptr inbounds ptr, ptr " << data << ", i64 " << idx64 << "\n"
                  << "  store ptr " << val << ", ptr " << ep << ", align 8\n";
        if (!skip_gc_keep) emit_gc_keep_store(em, arr, ep);
        em.body() << "  br label %" << bb_done << "\n"
                  << bb_done << ":\n";
        return;
    }
    if (op == 0x54) { // bastore: boolean[] masks low bit, byte[] truncates
        std::string bv = em.next_reg(), ep = em.next_reg();
        if (ba_kind == PrimArrKind::Byte) {
            em.body() << "  " << bv << " = trunc i32 " << val << " to i8\n";
        } else if (ba_kind == PrimArrKind::Bool) {
            std::string masked = em.next_reg();
            em.body() << "  " << masked << " = and i32 " << val << ", 1\n"
                      << "  " << bv << " = trunc i32 " << masked << " to i8\n";
        } else {
            std::string cid = emit_inline_class_id(em, lay, arr);
            std::string is_bool = em.next_reg(), masked = em.next_reg(), chosen = em.next_reg();
            em.body() << "  " << is_bool << " = icmp eq i32 " << cid << ", " << kMcjCidArrZ << "\n"
                      << "  " << masked << " = and i32 " << val << ", 1\n"
                      << "  " << chosen << " = select i1 " << is_bool << ", i32 " << masked << ", i32 " << val << "\n"
                      << "  " << bv << " = trunc i32 " << chosen << " to i8\n";
        }
        em.body() << "  " << ep << " = getelementptr inbounds i8, ptr " << data << ", i64 " << idx64 << "\n"
                  << "  store i8 " << bv << ", ptr " << ep << ", align 1\n";
        if (!skip_gc_keep) emit_gc_keep_store(em, arr, ep);
        return;
    }
    const char* elem_ty = nullptr;
    bool trunc16 = false;
    uint32_t align = 4;
    switch (op) {
        case 0x4F: elem_ty = "i32"; align = 4; break;
        case 0x50: elem_ty = "i64"; align = 8; break;
        case 0x51: elem_ty = "float"; align = 4; break;
        case 0x52: elem_ty = "double"; align = 8; break;
        case 0x55: case 0x56: elem_ty = "i16"; align = 2; trunc16 = true; break;
        default: elem_ty = "i32"; break;
    }
    std::string sv = val;
    if (trunc16) {
        sv = em.next_reg();
        em.body() << "  " << sv << " = trunc i32 " << val << " to i16\n";
    }
    std::string ep = em.next_reg();
    em.body() << "  " << ep << " = getelementptr inbounds " << elem_ty << ", ptr " << data << ", i64 " << idx64 << "\n"
              << "  store " << elem_ty << " " << sv << ", ptr " << ep << ", align " << align << "\n";
    if (!skip_gc_keep) emit_gc_keep_store(em, arr, ep);
}

std::string emit_inline_div_rem(LlvmTuEmitter& em, const char* ty, const char* inst,
                                const char* min_lit, bool is_rem,
                                const std::string& a, const std::string& b,
                                const std::string& lp) {
    std::string id = std::to_string(em.next_tu_id());
    std::string bb_dz = "dz_" + id, bb_chk = "dchk_" + id;
    std::string bb_do = "ddo_" + id, bb_done = "ddone_" + id;
    std::string is_z = em.next_reg();
    em.body() << "  " << is_z << " = icmp eq " << ty << " " << b << ", 0\n"
              << "  br i1 " << is_z << ", label %" << bb_dz << ", label %" << bb_chk << em.cold_edge(true) << "\n"
              << bb_dz << ":\n";
    em.decl_fn("mcjc_throw_arith", "void", "ptr", false, true, false);
    llvm_emit_call(em, "void", "mcjc_throw_arith", "ptr " + em.intern_cstr("/ by zero"), lp, /*is_noreturn=*/true, false);
    em.body() << bb_chk << ":\n";
    std::string m1 = em.next_reg();
    em.body() << "  " << m1 << " = icmp eq " << ty << " " << b << ", -1\n";
    std::string ov = m1;
    if (!is_rem) {
        std::string mn = em.next_reg();
        ov = em.next_reg();
        em.body() << "  " << mn << " = icmp eq " << ty << " " << a << ", " << min_lit << "\n"
                  << "  " << ov << " = and i1 " << m1 << ", " << mn << "\n";
    }
    em.body() << "  br i1 " << ov << ", label %" << bb_done << ", label %" << bb_do << em.cold_edge(true) << "\n"
              << bb_do << ":\n";
    std::string q = em.next_reg(), res = em.next_reg();
    em.body() << "  " << q << " = " << inst << " " << ty << " " << a << ", " << b << "\n"
              << "  br label %" << bb_done << "\n"
              << bb_done << ":\n"
              << "  " << res << " = phi " << ty << " [ " << (is_rem ? "0" : min_lit) << ", %" << bb_chk
              << " ], [ " << q << ", %" << bb_do << " ]\n";
    return res;
}

} // namespace

void llvm_emit_method_body(LlvmTuEmitter& em, const AotContext& ctx, const LlvmLayoutTable& lay,
                           const ParsedClass& cls, const ParsedMethod& m) {
    em.reset_regs();
    em.clear_lazy_frame();

    const auto& bc = m.code.bytecode;
    auto params = parse_method_param_descs(m.descriptor);
    std::string ret_desc = parse_method_return_desc(m.descriptor);
    std::string ret_ty = llvm_type_for_desc(ret_desc);
    bool is_static = (m.access_flags & ACC_STATIC) != 0;
    const bool is_iface = (cls.access_flags & ACC_INTERFACE) != 0;
    bool is_sync = (m.access_flags & ACC_SYNCHRONIZED) != 0;
    bool is_native = (m.access_flags & ACC_NATIVE) != 0;
    bool has_ex = !m.code.exceptions.empty();

    std::string fn_sym = aot_fn_name(cls.name, m.name, m.descriptor);
    em.mark_defined_fn(fn_sym);

    // Pass A: BFS stack-depth analysis, jump targets, jsr/ret, and throwability check
    std::vector<int> depth(bc.size(), -1);
    std::set<size_t> label_pcs;
    std::set<size_t> jsr_ret_pcs;
    std::queue<size_t> q;

    auto enq = [&](size_t pc, int d) {
        if (d < 0) d = 0;
        if (pc < bc.size() && depth[pc] < 0) {
            depth[pc] = d;
            q.push(pc);
        }
    };

    enq(0, 0);
    label_pcs.insert(0);
    for (const auto& ex : m.code.exceptions) {
        enq(ex.handler_pc, 1);
        label_pcs.insert(ex.handler_pc);
    }

    int max_d = std::max<int>(m.code.max_stack, 4);
    bool any_can_throw = false;
    while (!q.empty()) {
        size_t pc = q.front();
        q.pop();
        int d = depth[pc];
        if (d > max_d) max_d = d;
        size_t len = aot_jvm_insn_len(bc, pc);
        if (len == 0 || pc + len > bc.size()) continue;

        uint8_t op = bc[pc];
        if (opcode_can_throw(op)) any_can_throw = true;
        int nd = d;
        bool ft = true;
        std::vector<size_t> tgts;

        switch (op) {
            case 0x00: break;
            case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
            case 0x0B: case 0x0C: case 0x0D: case 0x10: case 0x11: case 0x12: case 0x13:
            case 0x15: case 0x17: case 0x19:
            case 0x1A: case 0x1B: case 0x1C: case 0x1D:
            case 0x22: case 0x23: case 0x24: case 0x25:
            case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0xBB:
                nd += 1; break;
            case 0x09: case 0x0A: case 0x0E: case 0x0F: case 0x14:
            case 0x16: case 0x18: case 0x1E: case 0x1F: case 0x20: case 0x21:
            case 0x26: case 0x27: case 0x28: case 0x29:
                nd += 2; break;
            case 0x2E: case 0x30: case 0x32: case 0x33: case 0x34: case 0x35:
                nd -= 1; break;
            case 0x2F: case 0x31: break;
            case 0x36: case 0x38: case 0x3A:
            case 0x3B: case 0x3C: case 0x3D: case 0x3E:
            case 0x43: case 0x44: case 0x45: case 0x46:
            case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x57:
                nd -= 1; break;
            case 0x37: case 0x39: case 0x3F: case 0x40: case 0x41: case 0x42:
            case 0x47: case 0x48: case 0x49: case 0x4A: case 0x58:
                nd -= 2; break;
            case 0x4F: case 0x51: case 0x53: case 0x54: case 0x55: case 0x56:
                nd -= 3; break;
            case 0x50: case 0x52: nd -= 4; break;
            case 0x59: case 0x5A: case 0x5B: nd += 1; break;
            case 0x5C: case 0x5D: case 0x5E: nd += 2; break;
            case 0x5F: break;
            case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
            case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
            case 0x7C: case 0x7E: case 0x80: case 0x82:
            case 0x79: case 0x7B: case 0x7D: case 0x88: case 0x89: case 0x8E: case 0x90:
            case 0x95: case 0x96:
                nd -= 1; break;
            case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
            case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83:
                nd -= 2; break;
            case 0x85: case 0x87: case 0x8C: case 0x8D: nd += 1; break;
            case 0x94: case 0x97: case 0x98: nd -= 3; break;
            case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
            case 0xC6: case 0xC7: {
                nd -= 1;
                size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                tgts.push_back(t); label_pcs.insert(t);
                break;
            }
            case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
            case 0xA5: case 0xA6: {
                nd -= 2;
                size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                tgts.push_back(t); label_pcs.insert(t);
                break;
            }
            case 0xA7: {
                size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                tgts.push_back(t); label_pcs.insert(t);
                ft = false; break;
            }
            case 0xC8: {
                size_t t = size_t(int32_t(pc) + rd_i4(bc, pc + 1));
                tgts.push_back(t); label_pcs.insert(t);
                ft = false; break;
            }
            case 0xA8: {
                size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                size_t rpc = pc + len;
                label_pcs.insert(t); label_pcs.insert(rpc); jsr_ret_pcs.insert(rpc);
                enq(t, d + 1); enq(rpc, d);
                if (d + 1 > max_d) max_d = d + 1;
                ft = false; break;
            }
            case 0xC9: {
                size_t t = size_t(int32_t(pc) + rd_i4(bc, pc + 1));
                size_t rpc = pc + len;
                label_pcs.insert(t); label_pcs.insert(rpc); jsr_ret_pcs.insert(rpc);
                enq(t, d + 1); enq(rpc, d);
                if (d + 1 > max_d) max_d = d + 1;
                ft = false; break;
            }
            case 0xA9: ft = false; break;
            case 0xAA: {
                nd -= 1;
                size_t p = (pc + 4) & ~size_t(3);
                size_t def = size_t(int32_t(pc) + rd_i4(bc, p));
                tgts.push_back(def); label_pcs.insert(def);
                int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
                if (hi >= lo) {
                    for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k) {
                        size_t t = size_t(int32_t(pc) + rd_i4(bc, p + 12 + size_t(k) * 4));
                        tgts.push_back(t); label_pcs.insert(t);
                    }
                }
                ft = false; break;
            }
            case 0xAB: {
                nd -= 1;
                size_t p = (pc + 4) & ~size_t(3);
                size_t def = size_t(int32_t(pc) + rd_i4(bc, p));
                tgts.push_back(def); label_pcs.insert(def);
                int32_t np = rd_i4(bc, p + 4);
                for (int32_t k = 0; k < np; ++k) {
                    size_t t = size_t(int32_t(pc) + rd_i4(bc, p + 8 + size_t(k) * 8 + 4));
                    tgts.push_back(t); label_pcs.insert(t);
                }
                ft = false; break;
            }
            case 0xAC: case 0xAD: case 0xAE: case 0xAF: case 0xB0: case 0xB1: case 0xBF:
                ft = false; break;
            case 0xB2: {
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                nd += is_wide_desc(dc) ? 2 : 1; break;
            }
            case 0xB3: {
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                nd -= is_wide_desc(dc) ? 2 : 1; break;
            }
            case 0xB4: {
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                nd += is_wide_desc(dc) ? 1 : 0; break;
            }
            case 0xB5: {
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                nd -= is_wide_desc(dc) ? 3 : 2; break;
            }
            case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                auto mp = parse_method_param_descs(dc);
                if (op != 0xB8) nd -= 1;
                for (const auto& pd : mp) nd -= is_wide_desc(pd) ? 2 : 1;
                std::string rt = parse_method_return_desc(dc);
                if (rt != "V") nd += is_wide_desc(rt) ? 2 : 1;
                break;
            }
            case 0xBA: {
                std::string dc = cp_indy_desc(cls, rd_u2(bc, pc + 1));
                auto mp = parse_method_param_descs(dc);
                for (const auto& pd : mp) nd -= is_wide_desc(pd) ? 2 : 1;
                std::string rt = parse_method_return_desc(dc);
                if (rt != "V") nd += is_wide_desc(rt) ? 2 : 1;
                break;
            }
            case 0xC2: case 0xC3: nd -= 1; break;
            case 0xC4: {
                uint8_t sub = bc[pc + 1];
                if (sub == 0x15 || sub == 0x17 || sub == 0x19) nd += 1;
                else if (sub == 0x16 || sub == 0x18) nd += 2;
                else if (sub == 0x36 || sub == 0x38 || sub == 0x3A) nd -= 1;
                else if (sub == 0x37 || sub == 0x39) nd -= 2;
                else if (sub == 0xA9) ft = false;
                break;
            }
            case 0xC5: nd = d - int(bc[pc + 3]) + 1; break;
            default: break;
        }
        if (nd > max_d) max_d = nd;
        if (ft && pc + len < bc.size()) enq(pc + len, nd);
        for (size_t t : tgts) enq(t, nd);
    }

    bool unwind = ctx.opts.unwind_frames && !ctx.open_world;
    bool trivial_getter = ctx.opts.devirt && getter_offset(ctx, lay, cls, m) != 0;
    bool safe = ctx.opts.nothrow_frame && ctx.nothrow_method(m);
    bool lazy = !unwind && ctx.opts.nothrow_frame && ctx.opts.lazy_frame && !ctx.open_world &&
                any_can_throw && !trivial_getter && !safe && !is_sync && !has_ex &&
                ctx.lazy_frame_method(m);
    bool inline_ops = lazy || (ctx.opts.inline_fast_ops && !ctx.open_world);
    bool has_frame = !unwind && ((any_can_throw && !trivial_getter && !safe && !lazy) || is_sync || has_ex);
    bool has_meta = has_frame || lazy;
    bool need_pc = has_meta || has_ex;
    bool need_guard = unwind && !trivial_getter && !is_native && ctx.needs_stack_guard(m);
    uint32_t scc_id = (unwind && !trivial_getter && !is_native) ? ctx.recursive_scc_id(m) : 0;
    bool is_reflective = unwind && !trivial_getter && !is_native && ctx.is_reflective_caller(m);
    bool stack_sensitive = unwind && !trivial_getter && !is_native && ctx.is_stack_sensitive(m);
    if (safe && any_can_throw && !trivial_getter) ctx.stats.frames_elided.fetch_add(1, std::memory_order_relaxed);
    if (lazy) ctx.stats.frames_lazy.fetch_add(1, std::memory_order_relaxed);
    if (stack_sensitive) ctx.stats.unwind_noinline.fetch_add(1, std::memory_order_relaxed);
    bool need_personality = has_frame || lazy || is_sync || has_ex;

    // Emit McjMethodMeta + LineNumberTable as private TU globals when has_meta
    std::string meta_sym;
    if (has_meta) {
        std::string id = std::to_string(em.next_tu_id());
        meta_sym = "@.mmeta." + id;
        std::string lines_sym = "null";
        uint32_t line_count = static_cast<uint32_t>(m.code.line_numbers.size());
        if (line_count > 0) {
            lines_sym = "@.mlines." + id;
            std::ostringstream ldef;
            ldef << lines_sym << " = private unnamed_addr constant [" << line_count << " x %McjLineEntry] [";
            for (uint32_t i = 0; i < line_count; ++i) {
                if (i) ldef << ", ";
                ldef << "%McjLineEntry { i16 " << m.code.line_numbers[i].start_pc
                     << ", i16 " << m.code.line_numbers[i].line_number << " }";
            }
            ldef << "], align 2";
            em.add_module_global(ldef.str());
        }
        std::string dot_s = em.intern_cstr(slash_to_dot(cls.name));
        std::string mname_s = em.intern_cstr(m.name);
        std::string file_s = cls.source_file.empty() ? "null" : em.intern_cstr(cls.source_file);
        std::ostringstream mdef;
        mdef << meta_sym << " = private unnamed_addr constant %McjMethodMeta { ptr " << dot_s
             << ", ptr " << mname_s << ", ptr " << file_s << ", ptr " << lines_sym
             << ", i32 " << line_count << " }, align 8";
        em.add_module_global(mdef.str());
    }

    // Build method body in a side stream so we can splice dynamic entry allocas into `entry:`!
    LlvmTuEmitter& parent_em = em;
    std::ostringstream entry_allocas;
    std::ostringstream saved_body_prefix;

    // Emit function header directly into em.body() AFTER saving current buffer position?
    // Even cleaner: write function header + entry allocas placeholder? No: buffer body into a local stringstream by swapping?
    // Since LlvmTuEmitter::body() returns std::ostringstream&, let's capture the body instructions cleanly via a swap!
    std::ostringstream fn_hdr;
    fn_hdr << "define " << (unwind && em.emit_hidden_vis() ? "hidden " : "") << ret_ty << " @" << fn_sym << "(";
    {
        const uint64_t ne_mask = (ctx.opts.ir_meta && ctx.opts.escape_analysis && !ctx.open_world)
                                     ? ctx.noescape_params(m) : 0ULL;
        bool first = true;
        if (!is_static) {
            if (ctx.opts.ir_meta) ctx.stats.nonnull_this.fetch_add(1, std::memory_order_relaxed);
            fn_hdr << "ptr";
            if (ctx.opts.ir_meta) fn_hdr << " nonnull";
            if (ne_mask & 1ULL) fn_hdr << " nocapture";
            fn_hdr << " %p_this";
            first = false;
        }
        for (size_t i = 0; i < params.size(); ++i) {
            if (!first) fn_hdr << ", ";
            std::string pty = llvm_type_for_desc(params[i]);
            size_t pi = (is_static ? 0u : 1u) + i;
            if (pty == "ptr" && pi < 64u && (ne_mask & (1ULL << pi))) {
                fn_hdr << "ptr nocapture";
            } else {
                fn_hdr << pty;
            }
            fn_hdr << " %p_" << i;
            first = false;
        }
    }
    fn_hdr << ") " << (unwind ? "local_unnamed_addr " : "") << "uwtable";
    if (stack_sensitive) {
        fn_hdr << " noinline";
    }
    if (safe && !has_frame && !is_sync && !has_ex && !is_native && !need_guard) {
        fn_hdr << " nounwind";
    }
    if (need_personality) {
        em.decl_fn(em.personality_sym(), "i32", "", /*is_vararg=*/true);
        fn_hdr << " personality ptr @" << em.personality_sym();
    }
    fn_hdr << " {\nentry:\n";

    // Entry fixed allocas
    int nloc = is_native ? 0 : std::max<int>(m.code.max_locals, 1) + 2;
    int nstack = is_native ? 0 : max_d + 4;
    std::vector<PrimArrKind> prim_arr_kinds =
        (inline_ops && !is_native)
            ? analyze_prim_array_kinds(cls, m, params, depth, label_pcs, nloc, nstack)
            : std::vector<PrimArrKind>{};
    MethodEscapePlan ea_plan =
        (!is_native && ctx.opts.escape_analysis && !ctx.open_world && !m.code.bytecode.empty())
            ? analyze_method_escape(ctx, lay, cls, m, params, depth, label_pcs, nloc, nstack)
            : MethodEscapePlan{};
    for (int i = 0; i < nloc; ++i) {
        entry_allocas << "  %L_" << i << " = alloca i64, align 8\n";
    }
    for (int i = 0; i < nstack; ++i) {
        entry_allocas << "  %S_" << i << " = alloca i64, align 8\n";
    }
    if (!ea_plan.slots.empty()) {
        em.decl_fn("llvm.lifetime.start.p0", "void", "i64 immarg, ptr nocapture", false, false, true);
        em.decl_fn("llvm.lifetime.end.p0", "void", "i64 immarg, ptr nocapture", false, false, true);
        em.decl_fn("llvm.memset.p0.i64", "void", "ptr nocapture writeonly, i8, i64, i1 immarg", false, false, true);
        for (const auto& s : ea_plan.slots) {
            entry_allocas << "  %__ea_" << s.slot_id << " = alloca [" << s.alloc_bytes << " x i8], align 16\n";
        }
    }
    if (need_pc) {
        entry_allocas << "  %__pc = alloca i32, align 4\n";
    }
    if (has_meta) {
        entry_allocas << "  %__frame = alloca %McjStackFrame, align 8\n";
    }
    if (is_sync) {
        entry_allocas << "  %__sync_obj = alloca ptr, align 8\n";
    }

    // Temporarily redirect em.body() into a fresh local stream for the function body
    std::ostringstream prev_body = std::move(em.body());
    em.body() = std::ostringstream();

    // Keep EaKind::Iter slots live from entry when STW unpinning is enabled so
    // the volatile null store on early-return/unwind paths stays inside lifetime.
    const bool unpin_iter = (lay.target().gc_mode != 0u);
    const uint32_t iter_ref_off = lay.target().base_user_offset[MCJ_BK_OBJ];
    for (const auto& s : ea_plan.slots) {
        if (unpin_iter && s.kind == EaKind::Iter &&
            s.alloc_bytes >= 8u && iter_ref_off <= s.alloc_bytes - 8u && (iter_ref_off & 7u) == 0u) {
            em.body() << "  call void @llvm.lifetime.start.p0(i64 " << s.alloc_bytes
                      << ", ptr %__ea_" << s.slot_id << ")\n";
        }
    }

    // Zero-init locals & stack slots (safe for conservative STW stack scanning; DSE'd by LLVM at -O1+)
    for (int i = 0; i < nloc; ++i) {
        em.body() << "  store i64 0, ptr %L_" << i << ", align 8\n";
    }
    for (int i = 0; i < nstack; ++i) {
        em.body() << "  store i64 0, ptr %S_" << i << ", align 8\n";
    }
    if (has_meta) {
        em.decl_fn("mcjc_frame_push", "void", "ptr, ptr, ptr", false, false, false);
        em.decl_fn("mcjc_frame_pop", "void", "ptr", false, false, true);
    }
    if (has_frame) {
        em.body() << "  store i32 0, ptr %__pc, align 4\n"
                  << "  call void @mcjc_frame_push(ptr %__frame, ptr " << meta_sym << ", ptr %__pc)\n";
    } else if (need_pc) {
        em.body() << "  store i32 0, ptr %__pc, align 4\n";
    }
    if (need_guard) {
        em.emit_stack_check();
        ctx.stats.unwind_guards.fetch_add(1, std::memory_order_relaxed);
    }
    if (is_sync) {
        em.body() << "  store ptr null, ptr %__sync_obj, align 8\n";
        std::string sobj;
        if (is_static) {
            std::string ci = llvm_emit_ci_ptr(em, ctx, cls.name, has_frame ? "lpad_cleanup" : "");
            em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
            sobj = llvm_emit_call(em, "ptr", "mcjc_get_class_obj", "ptr " + ci, has_frame ? "lpad_cleanup" : "");
        } else {
            sobj = "%p_this";
        }
        em.decl_fn("mcjc_monitorenter", "void", "ptr");
        em.decl_fn("mcjc_monitorexit", "void", "ptr");
        llvm_emit_call(em, "void", "mcjc_monitorenter", "ptr " + sobj, has_frame ? "lpad_cleanup" : "");
        em.body() << "  store ptr " << sobj << ", ptr %__sync_obj, align 8\n";
    }

    // Native methods have no Java locals; pass the incoming SSA arguments directly.
    if (!is_native) {
        int slot = 0;
        if (!is_static) {
            store_slot(em, "%L_0", "Ljava/lang/Object;", "%p_this");
            slot = 1;
        }
        for (size_t i = 0; i < params.size(); ++i) {
            store_slot(em, "%L_" + std::to_string(slot), params[i], "%p_" + std::to_string(i));
            slot += is_wide_desc(params[i]) ? 2 : 1;
        }
    }

    bool block_terminated = false;
    bool used_lpad_cleanup = false;
    bool used_lpad_catch = false;
    if (is_sync && has_frame) used_lpad_cleanup = true;

    auto lpad_for_pc = [&](size_t pc) -> std::string {
        if (!need_personality) return "";
        if (has_ex) {
            for (const auto& ex : m.code.exceptions) {
                if (pc >= ex.start_pc && pc < ex.end_pc) {
                    used_lpad_catch = true;
                    return "lpad_catch";
                }
            }
        }
        if (!has_frame && !lazy && !is_sync) return "";
        used_lpad_cleanup = true;
        return "lpad_cleanup";
    };

    auto emit_ea_lifetime_ends = [&]() {
        for (const auto& s : ea_plan.slots) {
            if (unpin_iter && s.kind == EaKind::Iter &&
                s.alloc_bytes >= 8u && iter_ref_off <= s.alloc_bytes - 8u && (iter_ref_off & 7u) == 0u) {
                // Clear McjFastIter::container / McjSingletonIterObj::elem before
                // lifetime.end so conservative STW scanning cannot pin a dead
                // collection graph after an inlined iterator scope returns/unwinds.
                // Kept strictly on EaKind::Iter (already address-taken) so SROA on
                // Obj/Array/Lambda allocas stays intact.
                std::string rp = em.next_reg();
                em.body() << "  " << rp << " = getelementptr inbounds i8, ptr %__ea_"
                          << s.slot_id << ", i64 " << iter_ref_off << "\n"
                          << "  store volatile ptr null, ptr " << rp << ", align 8\n";
            }
            em.body() << "  call void @llvm.lifetime.end.p0(i64 " << s.alloc_bytes
                      << ", ptr %__ea_" << s.slot_id << ")\n";
        }
    };

    auto emit_ea_init_iter = [&](const EaSlot& s) -> std::string {
        std::string slot_ptr = "%__ea_" + std::to_string(s.slot_id);
        em.body() << "  call void @llvm.lifetime.end.p0(i64 " << s.alloc_bytes << ", ptr " << slot_ptr << ")\n"
                  << "  call void @llvm.lifetime.start.p0(i64 " << s.alloc_bytes << ", ptr " << slot_ptr << ")\n"
                  << "  call void @llvm.memset.p0.i64(ptr align 16 " << slot_ptr << ", i8 0, i64 "
                  << s.alloc_bytes << ", i1 false)\n";
        return slot_ptr;
    };

    auto emit_ea_init_header = [&](const EaSlot& s, const char* vtv_sym, const std::string& ci) -> std::string {
        std::string slot_ptr = "%__ea_" + std::to_string(s.slot_id);
        em.decl_global(vtv_sym, "[0 x ptr]", true);
        em.body() << "  call void @llvm.lifetime.end.p0(i64 " << s.alloc_bytes << ", ptr " << slot_ptr << ")\n"
                  << "  call void @llvm.lifetime.start.p0(i64 " << s.alloc_bytes << ", ptr " << slot_ptr << ")\n"
                  << "  call void @llvm.memset.p0.i64(ptr align 16 " << slot_ptr << ", i8 0, i64 "
                  << s.alloc_bytes << ", i1 false)\n"
                  << "  store ptr getelementptr inbounds (ptr, ptr @" << vtv_sym << ", i64 2), ptr "
                  << slot_ptr << ", align 8\n";
        std::string kp = em.next_reg();
        em.body() << "  " << kp << " = getelementptr inbounds i8, ptr " << slot_ptr
                  << ", i64 " << lay.target().off_obj_klass << "\n"
                  << "  store ptr " << ci << ", ptr " << kp << ", align 8\n";
        return slot_ptr;
    };

    auto emit_ea_init_array = [&](const EaSlot& s, const char* vtv_sym, const std::string& ci) -> std::string {
        std::string slot_ptr = emit_ea_init_header(s, vtv_sym, ci);
        if (s.arr_len > 0) {
            std::string lp_ptr = em.next_reg(), dp_ptr = em.next_reg();
            std::string ep_ptr = em.next_reg(), cp_ptr = em.next_reg();
            em.body() << "  " << lp_ptr << " = getelementptr inbounds i8, ptr " << slot_ptr
                      << ", i64 " << lay.target().off_arr_len << "\n"
                      << "  store i32 " << s.arr_len << ", ptr " << lp_ptr << ", align 4\n"
                      << "  " << ep_ptr << " = getelementptr inbounds i8, ptr " << slot_ptr
                      << ", i64 " << s.hdr_sz << "\n"
                      << "  " << dp_ptr << " = getelementptr inbounds i8, ptr " << slot_ptr
                      << ", i64 " << lay.target().off_arr_elems << "\n"
                      << "  store ptr " << ep_ptr << ", ptr " << dp_ptr << ", align 8\n"
                      << "  " << cp_ptr << " = getelementptr inbounds i8, ptr " << slot_ptr
                      << ", i64 " << (lay.target().off_arr_elems + 8u) << "\n"
                      << "  store i64 " << s.arr_len << ", ptr " << cp_ptr << ", align 8\n";
        }
        return slot_ptr;
    };

    auto emit_epilogue_and_ret = [&](const std::string& rval_ir) {
        if (is_sync) {
            std::string so = em.next_reg();
            em.body() << "  " << so << " = load ptr, ptr %__sync_obj, align 8\n";
            // monitorexit on normal return (if it somehow threw IllegalMonitorStateException, cleanup frame)
            std::string lp = has_frame ? "lpad_frame_only" : "";
            llvm_emit_call(em, "void", "mcjc_monitorexit", "ptr " + so, "");
        }
        if (has_frame) {
            em.body() << "  call void @mcjc_frame_pop(ptr %__frame)\n";
        }
        emit_ea_lifetime_ends();
        if (ret_ty == "void") em.body() << "  ret void\n";
        else em.body() << "  ret " << ret_ty << " " << rval_ir << "\n";
        block_terminated = true;
    };

    auto emit_ret_dispatch = [&](uint16_t local_idx, const std::string& lp) {
        if (jsr_ret_pcs.empty()) {
            std::string ms = em.intern_cstr("ret without jsr target");
            em.decl_fn("mcjc_throw_icce", "void", "ptr", false, true, false);
            llvm_emit_call(em, "void", "mcjc_throw_icce", "ptr " + ms, lp, true, false);
            block_terminated = true;
            return;
        }
        std::string v = load_slot(em, "%L_" + std::to_string(local_idx), "I");
        std::string bad = "ret_bad_" + std::to_string(em.next_tu_id());
        em.body() << "  switch i32 " << v << ", label %" << bad << " [\n";
        for (size_t rpc : jsr_ret_pcs) {
            em.body() << "    i32 " << rpc << ", label %bb_" << rpc << "\n";
        }
        em.body() << "  ]\n" << bad << ":\n";
        std::string ms = em.intern_cstr("Invalid ret address");
        em.decl_fn("mcjc_throw_icce", "void", "ptr", false, true, false);
        llvm_emit_call(em, "void", "mcjc_throw_icce", "ptr " + ms, lp, true, false);
        block_terminated = true;
    };

    if (is_native) {
        emit_epilogue_and_ret(emit_jni_call(em, ctx, cls, m, fn_sym, params, ret_desc, lpad_for_pc(0)));
    }

    // Pass B: Emit LLVM IR for every reachable bytecode instruction
    NotailMethodScope method_notail_scope(scc_id, stack_sensitive || is_reflective);
    bool prev_assert_disabled = false;
    for (size_t pc = 0; pc < bc.size(); ) {
        size_t len = aot_jvm_insn_len(bc, pc);
        if (len == 0 || pc + len > bc.size()) break;
        if (depth[pc] < 0) { prev_assert_disabled = false; pc += len; continue; }

        int sp = depth[pc];
        bool is_label = label_pcs.count(pc) != 0;
        if (is_label) {
            if (!block_terminated) em.body() << "  br label %bb_" << pc << "\n";
            em.body() << "bb_" << pc << ":\n";
            block_terminated = false;
            prev_assert_disabled = false;
        } else if (block_terminated) {
            // Unreachable instruction after always-throw before next label
            prev_assert_disabled = false;
            pc += len;
            continue;
        }
        bool cur_assert_disabled = false;

        uint8_t op = bc[pc];
        bool can_throw_here = opcode_can_throw(op);
        if (can_throw_here) {
            if (op >= 0x12 && op <= 0x14) {
                uint16_t idx = (op == 0x12) ? bc[pc + 1] : rd_u2(bc, pc + 1);
                if (idx < cls.cp.size() && cls.cp[idx].tag >= CP_INTEGER && cls.cp[idx].tag <= CP_DOUBLE) {
                    can_throw_here = false;
                }
            } else if (op == 0xC1 && !ctx.open_world) {
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                if (ctx.find_class(cn) != nullptr) can_throw_here = false;
            }
        }
        std::string lp = can_throw_here ? lpad_for_pc(pc) : "";
        if ((has_frame || (has_ex && lp == "lpad_catch")) && can_throw_here) {
            em.body() << "  store i32 " << pc << ", ptr %__pc, align 4\n";
        } else if (lazy) {
            if (can_throw_here) em.set_lazy_frame(meta_sym, pc);
            else em.clear_lazy_frame();
        }

        auto S = [](int idx) { return "%S_" + std::to_string(idx); };
        auto L = [](int idx) { return "%L_" + std::to_string(idx); };

        switch (op) {
            case 0x00: break;
            case 0x01: store_slot(em, S(sp), "Ljava/lang/Object;", "null"); break;
            case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                store_slot(em, S(sp), "I", std::to_string(int(op) - 0x03)); break;
            case 0x09: store_slot(em, S(sp), "J", "0"); break;
            case 0x0A: store_slot(em, S(sp), "J", "1"); break;
            case 0x0B: store_slot(em, S(sp), "F", "0.0"); break;
            case 0x0C: store_slot(em, S(sp), "F", "1.0"); break;
            case 0x0D: store_slot(em, S(sp), "F", "2.0"); break;
            case 0x0E: store_slot(em, S(sp), "D", "0.0"); break;
            case 0x0F: store_slot(em, S(sp), "D", "1.0"); break;
            case 0x10: store_slot(em, S(sp), "I", std::to_string(int(int8_t(bc[pc + 1])))); break;
            case 0x11: store_slot(em, S(sp), "I", std::to_string(rd_i2(bc, pc + 1))); break;

            case 0x12: case 0x13: { // ldc / ldc_w
                uint16_t idx = (op == 0x12) ? bc[pc + 1] : rd_u2(bc, pc + 1);
                if (idx < cls.cp.size()) {
                    const auto& e = cls.cp[idx];
                    if (e.tag == 3) {
                        store_slot(em, S(sp), "I", std::to_string(e.int_val));
                    } else if (e.tag == 4) {
                        store_slot(em, S(sp), "F", llvm_float_bits_const(static_cast<uint32_t>(e.raw_bits)));
                    } else if (e.tag == 8) {
                        store_slot(em, S(sp), "Ljava/lang/String;",
                                   emit_cached_str_literal(em, cls.cp_utf8(e.idx1), lp));
                    } else if (e.tag == 7) {
                        std::string ci = llvm_emit_ci_ptr(em, ctx, cls.cp_utf8(e.idx1), lp);
                        em.decl_fn("mcjc_get_class_obj", "ptr", "ptr");
                        std::string co = llvm_emit_call(em, "ptr", "mcjc_get_class_obj", "ptr " + ci, lp);
                        store_slot(em, S(sp), "Ljava/lang/Class;", co);
                    } else if (e.tag == 16) {
                        std::string md = em.intern_cstr(cls.cp_utf8(e.idx1));
                        em.decl_fn("mcjc_make_method_type", "ptr", "ptr");
                        std::string r = llvm_emit_call(em, "ptr", "mcjc_make_method_type", "ptr " + md, lp);
                        store_slot(em, S(sp), "Ljava/lang/Object;", r);
                    } else if (e.tag == 15) {
                        std::string mo, mn, md;
                        cls.cp_member(e.idx1, mo, mn, md);
                        std::string so = em.intern_cstr(mo), sn = em.intern_cstr(mn), sd = em.intern_cstr(md);
                        em.decl_fn("mcjc_make_method_handle", "ptr", "i8, ptr, ptr, ptr, ptr");
                        std::string r = llvm_emit_call(em, "ptr", "mcjc_make_method_handle",
                                                       "i8 " + std::to_string(unsigned(e.ref_kind)) +
                                                       ", ptr " + so + ", ptr " + sn + ", ptr " + sd + ", ptr null", lp);
                        store_slot(em, S(sp), "Ljava/lang/Object;", r);
                    } else if (e.tag == 17) {
                        if (emit_llvm_condy_ldc(em, ctx, cls, idx, sp, lp)) block_terminated = true;
                    }
                }
                break;
            }
            case 0x14: { // ldc2_w
                uint16_t idx = rd_u2(bc, pc + 1);
                if (idx < cls.cp.size()) {
                    const auto& e = cls.cp[idx];
                    if (e.tag == 5) store_slot(em, S(sp), "J", std::to_string(e.long_val));
                    else if (e.tag == 6) store_slot(em, S(sp), "D", llvm_double_bits_const(e.raw_bits));
                    else if (e.tag == 17) {
                        if (emit_llvm_condy_ldc(em, ctx, cls, idx, sp, lp)) block_terminated = true;
                    }
                }
                break;
            }

            // Local loads
            case 0x15: store_slot(em, S(sp), "I", load_slot(em, L(bc[pc + 1]), "I")); break;
            case 0x16: store_slot(em, S(sp), "J", load_slot(em, L(bc[pc + 1]), "J")); break;
            case 0x17: store_slot(em, S(sp), "F", load_slot(em, L(bc[pc + 1]), "F")); break;
            case 0x18: store_slot(em, S(sp), "D", load_slot(em, L(bc[pc + 1]), "D")); break;
            case 0x19: store_slot(em, S(sp), "Ljava/lang/Object;", load_slot(em, L(bc[pc + 1]), "Ljava/lang/Object;")); break;
            case 0x1A: case 0x1B: case 0x1C: case 0x1D: store_slot(em, S(sp), "I", load_slot(em, L(op - 0x1A), "I")); break;
            case 0x1E: case 0x1F: case 0x20: case 0x21: store_slot(em, S(sp), "J", load_slot(em, L(op - 0x1E), "J")); break;
            case 0x22: case 0x23: case 0x24: case 0x25: store_slot(em, S(sp), "F", load_slot(em, L(op - 0x22), "F")); break;
            case 0x26: case 0x27: case 0x28: case 0x29: store_slot(em, S(sp), "D", load_slot(em, L(op - 0x26), "D")); break;
            case 0x2A: case 0x2B: case 0x2C: case 0x2D: store_slot(em, S(sp), "Ljava/lang/Object;", load_slot(em, L(op - 0x2A), "Ljava/lang/Object;")); break;

            // Array loads
            case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: {
                struct ALSpec { const char* fn; const char* desc; };
                constexpr ALSpec kAL[8] = {
                    {"mcjc_iaload", "I"}, {"mcjc_laload", "J"}, {"mcjc_faload", "F"}, {"mcjc_daload", "D"},
                    {"mcjc_aaload", "Ljava/lang/Object;"}, {"mcjc_baload", "I"}, {"mcjc_caload", "I"}, {"mcjc_saload", "I"},
                };
                const auto& al = kAL[op - 0x2E];
                std::string arr = load_slot(em, S(sp - 2), "Ljava/lang/Object;");
                std::string idx = load_slot(em, S(sp - 1), "I");
                std::string r;
                const bool stack_arr = ea_plan.stack_array_access_pcs.contains(pc);
                if (inline_ops || stack_arr) {
                    if (!lazy && inline_ops) ctx.stats.inline_arrays.fetch_add(1, std::memory_order_relaxed);
                    PrimArrKind bk = (op == 0x33 && pc < prim_arr_kinds.size()) ? prim_arr_kinds[pc] : PrimArrKind::Conflict;
                    r = emit_inline_array_load(em, lay, op, arr, idx, lp, bk, /*skip_gc_keep=*/stack_arr);
                } else {
                    std::string rty = llvm_type_for_desc(al.desc);
                    em.decl_fn(al.fn, rty, "ptr, i32");
                    r = llvm_emit_call(em, rty, al.fn, "ptr " + arr + ", i32 " + idx, lp);
                }
                store_slot(em, S(sp - 2), al.desc, r);
                break;
            }

            // Local stores
            case 0x36: store_slot(em, L(bc[pc + 1]), "I", load_slot(em, S(sp - 1), "I")); break;
            case 0x37: store_slot(em, L(bc[pc + 1]), "J", load_slot(em, S(sp - 2), "J")); break;
            case 0x38: store_slot(em, L(bc[pc + 1]), "F", load_slot(em, S(sp - 1), "F")); break;
            case 0x39: store_slot(em, L(bc[pc + 1]), "D", load_slot(em, S(sp - 2), "D")); break;
            case 0x3A: store_slot(em, L(bc[pc + 1]), "Ljava/lang/Object;", load_slot(em, S(sp - 1), "Ljava/lang/Object;")); break;
            case 0x3B: case 0x3C: case 0x3D: case 0x3E: store_slot(em, L(op - 0x3B), "I", load_slot(em, S(sp - 1), "I")); break;
            case 0x3F: case 0x40: case 0x41: case 0x42: store_slot(em, L(op - 0x3F), "J", load_slot(em, S(sp - 2), "J")); break;
            case 0x43: case 0x44: case 0x45: case 0x46: store_slot(em, L(op - 0x43), "F", load_slot(em, S(sp - 1), "F")); break;
            case 0x47: case 0x48: case 0x49: case 0x4A: store_slot(em, L(op - 0x47), "D", load_slot(em, S(sp - 2), "D")); break;
            case 0x4B: case 0x4C: case 0x4D: case 0x4E: store_slot(em, L(op - 0x4B), "Ljava/lang/Object;", load_slot(em, S(sp - 1), "Ljava/lang/Object;")); break;

            // Array stores
            case 0x4F: case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: {
                struct ASSpec { const char* fn; const char* desc; bool wide; };
                constexpr ASSpec kAS[8] = {
                    {"mcjc_iastore", "I", false}, {"mcjc_lastore", "J", true}, {"mcjc_fastore", "F", false},
                    {"mcjc_dastore", "D", true},  {"mcjc_aastore", "Ljava/lang/Object;", false},
                    {"mcjc_bastore", "I", false}, {"mcjc_castore", "I", false}, {"mcjc_sastore", "I", false},
                };
                const auto& as = kAS[op - 0x4F];
                int vsp = as.wide ? (sp - 2) : (sp - 1);
                std::string arr = load_slot(em, S(vsp - 2), "Ljava/lang/Object;");
                std::string idx = load_slot(em, S(vsp - 1), "I");
                std::string val = load_slot(em, S(vsp), as.desc);
                const bool stack_arr = ea_plan.stack_array_access_pcs.contains(pc);
                if (inline_ops || stack_arr) {
                    if (!lazy && inline_ops) ctx.stats.inline_arrays.fetch_add(1, std::memory_order_relaxed);
                    PrimArrKind bk = (op == 0x54 && pc < prim_arr_kinds.size()) ? prim_arr_kinds[pc] : PrimArrKind::Conflict;
                    emit_inline_array_store(em, lay, op, arr, idx, val, lp, bk, /*skip_gc_keep=*/stack_arr);
                } else {
                    std::string vty = llvm_type_for_desc(as.desc);
                    em.decl_fn(as.fn, "void", "ptr, i32, " + vty);
                    llvm_emit_call(em, "void", as.fn, "ptr " + arr + ", i32 " + idx + ", " + vty + " " + val, lp);
                }
                break;
            }

            // Stack manipulation (raw 8-byte slot copies preserve all types)
            case 0x57: case 0x58: break;
            case 0x59: { // dup
                std::string t = load_slot(em, S(sp - 1), "J");
                store_slot(em, S(sp), "J", t);
                break;
            }
            case 0x5A: { // dup_x1
                std::string t1 = load_slot(em, S(sp - 1), "J"), t2 = load_slot(em, S(sp - 2), "J");
                store_slot(em, S(sp), "J", t1); store_slot(em, S(sp - 1), "J", t2); store_slot(em, S(sp - 2), "J", t1);
                break;
            }
            case 0x5B: { // dup_x2
                std::string t1 = load_slot(em, S(sp - 1), "J"), t2 = load_slot(em, S(sp - 2), "J"), t3 = load_slot(em, S(sp - 3), "J");
                store_slot(em, S(sp), "J", t1); store_slot(em, S(sp - 1), "J", t2);
                store_slot(em, S(sp - 2), "J", t3); store_slot(em, S(sp - 3), "J", t1);
                break;
            }
            case 0x5C: { // dup2
                std::string a = load_slot(em, S(sp - 2), "J"), b = load_slot(em, S(sp - 1), "J");
                store_slot(em, S(sp), "J", a); store_slot(em, S(sp + 1), "J", b);
                break;
            }
            case 0x5D: { // dup2_x1
                std::string a = load_slot(em, S(sp - 2), "J"), b = load_slot(em, S(sp - 1), "J"), c = load_slot(em, S(sp - 3), "J");
                store_slot(em, S(sp + 1), "J", b); store_slot(em, S(sp), "J", a);
                store_slot(em, S(sp - 1), "J", c); store_slot(em, S(sp - 2), "J", b); store_slot(em, S(sp - 3), "J", a);
                break;
            }
            case 0x5E: { // dup2_x2
                std::string a = load_slot(em, S(sp - 2), "J"), b = load_slot(em, S(sp - 1), "J"),
                            c = load_slot(em, S(sp - 3), "J"), d = load_slot(em, S(sp - 4), "J");
                store_slot(em, S(sp + 1), "J", b); store_slot(em, S(sp), "J", a);
                store_slot(em, S(sp - 1), "J", c); store_slot(em, S(sp - 2), "J", d);
                store_slot(em, S(sp - 3), "J", b); store_slot(em, S(sp - 4), "J", a);
                break;
            }
            case 0x5F: { // swap
                std::string a = load_slot(em, S(sp - 1), "J"), b = load_slot(em, S(sp - 2), "J");
                store_slot(em, S(sp - 1), "J", b); store_slot(em, S(sp - 2), "J", a);
                break;
            }

            // Int arithmetic (exact 2's complement wraparound, zero UB)
            case 0x60: case 0x64: case 0x68: case 0x7E: case 0x80: case 0x82: {
                const char* iop = (op == 0x60) ? "add" : (op == 0x64) ? "sub" : (op == 0x68) ? "mul"
                                : (op == 0x7E) ? "and" : (op == 0x80) ? "or" : "xor";
                std::string a = load_slot(em, S(sp - 2), "I"), b = load_slot(em, S(sp - 1), "I"), r = em.next_reg();
                em.body() << "  " << r << " = " << iop << " i32 " << a << ", " << b << "\n";
                store_slot(em, S(sp - 2), "I", r);
                break;
            }
            case 0x6C: {
                std::string a = load_slot(em, S(sp - 2), "I"), b = load_slot(em, S(sp - 1), "I");
                if (inline_ops) {
                    if (!lazy) ctx.stats.inline_divs.fetch_add(1, std::memory_order_relaxed);
                    store_slot(em, S(sp - 2), "I", emit_inline_div_rem(em, "i32", "sdiv", "-2147483648", false, a, b, lp));
                } else {
                    em.need_idiv();
                    store_slot(em, S(sp - 2), "I", llvm_emit_call(em, "i32", "__mcj_idiv", "i32 " + a + ", i32 " + b, lp));
                }
                break;
            }
            case 0x70: {
                std::string a = load_slot(em, S(sp - 2), "I"), b = load_slot(em, S(sp - 1), "I");
                if (inline_ops) {
                    if (!lazy) ctx.stats.inline_divs.fetch_add(1, std::memory_order_relaxed);
                    store_slot(em, S(sp - 2), "I", emit_inline_div_rem(em, "i32", "srem", "-2147483648", true, a, b, lp));
                } else {
                    em.need_irem();
                    store_slot(em, S(sp - 2), "I", llvm_emit_call(em, "i32", "__mcj_irem", "i32 " + a + ", i32 " + b, lp));
                }
                break;
            }
            case 0x74: { // ineg
                std::string a = load_slot(em, S(sp - 1), "I"), r = em.next_reg();
                em.body() << "  " << r << " = sub i32 0, " << a << "\n";
                store_slot(em, S(sp - 1), "I", r);
                break;
            }
            case 0x78: case 0x7A: case 0x7C: { // ishl / ishr / iushr
                const char* sop = (op == 0x78) ? "shl" : (op == 0x7A) ? "ashr" : "lshr";
                std::string a = load_slot(em, S(sp - 2), "I"), b = load_slot(em, S(sp - 1), "I");
                std::string m = em.next_reg(), r = em.next_reg();
                em.body() << "  " << m << " = and i32 " << b << ", 31\n"
                          << "  " << r << " = " << sop << " i32 " << a << ", " << m << "\n";
                store_slot(em, S(sp - 2), "I", r);
                break;
            }
            case 0x84: { // iinc
                std::string a = load_slot(em, L(bc[pc + 1]), "I"), r = em.next_reg();
                em.body() << "  " << r << " = add i32 " << a << ", " << int32_t(int8_t(bc[pc + 2])) << "\n";
                store_slot(em, L(bc[pc + 1]), "I", r);
                break;
            }

            // Long arithmetic
            case 0x61: case 0x65: case 0x69: case 0x7F: case 0x81: case 0x83: {
                const char* iop = (op == 0x61) ? "add" : (op == 0x65) ? "sub" : (op == 0x69) ? "mul"
                                : (op == 0x7F) ? "and" : (op == 0x81) ? "or" : "xor";
                std::string a = load_slot(em, S(sp - 4), "J"), b = load_slot(em, S(sp - 2), "J"), r = em.next_reg();
                em.body() << "  " << r << " = " << iop << " i64 " << a << ", " << b << "\n";
                store_slot(em, S(sp - 4), "J", r);
                break;
            }
            case 0x6D: {
                std::string a = load_slot(em, S(sp - 4), "J"), b = load_slot(em, S(sp - 2), "J");
                if (inline_ops) {
                    if (!lazy) ctx.stats.inline_divs.fetch_add(1, std::memory_order_relaxed);
                    store_slot(em, S(sp - 4), "J",
                               emit_inline_div_rem(em, "i64", "sdiv", "-9223372036854775808", false, a, b, lp));
                } else {
                    em.need_ldiv();
                    store_slot(em, S(sp - 4), "J", llvm_emit_call(em, "i64", "__mcj_ldiv", "i64 " + a + ", i64 " + b, lp));
                }
                break;
            }
            case 0x71: {
                std::string a = load_slot(em, S(sp - 4), "J"), b = load_slot(em, S(sp - 2), "J");
                if (inline_ops) {
                    if (!lazy) ctx.stats.inline_divs.fetch_add(1, std::memory_order_relaxed);
                    store_slot(em, S(sp - 4), "J",
                               emit_inline_div_rem(em, "i64", "srem", "-9223372036854775808", true, a, b, lp));
                } else {
                    em.need_lrem();
                    store_slot(em, S(sp - 4), "J", llvm_emit_call(em, "i64", "__mcj_lrem", "i64 " + a + ", i64 " + b, lp));
                }
                break;
            }
            case 0x75: {
                std::string a = load_slot(em, S(sp - 2), "J"), r = em.next_reg();
                em.body() << "  " << r << " = sub i64 0, " << a << "\n";
                store_slot(em, S(sp - 2), "J", r);
                break;
            }
            case 0x79: case 0x7B: case 0x7D: { // lshl / lshr / lushr
                const char* sop = (op == 0x79) ? "shl" : (op == 0x7B) ? "ashr" : "lshr";
                std::string a = load_slot(em, S(sp - 3), "J"), b = load_slot(em, S(sp - 1), "I");
                std::string m = em.next_reg(), m64 = em.next_reg(), r = em.next_reg();
                em.body() << "  " << m << " = and i32 " << b << ", 63\n"
                          << "  " << m64 << " = zext i32 " << m << " to i64\n"
                          << "  " << r << " = " << sop << " i64 " << a << ", " << m64 << "\n";
                store_slot(em, S(sp - 3), "J", r);
                break;
            }

            // Float & Double arithmetic
            case 0x62: case 0x66: case 0x6A: case 0x6E: case 0x72: {
                const char* fop = (op == 0x62) ? "fadd" : (op == 0x66) ? "fsub" : (op == 0x6A) ? "fmul"
                                : (op == 0x6E) ? "fdiv" : "frem";
                std::string a = load_slot(em, S(sp - 2), "F"), b = load_slot(em, S(sp - 1), "F"), r = em.next_reg();
                em.body() << "  " << r << " = " << fop << " float " << a << ", " << b << "\n";
                store_slot(em, S(sp - 2), "F", r);
                break;
            }
            case 0x76: {
                std::string a = load_slot(em, S(sp - 1), "F"), r = em.next_reg();
                em.body() << "  " << r << " = fneg float " << a << "\n";
                store_slot(em, S(sp - 1), "F", r);
                break;
            }
            case 0x63: case 0x67: case 0x6B: case 0x6F: case 0x73: {
                const char* fop = (op == 0x63) ? "fadd" : (op == 0x67) ? "fsub" : (op == 0x6B) ? "fmul"
                                : (op == 0x6F) ? "fdiv" : "frem";
                std::string a = load_slot(em, S(sp - 4), "D"), b = load_slot(em, S(sp - 2), "D"), r = em.next_reg();
                em.body() << "  " << r << " = " << fop << " double " << a << ", " << b << "\n";
                store_slot(em, S(sp - 4), "D", r);
                break;
            }
            case 0x77: {
                std::string a = load_slot(em, S(sp - 2), "D"), r = em.next_reg();
                em.body() << "  " << r << " = fneg double " << a << "\n";
                store_slot(em, S(sp - 2), "D", r);
                break;
            }

            // Conversions (exact JVMS saturating NaN->0 via llvm.fptosi.sat!)
            case 0x85: { std::string v = load_slot(em, S(sp - 1), "I"), r = em.next_reg(); em.body() << "  " << r << " = sext i32 " << v << " to i64\n"; store_slot(em, S(sp - 1), "J", r); break; }
            case 0x86: { std::string v = load_slot(em, S(sp - 1), "I"), r = em.next_reg(); em.body() << "  " << r << " = sitofp i32 " << v << " to float\n"; store_slot(em, S(sp - 1), "F", r); break; }
            case 0x87: { std::string v = load_slot(em, S(sp - 1), "I"), r = em.next_reg(); em.body() << "  " << r << " = sitofp i32 " << v << " to double\n"; store_slot(em, S(sp - 1), "D", r); break; }
            case 0x88: { std::string v = load_slot(em, S(sp - 2), "J"), r = em.next_reg(); em.body() << "  " << r << " = trunc i64 " << v << " to i32\n"; store_slot(em, S(sp - 2), "I", r); break; }
            case 0x89: { std::string v = load_slot(em, S(sp - 2), "J"), r = em.next_reg(); em.body() << "  " << r << " = sitofp i64 " << v << " to float\n"; store_slot(em, S(sp - 2), "F", r); break; }
            case 0x8A: { std::string v = load_slot(em, S(sp - 2), "J"), r = em.next_reg(); em.body() << "  " << r << " = sitofp i64 " << v << " to double\n"; store_slot(em, S(sp - 2), "D", r); break; }
            case 0x8B: {
                std::string v = load_slot(em, S(sp - 1), "F"), r = em.next_reg();
                em.decl_fn("llvm.fptosi.sat.i32.f32", "i32", "float", false, false, true);
                em.body() << "  " << r << " = call i32 @llvm.fptosi.sat.i32.f32(float " << v << ")\n";
                store_slot(em, S(sp - 1), "I", r);
                break;
            }
            case 0x8C: {
                std::string v = load_slot(em, S(sp - 1), "F"), r = em.next_reg();
                em.decl_fn("llvm.fptosi.sat.i64.f32", "i64", "float", false, false, true);
                em.body() << "  " << r << " = call i64 @llvm.fptosi.sat.i64.f32(float " << v << ")\n";
                store_slot(em, S(sp - 1), "J", r);
                break;
            }
            case 0x8D: { std::string v = load_slot(em, S(sp - 1), "F"), r = em.next_reg(); em.body() << "  " << r << " = fpext float " << v << " to double\n"; store_slot(em, S(sp - 1), "D", r); break; }
            case 0x8E: {
                std::string v = load_slot(em, S(sp - 2), "D"), r = em.next_reg();
                em.decl_fn("llvm.fptosi.sat.i32.f64", "i32", "double", false, false, true);
                em.body() << "  " << r << " = call i32 @llvm.fptosi.sat.i32.f64(double " << v << ")\n";
                store_slot(em, S(sp - 2), "I", r);
                break;
            }
            case 0x8F: {
                std::string v = load_slot(em, S(sp - 2), "D"), r = em.next_reg();
                em.decl_fn("llvm.fptosi.sat.i64.f64", "i64", "double", false, false, true);
                em.body() << "  " << r << " = call i64 @llvm.fptosi.sat.i64.f64(double " << v << ")\n";
                store_slot(em, S(sp - 2), "J", r);
                break;
            }
            case 0x90: { std::string v = load_slot(em, S(sp - 2), "D"), r = em.next_reg(); em.body() << "  " << r << " = fptrunc double " << v << " to float\n"; store_slot(em, S(sp - 2), "F", r); break; }
            case 0x91: { std::string v = load_slot(em, S(sp - 1), "I"), t = em.next_reg(), r = em.next_reg(); em.body() << "  " << t << " = trunc i32 " << v << " to i8\n  " << r << " = sext i8 " << t << " to i32\n"; store_slot(em, S(sp - 1), "I", r); break; }
            case 0x92: { std::string v = load_slot(em, S(sp - 1), "I"), r = em.next_reg(); em.body() << "  " << r << " = and i32 " << v << ", 65535\n"; store_slot(em, S(sp - 1), "I", r); break; }
            case 0x93: { std::string v = load_slot(em, S(sp - 1), "I"), t = em.next_reg(), r = em.next_reg(); em.body() << "  " << t << " = trunc i32 " << v << " to i16\n  " << r << " = sext i16 " << t << " to i32\n"; store_slot(em, S(sp - 1), "I", r); break; }

            // Comparisons (exact branchless JVMS NaN semantics)
            case 0x94: { // lcmp
                std::string a = load_slot(em, S(sp - 4), "J"), b = load_slot(em, S(sp - 2), "J");
                std::string lt = em.next_reg(), gt = em.next_reg(), r1 = em.next_reg(), r = em.next_reg();
                em.body() << "  " << lt << " = icmp slt i64 " << a << ", " << b << "\n"
                          << "  " << gt << " = icmp sgt i64 " << a << ", " << b << "\n"
                          << "  " << r1 << " = select i1 " << gt << ", i32 1, i32 0\n"
                          << "  " << r << " = select i1 " << lt << ", i32 -1, i32 " << r1 << "\n";
                store_slot(em, S(sp - 4), "I", r);
                break;
            }
            case 0x95: case 0x97: { // fcmpl / dcmpl (NaN -> -1)
                bool dbl = (op == 0x97);
                std::string ty = dbl ? "double" : "float";
                std::string a = load_slot(em, S(dbl ? sp - 4 : sp - 2), dbl ? "D" : "F");
                std::string b = load_slot(em, S(dbl ? sp - 2 : sp - 1), dbl ? "D" : "F");
                std::string gt = em.next_reg(), eq = em.next_reg(), r1 = em.next_reg(), r = em.next_reg();
                em.body() << "  " << gt << " = fcmp ogt " << ty << " " << a << ", " << b << "\n"
                          << "  " << eq << " = fcmp oeq " << ty << " " << a << ", " << b << "\n"
                          << "  " << r1 << " = select i1 " << eq << ", i32 0, i32 -1\n"
                          << "  " << r << " = select i1 " << gt << ", i32 1, i32 " << r1 << "\n";
                store_slot(em, S(dbl ? sp - 4 : sp - 2), "I", r);
                break;
            }
            case 0x96: case 0x98: { // fcmpg / dcmpg (NaN -> +1)
                bool dbl = (op == 0x98);
                std::string ty = dbl ? "double" : "float";
                std::string a = load_slot(em, S(dbl ? sp - 4 : sp - 2), dbl ? "D" : "F");
                std::string b = load_slot(em, S(dbl ? sp - 2 : sp - 1), dbl ? "D" : "F");
                std::string lt = em.next_reg(), eq = em.next_reg(), r1 = em.next_reg(), r = em.next_reg();
                em.body() << "  " << lt << " = fcmp olt " << ty << " " << a << ", " << b << "\n"
                          << "  " << eq << " = fcmp oeq " << ty << " " << a << ", " << b << "\n"
                          << "  " << r1 << " = select i1 " << eq << ", i32 0, i32 1\n"
                          << "  " << r << " = select i1 " << lt << ", i32 -1, i32 " << r1 << "\n";
                store_slot(em, S(dbl ? sp - 4 : sp - 2), "I", r);
                break;
            }

            // Conditional & unconditional branches
            case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: {
                constexpr const char* kPred[6] = {"eq", "ne", "slt", "sge", "sgt", "sle"};
                std::string v = load_slot(em, S(sp - 1), "I"), c = em.next_reg();
                int32_t tgt = int32_t(pc) + rd_i2(bc, pc + 1);
                std::string ft = "ft_" + std::to_string(em.next_tu_id());
                const char* prof = (prev_assert_disabled && (op == 0x99 || op == 0x9A))
                    ? em.cold_edge(op == 0x99) : "";
                em.body() << "  " << c << " = icmp " << kPred[op - 0x99] << " i32 " << v << ", 0\n"
                          << "  br i1 " << c << ", label %bb_" << tgt << ", label %" << ft << prof << "\n"
                          << ft << ":\n";
                break;
            }
            case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: {
                constexpr const char* kPred[6] = {"eq", "ne", "slt", "sge", "sgt", "sle"};
                std::string a = load_slot(em, S(sp - 2), "I"), b = load_slot(em, S(sp - 1), "I"), c = em.next_reg();
                int32_t tgt = int32_t(pc) + rd_i2(bc, pc + 1);
                std::string ft = "ft_" + std::to_string(em.next_tu_id());
                em.body() << "  " << c << " = icmp " << kPred[op - 0x9F] << " i32 " << a << ", " << b << "\n"
                          << "  br i1 " << c << ", label %bb_" << tgt << ", label %" << ft << "\n"
                          << ft << ":\n";
                break;
            }
            case 0xA5: case 0xA6: {
                std::string a = load_slot(em, S(sp - 2), "Ljava/lang/Object;");
                std::string b = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                std::string c = em.next_reg();
                int32_t tgt = int32_t(pc) + rd_i2(bc, pc + 1);
                std::string ft = "ft_" + std::to_string(em.next_tu_id());
                em.body() << "  " << c << " = icmp " << (op == 0xA5 ? "eq" : "ne") << " ptr " << a << ", " << b << "\n"
                          << "  br i1 " << c << ", label %bb_" << tgt << ", label %" << ft << "\n"
                          << ft << ":\n";
                break;
            }
            case 0xC6: case 0xC7: {
                std::string a = load_slot(em, S(sp - 1), "Ljava/lang/Object;"), c = em.next_reg();
                int32_t tgt = int32_t(pc) + rd_i2(bc, pc + 1);
                std::string ft = "ft_" + std::to_string(em.next_tu_id());
                em.body() << "  " << c << " = icmp " << (op == 0xC6 ? "eq" : "ne") << " ptr " << a << ", null\n"
                          << "  br i1 " << c << ", label %bb_" << tgt << ", label %" << ft << "\n"
                          << ft << ":\n";
                break;
            }
            case 0xA7:
                em.body() << "  br label %bb_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << "\n";
                block_terminated = true; break;
            case 0xC8:
                em.body() << "  br label %bb_" << (int32_t(pc) + rd_i4(bc, pc + 1)) << "\n";
                block_terminated = true; break;

            // jsr / jsr_w / ret
            case 0xA8:
                store_slot(em, S(sp), "I", std::to_string(pc + len));
                em.body() << "  br label %bb_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << "\n";
                block_terminated = true; break;
            case 0xC9:
                store_slot(em, S(sp), "I", std::to_string(pc + len));
                em.body() << "  br label %bb_" << (int32_t(pc) + rd_i4(bc, pc + 1)) << "\n";
                block_terminated = true; break;
            case 0xA9:
                emit_ret_dispatch(bc[pc + 1], lpad_for_pc(pc)); break;

            // switches
            case 0xAA: {
                size_t p = (pc + 4) & ~size_t(3);
                int32_t def = int32_t(pc) + rd_i4(bc, p);
                int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
                std::string v = load_slot(em, S(sp - 1), "I");
                em.body() << "  switch i32 " << v << ", label %bb_" << def << " [\n";
                if (hi >= lo) {
                    for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k) {
                        em.body() << "    i32 " << int32_t(lo + k) << ", label %bb_"
                                  << (int32_t(pc) + rd_i4(bc, p + 12 + size_t(k) * 4)) << "\n";
                    }
                }
                em.body() << "  ]\n";
                block_terminated = true; break;
            }
            case 0xAB: {
                size_t p = (pc + 4) & ~size_t(3);
                int32_t def = int32_t(pc) + rd_i4(bc, p);
                int32_t np = rd_i4(bc, p + 4);
                std::string v = load_slot(em, S(sp - 1), "I");
                em.body() << "  switch i32 " << v << ", label %bb_" << def << " [\n";
                for (int32_t k = 0; k < np; ++k) {
                    em.body() << "    i32 " << rd_i4(bc, p + 8 + size_t(k) * 8) << ", label %bb_"
                              << (int32_t(pc) + rd_i4(bc, p + 8 + size_t(k) * 8 + 4)) << "\n";
                }
                em.body() << "  ]\n";
                block_terminated = true; break;
            }

            // Returns
            case 0xAC: emit_epilogue_and_ret(load_slot(em, S(sp - 1), "I")); break;
            case 0xAD: emit_epilogue_and_ret(load_slot(em, S(sp - 2), "J")); break;
            case 0xAE: emit_epilogue_and_ret(load_slot(em, S(sp - 1), "F")); break;
            case 0xAF: emit_epilogue_and_ret(load_slot(em, S(sp - 2), "D")); break;
            case 0xB0: emit_epilogue_and_ret(load_slot(em, S(sp - 1), "Ljava/lang/Object;")); break;
            case 0xB1: emit_epilogue_and_ret(""); break;

            // Fields
            case 0xB2: { // getstatic
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                std::string fo;
                if (ctx.resolve_field(o, n, dc, true, fo)) {
                    if (!ctx.clinit_covered_by(cls, fo)) {
                        emit_clinit_if_needed(em, ctx, fo, lp);
                    }
                    std::string sf = aot_sfield_name(fo, n, dc);
                    std::string ty = llvm_type_for_desc(dc);
                    em.decl_global(sf, ty, false);
                    std::string v = em.next_reg();
                    const bool is_ad = (m.name != "<clinit>" && ctx.opts.ir_meta &&
                                        ctx.is_assertion_disabled_field(fo, n));
                    em.body() << "  " << v << " = load " << ty << ", ptr @" << sf
                              << ", align " << llvm_align_for_desc(dc) << "\n";
                    store_slot(em, S(sp), dc, v);
                    cur_assert_disabled = is_ad;
                } else if (const auto* bsf = ctx.find_builtin_sfield(o, n, dc)) {
                    store_slot(em, S(sp), dc, emit_builtin_sfield_val(em, ctx, *bsf, lp));
                } else {
                    emit_throw_no_such_field(em, o + "." + n + ":" + dc, lp);
                    block_terminated = true;
                }
                break;
            }
            case 0xB3: { // putstatic
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                int vsp = is_wide_desc(dc) ? (sp - 2) : (sp - 1);
                std::string fo;
                if (ctx.resolve_field(o, n, dc, true, fo)) {
                    if (!ctx.clinit_covered_by(cls, fo)) {
                        emit_clinit_if_needed(em, ctx, fo, lp);
                    }
                    std::string sf = aot_sfield_name(fo, n, dc);
                    std::string ty = llvm_type_for_desc(dc);
                    em.decl_global(sf, ty, false);
                    std::string v = load_slot(em, S(vsp), dc);
                    em.body() << "  store " << ty << " " << v << ", ptr @" << sf
                              << ", align " << llvm_align_for_desc(dc) << "\n";
                } else {
                    emit_throw_no_such_field(em, o + "." + n + ":" + dc, lp);
                    block_terminated = true;
                }
                break;
            }
            case 0xB4: { // getfield (single direct GEP + load!)
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                std::string obj = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                if (!trivial_getter) emit_null_check(em, obj, "Null object in getfield " + o + "." + n, lp);
                std::string fo;
                if (ctx.resolve_field(o, n, dc, false, fo)) {
                    uint32_t off = lay.field_offset(fo, n, dc);
                    std::string ty = llvm_type_for_desc(dc);
                    std::string fp = em.next_reg(), fv = em.next_reg();
                    em.body() << "  " << fp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off << "\n"
                              << "  " << fv << " = load " << ty << ", ptr " << fp
                              << ", align " << llvm_align_for_desc(dc) << "\n";
                    store_slot(em, S(sp - 1), dc, fv);
                } else if (const auto* bf = ctx.find_builtin_field(o, n, dc); bf && !bf->getter_fn.empty()) {
                    std::string ty = llvm_type_for_desc(dc);
                    em.decl_fn(bf->getter_fn, ty, "ptr");
                    store_slot(em, S(sp - 1), dc, llvm_emit_call(em, ty, bf->getter_fn, "ptr " + obj, lp));
                } else {
                    emit_throw_no_such_field(em, o + "." + n + ":" + dc, lp);
                    block_terminated = true;
                }
                break;
            }
            case 0xB5: { // putfield (single direct GEP + store!)
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                int vsp = is_wide_desc(dc) ? (sp - 2) : (sp - 1);
                int osp = vsp - 1;
                std::string obj = load_slot(em, S(osp), "Ljava/lang/Object;");
                std::string val = load_slot(em, S(vsp), dc);
                emit_null_check(em, obj, "Null object in putfield " + o + "." + n, lp);
                std::string fo;
                if (ctx.resolve_field(o, n, dc, false, fo)) {
                    uint32_t off = lay.field_offset(fo, n, dc);
                    std::string ty = llvm_type_for_desc(dc);
                    std::string fp = em.next_reg();
                    em.body() << "  " << fp << " = getelementptr inbounds i8, ptr " << obj << ", i64 " << off << "\n"
                              << "  store " << ty << " " << val << ", ptr " << fp
                              << ", align " << llvm_align_for_desc(dc) << "\n";
                } else if (const auto* bf = ctx.find_builtin_field(o, n, dc); bf && !bf->setter_fn.empty()) {
                    std::string ty = llvm_type_for_desc(dc);
                    em.decl_fn(bf->setter_fn, "void", "ptr, " + ty);
                    llvm_emit_call(em, "void", bf->setter_fn, "ptr " + obj + ", " + ty + " " + val, lp);
                } else {
                    emit_throw_no_such_field(em, o + "." + n + ":" + dc, lp);
                    block_terminated = true;
                }
                break;
            }

            // Invocations
            case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                if (op == 0xB6 || op == 0xB9) {
                    auto fit = ea_plan.fused_map_iter.find(pc);
                    auto eit = ea_plan.by_pc.find(pc);
                    const bool has_stack_iter = (eit != ea_plan.by_pc.end() && eit->second.kind == EaKind::Iter);
                    if (fit != ea_plan.fused_map_iter.end() || has_stack_iter) {
                        EaIterKind ik = (fit != ea_plan.fused_map_iter.end()) ? fit->second.kind : eit->second.iter_kind;
                        std::string buf_ir = has_stack_iter ? emit_ea_init_iter(eit->second) : "null";
                        NotailCallScope nt_scope(has_stack_iter || stack_sensitive || is_reflective);
                        if (ik == EaIterKind::ListIterIdx) {
                            std::string recv = load_slot(em, S(sp - 2), "Ljava/lang/Object;");
                            std::string idx_r = load_slot(em, S(sp - 1), "I");
                            em.decl_fn("rt_List_listIterator_I_stack", "ptr", "ptr, i32, ptr");
                            std::string res = llvm_emit_call(
                                em, "ptr", "rt_List_listIterator_I_stack",
                                "ptr " + recv + ", i32 " + idx_r + ", ptr " + buf_ir, lp);
                            store_slot(em, S(sp - 2), "Ljava/lang/Object;", res);
                        } else {
                            const char* fn = "rt_Iterable_iterator_stack";
                            if (ik == EaIterKind::ListIter0) fn = "rt_List_listIterator_stack";
                            else if (ik == EaIterKind::MapKeys) fn = "rt_Map_key_iterator_stack";
                            else if (ik == EaIterKind::MapEntries) fn = "rt_Map_entry_iterator_stack";
                            else if (ik == EaIterKind::MapValues) fn = "rt_Map_value_iterator_stack";
                            std::string recv = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                            em.decl_fn(fn, "ptr", "ptr, ptr");
                            std::string res = llvm_emit_call(
                                em, "ptr", fn, "ptr " + recv + ", ptr " + buf_ir, lp);
                            store_slot(em, S(sp - 1), "Ljava/lang/Object;", res);
                        }
                        if (fit != ea_plan.fused_map_iter.end()) {
                            len += fit->second.skip_len;
                        }
                        break;
                    }
                }
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                if (inline_ops && op == 0xB6 && len == 3 && sp >= 1 &&
                    n == "getClass" && dc == "()Ljava/lang/Class;" && !o.empty() &&
                    pc + 3 < bc.size() && bc[pc + 3] == 0x57 && !label_pcs.count(pc + 3)) {
                    // Object.getClass() is final native; when immediately popped its only
                    // observable effect is throwing NullPointerException on a null receiver.
                    std::string recv = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                    emit_null_check_nomsg(em, recv, lp);
                    len = 4;
                    break;
                }
                if (inline_ops && op == 0xB8 && sp >= 1 &&
                    o == "java/util/Objects" && n == "requireNonNull" &&
                    dc == "(Ljava/lang/Object;)Ljava/lang/Object;") {
                    std::string arg = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                    emit_null_check_nomsg(em, arg, lp);
                    store_slot(em, S(sp - 1), "Ljava/lang/Object;", arg);
                    break;
                }
                NotailCallScope nt_scope(stack_sensitive || is_reflective);
                if (emit_llvm_invoke_op(em, ctx, lay, cls, op, sp, o, n, dc, lp, is_static, is_iface)) block_terminated = true;
                break;
            }
            case 0xBA: {
                if (auto eit = ea_plan.by_pc.find(pc);
                    eit != ea_plan.by_pc.end() && eit->second.kind == EaKind::Lambda) {
                    const auto& lam = ctx.indy_lambdas()[static_cast<size_t>(eit->second.lam_id)];
                    const auto& ll = lay.lambda_layout(lam.id);
                    int total_slots = 0;
                    for (const auto& cd : lam.cap_descs) total_slots += is_wide_desc(cd) ? 2 : 1;
                    int base = sp - total_slots;
                    std::vector<std::string> cap_regs;
                    cap_regs.reserve(lam.cap_descs.size());
                    int cur = base;
                    for (const auto& cd : lam.cap_descs) {
                        cap_regs.push_back(load_slot(em, S(cur), cd));
                        cur += is_wide_desc(cd) ? 2 : 1;
                    }
                    std::string lci = aot_lambda_ci_name(lam.id);
                    em.decl_global(lci, "%McjClassInfo", false);
                    std::string r = emit_ea_init_header(eit->second, "_ZTV6McjObj", "@" + lci);
                    for (size_t i = 0; i < lam.cap_descs.size(); ++i) {
                        std::string fp = em.next_reg();
                        em.body() << "  " << fp << " = getelementptr inbounds i8, ptr " << r
                                  << ", i64 " << ll.cap_offsets[i] << "\n"
                                  << "  store " << llvm_type_for_desc(lam.cap_descs[i]) << " " << cap_regs[i]
                                  << ", ptr " << fp << ", align " << llvm_align_for_desc(lam.cap_descs[i]) << "\n";
                    }
                    store_slot(em, S(base), "Ljava/lang/Object;", r);
                    break;
                }
                if (emit_llvm_invokedynamic(em, ctx, lay, cls, m, pc, rd_u2(bc, pc + 1), sp, lp, entry_allocas)) {
                    block_terminated = true;
                }
                break;
            }

            // Allocation, casts, monitors, throw
            case 0xBB: { // new
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                std::string r;
                if (auto eit = ea_plan.by_pc.find(pc); eit != ea_plan.by_pc.end()) {
                    if (!ctx.clinit_covered_by(cls, cn)) {
                        emit_clinit_if_needed(em, ctx, cn, lp);
                    }
                    std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
                    r = emit_ea_init_header(eit->second, "_ZTV6McjObj", ci);
                } else if (const auto* cl = lay.find_class_layout(cn)) {
                    if (!ctx.clinit_covered_by(cls, cn)) {
                        emit_clinit_if_needed(em, ctx, cn, lp);
                    }
                    std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
                    r = emit_new_subobj_call(em, ctx, lay, ci, cl->base_kind, cl->total_size, lp);
                } else if (const auto* bc_spec = ctx.find_builtin_class(cn); bc_spec && !bc_spec->alloc_fn.empty()) {
                    em.decl_fn(bc_spec->alloc_fn, "ptr", "");
                    r = llvm_emit_call(em, "ptr", bc_spec->alloc_fn, "", lp);
                } else {
                    std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
                    r = emit_new_subobj_call(em, ctx, lay, ci, MCJ_BK_OBJ, lay.target().base_user_offset[MCJ_BK_OBJ], lp);
                }
                store_slot(em, S(sp), "Ljava/lang/Object;", r);
                break;
            }
            case 0xBC: { // newarray
                if (auto eit = ea_plan.by_pc.find(pc); eit != ea_plan.by_pc.end()) {
                    const char* ci_sym = nullptr;
                    switch (eit->second.atype) {
                        case 4: ci_sym = "MCJ_CLS_ARR_Z"; break;
                        case 5: ci_sym = "MCJ_CLS_ARR_C"; break;
                        case 6: ci_sym = "MCJ_CLS_ARR_F"; break;
                        case 7: ci_sym = "MCJ_CLS_ARR_D"; break;
                        case 8: ci_sym = "MCJ_CLS_ARR_B"; break;
                        case 9: ci_sym = "MCJ_CLS_ARR_S"; break;
                        case 10: ci_sym = "MCJ_CLS_ARR_I"; break;
                        case 11: ci_sym = "MCJ_CLS_ARR_J"; break;
                        default: break;
                    }
                    if (ci_sym) {
                        em.decl_global(ci_sym, "%McjClassInfo", true);
                        std::string r = emit_ea_init_array(eit->second, "_ZTV12McjArrayBase", std::string("@") + ci_sym);
                        store_slot(em, S(sp - 1), "Ljava/lang/Object;", r);
                        break;
                    }
                }
                std::string len_r = load_slot(em, S(sp - 1), "I");
                em.decl_fn("mcjc_new_prim_array", "ptr", "i8, i32");
                std::string r = llvm_emit_call(em, "ptr", "mcjc_new_prim_array",
                                               "i8 " + std::to_string(unsigned(bc[pc + 1])) + ", i32 " + len_r, lp);
                store_slot(em, S(sp - 1), "Ljava/lang/Object;", r);
                break;
            }
            case 0xBD: { // anewarray
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                if (auto eit = ea_plan.by_pc.find(pc); eit != ea_plan.by_pc.end()) {
                    std::string arr_desc = (!cn.empty() && cn[0] == '[') ? ("[" + cn) : ("[L" + cn + ";");
                    std::string arr_ci = llvm_emit_ci_ptr(em, ctx, arr_desc, lp);
                    std::string r = emit_ea_init_array(eit->second, "_ZTV11McjObjArray", arr_ci);
                    store_slot(em, S(sp - 1), "Ljava/lang/Object;", r);
                    break;
                }
                std::string len_r = load_slot(em, S(sp - 1), "I");
                std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
                em.decl_fn("mcjc_new_obj_array", "ptr", "ptr, i32");
                std::string r = llvm_emit_call(em, "ptr", "mcjc_new_obj_array", "ptr " + ci + ", i32 " + len_r, lp);
                store_slot(em, S(sp - 1), "Ljava/lang/Object;", r);
                break;
            }
            case 0xBE: { // arraylength
                std::string arr = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                const bool stack_arr = ea_plan.stack_array_access_pcs.contains(pc);
                if (inline_ops || stack_arr) {
                    if (!lazy && inline_ops) ctx.stats.inline_arrays.fetch_add(1, std::memory_order_relaxed);
                    emit_null_check(em, arr, "Null array", lp);
                    std::string lp_ptr = em.next_reg(), len_r = em.next_reg();
                    em.body() << "  " << lp_ptr << " = getelementptr inbounds i8, ptr " << arr
                              << ", i64 " << lay.target().off_arr_len << "\n"
                              << "  " << len_r << " = load i32, ptr " << lp_ptr << ", align 4\n";
                    store_slot(em, S(sp - 1), "I", len_r);
                } else {
                    em.decl_fn("mcjc_array_length", "i32", "ptr");
                    store_slot(em, S(sp - 1), "I", llvm_emit_call(em, "i32", "mcjc_array_length", "ptr " + arr, lp));
                }
                break;
            }
            case 0xBF: { // athrow
                std::string ex = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                em.decl_fn("mcjc_throw", "void", "ptr", false, true, false);
                llvm_emit_call(em, "void", "mcjc_throw", "ptr " + ex, lp, /*is_noreturn=*/true, false);
                block_terminated = true;
                break;
            }
            case 0xC0: { // checkcast
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                std::string obj = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                if (inline_ops && cn == "java/lang/Object") {
                    if (!lazy) ctx.stats.inline_casts.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                if (inline_ops &&
                    emit_array_class_test_at(em, ctx, lay.target().off_obj_klass, cn, obj, S(sp - 1), true, lp)) {
                    if (!lazy) ctx.stats.inline_casts.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
                if (emit_class_test(em, ctx, lay, cn, obj, ci, S(sp - 1), true, lp)) break;
                if (inline_ops && !llvm_direct_ci_sym(ctx, cn).empty()) {
                    if (!lazy) ctx.stats.inline_casts.fetch_add(1, std::memory_order_relaxed);
                    emit_direct_checkcast(em, ctx, lay.target().off_obj_klass, lay.target().off_ci_cls_id,
                                          cn, obj, ci, lp);
                    break;
                }
                em.decl_fn("mcjc_checkcast", "ptr", "ptr, ptr");
                store_slot(em, S(sp - 1), "Ljava/lang/Object;",
                           llvm_emit_call(em, "ptr", "mcjc_checkcast", "ptr " + obj + ", ptr " + ci, lp));
                break;
            }
            case 0xC1: { // instanceof
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                std::string obj = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                if (inline_ops &&
                    emit_array_class_test_at(em, ctx, lay.target().off_obj_klass, cn, obj, S(sp - 1), false, lp)) {
                    ctx.stats.inline_instanceofs.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
                if (emit_class_test(em, ctx, lay, cn, obj, ci, S(sp - 1), false, lp)) break;
                if (inline_ops && !llvm_direct_ci_sym(ctx, cn).empty()) {
                    ctx.stats.inline_instanceofs.fetch_add(1, std::memory_order_relaxed);
                    emit_direct_instanceof(em, ctx, lay.target().off_obj_klass, lay.target().off_ci_cls_id,
                                           cn, obj, ci, S(sp - 1), lp);
                    break;
                }
                em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr", false, false, true);
                store_slot(em, S(sp - 1), "I",
                           llvm_emit_call(em, "i32", "mcjc_instanceof", "ptr " + obj + ", ptr " + ci, lp, false, true));
                break;
            }
            case 0xC2: { // monitorenter
                std::string obj = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                em.decl_fn("mcjc_monitorenter", "void", "ptr");
                llvm_emit_call(em, "void", "mcjc_monitorenter", "ptr " + obj, lp);
                break;
            }
            case 0xC3: { // monitorexit
                std::string obj = load_slot(em, S(sp - 1), "Ljava/lang/Object;");
                em.decl_fn("mcjc_monitorexit", "void", "ptr");
                llvm_emit_call(em, "void", "mcjc_monitorexit", "ptr " + obj, lp);
                break;
            }
            case 0xC4: { // wide
                uint8_t sub = bc[pc + 1];
                uint16_t idx = rd_u2(bc, pc + 2);
                switch (sub) {
                    case 0x15: store_slot(em, S(sp), "I", load_slot(em, L(idx), "I")); break;
                    case 0x16: store_slot(em, S(sp), "J", load_slot(em, L(idx), "J")); break;
                    case 0x17: store_slot(em, S(sp), "F", load_slot(em, L(idx), "F")); break;
                    case 0x18: store_slot(em, S(sp), "D", load_slot(em, L(idx), "D")); break;
                    case 0x19: store_slot(em, S(sp), "Ljava/lang/Object;", load_slot(em, L(idx), "Ljava/lang/Object;")); break;
                    case 0x36: store_slot(em, L(idx), "I", load_slot(em, S(sp - 1), "I")); break;
                    case 0x37: store_slot(em, L(idx), "J", load_slot(em, S(sp - 2), "J")); break;
                    case 0x38: store_slot(em, L(idx), "F", load_slot(em, S(sp - 1), "F")); break;
                    case 0x39: store_slot(em, L(idx), "D", load_slot(em, S(sp - 2), "D")); break;
                    case 0x3A: store_slot(em, L(idx), "Ljava/lang/Object;", load_slot(em, S(sp - 1), "Ljava/lang/Object;")); break;
                    case 0x84: {
                        int16_t delta = rd_i2(bc, pc + 4);
                        std::string a = load_slot(em, L(idx), "I"), r = em.next_reg();
                        em.body() << "  " << r << " = add i32 " << a << ", " << int32_t(delta) << "\n";
                        store_slot(em, L(idx), "I", r);
                        break;
                    }
                    case 0xA9: emit_ret_dispatch(idx, lpad_for_pc(pc)); break;
                    default: break;
                }
                break;
            }
            case 0xC5: { // multianewarray
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                int ndims = bc[pc + 3];
                int base = sp - ndims;
                std::string dbuf = "%mdims_" + std::to_string(em.next_tu_id());
                entry_allocas << "  " << dbuf << " = alloca [" << std::max(ndims, 1) << " x i32], align 4\n";
                for (int k = 0; k < ndims; ++k) {
                    std::string dv = load_slot(em, S(base + k), "I");
                    std::string dp = em.next_reg();
                    em.body() << "  " << dp << " = getelementptr inbounds i32, ptr " << dbuf << ", i64 " << k << "\n"
                              << "  store i32 " << dv << ", ptr " << dp << ", align 4\n";
                }
                std::string ci = llvm_emit_ci_ptr(em, ctx, cn, lp);
                em.decl_fn("mcjc_multianewarray", "ptr", "ptr, ptr, i32");
                std::string r = llvm_emit_call(em, "ptr", "mcjc_multianewarray",
                                               "ptr " + ci + ", ptr " + dbuf + ", i32 " + std::to_string(ndims), lp);
                store_slot(em, S(base), "Ljava/lang/Object;", r);
                break;
            }
            default: {
                std::string ms = em.intern_cstr("Unsupported opcode 0x" + hex64(op).substr(14));
                em.decl_fn("mcjc_throw_icce", "void", "ptr", false, true, false);
                llvm_emit_call(em, "void", "mcjc_throw_icce", "ptr " + ms, lp, true, false);
                block_terminated = true;
                break;
            }
        }
        prev_assert_disabled = cur_assert_disabled;
        pc += len;
    }
    em.clear_lazy_frame();

    if (!block_terminated) {
        em.body() << "  unreachable\n";
    }

    // Emit cleanup landingpad (if referenced)
    if (used_lpad_cleanup) {
        em.body() << "lpad_cleanup:\n"
                  << "  %lpc = landingpad { ptr, i32 } cleanup\n";
        if (is_sync) {
            std::string so = em.next_reg(), sn = em.next_reg();
            em.body() << "  " << so << " = load ptr, ptr %__sync_obj, align 8\n"
                      << "  " << sn << " = icmp ne ptr " << so << ", null\n"
                      << "  br i1 " << sn << ", label %lpc_unlock, label %lpc_pop\n"
                      << "lpc_unlock:\n"
                      << "  call void @mcjc_monitorexit(ptr " << so << ")\n"
                      << "  br label %lpc_pop\n"
                      << "lpc_pop:\n";
        }
        if (has_frame || lazy) {
            em.body() << "  call void @mcjc_frame_pop(ptr %__frame)\n";
        }
        emit_ea_lifetime_ends();
        em.body() << "  resume { ptr, i32 } %lpc\n";
    }

    // Emit catch landingpad (real Itanium C++ ABI catch for McjObj* + cleanup fallback!)
    if (used_lpad_catch) {
        em.decl_global("_ZTIP6McjObj", "ptr", true);
        em.decl_fn("llvm.eh.typeid.for", "i32", "ptr", false, false, true);
        em.decl_fn("__cxa_begin_catch", "ptr", "ptr", false, false, true);
        em.decl_fn("__cxa_end_catch", "void", "");
        em.decl_fn("mcjc_throw", "void", "ptr", false, true, false);

        em.body() << "lpad_catch:\n"
                  << "  %lpk = landingpad { ptr, i32 }\n"
                  << "          cleanup\n"
                  << "          catch ptr @_ZTIP6McjObj\n"
                  << "  %exn_ptr = extractvalue { ptr, i32 } %lpk, 0\n"
                  << "  %exn_sel = extractvalue { ptr, i32 } %lpk, 1\n"
                  << "  %mcj_tid = call i32 @llvm.eh.typeid.for(ptr @_ZTIP6McjObj)\n"
                  << "  %is_mcj = icmp eq i32 %exn_sel, %mcj_tid\n"
                  << "  br i1 %is_mcj, label %catch_mcj, label %catch_foreign\n"
                  << "catch_mcj:\n"
                  << "  %caught_ex = call ptr @__cxa_begin_catch(ptr %exn_ptr)\n"
                  << "  call void @__cxa_end_catch()\n"
                  << "  %cur_pc = load i32, ptr %__pc, align 4\n";

        for (size_t ei = 0; ei < m.code.exceptions.size(); ++ei) {
            const auto& ex = m.code.exceptions[ei];
            std::string bb_hit = "eh_hit_" + std::to_string(ei);
            std::string bb_nxt = "eh_nxt_" + std::to_string(ei);
            std::string ge = em.next_reg(), lt = em.next_reg(), in_rng = em.next_reg();
            em.body() << "  " << ge << " = icmp sge i32 %cur_pc, " << ex.start_pc << "\n"
                      << "  " << lt << " = icmp slt i32 %cur_pc, " << ex.end_pc << "\n"
                      << "  " << in_rng << " = and i1 " << ge << ", " << lt << "\n";
            if (ex.catch_type.empty()) {
                em.body() << "  br i1 " << in_rng << ", label %" << bb_hit << ", label %" << bb_nxt << "\n";
            } else {
                std::string bb_typ = "eh_typ_" + std::to_string(ei);
                em.body() << "  br i1 " << in_rng << ", label %" << bb_typ << ", label %" << bb_nxt << "\n"
                          << bb_typ << ":\n";
                std::string ci = llvm_emit_ci_ptr(em, ctx, ex.catch_type, "");
                em.decl_fn("mcjc_instanceof", "i32", "ptr, ptr");
                std::string inst = llvm_emit_call(em, "i32", "mcjc_instanceof",
                                                  "ptr %caught_ex, ptr " + ci, "");
                std::string match = em.next_reg();
                em.body() << "  " << match << " = icmp ne i32 " << inst << ", 0\n"
                          << "  br i1 " << match << ", label %" << bb_hit << ", label %" << bb_nxt << "\n";
            }
            em.body() << bb_hit << ":\n"
                      << "  store ptr %caught_ex, ptr %S_0, align 8\n"
                      << "  br label %bb_" << ex.handler_pc << "\n"
                      << bb_nxt << ":\n";
        }

        // No handler matched: release monitor, pop frame, and rethrow the Java exception!
        if (is_sync) {
            std::string so = em.next_reg(), sn = em.next_reg();
            em.body() << "  " << so << " = load ptr, ptr %__sync_obj, align 8\n"
                      << "  " << sn << " = icmp ne ptr " << so << ", null\n"
                      << "  br i1 " << sn << ", label %eh_re_unlock, label %eh_re_pop\n"
                      << "eh_re_unlock:\n"
                      << "  call void @mcjc_monitorexit(ptr " << so << ")\n"
                      << "  br label %eh_re_pop\n"
                      << "eh_re_pop:\n";
        }
        if (has_frame) {
            em.body() << "  call void @mcjc_frame_pop(ptr %__frame)\n";
        }
        emit_ea_lifetime_ends();
        em.body() << "  call void @mcjc_throw(ptr %caught_ex)\n"
                  << "  unreachable\n"
                  << "catch_foreign:\n";
        if (is_sync) {
            std::string so = em.next_reg(), sn = em.next_reg();
            em.body() << "  " << so << " = load ptr, ptr %__sync_obj, align 8\n"
                      << "  " << sn << " = icmp ne ptr " << so << ", null\n"
                      << "  br i1 " << sn << ", label %cf_unlock, label %cf_pop\n"
                      << "cf_unlock:\n"
                      << "  call void @mcjc_monitorexit(ptr " << so << ")\n"
                      << "  br label %cf_pop\n"
                      << "cf_pop:\n";
        }
        if (has_frame) {
            em.body() << "  call void @mcjc_frame_pop(ptr %__frame)\n";
        }
        emit_ea_lifetime_ends();
        em.body() << "  resume { ptr, i32 } %lpk\n";
    }

    std::string fn_body_str = em.body().str();
    em.body() = std::move(prev_body);
    em.body() << fn_hdr.str() << entry_allocas.str() << fn_body_str << "}\n\n";
    (void)parent_em;
}

} // namespace mcj
