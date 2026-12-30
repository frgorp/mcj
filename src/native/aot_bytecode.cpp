#include "native/aot_bytecode.h"
#include "native/aot_indy.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <cstring>
#include <queue>
#include <set>
#include <sstream>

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

bool opcode_can_throw(uint8_t op) {
    if (op >= 0x2E && op <= 0x35) return true; // *aload
    if (op >= 0x4F && op <= 0x56) return true; // *astore
    if (op == 0x6C || op == 0x6D || op == 0x70 || op == 0x71) return true; // idiv/ldiv/irem/lrem
    if (op >= 0xB2 && op <= 0xC3) return true; // fields, invokes, indy, new, arrays, athrow, checkcast, instanceof, monitor
    if (op == 0xC5) return true;               // multianewarray
    if (op == 0x12 || op == 0x13 || op == 0x14) return true; // ldc (condy)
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

void emit_ret_dispatch(std::ostream& out, uint16_t local_idx, const std::set<size_t>& jsr_ret_pcs) {
    if (jsr_ret_pcs.empty()) {
        out << "    mcj_throw_icce(\"ret without jsr target\");\n";
        return;
    }
    out << "    switch (L[" << local_idx << "].i) {\n";
    for (size_t rpc : jsr_ret_pcs) {
        out << "        case " << rpc << ": goto L_" << rpc << ";\n";
    }
    out << "        default: mcj_throw_icce(\"Invalid ret address\");\n    }\n";
}

} // namespace

size_t aot_jvm_insn_len(const std::vector<uint8_t>& bc, size_t pc) {
    if (pc >= bc.size()) return 0;
    uint8_t op = bc[pc];
    switch (op) {
        case 0x10: case 0x12: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19:
        case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0xA9: case 0xBC:
            return 2;
        case 0x11: case 0x13: case 0x14: case 0x84:
        case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
        case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
        case 0xA5: case 0xA6: case 0xA7: case 0xA8:
        case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: case 0xB8:
        case 0xBB: case 0xBD: case 0xC0: case 0xC1: case 0xC6: case 0xC7:
            return 3;
        case 0xC5: return 4;
        case 0xB9: case 0xBA: case 0xC8: case 0xC9: return 5;
        case 0xAA: {
            size_t p = (pc + 4) & ~size_t(3);
            if (p + 12 > bc.size()) return bc.size() - pc;
            int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
            if (hi < lo) return (p - pc) + 12;
            return (p - pc) + 12 + size_t(int64_t(hi) - int64_t(lo) + 1) * 4;
        }
        case 0xAB: {
            size_t p = (pc + 4) & ~size_t(3);
            if (p + 8 > bc.size()) return bc.size() - pc;
            int32_t np = rd_i4(bc, p + 4);
            if (np < 0) return (p - pc) + 8;
            return (p - pc) + 8 + size_t(np) * 8;
        }
        case 0xC4:
            if (pc + 1 >= bc.size()) return 1;
            return (bc[pc + 1] == 0x84) ? 6 : 4;
        default:
            return 1;
    }
}

void aot_emit_method_proto(std::ostream& out, const ParsedClass& c, const ParsedMethod& m) {
    std::string ret = parse_method_return_desc(m.descriptor);
    auto params = parse_method_param_descs(m.descriptor);
    bool is_static = (m.access_flags & ACC_STATIC) != 0;
    out << aot_cpp_type(ret) << " " << aot_fn_name(c.name, m.name, m.descriptor) << "(";
    bool first = true;
    if (!is_static) {
        out << "McjObj* p_this";
        first = false;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        if (!first) out << ", ";
        out << aot_cpp_type(params[i]) << " p_" << i;
        first = false;
    }
    out << ")";
}

void aot_emit_invoke_op(std::ostream& out,
                        const AotContext& ctx,
                        const ParsedClass& caller_cls,
                        uint8_t op,
                        int sp,
                        const std::string& o,
                        const std::string& n,
                        const std::string& dc) {
    auto mp = parse_method_param_descs(dc);
    std::string ret = parse_method_return_desc(dc);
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

    auto emit_args = [&](bool with_recv, bool check_recv_null) {
        bool first = true;
        if (with_recv) {
            if (check_recv_null) out << "mcj_check_null(S[" << base << "].r)";
            else out << "S[" << base << "].r";
            first = false;
        }
        for (size_t i = 0; i < mp.size(); ++i) {
            if (!first) out << ", ";
            out << "S[" << arg_slots[i] << "]." << aot_slot_field(mp[i]);
            first = false;
        }
    };

    // Array .clone() and Object methods on array types (e.g. "[I".clone())
    if (!is_static && !o.empty() && o[0] == '[') {
        if (n == "clone" && dc == "()Ljava/lang/Object;") {
            out << "    S[" << base << "].r = mcj_array_clone(mcj_check_null(S[" << base << "].r));\n";
            return;
        }
        // Any other method on an array is inherited from java/lang/Object
        if (const auto* bm = ctx.find_builtin_method("java/lang/Object", n, dc, false, false)) {
            out << "    ";
            if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
            out << bm->cpp_fn << "(";
            emit_args(true, true);
            out << ");\n";
            return;
        }
    }

    // 1. invokestatic (0xB8)
    if (is_static) {
        if (const ParsedClass* impl = ctx.resolve_static_impl(o, n, dc)) {
            out << "    " << aot_clinit_name(impl->name) << "(); ";
            if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
            out << aot_fn_name(impl->name, n, dc) << "(";
            emit_args(false, false);
            out << ");\n";
            return;
        }
        if (const auto* bm = ctx.find_builtin_method(o, n, dc, true, false)) {
            out << "    ";
            if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
            out << bm->cpp_fn << "(";
            emit_args(false, false);
            out << ");\n";
            return;
        }
        out << "    mcj_throw_no_such_method(" << aot_octal_str_lit(o + "." + n + dc) << ");\n";
        return;
    }

    // 2. invokespecial (0xB7): <init>, private, super.m(), Interface.super.m()
    if (op == 0xB7) {
        if (const ParsedClass* impl = ctx.resolve_special_impl(caller_cls, o, n, dc)) {
            out << "    ";
            if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
            out << aot_fn_name(impl->name, n, dc) << "(";
            emit_args(true, true);
            out << ");\n";
            return;
        }
        if (const auto* bm = ctx.find_builtin_method(o, n, dc, false, n == "<init>")) {
            // Non-virtual invokespecial on java/lang/Object hooks (e.g. super.hashCode() in snakeyaml Node,
            // super.clone() in Cloneable subclasses) must bypass rt_Object_*'s virtual dispatch to McjObj::j_*.
            if (bm->owner == "java/lang/Object") {
                if (n == "hashCode" && dc == "()I") {
                    out << "    S[" << base << "].i = mcj_check_null(S[" << base << "].r)->McjObj::j_hashCode();\n";
                    return;
                }
                if (n == "equals" && dc == "(Ljava/lang/Object;)Z") {
                    out << "    S[" << base << "].i = mcj_check_null(S[" << base << "].r)->McjObj::j_equals(S[" << (base + 1) << "].r) ? 1 : 0;\n";
                    return;
                }
                if (n == "toString" && dc == "()Ljava/lang/String;") {
                    out << "    S[" << base << "].r = mcj_check_null(S[" << base << "].r)->McjObj::j_toString();\n";
                    return;
                }
                if (n == "clone" && dc == "()Ljava/lang/Object;") {
                    out << "    S[" << base << "].r = mcj_check_null(S[" << base << "].r)->McjObj::j_clone();\n";
                    return;
                }
            }
            out << "    ";
            if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
            out << bm->cpp_fn << "(";
            emit_args(true, true);
            out << ");\n";
            return;
        }
        if (n == "<init>") {
            // Super constructor of an unmodeled external base class: null-check and continue
            out << "    mcj_check_null(S[" << base << "].r);\n";
            return;
        }
        out << "    mcj_throw_no_such_method(" << aot_octal_str_lit(o + "." + n + dc) << ");\n";
        return;
    }

    // 3. invokevirtual (0xB6) & invokeinterface (0xB9)
    // Java 11+ nestmate private call via invokevirtual/invokeinterface MUST dispatch directly!
    if (const ParsedClass* priv_impl = ctx.find_private_method_owner(o, n, dc)) {
        out << "    ";
        if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
        out << aot_fn_name(priv_impl->name, n, dc) << "(";
        emit_args(true, true);
        out << ");\n";
        return;
    }

    std::string scope_pkg;
    if (ctx.needs_vdisp(o, n, dc, scope_pkg)) {
        out << "    ";
        if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
        out << aot_vdisp_name(scope_pkg, n, dc) << "(";
        emit_args(true, false); // vdisp itself performs null check
        out << ");\n";
        return;
    }

    // Direct builtin call (e.g. final builtin class like String/StringBuilder or no user override)
    if (const auto* bm = ctx.find_builtin_method(o, n, dc, false, false)) {
        out << "    ";
        if (ret != "V") out << "S[" << base << "]." << aot_slot_field(ret) << " = ";
        out << bm->cpp_fn << "(";
        emit_args(true, true);
        out << ");\n";
        return;
    }

    out << "    mcj_throw_no_such_method(" << aot_octal_str_lit(o + "." + n + dc) << ");\n";
}

void aot_emit_method_body(std::ostream& out,
                          const AotContext& ctx,
                          const ParsedClass& cls,
                          const ParsedMethod& m) {
    // Emit method metadata & LineNumberTable (activates automatically when ParsedCode::line_numbers exists!)
    std::string meta_sym = "g_mmeta_" + aot_mangle(cls.name) + "__" + aot_mangle(m.name) + "__" + aot_desc_hash(m.descriptor);
    std::string lines_sym = "nullptr";
    uint32_t line_count = 0;

    auto emit_lines = [&](const auto& code) {
        if constexpr (requires { code.line_numbers; }) {
            if (!code.line_numbers.empty()) {
                lines_sym = meta_sym + "_lines";
                line_count = static_cast<uint32_t>(code.line_numbers.size());
                out << "static const McjLineEntry " << lines_sym << "[" << line_count << "] = {\n";
                for (const auto& ln : code.line_numbers) {
                    out << "    {" << ln.start_pc << "u, " << ln.line_number << "u},\n";
                }
                out << "};\n";
            }
        }
    };
    emit_lines(m.code);

    std::string dot_cls = slash_to_dot(cls.name);
    out << "static const McjMethodMeta " << meta_sym << " = {"
        << aot_octal_str_lit(dot_cls) << ", "
        << aot_octal_str_lit(m.name) << ", "
        << (cls.source_file.empty() ? "nullptr" : aot_octal_str_lit(cls.source_file)) << ", "
        << lines_sym << ", " << line_count << "u};\n";

    aot_emit_method_proto(out, cls, m);
    out << " {\n";

    const auto& bc = m.code.bytecode;
    auto params = parse_method_param_descs(m.descriptor);
    bool is_static = (m.access_flags & ACC_STATIC) != 0;
    bool is_sync = (m.access_flags & ACC_SYNCHRONIZED) != 0;
    bool has_ex = !m.code.exceptions.empty();

    // Pass A: BFS stack-depth analysis, jump target discovery, and jsr/ret tracking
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
    while (!q.empty()) {
        size_t pc = q.front();
        q.pop();
        int d = depth[pc];
        if (d > max_d) max_d = d;
        size_t len = aot_jvm_insn_len(bc, pc);
        if (len == 0 || pc + len > bc.size()) continue;

        uint8_t op = bc[pc];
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
            case 0x2F: case 0x31:
                break;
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
            case 0x50: case 0x52:
                nd -= 4; break;
            case 0x59: case 0x5A: case 0x5B:
                nd += 1; break;
            case 0x5C: case 0x5D: case 0x5E:
                nd += 2; break;
            case 0x5F:
                break;
            case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
            case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
            case 0x7C: case 0x7E: case 0x80: case 0x82:
            case 0x79: case 0x7B: case 0x7D: case 0x88: case 0x89: case 0x8E: case 0x90:
            case 0x95: case 0x96:
                nd -= 1; break;
            case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
            case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83:
                nd -= 2; break;
            case 0x85: case 0x87: case 0x8C: case 0x8D:
                nd += 1; break;
            case 0x94: case 0x97: case 0x98:
                nd -= 3; break;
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
            case 0xA8: { // jsr
                size_t t = size_t(int32_t(pc) + rd_i2(bc, pc + 1));
                size_t rpc = pc + len;
                label_pcs.insert(t); label_pcs.insert(rpc); jsr_ret_pcs.insert(rpc);
                enq(t, d + 1);
                enq(rpc, d);
                if (d + 1 > max_d) max_d = d + 1;
                ft = false; break;
            }
            case 0xC9: { // jsr_w
                size_t t = size_t(int32_t(pc) + rd_i4(bc, pc + 1));
                size_t rpc = pc + len;
                label_pcs.insert(t); label_pcs.insert(rpc); jsr_ret_pcs.insert(rpc);
                enq(t, d + 1);
                enq(rpc, d);
                if (d + 1 > max_d) max_d = d + 1;
                ft = false; break;
            }
            case 0xA9: // ret
                ft = false; break;
            case 0xAA: { // tableswitch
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
            case 0xAB: { // lookupswitch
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
            case 0xBA: { // invokedynamic
                std::string dc = cp_indy_desc(cls, rd_u2(bc, pc + 1));
                auto mp = parse_method_param_descs(dc);
                for (const auto& pd : mp) nd -= is_wide_desc(pd) ? 2 : 1;
                std::string rt = parse_method_return_desc(dc);
                if (rt != "V") nd += is_wide_desc(rt) ? 2 : 1;
                break;
            }
            case 0xC2: case 0xC3:
                nd -= 1; break;
            case 0xC4: { // wide
                uint8_t sub = bc[pc + 1];
                if (sub == 0x15 || sub == 0x17 || sub == 0x19) nd += 1;
                else if (sub == 0x16 || sub == 0x18) nd += 2;
                else if (sub == 0x36 || sub == 0x38 || sub == 0x3A) nd -= 1;
                else if (sub == 0x37 || sub == 0x39) nd -= 2;
                else if (sub == 0xA9) ft = false;
                break;
            }
            case 0xC5: { // multianewarray
                nd = d - int(bc[pc + 3]) + 1;
                break;
            }
            default: break;
        }
        if (nd > max_d) max_d = nd;
        if (ft && pc + len < bc.size()) enq(pc + len, nd);
        for (size_t t : tgts) enq(t, nd);
    }

    // Declare locals, operand stack, PC tracker, stack frame & synchronized guard
    int nloc = std::max<int>(m.code.max_locals, 1);
    out << "    int32_t __pc = 0;\n";
    out << "    McjStackFrame __frame(&" << meta_sym << ", &__pc);\n";
    if (is_sync) {
        if (is_static) {
            out << "    McjMonitorGuard __sync_guard(mcj_get_class_obj(&" << aot_ci_name(cls.name) << "));\n";
        } else {
            out << "    McjMonitorGuard __sync_guard(p_this);\n";
        }
    }
    out << "    McjSlot L[" << (nloc + 2) << "]{}, S[" << (max_d + 4) << "]{};\n";

    // Bind incoming arguments to L[0..]
    int slot = 0;
    if (!is_static) {
        out << "    L[0].r = p_this;\n";
        slot = 1;
    }
    for (size_t i = 0; i < params.size(); ++i) {
        out << "    L[" << slot << "]." << aot_slot_field(params[i]) << " = p_" << i << ";\n";
        slot += is_wide_desc(params[i]) ? 2 : 1;
    }

    if (has_ex) {
        out << "    int32_t __entry = 0;\n";
        out << "    while (true) { try {\n";
        out << "    switch (__entry) { case 0: goto L_0;";
        std::set<uint16_t> hset;
        for (const auto& ex : m.code.exceptions) hset.insert(ex.handler_pc);
        for (uint16_t h : hset) out << " case " << h << ": goto L_" << h << ";";
        out << " }\n";
    }

    // Pass B: Emit C++ statements for every reachable instruction
    for (size_t pc = 0; pc < bc.size(); ) {
        size_t len = aot_jvm_insn_len(bc, pc);
        if (len == 0 || pc + len > bc.size()) break;
        if (depth[pc] < 0) {
            pc += len;
            continue;
        }
        int sp = depth[pc];
        if (label_pcs.count(pc)) {
            out << "L_" << pc << ":;\n";
        }
        uint8_t op = bc[pc];
        if (opcode_can_throw(op)) {
            out << "    __pc = " << pc << ";\n";
        }

        switch (op) {
            case 0x00: break;
            case 0x01: out << "    S[" << sp << "].r = nullptr;\n"; break;
            case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                out << "    S[" << sp << "].i = " << (int(op) - 0x03) << ";\n"; break;
            case 0x09: out << "    S[" << sp << "].j = 0LL;\n"; break;
            case 0x0A: out << "    S[" << sp << "].j = 1LL;\n"; break;
            case 0x0B: out << "    S[" << sp << "].f = 0.0f;\n"; break;
            case 0x0C: out << "    S[" << sp << "].f = 1.0f;\n"; break;
            case 0x0D: out << "    S[" << sp << "].f = 2.0f;\n"; break;
            case 0x0E: out << "    S[" << sp << "].d = 0.0;\n"; break;
            case 0x0F: out << "    S[" << sp << "].d = 1.0;\n"; break;
            case 0x10: out << "    S[" << sp << "].i = " << int(int8_t(bc[pc + 1])) << ";\n"; break;
            case 0x11: out << "    S[" << sp << "].i = " << rd_i2(bc, pc + 1) << ";\n"; break;

            case 0x12: case 0x13: { // ldc / ldc_w
                uint16_t idx = (op == 0x12) ? bc[pc + 1] : rd_u2(bc, pc + 1);
                if (idx < cls.cp.size()) {
                    const auto& e = cls.cp[idx];
                    if (e.tag == 3) {
                        out << "    S[" << sp << "].i = " << aot_int_lit(e.int_val) << ";\n";
                    } else if (e.tag == 4) {
                        auto emit_flt = [&](const auto& ce) {
                            if constexpr (requires { ce.raw_bits; }) {
                                out << "    S[" << sp << "].f = " << aot_float_raw_expr(static_cast<uint32_t>(ce.raw_bits)) << ";\n";
                            } else {
                                out << "    S[" << sp << "].f = " << aot_float_bits_expr(ce.float_val) << ";\n";
                            }
                        };
                        emit_flt(e);
                    } else if (e.tag == 8) {
                        std::string s = cls.cp_utf8(e.idx1);
                        out << "    { static McjString* __str_c = nullptr; if (!__str_c) { __str_c = mcj_str_literal("
                            << aot_octal_str_lit(s) << ", " << s.size()
                            << "); mcj_register_static_root(reinterpret_cast<McjObj**>(&__str_c)); } S["
                            << sp << "].r = __str_c; }\n";
                    } else if (e.tag == 7) {
                        std::string cn = cls.cp_utf8(e.idx1);
                        out << "    S[" << sp << "].r = mcj_get_class_obj(" << ctx.class_info_expr(cn) << ");\n";
                    } else if (e.tag == 16) {
                        std::string md = cls.cp_utf8(e.idx1);
                        out << "    S[" << sp << "].r = mcj_make_method_type(" << aot_octal_str_lit(md) << ");\n";
                    } else if (e.tag == 15) {
                        std::string mo, mn, md;
                        cls.cp_member(e.idx1, mo, mn, md);
                        out << "    S[" << sp << "].r = mcj_make_method_handle(" << unsigned(e.ref_kind) << "u, "
                            << aot_octal_str_lit(mo) << ", " << aot_octal_str_lit(mn) << ", "
                            << aot_octal_str_lit(md) << ", nullptr);\n";
                    } else if (e.tag == 17) {
                        aot_emit_condy_ldc(out, ctx, cls, pc, idx, sp);
                    }
                }
                break;
            }
            case 0x14: { // ldc2_w
                uint16_t idx = rd_u2(bc, pc + 1);
                if (idx < cls.cp.size()) {
                    const auto& e = cls.cp[idx];
                    if (e.tag == 5) {
                        out << "    S[" << sp << "].j = " << aot_long_lit(e.long_val) << ";\n";
                    } else if (e.tag == 6) {
                        auto emit_dbl = [&](const auto& ce) {
                            if constexpr (requires { ce.raw_bits; }) {
                                out << "    S[" << sp << "].d = " << aot_double_raw_expr(ce.raw_bits) << ";\n";
                            } else {
                                out << "    S[" << sp << "].d = " << aot_double_bits_expr(ce.double_val) << ";\n";
                            }
                        };
                        emit_dbl(e);
                    } else if (e.tag == 17) {
                        aot_emit_condy_ldc(out, ctx, cls, pc, idx, sp);
                    }
                }
                break;
            }

            // Local loads
            case 0x15: out << "    S[" << sp << "].i = L[" << int(bc[pc + 1]) << "].i;\n"; break;
            case 0x16: out << "    S[" << sp << "].j = L[" << int(bc[pc + 1]) << "].j;\n"; break;
            case 0x17: out << "    S[" << sp << "].f = L[" << int(bc[pc + 1]) << "].f;\n"; break;
            case 0x18: out << "    S[" << sp << "].d = L[" << int(bc[pc + 1]) << "].d;\n"; break;
            case 0x19: out << "    S[" << sp << "].r = L[" << int(bc[pc + 1]) << "].r;\n"; break;
            case 0x1A: case 0x1B: case 0x1C: case 0x1D: out << "    S[" << sp << "].i = L[" << (op - 0x1A) << "].i;\n"; break;
            case 0x1E: case 0x1F: case 0x20: case 0x21: out << "    S[" << sp << "].j = L[" << (op - 0x1E) << "].j;\n"; break;
            case 0x22: case 0x23: case 0x24: case 0x25: out << "    S[" << sp << "].f = L[" << (op - 0x22) << "].f;\n"; break;
            case 0x26: case 0x27: case 0x28: case 0x29: out << "    S[" << sp << "].d = L[" << (op - 0x26) << "].d;\n"; break;
            case 0x2A: case 0x2B: case 0x2C: case 0x2D: out << "    S[" << sp << "].r = L[" << (op - 0x2A) << "].r;\n"; break;

            // Checked array loads (NPE + AIOOBE + byte[]/boolean[] baload)
            case 0x2E: out << "    S[" << (sp - 2) << "].i = mcj_iaload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;
            case 0x2F: out << "    S[" << (sp - 2) << "].j = mcj_laload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;
            case 0x30: out << "    S[" << (sp - 2) << "].f = mcj_faload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;
            case 0x31: out << "    S[" << (sp - 2) << "].d = mcj_daload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;
            case 0x32: out << "    S[" << (sp - 2) << "].r = mcj_aaload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;
            case 0x33: out << "    S[" << (sp - 2) << "].i = mcj_baload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;
            case 0x34: out << "    S[" << (sp - 2) << "].i = mcj_caload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;
            case 0x35: out << "    S[" << (sp - 2) << "].i = mcj_saload(S[" << (sp - 2) << "].r, S[" << (sp - 1) << "].i);\n"; break;

            // Local stores
            case 0x36: out << "    L[" << int(bc[pc + 1]) << "].i = S[" << (sp - 1) << "].i;\n"; break;
            case 0x37: out << "    L[" << int(bc[pc + 1]) << "].j = S[" << (sp - 2) << "].j;\n"; break;
            case 0x38: out << "    L[" << int(bc[pc + 1]) << "].f = S[" << (sp - 1) << "].f;\n"; break;
            case 0x39: out << "    L[" << int(bc[pc + 1]) << "].d = S[" << (sp - 2) << "].d;\n"; break;
            case 0x3A: out << "    L[" << int(bc[pc + 1]) << "].r = S[" << (sp - 1) << "].r;\n"; break;
            case 0x3B: case 0x3C: case 0x3D: case 0x3E: out << "    L[" << (op - 0x3B) << "].i = S[" << (sp - 1) << "].i;\n"; break;
            case 0x3F: case 0x40: case 0x41: case 0x42: out << "    L[" << (op - 0x3F) << "].j = S[" << (sp - 2) << "].j;\n"; break;
            case 0x43: case 0x44: case 0x45: case 0x46: out << "    L[" << (op - 0x43) << "].f = S[" << (sp - 1) << "].f;\n"; break;
            case 0x47: case 0x48: case 0x49: case 0x4A: out << "    L[" << (op - 0x47) << "].d = S[" << (sp - 2) << "].d;\n"; break;
            case 0x4B: case 0x4C: case 0x4D: case 0x4E: out << "    L[" << (op - 0x4B) << "].r = S[" << (sp - 1) << "].r;\n"; break;

            // Checked array stores (NPE + AIOOBE + ArrayStoreException + byte[]/boolean[] bastore)
            case 0x4F: out << "    mcj_iastore(S[" << (sp - 3) << "].r, S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].i);\n"; break;
            case 0x50: out << "    mcj_lastore(S[" << (sp - 4) << "].r, S[" << (sp - 3) << "].i, S[" << (sp - 2) << "].j);\n"; break;
            case 0x51: out << "    mcj_fastore(S[" << (sp - 3) << "].r, S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].f);\n"; break;
            case 0x52: out << "    mcj_dastore(S[" << (sp - 4) << "].r, S[" << (sp - 3) << "].i, S[" << (sp - 2) << "].d);\n"; break;
            case 0x53: out << "    mcj_aastore(S[" << (sp - 3) << "].r, S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].r);\n"; break;
            case 0x54: out << "    mcj_bastore(S[" << (sp - 3) << "].r, S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].i);\n"; break;
            case 0x55: out << "    mcj_castore(S[" << (sp - 3) << "].r, S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].i);\n"; break;
            case 0x56: out << "    mcj_sastore(S[" << (sp - 3) << "].r, S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].i);\n"; break;

            // Stack manipulation (ALL 9 forms, exact for both cat-1 and cat-2 slots!)
            case 0x57: case 0x58: break;
            case 0x59: // dup
                out << "    S[" << sp << "] = S[" << (sp - 1) << "];\n"; break;
            case 0x5A: // dup_x1
                out << "    { McjSlot __t = S[" << (sp - 1) << "]; S[" << sp << "] = __t; S["
                    << (sp - 1) << "] = S[" << (sp - 2) << "]; S[" << (sp - 2) << "] = __t; }\n"; break;
            case 0x5B: // dup_x2 (Form 1 & Form 2)
                out << "    { McjSlot __t = S[" << (sp - 1) << "]; S[" << sp << "] = __t; S["
                    << (sp - 1) << "] = S[" << (sp - 2) << "]; S[" << (sp - 2) << "] = S["
                    << (sp - 3) << "]; S[" << (sp - 3) << "] = __t; }\n"; break;
            case 0x5C: // dup2 (Form 1 & Form 2)
                out << "    S[" << sp << "] = S[" << (sp - 2) << "]; S[" << (sp + 1) << "] = S[" << (sp - 1) << "];\n"; break;
            case 0x5D: // dup2_x1 (Form 1 & Form 2)
                out << "    { McjSlot __a = S[" << (sp - 2) << "], __b = S[" << (sp - 1) << "]; S["
                    << (sp + 1) << "] = __b; S[" << sp << "] = __a; S[" << (sp - 1) << "] = S["
                    << (sp - 3) << "]; S[" << (sp - 2) << "] = __b; S[" << (sp - 3) << "] = __a; }\n"; break;
            case 0x5E: // dup2_x2 (Forms 1, 2, 3, 4)
                out << "    { McjSlot __a = S[" << (sp - 2) << "], __b = S[" << (sp - 1) << "]; S["
                    << (sp + 1) << "] = __b; S[" << sp << "] = __a; S[" << (sp - 1) << "] = S["
                    << (sp - 3) << "]; S[" << (sp - 2) << "] = S[" << (sp - 4) << "]; S["
                    << (sp - 3) << "] = __b; S[" << (sp - 4) << "] = __a; }\n"; break;
            case 0x5F: // swap
                out << "    std::swap(S[" << (sp - 1) << "], S[" << (sp - 2) << "]);\n"; break;

            // Int arithmetic (UB-free unsigned wraparound + exact div/rem checks)
            case 0x60: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) + uint32_t(S[" << (sp - 1) << "].i));\n"; break;
            case 0x64: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) - uint32_t(S[" << (sp - 1) << "].i));\n"; break;
            case 0x68: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) * uint32_t(S[" << (sp - 1) << "].i));\n"; break;
            case 0x6C: out << "    S[" << (sp - 2) << "].i = mcj_idiv(S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].i);\n"; break;
            case 0x70: out << "    S[" << (sp - 2) << "].i = mcj_irem(S[" << (sp - 2) << "].i, S[" << (sp - 1) << "].i);\n"; break;
            case 0x74: out << "    S[" << (sp - 1) << "].i = int32_t(0u - uint32_t(S[" << (sp - 1) << "].i));\n"; break;
            case 0x78: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) << (uint32_t(S[" << (sp - 1) << "].i) & 31u));\n"; break;
            case 0x7A: out << "    S[" << (sp - 2) << "].i = S[" << (sp - 2) << "].i >> (uint32_t(S[" << (sp - 1) << "].i) & 31u);\n"; break;
            case 0x7C: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) >> (uint32_t(S[" << (sp - 1) << "].i) & 31u));\n"; break;
            case 0x7E: out << "    S[" << (sp - 2) << "].i &= S[" << (sp - 1) << "].i;\n"; break;
            case 0x80: out << "    S[" << (sp - 2) << "].i |= S[" << (sp - 1) << "].i;\n"; break;
            case 0x82: out << "    S[" << (sp - 2) << "].i ^= S[" << (sp - 1) << "].i;\n"; break;
            case 0x84: out << "    L[" << int(bc[pc + 1]) << "].i = int32_t(uint32_t(L[" << int(bc[pc + 1]) << "].i) + uint32_t(" << int32_t(int8_t(bc[pc + 2])) << "));\n"; break;

            // Long arithmetic (UB-free unsigned wraparound + exact div/rem checks)
            case 0x61: out << "    S[" << (sp - 4) << "].j = int64_t(uint64_t(S[" << (sp - 4) << "].j) + uint64_t(S[" << (sp - 2) << "].j));\n"; break;
            case 0x65: out << "    S[" << (sp - 4) << "].j = int64_t(uint64_t(S[" << (sp - 4) << "].j) - uint64_t(S[" << (sp - 2) << "].j));\n"; break;
            case 0x69: out << "    S[" << (sp - 4) << "].j = int64_t(uint64_t(S[" << (sp - 4) << "].j) * uint64_t(S[" << (sp - 2) << "].j));\n"; break;
            case 0x6D: out << "    S[" << (sp - 4) << "].j = mcj_ldiv(S[" << (sp - 4) << "].j, S[" << (sp - 2) << "].j);\n"; break;
            case 0x71: out << "    S[" << (sp - 4) << "].j = mcj_lrem(S[" << (sp - 4) << "].j, S[" << (sp - 2) << "].j);\n"; break;
            case 0x75: out << "    S[" << (sp - 2) << "].j = int64_t(0ULL - uint64_t(S[" << (sp - 2) << "].j));\n"; break;
            case 0x79: out << "    S[" << (sp - 3) << "].j = int64_t(uint64_t(S[" << (sp - 3) << "].j) << (uint32_t(S[" << (sp - 1) << "].i) & 63u));\n"; break;
            case 0x7B: out << "    S[" << (sp - 3) << "].j = S[" << (sp - 3) << "].j >> (uint32_t(S[" << (sp - 1) << "].i) & 63u);\n"; break;
            case 0x7D: out << "    S[" << (sp - 3) << "].j = int64_t(uint64_t(S[" << (sp - 3) << "].j) >> (uint32_t(S[" << (sp - 1) << "].i) & 63u));\n"; break;
            case 0x7F: out << "    S[" << (sp - 4) << "].j &= S[" << (sp - 2) << "].j;\n"; break;
            case 0x81: out << "    S[" << (sp - 4) << "].j |= S[" << (sp - 2) << "].j;\n"; break;
            case 0x83: out << "    S[" << (sp - 4) << "].j ^= S[" << (sp - 2) << "].j;\n"; break;

            // Float & Double arithmetic
            case 0x62: out << "    S[" << (sp - 2) << "].f = S[" << (sp - 2) << "].f + S[" << (sp - 1) << "].f;\n"; break;
            case 0x66: out << "    S[" << (sp - 2) << "].f = S[" << (sp - 2) << "].f - S[" << (sp - 1) << "].f;\n"; break;
            case 0x6A: out << "    S[" << (sp - 2) << "].f = S[" << (sp - 2) << "].f * S[" << (sp - 1) << "].f;\n"; break;
            case 0x6E: out << "    S[" << (sp - 2) << "].f = S[" << (sp - 2) << "].f / S[" << (sp - 1) << "].f;\n"; break;
            case 0x72: out << "    S[" << (sp - 2) << "].f = std::fmod(S[" << (sp - 2) << "].f, S[" << (sp - 1) << "].f);\n"; break;
            case 0x76: out << "    S[" << (sp - 1) << "].f = -S[" << (sp - 1) << "].f;\n"; break;

            case 0x63: out << "    S[" << (sp - 4) << "].d = S[" << (sp - 4) << "].d + S[" << (sp - 2) << "].d;\n"; break;
            case 0x67: out << "    S[" << (sp - 4) << "].d = S[" << (sp - 4) << "].d - S[" << (sp - 2) << "].d;\n"; break;
            case 0x6B: out << "    S[" << (sp - 4) << "].d = S[" << (sp - 4) << "].d * S[" << (sp - 2) << "].d;\n"; break;
            case 0x6F: out << "    S[" << (sp - 4) << "].d = S[" << (sp - 4) << "].d / S[" << (sp - 2) << "].d;\n"; break;
            case 0x73: out << "    S[" << (sp - 4) << "].d = std::fmod(S[" << (sp - 4) << "].d, S[" << (sp - 2) << "].d);\n"; break;
            case 0x77: out << "    S[" << (sp - 2) << "].d = -S[" << (sp - 2) << "].d;\n"; break;

            // Conversions (with exact JVMS float/double -> int/long NaN->0 & saturation!)
            case 0x85: out << "    S[" << (sp - 1) << "].j = int64_t(S[" << (sp - 1) << "].i);\n"; break;
            case 0x86: out << "    S[" << (sp - 1) << "].f = float(S[" << (sp - 1) << "].i);\n"; break;
            case 0x87: out << "    S[" << (sp - 1) << "].d = double(S[" << (sp - 1) << "].i);\n"; break;
            case 0x88: out << "    S[" << (sp - 2) << "].i = int32_t(S[" << (sp - 2) << "].j);\n"; break;
            case 0x89: out << "    S[" << (sp - 2) << "].f = float(S[" << (sp - 2) << "].j);\n"; break;
            case 0x8A: out << "    S[" << (sp - 2) << "].d = double(S[" << (sp - 2) << "].j);\n"; break;
            case 0x8B: out << "    S[" << (sp - 1) << "].i = mcj_f2i(S[" << (sp - 1) << "].f);\n"; break;
            case 0x8C: out << "    S[" << (sp - 1) << "].j = mcj_f2l(S[" << (sp - 1) << "].f);\n"; break;
            case 0x8D: out << "    S[" << (sp - 1) << "].d = double(S[" << (sp - 1) << "].f);\n"; break;
            case 0x8E: out << "    S[" << (sp - 2) << "].i = mcj_d2i(S[" << (sp - 2) << "].d);\n"; break;
            case 0x8F: out << "    S[" << (sp - 2) << "].j = mcj_d2l(S[" << (sp - 2) << "].d);\n"; break;
            case 0x90: out << "    S[" << (sp - 2) << "].f = float(S[" << (sp - 2) << "].d);\n"; break;
            case 0x91: out << "    S[" << (sp - 1) << "].i = int32_t(int8_t(S[" << (sp - 1) << "].i));\n"; break;
            case 0x92: out << "    S[" << (sp - 1) << "].i = int32_t(uint16_t(S[" << (sp - 1) << "].i));\n"; break;
            case 0x93: out << "    S[" << (sp - 1) << "].i = int32_t(int16_t(S[" << (sp - 1) << "].i));\n"; break;

            // Comparisons (exact NaN semantics for fcmpl/fcmpg/dcmpl/dcmpg!)
            case 0x94: out << "    S[" << (sp - 4) << "].i = (S[" << (sp - 4) << "].j < S[" << (sp - 2) << "].j) ? -1 : ((S[" << (sp - 4) << "].j > S[" << (sp - 2) << "].j) ? 1 : 0);\n"; break;
            case 0x95: out << "    S[" << (sp - 2) << "].i = mcj_fcmpl(S[" << (sp - 2) << "].f, S[" << (sp - 1) << "].f);\n"; break;
            case 0x96: out << "    S[" << (sp - 2) << "].i = mcj_fcmpg(S[" << (sp - 2) << "].f, S[" << (sp - 1) << "].f);\n"; break;
            case 0x97: out << "    S[" << (sp - 4) << "].i = mcj_dcmpl(S[" << (sp - 4) << "].d, S[" << (sp - 2) << "].d);\n"; break;
            case 0x98: out << "    S[" << (sp - 4) << "].i = mcj_dcmpg(S[" << (sp - 4) << "].d, S[" << (sp - 2) << "].d);\n"; break;

            // Branches & jumps
            case 0x99: out << "    if (S[" << (sp - 1) << "].i == 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0x9A: out << "    if (S[" << (sp - 1) << "].i != 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0x9B: out << "    if (S[" << (sp - 1) << "].i < 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0x9C: out << "    if (S[" << (sp - 1) << "].i >= 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0x9D: out << "    if (S[" << (sp - 1) << "].i > 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0x9E: out << "    if (S[" << (sp - 1) << "].i <= 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0x9F: out << "    if (S[" << (sp - 2) << "].i == S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA0: out << "    if (S[" << (sp - 2) << "].i != S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA1: out << "    if (S[" << (sp - 2) << "].i < S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA2: out << "    if (S[" << (sp - 2) << "].i >= S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA3: out << "    if (S[" << (sp - 2) << "].i > S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA4: out << "    if (S[" << (sp - 2) << "].i <= S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA5: out << "    if (S[" << (sp - 2) << "].r == S[" << (sp - 1) << "].r) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA6: out << "    if (S[" << (sp - 2) << "].r != S[" << (sp - 1) << "].r) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xC6: out << "    if (S[" << (sp - 1) << "].r == nullptr) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xC7: out << "    if (S[" << (sp - 1) << "].r != nullptr) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xA7: out << "    goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
            case 0xC8: out << "    goto L_" << (int32_t(pc) + rd_i4(bc, pc + 1)) << ";\n"; break;

            // jsr / jsr_w / ret (legacy Java <= 5 finally subroutines)
            case 0xA8:
                out << "    S[" << sp << "].i = " << (pc + len) << "; goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n";
                break;
            case 0xC9:
                out << "    S[" << sp << "].i = " << (pc + len) << "; goto L_" << (int32_t(pc) + rd_i4(bc, pc + 1)) << ";\n";
                break;
            case 0xA9:
                emit_ret_dispatch(out, bc[pc + 1], jsr_ret_pcs);
                break;

            // switches
            case 0xAA: {
                size_t p = (pc + 4) & ~size_t(3);
                int32_t def = int32_t(pc) + rd_i4(bc, p);
                int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
                out << "    switch (S[" << (sp - 1) << "].i) {\n";
                if (hi >= lo) {
                    for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k) {
                        out << "        case " << aot_int_lit(int32_t(lo + k)) << ": goto L_"
                            << (int32_t(pc) + rd_i4(bc, p + 12 + size_t(k) * 4)) << ";\n";
                    }
                }
                out << "        default: goto L_" << def << ";\n    }\n";
                break;
            }
            case 0xAB: {
                size_t p = (pc + 4) & ~size_t(3);
                int32_t def = int32_t(pc) + rd_i4(bc, p);
                int32_t np = rd_i4(bc, p + 4);
                out << "    switch (S[" << (sp - 1) << "].i) {\n";
                for (int32_t k = 0; k < np; ++k) {
                    out << "        case " << aot_int_lit(rd_i4(bc, p + 8 + size_t(k) * 8)) << ": goto L_"
                        << (int32_t(pc) + rd_i4(bc, p + 8 + size_t(k) * 8 + 4)) << ";\n";
                }
                out << "        default: goto L_" << def << ";\n    }\n";
                break;
            }

            // Returns
            case 0xAC: out << "    return S[" << (sp - 1) << "].i;\n"; break;
            case 0xAD: out << "    return S[" << (sp - 2) << "].j;\n"; break;
            case 0xAE: out << "    return S[" << (sp - 1) << "].f;\n"; break;
            case 0xAF: out << "    return S[" << (sp - 2) << "].d;\n"; break;
            case 0xB0: out << "    return S[" << (sp - 1) << "].r;\n"; break;
            case 0xB1: out << "    return;\n"; break;

            // Fields (with JVMS 5.4.3.2 resolution, <clinit> on BOTH getstatic & putstatic, NPE on getfield/putfield!)
            case 0xB2: { // getstatic
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                std::string fo;
                if (ctx.resolve_field(o, n, dc, true, fo)) {
                    out << "    " << aot_clinit_name(fo) << "(); S[" << sp << "]." << aot_slot_field(dc)
                        << " = " << aot_sfield_name(fo, n, dc) << ";\n";
                } else if (const auto* bsf = ctx.find_builtin_sfield(o, n, dc)) {
                    out << "    S[" << sp << "]." << aot_slot_field(dc) << " = " << bsf->cpp_expr << ";\n";
                } else {
                    out << "    S[" << sp << "]." << aot_slot_field(dc) << " = {};\n";
                }
                break;
            }
            case 0xB3: { // putstatic
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                int vsp = is_wide_desc(dc) ? (sp - 2) : (sp - 1);
                std::string fo;
                if (ctx.resolve_field(o, n, dc, true, fo)) {
                    out << "    " << aot_clinit_name(fo) << "(); "
                        << aot_sfield_name(fo, n, dc) << " = S[" << vsp << "]." << aot_slot_field(dc) << ";\n";
                }
                break;
            }
            case 0xB4: { // getfield
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                std::string fo;
                if (ctx.resolve_field(o, n, dc, false, fo)) {
                    out << "    S[" << (sp - 1) << "]." << aot_slot_field(dc)
                        << " = static_cast<" << aot_struct_name(fo) << "*>(mcj_check_null(S[" << (sp - 1) << "].r))->"
                        << aot_field_name(fo, n, dc) << ";\n";
                } else if (const auto* bf = ctx.find_builtin_field(o, n, dc); bf && !bf->getter_fn.empty()) {
                    out << "    S[" << (sp - 1) << "]." << aot_slot_field(dc)
                        << " = " << bf->getter_fn << "(mcj_check_null(S[" << (sp - 1) << "].r));\n";
                } else {
                    out << "    mcj_check_null(S[" << (sp - 1) << "].r); S[" << (sp - 1) << "]." << aot_slot_field(dc) << " = {};\n";
                }
                break;
            }
            case 0xB5: { // putfield
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                int vsp = is_wide_desc(dc) ? (sp - 2) : (sp - 1);
                int osp = vsp - 1;
                std::string fo;
                if (ctx.resolve_field(o, n, dc, false, fo)) {
                    out << "    static_cast<" << aot_struct_name(fo) << "*>(mcj_check_null(S[" << osp << "].r))->"
                        << aot_field_name(fo, n, dc) << " = S[" << vsp << "]." << aot_slot_field(dc) << ";\n";
                } else if (const auto* bf = ctx.find_builtin_field(o, n, dc); bf && !bf->setter_fn.empty()) {
                    out << "    " << bf->setter_fn << "(mcj_check_null(S[" << osp << "].r), S[" << vsp << "]."
                        << aot_slot_field(dc) << ");\n";
                } else {
                    out << "    mcj_check_null(S[" << osp << "].r);\n";
                }
                break;
            }

            // Invocations
            case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                aot_emit_invoke_op(out, ctx, cls, op, sp, o, n, dc);
                break;
            }
            case 0xBA: { // invokedynamic
                aot_emit_invokedynamic(out, ctx, cls, m, pc, rd_u2(bc, pc + 1), sp);
                break;
            }

            // Object & Array allocation, casts, instanceof, monitors, throw
            case 0xBB: { // new
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                if (ctx.find_class(cn)) {
                    out << "    " << aot_clinit_name(cn) << "(); S[" << sp << "].r = mcj_alloc<"
                        << aot_struct_name(cn) << ">();\n";
                } else if (const auto* bc_spec = ctx.find_builtin_class(cn); bc_spec && !bc_spec->alloc_fn.empty()) {
                    out << "    S[" << sp << "].r = " << bc_spec->alloc_fn << "();\n";
                } else {
                    out << "    S[" << sp << "].r = mcj_alloc<McjObj>(" << ctx.class_info_expr(cn) << ");\n";
                }
                break;
            }
            case 0xBC: // newarray
                out << "    S[" << (sp - 1) << "].r = mcj_new_prim_array(" << unsigned(bc[pc + 1])
                    << "u, S[" << (sp - 1) << "].i);\n";
                break;
            case 0xBD: { // anewarray
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                out << "    S[" << (sp - 1) << "].r = mcj_new_obj_array(" << ctx.class_info_expr(cn)
                    << ", S[" << (sp - 1) << "].i);\n";
                break;
            }
            case 0xBE: // arraylength
                out << "    S[" << (sp - 1) << "].i = mcj_array_length(S[" << (sp - 1) << "].r);\n";
                break;
            case 0xBF: // athrow
                out << "    mcj_throw(S[" << (sp - 1) << "].r);\n";
                break;
            case 0xC0: { // checkcast
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                out << "    S[" << (sp - 1) << "].r = mcj_checkcast(S[" << (sp - 1) << "].r, "
                    << ctx.class_info_expr(cn) << ");\n";
                break;
            }
            case 0xC1: { // instanceof
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                out << "    S[" << (sp - 1) << "].i = mcj_instanceof(S[" << (sp - 1) << "].r, "
                    << ctx.class_info_expr(cn) << ");\n";
                break;
            }
            case 0xC2: // monitorenter
                out << "    mcj_monitorenter(S[" << (sp - 1) << "].r);\n";
                break;
            case 0xC3: // monitorexit
                out << "    mcj_monitorexit(S[" << (sp - 1) << "].r);\n";
                break;
            case 0xC4: { // wide
                uint8_t sub = bc[pc + 1];
                uint16_t idx = rd_u2(bc, pc + 2);
                switch (sub) {
                    case 0x15: out << "    S[" << sp << "].i = L[" << idx << "].i;\n"; break;
                    case 0x16: out << "    S[" << sp << "].j = L[" << idx << "].j;\n"; break;
                    case 0x17: out << "    S[" << sp << "].f = L[" << idx << "].f;\n"; break;
                    case 0x18: out << "    S[" << sp << "].d = L[" << idx << "].d;\n"; break;
                    case 0x19: out << "    S[" << sp << "].r = L[" << idx << "].r;\n"; break;
                    case 0x36: out << "    L[" << idx << "].i = S[" << (sp - 1) << "].i;\n"; break;
                    case 0x37: out << "    L[" << idx << "].j = S[" << (sp - 2) << "].j;\n"; break;
                    case 0x38: out << "    L[" << idx << "].f = S[" << (sp - 1) << "].f;\n"; break;
                    case 0x39: out << "    L[" << idx << "].d = S[" << (sp - 2) << "].d;\n"; break;
                    case 0x3A: out << "    L[" << idx << "].r = S[" << (sp - 1) << "].r;\n"; break;
                    case 0x84: {
                        int16_t delta = rd_i2(bc, pc + 4);
                        out << "    L[" << idx << "].i = int32_t(uint32_t(L[" << idx << "].i) + uint32_t("
                            << int32_t(delta) << "));\n";
                        break;
                    }
                    case 0xA9:
                        emit_ret_dispatch(out, idx, jsr_ret_pcs);
                        break;
                    default: break;
                }
                break;
            }
            case 0xC5: { // multianewarray
                std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                int ndims = bc[pc + 3];
                int base = sp - ndims;
                out << "    { int32_t __dims[" << std::max(ndims, 1) << "] = {";
                for (int k = 0; k < ndims; ++k) {
                    if (k) out << ", ";
                    out << "S[" << (base + k) << "].i";
                }
                out << "}; S[" << base << "].r = mcj_multianewarray(" << ctx.class_info_expr(cn)
                    << ", __dims, " << ndims << "); }\n";
                break;
            }
            default:
                out << "    mcj_throw_icce(" << aot_octal_str_lit("Unsupported opcode 0x" + hex64(op).substr(14)) << ");\n";
                break;
        }
        pc += len;
    }

    if (has_ex) {
        out << "    } catch (McjObj* __ex) {\n";
        for (const auto& ex : m.code.exceptions) {
            out << "        if (__pc >= " << ex.start_pc << " && __pc < " << ex.end_pc;
            if (!ex.catch_type.empty()) {
                out << " && mcj_instanceof(__ex, " << ctx.class_info_expr(ex.catch_type) << ")";
            }
            out << ") { S[0].r = __ex; __entry = " << ex.handler_pc << "; continue; }\n";
        }
        out << "        throw;\n    } }\n";
    }
    out << "}\n\n";
}

} // namespace mcj
