#include "classpath/class_reader.h"
#include <cstring>

namespace mcj {

namespace {

struct ByteReader {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;
    bool ok = true;

    bool need(size_t n) {
        if (!ok || n > len - pos) { ok = false; return false; }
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
    // Slice an attribute payload into an isolated sub-reader and advance outer cursor past it.
    bool slice(size_t n, ByteReader& sub) {
        if (!need(n)) {
            sub = ByteReader{};
            sub.ok = false;
            return false;
        }
        sub = ByteReader{data + pos, n, 0, true};
        pos += n;
        return true;
    }
};

bool parse_cp(ByteReader& r, std::vector<CpEntry>& cp) {
    uint16_t count = r.u2();
    if (!r.ok || count == 0) return false;
    cp.assign(count, CpEntry{});
    for (uint32_t i = 1; i < count; ++i) {
        uint8_t tag = r.u1();
        if (!r.ok) return false;
        cp[i].tag = tag;
        switch (tag) {
            case CP_UTF8: {
                uint16_t slen = r.u2();
                cp[i].utf8 = r.str(slen);
                break;
            }
            case CP_INTEGER:
                cp[i].int_val = static_cast<int32_t>(r.u4());
                break;
            case CP_FLOAT: {
                uint32_t bits = r.u4();
                cp[i].raw_bits = bits;
                std::memcpy(&cp[i].float_val, &bits, 4);
                break;
            }
            case CP_LONG:
                if (i + 1 >= count) return false;
                cp[i].long_val = static_cast<int64_t>(r.u8());
                ++i;
                break;
            case CP_DOUBLE: {
                if (i + 1 >= count) return false;
                uint64_t bits = r.u8();
                cp[i].raw_bits = bits;
                std::memcpy(&cp[i].double_val, &bits, 8);
                ++i;
                break;
            }
            case CP_CLASS:
            case CP_STRING:
            case CP_METHOD_TYPE:
            case CP_MODULE:
            case CP_PACKAGE:
                cp[i].idx1 = r.u2();
                break;
            case CP_FIELDREF:
            case CP_METHODREF:
            case CP_INTERFACE_METHODREF:
            case CP_NAME_AND_TYPE:
            case CP_DYNAMIC:
            case CP_INVOKE_DYNAMIC:
                cp[i].idx1 = r.u2();
                cp[i].idx2 = r.u2();
                break;
            case CP_METHOD_HANDLE:
                cp[i].ref_kind = r.u1();
                cp[i].idx1 = r.u2();
                if (cp[i].ref_kind < REF_GET_FIELD || cp[i].ref_kind > REF_INVOKE_INTERFACE) {
                    return false;
                }
                break;
            default:
                return false;
        }
    }
    return r.ok;
}

std::string get_utf8(const std::vector<CpEntry>& cp, uint16_t idx) {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == CP_UTF8) return cp[idx].utf8;
    return {};
}

std::string get_class_name(const std::vector<CpEntry>& cp, uint16_t idx) {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == CP_CLASS) return get_utf8(cp, cp[idx].idx1);
    return {};
}

ConstValue get_const_val(const std::vector<CpEntry>& cp, uint16_t idx) {
    ConstValue cv;
    if (idx == 0 || idx >= cp.size()) return cv;
    const auto& e = cp[idx];
    switch (e.tag) {
        case CP_INTEGER:
            cv.kind = ConstValue::INT;
            cv.i = e.int_val;
            break;
        case CP_LONG:
            cv.kind = ConstValue::LONG;
            cv.i = e.long_val;
            break;
        case CP_FLOAT:
            cv.kind = ConstValue::FLOAT;
            cv.d = e.float_val;
            cv.raw_bits = e.raw_bits;
            break;
        case CP_DOUBLE:
            cv.kind = ConstValue::DOUBLE;
            cv.d = e.double_val;
            cv.raw_bits = e.raw_bits;
            break;
        case CP_STRING:
            cv.kind = ConstValue::STRING;
            cv.s = get_utf8(cp, e.idx1);
            break;
        default:
            break;
    }
    return cv;
}

bool parse_anno_value(ByteReader& r, const std::vector<CpEntry>& cp, ParsedAnnoValue& out);

bool parse_annotation(ByteReader& r, const std::vector<CpEntry>& cp, uint8_t vis, ParsedAnnotation& out) {
    out.type_desc = get_utf8(cp, r.u2());
    out.visibility = vis;
    uint16_t num_pairs = r.u2();
    out.elements.reserve(num_pairs);
    for (uint32_t i = 0; i < num_pairs && r.ok; ++i) {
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
            int64_t v = (ci > 0 && ci < cp.size() && cp[ci].tag == CP_INTEGER) ? cp[ci].int_val : 0;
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
            out.i = (ci > 0 && ci < cp.size() && cp[ci].tag == CP_LONG) ? cp[ci].long_val : 0;
            return r.ok;
        }
        case 'F': {
            uint16_t ci = r.u2();
            out.kind = ParsedAnnoValue::FLOAT;
            out.d = (ci > 0 && ci < cp.size() && cp[ci].tag == CP_FLOAT) ? cp[ci].float_val : 0.0;
            return r.ok;
        }
        case 'D': {
            uint16_t ci = r.u2();
            out.kind = ParsedAnnoValue::DOUBLE;
            out.d = (ci > 0 && ci < cp.size() && cp[ci].tag == CP_DOUBLE) ? cp[ci].double_val : 0.0;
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
            for (uint32_t i = 0; i < cnt && r.ok; ++i) {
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

void parse_annotations_attr(ByteReader sub, const std::vector<CpEntry>& cp,
                            uint8_t vis, std::vector<ParsedAnnotation>& out) {
    uint16_t num = sub.u2();
    for (uint32_t i = 0; i < num && sub.ok; ++i) {
        ParsedAnnotation pa;
        if (parse_annotation(sub, cp, vis, pa)) {
            out.push_back(std::move(pa));
        } else {
            break;
        }
    }
}

void parse_param_annotations_attr(ByteReader sub, const std::vector<CpEntry>& cp,
                                  uint8_t vis, std::vector<std::vector<ParsedAnnotation>>& out) {
    uint8_t np = sub.u1();
    if (!sub.ok) return;
    if (out.size() < np) out.resize(np);
    for (uint32_t p = 0; p < np && sub.ok; ++p) {
        uint16_t num = sub.u2();
        for (uint32_t i = 0; i < num && sub.ok; ++i) {
            ParsedAnnotation pa;
            if (parse_annotation(sub, cp, vis, pa)) {
                out[p].push_back(std::move(pa));
            } else {
                return;
            }
        }
    }
}

} // namespace

int ParsedCode::line_for_pc(size_t pc) const {
    int best_line = -1;
    uint32_t best_pc = 0;
    bool found = false;
    for (const auto& entry : line_numbers) {
        if (entry.start_pc <= pc) {
            if (!found || entry.start_pc >= best_pc) {
                best_pc = entry.start_pc;
                best_line = entry.line_number;
                found = true;
            }
        }
    }
    return best_line;
}

std::string ParsedClass::cp_utf8(uint16_t idx) const {
    return get_utf8(cp, idx);
}

std::string ParsedClass::cp_class(uint16_t idx) const {
    return get_class_name(cp, idx);
}

std::string ParsedClass::cp_string(uint16_t idx) const {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == CP_STRING) return cp_utf8(cp[idx].idx1);
    return {};
}

void ParsedClass::cp_name_and_type(uint16_t idx, std::string& name, std::string& desc) const {
    name.clear();
    desc.clear();
    if (idx == 0 || idx >= cp.size() || cp[idx].tag != CP_NAME_AND_TYPE) return;
    name = cp_utf8(cp[idx].idx1);
    desc = cp_utf8(cp[idx].idx2);
}

void ParsedClass::cp_member(uint16_t idx, std::string& owner, std::string& name, std::string& desc) const {
    owner.clear();
    name.clear();
    desc.clear();
    if (idx == 0 || idx >= cp.size()) return;
    const auto& m = cp[idx];
    if (m.tag != CP_FIELDREF && m.tag != CP_METHODREF && m.tag != CP_INTERFACE_METHODREF) return;
    owner = cp_class(m.idx1);
    cp_name_and_type(m.idx2, name, desc);
}

CpMemberRef ParsedClass::cp_member_ref(uint16_t idx) const {
    CpMemberRef out;
    if (idx == 0 || idx >= cp.size()) return out;
    const auto& m = cp[idx];
    if (m.tag != CP_FIELDREF && m.tag != CP_METHODREF && m.tag != CP_INTERFACE_METHODREF) return out;
    out.tag = m.tag;
    out.owner = cp_class(m.idx1);
    cp_name_and_type(m.idx2, out.name, out.desc);
    return out;
}

CpMethodHandle ParsedClass::cp_method_handle(uint16_t idx) const {
    CpMethodHandle out;
    if (idx == 0 || idx >= cp.size() || cp[idx].tag != CP_METHOD_HANDLE) return out;
    out.ref_kind = cp[idx].ref_kind;
    out.ref_index = cp[idx].idx1;
    CpMemberRef mr = cp_member_ref(out.ref_index);
    out.ref_tag = mr.tag;
    out.owner = std::move(mr.owner);
    out.name = std::move(mr.name);
    out.desc = std::move(mr.desc);
    return out;
}

std::string ParsedClass::cp_method_type(uint16_t idx) const {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == CP_METHOD_TYPE) return cp_utf8(cp[idx].idx1);
    return {};
}

CpDynamicInfo ParsedClass::cp_dynamic(uint16_t idx) const {
    CpDynamicInfo out;
    if (idx == 0 || idx >= cp.size() || cp[idx].tag != CP_DYNAMIC) return out;
    out.bsm_attr_idx = cp[idx].idx1;
    cp_name_and_type(cp[idx].idx2, out.name, out.desc);
    return out;
}

CpDynamicInfo ParsedClass::cp_invoke_dynamic(uint16_t idx) const {
    CpDynamicInfo out;
    if (idx == 0 || idx >= cp.size() || cp[idx].tag != CP_INVOKE_DYNAMIC) return out;
    out.bsm_attr_idx = cp[idx].idx1;
    cp_name_and_type(cp[idx].idx2, out.name, out.desc);
    return out;
}

std::string ParsedClass::cp_module(uint16_t idx) const {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == CP_MODULE) return cp_utf8(cp[idx].idx1);
    return {};
}

std::string ParsedClass::cp_package(uint16_t idx) const {
    if (idx > 0 && idx < cp.size() && cp[idx].tag == CP_PACKAGE) return cp_utf8(cp[idx].idx1);
    return {};
}

bool ParsedClass::cp_is_interface_member(uint16_t idx) const {
    return idx > 0 && idx < cp.size() && cp[idx].tag == CP_INTERFACE_METHODREF;
}

std::vector<uint16_t> mutf8_to_utf16(std::string_view mutf8) {
    std::vector<uint16_t> out;
    out.reserve(mutf8.size());
    auto is_cont = [](uint8_t b) { return (b & 0xC0U) == 0x80U; };
    size_t i = 0;
    const size_t n = mutf8.size();
    while (i < n) {
        uint8_t b0 = static_cast<uint8_t>(mutf8[i]);
        if ((b0 & 0x80U) == 0) {
            out.push_back(b0);
            ++i;
        } else if ((b0 & 0xE0U) == 0xC0U && i + 1 < n &&
                   is_cont(static_cast<uint8_t>(mutf8[i + 1]))) {
            uint8_t b1 = static_cast<uint8_t>(mutf8[i + 1]);
            out.push_back(uint16_t(((b0 & 0x1FU) << 6) | (b1 & 0x3FU)));
            i += 2;
        } else if ((b0 & 0xF0U) == 0xE0U && i + 2 < n &&
                   is_cont(static_cast<uint8_t>(mutf8[i + 1])) &&
                   is_cont(static_cast<uint8_t>(mutf8[i + 2]))) {
            uint8_t b1 = static_cast<uint8_t>(mutf8[i + 1]);
            uint8_t b2 = static_cast<uint8_t>(mutf8[i + 2]);
            out.push_back(uint16_t(((b0 & 0x0FU) << 12) | ((b1 & 0x3FU) << 6) | (b2 & 0x3FU)));
            i += 3;
        } else if ((b0 & 0xF8U) == 0xF0U && i + 3 < n &&
                   is_cont(static_cast<uint8_t>(mutf8[i + 1])) &&
                   is_cont(static_cast<uint8_t>(mutf8[i + 2])) &&
                   is_cont(static_cast<uint8_t>(mutf8[i + 3]))) {
            // Standard 4-byte UTF-8 fallback (emit UTF-16 surrogate pair)
            uint8_t b1 = static_cast<uint8_t>(mutf8[i + 1]);
            uint8_t b2 = static_cast<uint8_t>(mutf8[i + 2]);
            uint8_t b3 = static_cast<uint8_t>(mutf8[i + 3]);
            uint32_t cp = ((uint32_t(b0 & 0x07U) << 18) | (uint32_t(b1 & 0x3FU) << 12) |
                           (uint32_t(b2 & 0x3FU) << 6) | uint32_t(b3 & 0x3FU));
            if (cp >= 0x10000U && cp <= 0x10FFFFU) {
                cp -= 0x10000U;
                out.push_back(uint16_t(0xD800U + (cp >> 10)));
                out.push_back(uint16_t(0xDC00U + (cp & 0x3FFU)));
            } else {
                out.push_back(0xFFFDU);
            }
            i += 4;
        } else {
            out.push_back(0xFFFDU);
            ++i;
        }
    }
    return out;
}

bool parse_class_summary(const uint8_t* data, size_t len, ClassSummary& out) {
    out = ClassSummary{};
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
    for (uint32_t i = 0; i < iface_count && r.ok; ++i) {
        out.interfaces.push_back(get_class_name(cp, r.u2()));
    }

    uint16_t field_count = r.u2();
    out.fields.reserve(field_count);
    for (uint32_t i = 0; i < field_count && r.ok; ++i) {
        FieldSummary f;
        f.access_flags = r.u2();
        f.name = get_utf8(cp, r.u2());
        f.descriptor = get_utf8(cp, r.u2());
        uint16_t attr_count = r.u2();
        for (uint32_t a = 0; a < attr_count && r.ok; ++a) {
            std::string aname = get_utf8(cp, r.u2());
            uint32_t alen = r.u4();
            ByteReader sub;
            if (!r.slice(alen, sub)) return false;
            if (aname == "ConstantValue" && alen == 2) {
                f.const_value = get_const_val(cp, sub.u2());
            } else if (aname == "Synthetic") {
                f.access_flags |= ACC_SYNTHETIC;
            }
        }
        out.fields.push_back(std::move(f));
    }

    uint16_t method_count = r.u2();
    out.methods.reserve(method_count);
    for (uint32_t i = 0; i < method_count && r.ok; ++i) {
        MethodSummary m;
        m.access_flags = r.u2();
        m.name = get_utf8(cp, r.u2());
        m.descriptor = get_utf8(cp, r.u2());
        uint16_t attr_count = r.u2();
        for (uint32_t a = 0; a < attr_count && r.ok; ++a) {
            std::string aname = get_utf8(cp, r.u2());
            uint32_t alen = r.u4();
            r.skip(alen);
            if (aname == "Synthetic") m.access_flags |= ACC_SYNTHETIC;
        }
        out.methods.push_back(std::move(m));
    }

    uint16_t class_attrs = r.u2();
    for (uint32_t a = 0; a < class_attrs && r.ok; ++a) {
        std::string aname = get_utf8(cp, r.u2());
        uint32_t alen = r.u4();
        ByteReader sub;
        if (!r.slice(alen, sub)) return false;
        if (aname == "InnerClasses" && alen >= 2) {
            uint16_t n = sub.u2();
            for (uint32_t k = 0; k < n && sub.ok; ++k) {
                uint16_t inner_idx = sub.u2();
                uint16_t outer_idx = sub.u2();
                sub.u2(); // inner name
                sub.u2(); // inner access
                if (outer_idx && get_class_name(cp, outer_idx) == out.name) {
                    out.inner_classes.push_back(get_class_name(cp, inner_idx));
                }
            }
        } else if (aname == "Synthetic") {
            out.access_flags |= ACC_SYNTHETIC;
        }
    }

    return r.ok && !out.name.empty();
}

bool parse_class_full(const uint8_t* data, size_t len, ParsedClass& out) {
    out = ParsedClass{};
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
    for (uint32_t i = 0; i < iface_count && r.ok; ++i) {
        out.interfaces.push_back(out.cp_class(r.u2()));
    }

    uint16_t field_count = r.u2();
    out.fields.reserve(field_count);
    for (uint32_t i = 0; i < field_count && r.ok; ++i) {
        ParsedField f;
        f.access_flags = r.u2();
        f.name = out.cp_utf8(r.u2());
        f.descriptor = out.cp_utf8(r.u2());
        uint16_t attr_count = r.u2();
        for (uint32_t a = 0; a < attr_count && r.ok; ++a) {
            std::string aname = out.cp_utf8(r.u2());
            uint32_t alen = r.u4();
            ByteReader sub;
            if (!r.slice(alen, sub)) return false;
            if (aname == "ConstantValue" && alen == 2) {
                f.const_value = get_const_val(out.cp, sub.u2());
            } else if (aname == "Signature" && alen == 2) {
                f.signature = out.cp_utf8(sub.u2());
            } else if (aname == "RuntimeVisibleAnnotations") {
                parse_annotations_attr(sub, out.cp, 1, f.annotations);
            } else if (aname == "RuntimeInvisibleAnnotations") {
                parse_annotations_attr(sub, out.cp, 0, f.annotations);
            } else if (aname == "Synthetic") {
                f.access_flags |= ACC_SYNTHETIC;
            }
        }
        out.fields.push_back(std::move(f));
    }

    uint16_t method_count = r.u2();
    out.methods.reserve(method_count);
    for (uint32_t i = 0; i < method_count && r.ok; ++i) {
        ParsedMethod m;
        m.access_flags = r.u2();
        m.name = out.cp_utf8(r.u2());
        m.descriptor = out.cp_utf8(r.u2());
        uint16_t attr_count = r.u2();
        for (uint32_t a = 0; a < attr_count && r.ok; ++a) {
            std::string aname = out.cp_utf8(r.u2());
            uint32_t alen = r.u4();
            ByteReader sub;
            if (!r.slice(alen, sub)) return false;
            if (aname == "Code") {
                m.has_code = true;
                m.code.max_stack = sub.u2();
                m.code.max_locals = sub.u2();
                uint32_t code_len = sub.u4();
                if (!sub.need(code_len)) return false;
                m.code.bytecode.assign(sub.data + sub.pos, sub.data + sub.pos + code_len);
                sub.pos += code_len;

                uint16_t exc_len = sub.u2();
                m.code.exceptions.reserve(exc_len);
                for (uint32_t e = 0; e < exc_len && sub.ok; ++e) {
                    ExceptionHandler eh;
                    eh.start_pc = sub.u2();
                    eh.end_pc = sub.u2();
                    eh.handler_pc = sub.u2();
                    eh.catch_type_idx = sub.u2();
                    if (eh.catch_type_idx) eh.catch_type = out.cp_class(eh.catch_type_idx);
                    m.code.exceptions.push_back(std::move(eh));
                }

                // Parse Code sub-attributes (LineNumberTable, etc.)
                uint16_t code_attrs = sub.u2();
                for (uint32_t ca = 0; ca < code_attrs && sub.ok; ++ca) {
                    std::string cname = out.cp_utf8(sub.u2());
                    uint32_t clen = sub.u4();
                    ByteReader csub;
                    if (!sub.slice(clen, csub)) break;
                    if (cname == "LineNumberTable") {
                        uint16_t ln_count = csub.u2();
                        m.code.line_numbers.reserve(m.code.line_numbers.size() + ln_count);
                        for (uint32_t ln = 0; ln < ln_count && csub.ok; ++ln) {
                            LineNumberEntry lne;
                            lne.start_pc = csub.u2();
                            lne.line_number = csub.u2();
                            if (csub.ok) m.code.line_numbers.push_back(lne);
                        }
                    } else if (cname == "StackMapTable") {
                        if (csub.len > 0) {
                            m.code.stack_map_table.assign(csub.data, csub.data + csub.len);
                        } else {
                            m.code.stack_map_table.clear();
                        }
                    }
                }
            } else if (aname == "Exceptions") {
                uint16_t nexc = sub.u2();
                m.thrown_exceptions.reserve(nexc);
                for (uint32_t e = 0; e < nexc && sub.ok; ++e) {
                    std::string ex_cls = out.cp_class(sub.u2());
                    if (!ex_cls.empty()) m.thrown_exceptions.push_back(std::move(ex_cls));
                }
            } else if (aname == "Signature" && alen == 2) {
                m.signature = out.cp_utf8(sub.u2());
            } else if (aname == "RuntimeVisibleAnnotations") {
                parse_annotations_attr(sub, out.cp, 1, m.annotations);
            } else if (aname == "RuntimeInvisibleAnnotations") {
                parse_annotations_attr(sub, out.cp, 0, m.annotations);
            } else if (aname == "RuntimeVisibleParameterAnnotations") {
                parse_param_annotations_attr(sub, out.cp, 1, m.param_annotations);
            } else if (aname == "RuntimeInvisibleParameterAnnotations") {
                parse_param_annotations_attr(sub, out.cp, 0, m.param_annotations);
            } else if (aname == "AnnotationDefault") {
                ParsedAnnoValue def_val;
                if (parse_anno_value(sub, out.cp, def_val)) {
                    m.has_annotation_default = true;
                    m.annotation_default = std::move(def_val);
                }
            } else if (aname == "Synthetic") {
                m.access_flags |= ACC_SYNTHETIC;
            }
        }
        out.methods.push_back(std::move(m));
    }

    uint16_t class_attrs = r.u2();
    for (uint32_t a = 0; a < class_attrs && r.ok; ++a) {
        std::string aname = out.cp_utf8(r.u2());
        uint32_t alen = r.u4();
        ByteReader sub;
        if (!r.slice(alen, sub)) return false;
        if (aname == "SourceFile" && alen == 2) {
            out.source_file = out.cp_utf8(sub.u2());
        } else if (aname == "Signature" && alen == 2) {
            out.signature = out.cp_utf8(sub.u2());
        } else if (aname == "BootstrapMethods") {
            uint16_t num = sub.u2();
            out.bootstrap_methods.reserve(num);
            for (uint32_t b = 0; b < num && sub.ok; ++b) {
                BootstrapMethodInfo bm;
                bm.method_ref_idx = sub.u2();
                uint16_t nargs = sub.u2();
                bm.args.resize(nargs);
                for (uint32_t k = 0; k < nargs && sub.ok; ++k) bm.args[k] = sub.u2();
                CpMethodHandle mh = out.cp_method_handle(bm.method_ref_idx);
                if (mh.valid()) {
                    bm.ref_kind = mh.ref_kind;
                    bm.is_interface = mh.is_interface();
                    bm.owner = std::move(mh.owner);
                    bm.name = std::move(mh.name);
                    bm.desc = std::move(mh.desc);
                }
                out.bootstrap_methods.push_back(std::move(bm));
            }
        } else if (aname == "InnerClasses") {
            uint16_t num = sub.u2();
            out.inner_classes.reserve(num);
            for (uint32_t k = 0; k < num && sub.ok; ++k) {
                uint16_t inner_idx = sub.u2();
                uint16_t outer_idx = sub.u2();
                uint16_t name_idx = sub.u2();
                uint16_t flags = sub.u2();
                InnerClassInfo ic;
                ic.inner_class = out.cp_class(inner_idx);
                if (outer_idx) ic.outer_class = out.cp_class(outer_idx);
                if (name_idx) ic.inner_name = out.cp_utf8(name_idx);
                ic.access_flags = flags;
                out.inner_classes.push_back(std::move(ic));
            }
        } else if (aname == "EnclosingMethod" && alen == 4) {
            uint16_t cls_idx = sub.u2();
            uint16_t method_idx = sub.u2();
            out.enclosing_method.present = true;
            out.enclosing_method.class_name = out.cp_class(cls_idx);
            if (method_idx) {
                out.cp_name_and_type(method_idx, out.enclosing_method.method_name,
                                     out.enclosing_method.method_desc);
            }
        } else if (aname == "NestHost" && alen == 2) {
            out.nest_host = out.cp_class(sub.u2());
        } else if (aname == "NestMembers") {
            uint16_t num = sub.u2();
            out.nest_members.reserve(num);
            for (uint32_t k = 0; k < num && sub.ok; ++k) {
                std::string nm = out.cp_class(sub.u2());
                if (!nm.empty()) out.nest_members.push_back(std::move(nm));
            }
        } else if (aname == "PermittedSubclasses") {
            uint16_t num = sub.u2();
            out.permitted_subclasses.reserve(num);
            for (uint32_t k = 0; k < num && sub.ok; ++k) {
                std::string ps = out.cp_class(sub.u2());
                if (!ps.empty()) out.permitted_subclasses.push_back(std::move(ps));
            }
        } else if (aname == "Record") {
            out.is_record = true;
            uint16_t comp_count = sub.u2();
            out.record_components.reserve(comp_count);
            for (uint32_t c = 0; c < comp_count && sub.ok; ++c) {
                RecordComponentInfo rc;
                rc.name = out.cp_utf8(sub.u2());
                rc.descriptor = out.cp_utf8(sub.u2());
                uint16_t rc_attrs = sub.u2();
                for (uint32_t ra = 0; ra < rc_attrs && sub.ok; ++ra) {
                    std::string raname = out.cp_utf8(sub.u2());
                    uint32_t ralen = sub.u4();
                    ByteReader rsub;
                    if (!sub.slice(ralen, rsub)) break;
                    if (raname == "Signature" && ralen == 2) {
                        rc.signature = out.cp_utf8(rsub.u2());
                    } else if (raname == "RuntimeVisibleAnnotations") {
                        parse_annotations_attr(rsub, out.cp, 1, rc.annotations);
                    } else if (raname == "RuntimeInvisibleAnnotations") {
                        parse_annotations_attr(rsub, out.cp, 0, rc.annotations);
                    }
                }
                out.record_components.push_back(std::move(rc));
            }
        } else if (aname == "RuntimeVisibleAnnotations") {
            parse_annotations_attr(sub, out.cp, 1, out.annotations);
        } else if (aname == "RuntimeInvisibleAnnotations") {
            parse_annotations_attr(sub, out.cp, 0, out.annotations);
        } else if (aname == "Synthetic") {
            out.access_flags |= ACC_SYNTHETIC;
        }
    }

    return r.ok && !out.name.empty();
}

} // namespace mcj
