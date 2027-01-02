#include "dex/dex_reader.h"

#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mcj {

bool is_dex_magic(const uint8_t* data, size_t len) noexcept {
    if (!data || len < 8) return false;
    if (data[0] != 'd' || data[1] != 'e' || data[2] != 'x' || data[3] != '\n' ||
        data[4] != '0' || data[7] != '\0') {
        return false;
    }
    if (data[5] == '3') return data[6] >= '5' && data[6] <= '9';
    if (data[5] == '4') return data[6] >= '0' && data[6] <= '1';
    return false;
}

namespace {

constexpr uint32_t kDexNoIndex = 0xFFFFFFFFU;
constexpr uint32_t kDexEndianConstant = 0x12345678U;
constexpr uint32_t kDexAccConstructor = 0x10000U;
constexpr uint32_t kDexAccDeclaredSynchronized = 0x20000U;

constexpr uint16_t kMapTypeCallSiteId = 0x0007U;
constexpr uint16_t kMapTypeMethodHandle = 0x0008U;

// DEX encoded_value types
constexpr uint8_t kValByte = 0x00;
constexpr uint8_t kValShort = 0x02;
constexpr uint8_t kValChar = 0x03;
constexpr uint8_t kValInt = 0x04;
constexpr uint8_t kValLong = 0x06;
constexpr uint8_t kValFloat = 0x10;
constexpr uint8_t kValDouble = 0x11;
constexpr uint8_t kValMethodType = 0x15;
constexpr uint8_t kValMethodHandle = 0x16;
constexpr uint8_t kValString = 0x17;
constexpr uint8_t kValType = 0x18;
constexpr uint8_t kValField = 0x19;
constexpr uint8_t kValMethod = 0x1A;
constexpr uint8_t kValEnum = 0x1B;
constexpr uint8_t kValArray = 0x1C;
constexpr uint8_t kValAnnotation = 0x1D;
constexpr uint8_t kValNull = 0x1E;
constexpr uint8_t kValBoolean = 0x1F;

// Bounds-checked little-endian DEX binary cursor.
struct DexCursor {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;
    bool ok = true;

    bool seek(size_t off) {
        if (off > len) {
            ok = false;
            return false;
        }
        pos = off;
        return ok;
    }

    bool need(size_t n) {
        if (!ok || pos > len || n > len - pos) {
            ok = false;
            return false;
        }
        return true;
    }

    uint8_t u1() {
        if (!need(1)) return 0;
        return data[pos++];
    }

    uint16_t u2() {
        if (!need(2)) return 0;
        uint16_t v = uint16_t(data[pos]) | (uint16_t(data[pos + 1]) << 8);
        pos += 2;
        return v;
    }

    uint32_t u4() {
        if (!need(4)) return 0;
        uint32_t v = uint32_t(data[pos]) |
                     (uint32_t(data[pos + 1]) << 8) |
                     (uint32_t(data[pos + 2]) << 16) |
                     (uint32_t(data[pos + 3]) << 24);
        pos += 4;
        return v;
    }

    int32_t s4() { return static_cast<int32_t>(u4()); }

    uint32_t uleb128() {
        uint32_t result = 0;
        uint32_t shift = 0;
        for (int i = 0; i < 5; ++i) {
            uint8_t b = u1();
            if (!ok) return 0;
            if (i == 4 && (b & 0xF0U) != 0) {
                ok = false;
                return 0;
            }
            result |= uint32_t(b & 0x7FU) << shift;
            if ((b & 0x80U) == 0) return result;
            shift += 7;
        }
        ok = false;
        return 0;
    }

    int32_t uleb128p1() {
        uint32_t v = uleb128();
        return static_cast<int32_t>(v - 1u);
    }

    int32_t sleb128() {
        uint32_t result = 0;
        uint32_t shift = 0;
        for (int i = 0; i < 5; ++i) {
            uint8_t b = u1();
            if (!ok) return 0;
            result |= uint32_t(b & 0x7FU) << shift;
            shift += 7;
            if ((b & 0x80U) == 0) {
                if (shift < 32 && (b & 0x40U) != 0) {
                    result |= (~uint32_t(0)) << shift;
                }
                return static_cast<int32_t>(result);
            }
            if (i == 4) {
                ok = false;
                return 0;
            }
        }
        ok = false;
        return 0;
    }
};

// Convert DEX type descriptor ("Lpkg/Cls;" or "[I") to JVM internal name ("pkg/Cls" or "[I").
// Returns empty string for primitive/void descriptors.
std::string dex_desc_to_internal(std::string_view desc) {
    if (desc.size() >= 3 && desc.front() == 'L' && desc.back() == ';') {
        return std::string(desc.substr(1, desc.size() - 2));
    }
    if (!desc.empty() && desc.front() == '[') {
        return std::string(desc);
    }
    return {};
}

const char* prim_box_owner(std::string_view desc) {
    if (desc.size() != 1) return nullptr;
    switch (desc[0]) {
        case 'Z': return "java/lang/Boolean";
        case 'B': return "java/lang/Byte";
        case 'C': return "java/lang/Character";
        case 'S': return "java/lang/Short";
        case 'I': return "java/lang/Integer";
        case 'J': return "java/lang/Long";
        case 'F': return "java/lang/Float";
        case 'D': return "java/lang/Double";
        case 'V': return "java/lang/Void";
        default: return nullptr;
    }
}

uint16_t dex_to_jvm_class_flags(uint32_t dex_flags) {
    uint16_t jf = static_cast<uint16_t>(dex_flags & 0xFFFFU);
    if (!(jf & ACC_INTERFACE)) jf |= ACC_SUPER;
    return jf;
}

uint16_t dex_to_jvm_method_flags(uint32_t dex_flags) {
    uint16_t jf = static_cast<uint16_t>(dex_flags & 0xFFFFU);
    if (dex_flags & kDexAccDeclaredSynchronized) jf |= ACC_SYNCHRONIZED;
    return jf;
}

// ===========================================================================
// Parsed DEX file tables (immutable after DexFile::parse, shared read-only)
// ===========================================================================
struct DexProtoEntry {
    std::string desc;
    std::string ret_desc;
    std::vector<std::string> param_descs;
    uint32_t param_words = 0;
};

struct DexFieldEntry {
    std::string class_desc;
    std::string owner_internal;
    std::string name;
    std::string type_desc;
};

struct DexMethodEntry {
    std::string class_desc;
    std::string owner_internal;
    std::string name;
    uint32_t proto_idx = 0;
};

struct DexMethodHandleEntry {
    uint16_t type = 0;
    uint16_t target_idx = 0;
};

struct DexClassDefEntry {
    uint32_t class_idx = 0;
    uint32_t access_flags = 0;
    uint32_t superclass_idx = kDexNoIndex;
    uint32_t interfaces_off = 0;
    uint32_t source_file_idx = kDexNoIndex;
    uint32_t annotations_off = 0;
    uint32_t class_data_off = 0;
    uint32_t static_values_off = 0;
};

struct DexFile {
    const uint8_t* data = nullptr;
    size_t len = 0;
    int version = 35;

    std::vector<std::string> strings;
    std::vector<std::string> types;
    std::vector<DexProtoEntry> protos;
    std::vector<DexFieldEntry> fields;
    std::vector<DexMethodEntry> methods;
    std::vector<DexMethodHandleEntry> method_handles;
    std::vector<uint32_t> call_sites;
    std::vector<DexClassDefEntry> class_defs;

    // Per-DEX hierarchy for local LCA and interface detection.
    std::unordered_map<std::string, std::string> super_map;
    std::unordered_set<std::string> interface_set;

    bool is_interface(const std::string& internal_name) const {
        return interface_set.count(internal_name) != 0;
    }

    static bool check_table(uint32_t count, uint32_t off, size_t entry_sz,
                            uint32_t header_size, size_t file_len, const char* what,
                            std::string& err) {
        if (count == 0) return true;
        if (off < header_size || uint64_t(off) + uint64_t(count) * entry_sz > file_len) {
            err = std::string("DEX ") + what + " table out of bounds";
            return false;
        }
        return true;
    }

    bool parse(const uint8_t* buf, size_t buf_len, std::string& err) {
        if (!is_dex_magic(buf, buf_len)) {
            err = "invalid or unsupported DEX magic (expected dex 035..041)";
            return false;
        }
        if (buf_len < 0x70) {
            err = "truncated DEX header";
            return false;
        }
        version = (buf[5] - '0') * 10 + (buf[6] - '0');

        DexCursor hdr{buf, buf_len, 32, true};
        uint32_t file_size = hdr.u4();
        uint32_t header_size = hdr.u4();
        uint32_t endian_tag = hdr.u4();
        /*link_size*/ hdr.u4();
        /*link_off*/ hdr.u4();
        uint32_t map_off = hdr.u4();
        uint32_t string_ids_size = hdr.u4();
        uint32_t string_ids_off = hdr.u4();
        uint32_t type_ids_size = hdr.u4();
        uint32_t type_ids_off = hdr.u4();
        uint32_t proto_ids_size = hdr.u4();
        uint32_t proto_ids_off = hdr.u4();
        uint32_t field_ids_size = hdr.u4();
        uint32_t field_ids_off = hdr.u4();
        uint32_t method_ids_size = hdr.u4();
        uint32_t method_ids_off = hdr.u4();
        uint32_t class_defs_size = hdr.u4();
        uint32_t class_defs_off = hdr.u4();
        /*data_size*/ hdr.u4();
        /*data_off*/ hdr.u4();

        if (!hdr.ok) {
            err = "truncated DEX header";
            return false;
        }
        if (endian_tag != kDexEndianConstant) {
            err = "unsupported DEX endian_tag (expected little-endian 0x12345678)";
            return false;
        }
        if (header_size < 0x70 || header_size > buf_len) {
            err = "invalid DEX header_size";
            return false;
        }
        if (file_size < header_size || file_size > buf_len) {
            err = "DEX file_size out of bounds (truncated file)";
            return false;
        }

        data = buf;
        len = file_size;

        if (!check_table(string_ids_size, string_ids_off, 4, header_size, len, "string_ids", err) ||
            !check_table(type_ids_size, type_ids_off, 4, header_size, len, "type_ids", err) ||
            !check_table(proto_ids_size, proto_ids_off, 12, header_size, len, "proto_ids", err) ||
            !check_table(field_ids_size, field_ids_off, 8, header_size, len, "field_ids", err) ||
            !check_table(method_ids_size, method_ids_off, 8, header_size, len, "method_ids", err) ||
            !check_table(class_defs_size, class_defs_off, 32, header_size, len, "class_defs", err)) {
            return false;
        }

        // 1. string_ids
        strings.resize(string_ids_size);
        DexCursor sc{data, len, string_ids_off, true};
        for (uint32_t i = 0; i < string_ids_size; ++i) {
            uint32_t s_off = sc.u4();
            if (!sc.ok || s_off >= len) {
                err = "DEX string_data_off out of bounds";
                return false;
            }
            DexCursor sd{data, len, s_off, true};
            /*utf16_size*/ sd.uleb128();
            if (!sd.ok) {
                err = "invalid ULEB128 in DEX string_data_item";
                return false;
            }
            size_t start = sd.pos;
            const void* nul = std::memchr(data + start, 0, len - start);
            if (!nul) {
                err = "unterminated DEX string_data_item";
                return false;
            }
            size_t slen = static_cast<const uint8_t*>(nul) - (data + start);
            strings[i].assign(reinterpret_cast<const char*>(data + start), slen);
        }

        // 2. type_ids
        types.resize(type_ids_size);
        DexCursor tc{data, len, type_ids_off, true};
        for (uint32_t i = 0; i < type_ids_size; ++i) {
            uint32_t desc_idx = tc.u4();
            if (!tc.ok || desc_idx >= strings.size()) {
                err = "DEX type_id descriptor_idx out of bounds";
                return false;
            }
            const std::string& td = strings[desc_idx];
            if (td.empty()) {
                err = "DEX type_id has empty descriptor";
                return false;
            }
            size_t dims = 0;
            while (dims < td.size() && td[dims] == '[') {
                if (++dims > 255) {
                    err = "DEX type_id exceeds 255 array dimensions";
                    return false;
                }
            }
            types[i] = td;
        }

        // 3. proto_ids
        protos.resize(proto_ids_size);
        DexCursor pc{data, len, proto_ids_off, true};
        for (uint32_t i = 0; i < proto_ids_size; ++i) {
            uint32_t shorty_idx = pc.u4();
            uint32_t ret_idx = pc.u4();
            uint32_t params_off = pc.u4();
            if (!pc.ok || shorty_idx >= strings.size() || ret_idx >= types.size()) {
                err = "DEX proto_id index out of bounds";
                return false;
            }
            auto& pr = protos[i];
            pr.ret_desc = types[ret_idx];
            pr.desc.push_back('(');
            if (params_off != 0) {
                DexCursor tl{data, len, params_off, true};
                uint32_t pcnt = tl.u4();
                if (!tl.ok || uint64_t(params_off) + 4 + uint64_t(pcnt) * 2 > len) {
                    err = "DEX proto parameters type_list out of bounds";
                    return false;
                }
                pr.param_descs.reserve(pcnt);
                for (uint32_t k = 0; k < pcnt; ++k) {
                    uint16_t tid = tl.u2();
                    if (!tl.ok || tid >= types.size()) {
                        err = "DEX proto parameter type_idx out of bounds";
                        return false;
                    }
                    const std::string& td = types[tid];
                    pr.param_descs.push_back(td);
                    pr.desc += td;
                    pr.param_words += (td == "J" || td == "D") ? 2u : 1u;
                }
            }
            pr.desc.push_back(')');
            pr.desc += pr.ret_desc;
        }

        // 4. field_ids
        fields.resize(field_ids_size);
        DexCursor fc{data, len, field_ids_off, true};
        for (uint32_t i = 0; i < field_ids_size; ++i) {
            uint16_t cls_idx = fc.u2();
            uint16_t typ_idx = fc.u2();
            uint32_t nam_idx = fc.u4();
            if (!fc.ok || cls_idx >= types.size() || typ_idx >= types.size() || nam_idx >= strings.size()) {
                err = "DEX field_id index out of bounds";
                return false;
            }
            fields[i].class_desc = types[cls_idx];
            fields[i].owner_internal = dex_desc_to_internal(types[cls_idx]);
            fields[i].name = strings[nam_idx];
            fields[i].type_desc = types[typ_idx];
        }

        // 5. method_ids
        methods.resize(method_ids_size);
        DexCursor mc{data, len, method_ids_off, true};
        for (uint32_t i = 0; i < method_ids_size; ++i) {
            uint16_t cls_idx = mc.u2();
            uint16_t pro_idx = mc.u2();
            uint32_t nam_idx = mc.u4();
            if (!mc.ok || cls_idx >= types.size() || pro_idx >= protos.size() || nam_idx >= strings.size()) {
                err = "DEX method_id index out of bounds";
                return false;
            }
            methods[i].class_desc = types[cls_idx];
            methods[i].owner_internal = dex_desc_to_internal(types[cls_idx]);
            methods[i].name = strings[nam_idx];
            methods[i].proto_idx = pro_idx;
        }

        // 6. map_list (for DEX v038+ call_site_ids & method_handles)
        if (map_off != 0) {
            if (map_off < header_size || uint64_t(map_off) + 4 > len) {
                err = "DEX map_off out of bounds";
                return false;
            }
            DexCursor mapc{data, len, map_off, true};
            uint32_t msize = mapc.u4();
            if (!mapc.ok || uint64_t(map_off) + 4 + uint64_t(msize) * 12 > len) {
                err = "DEX map_list out of bounds";
                return false;
            }
            for (uint32_t i = 0; i < msize; ++i) {
                uint16_t mtype = mapc.u2();
                /*unused*/ mapc.u2();
                uint32_t mcnt = mapc.u4();
                uint32_t moff = mapc.u4();
                if (!mapc.ok) {
                    err = "truncated DEX map_list";
                    return false;
                }
                if (mtype == kMapTypeCallSiteId && mcnt > 0) {
                    if (!check_table(mcnt, moff, 4, header_size, len, "call_site_ids", err)) return false;
                    call_sites.resize(mcnt);
                    DexCursor csc{data, len, moff, true};
                    for (uint32_t k = 0; k < mcnt; ++k) {
                        uint32_t csoff = csc.u4();
                        if (!csc.ok || csoff >= len) {
                            err = "DEX call_site_off out of bounds";
                            return false;
                        }
                        call_sites[k] = csoff;
                    }
                } else if (mtype == kMapTypeMethodHandle && mcnt > 0) {
                    if (!check_table(mcnt, moff, 8, header_size, len, "method_handles", err)) return false;
                    method_handles.resize(mcnt);
                    DexCursor mhc{data, len, moff, true};
                    for (uint32_t k = 0; k < mcnt; ++k) {
                        uint16_t mht = mhc.u2();
                        /*u1*/ mhc.u2();
                        uint16_t tid = mhc.u2();
                        /*u2*/ mhc.u2();
                        if (!mhc.ok || mht > 8) {
                            err = "invalid DEX method_handle_item";
                            return false;
                        }
                        bool is_field = (mht <= 3);
                        if (is_field ? (tid >= fields.size()) : (tid >= methods.size())) {
                            err = "DEX method_handle field_or_method_id out of bounds";
                            return false;
                        }
                        method_handles[k] = {mht, tid};
                    }
                }
            }
        }

        // 7. class_defs + local hierarchy maps
        class_defs.resize(class_defs_size);
        super_map.reserve(class_defs_size * 2 + 16);
        interface_set.reserve(class_defs_size / 4 + 16);
        DexCursor cc{data, len, class_defs_off, true};
        for (uint32_t i = 0; i < class_defs_size; ++i) {
            auto& cd = class_defs[i];
            cd.class_idx = cc.u4();
            cd.access_flags = cc.u4();
            cd.superclass_idx = cc.u4();
            cd.interfaces_off = cc.u4();
            cd.source_file_idx = cc.u4();
            cd.annotations_off = cc.u4();
            cd.class_data_off = cc.u4();
            cd.static_values_off = cc.u4();
            if (!cc.ok || cd.class_idx >= types.size()) {
                err = "DEX class_def class_idx out of bounds";
                return false;
            }
            if (cd.superclass_idx != kDexNoIndex && cd.superclass_idx >= types.size()) {
                err = "DEX class_def superclass_idx out of bounds";
                return false;
            }
            if (cd.source_file_idx != kDexNoIndex && cd.source_file_idx >= strings.size()) {
                err = "DEX class_def source_file_idx out of bounds";
                return false;
            }
            std::string cname = dex_desc_to_internal(types[cd.class_idx]);
            if (cname.empty()) {
                err = "DEX class_def has non-class descriptor: " + types[cd.class_idx];
                return false;
            }
            if (cd.superclass_idx != kDexNoIndex) {
                super_map.emplace(cname, dex_desc_to_internal(types[cd.superclass_idx]));
            }
            if (cd.access_flags & ACC_INTERFACE) {
                interface_set.insert(cname);
            }
        }
        return true;
    }
};

// ===========================================================================
// DEX encoded_value / encoded_array / encoded_annotation parsing
// ===========================================================================
struct DexEncodedValue;

struct DexEncodedAnno {
    uint32_t type_idx = 0;
    std::vector<std::pair<uint32_t, DexEncodedValue>> elements;
};

struct DexEncodedValue {
    uint8_t tag = kValNull;
    int64_t i = 0;
    uint32_t idx = 0;
    uint64_t raw_bits = 0;
    double d = 0.0;
    std::vector<DexEncodedValue> array;
    std::vector<DexEncodedAnno> anno; // size 1 when tag == kValAnnotation
};

bool parse_encoded_value(DexCursor& c, const DexFile& dex, DexEncodedValue& out, int depth = 0);

bool parse_encoded_anno(DexCursor& c, const DexFile& dex, DexEncodedAnno& out, int depth) {
    if (depth > 64) { c.ok = false; return false; }
    out.type_idx = c.uleb128();
    uint32_t size = c.uleb128();
    if (!c.ok || out.type_idx >= dex.types.size() || size > 65536 ||
        c.pos > c.len || uint64_t(size) * 2 > (c.len - c.pos)) {
        c.ok = false;
        return false;
    }
    out.elements.reserve(size);
    for (uint32_t i = 0; i < size; ++i) {
        uint32_t name_idx = c.uleb128();
        if (!c.ok || name_idx >= dex.strings.size()) {
            c.ok = false;
            return false;
        }
        DexEncodedValue val;
        if (!parse_encoded_value(c, dex, val, depth + 1)) return false;
        out.elements.emplace_back(name_idx, std::move(val));
    }
    return c.ok;
}

bool parse_encoded_array(DexCursor& c, const DexFile& dex, std::vector<DexEncodedValue>& out, int depth) {
    if (depth > 64) { c.ok = false; return false; }
    uint32_t size = c.uleb128();
    if (!c.ok || c.pos > c.len || size > (c.len - c.pos)) {
        c.ok = false;
        return false;
    }
    out.reserve(size);
    for (uint32_t i = 0; i < size; ++i) {
        DexEncodedValue v;
        if (!parse_encoded_value(c, dex, v, depth + 1)) return false;
        out.push_back(std::move(v));
    }
    return c.ok;
}

uint64_t read_le_unsigned(DexCursor& c, uint32_t nbytes) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < nbytes; ++i) {
        v |= uint64_t(c.u1()) << (i * 8);
    }
    return v;
}

int64_t read_le_signed(DexCursor& c, uint32_t nbytes) {
    uint64_t v = read_le_unsigned(c, nbytes);
    if (nbytes < 8) {
        uint32_t shift = (8 - nbytes) * 8;
        return static_cast<int64_t>(v << shift) >> shift;
    }
    return static_cast<int64_t>(v);
}

bool parse_encoded_value(DexCursor& c, const DexFile& dex, DexEncodedValue& out, int depth) {
    if (depth > 64) { c.ok = false; return false; }
    uint8_t header = c.u1();
    if (!c.ok) return false;
    uint8_t tag = header & 0x1FU;
    uint32_t arg = header >> 5;
    out = DexEncodedValue{};
    out.tag = tag;

    switch (tag) {
        case kValByte:
            if (arg != 0) { c.ok = false; return false; }
            out.i = static_cast<int8_t>(c.u1());
            return c.ok;
        case kValShort:
            if (arg > 1) { c.ok = false; return false; }
            out.i = read_le_signed(c, arg + 1);
            return c.ok;
        case kValChar:
            if (arg > 1) { c.ok = false; return false; }
            out.i = static_cast<int64_t>(read_le_unsigned(c, arg + 1));
            return c.ok;
        case kValInt:
            if (arg > 3) { c.ok = false; return false; }
            out.i = read_le_signed(c, arg + 1);
            return c.ok;
        case kValLong:
            if (arg > 7) { c.ok = false; return false; }
            out.i = read_le_signed(c, arg + 1);
            return c.ok;
        case kValFloat: {
            if (arg > 3) { c.ok = false; return false; }
            uint32_t n = arg + 1;
            uint32_t bits = 0;
            for (uint32_t i = 0; i < n; ++i) {
                bits |= uint32_t(c.u1()) << ((4 - n + i) * 8);
            }
            out.raw_bits = bits;
            float fv = 0.0f;
            std::memcpy(&fv, &bits, 4);
            out.d = fv;
            return c.ok;
        }
        case kValDouble: {
            if (arg > 7) { c.ok = false; return false; }
            uint32_t n = arg + 1;
            uint64_t bits = 0;
            for (uint32_t i = 0; i < n; ++i) {
                bits |= uint64_t(c.u1()) << ((8 - n + i) * 8);
            }
            out.raw_bits = bits;
            double dv = 0.0;
            std::memcpy(&dv, &bits, 8);
            out.d = dv;
            return c.ok;
        }
        case kValMethodType:
            if (arg > 3) { c.ok = false; return false; }
            out.idx = static_cast<uint32_t>(read_le_unsigned(c, arg + 1));
            if (out.idx >= dex.protos.size()) { c.ok = false; return false; }
            return c.ok;
        case kValMethodHandle:
            if (arg > 3) { c.ok = false; return false; }
            out.idx = static_cast<uint32_t>(read_le_unsigned(c, arg + 1));
            if (out.idx >= dex.method_handles.size()) { c.ok = false; return false; }
            return c.ok;
        case kValString:
            if (arg > 3) { c.ok = false; return false; }
            out.idx = static_cast<uint32_t>(read_le_unsigned(c, arg + 1));
            if (out.idx >= dex.strings.size()) { c.ok = false; return false; }
            return c.ok;
        case kValType:
            if (arg > 3) { c.ok = false; return false; }
            out.idx = static_cast<uint32_t>(read_le_unsigned(c, arg + 1));
            if (out.idx >= dex.types.size()) { c.ok = false; return false; }
            return c.ok;
        case kValField:
        case kValEnum:
            if (arg > 3) { c.ok = false; return false; }
            out.idx = static_cast<uint32_t>(read_le_unsigned(c, arg + 1));
            if (out.idx >= dex.fields.size()) { c.ok = false; return false; }
            return c.ok;
        case kValMethod:
            if (arg > 3) { c.ok = false; return false; }
            out.idx = static_cast<uint32_t>(read_le_unsigned(c, arg + 1));
            if (out.idx >= dex.methods.size()) { c.ok = false; return false; }
            return c.ok;
        case kValArray:
            if (arg != 0) { c.ok = false; return false; }
            return parse_encoded_array(c, dex, out.array, depth + 1);
        case kValAnnotation: {
            if (arg != 0) { c.ok = false; return false; }
            DexEncodedAnno sub;
            if (!parse_encoded_anno(c, dex, sub, depth + 1)) return false;
            out.anno.push_back(std::move(sub));
            return true;
        }
        case kValNull:
            if (arg != 0) { c.ok = false; return false; }
            return true;
        case kValBoolean:
            if (arg > 1) { c.ok = false; return false; }
            out.i = static_cast<int64_t>(arg);
            return true;
        default:
            c.ok = false;
            return false;
    }
}

bool convert_anno_value(const DexFile& dex, const DexEncodedValue& v, ParsedAnnoValue& out);

bool convert_anno(const DexFile& dex, const DexEncodedAnno& a, uint8_t vis, ParsedAnnotation& out) {
    out = ParsedAnnotation{};
    out.type_desc = dex.types[a.type_idx];
    out.visibility = vis;
    out.elements.reserve(a.elements.size());
    for (const auto& [name_idx, ev] : a.elements) {
        ParsedAnnoValue pv;
        if (!convert_anno_value(dex, ev, pv)) continue;
        out.elements.emplace_back(dex.strings[name_idx], std::move(pv));
    }
    return true;
}

bool convert_anno_value(const DexFile& dex, const DexEncodedValue& v, ParsedAnnoValue& out) {
    out = ParsedAnnoValue{};
    switch (v.tag) {
        case kValByte:    out.kind = ParsedAnnoValue::BYTE; out.i = v.i; return true;
        case kValShort:   out.kind = ParsedAnnoValue::SHORT; out.i = v.i; return true;
        case kValChar:    out.kind = ParsedAnnoValue::CHAR; out.i = v.i; return true;
        case kValInt:     out.kind = ParsedAnnoValue::INT; out.i = v.i; return true;
        case kValLong:    out.kind = ParsedAnnoValue::LONG; out.i = v.i; return true;
        case kValFloat:   out.kind = ParsedAnnoValue::FLOAT; out.d = v.d; return true;
        case kValDouble:  out.kind = ParsedAnnoValue::DOUBLE; out.d = v.d; return true;
        case kValBoolean: out.kind = ParsedAnnoValue::BOOLEAN; out.i = v.i; return true;
        case kValString:  out.kind = ParsedAnnoValue::STRING; out.s1 = dex.strings[v.idx]; return true;
        case kValType:    out.kind = ParsedAnnoValue::CLASS; out.s1 = dex.types[v.idx]; return true;
        case kValEnum:
            out.kind = ParsedAnnoValue::ENUM;
            out.s1 = dex.fields[v.idx].class_desc;
            out.s2 = dex.fields[v.idx].name;
            return true;
        case kValAnnotation:
            if (v.anno.empty()) return false;
            out.kind = ParsedAnnoValue::ANNOTATION;
            out.nested.resize(1);
            return convert_anno(dex, v.anno[0], 1, out.nested[0]);
        case kValArray:
            out.kind = ParsedAnnoValue::ARRAY;
            out.array.reserve(v.array.size());
            for (const auto& el : v.array) {
                ParsedAnnoValue pel;
                if (convert_anno_value(dex, el, pel)) out.array.push_back(std::move(pel));
            }
            return true;
        default:
            return false;
    }
}

bool convert_static_value(const DexFile& dex, const DexEncodedValue& v,
                          std::string_view field_desc, ConstValue& out) {
    out = ConstValue{};
    switch (v.tag) {
        case kValBoolean:
            if (field_desc != "Z") return false;
            out.kind = ConstValue::INT;
            out.i = v.i;
            return true;
        case kValByte:
            if (field_desc != "B") return false;
            out.kind = ConstValue::INT;
            out.i = v.i;
            return true;
        case kValShort:
            if (field_desc != "S") return false;
            out.kind = ConstValue::INT;
            out.i = v.i;
            return true;
        case kValChar:
            if (field_desc != "C") return false;
            out.kind = ConstValue::INT;
            out.i = v.i;
            return true;
        case kValInt:
            if (field_desc != "I") return false;
            out.kind = ConstValue::INT;
            out.i = v.i;
            return true;
        case kValLong:
            if (field_desc != "J") return false;
            out.kind = ConstValue::LONG;
            out.i = v.i;
            return true;
        case kValFloat:
            if (field_desc != "F") return false;
            out.kind = ConstValue::FLOAT;
            out.d = v.d;
            out.raw_bits = v.raw_bits;
            return true;
        case kValDouble:
            if (field_desc != "D") return false;
            out.kind = ConstValue::DOUBLE;
            out.d = v.d;
            out.raw_bits = v.raw_bits;
            return true;
        case kValString:
            if (field_desc != "Ljava/lang/String;" &&
                field_desc != "Ljava/lang/Object;" &&
                field_desc != "Ljava/lang/CharSequence;") {
                return false;
            }
            out.kind = ConstValue::STRING;
            out.s = dex.strings[v.idx];
            return true;
        case kValNull:
            return !field_desc.empty() && (field_desc[0] == 'L' || field_desc[0] == '[');
        default:
            return false;
    }
}

struct RawAnnoItem {
    uint8_t visibility = 0; // 0 = BUILD, 1 = RUNTIME, 2 = SYSTEM
    DexEncodedAnno anno;
};

bool parse_annotation_set(const DexFile& dex, uint32_t off, std::vector<RawAnnoItem>& out) {
    if (off == 0) return true;
    DexCursor c{dex.data, dex.len, off, true};
    uint32_t size = c.u4();
    if (!c.ok || uint64_t(off) + 4 + uint64_t(size) * 4 > dex.len) return false;
    out.reserve(size);
    for (uint32_t i = 0; i < size; ++i) {
        uint32_t item_off = c.u4();
        if (!c.ok || item_off >= dex.len) return false;
        DexCursor ic{dex.data, dex.len, item_off, true};
        RawAnnoItem item;
        item.visibility = ic.u1();
        if (!ic.ok || item.visibility > 2) return false;
        if (!parse_encoded_anno(ic, dex, item.anno, 0)) return false;
        out.push_back(std::move(item));
    }
    return true;
}

std::string join_signature_array(const DexFile& dex, const DexEncodedValue& v) {
    if (v.tag != kValArray) return {};
    std::string out;
    for (const auto& el : v.array) {
        if (el.tag == kValString) out += dex.strings[el.idx];
    }
    return out;
}

// ===========================================================================
// Per-class JVM Constant Pool & BootstrapMethods builder
// ===========================================================================
struct CpBuilder {
    ParsedClass& cls;
    bool overflow = false;

    std::unordered_map<std::string, uint16_t> utf8_map;
    std::unordered_map<int32_t, uint16_t> int_map;
    std::unordered_map<uint32_t, uint16_t> float_map;
    std::unordered_map<int64_t, uint16_t> long_map;
    std::unordered_map<uint64_t, uint16_t> double_map;
    std::unordered_map<std::string, uint16_t> class_map;
    std::unordered_map<std::string, uint16_t> string_map;
    std::unordered_map<std::string, uint16_t> nat_map;
    std::unordered_map<std::string, uint16_t> member_map;
    std::unordered_map<std::string, uint16_t> mtype_map;
    std::unordered_map<uint64_t, uint16_t> mh_map;
    std::unordered_map<uint64_t, uint16_t> indy_map;
    std::unordered_map<uint32_t, std::pair<uint16_t, std::string>> call_site_cache;

    explicit CpBuilder(ParsedClass& c) : cls(c) {
        cls.cp.clear();
        cls.cp.push_back(CpEntry{}); // index 0 unused
    }

    uint16_t alloc1(CpEntry e) {
        if (cls.cp.size() >= 65535) {
            overflow = true;
            return 0;
        }
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    uint16_t alloc2(CpEntry e) {
        if (cls.cp.size() >= 65534) {
            overflow = true;
            return 0;
        }
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        cls.cp.push_back(CpEntry{}); // category-2 placeholder
        return idx;
    }

    uint16_t utf8(const std::string& s) {
        auto it = utf8_map.find(s);
        if (it != utf8_map.end()) return it->second;
        CpEntry e;
        e.tag = CP_UTF8;
        e.utf8 = s;
        uint16_t idx = alloc1(std::move(e));
        utf8_map.emplace(s, idx);
        return idx;
    }

    uint16_t int_val(int32_t v) {
        auto it = int_map.find(v);
        if (it != int_map.end()) return it->second;
        CpEntry e;
        e.tag = CP_INTEGER;
        e.int_val = v;
        uint16_t idx = alloc1(std::move(e));
        int_map.emplace(v, idx);
        return idx;
    }

    uint16_t float_bits(uint32_t bits) {
        auto it = float_map.find(bits);
        if (it != float_map.end()) return it->second;
        CpEntry e;
        e.tag = CP_FLOAT;
        e.raw_bits = bits;
        std::memcpy(&e.float_val, &bits, 4);
        uint16_t idx = alloc1(std::move(e));
        float_map.emplace(bits, idx);
        return idx;
    }

    uint16_t long_val(int64_t v) {
        auto it = long_map.find(v);
        if (it != long_map.end()) return it->second;
        CpEntry e;
        e.tag = CP_LONG;
        e.long_val = v;
        uint16_t idx = alloc2(std::move(e));
        long_map.emplace(v, idx);
        return idx;
    }

    uint16_t double_bits(uint64_t bits) {
        auto it = double_map.find(bits);
        if (it != double_map.end()) return it->second;
        CpEntry e;
        e.tag = CP_DOUBLE;
        e.raw_bits = bits;
        std::memcpy(&e.double_val, &bits, 8);
        uint16_t idx = alloc2(std::move(e));
        double_map.emplace(bits, idx);
        return idx;
    }

    uint16_t cls_ref(const std::string& internal_name) {
        auto it = class_map.find(internal_name);
        if (it != class_map.end()) return it->second;
        uint16_t u = utf8(internal_name);
        CpEntry e;
        e.tag = CP_CLASS;
        e.idx1 = u;
        uint16_t idx = alloc1(std::move(e));
        class_map.emplace(internal_name, idx);
        return idx;
    }

    uint16_t str_ref(const std::string& s) {
        auto it = string_map.find(s);
        if (it != string_map.end()) return it->second;
        uint16_t u = utf8(s);
        CpEntry e;
        e.tag = CP_STRING;
        e.idx1 = u;
        uint16_t idx = alloc1(std::move(e));
        string_map.emplace(s, idx);
        return idx;
    }

    uint16_t name_and_type(const std::string& name, const std::string& desc) {
        std::string key;
        key.reserve(name.size() + desc.size() + 1);
        key += name;
        key.push_back('\0');
        key += desc;
        auto it = nat_map.find(key);
        if (it != nat_map.end()) return it->second;
        uint16_t ni = utf8(name);
        uint16_t di = utf8(desc);
        CpEntry e;
        e.tag = CP_NAME_AND_TYPE;
        e.idx1 = ni;
        e.idx2 = di;
        uint16_t idx = alloc1(std::move(e));
        nat_map.emplace(std::move(key), idx);
        return idx;
    }

    uint16_t member_ref(uint8_t tag, const std::string& owner,
                        const std::string& name, const std::string& desc) {
        std::string key;
        key.reserve(owner.size() + name.size() + desc.size() + 3);
        key.push_back(static_cast<char>(tag));
        key += owner;
        key.push_back('\0');
        key += name;
        key.push_back('\0');
        key += desc;
        auto it = member_map.find(key);
        if (it != member_map.end()) return it->second;
        uint16_t ci = cls_ref(owner);
        uint16_t nat = name_and_type(name, desc);
        CpEntry e;
        e.tag = tag;
        e.idx1 = ci;
        e.idx2 = nat;
        uint16_t idx = alloc1(std::move(e));
        member_map.emplace(std::move(key), idx);
        return idx;
    }

    uint16_t field_ref(const std::string& owner, const std::string& name, const std::string& desc) {
        return member_ref(CP_FIELDREF, owner, name, desc);
    }

    uint16_t method_ref(bool is_iface, const std::string& owner,
                        const std::string& name, const std::string& desc) {
        return member_ref(is_iface ? CP_INTERFACE_METHODREF : CP_METHODREF, owner, name, desc);
    }

    uint16_t method_type(const std::string& desc) {
        auto it = mtype_map.find(desc);
        if (it != mtype_map.end()) return it->second;
        uint16_t u = utf8(desc);
        CpEntry e;
        e.tag = CP_METHOD_TYPE;
        e.idx1 = u;
        uint16_t idx = alloc1(std::move(e));
        mtype_map.emplace(desc, idx);
        return idx;
    }

    uint16_t method_handle(const DexFile& dex, uint32_t mh_idx) {
        if (mh_idx >= dex.method_handles.size()) return 0;
        const auto& mh = dex.method_handles[mh_idx];
        uint8_t ref_kind = 0;
        uint16_t ref_idx = 0;
        switch (mh.type) {
            case 0: ref_kind = REF_PUT_STATIC; break;
            case 1: ref_kind = REF_GET_STATIC; break;
            case 2: ref_kind = REF_PUT_FIELD; break;
            case 3: ref_kind = REF_GET_FIELD; break;
            case 4: ref_kind = REF_INVOKE_STATIC; break;
            case 5: ref_kind = REF_INVOKE_VIRTUAL; break;
            case 6: ref_kind = REF_NEW_INVOKE_SPECIAL; break;
            case 7: ref_kind = REF_INVOKE_SPECIAL; break;
            case 8: ref_kind = REF_INVOKE_INTERFACE; break;
            default: return 0;
        }
        if (mh.type <= 3) {
            const auto& f = dex.fields[mh.target_idx];
            ref_idx = field_ref(f.owner_internal, f.name, f.type_desc);
        } else {
            const auto& m = dex.methods[mh.target_idx];
            const auto& p = dex.protos[m.proto_idx];
            bool use_iface = (ref_kind == REF_INVOKE_INTERFACE) ||
                             ((ref_kind == REF_INVOKE_STATIC || ref_kind == REF_INVOKE_SPECIAL) &&
                              dex.is_interface(m.owner_internal));
            ref_idx = method_ref(use_iface, m.owner_internal, m.name, p.desc);
        }
        uint64_t key = (uint64_t(ref_kind) << 32) | uint64_t(ref_idx);
        auto it = mh_map.find(key);
        if (it != mh_map.end()) return it->second;
        CpEntry e;
        e.tag = CP_METHOD_HANDLE;
        e.ref_kind = ref_kind;
        e.idx1 = ref_idx;
        uint16_t idx = alloc1(std::move(e));
        mh_map.emplace(key, idx);
        return idx;
    }

    uint16_t encode_bsm_arg(const DexFile& dex, const DexEncodedValue& v) {
        switch (v.tag) {
            case kValByte:
            case kValShort:
            case kValChar:
            case kValInt:
            case kValBoolean:
                return int_val(static_cast<int32_t>(v.i));
            case kValLong:
                return long_val(v.i);
            case kValFloat:
                return float_bits(static_cast<uint32_t>(v.raw_bits));
            case kValDouble:
                return double_bits(v.raw_bits);
            case kValString:
                return str_ref(dex.strings[v.idx]);
            case kValType: {
                std::string iname = dex_desc_to_internal(dex.types[v.idx]);
                if (iname.empty()) iname = dex.types[v.idx];
                return cls_ref(iname);
            }
            case kValMethodType:
                return method_type(dex.protos[v.idx].desc);
            case kValMethodHandle:
                return method_handle(dex, v.idx);
            default:
                return 0;
        }
    }

    bool add_call_site(const DexFile& dex, uint32_t call_site_idx,
                       uint16_t& cp_indy_out, std::string& inv_desc_out) {
        auto cit = call_site_cache.find(call_site_idx);
        if (cit != call_site_cache.end()) {
            cp_indy_out = cit->second.first;
            inv_desc_out = cit->second.second;
            return true;
        }
        if (call_site_idx >= dex.call_sites.size()) return false;
        DexCursor c{dex.data, dex.len, dex.call_sites[call_site_idx], true};
        std::vector<DexEncodedValue> elems;
        if (!parse_encoded_array(c, dex, elems, 0) || elems.size() < 3) return false;
        if (elems[0].tag != kValMethodHandle || elems[1].tag != kValString ||
            elems[2].tag != kValMethodType) {
            return false;
        }

        uint16_t bsm_mh_idx = method_handle(dex, elems[0].idx);
        if (bsm_mh_idx == 0) return false;
        const std::string& inv_name = dex.strings[elems[1].idx];
        const std::string& inv_desc = dex.protos[elems[2].idx].desc;

        BootstrapMethodInfo bm;
        bm.method_ref_idx = bsm_mh_idx;
        CpMethodHandle cmh = cls.cp_method_handle(bsm_mh_idx);
        if (!cmh.valid()) return false;
        bm.ref_kind = cmh.ref_kind;
        bm.is_interface = cmh.is_interface();
        bm.owner = std::move(cmh.owner);
        bm.name = std::move(cmh.name);
        bm.desc = std::move(cmh.desc);
        bm.args.reserve(elems.size() - 3);
        for (size_t k = 3; k < elems.size(); ++k) {
            uint16_t aidx = encode_bsm_arg(dex, elems[k]);
            if (aidx == 0) return false;
            bm.args.push_back(aidx);
        }

        uint16_t bsm_idx = 0;
        bool found_bsm = false;
        for (size_t i = 0; i < cls.bootstrap_methods.size(); ++i) {
            const auto& ex = cls.bootstrap_methods[i];
            if (ex.method_ref_idx == bm.method_ref_idx && ex.args == bm.args) {
                bsm_idx = static_cast<uint16_t>(i);
                found_bsm = true;
                break;
            }
        }
        if (!found_bsm) {
            if (cls.bootstrap_methods.size() >= 65535) {
                overflow = true;
                return false;
            }
            bsm_idx = static_cast<uint16_t>(cls.bootstrap_methods.size());
            cls.bootstrap_methods.push_back(std::move(bm));
        }

        uint16_t nat = name_and_type(inv_name, inv_desc);
        uint64_t key = (uint64_t(bsm_idx) << 32) | uint64_t(nat);
        uint16_t indy_idx = 0;
        auto it = indy_map.find(key);
        if (it != indy_map.end()) {
            indy_idx = it->second;
        } else {
            CpEntry e;
            e.tag = CP_INVOKE_DYNAMIC;
            e.idx1 = bsm_idx;
            e.idx2 = nat;
            indy_idx = alloc1(std::move(e));
            indy_map.emplace(key, indy_idx);
        }
        if (overflow || indy_idx == 0) return false;
        call_site_cache.emplace(call_site_idx, std::make_pair(indy_idx, inv_desc));
        cp_indy_out = indy_idx;
        inv_desc_out = inv_desc;
        return true;
    }
};

// ===========================================================================
// Dalvik Method Decoder, Dataflow Type Inference, & JVM Bytecode Lowerer
// ===========================================================================
enum class DKind : uint8_t {
    Bottom = 0,
    Top,
    Zero32,      // exact constant 0 (Int 0, Float +0.0f, or Null)
    Const32,     // exact non-zero 32-bit constant (Int or Float bits)
    Num32,       // merged unknown 32-bit numeric (Int or Float)
    Int,
    Float,
    Const64,     // exact 64-bit constant (Long or Double bits)
    Num64,       // merged unknown 64-bit numeric (Long or Double)
    Long,
    Double,
    WideHi,      // high word of Const64/Num64/Long/Double
    Null,
    Ref,         // initialized object or array (tid in RefTable)
    Uninit,      // uninitialized object from new-instance at dex_pc
    UninitThis,  // uninitialized 'this' in <init>
};

struct DType {
    DKind kind = DKind::Bottom;
    uint64_t payload = 0; // imm32 / imm64 / tid / dex_pc

    constexpr bool operator==(const DType& o) const noexcept = default;
    constexpr bool operator!=(const DType& o) const noexcept = default;

    static constexpr DType bottom() { return {DKind::Bottom, 0}; }
    static constexpr DType top() { return {DKind::Top, 0}; }
    static constexpr DType zero32() { return {DKind::Zero32, 0}; }
    static constexpr DType const32(uint32_t bits) { return {DKind::Const32, bits}; }
    static constexpr DType num32() { return {DKind::Num32, 0}; }
    static constexpr DType d_int() { return {DKind::Int, 0}; }
    static constexpr DType d_float() { return {DKind::Float, 0}; }
    static constexpr DType const64(uint64_t bits) { return {DKind::Const64, bits}; }
    static constexpr DType num64() { return {DKind::Num64, 0}; }
    static constexpr DType d_long() { return {DKind::Long, 0}; }
    static constexpr DType d_double() { return {DKind::Double, 0}; }
    static constexpr DType wide_hi() { return {DKind::WideHi, 0}; }
    static constexpr DType d_null() { return {DKind::Null, 0}; }
    static constexpr DType ref(uint32_t tid) { return {DKind::Ref, tid}; }
    static constexpr DType uninit(uint32_t dex_pc) { return {DKind::Uninit, dex_pc}; }
    static constexpr DType uninit_this() { return {DKind::UninitThis, 0}; }

    bool is_virtual_const() const noexcept {
        return kind == DKind::Zero32 || kind == DKind::Const32 || kind == DKind::Const64;
    }
    bool is_wide_lo() const noexcept {
        return kind == DKind::Long || kind == DKind::Double ||
               kind == DKind::Const64 || kind == DKind::Num64;
    }
    bool is_ref_like() const noexcept {
        return kind == DKind::Null || kind == DKind::Ref ||
               kind == DKind::Uninit || kind == DKind::UninitThis;
    }
};

constexpr uint32_t kTidObject = 0;
constexpr uint32_t kTidString = 1;
constexpr uint32_t kTidClass = 2;
constexpr uint32_t kTidThrowable = 3;
constexpr uint32_t kTidMethodHandle = 4;
constexpr uint32_t kTidMethodType = 5;
constexpr uint32_t kTidObjArray = 6;

struct RefTable {
    const DexFile& dex;
    std::vector<std::string> names;
    std::unordered_map<std::string, uint32_t> map;

    explicit RefTable(const DexFile& d) : dex(d) {
        intern("java/lang/Object");             // 0
        intern("java/lang/String");             // 1
        intern("java/lang/Class");              // 2
        intern("java/lang/Throwable");          // 3
        intern("java/lang/invoke/MethodHandle");// 4
        intern("java/lang/invoke/MethodType");  // 5
        intern("[Ljava/lang/Object;");          // 6
    }

    uint32_t intern(const std::string& internal_name) {
        auto it = map.find(internal_name);
        if (it != map.end()) return it->second;
        uint32_t id = static_cast<uint32_t>(names.size());
        names.push_back(internal_name);
        map.emplace(internal_name, id);
        return id;
    }

    const std::string& name_of(uint32_t tid) const {
        return names[tid];
    }

    bool is_assignable(uint32_t sub_tid, uint32_t sup_tid) const {
        if (sub_tid == sup_tid || sup_tid == kTidObject) return true;
        const std::string& sub = names[sub_tid];
        const std::string& sup = names[sup_tid];
        bool sub_arr = !sub.empty() && sub[0] == '[';
        bool sup_arr = !sup.empty() && sup[0] == '[';
        if (sub_arr || sup_arr) {
            if (!sub_arr) return false;
            if (!sup_arr) {
                return sup == "java/lang/Cloneable" || sup == "java/io/Serializable";
            }
            std::string_view se = std::string_view(sub).substr(1);
            std::string_view pe = std::string_view(sup).substr(1);
            if (se == pe) return true;
            if (pe == "Ljava/lang/Object;" && !se.empty() && (se[0] == 'L' || se[0] == '[')) {
                return true;
            }
            if (se.size() >= 3 && se.front() == 'L' && se.back() == ';' &&
                pe.size() >= 3 && pe.front() == 'L' && pe.back() == ';') {
                auto sit = map.find(std::string(se.substr(1, se.size() - 2)));
                auto pit = map.find(std::string(pe.substr(1, pe.size() - 2)));
                if (sit != map.end() && pit != map.end()) {
                    return is_assignable(sit->second, pit->second);
                }
            }
            return false;
        }
        if (dex.is_interface(sup)) return true;
        std::string cur = sub;
        for (int depth = 0; depth < 128 && !cur.empty(); ++depth) {
            if (cur == sup) return true;
            auto it = dex.super_map.find(cur);
            if (it == dex.super_map.end()) break;
            cur = it->second;
        }
        return false;
    }

    uint32_t lca(uint32_t a_tid, uint32_t b_tid, int depth = 0) {
        if (a_tid == b_tid) return a_tid;
        if (a_tid == kTidObject || b_tid == kTidObject || depth >= 255) return kTidObject;
        std::string a = names[a_tid];
        std::string b = names[b_tid];
        bool a_arr = !a.empty() && a[0] == '[';
        bool b_arr = !b.empty() && b[0] == '[';
        if (a_arr || b_arr) {
            if (!a_arr || !b_arr) return kTidObject;
            std::string_view ae = std::string_view(a).substr(1);
            std::string_view be = std::string_view(b).substr(1);
            if (ae == be) return a_tid;
            bool a_ref = !ae.empty() && (ae[0] == 'L' || ae[0] == '[');
            bool b_ref = !be.empty() && (be[0] == 'L' || be[0] == '[');
            if (a_ref && b_ref) {
                std::string an = (ae[0] == 'L' && ae.back() == ';')
                    ? std::string(ae.substr(1, ae.size() - 2)) : std::string(ae);
                std::string bn = (be[0] == 'L' && be.back() == ';')
                    ? std::string(be.substr(1, be.size() - 2)) : std::string(be);
                if (an.empty() || bn.empty()) return kTidObject;
                uint32_t sub_lca = lca(intern(an), intern(bn), depth + 1);
                const std::string& lname = names[sub_lca];
                if (!lname.empty() && lname[0] == '[') return intern("[" + lname);
                return intern("[L" + lname + ";");
            }
            return kTidObject;
        }
        // Walk local DEX superclass chain.
        std::vector<std::string> chain_a;
        std::string cur = a;
        for (int d = 0; d < 128 && !cur.empty(); ++d) {
            chain_a.push_back(cur);
            if (cur == "java/lang/Object") break;
            auto it = dex.super_map.find(cur);
            if (it == dex.super_map.end()) break;
            cur = it->second;
        }
        cur = b;
        for (int d = 0; d < 128 && !cur.empty(); ++d) {
            for (const auto& anc : chain_a) {
                if (anc == cur) return intern(anc);
            }
            if (cur == "java/lang/Object") break;
            auto it = dex.super_map.find(cur);
            if (it == dex.super_map.end()) break;
            cur = it->second;
        }
        return kTidObject;
    }

    DType join_dtype(DType a, DType b) {
        if (a == b) return a;
        if (a.kind == DKind::Bottom) return b;
        if (b.kind == DKind::Bottom) return a;
        if (a.kind == DKind::Top || b.kind == DKind::Top) return DType::top();

        // Normalize ordering for symmetric cases
        if (a.kind > b.kind) std::swap(a, b);

        if (a.kind == DKind::Zero32) {
            switch (b.kind) {
                case DKind::Const32:
                case DKind::Num32: return DType::num32();
                case DKind::Int:   return DType::d_int();
                case DKind::Float: return DType::d_float();
                case DKind::Null:  return DType::d_null();
                case DKind::Ref:   return b;
                default:           return DType::top();
            }
        }
        if (a.kind == DKind::Const32) {
            switch (b.kind) {
                case DKind::Const32:
                case DKind::Num32: return DType::num32();
                case DKind::Int:   return DType::d_int();
                case DKind::Float: return DType::d_float();
                default:           return DType::top();
            }
        }
        if (a.kind == DKind::Num32) {
            if (b.kind == DKind::Int || b.kind == DKind::Float) return b;
            return DType::top();
        }
        if (a.kind == DKind::Const64) {
            switch (b.kind) {
                case DKind::Const64:
                case DKind::Num64:  return DType::num64();
                case DKind::Long:   return DType::d_long();
                case DKind::Double: return DType::d_double();
                default:            return DType::top();
            }
        }
        if (a.kind == DKind::Num64) {
            if (b.kind == DKind::Long || b.kind == DKind::Double) return b;
            return DType::top();
        }
        if (a.kind == DKind::Null && b.kind == DKind::Ref) return b;
        if (a.kind == DKind::Ref && b.kind == DKind::Ref) {
            return DType::ref(lca(static_cast<uint32_t>(a.payload), static_cast<uint32_t>(b.payload)));
        }
        return DType::top();
    }

    bool jvm_assignable(DType from, DType to) const {
        if (to.kind == DKind::Top || to.kind == DKind::Bottom) return true;
        if (from == to) return true;
        if (from.kind == DKind::Null && to.kind == DKind::Ref) return true;
        if (from.kind == DKind::Ref && to.kind == DKind::Ref) {
            return is_assignable(static_cast<uint32_t>(from.payload), static_cast<uint32_t>(to.payload));
        }
        return false;
    }

    DType desc_to_dtype(std::string_view desc) {
        if (desc.empty()) return DType::top();
        switch (desc[0]) {
            case 'Z': case 'B': case 'C': case 'S': case 'I': return DType::d_int();
            case 'F': return DType::d_float();
            case 'J': return DType::d_long();
            case 'D': return DType::d_double();
            case 'L':
            case '[': {
                std::string iname = dex_desc_to_internal(desc);
                return iname.empty() ? DType::ref(kTidObject) : DType::ref(intern(iname));
            }
            default:
                return DType::top();
        }
    }
};

struct DalvikSwitchData {
    bool is_packed = false;
    int32_t first_key = 0;
    std::vector<int32_t> keys;
    std::vector<int32_t> target_insns; // index into DalvikInsn array
};

struct DalvikFillData {
    uint16_t elem_width = 0;
    uint32_t size = 0;
    const uint8_t* raw_bytes = nullptr;
};

struct DalvikInsn {
    uint32_t dex_pc = 0;
    uint16_t len = 1;
    uint8_t op = 0;
    uint16_t vA = 0;
    uint16_t vB = 0;
    uint16_t vC = 0;
    int64_t imm = 0;
    uint32_t idx = 0;     // string/type/field/method/call_site/mh idx
    uint32_t idx2 = 0;    // proto_idx for invoke-polymorphic
    int32_t target_insn = -1; // decoded branch target index
    uint16_t argc = 0;
    uint16_t args[5] = {0, 0, 0, 0, 0};
    bool is_range = false;

    int32_t fused_result_reg = -1;
    bool fused_result_wide = false;
    bool fused_into_prev = false;
    bool is_branch_target = false;
    bool is_handler_target = false;
    bool is_try_boundary = false;

    int32_t switch_idx = -1;
    int32_t fill_idx = -1;
};

struct DalvikTry {
    uint32_t start_pc = 0;
    uint32_t end_pc = 0;
    struct Handler {
        uint32_t catch_type_idx = kDexNoIndex; // kDexNoIndex = catch-all
        int32_t target_insn = -1;
    };
    std::vector<Handler> handlers;
};

// Emit big-endian JVM helpers
inline void push_u2(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}
inline void push_u4(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v >> 24));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

void emit_local_load(std::vector<uint8_t>& b, uint8_t base_op, uint8_t short_base, uint16_t idx) {
    if (idx <= 3) {
        b.push_back(static_cast<uint8_t>(short_base + idx));
    } else if (idx <= 255) {
        b.push_back(base_op);
        b.push_back(static_cast<uint8_t>(idx));
    } else {
        b.push_back(0xC4); // wide
        b.push_back(base_op);
        push_u2(b, idx);
    }
}

void emit_iload(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x15, 0x1A, idx); }
void emit_lload(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x16, 0x1E, idx); }
void emit_fload(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x17, 0x22, idx); }
void emit_dload(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x18, 0x26, idx); }
void emit_aload(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x19, 0x2A, idx); }

void emit_istore(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x36, 0x3B, idx); }
void emit_lstore(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x37, 0x3F, idx); }
void emit_fstore(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x38, 0x43, idx); }
void emit_dstore(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x39, 0x47, idx); }
void emit_astore(std::vector<uint8_t>& b, uint16_t idx) { emit_local_load(b, 0x3A, 0x4B, idx); }

void emit_ldc(std::vector<uint8_t>& b, uint16_t cp_idx) {
    if (cp_idx <= 255) {
        b.push_back(0x12);
        b.push_back(static_cast<uint8_t>(cp_idx));
    } else {
        b.push_back(0x13);
        push_u2(b, cp_idx);
    }
}

void emit_ldc2(std::vector<uint8_t>& b, uint16_t cp_idx) {
    b.push_back(0x14);
    push_u2(b, cp_idx);
}

void emit_int_const(std::vector<uint8_t>& b, CpBuilder& cpb, int32_t v) {
    if (v >= -1 && v <= 5) {
        b.push_back(static_cast<uint8_t>(0x03 + v));
    } else if (v >= -128 && v <= 127) {
        b.push_back(0x10);
        b.push_back(static_cast<uint8_t>(static_cast<int8_t>(v)));
    } else if (v >= -32768 && v <= 32767) {
        b.push_back(0x11);
        push_u2(b, static_cast<uint16_t>(static_cast<int16_t>(v)));
    } else {
        emit_ldc(b, cpb.int_val(v));
    }
}

void emit_float_bits_const(std::vector<uint8_t>& b, CpBuilder& cpb, uint32_t bits) {
    if (bits == 0x00000000U) {
        b.push_back(0x0B); // fconst_0 (+0.0f only; -0.0f uses ldc!)
    } else if (bits == 0x3F800000U) {
        b.push_back(0x0C); // fconst_1
    } else if (bits == 0x40000000U) {
        b.push_back(0x0D); // fconst_2
    } else {
        emit_ldc(b, cpb.float_bits(bits));
    }
}

void emit_long_const(std::vector<uint8_t>& b, CpBuilder& cpb, int64_t v) {
    if (v == 0) {
        b.push_back(0x09); // lconst_0
    } else if (v == 1) {
        b.push_back(0x0A); // lconst_1
    } else {
        emit_ldc2(b, cpb.long_val(v));
    }
}

void emit_double_bits_const(std::vector<uint8_t>& b, CpBuilder& cpb, uint64_t bits) {
    if (bits == 0x0000000000000000ULL) {
        b.push_back(0x0E); // dconst_0 (+0.0 only; -0.0 uses ldc2_w!)
    } else if (bits == 0x3FF0000000000000ULL) {
        b.push_back(0x0F); // dconst_1
    } else {
        emit_ldc2(b, cpb.double_bits(bits));
    }
}

void emit_new_array_for_desc(std::vector<uint8_t>& b, CpBuilder& cpb, std::string_view arr_desc) {
    if (arr_desc == "[Z") { b.push_back(0xBC); b.push_back(4); }
    else if (arr_desc == "[C") { b.push_back(0xBC); b.push_back(5); }
    else if (arr_desc == "[F") { b.push_back(0xBC); b.push_back(6); }
    else if (arr_desc == "[D") { b.push_back(0xBC); b.push_back(7); }
    else if (arr_desc == "[B") { b.push_back(0xBC); b.push_back(8); }
    else if (arr_desc == "[S") { b.push_back(0xBC); b.push_back(9); }
    else if (arr_desc == "[I") { b.push_back(0xBC); b.push_back(10); }
    else if (arr_desc == "[J") { b.push_back(0xBC); b.push_back(11); }
    else {
        std::string elem;
        if (arr_desc.size() >= 4 && arr_desc[0] == '[' && arr_desc[1] == 'L' && arr_desc.back() == ';') {
            elem.assign(arr_desc.substr(2, arr_desc.size() - 3));
        } else if (arr_desc.size() >= 2 && arr_desc[0] == '[') {
            elem.assign(arr_desc.substr(1));
        } else {
            elem = "java/lang/Object";
        }
        b.push_back(0xBD); // anewarray
        push_u2(b, cpb.cls_ref(elem));
    }
}

struct JvmOp {
    enum Kind : uint8_t {
        RAW,          // raw JVM bytecode bytes
        GOTO,         // target_label (3 bytes -> 5 bytes goto_w)
        IF_COND,      // cond_op + target_label (3 bytes -> 8 bytes inverted + goto_w)
        TABLESWITCH,  // default_label + low + high + target_labels[]
        LOOKUPSWITCH, // default_label + keys[] + target_labels[]
    } kind = RAW;

    std::vector<uint8_t> bytes;
    uint8_t cond_op = 0;
    bool wide_branch = false;
    int32_t target_label = -1;
    int32_t switch_low = 0;
    std::vector<int32_t> switch_keys;
    std::vector<int32_t> switch_targets;

    // Optional fallthrough StackMapTable locals snapshot for IF_COND (emitted only if widened)
    bool has_fallthrough_locals = false;
    std::vector<DType> fallthrough_locals;

    // Optional label defined at this JvmOp's start PC
    int32_t def_label = -1;
    // Optional: if >= 0, this RAW op begins with 0xBB (`new`) for `new_dex_pc`
    int32_t new_dex_pc = -1;
    // Computed during layout
    uint32_t jvm_pc = 0;
    uint32_t byte_len = 0;
};

struct SmtEntrySpec {
    int32_t label_id = -1;
    std::vector<DType> locals; // full JVM locals [0..max_locals-1]
    bool has_exc_stack = false;
    uint32_t exc_tid = kTidThrowable;
};

struct MethodLowerer {
    const DexFile& dex;
    const ParsedClass& cls;
    const ParsedMethod& method;
    CpBuilder& cpb;
    uint32_t code_off = 0;
    std::string& err;

    uint16_t registers_size = 0;
    uint16_t ins_size = 0;
    uint16_t outs_size = 0;
    uint16_t tries_size = 0;
    uint32_t debug_info_off = 0;
    uint32_t insns_size = 0;
    std::vector<uint16_t> raw_insns;

    uint16_t param_base = 0;
    uint16_t local_offset = 0; // jvm_local(r) = r + local_offset
    uint16_t max_locals = 0;
    uint16_t max_stack = 4;

    bool is_static = false;
    bool is_init = false;
    std::vector<std::string> param_descs;
    std::string ret_desc;

    RefTable rt;
    std::vector<DalvikInsn> insns;
    std::vector<int32_t> pc_to_insn; // -1 invalid, -2 payload
    std::vector<DalvikSwitchData> switches;
    std::vector<DalvikFillData> fills;
    std::vector<DalvikTry> tries;

    // Dataflow state per DalvikInsn
    std::vector<uint8_t> visited;
    std::vector<std::vector<DType>> in_state;
    std::vector<uint8_t> in_uninit_this;
    std::vector<std::vector<DType>> jvm_in; // concrete JVM local type at insn entry
    std::unordered_map<int32_t, uint32_t> handler_catch_tid; // insn_idx -> merged catch tid

    MethodLowerer(const DexFile& d, const ParsedClass& c, const ParsedMethod& m,
                  CpBuilder& cp, uint32_t coff, std::string& e)
        : dex(d), cls(c), method(m), cpb(cp), code_off(coff), err(e), rt(d) {}

    uint16_t jloc(uint16_t dex_reg) const noexcept {
        return static_cast<uint16_t>(dex_reg + local_offset);
    }

    bool fail(const std::string& msg) {
        err = "DEX error in " + cls.name + "." + method.name + method.descriptor + ": " + msg;
        return false;
    }

    static uint8_t invert_jvm_cond_op(uint8_t op) noexcept {
        // 0x99..0x9E (ifeq..ifle), 0x9F..0xA4 (if_icmpeq..if_icmple), and
        // 0xA5..0xA6 (if_acmpeq..if_acmpne) are odd-based pairs;
        // 0xC6..0xC7 (ifnull..ifnonnull) is an even-based pair.
        return (op >= 0xC6U) ? static_cast<uint8_t>(op ^ 1U)
                             : static_cast<uint8_t>(((op - 1U) ^ 1U) + 1U);
    }

    static bool dalvik_op_can_throw(uint8_t op) noexcept {
        switch (op) {
            case 0x1A: case 0x1B: // const-string*
            case 0x1C:            // const-class
            case 0x1D: case 0x1E: // monitor-enter / monitor-exit
            case 0x1F: case 0x20: // check-cast / instance-of
            case 0x21:            // array-length
            case 0x22: case 0x23: // new-instance / new-array
            case 0x24: case 0x25: // filled-new-array*
            case 0x26:            // fill-array-data
            case 0x27:            // throw
            case 0x93: case 0x94: // div-int / rem-int
            case 0x9E: case 0x9F: // div-long / rem-long
            case 0xB3: case 0xB4: // div-int/2addr / rem-int/2addr
            case 0xBE: case 0xBF: // div-long/2addr / rem-long/2addr
            case 0xD3: case 0xD4: // div-int/lit16 / rem-int/lit16
            case 0xDB: case 0xDC: // div-int/lit8 / rem-int/lit8
            case 0xFA: case 0xFB: // invoke-polymorphic*
            case 0xFC: case 0xFD: // invoke-custom*
            case 0xFE: case 0xFF: // const-method-handle / const-method-type
                return true;
            default:
                if (op >= 0x44 && op <= 0x6D) return true; // aget*/aput*/iget*/iput*/sget*/sput*
                if ((op >= 0x6E && op <= 0x72) || (op >= 0x74 && op <= 0x78)) return true; // invoke-*
                return false;
        }
    }

    static uint16_t opcode_len(uint8_t op) {
        switch (op) {
            case 0x00: case 0x01: case 0x04: case 0x07:
            case 0x0A: case 0x0B: case 0x0C: case 0x0D:
            case 0x0E: case 0x0F: case 0x10: case 0x11:
            case 0x12: case 0x1D: case 0x1E: case 0x21:
            case 0x27: case 0x28:
                return 1;
            case 0x02: case 0x05: case 0x08:
            case 0x13: case 0x15: case 0x16: case 0x19:
            case 0x1A: case 0x1C: case 0x1F: case 0x20:
            case 0x22: case 0x23: case 0x29:
            case 0xFE: case 0xFF:
                return 2;
            case 0x03: case 0x06: case 0x09:
            case 0x14: case 0x17: case 0x1B:
            case 0x24: case 0x25: case 0x26:
            case 0x2A: case 0x2B: case 0x2C:
            case 0x6E: case 0x6F: case 0x70: case 0x71: case 0x72:
            case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
            case 0xFC: case 0xFD:
                return 3;
            case 0xFA: case 0xFB:
                return 4;
            case 0x18:
                return 5;
            default:
                if (op >= 0x2D && op <= 0x3D) return 2;
                if (op >= 0x44 && op <= 0x6D) return 2;
                if (op >= 0x7B && op <= 0x8F) return 1;
                if (op >= 0x90 && op <= 0xAF) return 2;
                if (op >= 0xB0 && op <= 0xCF) return 1;
                if (op >= 0xD0 && op <= 0xE2) return 2;
                return 0;
        }
    }

    bool parse_code_header_and_insns() {
        DexCursor c{dex.data, dex.len, code_off, true};
        registers_size = c.u2();
        ins_size = c.u2();
        outs_size = c.u2();
        tries_size = c.u2();
        debug_info_off = c.u4();
        insns_size = c.u4();
        if (!c.ok) return fail("truncated code_item header");
        if (insns_size == 0) return fail("empty code_item insns");
        if (ins_size > registers_size) return fail("ins_size > registers_size");
        if (uint64_t(c.pos) + uint64_t(insns_size) * 2 > dex.len) {
            return fail("code_item insns out of bounds");
        }

        is_static = (method.access_flags & ACC_STATIC) != 0;
        is_init = (method.name == "<init>");
        param_descs = parse_method_param_descs(method.descriptor);
        ret_desc = parse_method_return_desc(method.descriptor);

        uint32_t expected_ins = is_static ? 0 : 1;
        for (const auto& pd : param_descs) expected_ins += (pd == "J" || pd == "D") ? 2u : 1u;
        if (ins_size != expected_ins) {
            return fail("ins_size mismatch with method descriptor");
        }

        param_base = static_cast<uint16_t>(registers_size - ins_size);
        local_offset = (param_base == 0) ? 0 : ins_size;
        if (uint32_t(registers_size) + uint32_t(local_offset) > 65530) {
            return fail("register count exceeds JVM max_locals limit");
        }
        max_locals = static_cast<uint16_t>(registers_size + local_offset);

        size_t insns_byte_off = c.pos;
        raw_insns.resize(insns_size);
        for (uint32_t i = 0; i < insns_size; ++i) raw_insns[i] = c.u2();

        // Parse tries & encoded_catch_handler_list
        if (tries_size > 0) {
            if (insns_size & 1U) {
                /*padding*/ c.u2();
            }
            size_t tries_off = c.pos;
            if (uint64_t(tries_off) + uint64_t(tries_size) * 8 > dex.len) {
                return fail("code_item tries out of bounds");
            }
            size_t handlers_base = tries_off + size_t(tries_size) * 8;
            if (handlers_base >= dex.len) return fail("missing encoded_catch_handler_list");

            // Read tries raw first; resolve handler target_insn after instruction scan
            struct RawTry { uint32_t start; uint32_t end; uint16_t hoff; };
            std::vector<RawTry> raw_tries(tries_size);
            for (uint16_t t = 0; t < tries_size; ++t) {
                uint32_t sa = c.u4();
                uint16_t ic = c.u2();
                uint16_t ho = c.u2();
                if (!c.ok || sa >= insns_size || uint64_t(sa) + uint64_t(ic) > insns_size || ic == 0) {
                    return fail("invalid try_item range");
                }
                raw_tries[t] = {sa, sa + ic, ho};
            }

            // Decode instructions first so we can resolve handler addresses
            if (!decode_instructions(insns_byte_off)) return false;

            tries.reserve(tries_size);
            for (const auto& rt_item : raw_tries) {
                size_t hpos = handlers_base + rt_item.hoff;
                if (hpos >= dex.len) return fail("catch handler offset out of bounds");
                DexCursor hc{dex.data, dex.len, hpos, true};
                int32_t sz = hc.sleb128();
                if (!hc.ok || sz == std::numeric_limits<int32_t>::min()) {
                    return fail("invalid encoded_catch_handler size");
                }
                uint32_t cnt = static_cast<uint32_t>(sz < 0 ? -sz : sz);
                if (cnt > 4096) return fail("excessive catch handler count");
                DalvikTry dt;
                dt.start_pc = rt_item.start;
                dt.end_pc = rt_item.end;
                dt.handlers.reserve(cnt + (sz <= 0 ? 1 : 0));
                for (uint32_t k = 0; k < cnt; ++k) {
                    uint32_t tidx = hc.uleb128();
                    uint32_t addr = hc.uleb128();
                    if (!hc.ok || tidx >= dex.types.size() || addr >= insns_size || pc_to_insn[addr] < 0) {
                        return fail("invalid typed catch handler");
                    }
                    dt.handlers.push_back({tidx, pc_to_insn[addr]});
                    insns[pc_to_insn[addr]].is_handler_target = true;
                }
                if (sz <= 0) {
                    uint32_t addr = hc.uleb128();
                    if (!hc.ok || addr >= insns_size || pc_to_insn[addr] < 0) {
                        return fail("invalid catch-all handler");
                    }
                    dt.handlers.push_back({kDexNoIndex, pc_to_insn[addr]});
                    insns[pc_to_insn[addr]].is_handler_target = true;
                }
                if (pc_to_insn[dt.start_pc] >= 0) insns[pc_to_insn[dt.start_pc]].is_try_boundary = true;
                if (dt.end_pc < insns_size && pc_to_insn[dt.end_pc] >= 0) {
                    insns[pc_to_insn[dt.end_pc]].is_try_boundary = true;
                }
                tries.push_back(std::move(dt));
            }
            return true;
        }

        return decode_instructions(insns_byte_off);
    }

    bool check_reg(uint32_t r) const { return r < registers_size; }
    bool check_wide(uint32_t r) const { return r + 1 < registers_size; }

    bool decode_instructions(size_t insns_byte_off) {
        pc_to_insn.assign(insns_size, -1);
        insns.reserve(insns_size / 2 + 4);

        struct PendingBranch { size_t insn_idx; int64_t target_pc; };
        struct PendingPayload { size_t insn_idx; uint8_t op; int64_t payload_pc; };
        std::vector<PendingBranch> pending_branches;
        std::vector<PendingPayload> pending_payloads;

        uint32_t pc = 0;
        while (pc < insns_size) {
            uint16_t u0 = raw_insns[pc];
            // Pseudo-instruction payloads (0x0100 packed-switch, 0x0200 sparse-switch, 0x0300 fill-array-data)
            if (u0 == 0x0100 || u0 == 0x0200 || u0 == 0x0300) {
                pc_to_insn[pc] = -2;
                if (u0 == 0x0100) {
                    if (pc + 2 > insns_size) return fail("truncated packed-switch-payload");
                    uint32_t sz = raw_insns[pc + 1];
                    uint64_t plen = 4 + uint64_t(sz) * 2;
                    if (pc + plen > insns_size) return fail("truncated packed-switch-payload body");
                    pc += static_cast<uint32_t>(plen);
                } else if (u0 == 0x0200) {
                    if (pc + 2 > insns_size) return fail("truncated sparse-switch-payload");
                    uint32_t sz = raw_insns[pc + 1];
                    uint64_t plen = 2 + uint64_t(sz) * 4;
                    if (pc + plen > insns_size) return fail("truncated sparse-switch-payload body");
                    pc += static_cast<uint32_t>(plen);
                } else {
                    if (pc + 4 > insns_size) return fail("truncated fill-array-data-payload");
                    uint32_t ew = raw_insns[pc + 1];
                    uint32_t sz = uint32_t(raw_insns[pc + 2]) | (uint32_t(raw_insns[pc + 3]) << 16);
                    uint64_t nbytes = uint64_t(sz) * uint64_t(ew);
                    uint64_t plen = 4 + (nbytes + 1) / 2;
                    if (pc + plen > insns_size) return fail("truncated fill-array-data-payload body");
                    pc += static_cast<uint32_t>(plen);
                }
                continue;
            }

            uint8_t op = static_cast<uint8_t>(u0 & 0xFFU);
            uint16_t ilen = opcode_len(op);
            if (ilen == 0) return fail("unknown/unsupported Dalvik opcode 0x" + hex64(op));
            if (pc + ilen > insns_size) return fail("truncated Dalvik instruction");

            size_t cur_idx = insns.size();
            pc_to_insn[pc] = static_cast<int32_t>(cur_idx);
            DalvikInsn di;
            di.dex_pc = pc;
            di.len = ilen;
            di.op = op;

            auto u1 = [&]() -> uint16_t { return raw_insns[pc + 1]; };
            auto u2 = [&]() -> uint16_t { return raw_insns[pc + 2]; };
            auto u3 = [&]() -> uint16_t { return raw_insns[pc + 3]; };
            auto u4 = [&]() -> uint16_t { return raw_insns[pc + 4]; };
            auto s32_at1 = [&]() -> int32_t {
                return static_cast<int32_t>(uint32_t(u1()) | (uint32_t(u2()) << 16));
            };

            auto decode_35c = [&]() -> bool {
                di.argc = (u0 >> 12) & 0xFU;
                if (di.argc > 5) return fail("invalid 35c arg count");
                di.idx = u1();
                uint16_t r = u2();
                di.args[0] = r & 0xFU;
                di.args[1] = (r >> 4) & 0xFU;
                di.args[2] = (r >> 8) & 0xFU;
                di.args[3] = (r >> 12) & 0xFU;
                di.args[4] = (u0 >> 8) & 0xFU;
                for (uint16_t k = 0; k < di.argc; ++k) {
                    if (!check_reg(di.args[k])) return fail("35c register out of bounds");
                }
                return true;
            };
            auto decode_3rc = [&]() -> bool {
                di.is_range = true;
                di.argc = (u0 >> 8) & 0xFFU;
                di.idx = u1();
                di.vC = u2();
                if (di.argc > 0 && uint32_t(di.vC) + uint32_t(di.argc) > registers_size) {
                    return fail("3rc register range out of bounds");
                }
                return true;
            };

            switch (op) {
                case 0x00: // nop
                case 0x0E: // return-void
                    break;
                case 0x01: case 0x04: case 0x07: // move / move-wide / move-object (12x)
                    di.vA = (u0 >> 8) & 0xFU;
                    di.vB = (u0 >> 12) & 0xFU;
                    if (op == 0x04 ? (!check_wide(di.vA) || !check_wide(di.vB))
                                   : (!check_reg(di.vA) || !check_reg(di.vB))) {
                        return fail("move register out of bounds");
                    }
                    break;
                case 0x02: case 0x05: case 0x08: // move/from16 (22x)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.vB = u1();
                    if (op == 0x05 ? (!check_wide(di.vA) || !check_wide(di.vB))
                                   : (!check_reg(di.vA) || !check_reg(di.vB))) {
                        return fail("move/from16 register out of bounds");
                    }
                    break;
                case 0x03: case 0x06: case 0x09: // move/16 (32x)
                    di.vA = u1();
                    di.vB = u2();
                    if (op == 0x06 ? (!check_wide(di.vA) || !check_wide(di.vB))
                                   : (!check_reg(di.vA) || !check_reg(di.vB))) {
                        return fail("move/16 register out of bounds");
                    }
                    break;
                case 0x0A: case 0x0B: case 0x0C: case 0x0D: // move-result* / move-exception (11x)
                case 0x0F: case 0x10: case 0x11:            // return* (11x)
                case 0x1D: case 0x1E: case 0x27:            // monitor-* / throw (11x)
                    di.vA = (u0 >> 8) & 0xFFU;
                    if ((op == 0x0B || op == 0x10) ? !check_wide(di.vA) : !check_reg(di.vA)) {
                        return fail("11x register out of bounds");
                    }
                    break;
                case 0x12: // const/4 (11n)
                    di.vA = (u0 >> 8) & 0xFU;
                    di.imm = static_cast<int32_t>(static_cast<int16_t>(u0 & 0xF000U)) >> 12;
                    if (!check_reg(di.vA)) return fail("const/4 register out of bounds");
                    break;
                case 0x13: // const/16 (21s)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.imm = static_cast<int16_t>(u1());
                    if (!check_reg(di.vA)) return fail("const/16 register out of bounds");
                    break;
                case 0x14: // const (31i)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.imm = s32_at1();
                    if (!check_reg(di.vA)) return fail("const register out of bounds");
                    break;
                case 0x15: // const/high16 (21h)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.imm = static_cast<int32_t>(uint32_t(u1()) << 16);
                    if (!check_reg(di.vA)) return fail("const/high16 register out of bounds");
                    break;
                case 0x16: // const-wide/16 (21s)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.imm = static_cast<int64_t>(static_cast<int16_t>(u1()));
                    if (!check_wide(di.vA)) return fail("const-wide/16 register out of bounds");
                    break;
                case 0x17: // const-wide/32 (31i)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.imm = static_cast<int64_t>(s32_at1());
                    if (!check_wide(di.vA)) return fail("const-wide/32 register out of bounds");
                    break;
                case 0x18: // const-wide (51l)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.imm = static_cast<int64_t>(uint64_t(u1()) |
                                                  (uint64_t(u2()) << 16) |
                                                  (uint64_t(u3()) << 32) |
                                                  (uint64_t(u4()) << 48));
                    if (!check_wide(di.vA)) return fail("const-wide register out of bounds");
                    break;
                case 0x19: // const-wide/high16 (21h)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.imm = static_cast<int64_t>(uint64_t(u1()) << 48);
                    if (!check_wide(di.vA)) return fail("const-wide/high16 register out of bounds");
                    break;
                case 0x1A: // const-string (21c)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.idx = u1();
                    if (!check_reg(di.vA) || di.idx >= dex.strings.size()) return fail("invalid const-string");
                    break;
                case 0x1B: // const-string/jumbo (31c)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.idx = uint32_t(u1()) | (uint32_t(u2()) << 16);
                    if (!check_reg(di.vA) || di.idx >= dex.strings.size()) return fail("invalid const-string/jumbo");
                    break;
                case 0x1C: case 0x1F: case 0x22: // const-class / check-cast / new-instance (21c)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.idx = u1();
                    if (!check_reg(di.vA) || di.idx >= dex.types.size()) return fail("invalid 21c type op");
                    break;
                case 0x20: case 0x23: // instance-of / new-array (22c)
                    di.vA = (u0 >> 8) & 0xFU;
                    di.vB = (u0 >> 12) & 0xFU;
                    di.idx = u1();
                    if (!check_reg(di.vA) || !check_reg(di.vB) || di.idx >= dex.types.size()) {
                        return fail("invalid 22c type op");
                    }
                    break;
                case 0x21: // array-length (12x)
                    di.vA = (u0 >> 8) & 0xFU;
                    di.vB = (u0 >> 12) & 0xFU;
                    if (!check_reg(di.vA) || !check_reg(di.vB)) return fail("array-length reg out of bounds");
                    break;
                case 0x24: // filled-new-array (35c)
                    if (!decode_35c()) return false;
                    if (di.idx >= dex.types.size()) return fail("filled-new-array type out of bounds");
                    break;
                case 0x25: // filled-new-array/range (3rc)
                    if (!decode_3rc()) return false;
                    if (di.idx >= dex.types.size()) return fail("filled-new-array/range type out of bounds");
                    break;
                case 0x26: case 0x2B: case 0x2C: // fill-array-data / packed-switch / sparse-switch (31t)
                    di.vA = (u0 >> 8) & 0xFFU;
                    if (!check_reg(di.vA)) return fail("31t register out of bounds");
                    pending_payloads.push_back({cur_idx, op, int64_t(pc) + int64_t(s32_at1())});
                    break;
                case 0x28: { // goto (10t)
                    int8_t off = static_cast<int8_t>(u0 >> 8);
                    pending_branches.push_back({cur_idx, int64_t(pc) + int64_t(off)});
                    break;
                }
                case 0x29: { // goto/16 (20t)
                    int16_t off = static_cast<int16_t>(u1());
                    pending_branches.push_back({cur_idx, int64_t(pc) + int64_t(off)});
                    break;
                }
                case 0x2A: // goto/32 (30t)
                    pending_branches.push_back({cur_idx, int64_t(pc) + int64_t(s32_at1())});
                    break;
                case 0x2D: case 0x2E: case 0x2F: case 0x30: case 0x31: { // cmp* (23x)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.vB = u1() & 0xFFU;
                    di.vC = (u1() >> 8) & 0xFFU;
                    bool wide = (op >= 0x2F);
                    if (!check_reg(di.vA) || (wide ? (!check_wide(di.vB) || !check_wide(di.vC))
                                                   : (!check_reg(di.vB) || !check_reg(di.vC)))) {
                        return fail("cmp* register out of bounds");
                    }
                    break;
                }
                case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37: { // if-xx (22t)
                    di.vA = (u0 >> 8) & 0xFU;
                    di.vB = (u0 >> 12) & 0xFU;
                    if (!check_reg(di.vA) || !check_reg(di.vB)) return fail("if-xx reg out of bounds");
                    pending_branches.push_back({cur_idx, int64_t(pc) + int64_t(static_cast<int16_t>(u1()))});
                    break;
                }
                case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: { // if-xxz (21t)
                    di.vA = (u0 >> 8) & 0xFFU;
                    if (!check_reg(di.vA)) return fail("if-xxz reg out of bounds");
                    pending_branches.push_back({cur_idx, int64_t(pc) + int64_t(static_cast<int16_t>(u1()))});
                    break;
                }
                case 0x6E: case 0x6F: case 0x70: case 0x71: case 0x72: // invoke-* (35c)
                    if (!decode_35c()) return false;
                    if (di.idx >= dex.methods.size()) return fail("invoke-* method_idx out of bounds");
                    break;
                case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: // invoke-*/range (3rc)
                    if (!decode_3rc()) return false;
                    if (di.idx >= dex.methods.size()) return fail("invoke-*/range method_idx out of bounds");
                    break;
                case 0xFA: // invoke-polymorphic (45cc)
                    if (!decode_35c()) return false;
                    di.idx2 = u3();
                    if (di.idx >= dex.methods.size() || di.idx2 >= dex.protos.size()) {
                        return fail("invoke-polymorphic index out of bounds");
                    }
                    break;
                case 0xFB: // invoke-polymorphic/range (4rcc)
                    if (!decode_3rc()) return false;
                    di.idx2 = u3();
                    if (di.idx >= dex.methods.size() || di.idx2 >= dex.protos.size()) {
                        return fail("invoke-polymorphic/range index out of bounds");
                    }
                    break;
                case 0xFC: // invoke-custom (35c)
                    if (!decode_35c()) return false;
                    if (di.idx >= dex.call_sites.size()) return fail("invoke-custom call_site_idx out of bounds");
                    break;
                case 0xFD: // invoke-custom/range (3rc)
                    if (!decode_3rc()) return false;
                    if (di.idx >= dex.call_sites.size()) return fail("invoke-custom/range call_site_idx out of bounds");
                    break;
                case 0xFE: // const-method-handle (21c)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.idx = u1();
                    if (!check_reg(di.vA) || di.idx >= dex.method_handles.size()) {
                        return fail("invalid const-method-handle");
                    }
                    break;
                case 0xFF: // const-method-type (21c)
                    di.vA = (u0 >> 8) & 0xFFU;
                    di.idx = u1();
                    if (!check_reg(di.vA) || di.idx >= dex.protos.size()) {
                        return fail("invalid const-method-type");
                    }
                    break;
                default:
                    if (op >= 0x44 && op <= 0x51) { // aget* / aput* (23x)
                        di.vA = (u0 >> 8) & 0xFFU;
                        di.vB = u1() & 0xFFU;
                        di.vC = (u1() >> 8) & 0xFFU;
                        bool wide = (op == 0x45 || op == 0x4C);
                        if ((wide ? !check_wide(di.vA) : !check_reg(di.vA)) ||
                            !check_reg(di.vB) || !check_reg(di.vC)) {
                            return fail("aget/aput register out of bounds");
                        }
                    } else if (op >= 0x52 && op <= 0x5F) { // iget* / iput* (22c)
                        di.vA = (u0 >> 8) & 0xFU;
                        di.vB = (u0 >> 12) & 0xFU;
                        di.idx = u1();
                        bool wide = (op == 0x53 || op == 0x5A);
                        if ((wide ? !check_wide(di.vA) : !check_reg(di.vA)) ||
                            !check_reg(di.vB) || di.idx >= dex.fields.size()) {
                            return fail("iget/iput invalid operand");
                        }
                    } else if (op >= 0x60 && op <= 0x6D) { // sget* / sput* (21c)
                        di.vA = (u0 >> 8) & 0xFFU;
                        di.idx = u1();
                        bool wide = (op == 0x61 || op == 0x68);
                        if ((wide ? !check_wide(di.vA) : !check_reg(di.vA)) ||
                            di.idx >= dex.fields.size()) {
                            return fail("sget/sput invalid operand");
                        }
                    } else if (op >= 0x7B && op <= 0x8F) { // unary / conversions (12x)
                        di.vA = (u0 >> 8) & 0xFU;
                        di.vB = (u0 >> 12) & 0xFU;
                        bool dst_w = (op == 0x7D || op == 0x7E || op == 0x80 || op == 0x81 ||
                                      op == 0x83 || op == 0x86 || op == 0x88 || op == 0x89 || op == 0x8B);
                        bool src_w = (op == 0x7D || op == 0x7E || op == 0x80 || op == 0x84 ||
                                      op == 0x85 || op == 0x86 || op == 0x8A || op == 0x8B || op == 0x8C);
                        if ((dst_w ? !check_wide(di.vA) : !check_reg(di.vA)) ||
                            (src_w ? !check_wide(di.vB) : !check_reg(di.vB))) {
                            return fail("unary op register out of bounds");
                        }
                    } else if (op >= 0x90 && op <= 0xAF) { // binop (23x)
                        di.vA = (u0 >> 8) & 0xFFU;
                        di.vB = u1() & 0xFFU;
                        di.vC = (u1() >> 8) & 0xFFU;
                        bool is_lshift = (op >= 0xA3 && op <= 0xA5);
                        bool wide = (op >= 0x9B && op <= 0xA5) || (op >= 0xAB && op <= 0xAF);
                        if ((wide ? !check_wide(di.vA) : !check_reg(di.vA)) ||
                            (wide ? !check_wide(di.vB) : !check_reg(di.vB)) ||
                            ((wide && !is_lshift) ? !check_wide(di.vC) : !check_reg(di.vC))) {
                            return fail("binop register out of bounds");
                        }
                    } else if (op >= 0xB0 && op <= 0xCF) { // binop/2addr (12x)
                        di.vA = (u0 >> 8) & 0xFU;
                        di.vB = (u0 >> 12) & 0xFU;
                        bool is_lshift = (op >= 0xC3 && op <= 0xC5);
                        bool wide = (op >= 0xBB && op <= 0xC5) || (op >= 0xCB && op <= 0xCF);
                        if ((wide ? !check_wide(di.vA) : !check_reg(di.vA)) ||
                            ((wide && !is_lshift) ? !check_wide(di.vB) : !check_reg(di.vB))) {
                            return fail("binop/2addr register out of bounds");
                        }
                    } else if (op >= 0xD0 && op <= 0xD7) { // binop/lit16 (22s)
                        di.vA = (u0 >> 8) & 0xFU;
                        di.vB = (u0 >> 12) & 0xFU;
                        di.imm = static_cast<int16_t>(u1());
                        if (!check_reg(di.vA) || !check_reg(di.vB)) return fail("binop/lit16 reg out of bounds");
                    } else if (op >= 0xD8 && op <= 0xE2) { // binop/lit8 (22b)
                        di.vA = (u0 >> 8) & 0xFFU;
                        di.vB = u1() & 0xFFU;
                        di.imm = static_cast<int8_t>(u1() >> 8);
                        if (!check_reg(di.vA) || !check_reg(di.vB)) return fail("binop/lit8 reg out of bounds");
                    } else {
                        return fail("unhandled Dalvik opcode");
                    }
                    break;
            }

            insns.push_back(di);
            pc += ilen;
        }

        // Resolve branch targets
        for (const auto& pb : pending_branches) {
            if (pb.target_pc < 0 || pb.target_pc >= int64_t(insns_size) ||
                pc_to_insn[static_cast<size_t>(pb.target_pc)] < 0) {
                return fail("branch target out of bounds or not an instruction");
            }
            int32_t ti = pc_to_insn[static_cast<size_t>(pb.target_pc)];
            if (insns[ti].op == 0x0D) return fail("branch targets move-exception");
            insns[pb.insn_idx].target_insn = ti;
            insns[ti].is_branch_target = true;
        }

        // Resolve switch & fill-array-data payloads
        for (const auto& pp : pending_payloads) {
            if (pp.payload_pc < 0 || pp.payload_pc >= int64_t(insns_size) ||
                pc_to_insn[static_cast<size_t>(pp.payload_pc)] != -2) {
                return fail("payload target out of bounds or not a pseudo-instruction");
            }
            uint32_t ppc = static_cast<uint32_t>(pp.payload_pc);
            uint32_t src_pc = insns[pp.insn_idx].dex_pc;
            if (pp.op == 0x2B) { // packed-switch
                if (ppc + 4 > insns_size || raw_insns[ppc] != 0x0100) {
                    return fail("invalid packed-switch-payload");
                }
                uint16_t sz = raw_insns[ppc + 1];
                if (uint64_t(ppc) + 4 + uint64_t(sz) * 2 > insns_size) {
                    return fail("truncated packed-switch-payload");
                }
                int32_t first_key = static_cast<int32_t>(uint32_t(raw_insns[ppc + 2]) |
                                                         (uint32_t(raw_insns[ppc + 3]) << 16));
                DalvikSwitchData sw;
                sw.is_packed = true;
                sw.first_key = first_key;
                sw.target_insns.reserve(sz);
                for (uint16_t k = 0; k < sz; ++k) {
                    int32_t rel = static_cast<int32_t>(uint32_t(raw_insns[ppc + 4 + k * 2]) |
                                                       (uint32_t(raw_insns[ppc + 5 + k * 2]) << 16));
                    int64_t dst = int64_t(src_pc) + int64_t(rel);
                    if (dst < 0 || dst >= int64_t(insns_size) || pc_to_insn[static_cast<size_t>(dst)] < 0) {
                        return fail("packed-switch target out of bounds");
                    }
                    int32_t ti = pc_to_insn[static_cast<size_t>(dst)];
                    if (insns[ti].op == 0x0D) return fail("packed-switch targets move-exception");
                    sw.target_insns.push_back(ti);
                    insns[ti].is_branch_target = true;
                }
                insns[pp.insn_idx].switch_idx = static_cast<int32_t>(switches.size());
                switches.push_back(std::move(sw));
            } else if (pp.op == 0x2C) { // sparse-switch
                if (ppc + 2 > insns_size || raw_insns[ppc] != 0x0200) {
                    return fail("invalid sparse-switch-payload");
                }
                uint16_t sz = raw_insns[ppc + 1];
                if (uint64_t(ppc) + 2 + uint64_t(sz) * 4 > insns_size) {
                    return fail("truncated sparse-switch-payload");
                }
                DalvikSwitchData sw;
                sw.is_packed = false;
                sw.keys.reserve(sz);
                sw.target_insns.reserve(sz);
                uint32_t tbase = ppc + 2 + uint32_t(sz) * 2;
                for (uint16_t k = 0; k < sz; ++k) {
                    int32_t key = static_cast<int32_t>(uint32_t(raw_insns[ppc + 2 + k * 2]) |
                                                       (uint32_t(raw_insns[ppc + 3 + k * 2]) << 16));
                    int32_t rel = static_cast<int32_t>(uint32_t(raw_insns[tbase + k * 2]) |
                                                       (uint32_t(raw_insns[tbase + k * 2 + 1]) << 16));
                    int64_t dst = int64_t(src_pc) + int64_t(rel);
                    if (dst < 0 || dst >= int64_t(insns_size) || pc_to_insn[static_cast<size_t>(dst)] < 0) {
                        return fail("sparse-switch target out of bounds");
                    }
                    int32_t ti = pc_to_insn[static_cast<size_t>(dst)];
                    if (insns[ti].op == 0x0D) return fail("sparse-switch targets move-exception");
                    sw.keys.push_back(key);
                    sw.target_insns.push_back(ti);
                    insns[ti].is_branch_target = true;
                }
                insns[pp.insn_idx].switch_idx = static_cast<int32_t>(switches.size());
                switches.push_back(std::move(sw));
            } else if (pp.op == 0x26) { // fill-array-data
                if (ppc + 4 > insns_size || raw_insns[ppc] != 0x0300) {
                    return fail("invalid fill-array-data-payload");
                }
                uint16_t ew = raw_insns[ppc + 1];
                uint32_t sz = uint32_t(raw_insns[ppc + 2]) | (uint32_t(raw_insns[ppc + 3]) << 16);
                if (ew != 1 && ew != 2 && ew != 4 && ew != 8) {
                    return fail("invalid fill-array-data element width");
                }
                uint64_t nbytes = uint64_t(sz) * uint64_t(ew);
                if (uint64_t(ppc) + 4 + (nbytes + 1) / 2 > insns_size) {
                    return fail("truncated fill-array-data-payload");
                }
                DalvikFillData fd;
                fd.elem_width = ew;
                fd.size = sz;
                fd.raw_bytes = dex.data + insns_byte_off + size_t(ppc + 4) * 2;
                insns[pp.insn_idx].fill_idx = static_cast<int32_t>(fills.size());
                fills.push_back(fd);
            }
        }

        // Pair invoke-* / filled-new-array* with immediately following move-result*
        for (size_t i = 0; i + 1 < insns.size(); ++i) {
            uint8_t op = insns[i].op;
            bool produces_result =
                (op == 0x24 || op == 0x25 ||
                 (op >= 0x6E && op <= 0x72) || (op >= 0x74 && op <= 0x78) ||
                 op == 0xFA || op == 0xFB || op == 0xFC || op == 0xFD);
            if (!produces_result) continue;
            uint8_t nop = insns[i + 1].op;
            if ((nop == 0x0A || nop == 0x0B || nop == 0x0C) &&
                !insns[i + 1].is_branch_target && !insns[i + 1].is_handler_target) {
                insns[i].fused_result_reg = insns[i + 1].vA;
                insns[i].fused_result_wide = (nop == 0x0B);
                insns[i + 1].fused_into_prev = true;
            }
        }

        // Mark fallthrough targets after switches as branch targets (for default case)
        for (size_t i = 0; i < insns.size(); ++i) {
            if ((insns[i].op == 0x2B || insns[i].op == 0x2C) && i + 1 < insns.size()) {
                insns[i + 1].is_branch_target = true;
            }
        }
        if (insns.empty()) return fail("code_item contains no executable instructions");
        return true;
    }

    // Write a single-slot or wide-slot value into a Dalvik register state, invalidating overlapped wide halves.
    static void set_reg1(std::vector<DType>& st, uint16_t r, DType v) {
        if (r > 0 && st[r - 1].is_wide_lo()) st[r - 1] = DType::top();
        if (st[r].is_wide_lo() && size_t(r) + 1 < st.size()) st[r + 1] = DType::top();
        st[r] = v;
    }

    static void set_reg2(std::vector<DType>& st, uint16_t r, DType lo) {
        if (r > 0 && st[r - 1].is_wide_lo()) st[r - 1] = DType::top();
        if (size_t(r) + 2 < st.size() && st[r + 1].is_wide_lo()) st[r + 2] = DType::top();
        st[r] = lo;
        st[r + 1] = DType::wide_hi();
    }

    bool get_invoke_info(const DalvikInsn& di, std::string& owner_out, std::string& name_out,
                         std::string& desc_out, std::string& ret_out,
                         std::vector<std::string>& params_out, bool& is_static_call,
                         uint16_t& cp_indy_out) {
        cp_indy_out = 0;
        if (di.op == 0xFC || di.op == 0xFD) {
            if (!cpb.add_call_site(dex, di.idx, cp_indy_out, desc_out)) {
                return fail("invalid call_site_item for invoke-custom");
            }
            is_static_call = true;
            params_out = parse_method_param_descs(desc_out);
            ret_out = parse_method_return_desc(desc_out);
            return true;
        }
        const auto& m = dex.methods[di.idx];
        const auto& p = (di.op == 0xFA || di.op == 0xFB) ? dex.protos[di.idx2] : dex.protos[m.proto_idx];
        owner_out = m.owner_internal;
        name_out = m.name;
        desc_out = p.desc;
        ret_out = p.ret_desc;
        params_out = p.param_descs;
        is_static_call = (di.op == 0x71 || di.op == 0x77);
        return true;
    }

    uint16_t invoke_arg_reg(const DalvikInsn& di, uint16_t pos) const {
        return di.is_range ? static_cast<uint16_t>(di.vC + pos) : di.args[pos];
    }

    // -----------------------------------------------------------------------
    // Phase A + B: Forward dataflow + backward Num32/Num64 resolution
    // -----------------------------------------------------------------------
    bool run_type_inference() {
        const size_t n = insns.size();
        visited.assign(n, 0);
        in_state.assign(n, std::vector<DType>(registers_size, DType::bottom()));
        in_uninit_this.assign(n, 0);

        // Build initial entry state at insn 0
        auto& st0 = in_state[0];
        st0.assign(registers_size, DType::top());
        uint16_t r = param_base;
        if (!is_static) {
            if (is_init && cls.name != "java/lang/Object") {
                st0[r++] = DType::uninit_this();
                in_uninit_this[0] = 1;
            } else {
                st0[r++] = DType::ref(rt.intern(cls.name));
            }
        }
        for (const auto& pd : param_descs) {
            DType dt = rt.desc_to_dtype(pd);
            if (dt.is_wide_lo()) {
                st0[r] = dt;
                st0[r + 1] = DType::wide_hi();
                r += 2;
            } else {
                st0[r++] = dt;
            }
        }

        // Precompute covering try indices per instruction for fast lookup
        std::vector<std::vector<uint32_t>> insn_tries(n);
        for (uint32_t ti = 0; ti < tries.size(); ++ti) {
            const auto& tr = tries[ti];
            for (size_t i = 0; i < n; ++i) {
                if (insns[i].dex_pc >= tr.start_pc && insns[i].dex_pc < tr.end_pc) {
                    insn_tries[i].push_back(ti);
                }
            }
        }

        std::vector<uint8_t> in_wl(n, 0);
        std::vector<size_t> wl;
        wl.reserve(n);
        auto enqueue = [&](size_t idx) {
            if (!in_wl[idx]) {
                in_wl[idx] = 1;
                wl.push_back(idx);
            }
        };

        auto merge_into = [&](size_t dst, const std::vector<DType>& st, uint8_t uflag) {
            if (!visited[dst]) {
                visited[dst] = 1;
                in_state[dst] = st;
                in_uninit_this[dst] = uflag;
                enqueue(dst);
                return;
            }
            bool changed = false;
            auto& dst_st = in_state[dst];
            for (uint16_t k = 0; k < registers_size; ++k) {
                DType joined = rt.join_dtype(dst_st[k], st[k]);
                if (joined != dst_st[k]) {
                    dst_st[k] = joined;
                    changed = true;
                }
            }
            if (uflag && !in_uninit_this[dst]) {
                in_uninit_this[dst] = 1;
                changed = true;
            }
            if (changed) enqueue(dst);
        };

        if (insns[0].op == 0x0D) return fail("method entry is move-exception");
        visited[0] = 1;
        enqueue(0);

        std::vector<DType> out;
        std::vector<std::string> inv_params;
        while (!wl.empty()) {
            size_t i = wl.back();
            wl.pop_back();
            in_wl[i] = 0;
            const DalvikInsn& di = insns[i];
            if (di.fused_into_prev) continue;

            // Propagate pre-state to covering exception handlers ONLY for throwing instructions
            if (dalvik_op_can_throw(di.op)) {
                for (uint32_t ti : insn_tries[i]) {
                    for (const auto& h : tries[ti].handlers) {
                        uint32_t ctid = kTidThrowable;
                        if (h.catch_type_idx != kDexNoIndex) {
                            std::string cname = dex_desc_to_internal(dex.types[h.catch_type_idx]);
                            if (cname.empty()) return fail("invalid non-class catch handler type");
                            ctid = rt.intern(cname);
                        }
                        auto hit = handler_catch_tid.find(h.target_insn);
                        if (hit == handler_catch_tid.end()) {
                            handler_catch_tid.emplace(h.target_insn, ctid);
                        } else {
                            uint32_t merged = rt.lca(hit->second, ctid);
                            if (merged != hit->second) {
                                hit->second = merged;
                                enqueue(static_cast<size_t>(h.target_insn));
                            }
                        }
                        merge_into(static_cast<size_t>(h.target_insn), in_state[i], in_uninit_this[i]);
                    }
                }
            }

            out = in_state[i];
            uint8_t out_u = in_uninit_this[i];
            bool falls_through = true;
            size_t next_i = (di.fused_result_reg >= 0) ? (i + 2) : (i + 1);

            switch (di.op) {
                case 0x00: break; // nop
                case 0x01: case 0x02: case 0x03: // move*
                    set_reg1(out, di.vA, in_state[i][di.vB]);
                    break;
                case 0x04: case 0x05: case 0x06: // move-wide*
                    set_reg2(out, di.vA, in_state[i][di.vB]);
                    break;
                case 0x07: case 0x08: case 0x09: { // move-object*
                    DType src = in_state[i][di.vB];
                    if (src.kind == DKind::Zero32) src = DType::d_null();
                    set_reg1(out, di.vA, src);
                    break;
                }
                case 0x0D: { // move-exception
                    auto hit = handler_catch_tid.find(static_cast<int32_t>(i));
                    uint32_t ctid = (hit != handler_catch_tid.end()) ? hit->second : kTidThrowable;
                    set_reg1(out, di.vA, DType::ref(ctid));
                    break;
                }
                case 0x0E: case 0x0F: case 0x10: case 0x11: case 0x27: // return* / throw
                    falls_through = false;
                    break;
                case 0x12: case 0x13: case 0x14: case 0x15: { // const* 32-bit
                    uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(di.imm));
                    set_reg1(out, di.vA, bits == 0 ? DType::zero32() : DType::const32(bits));
                    break;
                }
                case 0x16: case 0x17: case 0x18: case 0x19: // const-wide*
                    set_reg2(out, di.vA, DType::const64(static_cast<uint64_t>(di.imm)));
                    break;
                case 0x1A: case 0x1B: // const-string*
                    set_reg1(out, di.vA, DType::ref(kTidString));
                    break;
                case 0x1C: // const-class
                    set_reg1(out, di.vA, DType::ref(kTidClass));
                    break;
                case 0x1D: case 0x1E: // monitor-enter / exit
                    break;
                case 0x1F: { // check-cast
                    std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                    set_reg1(out, di.vA, DType::ref(iname.empty() ? kTidObject : rt.intern(iname)));
                    break;
                }
                case 0x20: // instance-of
                case 0x21: // array-length
                    set_reg1(out, di.vA, DType::d_int());
                    break;
                case 0x22: { // new-instance
                    DType u = DType::uninit(di.dex_pc);
                    for (auto& slot : out) {
                        if (slot == u) slot = DType::top();
                    }
                    set_reg1(out, di.vA, u);
                    break;
                }
                case 0x23: { // new-array
                    std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                    set_reg1(out, di.vA, DType::ref(iname.empty() ? kTidObjArray : rt.intern(iname)));
                    break;
                }
                case 0x24: case 0x25: { // filled-new-array*
                    if (di.fused_result_reg >= 0) {
                        std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                        set_reg1(out, static_cast<uint16_t>(di.fused_result_reg),
                                 DType::ref(iname.empty() ? kTidObjArray : rt.intern(iname)));
                    }
                    break;
                }
                case 0x26: break; // fill-array-data
                case 0x28: case 0x29: case 0x2A: // goto*
                    falls_through = false;
                    merge_into(static_cast<size_t>(di.target_insn), out, out_u);
                    break;
                case 0x2B: case 0x2C: { // packed-switch / sparse-switch
                    const auto& sw = switches[static_cast<size_t>(di.switch_idx)];
                    for (int32_t ti : sw.target_insns) {
                        merge_into(static_cast<size_t>(ti), out, out_u);
                    }
                    break;
                }
                case 0x2D: case 0x2E: case 0x2F: case 0x30: case 0x31: // cmp*
                    set_reg1(out, di.vA, DType::d_int());
                    break;
                case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37:
                case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: // if-*
                    merge_into(static_cast<size_t>(di.target_insn), out, out_u);
                    break;
                case 0x44: { // aget (I or F)
                    DType arr = in_state[i][di.vB];
                    if (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[F") {
                        set_reg1(out, di.vA, DType::d_float());
                    } else if (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[I") {
                        set_reg1(out, di.vA, DType::d_int());
                    } else {
                        set_reg1(out, di.vA, DType::num32());
                    }
                    break;
                }
                case 0x45: { // aget-wide (J or D)
                    DType arr = in_state[i][di.vB];
                    if (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[D") {
                        set_reg2(out, di.vA, DType::d_double());
                    } else if (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[J") {
                        set_reg2(out, di.vA, DType::d_long());
                    } else {
                        set_reg2(out, di.vA, DType::num64());
                    }
                    break;
                }
                case 0x46: { // aget-object
                    DType arr = in_state[i][di.vB];
                    if (arr.kind == DKind::Null || arr.kind == DKind::Zero32) {
                        set_reg1(out, di.vA, DType::d_null());
                    } else if (arr.kind == DKind::Ref) {
                        const std::string& an = rt.name_of(static_cast<uint32_t>(arr.payload));
                        if (an.size() >= 4 && an[0] == '[' && an[1] == 'L' && an.back() == ';') {
                            set_reg1(out, di.vA, DType::ref(rt.intern(an.substr(2, an.size() - 3))));
                        } else if (an.size() >= 2 && an[0] == '[' && an[1] == '[') {
                            set_reg1(out, di.vA, DType::ref(rt.intern(an.substr(1))));
                        } else {
                            set_reg1(out, di.vA, DType::ref(kTidObject));
                        }
                    } else {
                        set_reg1(out, di.vA, DType::ref(kTidObject));
                    }
                    break;
                }
                case 0x47: case 0x48: case 0x49: case 0x4A: // aget-boolean/byte/char/short
                    set_reg1(out, di.vA, DType::d_int());
                    break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: case 0x50: case 0x51: // aput*
                    break;
                case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: // iget*
                case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: { // sget*
                    DType ft = rt.desc_to_dtype(dex.fields[di.idx].type_desc);
                    if (ft.is_wide_lo()) set_reg2(out, di.vA, ft);
                    else set_reg1(out, di.vA, ft);
                    break;
                }
                case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: // iput*
                case 0x67: case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: // sput*
                    break;
                case 0x6E: case 0x6F: case 0x70: case 0x71: case 0x72:
                case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
                case 0xFA: case 0xFB: case 0xFC: case 0xFD: {
                    std::string owner, mname, mdesc, mret;
                    bool st_call = false;
                    uint16_t cp_indy = 0;
                    if (!get_invoke_info(di, owner, mname, mdesc, mret, inv_params, st_call, cp_indy)) {
                        return false;
                    }
                    if (!st_call && (di.op == 0x70 || di.op == 0x76) && mname == "<init>" && di.argc >= 1) {
                        uint16_t recv_r = invoke_arg_reg(di, 0);
                        DType rv = in_state[i][recv_r];
                        if (rv.kind == DKind::UninitThis) {
                            DType init_self = DType::ref(rt.intern(cls.name));
                            for (auto& slot : out) {
                                if (slot.kind == DKind::UninitThis) slot = init_self;
                            }
                            out_u = 0;
                        } else if (rv.kind == DKind::Uninit) {
                            if (owner.empty()) return fail("invalid constructor invoke owner");
                            DType init_obj = DType::ref(rt.intern(owner));
                            for (auto& slot : out) {
                                if (slot == rv) slot = init_obj;
                            }
                        }
                    }
                    if (di.fused_result_reg >= 0 && mret != "V") {
                        DType rdt = rt.desc_to_dtype(mret);
                        if (rdt.is_wide_lo()) {
                            if (!check_wide(static_cast<uint16_t>(di.fused_result_reg))) {
                                return fail("move-result-wide register out of bounds");
                            }
                            set_reg2(out, static_cast<uint16_t>(di.fused_result_reg), rdt);
                        } else {
                            set_reg1(out, static_cast<uint16_t>(di.fused_result_reg), rdt);
                        }
                    }
                    break;
                }
                case 0xFE: set_reg1(out, di.vA, DType::ref(kTidMethodHandle)); break;
                case 0xFF: set_reg1(out, di.vA, DType::ref(kTidMethodType)); break;
                default:
                    if (di.op >= 0x7B && di.op <= 0x8F) { // unary / conversions
                        switch (di.op) {
                            case 0x7B: case 0x7C: case 0x84: case 0x87: case 0x8A:
                            case 0x8D: case 0x8E: case 0x8F:
                                set_reg1(out, di.vA, DType::d_int()); break;
                            case 0x7D: case 0x7E: case 0x81: case 0x88: case 0x8B:
                                set_reg2(out, di.vA, DType::d_long()); break;
                            case 0x7F: case 0x82: case 0x85: case 0x8C:
                                set_reg1(out, di.vA, DType::d_float()); break;
                            case 0x80: case 0x83: case 0x86: case 0x89:
                                set_reg2(out, di.vA, DType::d_double()); break;
                            default: break;
                        }
                    } else if (di.op >= 0x90 && di.op <= 0xAF) {
                        if (di.op <= 0x9A) set_reg1(out, di.vA, DType::d_int());
                        else if (di.op <= 0xA5) set_reg2(out, di.vA, DType::d_long());
                        else if (di.op <= 0xAA) set_reg1(out, di.vA, DType::d_float());
                        else set_reg2(out, di.vA, DType::d_double());
                    } else if (di.op >= 0xB0 && di.op <= 0xCF) {
                        if (di.op <= 0xBA) set_reg1(out, di.vA, DType::d_int());
                        else if (di.op <= 0xC5) set_reg2(out, di.vA, DType::d_long());
                        else if (di.op <= 0xCA) set_reg1(out, di.vA, DType::d_float());
                        else set_reg2(out, di.vA, DType::d_double());
                    } else if (di.op >= 0xD0 && di.op <= 0xE2) {
                        set_reg1(out, di.vA, DType::d_int());
                    }
                    break;
            }

            if (falls_through) {
                if (next_i >= n) return fail("reachable Dalvik control falls off end of code");
                if (insns[next_i].op == 0x0D) return fail("control falls through into move-exception");
                merge_into(next_i, out, out_u);
            }
        }

        // Phase B: Resolve any Num32 / Num64 via backward demand propagation.
        bool has_ambig = false;
        for (size_t i = 0; i < n && !has_ambig; ++i) {
            if (!visited[i]) continue;
            for (const auto& dt : in_state[i]) {
                if (dt.kind == DKind::Num32 || dt.kind == DKind::Num64) {
                    has_ambig = true;
                    break;
                }
            }
        }
        if (has_ambig) {
            resolve_ambig_numeric(insn_tries);
            // Re-run forward merge fixpoint so any newly resolved Int/Float or Long/Double
            // conflicts with previously joined concrete types widen cleanly to Top.
            for (size_t i = 0; i < n; ++i) {
                if (visited[i] && !insns[i].fused_into_prev) enqueue(i);
            }
            while (!wl.empty()) {
                size_t i = wl.back();
                wl.pop_back();
                in_wl[i] = 0;
                const DalvikInsn& di = insns[i];
                if (di.fused_into_prev) continue;
                if (dalvik_op_can_throw(di.op)) {
                    for (uint32_t ti : insn_tries[i]) {
                        for (const auto& h : tries[ti].handlers) {
                            merge_into(static_cast<size_t>(h.target_insn), in_state[i], in_uninit_this[i]);
                        }
                    }
                }
                out = in_state[i];
                uint8_t out_u = in_uninit_this[i];
                bool falls_through = true;
                size_t next_i = (di.fused_result_reg >= 0) ? (i + 2) : (i + 1);
                switch (di.op) {
                    case 0x01: case 0x02: case 0x03: set_reg1(out, di.vA, in_state[i][di.vB]); break;
                    case 0x04: case 0x05: case 0x06: set_reg2(out, di.vA, in_state[i][di.vB]); break;
                    case 0x07: case 0x08: case 0x09: {
                        DType src = in_state[i][di.vB];
                        if (src.kind == DKind::Zero32) src = DType::d_null();
                        set_reg1(out, di.vA, src);
                        break;
                    }
                    case 0x0D: {
                        auto hit = handler_catch_tid.find(static_cast<int32_t>(i));
                        uint32_t ctid = (hit != handler_catch_tid.end()) ? hit->second : kTidThrowable;
                        set_reg1(out, di.vA, DType::ref(ctid));
                        break;
                    }
                    case 0x0E: case 0x0F: case 0x10: case 0x11: case 0x27:
                        falls_through = false; break;
                    case 0x12: case 0x13: case 0x14: case 0x15: {
                        uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(di.imm));
                        set_reg1(out, di.vA, bits == 0 ? DType::zero32() : DType::const32(bits));
                        break;
                    }
                    case 0x16: case 0x17: case 0x18: case 0x19:
                        set_reg2(out, di.vA, DType::const64(static_cast<uint64_t>(di.imm))); break;
                    case 0x1A: case 0x1B: set_reg1(out, di.vA, DType::ref(kTidString)); break;
                    case 0x1C: set_reg1(out, di.vA, DType::ref(kTidClass)); break;
                    case 0x1F: {
                        std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                        set_reg1(out, di.vA, DType::ref(iname.empty() ? kTidObject : rt.intern(iname)));
                        break;
                    }
                    case 0x20: case 0x21: case 0x2D: case 0x2E: case 0x2F: case 0x30: case 0x31:
                    case 0x47: case 0x48: case 0x49: case 0x4A:
                        set_reg1(out, di.vA, DType::d_int()); break;
                    case 0x22: {
                        DType u = DType::uninit(di.dex_pc);
                        for (auto& slot : out) if (slot == u) slot = DType::top();
                        set_reg1(out, di.vA, u);
                        break;
                    }
                    case 0x23: {
                        std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                        set_reg1(out, di.vA, DType::ref(iname.empty() ? kTidObjArray : rt.intern(iname)));
                        break;
                    }
                    case 0x24: case 0x25:
                        if (di.fused_result_reg >= 0) {
                            std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                            set_reg1(out, static_cast<uint16_t>(di.fused_result_reg),
                                     DType::ref(iname.empty() ? kTidObjArray : rt.intern(iname)));
                        }
                        break;
                    case 0x28: case 0x29: case 0x2A:
                        falls_through = false;
                        merge_into(static_cast<size_t>(di.target_insn), out, out_u);
                        break;
                    case 0x2B: case 0x2C:
                        for (int32_t ti : switches[static_cast<size_t>(di.switch_idx)].target_insns) {
                            merge_into(static_cast<size_t>(ti), out, out_u);
                        }
                        break;
                    case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37:
                    case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D:
                        merge_into(static_cast<size_t>(di.target_insn), out, out_u);
                        break;
                    case 0x44: {
                        DType arr = in_state[i][di.vB];
                        bool is_f = (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[F") ||
                                    (next_i < n && in_state[next_i][di.vA].kind == DKind::Float);
                        set_reg1(out, di.vA, is_f ? DType::d_float() : DType::d_int());
                        break;
                    }
                    case 0x45: {
                        DType arr = in_state[i][di.vB];
                        bool is_d = (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[D") ||
                                    (next_i < n && in_state[next_i][di.vA].kind == DKind::Double);
                        set_reg2(out, di.vA, is_d ? DType::d_double() : DType::d_long());
                        break;
                    }
                    case 0x46: {
                        DType arr = in_state[i][di.vB];
                        if (arr.kind == DKind::Null || arr.kind == DKind::Zero32) set_reg1(out, di.vA, DType::d_null());
                        else if (arr.kind == DKind::Ref) {
                            const std::string& an = rt.name_of(static_cast<uint32_t>(arr.payload));
                            if (an.size() >= 4 && an[0] == '[' && an[1] == 'L' && an.back() == ';')
                                set_reg1(out, di.vA, DType::ref(rt.intern(an.substr(2, an.size() - 3))));
                            else if (an.size() >= 2 && an[0] == '[' && an[1] == '[')
                                set_reg1(out, di.vA, DType::ref(rt.intern(an.substr(1))));
                            else set_reg1(out, di.vA, DType::ref(kTidObject));
                        } else set_reg1(out, di.vA, DType::ref(kTidObject));
                        break;
                    }
                    case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58:
                    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: {
                        DType ft = rt.desc_to_dtype(dex.fields[di.idx].type_desc);
                        if (ft.is_wide_lo()) set_reg2(out, di.vA, ft); else set_reg1(out, di.vA, ft);
                        break;
                    }
                    case 0x6E: case 0x6F: case 0x70: case 0x71: case 0x72:
                    case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
                    case 0xFA: case 0xFB: case 0xFC: case 0xFD: {
                        std::string owner, mname, mdesc, mret;
                        bool st_call = false;
                        uint16_t cp_indy = 0;
                        if (get_invoke_info(di, owner, mname, mdesc, mret, inv_params, st_call, cp_indy)) {
                            if (!st_call && (di.op == 0x70 || di.op == 0x76) && mname == "<init>" && di.argc >= 1) {
                                uint16_t recv_r = invoke_arg_reg(di, 0);
                                DType rv = in_state[i][recv_r];
                                if (rv.kind == DKind::UninitThis) {
                                    DType init_self = DType::ref(rt.intern(cls.name));
                                    for (auto& slot : out) if (slot.kind == DKind::UninitThis) slot = init_self;
                                    out_u = 0;
                                } else if (rv.kind == DKind::Uninit) {
                                    DType init_obj = DType::ref(rt.intern(owner));
                                    for (auto& slot : out) if (slot == rv) slot = init_obj;
                                }
                            }
                            if (di.fused_result_reg >= 0 && mret != "V") {
                                DType rdt = rt.desc_to_dtype(mret);
                                if (rdt.is_wide_lo()) {
                                    if (!check_wide(static_cast<uint16_t>(di.fused_result_reg))) {
                                        return fail("move-result-wide register out of bounds");
                                    }
                                    set_reg2(out, static_cast<uint16_t>(di.fused_result_reg), rdt);
                                } else {
                                    set_reg1(out, static_cast<uint16_t>(di.fused_result_reg), rdt);
                                }
                            }
                        }
                        break;
                    }
                    case 0xFE: set_reg1(out, di.vA, DType::ref(kTidMethodHandle)); break;
                    case 0xFF: set_reg1(out, di.vA, DType::ref(kTidMethodType)); break;
                    default:
                        if (di.op >= 0x7B && di.op <= 0x8F) {
                            if (di.op == 0x7D || di.op == 0x7E || di.op == 0x81 || di.op == 0x88 || di.op == 0x8B)
                                set_reg2(out, di.vA, DType::d_long());
                            else if (di.op == 0x7F || di.op == 0x82 || di.op == 0x85 || di.op == 0x8C)
                                set_reg1(out, di.vA, DType::d_float());
                            else if (di.op == 0x80 || di.op == 0x83 || di.op == 0x86 || di.op == 0x89)
                                set_reg2(out, di.vA, DType::d_double());
                            else set_reg1(out, di.vA, DType::d_int());
                        } else if (di.op >= 0x90 && di.op <= 0xCF) {
                            uint8_t base = (di.op >= 0xB0) ? static_cast<uint8_t>(di.op - 0x20) : di.op;
                            if (base <= 0x9A) set_reg1(out, di.vA, DType::d_int());
                            else if (base <= 0xA5) set_reg2(out, di.vA, DType::d_long());
                            else if (base <= 0xAA) set_reg1(out, di.vA, DType::d_float());
                            else set_reg2(out, di.vA, DType::d_double());
                        } else if (di.op >= 0xD0 && di.op <= 0xE2) {
                            set_reg1(out, di.vA, DType::d_int());
                        }
                        break;
                }
                if (falls_through && next_i < n) merge_into(next_i, out, out_u);
            }
        }

        // Build concrete JVM local state jvm_in[i] for every reachable instruction.
        // Virtual constants (Zero32/Const32/Const64) default to Top unless an enclosing
        // exception handler on a throwing instruction expects a concrete type for that register.
        jvm_in.assign(n, std::vector<DType>(registers_size, DType::top()));
        for (size_t i = 0; i < n; ++i) {
            if (!visited[i] || insns[i].fused_into_prev) continue;
            for (uint16_t k = 0; k < registers_size; ++k) {
                DType dt = in_state[i][k];
                if (!dt.is_virtual_const() && dt.kind != DKind::Bottom) {
                    jvm_in[i][k] = dt;
                }
            }
        }
        // Promote virtual constants at throwing instructions inside try blocks to fixed point
        // (nested catch handlers inside outer try blocks can chain promotions).
        // For Zero32 promoted for reference handlers, ALWAYS use DType::d_null() so a single
        // local satisfies every covering handler reference type simultaneously!
        bool promo_changed = true;
        while (promo_changed) {
            promo_changed = false;
            for (size_t i = 0; i < n; ++i) {
                if (!visited[i] || insns[i].fused_into_prev || insn_tries[i].empty()) continue;
                if (!dalvik_op_can_throw(insns[i].op)) continue;
                for (uint16_t k = 0; k < registers_size; ++k) {
                    DType dt = in_state[i][k];
                    if (!dt.is_virtual_const()) continue;
                    DType req = DType::bottom();
                    bool want_ref = false;
                    for (uint32_t ti : insn_tries[i]) {
                        for (const auto& h : tries[ti].handlers) {
                            DType hdt = jvm_in[static_cast<size_t>(h.target_insn)][k];
                            if (hdt.kind == DKind::Top || hdt.kind == DKind::Bottom || hdt.kind == DKind::WideHi) {
                                continue;
                            }
                            if (hdt.kind == DKind::Null || hdt.kind == DKind::Ref) {
                                want_ref = true;
                            } else {
                                req = (req.kind == DKind::Bottom) ? hdt : rt.join_dtype(req, hdt);
                            }
                        }
                    }
                    DType chosen = DType::top();
                    if (want_ref && req.kind == DKind::Bottom && dt.kind == DKind::Zero32) {
                        chosen = DType::d_null();
                    } else if (!want_ref && req.kind != DKind::Bottom && req.kind != DKind::Top) {
                        chosen = req;
                    }
                    if (chosen.kind != DKind::Top && chosen != jvm_in[i][k]) {
                        if (chosen.is_wide_lo()) {
                            if (k + 1 < registers_size) {
                                jvm_in[i][k] = chosen;
                                jvm_in[i][k + 1] = DType::wide_hi();
                                promo_changed = true;
                            }
                        } else {
                            jvm_in[i][k] = chosen;
                            promo_changed = true;
                        }
                    }
                }
            }
        }
        // Clean up any orphaned WideHi in jvm_in (e.g. if Const64 stayed virtual Top)
        for (size_t i = 0; i < n; ++i) {
            if (!visited[i]) continue;
            for (uint16_t k = 0; k < registers_size; ++k) {
                if (jvm_in[i][k].kind == DKind::WideHi) {
                    if (k == 0 || !jvm_in[i][k - 1].is_wide_lo()) {
                        jvm_in[i][k] = DType::top();
                    }
                }
            }
        }
        return true;
    }

    void resolve_ambig_numeric(const std::vector<std::vector<uint32_t>>& insn_tries) {
        const size_t n = insns.size();
        constexpr uint8_t kNeedI = 1, kNeedF = 2, kNeedJ = 4, kNeedD = 8;
        std::vector<std::vector<uint8_t>> dem(n, std::vector<uint8_t>(registers_size, 0));

        // Build bidirectional edges (predecessors & successors) so demand propagates
        // across the full connected component of every Num32/Num64 value (both backward
        // from uses to defs and forward from uses to subsequent moves/uses of the same value).
        std::vector<std::vector<size_t>> preds(n);
        std::vector<std::vector<size_t>> succs(n);
        auto add_edge = [&](size_t from, size_t to) {
            preds[to].push_back(from);
            succs[from].push_back(to);
        };
        for (size_t i = 0; i < n; ++i) {
            if (!visited[i] || insns[i].fused_into_prev) continue;
            const auto& di = insns[i];
            if (dalvik_op_can_throw(di.op)) {
                for (uint32_t ti : insn_tries[i]) {
                    for (const auto& h : tries[ti].handlers) {
                        add_edge(i, static_cast<size_t>(h.target_insn));
                    }
                }
            }
            if (di.target_insn >= 0) add_edge(i, static_cast<size_t>(di.target_insn));
            if (di.switch_idx >= 0) {
                for (int32_t ti : switches[static_cast<size_t>(di.switch_idx)].target_insns) {
                    add_edge(i, static_cast<size_t>(ti));
                }
            }
            bool falls = !(di.op == 0x0E || di.op == 0x0F || di.op == 0x10 || di.op == 0x11 ||
                           di.op == 0x27 || di.op == 0x28 || di.op == 0x29 || di.op == 0x2A);
            size_t next_i = (di.fused_result_reg >= 0) ? (i + 2) : (i + 1);
            if (falls && next_i < n) add_edge(i, next_i);
        }

        auto demand_for_desc = [](std::string_view d) -> uint8_t {
            if (d == "F") return kNeedF;
            if (d == "J") return kNeedJ;
            if (d == "D") return kNeedD;
            if (d == "I" || d == "Z" || d == "B" || d == "C" || d == "S") return kNeedI;
            return 0;
        };

        std::vector<uint8_t> in_wl(n, 0);
        std::vector<size_t> wl;
        auto mark_dem = [&](size_t i, uint16_t r, uint8_t mask) {
            if (mask == 0 || r >= registers_size) return;
            DKind k = in_state[i][r].kind;
            if (k != DKind::Num32 && k != DKind::Num64) return;
            if ((dem[i][r] | mask) != dem[i][r]) {
                dem[i][r] |= mask;
                if (!in_wl[i]) { in_wl[i] = 1; wl.push_back(i); }
            }
        };

        // Seed direct use demands
        std::vector<std::string> inv_params;
        for (size_t i = 0; i < n; ++i) {
            if (!visited[i] || insns[i].fused_into_prev) continue;
            const auto& di = insns[i];
            uint8_t op = di.op;
            if (op == 0x0F || op == 0x10) {
                mark_dem(i, di.vA, demand_for_desc(ret_desc));
            } else if (op == 0x23 || op == 0x2B || op == 0x2C) {
                mark_dem(i, (op == 0x23) ? di.vB : di.vA, kNeedI);
            } else if (op == 0x2D || op == 0x2E) {
                mark_dem(i, di.vB, kNeedF); mark_dem(i, di.vC, kNeedF);
            } else if (op == 0x2F || op == 0x30) {
                mark_dem(i, di.vB, kNeedD); mark_dem(i, di.vC, kNeedD);
            } else if (op == 0x31) {
                mark_dem(i, di.vB, kNeedJ); mark_dem(i, di.vC, kNeedJ);
            } else if (op >= 0x32 && op <= 0x37) {
                mark_dem(i, di.vA, kNeedI); mark_dem(i, di.vB, kNeedI);
            } else if (op >= 0x38 && op <= 0x3D) {
                mark_dem(i, di.vA, kNeedI);
            } else if (op >= 0x44 && op <= 0x51) {
                mark_dem(i, di.vC, kNeedI);
                if (op == 0x4B) {
                    DType arr = in_state[i][di.vB];
                    if (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[F") {
                        mark_dem(i, di.vA, kNeedF);
                    } else {
                        mark_dem(i, di.vA, kNeedI);
                    }
                } else if (op == 0x4C) {
                    DType arr = in_state[i][di.vB];
                    if (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[D") {
                        mark_dem(i, di.vA, kNeedD);
                    } else {
                        mark_dem(i, di.vA, kNeedJ);
                    }
                } else if (op >= 0x4E && op <= 0x51) {
                    mark_dem(i, di.vA, kNeedI);
                }
            } else if ((op >= 0x59 && op <= 0x5F) || (op >= 0x67 && op <= 0x6D)) {
                mark_dem(i, di.vA, demand_for_desc(dex.fields[di.idx].type_desc));
            } else if (op == 0x24 || op == 0x25) {
                const std::string& td = dex.types[di.idx];
                uint8_t m = (td.size() >= 2) ? demand_for_desc(std::string_view(td).substr(1)) : 0;
                for (uint16_t k = 0; k < di.argc; ++k) mark_dem(i, invoke_arg_reg(di, k), m);
            } else if ((op >= 0x6E && op <= 0x72) || (op >= 0x74 && op <= 0x78) ||
                       op == 0xFA || op == 0xFB || op == 0xFC || op == 0xFD) {
                std::string owner, mname, mdesc, mret;
                bool st_call = false;
                uint16_t cp_indy = 0;
                if (get_invoke_info(di, owner, mname, mdesc, mret, inv_params, st_call, cp_indy)) {
                    uint16_t pos = st_call ? 0 : 1;
                    for (const auto& pd : inv_params) {
                        if (pos < di.argc) mark_dem(i, invoke_arg_reg(di, pos), demand_for_desc(pd));
                        pos += (pd == "J" || pd == "D") ? 2 : 1;
                    }
                }
            } else if (op >= 0x7B && op <= 0x8F) {
                if (op == 0x7B || op == 0x7C || op == 0x81 || op == 0x82 || op == 0x83 ||
                    op == 0x8D || op == 0x8E || op == 0x8F) mark_dem(i, di.vB, kNeedI);
                else if (op == 0x7D || op == 0x7E || op == 0x84 || op == 0x85 || op == 0x86) mark_dem(i, di.vB, kNeedJ);
                else if (op == 0x7F || op == 0x87 || op == 0x88 || op == 0x89) mark_dem(i, di.vB, kNeedF);
                else mark_dem(i, di.vB, kNeedD);
            } else if (op >= 0x90 && op <= 0xAF) {
                if (op <= 0x9A) { mark_dem(i, di.vB, kNeedI); mark_dem(i, di.vC, kNeedI); }
                else if (op >= 0xA3 && op <= 0xA5) { mark_dem(i, di.vB, kNeedJ); mark_dem(i, di.vC, kNeedI); }
                else if (op <= 0xA5) { mark_dem(i, di.vB, kNeedJ); mark_dem(i, di.vC, kNeedJ); }
                else if (op <= 0xAA) { mark_dem(i, di.vB, kNeedF); mark_dem(i, di.vC, kNeedF); }
                else { mark_dem(i, di.vB, kNeedD); mark_dem(i, di.vC, kNeedD); }
            } else if (op >= 0xB0 && op <= 0xCF) {
                if (op <= 0xBA) { mark_dem(i, di.vA, kNeedI); mark_dem(i, di.vB, kNeedI); }
                else if (op >= 0xC3 && op <= 0xC5) { mark_dem(i, di.vA, kNeedJ); mark_dem(i, di.vB, kNeedI); }
                else if (op <= 0xC5) { mark_dem(i, di.vA, kNeedJ); mark_dem(i, di.vB, kNeedJ); }
                else if (op <= 0xCA) { mark_dem(i, di.vA, kNeedF); mark_dem(i, di.vB, kNeedF); }
                else { mark_dem(i, di.vA, kNeedD); mark_dem(i, di.vB, kNeedD); }
            } else if (op >= 0xD0 && op <= 0xE2) {
                mark_dem(i, di.vB, kNeedI);
            }
        }

        auto get_written_reg = [](const DalvikInsn& di, int32_t& wreg, bool& wwide) {
            wreg = -1;
            wwide = false;
            uint8_t op = di.op;
            if (op >= 0x01 && op <= 0x06) {
                wreg = di.vA;
                wwide = (op >= 0x04);
            } else if (op == 0x07 || op == 0x08 || op == 0x09 || op == 0x0D ||
                       (op >= 0x12 && op <= 0x1C) || (op >= 0x1F && op <= 0x23) ||
                       (op >= 0x2D && op <= 0x31) || (op >= 0x44 && op <= 0x4A) ||
                       (op >= 0x52 && op <= 0x58) || (op >= 0x60 && op <= 0x66) ||
                       (op >= 0x7B && op <= 0xE2) || op == 0xFE || op == 0xFF) {
                wreg = di.vA;
                wwide = (op >= 0x16 && op <= 0x19) || op == 0x45 || op == 0x53 || op == 0x61 ||
                        (op >= 0x7D && op <= 0x7E) || op == 0x80 || op == 0x81 || op == 0x83 ||
                        op == 0x86 || op == 0x88 || op == 0x89 || op == 0x8B ||
                        (op >= 0x9B && op <= 0xA5) || (op >= 0xAB && op <= 0xAF) ||
                        (op >= 0xBB && op <= 0xC5) || (op >= 0xCB && op <= 0xCF);
            } else if (di.fused_result_reg >= 0) {
                wreg = di.fused_result_reg;
                wwide = di.fused_result_wide;
            }
        };

        // Also seed demands from already-concrete successor types.
        for (size_t i = 0; i < n; ++i) {
            if (!visited[i] || insns[i].fused_into_prev) continue;
            for (uint16_t r = 0; r < registers_size; ++r) {
                uint8_t m = 0;
                DKind k = in_state[i][r].kind;
                if (k == DKind::Int) m = kNeedI;
                else if (k == DKind::Float) m = kNeedF;
                else if (k == DKind::Long) m = kNeedJ;
                else if (k == DKind::Double) m = kNeedD;
                if (m == 0) continue;
                for (size_t p : preds[i]) {
                    const auto& pdi = insns[p];
                    if (pdi.op >= 0x01 && pdi.op <= 0x06 && pdi.vA == r) {
                        mark_dem(p, pdi.vB, m);
                        continue;
                    }
                    int32_t wreg = -1;
                    bool wwide = false;
                    get_written_reg(pdi, wreg, wwide);
                    if (static_cast<int32_t>(r) == wreg || (wwide && static_cast<int32_t>(r) == wreg + 1)) {
                        continue;
                    }
                    mark_dem(p, r, m);
                }
            }
        }

        // Propagate demands bidirectionally (backward & forward) across CFG edges & moves.
        while (!wl.empty()) {
            size_t i = wl.back();
            wl.pop_back();
            in_wl[i] = 0;
            // Backward: from i to predecessors p
            for (size_t p : preds[i]) {
                const auto& pdi = insns[p];
                int32_t wreg = -1;
                bool wwide = false;
                get_written_reg(pdi, wreg, wwide);
                if (pdi.op >= 0x01 && pdi.op <= 0x06) {
                    mark_dem(p, pdi.vB, dem[i][pdi.vA]);
                }
                for (uint16_t r = 0; r < registers_size; ++r) {
                    if (dem[i][r] == 0) continue;
                    if (static_cast<int32_t>(r) == wreg || (wwide && static_cast<int32_t>(r) == wreg + 1)) {
                        continue;
                    }
                    mark_dem(p, r, dem[i][r]);
                }
            }
            // Forward: from i to successors s
            {
                const auto& idi = insns[i];
                int32_t wreg = -1;
                bool wwide = false;
                get_written_reg(idi, wreg, wwide);
                for (size_t s : succs[i]) {
                    if (idi.op >= 0x01 && idi.op <= 0x06) {
                        mark_dem(s, idi.vA, dem[i][idi.vB]);
                    }
                    for (uint16_t r = 0; r < registers_size; ++r) {
                        if (dem[i][r] == 0) continue;
                        if (static_cast<int32_t>(r) == wreg || (wwide && static_cast<int32_t>(r) == wreg + 1)) {
                            continue;
                        }
                        mark_dem(s, r, dem[i][r]);
                    }
                }
            }
        }

        // Resolve Num32 / Num64
        for (size_t i = 0; i < n; ++i) {
            if (!visited[i]) continue;
            for (uint16_t r = 0; r < registers_size; ++r) {
                if (in_state[i][r].kind == DKind::Num32) {
                    uint8_t d = dem[i][r];
                    in_state[i][r] = ((d & kNeedF) && !(d & kNeedI)) ? DType::d_float() : DType::d_int();
                } else if (in_state[i][r].kind == DKind::Num64) {
                    uint8_t d = dem[i][r];
                    in_state[i][r] = ((d & kNeedD) && !(d & kNeedJ)) ? DType::d_double() : DType::d_long();
                }
            }
        }
    }

    // -----------------------------------------------------------------------
    // Codegen Helpers
    // -----------------------------------------------------------------------
    void push_reg_int(std::vector<uint8_t>& b, uint16_t r, DType dt) {
        if (dt.kind == DKind::Zero32) { emit_int_const(b, cpb, 0); return; }
        if (dt.kind == DKind::Const32) { emit_int_const(b, cpb, static_cast<int32_t>(static_cast<uint32_t>(dt.payload))); return; }
        if (dt.kind == DKind::Float) {
            emit_fload(b, jloc(r));
            b.push_back(0xB8);
            push_u2(b, cpb.method_ref(false, "java/lang/Float", "floatToRawIntBits", "(F)I"));
            return;
        }
        emit_iload(b, jloc(r));
    }

    void push_reg_float(std::vector<uint8_t>& b, uint16_t r, DType dt) {
        if (dt.kind == DKind::Zero32) { emit_float_bits_const(b, cpb, 0); return; }
        if (dt.kind == DKind::Const32) { emit_float_bits_const(b, cpb, static_cast<uint32_t>(dt.payload)); return; }
        if (dt.kind == DKind::Int) {
            emit_iload(b, jloc(r));
            b.push_back(0xB8);
            push_u2(b, cpb.method_ref(false, "java/lang/Float", "intBitsToFloat", "(I)F"));
            return;
        }
        emit_fload(b, jloc(r));
    }

    void push_reg_long(std::vector<uint8_t>& b, uint16_t r, DType dt) {
        if (dt.kind == DKind::Const64) { emit_long_const(b, cpb, static_cast<int64_t>(dt.payload)); return; }
        if (dt.kind == DKind::Double) {
            emit_dload(b, jloc(r));
            b.push_back(0xB8);
            push_u2(b, cpb.method_ref(false, "java/lang/Double", "doubleToRawLongBits", "(D)J"));
            return;
        }
        emit_lload(b, jloc(r));
    }

    void push_reg_double(std::vector<uint8_t>& b, uint16_t r, DType dt) {
        if (dt.kind == DKind::Const64) { emit_double_bits_const(b, cpb, dt.payload); return; }
        if (dt.kind == DKind::Long) {
            emit_lload(b, jloc(r));
            b.push_back(0xB8);
            push_u2(b, cpb.method_ref(false, "java/lang/Double", "longBitsToDouble", "(J)D"));
            return;
        }
        emit_dload(b, jloc(r));
    }

    void push_reg_ref(std::vector<uint8_t>& b, uint16_t r, DType dt,
                      uint32_t expected_tid = kTidObject, bool allow_uninit = false) {
        if (dt.kind == DKind::Zero32) {
            b.push_back(0x01); // aconst_null
            return;
        }
        emit_aload(b, jloc(r));
        if (allow_uninit && (dt.kind == DKind::Uninit || dt.kind == DKind::UninitThis)) {
            return;
        }
        if (dt.kind == DKind::Null) return;
        if (expected_tid != kTidObject) {
            if (dt.kind != DKind::Ref || !rt.is_assignable(static_cast<uint32_t>(dt.payload), expected_tid)) {
                b.push_back(0xC0); // checkcast
                push_u2(b, cpb.cls_ref(rt.name_of(expected_tid)));
            }
        }
    }

    void push_reg_for_desc(std::vector<uint8_t>& b, uint16_t r, DType dt, std::string_view desc) {
        if (desc.empty()) return;
        switch (desc[0]) {
            case 'Z': case 'B': case 'C': case 'S': case 'I': push_reg_int(b, r, dt); break;
            case 'F': push_reg_float(b, r, dt); break;
            case 'J': push_reg_long(b, r, dt); break;
            case 'D': push_reg_double(b, r, dt); break;
            case 'L':
            case '[': {
                std::string iname = dex_desc_to_internal(desc);
                uint32_t tid = iname.empty() ? kTidObject : rt.intern(iname);
                push_reg_ref(b, r, dt, tid, false);
                break;
            }
            default: break;
        }
    }

    // Materialize constant or coerce JVM local from out_jvm/out_dt to dst_jvm on a CFG edge.
    void build_edge_mat(std::vector<uint8_t>& b,
                        const std::vector<DType>& out_jvm,
                        const std::vector<DType>& out_dt,
                        const std::vector<DType>& dst_jvm) {
        for (uint16_t r = 0; r < registers_size; ++r) {
            DType dst = dst_jvm[r];
            if (dst.kind == DKind::Top || dst.kind == DKind::Bottom || dst.kind == DKind::WideHi) {
                continue;
            }
            DType cur = out_jvm[r];
            if (rt.jvm_assignable(cur, dst)) {
                if (!dst.is_wide_lo() || (r + 1 < registers_size && out_jvm[r + 1].kind == DKind::WideHi)) {
                    continue;
                }
            }
            DType dt = out_dt[r];
            switch (dst.kind) {
                case DKind::Int:
                    push_reg_int(b, r, dt.is_virtual_const() ? dt : cur);
                    emit_istore(b, jloc(r));
                    break;
                case DKind::Float:
                    push_reg_float(b, r, dt.is_virtual_const() ? dt : cur);
                    emit_fstore(b, jloc(r));
                    break;
                case DKind::Long:
                    push_reg_long(b, r, dt.is_virtual_const() ? dt : cur);
                    emit_lstore(b, jloc(r));
                    break;
                case DKind::Double:
                    push_reg_double(b, r, dt.is_virtual_const() ? dt : cur);
                    emit_dstore(b, jloc(r));
                    break;
                case DKind::Null:
                    b.push_back(0x01); // aconst_null
                    emit_astore(b, jloc(r));
                    break;
                case DKind::Ref:
                    if (dt.kind == DKind::Zero32) {
                        b.push_back(0x01);
                        emit_astore(b, jloc(r));
                    } else {
                        push_reg_ref(b, r, cur, static_cast<uint32_t>(dst.payload), false);
                        emit_astore(b, jloc(r));
                    }
                    break;
                default:
                    break;
            }
        }
    }

    // Build full JVM locals vector [0..max_locals-1] for StackMapTable from Dalvik jvm_state.
    std::vector<DType> make_smt_locals(const std::vector<DType>& dex_jvm, bool uninit_this_flag) const {
        std::vector<DType> full(max_locals, DType::top());
        if (local_offset > 0 && uninit_this_flag && is_init && cls.name != "java/lang/Object") {
            full[0] = DType::uninit_this();
        }
        for (uint16_t r = 0; r < registers_size; ++r) {
            full[jloc(r)] = dex_jvm[r];
        }
        return full;
    }

    // Emit compact fill-array-data (inline unroll for <= 256 elements, pure-ASCII chunked loop for larger).
    void emit_fill_array_data(std::vector<JvmOp>& ops, std::vector<SmtEntrySpec>& smt_specs,
                              int32_t& next_label, uint16_t& extra_scratch_locals,
                              const DalvikInsn& di, const DalvikFillData& fd,
                              const std::vector<DType>& cur_jvm, const std::vector<DType>& cur_dt,
                              bool cur_uflag) {
        DType arr_dt = cur_dt[di.vA];
        std::string arr_name = (arr_dt.kind == DKind::Ref)
            ? rt.name_of(static_cast<uint32_t>(arr_dt.payload)) : std::string();

        // Determine element kind & array descriptor
        char ek = 'B';
        std::string expect_arr = "[B";
        uint8_t astore_op = 0x54; // bastore
        if (fd.elem_width == 1) {
            if (arr_name == "[Z") { ek = 'Z'; expect_arr = "[Z"; }
            else { ek = 'B'; expect_arr = "[B"; }
            astore_op = 0x54;
        } else if (fd.elem_width == 2) {
            if (arr_name == "[C") { ek = 'C'; expect_arr = "[C"; astore_op = 0x55; }
            else { ek = 'S'; expect_arr = "[S"; astore_op = 0x56; }
        } else if (fd.elem_width == 4) {
            if (arr_name == "[F") { ek = 'F'; expect_arr = "[F"; astore_op = 0x51; }
            else { ek = 'I'; expect_arr = "[I"; astore_op = 0x4F; }
        } else {
            if (arr_name == "[D") { ek = 'D'; expect_arr = "[D"; astore_op = 0x52; }
            else { ek = 'J'; expect_arr = "[J"; astore_op = 0x50; }
        }

        uint32_t arr_tid = rt.intern(expect_arr);
        if (fd.size == 0) {
            // Preserve NPE check on null array
            JvmOp op;
            push_reg_ref(op.bytes, di.vA, cur_dt[di.vA], arr_tid, false);
            op.bytes.push_back(0xBE); // arraylength
            op.bytes.push_back(0x57); // pop
            ops.push_back(std::move(op));
            return;
        }

        auto read_elem_u64 = [&](uint32_t idx) -> uint64_t {
            const uint8_t* p = fd.raw_bytes + size_t(idx) * fd.elem_width;
            uint64_t v = 0;
            for (uint16_t k = 0; k < fd.elem_width; ++k) v |= uint64_t(p[k]) << (k * 8);
            return v;
        };

        if (fd.size <= 256) {
            JvmOp op;
            push_reg_ref(op.bytes, di.vA, cur_dt[di.vA], arr_tid, false);
            for (uint32_t idx = 0; idx < fd.size; ++idx) {
                op.bytes.push_back(0x59); // dup
                emit_int_const(op.bytes, cpb, static_cast<int32_t>(idx));
                uint64_t raw = read_elem_u64(idx);
                if (ek == 'B' || ek == 'Z') {
                    emit_int_const(op.bytes, cpb, static_cast<int8_t>(raw & 0xFFU));
                } else if (ek == 'C') {
                    emit_int_const(op.bytes, cpb, static_cast<uint16_t>(raw & 0xFFFFU));
                } else if (ek == 'S') {
                    emit_int_const(op.bytes, cpb, static_cast<int16_t>(raw & 0xFFFFU));
                } else if (ek == 'I') {
                    emit_int_const(op.bytes, cpb, static_cast<int32_t>(raw & 0xFFFFFFFFU));
                } else if (ek == 'F') {
                    emit_float_bits_const(op.bytes, cpb, static_cast<uint32_t>(raw & 0xFFFFFFFFU));
                } else if (ek == 'J') {
                    emit_long_const(op.bytes, cpb, static_cast<int64_t>(raw));
                } else {
                    emit_double_bits_const(op.bytes, cpb, raw);
                }
                op.bytes.push_back(astore_op);
            }
            op.bytes.push_back(0x57); // pop array ref
            if (max_stack < 6) max_stack = 6;
            ops.push_back(std::move(op));
            return;
        }

        // Large fill-array-data (> 256 elements): chunked pure-ASCII ('A'..'P' nibble) loop!
        // Uses 3 scratch locals above max_locals: s_arr, s_str, s_idx.
        if (extra_scratch_locals < 3) extra_scratch_locals = 3;
        uint16_t s_arr = max_locals;
        uint16_t s_str = static_cast<uint16_t>(max_locals + 1);
        uint16_t s_idx = static_cast<uint16_t>(max_locals + 2);
        if (max_stack < 10) max_stack = 10;

        // Store checked array into s_arr
        {
            JvmOp init_arr;
            push_reg_ref(init_arr.bytes, di.vA, cur_dt[di.vA], arr_tid, false);
            emit_astore(init_arr.bytes, s_arr);
            ops.push_back(std::move(init_arr));
        }

        // Max ~32000 ASCII chars per CP_STRING chunk => 16000 bytes / elem_width elements per chunk
        const uint32_t elems_per_chunk = std::max<uint32_t>(1u, 16000u / fd.elem_width);
        uint16_t char_at_ref = cpb.method_ref(false, "java/lang/String", "charAt", "(I)C");
        uint16_t fbits_ref = (ek == 'F')
            ? cpb.method_ref(false, "java/lang/Float", "intBitsToFloat", "(I)F") : 0;
        uint16_t dbits_ref = (ek == 'D')
            ? cpb.method_ref(false, "java/lang/Double", "longBitsToDouble", "(J)D") : 0;

        for (uint32_t base = 0; base < fd.size; base += elems_per_chunk) {
            uint32_t cnt = std::min<uint32_t>(elems_per_chunk, fd.size - base);
            std::string enc;
            enc.resize(size_t(cnt) * fd.elem_width * 2);
            const uint8_t* src = fd.raw_bytes + size_t(base) * fd.elem_width;
            for (size_t bi = 0; bi < size_t(cnt) * fd.elem_width; ++bi) {
                uint8_t byte = src[bi];
                enc[bi * 2] = static_cast<char>('A' + (byte >> 4));
                enc[bi * 2 + 1] = static_cast<char>('A' + (byte & 0x0FU));
            }
            int32_t lbl_head = next_label++;
            int32_t lbl_done = next_label++;

            // s_str = enc; s_idx = 0;
            {
                JvmOp pre;
                emit_ldc(pre.bytes, cpb.str_ref(enc));
                emit_astore(pre.bytes, s_str);
                emit_int_const(pre.bytes, cpb, 0);
                emit_istore(pre.bytes, s_idx);
                ops.push_back(std::move(pre));
            }

            // Loop header: if (s_idx >= cnt) goto lbl_done
            auto make_loop_locals = [&]() -> std::vector<DType> {
                std::vector<DType> locs = make_smt_locals(cur_jvm, cur_uflag);
                locs.resize(max_locals + 3, DType::top());
                locs[s_arr] = DType::ref(arr_tid);
                locs[s_str] = DType::ref(kTidString);
                locs[s_idx] = DType::d_int();
                return locs;
            };
            auto make_loop_smt = [&](int32_t lbl) {
                SmtEntrySpec sp;
                sp.label_id = lbl;
                sp.locals = make_loop_locals();
                smt_specs.push_back(std::move(sp));
            };
            make_loop_smt(lbl_head);
            {
                JvmOp cmp;
                cmp.def_label = lbl_head;
                emit_iload(cmp.bytes, s_idx);
                emit_int_const(cmp.bytes, cpb, static_cast<int32_t>(cnt));
                ops.push_back(std::move(cmp));
                JvmOp br;
                br.kind = JvmOp::IF_COND;
                br.cond_op = 0xA2; // if_icmpge
                br.target_label = lbl_done;
                br.has_fallthrough_locals = true;
                br.fallthrough_locals = make_loop_locals();
                ops.push_back(std::move(br));
            }

            // Body: decode elem_width bytes from s_str at (s_idx * elem_width * 2)
            {
                JvmOp body;
                emit_aload(body.bytes, s_arr);
                emit_iload(body.bytes, s_idx);
                if (base > 0) {
                    emit_int_const(body.bytes, cpb, static_cast<int32_t>(base));
                    body.bytes.push_back(0x60); // iadd
                }

                // Helper pushing unsigned byte (0..255) at byte offset `boff` within current element
                auto emit_read_byte = [&](uint32_t boff) {
                    // hi = (s_str.charAt(s_idx * (ew*2) + boff*2) - 'A') << 4
                    emit_aload(body.bytes, s_str);
                    emit_iload(body.bytes, s_idx);
                    emit_int_const(body.bytes, cpb, static_cast<int32_t>(fd.elem_width * 2));
                    body.bytes.push_back(0x68); // imul
                    if (boff > 0) {
                        emit_int_const(body.bytes, cpb, static_cast<int32_t>(boff * 2));
                        body.bytes.push_back(0x60); // iadd
                    }
                    body.bytes.push_back(0xB6); push_u2(body.bytes, char_at_ref);
                    emit_int_const(body.bytes, cpb, 'A');
                    body.bytes.push_back(0x64); // isub
                    emit_int_const(body.bytes, cpb, 4);
                    body.bytes.push_back(0x78); // ishl

                    // lo = s_str.charAt(s_idx * (ew*2) + boff*2 + 1) - 'A'
                    emit_aload(body.bytes, s_str);
                    emit_iload(body.bytes, s_idx);
                    emit_int_const(body.bytes, cpb, static_cast<int32_t>(fd.elem_width * 2));
                    body.bytes.push_back(0x68);
                    emit_int_const(body.bytes, cpb, static_cast<int32_t>(boff * 2 + 1));
                    body.bytes.push_back(0x60);
                    body.bytes.push_back(0xB6); push_u2(body.bytes, char_at_ref);
                    emit_int_const(body.bytes, cpb, 'A');
                    body.bytes.push_back(0x64);
                    body.bytes.push_back(0x80); // ior
                };

                if (fd.elem_width == 1) {
                    emit_read_byte(0);
                    if (ek == 'B') body.bytes.push_back(0x91); // i2b
                } else if (fd.elem_width == 2) {
                    emit_read_byte(0);
                    emit_read_byte(1);
                    emit_int_const(body.bytes, cpb, 8);
                    body.bytes.push_back(0x78); // ishl
                    body.bytes.push_back(0x80); // ior
                    if (ek == 'S') body.bytes.push_back(0x93); // i2s
                } else if (fd.elem_width == 4) {
                    emit_read_byte(0);
                    for (uint32_t k = 1; k < 4; ++k) {
                        emit_read_byte(k);
                        emit_int_const(body.bytes, cpb, static_cast<int32_t>(k * 8));
                        body.bytes.push_back(0x78);
                        body.bytes.push_back(0x80);
                    }
                    if (ek == 'F') {
                        body.bytes.push_back(0xB8); push_u2(body.bytes, fbits_ref);
                    }
                } else {
                    emit_read_byte(0);
                    body.bytes.push_back(0x85); // i2l
                    for (uint32_t k = 1; k < 8; ++k) {
                        emit_read_byte(k);
                        body.bytes.push_back(0x85); // i2l
                        emit_int_const(body.bytes, cpb, static_cast<int32_t>(k * 8));
                        body.bytes.push_back(0x79); // lshl
                        body.bytes.push_back(0x81); // lor
                    }
                    if (ek == 'D') {
                        body.bytes.push_back(0xB8); push_u2(body.bytes, dbits_ref);
                    }
                }
                body.bytes.push_back(astore_op);

                // s_idx += 1
                emit_iload(body.bytes, s_idx);
                emit_int_const(body.bytes, cpb, 1);
                body.bytes.push_back(0x60);
                emit_istore(body.bytes, s_idx);
                ops.push_back(std::move(body));

                JvmOp back;
                back.kind = JvmOp::GOTO;
                back.target_label = lbl_head;
                ops.push_back(std::move(back));
            }

            // Done label
            make_loop_smt(lbl_done);
            JvmOp done_nop;
            done_nop.def_label = lbl_done;
            done_nop.bytes.push_back(0x00); // nop
            ops.push_back(std::move(done_nop));
        }
    }

    // -----------------------------------------------------------------------
    // Main Lowering Driver
    // -----------------------------------------------------------------------
    bool lower(ParsedCode& out_code) {
        if (!parse_code_header_and_insns()) return false;
        if (!run_type_inference()) return false;

        const size_t n = insns.size();
        // Assign one label per Dalvik instruction index: [0 .. n-1]
        int32_t next_label = static_cast<int32_t>(n);

        // Allocate one landing-stub label per reachable handler target
        std::unordered_map<int32_t, int32_t> handler_stub_label;
        for (const auto& kv : handler_catch_tid) {
            if (visited[static_cast<size_t>(kv.first)]) {
                handler_stub_label.emplace(kv.first, next_label++);
            }
        }

        std::vector<JvmOp> ops;
        ops.reserve(n * 2 + 16);
        std::vector<SmtEntrySpec> smt_specs;
        std::vector<uint8_t> label_has_smt(n, 0);

        struct EdgeTrampoline {
            int32_t label_id;
            int32_t dst_label;
            std::vector<uint8_t> mat_bytes;
            std::vector<DType> smt_locals;
        };
        std::vector<EdgeTrampoline> trampolines;

        auto ensure_insn_smt = [&](size_t idx) {
            if (idx < n && !label_has_smt[idx] && visited[idx] && !insns[idx].fused_into_prev) {
                label_has_smt[idx] = 1;
                SmtEntrySpec sp;
                sp.label_id = static_cast<int32_t>(idx);
                sp.locals = make_smt_locals(jvm_in[idx], in_uninit_this[idx] != 0);
                smt_specs.push_back(std::move(sp));
            }
        };

        auto make_branch_target = [&](int32_t dst_insn,
                                      const std::vector<DType>& out_jvm,
                                      const std::vector<DType>& out_dt,
                                      bool out_uflag) -> int32_t {
            ensure_insn_smt(static_cast<size_t>(dst_insn));
            std::vector<uint8_t> mat;
            build_edge_mat(mat, out_jvm, out_dt, jvm_in[static_cast<size_t>(dst_insn)]);
            if (mat.empty()) return dst_insn;
            int32_t tlbl = next_label++;
            trampolines.push_back({tlbl, dst_insn, std::move(mat), make_smt_locals(out_jvm, out_uflag)});
            return tlbl;
        };

        // 1. Entry prologue copying JVM params [0..ins_size-1] -> [jloc(param_base)..jloc(registers_size-1)]
        if (local_offset > 0 && ins_size > 0) {
            JvmOp pro;
            uint16_t src = 0;
            uint16_t dst = param_base;
            if (!is_static) {
                emit_aload(pro.bytes, src++);
                emit_astore(pro.bytes, jloc(dst++));
            }
            for (const auto& pd : param_descs) {
                DType dt = rt.desc_to_dtype(pd);
                if (dt.kind == DKind::Int) {
                    emit_iload(pro.bytes, src++); emit_istore(pro.bytes, jloc(dst++));
                } else if (dt.kind == DKind::Float) {
                    emit_fload(pro.bytes, src++); emit_fstore(pro.bytes, jloc(dst++));
                } else if (dt.kind == DKind::Long) {
                    emit_lload(pro.bytes, src); emit_lstore(pro.bytes, jloc(dst));
                    src += 2; dst += 2;
                } else if (dt.kind == DKind::Double) {
                    emit_dload(pro.bytes, src); emit_dstore(pro.bytes, jloc(dst));
                    src += 2; dst += 2;
                } else {
                    emit_aload(pro.bytes, src++); emit_astore(pro.bytes, jloc(dst++));
                }
            }
            ops.push_back(std::move(pro));
        }

        // Per-instruction body op index ranges (for try_item mapping & line numbers)
        std::vector<int32_t> insn_body_start(n, -1);
        std::vector<int32_t> insn_body_end(n, -1); // exclusive op index
        uint16_t extra_scratch_locals = 0;

        bool prev_uncond_transfer = false;
        std::vector<std::string> inv_params;

        for (size_t i = 0; i < n; ++i) {
            const DalvikInsn& di = insns[i];
            if (!visited[i] || di.fused_into_prev) continue;

            // move-exception is only entered from its dedicated exception landing stub;
            // we emit its `astore` inside the landing stub and skip it in the main stream!
            if (di.op == 0x0D) {
                continue;
            }

            bool need_smt = di.is_branch_target || di.is_handler_target || prev_uncond_transfer;
            if (need_smt) ensure_insn_smt(i);
            prev_uncond_transfer = false;

            const auto& cur_dt = in_state[i];
            const auto& cur_jvm = jvm_in[i];
            bool cur_u = in_uninit_this[i] != 0;

            std::vector<DType> out_dt = cur_dt;
            std::vector<DType> out_jvm = cur_jvm;
            bool out_u = cur_u;
            bool falls_through = true;
            size_t next_i = (di.fused_result_reg >= 0) ? (i + 2) : (i + 1);

            int32_t body_begin = static_cast<int32_t>(ops.size());
            JvmOp op_main;
            op_main.def_label = static_cast<int32_t>(i);
            auto& b = op_main.bytes;

            bool emitted_custom_ops = false;

            switch (di.op) {
                case 0x00: // nop
                    b.push_back(0x00);
                    break;
                case 0x01: case 0x02: case 0x03: { // move*
                    DType src = cur_dt[di.vB];
                    set_reg1(out_dt, di.vA, src);
                    if (src.is_virtual_const()) {
                        DType req = (next_i < n) ? jvm_in[next_i][di.vA] : DType::top();
                        if (req.kind == DKind::Int) {
                            push_reg_int(b, di.vB, src); emit_istore(b, jloc(di.vA));
                            set_reg1(out_jvm, di.vA, DType::d_int());
                        } else if (req.kind == DKind::Float) {
                            push_reg_float(b, di.vB, src); emit_fstore(b, jloc(di.vA));
                            set_reg1(out_jvm, di.vA, DType::d_float());
                        } else if (req.kind == DKind::Null || req.kind == DKind::Ref) {
                            b.push_back(0x01); emit_astore(b, jloc(di.vA));
                            set_reg1(out_jvm, di.vA, DType::d_null());
                        } else {
                            set_reg1(out_jvm, di.vA, DType::top());
                        }
                    } else if (cur_jvm[di.vB].kind == DKind::Float) {
                        emit_fload(b, jloc(di.vB)); emit_fstore(b, jloc(di.vA));
                        set_reg1(out_jvm, di.vA, DType::d_float());
                    } else if (cur_jvm[di.vB].is_ref_like()) {
                        emit_aload(b, jloc(di.vB)); emit_astore(b, jloc(di.vA));
                        set_reg1(out_jvm, di.vA, cur_jvm[di.vB]);
                    } else if (cur_jvm[di.vB].kind == DKind::Int) {
                        emit_iload(b, jloc(di.vB)); emit_istore(b, jloc(di.vA));
                        set_reg1(out_jvm, di.vA, DType::d_int());
                    } else {
                        set_reg1(out_jvm, di.vA, DType::top());
                    }
                    break;
                }
                case 0x04: case 0x05: case 0x06: { // move-wide*
                    DType src = cur_dt[di.vB];
                    set_reg2(out_dt, di.vA, src);
                    if (src.is_virtual_const()) {
                        DType req = (next_i < n) ? jvm_in[next_i][di.vA] : DType::top();
                        if (req.kind == DKind::Double) {
                            push_reg_double(b, di.vB, src); emit_dstore(b, jloc(di.vA));
                            set_reg2(out_jvm, di.vA, DType::d_double());
                        } else if (req.kind == DKind::Long) {
                            push_reg_long(b, di.vB, src); emit_lstore(b, jloc(di.vA));
                            set_reg2(out_jvm, di.vA, DType::d_long());
                        } else {
                            set_reg1(out_jvm, di.vA, DType::top());
                            set_reg1(out_jvm, static_cast<uint16_t>(di.vA + 1), DType::top());
                        }
                    } else if (cur_jvm[di.vB].kind == DKind::Double) {
                        emit_dload(b, jloc(di.vB)); emit_dstore(b, jloc(di.vA));
                        set_reg2(out_jvm, di.vA, DType::d_double());
                    } else if (cur_jvm[di.vB].kind == DKind::Long) {
                        emit_lload(b, jloc(di.vB)); emit_lstore(b, jloc(di.vA));
                        set_reg2(out_jvm, di.vA, DType::d_long());
                    } else {
                        set_reg1(out_jvm, di.vA, DType::top());
                        set_reg1(out_jvm, static_cast<uint16_t>(di.vA + 1), DType::top());
                    }
                    break;
                }
                case 0x07: case 0x08: case 0x09: { // move-object*
                    DType src = cur_dt[di.vB];
                    if (src.kind == DKind::Zero32) {
                        b.push_back(0x01); emit_astore(b, jloc(di.vA));
                        set_reg1(out_dt, di.vA, DType::d_null());
                        set_reg1(out_jvm, di.vA, DType::d_null());
                    } else if (cur_jvm[di.vB].is_ref_like()) {
                        emit_aload(b, jloc(di.vB)); emit_astore(b, jloc(di.vA));
                        set_reg1(out_dt, di.vA, src);
                        set_reg1(out_jvm, di.vA, cur_jvm[di.vB]);
                    } else {
                        set_reg1(out_dt, di.vA, DType::top());
                        set_reg1(out_jvm, di.vA, DType::top());
                    }
                    break;
                }
                case 0x0E: // return-void
                    b.push_back(0xB1);
                    falls_through = false;
                    prev_uncond_transfer = true;
                    break;
                case 0x0F: // return (I/Z/B/C/S or F)
                    if (ret_desc == "F") {
                        push_reg_float(b, di.vA, cur_dt[di.vA]);
                        b.push_back(0xAE); // freturn
                    } else {
                        push_reg_int(b, di.vA, cur_dt[di.vA]);
                        b.push_back(0xAC); // ireturn
                    }
                    falls_through = false;
                    prev_uncond_transfer = true;
                    break;
                case 0x10: // return-wide (J or D)
                    if (ret_desc == "D") {
                        push_reg_double(b, di.vA, cur_dt[di.vA]);
                        b.push_back(0xAF); // dreturn
                    } else {
                        push_reg_long(b, di.vA, cur_dt[di.vA]);
                        b.push_back(0xAD); // lreturn
                    }
                    falls_through = false;
                    prev_uncond_transfer = true;
                    break;
                case 0x11: { // return-object
                    std::string iname = dex_desc_to_internal(ret_desc);
                    uint32_t rtid = iname.empty() ? kTidObject : rt.intern(iname);
                    push_reg_ref(b, di.vA, cur_dt[di.vA], rtid, false);
                    b.push_back(0xB0); // areturn
                    falls_through = false;
                    prev_uncond_transfer = true;
                    break;
                }
                case 0x12: case 0x13: case 0x14: case 0x15: { // const* 32-bit
                    uint32_t bits = static_cast<uint32_t>(static_cast<int32_t>(di.imm));
                    DType cdt = (bits == 0) ? DType::zero32() : DType::const32(bits);
                    set_reg1(out_dt, di.vA, cdt);
                    // Eagerly materialize only if next instruction requires concrete local (e.g. inside try)
                    DType req = (next_i < n) ? jvm_in[next_i][di.vA] : DType::top();
                    if (req.kind == DKind::Int) {
                        emit_int_const(b, cpb, static_cast<int32_t>(bits));
                        emit_istore(b, jloc(di.vA));
                        set_reg1(out_jvm, di.vA, DType::d_int());
                    } else if (req.kind == DKind::Float) {
                        emit_float_bits_const(b, cpb, bits);
                        emit_fstore(b, jloc(di.vA));
                        set_reg1(out_jvm, di.vA, DType::d_float());
                    } else if ((req.kind == DKind::Null || req.kind == DKind::Ref) && bits == 0) {
                        b.push_back(0x01);
                        emit_astore(b, jloc(di.vA));
                        set_reg1(out_jvm, di.vA, DType::d_null());
                    } else {
                        set_reg1(out_jvm, di.vA, DType::top());
                    }
                    break;
                }
                case 0x16: case 0x17: case 0x18: case 0x19: { // const-wide*
                    uint64_t bits = static_cast<uint64_t>(di.imm);
                    DType cdt = DType::const64(bits);
                    set_reg2(out_dt, di.vA, cdt);
                    DType req = (next_i < n) ? jvm_in[next_i][di.vA] : DType::top();
                    if (req.kind == DKind::Double) {
                        emit_double_bits_const(b, cpb, bits);
                        emit_dstore(b, jloc(di.vA));
                        set_reg2(out_jvm, di.vA, DType::d_double());
                    } else if (req.kind == DKind::Long) {
                        emit_long_const(b, cpb, static_cast<int64_t>(bits));
                        emit_lstore(b, jloc(di.vA));
                        set_reg2(out_jvm, di.vA, DType::d_long());
                    } else {
                        set_reg1(out_jvm, di.vA, DType::top());
                        set_reg1(out_jvm, static_cast<uint16_t>(di.vA + 1), DType::top());
                    }
                    break;
                }
                case 0x1A: case 0x1B: // const-string*
                    emit_ldc(b, cpb.str_ref(dex.strings[di.idx]));
                    emit_astore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::ref(kTidString));
                    set_reg1(out_jvm, di.vA, DType::ref(kTidString));
                    break;
                case 0x1C: { // const-class
                    const std::string& td = dex.types[di.idx];
                    if (const char* box = prim_box_owner(td)) {
                        b.push_back(0xB2); // getstatic <Box>.TYPE:Ljava/lang/Class;
                        push_u2(b, cpb.field_ref(box, "TYPE", "Ljava/lang/Class;"));
                    } else {
                        std::string iname = dex_desc_to_internal(td);
                        emit_ldc(b, cpb.cls_ref(iname.empty() ? "java/lang/Object" : iname));
                    }
                    emit_astore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::ref(kTidClass));
                    set_reg1(out_jvm, di.vA, DType::ref(kTidClass));
                    break;
                }
                case 0x1D: // monitor-enter
                    push_reg_ref(b, di.vA, cur_dt[di.vA], kTidObject, false);
                    b.push_back(0xC2);
                    break;
                case 0x1E: // monitor-exit
                    push_reg_ref(b, di.vA, cur_dt[di.vA], kTidObject, false);
                    b.push_back(0xC3);
                    break;
                case 0x1F: { // check-cast
                    std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                    if (iname.empty()) iname = "java/lang/Object";
                    uint32_t tid = rt.intern(iname);
                    push_reg_ref(b, di.vA, cur_dt[di.vA], kTidObject, false);
                    b.push_back(0xC0);
                    push_u2(b, cpb.cls_ref(iname));
                    emit_astore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::ref(tid));
                    set_reg1(out_jvm, di.vA, DType::ref(tid));
                    break;
                }
                case 0x20: { // instance-of
                    std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                    if (iname.empty()) iname = "java/lang/Object";
                    push_reg_ref(b, di.vB, cur_dt[di.vB], kTidObject, false);
                    b.push_back(0xC1);
                    push_u2(b, cpb.cls_ref(iname));
                    emit_istore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::d_int());
                    set_reg1(out_jvm, di.vA, DType::d_int());
                    break;
                }
                case 0x21: { // array-length
                    DType adt = cur_dt[di.vB];
                    if (adt.kind == DKind::Zero32) {
                        b.push_back(0x01); // aconst_null
                    } else {
                        emit_aload(b, jloc(di.vB));
                        if (adt.kind == DKind::Ref) {
                            const std::string& an = rt.name_of(static_cast<uint32_t>(adt.payload));
                            if (an.empty() || an[0] != '[') {
                                b.push_back(0xC0);
                                push_u2(b, cpb.cls_ref("[Ljava/lang/Object;"));
                            }
                        }
                    }
                    b.push_back(0xBE); // arraylength
                    emit_istore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::d_int());
                    set_reg1(out_jvm, di.vA, DType::d_int());
                    break;
                }
                case 0x22: { // new-instance
                    std::string iname = dex_desc_to_internal(dex.types[di.idx]);
                    if (iname.empty() || iname[0] == '[') return fail("new-instance with invalid class type");
                    op_main.new_dex_pc = static_cast<int32_t>(di.dex_pc);
                    b.push_back(0xBB); // new (MUST be byte 0 of op_main so new_dex_pc == op_main.jvm_pc!)
                    push_u2(b, cpb.cls_ref(iname));
                    emit_astore(b, jloc(di.vA));
                    DType u = DType::uninit(di.dex_pc);
                    for (auto& slot : out_dt) if (slot == u) slot = DType::top();
                    for (auto& slot : out_jvm) if (slot == u) slot = DType::top();
                    set_reg1(out_dt, di.vA, u);
                    set_reg1(out_jvm, di.vA, u);
                    break;
                }
                case 0x23: { // new-array
                    const std::string& ad = dex.types[di.idx];
                    if (ad.size() < 2 || ad[0] != '[') {
                        return fail("new-array requires array type descriptor");
                    }
                    std::string iname = dex_desc_to_internal(ad);
                    if (iname.empty()) return fail("new-array has invalid array descriptor");
                    push_reg_int(b, di.vB, cur_dt[di.vB]);
                    emit_new_array_for_desc(b, cpb, ad);
                    emit_astore(b, jloc(di.vA));
                    uint32_t tid = rt.intern(iname);
                    set_reg1(out_dt, di.vA, DType::ref(tid));
                    set_reg1(out_jvm, di.vA, DType::ref(tid));
                    break;
                }
                case 0x24: case 0x25: { // filled-new-array*
                    const std::string& ad = dex.types[di.idx];
                    if (ad.size() < 2 || ad[0] != '[') {
                        return fail("filled-new-array requires array type descriptor");
                    }
                    std::string_view elem = std::string_view(ad).substr(1);
                    if (elem == "J" || elem == "D" || elem == "V") {
                        return fail("filled-new-array does not support wide or void element type");
                    }
                    if (elem[0] == 'L' && (elem.size() < 3 || elem.back() != ';')) {
                        return fail("filled-new-array has invalid element descriptor");
                    }
                    std::string iname = dex_desc_to_internal(ad);
                    if (iname.empty()) return fail("filled-new-array has invalid array descriptor");
                    emit_int_const(b, cpb, static_cast<int32_t>(di.argc));
                    emit_new_array_for_desc(b, cpb, ad);
                    uint8_t astore_op = 0x53; // aastore
                    if (elem == "I") astore_op = 0x4F;
                    else if (elem == "F") astore_op = 0x51;
                    else if (elem == "B" || elem == "Z") astore_op = 0x54;
                    else if (elem == "C") astore_op = 0x55;
                    else if (elem == "S") astore_op = 0x56;
                    for (uint16_t k = 0; k < di.argc; ++k) {
                        b.push_back(0x59); // dup
                        emit_int_const(b, cpb, static_cast<int32_t>(k));
                        uint16_t ar = invoke_arg_reg(di, k);
                        push_reg_for_desc(b, ar, cur_dt[ar], elem);
                        b.push_back(astore_op);
                    }
                    if (max_stack < 5) max_stack = 5;
                    if (di.fused_result_reg >= 0) {
                        uint16_t dst = static_cast<uint16_t>(di.fused_result_reg);
                        emit_astore(b, jloc(dst));
                        uint32_t tid = rt.intern(iname);
                        set_reg1(out_dt, dst, DType::ref(tid));
                        set_reg1(out_jvm, dst, DType::ref(tid));
                    } else {
                        b.push_back(0x57); // pop
                    }
                    break;
                }
                case 0x26: { // fill-array-data
                    emitted_custom_ops = true;
                    // Attach label i to the first emitted op of fill-array-data
                    size_t before = ops.size();
                    emit_fill_array_data(ops, smt_specs, next_label, extra_scratch_locals,
                                         di, fills[static_cast<size_t>(di.fill_idx)],
                                         cur_jvm, cur_dt, cur_u);
                    if (ops.size() > before) ops[before].def_label = static_cast<int32_t>(i);
                    break;
                }
                case 0x27: // throw
                    push_reg_ref(b, di.vA, cur_dt[di.vA], kTidThrowable, false);
                    b.push_back(0xBF); // athrow
                    falls_through = false;
                    prev_uncond_transfer = true;
                    break;
                case 0x28: case 0x29: case 0x2A: { // goto*
                    emitted_custom_ops = true;
                    falls_through = false;
                    prev_uncond_transfer = true;
                    ensure_insn_smt(static_cast<size_t>(di.target_insn));
                    std::vector<uint8_t> mat;
                    build_edge_mat(mat, out_jvm, out_dt, jvm_in[static_cast<size_t>(di.target_insn)]);
                    if (!mat.empty()) {
                        JvmOp mop;
                        mop.def_label = static_cast<int32_t>(i);
                        mop.bytes = std::move(mat);
                        ops.push_back(std::move(mop));
                        JvmOp gop;
                        gop.kind = JvmOp::GOTO;
                        gop.target_label = di.target_insn;
                        ops.push_back(std::move(gop));
                    } else {
                        JvmOp gop;
                        gop.kind = JvmOp::GOTO;
                        gop.def_label = static_cast<int32_t>(i);
                        gop.target_label = di.target_insn;
                        ops.push_back(std::move(gop));
                    }
                    break;
                }
                case 0x2B: case 0x2C: { // packed-switch / sparse-switch
                    emitted_custom_ops = true;
                    const auto& sw = switches[static_cast<size_t>(di.switch_idx)];
                    if (sw.target_insns.empty()) {
                        JvmOp nop_op;
                        nop_op.def_label = static_cast<int32_t>(i);
                        push_reg_int(nop_op.bytes, di.vA, cur_dt[di.vA]);
                        nop_op.bytes.push_back(0x57); // pop
                        ops.push_back(std::move(nop_op));
                    } else {
                        JvmOp load_op;
                        load_op.def_label = static_cast<int32_t>(i);
                        push_reg_int(load_op.bytes, di.vA, cur_dt[di.vA]);
                        ops.push_back(std::move(load_op));

                        JvmOp swop;
                        int32_t def_tgt = make_branch_target(static_cast<int32_t>(next_i), out_jvm, out_dt, out_u);
                        swop.target_label = def_tgt;
                        if (sw.is_packed) {
                            int64_t hi64 = int64_t(sw.first_key) + int64_t(sw.target_insns.size()) - 1;
                            if (hi64 <= std::numeric_limits<int32_t>::max()) {
                                swop.kind = JvmOp::TABLESWITCH;
                                swop.switch_low = sw.first_key;
                                swop.switch_targets.reserve(sw.target_insns.size());
                                for (int32_t ti : sw.target_insns) {
                                    swop.switch_targets.push_back(make_branch_target(ti, out_jvm, out_dt, out_u));
                                }
                            } else {
                                return fail("packed-switch key overflow");
                            }
                        } else {
                            swop.kind = JvmOp::LOOKUPSWITCH;
                            // Ensure keys strictly sorted (DEX requires ascending; sort defensively)
                            std::vector<std::pair<int32_t, int32_t>> pairs;
                            pairs.reserve(sw.keys.size());
                            for (size_t k = 0; k < sw.keys.size(); ++k) {
                                pairs.emplace_back(sw.keys[k], sw.target_insns[k]);
                            }
                            std::sort(pairs.begin(), pairs.end(),
                                      [](const auto& a, const auto& b) { return a.first < b.first; });
                            swop.switch_keys.reserve(pairs.size());
                            swop.switch_targets.reserve(pairs.size());
                            for (size_t k = 0; k < pairs.size(); ++k) {
                                if (k > 0 && pairs[k].first == pairs[k - 1].first) continue;
                                swop.switch_keys.push_back(pairs[k].first);
                                swop.switch_targets.push_back(
                                    make_branch_target(pairs[k].second, out_jvm, out_dt, out_u));
                            }
                        }
                        ops.push_back(std::move(swop));
                        falls_through = false;
                        prev_uncond_transfer = true;
                    }
                    break;
                }
                case 0x2D: case 0x2E: // cmpl-float / cmpg-float
                    push_reg_float(b, di.vB, cur_dt[di.vB]);
                    push_reg_float(b, di.vC, cur_dt[di.vC]);
                    b.push_back(di.op == 0x2D ? 0x95 : 0x96);
                    emit_istore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::d_int());
                    set_reg1(out_jvm, di.vA, DType::d_int());
                    break;
                case 0x2F: case 0x30: // cmpl-double / cmpg-double
                    push_reg_double(b, di.vB, cur_dt[di.vB]);
                    push_reg_double(b, di.vC, cur_dt[di.vC]);
                    b.push_back(di.op == 0x2F ? 0x97 : 0x98);
                    emit_istore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::d_int());
                    set_reg1(out_jvm, di.vA, DType::d_int());
                    break;
                case 0x31: // cmp-long
                    push_reg_long(b, di.vB, cur_dt[di.vB]);
                    push_reg_long(b, di.vC, cur_dt[di.vC]);
                    b.push_back(0x94); // lcmp
                    emit_istore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::d_int());
                    set_reg1(out_jvm, di.vA, DType::d_int());
                    break;
                case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37: { // if-xx
                    emitted_custom_ops = true;
                    bool is_ref_cmp = (di.op == 0x32 || di.op == 0x33) &&
                                      (cur_dt[di.vA].is_ref_like() || cur_dt[di.vB].is_ref_like());
                    JvmOp ld;
                    ld.def_label = static_cast<int32_t>(i);
                    uint8_t jop = 0;
                    if (is_ref_cmp) {
                        push_reg_ref(ld.bytes, di.vA, cur_dt[di.vA], kTidObject, true);
                        push_reg_ref(ld.bytes, di.vB, cur_dt[di.vB], kTidObject, true);
                        jop = (di.op == 0x32) ? 0xA5 : 0xA6; // if_acmpeq / if_acmpne
                    } else {
                        push_reg_int(ld.bytes, di.vA, cur_dt[di.vA]);
                        push_reg_int(ld.bytes, di.vB, cur_dt[di.vB]);
                        jop = static_cast<uint8_t>(0x9F + (di.op - 0x32)); // if_icmpeq..if_icmple
                    }
                    ops.push_back(std::move(ld));
                    JvmOp br;
                    br.kind = JvmOp::IF_COND;
                    br.cond_op = jop;
                    br.target_label = make_branch_target(di.target_insn, out_jvm, out_dt, out_u);
                    br.has_fallthrough_locals = true;
                    br.fallthrough_locals = make_smt_locals(out_jvm, out_u);
                    ops.push_back(std::move(br));
                    break;
                }
                case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: { // if-xxz
                    emitted_custom_ops = true;
                    bool is_ref_cmp = (di.op == 0x38 || di.op == 0x39) && cur_dt[di.vA].is_ref_like();
                    JvmOp ld;
                    ld.def_label = static_cast<int32_t>(i);
                    uint8_t jop = 0;
                    if (is_ref_cmp) {
                        push_reg_ref(ld.bytes, di.vA, cur_dt[di.vA], kTidObject, true);
                        jop = (di.op == 0x38) ? 0xC6 : 0xC7; // ifnull / ifnonnull
                    } else {
                        push_reg_int(ld.bytes, di.vA, cur_dt[di.vA]);
                        jop = static_cast<uint8_t>(0x99 + (di.op - 0x38)); // ifeq..ifle
                    }
                    ops.push_back(std::move(ld));
                    JvmOp br;
                    br.kind = JvmOp::IF_COND;
                    br.cond_op = jop;
                    br.target_label = make_branch_target(di.target_insn, out_jvm, out_dt, out_u);
                    br.has_fallthrough_locals = true;
                    br.fallthrough_locals = make_smt_locals(out_jvm, out_u);
                    ops.push_back(std::move(br));
                    break;
                }
                case 0x44: { // aget (I or F)
                    DType arr = cur_dt[di.vB];
                    bool is_i = (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[I");
                    bool is_f = !is_i &&
                                ((arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[F") ||
                                 (next_i < n && in_state[next_i][di.vA].kind == DKind::Float));
                    push_reg_ref(b, di.vB, arr, rt.intern(is_f ? "[F" : "[I"), false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    b.push_back(is_f ? 0x30 : 0x2E); // faload / iaload
                    if (is_f) {
                        emit_fstore(b, jloc(di.vA));
                        set_reg1(out_dt, di.vA, DType::d_float());
                        set_reg1(out_jvm, di.vA, DType::d_float());
                    } else {
                        emit_istore(b, jloc(di.vA));
                        set_reg1(out_dt, di.vA, DType::d_int());
                        set_reg1(out_jvm, di.vA, DType::d_int());
                    }
                    break;
                }
                case 0x45: { // aget-wide (J or D)
                    DType arr = cur_dt[di.vB];
                    bool is_j = (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[J");
                    bool is_d = !is_j &&
                                ((arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[D") ||
                                 (next_i < n && in_state[next_i][di.vA].kind == DKind::Double));
                    push_reg_ref(b, di.vB, arr, rt.intern(is_d ? "[D" : "[J"), false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    b.push_back(is_d ? 0x31 : 0x2F); // daload / laload
                    if (is_d) {
                        emit_dstore(b, jloc(di.vA));
                        set_reg2(out_dt, di.vA, DType::d_double());
                        set_reg2(out_jvm, di.vA, DType::d_double());
                    } else {
                        emit_lstore(b, jloc(di.vA));
                        set_reg2(out_dt, di.vA, DType::d_long());
                        set_reg2(out_jvm, di.vA, DType::d_long());
                    }
                    break;
                }
                case 0x46: { // aget-object
                    DType arr = cur_dt[di.vB];
                    DType elem_dt = DType::ref(kTidObject);
                    bool need_arr_cast = false;
                    if (arr.kind == DKind::Null || arr.kind == DKind::Zero32) {
                        elem_dt = DType::d_null();
                    } else if (arr.kind == DKind::Ref) {
                        const std::string& an = rt.name_of(static_cast<uint32_t>(arr.payload));
                        if (an.size() >= 4 && an[0] == '[' && an[1] == 'L' && an.back() == ';') {
                            elem_dt = DType::ref(rt.intern(an.substr(2, an.size() - 3)));
                        } else if (an.size() >= 2 && an[0] == '[' && an[1] == '[') {
                            elem_dt = DType::ref(rt.intern(an.substr(1)));
                        } else {
                            need_arr_cast = true;
                        }
                    } else {
                        need_arr_cast = true;
                    }
                    push_reg_ref(b, di.vB, arr, need_arr_cast ? kTidObjArray : kTidObject, false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    b.push_back(0x32); // aaload
                    emit_astore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, elem_dt);
                    set_reg1(out_jvm, di.vA, elem_dt);
                    break;
                }
                case 0x47: case 0x48: case 0x49: case 0x4A: { // aget-boolean/byte/char/short
                    const char* aty = (di.op == 0x47) ? "[Z" : (di.op == 0x48) ? "[B" :
                                      (di.op == 0x49) ? "[C" : "[S";
                    uint8_t jop = (di.op <= 0x48) ? 0x33 : (di.op == 0x49) ? 0x34 : 0x35;
                    push_reg_ref(b, di.vB, cur_dt[di.vB], rt.intern(aty), false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    b.push_back(jop);
                    emit_istore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::d_int());
                    set_reg1(out_jvm, di.vA, DType::d_int());
                    break;
                }
                case 0x4B: { // aput (I or F)
                    DType arr = cur_dt[di.vB];
                    bool is_i = (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[I");
                    bool is_f = !is_i &&
                                ((arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[F") ||
                                 (cur_dt[di.vA].kind == DKind::Float));
                    push_reg_ref(b, di.vB, arr, rt.intern(is_f ? "[F" : "[I"), false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    if (is_f) { push_reg_float(b, di.vA, cur_dt[di.vA]); b.push_back(0x51); }
                    else { push_reg_int(b, di.vA, cur_dt[di.vA]); b.push_back(0x4F); }
                    break;
                }
                case 0x4C: { // aput-wide (J or D)
                    DType arr = cur_dt[di.vB];
                    bool is_j = (arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[J");
                    bool is_d = !is_j &&
                                ((arr.kind == DKind::Ref && rt.name_of(static_cast<uint32_t>(arr.payload)) == "[D") ||
                                 (cur_dt[di.vA].kind == DKind::Double));
                    push_reg_ref(b, di.vB, arr, rt.intern(is_d ? "[D" : "[J"), false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    if (is_d) { push_reg_double(b, di.vA, cur_dt[di.vA]); b.push_back(0x52); }
                    else { push_reg_long(b, di.vA, cur_dt[di.vA]); b.push_back(0x50); }
                    break;
                }
                case 0x4D: { // aput-object
                    DType arr = cur_dt[di.vB];
                    bool need_arr_cast = false;
                    if (arr.kind == DKind::Ref) {
                        const std::string& an = rt.name_of(static_cast<uint32_t>(arr.payload));
                        if (!(an.size() >= 2 && an[0] == '[' && (an[1] == 'L' || an[1] == '['))) {
                            need_arr_cast = true;
                        }
                    } else if (arr.kind != DKind::Null && arr.kind != DKind::Zero32) {
                        need_arr_cast = true;
                    }
                    push_reg_ref(b, di.vB, arr, need_arr_cast ? kTidObjArray : kTidObject, false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    push_reg_ref(b, di.vA, cur_dt[di.vA], kTidObject, false);
                    b.push_back(0x53); // aastore
                    break;
                }
                case 0x4E: case 0x4F: case 0x50: case 0x51: { // aput-boolean/byte/char/short
                    const char* aty = (di.op == 0x4E) ? "[Z" : (di.op == 0x4F) ? "[B" :
                                      (di.op == 0x50) ? "[C" : "[S";
                    uint8_t jop = (di.op <= 0x4F) ? 0x54 : (di.op == 0x50) ? 0x55 : 0x56;
                    push_reg_ref(b, di.vB, cur_dt[di.vB], rt.intern(aty), false);
                    push_reg_int(b, di.vC, cur_dt[di.vC]);
                    push_reg_int(b, di.vA, cur_dt[di.vA]);
                    b.push_back(jop);
                    break;
                }
                case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: { // iget*
                    const auto& f = dex.fields[di.idx];
                    push_reg_ref(b, di.vB, cur_dt[di.vB], rt.intern(f.owner_internal), false);
                    b.push_back(0xB4); // getfield
                    push_u2(b, cpb.field_ref(f.owner_internal, f.name, f.type_desc));
                    DType ft = rt.desc_to_dtype(f.type_desc);
                    if (ft.kind == DKind::Int) { emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, ft); set_reg1(out_jvm, di.vA, ft); }
                    else if (ft.kind == DKind::Float) { emit_fstore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, ft); set_reg1(out_jvm, di.vA, ft); }
                    else if (ft.kind == DKind::Long) { emit_lstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, ft); set_reg2(out_jvm, di.vA, ft); }
                    else if (ft.kind == DKind::Double) { emit_dstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, ft); set_reg2(out_jvm, di.vA, ft); }
                    else { emit_astore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, ft); set_reg1(out_jvm, di.vA, ft); }
                    break;
                }
                case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: { // iput*
                    const auto& f = dex.fields[di.idx];
                    bool allow_uninit = (cur_dt[di.vB].kind == DKind::UninitThis && f.owner_internal == cls.name);
                    push_reg_ref(b, di.vB, cur_dt[di.vB], rt.intern(f.owner_internal), allow_uninit);
                    push_reg_for_desc(b, di.vA, cur_dt[di.vA], f.type_desc);
                    b.push_back(0xB5); // putfield
                    push_u2(b, cpb.field_ref(f.owner_internal, f.name, f.type_desc));
                    break;
                }
                case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: { // sget*
                    const auto& f = dex.fields[di.idx];
                    b.push_back(0xB2); // getstatic
                    push_u2(b, cpb.field_ref(f.owner_internal, f.name, f.type_desc));
                    DType ft = rt.desc_to_dtype(f.type_desc);
                    if (ft.kind == DKind::Int) { emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, ft); set_reg1(out_jvm, di.vA, ft); }
                    else if (ft.kind == DKind::Float) { emit_fstore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, ft); set_reg1(out_jvm, di.vA, ft); }
                    else if (ft.kind == DKind::Long) { emit_lstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, ft); set_reg2(out_jvm, di.vA, ft); }
                    else if (ft.kind == DKind::Double) { emit_dstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, ft); set_reg2(out_jvm, di.vA, ft); }
                    else { emit_astore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, ft); set_reg1(out_jvm, di.vA, ft); }
                    break;
                }
                case 0x67: case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: { // sput*
                    const auto& f = dex.fields[di.idx];
                    push_reg_for_desc(b, di.vA, cur_dt[di.vA], f.type_desc);
                    b.push_back(0xB3); // putstatic
                    push_u2(b, cpb.field_ref(f.owner_internal, f.name, f.type_desc));
                    break;
                }
                case 0x6E: case 0x6F: case 0x70: case 0x71: case 0x72:
                case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
                case 0xFA: case 0xFB: case 0xFC: case 0xFD: {
                    std::string owner, mname, mdesc, mret;
                    bool st_call = false;
                    uint16_t cp_indy = 0;
                    if (!get_invoke_info(di, owner, mname, mdesc, mret, inv_params, st_call, cp_indy)) {
                        return false;
                    }
                    uint32_t pushed_words = 0;
                    uint16_t arg_pos = 0;
                    bool is_ctor_call = !st_call && (di.op == 0x70 || di.op == 0x76) && mname == "<init>";
                    if (!st_call) {
                        if (arg_pos >= di.argc) return fail("missing receiver register for invoke");
                        uint16_t rr = invoke_arg_reg(di, arg_pos++);
                        uint32_t otid = owner.empty() ? kTidObject : rt.intern(owner);
                        push_reg_ref(b, rr, cur_dt[rr], otid, is_ctor_call);
                        pushed_words += 1;
                    }
                    for (const auto& pd : inv_params) {
                        uint16_t w = (pd == "J" || pd == "D") ? 2 : 1;
                        if (arg_pos + w > di.argc) return fail("insufficient invoke arg registers");
                        uint16_t ar = invoke_arg_reg(di, arg_pos);
                        if (w == 2) {
                            if (!check_wide(ar)) return fail("invoke wide arg register out of bounds");
                            if (!di.is_range && invoke_arg_reg(di, static_cast<uint16_t>(arg_pos + 1)) != ar + 1) {
                                return fail("invoke wide arg registers must be contiguous");
                            }
                        }
                        push_reg_for_desc(b, ar, cur_dt[ar], pd);
                        arg_pos += w;
                        pushed_words += w;
                    }
                    if (pushed_words + 2 > max_stack) max_stack = static_cast<uint16_t>(pushed_words + 2);

                    if (di.op == 0xFC || di.op == 0xFD) { // invoke-custom -> invokedynamic
                        b.push_back(0xBA);
                        push_u2(b, cp_indy);
                        b.push_back(0x00);
                        b.push_back(0x00);
                    } else if (di.op == 0x72 || di.op == 0x78) { // invoke-interface
                        b.push_back(0xB9);
                        push_u2(b, cpb.method_ref(true, owner, mname, mdesc));
                        b.push_back(static_cast<uint8_t>(pushed_words));
                        b.push_back(0x00);
                    } else if (di.op == 0x71 || di.op == 0x77) { // invoke-static
                        b.push_back(0xB8);
                        push_u2(b, cpb.method_ref(dex.is_interface(owner), owner, mname, mdesc));
                    } else if (di.op == 0x6F || di.op == 0x75 || di.op == 0x70 || di.op == 0x76) { // super / direct
                        b.push_back(0xB7); // invokespecial
                        bool use_iface = (di.op == 0x6F || di.op == 0x75 || di.op == 0x70 || di.op == 0x76) &&
                                         dex.is_interface(owner);
                        push_u2(b, cpb.method_ref(use_iface, owner, mname, mdesc));
                    } else { // invoke-virtual / invoke-polymorphic
                        b.push_back(0xB6);
                        push_u2(b, cpb.method_ref(false, owner, mname, mdesc));
                    }

                    if (is_ctor_call && di.argc >= 1) {
                        uint16_t recv_r = invoke_arg_reg(di, 0);
                        DType rv = cur_dt[recv_r];
                        if (rv.kind == DKind::UninitThis) {
                            DType init_self = DType::ref(rt.intern(cls.name));
                            for (auto& slot : out_dt) if (slot.kind == DKind::UninitThis) slot = init_self;
                            for (auto& slot : out_jvm) if (slot.kind == DKind::UninitThis) slot = init_self;
                            out_u = false;
                        } else if (rv.kind == DKind::Uninit) {
                            DType init_obj = DType::ref(rt.intern(owner));
                            for (auto& slot : out_dt) if (slot == rv) slot = init_obj;
                            for (auto& slot : out_jvm) if (slot == rv) slot = init_obj;
                        }
                    }

                    if (mret != "V") {
                        DType rdt = rt.desc_to_dtype(mret);
                        if (di.fused_result_reg >= 0) {
                            uint16_t dst = static_cast<uint16_t>(di.fused_result_reg);
                            if (rdt.kind == DKind::Int) { emit_istore(b, jloc(dst)); set_reg1(out_dt, dst, rdt); set_reg1(out_jvm, dst, rdt); }
                            else if (rdt.kind == DKind::Float) { emit_fstore(b, jloc(dst)); set_reg1(out_dt, dst, rdt); set_reg1(out_jvm, dst, rdt); }
                            else if (rdt.kind == DKind::Long) { emit_lstore(b, jloc(dst)); set_reg2(out_dt, dst, rdt); set_reg2(out_jvm, dst, rdt); }
                            else if (rdt.kind == DKind::Double) { emit_dstore(b, jloc(dst)); set_reg2(out_dt, dst, rdt); set_reg2(out_jvm, dst, rdt); }
                            else { emit_astore(b, jloc(dst)); set_reg1(out_dt, dst, rdt); set_reg1(out_jvm, dst, rdt); }
                        } else {
                            b.push_back(rdt.is_wide_lo() ? 0x58 : 0x57); // pop2 / pop
                        }
                    }
                    break;
                }
                case 0xFE: { // const-method-handle
                    uint16_t mhi = cpb.method_handle(dex, di.idx);
                    if (mhi == 0) return fail("invalid const-method-handle");
                    emit_ldc(b, mhi);
                    emit_astore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::ref(kTidMethodHandle));
                    set_reg1(out_jvm, di.vA, DType::ref(kTidMethodHandle));
                    break;
                }
                case 0xFF: { // const-method-type
                    emit_ldc(b, cpb.method_type(dex.protos[di.idx].desc));
                    emit_astore(b, jloc(di.vA));
                    set_reg1(out_dt, di.vA, DType::ref(kTidMethodType));
                    set_reg1(out_jvm, di.vA, DType::ref(kTidMethodType));
                    break;
                }
                default:
                    if (di.op >= 0x7B && di.op <= 0x8F) { // unary & primitive conversions
                        switch (di.op) {
                            case 0x7B: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x74); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            case 0x7C: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x02); b.push_back(0x82); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            case 0x7D: push_reg_long(b, di.vB, cur_dt[di.vB]); b.push_back(0x75); emit_lstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_long()); set_reg2(out_jvm, di.vA, DType::d_long()); break;
                            case 0x7E: push_reg_long(b, di.vB, cur_dt[di.vB]); emit_long_const(b, cpb, -1); b.push_back(0x83); emit_lstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_long()); set_reg2(out_jvm, di.vA, DType::d_long()); break;
                            case 0x7F: push_reg_float(b, di.vB, cur_dt[di.vB]); b.push_back(0x76); emit_fstore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_float()); set_reg1(out_jvm, di.vA, DType::d_float()); break;
                            case 0x80: push_reg_double(b, di.vB, cur_dt[di.vB]); b.push_back(0x77); emit_dstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_double()); set_reg2(out_jvm, di.vA, DType::d_double()); break;
                            case 0x81: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x85); emit_lstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_long()); set_reg2(out_jvm, di.vA, DType::d_long()); break;
                            case 0x82: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x86); emit_fstore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_float()); set_reg1(out_jvm, di.vA, DType::d_float()); break;
                            case 0x83: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x87); emit_dstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_double()); set_reg2(out_jvm, di.vA, DType::d_double()); break;
                            case 0x84: push_reg_long(b, di.vB, cur_dt[di.vB]); b.push_back(0x88); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            case 0x85: push_reg_long(b, di.vB, cur_dt[di.vB]); b.push_back(0x89); emit_fstore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_float()); set_reg1(out_jvm, di.vA, DType::d_float()); break;
                            case 0x86: push_reg_long(b, di.vB, cur_dt[di.vB]); b.push_back(0x8A); emit_dstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_double()); set_reg2(out_jvm, di.vA, DType::d_double()); break;
                            case 0x87: push_reg_float(b, di.vB, cur_dt[di.vB]); b.push_back(0x8B); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            case 0x88: push_reg_float(b, di.vB, cur_dt[di.vB]); b.push_back(0x8C); emit_lstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_long()); set_reg2(out_jvm, di.vA, DType::d_long()); break;
                            case 0x89: push_reg_float(b, di.vB, cur_dt[di.vB]); b.push_back(0x8D); emit_dstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_double()); set_reg2(out_jvm, di.vA, DType::d_double()); break;
                            case 0x8A: push_reg_double(b, di.vB, cur_dt[di.vB]); b.push_back(0x8E); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            case 0x8B: push_reg_double(b, di.vB, cur_dt[di.vB]); b.push_back(0x8F); emit_lstore(b, jloc(di.vA)); set_reg2(out_dt, di.vA, DType::d_long()); set_reg2(out_jvm, di.vA, DType::d_long()); break;
                            case 0x8C: push_reg_double(b, di.vB, cur_dt[di.vB]); b.push_back(0x90); emit_fstore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_float()); set_reg1(out_jvm, di.vA, DType::d_float()); break;
                            case 0x8D: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x91); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            case 0x8E: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x92); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            case 0x8F: push_reg_int(b, di.vB, cur_dt[di.vB]); b.push_back(0x93); emit_istore(b, jloc(di.vA)); set_reg1(out_dt, di.vA, DType::d_int()); set_reg1(out_jvm, di.vA, DType::d_int()); break;
                            default: break;
                        }
                    } else if ((di.op >= 0x90 && di.op <= 0xAF) || (di.op >= 0xB0 && di.op <= 0xCF)) {
                        bool is2 = (di.op >= 0xB0);
                        uint8_t base = static_cast<uint8_t>(is2 ? (di.op - 0x20) : di.op); // normalize to 0x90..0xAF
                        uint16_t lhs = is2 ? di.vA : di.vB;
                        uint16_t rhs = is2 ? di.vB : di.vC;
                        static constexpr uint8_t kIntOps[11] = {
                            0x60, 0x64, 0x68, 0x6C, 0x70, 0x7E, 0x80, 0x82, 0x78, 0x7A, 0x7C
                        };
                        static constexpr uint8_t kLongOps[11] = {
                            0x61, 0x65, 0x69, 0x6D, 0x71, 0x7F, 0x81, 0x83, 0x79, 0x7B, 0x7D
                        };
                        static constexpr uint8_t kFloatOps[5] = { 0x62, 0x66, 0x6A, 0x6E, 0x72 };
                        static constexpr uint8_t kDoubleOps[5] = { 0x63, 0x67, 0x6B, 0x6F, 0x73 };
                        if (base <= 0x9A) {
                            push_reg_int(b, lhs, cur_dt[lhs]);
                            push_reg_int(b, rhs, cur_dt[rhs]);
                            b.push_back(kIntOps[base - 0x90]);
                            emit_istore(b, jloc(di.vA));
                            set_reg1(out_dt, di.vA, DType::d_int());
                            set_reg1(out_jvm, di.vA, DType::d_int());
                        } else if (base <= 0xA5) {
                            push_reg_long(b, lhs, cur_dt[lhs]);
                            if (base >= 0xA3 && base <= 0xA5) push_reg_int(b, rhs, cur_dt[rhs]);
                            else push_reg_long(b, rhs, cur_dt[rhs]);
                            b.push_back(kLongOps[base - 0x9B]);
                            emit_lstore(b, jloc(di.vA));
                            set_reg2(out_dt, di.vA, DType::d_long());
                            set_reg2(out_jvm, di.vA, DType::d_long());
                        } else if (base <= 0xAA) {
                            push_reg_float(b, lhs, cur_dt[lhs]);
                            push_reg_float(b, rhs, cur_dt[rhs]);
                            b.push_back(kFloatOps[base - 0xA6]);
                            emit_fstore(b, jloc(di.vA));
                            set_reg1(out_dt, di.vA, DType::d_float());
                            set_reg1(out_jvm, di.vA, DType::d_float());
                        } else {
                            push_reg_double(b, lhs, cur_dt[lhs]);
                            push_reg_double(b, rhs, cur_dt[rhs]);
                            b.push_back(kDoubleOps[base - 0xAB]);
                            emit_dstore(b, jloc(di.vA));
                            set_reg2(out_dt, di.vA, DType::d_double());
                            set_reg2(out_jvm, di.vA, DType::d_double());
                        }
                    } else if (di.op >= 0xD0 && di.op <= 0xE2) { // binop/lit16 & lit8
                        bool is_rsub = (di.op == 0xD1 || di.op == 0xD9);
                        uint8_t jop = 0;
                        switch (di.op) {
                            case 0xD0: case 0xD8: jop = 0x60; break; // iadd
                            case 0xD1: case 0xD9: jop = 0x64; break; // isub (rsub!)
                            case 0xD2: case 0xDA: jop = 0x68; break; // imul
                            case 0xD3: case 0xDB: jop = 0x6C; break; // idiv
                            case 0xD4: case 0xDC: jop = 0x70; break; // irem
                            case 0xD5: case 0xDD: jop = 0x7E; break; // iand
                            case 0xD6: case 0xDE: jop = 0x80; break; // ior
                            case 0xD7: case 0xDF: jop = 0x82; break; // ixor
                            case 0xE0: jop = 0x78; break;            // ishl
                            case 0xE1: jop = 0x7A; break;            // ishr
                            case 0xE2: jop = 0x7C; break;            // iushr
                            default: break;
                        }
                        if (di.op == 0xD8 && di.vA == di.vB && cur_jvm[di.vA].kind == DKind::Int &&
                            jloc(di.vA) <= 255 && !cur_dt[di.vA].is_virtual_const()) {
                            b.push_back(0x84); // iinc
                            b.push_back(static_cast<uint8_t>(jloc(di.vA)));
                            b.push_back(static_cast<uint8_t>(static_cast<int8_t>(di.imm)));
                        } else if (is_rsub) {
                            emit_int_const(b, cpb, static_cast<int32_t>(di.imm));
                            push_reg_int(b, di.vB, cur_dt[di.vB]);
                            b.push_back(jop);
                            emit_istore(b, jloc(di.vA));
                        } else {
                            push_reg_int(b, di.vB, cur_dt[di.vB]);
                            emit_int_const(b, cpb, static_cast<int32_t>(di.imm));
                            b.push_back(jop);
                            emit_istore(b, jloc(di.vA));
                        }
                        set_reg1(out_dt, di.vA, DType::d_int());
                        set_reg1(out_jvm, di.vA, DType::d_int());
                    }
                    break;
            }

            if (!emitted_custom_ops) {
                // Ensure every labeled op has at least 1 byte if it's a branch/SMT target
                if (op_main.bytes.empty() && (label_has_smt[i] || di.is_branch_target || di.is_handler_target)) {
                    op_main.bytes.push_back(0x00); // nop
                }
                if (!op_main.bytes.empty()) {
                    ops.push_back(std::move(op_main));
                } else {
                    // Empty virtual const op: attach its label to a 0-byte marker or next op;
                    // simplest is a 1-byte nop ONLY if labeled, else record empty range.
                }
            }

            int32_t body_end = static_cast<int32_t>(ops.size());
            if (body_end == body_begin) {
                // Virtual const emitted 0 bytes: emit a nop if referenced by try or label
                if (di.is_try_boundary || di.is_branch_target || di.is_handler_target) {
                    JvmOp nop_op;
                    nop_op.def_label = static_cast<int32_t>(i);
                    nop_op.bytes.push_back(0x00);
                    ops.push_back(std::move(nop_op));
                    body_end = static_cast<int32_t>(ops.size());
                }
            }
            if (body_end > body_begin) {
                insn_body_start[i] = body_begin;
                insn_body_end[i] = body_end;
            }

            // Fallthrough edge materialization (emitted AFTER body_end!)
            if (falls_through && next_i < n && visited[next_i]) {
                // Note: if next_i is move-exception (unreachable via normal fallthrough), skip.
                if (insns[next_i].op != 0x0D) {
                    std::vector<uint8_t> mat;
                    build_edge_mat(mat, out_jvm, out_dt, jvm_in[next_i]);
                    if (!mat.empty()) {
                        JvmOp mop;
                        mop.bytes = std::move(mat);
                        ops.push_back(std::move(mop));
                    }
                }
            }
        }

        // 2. Append conditional/switch edge trampolines
        for (auto& tr : trampolines) {
            SmtEntrySpec sp;
            sp.label_id = tr.label_id;
            sp.locals = std::move(tr.smt_locals);
            smt_specs.push_back(std::move(sp));

            JvmOp mop;
            mop.def_label = tr.label_id;
            mop.bytes = std::move(tr.mat_bytes);
            ops.push_back(std::move(mop));

            JvmOp gop;
            gop.kind = JvmOp::GOTO;
            gop.target_label = tr.dst_label;
            ops.push_back(std::move(gop));
        }

        // 3. Append exception handler landing stubs (deterministic sorted order by target_insn)
        std::vector<std::pair<int32_t, int32_t>> sorted_stubs(handler_stub_label.begin(), handler_stub_label.end());
        std::sort(sorted_stubs.begin(), sorted_stubs.end());
        std::unordered_map<int32_t, int32_t> move_exc_stub_op; // target_insn -> op index

        for (const auto& [target_insn, stub_lbl] : sorted_stubs) {
            size_t ti = static_cast<size_t>(target_insn);
            uint32_t ctid = handler_catch_tid[target_insn];

            SmtEntrySpec sp;
            sp.label_id = stub_lbl;
            sp.locals = make_smt_locals(jvm_in[ti], in_uninit_this[ti] != 0);
            sp.has_exc_stack = true;
            sp.exc_tid = ctid;
            smt_specs.push_back(std::move(sp));

            JvmOp stub_op;
            stub_op.def_label = stub_lbl;
            int32_t cont_insn = target_insn;
            std::vector<DType> after_jvm = jvm_in[ti];
            std::vector<DType> after_dt = in_state[ti];

            if (insns[ti].op == 0x0D) { // move-exception vA
                uint16_t dst_r = insns[ti].vA;
                emit_astore(stub_op.bytes, jloc(dst_r));
                set_reg1(after_jvm, dst_r, DType::ref(ctid));
                set_reg1(after_dt, dst_r, DType::ref(ctid));
                cont_insn = target_insn + 1;
                if (static_cast<size_t>(cont_insn) >= n || !visited[static_cast<size_t>(cont_insn)] ||
                    insns[static_cast<size_t>(cont_insn)].op == 0x0D) {
                    return fail("move-exception has invalid continuation");
                }
                move_exc_stub_op[target_insn] = static_cast<int32_t>(ops.size());
            } else {
                stub_op.bytes.push_back(0x57); // pop unused exception
            }

            ensure_insn_smt(static_cast<size_t>(cont_insn));
            build_edge_mat(stub_op.bytes, after_jvm, after_dt, jvm_in[static_cast<size_t>(cont_insn)]);
            ops.push_back(std::move(stub_op));

            JvmOp gop;
            gop.kind = JvmOp::GOTO;
            gop.target_label = cont_insn;
            ops.push_back(std::move(gop));
        }

        if (ops.empty()) return fail("lowered method produced empty JVM bytecode");
        if (cpb.overflow) return fail("JVM constant pool overflow (>65535 entries)");

        // 4. Fixed-point branch relaxation + switch 4-byte alignment layout
        constexpr uint32_t kUnresolvedLabel = std::numeric_limits<uint32_t>::max();
        std::vector<uint32_t> label_pc(static_cast<size_t>(next_label), kUnresolvedLabel);
        uint32_t total_len = 0;
        bool converged = false;

        auto get_label_pc = [&](int32_t lbl, uint32_t& out_pc) -> bool {
            if (lbl < 0 || static_cast<size_t>(lbl) >= label_pc.size()) {
                return fail("internal label index out of bounds");
            }
            out_pc = label_pc[static_cast<size_t>(lbl)];
            if (out_pc == kUnresolvedLabel) {
                return fail("unresolved branch/frame label");
            }
            return true;
        };

        for (int iter = 0; iter < 64; ++iter) {
            std::fill(label_pc.begin(), label_pc.end(), kUnresolvedLabel);
            uint64_t cur_pc = 0;
            for (auto& op : ops) {
                if (cur_pc >= 65536) {
                    return fail("lowered JVM bytecode exceeds 65535 bytes");
                }
                op.jvm_pc = static_cast<uint32_t>(cur_pc);
                if (op.def_label >= 0 && static_cast<size_t>(op.def_label) < label_pc.size()) {
                    label_pc[static_cast<size_t>(op.def_label)] = op.jvm_pc;
                }
                switch (op.kind) {
                    case JvmOp::RAW:
                        op.byte_len = static_cast<uint32_t>(op.bytes.size());
                        break;
                    case JvmOp::GOTO:
                        op.byte_len = op.wide_branch ? 5u : 3u;
                        break;
                    case JvmOp::IF_COND:
                        op.byte_len = op.wide_branch ? 8u : 3u;
                        break;
                    case JvmOp::TABLESWITCH: {
                        uint32_t pad = (4u - ((op.jvm_pc + 1u) & 3u)) & 3u;
                        op.byte_len = 1u + pad + 12u + static_cast<uint32_t>(op.switch_targets.size()) * 4u;
                        break;
                    }
                    case JvmOp::LOOKUPSWITCH: {
                        uint32_t pad = (4u - ((op.jvm_pc + 1u) & 3u)) & 3u;
                        op.byte_len = 1u + pad + 8u + static_cast<uint32_t>(op.switch_keys.size()) * 8u;
                        break;
                    }
                }
                cur_pc += op.byte_len;
            }
            if (cur_pc >= 65536) {
                return fail("lowered JVM bytecode exceeds 65535 bytes (" + std::to_string(cur_pc) + ")");
            }
            total_len = static_cast<uint32_t>(cur_pc);

            bool changed = false;
            for (auto& op : ops) {
                if ((op.kind == JvmOp::GOTO || op.kind == JvmOp::IF_COND) && !op.wide_branch) {
                    uint32_t tpc = 0;
                    if (!get_label_pc(op.target_label, tpc)) return false;
                    int64_t diff = int64_t(tpc) - int64_t(op.jvm_pc);
                    if (diff < -32768 || diff > 32767) {
                        op.wide_branch = true;
                        changed = true;
                    }
                }
            }
            if (!changed) {
                converged = true;
                break;
            }
        }

        if (!converged) {
            return fail("branch relaxation did not converge");
        }

        // 5. Emit final JVM bytecode & collect new_dex_pc -> jvm_pc map
        std::unordered_map<uint32_t, uint16_t> new_dex_to_jvm_pc;
        out_code.bytecode.clear();
        out_code.bytecode.reserve(total_len);

        for (const auto& op : ops) {
            if (op.new_dex_pc >= 0) {
                new_dex_to_jvm_pc[static_cast<uint32_t>(op.new_dex_pc)] = static_cast<uint16_t>(op.jvm_pc);
            }
            switch (op.kind) {
                case JvmOp::RAW:
                    out_code.bytecode.insert(out_code.bytecode.end(), op.bytes.begin(), op.bytes.end());
                    break;
                case JvmOp::GOTO: {
                    uint32_t tpc = 0;
                    if (!get_label_pc(op.target_label, tpc)) return false;
                    int32_t rel = static_cast<int32_t>(tpc) - static_cast<int32_t>(op.jvm_pc);
                    if (!op.wide_branch) {
                        if (rel < -32768 || rel > 32767) return fail("narrow goto offset overflow");
                        out_code.bytecode.push_back(0xA7);
                        push_u2(out_code.bytecode, static_cast<uint16_t>(static_cast<int16_t>(rel)));
                    } else {
                        out_code.bytecode.push_back(0xC8); // goto_w
                        push_u4(out_code.bytecode, static_cast<uint32_t>(rel));
                    }
                    break;
                }
                case JvmOp::IF_COND: {
                    uint32_t tpc = 0;
                    if (!get_label_pc(op.target_label, tpc)) return false;
                    int32_t rel = static_cast<int32_t>(tpc) - static_cast<int32_t>(op.jvm_pc);
                    if (!op.wide_branch) {
                        if (rel < -32768 || rel > 32767) return fail("narrow conditional branch offset overflow");
                        out_code.bytecode.push_back(op.cond_op);
                        push_u2(out_code.bytecode, static_cast<uint16_t>(static_cast<int16_t>(rel)));
                    } else {
                        // Inverted condition skips over 5-byte goto_w (+8 from current pc)
                        out_code.bytecode.push_back(invert_jvm_cond_op(op.cond_op));
                        push_u2(out_code.bytecode, 8);
                        out_code.bytecode.push_back(0xC8); // goto_w
                        int32_t wrel = static_cast<int32_t>(tpc) - static_cast<int32_t>(op.jvm_pc + 3u);
                        push_u4(out_code.bytecode, static_cast<uint32_t>(wrel));
                    }
                    break;
                }
                case JvmOp::TABLESWITCH: {
                    if (op.switch_targets.empty()) return fail("empty tableswitch");
                    out_code.bytecode.push_back(0xAA);
                    uint32_t pad = (4u - ((op.jvm_pc + 1u) & 3u)) & 3u;
                    for (uint32_t p = 0; p < pad; ++p) out_code.bytecode.push_back(0);
                    uint32_t dpc = 0;
                    if (!get_label_pc(op.target_label, dpc)) return false;
                    int32_t def_rel = static_cast<int32_t>(dpc) - static_cast<int32_t>(op.jvm_pc);
                    int32_t hi = op.switch_low + static_cast<int32_t>(op.switch_targets.size() - 1);
                    push_u4(out_code.bytecode, static_cast<uint32_t>(def_rel));
                    push_u4(out_code.bytecode, static_cast<uint32_t>(op.switch_low));
                    push_u4(out_code.bytecode, static_cast<uint32_t>(hi));
                    for (int32_t tlbl : op.switch_targets) {
                        uint32_t tpc = 0;
                        if (!get_label_pc(tlbl, tpc)) return false;
                        int32_t trel = static_cast<int32_t>(tpc) - static_cast<int32_t>(op.jvm_pc);
                        push_u4(out_code.bytecode, static_cast<uint32_t>(trel));
                    }
                    break;
                }
                case JvmOp::LOOKUPSWITCH: {
                    out_code.bytecode.push_back(0xAB);
                    uint32_t pad = (4u - ((op.jvm_pc + 1u) & 3u)) & 3u;
                    for (uint32_t p = 0; p < pad; ++p) out_code.bytecode.push_back(0);
                    uint32_t dpc = 0;
                    if (!get_label_pc(op.target_label, dpc)) return false;
                    int32_t def_rel = static_cast<int32_t>(dpc) - static_cast<int32_t>(op.jvm_pc);
                    push_u4(out_code.bytecode, static_cast<uint32_t>(def_rel));
                    push_u4(out_code.bytecode, static_cast<uint32_t>(op.switch_keys.size()));
                    for (size_t k = 0; k < op.switch_keys.size(); ++k) {
                        uint32_t tpc = 0;
                        if (!get_label_pc(op.switch_targets[k], tpc)) return false;
                        int32_t trel = static_cast<int32_t>(tpc) - static_cast<int32_t>(op.jvm_pc);
                        push_u4(out_code.bytecode, static_cast<uint32_t>(op.switch_keys[k]));
                        push_u4(out_code.bytecode, static_cast<uint32_t>(trel));
                    }
                    break;
                }
            }
        }

        // 6. Emit JVM ExceptionHandler table (only over throwing Dalvik instructions so
        // non-throwing const/move/return ops inside Dalvik try ranges never violate JVMS 4.10.1.6).
        out_code.exceptions.clear();
        for (const auto& tr : tries) {
            auto flush_run = [&](int32_t run_start, int32_t run_end) -> bool {
                if (run_start < 0 || run_end <= run_start) return true;
                uint16_t spc = static_cast<uint16_t>(ops[static_cast<size_t>(run_start)].jvm_pc);
                uint16_t epc = static_cast<uint16_t>(
                    (static_cast<size_t>(run_end) < ops.size())
                        ? ops[static_cast<size_t>(run_end)].jvm_pc
                        : total_len);
                if (spc >= epc) return true;
                for (const auto& h : tr.handlers) {
                    auto sit = handler_stub_label.find(h.target_insn);
                    if (sit == handler_stub_label.end()) continue;
                    uint32_t hpc = 0;
                    if (!get_label_pc(sit->second, hpc)) return false;
                    ExceptionHandler eh;
                    eh.start_pc = spc;
                    eh.end_pc = epc;
                    eh.handler_pc = static_cast<uint16_t>(hpc);
                    if (h.catch_type_idx != kDexNoIndex) {
                        std::string cname = dex_desc_to_internal(dex.types[h.catch_type_idx]);
                        if (!cname.empty()) {
                            eh.catch_type_idx = cpb.cls_ref(cname);
                            eh.catch_type = std::move(cname);
                        }
                    }
                    out_code.exceptions.push_back(std::move(eh));
                }
                return true;
            };

            int32_t run_start = -1;
            int32_t run_end = -1;
            for (size_t i = 0; i < n; ++i) {
                if (insns[i].dex_pc < tr.start_pc || insns[i].dex_pc >= tr.end_pc) continue;
                if (insn_body_start[i] < 0) continue;
                if (!dalvik_op_can_throw(insns[i].op)) {
                    if (!flush_run(run_start, run_end)) return false;
                    run_start = -1;
                    run_end = -1;
                    continue;
                }
                if (run_start < 0) {
                    run_start = insn_body_start[i];
                    run_end = insn_body_end[i];
                } else if (insn_body_start[i] == run_end) {
                    // Directly contiguous throwing op (no intervening materialization or non-throwing op)
                    run_end = insn_body_end[i];
                } else {
                    if (!flush_run(run_start, run_end)) return false;
                    run_start = insn_body_start[i];
                    run_end = insn_body_end[i];
                }
            }
            if (!flush_run(run_start, run_end)) return false;
        }

        // 7. Encode StackMapTable (sorted by jvm_pc, full_frame entries)
        // Widened IF_COND (`inv_op +8; goto_w target`) turns `op.jvm_pc + 8` into an explicit
        // branch target immediately after an unconditional jump, so append a fallback frame for it
        // (stable_sort + unique below prefers any pre-existing label frame at the same PC).
        for (auto& op : ops) {
            if (op.kind == JvmOp::IF_COND && op.wide_branch && op.has_fallthrough_locals) {
                uint32_t ft_pc = op.jvm_pc + 8u;
                if (ft_pc >= total_len) {
                    return fail("widened conditional branch falls off end of code");
                }
                int32_t ft_lbl = static_cast<int32_t>(label_pc.size());
                label_pc.push_back(ft_pc);
                SmtEntrySpec sp;
                sp.label_id = ft_lbl;
                sp.locals = std::move(op.fallthrough_locals);
                smt_specs.push_back(std::move(sp));
            }
        }

        uint16_t final_max_locals = static_cast<uint16_t>(max_locals + extra_scratch_locals);
        out_code.max_locals = final_max_locals;
        out_code.max_stack = max_stack;

        if (!smt_specs.empty()) {
            struct ResolvedSmt {
                uint16_t pc;
                const SmtEntrySpec* spec;
            };
            std::vector<ResolvedSmt> resolved;
            resolved.reserve(smt_specs.size());
            for (const auto& sp : smt_specs) {
                uint32_t spc = 0;
                if (!get_label_pc(sp.label_id, spc)) return false;
                resolved.push_back({static_cast<uint16_t>(spc), &sp});
            }
            std::stable_sort(resolved.begin(), resolved.end(),
                             [](const auto& a, const auto& b) { return a.pc < b.pc; });
            resolved.erase(std::unique(resolved.begin(), resolved.end(),
                                       [](const auto& a, const auto& b) { return a.pc == b.pc; }),
                           resolved.end());

            auto& smt = out_code.stack_map_table;
            smt.clear();
            push_u2(smt, static_cast<uint16_t>(resolved.size()));

            auto encode_vti = [&](std::vector<uint8_t>& dst, DType dt) {
                switch (dt.kind) {
                    case DKind::Int:    dst.push_back(1); break;
                    case DKind::Float:  dst.push_back(2); break;
                    case DKind::Double: dst.push_back(3); break;
                    case DKind::Long:   dst.push_back(4); break;
                    case DKind::Null:   dst.push_back(5); break;
                    case DKind::UninitThis: dst.push_back(6); break;
                    case DKind::Ref: {
                        dst.push_back(7);
                        push_u2(dst, cpb.cls_ref(rt.name_of(static_cast<uint32_t>(dt.payload))));
                        break;
                    }
                    case DKind::Uninit: {
                        auto it = new_dex_to_jvm_pc.find(static_cast<uint32_t>(dt.payload));
                        if (it != new_dex_to_jvm_pc.end()) {
                            dst.push_back(8);
                            push_u2(dst, it->second);
                        } else {
                            dst.push_back(0); // Top fallback if unreachable new
                        }
                        break;
                    }
                    default:
                        dst.push_back(0); // ITEM_Top
                        break;
                }
            };

            uint16_t prev_pc = 0;
            for (size_t fi = 0; fi < resolved.size(); ++fi) {
                uint16_t pc = resolved[fi].pc;
                uint16_t delta = (fi == 0) ? pc : static_cast<uint16_t>(pc - prev_pc - 1u);
                prev_pc = pc;
                const auto& sp = *resolved[fi].spec;

                // Trim trailing Top/Bottom slots
                size_t last_non_top = sp.locals.size();
                while (last_non_top > 0) {
                    DKind k = sp.locals[last_non_top - 1].kind;
                    if (k == DKind::Top || k == DKind::Bottom) {
                        --last_non_top;
                    } else if (k == DKind::WideHi && last_non_top >= 2 &&
                               !sp.locals[last_non_top - 2].is_wide_lo()) {
                        --last_non_top;
                    } else {
                        break;
                    }
                }

                std::vector<uint8_t> loc_bytes;
                uint16_t nloc_entries = 0;
                for (size_t k = 0; k < last_non_top; ) {
                    DType dt = sp.locals[k];
                    if ((dt.kind == DKind::Long || dt.kind == DKind::Double) &&
                        k + 1 < sp.locals.size() && sp.locals[k + 1].kind == DKind::WideHi) {
                        encode_vti(loc_bytes, dt);
                        ++nloc_entries;
                        k += 2;
                    } else if (dt.kind == DKind::Long || dt.kind == DKind::Double || dt.kind == DKind::WideHi) {
                        loc_bytes.push_back(0); // Top
                        ++nloc_entries;
                        ++k;
                    } else {
                        encode_vti(loc_bytes, dt);
                        ++nloc_entries;
                        ++k;
                    }
                }

                smt.push_back(255); // full_frame
                push_u2(smt, delta);
                push_u2(smt, nloc_entries);
                smt.insert(smt.end(), loc_bytes.begin(), loc_bytes.end());
                if (sp.has_exc_stack) {
                    push_u2(smt, 1);
                    smt.push_back(7); // Object_variable_info
                    push_u2(smt, cpb.cls_ref(rt.name_of(sp.exc_tid)));
                } else {
                    push_u2(smt, 0);
                }
            }
        }

        if (cpb.overflow) return fail("JVM constant pool overflow during StackMapTable emission");

        // 8. Parse debug_info_item -> LineNumberTable
        if (debug_info_off != 0 && debug_info_off < dex.len) {
            parse_debug_lines(ops, insn_body_start, move_exc_stub_op, out_code.line_numbers);
        }

        return true;
    }

    void parse_debug_lines(const std::vector<JvmOp>& ops,
                           const std::vector<int32_t>& insn_body_start,
                           const std::unordered_map<int32_t, int32_t>& move_exc_stub_op,
                           std::vector<LineNumberEntry>& out_lines) {
        DexCursor dc{dex.data, dex.len, debug_info_off, true};
        int64_t line = static_cast<int64_t>(dc.uleb128());
        uint32_t nparams = dc.uleb128();
        if (!dc.ok || nparams > 256) return;
        for (uint32_t p = 0; p < nparams && dc.ok; ++p) (void)dc.uleb128p1();
        if (!dc.ok) return;

        uint32_t addr = 0;
        int32_t last_line = -1;
        int32_t last_pc = -1;

        auto record_pos = [&](uint32_t dex_pc, int64_t ln) {
            if (ln < 0 || ln > 65535 || dex_pc >= insns_size) return;
            // Find the first emitted instruction at or after dex_pc
            int32_t insn_idx = pc_to_insn[dex_pc];
            if (insn_idx < 0) return;
            int32_t op_idx = -1;
            if (insns[static_cast<size_t>(insn_idx)].op == 0x0D) {
                auto mit = move_exc_stub_op.find(insn_idx);
                if (mit != move_exc_stub_op.end()) op_idx = mit->second;
            } else {
                for (size_t k = static_cast<size_t>(insn_idx); k < insns.size(); ++k) {
                    if (insn_body_start[k] >= 0) {
                        op_idx = insn_body_start[k];
                        break;
                    }
                }
            }
            if (op_idx < 0 || static_cast<size_t>(op_idx) >= ops.size()) return;
            uint16_t jpc = static_cast<uint16_t>(ops[static_cast<size_t>(op_idx)].jvm_pc);
            uint16_t uln = static_cast<uint16_t>(ln);
            if (int32_t(jpc) == last_pc && int32_t(uln) == last_line) return;
            last_pc = jpc;
            last_line = uln;
            out_lines.push_back({jpc, uln});
        };

        while (dc.ok) {
            uint8_t op = dc.u1();
            if (!dc.ok || op == 0x00) break; // DBG_END_SEQUENCE
            switch (op) {
                case 0x01: addr += dc.uleb128(); break;
                case 0x02: line += dc.sleb128(); break;
                case 0x03: (void)dc.uleb128(); (void)dc.uleb128p1(); (void)dc.uleb128p1(); break;
                case 0x04: (void)dc.uleb128(); (void)dc.uleb128p1(); (void)dc.uleb128p1(); (void)dc.uleb128p1(); break;
                case 0x05: (void)dc.uleb128(); break;
                case 0x06: (void)dc.uleb128(); break;
                case 0x07: case 0x08: break;
                case 0x09: (void)dc.uleb128p1(); break;
                default: {
                    int32_t adj = static_cast<int32_t>(op) - 0x0A;
                    line += -4 + (adj % 15);
                    addr += static_cast<uint32_t>(adj / 15);
                    record_pos(addr, line);
                    break;
                }
            }
        }
        std::stable_sort(out_lines.begin(), out_lines.end(),
                         [](const LineNumberEntry& a, const LineNumberEntry& b) {
                             return a.start_pc < b.start_pc;
                         });
    }
};

// ===========================================================================
// Per-class DEX -> ParsedClass converter
// ===========================================================================
bool parse_one_dex_class(const DexFile& dex, size_t class_idx, ParsedClass& out, std::string& err) {
    const auto& cd = dex.class_defs[class_idx];
    out = ParsedClass{};
    out.major_version = 52; // Java 8 classfile (supports invokedynamic, interface MethodRefs, StackMapTable)
    out.minor_version = 0;
    out.access_flags = dex_to_jvm_class_flags(cd.access_flags);
    out.name = dex_desc_to_internal(dex.types[cd.class_idx]);
    if (cd.superclass_idx != kDexNoIndex) {
        out.super_name = dex_desc_to_internal(dex.types[cd.superclass_idx]);
    }
    if (cd.source_file_idx != kDexNoIndex) {
        out.source_file = dex.strings[cd.source_file_idx];
    }

    CpBuilder cpb(out);
    cpb.cls_ref(out.name);
    if (!out.super_name.empty()) cpb.cls_ref(out.super_name);

    // Interfaces
    if (cd.interfaces_off != 0) {
        DexCursor ic{dex.data, dex.len, cd.interfaces_off, true};
        uint32_t cnt = ic.u4();
        if (!ic.ok || uint64_t(cd.interfaces_off) + 4 + uint64_t(cnt) * 2 > dex.len) {
            err = "DEX class interfaces type_list out of bounds in " + out.name;
            return false;
        }
        out.interfaces.reserve(cnt);
        for (uint32_t k = 0; k < cnt; ++k) {
            uint16_t tid = ic.u2();
            if (!ic.ok || tid >= dex.types.size()) {
                err = "DEX class interface type_idx out of bounds in " + out.name;
                return false;
            }
            std::string iname = dex_desc_to_internal(dex.types[tid]);
            if (!iname.empty()) {
                cpb.cls_ref(iname);
                out.interfaces.push_back(std::move(iname));
            }
        }
    }

    // Parse static_values_off (encoded_array_item)
    std::vector<DexEncodedValue> static_vals;
    if (cd.static_values_off != 0) {
        DexCursor sv{dex.data, dex.len, cd.static_values_off, true};
        if (!parse_encoded_array(sv, dex, static_vals, 0)) {
            err = "failed to parse static_values_off in " + out.name;
            return false;
        }
    }

    // Parse annotations_directory_item
    std::vector<RawAnnoItem> cls_raw_annos;
    std::unordered_map<uint32_t, std::vector<RawAnnoItem>> field_raw_annos;
    std::unordered_map<uint32_t, std::vector<RawAnnoItem>> method_raw_annos;
    std::unordered_map<uint32_t, std::vector<std::vector<RawAnnoItem>>> param_raw_annos;

    if (cd.annotations_off != 0) {
        DexCursor ac{dex.data, dex.len, cd.annotations_off, true};
        uint32_t cls_aoff = ac.u4();
        uint32_t f_sz = ac.u4();
        uint32_t m_sz = ac.u4();
        uint32_t p_sz = ac.u4();
        if (!ac.ok || uint64_t(ac.pos) + (uint64_t(f_sz) + m_sz + p_sz) * 8 > dex.len) {
            err = "DEX annotations_directory_item out of bounds in " + out.name;
            return false;
        }
        if (cls_aoff != 0 && !parse_annotation_set(dex, cls_aoff, cls_raw_annos)) {
            err = "failed to parse class annotations in " + out.name;
            return false;
        }
        for (uint32_t k = 0; k < f_sz; ++k) {
            uint32_t fid = ac.u4();
            uint32_t aoff = ac.u4();
            if (!ac.ok || fid >= dex.fields.size() || !parse_annotation_set(dex, aoff, field_raw_annos[fid])) {
                err = "failed to parse field annotations in " + out.name;
                return false;
            }
        }
        for (uint32_t k = 0; k < m_sz; ++k) {
            uint32_t mid = ac.u4();
            uint32_t aoff = ac.u4();
            if (!ac.ok || mid >= dex.methods.size() || !parse_annotation_set(dex, aoff, method_raw_annos[mid])) {
                err = "failed to parse method annotations in " + out.name;
                return false;
            }
        }
        for (uint32_t k = 0; k < p_sz; ++k) {
            uint32_t mid = ac.u4();
            uint32_t rloff = ac.u4();
            if (!ac.ok || mid >= dex.methods.size() || rloff >= dex.len) {
                err = "invalid parameter annotation offset in " + out.name;
                return false;
            }
            DexCursor rlc{dex.data, dex.len, rloff, true};
            uint32_t np = rlc.u4();
            if (!rlc.ok || uint64_t(rloff) + 4 + uint64_t(np) * 4 > dex.len) {
                err = "DEX parameter annotations list out of bounds in " + out.name;
                return false;
            }
            auto& plist = param_raw_annos[mid];
            plist.resize(np);
            for (uint32_t pi = 0; pi < np; ++pi) {
                uint32_t soff = rlc.u4();
                if (!rlc.ok || (soff != 0 && !parse_annotation_set(dex, soff, plist[pi]))) {
                    err = "failed to parse parameter annotations in " + out.name;
                    return false;
                }
            }
        }
    }

    // Apply class-level annotations & Dalvik system annotations
    std::unordered_map<std::string, ParsedAnnoValue> anno_defaults;
    std::string enclosing_cls_name;
    bool has_inner_anno = false;
    InnerClassInfo inner_info;
    inner_info.inner_class = out.name;

    for (const auto& item : cls_raw_annos) {
        const std::string& td = dex.types[item.anno.type_idx];
        if (item.visibility == 2) {
            if (td == "Ldalvik/annotation/Signature;") {
                for (const auto& [ni, ev] : item.anno.elements) {
                    if (dex.strings[ni] == "value") out.signature = join_signature_array(dex, ev);
                }
            } else if (td == "Ldalvik/annotation/AnnotationDefault;") {
                for (const auto& [ni, ev] : item.anno.elements) {
                    if (dex.strings[ni] == "value" && ev.tag == kValAnnotation && !ev.anno.empty()) {
                        for (const auto& [dni, dev] : ev.anno[0].elements) {
                            ParsedAnnoValue pv;
                            if (convert_anno_value(dex, dev, pv)) {
                                anno_defaults[dex.strings[dni]] = std::move(pv);
                            }
                        }
                    }
                }
            } else if (td == "Ldalvik/annotation/EnclosingClass;") {
                for (const auto& [ni, ev] : item.anno.elements) {
                    if (dex.strings[ni] == "value" && ev.tag == kValType) {
                        enclosing_cls_name = dex_desc_to_internal(dex.types[ev.idx]);
                    }
                }
            } else if (td == "Ldalvik/annotation/EnclosingMethod;") {
                for (const auto& [ni, ev] : item.anno.elements) {
                    if (dex.strings[ni] == "value" && ev.tag == kValMethod) {
                        const auto& em = dex.methods[ev.idx];
                        out.enclosing_method.present = true;
                        out.enclosing_method.class_name = em.owner_internal;
                        out.enclosing_method.method_name = em.name;
                        out.enclosing_method.method_desc = dex.protos[em.proto_idx].desc;
                        enclosing_cls_name = em.owner_internal;
                    }
                }
            } else if (td == "Ldalvik/annotation/InnerClass;") {
                has_inner_anno = true;
                for (const auto& [ni, ev] : item.anno.elements) {
                    const std::string& en = dex.strings[ni];
                    if (en == "name" && ev.tag == kValString) inner_info.inner_name = dex.strings[ev.idx];
                    else if (en == "accessFlags") inner_info.access_flags = static_cast<uint16_t>(ev.i & 0xFFFF);
                }
            } else if (td == "Ldalvik/annotation/NestHost;") {
                for (const auto& [ni, ev] : item.anno.elements) {
                    if (dex.strings[ni] == "value" && ev.tag == kValType) {
                        out.nest_host = dex_desc_to_internal(dex.types[ev.idx]);
                    }
                }
            } else if (td == "Ldalvik/annotation/NestMembers;") {
                for (const auto& [ni, ev] : item.anno.elements) {
                    if (dex.strings[ni] == "value" && ev.tag == kValArray) {
                        for (const auto& el : ev.array) {
                            if (el.tag == kValType) {
                                std::string nm = dex_desc_to_internal(dex.types[el.idx]);
                                if (!nm.empty()) out.nest_members.push_back(std::move(nm));
                            }
                        }
                    }
                }
            } else if (td == "Ldalvik/annotation/PermittedSubclasses;") {
                for (const auto& [ni, ev] : item.anno.elements) {
                    if (dex.strings[ni] == "value" && ev.tag == kValArray) {
                        for (const auto& el : ev.array) {
                            if (el.tag == kValType) {
                                std::string ps = dex_desc_to_internal(dex.types[el.idx]);
                                if (!ps.empty()) out.permitted_subclasses.push_back(std::move(ps));
                            }
                        }
                    }
                }
            }
            continue;
        }
        ParsedAnnotation pa;
        if (convert_anno(dex, item.anno, item.visibility, pa)) {
            out.annotations.push_back(std::move(pa));
        }
    }
    if (has_inner_anno) {
        if (!inner_info.inner_name.empty() && !out.enclosing_method.present) {
            inner_info.outer_class = enclosing_cls_name;
        } else if (inner_info.inner_name.empty() && !out.enclosing_method.present && !enclosing_cls_name.empty()) {
            // Anonymous class defined directly in a field initializer / class initializer (JVMS 4.7.7)
            out.enclosing_method.present = true;
            out.enclosing_method.class_name = enclosing_cls_name;
        }
        out.inner_classes.push_back(std::move(inner_info));
    }

    // Parse class_data_item (0 is valid for empty classes/interfaces)
    if (cd.class_data_off == 0) return true;
    if (cd.class_data_off >= dex.len) {
        err = "DEX class_data_off out of bounds in " + out.name;
        return false;
    }

    DexCursor cdc{dex.data, dex.len, cd.class_data_off, true};
    uint32_t static_fields_sz = cdc.uleb128();
    uint32_t inst_fields_sz = cdc.uleb128();
    uint32_t direct_methods_sz = cdc.uleb128();
    uint32_t virtual_methods_sz = cdc.uleb128();
    uint64_t rem_bytes = (cdc.pos <= cdc.len) ? (cdc.len - cdc.pos) : 0;
    uint64_t min_needed = (uint64_t(static_fields_sz) + inst_fields_sz) * 2ULL +
                          (uint64_t(direct_methods_sz) + virtual_methods_sz) * 3ULL;
    if (!cdc.ok || min_needed > rem_bytes) {
        err = "truncated DEX class_data_item in " + out.name;
        return false;
    }

    out.fields.reserve(size_t(static_fields_sz) + size_t(inst_fields_sz));
    auto read_fields = [&](uint32_t count, bool is_static_list) -> bool {
        uint64_t fidx = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t diff = cdc.uleb128();
            uint32_t flags = cdc.uleb128();
            if (!cdc.ok) { err = "truncated encoded_field in " + out.name; return false; }
            fidx += diff;
            if (fidx >= dex.fields.size()) {
                err = "DEX encoded_field index out of bounds in " + out.name;
                return false;
            }
            const auto& df = dex.fields[static_cast<size_t>(fidx)];
            ParsedField pf;
            pf.access_flags = static_cast<uint16_t>(flags & 0xFFFFU);
            pf.name = df.name;
            pf.descriptor = df.type_desc;
            if (is_static_list && i < static_vals.size()) {
                if (!convert_static_value(dex, static_vals[i], df.type_desc, pf.const_value)) {
                    err = "incompatible static_values_off entry for " + out.name + "." + df.name +
                          " (" + df.type_desc + ")";
                    return false;
                }
            }
            auto fait = field_raw_annos.find(static_cast<uint32_t>(fidx));
            if (fait != field_raw_annos.end()) {
                for (const auto& item : fait->second) {
                    const std::string& td = dex.types[item.anno.type_idx];
                    if (item.visibility == 2) {
                        if (td == "Ldalvik/annotation/Signature;") {
                            for (const auto& [ni, ev] : item.anno.elements) {
                                if (dex.strings[ni] == "value") pf.signature = join_signature_array(dex, ev);
                            }
                        }
                        continue;
                    }
                    ParsedAnnotation pa;
                    if (convert_anno(dex, item.anno, item.visibility, pa)) {
                        pf.annotations.push_back(std::move(pa));
                    }
                }
            }
            out.fields.push_back(std::move(pf));
        }
        return true;
    };

    if (!read_fields(static_fields_sz, true) || !read_fields(inst_fields_sz, false)) return false;

    out.methods.reserve(size_t(direct_methods_sz) + size_t(virtual_methods_sz));
    struct PendingMethodCode {
        size_t method_vec_idx;
        uint32_t code_off;
    };
    std::vector<PendingMethodCode> pending_code;

    auto read_methods = [&](uint32_t count) -> bool {
        uint64_t midx = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t diff = cdc.uleb128();
            uint32_t flags = cdc.uleb128();
            uint32_t coff = cdc.uleb128();
            if (!cdc.ok) { err = "truncated encoded_method in " + out.name; return false; }
            midx += diff;
            if (midx >= dex.methods.size()) {
                err = "DEX encoded_method index out of bounds in " + out.name;
                return false;
            }
            const auto& dm = dex.methods[static_cast<size_t>(midx)];
            ParsedMethod pm;
            pm.access_flags = dex_to_jvm_method_flags(flags);
            pm.name = dm.name;
            pm.descriptor = dex.protos[dm.proto_idx].desc;

            // Attach AnnotationDefault if this is an @interface method
            if (out.access_flags & ACC_ANNOTATION) {
                auto dit = anno_defaults.find(pm.name);
                if (dit != anno_defaults.end()) {
                    pm.has_annotation_default = true;
                    pm.annotation_default = dit->second;
                }
            }

            // Attach method annotations & system annotations (Throws, Signature)
            auto mait = method_raw_annos.find(static_cast<uint32_t>(midx));
            if (mait != method_raw_annos.end()) {
                for (const auto& item : mait->second) {
                    const std::string& td = dex.types[item.anno.type_idx];
                    if (item.visibility == 2) {
                        if (td == "Ldalvik/annotation/Signature;") {
                            for (const auto& [ni, ev] : item.anno.elements) {
                                if (dex.strings[ni] == "value") pm.signature = join_signature_array(dex, ev);
                            }
                        } else if (td == "Ldalvik/annotation/Throws;") {
                            for (const auto& [ni, ev] : item.anno.elements) {
                                if (dex.strings[ni] == "value" && ev.tag == kValArray) {
                                    for (const auto& el : ev.array) {
                                        if (el.tag == kValType) {
                                            std::string ex = dex_desc_to_internal(dex.types[el.idx]);
                                            if (!ex.empty()) pm.thrown_exceptions.push_back(std::move(ex));
                                        }
                                    }
                                }
                            }
                        }
                        continue;
                    }
                    ParsedAnnotation pa;
                    if (convert_anno(dex, item.anno, item.visibility, pa)) {
                        pm.annotations.push_back(std::move(pa));
                    }
                }
            }

            // Attach parameter annotations
            auto pait = param_raw_annos.find(static_cast<uint32_t>(midx));
            if (pait != param_raw_annos.end()) {
                pm.param_annotations.resize(pait->second.size());
                for (size_t pi = 0; pi < pait->second.size(); ++pi) {
                    for (const auto& item : pait->second[pi]) {
                        if (item.visibility == 2) continue;
                        ParsedAnnotation pa;
                        if (convert_anno(dex, item.anno, item.visibility, pa)) {
                            pm.param_annotations[pi].push_back(std::move(pa));
                        }
                    }
                }
            }

            size_t mvec_idx = out.methods.size();
            out.methods.push_back(std::move(pm));
            if (coff != 0) {
                if (coff >= dex.len) {
                    err = "DEX method code_off out of bounds in " + out.name + "." + dm.name;
                    return false;
                }
                pending_code.push_back({mvec_idx, coff});
            }
        }
        return true;
    };

    if (!read_methods(direct_methods_sz) || !read_methods(virtual_methods_sz)) return false;

    // Lower all method bodies to typed JVM bytecode + StackMapTable
    for (const auto& pmc : pending_code) {
        auto& pm = out.methods[pmc.method_vec_idx];
        pm.has_code = true;
        MethodLowerer lowerer(dex, out, pm, cpb, pmc.code_off, err);
        if (!lowerer.lower(pm.code)) return false;
    }

    return true;
}

} // namespace

bool parse_dex_classes(const uint8_t* data, size_t len,
                       std::vector<ParsedClass>& out_classes,
                       std::string& err_out) {
    out_classes.clear();
    err_out.clear();

    DexFile dex;
    if (!dex.parse(data, len, err_out)) return false;
    if (dex.class_defs.empty()) return true;

    const size_t ncls = dex.class_defs.size();
    out_classes.resize(ncls);
    std::vector<std::string> per_err(ncls);
    std::atomic<size_t> first_fail{std::numeric_limits<size_t>::max()};

    parallel_for(ncls, [&](size_t i) {
        if (i > first_fail.load(std::memory_order_relaxed)) return;
        std::string e;
        if (!parse_one_dex_class(dex, i, out_classes[i], e)) {
            per_err[i] = e.empty() ? ("failed to parse DEX class #" + std::to_string(i)) : std::move(e);
            size_t cur = first_fail.load(std::memory_order_relaxed);
            while (i < cur && !first_fail.compare_exchange_weak(cur, i, std::memory_order_acq_rel)) {}
        }
    });

    size_t ff = first_fail.load(std::memory_order_acquire);
    if (ff < ncls) {
        err_out = std::move(per_err[ff]);
        out_classes.clear();
        return false;
    }
    return true;
}

} // namespace mcj
