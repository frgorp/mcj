#pragma once

#include "dex/dex_writer.h"
#include <algorithm>
#include <cstring>
#include <span>
#include <type_traits>

namespace mcj {

// Local, native-endian cache. Bump the revision for schema or lowering changes
// even when they leave the in-memory sizes unchanged.
inline constexpr uint32_t kDexRecordVersion = [] {
    uint32_t revision = 1;
    for (size_t n : {sizeof(DexClassBuild), sizeof(DexFieldDef), sizeof(DexMethodDef),
                     sizeof(DexCode), sizeof(DexTryItem), sizeof(DexTryItem::CatchPair),
                     sizeof(DexIdPatch), sizeof(ConstValue), sizeof(ParsedAnnotation),
                     sizeof(ParsedAnnoValue)}) revision = revision * 16777619u + uint32_t(n);
    return revision;
}();

namespace dex_record {

// The writer patches instruction words in place, including two-word jumbo IDs.
inline bool valid_patches(const std::vector<DexMethodDef>& methods,
                          const std::vector<std::vector<DexIdPatch>>& patches) {
    if (patches.size() != methods.size()) return false;
    for (size_t i = 0; i < methods.size(); ++i) {
        size_t n = methods[i].code.insns.size();
        for (const auto& p : patches[i])
            if (p.insn_unit_index >= n || (p.is_u32 && p.insn_unit_index + 1 >= n)) return false;
    }
    return true;
}

// Share the field list between both directions. Only numeric scalars and
// instruction words are copied as bytes, never pointers, padding or bools.
template<bool Reading>
struct Codec {
    std::span<const uint8_t> input;
    std::vector<uint8_t> output;
    size_t budget = 0;
    unsigned depth = 0;

    bool raw(auto* ptr, size_t n) {
        if (!n) return true;
        if constexpr (Reading) {
            if (n > input.size()) return false;
            std::memcpy(ptr, input.data(), n);
            input = input.subspan(n);
        } else {
            auto* p = reinterpret_cast<const uint8_t*>(ptr);
            output.insert(output.end(), p, p + n);
        }
        return true;
    }

    // Most strings, vectors and patch offsets fit in one byte.
    bool count(size_t& n) {
        if (n > UINT32_MAX) return false;
        uint8_t small = n < 255 ? uint8_t(n) : 255;
        if (!raw(&small, 1)) return false;
        uint32_t large = uint32_t(n);
        if (small == 255 && !raw(&large, sizeof(large))) return false;
        n = small == 255 ? large : small;
        return true;
    }

    bool fields(auto&... xs) { return (one(xs) && ...); }

    template<class T>
    bool one(T& v) {
        using V = std::remove_cv_t<T>;
        if constexpr (std::is_same_v<V, bool> || std::is_enum_v<V>) {
            uint8_t tag = uint8_t(v);
            if (!raw(&tag, 1)) return false;
            if constexpr (std::is_same_v<V, bool>) {
                if (tag > 1) return false;
            } else if constexpr (std::is_same_v<V, DexIdPatch::Kind>) {
                if (tag > DexIdPatch::METHOD) return false;
            } else if constexpr (std::is_same_v<V, ConstValue::Kind>) {
                if (tag > ConstValue::STRING) return false;
            } else if (tag > ParsedAnnoValue::ARRAY) return false;
            if constexpr (Reading) v = V(tag);
            return true;
        } else if constexpr (std::is_arithmetic_v<V>) {
            return raw(&v, sizeof(v));
        } else if constexpr (requires { typename V::value_type; }) {
            using E = typename V::value_type;
            size_t n = v.size();
            if (!count(n)) return false;
            if constexpr (Reading) {
                // Every element consumes at least one byte. Budget all nested
                // allocations together, before resizing any container.
                if (n > input.size() || n > budget / sizeof(E)) return false;
                budget -= n * sizeof(E);
                v.resize(n);
            }
            if constexpr (std::is_same_v<E, char> || std::is_same_v<E, uint16_t>) {
                return raw(v.data(), n * sizeof(E));
            } else {
                for (auto& e : v) if (!one(e)) return false;
                return true;
            }
        } else if constexpr (std::is_same_v<V, DexClassBuild>) {
            auto& d = v.def;
            return fields(d.access_flags, d.class_desc, d.super_desc, d.source_file,
                          d.interface_descs, d.static_fields, d.instance_fields, d.direct_methods,
                          d.virtual_methods, d.annotations, d.requires_v037,
                          v.direct_patches, v.virtual_patches) &&
                   valid_patches(d.direct_methods, v.direct_patches) &&
                   valid_patches(d.virtual_methods, v.virtual_patches);
        } else if constexpr (std::is_same_v<V, DexFieldDef>) {
            return fields(v.access_flags, v.name, v.type_desc, v.const_value,
                          v.annotations, v.requires_v037);
        } else if constexpr (std::is_same_v<V, ConstValue>) {
            return one(v.kind) && (v.kind == ConstValue::NONE || fields(v.i, v.d, v.raw_bits, v.s));
        } else if constexpr (std::is_same_v<V, DexMethodDef>) {
            return fields(v.access_flags, v.name, v.return_desc, v.param_descs, v.has_code,
                          v.code, v.annotations, v.param_annotations);
        } else if constexpr (std::is_same_v<V, DexCode>) {
            return fields(v.registers_size, v.ins_size, v.outs_size, v.insns, v.tries);
        } else if constexpr (std::is_same_v<V, DexTryItem>) {
            return fields(v.start_addr, v.insn_count, v.catches, v.has_catch_all, v.catch_all_addr);
        } else if constexpr (std::is_same_v<V, DexTryItem::CatchPair>) {
            return fields(v.type_desc, v.handler_addr);
        } else if constexpr (std::is_same_v<V, DexIdPatch>) {
            size_t offset = v.insn_unit_index;
            if (!count(offset)) return false;
            if constexpr (Reading) v.insn_unit_index = offset;
            return fields(v.kind, v.is_u32, v.s1, v.s2, v.s3);
        } else if constexpr (std::is_same_v<V, ParsedAnnotation>) {
            return fields(v.type_desc, v.visibility, v.elements);
        } else if constexpr (std::is_same_v<V, ParsedAnnoValue>) {
            if (depth >= 64) return false;
            ++depth;
            bool ok = fields(v.kind, v.i, v.d, v.s1, v.s2, v.nested, v.array);
            --depth;
            return ok;
        } else {
            return fields(v.first, v.second); // named annotation element
        }
    }
};

} // namespace dex_record

inline std::vector<uint8_t> encode_dex_record(const DexClassBuild& primary,
                                              const std::vector<DexClassBuild>& synthetic) {
    dex_record::Codec<false> writer;
    writer.output.reserve(1024);
    if (!writer.fields(primary, synthetic)) return {};
    return std::move(writer.output);
}

inline bool decode_dex_record(std::span<const uint8_t> bytes, DexClassBuild& primary,
                              std::vector<DexClassBuild>& synthetic) {
    dex_record::Codec<true> reader;
    reader.input = bytes;
    // Even a vector of empty strings costs sizeof(string) for each one-byte
    // length. Also cap expansion at 128 MiB per translated class record.
    reader.budget = std::min<size_t>(bytes.size(), 4u << 20) * 32;
    DexClassBuild decoded;
    std::vector<DexClassBuild> extras;
    if (!reader.fields(decoded, extras) || !reader.input.empty()) return false;
    primary = std::move(decoded);
    synthetic = std::move(extras);
    return true;
}

} // namespace mcj
