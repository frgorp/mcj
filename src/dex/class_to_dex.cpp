#include "dex/class_to_dex.h"
#include "dex/dex_cache.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>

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
    // Populated only when the method contains `baload` (0x33) or `bastore` (0x54):
    // array bracket depth of `boolean[]` (0 = not bool array, 1 = [Z, 2 = [[Z, ...).
    std::vector<uint8_t> zarr;
    std::vector<uint8_t> local_zarr;
};

static uint8_t bool_arr_depth(std::string_view d) {
    size_t n = 0;
    while (n < d.size() && d[n] == '[') ++n;
    if (n > 0 && n + 1 == d.size() && d[n] == 'Z') return uint8_t(std::min<size_t>(n, 255));
    return 0;
}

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

// Lightweight Dalvik emitter for synthetic lambda classes and private-method accessor bridges.
// Uses a fixed non-overlapping frame: v0..v3 low scratch, v4..v(4+arg_slots-1) contiguous call
// buffer, p0..p(ins-1) incoming parameters. Never requires branch relaxation.
struct MiniDexEmitter {
    uint16_t ins = 0;
    uint16_t arg_base = 4;
    uint16_t max_arg_slots = 0;
    uint16_t max_outs = 0;
    std::vector<uint16_t> insns;
    std::vector<DexIdPatch> patches;

    uint16_t total_regs() const { return uint16_t(arg_base + max_arg_slots + ins); }
    uint16_t param_base() const { return uint16_t(arg_base + max_arg_slots); }

    void e1(uint16_t a) { insns.push_back(a); }
    void e2(uint16_t a, uint16_t b) { insns.push_back(a); insns.push_back(b); }
    void e3(uint16_t a, uint16_t b, uint16_t c) { insns.push_back(a); insns.push_back(b); insns.push_back(c); }

    void mov(uint16_t dst, uint16_t src, SlotKind k) {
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
    }

    void new_instance(uint16_t dst, const std::string& desc) {
        uint16_t r = (dst <= 255) ? dst : 0;
        patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, desc, "", ""});
        e2(uint16_t(0x0022) | (r << 8), 0);
        if (r != dst) mov(dst, r, SK_REF);
    }

    void check_cast(uint16_t reg, const std::string& desc) {
        uint16_t r = (reg <= 255) ? reg : 0;
        if (r != reg) mov(r, reg, SK_REF);
        patches.push_back({DexIdPatch::TYPE, insns.size() + 1, false, desc, "", ""});
        e2(uint16_t(0x001F) | (r << 8), 0);
        if (r != reg) mov(reg, r, SK_REF);
    }

    void iget(uint16_t dst, uint16_t obj, const std::string& owner, const std::string& name, const std::string& fdesc) {
        uint8_t dop = 0x52;
        if (is_wide_desc(fdesc)) dop += 1;
        else if (is_ref_desc(fdesc)) dop += 2;
        else if (fdesc == "Z") dop += 3;
        else if (fdesc == "B") dop += 4;
        else if (fdesc == "C") dop += 5;
        else if (fdesc == "S") dop += 6;
        uint16_t rd = (dst < 16) ? dst : 0;
        uint16_t ro = (obj < 16) ? obj : 2;
        if (ro != obj) mov(ro, obj, SK_REF);
        patches.push_back({DexIdPatch::FIELD, insns.size() + 1, false, owner, name, fdesc});
        e2(uint16_t(dop) | (rd << 8) | (ro << 12), 0);
        if (rd != dst) mov(dst, rd, desc_slot_kind(fdesc));
    }

    void iput(uint16_t val, uint16_t obj, const std::string& owner, const std::string& name, const std::string& fdesc) {
        uint8_t dop = 0x59;
        if (is_wide_desc(fdesc)) dop += 1;
        else if (is_ref_desc(fdesc)) dop += 2;
        else if (fdesc == "Z") dop += 3;
        else if (fdesc == "B") dop += 4;
        else if (fdesc == "C") dop += 5;
        else if (fdesc == "S") dop += 6;
        uint16_t rv = (val < 16) ? val : 0;
        uint16_t ro = (obj < 16) ? obj : 2;
        if (ro != obj) mov(ro, obj, SK_REF);
        if (rv != val) mov(rv, val, desc_slot_kind(fdesc));
        patches.push_back({DexIdPatch::FIELD, insns.size() + 1, false, owner, name, fdesc});
        e2(uint16_t(dop) | (rv << 8) | (ro << 12), 0);
    }

    void sput_object(uint16_t val, const std::string& owner, const std::string& name, const std::string& fdesc) {
        uint16_t rv = (val <= 255) ? val : 0;
        if (rv != val) mov(rv, val, SK_REF);
        patches.push_back({DexIdPatch::FIELD, insns.size() + 1, false, owner, name, fdesc});
        e2(uint16_t(0x0069) | (rv << 8), 0);
    }

    // base_op: 0x6E virtual, 0x6F super, 0x70 direct, 0x71 static, 0x72 interface
    void invoke_range(uint8_t base_op, uint16_t first_reg, uint16_t nargs,
                      const std::string& owner, const std::string& name, const std::string& mdesc) {
        if (nargs > max_outs) max_outs = nargs;
        patches.push_back({DexIdPatch::METHOD, insns.size() + 1, false, owner, name, mdesc});
        if (nargs == 0) {
            e3(uint16_t(base_op), 0, 0);
        } else {
            e3(uint16_t(base_op + 6) | (nargs << 8), 0, first_reg);
        }
    }

    void move_result(uint16_t dst, const std::string& ret_desc) {
        if (ret_desc == "V") return;
        SlotKind sk = desc_slot_kind(ret_desc);
        uint8_t mop = (sk == SK_WIDE) ? 0x0B : ((sk == SK_REF) ? 0x0C : 0x0A);
        uint16_t r = (dst <= 255) ? dst : 0;
        e1(uint16_t(mop) | (r << 8));
        if (r != dst) mov(dst, r, sk);
    }

    void ret_val(uint16_t reg, const std::string& ret_desc) {
        if (ret_desc == "V") { e1(0x000E); return; }
        SlotKind sk = desc_slot_kind(ret_desc);
        uint8_t rop = (sk == SK_WIDE) ? 0x10 : ((sk == SK_REF) ? 0x11 : 0x0F);
        uint16_t r = (reg <= 255) ? reg : 0;
        if (r != reg) mov(r, reg, sk);
        e1(uint16_t(rop) | (r << 8));
    }

    static bool is_prim(const std::string& d) {
        return d.size() == 1 && d[0] != 'V';
    }
    static const char* box_class_desc(char p) {
        switch (p) {
            case 'Z': return "Ljava/lang/Boolean;";
            case 'B': return "Ljava/lang/Byte;";
            case 'C': return "Ljava/lang/Character;";
            case 'S': return "Ljava/lang/Short;";
            case 'I': return "Ljava/lang/Integer;";
            case 'J': return "Ljava/lang/Long;";
            case 'F': return "Ljava/lang/Float;";
            case 'D': return "Ljava/lang/Double;";
            default: return nullptr;
        }
    }
    static char unbox_prim_char(const std::string& box_desc) {
        if (box_desc == "Ljava/lang/Boolean;") return 'Z';
        if (box_desc == "Ljava/lang/Byte;") return 'B';
        if (box_desc == "Ljava/lang/Character;") return 'C';
        if (box_desc == "Ljava/lang/Short;") return 'S';
        if (box_desc == "Ljava/lang/Integer;") return 'I';
        if (box_desc == "Ljava/lang/Long;") return 'J';
        if (box_desc == "Ljava/lang/Float;") return 'F';
        if (box_desc == "Ljava/lang/Double;") return 'D';
        return 0;
    }
    static const char* unbox_method_name(char p) {
        switch (p) {
            case 'Z': return "booleanValue";
            case 'B': return "byteValue";
            case 'C': return "charValue";
            case 'S': return "shortValue";
            case 'I': return "intValue";
            case 'J': return "longValue";
            case 'F': return "floatValue";
            case 'D': return "doubleValue";
            default: return nullptr;
        }
    }

    // Adapt value currently in v0 (or v0:v1 if wide) from `src` to `dst`, leaving result in v0 (or v0:v1).
    void adapt_v0(const std::string& src, const std::string& dst) {
        if (src == dst || dst.empty() || src.empty()) return;
        bool sp = is_prim(src), dp = is_prim(dst);
        if (sp && dp) {
            char a = src[0], b = dst[0];
            bool a_int = (a == 'B' || a == 'S' || a == 'C' || a == 'I');
            bool b_int = (b == 'B' || b == 'S' || b == 'C' || b == 'I');
            if (a_int && b_int) return;
            if (a_int && b == 'J') e1(0x0081); // int-to-long v0, v0
            else if (a_int && b == 'F') e1(0x0082);
            else if (a_int && b == 'D') e1(0x0083);
            else if (a == 'J' && b == 'F') e1(0x0085);
            else if (a == 'J' && b == 'D') e1(0x0086);
            else if (a == 'F' && b == 'D') e1(0x008C);
            return;
        }
        if (sp && !dp) {
            const char* bc = box_class_desc(src[0]);
            if (!bc) return;
            std::string mdesc = "(" + src + ")" + bc;
            invoke_range(0x71, 0, is_wide_desc(src) ? 2 : 1, bc, "valueOf", mdesc);
            move_result(0, bc);
            if (dst != bc && dst != "Ljava/lang/Object;") check_cast(0, dst);
            return;
        }
        if (!sp && dp) {
            char bc = unbox_prim_char(src);
            char target = dst[0];
            char use_p = bc ? bc : target;
            const char* bdesc = box_class_desc(use_p);
            const char* um = unbox_method_name(use_p);
            if (!bdesc || !um) return;
            if (src != bdesc) check_cast(0, bdesc);
            std::string mdesc = std::string("()") + use_p;
            invoke_range(0x6E, 0, 1, bdesc, um, mdesc);
            std::string pd(1, use_p);
            move_result(0, pd);
            if (use_p != target) adapt_v0(pd, dst);
            return;
        }
        // ref -> ref
        if (dst != "Ljava/lang/Object;") check_cast(0, dst);
    }

    DexCode finish_code() {
        DexCode c;
        c.registers_size = total_regs();
        c.ins_size = ins;
        c.outs_size = max_outs;
        c.insns = std::move(insns);
        return c;
    }
};

struct ClassIndyContext {
    struct BridgeKey {
        uint8_t ref_kind;
        std::string owner;
        std::string name;
        std::string desc;
        bool operator==(const BridgeKey& o) const = default;
    };
    struct BridgeKeyHash {
        size_t operator()(const BridgeKey& k) const {
            size_t h = fnv1a_64(k.owner) ^ (fnv1a_64(k.name) << 1) ^ (fnv1a_64(k.desc) << 2) ^ k.ref_kind;
            return h;
        }
    };
    struct BridgeInfo {
        std::string name;
        std::string desc;
        bool owner_is_interface = false;
    };

    const ParsedClass& cls;
    bool is_interface = false;
    bool requires_v037 = false;
    uint32_t next_lambda_id = 0;
    uint32_t next_bridge_id = 0;
    std::unordered_set<std::string> widened_static_methods; // "name\0desc"
    std::unordered_map<BridgeKey, BridgeInfo, BridgeKeyHash> bridges;
    std::vector<DexMethodDef> extra_direct_methods;
    std::vector<std::vector<DexIdPatch>> extra_direct_patches;
    std::vector<DexClassBuild> synthetic_classes;

    explicit ClassIndyContext(const ParsedClass& c)
        : cls(c), is_interface((c.access_flags & ACC_INTERFACE) != 0) {}

    const ParsedMethod* find_local_method(const std::string& name, const std::string& desc) const {
        for (const auto& m : cls.methods) {
            if (m.name == name && m.descriptor == desc) return &m;
        }
        return nullptr;
    }

    // Create a static bridge on `cls` so a sibling synthetic lambda class can call a private
    // instance method, private constructor, or `super::m` method.
    BridgeInfo get_or_create_bridge(uint8_t ref_kind, const std::string& target_owner,
                                    const std::string& target_name, const std::string& target_desc,
                                    bool target_is_interface) {
        BridgeKey key{ref_kind, target_owner, target_name, target_desc};
        auto it = bridges.find(key);
        if (it != bridges.end()) return it->second;

        std::string bname = "$mcj$lb$" + std::to_string(next_bridge_id++);
        std::string cls_desc = class_to_descriptor(cls.name);
        std::string to_desc = class_to_descriptor(target_owner);
        auto tparams = parse_method_param_descs(target_desc);
        std::string tret = parse_method_return_desc(target_desc);

        std::vector<std::string> bparams;
        std::string bret = tret;
        if (ref_kind == REF_INVOKE_SPECIAL) {
            bparams.push_back(cls_desc);
            for (const auto& p : tparams) bparams.push_back(p);
        } else { // REF_NEW_INVOKE_SPECIAL
            bparams = tparams;
            bret = cls_desc;
        }
        std::string bdesc = "(";
        for (const auto& p : bparams) bdesc += p;
        bdesc += ")" + bret;

        MiniDexEmitter em;
        uint16_t ins = 0;
        for (const auto& p : bparams) ins += is_wide_desc(p) ? 2 : 1;
        em.ins = ins;

        if (ref_kind == REF_NEW_INVOKE_SPECIAL) {
            em.max_arg_slots = uint16_t(1 + ins);
            uint16_t pb = em.param_base();
            em.new_instance(em.arg_base, to_desc);
            uint16_t off = 1;
            for (const auto& p : bparams) {
                SlotKind sk = desc_slot_kind(p);
                em.mov(uint16_t(em.arg_base + off), uint16_t(pb + off - 1), sk);
                off += (sk == SK_WIDE) ? 2 : 1;
            }
            em.invoke_range(0x70, em.arg_base, uint16_t(1 + ins), to_desc, target_name, target_desc);
            em.ret_val(em.arg_base, bret);
        } else {
            // REF_INVOKE_SPECIAL: invoke-direct (same class private) or invoke-super (super::m)
            uint8_t base_op = (target_owner == cls.name) ? 0x70 : 0x6F;
            if (target_is_interface || is_interface) requires_v037 = true;
            em.max_arg_slots = 0;
            uint16_t pb = em.param_base();
            em.invoke_range(base_op, pb, ins, to_desc, target_name, target_desc);
            if (bret != "V") {
                em.move_result(0, bret);
                em.ret_val(0, bret);
            } else {
                em.ret_val(0, "V");
            }
        }

        DexMethodDef dm;
        dm.access_flags = uint32_t((is_interface ? ACC_PUBLIC : 0) | ACC_STATIC | ACC_SYNTHETIC);
        dm.name = bname;
        dm.return_desc = bret;
        dm.param_descs = std::move(bparams);
        dm.has_code = true;
        dm.code = em.finish_code();
        extra_direct_methods.push_back(std::move(dm));
        extra_direct_patches.push_back(std::move(em.patches));
        if (is_interface) requires_v037 = true;

        BridgeInfo info{bname, bdesc, is_interface};
        bridges.emplace(std::move(key), info);
        return info;
    }

    DexMethodDef build_sam_method(
        const std::string& lambda_desc,
        const std::string& sam_name,
        const std::string& sam_desc,
        const std::string& inst_desc,
        const std::vector<std::string>& cap_params,
        uint8_t invoke_op,
        bool is_ctor,
        const std::string& impl_owner_desc,
        const std::string& impl_name,
        const std::string& impl_desc,
        uint32_t access_flags,
        std::vector<DexIdPatch>& out_patches) {
        auto sam_params = parse_method_param_descs(sam_desc);
        auto sam_ret = parse_method_return_desc(sam_desc);
        auto inst_params = parse_method_param_descs(inst_desc);
        auto inst_ret = parse_method_return_desc(inst_desc);
        auto impl_params = parse_method_param_descs(impl_desc);
        auto impl_ret = is_ctor ? impl_owner_desc : parse_method_return_desc(impl_desc);

        std::vector<std::string> target_args;
        bool has_recv = (!is_ctor && invoke_op != 0x71);
        if (has_recv) target_args.push_back(impl_owner_desc);
        for (const auto& p : impl_params) target_args.push_back(p);

        MiniDexEmitter em;
        uint16_t ins = 1; // this
        for (const auto& p : sam_params) ins += is_wide_desc(p) ? 2 : 1;
        em.ins = ins;

        uint16_t call_slots = is_ctor ? 1 : 0;
        for (const auto& p : target_args) call_slots += is_wide_desc(p) ? 2 : 1;
        em.max_arg_slots = call_slots;
        uint16_t pb = em.param_base();

        uint16_t dst_off = 0;
        if (is_ctor) {
            em.new_instance(em.arg_base, impl_owner_desc);
            dst_off = 1;
        }

        // Captured args from f$0..f$(cap-1)
        for (size_t k = 0; k < cap_params.size(); ++k) {
            const std::string& cd = cap_params[k];
            const std::string& td = (k < target_args.size()) ? target_args[k] : cd;
            em.iget(0, pb, lambda_desc, "f$" + std::to_string(k), cd);
            em.adapt_v0(cd, td);
            SlotKind sk = desc_slot_kind(td);
            em.mov(uint16_t(em.arg_base + dst_off), 0, sk);
            dst_off += (sk == SK_WIDE) ? 2 : 1;
        }

        // SAM parameters
        uint16_t src_off = 1; // skip this
        for (size_t j = 0; j < sam_params.size(); ++j) {
            const std::string& sd = sam_params[j];
            const std::string& id = (j < inst_params.size()) ? inst_params[j] : sd;
            size_t ti = cap_params.size() + j;
            const std::string& td = (ti < target_args.size()) ? target_args[ti] : id;
            SlotKind ssk = desc_slot_kind(sd);
            em.mov(0, uint16_t(pb + src_off), ssk);
            src_off += (ssk == SK_WIDE) ? 2 : 1;
            em.adapt_v0(sd, id);
            em.adapt_v0(id, td);
            SlotKind tsk = desc_slot_kind(td);
            em.mov(uint16_t(em.arg_base + dst_off), 0, tsk);
            dst_off += (tsk == SK_WIDE) ? 2 : 1;
        }

        em.invoke_range(invoke_op, em.arg_base, call_slots, impl_owner_desc, impl_name, impl_desc);
        if (sam_ret == "V") {
            em.ret_val(0, "V");
        } else {
            if (is_ctor) {
                em.mov(0, em.arg_base, SK_REF);
            } else {
                em.move_result(0, impl_ret);
            }
            em.adapt_v0(impl_ret, inst_ret);
            em.adapt_v0(inst_ret, sam_ret);
            em.ret_val(0, sam_ret);
        }

        DexMethodDef dm;
        dm.access_flags = access_flags;
        dm.name = sam_name;
        dm.return_desc = sam_ret;
        dm.param_descs = sam_params;
        dm.has_code = true;
        dm.code = em.finish_code();
        out_patches = std::move(em.patches);
        return dm;
    }

    // Returns synthetic lambda class descriptor (e.g. "Lcom/foo/Bar$$McjDexLambda$0;").
    std::string create_lambda_class(
        const std::string& iface_desc,
        const std::vector<std::string>& extra_ifaces,
        const std::string& sam_name,
        const std::string& sam_desc,
        const std::string& inst_desc,
        const std::vector<std::string>& bridge_descs,
        const std::vector<std::string>& cap_params,
        const CpMethodHandle& impl_mh) {
        std::string lambda_name = cls.name + "$$McjDexLambda$" + std::to_string(next_lambda_id++);
        std::string lambda_desc = class_to_descriptor(lambda_name);

        // Resolve invocation target (bridging/widening private impl methods & super::m).
        uint8_t invoke_op = 0x6E;
        bool is_ctor = false;
        std::string impl_owner_desc = class_to_descriptor(impl_mh.owner);
        std::string impl_name = impl_mh.name;
        std::string impl_desc = impl_mh.desc;
        bool impl_is_iface = impl_mh.is_interface();

        if (impl_mh.ref_kind == REF_INVOKE_STATIC) {
            invoke_op = 0x71;
            if (impl_mh.owner == cls.name) {
                if (const auto* pm = find_local_method(impl_mh.name, impl_mh.desc)) {
                    if (pm->access_flags & ACC_PRIVATE) {
                        widened_static_methods.insert(impl_mh.name + '\0' + impl_mh.desc);
                        if (is_interface) requires_v037 = true;
                    }
                }
                if (is_interface) impl_is_iface = true;
            }
        } else if (impl_mh.ref_kind == REF_INVOKE_VIRTUAL || impl_mh.ref_kind == REF_INVOKE_INTERFACE) {
            // Java 11+ (JEP 181 nestmates) uses REF_INVOKE_VIRTUAL/INTERFACE for same-class private methods.
            if (impl_mh.owner == cls.name) {
                const auto* pm = find_local_method(impl_mh.name, impl_mh.desc);
                if (pm && (pm->access_flags & ACC_PRIVATE)) {
                    auto bi = get_or_create_bridge(REF_INVOKE_SPECIAL, impl_mh.owner, impl_mh.name, impl_mh.desc,
                                                   impl_is_iface || impl_mh.ref_kind == REF_INVOKE_INTERFACE);
                    invoke_op = 0x71;
                    impl_name = bi.name;
                    impl_desc = bi.desc;
                    impl_is_iface = bi.owner_is_interface;
                } else {
                    invoke_op = (impl_mh.ref_kind == REF_INVOKE_INTERFACE) ? 0x72 : 0x6E;
                }
            } else {
                invoke_op = (impl_mh.ref_kind == REF_INVOKE_INTERFACE) ? 0x72 : 0x6E;
            }
        } else if (impl_mh.ref_kind == REF_INVOKE_SPECIAL) {
            if (impl_mh.owner == cls.name) {
                const auto* pm = find_local_method(impl_mh.name, impl_mh.desc);
                if (pm && (pm->access_flags & ACC_PRIVATE)) {
                    auto bi = get_or_create_bridge(REF_INVOKE_SPECIAL, impl_mh.owner, impl_mh.name, impl_mh.desc, impl_is_iface);
                    invoke_op = 0x71;
                    impl_name = bi.name;
                    impl_desc = bi.desc;
                    impl_is_iface = bi.owner_is_interface;
                } else {
                    invoke_op = impl_is_iface ? 0x72 : 0x6E;
                }
            } else {
                // super::m or Interface.super::m — bridge through `cls`!
                auto bi = get_or_create_bridge(REF_INVOKE_SPECIAL, impl_mh.owner, impl_mh.name, impl_mh.desc, impl_is_iface);
                invoke_op = 0x71;
                impl_owner_desc = class_to_descriptor(cls.name);
                impl_name = bi.name;
                impl_desc = bi.desc;
                impl_is_iface = bi.owner_is_interface;
            }
        } else if (impl_mh.ref_kind == REF_NEW_INVOKE_SPECIAL) {
            if (impl_mh.owner == cls.name) {
                const auto* pm = find_local_method(impl_mh.name, impl_mh.desc);
                if (pm && (pm->access_flags & ACC_PRIVATE)) {
                    auto bi = get_or_create_bridge(REF_NEW_INVOKE_SPECIAL, impl_mh.owner, impl_mh.name, impl_mh.desc, false);
                    invoke_op = 0x71;
                    impl_name = bi.name;
                    impl_desc = bi.desc;
                    impl_is_iface = bi.owner_is_interface;
                } else {
                    invoke_op = 0x70;
                    is_ctor = true;
                }
            } else {
                invoke_op = 0x70;
                is_ctor = true;
            }
        }

        DexClassBuild cb;
        cb.def.access_flags = uint32_t(ACC_PUBLIC | ACC_FINAL | ACC_SYNTHETIC);
        cb.def.class_desc = lambda_desc;
        cb.def.super_desc = "Ljava/lang/Object;";
        cb.def.interface_descs.push_back(iface_desc);
        for (const auto& ei : extra_ifaces) {
            if (ei != iface_desc &&
                std::find(cb.def.interface_descs.begin(), cb.def.interface_descs.end(), ei) == cb.def.interface_descs.end()) {
                cb.def.interface_descs.push_back(ei);
            }
        }
        if (impl_is_iface && (invoke_op == 0x71 || invoke_op == 0x70 || invoke_op == 0x6F)) {
            cb.def.requires_v037 = true;
        }

        // Captured fields
        for (size_t k = 0; k < cap_params.size(); ++k) {
            DexFieldDef fd;
            fd.access_flags = uint32_t(ACC_PRIVATE | ACC_FINAL | ACC_SYNTHETIC);
            fd.name = "f$" + std::to_string(k);
            fd.type_desc = cap_params[k];
            cb.def.instance_fields.push_back(std::move(fd));
        }

        // Constructor <init>(cap_params...)
        {
            MiniDexEmitter em;
            uint16_t ins = 1;
            for (const auto& p : cap_params) ins += is_wide_desc(p) ? 2 : 1;
            em.ins = ins;
            uint16_t pb = em.param_base();
            em.invoke_range(0x70, pb, 1, "Ljava/lang/Object;", "<init>", "()V");
            uint16_t off = 1;
            for (size_t k = 0; k < cap_params.size(); ++k) {
                em.iput(uint16_t(pb + off), pb, lambda_desc, "f$" + std::to_string(k), cap_params[k]);
                off += is_wide_desc(cap_params[k]) ? 2 : 1;
            }
            em.ret_val(0, "V");
            DexMethodDef ctor;
            ctor.access_flags = uint32_t(ACC_PUBLIC | ACC_SYNTHETIC | DEX_ACC_CONSTRUCTOR);
            ctor.name = "<init>";
            ctor.return_desc = "V";
            ctor.param_descs = cap_params;
            ctor.has_code = true;
            ctor.code = em.finish_code();
            cb.def.direct_methods.push_back(std::move(ctor));
            cb.direct_patches.push_back(std::move(em.patches));
        }

        // Stateless lambda: cache public static final INSTANCE initialized in <clinit>
        if (cap_params.empty()) {
            DexFieldDef inst_f;
            inst_f.access_flags = uint32_t(ACC_PUBLIC | ACC_STATIC | ACC_FINAL | ACC_SYNTHETIC);
            inst_f.name = "INSTANCE";
            inst_f.type_desc = lambda_desc;
            cb.def.static_fields.push_back(std::move(inst_f));

            MiniDexEmitter em;
            em.ins = 0;
            em.new_instance(0, lambda_desc);
            em.invoke_range(0x70, 0, 1, lambda_desc, "<init>", "()V");
            em.sput_object(0, lambda_desc, "INSTANCE", lambda_desc);
            em.ret_val(0, "V");
            DexMethodDef clinit;
            clinit.access_flags = uint32_t(ACC_STATIC | ACC_SYNTHETIC | DEX_ACC_CONSTRUCTOR);
            clinit.name = "<clinit>";
            clinit.return_desc = "V";
            clinit.has_code = true;
            clinit.code = em.finish_code();
            cb.def.direct_methods.push_back(std::move(clinit));
            cb.direct_patches.push_back(std::move(em.patches));
        }

        // Primary SAM method
        {
            std::vector<DexIdPatch> ps;
            cb.def.virtual_methods.push_back(build_sam_method(
                lambda_desc, sam_name, sam_desc, inst_desc, cap_params,
                invoke_op, is_ctor, impl_owner_desc, impl_name, impl_desc,
                uint32_t(ACC_PUBLIC | ACC_FINAL), ps));
            cb.virtual_patches.push_back(std::move(ps));
        }

        // Optional altMetafactory bridge methods
        std::unordered_set<std::string> emitted_descs;
        emitted_descs.insert(sam_desc);
        for (const auto& bd : bridge_descs) {
            if (!emitted_descs.insert(bd).second) continue;
            std::vector<DexIdPatch> ps;
            cb.def.virtual_methods.push_back(build_sam_method(
                lambda_desc, sam_name, bd, inst_desc, cap_params,
                invoke_op, is_ctor, impl_owner_desc, impl_name, impl_desc,
                uint32_t(ACC_PUBLIC | ACC_FINAL | ACC_BRIDGE | ACC_SYNTHETIC), ps));
            cb.virtual_patches.push_back(std::move(ps));
        }

        synthetic_classes.push_back(std::move(cb));
        return lambda_desc;
    }
};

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
    bool no_forward = false; // prevent Pass 4b/4c from eliding MOVs into this INVOKE's first_reg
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
    MethodTranslator(const ParsedClass& cls, const ParsedMethod& m, ClassIndyContext* indy_ctx = nullptr)
        : cls_(cls), m_(m), bc_(m.code.bytecode), indy_ctx_(indy_ctx) {}

    bool translate(DexCode& out_code, std::vector<DexIdPatch>& out_patches, std::string* err_out = nullptr) {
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
        bool needs_extra_stack = false;
        bool has_ba_op = false;
        for (size_t spc = 0; spc < bc_.size(); ) {
            if (bc_[spc] == 0x33 || bc_[spc] == 0x54) { has_ba_op = true; break; }
            spc += jvm_insn_len(bc_, spc);
        }

        std::vector<uint8_t> init_lz;
        if (has_ba_op) {
            init_lz.assign(jvm_locals + 4, 0);
            uint16_t ps = is_static ? 0 : 1;
            for (const auto& pd : params) {
                if (ps < init_lz.size()) init_lz[ps] = bool_arr_depth(pd);
                ps += is_wide_desc(pd) ? 2 : 1;
            }
        }

        std::queue<size_t> q;
        auto enqueue = [&](size_t pc, const std::vector<SlotKind>& st, bool mark_tgt,
                           const std::vector<uint8_t>* sz = nullptr, const std::vector<uint8_t>* lz = nullptr) {
            if (pc >= bc_.size()) return;
            if (mark_tgt) is_target[pc] = 1;
            if (!states[pc].known) {
                states[pc].known = true;
                states[pc].slots = st;
                if (has_ba_op) {
                    states[pc].zarr = sz ? *sz : std::vector<uint8_t>(st.size(), 0);
                    states[pc].local_zarr = lz ? *lz : std::vector<uint8_t>(jvm_locals + 4, 0);
                }
                q.push(pc);
            } else if (has_ba_op) {
                bool changed = false;
                if (sz && states[pc].zarr.size() == sz->size()) {
                    for (size_t k = 0; k < sz->size(); ++k) {
                        if ((*sz)[k] > states[pc].zarr[k]) { states[pc].zarr[k] = (*sz)[k]; changed = true; }
                    }
                }
                if (lz && states[pc].local_zarr.size() == lz->size()) {
                    for (size_t k = 0; k < lz->size(); ++k) {
                        if ((*lz)[k] > states[pc].local_zarr[k]) { states[pc].local_zarr[k] = (*lz)[k]; changed = true; }
                    }
                }
                if (changed) q.push(pc);
            }
        };
        std::vector<uint8_t> empty_sz;
        enqueue(0, {}, true, has_ba_op ? &empty_sz : nullptr, has_ba_op ? &init_lz : nullptr);
        for (const auto& ex : m_.code.exceptions) {
            if (ex.start_pc <= bc_.size()) is_target[ex.start_pc] = 1;
            if (ex.end_pc <= bc_.size()) is_target[ex.end_pc] = 1;
            enqueue(ex.handler_pc, {SK_REF}, true, nullptr, has_ba_op ? &init_lz : nullptr);
        }

        auto mark_wr = [&](uint16_t slot, bool wide) {
            if (size_t(slot) < local_written.size()) local_written[slot] = 1;
            if (wide && size_t(slot) + 1 < local_written.size()) local_written[size_t(slot) + 1] = 1;
        };

        size_t max_stack_seen = 0;
        while (!q.empty()) {
            size_t pc = q.front(); q.pop();
            auto st = states[pc].slots;
            auto sz = states[pc].zarr;
            auto lz = states[pc].local_zarr;
            if (st.size() > max_stack_seen) max_stack_seen = st.size();
            uint8_t op = bc_[pc];
            size_t len = jvm_insn_len(bc_, pc);

            auto push1 = [&](SlotKind k, uint8_t zd = 0) {
                st.push_back(k);
                if (has_ba_op) sz.push_back(zd);
                if (st.size() > max_stack_seen) max_stack_seen = st.size();
            };
            auto push2 = [&]() {
                st.push_back(SK_WIDE); st.push_back(SK_WIDE);
                if (has_ba_op) { sz.push_back(0); sz.push_back(0); }
                if (st.size() > max_stack_seen) max_stack_seen = st.size();
            };
            auto popn = [&](size_t n) {
                if (st.size() >= n) st.resize(st.size() - n); else st.clear();
                if (has_ba_op) { if (sz.size() >= n) sz.resize(sz.size() - n); else sz.clear(); }
            };
            auto get_lz = [&](uint16_t slot) -> uint8_t {
                return (has_ba_op && slot < lz.size()) ? lz[slot] : 0;
            };
            auto set_lz = [&](uint16_t slot, uint8_t zd) {
                if (has_ba_op && slot < lz.size()) lz[slot] = zd;
            };
            auto top_sz = [&]() -> uint8_t {
                return (has_ba_op && !sz.empty()) ? sz.back() : 0;
            };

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
                case 0x19: push1(SK_REF, get_lz(bc_[pc + 1])); break;
                case 0x2A: case 0x2B: case 0x2C: case 0x2D: push1(SK_REF, get_lz(op - 0x2A)); break;
                case 0x2E: case 0x30: case 0x33: case 0x34: case 0x35: popn(2); push1(SK_INT); break;
                case 0x2F: case 0x31: popn(2); push2(); break;
                case 0x32: {
                    uint8_t az = (has_ba_op && sz.size() >= 2) ? sz[sz.size() - 2] : 0;
                    popn(2); push1(SK_REF, az > 0 ? uint8_t(az - 1) : 0);
                    break;
                }
                case 0x36: case 0x38: mark_wr(bc_[pc + 1], false); set_lz(bc_[pc + 1], 0); popn(1); break;
                case 0x3A: mark_wr(bc_[pc + 1], false); set_lz(bc_[pc + 1], top_sz()); popn(1); break;
                case 0x37: case 0x39: mark_wr(bc_[pc + 1], true); set_lz(bc_[pc + 1], 0); set_lz(bc_[pc + 1] + 1, 0); popn(2); break;
                case 0x3B: case 0x3C: case 0x3D: case 0x3E: mark_wr(op - 0x3B, false); set_lz(op - 0x3B, 0); popn(1); break;
                case 0x3F: case 0x40: case 0x41: case 0x42: mark_wr(op - 0x3F, true); set_lz(op - 0x3F, 0); set_lz(op - 0x3F + 1, 0); popn(2); break;
                case 0x43: case 0x44: case 0x45: case 0x46: mark_wr(op - 0x43, false); set_lz(op - 0x43, 0); popn(1); break;
                case 0x47: case 0x48: case 0x49: case 0x4A: mark_wr(op - 0x47, true); set_lz(op - 0x47, 0); set_lz(op - 0x47 + 1, 0); popn(2); break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: mark_wr(op - 0x4B, false); set_lz(op - 0x4B, top_sz()); popn(1); break;
                case 0x4F: case 0x51: case 0x53: case 0x54: case 0x55: case 0x56: popn(3); break;
                case 0x50: case 0x52: popn(4); break;
                case 0x57: popn(1); break;
                case 0x58: popn(2); break;
                case 0x59: if (!st.empty()) push1(st.back(), top_sz()); break;
                case 0x5A:
                    if (st.size() >= 2) st.insert(st.end() - 2, st.back());
                    if (has_ba_op && sz.size() >= 2) sz.insert(sz.end() - 2, sz.back());
                    break;
                case 0x5B:
                    if (st.size() >= 3) st.insert(st.end() - 3, st.back());
                    if (has_ba_op && sz.size() >= 3) sz.insert(sz.end() - 3, sz.back());
                    break;
                case 0x5C:
                    if (st.size() >= 2) {
                        auto a = st[st.size()-2], b = st.back();
                        uint8_t za = has_ba_op ? sz[sz.size()-2] : 0, zb = has_ba_op ? sz.back() : 0;
                        push1(a, za); push1(b, zb);
                    }
                    break;
                case 0x5D:
                    if (st.size() >= 3) { auto a = st[st.size()-2], b = st.back(); st.insert(st.end() - 3, {a, b}); }
                    if (has_ba_op && sz.size() >= 3) { auto a = sz[sz.size()-2], b = sz.back(); sz.insert(sz.end() - 3, {a, b}); }
                    break;
                case 0x5E:
                    if (st.size() >= 4) { auto a = st[st.size()-2], b = st.back(); st.insert(st.end() - 4, {a, b}); }
                    if (has_ba_op && sz.size() >= 4) { auto a = sz[sz.size()-2], b = sz.back(); sz.insert(sz.end() - 4, {a, b}); }
                    break;
                case 0x5F:
                    needs_scratch = true;
                    if (st.size() >= 2) std::swap(st[st.size()-1], st[st.size()-2]);
                    if (has_ba_op && sz.size() >= 2) std::swap(sz[sz.size()-1], sz[sz.size()-2]);
                    break;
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
                    if (is_wide_desc(d)) push2(); else push1(desc_slot_kind(d), has_ba_op ? bool_arr_depth(d) : 0);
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
                        if (is_wide_desc(ret)) push2(); else push1(desc_slot_kind(ret), has_ba_op ? bool_arr_depth(ret) : 0);
                    }
                    break;
                }
                case 0xBA: {
                    needs_scratch = true;
                    needs_extra_stack = true;
                    auto indy = cls_.cp_invoke_dynamic(rd_u2(bc_, pc + 1));
                    if (!indy.valid()) {
                        if (err_out) *err_out = cls_.name + "." + m_.name + ": invalid invokedynamic CP index";
                        return false;
                    }
                    auto mp = parse_method_param_descs(indy.desc);
                    size_t pslots = 0;
                    for (const auto& pd : mp) pslots += is_wide_desc(pd) ? 2 : 1;
                    popn(pslots);
                    std::string ret = parse_method_return_desc(indy.desc);
                    if (ret != "V") {
                        if (is_wide_desc(ret)) push2(); else push1(desc_slot_kind(ret));
                    }
                    break;
                }
                case 0xBB: push1(SK_REF); break;
                case 0xBC: popn(1); push1(SK_REF, (has_ba_op && bc_[pc + 1] == 4) ? 1 : 0); break;
                case 0xBD: {
                    popn(1);
                    uint8_t zd = has_ba_op ? bool_arr_depth("[" + class_to_descriptor(cls_.cp_class(rd_u2(bc_, pc + 1)))) : 0;
                    push1(SK_REF, zd);
                    break;
                }
                case 0xBE: popn(1); push1(SK_INT); break;
                case 0xC0: {
                    popn(1);
                    uint8_t zd = has_ba_op ? bool_arr_depth(class_to_descriptor(cls_.cp_class(rd_u2(bc_, pc + 1)))) : 0;
                    push1(SK_REF, zd);
                    break;
                }
                case 0xC1: popn(1); push1(SK_INT); break;
                case 0xC2: case 0xC3: popn(1); break;
                case 0xC4: {
                    needs_scratch = true;
                    uint8_t sub = bc_[pc + 1];
                    uint16_t lv = rd_u2(bc_, pc + 2);
                    if (sub == 0x15 || sub == 0x17) push1(SK_INT);
                    else if (sub == 0x16 || sub == 0x18) push2();
                    else if (sub == 0x19) push1(SK_REF, get_lz(lv));
                    else if (sub == 0x36 || sub == 0x38) { mark_wr(lv, false); set_lz(lv, 0); popn(1); }
                    else if (sub == 0x3A) { mark_wr(lv, false); set_lz(lv, top_sz()); popn(1); }
                    else if (sub == 0x37 || sub == 0x39) { mark_wr(lv, true); set_lz(lv, 0); set_lz(lv + 1, 0); popn(2); }
                    else if (sub == 0x84) mark_wr(lv, false);
                    break;
                }
                case 0xC5: {
                    needs_scratch = true; needs_extra_stack = true;
                    uint8_t zd = has_ba_op ? bool_arr_depth(cls_.cp_class(rd_u2(bc_, pc + 1))) : 0;
                    popn(bc_[pc + 3]); push1(SK_REF, zd);
                    break;
                }
                default: break;
            }
            if (fallthrough && pc + len < bc_.size()) enqueue(pc + len, st, false, has_ba_op ? &sz : nullptr, has_ba_op ? &lz : nullptr);
            for (size_t t : targets) enqueue(t, st, true, has_ba_op ? &sz : nullptr, has_ba_op ? &lz : nullptr);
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

        bool is_sync = (m_.access_flags & ACC_SYNCHRONIZED) != 0 && m_.has_code && !bc_.empty();
        uint16_t stack_sz = static_cast<uint16_t>(max_stack_seen + (needs_extra_stack ? 4 : 2));
        uint16_t est_regs = writable_locals + (is_sync ? 2 : 0) + stack_sz + ins;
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
        uint16_t sync_reg = 0, sync_ex_reg = 0;
        if (is_sync) {
            sync_reg = low_locals++;
            sync_ex_reg = low_locals++;
        }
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
                if (dst <= 255 && a <= 255 && b <= 255) {
                    emit_raw2(uint16_t(op) | (dst << 8), uint16_t(a) | (b << 8));
                } else if (op >= 0x4B && op <= 0x51) { // aput* vVal(dst), vArr(a), vIdx(b)
                    SlotKind vk = (op == 0x4C) ? SK_WIDE : ((op == 0x4D) ? SK_REF : SK_INT);
                    uint16_t rv = (dst <= 255) ? dst : 0; // v0 or v0:v1
                    uint16_t ra = (a <= 255) ? a : 2;
                    uint16_t rb = (b <= 255) ? b : 3;
                    if (rv != dst) emit_mov(rv, dst, vk);
                    if (ra != a) emit_mov(ra, a, SK_REF);
                    if (rb != b) emit_mov(rb, b, SK_INT);
                    emit_raw2(uint16_t(op) | (rv << 8), uint16_t(ra) | (rb << 8));
                } else if (op >= 0x44 && op <= 0x4A) { // aget* vDst, vArr(a), vIdx(b)
                    SlotKind vk = (op == 0x45) ? SK_WIDE : ((op == 0x46) ? SK_REF : SK_INT);
                    uint16_t ra = (a <= 255) ? a : 2;
                    uint16_t rb = (b <= 255) ? b : 3;
                    uint16_t rd = (dst <= 255) ? dst : 0;
                    if (ra != a) emit_mov(ra, a, SK_REF);
                    if (rb != b) emit_mov(rb, b, SK_INT);
                    emit_raw2(uint16_t(op) | (rd << 8), uint16_t(ra) | (rb << 8));
                    if (rd != dst) emit_mov(dst, rd, vk);
                } else { // cmp* (0x2D..0x31)
                    bool w = (op == 0x2F || op == 0x30 || op == 0x31);
                    uint16_t ra = (a <= 255) ? a : tmp0;
                    uint16_t rb = (b <= 255) ? b : tmp1;
                    uint16_t rd = (dst <= 255) ? dst : tmp0;
                    if (ra != a) emit_mov(ra, a, w ? SK_WIDE : SK_INT);
                    if (rb != b) emit_mov(rb, b, w ? SK_WIDE : SK_INT);
                    emit_raw2(uint16_t(op) | (rd << 8), uint16_t(ra) | (rb << 8));
                    if (rd != dst) emit_mov(dst, rd, SK_INT);
                }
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
            uint16_t r = reg;
            if (op != 0x0E && reg > 255) {
                SlotKind sk = (op == 0x10) ? SK_WIDE : ((op == 0x11) ? SK_REF : SK_INT);
                emit_mov(tmp0, reg, sk);
                r = tmp0;
            }
            if (is_sync) emit_raw1(uint16_t(0x001E) | (sync_reg << 8));
            DexOp d; d.kind = DexOp::RET; d.opcode = op; d.a = r; d.sp_after = stack_base; push_op(std::move(d));
        };

        auto emit_const_str = [&](uint16_t dst, const std::string& s) {
            uint16_t r = (dst <= 255) ? dst : tmp0;
            emit_raw2_patch(0x001A | (r << 8), {DexIdPatch::STRING, 1, false, s, "", ""});
            if (r != dst) emit_mov(dst, r, SK_REF);
        };
        auto emit_const_cls = [&](uint16_t dst, const std::string& desc) {
            uint16_t r = (dst <= 255) ? dst : tmp0;
            emit_raw2_patch(0x001C | (r << 8), {DexIdPatch::TYPE, 1, false, desc, "", ""});
            if (r != dst) emit_mov(dst, r, SK_REF);
        };
        auto emit_load_class_obj = [&](uint16_t dst, const std::string& desc) {
            if (desc.size() == 1) {
                const char* bc = MiniDexEmitter::box_class_desc(desc[0]);
                if (bc) {
                    uint16_t r = (dst <= 255) ? dst : tmp0;
                    emit_raw2_patch(0x0062 | (r << 8), {DexIdPatch::FIELD, 1, false, bc, "TYPE", "Ljava/lang/Class;"});
                    if (r != dst) emit_mov(dst, r, SK_REF);
                    return;
                }
            }
            emit_const_cls(dst, desc);
        };
        auto emit_new_inst = [&](uint16_t dst, const std::string& desc) {
            uint16_t r = (dst <= 255) ? dst : tmp0;
            emit_raw2_patch(0x0022 | (r << 8), {DexIdPatch::TYPE, 1, false, desc, "", ""});
            if (r != dst) emit_mov(dst, r, SK_REF);
        };
        auto emit_check_cast = [&](uint16_t reg, const std::string& desc) {
            uint16_t r = (reg <= 255) ? reg : tmp0;
            if (r != reg) emit_mov(r, reg, SK_REF);
            emit_raw2_patch(0x001F | (r << 8), {DexIdPatch::TYPE, 1, false, desc, "", ""});
            if (r != reg) emit_mov(reg, r, SK_REF);
        };
        auto emit_move_res = [&](uint16_t dst, uint8_t mop, SlotKind sk) {
            uint16_t r = (dst <= 255) ? dst : tmp0;
            emit_raw1(uint16_t(mop) | (r << 8));
            if (r != dst) emit_mov(dst, r, sk);
        };
        auto emit_invoke = [&](uint8_t base_op, uint16_t first_reg, uint16_t nargs,
                               const std::string& owner_desc, const std::string& name, const std::string& desc,
                               bool no_fwd = false) {
            if (nargs > max_outs) max_outs = nargs;
            DexOp inv;
            inv.kind = DexOp::INVOKE;
            inv.opcode = base_op;
            inv.invoke_nargs = nargs;
            inv.invoke_first_reg = first_reg;
            inv.no_forward = no_fwd;
            bool can_short = (nargs <= 5) && (nargs == 0 || (first_reg + nargs - 1) < 16);
            inv.use_short_invoke = can_short;
            if (can_short) {
                for (uint16_t k = 0; k < nargs; ++k) inv.invoke_regs[k] = first_reg + k;
            }
            inv.has_patch = true;
            inv.patch = {DexIdPatch::METHOD, 1, false, owner_desc, name, desc};
            push_op(std::move(inv));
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
            // Dalvik's ACC_DECLARED_SYNCHRONIZED is reflection-only; wrap ACC_SYNCHRONIZED
            // method bodies with explicit monitor-enter / monitor-exit + catch-all epilogue.
            if (is_sync) {
                if (is_static) emit_const_cls(sync_reg, class_to_descriptor(cls_.name));
                else emit_mov(sync_reg, param_base, SK_REF);
                emit_raw1(uint16_t(0x001D) | (sync_reg << 8));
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
                emit_move_res(stack_base, 0x0D, SK_REF); // move-exception
            }

            const auto& st = states[pc].slots;
            const auto& st_z = states[pc].zarr;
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
                    else if (e.tag == 8) emit_const_str(sp, cls_.cp_utf8(e.idx1));
                    else if (e.tag == 7) emit_const_cls(sp, class_to_descriptor(cls_.cp_utf8(e.idx1)));
                    else {
                        if (err_out) *err_out = cls_.name + "." + m_.name + ": unsupported ldc CP tag " + std::to_string(e.tag);
                        return false;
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
                case 0x33: {
                    bool is_z = (st_z.size() >= 2 && st_z[st_z.size() - 2] == 1);
                    emit_binop(is_z ? 0x47 : 0x48, sp - 2, sp - 2, sp - 1);
                    break;
                }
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
                case 0x54: {
                    bool is_z = (st_z.size() >= 3 && st_z[st_z.size() - 3] == 1);
                    emit_binop(is_z ? 0x4E : 0x4F, sp - 1, sp - 3, sp - 2);
                    break;
                }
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
                    if (k2 == SK_WIDE) {
                        emit_mov(sp, sp - 1, k1); emit_mov(sp - 2, sp - 3, SK_WIDE); emit_mov(sp - 3, sp, k1);
                    } else {
                        emit_mov(sp, sp - 1, k1); emit_mov(sp - 1, sp - 2, k2); emit_mov(sp - 2, sp - 3, k3); emit_mov(sp - 3, sp, k1);
                    }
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
                    if (k1 == SK_WIDE) {
                        emit_mov(sp, sp - 2, SK_WIDE); emit_mov(sp - 1, sp - 3, k3); emit_mov(sp - 3, sp, SK_WIDE);
                    } else {
                        emit_mov(sp + 1, sp - 1, k1); emit_mov(sp, sp - 2, k2); emit_mov(sp - 1, sp - 3, k3);
                        emit_mov(sp - 2, sp + 1, k1); emit_mov(sp - 3, sp, k2);
                    }
                    break;
                }
                case 0x5E: {
                    SlotKind k1 = st[st.size() - 1], k2 = st[st.size() - 2], k3 = st[st.size() - 3], k4 = st[st.size() - 4];
                    if (k1 == SK_WIDE && k3 == SK_WIDE) {
                        emit_mov(sp, sp - 2, SK_WIDE); emit_mov(sp - 2, sp - 4, SK_WIDE); emit_mov(sp - 4, sp, SK_WIDE);
                    } else if (k1 == SK_WIDE) {
                        emit_mov(sp, sp - 2, SK_WIDE); emit_mov(sp - 1, sp - 3, k3); emit_mov(sp - 2, sp - 4, k4); emit_mov(sp - 4, sp, SK_WIDE);
                    } else if (k3 == SK_WIDE) {
                        emit_mov(sp + 1, sp - 1, k1); emit_mov(sp, sp - 2, k2); emit_mov(sp - 2, sp - 4, SK_WIDE);
                        emit_mov(sp - 3, sp + 1, k1); emit_mov(sp - 4, sp, k2);
                    } else {
                        emit_mov(sp + 1, sp - 1, k1); emit_mov(sp, sp - 2, k2); emit_mov(sp - 1, sp - 3, k3); emit_mov(sp - 2, sp - 4, k4);
                        emit_mov(sp - 3, sp + 1, k1); emit_mov(sp - 4, sp, k2);
                    }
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
                    if (lv <= 255) {
                        DexOp d; d.kind = DexOp::BINOP_LIT8; d.opcode = 0xD8; d.dst = lv; d.a = lv; d.imm32 = delta;
                        push_op(std::move(d));
                    } else {
                        emit_const32(tmp0, delta);
                        emit_binop(0x90, lv, lv, tmp0);
                    }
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
                    if (reg <= 255) {
                        emit_raw2_patch(uint16_t(dop) | (reg << 8), {DexIdPatch::FIELD, 1, false, class_to_descriptor(o), n, d});
                    } else {
                        SlotKind sk = desc_slot_kind(d);
                        if (is_put) emit_mov(tmp0, reg, sk);
                        emit_raw2_patch(uint16_t(dop) | (tmp0 << 8), {DexIdPatch::FIELD, 1, false, class_to_descriptor(o), n, d});
                        if (!is_put) emit_mov(reg, tmp0, sk);
                    }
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
                    uint16_t midx = rd_u2(bc_, pc + 1);
                    std::string o, n, d; cls_.cp_member(midx, o, n, d);
                    auto mp = parse_method_param_descs(d);
                    uint16_t nargs = (op == 0xB8) ? 0 : 1;
                    for (const auto& pd : mp) nargs += is_wide_desc(pd) ? 2 : 1;
                    uint16_t first_reg = sp - nargs;

                    uint8_t base_op = 0x6E; // invoke-virtual (short 35c)
                    if (op == 0xB8) base_op = 0x71; // invoke-static
                    else if (op == 0xB9) base_op = 0x72; // invoke-interface
                    else if (op == 0xB7) {
                        if (n == "<init>") {
                            base_op = 0x70;
                        } else if (o == cls_.name) {
                            const auto* pm = indy_ctx_ ? indy_ctx_->find_local_method(n, d) : nullptr;
                            base_op = (pm && (pm->access_flags & ACC_PRIVATE)) ? 0x70 : 0x6F;
                        } else {
                            base_op = 0x6F;
                        }
                    }
                    // Java 11+ (JEP 181 nestmates) uses invokevirtual/invokeinterface for same-class private methods.
                    if ((op == 0xB6 || op == 0xB9) && o == cls_.name && indy_ctx_) {
                        const auto* pm = indy_ctx_->find_local_method(n, d);
                        if (pm && (pm->access_flags & ACC_PRIVATE) && !(pm->access_flags & ACC_STATIC)) {
                            base_op = 0x70; // invoke-direct
                            if (indy_ctx_->is_interface) indy_ctx_->requires_v037 = true;
                        }
                    }

                    if (indy_ctx_ && (op == 0xB8 || op == 0xB7) && cls_.cp_is_interface_member(midx)) {
                        indy_ctx_->requires_v037 = true;
                    }

                    emit_invoke(base_op, first_reg, nargs, class_to_descriptor(o), n, d);

                    std::string ret = parse_method_return_desc(d);
                    if (ret != "V") {
                        SlotKind rsk = desc_slot_kind(ret);
                        uint8_t mop = (rsk == SK_WIDE) ? 0x0B : ((rsk == SK_REF) ? 0x0C : 0x0A);
                        emit_move_res(first_reg, mop, rsk);
                    }
                    break;
                }
                case 0xBA: {
                    auto indy = cls_.cp_invoke_dynamic(rd_u2(bc_, pc + 1));
                    if (!indy_ctx_ || !indy.valid() || indy.bsm_attr_idx >= cls_.bootstrap_methods.size()) {
                        if (err_out) *err_out = cls_.name + "." + m_.name + ": invalid invokedynamic BSM";
                        return false;
                    }
                    const auto& bsm = cls_.bootstrap_methods[indy.bsm_attr_idx];
                    auto dyn_params = parse_method_param_descs(indy.desc);
                    uint16_t pslots = 0;
                    for (const auto& pd : dyn_params) pslots += is_wide_desc(pd) ? 2 : 1;
                    uint16_t base = sp - pslots;

                    if (bsm.owner == "java/lang/invoke/StringConcatFactory" &&
                        (bsm.name == "makeConcat" || bsm.name == "makeConcatWithConstants")) {
                        uint16_t sb_r = sp;
                        uint16_t arg_r = uint16_t(sp + 1);
                        emit_new_inst(sb_r, "Ljava/lang/StringBuilder;");
                        emit_invoke(0x70, sb_r, 1, "Ljava/lang/StringBuilder;", "<init>", "()V");

                        auto append_desc_for = [](const std::string& td) -> std::string {
                            if (td == "Z") return "(Z)Ljava/lang/StringBuilder;";
                            if (td == "C") return "(C)Ljava/lang/StringBuilder;";
                            if (td == "B" || td == "S" || td == "I") return "(I)Ljava/lang/StringBuilder;";
                            if (td == "J") return "(J)Ljava/lang/StringBuilder;";
                            if (td == "F") return "(F)Ljava/lang/StringBuilder;";
                            if (td == "D") return "(D)Ljava/lang/StringBuilder;";
                            if (td == "Ljava/lang/String;") return "(Ljava/lang/String;)Ljava/lang/StringBuilder;";
                            return "(Ljava/lang/Object;)Ljava/lang/StringBuilder;";
                        };
                        auto emit_append_str_lit = [&](const std::string& lit) {
                            if (lit.empty()) return;
                            emit_const_str(arg_r, lit);
                            emit_invoke(0x6E, sb_r, 2, "Ljava/lang/StringBuilder;", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;");
                            emit_move_res(sb_r, 0x0C, SK_REF);
                        };

                        std::vector<uint16_t> dyn_offs(dyn_params.size(), 0);
                        uint16_t cur_off = 0;
                        for (size_t di = 0; di < dyn_params.size(); ++di) {
                            dyn_offs[di] = cur_off;
                            cur_off += is_wide_desc(dyn_params[di]) ? 2 : 1;
                        }

                        if (bsm.name == "makeConcat") {
                            for (size_t di = 0; di < dyn_params.size(); ++di) {
                                SlotKind sk = desc_slot_kind(dyn_params[di]);
                                emit_mov(arg_r, uint16_t(base + dyn_offs[di]), sk);
                                emit_invoke(0x6E, sb_r, (sk == SK_WIDE) ? 3 : 2,
                                            "Ljava/lang/StringBuilder;", "append", append_desc_for(dyn_params[di]));
                                emit_move_res(sb_r, 0x0C, SK_REF);
                            }
                        } else {
                            if (bsm.args.empty()) {
                                if (err_out) *err_out = cls_.name + "." + m_.name + ": StringConcatFactory missing recipe";
                                return false;
                            }
                            std::string recipe = cls_.cp_string(bsm.args[0]);
                            size_t dyn_i = 0, const_i = 1;
                            std::string lit;
                            for (char ch : recipe) {
                                if (ch == '\x01') {
                                    emit_append_str_lit(lit); lit.clear();
                                    if (dyn_i >= dyn_params.size()) {
                                        if (err_out) *err_out = cls_.name + "." + m_.name + ": StringConcatFactory arg mismatch";
                                        return false;
                                    }
                                    SlotKind sk = desc_slot_kind(dyn_params[dyn_i]);
                                    emit_mov(arg_r, uint16_t(base + dyn_offs[dyn_i]), sk);
                                    emit_invoke(0x6E, sb_r, (sk == SK_WIDE) ? 3 : 2,
                                                "Ljava/lang/StringBuilder;", "append", append_desc_for(dyn_params[dyn_i]));
                                    emit_move_res(sb_r, 0x0C, SK_REF);
                                    ++dyn_i;
                                } else if (ch == '\x02') {
                                    emit_append_str_lit(lit); lit.clear();
                                    if (const_i >= bsm.args.size() || bsm.args[const_i] >= cls_.cp.size()) {
                                        if (err_out) *err_out = cls_.name + "." + m_.name + ": StringConcatFactory const mismatch";
                                        return false;
                                    }
                                    const auto& ce = cls_.cp[bsm.args[const_i++]];
                                    std::string cdesc = "(Ljava/lang/Object;)Ljava/lang/StringBuilder;";
                                    uint16_t cnargs = 2;
                                    if (ce.tag == CP_STRING) { emit_const_str(arg_r, cls_.cp_utf8(ce.idx1)); cdesc = "(Ljava/lang/String;)Ljava/lang/StringBuilder;"; }
                                    else if (ce.tag == CP_INTEGER) { emit_const32(arg_r, ce.int_val); cdesc = "(I)Ljava/lang/StringBuilder;"; }
                                    else if (ce.tag == CP_FLOAT) { int32_t b = 0; std::memcpy(&b, &ce.float_val, 4); emit_const32(arg_r, b); cdesc = "(F)Ljava/lang/StringBuilder;"; }
                                    else if (ce.tag == CP_LONG) { emit_const64(arg_r, ce.long_val); cdesc = "(J)Ljava/lang/StringBuilder;"; cnargs = 3; }
                                    else if (ce.tag == CP_DOUBLE) { int64_t b = 0; std::memcpy(&b, &ce.double_val, 8); emit_const64(arg_r, b); cdesc = "(D)Ljava/lang/StringBuilder;"; cnargs = 3; }
                                    else if (ce.tag == CP_CLASS) { emit_const_cls(arg_r, class_to_descriptor(cls_.cp_utf8(ce.idx1))); }
                                    else {
                                        if (err_out) *err_out = cls_.name + "." + m_.name + ": unsupported StringConcatFactory constant tag " + std::to_string(ce.tag);
                                        return false;
                                    }
                                    emit_invoke(0x6E, sb_r, cnargs, "Ljava/lang/StringBuilder;", "append", cdesc);
                                    emit_move_res(sb_r, 0x0C, SK_REF);
                                } else {
                                    lit.push_back(ch);
                                }
                            }
                            emit_append_str_lit(lit);
                        }
                        emit_invoke(0x6E, sb_r, 1, "Ljava/lang/StringBuilder;", "toString", "()Ljava/lang/String;");
                        emit_move_res(base, 0x0C, SK_REF);
                    } else if (bsm.owner == "java/lang/invoke/LambdaMetafactory" &&
                               (bsm.name == "metafactory" || bsm.name == "altMetafactory")) {
                        if (bsm.args.size() < 3) {
                            if (err_out) *err_out = cls_.name + "." + m_.name + ": LambdaMetafactory requires >= 3 args";
                            return false;
                        }
                        std::string sam_desc = cls_.cp_method_type(bsm.args[0]);
                        auto impl_mh = cls_.cp_method_handle(bsm.args[1]);
                        std::string inst_desc = cls_.cp_method_type(bsm.args[2]);
                        std::string iface_desc = parse_method_return_desc(indy.desc);
                        if (sam_desc.empty() || inst_desc.empty() || !impl_mh.valid() ||
                            impl_mh.ref_kind < 5 || impl_mh.ref_kind > 9 ||
                            iface_desc.empty() || iface_desc[0] != 'L') {
                            if (err_out) *err_out = cls_.name + "." + m_.name + ": unsupported LambdaMetafactory target/ref_kind";
                            return false;
                        }
                        std::vector<std::string> extra_ifaces;
                        std::vector<std::string> bridge_descs;
                        if (bsm.name == "altMetafactory") {
                            if (bsm.args.size() < 4 || bsm.args[3] >= cls_.cp.size()) {
                                if (err_out) *err_out = cls_.name + "." + m_.name + ": altMetafactory missing flags";
                                return false;
                            }
                            int32_t flags = cls_.cp[bsm.args[3]].int_val;
                            size_t ai = 4;
                            if (flags & 1) extra_ifaces.push_back("Ljava/io/Serializable;");
                            if (flags & 2) {
                                if (ai >= bsm.args.size()) return false;
                                int32_t mc = cls_.cp[bsm.args[ai++]].int_val;
                                for (int32_t k = 0; k < mc && ai < bsm.args.size(); ++k) {
                                    extra_ifaces.push_back(class_to_descriptor(cls_.cp_class(bsm.args[ai++])));
                                }
                            }
                            if (flags & 4) {
                                if (ai >= bsm.args.size()) return false;
                                int32_t bc = cls_.cp[bsm.args[ai++]].int_val;
                                for (int32_t k = 0; k < bc && ai < bsm.args.size(); ++k) {
                                    bridge_descs.push_back(cls_.cp_method_type(bsm.args[ai++]));
                                }
                            }
                        }

                        std::string lambda_desc = indy_ctx_->create_lambda_class(
                            iface_desc, extra_ifaces, indy.name, sam_desc, inst_desc,
                            bridge_descs, dyn_params, impl_mh);

                        if (dyn_params.empty()) {
                            // Stateless singleton: sget-object base, L...;.INSTANCE:L...;
                            uint16_t r = (base <= 255) ? base : tmp0;
                            emit_raw2_patch(0x0062 | (r << 8), {DexIdPatch::FIELD, 1, false, lambda_desc, "INSTANCE", lambda_desc});
                            if (r != base) emit_mov(base, r, SK_REF);
                        } else {
                            // Capturing: allocate into sp+1, shift captured args right by 1 into base+1..sp, invoke <init>
                            uint16_t obj_tmp = uint16_t(sp + 1);
                            emit_new_inst(obj_tmp, lambda_desc);
                            std::vector<uint16_t> offs(dyn_params.size(), 0);
                            uint16_t co = 0;
                            for (size_t di = 0; di < dyn_params.size(); ++di) {
                                offs[di] = co;
                                co += is_wide_desc(dyn_params[di]) ? 2 : 1;
                            }
                            for (size_t di = dyn_params.size(); di-- > 0; ) {
                                emit_mov(uint16_t(base + offs[di] + 1), uint16_t(base + offs[di]), desc_slot_kind(dyn_params[di]));
                            }
                            emit_mov(base, obj_tmp, SK_REF);
                            std::string cdesc = "(";
                            for (const auto& pd : dyn_params) cdesc += pd;
                            cdesc += ")V";
                            emit_invoke(0x70, base, uint16_t(1 + pslots), lambda_desc, "<init>", cdesc, /*no_fwd=*/true);
                        }
                    } else {
                        if (err_out) *err_out = cls_.name + "." + m_.name + ": unsupported invokedynamic BSM " + bsm.owner + "." + bsm.name;
                        return false;
                    }
                    break;
                }
                case 0xBB: {
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    emit_new_inst(sp, class_to_descriptor(cname));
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
                case 0xBF: {
                    uint16_t r = sp - 1;
                    if (r <= 255) emit_raw1(0x0027 | (r << 8));
                    else { emit_mov(tmp0, r, SK_REF); emit_raw1(0x0027 | (tmp0 << 8)); }
                    break;
                }
                case 0xC0: {
                    std::string cname = cls_.cp_class(rd_u2(bc_, pc + 1));
                    emit_check_cast(sp - 1, class_to_descriptor(cname));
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
                case 0xC5: {
                    std::string arr_desc = cls_.cp_class(rd_u2(bc_, pc + 1));
                    uint8_t dims = bc_[pc + 3];
                    uint16_t base = sp - dims;
                    uint16_t dims_arr = sp;
                    emit_const32(tmp0, dims);
                    emit_raw2_patch(0x0023 | (tmp0 << 8) | (tmp0 << 12), {DexIdPatch::TYPE, 1, false, "[I", "", ""});
                    emit_mov(dims_arr, tmp0, SK_REF);
                    for (uint8_t k = 0; k < dims; ++k) {
                        emit_const32(tmp1, k);
                        emit_binop(0x4B, uint16_t(base + k), dims_arr, tmp1); // aput
                    }
                    std::string elem_desc = (dims < arr_desc.size()) ? arr_desc.substr(dims) : "Ljava/lang/Object;";
                    emit_load_class_obj(base, elem_desc);
                    emit_mov(uint16_t(base + 1), dims_arr, SK_REF);
                    emit_invoke(0x71, base, 2, "Ljava/lang/reflect/Array;", "newInstance", "(Ljava/lang/Class;[I)Ljava/lang/Object;");
                    emit_move_res(base, 0x0C, SK_REF);
                    emit_check_cast(base, arr_desc);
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
                } else if (nxt.kind == DexOp::MOV && ops[i].sk == SK_REF && nxt.sk == SK_REF &&
                           nxt.a == vs && nxt.dst <= 255 && nxt.dst != vsrc && is_temp_stack(vsrc)) {
                    // javac synchronized pattern: `dup; astore L; monitorenter` ->
                    // `MOV vS, vBase; MOV vL, vS; monitor-enter vBase` -> `MOV vL, vBase; monitor-enter vL`.
                    size_t k = j + 1;
                    while (k < ops.size() && ops[k].kind == DexOp::DEAD) ++k;
                    if (k < ops.size() && !ops[k].block_start && ops[k].kind == DexOp::RAW && ops[k].raw_len == 1 &&
                        (ops[k].raw_u[0] & 0xFF) == 0x1D && (ops[k].raw_u[0] >> 8) == vsrc && ops[k].sp_after <= vsrc) {
                        nxt.a = vsrc;
                        ops[k].raw_u[0] = uint16_t(0x001D | (nxt.dst << 8));
                        kill_preserving_boundary(i, j);
                    }
                } else if (nxt.kind == DexOp::INVOKE && !nxt.no_forward && nxt.use_short_invoke && nxt.invoke_nargs == 1 &&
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
            if (inv.block_start || inv.no_forward) continue;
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

        // Record synthetic monitor-exit offsets (excluding them from the synthetic catch-all).
        std::vector<uint32_t> sync_exit_offs;
        const uint16_t sync_exit_word = uint16_t(0x001E) | (sync_reg << 8);
        for (size_t i = 0; i < live.size(); ++i) {
            const auto& d = live[i];
            size_t start_u = insns.size();
            if (is_sync && d.kind == DexOp::RAW && d.raw_len == 1 && d.raw_u[0] == sync_exit_word) {
                sync_exit_offs.push_back(uint32_t(start_u));
            }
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

        uint32_t sync_body_start = is_sync ? pc_to_dex[0] : 0;
        uint32_t sync_body_end = uint32_t(insns.size());
        uint32_t sync_handler = 0;
        if (is_sync && sync_body_end > sync_body_start) {
            sync_handler = sync_body_end;
            e1(uint16_t(0x000D) | (sync_ex_reg << 8)); // move-exception sync_ex_reg
            e1(uint16_t(0x001E) | (sync_reg << 8));    // monitor-exit sync_reg
            e1(uint16_t(0x0027) | (sync_ex_reg << 8)); // throw sync_ex_reg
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
        if (is_sync && sync_body_end > sync_body_start) {
            uint32_t cur = sync_body_start;
            for (uint32_t eo : sync_exit_offs) {
                if (eo > cur && eo <= sync_body_end) {
                    raw_ex.push_back({cur, eo, sync_handler, ""});
                    pts.push_back(cur);
                    pts.push_back(eo);
                }
                if (eo >= cur) cur = eo + 1;
            }
            if (sync_body_end > cur) {
                raw_ex.push_back({cur, sync_body_end, sync_handler, ""});
                pts.push_back(cur);
                pts.push_back(sync_body_end);
            }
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
    ClassIndyContext* indy_ctx_ = nullptr;
};

struct ClassRefFingerprints {
    std::vector<uint64_t> strings, types, protos, fields, methods;
};

ClassRefFingerprints collect_class_refs(const DexClassBuild& cb) {
    ClassRefFingerprints fp;
    auto h_str = [&](const std::string& s) { fp.strings.push_back(fnv1a_64(s)); };
    auto h_type = [&](const std::string& t) {
        if (!t.empty()) { uint64_t h = fnv1a_64(t); fp.types.push_back(h); fp.strings.push_back(h); }
    };
    auto h_proto = [&](const std::string& ret, const std::vector<std::string>& params) {
        std::string shorty;
        shorty.push_back((ret.empty()) ? 'V' : ((ret[0] == 'L' || ret[0] == '[') ? 'L' : ret[0]));
        h_type(ret);
        std::string key = ret + "(";
        for (const auto& p : params) {
            shorty.push_back((p.empty()) ? 'V' : ((p[0] == 'L' || p[0] == '[') ? 'L' : p[0]));
            h_type(p);
            key += p;
        }
        h_str(shorty);
        fp.protos.push_back(fnv1a_64(key));
        return key;
    };
    auto h_field = [&](const std::string& cls, const std::string& name, const std::string& type) {
        h_type(cls); h_str(name); h_type(type);
        fp.fields.push_back(fnv1a_64(cls + '\0' + name + '\0' + type));
    };
    auto h_method = [&](const std::string& cls, const std::string& name, const std::string& proto) {
        h_type(cls); h_str(name);
        auto h = fnv1a_64(cls.c_str(), cls.size() + 1);
        h = fnv1a_64(name.c_str(), name.size() + 1, h);
        fp.methods.push_back(fnv1a_64(std::string_view(proto), h));
    };
    std::unordered_map<std::string_view, std::string> proto_keys;
    std::function<void(const ParsedAnnoValue&)> h_av;
    std::function<void(const ParsedAnnotation&)> h_an = [&](const ParsedAnnotation& a) {
        h_type(a.type_desc);
        for (const auto& el : a.elements) { h_str(el.first); h_av(el.second); }
    };
    h_av = [&](const ParsedAnnoValue& v) {
        switch (v.kind) {
            case ParsedAnnoValue::STRING: h_str(v.s1); break;
            case ParsedAnnoValue::CLASS: h_type(v.s1); break;
            case ParsedAnnoValue::ENUM: h_field(v.s1, v.s2, v.s1); break;
            case ParsedAnnoValue::ANNOTATION: for (const auto& n : v.nested) h_an(n); break;
            case ParsedAnnoValue::ARRAY: for (const auto& el : v.array) h_av(el); break;
            default: break;
        }
    };

    const auto& c = cb.def;
    h_type(c.class_desc);
    if (!c.super_desc.empty()) h_type(c.super_desc);
    if (!c.source_file.empty()) h_str(c.source_file);
    for (const auto& inf : c.interface_descs) h_type(inf);
    for (const auto& a : c.annotations) h_an(a);
    for (const auto& f : c.static_fields) {
        h_field(c.class_desc, f.name, f.type_desc);
        if (f.const_value.kind == ConstValue::STRING) h_str(f.const_value.s);
        for (const auto& a : f.annotations) h_an(a);
    }
    for (const auto& f : c.instance_fields) {
        h_field(c.class_desc, f.name, f.type_desc);
        for (const auto& a : f.annotations) h_an(a);
    }
    auto scan_m = [&](const std::vector<DexMethodDef>& ms, const std::vector<std::vector<DexIdPatch>>& ps) {
        for (size_t i = 0; i < ms.size(); ++i) {
            h_method(c.class_desc, ms[i].name, h_proto(ms[i].return_desc, ms[i].param_descs));
            for (const auto& a : ms[i].annotations) h_an(a);
            for (const auto& pal : ms[i].param_annotations) for (const auto& a : pal) h_an(a);
            for (const auto& tr : ms[i].code.tries) for (const auto& cp : tr.catches) h_type(cp.type_desc);
            if (i < ps.size()) {
                for (const auto& p : ps[i]) {
                    if (p.kind == DexIdPatch::STRING) h_str(p.s1);
                    else if (p.kind == DexIdPatch::TYPE) h_type(p.s1);
                    else if (p.kind == DexIdPatch::FIELD) h_field(p.s1, p.s2, p.s3);
                    else if (p.kind == DexIdPatch::METHOD) {
                        auto [it, added] = proto_keys.try_emplace(p.s3);
                        if (added) it->second = h_proto(parse_method_return_desc(p.s3), parse_method_param_descs(p.s3));
                        h_method(p.s1, p.s2, it->second);
                    }
                }
            }
        }
    };
    scan_m(c.direct_methods, cb.direct_patches);
    scan_m(c.virtual_methods, cb.virtual_patches);

    auto dedup = [](std::vector<uint64_t>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    dedup(fp.strings); dedup(fp.types); dedup(fp.protos); dedup(fp.fields); dedup(fp.methods);
    return fp;
}

bool emit_shard_with_split(
    std::vector<DexClassBuild>&& items,
    uint32_t limit,
    std::vector<std::vector<uint8_t>>& out_shards,
    std::string& err_out) {
    if (items.empty()) return true;
    DexBuilder builder;
    auto dex = builder.build_classes(items, limit);
    if (!dex.empty()) {
        out_shards.push_back(std::move(dex));
        return true;
    }
    if (items.size() <= 1) {
        err_out = "Single class " + items[0].def.class_desc + " exceeds DEX 65,535 reference limit";
        return false;
    }
    size_t mid = items.size() / 2;
    std::vector<DexClassBuild> left, right;
    left.reserve(mid);
    right.reserve(items.size() - mid);
    for (size_t i = 0; i < mid; ++i) left.push_back(std::move(items[i]));
    for (size_t i = mid; i < items.size(); ++i) right.push_back(std::move(items[i]));
    return emit_shard_with_split(std::move(left), limit, out_shards, err_out) &&
           emit_shard_with_split(std::move(right), limit, out_shards, err_out);
}

struct PerClassOut {
    DexClassBuild primary;
    std::vector<DexClassBuild> synthetics;
    std::string err;
    uint8_t ok = 0;
    uint8_t skipped = 0;
    bool cached = false;
};

void translate_class(const std::vector<uint8_t>& buf, size_t index, PerClassOut& result) {
    ParsedClass pc;
    if (!parse_class_full(buf.data(), buf.size(), pc)) {
        result.err = "failed to parse .class buffer #" + std::to_string(index);
        return;
    }
    if ((pc.access_flags & ACC_MODULE) != 0 || pc.name == "module-info") {
        result.skipped = 1;
        result.ok = 1;
        return;
    }

    ClassIndyContext indy_ctx(pc);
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
            MethodTranslator tr(pc, m, &indy_ctx);
            if (!tr.translate(dm.code, patches, &result.err)) return;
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

    // Apply any visibility widening for private static methods targeted by lambdas in this class.
    if (!indy_ctx.widened_static_methods.empty()) {
        bool is_iface = (pc.access_flags & ACC_INTERFACE) != 0;
        for (auto& dm : cb.def.direct_methods) {
            if ((dm.access_flags & ACC_STATIC) == 0 || (dm.access_flags & ACC_PRIVATE) == 0) continue;
            std::string mdesc = "(";
            for (const auto& p : dm.param_descs) mdesc += p;
            mdesc += ")" + dm.return_desc;
            if (indy_ctx.widened_static_methods.count(dm.name + '\0' + mdesc)) {
                dm.access_flags &= ~uint32_t(ACC_PRIVATE);
                if (is_iface) dm.access_flags |= uint32_t(ACC_PUBLIC);
            }
        }
    }

    // Append generated static accessor bridges.
    for (size_t bi = 0; bi < indy_ctx.extra_direct_methods.size(); ++bi) {
        cb.def.direct_methods.push_back(std::move(indy_ctx.extra_direct_methods[bi]));
        cb.direct_patches.push_back(std::move(indy_ctx.extra_direct_patches[bi]));
    }
    if (indy_ctx.requires_v037) cb.def.requires_v037 = true;

    result.primary = std::move(cb);
    result.synthetics = std::move(indy_ctx.synthetic_classes);
    result.ok = 1;
}

bool flatten(std::vector<PerClassOut>& results, std::vector<DexClassBuild>& all_classes,
             std::string* err_out) {
    // Deduplicate classes by descriptor (first wins) and flatten with synthetic lambdas adjacent.
    all_classes.reserve(results.size() + 128);
    std::unordered_set<std::string> seen_desc;
    seen_desc.reserve(results.size() * 2);
    for (size_t i = 0; i < results.size(); ++i) {
        if (!results[i].ok) {
            if (err_out) *err_out = results[i].err;
            return false;
        }
        if (results[i].skipped) continue;
        if (!seen_desc.insert(results[i].primary.def.class_desc).second) continue;
        all_classes.push_back(std::move(results[i].primary));
        for (auto& sc : results[i].synthetics) {
            if (seen_desc.insert(sc.def.class_desc).second) {
                all_classes.push_back(std::move(sc));
            }
        }
    }
    results.clear();
    return true;
}

// Stable-layout edit: all class metadata, code headers, try ranges, symbolic
// references and their patch positions must match byte-for-byte. Only Dalvik
// instruction words can vary. Any other change requires a full ID re-sort.
bool patch_layout(const dex_cache::Entry& entry, const PerClassOut& current,
                  const std::vector<uint32_t>& offsets, std::vector<uint8_t>& dex) {
    if (entry.replacement.empty() || entry.method_start > offsets.size()) return false;
    PerClassOut old;
    if (!decode_dex_record(entry.old, old.primary, old.synthetics) ||
        old.synthetics.size() != current.synthetics.size()) return false;
    auto copy_words = [](auto& before, const auto& after) {
        if (before.size() != after.size()) return false;
        for (size_t i = 0; i < before.size(); ++i) {
            auto& insns = before[i].code.insns;
            if (insns.size() != after[i].code.insns.size()) return false;
            insns = after[i].code.insns;
        }
        return true;
    };
    auto normalize = [&](DexClassDef& before, const DexClassDef& after) {
        return copy_words(before.direct_methods, after.direct_methods) &&
               copy_words(before.virtual_methods, after.virtual_methods);
    };
    if (!normalize(old.primary.def, current.primary.def)) return false;
    for (size_t i = 0; i < old.synthetics.size(); ++i)
        if (!normalize(old.synthetics[i].def, current.synthetics[i].def)) return false;
    if (encode_dex_record(old.primary, old.synthetics) != entry.replacement) return false;

    size_t method = entry.method_start;
    auto apply = [&](auto& methods, const auto& patches) {
        for (size_t i = 0; i < methods.size(); ++i) {
            if (method >= offsets.size()) return false;
            size_t pos = offsets[method++];
            if (!methods[i].has_code) {
                if (pos) return false;
                continue;
            }
            auto& code = methods[i].code.insns;
            if (pos < 112 || pos + 16 > dex.size() || code.size() > (dex.size() - pos - 16) / 2)
                return false;
            uint32_t words;
            std::memcpy(&words, dex.data() + pos + 12, 4);
            if (words != code.size()) return false;
            auto* dst = dex.data() + pos + 16;
            // Restore the resolved IDs at the validated patch sites before
            // replacing the instructions. The cache stores unpatched words.
            for (const auto& p : patches[i])
                std::memcpy(code.data() + p.insn_unit_index, dst + p.insn_unit_index * 2,
                            p.is_u32 ? 4 : 2);
            if (words) std::memcpy(dst, code.data(), words * 2);
        }
        return true;
    };
    auto patch = [&](DexClassBuild& c) {
        return apply(c.def.direct_methods, c.direct_patches) &&
               apply(c.def.virtual_methods, c.virtual_patches);
    };
    if (!patch(old.primary)) return false;
    for (auto& c : old.synthetics) if (!patch(c)) return false;
    return method - entry.method_start == entry.record.methods;
}

} // namespace

bool compile_classes_to_multi_dex(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    std::vector<std::vector<uint8_t>>& out_dex_shards,
    uint32_t max_refs,
    std::string* err_out) {
    out_dex_shards.clear();
    const uint32_t limit = std::min<uint32_t>(std::max<uint32_t>(max_refs, 1024), 65535);
    if (class_buffers.empty()) {
        DexBuilder b;
        auto dex = b.build(limit);
        if (dex.empty()) return false;
        out_dex_shards.push_back(std::move(dex));
        return true;
    }

    std::vector<PerClassOut> results(class_buffers.size());
    parallel_for(class_buffers.size(), [&](size_t i) {
        translate_class(class_buffers[i], i, results[i]);
    });
    std::vector<DexClassBuild> all_classes;
    if (!flatten(results, all_classes, err_out)) return false;

    if (all_classes.empty()) {
        DexBuilder b;
        auto dex = b.build(limit);
        if (dex.empty()) return false;
        out_dex_shards.push_back(std::move(dex));
        return true;
    }

    // Fast path for small inputs: try single DEX directly without fingerprinting.
    if (all_classes.size() <= 4096) {
        std::string serr;
        if (emit_shard_with_split(std::move(all_classes), limit, out_dex_shards, serr)) return true;
        if (err_out) *err_out = serr;
        return false;
    }

    // Compute per-class reference fingerprints in parallel.
    std::vector<ClassRefFingerprints> fps(all_classes.size());
    parallel_for(all_classes.size(), [&](size_t i) {
        fps[i] = collect_class_refs(all_classes[i]);
    });

    // Greedy bin-packing into shards keeping all 5 tables <= limit.
    std::vector<std::vector<DexClassBuild>> shards;
    std::vector<DexClassBuild> cur_shard;
    std::unordered_set<uint64_t> s_str, s_typ, s_pro, s_fld, s_mth;
    auto reset_sets = [&]() {
        s_str.clear(); s_typ.clear(); s_pro.clear(); s_fld.clear(); s_mth.clear();
        s_str.reserve(limit); s_typ.reserve(limit / 2); s_pro.reserve(limit / 4);
        s_fld.reserve(limit); s_mth.reserve(limit);
    };
    reset_sets();

    auto count_new = [](const std::unordered_set<uint64_t>& s, const std::vector<uint64_t>& v, size_t max_lim) -> bool {
        if (s.size() + v.size() <= max_lim) return true;
        size_t added = 0;
        for (uint64_t h : v) {
            if (s.find(h) == s.end()) {
                if (s.size() + (++added) > max_lim) return false;
            }
        }
        return true;
    };

    for (size_t i = 0; i < all_classes.size(); ++i) {
        const auto& fp = fps[i];
        bool fits = cur_shard.empty() ||
                    (count_new(s_str, fp.strings, limit) &&
                     count_new(s_typ, fp.types, limit) &&
                     count_new(s_pro, fp.protos, limit) &&
                     count_new(s_fld, fp.fields, limit) &&
                     count_new(s_mth, fp.methods, limit));
        if (!fits) {
            shards.push_back(std::move(cur_shard));
            cur_shard.clear();
            reset_sets();
        }
        for (uint64_t h : fp.strings) s_str.insert(h);
        for (uint64_t h : fp.types) s_typ.insert(h);
        for (uint64_t h : fp.protos) s_pro.insert(h);
        for (uint64_t h : fp.fields) s_fld.insert(h);
        for (uint64_t h : fp.methods) s_mth.insert(h);
        cur_shard.push_back(std::move(all_classes[i]));
    }
    if (!cur_shard.empty()) shards.push_back(std::move(cur_shard));
    all_classes.clear();
    fps.clear();

    // Serialize all shards in parallel (re-splitting automatically if any shard ever exceeds 65535).
    std::vector<std::vector<std::vector<uint8_t>>> built_shards(shards.size());
    std::vector<std::string> shard_errs(shards.size());
    std::vector<uint8_t> shard_ok(shards.size(), 0);
    parallel_for(shards.size(), [&](size_t si) {
        if (emit_shard_with_split(std::move(shards[si]), limit, built_shards[si], shard_errs[si])) {
            shard_ok[si] = 1;
        }
    });

    for (size_t si = 0; si < built_shards.size(); ++si) {
        if (!shard_ok[si]) {
            if (err_out) *err_out = shard_errs[si];
            return false;
        }
        for (auto& dex : built_shards[si]) out_dex_shards.push_back(std::move(dex));
    }
    return !out_dex_shards.empty();
}

bool compile_class_files_to_dex_incremental(
    const std::vector<DexClassFile>& files, const std::string& cache_dir,
    std::vector<uint8_t>& out_dex, DexCacheStats* stats) {
    std::vector<uint32_t> offsets;
    dex_cache::Cache cache(cache_dir, out_dex, offsets);
    std::vector<dex_cache::Entry> entries(files.size());
    std::vector<PerClassOut> results(files.size());
    auto translate = [&](size_t i, const auto& buf, uint64_t hash) {
        auto& r = results[i];
        translate_class(buf, i, r);
        if (!r.ok || !cache.enabled()) return;
        auto& e = entries[i];
        auto count = [](const DexClassBuild& b) {
            return b.def.direct_methods.size() + b.def.virtual_methods.size();
        };
        size_t methods = count(r.primary);
        for (const auto& sc : r.synthetics) methods += count(sc);
        e.replacement = encode_dex_record(r.primary, r.synthetics);
        e.record = {hash, 0, uint32_t(buf.size()), uint32_t(e.replacement.size()),
                    dex_cache::checksum(e.replacement), uint32_t(methods)};
    };
    // Read and hash each input only once. Delay decoding hits until we know
    // whether the previous DEX layout can be patched directly.
    parallel_for(files.size(), [&](size_t i) {
        std::vector<uint8_t> buf;
        if (!read_file_bytes(files[i].path, buf)) return;
        uint64_t hash = fnv1a_64(buf.data(), buf.size());
        auto& e = entries[i];
        e = cache.lookup(files[i].relative_path);
        if (!e.old.empty() && e.record.hash == hash && e.record.input_size == buf.size())
            results[i].cached = true;
        else
            translate(i, buf, hash);
    }, 16);

    size_t hits = 0;
    bool reuse = std::endian::native == std::endian::little &&
                 !out_dex.empty() && files.size() == cache.count();
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& e = entries[i];
        if (e.position != i) reuse = false;
        if (results[i].cached) {
            ++hits;
        } else if (!results[i].ok) {
            return false;
        } else if (reuse && !patch_layout(e, results[i], offsets, out_dex)) {
            reuse = false;
        }
    }
    if (stats) *stats = {hits, reuse};
    if (reuse) {
        if (hits != files.size()) {
            sha1_compute(out_dex.data() + 32, out_dex.size() - 32, out_dex.data() + 12);
            uint32_t sum = adler32_compute(out_dex.data() + 12, out_dex.size() - 12);
            for (int i = 0; i < 4; ++i) out_dex[8 + i] = uint8_t(sum >> (8 * i));
            cache.publish(files, entries, out_dex, offsets);
        }
        return true;
    }

    if (hits) parallel_for(files.size(), [&](size_t i) {
        auto& r = results[i];
        if (r.ok) return;
        if (decode_dex_record(entries[i].old, r.primary, r.synthetics)) {
            r.skipped = r.primary.def.class_desc.empty(); // module-info
            r.ok = 1;
        } else {
            std::vector<uint8_t> buf;
            if (read_file_bytes(files[i].path, buf)) translate(i, buf, fnv1a_64(buf.data(), buf.size()));
        }
    }, 16);
    std::vector<DexClassBuild> items;
    if (!flatten(results, items, nullptr)) return false;
    DexBuilder builder;
    offsets.clear();
    out_dex = builder.build_classes(items, 65535, &offsets);
    if (out_dex.empty()) return false;
    // Decoding and translating many classes allocates across multiple arenas.
    // Avoid serially freeing hundreds of thousands of nested vectors/strings.
    if (items.size() >= 512) parallel_for(items.size(), [&](size_t i) {
        items[i] = {};
    }, 12);
    size_t methods = 0;
    for (const auto& e : entries) methods += e.record.methods;
    // Duplicate class descriptors can suppress methods during flattening.
    // Their records are reusable, but not their input-to-code offset mapping.
    if (methods == offsets.size()) cache.publish(files, entries, out_dex, offsets);
    else cache.publish(files, entries, {}, {});
    return true;
}

bool compile_classes_to_dex(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    std::vector<uint8_t>& out_dex) {
    std::vector<std::vector<uint8_t>> shards;
    if (!compile_classes_to_multi_dex(class_buffers, shards, 65535, nullptr)) return false;
    if (shards.size() != 1) return false;
    out_dex = std::move(shards[0]);
    return true;
}

} // namespace mcj
