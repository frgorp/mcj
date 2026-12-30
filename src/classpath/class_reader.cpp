#include "classpath/class_reader.h"
#include <cstring>

namespace mcj {

namespace {

struct ByteReader {
    const uint8_t* data;
    size_t len;
    size_t pos = 0;
    bool ok = true;

    bool need(size_t n) {
        if (pos + n > len) { ok = false; return false; }
        return true;
    }
    uint8_t u1() {
        if (!need(1)) return 0;
        return data[pos++];
    }
    uint16_t u2() {
        if (!need(2)) return 0;
        uint16_t v = (uint16_t(data[pos]) << 8) | data[pos + 1];
        pos += 2;
        return v;
    }
    uint32_t u4() {
        if (!need(4)) return 0;
        uint32_t v = (uint32_t(data[pos]) << 24) | (uint32_t(data[pos + 1]) << 16) |
                     (uint32_t(data[pos + 2]) << 8) | data[pos + 3];
        pos += 4;
        return v;
    }
    uint64_t u8() {
        uint64_t hi = u4();
        uint64_t lo = u4();
        return (hi << 32) | lo;
    }
    void skip(size_t n) {
        if (!need(n)) return;
        pos += n;
    }
    std::string str(size_t n) {
        if (!need(n)) return {};
        std::string s(reinterpret_cast<const char*>(data + pos), n);
        pos += n;
        return s;
    }
};

bool parse_cp(ByteReader& r, std::vector<CpEntry>& cp) {
    uint16_t count = r.u2();
    if (!r.ok || count == 0) return false;
    cp.assign(count, CpEntry{});
    for (uint16_t i = 1; i < count; ++i) {
        uint8_t tag = r.u1();
        if (!r.ok) return false;
        cp[i].tag = tag;
        switch (tag) {
            case 1: { // Utf8
                uint16_t slen = r.u2();
                cp[i].utf8 = r.str(slen);
                break;
            }
            case 3: // Integer
                cp[i].int_val = static_cast<int32_t>(r.u4());
                break;
            case 4: { // Float
                uint32_t bits = r.u4();
                std::memcpy(&cp[i].float_val, &bits, 4);
                break;
            }
            case 5: // Long
                cp[i].long_val = static_cast<int64_t>(r.u8());
                ++i;
                break;
            case 6: { // Double
                uint64_t bits = r.u8();
                std::memcpy(&cp[i].double_val, &bits, 8);
                ++i;
                break;
            }
            case 7:  // Class
            case 8:  // String
            case 16: // MethodType
            case 19: // Module
            case 20: // Package
                cp[i].idx1 = r.u2();
                break;
            case 9:  // Fieldref
            case 10: // Methodref
            case 11: // InterfaceMethodref
            case 12: // NameAndType
            case 17: // Dynamic
            case 18: // InvokeDynamic
                cp[i].idx1 = r.u2();
                cp[i].idx2 = r.u2();
                break;
            case 15: // MethodHandle
                cp[i].ref_kind = r.u1();
                cp[i].idx1 = r.u2();
                break;
            default:
                return false;
        }
    }
    return r.ok;
}

std::string get_utf8(const std::vector<CpEntry>& cp, uint16_t idx) {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == 1) return cp[idx].utf8;
    return {};
}

std::string get_class_name(const std::vector<CpEntry>& cp, uint16_t idx) {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == 7) return get_utf8(cp, cp[idx].idx1);
    return {};
}

ConstValue get_const_val(const std::vector<CpEntry>& cp, uint16_t idx) {
    ConstValue cv;
    if (idx == 0 || idx >= cp.size()) return cv;
    const auto& e = cp[idx];
    switch (e.tag) {
        case 3: cv.kind = ConstValue::INT; cv.i = e.int_val; break;
        case 5: cv.kind = ConstValue::LONG; cv.i = e.long_val; break;
        case 4: cv.kind = ConstValue::FLOAT; cv.d = e.float_val; break;
        case 6: cv.kind = ConstValue::DOUBLE; cv.d = e.double_val; break;
        case 8: cv.kind = ConstValue::STRING; cv.s = get_utf8(cp, e.idx1); break;
        default: break;
    }
    return cv;
}

bool parse_anno_value(ByteReader& r, const std::vector<CpEntry>& cp, ParsedAnnoValue& out);

bool parse_annotation(ByteReader& r, const std::vector<CpEntry>& cp, uint8_t vis, ParsedAnnotation& out) {
    out.type_desc = get_utf8(cp, r.u2());
    out.visibility = vis;
    uint16_t num_pairs = r.u2();
    out.elements.reserve(num_pairs);
    for (uint16_t i = 0; i < num_pairs && r.ok; ++i) {
        std::string name = get_utf8(cp, r.u2());
        ParsedAnnoValue val;
        if (!parse_anno_value(r, cp, val)) return false;
        out.elements.push_back({std::move(name), std::move(val)});
    }
    return r.ok && !out.type_desc.empty();
}

bool parse_anno_value(ByteReader& r, const std::vector<CpEntry>& cp, ParsedAnnoValue& out) {
    uint8_t tag = r.u1();
    if (!r.ok) return false;
    switch (tag) {
        case 'B': case 'C': case 'S': case 'I': case 'Z': {
            uint16_t ci = r.u2();
            int64_t v = (ci < cp.size()) ? cp[ci].int_val : 0;
            if (tag == 'B') out.kind = ParsedAnnoValue::BYTE;
            else if (tag == 'C') out.kind = ParsedAnnoValue::CHAR;
            else if (tag == 'S') out.kind = ParsedAnnoValue::SHORT;
            else if (tag == 'Z') out.kind = ParsedAnnoValue::BOOLEAN;
            else out.kind = ParsedAnnoValue::INT;
            out.i = v;
            return r.ok;
        }
        case 'J': {
            uint16_t ci = r.u2();
            out.kind = ParsedAnnoValue::LONG;
            out.i = (ci < cp.size()) ? cp[ci].long_val : 0;
            return r.ok;
        }
        case 'F': {
            uint16_t ci = r.u2();
            out.kind = ParsedAnnoValue::FLOAT;
            out.d = (ci < cp.size()) ? cp[ci].float_val : 0.0;
            return r.ok;
        }
        case 'D': {
            uint16_t ci = r.u2();
            out.kind = ParsedAnnoValue::DOUBLE;
            out.d = (ci < cp.size()) ? cp[ci].double_val : 0.0;
            return r.ok;
        }
        case 's': {
            out.kind = ParsedAnnoValue::STRING;
            out.s1 = get_utf8(cp, r.u2());
            return r.ok;
        }
        case 'c': {
            out.kind = ParsedAnnoValue::CLASS;
            out.s1 = get_utf8(cp, r.u2());
            return r.ok;
        }
        case 'e': {
            out.kind = ParsedAnnoValue::ENUM;
            out.s1 = get_utf8(cp, r.u2());
            out.s2 = get_utf8(cp, r.u2());
            return r.ok;
        }
        case '@': {
            out.kind = ParsedAnnoValue::ANNOTATION;
            ParsedAnnotation sub;
            if (!parse_annotation(r, cp, 1, sub)) return false;
            out.nested.push_back(std::move(sub));
            return true;
        }
        case '[': {
            out.kind = ParsedAnnoValue::ARRAY;
            uint16_t cnt = r.u2();
            out.array.reserve(cnt);
            for (uint16_t i = 0; i < cnt && r.ok; ++i) {
                ParsedAnnoValue el;
                if (!parse_anno_value(r, cp, el)) return false;
                out.array.push_back(std::move(el));
            }
            return r.ok;
        }
        default:
            r.ok = false;
            return false;
    }
}

void parse_annotations_attr(ByteReader& r, size_t end_a, const std::vector<CpEntry>& cp,
                            uint8_t vis, std::vector<ParsedAnnotation>& out) {
    uint16_t num = r.u2();
    for (uint16_t i = 0; i < num && r.pos < end_a && r.ok; ++i) {
        ParsedAnnotation pa;
        if (parse_annotation(r, cp, vis, pa)) {
            out.push_back(std::move(pa));
        }
    }
    r.pos = end_a;
    r.ok = true;
}

void parse_param_annotations_attr(ByteReader& r, size_t end_a, const std::vector<CpEntry>& cp,
                                  uint8_t vis, std::vector<std::vector<ParsedAnnotation>>& out) {
    uint8_t np = r.u1();
    if (out.size() < np) out.resize(np);
    for (uint8_t p = 0; p < np && r.pos < end_a && r.ok; ++p) {
        uint16_t num = r.u2();
        for (uint16_t i = 0; i < num && r.pos < end_a && r.ok; ++i) {
            ParsedAnnotation pa;
            if (parse_annotation(r, cp, vis, pa)) {
                out[p].push_back(std::move(pa));
            }
        }
    }
    r.pos = end_a;
    r.ok = true;
}

} // namespace

std::string ParsedClass::cp_utf8(uint16_t idx) const {
    return get_utf8(cp, idx);
}

std::string ParsedClass::cp_class(uint16_t idx) const {
    return get_class_name(cp, idx);
}

void ParsedClass::cp_member(uint16_t idx, std::string& owner, std::string& name, std::string& desc) const {
    if (idx == 0 || idx >= cp.size()) return;
    const auto& m = cp[idx];
    owner = cp_class(m.idx1);
    if (m.idx2 > 0 && m.idx2 < cp.size()) {
        const auto& nt = cp[m.idx2];
        name = cp_utf8(nt.idx1);
        desc = cp_utf8(nt.idx2);
    }
}

bool parse_class_summary(const uint8_t* data, size_t len, ClassSummary& out) {
    ByteReader r{data, len};
    if (r.u4() != 0xCAFEBABEU) return false;
    r.u2(); // minor
    r.u2(); // major

    std::vector<CpEntry> cp;
    if (!parse_cp(r, cp)) return false;

    out.access_flags = r.u2();
    out.name = get_class_name(cp, r.u2());
    uint16_t super_idx = r.u2();
    out.super_name = super_idx ? get_class_name(cp, super_idx) : "";

    uint16_t iface_count = r.u2();
    out.interfaces.reserve(iface_count);
    for (uint16_t i = 0; i < iface_count; ++i) {
        out.interfaces.push_back(get_class_name(cp, r.u2()));
    }

    uint16_t field_count = r.u2();
    out.fields.reserve(field_count);
    for (uint16_t i = 0; i < field_count; ++i) {
        FieldSummary f;
        f.access_flags = r.u2();
        f.name = get_utf8(cp, r.u2());
        f.descriptor = get_utf8(cp, r.u2());
        uint16_t attr_count = r.u2();
        for (uint16_t a = 0; a < attr_count; ++a) {
            std::string aname = get_utf8(cp, r.u2());
            uint32_t alen = r.u4();
            if (aname == "ConstantValue" && alen == 2) {
                f.const_value = get_const_val(cp, r.u2());
            } else {
                r.skip(alen);
            }
        }
        out.fields.push_back(std::move(f));
    }

    uint16_t method_count = r.u2();
    out.methods.reserve(method_count);
    for (uint16_t i = 0; i < method_count; ++i) {
        MethodSummary m;
        m.access_flags = r.u2();
        m.name = get_utf8(cp, r.u2());
        m.descriptor = get_utf8(cp, r.u2());
        uint16_t attr_count = r.u2();
        for (uint16_t a = 0; a < attr_count; ++a) {
            r.u2(); // attr name
            uint32_t alen = r.u4();
            r.skip(alen);
        }
        out.methods.push_back(std::move(m));
    }

    uint16_t class_attrs = r.u2();
    for (uint16_t a = 0; a < class_attrs; ++a) {
        std::string aname = get_utf8(cp, r.u2());
        uint32_t alen = r.u4();
        if (aname == "InnerClasses" && alen >= 2) {
            size_t end_a = r.pos + alen;
            uint16_t n = r.u2();
            for (uint16_t k = 0; k < n; ++k) {
                uint16_t inner_idx = r.u2();
                uint16_t outer_idx = r.u2();
                r.u2(); // inner name
                r.u2(); // inner access
                if (outer_idx && get_class_name(cp, outer_idx) == out.name) {
                    out.inner_classes.push_back(get_class_name(cp, inner_idx));
                }
            }
            r.pos = end_a;
        } else {
            r.skip(alen);
        }
    }

    return r.ok && !out.name.empty();
}

bool parse_class_full(const uint8_t* data, size_t len, ParsedClass& out) {
    ByteReader r{data, len};
    if (r.u4() != 0xCAFEBABEU) return false;
    out.minor_version = r.u2();
    out.major_version = r.u2();

    if (!parse_cp(r, out.cp)) return false;

    out.access_flags = r.u2();
    out.name = out.cp_class(r.u2());
    uint16_t super_idx = r.u2();
    out.super_name = super_idx ? out.cp_class(super_idx) : "";

    uint16_t iface_count = r.u2();
    out.interfaces.reserve(iface_count);
    for (uint16_t i = 0; i < iface_count; ++i) {
        out.interfaces.push_back(out.cp_class(r.u2()));
    }

    uint16_t field_count = r.u2();
    out.fields.reserve(field_count);
    for (uint16_t i = 0; i < field_count; ++i) {
        ParsedField f;
        f.access_flags = r.u2();
        f.name = out.cp_utf8(r.u2());
        f.descriptor = out.cp_utf8(r.u2());
        uint16_t attr_count = r.u2();
        for (uint16_t a = 0; a < attr_count; ++a) {
            std::string aname = out.cp_utf8(r.u2());
            uint32_t alen = r.u4();
            size_t end_a = r.pos + alen;
            if (aname == "ConstantValue" && alen == 2) {
                f.const_value = get_const_val(out.cp, r.u2());
            } else if (aname == "RuntimeVisibleAnnotations") {
                parse_annotations_attr(r, end_a, out.cp, 1, f.annotations);
            } else if (aname == "RuntimeInvisibleAnnotations") {
                parse_annotations_attr(r, end_a, out.cp, 0, f.annotations);
            } else {
                r.skip(alen);
            }
        }
        out.fields.push_back(std::move(f));
    }

    uint16_t method_count = r.u2();
    out.methods.reserve(method_count);
    for (uint16_t i = 0; i < method_count; ++i) {
        ParsedMethod m;
        m.access_flags = r.u2();
        m.name = out.cp_utf8(r.u2());
        m.descriptor = out.cp_utf8(r.u2());
        uint16_t attr_count = r.u2();
        for (uint16_t a = 0; a < attr_count; ++a) {
            std::string aname = out.cp_utf8(r.u2());
            uint32_t alen = r.u4();
            if (aname == "Code") {
                size_t end_a = r.pos + alen;
                m.has_code = true;
                m.code.max_stack = r.u2();
                m.code.max_locals = r.u2();
                uint32_t code_len = r.u4();
                if (r.need(code_len)) {
                    m.code.bytecode.assign(r.data + r.pos, r.data + r.pos + code_len);
                    r.pos += code_len;
                }
                uint16_t exc_len = r.u2();
                m.code.exceptions.reserve(exc_len);
                for (uint16_t e = 0; e < exc_len; ++e) {
                    ExceptionHandler eh;
                    eh.start_pc = r.u2();
                    eh.end_pc = r.u2();
                    eh.handler_pc = r.u2();
                    eh.catch_type_idx = r.u2();
                    if (eh.catch_type_idx) eh.catch_type = out.cp_class(eh.catch_type_idx);
                    m.code.exceptions.push_back(std::move(eh));
                }
                r.pos = end_a;
            } else if (aname == "RuntimeVisibleAnnotations") {
                parse_annotations_attr(r, r.pos + alen, out.cp, 1, m.annotations);
            } else if (aname == "RuntimeInvisibleAnnotations") {
                parse_annotations_attr(r, r.pos + alen, out.cp, 0, m.annotations);
            } else if (aname == "RuntimeVisibleParameterAnnotations") {
                parse_param_annotations_attr(r, r.pos + alen, out.cp, 1, m.param_annotations);
            } else if (aname == "RuntimeInvisibleParameterAnnotations") {
                parse_param_annotations_attr(r, r.pos + alen, out.cp, 0, m.param_annotations);
            } else {
                r.skip(alen);
            }
        }
        out.methods.push_back(std::move(m));
    }

    uint16_t class_attrs = r.u2();
    for (uint16_t a = 0; a < class_attrs; ++a) {
        std::string aname = out.cp_utf8(r.u2());
        uint32_t alen = r.u4();
        if (aname == "SourceFile" && alen == 2) {
            out.source_file = out.cp_utf8(r.u2());
        } else if (aname == "BootstrapMethods") {
            size_t end_a = r.pos + alen;
            uint16_t num = r.u2();
            out.bootstrap_methods.reserve(num);
            for (uint16_t b = 0; b < num; ++b) {
                BootstrapMethodInfo bm;
                bm.method_ref_idx = r.u2();
                uint16_t nargs = r.u2();
                bm.args.resize(nargs);
                for (uint16_t k = 0; k < nargs; ++k) bm.args[k] = r.u2();
                if (bm.method_ref_idx < out.cp.size() && out.cp[bm.method_ref_idx].tag == 15) {
                    bm.ref_kind = out.cp[bm.method_ref_idx].ref_kind;
                    out.cp_member(out.cp[bm.method_ref_idx].idx1, bm.owner, bm.name, bm.desc);
                }
                out.bootstrap_methods.push_back(std::move(bm));
            }
            r.pos = end_a;
        } else if (aname == "RuntimeVisibleAnnotations") {
            parse_annotations_attr(r, r.pos + alen, out.cp, 1, out.annotations);
        } else if (aname == "RuntimeInvisibleAnnotations") {
            parse_annotations_attr(r, r.pos + alen, out.cp, 0, out.annotations);
        } else {
            r.skip(alen);
        }
    }

    return r.ok && !out.name.empty();
}

} // namespace mcj
