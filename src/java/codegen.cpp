#include "java/codegen.h"
#include "java/sema.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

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
    OP_IALOAD = 0x2E, OP_LALOAD = 0x2F, OP_FALOAD = 0x30, OP_DALOAD = 0x31,
    OP_AALOAD = 0x32, OP_BALOAD = 0x33, OP_CALOAD = 0x34, OP_SALOAD = 0x35,
    OP_ISTORE = 0x36, OP_LSTORE = 0x37, OP_FSTORE = 0x38, OP_DSTORE = 0x39, OP_ASTORE = 0x3A,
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
    OP_GOTO = 0xA7, OP_LOOKUPSWITCH = 0xAB,
    OP_IRETURN = 0xAC, OP_LRETURN = 0xAD, OP_FRETURN = 0xAE, OP_DRETURN = 0xAF,
    OP_ARETURN = 0xB0, OP_RETURN = 0xB1,
    OP_GETSTATIC = 0xB2, OP_PUTSTATIC = 0xB3, OP_GETFIELD = 0xB4, OP_PUTFIELD = 0xB5,
    OP_INVOKEVIRTUAL = 0xB6, OP_INVOKESPECIAL = 0xB7, OP_INVOKESTATIC = 0xB8, OP_INVOKEINTERFACE = 0xB9,
    OP_NEW = 0xBB, OP_NEWARRAY = 0xBC, OP_ANEWARRAY = 0xBD, OP_ARRAYLENGTH = 0xBE,
    OP_ATHROW = 0xBF, OP_CHECKCAST = 0xC0, OP_INSTANCEOF = 0xC1,
    OP_MONITORENTER = 0xC2, OP_MONITOREXIT = 0xC3,
    OP_MULTIANEWARRAY = 0xC5, OP_IFNULL = 0xC6, OP_IFNONNULL = 0xC7,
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

class ConstPool {
public:
    uint16_t utf8(const std::string& s) {
        auto it = utf8_.find(s);
        if (it != utf8_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(1);
        buf_.u2(uint16_t(s.size()));
        buf_.bytes(s.data(), s.size());
        utf8_[s] = idx;
        return idx;
    }
    uint16_t int_val(int32_t v) {
        auto it = ints_.find(v);
        if (it != ints_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(3); buf_.u4(uint32_t(v));
        ints_[v] = idx;
        return idx;
    }
    uint16_t float_val(float v) {
        uint32_t bits = 0; std::memcpy(&bits, &v, 4);
        auto it = floats_.find(bits);
        if (it != floats_.end()) return it->second;
        uint16_t idx = next_idx_++;
        buf_.u1(4); buf_.u4(bits);
        floats_[bits] = idx;
        return idx;
    }
    uint16_t long_val(int64_t v) {
        auto it = longs_.find(v);
        if (it != longs_.end()) return it->second;
        uint16_t idx = next_idx_;
        next_idx_ += 2;
        buf_.u1(5); buf_.u8(uint64_t(v));
        longs_[v] = idx;
        return idx;
    }
    uint16_t double_val(double v) {
        uint64_t bits = 0; std::memcpy(&bits, &v, 8);
        auto it = doubles_.find(bits);
        if (it != doubles_.end()) return it->second;
        uint16_t idx = next_idx_;
        next_idx_ += 2;
        buf_.u1(6); buf_.u8(bits);
        doubles_[bits] = idx;
        return idx;
    }
    uint16_t class_ref(const std::string& internal_name) {
        auto it = classes_.find(internal_name);
        if (it != classes_.end()) return it->second;
        uint16_t ni = utf8(internal_name);
        uint16_t idx = next_idx_++;
        buf_.u1(7); buf_.u2(ni);
        classes_[internal_name] = idx;
        return idx;
    }
    uint16_t string_val(const std::string& s) {
        auto it = strings_.find(s);
        if (it != strings_.end()) return it->second;
        uint16_t ui = utf8(s);
        uint16_t idx = next_idx_++;
        buf_.u1(8); buf_.u2(ui);
        strings_[s] = idx;
        return idx;
    }
    uint16_t name_and_type(const std::string& name, const std::string& desc) {
        std::string key = name + '\0' + desc;
        auto it = nats_.find(key);
        if (it != nats_.end()) return it->second;
        uint16_t ni = utf8(name);
        uint16_t di = utf8(desc);
        uint16_t idx = next_idx_++;
        buf_.u1(12); buf_.u2(ni); buf_.u2(di);
        nats_[key] = idx;
        return idx;
    }
    uint16_t member_ref(uint8_t tag, const std::string& owner, const std::string& name, const std::string& desc) {
        std::string key = std::string(1, char(tag)) + owner + '\0' + name + '\0' + desc;
        auto it = members_.find(key);
        if (it != members_.end()) return it->second;
        uint16_t ci = class_ref(owner);
        uint16_t nti = name_and_type(name, desc);
        uint16_t idx = next_idx_++;
        buf_.u1(tag); buf_.u2(ci); buf_.u2(nti);
        members_[key] = idx;
        return idx;
    }
    uint16_t field_ref(const std::string& o, const std::string& n, const std::string& d) { return member_ref(9, o, n, d); }
    uint16_t method_ref(const std::string& o, const std::string& n, const std::string& d) { return member_ref(10, o, n, d); }
    uint16_t iface_method_ref(const std::string& o, const std::string& n, const std::string& d) { return member_ref(11, o, n, d); }

    uint16_t count() const { return next_idx_; }
    const ByteBuf& buffer() const { return buf_; }

private:
    uint16_t next_idx_ = 1;
    ByteBuf buf_;
    std::unordered_map<std::string, uint16_t> utf8_, classes_, strings_, nats_, members_;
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
    const Stmt* finally_stmt = nullptr;
};

class MethodEmitter {
public:
    MethodEmitter(ConstPool& cp, const ClassDecl& cls, const Classpath& classpath, bool is_static, const std::string& ret_desc)
        : cp_(cp), cls_(cls), classpath_(classpath), is_static_(is_static), ret_desc_(ret_desc) {
        if (!is_static_) {
            next_local_ = 1; // slot 0 = this
            max_locals_ = 1;
        }
    }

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
        if (desc == "J") { code_.u1(OP_LLOAD); code_.u1(uint8_t(slot)); }
        else if (desc == "F") { code_.u1(OP_FLOAD); code_.u1(uint8_t(slot)); }
        else if (desc == "D") { code_.u1(OP_DLOAD); code_.u1(uint8_t(slot)); }
        else if (is_ref_desc(desc)) { code_.u1(OP_ALOAD); code_.u1(uint8_t(slot)); }
        else { code_.u1(OP_ILOAD); code_.u1(uint8_t(slot)); }
    }

    void emit_store(const std::string& desc, int slot) {
        if (desc == "J") { code_.u1(OP_LSTORE); code_.u1(uint8_t(slot)); }
        else if (desc == "F") { code_.u1(OP_FSTORE); code_.u1(uint8_t(slot)); }
        else if (desc == "D") { code_.u1(OP_DSTORE); code_.u1(uint8_t(slot)); }
        else if (is_ref_desc(desc)) { code_.u1(OP_ASTORE); code_.u1(uint8_t(slot)); }
        else { code_.u1(OP_ISTORE); code_.u1(uint8_t(slot)); }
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
        code_.u1(OP_ALOAD); code_.u1(0);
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

    void emit_string_concat(const Expr* e) {
        code_.u1(OP_NEW); code_.u2(cp_.class_ref("java/lang/StringBuilder"));
        code_.u1(OP_DUP);
        code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "<init>", "()V"));

        std::function<void(const Expr*)> append_part = [&](const Expr* part) {
            if (part->kind == Expr::Binary && part->op == "+" && part->type_desc == "Ljava/lang/String;") {
                append_part(part->lhs.get());
                append_part(part->rhs.get());
                return;
            }
            emit_expr(part);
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
        };
        append_part(e);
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
            case Expr::Super:
                if (need_result) {
                    if (!e->name.empty()) emit_receiver_for(e->resolved_owner);
                    else { code_.u1(OP_ALOAD); code_.u1(0); }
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
                    code_.u1(OP_ALOAD); code_.u1(0);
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
                    code_.u1(OP_ALOAD); code_.u1(0);
                    size_t poff = 0;
                    if (e->name == "this" && cls_.captures_outer_this) {
                        code_.u1(OP_ALOAD); code_.u1(1); // outer this$0 param
                        poff = 1;
                    }
                    emit_call_args(e, params, poff);
                    code_.u1(OP_INVOKESPECIAL);
                    code_.u2(cp_.method_ref(e->resolved_owner, "<init>", e->resolved_desc));
                    return;
                }
                if (e->is_static_member) {
                    emit_call_args(e, params);
                    code_.u1(OP_INVOKESTATIC);
                    code_.u2(e->is_interface_call
                        ? cp_.iface_method_ref(e->resolved_owner, e->name, e->resolved_desc)
                        : cp_.method_ref(e->resolved_owner, e->name, e->resolved_desc));
                } else {
                    if (e->lhs) emit_expr(e->lhs.get(), true);
                    else emit_receiver_for(e->resolved_owner);
                    emit_call_args(e, params);
                    if (e->is_super_call) {
                        code_.u1(OP_INVOKESPECIAL);
                        code_.u2(cp_.method_ref(e->resolved_owner, e->name, e->resolved_desc));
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
                if (!need_result) emit_pop(e->type_desc);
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
                    code_.u1(OP_ALOAD); code_.u1(0);
                    poff = 1;
                }
                for (size_t i = 0; i < e->captured_vars.size(); ++i) {
                    if (const LocalSlot* ls = find_local(e->captured_vars[i])) {
                        emit_load(ls->desc, ls->slot);
                    } else {
                        code_.u1(OP_ALOAD); code_.u1(0);
                        code_.u1(OP_GETFIELD);
                        code_.u2(cp_.field_ref(cls_.internal_name, "val$" + e->captured_vars[i], e->captured_types[i]));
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
                if (e->captures_this) {
                    code_.u1(OP_ALOAD); code_.u1(0);
                }
                for (size_t i = 0; i < e->captured_vars.size(); ++i) {
                    if (const LocalSlot* ls = find_local(e->captured_vars[i])) {
                        emit_load(ls->desc, ls->slot);
                    } else {
                        code_.u1(OP_ALOAD); code_.u1(0);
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
                    emit_expr(e->lhs.get(), true);
                    emit_convert(e->lhs->type_desc, e->type_desc);
                    if (e->type_desc == "J") { emit_long_const(-1); code_.u1(OP_LXOR); }
                    else { emit_int_const(-1); code_.u1(OP_IXOR); }
                    if (!need_result) emit_pop(e->type_desc);
                    return;
                }
                if (e->op == "!") {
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
                        if (ls->desc == "I" && ls->slot <= 255) {
                            if (!is_pre && need_result) emit_load("I", ls->slot);
                            code_.u1(OP_IINC); code_.u1(uint8_t(ls->slot)); code_.u1(uint8_t(int8_t(delta)));
                            if (is_pre && need_result) emit_load("I", ls->slot);
                            return;
                        }
                    }
                }
                // General path via temp local
                int tmp = alloc_local("", td);
                auto emit_delta = [&]() {
                    if (td == "J") { emit_long_const(delta); code_.u1(OP_LADD); }
                    else if (td == "F") { emit_float_const(float(delta)); code_.u1(OP_FADD); }
                    else if (td == "D") { emit_double_const(double(delta)); code_.u1(OP_DADD); }
                    else { emit_int_const(delta); code_.u1(OP_IADD); emit_convert("I", td); }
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
                    int tmp = need_result ? alloc_local("", ltd) : -1;

                    auto emit_op_body = [&]() {
                        if (bop == "+" && ltd == "Ljava/lang/String;") {
                            // StringBuilder append lhs + rhs
                            int sv = alloc_local("", "Ljava/lang/String;");
                            emit_store("Ljava/lang/String;", sv);
                            code_.u1(OP_NEW); code_.u2(cp_.class_ref("java/lang/StringBuilder"));
                            code_.u1(OP_DUP);
                            code_.u1(OP_INVOKESPECIAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "<init>", "()V"));
                            emit_load("Ljava/lang/String;", sv);
                            code_.u1(OP_INVOKEVIRTUAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;"));
                            emit_expr(e->rhs.get(), true);
                            std::string rd = e->rhs->type_desc;
                            std::string ad = (rd == "I" || rd == "B" || rd == "S") ? "(I)" :
                                             (rd == "J" || rd == "F" || rd == "D" || rd == "C" || rd == "Z") ? ("(" + rd + ")") :
                                             (rd == "Ljava/lang/String;") ? "(Ljava/lang/String;)" : "(Ljava/lang/Object;)";
                            code_.u1(OP_INVOKEVIRTUAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "append", ad + "Ljava/lang/StringBuilder;"));
                            code_.u1(OP_INVOKEVIRTUAL); code_.u2(cp_.method_ref("java/lang/StringBuilder", "toString", "()Ljava/lang/String;"));
                        } else {
                            std::string promo = (bop == "<<" || bop == ">>" || bop == ">>>")
                                ? ((ltd == "J") ? "J" : "I")
                                : ((ltd == "D" || e->rhs->type_desc == "D") ? "D" :
                                   (ltd == "F" || e->rhs->type_desc == "F") ? "F" :
                                   (ltd == "J" || e->rhs->type_desc == "J") ? "J" : "I");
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
                // Short-circuit && / ||
                if (e->op == "&&") {
                    int l_false = new_label(), l_end = new_label();
                    emit_expr(e->lhs.get(), true);
                    emit_convert(e->lhs->type_desc, "Z");
                    emit_branch(OP_IFEQ, l_false);
                    emit_expr(e->rhs.get(), true);
                    emit_convert(e->rhs->type_desc, "Z");
                    emit_branch(OP_IFEQ, l_false);
                    code_.u1(OP_ICONST_1);
                    emit_branch(OP_GOTO, l_end);
                    bind(l_false);
                    code_.u1(OP_ICONST_0);
                    bind(l_end);
                    if (!need_result) code_.u1(OP_POP);
                    return;
                }
                if (e->op == "||") {
                    int l_true = new_label(), l_end = new_label();
                    emit_expr(e->lhs.get(), true);
                    emit_convert(e->lhs->type_desc, "Z");
                    emit_branch(OP_IFNE, l_true);
                    emit_expr(e->rhs.get(), true);
                    emit_convert(e->rhs->type_desc, "Z");
                    emit_branch(OP_IFNE, l_true);
                    code_.u1(OP_ICONST_0);
                    emit_branch(OP_GOTO, l_end);
                    bind(l_true);
                    code_.u1(OP_ICONST_1);
                    bind(l_end);
                    if (!need_result) code_.u1(OP_POP);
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
                    emit_comparison(e);
                    if (!need_result) code_.u1(OP_POP);
                    return;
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
        if (e->kind == Expr::Unary && e->op == "!") {
            emit_cond_jump(e->lhs.get(), target_lbl, !jump_if_true);
            return;
        }
        if (e->kind == Expr::Binary) {
            if (e->op == "&&") {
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
                if (pt == "I" && e->rhs->kind == Expr::IntLit && e->rhs->int_val == 0) {
                    emit_expr(e->lhs.get(), true); emit_convert(e->lhs->type_desc, "I");
                    uint8_t bop = OP_IFEQ;
                    if (op == "!=") bop = OP_IFNE;
                    else if (op == "<") bop = OP_IFLT;
                    else if (op == "<=") bop = OP_IFLE;
                    else if (op == ">") bop = OP_IFGT;
                    else if (op == ">=") bop = OP_IFGE;
                    emit_branch(bop, target_lbl);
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
                int l_cond = new_label(), l_end = new_label();
                loops_.push_back({pending_label, l_end, l_cond, nullptr});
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
                loops_.push_back({pending_label, l_end, l_cond, nullptr});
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
                int l_cond = new_label(), l_upd = new_label(), l_end = new_label();
                loops_.push_back({pending_label, l_end, l_upd, nullptr});
                bind(l_cond);
                if (s->expr) {
                    emit_cond_jump(s->expr.get(), l_end, false);
                }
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
                loops_.push_back({pending_label, l_end, l_upd, nullptr});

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
                    code_.u1(OP_IINC); code_.u1(uint8_t(idx_s)); code_.u1(1);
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
                int l_default = l_end;
                loops_.push_back({pending_label, l_end, -1, nullptr});

                std::string sel = s->expr->type_desc;
                emit_expr(s->expr.get(), true);

                std::vector<int> group_lbls(s->switch_groups.size());
                for (size_t i = 0; i < s->switch_groups.size(); ++i) {
                    group_lbls[i] = new_label();
                    if (s->switch_groups[i].is_default) l_default = group_lbls[i];
                }

                if (sel == "Ljava/lang/String;") {
                    int s_slot = alloc_local("", "Ljava/lang/String;");
                    emit_store("Ljava/lang/String;", s_slot);
                    for (size_t i = 0; i < s->switch_groups.size(); ++i) {
                        for (const auto& cl : s->switch_groups[i].case_labels) {
                            emit_expr(cl.get(), true);
                            emit_load("Ljava/lang/String;", s_slot);
                            code_.u1(OP_INVOKEVIRTUAL);
                            code_.u2(cp_.method_ref("java/lang/String", "equals", "(Ljava/lang/Object;)Z"));
                            emit_branch(OP_IFNE, group_lbls[i]);
                        }
                    }
                    emit_branch(OP_GOTO, l_default);
                } else if (is_ref_desc(sel)) {
                    // Enum switch via equality comparison
                    int e_slot = alloc_local("", sel);
                    emit_store(sel, e_slot);
                    for (size_t i = 0; i < s->switch_groups.size(); ++i) {
                        for (const auto& cl : s->switch_groups[i].case_labels) {
                            emit_load(sel, e_slot);
                            emit_expr(cl.get(), true);
                            emit_branch(OP_IF_ACMPEQ, group_lbls[i]);
                        }
                    }
                    emit_branch(OP_GOTO, l_default);
                } else {
                    // Int switch via lookupswitch (sorted keys!)
                    emit_convert(sel, "I");
                    std::vector<std::pair<int32_t, int>> pairs;
                    for (size_t i = 0; i < s->switch_groups.size(); ++i) {
                        for (const auto& cl : s->switch_groups[i].case_labels) {
                            int32_t k = 0;
                            if (cl->const_val.kind == ConstValue::INT) k = int32_t(cl->const_val.i);
                            else k = int32_t(cl->int_val);
                            pairs.push_back({k, group_lbls[i]});
                        }
                    }
                    std::sort(pairs.begin(), pairs.end(), [](auto& a, auto& b) { return a.first < b.first; });
                    // Remove duplicate keys just in case
                    pairs.erase(std::unique(pairs.begin(), pairs.end(), [](auto& a, auto& b) { return a.first == b.first; }), pairs.end());

                    size_t op_pos = code_.size();
                    code_.u1(OP_LOOKUPSWITCH);
                    while (code_.size() % 4 != 0) code_.u1(0);
                    size_t def_pos = code_.size();
                    code_.u4(0);
                    labels_[l_default].patches.push_back({op_pos, def_pos, true});
                    code_.u4(uint32_t(pairs.size()));
                    for (const auto& pr : pairs) {
                        code_.u4(uint32_t(pr.first));
                        size_t off_pos = code_.size();
                        code_.u4(0);
                        labels_[pr.second].patches.push_back({op_pos, off_pos, true});
                    }
                }

                for (size_t i = 0; i < s->switch_groups.size(); ++i) {
                    bind(group_lbls[i]);
                    for (const auto& st : s->switch_groups[i].stmts) emit_stmt(st.get());
                }
                bind(l_end);
                loops_.pop_back();
                return;
            }
            case Stmt::Return: {
                if (s->expr) {
                    emit_expr(s->expr.get(), true);
                    emit_convert(s->expr->type_desc, ret_desc_);
                    if (!active_finallies_.empty()) {
                        int rv = alloc_local("", ret_desc_);
                        emit_store(ret_desc_, rv);
                        for (auto it = active_finallies_.rbegin(); it != active_finallies_.rend(); ++it) {
                            emit_stmt(*it);
                        }
                        emit_load(ret_desc_, rv);
                    }
                    emit_return_op(ret_desc_);
                } else {
                    for (auto it = active_finallies_.rbegin(); it != active_finallies_.rend(); ++it) {
                        emit_stmt(*it);
                    }
                    code_.u1(OP_RETURN);
                }
                return;
            }
            case Stmt::Throw:
                emit_expr(s->expr.get(), true);
                code_.u1(OP_ATHROW);
                return;
            case Stmt::Break: {
                for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
                    if (s->label.empty() || it->label == s->label) {
                        emit_branch(OP_GOTO, it->break_lbl);
                        return;
                    }
                }
                return;
            }
            case Stmt::Continue: {
                for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
                    if (it->cont_lbl >= 0 && (s->label.empty() || it->label == s->label)) {
                        emit_branch(OP_GOTO, it->cont_lbl);
                        return;
                    }
                }
                return;
            }
            case Stmt::Try: {
                push_scope();
                std::vector<int> res_slots;
                for (const auto& res : s->resources) {
                    emit_stmt(res.get());
                    if (res->kind == Stmt::VarDecl && !res->vars.empty()) {
                        if (const LocalSlot* ls = find_local(res->vars[0].name)) res_slots.push_back(ls->slot);
                    }
                }
                auto close_resources = [&]() {
                    for (auto it = res_slots.rbegin(); it != res_slots.rend(); ++it) {
                        int l_skip = new_label();
                        code_.u1(OP_ALOAD); code_.u1(uint8_t(*it));
                        emit_branch(OP_IFNULL, l_skip);
                        code_.u1(OP_ALOAD); code_.u1(uint8_t(*it));
                        code_.u1(OP_INVOKEINTERFACE);
                        code_.u2(cp_.iface_method_ref("java/lang/AutoCloseable", "close", "()V"));
                        code_.u1(1); code_.u1(0);
                        bind(l_skip);
                    }
                };

                if (s->else_stmt) active_finallies_.push_back(s->else_stmt.get());
                uint16_t try_start = uint16_t(code_.size());
                emit_stmt(s->then_stmt.get());
                close_resources();
                uint16_t try_end = uint16_t(code_.size());
                if (s->else_stmt) active_finallies_.pop_back();

                int l_end = new_label();
                if (s->else_stmt) emit_stmt(s->else_stmt.get());
                emit_branch(OP_GOTO, l_end);

                uint16_t catch_end_for_finally = try_end;
                for (const auto& cc : s->catches) {
                    uint16_t handler_pc = uint16_t(code_.size());
                    for (const auto& t : cc.types) {
                        uint16_t cidx = cp_.class_ref(descriptor_to_internal(t.resolved_desc));
                        if (try_start < try_end) exceptions_.push_back({try_start, try_end, handler_pc, cidx});
                    }
                    push_scope();
                    std::string ex_desc = (cc.types.size() == 1) ? cc.types[0].resolved_desc : "Ljava/lang/Throwable;";
                    int ex_slot = alloc_local(cc.var_name, ex_desc);
                    emit_store(ex_desc, ex_slot);
                    if (s->else_stmt) active_finallies_.push_back(s->else_stmt.get());
                    emit_stmt(cc.body.get());
                    if (s->else_stmt) active_finallies_.pop_back();
                    pop_scope();
                    catch_end_for_finally = uint16_t(code_.size());
                    if (s->else_stmt) emit_stmt(s->else_stmt.get());
                    emit_branch(OP_GOTO, l_end);
                }

                if (s->else_stmt && try_start < catch_end_for_finally) {
                    uint16_t fin_pc = uint16_t(code_.size());
                    exceptions_.push_back({try_start, catch_end_for_finally, fin_pc, 0});
                    int ex_slot = alloc_local("", "Ljava/lang/Throwable;");
                    emit_store("Ljava/lang/Throwable;", ex_slot);
                    emit_stmt(s->else_stmt.get());
                    emit_load("Ljava/lang/Throwable;", ex_slot);
                    code_.u1(OP_ATHROW);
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
                uint16_t start_pc = uint16_t(code_.size());
                emit_stmt(s->then_stmt.get());
                emit_load("Ljava/lang/Object;", lock_s);
                code_.u1(OP_MONITOREXIT);
                uint16_t end_pc = uint16_t(code_.size());
                int l_end = new_label();
                emit_branch(OP_GOTO, l_end);
                uint16_t h_pc = uint16_t(code_.size());
                if (start_pc < end_pc) exceptions_.push_back({start_pc, end_pc, h_pc, 0});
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
                    loops_.push_back({s->label, l_break, -1, nullptr});
                    emit_stmt(s->then_stmt.get());
                    bind(l_break);
                    loops_.pop_back();
                }
                return;
            }
        }
    }

    // Serialize Code attribute
    void finish_and_write_code_attr(ByteBuf& out, bool ensure_void_return) {
        if (ensure_void_return) {
            if (code_.size() == 0 || last_return_end_pc_ != code_.size()) {
                code_.u1(OP_RETURN);
            }
        }
        ByteBuf attr;
        attr.u2(64); // conservative safe max_stack (always valid in JVM/DEX!)
        attr.u2(uint16_t(std::max(max_locals_, next_local_)));
        attr.u4(uint32_t(code_.size()));
        attr.bytes(code_.data.data(), code_.data.size());
        attr.u2(uint16_t(exceptions_.size()));
        for (const auto& e : exceptions_) {
            attr.u2(e.start_pc); attr.u2(e.end_pc);
            attr.u2(e.handler_pc); attr.u2(e.catch_type_idx);
        }
        if (!lines_.empty()) {
            attr.u2(1); // LineNumberTable
            attr.u2(cp_.utf8("LineNumberTable"));
            attr.u4(uint32_t(2 + lines_.size() * 4));
            attr.u2(uint16_t(lines_.size()));
            for (const auto& ln : lines_) { attr.u2(ln.pc); attr.u2(ln.line); }
        } else {
            attr.u2(0);
        }

        out.u2(cp_.utf8("Code"));
        out.u4(uint32_t(attr.size()));
        out.bytes(attr.data.data(), attr.data.size());
    }

    ByteBuf& code() { return code_; }

private:
    ConstPool& cp_;
    const ClassDecl& cls_;
    const Classpath& classpath_;
    bool is_static_;
    std::string ret_desc_;
    ByteBuf code_;
    std::vector<Label> labels_;
    std::vector<ExEntry> exceptions_;
    std::vector<LineEntry> lines_;
    std::vector<std::vector<LocalSlot>> scopes_;
    std::vector<int> scope_local_marks_;
    std::vector<LoopTarget> loops_;
    std::vector<const Stmt*> active_finallies_;
    int next_local_ = 0;
    int max_locals_ = 0;
    size_t last_return_end_pc_ = size_t(-1);
};

} // namespace

bool emit_class_file(
    const ClassDecl& cls,
    const std::string& source_filename,
    const Classpath& cp,
    EmittedClass& out,
    Diagnostics& diag) {
    (void)diag;
    ConstPool pool;
    uint16_t this_idx = pool.class_ref(cls.internal_name);
    uint16_t super_idx = cls.super_internal.empty() ? 0 : pool.class_ref(cls.super_internal);

    std::vector<uint16_t> iface_idxs;
    for (const auto& inf : cls.iface_internals) iface_idxs.push_back(pool.class_ref(inf));

    // Collect fields
    ByteBuf fields_buf;
    uint16_t field_count = 0;
    auto write_field = [&](uint16_t flags, const std::string& name, const std::string& desc, const ConstValue* cv = nullptr) {
        ++field_count;
        fields_buf.u2(flags);
        fields_buf.u2(pool.utf8(name));
        fields_buf.u2(pool.utf8(desc));
        if (cv && cv->kind != ConstValue::NONE) {
            uint16_t cv_idx = 0;
            if (cv->kind == ConstValue::INT) cv_idx = pool.int_val(int32_t(cv->i));
            else if (cv->kind == ConstValue::LONG) cv_idx = pool.long_val(cv->i);
            else if (cv->kind == ConstValue::FLOAT) cv_idx = pool.float_val(float(cv->d));
            else if (cv->kind == ConstValue::DOUBLE) cv_idx = pool.double_val(cv->d);
            else if (cv->kind == ConstValue::STRING) cv_idx = pool.string_val(cv->s);
            if (cv_idx) {
                fields_buf.u2(1);
                fields_buf.u2(pool.utf8("ConstantValue"));
                fields_buf.u4(2);
                fields_buf.u2(cv_idx);
                return;
            }
        }
        fields_buf.u2(0);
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
    const ClassSummary* my_cs = cp.find_class(cls.internal_name);
    for (const auto& fd : cls.fields) {
        for (const auto& vd : fd.vars) {
            std::string fdesc = fd.type.resolved_desc;
            if (vd.extra_array_dims > 0) fdesc = std::string(vd.extra_array_dims, '[') + fdesc;
            const ConstValue* cv = nullptr;
            if (my_cs) {
                for (const auto& fs : my_cs->fields) {
                    if (fs.name == vd.name && fs.const_value.kind != ConstValue::NONE) { cv = &fs.const_value; break; }
                }
            }
            // Package-private fields avoid synthetic access$000 bridges for inner/anon/lambda classes
            uint16_t eff_flags = fd.access_flags & ~ACC_PRIVATE;
            write_field(eff_flags, vd.name, fdesc, cv);
        }
    }

    // Collect methods
    ByteBuf methods_buf;
    uint16_t method_count = 0;

    // Emit <clinit> if needed
    bool need_clinit = (cls.kind == ClassDecl::Enum);
    for (const auto& ib : cls.init_blocks) if (ib.is_static) need_clinit = true;
    for (const auto& fd : cls.fields) {
        if (fd.access_flags & ACC_STATIC) {
            for (const auto& vd : fd.vars) if (vd.init) need_clinit = true;
        }
    }
    if (need_clinit) {
        ++method_count;
        methods_buf.u2(ACC_STATIC);
        methods_buf.u2(pool.utf8("<clinit>"));
        methods_buf.u2(pool.utf8("()V"));
        methods_buf.u2(1); // Code attr
        MethodEmitter me(pool, cls, cp, true, "V");
        me.push_scope();
        if (cls.kind == ClassDecl::Enum) {
            std::string self_d = "L" + cls.internal_name + ";";
            int ord = 0;
            for (const auto& ec : cls.enum_constants) {
                me.code().u1(OP_NEW); me.code().u2(pool.class_ref(cls.internal_name));
                me.code().u1(OP_DUP);
                me.emit_ldc(pool.string_val(ec.name));
                me.emit_int_const(ord);
                std::string cdesc = "(Ljava/lang/String;I";
                for (const auto& a : ec.args) {
                    me.emit_expr(a.get(), true);
                    cdesc += a->type_desc;
                }
                cdesc += ")V";
                // Match actual constructor desc from cls.methods
                for (const auto& m : cls.methods) {
                    if (m.is_constructor && parse_method_param_descs(m.resolved_desc).size() == ec.args.size() + 2) {
                        cdesc = m.resolved_desc;
                        break;
                    }
                }
                me.code().u1(OP_INVOKESPECIAL);
                me.code().u2(pool.method_ref(cls.internal_name, "<init>", cdesc));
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
                if (!vd.init) continue;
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
        me.finish_and_write_code_attr(methods_buf, true);
    }

    // Enum values() and valueOf(String)
    if (cls.kind == ClassDecl::Enum) {
        std::string self_d = "L" + cls.internal_name + ";";
        // values()
        ++method_count;
        methods_buf.u2(ACC_PUBLIC | ACC_STATIC);
        methods_buf.u2(pool.utf8("values"));
        methods_buf.u2(pool.utf8("()[" + self_d));
        methods_buf.u2(1);
        {
            MethodEmitter me(pool, cls, cp, true, "[" + self_d);
            me.code().u1(OP_GETSTATIC); me.code().u2(pool.field_ref(cls.internal_name, "$VALUES", "[" + self_d));
            me.code().u1(OP_INVOKEVIRTUAL); me.code().u2(pool.method_ref("[" + self_d, "clone", "()Ljava/lang/Object;"));
            me.code().u1(OP_CHECKCAST); me.code().u2(pool.class_ref("[" + self_d));
            me.code().u1(OP_ARETURN);
            me.finish_and_write_code_attr(methods_buf, false);
        }
        // valueOf(String)
        ++method_count;
        methods_buf.u2(ACC_PUBLIC | ACC_STATIC);
        methods_buf.u2(pool.utf8("valueOf"));
        methods_buf.u2(pool.utf8("(Ljava/lang/String;)" + self_d));
        methods_buf.u2(1);
        {
            MethodEmitter me(pool, cls, cp, true, self_d);
            me.push_scope();
            int s0 = me.alloc_local("name", "Ljava/lang/String;");
            me.emit_ldc(pool.class_ref(cls.internal_name));
            me.emit_load("Ljava/lang/String;", s0);
            me.code().u1(OP_INVOKESTATIC);
            me.code().u2(pool.method_ref("java/lang/Enum", "valueOf", "(Ljava/lang/Class;Ljava/lang/String;)Ljava/lang/Enum;"));
            me.code().u1(OP_CHECKCAST); me.code().u2(pool.class_ref(cls.internal_name));
            me.code().u1(OP_ARETURN);
            me.pop_scope();
            me.finish_and_write_code_attr(methods_buf, false);
        }
    }

    // User-declared & synthesized methods
    for (const auto& md : cls.methods) {
        ++method_count;
        methods_buf.u2(md.access_flags);
        methods_buf.u2(pool.utf8(md.name));
        methods_buf.u2(pool.utf8(md.resolved_desc));

        if (!md.body) {
            methods_buf.u2(0);
            continue;
        }
        methods_buf.u2(1); // Code attr
        bool is_static = (md.access_flags & ACC_STATIC) != 0;
        std::string rdesc = md.return_type.resolved_desc.empty() ? "V" : md.return_type.resolved_desc;
        MethodEmitter me(pool, cls, cp, is_static, rdesc);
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

        for (const auto& p : md.params) {
            me.alloc_local(p.name, p.type.resolved_desc);
        }

        if (md.is_constructor) {
            // Store this$0 and captured locals BEFORE super() (matches javac!)
            if (outer_s >= 0) {
                me.code().u1(OP_ALOAD); me.code().u1(0);
                me.emit_load("L" + cls.outer_internal + ";", outer_s);
                me.code().u1(OP_PUTFIELD);
                me.code().u2(pool.field_ref(cls.internal_name, "this$0", "L" + cls.outer_internal + ";"));
            }
            for (const auto& cs : cap_slots) {
                me.code().u1(OP_ALOAD); me.code().u1(0);
                me.emit_load(cs.second.first, cs.second.second);
                me.code().u1(OP_PUTFIELD);
                me.code().u2(pool.field_ref(cls.internal_name, "val$" + cs.first, cs.second.first));
            }

            // Check if first statement is explicit super(...) or this(...)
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
                me.code().u1(OP_ALOAD); me.code().u1(0);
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
            // Instance field initializers & instance init blocks (unless delegated via this(...))
            if (!called_this) {
                for (const auto& fd : cls.fields) {
                    if (fd.access_flags & ACC_STATIC) continue;
                    for (const auto& vd : fd.vars) {
                        if (!vd.init) continue;
                        std::string fdesc = fd.type.resolved_desc;
                        if (vd.extra_array_dims > 0) fdesc = std::string(vd.extra_array_dims, '[') + fdesc;
                        me.code().u1(OP_ALOAD); me.code().u1(0);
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
        me.finish_and_write_code_attr(methods_buf, rdesc == "V");
    }

    // Class attributes: SourceFile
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

    // Assemble final .class file (major version 49 = Java 5, universally accepted by JVM -Xverify:all & Android d8 without StackMapTable)
    ByteBuf final_buf;
    final_buf.u4(0xCAFEBABEU);
    final_buf.u2(0);   // minor
    final_buf.u2(49);  // major (Java 5 bytecode verifier - zero StackMapTable overhead!)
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
