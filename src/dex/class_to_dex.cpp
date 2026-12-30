#include "dex/class_to_dex.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <queue>
#include <unordered_map>

namespace mcj {

namespace {

constexpr uint32_t DEX_ACC_CONSTRUCTOR = 0x10000U;
constexpr uint32_t DEX_ACC_DECLARED_SYNCHRONIZED = 0x20000U;

uint32_t jvm_to_dex_class_flags(uint16_t f) {
    // Strip ACC_SUPER (0x0020) which is unused/disallowed in DEX class_defs
    return uint32_t(f) & ~uint32_t(ACC_SUPER);
}

uint32_t jvm_to_dex_method_flags(uint16_t f, const std::string& name) {
    uint32_t r = f;
    if (r & ACC_SYNCHRONIZED) {
        r &= ~uint32_t(ACC_SYNCHRONIZED);
        r |= DEX_ACC_DECLARED_SYNCHRONIZED;
    }
    if (name == "<init>" || name == "<clinit>") r |= DEX_ACC_CONSTRUCTOR;
    return r;
}

enum SlotKind : uint8_t { SK_INT = 0, SK_REF = 1, SK_WIDE = 2 };

struct StackState {
    bool known = false;
    std::vector<SlotKind> slots; // each entry = 1 JVM stack slot (wide pushes SK_WIDE, SK_WIDE)
};

static inline uint16_t rd_u2(const std::vector<uint8_t>& bc, size_t pc) {
    return (uint16_t(bc[pc]) << 8) | bc[pc + 1];
}
static inline int16_t rd_i2(const std::vector<uint8_t>& bc, size_t pc) {
    return static_cast<int16_t>(rd_u2(bc, pc));
}
static inline int32_t rd_i4(const std::vector<uint8_t>& bc, size_t pc) {
    return (int32_t(bc[pc]) << 24) | (int32_t(bc[pc + 1]) << 16) |
           (int32_t(bc[pc + 2]) << 8) | int32_t(bc[pc + 3]);
}

size_t jvm_insn_len(const std::vector<uint8_t>& bc, size_t pc) {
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
        case 0xAA: { // tableswitch
            size_t p = (pc + 4) & ~size_t(3);
            int32_t lo = rd_i4(bc, p + 4);
            int32_t hi = rd_i4(bc, p + 8);
            return (p - pc) + 12 + size_t(hi - lo + 1) * 4;
        }
        case 0xAB: { // lookupswitch
            size_t p = (pc + 4) & ~size_t(3);
            int32_t np = rd_i4(bc, p + 4);
            return (p - pc) + 8 + size_t(np) * 8;
        }
        case 0xC4: { // wide
            uint8_t next = bc[pc + 1];
            return (next == 0x84) ? 6 : 4;
        }
        default: return 1;
    }
}

SlotKind desc_slot_kind(std::string_view d) {
    if (d == "J" || d == "D") return SK_WIDE;
    if (!d.empty() && (d[0] == 'L' || d[0] == '[')) return SK_REF;
    return SK_INT;
}

class MethodTranslator {
public:
    MethodTranslator(const ParsedClass& cls, const ParsedMethod& m)
        : cls_(cls), m_(m), bc_(m.code.bytecode) {}

    bool translate(DexCode& out_code, std::vector<DexIdPatch>& out_patches) {
        auto params = parse_method_param_descs(m_.descriptor);
        bool is_static = (m_.access_flags & ACC_STATIC) != 0;
        uint16_t ins = is_static ? 0 : 1;
        for (const auto& p : params) ins += is_wide_desc(p) ? 2 : 1;

        // 1. Abstract-interpret JVM operand stack at every reachable PC
        std::vector<StackState> states(bc_.size());
        std::queue<size_t> q;
        auto enqueue = [&](size_t pc, const std::vector<SlotKind>& st) {
            if (pc >= bc_.size()) return;
            if (!states[pc].known) {
                states[pc].known = true;
                states[pc].slots = st;
                q.push(pc);
            }
        };
        enqueue(0, {});
        for (const auto& ex : m_.code.exceptions) {
            enqueue(ex.handler_pc, {SK_REF});
        }

        size_t max_stack_seen = 0;
        while (!q.empty()) {
            size_t pc = q.front(); q.pop();
            auto st = states[pc].slots;
            if (st.size() > max_stack_seen) max_stack_seen = st.size();
            uint8_t op = bc_[pc];
            size_t len = jvm_insn_len(bc_, pc);

            auto push1 = [&](SlotKind k) { st.push_back(k); if (st.size() > max_stack_seen) max_stack_seen = st.size(); };
            auto push2 = [&]() { st.push_back(SK_WIDE); st.push_back(SK_WIDE); if (st.size() > max_stack_seen) max_stack_seen = st.size(); };
            auto popn = [&](size_t n) { if (st.size() >= n) st.resize(st.size() - n); else st.clear(); };

            bool fallthrough = true;
            std::vector<size_t> targets;

            switch (op) {
                case 0x00: break; // nop
                case 0x01: push1(SK_REF); break; // aconst_null
                case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                case 0x0B: case 0x0C: case 0x0D: case 0x10: case 0x11:
                    push1(SK_INT); break;
                case 0x09: case 0x0A: case 0x0E: case 0x0F: case 0x14:
                    push2(); break;
                case 0x12: case 0x13: {
                    uint16_t idx = (op == 0x12) ? bc_[pc + 1] : rd_u2(bc_, pc + 1);
                    uint8_t tag = (idx < cls_.cp.size()) ? cls_.cp[idx].tag : 0;
                    push1((tag == 7 || tag == 8) ? SK_REF : SK_INT);
                    break;
                }
                case 0x15: case 0x17: case 0x1A: case 0x1B: case 0x1C: case 0x1D:
                case 0x22: case 0x23: case 0x24: case 0x25: push1(SK_INT); break;
                case 0x16: case 0x18: case 0x1E: case 0x1F: case 0x20: case 0x21:
                case 0x26: case 0x27: case 0x28: case 0x29: push2(); break;
                case 0x19: case 0x2A: case 0x2B: case 0x2C: case 0x2D: push1(SK_REF); break;
                case 0x2E: case 0x30: case 0x33: case 0x34: case 0x35: popn(2); push1(SK_INT); break;
                case 0x2F: case 0x31: popn(2); push2(); break;
                case 0x32: popn(2); push1(SK_REF); break;
                case 0x36: case 0x38: case 0x3A:
                case 0x3B: case 0x3C: case 0x3D: case 0x3E:
                case 0x43: case 0x44: case 0x45: case 0x46:
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: popn(1); break;
                case 0x37: case 0x39:
                case 0x3F: case 0x40: case 0x41: case 0x42:
                case 0x47: case 0x48: case 0x49: case 0x4A: popn(2); break;
                case 0x4F: case 0x51: case 0x53: case 0x54: case 0x55: case 0x56: popn(3); break;
                case 0x50: case 0x52: popn(4); break;
                case 0x57: popn(1); break;
                case 0x58: popn(2); break;
                case 0x59: if (!st.empty()) push1(st.back()); break;
                case 0x5A: if (st.size() >= 2) st.insert(st.end() - 2, st.back()); break;
                case 0x5C: if (st.size() >= 2) { auto a = st[st.size()-2], b = st.back(); push1(a); push1(b); } break;
                case 0x5F: if (st.size() >= 2) std::swap(st[st.size()-1], st[st.size()-2]); break;
                case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
                case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
                case 0x7C: case 0x7E: case 0x80: case 0x82: popn(2); push1(SK_INT); break;
                case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
                case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83:
                    popn(4); push2(); break;
                case 0x79: case 0x7B: case 0x7D: popn(3); push2(); break;
                case 0x74: case 0x76: case 0x75: case 0x77: case 0x84:
                case 0x86: case 0x8B: case 0x91: case 0x92: case 0x93: break;
                case 0x85: case 0x87: case 0x8C: case 0x8D: popn(1); push2(); break;
                case 0x88: case 0x89: case 0x8E: case 0x90: popn(2); push1(SK_INT); break;
                case 0x8A: case 0x8F: break;
                case 0x94: case 0x97: case 0x98: popn(4); push1(SK_INT); break;
                case 0x95: case 0x96: popn(2); push1(SK_INT); break;
                case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
                case 0xC6: case 0xC7:
                    popn(1); targets.push_back(size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
                case 0xA5: case 0xA6:
                    popn(2); targets.push_back(size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xA7:
                    targets.push_back(size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); fallthrough = false; break;
                case 0xC8:
                    targets.push_back(size_t(int32_t(pc) + rd_i4(bc_, pc + 1))); fallthrough = false; break;
                case 0xAA: {
                    popn(1);
                    size_t p = (pc + 4) & ~size_t(3);
                    targets.push_back(size_t(int32_t(pc) + rd_i4(bc_, p)));
                    int32_t lo = rd_i4(bc_, p + 4), hi = rd_i4(bc_, p + 8);
                    for (int32_t k = 0; k <= hi - lo; ++k) targets.push_back(size_t(int32_t(pc) + rd_i4(bc_, p + 12 + k * 4)));
                    fallthrough = false; break;
                }
                case 0xAB: {
                    popn(1);
                    size_t p = (pc + 4) & ~size_t(3);
                    targets.push_back(size_t(int32_t(pc) + rd_i4(bc_, p)));
                    int32_t np = rd_i4(bc_, p + 4);
                    for (int32_t k = 0; k < np; ++k) targets.push_back(size_t(int32_t(pc) + rd_i4(bc_, p + 8 + k * 8 + 4)));
                    fallthrough = false; break;
                }
                case 0xAC: case 0xAD: case 0xAE: case 0xAF: case 0xB0: case 0xB1: case 0xBF:
                    fallthrough = false; break;
                case 0xB2: case 0xB4: {
                    std::string o, n, d; cls_.cp_member(rd_u2(bc_, pc + 1), o, n, d);
                    if (op == 0xB4) popn(1);
                    if (is_wide_desc(d)) push2(); else push1(desc_slot_kind(d));
                    break;
                }
                case 0xB3: case 0xB5: {
                    std::string o, n, d; cls_.cp_member(rd_u2(bc_, pc + 1), o, n, d);
                    popn(is_wide_desc(d) ? 2 : 1);
                    if (op == 0xB5) popn(1);
                    break;
                }
                case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                    std::string o, n, d; cls_.cp_member(rd_u2(bc_, pc + 1), o, n, d);
                    auto mp = parse_method_param_descs(d);
                    size_t pslots = (op == 0xB8) ? 0 : 1;
                    for (const auto& pd : mp) pslots += is_wide_desc(pd) ? 2 : 1;
                    popn(pslots);
                    std::string ret = parse_method_return_desc(d);
                    if (ret != "V") {
                        if (is_wide_desc(ret)) push2(); else push1(desc_slot_kind(ret));
                    }
                    break;
                }
                case 0xBB: push1(SK_REF); break;
                case 0xBC: case 0xBD: popn(1); push1(SK_REF); break;
                case 0xBE: popn(1); push1(SK_INT); break;
                case 0xC0: popn(1); push1(SK_REF); break;
                case 0xC1: popn(1); push1(SK_INT); break;
                case 0xC2: case 0xC3: popn(1); break;
                case 0xC4: { // wide load/store/iinc stack effect
                    uint8_t sub = bc_[pc + 1];
                    if (sub == 0x15 || sub == 0x17) push1(SK_INT);
                    else if (sub == 0x16 || sub == 0x18) push2();
                    else if (sub == 0x19) push1(SK_REF);
                    else if (sub == 0x36 || sub == 0x38 || sub == 0x3A) popn(1);
                    else if (sub == 0x37 || sub == 0x39) popn(2);
                    break;
                }
                case 0xC5: popn(bc_[pc + 3]); push1(SK_REF); break;
                default: break;
            }
            if (fallthrough && pc + len < bc_.size()) enqueue(pc + len, st);
            for (size_t t : targets) enqueue(t, st);
        }

        // 2. Register frame layout:
        //   v0 .. v(locals-1): JVM locals
        //   v(locals) .. v(locals+stack-1): JVM operand stack
        //   v(tmp0), v(tmp1): scratch registers for constants/temp moves
        //   v(param_base) .. v(param_base+ins-1): DEX incoming parameters (at top of frame!)
        uint16_t locals = std::max<uint16_t>(m_.code.max_locals, ins);
        uint16_t stack_sz = static_cast<uint16_t>(std::max<size_t>(max_stack_seen + 4, m_.code.max_stack));
        uint16_t tmp0 = locals + stack_sz;
        uint16_t tmp1 = tmp0 + 2;
        uint16_t param_base = tmp1 + 2;
        uint16_t total_regs = param_base + ins;

        uint16_t max_outs = 0;
        std::vector<uint16_t> insns;
        std::vector<DexIdPatch> patches;

        auto emit1 = [&](uint16_t a) { insns.push_back(a); };
        auto emit2 = [&](uint16_t a, uint16_t b) { insns.push_back(a); insns.push_back(b); };
        auto emit3 = [&](uint16_t a, uint16_t b, uint16_t c) { insns.push_back(a); insns.push_back(b); insns.push_back(c); };
        auto emit_mov = [&](uint16_t dst, uint16_t src, SlotKind k) {
            if (dst == src) return;
            uint8_t op = (k == SK_WIDE) ? 0x05 : ((k == SK_REF) ? 0x08 : 0x02); // move-*/from16
            if (dst <= 255) {
                emit2(uint16_t(op) | (dst << 8), src);
            } else {
                uint8_t op16 = (k == SK_WIDE) ? 0x06 : ((k == SK_REF) ? 0x09 : 0x03); // move-*/16
                emit3(op16, dst, src);
            }
        };
        auto emit_const32 = [&](uint16_t dst, int32_t v) {
            // const vAA, #+BBBBBBBB (0x14, 3 units)
            emit3(0x0014 | (dst << 8), uint16_t(uint32_t(v) & 0xFFFF), uint16_t((uint32_t(v) >> 16) & 0xFFFF));
        };
        auto emit_const64 = [&](uint16_t dst, int64_t v) {
            // const-wide vAA, #+HHHHHHHH (0x18, 5 units)
            uint64_t u = static_cast<uint64_t>(v);
            emit1(0x0018 | (dst << 8));
            emit2(uint16_t(u & 0xFFFF), uint16_t((u >> 16) & 0xFFFF));
            emit2(uint16_t((u >> 32) & 0xFFFF), uint16_t((u >> 48) & 0xFFFF));
        };
        auto emit_unop = [&](uint8_t op, uint16_t dst, uint16_t src, SlotKind dk = SK_INT, SlotKind sk = SK_INT) {
            if (dst < 16 && src < 16) {
                emit1(uint16_t(op) | (dst << 8) | (src << 12));
            } else {
                emit_mov(tmp0, 0, SK_WIDE);
                emit_mov(0, src, sk);
                emit1(uint16_t(op) | (0 << 8) | (0 << 12));
                emit_mov(dst, 0, dk);
                emit_mov(0, tmp0, SK_WIDE);
            }
        };
        auto emit_binop = [&](uint8_t op, uint16_t dst, uint16_t a, uint16_t b) {
            // Format 23x: op vAA, vBB, vCC (8-bit regs up to 255!)
            emit2(uint16_t(op) | (dst << 8), uint16_t(a) | (b << 8));
        };

        // Prologue: copy incoming params p0..p(ins-1) from param_base into local slots 0..ins-1
        {
            uint16_t slot = 0;
            if (!is_static) {
                emit_mov(0, param_base, SK_REF);
                slot = 1;
            }
            for (const auto& pd : params) {
                SlotKind sk = desc_slot_kind(pd);
                emit_mov(slot, param_base + slot, sk);
                slot += (sk == SK_WIDE) ? 2 : 1;
            }
        }

        // Map JVM PC -> DEX insn offset, and record branch patches
        std::unordered_map<size_t, uint32_t> pc_to_dex;
        struct BranchPatch {
            size_t dex_op_pos;
            size_t target_jvm_pc;
            bool is_goto32;
        };
        std::vector<BranchPatch> br_patches;

        // Track handler PCs so we emit move-exception at handler entry
        std::unordered_map<size_t, bool> is_handler_pc;
        for (const auto& ex : m_.code.exceptions) is_handler_pc[ex.handler_pc] = true;

        auto emit_cond_branch = [&](uint8_t dex_if_op, uint16_t regA, uint16_t regB, bool is_z, size_t target_pc) {
            // To avoid 16-bit branch range limits or 4-bit register limits, invert and jump over goto/32 when needed
            uint8_t inv_op = dex_if_op ^ 1; // eq<->ne, lt<->ge, gt<->le in Dalvik!
            if (is_z) {
                // if-*z vAA, +4 (skip goto/32 which is 3 units) -> wait: if-*z is 2 units, goto/32 is 3 units -> skip +5
                emit2(uint16_t(inv_op) | (regA << 8), 5);
                size_t gpos = insns.size();
                emit3(0x002A, 0, 0); // goto/32
                br_patches.push_back({gpos, target_pc, true});
            } else {
                if (regA < 16 && regB < 16) {
                    emit2(uint16_t(inv_op) | (regA << 8) | (regB << 12), 5);
                    size_t gpos = insns.size();
                    emit3(0x002A, 0, 0);
                    br_patches.push_back({gpos, target_pc, true});
                } else {
                    // Use tmp0/tmp1? Actually sub/compare or save v0,v1
                    emit_mov(tmp0, 0, SK_WIDE);
                    emit_mov(0, regA, SK_INT);
                    emit_mov(1, regB, SK_INT);
                    emit2(uint16_t(inv_op) | (0 << 8) | (1 << 12), 8); // skip restore+goto/32 (needs exact offset!)
                    // Simpler: always emit cmp-long/sub-int? No, for ref equality if-eq/if-ne needs exact regs.
                    // Compute exact skip dynamically:
                    size_t skip_patch = insns.size() - 1;
                    size_t br_base = insns.size() - 2;
                    emit_mov(0, tmp0, SK_WIDE);
                    size_t gpos = insns.size();
                    emit3(0x002A, 0, 0);
                    br_patches.push_back({gpos, target_pc, true});
                    insns[skip_patch] = uint16_t(insns.size() - br_base);
                    emit_mov(0, tmp0, SK_WIDE);
                }
            }
        };

        auto emit_goto = [&](size_t target_pc) {
            size_t gpos = insns.size();
            emit3(0x002A, 0, 0); // goto/32
            br_patches.push_back({gpos, target_pc, true});
        };

        // 3. Emit Dalvik instructions for each reachable JVM instruction
        for (size_t pc = 0; pc < bc_.size(); ) {
            size_t len = jvm_insn_len(bc_, pc);
            pc_to_dex[pc] = uint32_t(insns.size());
            if (!states[pc].known) { pc += len; continue; }

            if (is_handler_pc[pc]) {
                // Exception object is placed at stack slot 0 (locals + 0)
                emit1(0x000D | (locals << 8)); // move-exception v(locals)
            }

            const auto& st = states[pc].slots;
            uint16_t sp = locals + uint16_t(st.size());
            uint8_t op = bc_[pc];

            switch (op) {
                case 0x00: emit1(0x0000); break; // nop
                case 0x01: emit_const32(sp, 0); break; // aconst_null
                case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                    emit_const32(sp, int32_t(op) - 0x03); break;
                case 0x09: emit_const64(sp, 0); break;
                case 0x0A: emit_const64(sp, 1); break;
                case 0x0B: emit_const32(sp, 0); break;
                case 0x0C: emit_const32(sp, 0x3F800000); break; // 1.0f
                case 0x0D: emit_const32(sp, 0x40000000); break; // 2.0f
                case 0x0E: emit_const64(sp, 0); break;
                case 0x0F: emit_const64(sp, 0x3FF0000000000000LL); break; // 1.0d
                case 0x10: emit_const32(sp, int8_t(bc_[pc + 1])); break;
                case 0x11: emit_const32(sp, rd_i2(bc_, pc + 1)); break;
                case 0x12: case 0x13: {
                    uint16_t idx = (op == 0x12) ? bc_[pc + 1] : rd_u2(bc_, pc + 1);
                    const auto& e = cls_.cp[idx];
                    if (e.tag == 3) emit_const32(sp, e.int_val);
                    else if (e.tag == 4) { int32_t b = 0; std::memcpy(&b, &e.float_val, 4); emit_const32(sp, b); }
                    else if (e.tag == 8) {
                        patches.push_back({DexIdPatch::STRING, insns.size() + 1, false, cls_.cp_utf8(e.idx1), "", ""});
                        emit2(0x001A | (sp << 8), 0); // const-string
                    } else if (e.tag == 7) {
                        patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, class_to_descriptor(cls_.cp_utf8(e.idx1)), "", ""});
                        emit2(0x001C | (sp << 8), 0); // const-class
                    }
                    break;
                }
                case 0x14: {
                    uint16_t idx = rd_u2(bc_, pc + 1);
                    const auto& e = cls_.cp[idx];
                    if (e.tag == 5) emit_const64(sp, e.long_val);
                    else if (e.tag == 6) { int64_t b = 0; std::memcpy(&b, &e.double_val, 8); emit_const64(sp, b); }
                    break;
                }
                case 0x15: case 0x17: emit_mov(sp, bc_[pc + 1], SK_INT); break;
                case 0x16: case 0x18: emit_mov(sp, bc_[pc + 1], SK_WIDE); break;
                case 0x19: emit_mov(sp, bc_[pc + 1], SK_REF); break;
                case 0x1A: case 0x1B: case 0x1C: case 0x1D: emit_mov(sp, op - 0x1A, SK_INT); break;
                case 0x1E: case 0x1F: case 0x20: case 0x21: emit_mov(sp, op - 0x1E, SK_WIDE); break;
                case 0x22: case 0x23: case 0x24: case 0x25: emit_mov(sp, op - 0x22, SK_INT); break;
                case 0x26: case 0x27: case 0x28: case 0x29: emit_mov(sp, op - 0x26, SK_WIDE); break;
                case 0x2A: case 0x2B: case 0x2C: case 0x2D: emit_mov(sp, op - 0x2A, SK_REF); break;

                case 0x2E: case 0x30: emit_binop(0x44, sp - 2, sp - 2, sp - 1); break; // aget
                case 0x2F: case 0x31: emit_binop(0x45, sp - 2, sp - 2, sp - 1); break; // aget-wide
                case 0x32: emit_binop(0x46, sp - 2, sp - 2, sp - 1); break; // aget-object
                case 0x33: emit_binop(0x48, sp - 2, sp - 2, sp - 1); break; // aget-byte (also handles boolean in DEX via byte/boolean)
                case 0x34: emit_binop(0x49, sp - 2, sp - 2, sp - 1); break; // aget-char
                case 0x35: emit_binop(0x4A, sp - 2, sp - 2, sp - 1); break; // aget-short

                case 0x36: case 0x38: emit_mov(bc_[pc + 1], sp - 1, SK_INT); break;
                case 0x37: case 0x39: emit_mov(bc_[pc + 1], sp - 2, SK_WIDE); break;
                case 0x3A: emit_mov(bc_[pc + 1], sp - 1, SK_REF); break;
                case 0x3B: case 0x3C: case 0x3D: case 0x3E: emit_mov(op - 0x3B, sp - 1, SK_INT); break;
                case 0x3F: case 0x40: case 0x41: case 0x42: emit_mov(op - 0x3F, sp - 2, SK_WIDE); break;
                case 0x43: case 0x44: case 0x45: case 0x46: emit_mov(op - 0x43, sp - 1, SK_INT); break;
                case 0x47: case 0x48: case 0x49: case 0x4A: emit_mov(op - 0x47, sp - 2, SK_WIDE); break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: emit_mov(op - 0x4B, sp - 1, SK_REF); break;

                case 0x4F: case 0x51: emit_binop(0x4B, sp - 1, sp - 3, sp - 2); break; // aput
                case 0x50: case 0x52: emit_binop(0x4C, sp - 2, sp - 4, sp - 3); break; // aput-wide
                case 0x53: emit_binop(0x4D, sp - 1, sp - 3, sp - 2); break; // aput-object
                case 0x54: emit_binop(0x4F, sp - 1, sp - 3, sp - 2); break; // aput-byte
                case 0x55: emit_binop(0x50, sp - 1, sp - 3, sp - 2); break; // aput-char
                case 0x56: emit_binop(0x51, sp - 1, sp - 3, sp - 2); break; // aput-short

                case 0x57: case 0x58: break; // pop / pop2 (stack pointer just moves!)
                case 0x59: emit_mov(sp, sp - 1, st.back()); break; // dup
                case 0x5A: { // dup_x1
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2];
                    emit_mov(sp, sp - 1, k1);
                    emit_mov(sp - 1, sp - 2, k2);
                    emit_mov(sp - 2, sp, k1);
                    break;
                }
                case 0x5B: { // dup_x2
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2], k3 = st[st.size() - 3];
                    emit_mov(sp, sp - 1, k1);
                    emit_mov(sp - 1, sp - 2, k2);
                    emit_mov(sp - 2, sp - 3, k3);
                    emit_mov(sp - 3, sp, k1);
                    break;
                }
                case 0x5C: { // dup2
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2];
                    if (k1 == SK_WIDE) emit_mov(sp, sp - 2, SK_WIDE);
                    else { emit_mov(sp, sp - 2, k2); emit_mov(sp + 1, sp - 1, k1); }
                    break;
                }
                case 0x5D: { // dup2_x1
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2], k3 = st[st.size() - 3];
                    emit_mov(sp + 1, sp - 1, k1);
                    emit_mov(sp, sp - 2, k2);
                    emit_mov(sp - 1, sp - 3, k3);
                    emit_mov(sp - 2, sp + 1, k1);
                    emit_mov(sp - 3, sp, k2);
                    break;
                }
                case 0x5E: { // dup2_x2
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2], k3 = st[st.size() - 3], k4 = st[st.size() - 4];
                    emit_mov(sp + 1, sp - 1, k1);
                    emit_mov(sp, sp - 2, k2);
                    emit_mov(sp - 1, sp - 3, k3);
                    emit_mov(sp - 2, sp - 4, k4);
                    emit_mov(sp - 3, sp + 1, k1);
                    emit_mov(sp - 4, sp, k2);
                    break;
                }
                case 0x5F: { // swap
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2];
                    emit_mov(tmp0, sp - 1, k1);
                    emit_mov(sp - 1, sp - 2, k2);
                    emit_mov(sp - 2, tmp0, k1);
                    break;
                }

                // Arithmetic / bitwise / shifts
                case 0x60: emit_binop(0x90, sp - 2, sp - 2, sp - 1); break; // add-int
                case 0x64: emit_binop(0x91, sp - 2, sp - 2, sp - 1); break; // sub-int
                case 0x68: emit_binop(0x92, sp - 2, sp - 2, sp - 1); break; // mul-int
                case 0x6C: emit_binop(0x93, sp - 2, sp - 2, sp - 1); break; // div-int
                case 0x70: emit_binop(0x94, sp - 2, sp - 2, sp - 1); break; // rem-int
                case 0x7E: emit_binop(0x95, sp - 2, sp - 2, sp - 1); break; // and-int
                case 0x80: emit_binop(0x96, sp - 2, sp - 2, sp - 1); break; // or-int
                case 0x82: emit_binop(0x97, sp - 2, sp - 2, sp - 1); break; // xor-int
                case 0x78: emit_binop(0x98, sp - 2, sp - 2, sp - 1); break; // shl-int
                case 0x7A: emit_binop(0x99, sp - 2, sp - 2, sp - 1); break; // shr-int
                case 0x7C: emit_binop(0x9A, sp - 2, sp - 2, sp - 1); break; // ushr-int

                case 0x61: emit_binop(0x9B, sp - 4, sp - 4, sp - 2); break; // add-long
                case 0x65: emit_binop(0x9C, sp - 4, sp - 4, sp - 2); break; // sub-long
                case 0x69: emit_binop(0x9D, sp - 4, sp - 4, sp - 2); break; // mul-long
                case 0x6D: emit_binop(0x9E, sp - 4, sp - 4, sp - 2); break; // div-long
                case 0x71: emit_binop(0x9F, sp - 4, sp - 4, sp - 2); break; // rem-long
                case 0x7F: emit_binop(0xA0, sp - 4, sp - 4, sp - 2); break; // and-long
                case 0x81: emit_binop(0xA1, sp - 4, sp - 4, sp - 2); break; // or-long
                case 0x83: emit_binop(0xA2, sp - 4, sp - 4, sp - 2); break; // xor-long
                case 0x79: emit_binop(0xA3, sp - 3, sp - 3, sp - 1); break; // shl-long
                case 0x7B: emit_binop(0xA4, sp - 3, sp - 3, sp - 1); break; // shr-long
                case 0x7D: emit_binop(0xA5, sp - 3, sp - 3, sp - 1); break; // ushr-long

                case 0x62: emit_binop(0xA6, sp - 2, sp - 2, sp - 1); break; // add-float
                case 0x66: emit_binop(0xA7, sp - 2, sp - 2, sp - 1); break; // sub-float
                case 0x6A: emit_binop(0xA8, sp - 2, sp - 2, sp - 1); break; // mul-float
                case 0x6E: emit_binop(0xA9, sp - 2, sp - 2, sp - 1); break; // div-float
                case 0x72: emit_binop(0xAA, sp - 2, sp - 2, sp - 1); break; // rem-float

                case 0x63: emit_binop(0xAB, sp - 4, sp - 4, sp - 2); break; // add-double
                case 0x67: emit_binop(0xAC, sp - 4, sp - 4, sp - 2); break; // sub-double
                case 0x6B: emit_binop(0xAD, sp - 4, sp - 4, sp - 2); break; // mul-double
                case 0x6F: emit_binop(0xAE, sp - 4, sp - 4, sp - 2); break; // div-double
                case 0x73: emit_binop(0xAF, sp - 4, sp - 4, sp - 2); break; // rem-double

                case 0x74: emit_unop(0x7B, sp - 1, sp - 1, SK_INT, SK_INT); break; // neg-int
                case 0x75: emit_unop(0x7D, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break; // neg-long
                case 0x76: emit_unop(0x7F, sp - 1, sp - 1, SK_INT, SK_INT); break; // neg-float
                case 0x77: emit_unop(0x80, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break; // neg-double

                case 0x84: { // iinc
                    uint8_t lv = bc_[pc + 1];
                    int8_t delta = static_cast<int8_t>(bc_[pc + 2]);
                    // add-int/lit8 vAA, vBB, #+CC (0xD8, 2 units)
                    emit2(0x00D8 | (uint16_t(lv) << 8), uint16_t(lv) | (uint16_t(uint8_t(delta)) << 8));
                    break;
                }
                case 0x85: emit_unop(0x81, sp - 1, sp - 1, SK_WIDE, SK_INT); break; // int-to-long
                case 0x86: emit_unop(0x82, sp - 1, sp - 1, SK_INT, SK_INT); break; // int-to-float
                case 0x87: emit_unop(0x83, sp - 1, sp - 1, SK_WIDE, SK_INT); break; // int-to-double
                case 0x88: emit_unop(0x84, sp - 2, sp - 2, SK_INT, SK_WIDE); break; // long-to-int
                case 0x89: emit_unop(0x85, sp - 2, sp - 2, SK_INT, SK_WIDE); break; // long-to-float
                case 0x8A: emit_unop(0x86, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break; // long-to-double
                case 0x8B: emit_unop(0x87, sp - 1, sp - 1, SK_INT, SK_INT); break; // float-to-int
                case 0x8C: emit_unop(0x88, sp - 1, sp - 1, SK_WIDE, SK_INT); break; // float-to-long
                case 0x8D: emit_unop(0x89, sp - 1, sp - 1, SK_WIDE, SK_INT); break; // float-to-double
                case 0x8E: emit_unop(0x8A, sp - 2, sp - 2, SK_INT, SK_WIDE); break; // double-to-int
                case 0x8F: emit_unop(0x8B, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break; // double-to-long
                case 0x90: emit_unop(0x8C, sp - 2, sp - 2, SK_INT, SK_WIDE); break; // double-to-float
                case 0x91: emit_unop(0x8D, sp - 1, sp - 1, SK_INT, SK_INT); break; // int-to-byte
                case 0x92: emit_unop(0x8E, sp - 1, sp - 1, SK_INT, SK_INT); break; // int-to-char
                case 0x93: emit_unop(0x8F, sp - 1, sp - 1, SK_INT, SK_INT); break; // int-to-short

                case 0x94: emit_binop(0x31, sp - 4, sp - 4, sp - 2); break; // cmp-long
                case 0x95: emit_binop(0x2D, sp - 2, sp - 2, sp - 1); break; // cmpl-float
                case 0x96: emit_binop(0x2E, sp - 2, sp - 2, sp - 1); break; // cmpg-float
                case 0x97: emit_binop(0x2F, sp - 4, sp - 4, sp - 2); break; // cmpl-double
                case 0x98: emit_binop(0x30, sp - 4, sp - 4, sp - 2); break; // cmpg-double

                // Branches
                case 0x99: emit_cond_branch(0x38, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0x9A: emit_cond_branch(0x39, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0x9B: emit_cond_branch(0x3A, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0x9C: emit_cond_branch(0x3B, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0x9D: emit_cond_branch(0x3C, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0x9E: emit_cond_branch(0x3D, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xC6: emit_cond_branch(0x38, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break; // ifnull == if-eqz
                case 0xC7: emit_cond_branch(0x39, sp - 1, 0, true, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break; // ifnonnull == if-nez

                case 0x9F: case 0xA5: emit_cond_branch(0x32, sp - 2, sp - 1, false, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xA0: case 0xA6: emit_cond_branch(0x33, sp - 2, sp - 1, false, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xA1: emit_cond_branch(0x34, sp - 2, sp - 1, false, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xA2: emit_cond_branch(0x35, sp - 2, sp - 1, false, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xA3: emit_cond_branch(0x36, sp - 2, sp - 1, false, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xA4: emit_cond_branch(0x37, sp - 2, sp - 1, false, size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;

                case 0xA7: emit_goto(size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xC8: emit_goto(size_t(int32_t(pc) + rd_i4(bc_, pc + 1))); break;

                case 0xAA: { // tableswitch -> range check + if-eq chain + goto default
                    size_t p = (pc + 4) & ~size_t(3);
                    size_t def_pc = size_t(int32_t(pc) + rd_i4(bc_, p));
                    int32_t lo = rd_i4(bc_, p + 4);
                    int32_t hi = rd_i4(bc_, p + 8);
                    for (int32_t k = 0; k <= hi - lo; ++k) {
                        size_t tgt = size_t(int32_t(pc) + rd_i4(bc_, p + 12 + k * 4));
                        emit_const32(tmp0, lo + k);
                        emit_cond_branch(0x32, sp - 1, tmp0, false, tgt);
                    }
                    emit_goto(def_pc);
                    break;
                }
                case 0xAB: { // lookupswitch -> if-eq chain + goto default
                    size_t p = (pc + 4) & ~size_t(3);
                    size_t def_pc = size_t(int32_t(pc) + rd_i4(bc_, p));
                    int32_t np = rd_i4(bc_, p + 4);
                    for (int32_t k = 0; k < np; ++k) {
                        int32_t key = rd_i4(bc_, p + 8 + k * 8);
                        size_t tgt = size_t(int32_t(pc) + rd_i4(bc_, p + 8 + k * 8 + 4));
                        emit_const32(tmp0, key);
                        emit_cond_branch(0x32, sp - 1, tmp0, false, tgt);
                    }
                    emit_goto(def_pc);
                    break;
                }

                // Returns
                case 0xB1: emit1(0x000E); break; // return-void
                case 0xAC: case 0xAE: emit1(0x000F | ((sp - 1) << 8)); break; // return
                case 0xAD: case 0xAF: emit1(0x0010 | ((sp - 2) << 8)); break; // return-wide
                case 0xB0: emit1(0x0011 | ((sp - 1) << 8)); break; // return-object

                // Static fields
                case 0xB2: case 0xB3: {
                    std::string o, n, d; cls_.cp_member(rd_u2(bc_, pc + 1), o, n, d);
                    bool is_put = (op == 0xB3);
                    uint8_t dop = is_put ? 0x67 : 0x60;
                    if (is_wide_desc(d)) dop += 1;
                    else if (is_ref_desc(d)) dop += 2;
                    else if (d == "Z") dop += 3;
                    else if (d == "B") dop += 4;
                    else if (d == "C") dop += 5;
                    else if (d == "S") dop += 6;
                    uint16_t reg = is_put ? (is_wide_desc(d) ? sp - 2 : sp - 1) : sp;
                    patches.push_back({DexIdPatch::FIELD, insns.size() + 1, false, class_to_descriptor(o), n, d});
                    emit2(uint16_t(dop) | (reg << 8), 0);
                    break;
                }

                // Instance fields (format 22c requires 4-bit regs A and B; bounce via v0,v1 if >=16)
                case 0xB4: case 0xB5: {
                    std::string o, n, d; cls_.cp_member(rd_u2(bc_, pc + 1), o, n, d);
                    bool is_put = (op == 0xB5);
                    uint8_t dop = is_put ? 0x59 : 0x52;
                    if (is_wide_desc(d)) dop += 1;
                    else if (is_ref_desc(d)) dop += 2;
                    else if (d == "Z") dop += 3;
                    else if (d == "B") dop += 4;
                    else if (d == "C") dop += 5;
                    else if (d == "S") dop += 6;
                    uint16_t val_r = is_put ? (is_wide_desc(d) ? sp - 2 : sp - 1) : (sp - 1);
                    uint16_t obj_r = is_put ? (is_wide_desc(d) ? sp - 3 : sp - 2) : (sp - 1);
                    if (val_r < 16 && obj_r < 16) {
                        patches.push_back({DexIdPatch::FIELD, insns.size() + 1, false, class_to_descriptor(o), n, d});
                        emit2(uint16_t(dop) | (val_r << 8) | (obj_r << 12), 0);
                    } else {
                        emit_mov(tmp0, 0, SK_WIDE);
                        emit_mov(tmp1, 2, SK_REF);
                        emit_mov(2, obj_r, SK_REF);
                        if (is_put) emit_mov(0, val_r, desc_slot_kind(d));
                        patches.push_back({DexIdPatch::FIELD, insns.size() + 1, false, class_to_descriptor(o), n, d});
                        emit2(uint16_t(dop) | (0 << 8) | (2 << 12), 0);
                        if (!is_put) emit_mov(val_r, 0, desc_slot_kind(d));
                        emit_mov(0, tmp0, SK_WIDE);
                        emit_mov(2, tmp1, SK_REF);
                    }
                    break;
                }

                // Method invocations (always use invoke-*/range: handles any register index & arity!)
                case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                    std::string o, n, d; cls_.cp_member(rd_u2(bc_, pc + 1), o, n, d);
                    auto mp = parse_method_param_descs(d);
                    uint16_t nargs = (op == 0xB8) ? 0 : 1;
                    for (const auto& pd : mp) nargs += is_wide_desc(pd) ? 2 : 1;
                    if (nargs > max_outs) max_outs = nargs;
                    uint16_t first_reg = sp - nargs;

                    uint8_t dop = 0x74; // invoke-virtual/range
                    if (op == 0xB8) dop = 0x77; // invoke-static/range
                    else if (op == 0xB9) dop = 0x78; // invoke-interface/range
                    else if (op == 0xB7) {
                        if (n == "<init>" || o == cls_.name) dop = 0x76; // invoke-direct/range
                        else dop = 0x75; // invoke-super/range
                    }
                    patches.push_back({DexIdPatch::METHOD, insns.size() + 1, false, class_to_descriptor(o), n, d});
                    emit3(uint16_t(dop) | (nargs << 8), 0, first_reg);

                    std::string ret = parse_method_return_desc(d);
                    if (ret != "V") {
                        uint8_t mop = is_wide_desc(ret) ? 0x0B : (is_ref_desc(ret) ? 0x0C : 0x0A);
                        emit1(uint16_t(mop) | (first_reg << 8));
                    }
                    break;
                }

                case 0xBB: { // new
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, class_to_descriptor(cname), "", ""});
                    emit2(0x0022 | (sp << 8), 0); // new-instance
                    break;
                }
                case 0xBC: case 0xBD: { // newarray / anewarray
                    std::string adesc;
                    if (op == 0xBC) {
                        const char* map = "????ZCFDBSIJ";
                        uint8_t at = bc_[pc + 1];
                        adesc = std::string("[") + (at < 12 ? map[at] : 'I');
                    } else {
                        adesc = "[" + class_to_descriptor(cls_.cp_class(rd_u2(bc_, pc + 1)));
                    }
                    uint16_t r = sp - 1;
                    if (r < 16) {
                        patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, adesc, "", ""});
                        emit2(0x0023 | (r << 8) | (r << 12), 0); // new-array
                    } else {
                        emit_mov(tmp0, 0, SK_INT);
                        emit_mov(0, r, SK_INT);
                        patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, adesc, "", ""});
                        emit2(0x0023 | (0 << 8) | (0 << 12), 0);
                        emit_mov(r, 0, SK_REF);
                        emit_mov(0, tmp0, SK_INT);
                    }
                    break;
                }
                case 0xBE: emit_unop(0x21, sp - 1, sp - 1, SK_INT, SK_REF); break; // array-length
                case 0xBF: emit1(0x0027 | ((sp - 1) << 8)); break; // throw
                case 0xC0: { // check-cast
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, class_to_descriptor(cname), "", ""});
                    emit2(0x001F | ((sp - 1) << 8), 0);
                    break;
                }
                case 0xC1: { // instance-of
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    uint16_t r = sp - 1;
                    if (r < 16) {
                        patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, class_to_descriptor(cname), "", ""});
                        emit2(0x0020 | (r << 8) | (r << 12), 0);
                    } else {
                        emit_mov(tmp0, 0, SK_REF);
                        emit_mov(0, r, SK_REF);
                        patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, class_to_descriptor(cname), "", ""});
                        emit2(0x0020 | (0 << 8) | (0 << 12), 0);
                        emit_mov(r, 0, SK_INT);
                        emit_mov(0, tmp0, SK_REF);
                    }
                    break;
                }
                case 0xC2: emit1(0x001D | ((sp - 1) << 8)); break; // monitor-enter
                case 0xC3: emit1(0x001E | ((sp - 1) << 8)); break; // monitor-exit

                case 0xC4: { // wide load/store/iinc
                    uint8_t sub = bc_[pc + 1];
                    uint16_t lv = rd_u2(bc_, pc + 2);
                    if (sub == 0x15 || sub == 0x17) emit_mov(sp, lv, SK_INT);
                    else if (sub == 0x16 || sub == 0x18) emit_mov(sp, lv, SK_WIDE);
                    else if (sub == 0x19) emit_mov(sp, lv, SK_REF);
                    else if (sub == 0x36 || sub == 0x38) emit_mov(lv, sp - 1, SK_INT);
                    else if (sub == 0x37 || sub == 0x39) emit_mov(lv, sp - 2, SK_WIDE);
                    else if (sub == 0x3A) emit_mov(lv, sp - 1, SK_REF);
                    else if (sub == 0x84) {
                        int16_t delta = rd_i2(bc_, pc + 4);
                        emit_const32(tmp0, delta);
                        emit_binop(0x90, lv, lv, tmp0);
                    }
                    break;
                }
                default:
                    emit1(0x0000);
                    break;
            }
            pc += len;
        }
        pc_to_dex[bc_.size()] = uint32_t(insns.size());

        // 4. Patch branch offsets
        for (const auto& bp : br_patches) {
            auto it = pc_to_dex.find(bp.target_jvm_pc);
            if (it == pc_to_dex.end()) continue;
            int32_t rel = int32_t(it->second) - int32_t(bp.dex_op_pos);
            if (bp.is_goto32) {
                insns[bp.dex_op_pos + 1] = uint16_t(uint32_t(rel) & 0xFFFF);
                insns[bp.dex_op_pos + 2] = uint16_t((uint32_t(rel) >> 16) & 0xFFFF);
            }
        }

        // 5. Translate exception table into strictly disjoint, ascending DEX try_items
        struct DexExRange {
            uint32_t s, e, h;
            std::string type; // empty = catch-all
        };
        std::vector<DexExRange> raw_ex;
        std::vector<uint32_t> pts;
        for (const auto& ex : m_.code.exceptions) {
            auto is = pc_to_dex.find(ex.start_pc);
            auto ie = pc_to_dex.find(ex.end_pc);
            auto ih = pc_to_dex.find(ex.handler_pc);
            if (is == pc_to_dex.end() || ie == pc_to_dex.end() || ih == pc_to_dex.end()) continue;
            if (ie->second <= is->second) continue;
            raw_ex.push_back({is->second, ie->second, ih->second,
                              ex.catch_type.empty() ? "" : class_to_descriptor(ex.catch_type)});
            pts.push_back(is->second);
            pts.push_back(ie->second);
        }
        std::sort(pts.begin(), pts.end());
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

        for (size_t i = 0; i + 1 < pts.size(); ++i) {
            uint32_t seg_s = pts[i], seg_e = pts[i + 1];
            if (seg_e <= seg_s) continue;
            DexTryItem ti;
            ti.start_addr = seg_s;
            ti.insn_count = uint16_t(seg_e - seg_s);
            for (const auto& rx : raw_ex) {
                if (rx.s <= seg_s && rx.e >= seg_e) {
                    if (rx.type.empty()) {
                        if (!ti.has_catch_all) {
                            ti.has_catch_all = true;
                            ti.catch_all_addr = rx.h;
                        }
                        break; // catch-all shadows subsequent handlers for this interval
                    } else {
                        bool dup = false;
                        for (const auto& c : ti.catches) if (c.type_desc == rx.type) dup = true;
                        if (!dup) ti.catches.push_back({rx.type, rx.h});
                    }
                }
            }
            if (!ti.catches.empty() || ti.has_catch_all) {
                out_code.tries.push_back(std::move(ti));
            }
        }

        out_code.registers_size = total_regs;
        out_code.ins_size = ins;
        out_code.outs_size = max_outs;
        out_code.insns = std::move(insns);
        out_patches = std::move(patches);
        return true;
    }

private:
    const ParsedClass& cls_;
    const ParsedMethod& m_;
    const std::vector<uint8_t>& bc_;
};

} // namespace

bool compile_classes_to_dex(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    std::vector<uint8_t>& out_dex) {
    std::vector<DexClassBuild> built(class_buffers.size());
    std::vector<uint8_t> ok_flags(class_buffers.size(), 0);

    parallel_for(class_buffers.size(), [&](size_t i) {
        const auto& buf = class_buffers[i];
        ParsedClass pc;
        if (!parse_class_full(buf.data(), buf.size(), pc)) return;

        DexClassBuild cb;
        cb.def.access_flags = jvm_to_dex_class_flags(pc.access_flags);
        cb.def.class_desc = class_to_descriptor(pc.name);
        cb.def.super_desc = pc.super_name.empty() ? "" : class_to_descriptor(pc.super_name);
        cb.def.source_file = pc.source_file;
        for (const auto& inf : pc.interfaces) cb.def.interface_descs.push_back(class_to_descriptor(inf));

        for (const auto& f : pc.fields) {
            DexFieldDef df{f.access_flags, f.name, f.descriptor};
            if (f.access_flags & ACC_STATIC) cb.def.static_fields.push_back(std::move(df));
            else cb.def.instance_fields.push_back(std::move(df));
        }

        for (const auto& m : pc.methods) {
            DexMethodDef dm;
            dm.access_flags = jvm_to_dex_method_flags(m.access_flags, m.name);
            dm.name = m.name;
            dm.return_desc = parse_method_return_desc(m.descriptor);
            dm.param_descs = parse_method_param_descs(m.descriptor);
            dm.has_code = m.has_code;

            std::vector<DexIdPatch> patches;
            if (m.has_code) {
                MethodTranslator tr(pc, m);
                tr.translate(dm.code, patches);
            }

            bool is_direct = (m.access_flags & (ACC_STATIC | ACC_PRIVATE)) != 0 ||
                             m.name == "<init>" || m.name == "<clinit>";
            if (is_direct) {
                cb.def.direct_methods.push_back(std::move(dm));
                cb.direct_patches.push_back(std::move(patches));
            } else {
                cb.def.virtual_methods.push_back(std::move(dm));
                cb.virtual_patches.push_back(std::move(patches));
            }
        }
        built[i] = std::move(cb);
        ok_flags[i] = 1;
    });

    DexBuilder builder;
    for (size_t i = 0; i < built.size(); ++i) {
        if (!ok_flags[i]) return false;
        builder.add_class(std::move(built[i]));
    }
    out_dex = builder.build();
    return !out_dex.empty();
}

} // namespace mcj
