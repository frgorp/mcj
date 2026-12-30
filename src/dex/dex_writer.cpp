#include "dex/dex_writer.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>

namespace mcj {

namespace {

constexpr uint32_t NO_INDEX = 0xFFFFFFFFU;

void put_u16_le(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(v & 0xFF);
    b.push_back((v >> 8) & 0xFF);
}

void put_u32_le(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(v & 0xFF);
    b.push_back((v >> 8) & 0xFF);
    b.push_back((v >> 16) & 0xFF);
    b.push_back((v >> 24) & 0xFF);
}

void patch_u32_le(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    b[off + 0] = v & 0xFF;
    b[off + 1] = (v >> 8) & 0xFF;
    b[off + 2] = (v >> 16) & 0xFF;
    b[off + 3] = (v >> 24) & 0xFF;
}

void put_uleb128(std::vector<uint8_t>& b, uint32_t v) {
    do {
        uint8_t byte = v & 0x7F;
        v >>= 7;
        if (v != 0) byte |= 0x80;
        b.push_back(byte);
    } while (v != 0);
}

void put_sleb128(std::vector<uint8_t>& b, int32_t v) {
    bool more = true;
    while (more) {
        uint8_t byte = v & 0x7F;
        v >>= 7;
        if ((v == 0 && (byte & 0x40) == 0) || (v == -1 && (byte & 0x40) != 0)) {
            more = false;
        } else {
            byte |= 0x80;
        }
        b.push_back(byte);
    }
}

void align4(std::vector<uint8_t>& b) {
    while (b.size() % 4 != 0) b.push_back(0);
}

char desc_to_shorty(const std::string& d) {
    if (d.empty()) return 'V';
    if (d[0] == 'L' || d[0] == '[') return 'L';
    return d[0];
}

std::string make_shorty(const std::string& ret, const std::vector<std::string>& params) {
    std::string s;
    s.push_back(desc_to_shorty(ret));
    for (const auto& p : params) s.push_back(desc_to_shorty(p));
    return s;
}

// Compute UTF-16 code unit length of UTF-8 string (for DEX string_data_item)
uint32_t utf8_to_utf16_len(const std::string& s) {
    uint32_t count = 0;
    size_t i = 0;
    while (i < s.size()) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        if (c < 0x80) { ++i; ++count; }
        else if ((c & 0xE0) == 0xC0) { i += 2; ++count; }
        else if ((c & 0xF0) == 0xE0) { i += 3; ++count; }
        else { i += 4; count += 2; }
    }
    return count;
}

struct ProtoItem {
    uint32_t shorty_idx;
    uint32_t return_type_idx;
    std::vector<uint32_t> param_type_idxs;
    bool operator<(const ProtoItem& o) const {
        if (return_type_idx != o.return_type_idx) return return_type_idx < o.return_type_idx;
        return param_type_idxs < o.param_type_idxs;
    }
    bool operator==(const ProtoItem& o) const {
        return return_type_idx == o.return_type_idx && param_type_idxs == o.param_type_idxs;
    }
};

struct FieldItem {
    uint16_t class_idx;
    uint16_t type_idx;
    uint32_t name_idx;
    bool operator<(const FieldItem& o) const {
        if (class_idx != o.class_idx) return class_idx < o.class_idx;
        if (name_idx != o.name_idx) return name_idx < o.name_idx;
        return type_idx < o.type_idx;
    }
    bool operator==(const FieldItem& o) const {
        return class_idx == o.class_idx && type_idx == o.type_idx && name_idx == o.name_idx;
    }
};

struct MethodItem {
    uint16_t class_idx;
    uint16_t proto_idx;
    uint32_t name_idx;
    bool operator<(const MethodItem& o) const {
        if (class_idx != o.class_idx) return class_idx < o.class_idx;
        if (name_idx != o.name_idx) return name_idx < o.name_idx;
        return proto_idx < o.proto_idx;
    }
    bool operator==(const MethodItem& o) const {
        return class_idx == o.class_idx && proto_idx == o.proto_idx && name_idx == o.name_idx;
    }
};

} // namespace

void DexBuilder::add_class(DexClassBuild cls) {
    classes_.push_back(std::move(cls));
}

std::vector<uint8_t> DexBuilder::build() {
    // 1. Collect all unique strings, types, protos, fields, methods
    std::set<std::string> str_set;
    std::set<std::string> type_set;

    auto add_str = [&](const std::string& s) { str_set.insert(s); };
    auto add_type = [&](const std::string& t) {
        if (!t.empty()) { type_set.insert(t); str_set.insert(t); }
    };

    struct RawProto { std::string ret; std::vector<std::string> params; };
    struct RawField { std::string cls, name, type; };
    struct RawMethod { std::string cls, name, ret; std::vector<std::string> params; };

    std::vector<RawProto> raw_protos;
    std::vector<RawField> raw_fields;
    std::vector<RawMethod> raw_methods;

    auto add_proto = [&](const std::string& ret, const std::vector<std::string>& params) {
        add_str(make_shorty(ret, params));
        add_type(ret);
        for (const auto& p : params) add_type(p);
        raw_protos.push_back({ret, params});
    };
    auto add_field = [&](const std::string& cls, const std::string& name, const std::string& type) {
        add_type(cls); add_str(name); add_type(type);
        raw_fields.push_back({cls, name, type});
    };
    auto add_method = [&](const std::string& cls, const std::string& name, const std::string& ret, const std::vector<std::string>& params) {
        add_type(cls); add_str(name); add_proto(ret, params);
        raw_methods.push_back({cls, name, ret, params});
    };

    for (const auto& cb : classes_) {
        const auto& c = cb.def;
        add_type(c.class_desc);
        if (!c.super_desc.empty()) add_type(c.super_desc);
        if (!c.source_file.empty()) add_str(c.source_file);
        for (const auto& inf : c.interface_descs) add_type(inf);
        for (const auto& f : c.static_fields) add_field(c.class_desc, f.name, f.type_desc);
        for (const auto& f : c.instance_fields) add_field(c.class_desc, f.name, f.type_desc);
        auto scan_methods = [&](const std::vector<DexMethodDef>& ms, const std::vector<std::vector<DexIdPatch>>& ps) {
            for (size_t i = 0; i < ms.size(); ++i) {
                add_method(c.class_desc, ms[i].name, ms[i].return_desc, ms[i].param_descs);
                for (const auto& tr : ms[i].code.tries) {
                    for (const auto& cp : tr.catches) add_type(cp.type_desc);
                }
                if (i < ps.size()) {
                    for (const auto& p : ps[i]) {
                        if (p.kind == DexIdPatch::STRING) add_str(p.s1);
                        else if (p.kind == DexIdPatch::TYPE) add_type(p.s1);
                        else if (p.kind == DexIdPatch::FIELD) add_field(p.s1, p.s2, p.s3);
                        else if (p.kind == DexIdPatch::METHOD) {
                            add_method(p.s1, p.s2, parse_method_return_desc(p.s3), parse_method_param_descs(p.s3));
                        }
                    }
                }
            }
        };
        scan_methods(c.direct_methods, cb.direct_patches);
        scan_methods(c.virtual_methods, cb.virtual_patches);
    }

    // 2. Build sorted string_ids
    std::vector<std::string> strings(str_set.begin(), str_set.end());
    std::unordered_map<std::string, uint32_t> str_idx;
    str_idx.reserve(strings.size() * 2);
    for (uint32_t i = 0; i < strings.size(); ++i) str_idx[strings[i]] = i;

    // 3. Build sorted type_ids (sorted by descriptor string_idx)
    std::vector<uint32_t> type_desc_idxs;
    type_desc_idxs.reserve(type_set.size());
    for (const auto& t : type_set) type_desc_idxs.push_back(str_idx[t]);
    std::sort(type_desc_idxs.begin(), type_desc_idxs.end());
    std::unordered_map<std::string, uint32_t> type_idx;
    for (uint32_t i = 0; i < type_desc_idxs.size(); ++i) {
        type_idx[strings[type_desc_idxs[i]]] = i;
    }

    // 4. Build sorted proto_ids
    std::vector<ProtoItem> protos;
    protos.reserve(raw_protos.size());
    for (const auto& rp : raw_protos) {
        ProtoItem pi;
        pi.shorty_idx = str_idx[make_shorty(rp.ret, rp.params)];
        pi.return_type_idx = type_idx[rp.ret];
        for (const auto& p : rp.params) pi.param_type_idxs.push_back(type_idx[p]);
        protos.push_back(std::move(pi));
    }
    std::sort(protos.begin(), protos.end());
    protos.erase(std::unique(protos.begin(), protos.end()), protos.end());

    auto find_proto_idx = [&](const std::string& ret, const std::vector<std::string>& params) -> uint32_t {
        ProtoItem key;
        key.return_type_idx = type_idx[ret];
        for (const auto& p : params) key.param_type_idxs.push_back(type_idx[p]);
        auto it = std::lower_bound(protos.begin(), protos.end(), key);
        return static_cast<uint32_t>(it - protos.begin());
    };

    // 5. Build sorted field_ids
    std::vector<FieldItem> fields;
    fields.reserve(raw_fields.size());
    for (const auto& rf : raw_fields) {
        fields.push_back({uint16_t(type_idx[rf.cls]), uint16_t(type_idx[rf.type]), str_idx[rf.name]});
    }
    std::sort(fields.begin(), fields.end());
    fields.erase(std::unique(fields.begin(), fields.end()), fields.end());

    auto find_field_idx = [&](const std::string& cls, const std::string& name, const std::string& type) -> uint32_t {
        FieldItem key{uint16_t(type_idx[cls]), uint16_t(type_idx[type]), str_idx[name]};
        auto it = std::lower_bound(fields.begin(), fields.end(), key);
        return static_cast<uint32_t>(it - fields.begin());
    };

    // 6. Build sorted method_ids
    std::vector<MethodItem> methods;
    methods.reserve(raw_methods.size());
    for (const auto& rm : raw_methods) {
        methods.push_back({uint16_t(type_idx[rm.cls]), uint16_t(find_proto_idx(rm.ret, rm.params)), str_idx[rm.name]});
    }
    std::sort(methods.begin(), methods.end());
    methods.erase(std::unique(methods.begin(), methods.end()), methods.end());

    auto find_method_idx = [&](const std::string& cls, const std::string& name, const std::string& ret, const std::vector<std::string>& params) -> uint32_t {
        MethodItem key{uint16_t(type_idx[cls]), uint16_t(find_proto_idx(ret, params)), str_idx[name]};
        auto it = std::lower_bound(methods.begin(), methods.end(), key);
        return static_cast<uint32_t>(it - methods.begin());
    };

    // 7. Apply symbolic ID patches to all method instruction streams
    for (auto& cb : classes_) {
        auto patch_list = [&](std::vector<DexMethodDef>& ms, const std::vector<std::vector<DexIdPatch>>& ps) {
            for (size_t i = 0; i < ms.size() && i < ps.size(); ++i) {
                for (const auto& p : ps[i]) {
                    uint32_t id = 0;
                    if (p.kind == DexIdPatch::STRING) id = str_idx[p.s1];
                    else if (p.kind == DexIdPatch::TYPE) id = type_idx[p.s1];
                    else if (p.kind == DexIdPatch::FIELD) id = find_field_idx(p.s1, p.s2, p.s3);
                    else if (p.kind == DexIdPatch::METHOD) {
                        id = find_method_idx(p.s1, p.s2, parse_method_return_desc(p.s3), parse_method_param_descs(p.s3));
                    }
                    if (p.is_u32) {
                        ms[i].code.insns[p.insn_unit_index] = uint16_t(id & 0xFFFF);
                        ms[i].code.insns[p.insn_unit_index + 1] = uint16_t((id >> 16) & 0xFFFF);
                    } else {
                        ms[i].code.insns[p.insn_unit_index] = uint16_t(id & 0xFFFF);
                    }
                }
            }
        };
        patch_list(cb.def.direct_methods, cb.direct_patches);
        patch_list(cb.def.virtual_methods, cb.virtual_patches);
    }

    // 8. Topologically sort class_defs (superclass/interfaces in same DEX come first)
    std::unordered_map<std::string, size_t> cls_pos;
    for (size_t i = 0; i < classes_.size(); ++i) cls_pos[classes_[i].def.class_desc] = i;
    std::vector<size_t> cls_order;
    std::vector<uint8_t> visited(classes_.size(), 0);
    std::function<void(size_t)> topo = [&](size_t i) {
        if (visited[i]) return;
        visited[i] = 1;
        auto it = cls_pos.find(classes_[i].def.super_desc);
        if (it != cls_pos.end()) topo(it->second);
        for (const auto& inf : classes_[i].def.interface_descs) {
            auto iit = cls_pos.find(inf);
            if (iit != cls_pos.end()) topo(iit->second);
        }
        cls_order.push_back(i);
    };
    for (size_t i = 0; i < classes_.size(); ++i) topo(i);

    // 9. Compute fixed header + table section offsets
    uint32_t header_size = 0x70;
    uint32_t string_ids_off = strings.empty() ? 0 : header_size;
    uint32_t off = header_size + uint32_t(strings.size()) * 4;
    uint32_t type_ids_off = type_desc_idxs.empty() ? 0 : off;
    off += uint32_t(type_desc_idxs.size()) * 4;
    uint32_t proto_ids_off = protos.empty() ? 0 : off;
    off += uint32_t(protos.size()) * 12;
    uint32_t field_ids_off = fields.empty() ? 0 : off;
    off += uint32_t(fields.size()) * 8;
    uint32_t method_ids_off = methods.empty() ? 0 : off;
    off += uint32_t(methods.size()) * 8;
    uint32_t class_defs_off = cls_order.empty() ? 0 : off;
    off += uint32_t(cls_order.size()) * 32;

    uint32_t data_off = off;
    std::vector<uint8_t> data;
    auto cur_abs = [&]() -> uint32_t { return data_off + uint32_t(data.size()); };

    // Track map items (type_code, count, offset)
    struct MapEntry { uint16_t type; uint32_t count; uint32_t offset; };
    std::vector<MapEntry> map_entries;
    map_entries.push_back({0x0000, 1, 0}); // TYPE_HEADER_ITEM
    if (!strings.empty()) map_entries.push_back({0x0001, uint32_t(strings.size()), string_ids_off});
    if (!type_desc_idxs.empty()) map_entries.push_back({0x0002, uint32_t(type_desc_idxs.size()), type_ids_off});
    if (!protos.empty()) map_entries.push_back({0x0003, uint32_t(protos.size()), proto_ids_off});
    if (!fields.empty()) map_entries.push_back({0x0004, uint32_t(fields.size()), field_ids_off});
    if (!methods.empty()) map_entries.push_back({0x0005, uint32_t(methods.size()), method_ids_off});
    if (!cls_order.empty()) map_entries.push_back({0x0006, uint32_t(cls_order.size()), class_defs_off});

    // 9a. Write type_lists (for protos & class interfaces) — 4-byte aligned
    std::map<std::vector<uint32_t>, uint32_t> type_list_offs;
    uint32_t type_list_section_off = 0;
    uint32_t type_list_count = 0;
    auto ensure_type_list = [&](const std::vector<uint32_t>& tlist) -> uint32_t {
        if (tlist.empty()) return 0;
        auto it = type_list_offs.find(tlist);
        if (it != type_list_offs.end()) return it->second;
        align4(data);
        uint32_t pos = cur_abs();
        if (type_list_count == 0) type_list_section_off = pos;
        ++type_list_count;
        put_u32_le(data, uint32_t(tlist.size()));
        for (uint32_t ti : tlist) put_u16_le(data, uint16_t(ti));
        type_list_offs[tlist] = pos;
        return pos;
    };

    std::vector<uint32_t> proto_param_offs(protos.size(), 0);
    for (size_t i = 0; i < protos.size(); ++i) {
        proto_param_offs[i] = ensure_type_list(protos[i].param_type_idxs);
    }
    std::vector<uint32_t> cls_iface_offs(cls_order.size(), 0);
    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        std::vector<uint32_t> il;
        for (const auto& inf : classes_[cls_order[ci]].def.interface_descs) il.push_back(type_idx[inf]);
        cls_iface_offs[ci] = ensure_type_list(il);
    }
    if (type_list_count > 0) map_entries.push_back({0x1001, type_list_count, type_list_section_off});

    // 9b. Write string_data_items
    std::vector<uint32_t> str_data_offs(strings.size(), 0);
    uint32_t str_data_section_off = cur_abs();
    for (size_t i = 0; i < strings.size(); ++i) {
        str_data_offs[i] = cur_abs();
        put_uleb128(data, utf8_to_utf16_len(strings[i]));
        data.insert(data.end(), strings[i].begin(), strings[i].end());
        data.push_back(0);
    }
    if (!strings.empty()) map_entries.push_back({0x2002, uint32_t(strings.size()), str_data_section_off});

    // 9c. Write code_items (4-byte aligned)
    uint32_t code_section_off = 0;
    uint32_t code_count = 0;
    std::vector<std::vector<uint32_t>> direct_code_offs(cls_order.size());
    std::vector<std::vector<uint32_t>> virtual_code_offs(cls_order.size());

    auto write_code_item = [&](const DexCode& code) -> uint32_t {
        align4(data);
        uint32_t pos = cur_abs();
        if (code_count == 0) code_section_off = pos;
        ++code_count;
        put_u16_le(data, code.registers_size);
        put_u16_le(data, code.ins_size);
        put_u16_le(data, code.outs_size);
        put_u16_le(data, uint16_t(code.tries.size()));
        put_u32_le(data, 0); // debug_info_off
        put_u32_le(data, uint32_t(code.insns.size()));
        for (uint16_t u : code.insns) put_u16_le(data, u);
        if (!code.tries.empty()) {
            if (code.insns.size() % 2 != 0) put_u16_le(data, 0);
            // Encode catch handlers first into a temp buffer to get handler_off values
            std::vector<uint8_t> handlers_buf;
            put_uleb128(handlers_buf, uint32_t(code.tries.size()));
            std::vector<uint16_t> h_offs;
            for (const auto& tr : code.tries) {
                h_offs.push_back(uint16_t(handlers_buf.size()));
                int32_t sz = int32_t(tr.catches.size());
                if (tr.has_catch_all) sz = -sz;
                put_sleb128(handlers_buf, sz);
                for (const auto& cp : tr.catches) {
                    put_uleb128(handlers_buf, type_idx[cp.type_desc]);
                    put_uleb128(handlers_buf, cp.handler_addr);
                }
                if (tr.has_catch_all) put_uleb128(handlers_buf, tr.catch_all_addr);
            }
            for (size_t ti = 0; ti < code.tries.size(); ++ti) {
                put_u32_le(data, code.tries[ti].start_addr);
                put_u16_le(data, code.tries[ti].insn_count);
                put_u16_le(data, h_offs[ti]);
            }
            data.insert(data.end(), handlers_buf.begin(), handlers_buf.end());
        }
        return pos;
    };

    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& c = classes_[cls_order[ci]].def;
        direct_code_offs[ci].resize(c.direct_methods.size(), 0);
        for (size_t m = 0; m < c.direct_methods.size(); ++m) {
            if (c.direct_methods[m].has_code) direct_code_offs[ci][m] = write_code_item(c.direct_methods[m].code);
        }
        virtual_code_offs[ci].resize(c.virtual_methods.size(), 0);
        for (size_t m = 0; m < c.virtual_methods.size(); ++m) {
            if (c.virtual_methods[m].has_code) virtual_code_offs[ci][m] = write_code_item(c.virtual_methods[m].code);
        }
    }
    if (code_count > 0) map_entries.push_back({0x2001, code_count, code_section_off});

    // 9d. Write class_data_items
    uint32_t class_data_section_off = 0;
    uint32_t class_data_count = 0;
    std::vector<uint32_t> cls_data_offs(cls_order.size(), 0);

    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& c = classes_[cls_order[ci]].def;
        if (c.static_fields.empty() && c.instance_fields.empty() &&
            c.direct_methods.empty() && c.virtual_methods.empty()) {
            continue;
        }
        uint32_t pos = cur_abs();
        if (class_data_count == 0) class_data_section_off = pos;
        ++class_data_count;
        cls_data_offs[ci] = pos;

        put_uleb128(data, uint32_t(c.static_fields.size()));
        put_uleb128(data, uint32_t(c.instance_fields.size()));
        put_uleb128(data, uint32_t(c.direct_methods.size()));
        put_uleb128(data, uint32_t(c.virtual_methods.size()));

        auto emit_fields = [&](const std::vector<DexFieldDef>& fdefs) {
            std::vector<std::pair<uint32_t, uint32_t>> sorted;
            for (const auto& f : fdefs) sorted.push_back({find_field_idx(c.class_desc, f.name, f.type_desc), f.access_flags});
            std::sort(sorted.begin(), sorted.end());
            uint32_t prev = 0;
            for (const auto& p : sorted) {
                put_uleb128(data, p.first - prev);
                put_uleb128(data, p.second);
                prev = p.first;
            }
        };
        auto emit_methods = [&](const std::vector<DexMethodDef>& mdefs, const std::vector<uint32_t>& coffs) {
            struct ME { uint32_t idx; uint32_t flags; uint32_t coff; };
            std::vector<ME> sorted;
            for (size_t i = 0; i < mdefs.size(); ++i) {
                uint32_t mid = find_method_idx(c.class_desc, mdefs[i].name, mdefs[i].return_desc, mdefs[i].param_descs);
                sorted.push_back({mid, mdefs[i].access_flags, coffs[i]});
            }
            std::sort(sorted.begin(), sorted.end(), [](const ME& a, const ME& b) { return a.idx < b.idx; });
            uint32_t prev = 0;
            for (const auto& m : sorted) {
                put_uleb128(data, m.idx - prev);
                put_uleb128(data, m.flags);
                put_uleb128(data, m.coff);
                prev = m.idx;
            }
        };

        emit_fields(c.static_fields);
        emit_fields(c.instance_fields);
        emit_methods(c.direct_methods, direct_code_offs[ci]);
        emit_methods(c.virtual_methods, virtual_code_offs[ci]);
    }
    if (class_data_count > 0) map_entries.push_back({0x2000, class_data_count, class_data_section_off});

    // 9e. Write map_list (4-byte aligned)
    align4(data);
    uint32_t map_off = cur_abs();
    map_entries.push_back({0x1000, 1, map_off}); // TYPE_MAP_LIST
    put_u32_le(data, uint32_t(map_entries.size()));
    for (const auto& me : map_entries) {
        put_u16_le(data, me.type);
        put_u16_le(data, 0);
        put_u32_le(data, me.count);
        put_u32_le(data, me.offset);
    }
    align4(data);

    uint32_t data_size = uint32_t(data.size());
    uint32_t file_size = data_off + data_size;

    // 10. Assemble complete DEX file
    std::vector<uint8_t> out;
    out.reserve(file_size);

    // Header (112 bytes)
    const char magic[8] = {'d', 'e', 'x', '\n', '0', '3', '5', '\0'};
    out.insert(out.end(), magic, magic + 8);
    put_u32_le(out, 0); // checksum placeholder (offset 8)
    for (int i = 0; i < 20; ++i) out.push_back(0); // SHA-1 placeholder (offset 12..31)
    put_u32_le(out, file_size);
    put_u32_le(out, header_size);
    put_u32_le(out, 0x12345678U);
    put_u32_le(out, 0); // link_size
    put_u32_le(out, 0); // link_off
    put_u32_le(out, map_off);
    put_u32_le(out, uint32_t(strings.size()));
    put_u32_le(out, string_ids_off);
    put_u32_le(out, uint32_t(type_desc_idxs.size()));
    put_u32_le(out, type_ids_off);
    put_u32_le(out, uint32_t(protos.size()));
    put_u32_le(out, proto_ids_off);
    put_u32_le(out, uint32_t(fields.size()));
    put_u32_le(out, field_ids_off);
    put_u32_le(out, uint32_t(methods.size()));
    put_u32_le(out, method_ids_off);
    put_u32_le(out, uint32_t(cls_order.size()));
    put_u32_le(out, class_defs_off);
    put_u32_le(out, data_size);
    put_u32_le(out, data_off);

    // string_ids
    for (uint32_t so : str_data_offs) put_u32_le(out, so);
    // type_ids
    for (uint32_t td : type_desc_idxs) put_u32_le(out, td);
    // proto_ids
    for (size_t i = 0; i < protos.size(); ++i) {
        put_u32_le(out, protos[i].shorty_idx);
        put_u32_le(out, protos[i].return_type_idx);
        put_u32_le(out, proto_param_offs[i]);
    }
    // field_ids
    for (const auto& f : fields) {
        put_u16_le(out, f.class_idx);
        put_u16_le(out, f.type_idx);
        put_u32_le(out, f.name_idx);
    }
    // method_ids
    for (const auto& m : methods) {
        put_u16_le(out, m.class_idx);
        put_u16_le(out, m.proto_idx);
        put_u32_le(out, m.name_idx);
    }
    // class_defs
    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& c = classes_[cls_order[ci]].def;
        put_u32_le(out, type_idx[c.class_desc]);
        put_u32_le(out, c.access_flags);
        put_u32_le(out, c.super_desc.empty() ? NO_INDEX : type_idx[c.super_desc]);
        put_u32_le(out, cls_iface_offs[ci]);
        put_u32_le(out, c.source_file.empty() ? NO_INDEX : str_idx[c.source_file]);
        put_u32_le(out, 0); // annotations_off
        put_u32_le(out, cls_data_offs[ci]);
        put_u32_le(out, 0); // static_values_off
    }
    // data
    out.insert(out.end(), data.begin(), data.end());

    // 11. Compute SHA-1 signature (bytes [32 .. file_size)) & Adler-32 checksum (bytes [12 .. file_size))
    uint8_t sha[20];
    sha1_compute(out.data() + 32, out.size() - 32, sha);
    std::memcpy(out.data() + 12, sha, 20);

    uint32_t csum = adler32_compute(out.data() + 12, out.size() - 12);
    patch_u32_le(out, 8, csum);

    return out;
}

} // namespace mcj
