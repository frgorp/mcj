#include "dex/dex_writer.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <numeric>
#include <span>
#include <string_view>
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

void put_signed_encoded_val(std::vector<uint8_t>& b, uint8_t type_code, int64_t v, int max_bytes) {
    int n = 1;
    if (max_bytes > 1) {
        while (n < max_bytes) {
            int64_t lo = -(1LL << (n * 8 - 1));
            int64_t hi = (1LL << (n * 8 - 1)) - 1;
            if (v >= lo && v <= hi) break;
            ++n;
        }
    }
    b.push_back(uint8_t(((n - 1) << 5) | type_code));
    uint64_t u = static_cast<uint64_t>(v);
    for (int i = 0; i < n; ++i) {
        b.push_back(uint8_t((u >> (i * 8)) & 0xFF));
    }
}

void put_unsigned_encoded_val(std::vector<uint8_t>& b, uint8_t type_code, uint64_t u, int max_bytes) {
    int n = 1;
    while (n < max_bytes && (u >> (n * 8)) != 0) ++n;
    b.push_back(uint8_t(((n - 1) << 5) | type_code));
    for (int i = 0; i < n; ++i) {
        b.push_back(uint8_t((u >> (i * 8)) & 0xFF));
    }
}

void put_float_encoded_val(std::vector<uint8_t>& b, float fv) {
    uint32_t bits = 0;
    std::memcpy(&bits, &fv, 4);
    b.push_back(uint8_t((3 << 5) | 0x10)); // VALUE_FLOAT, 4 bytes
    for (int i = 0; i < 4; ++i) b.push_back(uint8_t((bits >> (i * 8)) & 0xFF));
}

void put_double_encoded_val(std::vector<uint8_t>& b, double dv) {
    uint64_t bits = 0;
    std::memcpy(&bits, &dv, 8);
    b.push_back(uint8_t((7 << 5) | 0x11)); // VALUE_DOUBLE, 8 bytes
    for (int i = 0; i < 8; ++i) b.push_back(uint8_t((bits >> (i * 8)) & 0xFF));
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

// Assign compact temporary indices while collecting symbols. Neither references
// to input strings nor indices into this table change when the hash table grows.
// A descriptor is both a string and a type; fold both lookups into one probe.
struct StringPool {
    struct Symbol {
        std::string_view text;
        uint32_t str_idx = 0;
        uint32_t type_idx = NO_INDEX;
    };
    std::vector<Symbol> entries;
    std::vector<uint32_t> slots;

    explicit StringPool(size_t expected) {
        entries.reserve(expected);
        slots.resize(std::bit_ceil(expected * 2 + 1), NO_INDEX);
    }
    size_t slot(std::string_view text) const {
        const size_t mask = slots.size() - 1;
        size_t i = std::hash<std::string_view>{}(text) & mask;
        while (slots[i] != NO_INDEX && entries[slots[i]].text != text) i = (i + 1) & mask;
        return i;
    }
    uint32_t str_index(std::string_view text) const {
        return entries[slots[slot(text)]].str_idx;
    }
    uint32_t type_index(std::string_view text) const {
        return entries[slots[slot(text)]].type_idx;
    }
    uint32_t intern(std::string_view text) {
        if (entries.size() * 2 >= slots.size()) {
            slots.assign(slots.size() * 2, NO_INDEX);
            for (uint32_t i = 0; i < entries.size(); ++i) slots[slot(entries[i].text)] = i;
        }
        auto& id = slots[slot(text)];
        if (id == NO_INDEX) {
            id = uint32_t(entries.size());
            entries.push_back({text});
        }
        return id;
    }

    void assign_ids(std::vector<std::string_view>& strings, std::vector<uint32_t>& types) {
        // MUTF-8 encodes UTF-16 code units in byte-sort order except for U+0000.
        // Normalize C0 80 in sort keys only, retaining the original DEX payload.
        struct Key { std::string_view text; uint32_t index; };
        std::vector<Key> keys;
        std::deque<std::string> normalized;
        keys.reserve(entries.size());
        for (uint32_t i = 0; i < entries.size(); ++i) {
            auto text = entries[i].text;
            if (text.find("\xc0\x80") != text.npos) {
                auto& key = normalized.emplace_back();
                key.reserve(text.size());
                for (size_t j = 0; j < text.size(); ++j) {
                    if (text[j] == '\xc0' && j + 1 < text.size() && text[j + 1] == '\x80') {
                        key.push_back(0);
                        ++j;
                    } else key.push_back(text[j]);
                }
                text = key;
            }
            keys.push_back({text, i});
        }
        std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) { return a.text < b.text; });
        strings.reserve(keys.size());
        for (auto key : keys) {
            auto& entry = entries[key.index];
            entry.str_idx = uint32_t(strings.size());
            strings.push_back(entry.text);
            if (entry.type_idx != NO_INDEX) {
                entry.type_idx = uint32_t(types.size());
                types.push_back(entry.str_idx);
            }
        }
    }
};

uint32_t utf8_to_utf16_len(std::string_view s) {
    uint32_t count = 0;
    // Every non-continuation byte starts a new code unit in MUTF-8 (even
    // for surrogate pairs). Count a standard four-byte UTF-8 lead twice.
    for (uint8_t c : s) count += ((c & 0xC0) != 0x80) + (c >= 0xF0);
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

// Field and method IDs have the same DEX layout and sort order. Keep a
// permutation back to each occurrence (definition, enum reference, or patch).
struct Member {
    uint32_t class_idx, name_idx, type_or_proto_idx;
};
struct MemberPool {
    std::vector<Member> entries;
    std::vector<uint32_t> ids;

    uint32_t add(uint32_t cls, uint32_t name, uint32_t type_or_proto) {
        entries.push_back({cls, name, type_or_proto});
        return uint32_t(entries.size() - 1);
    }
    void assign_ids(const std::vector<StringPool::Symbol>& symbols,
                    const std::vector<uint32_t>* proto_ids = nullptr) {
        struct Key { uint64_t key; uint32_t index; };
        std::vector<Key> keys;
        keys.reserve(entries.size());
        for (uint32_t i = 0; i < entries.size(); ++i) {
            auto m = entries[i];
            uint32_t last = proto_ids ? (*proto_ids)[m.type_or_proto_idx] : symbols[m.type_or_proto_idx].type_idx;
            // All three components have passed the 16-bit table limit checks.
            keys.push_back({(uint64_t(symbols[m.class_idx].type_idx) << 32) |
                            (uint64_t(symbols[m.name_idx].str_idx) << 16) | last, i});
        }
        std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) { return a.key < b.key; });
        ids.resize(entries.size());
        entries.clear();
        uint64_t prev = UINT64_MAX;
        for (auto [key, i] : keys) {
            if (key != prev) {
                entries.push_back({uint32_t(key >> 32), uint16_t(key >> 16), uint16_t(key)});
                prev = key;
            }
            ids[i] = uint32_t(entries.size() - 1);
        }
    }
};

// Local pools keep scanning lock-free. Merge in input order; references in
// instruction streams stay block-local until the final patch pass.
struct References {
    struct Patch { uint16_t* dest; uint32_t index; DexIdPatch::Kind kind; bool wide; };
    struct ClassOffsets { size_t fields, methods; };
    StringPool pool;
    std::deque<std::string> shorties;
    std::deque<DexProtoKey> patch_types;
    std::vector<ProtoItem> raw_protos;
    MemberPool field_pool, method_pool;
    std::vector<Patch> patches;
    std::vector<ClassOffsets> starts;
    std::vector<uint32_t> field_defs, method_defs;
    std::unordered_map<const ParsedAnnoValue*, uint32_t> enum_fields;
    size_t code_bytes = 0;
    size_t field_base = 0, method_base = 0;
    std::vector<uint32_t> symbols;

    explicit References(size_t count) : pool(std::min<size_t>(65535, count * 16)) {
        field_pool.entries.reserve(count * 16);
        method_pool.entries.reserve(count * 32);
        patches.reserve(count * 64);
    }
    void collect(std::span<DexClassBuild> classes, size_t limit);
    uint32_t symbol(uint32_t id) const { return symbols.empty() ? id : symbols[id]; }

    bool append(References& other, size_t limit) {
        if (other.pool.entries.size() > limit) return false;
        other.symbols.reserve(other.pool.entries.size());
        for (const auto& entry : other.pool.entries) {
            auto id = pool.intern(entry.text);
            if (entry.type_idx != NO_INDEX) pool.entries[id].type_idx = 0;
            other.symbols.push_back(id);
        }
        if (pool.entries.size() > limit) return false;
        auto& ids = other.symbols;
        uint32_t proto_base = uint32_t(raw_protos.size());
        for (auto& p : other.raw_protos) {
            p.shorty_idx = ids[p.shorty_idx];
            p.return_type_idx = ids[p.return_type_idx];
            for (auto& param : p.param_type_idxs) param = ids[param];
            raw_protos.push_back(std::move(p));
        }
        other.field_base = field_pool.entries.size();
        other.method_base = method_pool.entries.size();
        for (auto m : other.field_pool.entries) {
            field_pool.add(ids[m.class_idx], ids[m.name_idx], ids[m.type_or_proto_idx]);
        }
        for (auto m : other.method_pool.entries) {
            method_pool.add(ids[m.class_idx], ids[m.name_idx], proto_base + m.type_or_proto_idx);
        }
        for (auto off : other.starts) {
            starts.push_back({field_defs.size() + off.fields, method_defs.size() + off.methods});
        }
        for (auto id : other.field_defs) field_defs.push_back(other.field_base + id);
        for (auto id : other.method_defs) method_defs.push_back(other.method_base + id);
        for (auto [value, id] : other.enum_fields) enum_fields[value] = other.field_base + id;
        code_bytes += other.code_bytes;
        return true;
    }
};

void References::collect(std::span<DexClassBuild> classes, size_t limit) {
    std::unordered_map<std::string_view, uint32_t> patch_protos;
    auto add_str = [&](std::string_view s) { return pool.intern(s); };
    auto add_type = [&](std::string_view t) {
        auto id = pool.intern(t);
        pool.entries[id].type_idx = 0;
        return id;
    };
    auto add_proto = [&](const std::string& ret, const std::vector<std::string>& params) {
        auto& proto = raw_protos.emplace_back();
        proto.shorty_idx = add_str(shorties.emplace_back(make_shorty(ret, params)));
        proto.return_type_idx = add_type(ret);
        proto.param_type_idxs.reserve(params.size());
        for (const auto& param : params) proto.param_type_idxs.push_back(add_type(param));
        return uint32_t(raw_protos.size() - 1);
    };
    auto patch_proto = [&](std::string_view desc) {
        auto [it, inserted] = patch_protos.try_emplace(desc);
        if (inserted) {
            patch_types.push_back({parse_method_return_desc(desc), parse_method_param_descs(desc)});
            const auto& p = patch_types.back();
            it->second = add_proto(p.return_desc, p.param_descs);
        }
        return it->second;
    };
    std::function<void(const ParsedAnnoValue&)> collect_anno_val;
    std::function<void(const ParsedAnnotation&)> collect_anno = [&](const ParsedAnnotation& a) {
        add_type(a.type_desc);
        for (const auto& el : a.elements) {
            add_str(el.first);
            collect_anno_val(el.second);
        }
    };
    collect_anno_val = [&](const ParsedAnnoValue& v) {
        switch (v.kind) {
            case ParsedAnnoValue::STRING: add_str(v.s1); break;
            case ParsedAnnoValue::CLASS: add_type(v.s1); break;
            case ParsedAnnoValue::ENUM: {
                auto cls = add_type(v.s1);
                enum_fields[&v] = field_pool.add(cls, add_str(v.s2), cls);
                break;
            }
            case ParsedAnnoValue::ANNOTATION:
                for (const auto& n : v.nested) collect_anno(n);
                break;
            case ParsedAnnoValue::ARRAY:
                for (const auto& el : v.array) collect_anno_val(el);
                break;
            default: break;
        }
    };

    for (auto& cb : classes) {
        auto& c = cb.def;
        const auto cls = add_type(c.class_desc);
        starts.push_back({field_defs.size(), method_defs.size()});
        if (!c.super_desc.empty()) add_type(c.super_desc);
        if (!c.source_file.empty()) add_str(c.source_file);
        for (const auto& inf : c.interface_descs) add_type(inf);
        for (const auto& a : c.annotations) collect_anno(a);

        auto scan_fields = [&](const std::vector<DexFieldDef>& fs) {
            for (const auto& f : fs) {
                field_defs.push_back(field_pool.add(cls, add_str(f.name), add_type(f.type_desc)));
                for (const auto& a : f.annotations) collect_anno(a);
            }
        };
        scan_fields(c.static_fields);
        scan_fields(c.instance_fields);
        for (const auto& f : c.static_fields) {
            if (f.const_value.kind == ConstValue::STRING) add_str(f.const_value.s);
        }
        auto scan_methods = [&](std::vector<DexMethodDef>& ms, const std::vector<std::vector<DexIdPatch>>& ps) {
            for (size_t i = 0; i < ms.size(); ++i) {
                auto& m = ms[i];
                method_defs.push_back(method_pool.add(cls, add_str(m.name), add_proto(m.return_desc, m.param_descs)));
                for (const auto& a : m.annotations) collect_anno(a);
                for (const auto& pa_list : m.param_annotations) {
                    for (const auto& a : pa_list) collect_anno(a);
                }
                code_bytes += 16 + 2 * m.code.insns.size();
                for (const auto& tr : m.code.tries) {
                    for (const auto& cp : tr.catches) add_type(cp.type_desc);
                }
                if (i >= ps.size()) continue;
                for (const auto& p : ps[i]) {
                    uint32_t index = 0;
                    switch (p.kind) {
                        case DexIdPatch::STRING: index = add_str(p.s1); break;
                        case DexIdPatch::TYPE: index = add_type(p.s1); break;
                        case DexIdPatch::FIELD: index = field_pool.add(add_type(p.s1), add_str(p.s2), add_type(p.s3)); break;
                        case DexIdPatch::METHOD: index = method_pool.add(add_type(p.s1), add_str(p.s2), patch_proto(p.s3)); break;
                    }
                    patches.push_back({m.code.insns.data() + p.insn_unit_index, index, p.kind, p.is_u32});
                }
            }
        };
        scan_methods(c.direct_methods, cb.direct_patches);
        scan_methods(c.virtual_methods, cb.virtual_patches);
        if (pool.entries.size() > limit) return;
    }
}

std::vector<size_t> class_order(const std::vector<DexClassBuild>& classes) {
    std::unordered_map<std::string_view, size_t> cls_pos;
    cls_pos.reserve(classes.size());
    for (size_t i = 0; i < classes.size(); ++i) cls_pos[classes[i].def.class_desc] = i;
    std::vector<size_t> cls_order;
    cls_order.reserve(classes.size());
    std::vector<uint8_t> visited(classes.size(), 0);
    std::function<void(size_t)> topo = [&](size_t i) {
        if (visited[i]) return;
        visited[i] = 1;
        auto it = cls_pos.find(classes[i].def.super_desc);
        if (it != cls_pos.end()) topo(it->second);
        for (const auto& inf : classes[i].def.interface_descs) {
            auto iit = cls_pos.find(inf);
            if (iit != cls_pos.end()) topo(iit->second);
        }
        cls_order.push_back(i);
    };
    for (size_t i = 0; i < classes.size(); ++i) topo(i);
    return cls_order;
}

void assign_proto_ids(std::vector<ProtoItem>& raw_protos, const StringPool& pool,
                      std::vector<ProtoItem>& protos, std::vector<uint32_t>& proto_ids) {
    std::vector<uint32_t> order(raw_protos.size());
    std::iota(order.begin(), order.end(), 0);
    for (auto& p : raw_protos) {
        p.shorty_idx = pool.entries[p.shorty_idx].str_idx;
        p.return_type_idx = pool.entries[p.return_type_idx].type_idx;
        for (auto& t : p.param_type_idxs) t = pool.entries[t].type_idx;
    }
    std::sort(order.begin(), order.end(), [&](auto a, auto b) { return raw_protos[a] < raw_protos[b]; });
    protos.reserve(raw_protos.size());
    for (uint32_t i : order) {
        if (protos.empty() || !(protos.back() == raw_protos[i])) protos.push_back(std::move(raw_protos[i]));
        proto_ids[i] = uint32_t(protos.size() - 1);
    }
}

// Annotation items use section-relative offsets while the earlier sections
// are being written. Rebase them once when emitting the annotation sets.
struct PendingSet { std::vector<std::pair<uint32_t, uint32_t>> type_and_off; }; // sorted by type_idx
struct ClassAnnoPlan {
    PendingSet cls_set;
    std::vector<std::pair<uint32_t, PendingSet>> field_sets; // (field_idx, set)
    std::vector<std::pair<uint32_t, PendingSet>> method_sets; // (method_idx, set)
    std::vector<std::pair<uint32_t, std::vector<PendingSet>>> param_sets; // (method_idx, [param sets])
    bool any() const {
        return !cls_set.type_and_off.empty() || !field_sets.empty() ||
               !method_sets.empty() || !param_sets.empty();
    }
};
struct AnnotationItems {
    std::vector<ClassAnnoPlan> plans;
    std::vector<uint8_t> data;
    uint32_t count;
};

AnnotationItems encode_annotations(const std::vector<DexClassBuild>& classes,
                                   const std::vector<size_t>& cls_order,
                                   const References& refs) {
    const auto& pool = refs.pool;
    const auto& field_pool = refs.field_pool;
    AnnotationItems items;
    std::function<void(std::vector<uint8_t>&, const ParsedAnnoValue&)> encode_anno_val;
    std::function<void(std::vector<uint8_t>&, const ParsedAnnotation&)> encode_anno_body =
        [&](std::vector<uint8_t>& dst, const ParsedAnnotation& a) {
            put_uleb128(dst, pool.type_index(a.type_desc));
            if (a.elements.empty()) {
                put_uleb128(dst, 0);
                return;
            }
            // Sort elements ascending by name_idx (DEX requirement!)
            struct El { uint32_t nidx; const ParsedAnnoValue* v; };
            std::vector<El> els;
            els.reserve(a.elements.size());
            for (const auto& p : a.elements) els.push_back({pool.str_index(p.first), &p.second});
            std::sort(els.begin(), els.end(), [](const El& x, const El& y) { return x.nidx < y.nidx; });
            put_uleb128(dst, uint32_t(els.size()));
            for (const auto& el : els) {
                put_uleb128(dst, el.nidx);
                encode_anno_val(dst, *el.v);
            }
        };
    encode_anno_val = [&](std::vector<uint8_t>& dst, const ParsedAnnoValue& v) {
        switch (v.kind) {
            case ParsedAnnoValue::BYTE: put_signed_encoded_val(dst, 0x00, int8_t(v.i), 1); break;
            case ParsedAnnoValue::SHORT: put_signed_encoded_val(dst, 0x02, int16_t(v.i), 2); break;
            case ParsedAnnoValue::CHAR: put_unsigned_encoded_val(dst, 0x03, uint16_t(v.i), 2); break;
            case ParsedAnnoValue::INT: put_signed_encoded_val(dst, 0x04, int32_t(v.i), 4); break;
            case ParsedAnnoValue::LONG: put_signed_encoded_val(dst, 0x06, v.i, 8); break;
            case ParsedAnnoValue::FLOAT: put_float_encoded_val(dst, float(v.d)); break;
            case ParsedAnnoValue::DOUBLE: put_double_encoded_val(dst, v.d); break;
            case ParsedAnnoValue::BOOLEAN: dst.push_back(uint8_t(((v.i != 0 ? 1 : 0) << 5) | 0x1F)); break;
            case ParsedAnnoValue::STRING: put_unsigned_encoded_val(dst, 0x17, pool.str_index(v.s1), 4); break;
            case ParsedAnnoValue::CLASS: put_unsigned_encoded_val(dst, 0x18, pool.type_index(v.s1), 4); break;
            case ParsedAnnoValue::ENUM: put_unsigned_encoded_val(dst, 0x1B, field_pool.ids[refs.enum_fields.at(&v)], 4); break;
            case ParsedAnnoValue::ANNOTATION:
                dst.push_back(0x1D);
                if (!v.nested.empty()) encode_anno_body(dst, v.nested[0]);
                break;
            case ParsedAnnoValue::ARRAY:
                dst.push_back(0x1C);
                put_uleb128(dst, uint32_t(v.array.size()));
                for (const auto& el : v.array) encode_anno_val(dst, el);
                break;
        }
    };

    // Collect & deduplicate annotation_items first so all annotation_items are contiguous (DEX map_list requirement!)
    std::unordered_map<std::string, uint32_t> anno_item_cache;

    std::vector<uint8_t> tmp;
    auto emit_anno_item = [&](const ParsedAnnotation& a) -> uint32_t {
        tmp.clear();
        tmp.push_back(a.visibility);
        encode_anno_body(tmp, a);
        std::string key(reinterpret_cast<const char*>(tmp.data()), tmp.size());
        uint32_t pos = uint32_t(items.data.size());
        auto [it, inserted] = anno_item_cache.try_emplace(std::move(key), pos);
        if (!inserted) return it->second;
        items.data.insert(items.data.end(), tmp.begin(), tmp.end());
        return pos;
    };

    // Pre-emit all annotation_items across all classes, fields, methods, params
    auto make_pending_set = [&](const std::vector<ParsedAnnotation>& annos) -> PendingSet {
        PendingSet ps;
        ps.type_and_off.reserve(annos.size());
        for (const auto& a : annos) {
            uint32_t tid = pool.type_index(a.type_desc);
            uint32_t aoff = emit_anno_item(a);
            ps.type_and_off.push_back({tid, aoff});
        }
        std::sort(ps.type_and_off.begin(), ps.type_and_off.end());
        // Deduplicate same type_idx within a set
        ps.type_and_off.erase(
            std::unique(ps.type_and_off.begin(), ps.type_and_off.end(),
                        [](auto& x, auto& y) { return x.first == y.first; }),
            ps.type_and_off.end());
        return ps;
    };

    items.plans.resize(cls_order.size());

    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& c = classes[cls_order[ci]].def;
        auto& plan = items.plans[ci];
        if (!c.annotations.empty()) plan.cls_set = make_pending_set(c.annotations);

        auto indices = refs.starts[cls_order[ci]];
        auto proc_fields = [&](const std::vector<DexFieldDef>& flist) {
            for (const auto& f : flist) {
                uint32_t fid = refs.field_defs[indices.fields++];
                if (!f.annotations.empty()) {
                    plan.field_sets.push_back({fid, make_pending_set(f.annotations)});
                }
            }
        };
        proc_fields(c.static_fields);
        proc_fields(c.instance_fields);
        std::sort(plan.field_sets.begin(), plan.field_sets.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });

        auto proc_methods = [&](const std::vector<DexMethodDef>& mlist) {
            for (const auto& m : mlist) {
                uint32_t mid = refs.method_defs[indices.methods++];
                if (!m.annotations.empty()) {
                    plan.method_sets.push_back({mid, make_pending_set(m.annotations)});
                }
                bool any_pa = false;
                for (const auto& pa : m.param_annotations) if (!pa.empty()) any_pa = true;
                if (any_pa) {
                    std::vector<PendingSet> psets;
                    psets.reserve(m.param_annotations.size());
                    for (const auto& pa : m.param_annotations) psets.push_back(make_pending_set(pa));
                    plan.param_sets.push_back({mid, std::move(psets)});
                }
            }
        };
        proc_methods(c.direct_methods);
        proc_methods(c.virtual_methods);
        std::sort(plan.method_sets.begin(), plan.method_sets.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        std::sort(plan.param_sets.begin(), plan.param_sets.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    items.count = uint32_t(anno_item_cache.size());
    return items;
}

} // namespace

void DexBuilder::add_class(DexClassBuild cls) {
    classes_.push_back(std::move(cls));
}

std::vector<uint8_t> DexBuilder::build(uint32_t max_refs) {
    return build_classes(classes_, max_refs);
}

std::vector<uint8_t> DexBuilder::build_classes(std::vector<DexClassBuild>& classes,
                                               uint32_t max_refs,
                                               std::vector<uint32_t>* code_offsets) {
    const size_t limit = std::min<size_t>(max_refs, 65535);
    // 1. Collect references once. String views point into the caller's immutable
    // metadata, or into stable storage for synthesized shorties and parsed types.
    const size_t block_count = std::clamp<size_t>(classes.size() / 160, 1, 8);
    std::vector<References> blocks;
    blocks.reserve(block_count);
    for (size_t i = 0; i < block_count; ++i) blocks.emplace_back(classes.size() / block_count);
    parallel_for(block_count, [&](size_t i) {
        size_t begin = classes.size() * i / block_count;
        size_t end = classes.size() * (i + 1) / block_count;
        blocks[i].collect(std::span(classes).subspan(begin, end - begin), limit);
    });
    auto& refs = blocks.front();
    auto& pool = refs.pool;
    if (pool.entries.size() > limit) return {};
    if (block_count > 1) {
        size_t nfields = 0, nmethods = 0, nprotos = 0;
        for (auto& block : blocks) {
            nfields += block.field_pool.entries.size();
            nmethods += block.method_pool.entries.size();
            nprotos += block.raw_protos.size();
        }
        refs.field_pool.entries.reserve(nfields);
        refs.method_pool.entries.reserve(nmethods);
        refs.raw_protos.reserve(nprotos);
        for (size_t i = 1; i < block_count; ++i) {
            if (!refs.append(blocks[i], limit)) return {};
        }
    }
    auto& raw_protos = refs.raw_protos;
    auto& field_pool = refs.field_pool;
    auto& method_pool = refs.method_pool;
    auto& field_defs = refs.field_defs;
    auto& method_defs = refs.method_defs;
    const auto& starts = refs.starts;

    // 2. Assign string_ids and type_ids in a single sort.
    std::vector<std::string_view> strings;
    std::vector<uint32_t> type_desc_idxs;
    pool.assign_ids(strings, type_desc_idxs);

    // 3. Resolve field and method IDs, and topologically order the classes.
    // Method IDs are the only part of this phase that depends on proto IDs.
    std::vector<ProtoItem> protos;
    std::vector<uint32_t> proto_ids(raw_protos.size());
    std::vector<size_t> cls_order;
    parallel_for(3, [&](size_t i) {
        if (i == 0) assign_proto_ids(raw_protos, pool, protos, proto_ids);
        else if (i == 1) field_pool.assign_ids(pool.entries);
        else cls_order = class_order(classes);
    }, block_count);
    if (protos.size() > limit || field_pool.entries.size() > limit) return {};
    method_pool.assign_ids(pool.entries, &proto_ids);
    const auto& fields = field_pool.entries;
    const auto& methods = method_pool.entries;
    if (methods.size() > limit) return {};
    for (auto& id : field_defs) id = field_pool.ids[id];
    for (auto& id : method_defs) id = method_pool.ids[id];

    // 4. Annotations read only metadata and final IDs, independent of bytecode.
    auto annotations = std::async(block_count == 1 ? std::launch::deferred : std::launch::async,
                                  [&] { return encode_annotations(classes, cls_order, refs); });

    // 5. Patch instructions only after all reference-limit checks have succeeded.
    parallel_for(block_count, [&](size_t i) {
        const auto& block = blocks[i];
        for (const auto& p : block.patches) {
            uint32_t id = 0;
            switch (p.kind) {
                case DexIdPatch::STRING: id = pool.entries[block.symbol(p.index)].str_idx; break;
                case DexIdPatch::TYPE: id = pool.entries[block.symbol(p.index)].type_idx; break;
                case DexIdPatch::FIELD: id = field_pool.ids[block.field_base + p.index]; break;
                case DexIdPatch::METHOD: id = method_pool.ids[block.method_base + p.index]; break;
            }
            *p.dest = uint16_t(id);
            if (p.wide) p.dest[1] = uint16_t(id >> 16);
        }
    });

    // 6. Compute fixed header + table section offsets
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
    size_t data_estimate = refs.code_bytes + 4 * strings.size() + 16 * (field_defs.size() + method_defs.size());
    for (auto text : strings) data_estimate += text.size();
    // Leave room for fixed-size tables and fill them after the offsets are known.
    data.reserve(data_off + data_estimate);
    data.resize(data_off);
    auto cur_abs = [&]() -> uint32_t { return uint32_t(data.size()); };

    struct MapEntry { uint16_t type; uint32_t count; uint32_t offset; };
    std::vector<MapEntry> map_entries;
    map_entries.push_back({0x0000, 1, 0}); // TYPE_HEADER_ITEM
    if (!strings.empty()) map_entries.push_back({0x0001, uint32_t(strings.size()), string_ids_off});
    if (!type_desc_idxs.empty()) map_entries.push_back({0x0002, uint32_t(type_desc_idxs.size()), type_ids_off});
    if (!protos.empty()) map_entries.push_back({0x0003, uint32_t(protos.size()), proto_ids_off});
    if (!fields.empty()) map_entries.push_back({0x0004, uint32_t(fields.size()), field_ids_off});
    if (!methods.empty()) map_entries.push_back({0x0005, uint32_t(methods.size()), method_ids_off});
    if (!cls_order.empty()) map_entries.push_back({0x0006, uint32_t(cls_order.size()), class_defs_off});

    // 6a. Write type_lists (0x1001, 4-byte aligned)
    std::map<std::vector<uint32_t>, uint32_t> type_list_offs;
    uint32_t type_list_section_off = 0, type_list_count = 0;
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
    for (size_t i = 0; i < protos.size(); ++i) proto_param_offs[i] = ensure_type_list(protos[i].param_type_idxs);
    std::vector<uint32_t> cls_iface_offs(cls_order.size(), 0);
    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        std::vector<uint32_t> il;
        for (const auto& inf : classes[cls_order[ci]].def.interface_descs) il.push_back(pool.type_index(inf));
        cls_iface_offs[ci] = ensure_type_list(il);
    }
    if (type_list_count > 0) map_entries.push_back({0x1001, type_list_count, type_list_section_off});

    // 6b. Write string_data_items (0x2002)
    std::vector<uint32_t> str_data_offs(strings.size(), 0);
    uint32_t str_data_section_off = cur_abs();
    for (size_t i = 0; i < strings.size(); ++i) {
        str_data_offs[i] = cur_abs();
        put_uleb128(data, utf8_to_utf16_len(strings[i]));
        data.insert(data.end(), strings[i].begin(), strings[i].end());
        data.push_back(0);
    }
    if (!strings.empty()) map_entries.push_back({0x2002, uint32_t(strings.size()), str_data_section_off});

    // 6c. Write code_items (0x2001, 4-byte aligned)
    uint32_t code_section_off = 0, code_count = 0;
    std::vector<uint32_t> code_offs(method_defs.size());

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
        if constexpr (std::endian::native == std::endian::little) {
            if (!code.insns.empty()) {
                const auto* bytes = reinterpret_cast<const uint8_t*>(code.insns.data());
                data.insert(data.end(), bytes, bytes + code.insns.size() * sizeof(uint16_t));
            }
        } else {
            for (uint16_t u : code.insns) put_u16_le(data, u);
        }
        if (!code.tries.empty()) {
            if (code.insns.size() % 2 != 0) put_u16_le(data, 0);
            std::vector<uint8_t> handlers_buf;
            put_uleb128(handlers_buf, uint32_t(code.tries.size()));
            std::vector<uint16_t> h_offs;
            for (const auto& tr : code.tries) {
                h_offs.push_back(uint16_t(handlers_buf.size()));
                int32_t sz = int32_t(tr.catches.size());
                if (tr.has_catch_all) sz = -sz;
                put_sleb128(handlers_buf, sz);
                for (const auto& cp : tr.catches) {
                    put_uleb128(handlers_buf, pool.type_index(cp.type_desc));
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
        const auto& c = classes[cls_order[ci]].def;
        size_t index = starts[cls_order[ci]].methods;
        for (const auto& m : c.direct_methods) code_offs[index++] = m.has_code ? write_code_item(m.code) : 0;
        for (const auto& m : c.virtual_methods) code_offs[index++] = m.has_code ? write_code_item(m.code) : 0;
    }
    if (code_count > 0) map_entries.push_back({0x2001, code_count, code_section_off});

    // 6d. Write static_values encoded_array_items (0x2005)
    uint32_t enc_arr_section_off = 0, enc_arr_count = 0;
    std::vector<uint32_t> cls_static_vals_offs(cls_order.size(), 0);

    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& c = classes[cls_order[ci]].def;
        if (c.static_fields.empty()) continue;

        // Sort static fields by field_idx (must match class_data_item order!)
        struct SF { uint32_t fidx; const DexFieldDef* f; };
        std::vector<SF> sorted;
        sorted.reserve(c.static_fields.size());
        size_t field_index = starts[cls_order[ci]].fields;
        for (const auto& f : c.static_fields) {
            sorted.push_back({field_defs[field_index++], &f});
        }
        std::sort(sorted.begin(), sorted.end(), [](const SF& a, const SF& b) { return a.fidx < b.fidx; });

        // Find last static field with a non-default ConstantValue
        int last_non_default = -1;
        for (int i = 0; i < static_cast<int>(sorted.size()); ++i) {
            const auto& cv = sorted[i].f->const_value;
            if (cv.kind == ConstValue::NONE) continue;
            bool is_zero = false;
            if (cv.kind == ConstValue::INT || cv.kind == ConstValue::LONG) is_zero = (cv.i == 0);
            else if (cv.kind == ConstValue::FLOAT || cv.kind == ConstValue::DOUBLE) is_zero = (cv.d == 0.0);
            if (!is_zero) last_non_default = i;
        }
        if (last_non_default < 0) continue;

        uint32_t pos = cur_abs();
        if (enc_arr_count == 0) enc_arr_section_off = pos;
        ++enc_arr_count;
        cls_static_vals_offs[ci] = pos;

        put_uleb128(data, uint32_t(last_non_default + 1));
        for (int i = 0; i <= last_non_default; ++i) {
            const auto& f = *sorted[i].f;
            const auto& cv = f.const_value;
            const std::string& td = f.type_desc;
            if (cv.kind == ConstValue::NONE) {
                if (td == "Z") data.push_back(0x1F); // boolean false
                else if (td == "B") put_signed_encoded_val(data, 0x00, 0, 1);
                else if (td == "S") put_signed_encoded_val(data, 0x02, 0, 2);
                else if (td == "C") put_unsigned_encoded_val(data, 0x03, 0, 2);
                else if (td == "I") put_signed_encoded_val(data, 0x04, 0, 4);
                else if (td == "J") put_signed_encoded_val(data, 0x06, 0, 8);
                else if (td == "F") put_float_encoded_val(data, 0.0f);
                else if (td == "D") put_double_encoded_val(data, 0.0);
                else data.push_back(0x1E); // VALUE_NULL
            } else if (td == "Z") {
                data.push_back(uint8_t(((cv.i != 0 ? 1 : 0) << 5) | 0x1F));
            } else if (td == "B") {
                put_signed_encoded_val(data, 0x00, int8_t(cv.i), 1);
            } else if (td == "S") {
                put_signed_encoded_val(data, 0x02, int16_t(cv.i), 2);
            } else if (td == "C") {
                put_unsigned_encoded_val(data, 0x03, uint16_t(cv.i), 2);
            } else if (td == "I") {
                put_signed_encoded_val(data, 0x04, int32_t(cv.i), 4);
            } else if (td == "J") {
                put_signed_encoded_val(data, 0x06, cv.i, 8);
            } else if (td == "F") {
                put_float_encoded_val(data, float(cv.d));
            } else if (td == "D") {
                put_double_encoded_val(data, cv.d);
            } else if (cv.kind == ConstValue::STRING) {
                put_unsigned_encoded_val(data, 0x17, pool.str_index(cv.s), 4);
            } else {
                data.push_back(0x1E);
            }
        }
    }
    if (enc_arr_count > 0) map_entries.push_back({0x2005, enc_arr_count, enc_arr_section_off});

    // 6e. Write annotation items, sets, parameter set lists, and directories.
    auto items = annotations.get();
    const auto& anno_plans = items.plans;
    uint32_t anno_item_section_off = cur_abs();
    if (items.count > 0) {
        map_entries.push_back({0x2004, items.count, anno_item_section_off});
        data.insert(data.end(), items.data.begin(), items.data.end());
    }

    // Write annotation_set_items (0x1003, 4-byte aligned, deduplicated)
    std::map<std::vector<uint32_t>, uint32_t> anno_set_cache;
    uint32_t anno_set_section_off = 0, anno_set_count = 0;
    std::vector<uint32_t> offs;
    auto emit_anno_set = [&](const PendingSet& ps) -> uint32_t {
        if (ps.type_and_off.empty()) return 0;
        offs.clear();
        offs.reserve(ps.type_and_off.size());
        for (const auto& p : ps.type_and_off) offs.push_back(anno_item_section_off + p.second);
        auto it = anno_set_cache.find(offs);
        if (it != anno_set_cache.end()) return it->second;
        align4(data);
        uint32_t pos = cur_abs();
        if (anno_set_count == 0) anno_set_section_off = pos;
        ++anno_set_count;
        put_u32_le(data, uint32_t(offs.size()));
        for (uint32_t ao : offs) put_u32_le(data, ao);
        anno_set_cache[offs] = pos;
        return pos;
    };

    struct ResolvedAnnoDir {
        uint32_t cls_set_off = 0;
        std::vector<std::pair<uint32_t, uint32_t>> field_offs;
        std::vector<std::pair<uint32_t, uint32_t>> method_offs;
        std::vector<std::pair<uint32_t, std::vector<uint32_t>>> param_set_offs;
    };
    std::vector<ResolvedAnnoDir> resolved_dirs(cls_order.size());

    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& plan = anno_plans[ci];
        if (!plan.any()) continue;
        auto& rd = resolved_dirs[ci];
        rd.cls_set_off = emit_anno_set(plan.cls_set);
        rd.field_offs.reserve(plan.field_sets.size());
        rd.method_offs.reserve(plan.method_sets.size());
        for (const auto& fs : plan.field_sets) rd.field_offs.push_back({fs.first, emit_anno_set(fs.second)});
        for (const auto& ms : plan.method_sets) rd.method_offs.push_back({ms.first, emit_anno_set(ms.second)});
        for (const auto& ps : plan.param_sets) {
            std::vector<uint32_t> soffs;
            for (const auto& pset : ps.second) soffs.push_back(emit_anno_set(pset));
            rd.param_set_offs.push_back({ps.first, std::move(soffs)});
        }
    }
    if (anno_set_count > 0) map_entries.push_back({0x1003, anno_set_count, anno_set_section_off});

    // Write annotation_set_ref_lists (0x1002, 4-byte aligned)
    uint32_t ref_list_section_off = 0, ref_list_count = 0;
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> resolved_param_dir_entries(cls_order.size());
    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        for (const auto& pe : resolved_dirs[ci].param_set_offs) {
            align4(data);
            uint32_t pos = cur_abs();
            if (ref_list_count == 0) ref_list_section_off = pos;
            ++ref_list_count;
            put_u32_le(data, uint32_t(pe.second.size()));
            for (uint32_t so : pe.second) put_u32_le(data, so);
            resolved_param_dir_entries[ci].push_back({pe.first, pos});
        }
    }
    if (ref_list_count > 0) map_entries.push_back({0x1002, ref_list_count, ref_list_section_off});

    // Write annotations_directory_items (0x2006, 4-byte aligned)
    uint32_t anno_dir_section_off = 0, anno_dir_count = 0;
    std::vector<uint32_t> cls_anno_dir_offs(cls_order.size(), 0);
    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        if (!anno_plans[ci].any()) continue;
        const auto& rd = resolved_dirs[ci];
        const auto& pents = resolved_param_dir_entries[ci];
        align4(data);
        uint32_t pos = cur_abs();
        if (anno_dir_count == 0) anno_dir_section_off = pos;
        ++anno_dir_count;
        cls_anno_dir_offs[ci] = pos;
        put_u32_le(data, rd.cls_set_off);
        put_u32_le(data, uint32_t(rd.field_offs.size()));
        put_u32_le(data, uint32_t(rd.method_offs.size()));
        put_u32_le(data, uint32_t(pents.size()));
        for (const auto& fe : rd.field_offs) { put_u32_le(data, fe.first); put_u32_le(data, fe.second); }
        for (const auto& me : rd.method_offs) { put_u32_le(data, me.first); put_u32_le(data, me.second); }
        for (const auto& pe : pents) { put_u32_le(data, pe.first); put_u32_le(data, pe.second); }
    }
    if (anno_dir_count > 0) map_entries.push_back({0x2006, anno_dir_count, anno_dir_section_off});

    // 6f. Write class_data_items (0x2000)
    uint32_t class_data_section_off = 0, class_data_count = 0;
    std::vector<uint32_t> cls_data_offs(cls_order.size(), 0);
    struct ME { uint32_t idx; uint32_t flags; uint32_t coff; };
    std::vector<ME> sorted_methods;
    std::vector<std::pair<uint32_t, uint32_t>> sorted_fields;

    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& c = classes[cls_order[ci]].def;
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

        auto indices = starts[cls_order[ci]];
        auto emit_fields = [&](const std::vector<DexFieldDef>& fdefs) {
            auto& sorted = sorted_fields;
            sorted.clear();
            sorted.reserve(fdefs.size());
            for (const auto& f : fdefs) sorted.push_back({field_defs[indices.fields++], f.access_flags});
            std::sort(sorted.begin(), sorted.end());
            uint32_t prev = 0;
            for (const auto& p : sorted) {
                put_uleb128(data, p.first - prev);
                put_uleb128(data, p.second);
                prev = p.first;
            }
        };
        auto emit_methods = [&](const std::vector<DexMethodDef>& mdefs) {
            auto& sorted = sorted_methods;
            sorted.clear();
            sorted.reserve(mdefs.size());
            for (const auto& m : mdefs) {
                size_t i = indices.methods++;
                sorted.push_back({method_defs[i], m.access_flags, code_offs[i]});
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
        emit_methods(c.direct_methods);
        emit_methods(c.virtual_methods);
    }
    if (class_data_count > 0) map_entries.push_back({0x2000, class_data_count, class_data_section_off});

    // 6g. Write map_list (0x1000, 4-byte aligned)
    align4(data);
    uint32_t map_off = cur_abs();
    map_entries.push_back({0x1000, 1, map_off});
    put_u32_le(data, uint32_t(map_entries.size()));
    for (const auto& me : map_entries) {
        put_u16_le(data, me.type);
        put_u16_le(data, 0);
        put_u32_le(data, me.count);
        put_u32_le(data, me.offset);
    }
    align4(data);

    uint32_t data_size = uint32_t(data.size()) - data_off;
    uint32_t file_size = data_off + data_size;

    // 7. Assemble complete DEX file
    std::vector<uint8_t> header;
    header.reserve(data_off);

    bool needs_v037 = (min_version_ >= 37);
    if (!needs_v037) {
        for (const auto& cb : classes) {
            if (cb.def.requires_v037) { needs_v037 = true; break; }
            if ((cb.def.access_flags & ACC_INTERFACE) != 0) {
                for (const auto& m : cb.def.direct_methods) {
                    if (m.has_code) { needs_v037 = true; break; }
                }
                if (!needs_v037) {
                    for (const auto& m : cb.def.virtual_methods) {
                        if (m.has_code) { needs_v037 = true; break; }
                    }
                }
                if (needs_v037) break;
            }
        }
    }
    const char magic[8] = {'d', 'e', 'x', '\n', '0', '3', needs_v037 ? '7' : '5', '\0'};
    header.insert(header.end(), magic, magic + 8);
    put_u32_le(header, 0); // checksum placeholder
    for (int i = 0; i < 20; ++i) header.push_back(0); // SHA-1 placeholder
    put_u32_le(header, file_size);
    put_u32_le(header, header_size);
    put_u32_le(header, 0x12345678U);
    put_u32_le(header, 0);
    put_u32_le(header, 0);
    put_u32_le(header, map_off);
    put_u32_le(header, uint32_t(strings.size()));
    put_u32_le(header, string_ids_off);
    put_u32_le(header, uint32_t(type_desc_idxs.size()));
    put_u32_le(header, type_ids_off);
    put_u32_le(header, uint32_t(protos.size()));
    put_u32_le(header, proto_ids_off);
    put_u32_le(header, uint32_t(fields.size()));
    put_u32_le(header, field_ids_off);
    put_u32_le(header, uint32_t(methods.size()));
    put_u32_le(header, method_ids_off);
    put_u32_le(header, uint32_t(cls_order.size()));
    put_u32_le(header, class_defs_off);
    put_u32_le(header, data_size);
    put_u32_le(header, data_off);

    for (uint32_t so : str_data_offs) put_u32_le(header, so);
    for (uint32_t td : type_desc_idxs) put_u32_le(header, td);
    for (size_t i = 0; i < protos.size(); ++i) {
        put_u32_le(header, protos[i].shorty_idx);
        put_u32_le(header, protos[i].return_type_idx);
        put_u32_le(header, proto_param_offs[i]);
    }
    for (const auto& f : fields) {
        put_u16_le(header, f.class_idx);
        put_u16_le(header, f.type_or_proto_idx);
        put_u32_le(header, f.name_idx);
    }
    for (const auto& m : methods) {
        put_u16_le(header, m.class_idx);
        put_u16_le(header, m.type_or_proto_idx);
        put_u32_le(header, m.name_idx);
    }
    for (size_t ci = 0; ci < cls_order.size(); ++ci) {
        const auto& c = classes[cls_order[ci]].def;
        put_u32_le(header, pool.type_index(c.class_desc));
        put_u32_le(header, c.access_flags);
        put_u32_le(header, c.super_desc.empty() ? NO_INDEX : pool.type_index(c.super_desc));
        put_u32_le(header, cls_iface_offs[ci]);
        put_u32_le(header, c.source_file.empty() ? NO_INDEX : pool.str_index(c.source_file));
        put_u32_le(header, cls_anno_dir_offs[ci]);
        put_u32_le(header, cls_data_offs[ci]);
        put_u32_le(header, cls_static_vals_offs[ci]);
    }
    std::memcpy(data.data(), header.data(), header.size());
    auto out = std::move(data);

    // 8. SHA-1 + Adler-32
    uint8_t sha[20];
    sha1_compute(out.data() + 32, out.size() - 32, sha);
    std::memcpy(out.data() + 12, sha, 20);
    uint32_t csum = adler32_compute(out.data() + 12, out.size() - 12);
    patch_u32_le(out, 8, csum);

    if (code_offsets) *code_offsets = std::move(code_offs);
    return out;
}

} // namespace mcj
