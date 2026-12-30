#include "java/codegen.h"
#include "java/sema.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace mcj {

namespace {

// JVM opcodes
enum Op : uint8_t {
    OP_NOP = 0x00, OP_ACONST_NULL = 0x01,
    OP_ICONST_M1 = 0x02, OP_ICONST_0 = 0x03, OP_ICONST_1 = 0x04,
    OP_ICONST_2 = 0x05, OP_ICONST_3 = 0x06, OP_ICONST_4 = 0x07, OP_ICONST_5 = 0x08,
    OP_LCONST_0 = 0x09, OP_LCONST_1 = 0x0A,
    OP_FCONST_0 = 0x0B, OP_FCONST_1 = 0x0C, OP_FCONST_2 = 0x0D,
    OP_DCONST_0 = 0x0E, OP_DCONST_1 = 0x0F,
    OP_BIPUSH = 0x10, OP_SIPUSH = 0x11,
    OP_LDC = 0x12, OP_LDC_W = 0x13, OP_LDC2_W = 0x14,
    OP_ILOAD = 0x15, OP_LLOAD = 0x16, OP_FLOAD = 0x17, OP_DLOAD = 0x18, OP_ALOAD = 0x19,
    OP_ILOAD_0 = 0x1A, OP_LLOAD_0 = 0x1E, OP_FLOAD_0 = 0x22, OP_DLOAD_0 = 0x26, OP_ALOAD_0 = 0x2A,
    OP_IALOAD = 0x2E, OP_LALOAD = 0x2F, OP_FALOAD = 0x30, OP_DALOAD = 0x31,
    OP_AALOAD = 0x32, OP_BALOAD = 0x33, OP_CALOAD = 0x34, OP_SALOAD = 0x35,
    OP_ISTORE = 0x36, OP_LSTORE = 0x37, OP_FSTORE = 0x38, OP_DSTORE = 0x39, OP_ASTORE = 0x3A,
    OP_ISTORE_0 = 0x3B, OP_LSTORE_0 = 0x3F, OP_FSTORE_0 = 0x43, OP_DSTORE_0 = 0x47, OP_ASTORE_0 = 0x4B,
    OP_IASTORE = 0x4F, OP_LASTORE = 0x50, OP_FASTORE = 0x51, OP_DASTORE = 0x52,
    OP_AASTORE = 0x53, OP_BASTORE = 0x54, OP_CASTORE = 0x55, OP_SASTORE = 0x56,
    OP_POP = 0x57, OP_POP2 = 0x58, OP_DUP = 0x59, OP_DUP_X1 = 0x5A, OP_DUP_X2 = 0x5B,
    OP_DUP2 = 0x5C, OP_DUP2_X1 = 0x5D, OP_DUP2_X2 = 0x5E, OP_SWAP = 0x5F,
    OP_IADD = 0x60, OP_LADD = 0x61, OP_FADD = 0x62, OP_DADD = 0x63,
    OP_ISUB = 0x64, OP_LSUB = 0x65, OP_FSUB = 0x66, OP_DSUB = 0x67,
    OP_IMUL = 0x68, OP_LMUL = 0x69, OP_FMUL = 0x6A, OP_DMUL = 0x6B,
    OP_IDIV = 0x6C, OP_LDIV = 0x6D, OP_FDIV = 0x6E, OP_DDIV = 0x6F,
    OP_IREM = 0x70, OP_LREM = 0x71, OP_FREM = 0x72, OP_DREM = 0x73,
    OP_INEG = 0x74, OP_LNEG = 0x75, OP_FNEG = 0x76, OP_DNEG = 0x77,
    OP_ISHL = 0x78, OP_LSHL = 0x79, OP_ISHR = 0x7A, OP_LSHR = 0x7B,
    OP_IUSHR = 0x7C, OP_LUSHR = 0x7D,
    OP_IAND = 0x7E, OP_LAND = 0x7F, OP_IOR = 0x80, OP_LOR = 0x81,
    OP_IXOR = 0x82, OP_LXOR = 0x83, OP_IINC = 0x84,
    OP_I2L = 0x85, OP_I2F = 0x86, OP_I2D = 0x87,
    OP_L2I = 0x88, OP_L2F = 0x89, OP_L2D = 0x8A,
    OP_F2I = 0x8B, OP_F2L = 0x8C, OP_F2D = 0x8D,
    OP_D2I = 0x8E, OP_D2L = 0x8F, OP_D2F = 0x90,
    OP_I2B = 0x91, OP_I2C = 0x92, OP_I2S = 0x93,
    OP_LCMP = 0x94, OP_FCMPL = 0x95, OP_FCMPG = 0x96, OP_DCMPL = 0x97, OP_DCMPG = 0x98,
    OP_IFEQ = 0x99, OP_IFNE = 0x9A, OP_IFLT = 0x9B, OP_IFGE = 0x9C, OP_IFGT = 0x9D, OP_IFLE = 0x9E,
    OP_IF_ICMPEQ = 0x9F, OP_IF_ICMPNE = 0xA0, OP_IF_ICMPLT = 0xA1,
    OP_IF_ICMPGE = 0xA2, OP_IF_ICMPGT = 0xA3, OP_IF_ICMPLE = 0xA4,
    OP_IF_ACMPEQ = 0xA5, OP_IF_ACMPNE = 0xA6,
    OP_GOTO = 0xA7, OP_TABLESWITCH = 0xAA, OP_LOOKUPSWITCH = 0xAB,
    OP_IRETURN = 0xAC, OP_LRETURN = 0xAD, OP_FRETURN = 0xAE, OP_DRETURN = 0xAF,
    OP_ARETURN = 0xB0, OP_RETURN = 0xB1,
    OP_GETSTATIC = 0xB2, OP_PUTSTATIC = 0xB3, OP_GETFIELD = 0xB4, OP_PUTFIELD = 0xB5,
    OP_INVOKEVIRTUAL = 0xB6, OP_INVOKESPECIAL = 0xB7, OP_INVOKESTATIC = 0xB8, OP_INVOKEINTERFACE = 0xB9,
    OP_NEW = 0xBB, OP_NEWARRAY = 0xBC, OP_ANEWARRAY = 0xBD, OP_ARRAYLENGTH = 0xBE,
    OP_ATHROW = 0xBF, OP_CHECKCAST = 0xC0, OP_INSTANCEOF = 0xC1,
    OP_MONITORENTER = 0xC2, OP_MONITOREXIT = 0xC3, OP_WIDE = 0xC4,
    OP_MULTIANEWARRAY = 0xC5, OP_IFNULL = 0xC6, OP_IFNONNULL = 0xC7, OP_GOTO_W = 0xC8,
};

struct ByteBuf {
    std::vector<uint8_t> data;
    void u1(uint8_t v) { data.push_back(v); }
    void u2(uint16_t v) { data.push_back(v >> 8); data.push_back(v & 0xFF); }
    void u4(uint32_t v) {
        data.push_back((v >> 24) & 0xFF); data.push_back((v >> 16) & 0xFF);
        data.push_back((v >> 8) & 0xFF); data.push_back(v & 0xFF);
    }
    void u8(uint64_t v) { u4(uint32_t(v >> 32)); u4(uint32_t(v)); }
    void bytes(const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        data.insert(data.end(), b, b + n);
    }
    void patch_i2(size_t pos, int16_t v) {
        data[pos] = static_cast<uint8_t>((v >> 8) & 0xFF);
        data[pos + 1] = static_cast<uint8_t>(v & 0xFF);
    }
    void patch_i4(size_t pos, int32_t v) {
        data[pos] = static_cast<uint8_t>((v >> 24) & 0xFF);
        data[pos + 1] = static_cast<uint8_t>((v >> 16) & 0xFF);
        data[pos + 2] = static_cast<uint8_t>((v >> 8) & 0xFF);
        data[pos + 3] = static_cast<uint8_t>(v & 0xFF);
    }
    size_t size() const { return data.size(); }
};

struct SvHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
    size_t operator()(const std::string& s) const noexcept { return std::hash<std::string_view>{}(s); }
    size_t operator()(const char* s) const noexcept { return std::hash<std::string_view>{}(s); }
};
struct SvEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
};

// Encode UTF-8 (which may already contain 3-byte CESU-8 surrogates from \uD800..\uDFFF)
// into JVM Modified UTF-8 (0x00 -> 0xC0 0x80; 4-byte UTF-8 -> 6-byte CESU-8 surrogate pair).
static std::string_view to_mutf8(std::string_view s, std::string& scratch) {
    bool needs = false;
    for (unsigned char c : s) {
        if (c == 0x00 || c >= 0xF0) { needs = true; break; }
    }
    if (!needs) return s;
    scratch.clear();
    scratch.reserve(s.size() + 8);
    const size_t n = s.size();
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0x00) {
            scratch.push_back(static_cast<char>(0xC0));
            scratch.push_back(static_cast<char>(0x80));
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            uint32_t cp = ((uint32_t(c) & 0x07) << 18) |
                          ((uint32_t(static_cast<unsigned char>(s[i + 1])) & 0x3F) << 12) |
                          ((uint32_t(static_cast<unsigned char>(s[i + 2])) & 0x3F) << 6) |
                          (uint32_t(static_cast<unsigned char>(s[i + 3])) & 0x3F);
            i += 3;
            if (cp >= 0x10000 && cp <= 0x10FFFF) {
                cp -= 0x10000;
                uint32_t hi = 0xD800 | (cp >> 10);
                uint32_t lo = 0xDC00 | (cp & 0x3FF);
                auto emit3 = [&](uint32_t u) {
                    scratch.push_back(static_cast<char>(0xE0 | ((u >> 12) & 0x0F)));
                    scratch.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
                    scratch.push_back(static_cast<char>(0x80 | (u & 0x3F)));
                };
                emit3(hi);
                emit3(lo);
            }
        } else {
            scratch.push_back(static_cast<char>(c));
        }
    }
    return scratch;
}

static int32_t java_string_hash(std::string_view s) {
    std::string scratch;
    std::string_view m = to_mutf8(s, scratch);
    auto u16 = mutf8_to_utf16(m);
    uint32_t h = 0;
    for (uint16_t c : u16) h = h * 31u + c;
    return static_cast<int32_t>(h);
}

struct CpSym {
    uint8_t tag = 0;
    uint16_t i1 = 0;
    uint16_t i2 = 0;
    uint32_t str_id = 0; // index into utf8_pool_ for tag == 1
};

class ConstPool {
public:
    ConstPool() {
        buf_.data.reserve(512);
        syms_.reserve(64);
        syms_.push_back({}); // index 0 unused
        utf8_.reserve(64);
        classes_.reserve(16);
        strings_.reserve(16);
        nats_.reserve(32);
        members_.reserve(32);
    }

    uint16_t utf8(std::string_view s) {
        std::string_view m = to_mutf8(s, mutf8_scratch_);
        auto it = utf8_.find(m);
        if (it != utf8_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(1);
        buf_.u2(uint16_t(m.size()));
        buf_.bytes(m.data(), m.size());
        uint32_t sid = static_cast<uint32_t>(utf8_pool_.size());
        utf8_pool_.emplace_back(m);
        syms_.push_back({1, 0, 0, sid});
        utf8_.emplace(utf8_pool_.back(), idx);
        return idx;
    }
    uint16_t int_val(int32_t v) {
        auto it = ints_.find(v);
        if (it != ints_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(3); buf_.u4(uint32_t(v));
        syms_.push_back({3, 0, 0, 0});
        ints_[v] = idx;
        return idx;
    }
    uint16_t float_bits(uint32_t bits) {
        auto it = floats_.find(bits);
        if (it != floats_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(4); buf_.u4(bits);
        syms_.push_back({4, 0, 0, 0});
        floats_[bits] = idx;
        return idx;
    }
    uint16_t float_val(float v) {
        uint32_t bits = 0; std::memcpy(&bits, &v, 4);
        return float_bits(bits);
    }
    uint16_t long_val(int64_t v) {
        auto it = longs_.find(v);
        if (it != longs_.end()) return it->second;
        uint16_t idx = next_idx_;
        next_idx_ += 2;
        buf_.u1(5); buf_.u8(uint64_t(v));
        syms_.push_back({5, 0, 0, 0});
        syms_.push_back({0, 0, 0, 0});
        longs_[v] = idx;
        return idx;
    }
    uint16_t double_bits(uint64_t bits) {
        auto it = doubles_.find(bits);
        if (it != doubles_.end()) return it->second;
        uint16_t idx = next_idx_;
        next_idx_ += 2;
        buf_.u1(6); buf_.u8(bits);
        syms_.push_back({6, 0, 0, 0});
        syms_.push_back({0, 0, 0, 0});
        doubles_[bits] = idx;
        return idx;
    }
    uint16_t double_val(double v) {
        uint64_t bits = 0; std::memcpy(&bits, &v, 8);
        return double_bits(bits);
    }
    uint16_t class_ref(std::string_view internal_name) {
        uint16_t ni = utf8(internal_name);
        auto it = classes_.find(ni);
        if (it != classes_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(7); buf_.u2(ni);
        syms_.push_back({7, ni, 0, 0});
        classes_[ni] = idx;
        return idx;
    }
    uint16_t string_val(std::string_view s) {
        uint16_t ui = utf8(s);
        auto it = strings_.find(ui);
        if (it != strings_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(8); buf_.u2(ui);
        syms_.push_back({8, ui, 0, 0});
        strings_[ui] = idx;
        return idx;
    }
    uint16_t name_and_type(std::string_view name, std::string_view desc) {
        uint16_t ni = utf8(name);
        uint16_t di = utf8(desc);
        uint32_t key = (uint32_t(ni) << 16) | di;
        auto it = nats_.find(key);
        if (it != nats_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(12); buf_.u2(ni); buf_.u2(di);
        syms_.push_back({12, ni, di, 0});
        nats_[key] = idx;
        return idx;
    }
    uint16_t member_ref(uint8_t tag, std::string_view owner, std::string_view name, std::string_view desc) {
        uint16_t ci = class_ref(owner);
        uint16_t nti = name_and_type(name, desc);
        uint64_t key = (uint64_t(tag) << 32) | (uint64_t(ci) << 16) | nti;
        auto it = members_.find(key);
        if (it != members_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(tag); buf_.u2(ci); buf_.u2(nti);
        syms_.push_back({tag, ci, nti, 0});
        members_[key] = idx;
        return idx;
    }
    uint16_t field_ref(std::string_view o, std::string_view n, std::string_view d) { return member_ref(9, o, n, d); }
    uint16_t method_ref(std::string_view o, std::string_view n, std::string_view d) { return member_ref(10, o, n, d); }
    uint16_t iface_method_ref(std::string_view o, std::string_view n, std::string_view d) { return member_ref(11, o, n, d); }

    uint8_t tag_of(uint16_t idx) const { return idx < syms_.size() ? syms_[idx].tag : 0; }
    const std::string& utf8_of(uint16_t idx) const {
        static const std::string kEmpty;
        if (idx < syms_.size() && syms_[idx].tag == 1) return utf8_pool_[syms_[idx].str_id];
        return kEmpty;
    }
    const std::string& class_name_of(uint16_t idx) const {
        static const std::string kEmpty;
        if (idx < syms_.size() && syms_[idx].tag == 7) return utf8_of(syms_[idx].i1);
        return kEmpty;
    }
    void member_of(uint16_t idx, std::string_view& owner, std::string_view& name, std::string_view& desc) const {
        if (idx < syms_.size()) {
            const auto& s = syms_[idx];
            if (s.tag == 9 || s.tag == 10 || s.tag == 11) {
                owner = class_name_of(s.i1);
                if (s.i2 < syms_.size() && syms_[s.i2].tag == 12) {
                    name = utf8_of(syms_[s.i2].i1);
                    desc = utf8_of(syms_[s.i2].i2);
                    return;
                }
            }
        }
        owner = name = desc = {};
    }

    uint16_t count() const { return next_idx_; }
    const ByteBuf& buffer() const { return buf_; }

private:
    uint16_t next_idx_ = 1;
    ByteBuf buf_;
    std::string mutf8_scratch_;
    std::vector<std::string> utf8_pool_;
    std::vector<CpSym> syms_;
    std::unordered_map<std::string, uint16_t, SvHash, SvEq> utf8_;
    std::unordered_map<uint16_t, uint16_t> classes_, strings_;
    std::unordered_map<uint32_t, uint16_t> nats_;
    std::unordered_map<uint64_t, uint16_t> members_;
    std::unordered_map<int32_t, uint16_t> ints_;
    std::unordered_map<uint32_t, uint16_t> floats_;
    std::unordered_map<int64_t, uint16_t> longs_;
    std::unordered_map<uint64_t, uint16_t> doubles_;
};

struct Label {
    int pos = -1;
    struct Patch { size_t branch_op_pos; size_t offset_pos; bool is_i4; };
    std::vector<Patch> patches;
};

struct ExEntry {
    uint16_t start_pc, end_pc, handler_pc, catch_type_idx;
};

struct LineEntry {
    uint16_t pc, line;
};

struct LocalSlot {
    std::string name;
    std::string desc;
    int slot = 0;
};

struct LoopTarget {
    std::string label;
    int break_lbl = -1;
    int cont_lbl = -1;
    size_t unwind_depth = 0;
};

struct SwitchExprTarget {
    int res_slot = -1;
    std::string res_desc;
    int end_lbl = -1;
    size_t unwind_depth = 0;
    bool need_result = true;
};

struct UnwindEntry {
    enum Kind : uint8_t { Finally, Monitor, TwrClose } kind = Finally;
    const Stmt* finally_stmt = nullptr;
    int slot = -1;
    size_t try_depth = 0;
};

struct ActiveTry {
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    uint32_t cur_start = 0;
    bool open = false;
};

struct BuiltMethod {
    uint16_t access_flags = 0;
    std::string name;
    std::string desc;
    bool is_static = false;
    bool is_ctor = false;
    bool has_code = false;
    uint16_t max_stack = 0;
    uint16_t max_locals = 0;
    std::vector<uint8_t> code;
    std::vector<ExEntry> exceptions;
    std::vector<LineEntry> lines;
    ByteBuf extra_attrs;
    uint16_t extra_attr_count = 0;
};

static inline uint16_t rd_u2_b(const std::vector<uint8_t>& b, size_t pc) {
    return static_cast<uint16_t>((uint16_t(b[pc]) << 8) | b[pc + 1]);
}
static inline int16_t rd_i2_b(const std::vector<uint8_t>& b, size_t pc) {
    return static_cast<int16_t>(rd_u2_b(b, pc));
}
static inline int32_t rd_i4_b(const std::vector<uint8_t>& b, size_t pc) {
    return (int32_t(b[pc]) << 24) | (int32_t(b[pc + 1]) << 16) |
           (int32_t(b[pc + 2]) << 8) | int32_t(b[pc + 3]);
}

static size_t decoded_insn_len(const std::vector<uint8_t>& bc, size_t pc) {
    uint8_t op = bc[pc];
    switch (op) {
        case OP_BIPUSH: case OP_LDC: case OP_NEWARRAY:
        case OP_ILOAD: case OP_LLOAD: case OP_FLOAD: case OP_DLOAD: case OP_ALOAD:
        case OP_ISTORE: case OP_LSTORE: case OP_FSTORE: case OP_DSTORE: case OP_ASTORE:
        case 0xA9:
            return 2;
        case OP_SIPUSH: case OP_LDC_W: case OP_LDC2_W: case OP_IINC:
        case OP_IFEQ: case OP_IFNE: case OP_IFLT: case OP_IFGE: case OP_IFGT: case OP_IFLE:
        case OP_IF_ICMPEQ: case OP_IF_ICMPNE: case OP_IF_ICMPLT:
        case OP_IF_ICMPGE: case OP_IF_ICMPGT: case OP_IF_ICMPLE:
        case OP_IF_ACMPEQ: case OP_IF_ACMPNE:
        case OP_GOTO: case 0xA8:
        case OP_GETSTATIC: case OP_PUTSTATIC: case OP_GETFIELD: case OP_PUTFIELD:
        case OP_INVOKEVIRTUAL: case OP_INVOKESPECIAL: case OP_INVOKESTATIC:
        case OP_NEW: case OP_ANEWARRAY: case OP_CHECKCAST: case OP_INSTANCEOF:
        case OP_IFNULL: case OP_IFNONNULL:
            return 3;
        case OP_MULTIANEWARRAY:
            return 4;
        case OP_INVOKEINTERFACE: case 0xBA: case OP_GOTO_W: case 0xC9:
            return 5;
        case OP_TABLESWITCH: {
            size_t p = (pc + 4) & ~size_t(3);
            int32_t lo = rd_i4_b(bc, p + 4), hi = rd_i4_b(bc, p + 8);
            return (p - pc) + 12 + size_t(int64_t(hi) - int64_t(lo) + 1) * 4;
        }
        case OP_LOOKUPSWITCH: {
            size_t p = (pc + 4) & ~size_t(3);
            int32_t np = rd_i4_b(bc, p + 4);
            return (p - pc) + 8 + size_t(np) * 8;
        }
        case OP_WIDE:
            return (pc + 1 < bc.size() && bc[pc + 1] == OP_IINC) ? 6 : 4;
        default:
            return 1;
    }
}

static bool is_cond_branch_op(uint8_t op) {
    return (op >= OP_IFEQ && op <= OP_IF_ACMPNE) || op == OP_IFNULL || op == OP_IFNONNULL;
}

static uint8_t invert_cond_branch(uint8_t op) {
    if (op >= OP_IFEQ && op <= OP_IF_ACMPNE) {
        return ((op - OP_IFEQ) & 1) ? static_cast<uint8_t>(op - 1) : static_cast<uint8_t>(op + 1);
    }
    if (op == OP_IFNULL) return OP_IFNONNULL;
    if (op == OP_IFNONNULL) return OP_IFNULL;
    return op;
}

// VerificationTypeInfo for StackMapTable (JVMS §4.7.4)
struct VType {
    enum Tag : uint8_t {
        Top = 0, Integer = 1, Float = 2, Double = 3, Long = 4,
        Null = 5, UninitThis = 6, Object = 7, Uninit = 8
    } tag = Top;
    uint16_t data = 0; // cp_class_idx for Object, new_pc for Uninit
    bool operator==(const VType& o) const { return tag == o.tag && data == o.data; }
    bool operator!=(const VType& o) const { return !(*this == o); }
    bool is_wide() const { return tag == Long || tag == Double; }
};

static VType vtype_from_desc(std::string_view d, ConstPool& cp) {
    if (d == "J") return {VType::Long, 0};
    if (d == "D") return {VType::Double, 0};
    if (d == "F") return {VType::Float, 0};
    if (d == "Z" || d == "B" || d == "C" || d == "S" || d == "I") return {VType::Integer, 0};
    if (!d.empty() && d[0] == '[') return {VType::Object, cp.class_ref(d)};
    if (d.size() >= 2 && d[0] == 'L' && d.back() == ';') return {VType::Object, cp.class_ref(d.substr(1, d.size() - 2))};
    return {VType::Top, 0};
}

static VType merge_vtype(VType a, VType b, ConstPool& cp, const Classpath& classpath) {
    if (a == b) return a;
    if (a.tag == VType::Top || b.tag == VType::Top) return {VType::Top, 0};
    if (a.tag == VType::Null && (b.tag == VType::Object || b.tag == VType::Null || b.tag == VType::Uninit || b.tag == VType::UninitThis)) return b;
    if (b.tag == VType::Null && (a.tag == VType::Object || a.tag == VType::Null || a.tag == VType::Uninit || a.tag == VType::UninitThis)) return a;
    if (a.tag == VType::Object && b.tag == VType::Object) {
        const std::string& na = cp.class_name_of(a.data);
        const std::string& nb = cp.class_name_of(b.data);
        if (na == nb) return a;
        if (na == "java/lang/Object" || nb == "java/lang/Object") {
            return {VType::Object, cp.class_ref("java/lang/Object")};
        }
        if ((!na.empty() && na[0] == '[') || (!nb.empty() && nb[0] == '[')) {
            return {VType::Object, cp.class_ref("java/lang/Object")};
        }
        const ClassSummary* ca = classpath.find_class(na);
        const ClassSummary* cb = classpath.find_class(nb);
        if ((ca && (ca->access_flags & ACC_INTERFACE)) || (cb && (cb->access_flags & ACC_INTERFACE))) {
            if (classpath.is_subtype(na, nb)) return b;
            if (classpath.is_subtype(nb, na)) return a;
            return {VType::Object, cp.class_ref("java/lang/Object")};
        }
        std::unordered_set<std::string> ancestors;
        std::string cur = na;
        for (int i = 0; i < 64 && !cur.empty(); ++i) {
            ancestors.insert(cur);
            const ClassSummary* cs = classpath.find_class(cur);
            if (!cs || cs->super_name.empty()) break;
            cur = cs->super_name;
        }
        cur = nb;
        for (int i = 0; i < 64 && !cur.empty(); ++i) {
            if (ancestors.count(cur)) return {VType::Object, cp.class_ref(cur)};
            const ClassSummary* cs = classpath.find_class(cur);
            if (!cs || cs->super_name.empty()) break;
            cur = cs->super_name;
        }
        return {VType::Object, cp.class_ref("java/lang/Object")};
    }
    return {VType::Top, 0};
}

// Peephole optimizer + dead-code elimination + branch relaxation (returns relaxed bytecode & remapped exceptions/lines)
static void optimize_bytecode(
    std::vector<uint8_t>& bc,
    std::vector<ExEntry>& exceptions,
    std::vector<LineEntry>& lines,
    bool ensure_void_return) {
    if (bc.empty()) {
        if (ensure_void_return) bc.push_back(OP_RETURN);
        return;
    }

    struct Insn {
        uint8_t op = 0;
        size_t orig_pc = 0;
        bool dead = false;
        uint8_t raw[6] = {0};
        uint8_t raw_len = 0;
        // For branch/goto/switch (targets stored as instruction indices; npos = end-of-code sentinel)
        bool is_branch = false; // 2-byte rel (cond or goto) or 4-byte goto_w
        bool is_switch = false;
        int target = -1; // index into insns; -2 means original target was >= bc.size()
        int32_t sw_lo = 0, sw_hi = 0;
        std::vector<int32_t> sw_keys;
        std::vector<int> sw_targets;
        int sw_default = -1;
        size_t new_pc = 0;
        size_t new_len = 0;
    };

    std::vector<Insn> insns;
    insns.reserve(bc.size() / 2 + 4);
    std::vector<int> pc_to_idx(bc.size() + 1, -1);

    for (size_t pc = 0; pc < bc.size(); ) {
        size_t len = decoded_insn_len(bc, pc);
        if (pc + len > bc.size()) len = bc.size() - pc;
        int idx = static_cast<int>(insns.size());
        pc_to_idx[pc] = idx;
        Insn in;
        in.op = bc[pc];
        in.orig_pc = pc;
        if (is_cond_branch_op(in.op) || in.op == OP_GOTO) {
            in.is_branch = true;
            in.target = static_cast<int>(int32_t(pc) + rd_i2_b(bc, pc + 1)); // temp orig pc
        } else if (in.op == OP_GOTO_W) {
            in.is_branch = true;
            in.target = static_cast<int>(int32_t(pc) + rd_i4_b(bc, pc + 1));
        } else if (in.op == OP_TABLESWITCH) {
            in.is_switch = true;
            size_t p = (pc + 4) & ~size_t(3);
            in.sw_default = static_cast<int>(int32_t(pc) + rd_i4_b(bc, p));
            in.sw_lo = rd_i4_b(bc, p + 4);
            in.sw_hi = rd_i4_b(bc, p + 8);
            int64_t cnt = int64_t(in.sw_hi) - int64_t(in.sw_lo) + 1;
            in.sw_targets.reserve(size_t(cnt));
            for (int64_t k = 0; k < cnt; ++k) {
                in.sw_targets.push_back(static_cast<int>(int32_t(pc) + rd_i4_b(bc, p + 12 + size_t(k) * 4)));
            }
        } else if (in.op == OP_LOOKUPSWITCH) {
            in.is_switch = true;
            size_t p = (pc + 4) & ~size_t(3);
            in.sw_default = static_cast<int>(int32_t(pc) + rd_i4_b(bc, p));
            int32_t np = rd_i4_b(bc, p + 4);
            in.sw_keys.reserve(size_t(np));
            in.sw_targets.reserve(size_t(np));
            for (int32_t k = 0; k < np; ++k) {
                in.sw_keys.push_back(rd_i4_b(bc, p + 8 + size_t(k) * 8));
                in.sw_targets.push_back(static_cast<int>(int32_t(pc) + rd_i4_b(bc, p + 8 + size_t(k) * 8 + 4)));
            }
        } else {
            in.raw_len = static_cast<uint8_t>(std::min<size_t>(len, 6));
            for (uint8_t k = 0; k < in.raw_len; ++k) in.raw[k] = bc[pc + k];
        }
        insns.push_back(std::move(in));
        pc += len;
    }
    const int n = static_cast<int>(insns.size());
    pc_to_idx[bc.size()] = n; // sentinel end

    auto map_pc = [&](int orig) -> int {
        if (orig < 0) return 0;
        if (size_t(orig) >= bc.size()) return n;
        int m = pc_to_idx[orig];
        if (m >= 0) return m;
        // Fallback: next valid instruction
        for (size_t p = size_t(orig); p <= bc.size(); ++p) {
            if (pc_to_idx[p] >= 0) return pc_to_idx[p];
        }
        return n;
    };

    for (auto& in : insns) {
        if (in.is_branch) in.target = map_pc(in.target);
        if (in.is_switch) {
            in.sw_default = map_pc(in.sw_default);
            for (int& t : in.sw_targets) t = map_pc(t);
        }
    }

    struct ExIdx { int s, e, h; uint16_t catch_idx; };
    std::vector<ExIdx> exs;
    exs.reserve(exceptions.size());
    for (const auto& ex : exceptions) {
        int si = map_pc(ex.start_pc), ei = map_pc(ex.end_pc), hi = map_pc(ex.handler_pc);
        if (si < ei && hi < n) exs.push_back({si, ei, hi, ex.catch_type_idx});
    }
    struct LnIdx { int i; uint16_t line; };
    std::vector<LnIdx> lns;
    lns.reserve(lines.size());
    for (const auto& ln : lines) lns.push_back({map_pc(ln.pc), ln.line});

    auto can_fallthrough = [](uint8_t op) -> bool {
        return !(op == OP_GOTO || op == OP_GOTO_W || op == OP_TABLESWITCH || op == OP_LOOKUPSWITCH ||
                 (op >= OP_IRETURN && op <= OP_RETURN) || op == OP_ATHROW);
    };
    auto next_live = [&](int i) -> int {
        for (int j = i + 1; j < n; ++j) if (!insns[j].dead) return j;
        return n;
    };

    auto run_reachability = [&]() {
        std::vector<uint8_t> vis(size_t(n), 0);
        std::vector<int> q;
        q.reserve(size_t(n));
        auto push = [&](int i) {
            while (i < n && insns[i].dead) ++i;
            if (i >= 0 && i < n && !vis[i]) { vis[i] = 1; q.push_back(i); }
        };
        push(0);
        for (size_t qi = 0; qi < q.size(); ++qi) {
            int i = q[qi];
            const auto& in = insns[i];
            if (in.is_branch) push(in.target);
            if (in.is_switch) {
                push(in.sw_default);
                for (int t : in.sw_targets) push(t);
            }
            if (can_fallthrough(in.op)) push(next_live(i));
            // Activate any exception handler covering this reachable instruction
            for (const auto& ex : exs) {
                if (i >= ex.s && i < ex.e) push(ex.h);
            }
        }
        for (int i = 0; i < n; ++i) {
            if (!vis[i]) insns[i].dead = true;
        }
    };

    auto is_pure_push1 = [](const Insn& in) -> bool {
        uint8_t op = in.op;
        if (op == OP_ACONST_NULL || (op >= OP_ICONST_M1 && op <= OP_ICONST_5) ||
            (op >= OP_FCONST_0 && op <= OP_FCONST_2) || op == OP_BIPUSH || op == OP_SIPUSH ||
            op == OP_LDC || op == OP_LDC_W) return true;
        if (op == OP_ILOAD || op == OP_FLOAD || op == OP_ALOAD) return true;
        if ((op >= OP_ILOAD_0 && op <= OP_ILOAD_0 + 3) ||
            (op >= OP_FLOAD_0 && op <= OP_FLOAD_0 + 3) ||
            (op >= OP_ALOAD_0 && op <= OP_ALOAD_0 + 3)) return true;
        return false;
    };
    auto is_pure_push2 = [](const Insn& in) -> bool {
        uint8_t op = in.op;
        if (op == OP_LCONST_0 || op == OP_LCONST_1 || op == OP_DCONST_0 || op == OP_DCONST_1 ||
            op == OP_LDC2_W || op == OP_LLOAD || op == OP_DLOAD) return true;
        if ((op >= OP_LLOAD_0 && op <= OP_LLOAD_0 + 3) ||
            (op >= OP_DLOAD_0 && op <= OP_DLOAD_0 + 3)) return true;
        return false;
    };

    // Strip initial NOPs
    for (int i = 0; i < n; ++i) if (insns[i].op == OP_NOP) insns[i].dead = true;
    run_reachability();

    for (int iter = 0; iter < 4; ++iter) {
        bool changed = false;
        bool cfg_changed = false;
        std::vector<uint8_t> is_tgt(size_t(n) + 1, 0);
        auto resolve_tgt = [&](int t) -> int {
            while (t < n && insns[t].dead) ++t;
            return t;
        };
        // Jump-to-jump threading & target marking
        for (int i = 0; i < n; ++i) {
            if (insns[i].dead) continue;
            auto thread = [&](int& t) {
                int cur = resolve_tgt(t);
                for (int hops = 0; hops < 8 && cur < n && (insns[cur].op == OP_GOTO || insns[cur].op == OP_GOTO_W); ++hops) {
                    int nxt = resolve_tgt(insns[cur].target);
                    if (nxt == cur) break;
                    cur = nxt;
                }
                if (cur != t) { t = cur; changed = true; cfg_changed = true; }
                is_tgt[cur] = 1;
            };
            if (insns[i].is_branch) thread(insns[i].target);
            if (insns[i].is_switch) {
                thread(insns[i].sw_default);
                for (int& t : insns[i].sw_targets) thread(t);
            }
        }
        std::vector<uint8_t> is_ex_b(size_t(n) + 1, 0);
        for (const auto& ex : exs) {
            is_tgt[resolve_tgt(ex.h)] = 1;
            is_ex_b[ex.s] = 1;
            is_ex_b[ex.e] = 1;
        }

        for (int i = 0; i < n; ++i) {
            if (insns[i].dead) continue;
            int j = next_live(i);
            // 1. Remove `goto next_live`
            if ((insns[i].op == OP_GOTO || insns[i].op == OP_GOTO_W) && resolve_tgt(insns[i].target) == j) {
                insns[i].dead = true; changed = true; cfg_changed = true; continue;
            }
            if (j >= n) continue;
            int k = next_live(j);
            // 2. `if_cond L1; goto L2; L1:` -> `if_not_cond L2; L1:`
            if (is_cond_branch_op(insns[i].op) && !is_tgt[j] &&
                (insns[j].op == OP_GOTO || insns[j].op == OP_GOTO_W) &&
                resolve_tgt(insns[i].target) == k) {
                insns[i].op = invert_cond_branch(insns[i].op);
                insns[i].target = insns[j].target;
                insns[j].dead = true; changed = true; cfg_changed = true; continue;
            }
            // 3. `pure_push1; pop` -> delete both
            if (is_pure_push1(insns[i]) && insns[j].op == OP_POP && !is_tgt[j] && !is_ex_b[j]) {
                insns[i].dead = true; insns[j].dead = true; changed = true; continue;
            }
            // 4. `pure_push2; pop2` -> delete both
            if (is_pure_push2(insns[i]) && insns[j].op == OP_POP2 && !is_tgt[j] && !is_ex_b[j]) {
                insns[i].dead = true; insns[j].dead = true; changed = true; continue;
            }
            // 5. `i2b; i2b`, `i2c; i2c`, `i2s; i2s`
            if ((insns[i].op == OP_I2B || insns[i].op == OP_I2C || insns[i].op == OP_I2S) &&
                insns[j].op == insns[i].op && !is_tgt[j]) {
                insns[j].dead = true; changed = true; continue;
            }
            // 6. `iconst_1; ixor; ifeq/ifne L` -> `ifne/ifeq L`
            if (k < n && insns[i].op == OP_ICONST_1 && insns[j].op == OP_IXOR &&
                (insns[k].op == OP_IFEQ || insns[k].op == OP_IFNE) && !is_tgt[j] && !is_tgt[k]) {
                insns[i].dead = true; insns[j].dead = true;
                insns[k].op = (insns[k].op == OP_IFEQ) ? OP_IFNE : OP_IFEQ;
                changed = true; continue;
            }
            // 7. `store s; load s` (for s >= 4, 2-byte form) -> `dup[2]; store s` (saves 1 byte)
            if (!is_tgt[j] && !is_ex_b[j] && insns[i].raw_len == 2 && insns[j].raw_len == 2 &&
                insns[i].raw[1] == insns[j].raw[1]) {
                uint8_t so = insns[i].op, lo = insns[j].op;
                if ((so == OP_ISTORE && lo == OP_ILOAD) ||
                    (so == OP_FSTORE && lo == OP_FLOAD) ||
                    (so == OP_ASTORE && lo == OP_ALOAD)) {
                    insns[j].op = so; insns[j].raw[0] = so;
                    insns[i].op = OP_DUP; insns[i].raw[0] = OP_DUP; insns[i].raw_len = 1;
                    changed = true; continue;
                }
                if ((so == OP_LSTORE && lo == OP_LLOAD) ||
                    (so == OP_DSTORE && lo == OP_DLOAD)) {
                    insns[j].op = so; insns[j].raw[0] = so;
                    insns[i].op = OP_DUP2; insns[i].raw[0] = OP_DUP2; insns[i].raw_len = 1;
                    changed = true; continue;
                }
            }
            // 8. `iconst_0; if_icmp* L` -> `if* L`
            if (insns[i].op == OP_ICONST_0 && !is_tgt[j] &&
                insns[j].op >= OP_IF_ICMPEQ && insns[j].op <= OP_IF_ICMPLE) {
                insns[i].dead = true;
                insns[j].op = static_cast<uint8_t>(OP_IFEQ + (insns[j].op - OP_IF_ICMPEQ));
                changed = true; continue;
            }
            // 9. `aconst_null; if_acmpeq/ne L` -> `ifnull/ifnonnull L`
            if (insns[i].op == OP_ACONST_NULL && !is_tgt[j] &&
                (insns[j].op == OP_IF_ACMPEQ || insns[j].op == OP_IF_ACMPNE)) {
                insns[i].dead = true;
                insns[j].op = (insns[j].op == OP_IF_ACMPEQ) ? OP_IFNULL : OP_IFNONNULL;
                changed = true; continue;
            }
        }
        if (cfg_changed) run_reachability();
        if (!changed) break;
    }

    // Check if end-of-code sentinel `n` is still referenced by a live branch or fallthrough
    bool end_reachable = false;
    int last_live = -1;
    for (int i = 0; i < n; ++i) {
        if (insns[i].dead) continue;
        last_live = i;
        auto is_end = [&](int t) { while (t < n && insns[t].dead) ++t; return t >= n; };
        if (insns[i].is_branch && is_end(insns[i].target)) end_reachable = true;
        if (insns[i].is_switch) {
            if (is_end(insns[i].sw_default)) end_reachable = true;
            for (int t : insns[i].sw_targets) if (is_end(t)) end_reachable = true;
        }
    }
    if (last_live < 0 || can_fallthrough(insns[last_live].op)) end_reachable = true;

    // Layout with branch relaxation (upgrade goto -> goto_w if offset overflows int16)
    size_t end_pc = 0;
    for (int pass = 0; pass < 8; ++pass) {
        size_t pc = 0;
        for (int i = 0; i < n; ++i) {
            insns[i].new_pc = pc;
            if (insns[i].dead) { insns[i].new_len = 0; continue; }
            if (insns[i].op == OP_GOTO_W) insns[i].new_len = 5;
            else if (insns[i].is_branch) insns[i].new_len = 3;
            else if (insns[i].op == OP_TABLESWITCH) {
                size_t p = (pc + 4) & ~size_t(3);
                insns[i].new_len = (p - pc) + 12 + insns[i].sw_targets.size() * 4;
            } else if (insns[i].op == OP_LOOKUPSWITCH) {
                size_t p = (pc + 4) & ~size_t(3);
                insns[i].new_len = (p - pc) + 8 + insns[i].sw_targets.size() * 8;
            } else {
                insns[i].new_len = insns[i].raw_len;
            }
            pc += insns[i].new_len;
        }
        end_pc = pc;
        bool grew = false;
        auto target_pc = [&](int t) -> size_t {
            while (t < n && insns[t].dead) ++t;
            return t < n ? insns[t].new_pc : end_pc;
        };
        for (int i = 0; i < n; ++i) {
            if (insns[i].dead || insns[i].op != OP_GOTO) continue;
            int32_t rel = int32_t(target_pc(insns[i].target)) - int32_t(insns[i].new_pc);
            if (rel < -32768 || rel > 32767) { insns[i].op = OP_GOTO_W; grew = true; }
        }
        if (!grew) break;
    }

    auto target_pc = [&](int t) -> size_t {
        while (t < n && insns[t].dead) ++t;
        return t < n ? insns[t].new_pc : end_pc;
    };

    ByteBuf out;
    out.data.reserve(end_pc + 4);
    for (int i = 0; i < n; ++i) {
        const auto& in = insns[i];
        if (in.dead) continue;
        if (in.op == OP_GOTO_W) {
            int32_t rel = int32_t(target_pc(in.target)) - int32_t(in.new_pc);
            out.u1(OP_GOTO_W); out.u4(uint32_t(rel));
        } else if (in.is_branch) {
            int32_t rel = int32_t(target_pc(in.target)) - int32_t(in.new_pc);
            out.u1(in.op); out.u2(uint16_t(int16_t(rel)));
        } else if (in.op == OP_TABLESWITCH) {
            out.u1(OP_TABLESWITCH);
            while (out.size() % 4 != 0) out.u1(0);
            out.u4(uint32_t(int32_t(target_pc(in.sw_default)) - int32_t(in.new_pc)));
            out.u4(uint32_t(in.sw_lo));
            out.u4(uint32_t(in.sw_hi));
            for (int t : in.sw_targets) out.u4(uint32_t(int32_t(target_pc(t)) - int32_t(in.new_pc)));
        } else if (in.op == OP_LOOKUPSWITCH) {
            out.u1(OP_LOOKUPSWITCH);
            while (out.size() % 4 != 0) out.u1(0);
            out.u4(uint32_t(int32_t(target_pc(in.sw_default)) - int32_t(in.new_pc)));
            out.u4(uint32_t(in.sw_targets.size()));
            for (size_t k = 0; k < in.sw_targets.size(); ++k) {
                out.u4(uint32_t(in.sw_keys[k]));
                out.u4(uint32_t(int32_t(target_pc(in.sw_targets[k])) - int32_t(in.new_pc)));
            }
        } else {
            out.bytes(in.raw, in.raw_len);
        }
    }
    if (end_reachable && ensure_void_return) {
        out.u1(OP_RETURN);
    } else if (out.size() == 0) {
        out.u1(OP_RETURN);
    }

    // Remap exceptions
    exceptions.clear();
    for (const auto& ex : exs) {
        size_t ns = target_pc(ex.s), ne = target_pc(ex.e), nh = target_pc(ex.h);
        if (ns < ne && nh < out.size()) {
            exceptions.push_back({uint16_t(ns), uint16_t(ne), uint16_t(nh), ex.catch_idx});
        }
    }

    // Remap & deduplicate line numbers (keep latest line per PC, drop consecutive duplicate lines)
    std::vector<LineEntry> new_lines;
    new_lines.reserve(lns.size());
    for (const auto& ln : lns) {
        size_t np = target_pc(ln.i);
        if (np >= out.size()) continue;
        if (!new_lines.empty() && new_lines.back().pc == uint16_t(np)) {
            new_lines.back().line = ln.line;
        } else if (new_lines.empty() || new_lines.back().line != ln.line) {
            new_lines.push_back({uint16_t(np), ln.line});
        }
    }
    lines = std::move(new_lines);
    bc = std::move(out.data);
}

// Fast zero-alloc stack-depth-only analyzer for classfile v49 methods (no StackMapTable needed).
static uint16_t compute_max_stack_fast(const BuiltMethod& m, const ConstPool& cp) {
    const auto& bc = m.code;
    const size_t n = bc.size();
    if (n == 0) return 2;
    std::vector<int16_t> depth(n, -1);
    std::vector<size_t> q;
    q.reserve(n / 2 + 4);
    int max_d = 0;
    auto push = [&](size_t pc, int d) {
        if (d < 0) d = 0;
        if (d > max_d) max_d = d;
        if (pc < n && depth[pc] < 0) { depth[pc] = int16_t(d); q.push_back(pc); }
    };
    push(0, 0);
    for (const auto& ex : m.exceptions) push(ex.handler_pc, 1);
    for (size_t qi = 0; qi < q.size(); ++qi) {
        size_t pc = q[qi];
        int d = depth[pc];
        if (d > max_d) max_d = d;
        uint8_t op = bc[pc];
        size_t len = decoded_insn_len(bc, pc);
        bool ft = true;
        switch (op) {
            case OP_NOP: case OP_INEG: case OP_LNEG: case OP_FNEG: case OP_DNEG:
            case OP_I2F: case OP_I2B: case OP_I2C: case OP_I2S: case OP_L2D:
            case OP_F2I: case OP_D2L: case OP_IINC: case OP_SWAP:
            case OP_NEWARRAY: case OP_ANEWARRAY: case OP_ARRAYLENGTH:
            case OP_CHECKCAST: case OP_INSTANCEOF: break;
            case OP_ACONST_NULL: case OP_ICONST_M1: case OP_ICONST_0: case OP_ICONST_1:
            case OP_ICONST_2: case OP_ICONST_3: case OP_ICONST_4: case OP_ICONST_5:
            case OP_FCONST_0: case OP_FCONST_1: case OP_FCONST_2:
            case OP_BIPUSH: case OP_SIPUSH: case OP_LDC: case OP_LDC_W:
            case OP_ILOAD: case OP_FLOAD: case OP_ALOAD:
            case OP_ILOAD_0: case OP_ILOAD_0+1: case OP_ILOAD_0+2: case OP_ILOAD_0+3:
            case OP_FLOAD_0: case OP_FLOAD_0+1: case OP_FLOAD_0+2: case OP_FLOAD_0+3:
            case OP_ALOAD_0: case OP_ALOAD_0+1: case OP_ALOAD_0+2: case OP_ALOAD_0+3:
            case OP_DUP: case OP_DUP_X1: case OP_DUP_X2:
            case OP_I2L: case OP_I2D: case OP_F2L: case OP_F2D: case OP_NEW:
                d += 1; break;
            case OP_LCONST_0: case OP_LCONST_1: case OP_DCONST_0: case OP_DCONST_1:
            case OP_LDC2_W: case OP_LLOAD: case OP_DLOAD:
            case OP_LLOAD_0: case OP_LLOAD_0+1: case OP_LLOAD_0+2: case OP_LLOAD_0+3:
            case OP_DLOAD_0: case OP_DLOAD_0+1: case OP_DLOAD_0+2: case OP_DLOAD_0+3:
            case OP_DUP2: case OP_DUP2_X1: case OP_DUP2_X2:
                d += 2; break;
            case OP_LALOAD: case OP_DALOAD: break;
            case OP_IALOAD: case OP_FALOAD: case OP_AALOAD: case OP_BALOAD: case OP_CALOAD: case OP_SALOAD:
            case OP_ISTORE: case OP_FSTORE: case OP_ASTORE:
            case OP_ISTORE_0: case OP_ISTORE_0+1: case OP_ISTORE_0+2: case OP_ISTORE_0+3:
            case OP_FSTORE_0: case OP_FSTORE_0+1: case OP_FSTORE_0+2: case OP_FSTORE_0+3:
            case OP_ASTORE_0: case OP_ASTORE_0+1: case OP_ASTORE_0+2: case OP_ASTORE_0+3:
            case OP_POP: case OP_IADD: case OP_FADD: case OP_ISUB: case OP_FSUB:
            case OP_IMUL: case OP_FMUL: case OP_IDIV: case OP_FDIV: case OP_IREM: case OP_FREM:
            case OP_ISHL: case OP_ISHR: case OP_IUSHR: case OP_LSHL: case OP_LSHR: case OP_LUSHR:
            case OP_IAND: case OP_IOR: case OP_IXOR:
            case OP_L2I: case OP_L2F: case OP_D2I: case OP_D2F:
            case OP_FCMPL: case OP_FCMPG: case OP_MONITORENTER: case OP_MONITOREXIT:
                d -= 1; break;
            case OP_LSTORE: case OP_DSTORE:
            case OP_LSTORE_0: case OP_LSTORE_0+1: case OP_LSTORE_0+2: case OP_LSTORE_0+3:
            case OP_DSTORE_0: case OP_DSTORE_0+1: case OP_DSTORE_0+2: case OP_DSTORE_0+3:
            case OP_POP2: case OP_LADD: case OP_DADD: case OP_LSUB: case OP_DSUB:
            case OP_LMUL: case OP_DMUL: case OP_LDIV: case OP_DDIV: case OP_LREM: case OP_DREM:
            case OP_LAND: case OP_LOR: case OP_LXOR:
                d -= 2; break;
            case OP_IASTORE: case OP_FASTORE: case OP_AASTORE: case OP_BASTORE: case OP_CASTORE: case OP_SASTORE:
            case OP_LCMP: case OP_DCMPL: case OP_DCMPG:
                d -= 3; break;
            case OP_LASTORE: case OP_DASTORE:
                d -= 4; break;
            case OP_IFEQ: case OP_IFNE: case OP_IFLT: case OP_IFGE: case OP_IFGT: case OP_IFLE:
            case OP_IFNULL: case OP_IFNONNULL:
                d -= 1; push(size_t(int32_t(pc) + rd_i2_b(bc, pc + 1)), d); break;
            case OP_IF_ICMPEQ: case OP_IF_ICMPNE: case OP_IF_ICMPLT:
            case OP_IF_ICMPGE: case OP_IF_ICMPGT: case OP_IF_ICMPLE:
            case OP_IF_ACMPEQ: case OP_IF_ACMPNE:
                d -= 2; push(size_t(int32_t(pc) + rd_i2_b(bc, pc + 1)), d); break;
            case OP_GOTO:
                push(size_t(int32_t(pc) + rd_i2_b(bc, pc + 1)), d); ft = false; break;
            case OP_GOTO_W:
                push(size_t(int32_t(pc) + rd_i4_b(bc, pc + 1)), d); ft = false; break;
            case OP_TABLESWITCH: {
                d -= 1;
                size_t p = (pc + 4) & ~size_t(3);
                push(size_t(int32_t(pc) + rd_i4_b(bc, p)), d);
                int32_t lo = rd_i4_b(bc, p + 4), hi = rd_i4_b(bc, p + 8);
                for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k)
                    push(size_t(int32_t(pc) + rd_i4_b(bc, p + 12 + size_t(k) * 4)), d);
                ft = false; break;
            }
            case OP_LOOKUPSWITCH: {
                d -= 1;
                size_t p = (pc + 4) & ~size_t(3);
                push(size_t(int32_t(pc) + rd_i4_b(bc, p)), d);
                int32_t np = rd_i4_b(bc, p + 4);
                for (int32_t k = 0; k < np; ++k)
                    push(size_t(int32_t(pc) + rd_i4_b(bc, p + 8 + size_t(k) * 8 + 4)), d);
                ft = false; break;
            }
            case OP_IRETURN: case OP_LRETURN: case OP_FRETURN: case OP_DRETURN:
            case OP_ARETURN: case OP_RETURN: case OP_ATHROW:
                ft = false; break;
            case OP_GETSTATIC: case OP_GETFIELD: {
                std::string_view o, nm, desc; cp.member_of(rd_u2_b(bc, pc + 1), o, nm, desc);
                if (op == OP_GETFIELD) d -= 1;
                d += (desc == "J" || desc == "D") ? 2 : 1; break;
            }
            case OP_PUTSTATIC: case OP_PUTFIELD: {
                std::string_view o, nm, desc; cp.member_of(rd_u2_b(bc, pc + 1), o, nm, desc);
                d -= (desc == "J" || desc == "D") ? 2 : 1;
                if (op == OP_PUTFIELD) d -= 1;
                break;
            }
            case OP_INVOKEVIRTUAL: case OP_INVOKESPECIAL: case OP_INVOKESTATIC: case OP_INVOKEINTERFACE: {
                std::string_view o, nm, desc; cp.member_of(rd_u2_b(bc, pc + 1), o, nm, desc);
                int pop_w = (op == OP_INVOKESTATIC) ? 0 : 1;
                size_t i = 0;
                if (i < desc.size() && desc[i] == '(') ++i;
                while (i < desc.size() && desc[i] != ')') {
                    char c = desc[i++];
                    if (c == 'J' || c == 'D') pop_w += 2;
                    else {
                        pop_w += 1;
                        if (c == '[') { while (i < desc.size() && desc[i] == '[') ++i; if (i < desc.size() && desc[i] == 'L') { size_t s = desc.find(';', i); i = (s == std::string_view::npos) ? desc.size() : s + 1; } else if (i < desc.size()) ++i; }
                        else if (c == 'L') { size_t s = desc.find(';', i); i = (s == std::string_view::npos) ? desc.size() : s + 1; }
                    }
                }
                d -= pop_w;
                if (i + 1 < desc.size()) {
                    char r = desc[i + 1];
                    if (r == 'J' || r == 'D') d += 2;
                    else if (r != 'V') d += 1;
                }
                break;
            }
            case OP_MULTIANEWARRAY: d -= int(bc[pc + 3]) - 1; break;
            case OP_WIDE: {
                uint8_t sub = bc[pc + 1];
                if (sub == OP_ILOAD || sub == OP_FLOAD || sub == OP_ALOAD) d += 1;
                else if (sub == OP_LLOAD || sub == OP_DLOAD) d += 2;
                else if (sub == OP_ISTORE || sub == OP_FSTORE || sub == OP_ASTORE) d -= 1;
                else if (sub == OP_LSTORE || sub == OP_DSTORE) d -= 2;
                break;
            }
            default: break;
        }
        if (d > max_d) max_d = d;
        if (ft) push(pc + len, d);
    }
    return static_cast<uint16_t>(std::max(max_d + 2, 2));
}

// Compute exact max_stack and (if build_smt) emit StackMapTable bytes (JVMS §4.7.4)
static void compute_stack_and_smt(
    const BuiltMethod& m,
    const std::string& cls_internal,
    ConstPool& cp,
    const Classpath& classpath,
    uint16_t& out_max_stack,
    bool build_smt,
    ByteBuf& out_smt) {
    if (!build_smt) {
        out_max_stack = compute_max_stack_fast(m, cp);
        return;
    }
    const auto& bc = m.code;
    const size_t n = bc.size();
    out_max_stack = 4;
    if (n == 0) return;

    struct Frame {
        bool known = false;
        std::vector<VType> locals; // wide types occupy 1 entry + 1 Top sentinel for easy slot indexing
        std::vector<VType> stack;  // wide types occupy 1 entry (per JVMS StackMapTable)
        size_t stack_words = 0;
    };

    std::vector<Frame> frames(n);
    std::vector<uint8_t> is_target(n, 0);

    // Initial frame at PC 0
    Frame init;
    init.known = true;
    auto set_loc = [&](Frame& f, size_t slot, VType vt) {
        size_t need = slot + (vt.is_wide() ? 2 : 1);
        if (f.locals.size() < need) f.locals.resize(need, {VType::Top, 0});
        f.locals[slot] = vt;
        if (vt.is_wide()) f.locals[slot + 1] = {VType::Top, 0};
    };
    size_t lslot = 0;
    if (!m.is_static) {
        VType self = (m.is_ctor && cls_internal != "java/lang/Object")
            ? VType{VType::UninitThis, 0}
            : VType{VType::Object, cp.class_ref(cls_internal)};
        set_loc(init, lslot++, self);
    }
    for (const auto& pd : parse_method_param_descs(m.desc)) {
        VType vt = vtype_from_desc(pd, cp);
        set_loc(init, lslot, vt);
        lslot += vt.is_wide() ? 2 : 1;
    }
    if (init.locals.size() < m.max_locals) init.locals.resize(m.max_locals, {VType::Top, 0});

    std::queue<size_t> q;
    auto merge_into = [&](size_t pc, const Frame& src, bool mark_tgt) {
        if (pc >= n) return;
        if (mark_tgt) is_target[pc] = 1;
        Frame& dst = frames[pc];
        if (!dst.known) {
            dst = src;
            dst.known = true;
            q.push(pc);
            return;
        }
        bool changed = false;
        size_t min_l = std::min(dst.locals.size(), src.locals.size());
        if (dst.locals.size() > min_l) {
            for (size_t i = min_l; i < dst.locals.size(); ++i) {
                if (dst.locals[i].tag != VType::Top) { dst.locals[i] = {VType::Top, 0}; changed = true; }
            }
        }
        for (size_t i = 0; i < min_l; ++i) {
            VType mv = merge_vtype(dst.locals[i], src.locals[i], cp, classpath);
            if (mv != dst.locals[i]) { dst.locals[i] = mv; changed = true; }
        }
        size_t min_s = std::min(dst.stack.size(), src.stack.size());
        if (dst.stack.size() != min_s) { dst.stack.resize(min_s); changed = true; }
        for (size_t i = 0; i < min_s; ++i) {
            VType mv = merge_vtype(dst.stack[i], src.stack[i], cp, classpath);
            if (mv != dst.stack[i]) { dst.stack[i] = mv; changed = true; }
        }
        size_t sw = 0;
        for (const auto& v : dst.stack) sw += v.is_wide() ? 2 : 1;
        dst.stack_words = sw;
        if (changed) q.push(pc);
    };

    merge_into(0, init, false);
    size_t max_sw = 0;

    auto push = [&](Frame& f, VType vt) {
        f.stack.push_back(vt);
        f.stack_words += vt.is_wide() ? 2 : 1;
        if (f.stack_words > max_sw) max_sw = f.stack_words;
    };
    auto pop = [&](Frame& f) -> VType {
        if (f.stack.empty()) return {VType::Top, 0};
        VType vt = f.stack.back();
        f.stack.pop_back();
        size_t w = vt.is_wide() ? 2 : 1;
        f.stack_words = (f.stack_words >= w) ? (f.stack_words - w) : 0;
        return vt;
    };
    auto get_loc = [&](const Frame& f, size_t s) -> VType {
        return s < f.locals.size() ? f.locals[s] : VType{VType::Top, 0};
    };

    while (!q.empty()) {
        size_t pc = q.front(); q.pop();
        Frame f = frames[pc];
        if (f.stack_words > max_sw) max_sw = f.stack_words;

        // Propagate to any exception handler covering this PC (locals at entry, stack = [catch_type])
        for (const auto& ex : m.exceptions) {
            if (pc >= ex.start_pc && pc < ex.end_pc) {
                Frame hf;
                hf.locals = f.locals;
                uint16_t cidx = ex.catch_type_idx ? ex.catch_type_idx : cp.class_ref("java/lang/Throwable");
                hf.stack.push_back({VType::Object, cidx});
                hf.stack_words = 1;
                if (max_sw < 1) max_sw = 1;
                merge_into(ex.handler_pc, hf, true);
            }
        }

        uint8_t op = bc[pc];
        size_t len = decoded_insn_len(bc, pc);
        bool ft = true;

        switch (op) {
            case OP_NOP: break;
            case OP_ACONST_NULL: push(f, {VType::Null, 0}); break;
            case OP_ICONST_M1: case OP_ICONST_0: case OP_ICONST_1: case OP_ICONST_2:
            case OP_ICONST_3: case OP_ICONST_4: case OP_ICONST_5:
            case OP_BIPUSH: case OP_SIPUSH: push(f, {VType::Integer, 0}); break;
            case OP_LCONST_0: case OP_LCONST_1: push(f, {VType::Long, 0}); break;
            case OP_FCONST_0: case OP_FCONST_1: case OP_FCONST_2: push(f, {VType::Float, 0}); break;
            case OP_DCONST_0: case OP_DCONST_1: push(f, {VType::Double, 0}); break;
            case OP_LDC: case OP_LDC_W: case OP_LDC2_W: {
                uint16_t idx = (op == OP_LDC) ? bc[pc + 1] : rd_u2_b(bc, pc + 1);
                uint8_t tag = cp.tag_of(idx);
                if (tag == 3) push(f, {VType::Integer, 0});
                else if (tag == 4) push(f, {VType::Float, 0});
                else if (tag == 5) push(f, {VType::Long, 0});
                else if (tag == 6) push(f, {VType::Double, 0});
                else if (tag == 7) push(f, {VType::Object, cp.class_ref("java/lang/Class")});
                else push(f, {VType::Object, cp.class_ref("java/lang/String")});
                break;
            }
            case OP_ILOAD: push(f, {VType::Integer, 0}); break;
            case OP_LLOAD: push(f, {VType::Long, 0}); break;
            case OP_FLOAD: push(f, {VType::Float, 0}); break;
            case OP_DLOAD: push(f, {VType::Double, 0}); break;
            case OP_ALOAD: push(f, get_loc(f, bc[pc + 1])); break;
            case OP_ILOAD_0: case OP_ILOAD_0+1: case OP_ILOAD_0+2: case OP_ILOAD_0+3: push(f, {VType::Integer, 0}); break;
            case OP_LLOAD_0: case OP_LLOAD_0+1: case OP_LLOAD_0+2: case OP_LLOAD_0+3: push(f, {VType::Long, 0}); break;
            case OP_FLOAD_0: case OP_FLOAD_0+1: case OP_FLOAD_0+2: case OP_FLOAD_0+3: push(f, {VType::Float, 0}); break;
            case OP_DLOAD_0: case OP_DLOAD_0+1: case OP_DLOAD_0+2: case OP_DLOAD_0+3: push(f, {VType::Double, 0}); break;
            case OP_ALOAD_0: case OP_ALOAD_0+1: case OP_ALOAD_0+2: case OP_ALOAD_0+3: push(f, get_loc(f, op - OP_ALOAD_0)); break;
            case OP_IALOAD: case OP_BALOAD: case OP_CALOAD: case OP_SALOAD: pop(f); pop(f); push(f, {VType::Integer, 0}); break;
            case OP_LALOAD: pop(f); pop(f); push(f, {VType::Long, 0}); break;
            case OP_FALOAD: pop(f); pop(f); push(f, {VType::Float, 0}); break;
            case OP_DALOAD: pop(f); pop(f); push(f, {VType::Double, 0}); break;
            case OP_AALOAD: {
                pop(f);
                VType arr = pop(f);
                if (arr.tag == VType::Object) {
                    std::string an = cp.class_name_of(arr.data);
                    if (an.size() > 1 && an[0] == '[') push(f, vtype_from_desc(std::string_view(an).substr(1), cp));
                    else push(f, {VType::Object, cp.class_ref("java/lang/Object")});
                } else {
                    push(f, {VType::Null, 0});
                }
                break;
            }
            case OP_ISTORE: case OP_LSTORE: case OP_FSTORE: case OP_DSTORE: case OP_ASTORE:
                set_loc(f, bc[pc + 1], pop(f)); break;
            case OP_ISTORE_0: case OP_ISTORE_0+1: case OP_ISTORE_0+2: case OP_ISTORE_0+3: set_loc(f, op - OP_ISTORE_0, pop(f)); break;
            case OP_LSTORE_0: case OP_LSTORE_0+1: case OP_LSTORE_0+2: case OP_LSTORE_0+3: set_loc(f, op - OP_LSTORE_0, pop(f)); break;
            case OP_FSTORE_0: case OP_FSTORE_0+1: case OP_FSTORE_0+2: case OP_FSTORE_0+3: set_loc(f, op - OP_FSTORE_0, pop(f)); break;
            case OP_DSTORE_0: case OP_DSTORE_0+1: case OP_DSTORE_0+2: case OP_DSTORE_0+3: set_loc(f, op - OP_DSTORE_0, pop(f)); break;
            case OP_ASTORE_0: case OP_ASTORE_0+1: case OP_ASTORE_0+2: case OP_ASTORE_0+3: set_loc(f, op - OP_ASTORE_0, pop(f)); break;
            case OP_IASTORE: case OP_LASTORE: case OP_FASTORE: case OP_DASTORE:
            case OP_AASTORE: case OP_BASTORE: case OP_CASTORE: case OP_SASTORE:
                pop(f); pop(f); pop(f); break;
            case OP_POP: pop(f); break;
            case OP_POP2: { VType a = pop(f); if (!a.is_wide()) pop(f); break; }
            case OP_DUP: { VType a = pop(f); push(f, a); push(f, a); break; }
            case OP_DUP_X1: { VType a = pop(f), b = pop(f); push(f, a); push(f, b); push(f, a); break; }
            case OP_DUP_X2: {
                VType a = pop(f), b = pop(f);
                if (b.is_wide()) { push(f, a); push(f, b); push(f, a); }
                else { VType c = pop(f); push(f, a); push(f, c); push(f, b); push(f, a); }
                break;
            }
            case OP_DUP2: {
                VType a = pop(f);
                if (a.is_wide()) { push(f, a); push(f, a); }
                else { VType b = pop(f); push(f, b); push(f, a); push(f, b); push(f, a); }
                break;
            }
            case OP_SWAP: { VType a = pop(f), b = pop(f); push(f, a); push(f, b); break; }
            case OP_IADD: case OP_ISUB: case OP_IMUL: case OP_IDIV: case OP_IREM:
            case OP_ISHL: case OP_ISHR: case OP_IUSHR: case OP_IAND: case OP_IOR: case OP_IXOR:
            case OP_LCMP: case OP_FCMPL: case OP_FCMPG: case OP_DCMPL: case OP_DCMPG:
                pop(f); pop(f); push(f, {VType::Integer, 0}); break;
            case OP_LADD: case OP_LSUB: case OP_LMUL: case OP_LDIV: case OP_LREM:
            case OP_LSHL: case OP_LSHR: case OP_LUSHR: case OP_LAND: case OP_LOR: case OP_LXOR:
                pop(f); pop(f); push(f, {VType::Long, 0}); break;
            case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FREM:
                pop(f); pop(f); push(f, {VType::Float, 0}); break;
            case OP_DADD: case OP_DSUB: case OP_DMUL: case OP_DDIV: case OP_DREM:
                pop(f); pop(f); push(f, {VType::Double, 0}); break;
            case OP_INEG: case OP_LNEG: case OP_FNEG: case OP_DNEG:
            case OP_I2B: case OP_I2C: case OP_I2S: case OP_IINC: break;
            case OP_I2L: case OP_F2L: case OP_D2L: pop(f); push(f, {VType::Long, 0}); break;
            case OP_I2F: case OP_L2F: case OP_D2F: pop(f); push(f, {VType::Float, 0}); break;
            case OP_I2D: case OP_L2D: case OP_F2D: pop(f); push(f, {VType::Double, 0}); break;
            case OP_L2I: case OP_F2I: case OP_D2I: pop(f); push(f, {VType::Integer, 0}); break;
            case OP_IFEQ: case OP_IFNE: case OP_IFLT: case OP_IFGE: case OP_IFGT: case OP_IFLE:
            case OP_IFNULL: case OP_IFNONNULL:
                pop(f); merge_into(size_t(int32_t(pc) + rd_i2_b(bc, pc + 1)), f, true); break;
            case OP_IF_ICMPEQ: case OP_IF_ICMPNE: case OP_IF_ICMPLT:
            case OP_IF_ICMPGE: case OP_IF_ICMPGT: case OP_IF_ICMPLE:
            case OP_IF_ACMPEQ: case OP_IF_ACMPNE:
                pop(f); pop(f); merge_into(size_t(int32_t(pc) + rd_i2_b(bc, pc + 1)), f, true); break;
            case OP_GOTO:
                merge_into(size_t(int32_t(pc) + rd_i2_b(bc, pc + 1)), f, true); ft = false; break;
            case OP_GOTO_W:
                merge_into(size_t(int32_t(pc) + rd_i4_b(bc, pc + 1)), f, true); ft = false; break;
            case OP_TABLESWITCH: {
                pop(f);
                size_t p = (pc + 4) & ~size_t(3);
                merge_into(size_t(int32_t(pc) + rd_i4_b(bc, p)), f, true);
                int32_t lo = rd_i4_b(bc, p + 4), hi = rd_i4_b(bc, p + 8);
                for (int64_t k = 0; k <= int64_t(hi) - int64_t(lo); ++k) {
                    merge_into(size_t(int32_t(pc) + rd_i4_b(bc, p + 12 + size_t(k) * 4)), f, true);
                }
                ft = false; break;
            }
            case OP_LOOKUPSWITCH: {
                pop(f);
                size_t p = (pc + 4) & ~size_t(3);
                merge_into(size_t(int32_t(pc) + rd_i4_b(bc, p)), f, true);
                int32_t np = rd_i4_b(bc, p + 4);
                for (int32_t k = 0; k < np; ++k) {
                    merge_into(size_t(int32_t(pc) + rd_i4_b(bc, p + 8 + size_t(k) * 8 + 4)), f, true);
                }
                ft = false; break;
            }
            case OP_IRETURN: case OP_LRETURN: case OP_FRETURN: case OP_DRETURN: case OP_ARETURN:
                pop(f); ft = false; break;
            case OP_RETURN: ft = false; break;
            case OP_ATHROW: pop(f); ft = false; break;
            case OP_GETSTATIC: case OP_GETFIELD: {
                std::string_view o, nm, d; cp.member_of(rd_u2_b(bc, pc + 1), o, nm, d);
                if (op == OP_GETFIELD) pop(f);
                push(f, vtype_from_desc(d, cp)); break;
            }
            case OP_PUTSTATIC: case OP_PUTFIELD:
                pop(f); if (op == OP_PUTFIELD) pop(f); break;
            case OP_INVOKEVIRTUAL: case OP_INVOKESPECIAL: case OP_INVOKESTATIC: case OP_INVOKEINTERFACE: {
                std::string_view o, nm, d; cp.member_of(rd_u2_b(bc, pc + 1), o, nm, d);
                std::string ds(d), os(o);
                auto ps = parse_method_param_descs(ds);
                for (size_t i = 0; i < ps.size(); ++i) pop(f);
                if (op != OP_INVOKESTATIC) {
                    VType recv = pop(f);
                    if (op == OP_INVOKESPECIAL && nm == "<init>" &&
                        (recv.tag == VType::UninitThis || recv.tag == VType::Uninit)) {
                        VType init_obj = (recv.tag == VType::UninitThis)
                            ? VType{VType::Object, cp.class_ref(cls_internal)}
                            : VType{VType::Object, cp.class_ref(os)};
                        for (auto& lv : f.locals) if (lv == recv) lv = init_obj;
                        for (auto& sv : f.stack) if (sv == recv) sv = init_obj;
                    }
                }
                std::string ret = parse_method_return_desc(ds);
                if (ret != "V") push(f, vtype_from_desc(ret, cp));
                break;
            }
            case OP_NEW: push(f, {VType::Uninit, uint16_t(pc)}); break;
            case OP_NEWARRAY: {
                pop(f);
                static const char* kPrimArr[] = {nullptr, nullptr, nullptr, nullptr, "[Z", "[C", "[F", "[D", "[B", "[S", "[I", "[J"};
                uint8_t at = bc[pc + 1];
                const char* an = (at >= 4 && at <= 11) ? kPrimArr[at] : "[I";
                push(f, {VType::Object, cp.class_ref(an)});
                break;
            }
            case OP_ANEWARRAY: {
                pop(f);
                std::string cn = cp.class_name_of(rd_u2_b(bc, pc + 1));
                std::string an = (!cn.empty() && cn[0] == '[') ? ("[" + cn) : ("[L" + cn + ";");
                push(f, {VType::Object, cp.class_ref(an)});
                break;
            }
            case OP_MULTIANEWARRAY: {
                uint8_t dims = bc[pc + 3];
                for (uint8_t k = 0; k < dims; ++k) pop(f);
                push(f, {VType::Object, rd_u2_b(bc, pc + 1)});
                break;
            }
            case OP_ARRAYLENGTH: case OP_INSTANCEOF: pop(f); push(f, {VType::Integer, 0}); break;
            case OP_CHECKCAST: pop(f); push(f, {VType::Object, rd_u2_b(bc, pc + 1)}); break;
            case OP_MONITORENTER: case OP_MONITOREXIT: pop(f); break;
            case OP_WIDE: {
                uint8_t sub = bc[pc + 1];
                uint16_t slot = rd_u2_b(bc, pc + 2);
                if (sub == OP_ILOAD) push(f, {VType::Integer, 0});
                else if (sub == OP_LLOAD) push(f, {VType::Long, 0});
                else if (sub == OP_FLOAD) push(f, {VType::Float, 0});
                else if (sub == OP_DLOAD) push(f, {VType::Double, 0});
                else if (sub == OP_ALOAD) push(f, get_loc(f, slot));
                else if (sub == OP_ISTORE || sub == OP_LSTORE || sub == OP_FSTORE || sub == OP_DSTORE || sub == OP_ASTORE) {
                    set_loc(f, slot, pop(f));
                }
                break;
            }
            default: break;
        }
        if (ft) merge_into(pc + len, f, false);
    }

    out_max_stack = static_cast<uint16_t>(std::max<size_t>(max_sw + 2, 2));
    if (!build_smt) return;

    // Emit StackMapTable entries for all reachable target PCs > 0
    auto write_vt = [&](ByteBuf& b, VType vt) {
        b.u1(static_cast<uint8_t>(vt.tag));
        if (vt.tag == VType::Object || vt.tag == VType::Uninit) b.u2(vt.data);
    };
    auto compact_locals = [](const std::vector<VType>& raw) -> std::vector<VType> {
        std::vector<VType> out;
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ) {
            out.push_back(raw[i]);
            i += raw[i].is_wide() ? 2 : 1;
        }
        while (!out.empty() && out.back().tag == VType::Top) out.pop_back();
        return out;
    };

    ByteBuf entries;
    uint16_t count = 0;
    int prev_pc = -1;
    std::vector<VType> prev_locs = compact_locals(init.locals);

    for (size_t pc = 1; pc < n; ++pc) {
        if (!is_target[pc] || !frames[pc].known) continue;
        uint16_t delta = static_cast<uint16_t>(prev_pc < 0 ? int(pc) : (int(pc) - prev_pc - 1));
        prev_pc = int(pc);
        auto locs = compact_locals(frames[pc].locals);
        const auto& stk = frames[pc].stack;
        ++count;
        if (locs == prev_locs && stk.empty()) {
            if (delta <= 63) entries.u1(uint8_t(delta));
            else { entries.u1(251); entries.u2(delta); }
        } else if (locs == prev_locs && stk.size() == 1) {
            if (delta <= 63) { entries.u1(uint8_t(64 + delta)); write_vt(entries, stk[0]); }
            else { entries.u1(247); entries.u2(delta); write_vt(entries, stk[0]); }
        } else {
            entries.u1(255); // full_frame
            entries.u2(delta);
            entries.u2(uint16_t(locs.size()));
            for (const auto& lv : locs) write_vt(entries, lv);
            entries.u2(uint16_t(stk.size()));
            for (const auto& sv : stk) write_vt(entries, sv);
        }
        prev_locs = std::move(locs);
    }

    if (count > 0) {
        out_smt.u2(count);
        out_smt.bytes(entries.data.data(), entries.data.size());
    }
}

static int pow2_shift(uint64_t v, int max_k) {
    if (v < 2 || (v & (v - 1)) != 0) return -1;
    int k = 0;
    while ((v >> k) > 1) ++k;
    return (k <= max_k) ? k : -1;
}

class MethodEmitter {
public:
    MethodEmitter(ConstPool& cp, const ClassDecl& cls, const Classpath& classpath,
                  bool is_static, const std::string& ret_desc, uint16_t& min_major)
        : cp_(cp), cls_(cls), classpath_(classpath), is_static_(is_static), ret_desc_(ret_desc), min_major_(min_major) {
        code_.data.reserve(128);
        if (!is_static_) {
            next_local_ = 1; // slot 0 = this
            max_locals_ = 1;
        }
    }

    void note_major(uint16_t v) { if (v > min_major_) min_major_ = v; }

    int new_label() {
        labels_.emplace_back();
        return static_cast<int>(labels_.size()) - 1;
    }

    void bind(int lbl) {
        int cur = static_cast<int>(code_.size());
        last_return_end_pc_ = size_t(-1);
        labels_[lbl].pos = cur;
        for (const auto& p : labels_[lbl].patches) {
            int32_t rel = cur - static_cast<int32_t>(p.branch_op_pos);
            if (p.is_i4) code_.patch_i4(p.offset_pos, rel);
            else code_.patch_i2(p.offset_pos, static_cast<int16_t>(rel));
        }
        labels_[lbl].patches.clear();
    }

    void emit_branch(uint8_t op, int lbl) {
        size_t op_pos = code_.size();
        code_.u1(op);
        size_t off_pos = code_.size();
        if (labels_[lbl].pos >= 0) {
            int16_t rel = static_cast<int16_t>(labels_[lbl].pos - static_cast<int>(op_pos));
            code_.u2(static_cast<uint16_t>(rel));
        } else {
            code_.u2(0);
            labels_[lbl].patches.push_back({op_pos, off_pos, false});
        }
    }

    void record_line(int line) {
        if (line > 0 && (lines_.empty() || lines_.back().line != line)) {
            lines_.push_back({static_cast<uint16_t>(code_.size()), static_cast<uint16_t>(line)});
        }
    }

    void push_scope() {
        scopes_.emplace_back();
        scope_local_marks_.push_back(next_local_);
    }

    void pop_scope() {
        if (!scopes_.empty()) scopes_.pop_back();
        if (!scope_local_marks_.empty()) {
            next_local_ = scope_local_marks_.back();
            scope_local_marks_.pop_back();
        }
    }

    int alloc_local(const std::string& name, const std::string& desc) {
        int slot = next_local_;
        int width = is_wide_desc(desc) ? 2 : 1;
        next_local_ += width;
        if (next_local_ > max_locals_) max_locals_ = next_local_;
        if (!scopes_.empty() && !name.empty()) {
            scopes_.back().push_back({name, desc, slot});
        }
        return slot;
    }

    const LocalSlot* find_local(const std::string& name) const {
        for (auto sit = scopes_.rbegin(); sit != scopes_.rend(); ++sit) {
            for (auto vit = sit->rbegin(); vit != sit->rend(); ++vit) {
                if (vit->name == name) return &(*vit);
            }
        }
        return nullptr;
    }

    void emit_load(const std::string& desc, int slot) {
        if (slot >= 0 && slot <= 3) {
            if (desc == "J") code_.u1(uint8_t(OP_LLOAD_0 + slot));
            else if (desc == "F") code_.u1(uint8_t(OP_FLOAD_0 + slot));
            else if (desc == "D") code_.u1(uint8_t(OP_DLOAD_0 + slot));
            else if (is_ref_desc(desc)) code_.u1(uint8_t(OP_ALOAD_0 + slot));
            else code_.u1(uint8_t(OP_ILOAD_0 + slot));
            return;
        }
        uint8_t op = (desc == "J") ? OP_LLOAD : (desc == "F") ? OP_FLOAD : (desc == "D") ? OP_DLOAD :
                     is_ref_desc(desc) ? OP_ALOAD : OP_ILOAD;
        if (slot <= 255) { code_.u1(op); code_.u1(uint8_t(slot)); }
        else { code_.u1(OP_WIDE); code_.u1(op); code_.u2(uint16_t(slot)); }
    }

    void emit_aload0() { code_.u1(OP_ALOAD_0); }

    void emit_store(const std::string& desc, int slot) {
        if (slot >= 0 && slot <= 3) {
            if (desc == "J") code_.u1(uint8_t(OP_LSTORE_0 + slot));
            else if (desc == "F") code_.u1(uint8_t(OP_FSTORE_0 + slot));
            else if (desc == "D") code_.u1(uint8_t(OP_DSTORE_0 + slot));
            else if (is_ref_desc(desc)) code_.u1(uint8_t(OP_ASTORE_0 + slot));
            else code_.u1(uint8_t(OP_ISTORE_0 + slot));
            return;
        }
        uint8_t op = (desc == "J") ? OP_LSTORE : (desc == "F") ? OP_FSTORE : (desc == "D") ? OP_DSTORE :
                     is_ref_desc(desc) ? OP_ASTORE : OP_ISTORE;
        if (slot <= 255) { code_.u1(op); code_.u1(uint8_t(slot)); }
        else { code_.u1(OP_WIDE); code_.u1(op); code_.u2(uint16_t(slot)); }
    }

    void emit_iinc(int slot, int32_t delta) {
        if (delta == 0) return;
        if (slot <= 255 && delta >= -128 && delta <= 127) {
            code_.u1(OP_IINC); code_.u1(uint8_t(slot)); code_.u1(uint8_t(int8_t(delta)));
        } else {
            code_.u1(OP_WIDE); code_.u1(OP_IINC); code_.u2(uint16_t(slot)); code_.u2(uint16_t(int16_t(delta)));
        }
    }

    bool emit_const_value(const ConstValue& cv, const std::string& desc) {
        if (cv.kind == ConstValue::NONE) return false;
        if (desc == "Ljava/lang/String;" && cv.kind == ConstValue::STRING) {
            emit_ldc(cp_.string_val(cv.s)); return true;
        }
        if (cv.kind == ConstValue::INT && (desc == "Z" || desc == "B" || desc == "C" || desc == "S" || desc == "I")) {
            emit_int_const(int32_t(cv.i)); return true;
        }
        if (cv.kind == ConstValue::LONG && desc == "J") {
            emit_long_const(cv.i); return true;
        }
        if (cv.kind == ConstValue::FLOAT && desc == "F") {
            uint32_t bits = cv.raw_bits ? uint32_t(cv.raw_bits) : 0;
            if (bits == 0) { float fv = float(cv.d); std::memcpy(&bits, &fv, 4); }
            if (bits == 0x00000000u) code_.u1(OP_FCONST_0);
            else if (bits == 0x3F800000u) code_.u1(OP_FCONST_1);
            else if (bits == 0x40000000u) code_.u1(OP_FCONST_2);
            else emit_ldc(cp_.float_bits(bits));
            return true;
        }
        if (cv.kind == ConstValue::DOUBLE && desc == "D") {
            uint64_t bits = cv.raw_bits;
            if (bits == 0) { std::memcpy(&bits, &cv.d, 8); }
            if (bits == 0x0000000000000000ull) code_.u1(OP_DCONST_0);
            else if (bits == 0x3FF0000000000000ull) code_.u1(OP_DCONST_1);
            else { code_.u1(OP_LDC2_W); code_.u2(cp_.double_bits(bits)); }
            return true;
        }
        return false;
    }

    void emit_pop(const std::string& desc) {
        if (desc == "V" || desc.empty()) return;
        code_.u1(is_wide_desc(desc) ? OP_POP2 : OP_POP);
    }

    void emit_dup(const std::string& desc) {
        code_.u1(is_wide_desc(desc) ? OP_DUP2 : OP_DUP);
    }

    void emit_int_const(int32_t v) {
        if (v >= -1 && v <= 5) { code_.u1(uint8_t(OP_ICONST_0 + v)); }
        else if (v >= -128 && v <= 127) { code_.u1(OP_BIPUSH); code_.u1(uint8_t(v)); }
        else if (v >= -32768 && v <= 32767) { code_.u1(OP_SIPUSH); code_.u2(uint16_t(v)); }
        else { emit_ldc(cp_.int_val(v)); }
    }

    void emit_long_const(int64_t v) {
        if (v == 0) code_.u1(OP_LCONST_0);
        else if (v == 1) code_.u1(OP_LCONST_1);
        else { code_.u1(OP_LDC2_W); code_.u2(cp_.long_val(v)); }
    }

    void emit_float_const(float v) {
        if (v == 0.0f && !std::signbit(v)) code_.u1(OP_FCONST_0);
        else if (v == 1.0f) code_.u1(OP_FCONST_1);
        else if (v == 2.0f) code_.u1(OP_FCONST_2);
        else emit_ldc(cp_.float_val(v));
    }

    void emit_double_const(double v) {
        if (v == 0.0 && !std::signbit(v)) code_.u1(OP_DCONST_0);
        else if (v == 1.0) code_.u1(OP_DCONST_1);
        else { code_.u1(OP_LDC2_W); code_.u2(cp_.double_val(v)); }
    }

    void emit_ldc(uint16_t idx) {
        if (idx <= 255) { code_.u1(OP_LDC); code_.u1(uint8_t(idx)); }
        else { code_.u1(OP_LDC_W); code_.u2(idx); }
    }

    void emit_convert(const std::string& from, const std::string& to) {
        if (from == to || to.empty() || from.empty() || to == "V" || from == "<null>") return;
        // Boxing: primitive -> ref
        if (is_primitive_desc(from) && is_ref_desc(to)) {
            std::string box = box_type_internal(from);
            if (!box.empty()) {
                code_.u1(OP_INVOKESTATIC);
                code_.u2(cp_.method_ref(box, "valueOf", "(" + from + ")L" + box + ";"));
            }
            return;
        }
        // Unboxing: ref -> primitive
        if (is_ref_desc(from) && is_primitive_desc(to)) {
            std::string bi = descriptor_to_internal(from);
            std::string u = unbox_prim_desc(bi);
            if (u.empty()) {
                // e.g. Object -> Integer -> int
                bi = box_type_internal(to);
                u = to;
                if (!bi.empty()) {
                    code_.u1(OP_CHECKCAST);
                    code_.u2(cp_.class_ref(bi));
                }
            }
            if (!u.empty()) {
                std::string mname;
                if (u == "Z") mname = "booleanValue";
                else if (u == "B") mname = "byteValue";
                else if (u == "C") mname = "charValue";
                else if (u == "S") mname = "shortValue";
                else if (u == "I") mname = "intValue";
                else if (u == "J") mname = "longValue";
                else if (u == "F") mname = "floatValue";
                else if (u == "D") mname = "doubleValue";
                code_.u1(OP_INVOKEVIRTUAL);
                code_.u2(cp_.method_ref(bi, mname, "()" + u));
                emit_convert(u, to);
            }
            return;
        }
        // Reference checkcast (when narrowing from erased Object or supertype)
        if (is_ref_desc(from) && is_ref_desc(to)) {
            if (to != "Ljava/lang/Object;" && from != to) {
                if (from == "Ljava/lang/Object;" ||
                    !classpath_.is_subtype(descriptor_to_internal(from), descriptor_to_internal(to))) {
                    code_.u1(OP_CHECKCAST);
                    code_.u2(cp_.class_ref(descriptor_to_internal(to)));
                }
            }
            return;
        }
        // Primitive conversions
        auto is_int_like = [](const std::string& d) { return d == "B" || d == "S" || d == "C" || d == "I" || d == "Z"; };
        if (is_int_like(from)) {
            if (to == "J") code_.u1(OP_I2L);
            else if (to == "F") code_.u1(OP_I2F);
            else if (to == "D") code_.u1(OP_I2D);
            else if (to == "B" && from != "B") code_.u1(OP_I2B);
            else if (to == "C" && from != "C") code_.u1(OP_I2C);
            else if (to == "S" && from != "S" && from != "B") code_.u1(OP_I2S);
        } else if (from == "J") {
            if (to == "F") code_.u1(OP_L2F);
            else if (to == "D") code_.u1(OP_L2D);
            else if (is_int_like(to)) { code_.u1(OP_L2I); emit_convert("I", to); }
        } else if (from == "F") {
            if (to == "J") code_.u1(OP_F2L);
            else if (to == "D") code_.u1(OP_F2D);
            else if (is_int_like(to)) { code_.u1(OP_F2I); emit_convert("I", to); }
        } else if (from == "D") {
            if (to == "J") code_.u1(OP_D2L);
            else if (to == "F") code_.u1(OP_D2F);
            else if (is_int_like(to)) { code_.u1(OP_D2I); emit_convert("I", to); }
        }
    }

    void emit_return_op(const std::string& desc) {
        if (desc == "V" || desc.empty()) code_.u1(OP_RETURN);
        else if (desc == "J") code_.u1(OP_LRETURN);
        else if (desc == "F") code_.u1(OP_FRETURN);
        else if (desc == "D") code_.u1(OP_DRETURN);
        else if (is_ref_desc(desc)) code_.u1(OP_ARETURN);
        else code_.u1(OP_IRETURN);
    }

    void emit_array_load(const std::string& elem_desc) {
        if (elem_desc == "B" || elem_desc == "Z") code_.u1(OP_BALOAD);
        else if (elem_desc == "C") code_.u1(OP_CALOAD);
        else if (elem_desc == "S") code_.u1(OP_SALOAD);
        else if (elem_desc == "I") code_.u1(OP_IALOAD);
        else if (elem_desc == "J") code_.u1(OP_LALOAD);
        else if (elem_desc == "F") code_.u1(OP_FALOAD);
        else if (elem_desc == "D") code_.u1(OP_DALOAD);
        else code_.u1(OP_AALOAD);
    }

    void emit_array_store(const std::string& elem_desc) {
        if (elem_desc == "B" || elem_desc == "Z") code_.u1(OP_BASTORE);
        else if (elem_desc == "C") code_.u1(OP_CASTORE);
        else if (elem_desc == "S") code_.u1(OP_SASTORE);
        else if (elem_desc == "I") code_.u1(OP_IASTORE);
        else if (elem_desc == "J") code_.u1(OP_LASTORE);
        else if (elem_desc == "F") code_.u1(OP_FASTORE);
        else if (elem_desc == "D") code_.u1(OP_DASTORE);
        else code_.u1(OP_AASTORE);
    }

    void emit_new_1d_array(const std::string& elem_desc) {
        if (elem_desc == "Z") { code_.u1(OP_NEWARRAY); code_.u1(4); }
        else if (elem_desc == "C") { code_.u1(OP_NEWARRAY); code_.u1(5); }
        else if (elem_desc == "F") { code_.u1(OP_NEWARRAY); code_.u1(6); }
        else if (elem_desc == "D") { code_.u1(OP_NEWARRAY); code_.u1(7); }
        else if (elem_desc == "B") { code_.u1(OP_NEWARRAY); code_.u1(8); }
        else if (elem_desc == "S") { code_.u1(OP_NEWARRAY); code_.u1(9); }
        else if (elem_desc == "I") { code_.u1(OP_NEWARRAY); code_.u1(10); }
        else if (elem_desc == "J") { code_.u1(OP_NEWARRAY); code_.u1(11); }
        else {
            code_.u1(OP_ANEWARRAY);
            code_.u2(cp_.class_ref(descriptor_to_internal(elem_desc)));
        }
    }

    // Load `this` or walk `this$0` chain to reach `target_owner`
    void emit_receiver_for(const std::string& target_owner) {
        emit_aload0();
        if (target_owner == cls_.internal_name || classpath_.is_subtype(cls_.internal_name, target_owner)) {
            return;
        }
        std::string cur = cls_.internal_name;
        for (int hops = 0; hops < 8; ++hops) {
            auto hit = classpath_.find_field(cur, "this$0");
            if (!hit.field) break;
            code_.u1(OP_GETFIELD);
            code_.u2(cp_.field_ref(cur, "this$0", hit.field->descriptor));
            cur = descriptor_to_internal(hit.field->descriptor);
            if (cur == target_owner || classpath_.is_subtype(cur, target_owner)) break;
        }
    }

    bool has_captured_local(const std::string& name, std::string& out_desc) const {
        for (const auto& p : cls_.captured_locals) {
            if (p.first == name) { out_desc = p.second; return true; }
        }
        return false;
    }

    static bool const_to_str(const Expr* e, std::string& out) {
        if (!e || e->const_val.kind == ConstValue::NONE) return false;
        const auto& cv = e->const_val;
        if (cv.kind == ConstValue::STRING) { out += cv.s; return true; }
        if (cv.kind == ConstValue::INT) {
            if (e->type_desc == "Z") { out += (cv.i ? "true" : "false"); return true; }
            if (e->type_desc == "C") {
                uint32_t cp = static_cast<uint16_t>(cv.i);
                if (cp < 0x80) out.push_back(char(cp));
                else if (cp < 0x800) { out.push_back(char(0xC0 | (cp >> 6))); out.push_back(char(0x80 | (cp & 0x3F))); }
                else { out.push_back(char(0xE0 | ((cp >> 12) & 0x0F))); out.push_back(char(0x80 | ((cp >> 6) & 0x3F))); out.push_back(char(0x80 | (cp & 0x3F))); }
                return true;
            }
            out += std::to_string(int32_t(cv.i)); return true;
        }
        if (cv.kind == ConstValue::LONG) { out += std::to_string(cv.i); return true; }
        return false;
    }

    void emit_string_concat(const Expr* e) {
        if (e->const_val.kind == ConstValue::STRING) {
            emit_ldc(cp_.string_val(e->const_val.s));
            return;
        }
        // Flatten + chain and merge adjacent constant parts
        struct Part { bool is_const = false; std::string str; const Expr* expr = nullptr; };
        std::vector<Part> parts;
        std::function<void(const Expr*)> collect = [&](const Expr* node) {
            if (node->kind == Expr::Binary && node->op == "+" && node->type_desc == "Ljava/lang/String;") {
                collect(node->lhs.get());
                collect(node->rhs.get());
                return;
            }
            std::string cs;
            if (const_to_str(node, cs) && (node->kind != Expr::FieldAccess || node->lhs->is_type_name || node->lhs->kind == Expr::This)) {
                if (!parts.empty() && parts.back().is_const) { parts.back().str += cs; }
                else if (!cs.empty()) { parts.push_back({true, std::move(cs), nullptr}); }
            } else {
                parts.push_back({false, {}, node});
            }
        };
        collect(e);
        if (parts.empty()) { emit_ldc(cp_.string_val("")); return; }
        if (parts.size() == 1 && parts[0].is_const) { emit_ldc(cp_.string_val(parts[0].str)); return; }
        if (parts.size() == 1 && !parts[0].is_const && parts[0].expr->type_desc != "[C") {
            const Expr* p = parts[0].expr;
            emit_expr(p, true);
            std::string d = p->type_desc;
            std::string ad = (d == "B" || d == "S" || d == "I") ? "(I)" :
                             (d == "Z" || d == "C" || d == "J" || d == "F" || d == "D") ? ("(" + d + ")") :
                             "(Ljava/lang/Object;)";
            code_.u1(OP_INVOKESTATIC);
            code_.u2(cp_.method_ref("java/lang/String", "valueOf", ad + "Ljava/lang/String;"));
            return;
        }

        code_.u1(OP_NEW); code_.u2(cp_.class_ref("java/lang/StringBuilder"));
        code_.u1(OP_DUP);
        size_t start_i = 0;
        if (parts[0].is_const && !parts[0].str.empty()) {
            emit_ldc(cp_.string_val(parts[0].str));
            code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "<init>", "(Ljava/lang/String;)V"));
            start_i = 1;
        } else {
            code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "<init>", "()V"));
        }
        for (size_t i = start_i; i < parts.size(); ++i) {
            if (parts[i].is_const) {
                if (parts[i].str.empty()) continue;
                emit_ldc(cp_.string_val(parts[i].str));
                code_.u1(OP_INVOKEVIRTUAL);
                code_.u2(cp_.method_ref("java/lang/StringBuilder", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
            } else {
                const Expr* part = parts[i].expr;
                emit_expr(part, true);
                std::string d = part->type_desc;
                std::string adesc;
                if (d == "Z") adesc = "(Z)Ljava/lang/StringBuilder;";
                else if (d == "C") adesc = "(C)Ljava/lang/StringBuilder;";
                else if (d == "B" || d == "S" || d == "I") adesc = "(I)Ljava/lang/StringBuilder;";
                else if (d == "J") adesc = "(J)Ljava/lang/StringBuilder;";
                else if (d == "F") adesc = "(F)Ljava/lang/StringBuilder;";
                else if (d == "D") adesc = "(D)Ljava/lang/StringBuilder;";
                else if (d == "Ljava/lang/String;") adesc = "(Ljava/lang/String;)Ljava/lang/StringBuilder;";
                else adesc = "(Ljava/lang/Object;)Ljava/lang/StringBuilder;";
                code_.u1(OP_INVOKEVIRTUAL);
                code_.u2(cp_.method_ref("java/lang/StringBuilder", "append", adesc));
            }
        }
        code_.u1(OP_INVOKEVIRTUAL);
        code_.u2(cp_.method_ref("java/lang/StringBuilder", "toString", "()Ljava/lang/String;"));
    }

    void emit_call_args(const Expr* call, const std::vector<std::string>& param_descs, size_t param_offset = 0) {
        if (call->is_varargs_call) {
            int fixed = call->varargs_fixed_count - static_cast<int>(param_offset);
            for (int i = 0; i < fixed && i < static_cast<int>(call->args.size()); ++i) {
                emit_expr(call->args[i].get());
                emit_convert(call->args[i]->type_desc, param_descs[param_offset + i]);
            }
            int var_cnt = static_cast<int>(call->args.size()) - std::max(0, fixed);
            emit_int_const(var_cnt);
            emit_new_1d_array(call->varargs_elem_desc);
            for (int i = 0; i < var_cnt; ++i) {
                code_.u1(OP_DUP);
                emit_int_const(i);
                const Expr* a = call->args[std::max(0, fixed) + i].get();
                emit_expr(a);
                emit_convert(a->type_desc, call->varargs_elem_desc);
                emit_array_store(call->varargs_elem_desc);
            }
        } else {
            for (size_t i = 0; i < call->args.size(); ++i) {
                emit_expr(call->args[i].get());
                if (param_offset + i < param_descs.size()) {
                    emit_convert(call->args[i]->type_desc, param_descs[param_offset + i]);
                }
            }
        }
    }

    void emit_store_lvalue(const Expr* lhs, const std::string& val_desc) {
        if (lhs->kind == Expr::Ident) {
            if (const LocalSlot* ls = find_local(lhs->name)) {
                emit_convert(val_desc, ls->desc);
                emit_store(ls->desc, ls->slot);
                return;
            }
            emit_convert(val_desc, lhs->resolved_desc);
            if (lhs->is_static_member) {
                code_.u1(OP_PUTSTATIC);
                code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
            } else {
                // receiver was already pushed before value!
                code_.u1(OP_PUTFIELD);
                code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
            }
        } else if (lhs->kind == Expr::FieldAccess) {
            emit_convert(val_desc, lhs->resolved_desc);
            if (lhs->is_static_member) {
                code_.u1(OP_PUTSTATIC);
                code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
            } else {
                code_.u1(OP_PUTFIELD);
                code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
            }
        } else if (lhs->kind == Expr::ArrayAccess) {
            emit_convert(val_desc, lhs->type_desc);
            emit_array_store(lhs->type_desc);
        }
    }

    void emit_expr(const Expr* e, bool need_result = true) {
        if (!e) return;
        record_line(e->line);
        // Constant folding & compile-time constant propagation (JLS §13.1/§15.29)
        if (e->const_val.kind != ConstValue::NONE &&
            (e->kind == Expr::Unary || e->kind == Expr::Binary || e->kind == Expr::Ternary ||
             e->kind == Expr::Cast || e->kind == Expr::Ident ||
             (e->kind == Expr::FieldAccess && e->lhs && (e->lhs->is_type_name || e->lhs->kind == Expr::This)))) {
            if (!need_result) return;
            if (emit_const_value(e->const_val, e->type_desc)) return;
        }
        switch (e->kind) {
            case Expr::IntLit:
            case Expr::CharLit:
                if (need_result) emit_int_const(int32_t(e->int_val));
                return;
            case Expr::LongLit:
                if (need_result) emit_long_const(e->int_val);
                return;
            case Expr::FloatLit:
                if (need_result) emit_float_const(float(e->float_val));
                return;
            case Expr::DoubleLit:
                if (need_result) emit_double_const(e->float_val);
                return;
            case Expr::BoolLit:
                if (need_result) emit_int_const(e->bool_val ? 1 : 0);
                return;
            case Expr::StringLit:
                if (need_result) emit_ldc(cp_.string_val(e->str_val));
                return;
            case Expr::NullLit:
                if (need_result) code_.u1(OP_ACONST_NULL);
                return;
            case Expr::This:
                if (need_result) {
                    if (!e->resolved_owner.empty() && e->resolved_owner != cls_.internal_name) {
                        emit_receiver_for(e->resolved_owner);
                    } else {
                        emit_aload0();
                    }
                }
                return;
            case Expr::Super:
                if (need_result) {
                    if (!e->name.empty() && !e->is_interface_owner) emit_receiver_for(e->resolved_owner);
                    else if (!e->resolved_owner.empty() && e->is_interface_owner && !classpath_.is_subtype(cls_.internal_name, e->resolved_owner)) emit_receiver_for(e->resolved_owner);
                    else emit_aload0();
                }
                return;
            case Expr::Ident: {
                if (!need_result) return;
                if (const LocalSlot* ls = find_local(e->name)) {
                    emit_load(ls->desc, ls->slot);
                    return;
                }
                std::string cap_desc;
                if (has_captured_local(e->name, cap_desc)) {
                    emit_aload0();
                    code_.u1(OP_GETFIELD);
                    code_.u2(cp_.field_ref(cls_.internal_name, "val$" + e->name, cap_desc));
                    return;
                }
                if (e->is_static_member) {
                    code_.u1(OP_GETSTATIC);
                    code_.u2(cp_.field_ref(e->resolved_owner, e->name, e->resolved_desc));
                } else {
                    emit_receiver_for(e->resolved_owner);
                    code_.u1(OP_GETFIELD);
                    code_.u2(cp_.field_ref(e->resolved_owner, e->name, e->resolved_desc));
                }
                return;
            }
            case Expr::FieldAccess: {
                if (e->is_static_member) {
                    if (need_result) {
                        code_.u1(OP_GETSTATIC);
                        code_.u2(cp_.field_ref(e->resolved_owner, e->name, e->resolved_desc));
                    }
                    return;
                }
                emit_expr(e->lhs.get(), true);
                if (!e->lhs->type_desc.empty() && e->lhs->type_desc[0] == '[' && e->name == "length") {
                    code_.u1(OP_ARRAYLENGTH);
                    if (!need_result) code_.u1(OP_POP);
                    return;
                }
                code_.u1(OP_GETFIELD);
                code_.u2(cp_.field_ref(e->resolved_owner, e->name, e->resolved_desc));
                if (!need_result) emit_pop(e->type_desc);
                return;
            }
            case Expr::MethodCall: {
                auto params = parse_method_param_descs(e->resolved_desc);
                if (!e->lhs && (e->name == "this" || e->name == "super")) {
                    emit_aload0();
                    size_t poff = 0;
                    if (e->name == "this" && cls_.captures_outer_this) {
                        emit_load("L" + cls_.outer_internal + ";", 1);
                        poff = 1;
                    } else if (e->name == "this" && cls_.kind == ClassDecl::Enum) {
                        emit_load("Ljava/lang/String;", 1);
                        emit_load("I", 2);
                        poff = 2;
                    }
                    emit_call_args(e, params, poff);
                    code_.u1(OP_INVOKESPECIAL);
                    code_.u2(cp_.method_ref(e->resolved_owner, "<init>", e->resolved_desc));
                    return;
                }
                if (e->is_static_member) {
                    emit_call_args(e, params);
                    code_.u1(OP_INVOKESTATIC);
                    if (e->is_interface_owner) {
                        note_major(52);
                        code_.u2(cp_.iface_method_ref(e->resolved_owner, e->name, e->resolved_desc));
                    } else {
                        code_.u2(cp_.method_ref(e->resolved_owner, e->name, e->resolved_desc));
                    }
                } else {
                    if (e->lhs) emit_expr(e->lhs.get(), true);
                    else emit_receiver_for(e->resolved_owner);
                    emit_call_args(e, params);
                    bool use_special = e->is_super_call || (e->is_private_member && e->resolved_owner == cls_.internal_name);
                    if (use_special) {
                        code_.u1(OP_INVOKESPECIAL);
                        if (e->is_interface_owner) {
                            note_major(e->is_private_member ? 55 : 52);
                            code_.u2(cp_.iface_method_ref(e->resolved_owner, e->name, e->resolved_desc));
                        } else {
                            code_.u2(cp_.method_ref(e->resolved_owner, e->name, e->resolved_desc));
                        }
                    } else if (e->is_interface_call) {
                        code_.u1(OP_INVOKEINTERFACE);
                        code_.u2(cp_.iface_method_ref(e->resolved_owner, e->name, e->resolved_desc));
                        uint8_t count = 1;
                        for (const auto& pd : params) count += is_wide_desc(pd) ? 2 : 1;
                        code_.u1(count);
                        code_.u1(0);
                    } else {
                        code_.u1(OP_INVOKEVIRTUAL);
                        code_.u2(cp_.method_ref(e->resolved_owner, e->name, e->resolved_desc));
                    }
                }
                std::string raw_ret = parse_method_return_desc(e->resolved_desc);
                if (!need_result) {
                    emit_pop(raw_ret);
                } else if (raw_ret != e->type_desc && raw_ret != "V" && !e->type_desc.empty()) {
                    emit_convert(raw_ret, e->type_desc);
                }
                return;
            }
            case Expr::NewObj: {
                code_.u1(OP_NEW);
                code_.u2(cp_.class_ref(e->resolved_owner));
                if (need_result) code_.u1(OP_DUP);
                auto params = parse_method_param_descs(e->resolved_desc);
                size_t poff = 0;
                if (e->third) {
                    emit_expr(e->third.get(), true);
                    poff = 1;
                } else if (e->captures_this) {
                    if (!params.empty() && is_ref_desc(params[0])) {
                        emit_receiver_for(descriptor_to_internal(params[0]));
                    } else {
                        emit_aload0();
                    }
                    poff = 1;
                }
                for (size_t i = 0; i < e->captured_vars.size(); ++i) {
                    if (const LocalSlot* ls = find_local(e->captured_vars[i])) {
                        emit_load(ls->desc, ls->slot);
                    } else {
                        std::string vdesc = e->captured_types[i];
                        emit_aload0();
                        code_.u1(OP_GETFIELD);
                        code_.u2(cp_.field_ref(cls_.internal_name, "val$" + e->captured_vars[i], vdesc));
                    }
                    ++poff;
                }
                emit_call_args(e, params, poff);
                code_.u1(OP_INVOKESPECIAL);
                code_.u2(cp_.method_ref(e->resolved_owner, "<init>", e->resolved_desc));
                return;
            }
            case Expr::Lambda: {
                code_.u1(OP_NEW);
                code_.u2(cp_.class_ref(e->synthetic_class_name));
                if (need_result) code_.u1(OP_DUP);
                if (e->captures_this) emit_aload0();
                for (size_t i = 0; i < e->captured_vars.size(); ++i) {
                    if (e->captured_vars[i] == "$recv" && e->third) {
                        emit_expr(e->third.get(), true);
                    } else if (const LocalSlot* ls = find_local(e->captured_vars[i])) {
                        emit_load(ls->desc, ls->slot);
                    } else {
                        emit_aload0();
                        code_.u1(OP_GETFIELD);
                        code_.u2(cp_.field_ref(cls_.internal_name, "val$" + e->captured_vars[i], e->captured_types[i]));
                    }
                }
                code_.u1(OP_INVOKESPECIAL);
                code_.u2(cp_.method_ref(e->synthetic_class_name, "<init>", e->resolved_desc));
                return;
            }
            case Expr::NewArray: {
                if (e->rhs) {
                    emit_expr(e->rhs.get(), need_result);
                    return;
                }
                for (auto& d : e->args) {
                    emit_expr(d.get(), true);
                    emit_convert(d->type_desc, "I");
                }
                if (e->args.size() == 1) {
                    std::string elem = e->type_desc.size() > 1 ? e->type_desc.substr(1) : "Ljava/lang/Object;";
                    emit_new_1d_array(elem);
                } else {
                    code_.u1(OP_MULTIANEWARRAY);
                    code_.u2(cp_.class_ref(e->type_desc));
                    code_.u1(uint8_t(e->args.size()));
                }
                if (!need_result) code_.u1(OP_POP);
                return;
            }
            case Expr::ArrayInit: {
                std::string elem = (!e->type_desc.empty() && e->type_desc[0] == '[') ? e->type_desc.substr(1) : "Ljava/lang/Object;";
                emit_int_const(int32_t(e->args.size()));
                emit_new_1d_array(elem);
                for (size_t i = 0; i < e->args.size(); ++i) {
                    code_.u1(OP_DUP);
                    emit_int_const(int32_t(i));
                    emit_expr(e->args[i].get(), true);
                    emit_convert(e->args[i]->type_desc, elem);
                    emit_array_store(elem);
                }
                if (!need_result) code_.u1(OP_POP);
                return;
            }
            case Expr::ArrayAccess: {
                emit_expr(e->lhs.get(), true);
                emit_expr(e->rhs.get(), true);
                emit_convert(e->rhs->type_desc, "I");
                emit_array_load(e->type_desc);
                if (!need_result) emit_pop(e->type_desc);
                return;
            }
            case Expr::Unary: {
                if (e->op == "+") {
                    emit_expr(e->lhs.get(), need_result);
                    if (need_result) emit_convert(e->lhs->type_desc, e->type_desc);
                    return;
                }
                if (e->op == "-") {
                    if (e->lhs->kind == Expr::Unary && e->lhs->op == "-" && e->type_desc == e->lhs->type_desc &&
                        (e->type_desc == "I" || e->type_desc == "J")) {
                        emit_expr(e->lhs->lhs.get(), need_result);
                        if (need_result) emit_convert(e->lhs->lhs->type_desc, e->type_desc);
                        return;
                    }
                    emit_expr(e->lhs.get(), true);
                    emit_convert(e->lhs->type_desc, e->type_desc);
                    if (e->type_desc == "J") code_.u1(OP_LNEG);
                    else if (e->type_desc == "F") code_.u1(OP_FNEG);
                    else if (e->type_desc == "D") code_.u1(OP_DNEG);
                    else code_.u1(OP_INEG);
                    if (!need_result) emit_pop(e->type_desc);
                    return;
                }
                if (e->op == "~") {
                    if (e->lhs->kind == Expr::Unary && e->lhs->op == "~" && e->type_desc == e->lhs->type_desc) {
                        emit_expr(e->lhs->lhs.get(), need_result);
                        if (need_result) emit_convert(e->lhs->lhs->type_desc, e->type_desc);
                        return;
                    }
                    emit_expr(e->lhs.get(), true);
                    emit_convert(e->lhs->type_desc, e->type_desc);
                    if (e->type_desc == "J") { emit_long_const(-1); code_.u1(OP_LXOR); }
                    else { emit_int_const(-1); code_.u1(OP_IXOR); }
                    if (!need_result) emit_pop(e->type_desc);
                    return;
                }
                if (e->op == "!") {
                    if (e->lhs->kind == Expr::Unary && e->lhs->op == "!") {
                        emit_expr(e->lhs->lhs.get(), need_result);
                        if (need_result) emit_convert(e->lhs->lhs->type_desc, "Z");
                        return;
                    }
                    emit_expr(e->lhs.get(), true);
                    emit_convert(e->lhs->type_desc, "Z");
                    code_.u1(OP_ICONST_1);
                    code_.u1(OP_IXOR);
                    if (!need_result) code_.u1(OP_POP);
                    return;
                }
                // ++pre, ++post, --pre, --post
                bool is_inc = (e->op[0] == '+');
                bool is_pre = ends_with(e->op, "pre");
                int delta = is_inc ? 1 : -1;
                const Expr* target = e->lhs.get();
                std::string td = target->type_desc;

                // Fast path: int local variable with iinc
                if (target->kind == Expr::Ident) {
                    if (const LocalSlot* ls = find_local(target->name)) {
                        if (ls->desc == "I") {
                            if (!is_pre && need_result) emit_load("I", ls->slot);
                            emit_iinc(ls->slot, delta);
                            if (is_pre && need_result) emit_load("I", ls->slot);
                            return;
                        }
                    }
                }
                // General path via temp local (handles primitives AND boxed wrappers Integer/Long/etc.)
                int tmp = need_result ? alloc_local("", td) : -1;
                std::string unbox = is_ref_desc(td) ? unbox_prim_desc(descriptor_to_internal(td)) : "";
                std::string ptd = unbox.empty() ? td : unbox;
                auto emit_delta = [&]() {
                    if (!unbox.empty()) emit_convert(td, unbox);
                    if (ptd == "J") { emit_long_const(delta); code_.u1(OP_LADD); }
                    else if (ptd == "F") { emit_float_const(float(delta)); code_.u1(OP_FADD); }
                    else if (ptd == "D") { emit_double_const(double(delta)); code_.u1(OP_DADD); }
                    else { emit_int_const(delta); code_.u1(OP_IADD); emit_convert("I", ptd); }
                    if (!unbox.empty()) emit_convert(ptd, td);
                };
                if (target->kind == Expr::Ident) {
                    if (const LocalSlot* ls = find_local(target->name)) {
                        emit_load(td, ls->slot);
                        if (!is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                        emit_delta();
                        if (is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                        emit_store(td, ls->slot);
                        if (need_result) emit_load(td, tmp);
                        return;
                    }
                }
                // Field or array inc/dec
                if (target->kind == Expr::ArrayAccess) {
                    int arr_s = alloc_local("", target->lhs->type_desc);
                    int idx_s = alloc_local("", "I");
                    emit_expr(target->lhs.get(), true); emit_store(target->lhs->type_desc, arr_s);
                    emit_expr(target->rhs.get(), true); emit_convert(target->rhs->type_desc, "I"); emit_store("I", idx_s);
                    emit_load(target->lhs->type_desc, arr_s);
                    emit_load("I", idx_s);
                    emit_load(target->lhs->type_desc, arr_s);
                    emit_load("I", idx_s);
                    emit_array_load(td);
                    if (!is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                    emit_delta();
                    if (is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                    emit_array_store(td);
                    if (need_result) emit_load(td, tmp);
                    return;
                }
                // Field
                if (target->is_static_member) {
                    code_.u1(OP_GETSTATIC); code_.u2(cp_.field_ref(target->resolved_owner, target->name, target->resolved_desc));
                    if (!is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                    emit_delta();
                    if (is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                    code_.u1(OP_PUTSTATIC); code_.u2(cp_.field_ref(target->resolved_owner, target->name, target->resolved_desc));
                    if (need_result) emit_load(td, tmp);
                } else {
                    int obj_s = alloc_local("", "L" + target->resolved_owner + ";");
                    if (target->kind == Expr::FieldAccess) emit_expr(target->lhs.get(), true);
                    else emit_receiver_for(target->resolved_owner);
                    emit_store("L" + target->resolved_owner + ";", obj_s);
                    emit_load("L" + target->resolved_owner + ";", obj_s);
                    code_.u1(OP_DUP);
                    code_.u1(OP_GETFIELD); code_.u2(cp_.field_ref(target->resolved_owner, target->name, target->resolved_desc));
                    if (!is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                    emit_delta();
                    if (is_pre && need_result) { emit_dup(td); emit_store(td, tmp); }
                    code_.u1(OP_PUTFIELD); code_.u2(cp_.field_ref(target->resolved_owner, target->name, target->resolved_desc));
                    if (need_result) emit_load(td, tmp);
                }
                return;
            }
            case Expr::Binary: {
                // Assignment `lhs = rhs`
                if (e->op == "=") {
                    const Expr* lhs = e->lhs.get();
                    if (lhs->kind == Expr::Ident) {
                        if (const LocalSlot* ls = find_local(lhs->name)) {
                            emit_expr(e->rhs.get(), true);
                            emit_convert(e->rhs->type_desc, ls->desc);
                            if (need_result) emit_dup(ls->desc);
                            emit_store(ls->desc, ls->slot);
                            return;
                        }
                        if (!lhs->is_static_member) emit_receiver_for(lhs->resolved_owner);
                        emit_expr(e->rhs.get(), true);
                        emit_convert(e->rhs->type_desc, lhs->resolved_desc);
                        int tmp = -1;
                        if (need_result) { tmp = alloc_local("", lhs->resolved_desc); emit_dup(lhs->resolved_desc); emit_store(lhs->resolved_desc, tmp); }
                        emit_store_lvalue(lhs, lhs->resolved_desc);
                        if (need_result) emit_load(lhs->resolved_desc, tmp);
                        return;
                    }
                    if (lhs->kind == Expr::FieldAccess) {
                        if (!lhs->is_static_member) emit_expr(lhs->lhs.get(), true);
                        emit_expr(e->rhs.get(), true);
                        emit_convert(e->rhs->type_desc, lhs->resolved_desc);
                        int tmp = -1;
                        if (need_result) { tmp = alloc_local("", lhs->resolved_desc); emit_dup(lhs->resolved_desc); emit_store(lhs->resolved_desc, tmp); }
                        emit_store_lvalue(lhs, lhs->resolved_desc);
                        if (need_result) emit_load(lhs->resolved_desc, tmp);
                        return;
                    }
                    if (lhs->kind == Expr::ArrayAccess) {
                        emit_expr(lhs->lhs.get(), true);
                        emit_expr(lhs->rhs.get(), true);
                        emit_convert(lhs->rhs->type_desc, "I");
                        emit_expr(e->rhs.get(), true);
                        emit_convert(e->rhs->type_desc, lhs->type_desc);
                        int tmp = -1;
                        if (need_result) { tmp = alloc_local("", lhs->type_desc); emit_dup(lhs->type_desc); emit_store(lhs->type_desc, tmp); }
                        emit_array_store(lhs->type_desc);
                        if (need_result) emit_load(lhs->type_desc, tmp);
                        return;
                    }
                    return;
                }
                // Compound assignment `+=`, `-=`, etc.
                if (e->op.size() >= 2 && e->op.back() == '=' && e->op != "==" && e->op != "!=" && e->op != "<=" && e->op != ">=") {
                    std::string bop = e->op.substr(0, e->op.size() - 1);
                    const Expr* lhs = e->lhs.get();
                    std::string ltd = lhs->type_desc;
                    // Fast path: `i += k` or `i -= k` on int local with constant k in int16 range -> iinc!
                    if ((bop == "+" || bop == "-") && lhs->kind == Expr::Ident && ltd == "I" &&
                        e->rhs->const_val.kind == ConstValue::INT) {
                        if (const LocalSlot* ls = find_local(lhs->name)) {
                            int64_t delta = (bop == "+") ? e->rhs->const_val.i : -e->rhs->const_val.i;
                            if (delta >= -32768 && delta <= 32767) {
                                emit_iinc(ls->slot, int32_t(delta));
                                if (need_result) emit_load("I", ls->slot);
                                return;
                            }
                        }
                    }
                    int tmp = need_result ? alloc_local("", ltd) : -1;

                    auto emit_op_body = [&]() {
                        if (bop == "+" && (ltd == "Ljava/lang/String;" ||
                                           (e->rhs->type_desc == "Ljava/lang/String;" &&
                                            (ltd == "Ljava/lang/Object;" || ltd == "Ljava/lang/CharSequence;" || ltd == "Ljava/io/Serializable;")))) {
                            int sv = alloc_local("", ltd);
                            emit_store(ltd, sv);
                            code_.u1(OP_NEW); code_.u2(cp_.class_ref("java/lang/StringBuilder"));
                            code_.u1(OP_DUP);
                            code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "<init>", "()V"));
                            emit_load(ltd, sv);
                            code_.u1(OP_INVOKEVIRTUAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "append",
                                ltd == "Ljava/lang/String;" ? "(Ljava/lang/String;)Ljava/lang/StringBuilder;" : "(Ljava/lang/Object;)Ljava/lang/StringBuilder;"));
                            emit_expr(e->rhs.get(), true);
                            std::string rd = e->rhs->type_desc;
                            std::string ad = (rd == "I" || rd == "B" || rd == "S") ? "(I)" :
                                             (rd == "J" || rd == "F" || rd == "D" || rd == "C" || rd == "Z") ? ("(" + rd + ")") :
                                             (rd == "Ljava/lang/String;") ? "(Ljava/lang/String;)" : "(Ljava/lang/Object;)";
                            code_.u1(OP_INVOKEVIRTUAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "append", ad + "Ljava/lang/StringBuilder;"));
                            code_.u1(OP_INVOKEVIRTUAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "toString", "()Ljava/lang/String;"));
                        } else {
                            std::string lu = is_ref_desc(ltd) ? unbox_prim_desc(descriptor_to_internal(ltd)) : ltd;
                            std::string ru = is_ref_desc(e->rhs->type_desc) ? unbox_prim_desc(descriptor_to_internal(e->rhs->type_desc)) : e->rhs->type_desc;
                            if (lu.empty()) lu = "I";
                            if (ru.empty()) ru = "I";
                            std::string promo = (bop == "<<" || bop == ">>" || bop == ">>>")
                                ? ((lu == "J") ? "J" : "I")
                                : ((lu == "D" || ru == "D") ? "D" :
                                   (lu == "F" || ru == "F") ? "F" :
                                   (lu == "J" || ru == "J") ? "J" : "I");
                            emit_convert(ltd, promo);
                            emit_expr(e->rhs.get(), true);
                            if (bop == "<<" || bop == ">>" || bop == ">>>") emit_convert(e->rhs->type_desc, "I");
                            else emit_convert(e->rhs->type_desc, promo);
                            emit_arith_op(bop, promo);
                            emit_convert(promo, ltd);
                        }
                    };

                    if (lhs->kind == Expr::Ident) {
                        if (const LocalSlot* ls = find_local(lhs->name)) {
                            emit_load(ltd, ls->slot);
                            emit_op_body();
                            if (need_result) { emit_dup(ltd); emit_store(ltd, tmp); }
                            emit_store(ltd, ls->slot);
                            if (need_result) emit_load(ltd, tmp);
                            return;
                        }
                    }
                    if (lhs->kind == Expr::ArrayAccess) {
                        int as = alloc_local("", lhs->lhs->type_desc);
                        int is = alloc_local("", "I");
                        emit_expr(lhs->lhs.get(), true); emit_store(lhs->lhs->type_desc, as);
                        emit_expr(lhs->rhs.get(), true); emit_convert(lhs->rhs->type_desc, "I"); emit_store("I", is);
                        emit_load(lhs->lhs->type_desc, as); emit_load("I", is);
                        emit_load(lhs->lhs->type_desc, as); emit_load("I", is);
                        emit_array_load(ltd);
                        emit_op_body();
                        if (need_result) { emit_dup(ltd); emit_store(ltd, tmp); }
                        emit_array_store(ltd);
                        if (need_result) emit_load(ltd, tmp);
                        return;
                    }
                    if (lhs->is_static_member) {
                        code_.u1(OP_GETSTATIC); code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
                        emit_op_body();
                        if (need_result) { emit_dup(ltd); emit_store(ltd, tmp); }
                        code_.u1(OP_PUTSTATIC); code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
                        if (need_result) emit_load(ltd, tmp);
                    } else {
                        int os = alloc_local("", "L" + lhs->resolved_owner + ";");
                        if (lhs->kind == Expr::FieldAccess) emit_expr(lhs->lhs.get(), true);
                        else emit_receiver_for(lhs->resolved_owner);
                        emit_store("L" + lhs->resolved_owner + ";", os);
                        emit_load("L" + lhs->resolved_owner + ";", os);
                        code_.u1(OP_DUP);
                        code_.u1(OP_GETFIELD); code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
                        emit_op_body();
                        if (need_result) { emit_dup(ltd); emit_store(ltd, tmp); }
                        code_.u1(OP_PUTFIELD); code_.u2(cp_.field_ref(lhs->resolved_owner, lhs->name, lhs->resolved_desc));
                        if (need_result) emit_load(ltd, tmp);
                    }
                    return;
                }
                // Short-circuit && / || (with constant dead-branch elimination)
                if (e->op == "&&") {
                    if (e->lhs->const_val.kind == ConstValue::INT) {
                        if (!e->lhs->const_val.i) { if (need_result) code_.u1(OP_ICONST_0); return; }
                        emit_expr(e->rhs.get(), need_result);
                        if (need_result) emit_convert(e->rhs->type_desc, "Z");
                        return;
                    }
                    int l_false = new_label(), l_end = new_label();
                    emit_cond_jump(e->lhs.get(), l_false, false);
                    emit_cond_jump(e->rhs.get(), l_false, false);
                    if (need_result) code_.u1(OP_ICONST_1);
                    emit_branch(OP_GOTO, l_end);
                    bind(l_false);
                    if (need_result) code_.u1(OP_ICONST_0);
                    bind(l_end);
                    return;
                }
                if (e->op == "||") {
                    if (e->lhs->const_val.kind == ConstValue::INT) {
                        if (e->lhs->const_val.i) { if (need_result) code_.u1(OP_ICONST_1); return; }
                        emit_expr(e->rhs.get(), need_result);
                        if (need_result) emit_convert(e->rhs->type_desc, "Z");
                        return;
                    }
                    int l_true = new_label(), l_end = new_label();
                    emit_cond_jump(e->lhs.get(), l_true, true);
                    emit_cond_jump(e->rhs.get(), l_true, true);
                    if (need_result) code_.u1(OP_ICONST_0);
                    emit_branch(OP_GOTO, l_end);
                    bind(l_true);
                    if (need_result) code_.u1(OP_ICONST_1);
                    bind(l_end);
                    return;
                }
                // String concat
                if (e->op == "+" && e->type_desc == "Ljava/lang/String;") {
                    emit_string_concat(e);
                    if (!need_result) code_.u1(OP_POP);
                    return;
                }
                // Comparisons
                if (e->op == "==" || e->op == "!=" || e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=") {
                    if (!need_result) { emit_expr(e->lhs.get(), false); emit_expr(e->rhs.get(), false); return; }
                    emit_comparison(e);
                    return;
                }
                // Algebraic & strength reductions for int/long (preserves side effects & exceptions!)
                if (e->type_desc == "I" || e->type_desc == "J") {
                    bool is_long = (e->type_desc == "J");
                    auto get_ic = [&](const Expr* ex, int64_t& v) -> bool {
                        if (ex->const_val.kind == ConstValue::INT || ex->const_val.kind == ConstValue::LONG) {
                            v = ex->const_val.i; return true;
                        }
                        return false;
                    };
                    auto emit_as_td = [&](const Expr* ex, bool nr) {
                        emit_expr(ex, nr);
                        if (nr) emit_convert(ex->type_desc, e->type_desc);
                    };
                    auto emit_zero_or_neg1 = [&](int64_t v) {
                        if (!need_result) return;
                        if (is_long) emit_long_const(v); else emit_int_const(int32_t(v));
                    };
                    int64_t lc = 0, rc = 0;
                    bool has_l = get_ic(e->lhs.get(), lc);
                    bool has_r = get_ic(e->rhs.get(), rc);
                    if (e->op == "+") {
                        if (has_r && rc == 0) { emit_as_td(e->lhs.get(), need_result); return; }
                        if (has_l && lc == 0) { emit_as_td(e->rhs.get(), need_result); return; }
                    } else if (e->op == "-") {
                        if (has_r && rc == 0) { emit_as_td(e->lhs.get(), need_result); return; }
                        if (has_l && lc == 0) { emit_as_td(e->rhs.get(), need_result); if (need_result) code_.u1(is_long ? OP_LNEG : OP_INEG); return; }
                    } else if (e->op == "*") {
                        if (has_r && rc == 1) { emit_as_td(e->lhs.get(), need_result); return; }
                        if (has_l && lc == 1) { emit_as_td(e->rhs.get(), need_result); return; }
                        if (has_r && rc == -1) { emit_as_td(e->lhs.get(), need_result); if (need_result) code_.u1(is_long ? OP_LNEG : OP_INEG); return; }
                        if (has_l && lc == -1) { emit_as_td(e->rhs.get(), need_result); if (need_result) code_.u1(is_long ? OP_LNEG : OP_INEG); return; }
                        if (has_r && rc == 0) { emit_expr(e->lhs.get(), false); emit_zero_or_neg1(0); return; }
                        if (has_l && lc == 0) { emit_expr(e->rhs.get(), false); emit_zero_or_neg1(0); return; }
                        if (has_r && rc > 1) {
                            int sh = pow2_shift(uint64_t(rc), is_long ? 62 : 30);
                            if (sh > 0) { emit_as_td(e->lhs.get(), need_result); if (need_result) { emit_int_const(sh); code_.u1(is_long ? OP_LSHL : OP_ISHL); } return; }
                        }
                        if (has_l && lc > 1) {
                            int sh = pow2_shift(uint64_t(lc), is_long ? 62 : 30);
                            if (sh > 0) { emit_as_td(e->rhs.get(), need_result); if (need_result) { emit_int_const(sh); code_.u1(is_long ? OP_LSHL : OP_ISHL); } return; }
                        }
                    } else if (e->op == "/") {
                        if (has_r && rc == 1) { emit_as_td(e->lhs.get(), need_result); return; }
                        if (has_r && rc == -1) { emit_as_td(e->lhs.get(), need_result); if (need_result) code_.u1(is_long ? OP_LNEG : OP_INEG); return; }
                    } else if (e->op == "%") {
                        if (has_r && (rc == 1 || rc == -1)) { emit_expr(e->lhs.get(), false); emit_zero_or_neg1(0); return; }
                    } else if (e->op == "&") {
                        if (has_r && (is_long ? rc == -1 : int32_t(rc) == -1)) { emit_as_td(e->lhs.get(), need_result); return; }
                        if (has_l && (is_long ? lc == -1 : int32_t(lc) == -1)) { emit_as_td(e->rhs.get(), need_result); return; }
                        if (has_r && rc == 0) { emit_expr(e->lhs.get(), false); emit_zero_or_neg1(0); return; }
                        if (has_l && lc == 0) { emit_expr(e->rhs.get(), false); emit_zero_or_neg1(0); return; }
                    } else if (e->op == "|") {
                        if (has_r && rc == 0) { emit_as_td(e->lhs.get(), need_result); return; }
                        if (has_l && lc == 0) { emit_as_td(e->rhs.get(), need_result); return; }
                        if (has_r && (is_long ? rc == -1 : int32_t(rc) == -1)) { emit_expr(e->lhs.get(), false); emit_zero_or_neg1(-1); return; }
                        if (has_l && (is_long ? lc == -1 : int32_t(lc) == -1)) { emit_expr(e->rhs.get(), false); emit_zero_or_neg1(-1); return; }
                    } else if (e->op == "^") {
                        if (has_r && rc == 0) { emit_as_td(e->lhs.get(), need_result); return; }
                        if (has_l && lc == 0) { emit_as_td(e->rhs.get(), need_result); return; }
                    } else if (e->op == "<<" || e->op == ">>" || e->op == ">>>") {
                        if (has_r && ((is_long ? (rc & 63) : (rc & 31)) == 0)) { emit_as_td(e->lhs.get(), need_result); return; }
                    }
                }
                // Arithmetic / Bitwise / Shift
                emit_expr(e->lhs.get(), true);
                if (e->op == "<<" || e->op == ">>" || e->op == ">>>") {
                    emit_convert(e->lhs->type_desc, e->type_desc);
                    emit_expr(e->rhs.get(), true);
                    emit_convert(e->rhs->type_desc, "I");
                } else {
                    emit_convert(e->lhs->type_desc, e->type_desc);
                    emit_expr(e->rhs.get(), true);
                    emit_convert(e->rhs->type_desc, e->type_desc);
                }
                emit_arith_op(e->op, e->type_desc);
                if (!need_result) emit_pop(e->type_desc);
                return;
            }
            case Expr::Ternary: {
                if (e->lhs->const_val.kind == ConstValue::INT) {
                    const Expr* branch = e->lhs->const_val.i ? e->rhs.get() : e->third.get();
                    emit_expr(branch, need_result);
                    if (need_result) emit_convert(branch->type_desc, e->type_desc);
                    return;
                }
                int l_else = new_label(), l_end = new_label();
                emit_cond_jump(e->lhs.get(), l_else, false);
                emit_expr(e->rhs.get(), need_result);
                if (need_result) emit_convert(e->rhs->type_desc, e->type_desc);
                emit_branch(OP_GOTO, l_end);
                bind(l_else);
                emit_expr(e->third.get(), need_result);
                if (need_result) emit_convert(e->third->type_desc, e->type_desc);
                bind(l_end);
                return;
            }
            case Expr::SwitchExpr: {
                int l_end = new_label();
                std::string rdesc = (e->type_desc.empty() || e->type_desc == "V") ? "Ljava/lang/Object;" : e->type_desc;
                int res_slot = need_result ? alloc_local("", rdesc) : -1;
                switch_expr_stack_.push_back({res_slot, rdesc, l_end, unwind_stack_.size(), need_result});
                emit_switch_common(e->lhs.get(), e->switch_groups, "", l_end, /*is_expr=*/true, e->is_exhaustive_switch);
                switch_expr_stack_.pop_back();
                bind(l_end);
                if (need_result) emit_load(rdesc, res_slot);
                return;
            }
            case Expr::Cast: {
                emit_expr(e->lhs.get(), need_result);
                if (need_result) emit_convert(e->lhs->type_desc, e->type_desc);
                return;
            }
            case Expr::InstanceOf: {
                emit_expr(e->lhs.get(), true);
                if (!e->pattern_var.empty()) code_.u1(OP_DUP);
                code_.u1(OP_INSTANCEOF);
                code_.u2(cp_.class_ref(descriptor_to_internal(e->type_ref.resolved_desc)));
                if (!e->pattern_var.empty()) {
                    int l_no = new_label(), l_done = new_label();
                    int slot = alloc_local(e->pattern_var, e->type_ref.resolved_desc);
                    code_.u1(OP_DUP);
                    emit_branch(OP_IFEQ, l_no);
                    code_.u1(OP_SWAP);
                    code_.u1(OP_CHECKCAST);
                    code_.u2(cp_.class_ref(descriptor_to_internal(e->type_ref.resolved_desc)));
                    emit_store(e->type_ref.resolved_desc, slot);
                    emit_branch(OP_GOTO, l_done);
                    bind(l_no);
                    code_.u1(OP_SWAP);
                    code_.u1(OP_POP);
                    // Initialize pattern slot to null on false path so JVM verifier always sees a valid ref type!
                    code_.u1(OP_ACONST_NULL);
                    emit_store(e->type_ref.resolved_desc, slot);
                    bind(l_done);
                }
                if (!need_result) code_.u1(OP_POP);
                return;
            }
            case Expr::ClassLit: {
                if (!need_result) return;
                std::string d = e->type_ref.resolved_desc;
                if (is_primitive_desc(d)) {
                    std::string box = (d == "V") ? "java/lang/Void" : box_type_internal(d);
                    code_.u1(OP_GETSTATIC);
                    code_.u2(cp_.field_ref(box, "TYPE", "Ljava/lang/Class;"));
                } else {
                    emit_ldc(cp_.class_ref(descriptor_to_internal(d)));
                }
                return;
            }
            case Expr::MethodRef:
                return;
        }
    }

    void emit_arith_op(const std::string& op, const std::string& td) {
        if (td == "J") {
            if (op == "+") code_.u1(OP_LADD);
            else if (op == "-") code_.u1(OP_LSUB);
            else if (op == "*") code_.u1(OP_LMUL);
            else if (op == "/") code_.u1(OP_LDIV);
            else if (op == "%") code_.u1(OP_LREM);
            else if (op == "&") code_.u1(OP_LAND);
            else if (op == "|") code_.u1(OP_LOR);
            else if (op == "^") code_.u1(OP_LXOR);
            else if (op == "<<") code_.u1(OP_LSHL);
            else if (op == ">>") code_.u1(OP_LSHR);
            else if (op == ">>>") code_.u1(OP_LUSHR);
        } else if (td == "F") {
            if (op == "+") code_.u1(OP_FADD);
            else if (op == "-") code_.u1(OP_FSUB);
            else if (op == "*") code_.u1(OP_FMUL);
            else if (op == "/") code_.u1(OP_FDIV);
            else if (op == "%") code_.u1(OP_FREM);
        } else if (td == "D") {
            if (op == "+") code_.u1(OP_DADD);
            else if (op == "-") code_.u1(OP_DSUB);
            else if (op == "*") code_.u1(OP_DMUL);
            else if (op == "/") code_.u1(OP_DDIV);
            else if (op == "%") code_.u1(OP_DREM);
        } else {
            if (op == "+") code_.u1(OP_IADD);
            else if (op == "-") code_.u1(OP_ISUB);
            else if (op == "*") code_.u1(OP_IMUL);
            else if (op == "/") code_.u1(OP_IDIV);
            else if (op == "%") code_.u1(OP_IREM);
            else if (op == "&") code_.u1(OP_IAND);
            else if (op == "|") code_.u1(OP_IOR);
            else if (op == "^") code_.u1(OP_IXOR);
            else if (op == "<<") code_.u1(OP_ISHL);
            else if (op == ">>") code_.u1(OP_ISHR);
            else if (op == ">>>") code_.u1(OP_IUSHR);
        }
    }

    // Emit direct conditional jump without materializing a 0/1 boolean on stack!
    void emit_cond_jump(const Expr* e, int target_lbl, bool jump_if_true) {
        if (!e) return;
        record_line(e->line);
        if (e->kind == Expr::BoolLit) {
            if (e->bool_val == jump_if_true) emit_branch(OP_GOTO, target_lbl);
            return;
        }
        if (e->const_val.kind == ConstValue::INT && e->type_desc == "Z" &&
            (e->kind == Expr::Unary || e->kind == Expr::Binary || e->kind == Expr::Ternary ||
             e->kind == Expr::Cast || e->kind == Expr::Ident)) {
            if ((e->const_val.i != 0) == jump_if_true) emit_branch(OP_GOTO, target_lbl);
            return;
        }
        if (e->kind == Expr::Unary && e->op == "!") {
            emit_cond_jump(e->lhs.get(), target_lbl, !jump_if_true);
            return;
        }
        if (e->kind == Expr::InstanceOf && !e->pattern_var.empty()) {
            emit_expr(e->lhs.get(), true);
            code_.u1(OP_DUP);
            code_.u1(OP_INSTANCEOF);
            code_.u2(cp_.class_ref(descriptor_to_internal(e->type_ref.resolved_desc)));
            int slot = alloc_local(e->pattern_var, e->type_ref.resolved_desc);
            int l_no = new_label(), l_after = new_label();
            emit_branch(OP_IFEQ, l_no);
            code_.u1(OP_CHECKCAST);
            code_.u2(cp_.class_ref(descriptor_to_internal(e->type_ref.resolved_desc)));
            emit_store(e->type_ref.resolved_desc, slot);
            if (jump_if_true) emit_branch(OP_GOTO, target_lbl);
            else emit_branch(OP_GOTO, l_after);
            bind(l_no);
            code_.u1(OP_POP);
            code_.u1(OP_ACONST_NULL);
            emit_store(e->type_ref.resolved_desc, slot);
            if (!jump_if_true) emit_branch(OP_GOTO, target_lbl);
            bind(l_after);
            return;
        }
        if (e->kind == Expr::Binary) {
            if (e->op == "&&") {
                if (e->lhs->const_val.kind == ConstValue::INT) {
                    if (!e->lhs->const_val.i) { if (!jump_if_true) emit_branch(OP_GOTO, target_lbl); return; }
                    emit_cond_jump(e->rhs.get(), target_lbl, jump_if_true); return;
                }
                if (jump_if_true) {
                    int l_fail = new_label();
                    emit_cond_jump(e->lhs.get(), l_fail, false);
                    emit_cond_jump(e->rhs.get(), target_lbl, true);
                    bind(l_fail);
                } else {
                    emit_cond_jump(e->lhs.get(), target_lbl, false);
                    emit_cond_jump(e->rhs.get(), target_lbl, false);
                }
                return;
            }
            if (e->op == "||") {
                if (e->lhs->const_val.kind == ConstValue::INT) {
                    if (e->lhs->const_val.i) { if (jump_if_true) emit_branch(OP_GOTO, target_lbl); return; }
                    emit_cond_jump(e->rhs.get(), target_lbl, jump_if_true); return;
                }
                if (jump_if_true) {
                    emit_cond_jump(e->lhs.get(), target_lbl, true);
                    emit_cond_jump(e->rhs.get(), target_lbl, true);
                } else {
                    int l_ok = new_label();
                    emit_cond_jump(e->lhs.get(), l_ok, true);
                    emit_cond_jump(e->rhs.get(), target_lbl, false);
                    bind(l_ok);
                }
                return;
            }
            if (e->op == "==" || e->op == "!=" || e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=") {
                std::string op = e->op;
                if (!jump_if_true) {
                    if (op == "==") op = "!=";
                    else if (op == "!=") op = "==";
                    else if (op == "<") op = ">=";
                    else if (op == "<=") op = ">";
                    else if (op == ">") op = "<=";
                    else if (op == ">=") op = "<";
                }
                std::string lt = e->lhs->type_desc, rt = e->rhs->type_desc;
                bool ref_cmp = (op == "==" || op == "!=") &&
                               (is_ref_desc(lt) || lt == "<null>") &&
                               (is_ref_desc(rt) || rt == "<null>");
                if (ref_cmp) {
                    if (e->rhs->kind == Expr::NullLit) {
                        emit_expr(e->lhs.get(), true);
                        emit_branch(op == "==" ? OP_IFNULL : OP_IFNONNULL, target_lbl);
                    } else if (e->lhs->kind == Expr::NullLit) {
                        emit_expr(e->rhs.get(), true);
                        emit_branch(op == "==" ? OP_IFNULL : OP_IFNONNULL, target_lbl);
                    } else {
                        emit_expr(e->lhs.get(), true);
                        emit_expr(e->rhs.get(), true);
                        emit_branch(op == "==" ? OP_IF_ACMPEQ : OP_IF_ACMPNE, target_lbl);
                    }
                    return;
                }
                if (is_ref_desc(lt)) lt = unbox_prim_desc(descriptor_to_internal(lt));
                if (is_ref_desc(rt)) rt = unbox_prim_desc(descriptor_to_internal(rt));
                std::string pt = (lt == "D" || rt == "D") ? "D" :
                                 (lt == "F" || rt == "F") ? "F" :
                                 (lt == "J" || rt == "J") ? "J" : "I";
                auto is_const_zero = [](const Expr* ex) {
                    return (ex->kind == Expr::IntLit && ex->int_val == 0) ||
                           (ex->kind == Expr::BoolLit && !ex->bool_val) ||
                           (ex->const_val.kind == ConstValue::INT && ex->const_val.i == 0);
                };
                auto zero_branch_op = [](const std::string& cmp) -> uint8_t {
                    if (cmp == "!=") return OP_IFNE;
                    if (cmp == "<") return OP_IFLT;
                    if (cmp == "<=") return OP_IFLE;
                    if (cmp == ">") return OP_IFGT;
                    if (cmp == ">=") return OP_IFGE;
                    return OP_IFEQ;
                };
                if (pt == "I" && is_const_zero(e->rhs.get())) {
                    emit_expr(e->lhs.get(), true); emit_convert(e->lhs->type_desc, "I");
                    emit_branch(zero_branch_op(op), target_lbl);
                    return;
                }
                if (pt == "I" && is_const_zero(e->lhs.get())) {
                    emit_expr(e->rhs.get(), true); emit_convert(e->rhs->type_desc, "I");
                    std::string flipped = (op == "<") ? ">" : (op == "<=") ? ">=" :
                                          (op == ">") ? "<" : (op == ">=") ? "<=" : op;
                    emit_branch(zero_branch_op(flipped), target_lbl);
                    return;
                }
                emit_expr(e->lhs.get(), true); emit_convert(e->lhs->type_desc, pt);
                emit_expr(e->rhs.get(), true); emit_convert(e->rhs->type_desc, pt);
                if (pt == "I") {
                    uint8_t bop = OP_IF_ICMPEQ;
                    if (op == "!=") bop = OP_IF_ICMPNE;
                    else if (op == "<") bop = OP_IF_ICMPLT;
                    else if (op == "<=") bop = OP_IF_ICMPLE;
                    else if (op == ">") bop = OP_IF_ICMPGT;
                    else if (op == ">=") bop = OP_IF_ICMPGE;
                    emit_branch(bop, target_lbl);
                } else {
                    // For NaN semantics, invert NaN bias properly
                    bool nan_true = !jump_if_true;
                    if (pt == "J") code_.u1(OP_LCMP);
                    else if (pt == "F") code_.u1((op == "<" || op == "<=") ? (nan_true ? OP_FCMPL : OP_FCMPG) : (nan_true ? OP_FCMPG : OP_FCMPL));
                    else code_.u1((op == "<" || op == "<=") ? (nan_true ? OP_DCMPL : OP_DCMPG) : (nan_true ? OP_DCMPG : OP_DCMPL));
                    uint8_t bop = OP_IFEQ;
                    if (op == "!=") bop = OP_IFNE;
                    else if (op == "<") bop = OP_IFLT;
                    else if (op == "<=") bop = OP_IFLE;
                    else if (op == ">") bop = OP_IFGT;
                    else if (op == ">=") bop = OP_IFGE;
                    emit_branch(bop, target_lbl);
                }
                return;
            }
        }
        emit_expr(e, true);
        emit_convert(e->type_desc, "Z");
        emit_branch(jump_if_true ? OP_IFNE : OP_IFEQ, target_lbl);
    }

    void emit_comparison(const Expr* e) {
        int l_true = new_label(), l_end = new_label();
        emit_cond_jump(e, l_true, true);
        code_.u1(OP_ICONST_0);
        emit_branch(OP_GOTO, l_end);
        bind(l_true);
        code_.u1(OP_ICONST_1);
        bind(l_end);
    }

    void emit_int_switch(std::vector<std::pair<int32_t, int>>& pairs, int l_default) {
        std::sort(pairs.begin(), pairs.end(), [](auto& a, auto& b) { return a.first < b.first; });
        pairs.erase(std::unique(pairs.begin(), pairs.end(), [](auto& a, auto& b) { return a.first == b.first; }), pairs.end());
        if (pairs.empty()) {
            code_.u1(OP_POP);
            emit_branch(OP_GOTO, l_default);
            return;
        }
        if (pairs.size() == 1) {
            if (pairs[0].first == 0) {
                emit_branch(OP_IFEQ, pairs[0].second);
            } else {
                emit_int_const(pairs[0].first);
                emit_branch(OP_IF_ICMPEQ, pairs[0].second);
            }
            emit_branch(OP_GOTO, l_default);
            return;
        }
        int32_t lo = pairs.front().first;
        int32_t hi = pairs.back().first;
        int64_t span = int64_t(hi) - int64_t(lo) + 1;
        size_t op_pos = code_.size();
        // javac-style density heuristic: prefer tableswitch when dense and span <= 4096
        if (span > 0 && span <= 4096 && span <= int64_t(pairs.size()) * 2 + 5) {
            code_.u1(OP_TABLESWITCH);
            while (code_.size() % 4 != 0) code_.u1(0);
            size_t def_pos = code_.size(); code_.u4(0);
            labels_[l_default].patches.push_back({op_pos, def_pos, true});
            code_.u4(uint32_t(lo));
            code_.u4(uint32_t(hi));
            size_t pi = 0;
            for (int64_t k = lo; k <= hi; ++k) {
                int tgt = l_default;
                if (pi < pairs.size() && pairs[pi].first == k) { tgt = pairs[pi].second; ++pi; }
                size_t off_pos = code_.size(); code_.u4(0);
                labels_[tgt].patches.push_back({op_pos, off_pos, true});
            }
        } else {
            code_.u1(OP_LOOKUPSWITCH);
            while (code_.size() % 4 != 0) code_.u1(0);
            size_t def_pos = code_.size(); code_.u4(0);
            labels_[l_default].patches.push_back({op_pos, def_pos, true});
            code_.u4(uint32_t(pairs.size()));
            for (const auto& pr : pairs) {
                code_.u4(uint32_t(pr.first));
                size_t off_pos = code_.size(); code_.u4(0);
                labels_[pr.second].patches.push_back({op_pos, off_pos, true});
            }
        }
    }

    void emit_switch_common(const Expr* selector, const std::vector<SwitchGroup>& groups,
                            const std::string& pending_label, int l_end,
                            bool is_expr, bool exhaustive_no_default) {
        int l_default = is_expr && exhaustive_no_default ? new_label() : l_end;
        int l_null = -1;
        if (!is_expr) {
            loops_.push_back({pending_label, l_end, -1, unwind_stack_.size()});
        }

        std::string sel = selector->type_desc;
        emit_expr(selector, true);

        std::vector<int> group_lbls(groups.size());
        for (size_t i = 0; i < groups.size(); ++i) {
            group_lbls[i] = new_label();
            if (groups[i].is_default) l_default = group_lbls[i];
            if (groups[i].has_null) l_null = group_lbls[i];
        }

        std::string unboxed = is_ref_desc(sel) ? unbox_prim_desc(descriptor_to_internal(sel)) : "";
        if (sel == "Ljava/lang/String;") {
            int s_slot = alloc_local("", "Ljava/lang/String;");
            emit_store("Ljava/lang/String;", s_slot);
            if (l_null >= 0) {
                emit_load("Ljava/lang/String;", s_slot);
                emit_branch(OP_IFNULL, l_null);
            }
            // Collect (string_val, group_lbl) buckets by Java hashCode()
            std::unordered_map<int32_t, std::vector<std::pair<std::string, int>>> buckets;
            bool all_const = true;
            size_t total_labels = 0;
            for (size_t i = 0; i < groups.size(); ++i) {
                for (const auto& cl : groups[i].case_labels) {
                    ++total_labels;
                    if (cl->const_val.kind == ConstValue::STRING) {
                        buckets[java_string_hash(cl->const_val.s)].push_back({cl->const_val.s, group_lbls[i]});
                    } else if (cl->kind == Expr::StringLit) {
                        buckets[java_string_hash(cl->str_val)].push_back({cl->str_val, group_lbls[i]});
                    } else {
                        all_const = false;
                    }
                }
            }
            if (all_const && total_labels >= 4) {
                emit_load("Ljava/lang/String;", s_slot);
                // Throws NullPointerException when s == null (JLS §14.11)
                code_.u1(OP_INVOKEVIRTUAL);
                code_.u2(cp_.method_ref("java/lang/String", "hashCode", "()I"));
                std::vector<std::pair<int32_t, int>> hpairs;
                std::vector<std::pair<int, std::vector<std::pair<std::string, int>>>> b_emit;
                hpairs.reserve(buckets.size());
                for (auto& kv : buckets) {
                    int blbl = new_label();
                    hpairs.push_back({kv.first, blbl});
                    b_emit.push_back({blbl, std::move(kv.second)});
                }
                emit_int_switch(hpairs, l_default);
                for (const auto& be : b_emit) {
                    bind(be.first);
                    for (const auto& item : be.second) {
                        emit_load("Ljava/lang/String;", s_slot);
                        emit_ldc(cp_.string_val(item.first));
                        code_.u1(OP_INVOKEVIRTUAL);
                        code_.u2(cp_.method_ref("java/lang/String", "equals", "(Ljava/lang/Object;)Z"));
                        emit_branch(OP_IFNE, item.second);
                    }
                    emit_branch(OP_GOTO, l_default);
                }
            } else {
                // Small string switch: still invoke s.hashCode() / s.equals() on s so null throws NPE!
                if (total_labels == 0 && l_null < 0) {
                    emit_load("Ljava/lang/String;", s_slot);
                    code_.u1(OP_INVOKEVIRTUAL);
                    code_.u2(cp_.method_ref("java/lang/String", "hashCode", "()I"));
                    code_.u1(OP_POP);
                } else {
                    for (size_t i = 0; i < groups.size(); ++i) {
                        for (const auto& cl : groups[i].case_labels) {
                            emit_load("Ljava/lang/String;", s_slot);
                            emit_expr(cl.get(), true);
                            code_.u1(OP_INVOKEVIRTUAL);
                            code_.u2(cp_.method_ref("java/lang/String", "equals", "(Ljava/lang/Object;)Z"));
                            emit_branch(OP_IFNE, group_lbls[i]);
                        }
                    }
                }
                emit_branch(OP_GOTO, l_default);
            }
        } else if (is_ref_desc(sel) && unboxed.empty()) {
            // Enum switch
            int e_slot = alloc_local("", sel);
            emit_store(sel, e_slot);
            if (l_null >= 0) {
                emit_load(sel, e_slot);
                emit_branch(OP_IFNULL, l_null);
            }
            bool all_local_ord = true;
            std::vector<std::pair<int32_t, int>> opairs;
            for (size_t i = 0; i < groups.size(); ++i) {
                for (const auto& cl : groups[i].case_labels) {
                    if (cl->enum_ordinal >= 0) opairs.push_back({cl->enum_ordinal, group_lbls[i]});
                    else all_local_ord = false;
                }
            }
            std::string e_in = descriptor_to_internal(sel);
            emit_load(sel, e_slot);
            // Calling ordinal() both retrieves ordinal AND enforces NPE on null enum selector!
            code_.u1(OP_INVOKEVIRTUAL);
            code_.u2(cp_.method_ref(e_in, "ordinal", "()I"));
            if (all_local_ord && !opairs.empty()) {
                emit_int_switch(opairs, l_default);
            } else {
                code_.u1(OP_POP);
                for (size_t i = 0; i < groups.size(); ++i) {
                    for (const auto& cl : groups[i].case_labels) {
                        emit_load(sel, e_slot);
                        emit_expr(cl.get(), true);
                        emit_branch(OP_IF_ACMPEQ, group_lbls[i]);
                    }
                }
                emit_branch(OP_GOTO, l_default);
            }
        } else {
            if (!unboxed.empty()) {
                if (l_null >= 0) {
                    code_.u1(OP_DUP);
                    int l_nonnull = new_label();
                    emit_branch(OP_IFNONNULL, l_nonnull);
                    code_.u1(OP_POP);
                    emit_branch(OP_GOTO, l_null);
                    bind(l_nonnull);
                }
                emit_convert(sel, "I");
            } else {
                emit_convert(sel, "I");
            }
            std::vector<std::pair<int32_t, int>> pairs;
            for (size_t i = 0; i < groups.size(); ++i) {
                for (const auto& cl : groups[i].case_labels) {
                    int32_t k = (cl->const_val.kind == ConstValue::INT) ? int32_t(cl->const_val.i) : int32_t(cl->int_val);
                    pairs.push_back({k, group_lbls[i]});
                }
            }
            emit_int_switch(pairs, l_default);
        }

        for (size_t i = 0; i < groups.size(); ++i) {
            bind(group_lbls[i]);
            for (const auto& st : groups[i].stmts) emit_stmt(st.get());
        }
        if (is_expr && exhaustive_no_default) {
            bind(l_default);
            code_.u1(OP_NEW); code_.u2(cp_.class_ref("java/lang/IncompatibleClassChangeError"));
            code_.u1(OP_DUP);
            code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/IncompatibleClassChangeError", "<init>", "()V"));
            code_.u1(OP_ATHROW);
        }
        if (!is_expr) loops_.pop_back();
    }

    size_t push_active_try() {
        size_t id = active_tries_.size();
        active_tries_.push_back({{}, uint32_t(code_.size()), true});
        return id;
    }

    void pause_active_try(size_t id) {
        if (id < active_tries_.size() && active_tries_[id].open) {
            uint32_t now = uint32_t(code_.size());
            if (now > active_tries_[id].cur_start) {
                active_tries_[id].ranges.push_back({active_tries_[id].cur_start, now});
            }
            active_tries_[id].open = false;
        }
    }

    void resume_active_try(size_t id) {
        if (id < active_tries_.size() && !active_tries_[id].open) {
            active_tries_[id].cur_start = uint32_t(code_.size());
            active_tries_[id].open = true;
        }
    }

    std::vector<std::pair<uint32_t, uint32_t>> pop_active_try(size_t id) {
        pause_active_try(id);
        auto ranges = std::move(active_tries_[id].ranges);
        active_tries_.pop_back();
        return ranges;
    }

    void emit_close_resource(int r_slot, int primary_slot) {
        int l_skip = new_label();
        emit_load("Ljava/lang/AutoCloseable;", r_slot);
        emit_branch(OP_IFNULL, l_skip);
        if (primary_slot < 0) {
            emit_load("Ljava/lang/AutoCloseable;", r_slot);
            code_.u1(OP_INVOKEINTERFACE);
            code_.u2(cp_.iface_method_ref("java/lang/AutoCloseable", "close", "()V"));
            code_.u1(1); code_.u1(0);
        } else {
            uint16_t cs = uint16_t(code_.size());
            emit_load("Ljava/lang/AutoCloseable;", r_slot);
            code_.u1(OP_INVOKEINTERFACE);
            code_.u2(cp_.iface_method_ref("java/lang/AutoCloseable", "close", "()V"));
            code_.u1(1); code_.u1(0);
            uint16_t ce = uint16_t(code_.size());
            emit_branch(OP_GOTO, l_skip);
            uint16_t ch = uint16_t(code_.size());
            if (cs < ce) exceptions_.push_back({cs, ce, ch, cp_.class_ref("java/lang/Throwable")});
            int sup_s = alloc_local("", "Ljava/lang/Throwable;");
            emit_store("Ljava/lang/Throwable;", sup_s);
            emit_load("Ljava/lang/Throwable;", primary_slot);
            emit_load("Ljava/lang/Throwable;", sup_s);
            code_.u1(OP_INVOKEVIRTUAL);
            code_.u2(cp_.method_ref("java/lang/Throwable", "addSuppressed", "(Ljava/lang/Throwable;)V"));
        }
        bind(l_skip);
    }

    // Emit inline unwind actions from current top down to target_depth (exclusive),
    // pausing each enclosing ActiveTry while running its own unwind code so exceptions
    // inside `finally` / `close()` do not re-enter the same `finally` or `catch`!
    void emit_unwind_to(size_t target_depth) {
        if (unwind_stack_.size() <= target_depth) return;
        std::vector<UnwindEntry> saved;
        while (unwind_stack_.size() > target_depth) {
            saved.push_back(unwind_stack_.back());
            unwind_stack_.pop_back();
        }
        // Snapshot open active tries and pause them during their own unwind block
        std::vector<size_t> paused;
        for (size_t i = 0; i < saved.size(); ++i) {
            const auto& ue = saved[i];
            if (ue.slot >= 0 && ue.kind != UnwindEntry::Monitor && ue.kind != UnwindEntry::TwrClose) {}
            // Pause any active tries created at or after this unwind entry
            for (size_t tid = 0; tid < active_tries_.size(); ++tid) {
                if (active_tries_[tid].open && tid >= ue.try_depth) {
                    pause_active_try(tid);
                    paused.push_back(tid);
                }
            }
            if (ue.kind == UnwindEntry::Monitor) {
                emit_load("Ljava/lang/Object;", ue.slot);
                code_.u1(OP_MONITOREXIT);
            } else if (ue.kind == UnwindEntry::TwrClose) {
                emit_close_resource(ue.slot, -1);
            } else if (ue.kind == UnwindEntry::Finally && ue.finally_stmt) {
                emit_stmt(ue.finally_stmt);
            }
        }
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) unwind_stack_.push_back(*it);
        for (size_t tid : paused) resume_active_try(tid);
    }

    void emit_twr(const std::vector<StmtPtr>& resources, size_t idx, const Stmt* body) {
        if (idx >= resources.size()) {
            emit_stmt(body);
            return;
        }
        const Stmt* res = resources[idx].get();
        int r_slot = -1;
        if (res->kind == Stmt::VarDecl && !res->vars.empty()) {
            emit_stmt(res);
            if (const LocalSlot* ls = find_local(res->vars[0].name)) r_slot = ls->slot;
        } else if (res->kind == Stmt::ExprStmt && res->expr) {
            // Java 9+ effectively-final resource variable/expression
            std::string rd = res->expr->type_desc.empty() ? "Ljava/lang/AutoCloseable;" : res->expr->type_desc;
            r_slot = alloc_local("", rd);
            emit_expr(res->expr.get(), true);
            emit_store(rd, r_slot);
        } else {
            emit_stmt(res);
        }
        if (r_slot < 0) {
            emit_twr(resources, idx + 1, body);
            return;
        }
        int primary_slot = alloc_local("", "Ljava/lang/Throwable;");
        size_t tid = push_active_try();
        unwind_stack_.push_back({UnwindEntry::TwrClose, nullptr, r_slot, tid});
        emit_twr(resources, idx + 1, body);
        unwind_stack_.pop_back();
        auto ranges = pop_active_try(tid);

        // Normal exit: close resource (still inside any outer resource's try!)
        int l_done = new_label();
        emit_close_resource(r_slot, -1);
        emit_branch(OP_GOTO, l_done);

        // Exceptional exit: capture primary, close suppressing any close() exception, rethrow primary
        uint16_t h_pc = uint16_t(code_.size());
        for (const auto& rg : ranges) {
            if (rg.first < rg.second) exceptions_.push_back({uint16_t(rg.first), uint16_t(rg.second), h_pc, 0});
        }
        emit_store("Ljava/lang/Throwable;", primary_slot);
        emit_close_resource(r_slot, primary_slot);
        emit_load("Ljava/lang/Throwable;", primary_slot);
        code_.u1(OP_ATHROW);
        bind(l_done);
    }

    void emit_stmt(const Stmt* s, const std::string& pending_label = "") {
        if (!s) return;
        record_line(s->line);
        switch (s->kind) {
            case Stmt::Empty:
            case Stmt::LocalClass:
                return;
            case Stmt::Block:
                push_scope();
                for (const auto& sub : s->stmts) emit_stmt(sub.get());
                pop_scope();
                return;
            case Stmt::VarDecl: {
                for (const auto& vd : s->vars) {
                    std::string vdesc = s->var_type.resolved_desc;
                    if (vd.extra_array_dims > 0) vdesc = std::string(vd.extra_array_dims, '[') + vdesc;
                    int slot = alloc_local(vd.name, vdesc);
                    if (vd.init) {
                        emit_expr(vd.init.get(), true);
                        emit_convert(vd.init->type_desc, vdesc);
                        emit_store(vdesc, slot);
                    }
                }
                return;
            }
            case Stmt::ExprStmt:
                emit_expr(s->expr.get(), false);
                return;
            case Stmt::If: {
                // Dead-branch elimination when condition is compile-time constant boolean
                if (s->expr && s->expr->const_val.kind == ConstValue::INT && s->expr->type_desc == "Z" &&
                    (s->expr->kind == Expr::BoolLit || s->expr->kind == Expr::Unary ||
                     s->expr->kind == Expr::Binary || s->expr->kind == Expr::Ident)) {
                    if (s->expr->const_val.i != 0) emit_stmt(s->then_stmt.get());
                    else if (s->else_stmt) emit_stmt(s->else_stmt.get());
                    return;
                }
                int l_else = new_label(), l_end = new_label();
                emit_cond_jump(s->expr.get(), s->else_stmt ? l_else : l_end, false);
                emit_stmt(s->then_stmt.get());
                if (s->else_stmt) {
                    emit_branch(OP_GOTO, l_end);
                    bind(l_else);
                    emit_stmt(s->else_stmt.get());
                }
                bind(l_end);
                return;
            }
            case Stmt::While: {
                if (s->expr && s->expr->const_val.kind == ConstValue::INT && s->expr->const_val.i == 0 &&
                    s->expr->type_desc == "Z") {
                    return;
                }
                int l_cond = new_label(), l_end = new_label();
                loops_.push_back({pending_label, l_end, l_cond, unwind_stack_.size()});
                bind(l_cond);
                emit_cond_jump(s->expr.get(), l_end, false);
                emit_stmt(s->then_stmt.get());
                emit_branch(OP_GOTO, l_cond);
                bind(l_end);
                loops_.pop_back();
                return;
            }
            case Stmt::DoWhile: {
                int l_body = new_label(), l_cond = new_label(), l_end = new_label();
                loops_.push_back({pending_label, l_end, l_cond, unwind_stack_.size()});
                bind(l_body);
                emit_stmt(s->then_stmt.get());
                bind(l_cond);
                emit_cond_jump(s->expr.get(), l_body, true);
                bind(l_end);
                loops_.pop_back();
                return;
            }
            case Stmt::For: {
                push_scope();
                if (s->init_stmt) emit_stmt(s->init_stmt.get());
                if (s->expr && s->expr->const_val.kind == ConstValue::INT && s->expr->const_val.i == 0 &&
                    s->expr->type_desc == "Z") {
                    pop_scope();
                    return;
                }
                int l_cond = new_label(), l_upd = new_label(), l_end = new_label();
                loops_.push_back({pending_label, l_end, l_upd, unwind_stack_.size()});
                bind(l_cond);
                if (s->expr) emit_cond_jump(s->expr.get(), l_end, false);
                emit_stmt(s->then_stmt.get());
                bind(l_upd);
                for (const auto& u : s->for_updates) emit_expr(u.get(), false);
                emit_branch(OP_GOTO, l_cond);
                bind(l_end);
                loops_.pop_back();
                pop_scope();
                return;
            }
            case Stmt::ForEach: {
                push_scope();
                std::string col_desc = s->expr->type_desc;
                std::string vdesc = s->var_type.resolved_desc;
                std::string vname = s->vars.empty() ? "$it" : s->vars[0].name;
                int l_cond = new_label(), l_upd = new_label(), l_end = new_label();
                loops_.push_back({pending_label, l_end, l_upd, unwind_stack_.size()});

                if (!col_desc.empty() && col_desc[0] == '[') {
                    std::string elem = col_desc.substr(1);
                    int arr_s = alloc_local("", col_desc);
                    int len_s = alloc_local("", "I");
                    int idx_s = alloc_local("", "I");
                    int var_s = alloc_local(vname, vdesc);
                    emit_expr(s->expr.get(), true);
                    code_.u1(OP_DUP);
                    emit_store(col_desc, arr_s);
                    code_.u1(OP_ARRAYLENGTH);
                    emit_store("I", len_s);
                    emit_int_const(0);
                    emit_store("I", idx_s);
                    bind(l_cond);
                    emit_load("I", idx_s);
                    emit_load("I", len_s);
                    emit_branch(OP_IF_ICMPGE, l_end);
                    emit_load(col_desc, arr_s);
                    emit_load("I", idx_s);
                    emit_array_load(elem);
                    emit_convert(elem, vdesc);
                    emit_store(vdesc, var_s);
                    emit_stmt(s->then_stmt.get());
                    bind(l_upd);
                    emit_iinc(idx_s, 1);
                    emit_branch(OP_GOTO, l_cond);
                } else {
                    int it_s = alloc_local("", "Ljava/util/Iterator;");
                    int var_s = alloc_local(vname, vdesc);
                    emit_expr(s->expr.get(), true);
                    code_.u1(OP_INVOKEINTERFACE);
                    code_.u2(cp_.iface_method_ref("java/lang/Iterable", "iterator", "()Ljava/util/Iterator;"));
                    code_.u1(1); code_.u1(0);
                    emit_store("Ljava/util/Iterator;", it_s);
                    bind(l_cond);
                    bind(l_upd);
                    emit_load("Ljava/util/Iterator;", it_s);
                    code_.u1(OP_INVOKEINTERFACE);
                    code_.u2(cp_.iface_method_ref("java/util/Iterator", "hasNext", "()Z"));
                    code_.u1(1); code_.u1(0);
                    emit_branch(OP_IFEQ, l_end);
                    emit_load("Ljava/util/Iterator;", it_s);
                    code_.u1(OP_INVOKEINTERFACE);
                    code_.u2(cp_.iface_method_ref("java/util/Iterator", "next", "()Ljava/lang/Object;"));
                    code_.u1(1); code_.u1(0);
                    emit_convert("Ljava/lang/Object;", vdesc);
                    emit_store(vdesc, var_s);
                    emit_stmt(s->then_stmt.get());
                    emit_branch(OP_GOTO, l_cond);
                }
                bind(l_end);
                loops_.pop_back();
                pop_scope();
                return;
            }
            case Stmt::Switch: {
                int l_end = new_label();
                emit_switch_common(s->expr.get(), s->switch_groups, pending_label, l_end, false, false);
                bind(l_end);
                return;
            }
            case Stmt::Yield: {
                if (switch_expr_stack_.empty()) return;
                SwitchExprTarget tgt = switch_expr_stack_.back();
                if (s->expr && tgt.need_result) {
                    emit_expr(s->expr.get(), true);
                    emit_convert(s->expr->type_desc, tgt.res_desc);
                    emit_store(tgt.res_desc, tgt.res_slot);
                } else if (s->expr) {
                    emit_expr(s->expr.get(), false);
                }
                emit_unwind_to(tgt.unwind_depth);
                emit_branch(OP_GOTO, tgt.end_lbl);
                return;
            }
            case Stmt::Return: {
                if (s->expr) {
                    emit_expr(s->expr.get(), true);
                    emit_convert(s->expr->type_desc, ret_desc_);
                    if (!unwind_stack_.empty()) {
                        int rv = alloc_local("", ret_desc_);
                        emit_store(ret_desc_, rv);
                        emit_unwind_to(0);
                        emit_load(ret_desc_, rv);
                    }
                    emit_return_op(ret_desc_);
                } else {
                    emit_unwind_to(0);
                    code_.u1(OP_RETURN);
                }
                last_return_end_pc_ = code_.size();
                return;
            }
            case Stmt::Throw:
                emit_expr(s->expr.get(), true);
                code_.u1(OP_ATHROW);
                last_return_end_pc_ = code_.size();
                return;
            case Stmt::Break: {
                for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
                    if (s->label.empty() || it->label == s->label) {
                        size_t ud = it->unwind_depth;
                        int bl = it->break_lbl;
                        emit_unwind_to(ud);
                        emit_branch(OP_GOTO, bl);
                        return;
                    }
                }
                return;
            }
            case Stmt::Continue: {
                for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
                    if (it->cont_lbl >= 0 && (s->label.empty() || it->label == s->label)) {
                        size_t ud = it->unwind_depth;
                        int cl = it->cont_lbl;
                        emit_unwind_to(ud);
                        emit_branch(OP_GOTO, cl);
                        return;
                    }
                }
                return;
            }
            case Stmt::Try: {
                push_scope();
                bool has_fin = (s->else_stmt != nullptr);
                bool has_catches = !s->catches.empty();
                bool has_res = !s->resources.empty();

                // If only try-with-resources (no catch/finally), emit TWR directly
                if (has_res && !has_catches && !has_fin) {
                    emit_twr(s->resources, 0, s->then_stmt.get());
                    pop_scope();
                    return;
                }

                size_t fin_tid = 0;
                if (has_fin) {
                    fin_tid = push_active_try();
                    unwind_stack_.push_back({UnwindEntry::Finally, s->else_stmt.get(), -1, fin_tid});
                }

                size_t try_tid = push_active_try();
                if (has_res) {
                    push_scope();
                    emit_twr(s->resources, 0, s->then_stmt.get());
                    pop_scope();
                } else {
                    emit_stmt(s->then_stmt.get());
                }
                auto try_ranges = pop_active_try(try_tid);

                int l_end = new_label();
                if (has_fin) {
                    pause_active_try(fin_tid);
                    auto saved_u = unwind_stack_.back(); unwind_stack_.pop_back();
                    emit_stmt(s->else_stmt.get());
                    unwind_stack_.push_back(saved_u);
                    resume_active_try(fin_tid);
                }
                emit_branch(OP_GOTO, l_end);

                for (const auto& cc : s->catches) {
                    uint16_t handler_pc = uint16_t(code_.size());
                    for (const auto& t : cc.types) {
                        uint16_t cidx = cp_.class_ref(descriptor_to_internal(t.resolved_desc));
                        for (const auto& rg : try_ranges) {
                            if (rg.first < rg.second) {
                                exceptions_.push_back({uint16_t(rg.first), uint16_t(rg.second), handler_pc, cidx});
                            }
                        }
                    }
                    push_scope();
                    std::string ex_desc = (cc.types.size() == 1) ? cc.types[0].resolved_desc : "Ljava/lang/Throwable;";
                    int ex_slot = alloc_local(cc.var_name, ex_desc);
                    emit_store(ex_desc, ex_slot);
                    emit_stmt(cc.body.get());
                    pop_scope();
                    if (has_fin) {
                        pause_active_try(fin_tid);
                        auto saved_u = unwind_stack_.back(); unwind_stack_.pop_back();
                        emit_stmt(s->else_stmt.get());
                        unwind_stack_.push_back(saved_u);
                        resume_active_try(fin_tid);
                    }
                    emit_branch(OP_GOTO, l_end);
                }

                if (has_fin) {
                    unwind_stack_.pop_back();
                    auto fin_ranges = pop_active_try(fin_tid);
                    if (!fin_ranges.empty()) {
                        uint16_t fin_pc = uint16_t(code_.size());
                        for (const auto& rg : fin_ranges) {
                            if (rg.first < rg.second) {
                                exceptions_.push_back({uint16_t(rg.first), uint16_t(rg.second), fin_pc, 0});
                            }
                        }
                        int ex_slot = alloc_local("", "Ljava/lang/Throwable;");
                        emit_store("Ljava/lang/Throwable;", ex_slot);
                        emit_stmt(s->else_stmt.get());
                        emit_load("Ljava/lang/Throwable;", ex_slot);
                        code_.u1(OP_ATHROW);
                    }
                }

                bind(l_end);
                pop_scope();
                return;
            }
            case Stmt::Synchronized: {
                int lock_s = alloc_local("", "Ljava/lang/Object;");
                emit_expr(s->expr.get(), true);
                code_.u1(OP_DUP);
                emit_store("Ljava/lang/Object;", lock_s);
                code_.u1(OP_MONITORENTER);
                size_t tid = push_active_try();
                unwind_stack_.push_back({UnwindEntry::Monitor, nullptr, lock_s, tid});
                emit_stmt(s->then_stmt.get());
                unwind_stack_.pop_back();
                auto ranges = pop_active_try(tid);
                emit_load("Ljava/lang/Object;", lock_s);
                code_.u1(OP_MONITOREXIT);
                int l_end = new_label();
                emit_branch(OP_GOTO, l_end);
                uint16_t h_pc = uint16_t(code_.size());
                for (const auto& rg : ranges) {
                    if (rg.first < rg.second) {
                        exceptions_.push_back({uint16_t(rg.first), uint16_t(rg.second), h_pc, 0});
                    }
                }
                int ex_s = alloc_local("", "Ljava/lang/Throwable;");
                emit_store("Ljava/lang/Throwable;", ex_s);
                emit_load("Ljava/lang/Object;", lock_s);
                code_.u1(OP_MONITOREXIT);
                emit_load("Ljava/lang/Throwable;", ex_s);
                code_.u1(OP_ATHROW);
                bind(l_end);
                return;
            }
            case Stmt::Assert: {
                int l_ok = new_label();
                if (cls_.uses_assert) {
                    code_.u1(OP_GETSTATIC);
                    code_.u2(cp_.field_ref(cls_.internal_name, "$assertionsDisabled", "Z"));
                    emit_branch(OP_IFNE, l_ok);
                }
                emit_cond_jump(s->expr.get(), l_ok, true);
                code_.u1(OP_NEW); code_.u2(cp_.class_ref("java/lang/AssertionError"));
                code_.u1(OP_DUP);
                if (s->expr2) {
                    emit_expr(s->expr2.get(), true);
                    std::string d = s->expr2->type_desc;
                    std::string ad = (d == "Z" || d == "C" || d == "I" || d == "J" || d == "F" || d == "D")
                        ? ("(" + d + ")V") : "(Ljava/lang/Object;)V";
                    if (d == "B" || d == "S") ad = "(I)V";
                    code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/AssertionError", "<init>", ad));
                } else {
                    code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/AssertionError", "<init>", "()V"));
                }
                code_.u1(OP_ATHROW);
                bind(l_ok);
                return;
            }
            case Stmt::Labeled: {
                int l_break = new_label();
                if (s->then_stmt && (s->then_stmt->kind == Stmt::While || s->then_stmt->kind == Stmt::DoWhile ||
                                     s->then_stmt->kind == Stmt::For || s->then_stmt->kind == Stmt::ForEach ||
                                     s->then_stmt->kind == Stmt::Switch)) {
                    emit_stmt(s->then_stmt.get(), s->label);
                } else {
                    loops_.push_back({s->label, l_break, -1, unwind_stack_.size()});
                    emit_stmt(s->then_stmt.get());
                    bind(l_break);
                    loops_.pop_back();
                }
                return;
            }
        }
    }

    void finish_into(BuiltMethod& bm, bool ensure_void_return) {
        bm.has_code = true;
        bm.max_locals = uint16_t(std::max(max_locals_, next_local_));
        bm.code = std::move(code_.data);
        bm.exceptions = std::move(exceptions_);
        bm.lines = std::move(lines_);
        optimize_bytecode(bm.code, bm.exceptions, bm.lines, ensure_void_return);
    }

    ByteBuf& code() { return code_; }

private:
    ConstPool& cp_;
    const ClassDecl& cls_;
    const Classpath& classpath_;
    bool is_static_;
    std::string ret_desc_;
    uint16_t& min_major_;
    ByteBuf code_;
    std::vector<Label> labels_;
    std::vector<ExEntry> exceptions_;
    std::vector<LineEntry> lines_;
    std::vector<std::vector<LocalSlot>> scopes_;
    std::vector<int> scope_local_marks_;
    std::vector<LoopTarget> loops_;
    std::vector<SwitchExprTarget> switch_expr_stack_;
    std::vector<UnwindEntry> unwind_stack_;
    std::vector<ActiveTry> active_tries_;
    int next_local_ = 0;
    int max_locals_ = 0;
    size_t last_return_end_pc_ = size_t(-1);
};

// Encode JVM annotation & element_value (JVMS §4.7.16.1)
static void write_annotation(ByteBuf& b, ConstPool& pool, const Annotation& a, const Classpath& cp);

static void write_anno_value(ByteBuf& b, ConstPool& pool, const AnnoValue& av, const std::string& expected_desc, const Classpath& cp) {
    if (av.kind == AnnoValue::AnnotationVal && av.nested) {
        b.u1('@');
        write_annotation(b, pool, *av.nested, cp);
        return;
    }
    if (av.kind == AnnoValue::ArrayVal) {
        std::string elem_d = (!expected_desc.empty() && expected_desc[0] == '[') ? expected_desc.substr(1) : "";
        b.u1('[');
        b.u2(uint16_t(av.array.size()));
        for (const auto& el : av.array) write_anno_value(b, pool, el, elem_d, cp);
        return;
    }
    // Single-element value passed where array is expected (Java allows `@Target(ElementType.TYPE)`)
    if (!expected_desc.empty() && expected_desc[0] == '[') {
        b.u1('[');
        b.u2(1);
        write_anno_value(b, pool, av, expected_desc.substr(1), cp);
        return;
    }
    const Expr* e = av.expr.get();
    if (!e) { b.u1('s'); b.u2(pool.utf8("")); return; }
    if (e->kind == Expr::ClassLit) {
        std::string d = e->type_ref.resolved_desc.empty() ? "Ljava/lang/Object;" : e->type_ref.resolved_desc;
        b.u1('c');
        b.u2(pool.utf8(d));
        return;
    }
    // Enum constant (e.g. RetentionPolicy.RUNTIME or static-imported RUNTIME)
    if ((e->kind == Expr::FieldAccess || e->kind == Expr::Ident) && e->is_static_member &&
        is_ref_desc(e->type_desc) && e->type_desc != "Ljava/lang/String;" && !e->resolved_owner.empty()) {
        b.u1('e');
        b.u2(pool.utf8(e->type_desc));
        b.u2(pool.utf8(e->name));
        return;
    }
    std::string td = !expected_desc.empty() ? expected_desc : e->type_desc;
    if (e->const_val.kind == ConstValue::STRING || td == "Ljava/lang/String;") {
        b.u1('s');
        b.u2(pool.utf8(e->const_val.kind == ConstValue::STRING ? e->const_val.s : e->str_val));
        return;
    }
    if (td == "Z") { b.u1('Z'); b.u2(pool.int_val(e->const_val.kind == ConstValue::INT ? int32_t(e->const_val.i != 0) : int32_t(e->bool_val))); return; }
    if (td == "B" || td == "C" || td == "S" || td == "I") {
        b.u1(uint8_t(td[0]));
        b.u2(pool.int_val(e->const_val.kind == ConstValue::INT ? int32_t(e->const_val.i) : int32_t(e->int_val)));
        return;
    }
    if (td == "J") {
        b.u1('J');
        b.u2(pool.long_val(e->const_val.kind != ConstValue::NONE ? e->const_val.i : e->int_val));
        return;
    }
    if (td == "F") {
        b.u1('F');
        float fv = float(e->const_val.kind != ConstValue::NONE ? e->const_val.d : e->float_val);
        b.u2(pool.float_val(fv));
        return;
    }
    if (td == "D") {
        b.u1('D');
        double dv = (e->const_val.kind != ConstValue::NONE ? e->const_val.d : e->float_val);
        b.u2(pool.double_val(dv));
        return;
    }
    // Fallback
    b.u1('I');
    b.u2(pool.int_val(int32_t(e->int_val)));
}

static void write_annotation(ByteBuf& b, ConstPool& pool, const Annotation& a, const Classpath& cp) {
    std::string desc = a.resolved_desc.empty() ? ("L" + dot_to_slash(a.name) + ";") : a.resolved_desc;
    b.u2(pool.utf8(desc));
    b.u2(uint16_t(a.elements.size()));
    std::string iname = descriptor_to_internal(desc);
    const ClassSummary* acs = cp.find_class(iname);
    for (const auto& kv : a.elements) {
        b.u2(pool.utf8(kv.first));
        std::string exp_ret;
        if (acs) {
            for (const auto& m : acs->methods) {
                if (m.name == kv.first && starts_with(m.descriptor, "()")) {
                    exp_ret = m.descriptor.substr(2);
                    break;
                }
            }
        }
        write_anno_value(b, pool, kv.second, exp_ret, cp);
    }
}

static void append_annotations_attrs(ByteBuf& attrs_buf, uint16_t& attr_count, ConstPool& pool,
                                     const std::vector<Annotation>& annos, const Classpath& cp) {
    if (annos.empty()) return;
    std::vector<const Annotation*> vis, invis;
    for (const auto& a : annos) {
        if (a.retention == 2) vis.push_back(&a);
        else if (a.retention == 1) invis.push_back(&a);
    }
    auto emit_list = [&](const char* attr_name, const std::vector<const Annotation*>& list) {
        if (list.empty()) return;
        ByteBuf body;
        body.u2(uint16_t(list.size()));
        for (const Annotation* a : list) write_annotation(body, pool, *a, cp);
        ++attr_count;
        attrs_buf.u2(pool.utf8(attr_name));
        attrs_buf.u4(uint32_t(body.size()));
        attrs_buf.bytes(body.data.data(), body.data.size());
    };
    emit_list("RuntimeVisibleAnnotations", vis);
    emit_list("RuntimeInvisibleAnnotations", invis);
}

static void append_param_annotations_attrs(ByteBuf& attrs_buf, uint16_t& attr_count, ConstPool& pool,
                                           const std::vector<ParamDecl>& params, const Classpath& cp) {
    bool any_vis = false, any_invis = false;
    for (const auto& p : params) {
        for (const auto& a : p.annotations) {
            if (a.retention == 2) any_vis = true;
            else if (a.retention == 1) any_invis = true;
        }
    }
    auto emit_pl = [&](const char* attr_name, uint8_t target_ret) {
        ByteBuf body;
        body.u1(uint8_t(params.size()));
        for (const auto& p : params) {
            std::vector<const Annotation*> list;
            for (const auto& a : p.annotations) if (a.retention == target_ret) list.push_back(&a);
            body.u2(uint16_t(list.size()));
            for (const Annotation* a : list) write_annotation(body, pool, *a, cp);
        }
        ++attr_count;
        attrs_buf.u2(pool.utf8(attr_name));
        attrs_buf.u4(uint32_t(body.size()));
        attrs_buf.bytes(body.data.data(), body.data.size());
    };
    if (any_vis) emit_pl("RuntimeVisibleParameterAnnotations", 2);
    if (any_invis) emit_pl("RuntimeInvisibleParameterAnnotations", 1);
}

} // namespace

bool emit_class_file(
    const ClassDecl& cls,
    const std::string& source_filename,
    const Classpath& cp,
    EmittedClass& out,
    Diagnostics& diag) {
    (void)diag;
    ConstPool pool;
    uint16_t min_major = 49; // Java 5 default (zero StackMapTable overhead); auto-bumped to 52/55 when needed!

    uint16_t this_idx = pool.class_ref(cls.internal_name);
    uint16_t super_idx = cls.super_internal.empty() ? 0 : pool.class_ref(cls.super_internal);

    std::vector<uint16_t> iface_idxs;
    for (const auto& inf : cls.iface_internals) iface_idxs.push_back(pool.class_ref(inf));

    // Collect fields
    ByteBuf fields_buf;
    uint16_t field_count = 0;
    auto write_field = [&](uint16_t flags, const std::string& name, const std::string& desc,
                           const ConstValue* cv = nullptr, const std::vector<Annotation>* annos = nullptr) {
        ++field_count;
        fields_buf.u2(flags);
        fields_buf.u2(pool.utf8(name));
        fields_buf.u2(pool.utf8(desc));
        ByteBuf fattrs;
        uint16_t fac = 0;
        if (cv && cv->kind != ConstValue::NONE) {
            uint16_t cv_idx = 0;
            if (cv->kind == ConstValue::INT) cv_idx = pool.int_val(int32_t(cv->i));
            else if (cv->kind == ConstValue::LONG) cv_idx = pool.long_val(cv->i);
            else if (cv->kind == ConstValue::FLOAT) {
                if (cv->raw_bits) cv_idx = pool.float_bits(uint32_t(cv->raw_bits));
                else cv_idx = pool.float_val(float(cv->d));
            } else if (cv->kind == ConstValue::DOUBLE) {
                if (cv->raw_bits) cv_idx = pool.double_bits(cv->raw_bits);
                else cv_idx = pool.double_val(cv->d);
            } else if (cv->kind == ConstValue::STRING) cv_idx = pool.string_val(cv->s);
            if (cv_idx) {
                ++fac;
                fattrs.u2(pool.utf8("ConstantValue"));
                fattrs.u4(2);
                fattrs.u2(cv_idx);
            }
        }
        if (annos) append_annotations_attrs(fattrs, fac, pool, *annos, cp);
        fields_buf.u2(fac);
        fields_buf.bytes(fattrs.data.data(), fattrs.data.size());
    };

    if (cls.kind == ClassDecl::Enum) {
        std::string self_d = "L" + cls.internal_name + ";";
        for (const auto& ec : cls.enum_constants) {
            write_field(ACC_PUBLIC | ACC_STATIC | ACC_FINAL | ACC_ENUM, ec.name, self_d);
        }
        write_field(ACC_PRIVATE | ACC_STATIC | ACC_FINAL | ACC_SYNTHETIC, "$VALUES", "[" + self_d);
    }
    if (cls.captures_outer_this && !cls.outer_internal.empty()) {
        write_field(ACC_FINAL | ACC_SYNTHETIC, "this$0", "L" + cls.outer_internal + ";");
    }
    for (const auto& cap : cls.captured_locals) {
        write_field(ACC_FINAL | ACC_SYNTHETIC, "val$" + cap.first, cap.second);
    }
    if (cls.uses_assert) {
        uint16_t af = ACC_STATIC | ACC_FINAL | ACC_SYNTHETIC;
        if (cls.kind == ClassDecl::Interface || cls.kind == ClassDecl::Annotation) af |= ACC_PUBLIC;
        write_field(af, "$assertionsDisabled", "Z");
    }
    const ClassSummary* my_cs = cp.find_class(cls.internal_name);
    std::unordered_set<std::string> const_value_fields;
    for (const auto& fd : cls.fields) {
        for (const auto& vd : fd.vars) {
            std::string fdesc = fd.type.resolved_desc;
            if (vd.extra_array_dims > 0) fdesc = std::string(vd.extra_array_dims, '[') + fdesc;
            const ConstValue* cv = nullptr;
            if ((fd.access_flags & (ACC_STATIC | ACC_FINAL)) == (ACC_STATIC | ACC_FINAL) && my_cs) {
                for (const auto& fs : my_cs->fields) {
                    if (fs.name == vd.name && fs.const_value.kind != ConstValue::NONE) {
                        cv = &fs.const_value;
                        const_value_fields.insert(vd.name);
                        break;
                    }
                }
            }
            // Package-private fields avoid synthetic access$000 bridges for inner/anon/lambda classes
            uint16_t eff_flags = static_cast<uint16_t>(fd.access_flags & ~ACC_PRIVATE);
            write_field(eff_flags, vd.name, fdesc, cv, &fd.annotations);
        }
    }

    // Collect built methods first so we know the final classfile major version (49 vs 52 vs 55)
    // before emitting StackMapTable attributes.
    std::vector<BuiltMethod> built_methods;
    built_methods.reserve(cls.methods.size() + 4);

    // Emit <clinit> only if actually needed (skip static final fields already initialized via ConstantValue!)
    bool need_clinit = (cls.kind == ClassDecl::Enum) || cls.uses_assert;
    for (const auto& ib : cls.init_blocks) if (ib.is_static) need_clinit = true;
    for (const auto& fd : cls.fields) {
        if (fd.access_flags & ACC_STATIC) {
            for (const auto& vd : fd.vars) {
                if (vd.init && !const_value_fields.count(vd.name)) need_clinit = true;
            }
        }
    }
    if (need_clinit) {
        BuiltMethod bm;
        bm.access_flags = ACC_STATIC;
        bm.name = "<clinit>";
        bm.desc = "()V";
        bm.is_static = true;
        MethodEmitter me(pool, cls, cp, true, "V", min_major);
        me.push_scope();
        if (cls.uses_assert) {
            std::string tl = cls.top_level_internal.empty() ? cls.internal_name : cls.top_level_internal;
            int l_false = me.new_label(), l_done = me.new_label();
            me.emit_ldc(pool.class_ref(tl));
            me.code().u1(OP_INVOKEVIRTUAL);
            me.code().u2(pool.method_ref("java/lang/Class", "desiredAssertionStatus", "()Z"));
            me.emit_branch(OP_IFNE, l_false);
            me.code().u1(OP_ICONST_1);
            me.emit_branch(OP_GOTO, l_done);
            me.bind(l_false);
            me.code().u1(OP_ICONST_0);
            me.bind(l_done);
            me.code().u1(OP_PUTSTATIC);
            me.code().u2(pool.field_ref(cls.internal_name, "$assertionsDisabled", "Z"));
        }
        if (cls.kind == ClassDecl::Enum) {
            std::string self_d = "L" + cls.internal_name + ";";
            int ord = 0;
            for (const auto& ec : cls.enum_constants) {
                std::string target_cls = ec.anon_internal_name.empty() ? cls.internal_name : ec.anon_internal_name;
                me.code().u1(OP_NEW); me.code().u2(pool.class_ref(target_cls));
                me.code().u1(OP_DUP);
                me.emit_ldc(pool.string_val(ec.name));
                me.emit_int_const(ord);
                std::string cdesc = "(Ljava/lang/String;I";
                for (const auto& a : ec.args) cdesc += a->type_desc;
                cdesc += ")V";
                for (const auto& m : cls.methods) {
                    if (m.is_constructor && parse_method_param_descs(m.resolved_desc).size() == ec.args.size() + 2) {
                        cdesc = m.resolved_desc;
                        break;
                    }
                }
                auto cparams = parse_method_param_descs(cdesc);
                for (size_t ai = 0; ai < ec.args.size(); ++ai) {
                    me.emit_expr(ec.args[ai].get(), true);
                    if (ai + 2 < cparams.size()) me.emit_convert(ec.args[ai]->type_desc, cparams[ai + 2]);
                }
                me.code().u1(OP_INVOKESPECIAL);
                me.code().u2(pool.method_ref(target_cls, "<init>", cdesc));
                me.code().u1(OP_PUTSTATIC);
                me.code().u2(pool.field_ref(cls.internal_name, ec.name, self_d));
                ++ord;
            }
            me.emit_int_const(ord);
            me.code().u1(OP_ANEWARRAY); me.code().u2(pool.class_ref(cls.internal_name));
            for (int i = 0; i < ord; ++i) {
                me.code().u1(OP_DUP);
                me.emit_int_const(i);
                me.code().u1(OP_GETSTATIC);
                me.code().u2(pool.field_ref(cls.internal_name, cls.enum_constants[i].name, self_d));
                me.code().u1(OP_AASTORE);
            }
            me.code().u1(OP_PUTSTATIC);
            me.code().u2(pool.field_ref(cls.internal_name, "$VALUES", "[" + self_d));
        }
        for (const auto& fd : cls.fields) {
            if (!(fd.access_flags & ACC_STATIC)) continue;
            for (const auto& vd : fd.vars) {
                if (!vd.init || const_value_fields.count(vd.name)) continue;
                std::string fdesc = fd.type.resolved_desc;
                if (vd.extra_array_dims > 0) fdesc = std::string(vd.extra_array_dims, '[') + fdesc;
                me.emit_expr(vd.init.get(), true);
                me.emit_convert(vd.init->type_desc, fdesc);
                me.code().u1(OP_PUTSTATIC);
                me.code().u2(pool.field_ref(cls.internal_name, vd.name, fdesc));
            }
        }
        for (const auto& ib : cls.init_blocks) {
            if (ib.is_static) me.emit_stmt(ib.body.get());
        }
        me.pop_scope();
        me.finish_into(bm, true);
        built_methods.push_back(std::move(bm));
    }

    // Enum values() and valueOf(String)
    if (cls.kind == ClassDecl::Enum) {
        std::string self_d = "L" + cls.internal_name + ";";
        {
            BuiltMethod bm;
            bm.access_flags = ACC_PUBLIC | ACC_STATIC;
            bm.name = "values"; bm.desc = "()[" + self_d; bm.is_static = true;
            MethodEmitter me(pool, cls, cp, true, "[" + self_d, min_major);
            me.code().u1(OP_GETSTATIC); me.code().u2(pool.field_ref(cls.internal_name, "$VALUES", "[" + self_d));
            me.code().u1(OP_INVOKEVIRTUAL); me.code().u2(pool.method_ref("[" + self_d, "clone", "()Ljava/lang/Object;"));
            me.code().u1(OP_CHECKCAST); me.code().u2(pool.class_ref("[" + self_d));
            me.code().u1(OP_ARETURN);
            me.finish_into(bm, false);
            built_methods.push_back(std::move(bm));
        }
        {
            BuiltMethod bm;
            bm.access_flags = ACC_PUBLIC | ACC_STATIC;
            bm.name = "valueOf"; bm.desc = "(Ljava/lang/String;)" + self_d; bm.is_static = true;
            MethodEmitter me(pool, cls, cp, true, self_d, min_major);
            me.push_scope();
            int s0 = me.alloc_local("name", "Ljava/lang/String;");
            me.emit_ldc(pool.class_ref(cls.internal_name));
            me.emit_load("Ljava/lang/String;", s0);
            me.code().u1(OP_INVOKESTATIC);
            me.code().u2(pool.method_ref("java/lang/Enum", "valueOf", "(Ljava/lang/Class;Ljava/lang/String;)Ljava/lang/Enum;"));
            me.code().u1(OP_CHECKCAST); me.code().u2(pool.class_ref(cls.internal_name));
            me.code().u1(OP_ARETURN);
            me.pop_scope();
            me.finish_into(bm, false);
            built_methods.push_back(std::move(bm));
        }
    }

    // Record equals(Object), hashCode(), toString() (unless explicitly declared by user)
    if (cls.kind == ClassDecl::Record) {
        bool has_eq = false, has_hc = false, has_ts = false;
        for (const auto& m : cls.methods) {
            if (m.name == "equals" && m.resolved_desc == "(Ljava/lang/Object;)Z") has_eq = true;
            if (m.name == "hashCode" && m.resolved_desc == "()I") has_hc = true;
            if (m.name == "toString" && m.resolved_desc == "()Ljava/lang/String;") has_ts = true;
        }
        if (!has_eq) {
            BuiltMethod bm;
            bm.access_flags = ACC_PUBLIC;
            bm.name = "equals"; bm.desc = "(Ljava/lang/Object;)Z";
            MethodEmitter me(pool, cls, cp, false, "Z", min_major);
            me.push_scope();
            me.alloc_local("o", "Ljava/lang/Object;"); // slot 1
            int l_false = me.new_label(), l_chk = me.new_label();
            // if (this == o) return true;
            me.emit_aload0(); me.emit_load("Ljava/lang/Object;", 1);
            me.emit_branch(OP_IF_ACMPNE, l_chk);
            me.code().u1(OP_ICONST_1); me.code().u1(OP_IRETURN);
            // if (!(o instanceof R)) return false;
            me.bind(l_chk);
            me.emit_load("Ljava/lang/Object;", 1);
            me.code().u1(OP_INSTANCEOF); me.code().u2(pool.class_ref(cls.internal_name));
            me.emit_branch(OP_IFEQ, l_false);
            if (!cls.record_components.empty()) {
                int other_s = me.alloc_local("other", "L" + cls.internal_name + ";");
                me.emit_load("Ljava/lang/Object;", 1);
                me.code().u1(OP_CHECKCAST); me.code().u2(pool.class_ref(cls.internal_name));
                me.emit_store("L" + cls.internal_name + ";", other_s);
                for (const auto& rc : cls.record_components) {
                    const std::string& d = rc.type.resolved_desc;
                    uint16_t fr = pool.field_ref(cls.internal_name, rc.name, d);
                    me.emit_aload0(); me.code().u1(OP_GETFIELD); me.code().u2(fr);
                    me.emit_load("L" + cls.internal_name + ";", other_s); me.code().u1(OP_GETFIELD); me.code().u2(fr);
                    if (d == "F") {
                        me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/lang/Float", "compare", "(FF)I"));
                        me.emit_branch(OP_IFNE, l_false);
                    } else if (d == "D") {
                        me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/lang/Double", "compare", "(DD)I"));
                        me.emit_branch(OP_IFNE, l_false);
                    } else if (d == "J") {
                        me.code().u1(OP_LCMP);
                        me.emit_branch(OP_IFNE, l_false);
                    } else if (is_ref_desc(d)) {
                        me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/util/Objects", "equals", "(Ljava/lang/Object;Ljava/lang/Object;)Z"));
                        me.emit_branch(OP_IFEQ, l_false);
                    } else {
                        me.emit_branch(OP_IF_ICMPNE, l_false);
                    }
                }
            }
            me.code().u1(OP_ICONST_1); me.code().u1(OP_IRETURN);
            me.bind(l_false);
            me.code().u1(OP_ICONST_0); me.code().u1(OP_IRETURN);
            me.pop_scope();
            me.finish_into(bm, false);
            built_methods.push_back(std::move(bm));
        }
        if (!has_hc) {
            BuiltMethod bm;
            bm.access_flags = ACC_PUBLIC;
            bm.name = "hashCode"; bm.desc = "()I";
            MethodEmitter me(pool, cls, cp, false, "I", min_major);
            me.emit_int_const(0);
            for (const auto& rc : cls.record_components) {
                me.emit_int_const(31);
                me.code().u1(OP_IMUL);
                const std::string& d = rc.type.resolved_desc;
                me.emit_aload0();
                me.code().u1(OP_GETFIELD); me.code().u2(pool.field_ref(cls.internal_name, rc.name, d));
                if (d == "Z") { me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/lang/Boolean", "hashCode", "(Z)I")); }
                else if (d == "J") { me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/lang/Long", "hashCode", "(J)I")); }
                else if (d == "F") { me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/lang/Float", "hashCode", "(F)I")); }
                else if (d == "D") { me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/lang/Double", "hashCode", "(D)I")); }
                else if (is_ref_desc(d)) { me.code().u1(OP_INVOKESTATIC); me.code().u2(pool.method_ref("java/util/Objects", "hashCode", "(Ljava/lang/Object;)I")); }
                // B/C/S/I hashCode is already their int value!
                me.code().u1(OP_IADD);
            }
            me.code().u1(OP_IRETURN);
            me.finish_into(bm, false);
            built_methods.push_back(std::move(bm));
        }
        if (!has_ts) {
            BuiltMethod bm;
            bm.access_flags = ACC_PUBLIC;
            bm.name = "toString"; bm.desc = "()Ljava/lang/String;";
            MethodEmitter me(pool, cls, cp, false, "Ljava/lang/String;", min_major);
            if (cls.record_components.empty()) {
                me.emit_ldc(pool.string_val(cls.name + "[]"));
                me.code().u1(OP_ARETURN);
            } else {
                me.code().u1(OP_NEW); me.code().u2(pool.class_ref("java/lang/StringBuilder"));
                me.code().u1(OP_DUP);
                me.emit_ldc(pool.string_val(cls.name + "[" + cls.record_components[0].name + "="));
                me.code().u1(OP_INVOKESPECIAL); me.code().u2(pool.method_ref("java/lang/StringBuilder", "<init>", "(Ljava/lang/String;)V"));
                for (size_t i = 0; i < cls.record_components.size(); ++i) {
                    if (i > 0) {
                        me.emit_ldc(pool.string_val(", " + cls.record_components[i].name + "="));
                        me.code().u1(OP_INVOKEVIRTUAL); me.code().u2(pool.method_ref("java/lang/StringBuilder", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
                    }
                    const std::string& d = cls.record_components[i].type.resolved_desc;
                    me.emit_aload0();
                    me.code().u1(OP_GETFIELD); me.code().u2(pool.field_ref(cls.internal_name, cls.record_components[i].name, d));
                    std::string ad = (d == "B" || d == "S" || d == "I") ? "(I)" :
                                     (d == "Z" || d == "C" || d == "J" || d == "F" || d == "D") ? ("(" + d + ")") :
                                     (d == "Ljava/lang/String;") ? "(Ljava/lang/String;)" : "(Ljava/lang/Object;)";
                    me.code().u1(OP_INVOKEVIRTUAL); me.code().u2(pool.method_ref("java/lang/StringBuilder", "append", ad + "Ljava/lang/StringBuilder;"));
                }
                me.emit_ldc(pool.string_val("]"));
                me.code().u1(OP_INVOKEVIRTUAL); me.code().u2(pool.method_ref("java/lang/StringBuilder", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
                me.code().u1(OP_INVOKEVIRTUAL); me.code().u2(pool.method_ref("java/lang/StringBuilder", "toString", "()Ljava/lang/String;"));
                me.code().u1(OP_ARETURN);
            }
            me.finish_into(bm, false);
            built_methods.push_back(std::move(bm));
        }
    }

    // Check interface method flags for Java 8 (v52) / Java 11 (v55) classfile version
    if (cls.kind == ClassDecl::Interface || cls.kind == ClassDecl::Annotation) {
        for (const auto& md : cls.methods) {
            if (md.access_flags & ACC_PRIVATE) { if (min_major < 55) min_major = 55; }
            else if (!(md.access_flags & ACC_ABSTRACT) || (md.access_flags & ACC_STATIC)) {
                if (min_major < 52) min_major = 52;
            }
        }
    }

    // User-declared & synthesized methods (including bridges)
    for (const auto& md : cls.methods) {
        BuiltMethod bm;
        bm.access_flags = md.access_flags;
        bm.name = md.name;
        bm.desc = md.resolved_desc;
        bm.is_static = (md.access_flags & ACC_STATIC) != 0;
        bm.is_ctor = md.is_constructor;

        append_annotations_attrs(bm.extra_attrs, bm.extra_attr_count, pool, md.annotations, cp);
        if (!md.params.empty()) {
            append_param_annotations_attrs(bm.extra_attrs, bm.extra_attr_count, pool, md.params, cp);
        }
        if (md.has_anno_default) {
            ByteBuf adb;
            write_anno_value(adb, pool, md.anno_default, md.return_type.resolved_desc, cp);
            ++bm.extra_attr_count;
            bm.extra_attrs.u2(pool.utf8("AnnotationDefault"));
            bm.extra_attrs.u4(uint32_t(adb.size()));
            bm.extra_attrs.bytes(adb.data.data(), adb.data.size());
        }

        if (md.is_super_accessor) {
            auto src_params = parse_method_param_descs(md.resolved_desc); // [LOuter;, args...]
            auto tgt_params = parse_method_param_descs(md.bridge_target_desc);
            std::string src_ret = parse_method_return_desc(md.resolved_desc);
            MethodEmitter me(pool, cls, cp, true, src_ret, min_major);
            me.push_scope();
            std::vector<int> pslots;
            for (const auto& sp : src_params) pslots.push_back(me.alloc_local("", sp));
            if (!pslots.empty()) me.emit_load(src_params[0], pslots[0]);
            for (size_t i = 1; i < src_params.size(); ++i) {
                me.emit_load(src_params[i], pslots[i]);
                if (i - 1 < tgt_params.size() && src_params[i] != tgt_params[i - 1]) {
                    me.emit_convert(src_params[i], tgt_params[i - 1]);
                }
            }
            me.code().u1(OP_INVOKESPECIAL);
            me.code().u2(pool.method_ref(md.super_accessor_owner, md.super_accessor_target_name, md.bridge_target_desc));
            me.emit_return_op(src_ret);
            me.pop_scope();
            me.finish_into(bm, src_ret == "V");
            built_methods.push_back(std::move(bm));
            continue;
        }

        if (md.is_bridge) {
            auto src_params = parse_method_param_descs(md.resolved_desc);
            auto tgt_params = parse_method_param_descs(md.bridge_target_desc);
            std::string src_ret = parse_method_return_desc(md.resolved_desc);
            std::string tgt_ret = parse_method_return_desc(md.bridge_target_desc);
            MethodEmitter me(pool, cls, cp, false, src_ret, min_major);
            me.push_scope();
            std::vector<int> pslots;
            for (const auto& sp : src_params) pslots.push_back(me.alloc_local("", sp));
            me.emit_aload0();
            for (size_t i = 0; i < src_params.size(); ++i) {
                me.emit_load(src_params[i], pslots[i]);
                if (i < tgt_params.size() && src_params[i] != tgt_params[i]) {
                    me.emit_convert(src_params[i], tgt_params[i]);
                }
            }
            me.code().u1(OP_INVOKEVIRTUAL);
            me.code().u2(pool.method_ref(cls.internal_name, md.name, md.bridge_target_desc));
            if (tgt_ret != src_ret && src_ret != "V") me.emit_convert(tgt_ret, src_ret);
            me.emit_return_op(src_ret);
            me.pop_scope();
            me.finish_into(bm, src_ret == "V");
            built_methods.push_back(std::move(bm));
            continue;
        }

        if (!md.body) {
            built_methods.push_back(std::move(bm));
            continue;
        }

        std::string rdesc = md.return_type.resolved_desc.empty() ? "V" : md.return_type.resolved_desc;
        MethodEmitter me(pool, cls, cp, bm.is_static, rdesc, min_major);
        me.push_scope();

        int enum_name_s = -1, enum_ord_s = -1;
        int outer_s = -1;
        std::vector<std::pair<std::string, std::pair<std::string, int>>> cap_slots;

        if (md.is_constructor) {
            if (cls.kind == ClassDecl::Enum) {
                enum_name_s = me.alloc_local("$enum$name", "Ljava/lang/String;");
                enum_ord_s = me.alloc_local("$enum$ordinal", "I");
            } else if (cls.captures_outer_this && !cls.outer_internal.empty()) {
                outer_s = me.alloc_local("$outer", "L" + cls.outer_internal + ";");
            }
            for (const auto& cap : cls.captured_locals) {
                int sl = me.alloc_local("$cap$" + cap.first, cap.second);
                cap_slots.push_back({cap.first, {cap.second, sl}});
            }
        }

        for (size_t pi = 0; pi < md.params.size(); ++pi) {
            const auto& p = md.params[pi];
            std::string narrow = (pi < md.param_narrow_descs.size()) ? md.param_narrow_descs[pi] : "";
            int sl = me.alloc_local(p.name, narrow.empty() ? p.type.resolved_desc : narrow);
            if (!narrow.empty() && narrow != p.type.resolved_desc) {
                me.emit_load(p.type.resolved_desc, sl);
                me.emit_convert(p.type.resolved_desc, narrow);
                me.emit_store(narrow, sl);
            }
        }

        if (md.is_constructor) {
            if (outer_s >= 0) {
                me.emit_aload0();
                me.emit_load("L" + cls.outer_internal + ";", outer_s);
                me.code().u1(OP_PUTFIELD);
                me.code().u2(pool.field_ref(cls.internal_name, "this$0", "L" + cls.outer_internal + ";"));
            }
            for (const auto& cs : cap_slots) {
                me.emit_aload0();
                me.emit_load(cs.second.first, cs.second.second);
                me.code().u1(OP_PUTFIELD);
                me.code().u2(pool.field_ref(cls.internal_name, "val$" + cs.first, cs.second.first));
            }

            size_t start_idx = 0;
            bool called_this = false;
            bool has_explicit_ctor = false;
            if (!md.body->stmts.empty() && md.body->stmts[0]->kind == Stmt::ExprStmt &&
                md.body->stmts[0]->expr && md.body->stmts[0]->expr->kind == Expr::MethodCall &&
                !md.body->stmts[0]->expr->lhs &&
                (md.body->stmts[0]->expr->name == "super" || md.body->stmts[0]->expr->name == "this")) {
                has_explicit_ctor = true;
                called_this = (md.body->stmts[0]->expr->name == "this");
                me.emit_stmt(md.body->stmts[0].get());
                start_idx = 1;
            }
            if (!has_explicit_ctor) {
                me.emit_aload0();
                if (cls.kind == ClassDecl::Enum) {
                    me.emit_load("Ljava/lang/String;", enum_name_s);
                    me.emit_load("I", enum_ord_s);
                    me.code().u1(OP_INVOKESPECIAL);
                    me.code().u2(pool.method_ref("java/lang/Enum", "<init>", "(Ljava/lang/String;I)V"));
                } else {
                    me.code().u1(OP_INVOKESPECIAL);
                    me.code().u2(pool.method_ref(cls.super_internal, "<init>", "()V"));
                }
            }
            if (!called_this) {
                for (const auto& fd : cls.fields) {
                    if (fd.access_flags & ACC_STATIC) continue;
                    for (const auto& vd : fd.vars) {
                        if (!vd.init) continue;
                        std::string fdesc = fd.type.resolved_desc;
                        if (vd.extra_array_dims > 0) fdesc = std::string(vd.extra_array_dims, '[') + fdesc;
                        me.emit_aload0();
                        me.emit_expr(vd.init.get(), true);
                        me.emit_convert(vd.init->type_desc, fdesc);
                        me.code().u1(OP_PUTFIELD);
                        me.code().u2(pool.field_ref(cls.internal_name, vd.name, fdesc));
                    }
                }
                for (const auto& ib : cls.init_blocks) {
                    if (!ib.is_static) me.emit_stmt(ib.body.get());
                }
            }
            for (size_t i = start_idx; i < md.body->stmts.size(); ++i) {
                me.emit_stmt(md.body->stmts[i].get());
            }
        } else {
            for (const auto& st : md.body->stmts) {
                me.emit_stmt(st.get());
            }
        }

        me.pop_scope();
        me.finish_into(bm, rdesc == "V");
        built_methods.push_back(std::move(bm));
    }

    // Serialize methods (computing exact max_stack and StackMapTable when min_major >= 50)
    const bool need_smt = (min_major >= 50);
    ByteBuf methods_buf;
    methods_buf.data.reserve(built_methods.size() * 128 + 64);
    uint16_t method_count = uint16_t(built_methods.size());
    for (auto& bm : built_methods) {
        methods_buf.u2(bm.access_flags);
        methods_buf.u2(pool.utf8(bm.name));
        methods_buf.u2(pool.utf8(bm.desc));
        if (!bm.has_code) {
            methods_buf.u2(bm.extra_attr_count);
            methods_buf.bytes(bm.extra_attrs.data.data(), bm.extra_attrs.data.size());
            continue;
        }
        ByteBuf smt;
        compute_stack_and_smt(bm, cls.internal_name, pool, cp, bm.max_stack, need_smt, smt);

        ByteBuf cattr;
        cattr.data.reserve(16 + bm.code.size() + bm.exceptions.size() * 8 + bm.lines.size() * 4 + smt.size());
        cattr.u2(bm.max_stack);
        cattr.u2(bm.max_locals);
        cattr.u4(uint32_t(bm.code.size()));
        cattr.bytes(bm.code.data(), bm.code.size());
        cattr.u2(uint16_t(bm.exceptions.size()));
        for (const auto& e : bm.exceptions) {
            cattr.u2(e.start_pc); cattr.u2(e.end_pc);
            cattr.u2(e.handler_pc); cattr.u2(e.catch_type_idx);
        }
        uint16_t sub_attrs = 0;
        if (!bm.lines.empty()) ++sub_attrs;
        if (smt.size() > 0) ++sub_attrs;
        cattr.u2(sub_attrs);
        if (!bm.lines.empty()) {
            cattr.u2(pool.utf8("LineNumberTable"));
            cattr.u4(uint32_t(2 + bm.lines.size() * 4));
            cattr.u2(uint16_t(bm.lines.size()));
            for (const auto& ln : bm.lines) { cattr.u2(ln.pc); cattr.u2(ln.line); }
        }
        if (smt.size() > 0) {
            cattr.u2(pool.utf8("StackMapTable"));
            cattr.u4(uint32_t(smt.size()));
            cattr.bytes(smt.data.data(), smt.data.size());
        }

        methods_buf.u2(uint16_t(1 + bm.extra_attr_count));
        methods_buf.u2(pool.utf8("Code"));
        methods_buf.u4(uint32_t(cattr.size()));
        methods_buf.bytes(cattr.data.data(), cattr.data.size());
        methods_buf.bytes(bm.extra_attrs.data.data(), bm.extra_attrs.data.size());
    }

    // Class attributes: SourceFile, Record, PermittedSubclasses, Runtime{Visible,Invisible}Annotations
    ByteBuf class_attrs;
    uint16_t class_attr_count = 0;
    if (!source_filename.empty()) {
        std::string base = source_filename;
        auto sl = base.rfind('/');
        if (sl != std::string::npos) base = base.substr(sl + 1);
        ++class_attr_count;
        class_attrs.u2(pool.utf8("SourceFile"));
        class_attrs.u4(2);
        class_attrs.u2(pool.utf8(base));
    }
    if (cls.kind == ClassDecl::Record && cls.super_internal == "java/lang/Record") {
        ByteBuf rbuf;
        rbuf.u2(uint16_t(cls.record_components.size()));
        for (const auto& rc : cls.record_components) {
            rbuf.u2(pool.utf8(rc.name));
            rbuf.u2(pool.utf8(rc.type.resolved_desc));
            ByteBuf rca; uint16_t rcac = 0;
            append_annotations_attrs(rca, rcac, pool, rc.annotations, cp);
            rbuf.u2(rcac);
            rbuf.bytes(rca.data.data(), rca.data.size());
        }
        ++class_attr_count;
        class_attrs.u2(pool.utf8("Record"));
        class_attrs.u4(uint32_t(rbuf.size()));
        class_attrs.bytes(rbuf.data.data(), rbuf.data.size());
    }
    if (!cls.permitted_internals.empty()) {
        ByteBuf pbuf;
        pbuf.u2(uint16_t(cls.permitted_internals.size()));
        for (const auto& pi : cls.permitted_internals) pbuf.u2(pool.class_ref(pi));
        ++class_attr_count;
        class_attrs.u2(pool.utf8("PermittedSubclasses"));
        class_attrs.u4(uint32_t(pbuf.size()));
        class_attrs.bytes(pbuf.data.data(), pbuf.data.size());
    }
    // InnerClasses attribute for member nested classes (enables accurate getCanonicalName()/getSimpleName()/Enum.valueOf!)
    {
        struct IcRow { uint16_t inner, outer, name, flags; };
        std::vector<IcRow> rows;
        if (!cls.declaring_outer_internal.empty()) {
            uint16_t iflags = cls.access_flags & static_cast<uint16_t>(~ACC_SUPER);
            rows.push_back({this_idx, pool.class_ref(cls.declaring_outer_internal), pool.utf8(cls.name), iflags});
        }
        for (const auto& nested : cls.nested_classes) {
            if (nested->internal_name.empty()) continue;
            uint16_t iflags = nested->access_flags & static_cast<uint16_t>(~ACC_SUPER);
            rows.push_back({pool.class_ref(nested->internal_name), this_idx, pool.utf8(nested->name), iflags});
        }
        if (!rows.empty()) {
            ByteBuf ibuf;
            ibuf.u2(uint16_t(rows.size()));
            for (const auto& r : rows) { ibuf.u2(r.inner); ibuf.u2(r.outer); ibuf.u2(r.name); ibuf.u2(r.flags); }
            ++class_attr_count;
            class_attrs.u2(pool.utf8("InnerClasses"));
            class_attrs.u4(uint32_t(ibuf.size()));
            class_attrs.bytes(ibuf.data.data(), ibuf.data.size());
        }
    }
    append_annotations_attrs(class_attrs, class_attr_count, pool, cls.annotations, cp);

    // Assemble final .class file (v49 default; v52 for Java 8 interface methods; v55 for Java 11 private interface methods)
    ByteBuf final_buf;
    final_buf.data.reserve(64 + pool.buffer().size() + fields_buf.size() + methods_buf.size() + class_attrs.size());
    final_buf.u4(0xCAFEBABEU);
    final_buf.u2(0);          // minor
    final_buf.u2(min_major);  // major
    final_buf.u2(pool.count());
    final_buf.bytes(pool.buffer().data.data(), pool.buffer().data.size());
    uint16_t class_flags = cls.access_flags & static_cast<uint16_t>(~(ACC_STATIC | ACC_PRIVATE | ACC_PROTECTED));
    final_buf.u2(class_flags);
    final_buf.u2(this_idx);
    final_buf.u2(super_idx);
    final_buf.u2(uint16_t(iface_idxs.size()));
    for (uint16_t ii : iface_idxs) final_buf.u2(ii);
    final_buf.u2(field_count);
    final_buf.bytes(fields_buf.data.data(), fields_buf.data.size());
    final_buf.u2(method_count);
    final_buf.bytes(methods_buf.data.data(), methods_buf.data.size());
    final_buf.u2(class_attr_count);
    final_buf.bytes(class_attrs.data.data(), class_attrs.data.size());

    out.internal_name = cls.internal_name;
    out.bytes = std::move(final_buf.data);
    return true;
}

} // namespace mcj
