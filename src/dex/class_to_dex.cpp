#include "dex/class_to_dex.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <map>
#include <queue>
#include <unordered_map>

namespace mcj {

namespace {

constexpr uint32_t DEX_ACC_CONSTRUCTOR = 0x10000U;
constexpr uint32_t DEX_ACC_DECLARED_SYNCHRONIZED = 0x20000U;

uint32_t jvm_to_dex_class_flags(uint16_t f) {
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
    std::vector<SlotKind> slots;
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
        case 0xAA: {
            size_t p = (pc + 4) & ~size_t(3);
            int32_t lo = rd_i4(bc, p + 4);
            int32_t hi = rd_i4(bc, p + 8);
            return (p - pc) + 12 + size_t(hi - lo + 1) * 4;
        }
        case 0xAB: {
            size_t p = (pc + 4) & ~size_t(3);
            int32_t np = rd_i4(bc, p + 4);
            return (p - pc) + 8 + size_t(np) * 8;
        }
        case 0xC4: {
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

// Lightweight Dalvik instruction IR for peephole optimization + branch relaxation
struct DexOp {
    enum Kind : uint8_t {
        DEAD,
        RAW,
        MOV,
        CONST32,
        CONST64,
        BINOP,
        BINOP_LIT8,
        INVOKE,
        IF_COND,
        GOTO,
        RET,
    } kind = DEAD;

    size_t jvm_pc = 0;
    bool block_start = false;

    uint8_t opcode = 0;
    SlotKind sk = SK_INT;
    bool is_z = false;
    bool use_short_invoke = false;
    uint8_t branch_units = 2; // relaxed unit count for GOTO (1/2/3) or IF_COND (2/5/...)

    uint16_t dst = 0, a = 0, b = 0;
    uint16_t sp_after = 0xFFFF; // stack top register after this JVM op (for safe dead-stack liveness)
    int32_t imm32 = 0;
    int64_t imm64 = 0;
    size_t target_pc = 0;

    // For INVOKE
    uint16_t invoke_nargs = 0;
    uint16_t invoke_first_reg = 0;
    uint16_t invoke_regs[5] = {0, 0, 0, 0, 0};

    // For RAW
    uint16_t raw_len = 0;
    uint16_t raw_u[5] = {0, 0, 0, 0, 0};

    // Optional symbolic ID patch (for RAW or INVOKE)
    bool has_patch = false;
    DexIdPatch patch;
};

class MethodTranslator {
public:
    MethodTranslator(const ParsedClass& cls, const ParsedMethod& m)
        : cls_(cls), m_(m), bc_(m.code.bytecode) {}

    bool translate(DexCode& out_code, std::vector<DexIdPatch>& out_patches) {
        auto params = parse_method_param_descs(m_.descriptor);
        bool is_static = (m_.access_flags & ACC_STATIC) != 0;
        uint16_t ins = is_static ? 0 : 1;
        std::vector<SlotKind> param_kinds;
        if (!is_static) param_kinds.push_back(SK_REF);
        for (const auto& p : params) {
            SlotKind sk = desc_slot_kind(p);
            param_kinds.push_back(sk);
            if (sk == SK_WIDE) param_kinds.push_back(SK_WIDE);
            ins += (sk == SK_WIDE) ? 2 : 1;
        }

        // 1. Abstract-interpret JVM operand stack + mark branch targets & written locals
        std::vector<StackState> states(bc_.size());
        std::vector<uint8_t> is_target(bc_.size() + 1, 0);
        uint16_t jvm_locals = std::max<uint16_t>(m_.code.max_locals, ins);
        std::vector<uint8_t> local_written(jvm_locals + 4, 0);
        bool needs_scratch = false;

        std::queue<size_t> q;
        auto enqueue = [&](size_t pc, const std::vector<SlotKind>& st, bool mark_tgt) {
            if (pc >= bc_.size()) return;
            if (mark_tgt) is_target[pc] = 1;
            if (!states[pc].known) {
                states[pc].known = true;
                states[pc].slots = st;
                q.push(pc);
            }
        };
        enqueue(0, {}, true);
        for (const auto& ex : m_.code.exceptions) {
            if (ex.start_pc <= bc_.size()) is_target[ex.start_pc] = 1;
            if (ex.end_pc <= bc_.size()) is_target[ex.end_pc] = 1;
            enqueue(ex.handler_pc, {SK_REF}, true);
        }

        auto mark_wr = [&](uint16_t slot, bool wide) {
            if (size_t(slot) < local_written.size()) local_written[slot] = 1;
            if (wide && size_t(slot) + 1 < local_written.size()) local_written[size_t(slot) + 1] = 1;
        };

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
                case 0x00: break;
                case 0x01: push1(SK_REF); break;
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
                case 0x36: case 0x38: case 0x3A: mark_wr(bc_[pc + 1], false); popn(1); break;
                case 0x37: case 0x39: mark_wr(bc_[pc + 1], true); popn(2); break;
                case 0x3B: case 0x3C: case 0x3D: case 0x3E: mark_wr(op - 0x3B, false); popn(1); break;
                case 0x3F: case 0x40: case 0x41: case 0x42: mark_wr(op - 0x3F, true); popn(2); break;
                case 0x43: case 0x44: case 0x45: case 0x46: mark_wr(op - 0x43, false); popn(1); break;
                case 0x47: case 0x48: case 0x49: case 0x4A: mark_wr(op - 0x47, true); popn(2); break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: mark_wr(op - 0x4B, false); popn(1); break;
                case 0x4F: case 0x51: case 0x53: case 0x54: case 0x55: case 0x56: popn(3); break;
                case 0x50: case 0x52: popn(4); break;
                case 0x57: popn(1); break;
                case 0x58: popn(2); break;
                case 0x59: if (!st.empty()) push1(st.back()); break;
                case 0x5A: if (st.size() >= 2) st.insert(st.end() - 2, st.back()); break;
                case 0x5B: if (st.size() >= 3) st.insert(st.end() - 3, st.back()); break;
                case 0x5C: if (st.size() >= 2) { auto a = st[st.size()-2], b = st.back(); push1(a); push1(b); } break;
                case 0x5D: if (st.size() >= 3) { auto a = st[st.size()-2], b = st.back(); st.insert(st.end() - 3, a); st.insert(st.end() - 3, b); } break;
                case 0x5E: if (st.size() >= 4) { auto a = st[st.size()-2], b = st.back(); st.insert(st.end() - 4, a); st.insert(st.end() - 4, b); } break;
                case 0x5F: needs_scratch = true; if (st.size() >= 2) std::swap(st[st.size()-1], st[st.size()-2]); break;
                case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
                case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
                case 0x7C: case 0x7E: case 0x80: case 0x82: popn(2); push1(SK_INT); break;
                case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
                case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83:
                    popn(4); push2(); break;
                case 0x79: case 0x7B: case 0x7D: popn(3); push2(); break;
                case 0x84: mark_wr(bc_[pc + 1], false); break;
                case 0x74: case 0x76: case 0x75: case 0x77:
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
                    needs_scratch = true; popn(1);
                    size_t p = (pc + 4) & ~size_t(3);
                    targets.push_back(size_t(int32_t(pc) + rd_i4(bc_, p)));
                    int32_t lo = rd_i4(bc_, p + 4), hi = rd_i4(bc_, p + 8);
                    for (int32_t k = 0; k <= hi - lo; ++k) targets.push_back(size_t(int32_t(pc) + rd_i4(bc_, p + 12 + k * 4)));
                    fallthrough = false; break;
                }
                case 0xAB: {
                    needs_scratch = true; popn(1);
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
                case 0xC4: {
                    needs_scratch = true;
                    uint8_t sub = bc_[pc + 1];
                    uint16_t lv = rd_u2(bc_, pc + 2);
                    if (sub == 0x15 || sub == 0x17) push1(SK_INT);
                    else if (sub == 0x16 || sub == 0x18) push2();
                    else if (sub == 0x19) push1(SK_REF);
                    else if (sub == 0x36 || sub == 0x38 || sub == 0x3A) { mark_wr(lv, false); popn(1); }
                    else if (sub == 0x37 || sub == 0x39) { mark_wr(lv, true); popn(2); }
                    else if (sub == 0x84) mark_wr(lv, false);
                    break;
                }
                case 0xC5: popn(bc_[pc + 3]); push1(SK_REF); break;
                default: break;
            }
            if (fallthrough && pc + len < bc_.size()) enqueue(pc + len, st, false);
            for (size_t t : targets) enqueue(t, st, true);
        }

        // 2. Compact register frame layout with read-only parameter elision!
        //    Read-only incoming params stay directly in p0..p(ins-1) at top of frame (ZERO prologue copy!).
        //    Writable locals pack densely into v0..v(low_locals-1).
        std::vector<bool> param_readonly(ins, false);
        for (uint16_t p = 0; p < ins; ) {
            bool wide = (p < param_kinds.size() && param_kinds[p] == SK_WIDE);
            bool wr = local_written[p] || (wide && size_t(p) + 1 < local_written.size() && local_written[size_t(p) + 1]);
            if (!wr) {
                param_readonly[p] = true;
                if (wide && p + 1 < ins) param_readonly[p + 1] = true;
            }
            p += wide ? 2 : 1;
        }

        uint16_t writable_locals = 0;
        for (uint16_t l = 0; l < jvm_locals; ++l) {
            if (l < ins && param_readonly[l]) continue;
            ++writable_locals;
        }

        uint16_t stack_sz = static_cast<uint16_t>(max_stack_seen + 2);
        uint16_t est_regs = writable_locals + stack_sz + ins;
        // Reserve v0..v3 as dedicated unaliased low scratch registers whenever any
        // register can reach >= 16 or an opcode lowering needs temporary storage.
        // Because v0..v3 never hold live locals or operand stack slots, lowering
        // 4-bit-register Dalvik opcodes never needs type-unsafe save/restore moves.
        if (est_regs >= 16) needs_scratch = true;
        uint16_t scratch_count = needs_scratch ? 4 : 0;
        uint16_t tmp0 = 0; // v0 (or v0:v1 for wide)
        uint16_t tmp1 = 2; // v2 (or v2:v3 for wide)

        std::vector<uint16_t> local_map(jvm_locals, 0);
        uint16_t low_locals = scratch_count;
        for (uint16_t l = 0; l < jvm_locals; ++l) {
            if (l < ins && param_readonly[l]) continue; // assigned to param_base + l below
            local_map[l] = low_locals++;
        }

        uint16_t stack_base = low_locals;
        uint16_t param_base = stack_base + stack_sz;
        uint16_t total_regs = param_base + ins;

        for (uint16_t p = 0; p < ins; ++p) {
            if (param_readonly[p]) local_map[p] = param_base + p;
        }
        auto lreg = [&](uint16_t slot) -> uint16_t {
            return (slot < local_map.size()) ? local_map[slot] : slot;
        };

        // 3. Emit DexOp IR
        std::vector<DexOp> ops;
        ops.reserve(bc_.size() * 2 + 16);
        uint16_t max_outs = 0;
        size_t cur_jvm_pc = 0;
        bool pending_block_start = true;

        auto push_op = [&](DexOp d) {
            d.jvm_pc = cur_jvm_pc;
            d.block_start = pending_block_start;
            pending_block_start = false;
            ops.push_back(std::move(d));
        };

        auto emit_raw1 = [&](uint16_t u0) {
            DexOp d; d.kind = DexOp::RAW; d.raw_len = 1; d.raw_u[0] = u0; push_op(std::move(d));
        };
        auto emit_raw2 = [&](uint16_t u0, uint16_t u1) {
            DexOp d; d.kind = DexOp::RAW; d.raw_len = 2; d.raw_u[0] = u0; d.raw_u[1] = u1; push_op(std::move(d));
        };
        auto emit_raw2_patch = [&](uint16_t u0, DexIdPatch p) {
            DexOp d; d.kind = DexOp::RAW; d.raw_len = 2; d.raw_u[0] = u0; d.raw_u[1] = 0;
            d.has_patch = true; d.patch = std::move(p); push_op(std::move(d));
        };
        auto emit_mov = [&](uint16_t dst, uint16_t src, SlotKind k) {
            if (dst == src) return;
            DexOp d; d.kind = DexOp::MOV; d.dst = dst; d.a = src; d.sk = k; push_op(std::move(d));
        };
        auto emit_const32 = [&](uint16_t dst, int32_t v) {
            if (dst <= 255) {
                DexOp d; d.kind = DexOp::CONST32; d.dst = dst; d.imm32 = v; push_op(std::move(d));
            } else {
                DexOp d; d.kind = DexOp::CONST32; d.dst = tmp0; d.imm32 = v; push_op(std::move(d));
                emit_mov(dst, tmp0, SK_INT);
            }
        };
        auto emit_const64 = [&](uint16_t dst, int64_t v) {
            if (dst <= 255) {
                DexOp d; d.kind = DexOp::CONST64; d.dst = dst; d.imm64 = v; push_op(std::move(d));
            } else {
                DexOp d; d.kind = DexOp::CONST64; d.dst = tmp0; d.imm64 = v; push_op(std::move(d));
                emit_mov(dst, tmp0, SK_WIDE);
            }
        };
        auto emit_binop = [&](uint8_t op, uint16_t dst, uint16_t a, uint16_t b, uint16_t sp_aft = 0xFFFF) {
            if (op >= 0x90 && op <= 0xAF) {
                if (dst <= 255 && a <= 255 && b <= 255) {
                    DexOp d; d.kind = DexOp::BINOP; d.opcode = op; d.dst = dst; d.a = a; d.b = b; d.sp_after = sp_aft;
                    push_op(std::move(d));
                } else {
                    bool w_res = (op >= 0x9B && op <= 0xA5) || (op >= 0xAB && op <= 0xAF);
                    bool w_b = (op >= 0x9B && op <= 0xA2) || (op >= 0xAB && op <= 0xAF);
                    uint16_t ra = (a <= 255) ? a : tmp0;
                    uint16_t rb = (b <= 255) ? b : tmp1;
                    uint16_t rd = (dst <= 255) ? dst : tmp0;
                    if (ra != a) emit_mov(ra, a, w_res ? SK_WIDE : SK_INT);
                    if (rb != b) emit_mov(rb, b, w_b ? SK_WIDE : SK_INT);
                    DexOp d; d.kind = DexOp::BINOP; d.opcode = op; d.dst = rd; d.a = ra; d.b = rb; d.sp_after = 0xFFFF;
                    push_op(std::move(d));
                    if (rd != dst) emit_mov(dst, rd, w_res ? SK_WIDE : SK_INT);
                }
            } else {
                emit_raw2(uint16_t(op) | (dst << 8), uint16_t(a) | (b << 8));
            }
        };
        auto emit_unop = [&](uint8_t op, uint16_t dst, uint16_t src, SlotKind dk = SK_INT, SlotKind sk = SK_INT) {
            if (dst < 16 && src < 16) {
                emit_raw1(uint16_t(op) | (dst << 8) | (src << 12));
            } else {
                emit_mov(tmp0, src, sk);
                emit_raw1(uint16_t(op) | (tmp1 << 8) | (tmp0 << 12));
                emit_mov(dst, tmp1, dk);
            }
        };
        auto emit_if = [&](uint8_t op, uint16_t ra, uint16_t rb, bool is_z, SlotKind sk, size_t tgt, uint16_t sp_aft) {
            if (is_z && ra > 255) {
                emit_mov(tmp0, ra, sk);
                DexOp d; d.kind = DexOp::IF_COND; d.opcode = op; d.a = tmp0; d.b = 0; d.is_z = true; d.sk = sk;
                d.target_pc = tgt; d.sp_after = 0xFFFF;
                push_op(std::move(d));
                return;
            }
            DexOp d; d.kind = DexOp::IF_COND; d.opcode = op; d.a = ra; d.b = rb; d.is_z = is_z; d.sk = sk;
            d.target_pc = tgt; d.sp_after = sp_aft;
            push_op(std::move(d));
        };
        auto emit_goto = [&](size_t tgt) {
            DexOp d; d.kind = DexOp::GOTO; d.target_pc = tgt; push_op(std::move(d));
        };
        auto emit_ret = [&](uint8_t op, uint16_t reg) {
            if (op != 0x0E && reg > 255) {
                SlotKind sk = (op == 0x10) ? SK_WIDE : ((op == 0x11) ? SK_REF : SK_INT);
                emit_mov(tmp0, reg, sk);
                DexOp d; d.kind = DexOp::RET; d.opcode = op; d.a = tmp0; d.sp_after = stack_base; push_op(std::move(d));
                return;
            }
            DexOp d; d.kind = DexOp::RET; d.opcode = op; d.a = reg; d.sp_after = stack_base; push_op(std::move(d));
        };

        // Prologue: only copy WRITABLE incoming params from param_base into local_map[slot].
        // Tagged with sentinel jvm_pc so backward branches to JVM pc=0 skip the prologue.
        cur_jvm_pc = std::numeric_limits<size_t>::max();
        {
            uint16_t slot = 0;
            if (!is_static) {
                if (!param_readonly[0]) emit_mov(lreg(0), param_base, SK_REF);
                slot = 1;
            }
            for (const auto& pd : params) {
                SlotKind sk = desc_slot_kind(pd);
                if (!param_readonly[slot]) emit_mov(lreg(slot), param_base + slot, sk);
                slot += (sk == SK_WIDE) ? 2 : 1;
            }
        }

        std::unordered_map<size_t, bool> is_handler_pc;
        for (const auto& ex : m_.code.exceptions) is_handler_pc[ex.handler_pc] = true;

        for (size_t pc = 0; pc < bc_.size(); ) {
            size_t len = jvm_insn_len(bc_, pc);
            cur_jvm_pc = pc;
            if (is_target[pc]) pending_block_start = true;
            if (!states[pc].known) { pc += len; continue; }

            if (is_handler_pc[pc]) {
                emit_raw1(0x000D | (stack_base << 8)); // move-exception
            }

            const auto& st = states[pc].slots;
            uint16_t sp = stack_base + uint16_t(st.size());
            uint8_t op = bc_[pc];

            switch (op) {
                case 0x00: break; // nop omitted (unless jump target needs anchor; handled at layout)
                case 0x01: emit_const32(sp, 0); break;
                case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                    emit_const32(sp, int32_t(op) - 0x03); break;
                case 0x09: emit_const64(sp, 0); break;
                case 0x0A: emit_const64(sp, 1); break;
                case 0x0B: emit_const32(sp, 0); break;
                case 0x0C: emit_const32(sp, 0x3F800000); break;
                case 0x0D: emit_const32(sp, 0x40000000); break;
                case 0x0E: emit_const64(sp, 0); break;
                case 0x0F: emit_const64(sp, 0x3FF0000000000000LL); break;
                case 0x10: emit_const32(sp, int8_t(bc_[pc + 1])); break;
                case 0x11: emit_const32(sp, rd_i2(bc_, pc + 1)); break;
                case 0x12: case 0x13: {
                    uint16_t idx = (op == 0x12) ? bc_[pc + 1] : rd_u2(bc_, pc + 1);
                    const auto& e = cls_.cp[idx];
                    if (e.tag == 3) emit_const32(sp, e.int_val);
                    else if (e.tag == 4) { int32_t b = 0; std::memcpy(&b, &e.float_val, 4); emit_const32(sp, b); }
                    else if (e.tag == 8) emit_raw2_patch(0x001A | (sp << 8), {DexIdPatch::STRING, 1, false, cls_.cp_utf8(e.idx1), "", ""});
                    else if (e.tag == 7) emit_raw2_patch(0x001C | (sp << 8), {DexIdPatch::TYPE, 1, false, class_to_descriptor(cls_.cp_utf8(e.idx1)), "", ""});
                    break;
                }
                case 0x14: {
                    uint16_t idx = rd_u2(bc_, pc + 1);
                    const auto& e = cls_.cp[idx];
                    if (e.tag == 5) emit_const64(sp, e.long_val);
                    else if (e.tag == 6) { int64_t b = 0; std::memcpy(&b, &e.double_val, 8); emit_const64(sp, b); }
                    break;
                }
                case 0x15: case 0x17: emit_mov(sp, lreg(bc_[pc + 1]), SK_INT); break;
                case 0x16: case 0x18: emit_mov(sp, lreg(bc_[pc + 1]), SK_WIDE); break;
                case 0x19: emit_mov(sp, lreg(bc_[pc + 1]), SK_REF); break;
                case 0x1A: case 0x1B: case 0x1C: case 0x1D: emit_mov(sp, lreg(op - 0x1A), SK_INT); break;
                case 0x1E: case 0x1F: case 0x20: case 0x21: emit_mov(sp, lreg(op - 0x1E), SK_WIDE); break;
                case 0x22: case 0x23: case 0x24: case 0x25: emit_mov(sp, lreg(op - 0x22), SK_INT); break;
                case 0x26: case 0x27: case 0x28: case 0x29: emit_mov(sp, lreg(op - 0x26), SK_WIDE); break;
                case 0x2A: case 0x2B: case 0x2C: case 0x2D: emit_mov(sp, lreg(op - 0x2A), SK_REF); break;

                case 0x2E: case 0x30: emit_binop(0x44, sp - 2, sp - 2, sp - 1); break;
                case 0x2F: case 0x31: emit_binop(0x45, sp - 2, sp - 2, sp - 1); break;
                case 0x32: emit_binop(0x46, sp - 2, sp - 2, sp - 1); break;
                case 0x33: emit_binop(0x48, sp - 2, sp - 2, sp - 1); break;
                case 0x34: emit_binop(0x49, sp - 2, sp - 2, sp - 1); break;
                case 0x35: emit_binop(0x4A, sp - 2, sp - 2, sp - 1); break;

                case 0x36: case 0x38: emit_mov(lreg(bc_[pc + 1]), sp - 1, SK_INT); break;
                case 0x37: case 0x39: emit_mov(lreg(bc_[pc + 1]), sp - 2, SK_WIDE); break;
                case 0x3A: emit_mov(lreg(bc_[pc + 1]), sp - 1, SK_REF); break;
                case 0x3B: case 0x3C: case 0x3D: case 0x3E: emit_mov(lreg(op - 0x3B), sp - 1, SK_INT); break;
                case 0x3F: case 0x40: case 0x41: case 0x42: emit_mov(lreg(op - 0x3F), sp - 2, SK_WIDE); break;
                case 0x43: case 0x44: case 0x45: case 0x46: emit_mov(lreg(op - 0x43), sp - 1, SK_INT); break;
                case 0x47: case 0x48: case 0x49: case 0x4A: emit_mov(lreg(op - 0x47), sp - 2, SK_WIDE); break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: emit_mov(lreg(op - 0x4B), sp - 1, SK_REF); break;

                case 0x4F: case 0x51: emit_binop(0x4B, sp - 1, sp - 3, sp - 2); break;
                case 0x50: case 0x52: emit_binop(0x4C, sp - 2, sp - 4, sp - 3); break;
                case 0x53: emit_binop(0x4D, sp - 1, sp - 3, sp - 2); break;
                case 0x54: emit_binop(0x4F, sp - 1, sp - 3, sp - 2); break;
                case 0x55: emit_binop(0x50, sp - 1, sp - 3, sp - 2); break;
                case 0x56: emit_binop(0x51, sp - 1, sp - 3, sp - 2); break;

                case 0x57: case 0x58: break;
                case 0x59: emit_mov(sp, sp - 1, st.back()); break;
                case 0x5A: {
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2];
                    emit_mov(sp, sp - 1, k1); emit_mov(sp - 1, sp - 2, k2); emit_mov(sp - 2, sp, k1);
                    break;
                }
                case 0x5B: {
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2], k3 = st[st.size() - 3];
                    emit_mov(sp, sp - 1, k1); emit_mov(sp - 1, sp - 2, k2); emit_mov(sp - 2, sp - 3, k3); emit_mov(sp - 3, sp, k1);
                    break;
                }
                case 0x5C: {
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2];
                    if (k1 == SK_WIDE) emit_mov(sp, sp - 2, SK_WIDE);
                    else { emit_mov(sp, sp - 2, k2); emit_mov(sp + 1, sp - 1, k1); }
                    break;
                }
                case 0x5D: {
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2], k3 = st[st.size() - 3];
                    emit_mov(sp + 1, sp - 1, k1); emit_mov(sp, sp - 2, k2); emit_mov(sp - 1, sp - 3, k3);
                    emit_mov(sp - 2, sp + 1, k1); emit_mov(sp - 3, sp, k2);
                    break;
                }
                case 0x5E: {
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2], k3 = st[st.size() - 3], k4 = st[st.size() - 4];
                    emit_mov(sp + 1, sp - 1, k1); emit_mov(sp, sp - 2, k2); emit_mov(sp - 1, sp - 3, k3); emit_mov(sp - 2, sp - 4, k4);
                    emit_mov(sp - 3, sp + 1, k1); emit_mov(sp - 4, sp, k2);
                    break;
                }
                case 0x5F: {
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2];
                    emit_mov(tmp0, sp - 1, k1); emit_mov(sp - 1, sp - 2, k2); emit_mov(sp - 2, tmp0, k1);
                    break;
                }

                case 0x60: emit_binop(0x90, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x64: emit_binop(0x91, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x68: emit_binop(0x92, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x6C: emit_binop(0x93, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x70: emit_binop(0x94, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x7E: emit_binop(0x95, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x80: emit_binop(0x96, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x82: emit_binop(0x97, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x78: emit_binop(0x98, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x7A: emit_binop(0x99, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x7C: emit_binop(0x9A, sp - 2, sp - 2, sp - 1, sp - 1); break;

                case 0x61: emit_binop(0x9B, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x65: emit_binop(0x9C, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x69: emit_binop(0x9D, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x6D: emit_binop(0x9E, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x71: emit_binop(0x9F, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x7F: emit_binop(0xA0, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x81: emit_binop(0xA1, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x83: emit_binop(0xA2, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x79: emit_binop(0xA3, sp - 3, sp - 3, sp - 1, sp - 1); break;
                case 0x7B: emit_binop(0xA4, sp - 3, sp - 3, sp - 1, sp - 1); break;
                case 0x7D: emit_binop(0xA5, sp - 3, sp - 3, sp - 1, sp - 1); break;

                case 0x62: emit_binop(0xA6, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x66: emit_binop(0xA7, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x6A: emit_binop(0xA8, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x6E: emit_binop(0xA9, sp - 2, sp - 2, sp - 1, sp - 1); break;
                case 0x72: emit_binop(0xAA, sp - 2, sp - 2, sp - 1, sp - 1); break;

                case 0x63: emit_binop(0xAB, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x67: emit_binop(0xAC, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x6B: emit_binop(0xAD, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x6F: emit_binop(0xAE, sp - 4, sp - 4, sp - 2, sp - 2); break;
                case 0x73: emit_binop(0xAF, sp - 4, sp - 4, sp - 2, sp - 2); break;

                case 0x74: emit_unop(0x7B, sp - 1, sp - 1, SK_INT, SK_INT); break;
                case 0x75: emit_unop(0x7D, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break;
                case 0x76: emit_unop(0x7F, sp - 1, sp - 1, SK_INT, SK_INT); break;
                case 0x77: emit_unop(0x80, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break;

                case 0x84: {
                    uint16_t lv = lreg(bc_[pc + 1]);
                    int8_t delta = static_cast<int8_t>(bc_[pc + 2]);
                    DexOp d; d.kind = DexOp::BINOP_LIT8; d.opcode = 0xD8; d.dst = lv; d.a = lv; d.imm32 = delta;
                    push_op(std::move(d));
                    break;
                }
                case 0x85: emit_unop(0x81, sp - 1, sp - 1, SK_WIDE, SK_INT); break;
                case 0x86: emit_unop(0x82, sp - 1, sp - 1, SK_INT, SK_INT); break;
                case 0x87: emit_unop(0x83, sp - 1, sp - 1, SK_WIDE, SK_INT); break;
                case 0x88: emit_unop(0x84, sp - 2, sp - 2, SK_INT, SK_WIDE); break;
                case 0x89: emit_unop(0x85, sp - 2, sp - 2, SK_INT, SK_WIDE); break;
                case 0x8A: emit_unop(0x86, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break;
                case 0x8B: emit_unop(0x87, sp - 1, sp - 1, SK_INT, SK_INT); break;
                case 0x8C: emit_unop(0x88, sp - 1, sp - 1, SK_WIDE, SK_INT); break;
                case 0x8D: emit_unop(0x89, sp - 1, sp - 1, SK_WIDE, SK_INT); break;
                case 0x8E: emit_unop(0x8A, sp - 2, sp - 2, SK_INT, SK_WIDE); break;
                case 0x8F: emit_unop(0x8B, sp - 2, sp - 2, SK_WIDE, SK_WIDE); break;
                case 0x90: emit_unop(0x8C, sp - 2, sp - 2, SK_INT, SK_WIDE); break;
                case 0x91: emit_unop(0x8D, sp - 1, sp - 1, SK_INT, SK_INT); break;
                case 0x92: emit_unop(0x8E, sp - 1, sp - 1, SK_INT, SK_INT); break;
                case 0x93: emit_unop(0x8F, sp - 1, sp - 1, SK_INT, SK_INT); break;

                case 0x94: emit_binop(0x31, sp - 4, sp - 4, sp - 2); break;
                case 0x95: emit_binop(0x2D, sp - 2, sp - 2, sp - 1); break;
                case 0x96: emit_binop(0x2E, sp - 2, sp - 2, sp - 1); break;
                case 0x97: emit_binop(0x2F, sp - 4, sp - 4, sp - 2); break;
                case 0x98: emit_binop(0x30, sp - 4, sp - 4, sp - 2); break;

                case 0x99: emit_if(0x38, sp - 1, 0, true, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;
                case 0x9A: emit_if(0x39, sp - 1, 0, true, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;
                case 0xC6: emit_if(0x38, sp - 1, 0, true, SK_REF, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;
                case 0xC7: emit_if(0x39, sp - 1, 0, true, SK_REF, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;
                case 0x9B: emit_if(0x3A, sp - 1, 0, true, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;
                case 0x9C: emit_if(0x3B, sp - 1, 0, true, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;
                case 0x9D: emit_if(0x3C, sp - 1, 0, true, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;
                case 0x9E: emit_if(0x3D, sp - 1, 0, true, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 1); break;

                case 0x9F: emit_if(0x32, sp - 2, sp - 1, false, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;
                case 0xA0: emit_if(0x33, sp - 2, sp - 1, false, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;
                case 0xA5: emit_if(0x32, sp - 2, sp - 1, false, SK_REF, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;
                case 0xA6: emit_if(0x33, sp - 2, sp - 1, false, SK_REF, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;
                case 0xA1: emit_if(0x34, sp - 2, sp - 1, false, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;
                case 0xA2: emit_if(0x35, sp - 2, sp - 1, false, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;
                case 0xA3: emit_if(0x36, sp - 2, sp - 1, false, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;
                case 0xA4: emit_if(0x37, sp - 2, sp - 1, false, SK_INT, size_t(int32_t(pc) + rd_i2(bc_, pc + 1)), sp - 2); break;

                case 0xA7: emit_goto(size_t(int32_t(pc) + rd_i2(bc_, pc + 1))); break;
                case 0xC8: emit_goto(size_t(int32_t(pc) + rd_i4(bc_, pc + 1))); break;

                case 0xAA: {
                    size_t p = (pc + 4) & ~size_t(3);
                    size_t def_pc = size_t(int32_t(pc) + rd_i4(bc_, p));
                    int32_t lo = rd_i4(bc_, p + 4), hi = rd_i4(bc_, p + 8);
                    for (int32_t k = 0; k <= hi - lo; ++k) {
                        size_t tgt = size_t(int32_t(pc) + rd_i4(bc_, p + 12 + k * 4));
                        emit_const32(tmp1, lo + k);
                        emit_if(0x32, sp - 1, tmp1, false, SK_INT, tgt, sp);
                    }
                    emit_goto(def_pc);
                    break;
                }
                case 0xAB: {
                    size_t p = (pc + 4) & ~size_t(3);
                    size_t def_pc = size_t(int32_t(pc) + rd_i4(bc_, p));
                    int32_t np = rd_i4(bc_, p + 4);
                    for (int32_t k = 0; k < np; ++k) {
                        int32_t key = rd_i4(bc_, p + 8 + k * 8);
                        size_t tgt = size_t(int32_t(pc) + rd_i4(bc_, p + 8 + k * 8 + 4));
                        emit_const32(tmp1, key);
                        emit_if(0x32, sp - 1, tmp1, false, SK_INT, tgt, sp);
                    }
                    emit_goto(def_pc);
                    break;
                }

                case 0xB1: emit_ret(0x0E, 0); break;
                case 0xAC: case 0xAE: emit_ret(0x0F, sp - 1); break;
                case 0xAD: case 0xAF: emit_ret(0x10, sp - 2); break;
                case 0xB0: emit_ret(0x11, sp - 1); break;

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
                    emit_raw2_patch(uint16_t(dop) | (reg << 8), {DexIdPatch::FIELD, 1, false, class_to_descriptor(o), n, d});
                    break;
                }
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
                        emit_raw2_patch(uint16_t(dop) | (val_r << 8) | (obj_r << 12), {DexIdPatch::FIELD, 1, false, class_to_descriptor(o), n, d});
                    } else {
                        emit_mov(tmp1, obj_r, SK_REF);
                        if (is_put) emit_mov(tmp0, val_r, desc_slot_kind(d));
                        emit_raw2_patch(uint16_t(dop) | (tmp0 << 8) | (tmp1 << 12), {DexIdPatch::FIELD, 1, false, class_to_descriptor(o), n, d});
                        if (!is_put) emit_mov(val_r, tmp0, desc_slot_kind(d));
                    }
                    break;
                }
                case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                    std::string o, n, d; cls_.cp_member(rd_u2(bc_, pc + 1), o, n, d);
                    auto mp = parse_method_param_descs(d);
                    uint16_t nargs = (op == 0xB8) ? 0 : 1;
                    for (const auto& pd : mp) nargs += is_wide_desc(pd) ? 2 : 1;
                    if (nargs > max_outs) max_outs = nargs;
                    uint16_t first_reg = sp - nargs;

                    uint8_t base_op = 0x6E; // invoke-virtual (short 35c)
                    if (op == 0xB8) base_op = 0x71; // invoke-static
                    else if (op == 0xB9) base_op = 0x72; // invoke-interface
                    else if (op == 0xB7) base_op = (n == "<init>" || o == cls_.name) ? 0x70 : 0x6F;

                    DexOp inv;
                    inv.kind = DexOp::INVOKE;
                    inv.opcode = base_op; // +6 for /range!
                    inv.invoke_nargs = nargs;
                    inv.invoke_first_reg = first_reg;
                    bool can_short = (nargs <= 5) && (nargs == 0 || (first_reg + nargs - 1) < 16);
                    inv.use_short_invoke = can_short;
                    if (can_short) {
                        for (uint16_t k = 0; k < nargs; ++k) inv.invoke_regs[k] = first_reg + k;
                    }
                    inv.has_patch = true;
                    inv.patch = {DexIdPatch::METHOD, 1, false, class_to_descriptor(o), n, d};
                    push_op(std::move(inv));

                    std::string ret = parse_method_return_desc(d);
                    if (ret != "V") {
                        uint8_t mop = is_wide_desc(ret) ? 0x0B : (is_ref_desc(ret) ? 0x0C : 0x0A);
                        emit_raw1(uint16_t(mop) | (first_reg << 8));
                    }
                    break;
                }
                case 0xBB: {
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    emit_raw2_patch(0x0022 | (sp << 8), {DexIdPatch::TYPE, 1, false, class_to_descriptor(cname), "", ""});
                    break;
                }
                case 0xBC: case 0xBD: {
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
                        emit_raw2_patch(0x0023 | (r << 8) | (r << 12), {DexIdPatch::TYPE, 1, false, adesc, "", ""});
                    } else {
                        emit_mov(tmp0, r, SK_INT);
                        emit_raw2_patch(0x0023 | (tmp1 << 8) | (tmp0 << 12), {DexIdPatch::TYPE, 1, false, adesc, "", ""});
                        emit_mov(r, tmp1, SK_REF);
                    }
                    break;
                }
                case 0xBE: emit_unop(0x21, sp - 1, sp - 1, SK_INT, SK_REF); break;
                case 0xBF: emit_raw1(0x0027 | ((sp - 1) << 8)); break;
                case 0xC0: {
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    emit_raw2_patch(0x001F | ((sp - 1) << 8), {DexIdPatch::TYPE, 1, false, class_to_descriptor(cname), "", ""});
                    break;
                }
                case 0xC1: {
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    uint16_t r = sp - 1;
                    if (r < 16) {
                        emit_raw2_patch(0x0020 | (r << 8) | (r << 12), {DexIdPatch::TYPE, 1, false, class_to_descriptor(cname), "", ""});
                    } else {
                        emit_mov(tmp0, r, SK_REF);
                        emit_raw2_patch(0x0020 | (tmp1 << 8) | (tmp0 << 12), {DexIdPatch::TYPE, 1, false, class_to_descriptor(cname), "", ""});
                        emit_mov(r, tmp1, SK_INT);
                    }
                    break;
                }
                case 0xC2: case 0xC3: {
                    uint8_t dop = (op == 0xC2) ? 0x1D : 0x1E;
                    uint16_t r = sp - 1;
                    if (r <= 255) {
                        DexOp d; d.kind = DexOp::RAW; d.raw_len = 1;
                        d.raw_u[0] = uint16_t(dop) | (r << 8);
                        d.sp_after = r; push_op(std::move(d));
                    } else {
                        emit_mov(tmp0, r, SK_REF);
                        DexOp d; d.kind = DexOp::RAW; d.raw_len = 1;
                        d.raw_u[0] = uint16_t(dop) | (tmp0 << 8);
                        d.sp_after = 0xFFFF; push_op(std::move(d));
                    }
                    break;
                }
                case 0xC4: {
                    uint8_t sub = bc_[pc + 1];
                    uint16_t lv = lreg(rd_u2(bc_, pc + 2));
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
                    emit_raw1(0x0000);
                    break;
            }
            pc += len;
        }

        // 4. Fast basic-block peephole optimization pass!
        //    Only fuses temporary stack registers (r >= stack_base && r < param_base) within a basic block!
        auto is_temp_stack = [&](uint16_t r) { return r >= stack_base && r < stack_base + stack_sz; };

        auto kill_preserving_boundary = [&](size_t idx, size_t next_idx) {
            if (ops[idx].block_start) {
                ops[next_idx].block_start = true;
                ops[next_idx].jvm_pc = ops[idx].jvm_pc;
            }
            ops[idx].kind = DexOp::DEAD;
        };

        // Pass 4a: Literal fusion (`CONST32 vC, k` + `BINOP vD, vA, vC` -> `BINOP_LIT8`)
        for (size_t i = 0; i + 1 < ops.size(); ++i) {
            if (ops[i].kind != DexOp::CONST32 || ops[i + 1].kind != DexOp::BINOP || ops[i + 1].block_start) continue;
            uint16_t vc = ops[i].dst;
            int32_t k = ops[i].imm32;
            auto& b = ops[i + 1];
            if (!is_temp_stack(vc) || b.sp_after > vc || b.b != vc || b.a == vc || b.dst > 255 || b.a > 255) continue;
            uint8_t lit_op = 0;
            int64_t lit_val = k;
            switch (b.opcode) {
                case 0x90: lit_op = 0xD8; break; // add-int/lit8
                case 0x91: lit_op = 0xD8; lit_val = -int64_t(k); break; // sub-int k -> add-int/lit8 -k
                case 0x92: lit_op = 0xDA; break; // mul-int/lit8
                case 0x93: lit_op = 0xDB; break; // div-int/lit8
                case 0x94: lit_op = 0xDC; break; // rem-int/lit8
                case 0x95: lit_op = 0xDD; break; // and-int/lit8
                case 0x96: lit_op = 0xDE; break; // or-int/lit8
                case 0x97: lit_op = 0xDF; break; // xor-int/lit8
                case 0x98: lit_op = 0xE0; break; // shl-int/lit8
                case 0x99: lit_op = 0xE1; break; // shr-int/lit8
                case 0x9A: lit_op = 0xE2; break; // ushr-int/lit8
                default: break;
            }
            if (lit_op != 0 && lit_val >= -128 && lit_val <= 127) {
                b.kind = DexOp::BINOP_LIT8;
                b.opcode = lit_op;
                b.imm32 = int32_t(lit_val);
                kill_preserving_boundary(i, i + 1);
            }
        }

        // Pass 4b: Forward dead stack `MOV vS, vSrc` into immediate consumer (2 iterations catches stacked moves)
        for (int iter = 0; iter < 2; ++iter) {
            for (size_t i = 0; i + 1 < ops.size(); ++i) {
                if (ops[i].kind != DexOp::MOV || ops[i].sk == SK_WIDE) continue;
                uint16_t vs = ops[i].dst;
                uint16_t vsrc = ops[i].a;
                if (!is_temp_stack(vs)) continue;

                // Find next non-DEAD op in same basic block
                size_t j = i + 1;
                while (j < ops.size() && ops[j].kind == DexOp::DEAD) ++j;
                if (j >= ops.size() || ops[j].block_start) continue;

                auto& nxt = ops[j];
                // Direct consumer patterns where vs is guaranteed dead after nxt
                // (popped per sp_after, or overwritten as nxt.dst). Checking sp_after
                // prevents killing the live bottom slot of `dup; ifnull` / `dup; invoke`!
                if (nxt.kind == DexOp::RET && (nxt.opcode == 0x0F || nxt.opcode == 0x11) && nxt.a == vs && vsrc <= 255) {
                    nxt.a = vsrc;
                    kill_preserving_boundary(i, j);
                } else if (nxt.kind == DexOp::IF_COND && nxt.is_z && nxt.a == vs && nxt.sp_after <= vs && vsrc <= 255) {
                    nxt.a = vsrc;
                    kill_preserving_boundary(i, j);
                } else if (nxt.kind == DexOp::IF_COND && !nxt.is_z && nxt.sp_after <= vs && vsrc < 16) {
                    if (nxt.a == vs && nxt.b != vs && nxt.b < 16) { nxt.a = vsrc; kill_preserving_boundary(i, j); }
                    else if (nxt.b == vs && nxt.a != vs && nxt.a < 16) { nxt.b = vsrc; kill_preserving_boundary(i, j); }
                } else if (nxt.kind == DexOp::BINOP_LIT8 && nxt.a == vs && (nxt.sp_after <= vs || nxt.dst == vs) && vsrc <= 255) {
                    nxt.a = vsrc;
                    kill_preserving_boundary(i, j);
                } else if (nxt.kind == DexOp::BINOP && (nxt.sp_after <= vs || nxt.dst == vs) && vsrc <= 255) {
                    if (nxt.a == vs && nxt.b != vs) { nxt.a = vsrc; kill_preserving_boundary(i, j); }
                    else if (nxt.b == vs && nxt.a != vs) { nxt.b = vsrc; kill_preserving_boundary(i, j); }
                } else if (nxt.kind == DexOp::RAW && nxt.raw_len == 1 && ops[i].sk == SK_REF &&
                           ((nxt.raw_u[0] & 0xFF) == 0x1D || (nxt.raw_u[0] & 0xFF) == 0x1E) &&
                           ((nxt.raw_u[0] >> 8) == vs) && nxt.sp_after <= vs && vsrc <= 255) {
                    // Forward local lock register into monitor-enter/monitor-exit so ART lock
                    // verification tracks the real local instead of an immediately clobbered stack slot.
                    nxt.raw_u[0] = uint16_t((nxt.raw_u[0] & 0x00FF) | (vsrc << 8));
                    kill_preserving_boundary(i, j);
                } else if (nxt.kind == DexOp::INVOKE && nxt.use_short_invoke && nxt.invoke_nargs == 1 &&
                           nxt.invoke_regs[0] == vs && vs >= nxt.invoke_first_reg && vsrc < 16) {
                    nxt.invoke_regs[0] = vsrc;
                    kill_preserving_boundary(i, j);
                } else if (nxt.kind == DexOp::CONST32 && nxt.dst != vs && nxt.dst != vsrc) {
                    // 2-op lookahead: `MOV vS, vSrc; CONST32 vC, k; IF_COND vS, vC`!
                    size_t k = j + 1;
                    while (k < ops.size() && ops[k].kind == DexOp::DEAD) ++k;
                    if (k < ops.size() && !ops[k].block_start && ops[k].kind == DexOp::IF_COND &&
                        !ops[k].is_z && ops[k].sp_after <= vs && ops[k].a == vs && ops[k].b == nxt.dst &&
                        vsrc < 16 && nxt.dst < 16) {
                        ops[k].a = vsrc;
                        kill_preserving_boundary(i, j);
                    }
                }
            }
        }

        // Pass 4c: Multi-arg short INVOKE trailing MOV forwarding (eliminates redundant move-object pairs before invoke)
        for (size_t i = 0; i < ops.size(); ++i) {
            if (ops[i].kind != DexOp::INVOKE || !ops[i].use_short_invoke || ops[i].invoke_nargs == 0) continue;
            auto& inv = ops[i];
            if (inv.block_start) continue;
            // Scan backwards through contiguous MOVs right before `inv` in the same basic block
            std::vector<uint16_t> clobbered;
            for (size_t k = i; k > 0; --k) {
                size_t prev = k - 1;
                if (ops[prev].kind == DexOp::DEAD) continue;
                if (ops[prev].kind != DexOp::MOV || ops[prev].sk == SK_WIDE) break;
                uint16_t vs = ops[prev].dst;
                uint16_t vsrc = ops[prev].a;
                if (!is_temp_stack(vs) || vsrc >= 16) break;
                bool src_clobbered = false;
                for (uint16_t c : clobbered) if (c == vsrc || c == vs) src_clobbered = true;
                if (src_clobbered) break;
                // Find matching arg slot in inv (must match exactly once and be >= invoke_first_reg)
                int match_slot = -1;
                int matches = 0;
                for (uint16_t m = 0; m < inv.invoke_nargs; ++m) {
                    if (inv.invoke_regs[m] == vs) { match_slot = int(m); ++matches; }
                }
                if (matches == 1 && vs >= inv.invoke_first_reg) {
                    inv.invoke_regs[match_slot] = vsrc;
                    // Find next live op after prev to preserve block boundary
                    size_t nxt_live = prev + 1;
                    while (nxt_live < i && ops[nxt_live].kind == DexOp::DEAD) ++nxt_live;
                    kill_preserving_boundary(prev, nxt_live);
                    clobbered.push_back(vs);
                    if (ops[prev].block_start) break;
                } else {
                    break;
                }
            }
        }

        // Remove DEAD ops while preserving jvm_pc mapping
        std::vector<DexOp> live;
        live.reserve(ops.size());
        for (auto& d : ops) {
            if (d.kind != DexOp::DEAD) live.push_back(std::move(d));
        }

        // 5. Compute instruction sizes & relax branches to fixpoint!
        auto fixed_units = [&](const DexOp& d) -> uint16_t {
            switch (d.kind) {
                case DexOp::RAW: return d.raw_len;
                case DexOp::MOV:
                    if (d.dst < 16 && d.a < 16) return 1;
                    if (d.dst <= 255) return 2;
                    return 3;
                case DexOp::CONST32:
                    if (d.dst < 16 && d.imm32 >= -8 && d.imm32 <= 7) return 1;
                    if (d.imm32 >= -32768 && d.imm32 <= 32767) return 2;
                    if ((uint32_t(d.imm32) & 0xFFFFU) == 0) return 2;
                    return 3;
                case DexOp::CONST64:
                    if (d.imm64 >= -32768 && d.imm64 <= 32767) return 2;
                    if ((uint64_t(d.imm64) & 0xFFFFFFFFFFFFULL) == 0) return 2;
                    if (d.imm64 >= std::numeric_limits<int32_t>::min() && d.imm64 <= std::numeric_limits<int32_t>::max()) return 3;
                    return 5;
                case DexOp::BINOP:
                    return (d.dst == d.a && d.dst < 16 && d.b < 16) ? 1 : 2;
                case DexOp::BINOP_LIT8: return 2;
                case DexOp::INVOKE: return 3;
                case DexOp::RET: return 1;
                case DexOp::GOTO: return d.branch_units;
                case DexOp::IF_COND: return d.branch_units;
                default: return 0;
            }
        };

        auto mov_units = [&](uint16_t dst, uint16_t src) -> uint8_t {
            if (dst == src) return 0;
            if (dst < 16 && src < 16) return 1;
            if (dst <= 255) return 2;
            return 3;
        };

        // Initial optimistic branch sizes
        for (auto& d : live) {
            if (d.kind == DexOp::GOTO) d.branch_units = 1;
            else if (d.kind == DexOp::IF_COND) {
                if (d.is_z || (d.a < 16 && d.b < 16)) d.branch_units = 2;
                else {
                    // Copy operands into dedicated low scratch v0, v1 with inverted branch + goto/32
                    d.branch_units = uint8_t(mov_units(0, d.a) + mov_units(1, d.b) + 2 + 3);
                }
            }
        }

        std::unordered_map<size_t, uint32_t> pc_to_dex;
        std::vector<uint32_t> op_off(live.size(), 0);
        uint32_t total_units = 0;

        for (int pass = 0; pass < 6; ++pass) {
            pc_to_dex.clear();
            uint32_t cur = 0;
            for (size_t i = 0; i < live.size(); ++i) {
                op_off[i] = cur;
                if (live[i].jvm_pc != std::numeric_limits<size_t>::max() &&
                    pc_to_dex.find(live[i].jvm_pc) == pc_to_dex.end()) {
                    pc_to_dex[live[i].jvm_pc] = cur;
                }
                cur += fixed_units(live[i]);
            }
            total_units = cur;
            pc_to_dex[bc_.size()] = total_units;
            // Fill any JVM PC that emitted 0 ops (e.g. nop/pop) with next emitted op's offset
            uint32_t next_off = total_units;
            for (size_t pc = bc_.size(); ; --pc) {
                auto it = pc_to_dex.find(pc);
                if (it != pc_to_dex.end()) next_off = it->second;
                else pc_to_dex[pc] = next_off;
                if (pc == 0) break;
            }

            bool changed = false;
            for (size_t i = 0; i < live.size(); ++i) {
                auto& d = live[i];
                if (d.kind == DexOp::GOTO) {
                    int32_t rel = int32_t(pc_to_dex[d.target_pc]) - int32_t(op_off[i]);
                    uint8_t need = 3;
                    if (rel != 0 && rel >= -128 && rel <= 127) need = 1;
                    else if (rel != 0 && rel >= -32768 && rel <= 32767) need = 2;
                    if (need > d.branch_units) { d.branch_units = need; changed = true; }
                } else if (d.kind == DexOp::IF_COND && (d.is_z || (d.a < 16 && d.b < 16))) {
                    int32_t rel = int32_t(pc_to_dex[d.target_pc]) - int32_t(op_off[i]);
                    uint8_t need = (rel >= -32768 && rel <= 32767) ? 2 : 5;
                    if (need > d.branch_units) { d.branch_units = need; changed = true; }
                }
            }
            if (!changed) break;
        }

        // 6. Encode final Dalvik 16-bit code units
        std::vector<uint16_t> insns;
        insns.reserve(total_units);
        std::vector<DexIdPatch> patches;

        auto e1 = [&](uint16_t a) { insns.push_back(a); };
        auto e2 = [&](uint16_t a, uint16_t b) { insns.push_back(a); insns.push_back(b); };
        auto e3 = [&](uint16_t a, uint16_t b, uint16_t c) { insns.push_back(a); insns.push_back(b); insns.push_back(c); };
        auto enc_mov = [&](uint16_t dst, uint16_t src, SlotKind k) {
            if (dst == src) return;
            if (dst < 16 && src < 16) {
                uint8_t op = (k == SK_WIDE) ? 0x04 : ((k == SK_REF) ? 0x07 : 0x01);
                e1(uint16_t(op) | (dst << 8) | (src << 12));
            } else if (dst <= 255) {
                uint8_t op = (k == SK_WIDE) ? 0x05 : ((k == SK_REF) ? 0x08 : 0x02);
                e2(uint16_t(op) | (dst << 8), src);
            } else {
                uint8_t op = (k == SK_WIDE) ? 0x06 : ((k == SK_REF) ? 0x09 : 0x03);
                e3(op, dst, src);
            }
        };

        for (size_t i = 0; i < live.size(); ++i) {
            const auto& d = live[i];
            size_t start_u = insns.size();
            switch (d.kind) {
                case DexOp::RAW:
                    if (d.has_patch) {
                        DexIdPatch p = d.patch;
                        p.insn_unit_index = start_u + p.insn_unit_index;
                        patches.push_back(std::move(p));
                    }
                    for (uint16_t k = 0; k < d.raw_len; ++k) e1(d.raw_u[k]);
                    break;
                case DexOp::MOV:
                    enc_mov(d.dst, d.a, d.sk);
                    break;
                case DexOp::CONST32:
                    if (d.dst < 16 && d.imm32 >= -8 && d.imm32 <= 7) {
                        e1(0x0012 | (d.dst << 8) | ((uint16_t(d.imm32) & 0xF) << 12)); // const/4
                    } else if (d.imm32 >= -32768 && d.imm32 <= 32767) {
                        e2(0x0013 | (d.dst << 8), uint16_t(int16_t(d.imm32))); // const/16
                    } else if ((uint32_t(d.imm32) & 0xFFFFU) == 0) {
                        e2(0x0015 | (d.dst << 8), uint16_t(uint32_t(d.imm32) >> 16)); // const/high16
                    } else {
                        e3(0x0014 | (d.dst << 8), uint16_t(uint32_t(d.imm32) & 0xFFFF), uint16_t((uint32_t(d.imm32) >> 16) & 0xFFFF));
                    }
                    break;
                case DexOp::CONST64: {
                    uint64_t u = static_cast<uint64_t>(d.imm64);
                    if (d.imm64 >= -32768 && d.imm64 <= 32767) {
                        e2(0x0016 | (d.dst << 8), uint16_t(int16_t(d.imm64))); // const-wide/16
                    } else if ((u & 0xFFFFFFFFFFFFULL) == 0) {
                        e2(0x0019 | (d.dst << 8), uint16_t(u >> 48)); // const-wide/high16
                    } else if (d.imm64 >= std::numeric_limits<int32_t>::min() && d.imm64 <= std::numeric_limits<int32_t>::max()) {
                        uint32_t u32 = uint32_t(int32_t(d.imm64));
                        e3(0x0017 | (d.dst << 8), uint16_t(u32 & 0xFFFF), uint16_t((u32 >> 16) & 0xFFFF)); // const-wide/32
                    } else {
                        e1(0x0018 | (d.dst << 8));
                        e2(uint16_t(u & 0xFFFF), uint16_t((u >> 16) & 0xFFFF));
                        e2(uint16_t((u >> 32) & 0xFFFF), uint16_t((u >> 48) & 0xFFFF));
                    }
                    break;
                }
                case DexOp::BINOP:
                    if (d.dst == d.a && d.dst < 16 && d.b < 16) {
                        e1(uint16_t(d.opcode + 0x20) | (d.dst << 8) | (d.b << 12)); // op/2addr
                    } else {
                        e2(uint16_t(d.opcode) | (d.dst << 8), uint16_t(d.a) | (d.b << 8));
                    }
                    break;
                case DexOp::BINOP_LIT8:
                    e2(uint16_t(d.opcode) | (d.dst << 8), uint16_t(d.a) | (uint16_t(uint8_t(int8_t(d.imm32))) << 8));
                    break;
                case DexOp::INVOKE: {
                    DexIdPatch p = d.patch;
                    p.insn_unit_index = start_u + 1;
                    patches.push_back(std::move(p));
                    if (d.use_short_invoke) {
                        uint16_t n = d.invoke_nargs;
                        uint16_t g = (n == 5) ? d.invoke_regs[4] : 0;
                        uint16_t u0 = uint16_t(d.opcode) | (g << 8) | (n << 12);
                        uint16_t u2 = (n > 0 ? d.invoke_regs[0] : 0) |
                                      ((n > 1 ? d.invoke_regs[1] : 0) << 4) |
                                      ((n > 2 ? d.invoke_regs[2] : 0) << 8) |
                                      ((n > 3 ? d.invoke_regs[3] : 0) << 12);
                        e3(u0, 0, u2);
                    } else {
                        e3(uint16_t(d.opcode + 6) | (d.invoke_nargs << 8), 0, d.invoke_first_reg);
                    }
                    break;
                }
                case DexOp::RET:
                    if (d.opcode == 0x0E) e1(0x000E);
                    else e1(uint16_t(d.opcode) | (d.a << 8));
                    break;
                case DexOp::GOTO: {
                    int32_t rel = int32_t(pc_to_dex[d.target_pc]) - int32_t(start_u);
                    if (d.branch_units == 1) {
                        e1(0x0028 | (uint16_t(uint8_t(int8_t(rel))) << 8));
                    } else if (d.branch_units == 2) {
                        e2(0x0029, uint16_t(int16_t(rel)));
                    } else {
                        e3(0x002A, uint16_t(uint32_t(rel) & 0xFFFF), uint16_t((uint32_t(rel) >> 16) & 0xFFFF));
                    }
                    break;
                }
                case DexOp::IF_COND: {
                    int32_t tgt = int32_t(pc_to_dex[d.target_pc]);
                    if (d.is_z) {
                        if (d.branch_units == 2) {
                            e2(uint16_t(d.opcode) | (d.a << 8), uint16_t(int16_t(tgt - int32_t(start_u))));
                        } else {
                            e2(uint16_t(d.opcode ^ 1) | (d.a << 8), 5);
                            int32_t rel = tgt - int32_t(insns.size());
                            e3(0x002A, uint16_t(uint32_t(rel) & 0xFFFF), uint16_t((uint32_t(rel) >> 16) & 0xFFFF));
                        }
                    } else if (d.a < 16 && d.b < 16) {
                        if (d.branch_units == 2) {
                            e2(uint16_t(d.opcode) | (d.a << 8) | (d.b << 12), uint16_t(int16_t(tgt - int32_t(start_u))));
                        } else {
                            e2(uint16_t(d.opcode ^ 1) | (d.a << 8) | (d.b << 12), 5);
                            int32_t rel = tgt - int32_t(insns.size());
                            e3(0x002A, uint16_t(uint32_t(rel) & 0xFFFF), uint16_t((uint32_t(rel) >> 16) & 0xFFFF));
                        }
                    } else {
                        if (d.b == 0) {
                            enc_mov(1, d.b, d.sk);
                            enc_mov(0, d.a, d.sk);
                        } else {
                            enc_mov(0, d.a, d.sk);
                            enc_mov(1, d.b, d.sk);
                        }
                        e2(uint16_t(d.opcode ^ 1) | (0 << 8) | (1 << 12), 5);
                        int32_t rel = tgt - int32_t(insns.size());
                        e3(0x002A, uint16_t(uint32_t(rel) & 0xFFFF), uint16_t((uint32_t(rel) >> 16) & 0xFFFF));
                    }
                    break;
                }
                default: break;
            }
        }

        // 7. Disjoint DEX exception ranges
        struct DexExRange { uint32_t s, e, h; std::string type; };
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
                        if (!ti.has_catch_all) { ti.has_catch_all = true; ti.catch_all_addr = rx.h; }
                        break;
                    } else {
                        bool dup = false;
                        for (const auto& c : ti.catches) if (c.type_desc == rx.type) dup = true;
                        if (!dup) ti.catches.push_back({rx.type, rx.h});
                    }
                }
            }
            if (!ti.catches.empty() || ti.has_catch_all) out_code.tries.push_back(std::move(ti));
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
        cb.def.annotations = pc.annotations;
        for (const auto& inf : pc.interfaces) cb.def.interface_descs.push_back(class_to_descriptor(inf));

        for (const auto& f : pc.fields) {
            DexFieldDef df{f.access_flags, f.name, f.descriptor, f.const_value, f.annotations};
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
            dm.annotations = m.annotations;
            dm.param_annotations = m.param_annotations;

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
