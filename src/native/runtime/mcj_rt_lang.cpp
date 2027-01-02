#include "mcj_rt.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <random>
#include <sstream>
#include <unordered_map>

namespace mcj_rt_internal {
void register_gc_root_callback(void (*cb)(McjGcVisitor&));
std::string charset_canonical_name(McjObj* cs);
bool gc_is_live(McjObj* obj);
} // namespace mcj_rt_internal

// ===========================================================================
// 1. UTF-16 / UTF-8 / Modified UTF-8 Codecs & String Intern Pool
// ===========================================================================
namespace {

static inline size_t scan_ascii_prefix(const uint8_t* u, size_t len) noexcept {
    size_t i = 0;
    while (i + 8 <= len) {
        uint64_t w;
        std::memcpy(&w, u + i, 8);
        if (w & 0x8080808080808080ULL) break;
        i += 8;
    }
    while (i < len && u[i] < 0x80u) ++i;
    return i;
}

static inline void widen_ascii(char16_t* dst, const uint8_t* src, size_t n) noexcept {
    for (size_t k = 0; k < n; ++k) dst[k] = static_cast<char16_t>(src[k]);
}

static std::u16string decode_mutf8_to_u16(const char* s, size_t len) {
    if (len == 0) return {};
    const auto* u = reinterpret_cast<const uint8_t*>(s);
    size_t i = scan_ascii_prefix(u, len);
    std::u16string out;
    if (i == len) {
        out.resize(len);
        widen_ascii(out.data(), u, len);
        return out;
    }
    out.reserve(len);
    if (i > 0) {
        out.resize(i);
        widen_ascii(out.data(), u, i);
    }
    while (i < len) {
        uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 < 0x80) {
            out.push_back(static_cast<char16_t>(b0));
            ++i;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len) {
            uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            uint16_t ch = static_cast<uint16_t>(((b0 & 0x1F) << 6) | (b1 & 0x3F));
            out.push_back(static_cast<char16_t>(ch));
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < len) {
            uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
            uint16_t ch = static_cast<uint16_t>(((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F));
            out.push_back(static_cast<char16_t>(ch));
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < len) {
            uint32_t cp = ((uint32_t(b0 & 0x07) << 18) |
                           (uint32_t(uint8_t(s[i + 1]) & 0x3F) << 12) |
                           (uint32_t(uint8_t(s[i + 2]) & 0x3F) << 6) |
                           uint32_t(uint8_t(s[i + 3]) & 0x3F));
            if (cp >= 0x10000 && cp <= 0x10FFFF) {
                cp -= 0x10000;
                out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
                out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
            } else {
                out.push_back(static_cast<char16_t>(0xFFFD));
            }
            i += 4;
        } else {
            out.push_back(static_cast<char16_t>(0xFFFD));
            ++i;
        }
    }
    return out;
}

static std::u16string decode_utf8_to_u16(const char* s, size_t len) {
    if (len == 0) return {};
    const auto* u = reinterpret_cast<const uint8_t*>(s);
    size_t i = scan_ascii_prefix(u, len);
    std::u16string out;
    if (i == len) {
        out.resize(len);
        widen_ascii(out.data(), u, len);
        return out;
    }
    out.reserve(len);
    if (i > 0) {
        out.resize(i);
        widen_ascii(out.data(), u, i);
    }
    while (i < len) {
        uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 < 0x80) {
            out.push_back(static_cast<char16_t>(b0));
            ++i;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len && (uint8_t(s[i + 1]) & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t(b0 & 0x1F) << 6) | uint32_t(uint8_t(s[i + 1]) & 0x3F));
            out.push_back(static_cast<char16_t>(cp >= 0x80 ? cp : 0xFFFD));
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < len &&
                   (uint8_t(s[i + 1]) & 0xC0) == 0x80 && (uint8_t(s[i + 2]) & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t(b0 & 0x0F) << 12) |
                           (uint32_t(uint8_t(s[i + 1]) & 0x3F) << 6) |
                           uint32_t(uint8_t(s[i + 2]) & 0x3F));
            if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
                out.push_back(static_cast<char16_t>(cp));
            } else {
                out.push_back(static_cast<char16_t>(0xFFFD));
            }
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < len &&
                   (uint8_t(s[i + 1]) & 0xC0) == 0x80 &&
                   (uint8_t(s[i + 2]) & 0xC0) == 0x80 &&
                   (uint8_t(s[i + 3]) & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t(b0 & 0x07) << 18) |
                           (uint32_t(uint8_t(s[i + 1]) & 0x3F) << 12) |
                           (uint32_t(uint8_t(s[i + 2]) & 0x3F) << 6) |
                           uint32_t(uint8_t(s[i + 3]) & 0x3F));
            if (cp >= 0x10000 && cp <= 0x10FFFF) {
                cp -= 0x10000;
                out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
                out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
            } else {
                out.push_back(static_cast<char16_t>(0xFFFD));
            }
            i += 4;
        } else {
            out.push_back(static_cast<char16_t>(0xFFFD));
            ++i;
        }
    }
    return out;
}

static std::string encode_u16_to_utf8(std::u16string_view u16) {
    const size_t n = u16.size();
    if (n == 0) return {};
    const char16_t* src = u16.data();
    size_t i = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (i + 4 <= n) {
        uint64_t w;
        std::memcpy(&w, src + i, 8);
        if (w & 0xFF80FF80FF80FF80ULL) break;
        i += 4;
    }
#endif
    while (i < n && static_cast<uint16_t>(src[i]) < 0x80u) ++i;
    std::string out;
    if (i == n) {
        out.resize(n);
        char* dst = out.data();
        for (size_t k = 0; k < n; ++k) dst[k] = static_cast<char>(static_cast<uint16_t>(src[k]));
        return out;
    }
    out.reserve(n);
    if (i > 0) {
        out.resize(i);
        char* dst = out.data();
        for (size_t k = 0; k < i; ++k) dst[k] = static_cast<char>(static_cast<uint16_t>(src[k]));
    }
    for (; i < n; ++i) {
        uint32_t c = static_cast<uint16_t>(u16[i]);
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < u16.size()) {
            uint32_t lo = static_cast<uint16_t>(u16[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                c = 0x10000 + (((c - 0xD800) << 10) | (lo - 0xDC00));
                ++i;
            }
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD; // lone surrogate -> replacement
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

static std::u16string decode_bytes_with_charset(const int8_t* data, size_t len, const std::string& cs_upper) {
    if (cs_upper == "ISO-8859-1" || cs_upper == "ISO_8859_1" || cs_upper == "LATIN1") {
        std::u16string out;
        out.reserve(len);
        for (size_t i = 0; i < len; ++i) out.push_back(static_cast<char16_t>(static_cast<uint8_t>(data[i])));
        return out;
    }
    if (cs_upper == "US-ASCII" || cs_upper == "ASCII") {
        std::u16string out;
        out.reserve(len);
        for (size_t i = 0; i < len; ++i) {
            uint8_t b = static_cast<uint8_t>(data[i]);
            out.push_back(b < 0x80 ? static_cast<char16_t>(b) : static_cast<char16_t>(0xFFFD));
        }
        return out;
    }
    if (cs_upper == "UTF-16BE" || cs_upper == "UTF_16BE") {
        std::u16string out;
        for (size_t i = 0; i + 1 < len; i += 2) {
            uint16_t ch = (uint16_t(uint8_t(data[i])) << 8) | uint8_t(data[i + 1]);
            out.push_back(static_cast<char16_t>(ch));
        }
        if (len & 1) out.push_back(static_cast<char16_t>(0xFFFD));
        return out;
    }
    if (cs_upper == "UTF-16LE" || cs_upper == "UTF_16LE") {
        std::u16string out;
        for (size_t i = 0; i + 1 < len; i += 2) {
            uint16_t ch = uint8_t(data[i]) | (uint16_t(uint8_t(data[i + 1])) << 8);
            out.push_back(static_cast<char16_t>(ch));
        }
        if (len & 1) out.push_back(static_cast<char16_t>(0xFFFD));
        return out;
    }
    if (cs_upper == "UTF-16" || cs_upper == "UTF_16") {
        bool le = false;
        size_t off = 0;
        if (len >= 2) {
            uint8_t b0 = static_cast<uint8_t>(data[0]);
            uint8_t b1 = static_cast<uint8_t>(data[1]);
            if (b0 == 0xFF && b1 == 0xFE) { le = true; off = 2; }
            else if (b0 == 0xFE && b1 == 0xFF) { le = false; off = 2; }
        }
        return decode_bytes_with_charset(data + off, len - off, le ? "UTF-16LE" : "UTF-16BE");
    }
    return decode_utf8_to_u16(reinterpret_cast<const char*>(data), len);
}

static std::vector<int8_t> encode_u16_with_charset(std::u16string_view u16, const std::string& cs_upper) {
    std::vector<int8_t> out;
    if (cs_upper == "ISO-8859-1" || cs_upper == "ISO_8859_1" || cs_upper == "LATIN1") {
        out.reserve(u16.size());
        for (char16_t c : u16) out.push_back(static_cast<int8_t>(c <= 0xFF ? c : '?'));
        return out;
    }
    if (cs_upper == "US-ASCII" || cs_upper == "ASCII") {
        out.reserve(u16.size());
        for (char16_t c : u16) out.push_back(static_cast<int8_t>(c < 0x80 ? c : '?'));
        return out;
    }
    if (cs_upper == "UTF-16BE" || cs_upper == "UTF_16BE") {
        out.reserve(u16.size() * 2);
        for (char16_t c : u16) {
            out.push_back(static_cast<int8_t>((uint16_t(c) >> 8) & 0xFF));
            out.push_back(static_cast<int8_t>(uint16_t(c) & 0xFF));
        }
        return out;
    }
    if (cs_upper == "UTF-16LE" || cs_upper == "UTF_16LE") {
        out.reserve(u16.size() * 2);
        for (char16_t c : u16) {
            out.push_back(static_cast<int8_t>(uint16_t(c) & 0xFF));
            out.push_back(static_cast<int8_t>((uint16_t(c) >> 8) & 0xFF));
        }
        return out;
    }
    if (cs_upper == "UTF-16" || cs_upper == "UTF_16") {
        out.reserve(u16.size() * 2 + 2);
        out.push_back(static_cast<int8_t>(0xFE));
        out.push_back(static_cast<int8_t>(0xFF));
        for (char16_t c : u16) {
            out.push_back(static_cast<int8_t>((uint16_t(c) >> 8) & 0xFF));
            out.push_back(static_cast<int8_t>(uint16_t(c) & 0xFF));
        }
        return out;
    }
    std::string u8 = encode_u16_to_utf8(u16);
    out.resize(u8.size());
    if (!u8.empty()) std::memcpy(out.data(), u8.data(), u8.size());
    return out;
}

static std::string uppercase_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

struct U16TransparentHash {
    using is_transparent = void;
    size_t operator()(std::u16string_view sv) const noexcept { return std::hash<std::u16string_view>{}(sv); }
    size_t operator()(const std::u16string& s) const noexcept { return std::hash<std::u16string_view>{}(s); }
};
struct U16TransparentEq {
    using is_transparent = void;
    bool operator()(std::u16string_view a, std::u16string_view b) const noexcept { return a == b; }
};

struct InternPool {
    std::mutex mu;
    std::unordered_map<std::u16string, McjString*, U16TransparentHash, U16TransparentEq> pool;
};

InternPool& intern_pool() {
    static auto* p = new InternPool();
    return *p;
}

static std::u16string obj_to_u16(McjObj* cs) {
    if (!cs) return u"null";
    if (cs->klass->cls_id == MCJ_CID_STRING) return static_cast<McjString*>(cs)->data;
    if (cs->klass->cls_id == MCJ_CID_STRINGBUILDER || cs->klass->cls_id == MCJ_CID_STRINGBUFFER) {
        return static_cast<McjStringBuilder*>(cs)->buf;
    }
    McjString* s = cs->j_toString();
    return s ? s->data : u"null";
}

// Basic Unicode case folding (ASCII + Latin-1 Supplement + Greek/Cyrillic BMP ranges)
static uint32_t unicode_to_lower(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if ((cp >= 0xC0 && cp <= 0xD6) || (cp >= 0xD8 && cp <= 0xDE)) return cp + 32;
    if (cp >= 0x0391 && cp <= 0x03A1) return cp + 32;
    if (cp >= 0x03A3 && cp <= 0x03AB) return cp + 32;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32;
    if (cp == 0x0130) return 'i';    // LATIN CAPITAL LETTER I WITH DOT ABOVE
    if (cp == 0x03F4) return 0x03B8; // GREEK CAPITAL THETA SYMBOL
    if (cp == 0x0178) return 0x00FF;
    return cp;
}

static uint32_t unicode_to_upper(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    if ((cp >= 0xE0 && cp <= 0xF6) || (cp >= 0xF8 && cp <= 0xFE)) return cp - 32;
    if (cp >= 0x03B1 && cp <= 0x03C1) return cp - 32;
    if (cp >= 0x03C3 && cp <= 0x03CB) return cp - 32;
    if (cp >= 0x0430 && cp <= 0x044F) return cp - 32;
    if (cp == 0x0131) return 'I';    // LATIN SMALL LETTER DOTLESS I
    if (cp == 0x03D1) return 0x0398; // GREEK THETA SYMBOL
    if (cp == 0x00FF) return 0x0178;
    return cp;
}

// Exact Java Double.toString / Float.toString using C++17 std::to_chars (Ryu shortest decimal)
template <typename F>
static std::string java_float_double_to_string(F val) {
    if (std::isnan(val)) return "NaN";
    bool neg = std::signbit(val);
    if (std::isinf(val)) return neg ? "-Infinity" : "Infinity";
    if (val == F(0)) return neg ? "-0.0" : "0.0";
    if constexpr (std::is_same_v<F, float>) {
        if (std::fabs(val) == std::numeric_limits<float>::denorm_min()) return neg ? "-1.4E-45" : "1.4E-45";
    } else {
        if (std::fabs(val) == std::numeric_limits<double>::denorm_min()) return neg ? "-4.9E-324" : "4.9E-324";
    }

    F aval = std::fabs(val);
    char buf[64];
    auto res = std::to_chars(buf, buf + sizeof(buf), aval, std::chars_format::scientific);
    std::string sci(buf, res.ptr);
    // sci is like "1.23e+05" or "1e-04" or "5e+00"
    size_t epos = sci.find('e');
    std::string mant = (epos == std::string::npos) ? sci : sci.substr(0, epos);
    int exp = (epos == std::string::npos) ? 0 : std::atoi(sci.c_str() + epos + 1);

    // Strip decimal point to get pure significant digits
    std::string digits;
    for (char c : mant) if (c != '.') digits.push_back(c);
    // Strip trailing zeros (keep at least 1 digit)
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();

    std::string out;
    if (neg) out.push_back('-');

    if (exp >= -3 && exp < 7) {
        // Plain decimal notation: 10^-3 <= aval < 10^7
        if (exp < 0) {
            out += "0.";
            out.append(static_cast<size_t>(-exp - 1), '0');
            out += digits;
        } else {
            size_t int_digits = static_cast<size_t>(exp + 1);
            if (int_digits >= digits.size()) {
                out += digits;
                out.append(int_digits - digits.size(), '0');
                out += ".0";
            } else {
                out.append(digits, 0, int_digits);
                out.push_back('.');
                out.append(digits, int_digits, std::string::npos);
            }
        }
    } else {
        // Scientific notation: d.dddE±e
        out.push_back(digits[0]);
        out.push_back('.');
        if (digits.size() > 1) {
            out.append(digits, 1, std::string::npos);
        } else {
            out.push_back('0');
        }
        out.push_back('E');
        out += std::to_string(exp);
    }
    return out;
}

static std::string java_trim_ascii_ctrl(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= 0x20) ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20) --b;
    return s.substr(a, b - a);
}

static bool is_valid_java_float_str(const std::string& s, std::string& norm_out) {
    norm_out = java_trim_ascii_ctrl(s);
    if (norm_out.empty()) return false;
    if (norm_out == "NaN" || norm_out == "+NaN" || norm_out == "-NaN") return true;
    if (norm_out == "Infinity" || norm_out == "+Infinity" || norm_out == "-Infinity") return true;
    // Reject trailing garbage; strip single trailing f/F/d/D suffix (Java allows "1.0f", "2.0d")
    char last = norm_out.back();
    if (last == 'f' || last == 'F' || last == 'd' || last == 'D') {
        // Make sure it's not hex digit in 0x... without p exponent
        bool is_hex = (norm_out.size() >= 2 && norm_out[0] == '0' && (norm_out[1] == 'x' || norm_out[1] == 'X')) ||
                      (norm_out.size() >= 3 && (norm_out[0] == '+' || norm_out[0] == '-') && norm_out[1] == '0' && (norm_out[2] == 'x' || norm_out[2] == 'X'));
        if (!is_hex || norm_out.find('p') != std::string::npos || norm_out.find('P') != std::string::npos) {
            norm_out.pop_back();
        }
    }
    if (norm_out.empty()) return false;
    // Reject "inf"/"nan" case-insensitively because strtod accepts "inf" while Java rejects it!
    for (char c : norm_out) {
        if (c == 'i' || c == 'I' || c == 'n' || c == 'N') return false;
    }
    return true;
}

} // namespace

// Allocates a McjString of exact UTF-16 length `len` and runs `fill(char16_t* dst)` (which MUST NOT
// allocate or trigger GC) before publishing the object:
//   - --gc=none: single TLAB bump allocation for all lengths (zero malloc).
//   - --gc=stw:
//     * len <= 4076 (elem_bytes <= kMcjGcMaxSmall - sizeof(McjString)): inline tail inside GC slab
//       (owns_heap = false, needs_dtor = false, zero malloc).
//     * 4077 <= len <= 32768 (elem_bytes <= kMcjGcSlabSize): 40 B slab header + std::malloc
//       backing (avoids mmap/munmap TLB storms on medium buffers; needs_dtor = true).
//     * len > 32768: inline tail inside GcLargeObj mmap (owns_heap = false, needs_dtor = false).
template <typename Fill>
static inline McjString* alloc_string_fill(size_t len, Fill&& fill) {
    static_assert(noexcept(fill(static_cast<char16_t*>(nullptr))),
                  "alloc_string_fill callback must be noexcept");
    constexpr size_t kHdr = sizeof(McjString);
    static_assert((kHdr & 7u) == 0u, "McjString header must be 8-byte aligned");
    if (len > McjStringStorage::kMaxLen || len > (SIZE_MAX - kHdr) / sizeof(char16_t)) [[unlikely]] {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
    const size_t elem_bytes = len * sizeof(char16_t);
#if MCJ_GC_MODE == 0
    void* mem = mcj_tlab_alloc(kHdr + elem_bytes, 16);
    char16_t* tail = len > 0 ? reinterpret_cast<char16_t*>(static_cast<uint8_t*>(mem) + kHdr) : nullptr;
    if (len > 0) fill(tail);
    return ::new (mem) McjString(tail, static_cast<uint32_t>(len), false);
#else
    if (elem_bytes <= kMcjGcMaxSmall - kHdr) [[likely]] {
        const size_t sz = kHdr + elem_bytes;
        const uint32_t sc = mcj_gc_size_class(sz);
        McjGcDeferGuard defer_guard;
        void* mem = mcj_gc_alloc_fast_sc(sc, sz);
        char16_t* tail = len > 0 ? reinterpret_cast<char16_t*>(static_cast<uint8_t*>(mem) + kHdr) : nullptr;
        if (len > 0) fill(tail);
        auto* obj = ::new (mem) McjString(tail, static_cast<uint32_t>(len), false);
        obj->gc_bits_set_init(MCJ_GC_MANAGED);
        mcj_gc_publish_small_sc(obj, sc, false);
        return obj;
    }
    if (elem_bytes <= kMcjGcSlabSize) {
        constexpr uint32_t kHdrSc = mcj_gc_size_class(kHdr);
        auto* buf = static_cast<char16_t*>(std::malloc(elem_bytes));
        if (!buf) [[unlikely]] mcj_throw_oom("string allocation failed");
        fill(buf);
        mcj_gc_record_external_bytes(elem_bytes);
        McjGcDeferGuard defer_guard;
        void* mem = nullptr;
        try {
            mem = mcj_gc_alloc_fast_sc(kHdrSc, kHdr);
        } catch (...) {
            std::free(buf);
            throw;
        }
        auto* obj = ::new (mem) McjString(buf, static_cast<uint32_t>(len), true);
        obj->gc_bits_set_init(MCJ_GC_MANAGED);
        mcj_gc_publish_small_sc(obj, kHdrSc, true);
        return obj;
    }
    const size_t sz = kHdr + elem_bytes;
    McjGcDeferGuard defer_guard;
    void* mem = mcj_gc_alloc_slow(sz);
    char16_t* tail = reinterpret_cast<char16_t*>(static_cast<uint8_t*>(mem) + kHdr);
    fill(tail);
    auto* obj = ::new (mem) McjString(tail, static_cast<uint32_t>(len), false);
    obj->gc_bits_set_init(MCJ_GC_MANAGED);
    mcj_gc_publish_large(obj, sz, false);
    return obj;
#endif
}

// ===========================================================================
// 2. McjString Core & Constructors
// ===========================================================================
std::string McjString::to_utf8() const {
    return encode_u16_to_utf8(data.view());
}

bool McjString::j_equals(McjObj* other) {
    if (this == other) return true;
    if (!other || other->klass->cls_id != MCJ_CID_STRING) return false;
    const auto* o = static_cast<const McjString*>(other);
    const size_t n = data.size();
    if (n != o->data.size()) return false;
    if (data.hash_ready() && o->data.hash_ready() &&
        __atomic_load_n(&cached_hash, __ATOMIC_RELAXED) != __atomic_load_n(&o->cached_hash, __ATOMIC_RELAXED)) {
        return false;
    }
    if (n == 0) return true;
    return std::memcmp(data.data(), o->data.data(), n * sizeof(char16_t)) == 0;
}

int32_t McjString::j_hashCode() {
    if (!data.hash_ready()) {
        uint32_t h = 0;
        const char16_t* p = data.data();
        const size_t n = data.size();
        for (size_t i = 0; i < n; ++i) {
            h = h * 31u + static_cast<uint16_t>(p[i]);
        }
        __atomic_store_n(&cached_hash, static_cast<int32_t>(h), __ATOMIC_RELAXED);
        data.mark_hash_ready();
    }
    return __atomic_load_n(&cached_hash, __ATOMIC_RELAXED);
}

int32_t McjString::j_compareTo(McjObj* other) {
    mcj_check_null(other);
    if (this == other) return 0;
    if (other->klass->cls_id != MCJ_CID_STRING) {
        mcj_throw_class_cast(other->klass, &MCJ_CLS_java_lang_String);
    }
    const auto& o = static_cast<McjString*>(other)->data;
    const size_t n1 = data.size();
    const size_t n2 = o.size();
    const size_t lim = std::min(n1, n2);
    const char16_t* p1 = data.data();
    const char16_t* p2 = o.data();
    size_t i = 0;
    while (i + 4u <= lim) {
        uint64_t w1, w2;
        std::memcpy(&w1, p1 + i, sizeof(w1));
        std::memcpy(&w2, p2 + i, sizeof(w2));
        if (w1 != w2) break;
        i += 4u;
    }
    for (; i < lim; ++i) {
        uint16_t c1 = static_cast<uint16_t>(p1[i]);
        uint16_t c2 = static_cast<uint16_t>(p2[i]);
        if (c1 != c2) return static_cast<int32_t>(c1) - static_cast<int32_t>(c2);
    }
    return static_cast<int32_t>(n1) - static_cast<int32_t>(n2);
}

uint16_t McjString::j_charSequenceCharAt(int32_t idx) {
    if (idx < 0 || static_cast<size_t>(idx) >= data.size()) {
        mcj_throw_sioobe(idx, length());
    }
    return static_cast<uint16_t>(data[static_cast<size_t>(idx)]);
}

static inline McjString* empty_str_singleton() {
    static std::atomic<McjString*> g_empty{nullptr};
    McjString* s = g_empty.load(std::memory_order_acquire);
    if (!s) [[unlikely]] {
        s = mcj_str_literal("", 0);
        g_empty.store(s, std::memory_order_release);
    }
    return s;
}

static inline McjString* alloc_string_ascii(const uint8_t* u, size_t len) {
    if (len == 0) return empty_str_singleton();
    return alloc_string_fill(len, [u, len](char16_t* dst) noexcept { widen_ascii(dst, u, len); });
}

// Caller must keep `src` alive across any GC triggered during allocation (e.g. McjGcKeep on owner).
static inline McjString* mcj_str_from_u16_copy(const char16_t* src, size_t len) {
    if (!src || len == 0) return empty_str_singleton();
    return alloc_string_fill(len, [src, len](char16_t* dst) noexcept {
        std::memcpy(dst, src, len * sizeof(char16_t));
    });
}

#if MCJ_GC_MODE != 0
// Snapshot-safe slow path for alloc_string_from_unpinned when TLS bump/free-list misses.
// Marked noinline so the 4-8 KiB stack buffer is not reserved on the hot TLS fast path.
template <typename SrcElem>
[[gnu::noinline]] static McjString* alloc_string_unpinned_small_slow(
    const SrcElem* src, size_t len, uint32_t sc, size_t sz) {
    constexpr size_t kHdr = sizeof(McjString);
    constexpr size_t kSmallMaxLen = (kMcjGcMaxSmall - kHdr) / sizeof(char16_t);
    SrcElem tmp[kSmallMaxLen];
    std::memcpy(tmp, src, len * sizeof(SrcElem));
    void* mem = mcj_gc_alloc_slow(sz);
    auto* tail = reinterpret_cast<char16_t*>(static_cast<uint8_t*>(mem) + kHdr);
    if constexpr (std::is_same_v<SrcElem, uint8_t>) {
        widen_ascii(tail, tmp, len);
    } else {
        std::memcpy(tail, tmp, len * sizeof(char16_t));
    }
    auto* obj = ::new (mem) McjString(tail, static_cast<uint32_t>(len), false);
    obj->gc_bits_set_init(MCJ_GC_MANAGED);
    mcj_gc_publish_small_sc(obj, sc, false);
    return obj;
}

// Public mcj_str_from_{mutf8,utf8,utf16} callers may pass raw pointers into an unpinned GC
// object's C++-heap-backed std::string or medium McjByteArray (not marked by visit_conservative).
// On the TLS fast path no GC can run, so fill directly; on slow-path refill or large-tier mmap,
// snapshot `src` before entering mcj_gc_alloc_slow(). Precondition: len > 0.
template <typename SrcElem>
static inline McjString* alloc_string_from_unpinned(const SrcElem* src, size_t len) {
    static_assert(std::is_same_v<SrcElem, uint8_t> || std::is_same_v<SrcElem, char16_t>);
    constexpr size_t kHdr = sizeof(McjString);
    if (len > McjStringStorage::kMaxLen || len > (SIZE_MAX - kHdr) / sizeof(char16_t)) [[unlikely]] {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
    const size_t elem_bytes = len * sizeof(char16_t);
    if (elem_bytes <= kMcjGcMaxSmall - kHdr) [[likely]] {
        const size_t sz = kHdr + elem_bytes;
        const uint32_t sc = mcj_gc_size_class(sz);
        const uint32_t ss = kMcjGcClassSizes[sc];
        McjGcDeferGuard defer_guard;
        uint8_t* p = g_mcj_gc_tls.bump_cur[sc];
        void* mem = nullptr;
        if (p != nullptr && p + ss <= g_mcj_gc_tls.bump_end[sc]) [[likely]] {
            g_mcj_gc_tls.bump_cur[sc] = p + ss;
            mem = p;
        } else if (void* f = g_mcj_gc_tls.free_head[sc]; f != nullptr) [[likely]] {
            void* next = *reinterpret_cast<void**>(f);
            if (next != nullptr) __builtin_prefetch(next, 1, 1);
            g_mcj_gc_tls.free_head[sc] = next;
            mem = f;
        }
        if (mem != nullptr) [[likely]] {
            auto* tail = reinterpret_cast<char16_t*>(static_cast<uint8_t*>(mem) + kHdr);
            if constexpr (std::is_same_v<SrcElem, uint8_t>) {
                widen_ascii(tail, src, len);
            } else {
                std::memcpy(tail, src, len * sizeof(char16_t));
            }
            auto* obj = ::new (mem) McjString(tail, static_cast<uint32_t>(len), false);
            obj->gc_bits_set_init(MCJ_GC_MANAGED);
            mcj_gc_publish_small_sc(obj, sc, false);
            return obj;
        }
        return alloc_string_unpinned_small_slow(src, len, sc, sz);
    }
    if (elem_bytes <= kMcjGcSlabSize) {
        // Medium tier in alloc_string_fill() already fills its malloc buffer before any GC alloc.
        return alloc_string_fill(len, [src, len](char16_t* dst) noexcept {
            if constexpr (std::is_same_v<SrcElem, uint8_t>) {
                widen_ascii(dst, src, len);
            } else {
                std::memcpy(dst, src, len * sizeof(char16_t));
            }
        });
    }
    const size_t src_bytes = len * sizeof(SrcElem);
    auto* tmp = static_cast<SrcElem*>(std::malloc(src_bytes));
    if (!tmp) [[unlikely]] mcj_throw_oom("string allocation failed");
    std::memcpy(tmp, src, src_bytes);
    try {
        McjString* res = alloc_string_fill(len, [tmp, len](char16_t* dst) noexcept {
            if constexpr (std::is_same_v<SrcElem, uint8_t>) {
                widen_ascii(dst, tmp, len);
            } else {
                std::memcpy(dst, tmp, len * sizeof(char16_t));
            }
        });
        std::free(tmp);
        return res;
    } catch (...) {
        std::free(tmp);
        throw;
    }
}
#endif

McjString* mcj_str_from_mutf8(const char* mutf8, size_t len) {
    if (!mutf8 || len == 0) return empty_str_singleton();
    const auto* u = reinterpret_cast<const uint8_t*>(mutf8);
    if (scan_ascii_prefix(u, len) == len) {
#if MCJ_GC_MODE != 0
        return alloc_string_from_unpinned(u, len);
#else
        return alloc_string_ascii(u, len);
#endif
    }
    std::u16string u16 = decode_mutf8_to_u16(mutf8, len);
    return mcj_str_from_u16_copy(u16.data(), u16.size());
}

McjString* mcj_str_from_utf8(const char* utf8, size_t len) {
    if (!utf8 || len == 0) return empty_str_singleton();
    const auto* u = reinterpret_cast<const uint8_t*>(utf8);
    if (scan_ascii_prefix(u, len) == len) {
#if MCJ_GC_MODE != 0
        return alloc_string_from_unpinned(u, len);
#else
        return alloc_string_ascii(u, len);
#endif
    }
    std::u16string u16 = decode_utf8_to_u16(utf8, len);
    return mcj_str_from_u16_copy(u16.data(), u16.size());
}

McjString* mcj_str_from_utf8(std::string_view sv) {
    return mcj_str_from_utf8(sv.data(), sv.size());
}

McjString* mcj_str_from_utf16(const uint16_t* data, size_t len) {
    if (!data || len == 0) return empty_str_singleton();
#if MCJ_GC_MODE != 0
    return alloc_string_from_unpinned(reinterpret_cast<const char16_t*>(data), len);
#else
    return mcj_str_from_u16_copy(reinterpret_cast<const char16_t*>(data), len);
#endif
}

McjString* mcj_str_from_u16(std::u16string s) {
    return mcj_str_from_u16_copy(s.data(), s.size());
}

McjString* mcj_str_intern(McjString* s) {
    if (!s) mcj_throw_npe();
    McjGcKeep _ks(s);
    auto& ip = intern_pool();
    std::lock_guard<std::mutex> lk(ip.mu);
    auto it = ip.pool.find(s->data.view());
    if (it != ip.pool.end()) return it->second;
    // Dynamically interned strings are weakly held (Java 7+); literals pin separately.
    ip.pool.emplace(std::u16string(s->data.view()), s);
    return s;
}

McjString* mcj_str_literal(const char* mutf8, size_t len) {
    char16_t stack_buf[256];
    std::u16string heap_buf;
    std::u16string_view sv;
    if (mutf8 && len > 0) {
        const auto* u = reinterpret_cast<const uint8_t*>(mutf8);
        if (len <= 256u && scan_ascii_prefix(u, len) == len) {
            widen_ascii(stack_buf, u, len);
            sv = {stack_buf, len};
        } else {
            heap_buf = decode_mutf8_to_u16(mutf8, len);
            sv = heap_buf;
        }
    }
    auto& ip = intern_pool();
    {
        std::lock_guard<std::mutex> lk(ip.mu);
        auto it = ip.pool.find(sv);
        if (it != ip.pool.end()) {
            mcj_gc_pin_object(it->second);
            return it->second;
        }
    }
    // Allocate outside ip.mu so a GC triggered by alloc cannot deadlock in gc_sweep_intern_pool().
    // Call alloc_string_fill directly (not mcj_str_from_u16_copy) so empty_str_singleton() cannot recurse.
    auto* s = alloc_string_fill(sv.size(), [sv](char16_t* dst) noexcept {
        std::memcpy(dst, sv.data(), sv.size() * sizeof(char16_t));
    });
    mcj_gc_pin_object(s);
    std::lock_guard<std::mutex> lk(ip.mu);
    std::u16string key = heap_buf.empty() ? std::u16string(sv) : std::move(heap_buf);
    auto [it, inserted] = ip.pool.emplace(std::move(key), s);
    if (!inserted) {
        mcj_gc_pin_object(it->second);
        return it->second;
    }
    return s;
}

namespace mcj_rt_internal {
void intern_pool_lock() { intern_pool().mu.lock(); }
void intern_pool_unlock() { intern_pool().mu.unlock(); }
void gc_sweep_intern_pool_mark_dead_locked() {
    auto& ip = intern_pool();
    for (auto& kv : ip.pool) {
        McjString* s = kv.second;
        if (s && (s->gc_bits_load() & MCJ_GC_MANAGED) && !gc_is_live(s)) {
            kv.second = nullptr;
        }
    }
}
void gc_sweep_intern_pool_erase_dead_locked() {
    auto& ip = intern_pool();
    for (auto it = ip.pool.begin(); it != ip.pool.end(); ) {
        if (it->second == nullptr) {
            it = ip.pool.erase(it);
        } else {
            ++it;
        }
    }
}
} // namespace mcj_rt_internal

// Caller must keep `parts[0..n)` stack-rooted or GC-pinned across allocation.
McjString* mcj_str_concat(McjString* const* parts, int32_t n) {
    if (!parts || n <= 0) return empty_str_singleton();
    size_t total = 0;
    for (int32_t i = 0; i < n; ++i) {
        size_t add = parts[i] ? parts[i]->data.size() : 4u;
        if (add > static_cast<size_t>(INT32_MAX) - total) {
            mcj_throw_oom("Required length exceeds implementation limit");
        }
        total += add;
    }
    if (total == 0) return empty_str_singleton();
    if (n == 1 && parts[0]) return parts[0];
    return alloc_string_fill(total, [parts, n](char16_t* dst) noexcept {
        static constexpr char16_t kNull[4] = {u'n', u'u', u'l', u'l'};
        char16_t* p = dst;
        for (int32_t i = 0; i < n; ++i) {
            if (parts[i]) {
                size_t k = parts[i]->data.size();
                if (k > 0) {
                    std::memcpy(p, parts[i]->data.data(), k * sizeof(char16_t));
                    p += k;
                }
            } else {
                std::memcpy(p, kNull, sizeof(kNull));
                p += 4u;
            }
        }
    });
}

std::string mcj_obj_to_utf8(McjObj* obj) {
    if (!obj) return "null";
    McjString* s = obj->j_toString();
    return s ? s->to_utf8() : "null";
}

McjString* mcj_val_str_i(int32_t v) {
    char buf[16];
    auto res = std::to_chars(buf, buf + sizeof(buf), v);
    return alloc_string_ascii(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(res.ptr - buf));
}
McjString* mcj_val_str_j(int64_t v) {
    char buf[24];
    auto res = std::to_chars(buf, buf + sizeof(buf), v);
    return alloc_string_ascii(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(res.ptr - buf));
}
McjString* mcj_val_str_f(float v) { return mcj_str_from_utf8(java_float_double_to_string(v)); }
McjString* mcj_val_str_d(double v) { return mcj_str_from_utf8(java_float_double_to_string(v)); }
McjString* mcj_val_str_z(int32_t v) { return mcj_str_literal(v ? "true" : "false", v ? 4 : 5); }
McjString* mcj_val_str_c(int32_t v) {
    char16_t c = static_cast<char16_t>(v & 0xFFFF);
    return alloc_string_fill(1u, [c](char16_t* dst) noexcept { dst[0] = c; });
}
McjString* mcj_val_str_b(int32_t v) { return mcj_val_str_i(static_cast<int32_t>(static_cast<int8_t>(v))); }
McjString* mcj_val_str_s(int32_t v) { return mcj_val_str_i(static_cast<int32_t>(static_cast<int16_t>(v))); }
McjString* mcj_val_str_r(McjObj* o) {
    if (!o) return mcj_str_literal("null", 4);
    McjString* s = o->j_toString();
    return s ? s : mcj_str_literal("null", 4);
}

#if MCJ_GC_MODE != 0
// Pre-size mcj_new_String() slots with an inline UTF-16 tail (128 B = exact GC size class, 2 cache
// lines, up to 44 code units) so rt_String_init_* avoids std::malloc and GC dtor_bits registration
// for short/medium `new String(...)` calls while keeping McjString a 40 B GC leaf.
// Sentinel: ptr == reinterpret_cast<uint8_t*>(s) + sizeof(McjString) with size() == 0 &&
// !owns_heap(). No other McjString constructor yields that pair (empty strings point to kEmpty).
constexpr size_t kStringInitAllocSize = 128u;
constexpr size_t kStringInitInlineCap = (kStringInitAllocSize - sizeof(McjString)) / sizeof(char16_t);
constexpr uint32_t kStringInitAllocSc = mcj_gc_size_class(kStringInitAllocSize);
static_assert(kMcjGcClassSizes[kStringInitAllocSc] == kStringInitAllocSize,
              "kStringInitAllocSize must match an exact GC size class");
static_assert(kStringInitAllocSize % alignof(McjString) == 0u,
              "kStringInitAllocSize must preserve McjString alignment");
static_assert(kStringInitAllocSize <= kMcjGcMaxSmall, "kStringInitAllocSize must be small-tier");
static_assert(kStringInitInlineCap >= 1u && kStringInitInlineCap <= McjStringStorage::kMaxLen);

static inline bool has_string_init_inline_tail(const McjString* s) noexcept {
    const uint32_t lf = __atomic_load_n(&s->data.len_flags, __ATOMIC_RELAXED);
    return (lf & (McjStringStorage::kLenMask | McjStringStorage::kOwnsHeap)) == 0u &&
           reinterpret_cast<uintptr_t>(s->data.data()) ==
               reinterpret_cast<uintptr_t>(s) + sizeof(McjString);
}

static inline void finish_string_init_inline(McjString* s, size_t n) noexcept {
    // Clears kOwnsHeap and kHashComputed while publishing length n (ptr already points to tail).
    __atomic_store_n(&s->data.len_flags, static_cast<uint32_t>(n), __ATOMIC_RELAXED);
}
#endif

McjObj* mcj_new_String() {
#if MCJ_GC_MODE == 0
    return mcj_alloc<McjString>();
#else
    McjGcDeferGuard defer_guard;
    void* mem = mcj_gc_alloc_fast_sc(kStringInitAllocSc, kStringInitAllocSize);
    auto* tail = reinterpret_cast<char16_t*>(static_cast<uint8_t*>(mem) + sizeof(McjString));
    tail[0] = u'\0';
    auto* obj = ::new (mem) McjString(tail, 0u, false);
    obj->gc_bits_set_init(MCJ_GC_MANAGED);
    mcj_gc_publish_small_sc(obj, kStringInitAllocSc, false);
    return obj;
#endif
}
McjObj* mcj_new_StringBuilder() { return mcj_alloc<McjStringBuilder>(); }
McjObj* mcj_new_StringBuffer() { return mcj_alloc<McjStringBuffer>(); }

static inline void sync_string_dtor([[maybe_unused]] McjString* s) noexcept {
#if MCJ_GC_MODE != 0
    if (s->gc_needs_dtor()) mcj_gc_mark_needs_dtor(s);
#endif
}

// Populates a pre-allocated McjString inside rt_String_init_* without triggering GC (so unpinned
// source buffers remain valid without snapshotting). Uses the inline tail from mcj_new_String()
// when available and n <= kStringInitInlineCap; otherwise spills to McjStringStorage::assign_copy.
static inline void assign_string_init_u16(McjString* s, const char16_t* src, size_t n) {
    if (n == 0) {
        s->data.clear();
        return;
    }
#if MCJ_GC_MODE != 0
    if (n <= kStringInitInlineCap && has_string_init_inline_tail(s)) [[likely]] {
        std::memcpy(s->data.raw_mut(), src, n * sizeof(char16_t));
        finish_string_init_inline(s, n);
        return;
    }
#endif
    s->data.assign_copy(src, n);
    sync_string_dtor(s);
}

static inline void widen_bytes_hi(char16_t* dst, const uint8_t* src, size_t n, uint16_t hi) noexcept {
    if (hi == 0u) {
        widen_ascii(dst, src, n);
        return;
    }
    for (size_t k = 0; k < n; ++k) dst[k] = static_cast<char16_t>(hi | src[k]);
}

// Like assign_string_init_u16, widening raw bytes directly into the inline tail or destination
// buffer without an intermediate std::u16string (and without triggering GC).
static inline void assign_string_init_bytes_widen(McjString* s, const uint8_t* src, size_t n, uint16_t hi) {
    if (n == 0) {
        s->data.clear();
        return;
    }
#if MCJ_GC_MODE != 0
    if (n <= kStringInitInlineCap && has_string_init_inline_tail(s)) [[likely]] {
        widen_bytes_hi(s->data.raw_mut(), src, n, hi);
        finish_string_init_inline(s, n);
        return;
    }
#endif
    if (n > McjStringStorage::kMaxLen) [[unlikely]] {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
#if MCJ_GC_MODE == 0
    auto* np = static_cast<char16_t*>(mcj_tlab_alloc(n * sizeof(char16_t), 8));
    widen_bytes_hi(np, src, n, hi);
    const uint32_t nf = static_cast<uint32_t>(n);
#else
    auto* np = static_cast<char16_t*>(std::malloc(n * sizeof(char16_t)));
    if (!np) [[unlikely]] mcj_throw_oom("string allocation failed");
    widen_bytes_hi(np, src, n, hi);
    const uint32_t nf = static_cast<uint32_t>(n) | McjStringStorage::kOwnsHeap;
#endif
    char16_t* old = s->data.ptr;
    const bool had = s->data.owns_heap();
    {
        McjGcDeferGuard _gd;
        s->data.ptr = np;
        __atomic_store_n(&s->data.len_flags, nf, __ATOMIC_RELAXED);
    }
    if (had && old) std::free(old);
    sync_string_dtor(s);
}

void rt_String_init(McjObj* self) {
    static_cast<McjString*>(mcj_check_null(self))->data.clear();
}
void rt_String_init_S(McjObj* self, McjObj* orig) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* o = static_cast<McjString*>(mcj_check_null(orig));
    if (s == o) return;
    assign_string_init_u16(s, o->data.data(), o->data.size());
    if (o->data.hash_ready()) {
        __atomic_store_n(&s->cached_hash, __atomic_load_n(&o->cached_hash, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        s->data.mark_hash_ready();
    } else {
        s->data.clear_hash_ready();
    }
}
void rt_String_init_C(McjObj* self, McjObj* chars) {
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(chars));
    rt_String_init_CII(self, arr, 0, arr->length);
}
void rt_String_init_CII(McjObj* self, McjObj* chars, int32_t off, int32_t count) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(chars));
    if (off < 0 || count < 0 || static_cast<int64_t>(off) + count > arr->length) {
        mcj_throw_sioobe(off < 0 ? off : off + count, arr->length);
    }
    assign_string_init_u16(s, reinterpret_cast<const char16_t*>(arr->elems.data() + off), static_cast<size_t>(count));
}
void rt_String_init_B(McjObj* self, McjObj* bytes) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    rt_String_init_BIICs(self, arr, 0, arr->length, mcj_charset_utf8());
}
void rt_String_init_BII(McjObj* self, McjObj* bytes, int32_t off, int32_t len) {
    rt_String_init_BIICs(self, bytes, off, len, mcj_charset_utf8());
}
void rt_String_init_BCs(McjObj* self, McjObj* bytes, McjObj* cs) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    rt_String_init_BIICs(self, arr, 0, arr->length, cs);
}
void rt_String_init_BIICs(McjObj* self, McjObj* bytes, int32_t off, int32_t len, McjObj* cs) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    mcj_check_null(cs);
    if (off < 0 || len < 0 || static_cast<int64_t>(off) + len > arr->length) {
        mcj_throw_sioobe(off < 0 ? off : off + len, arr->length);
    }
    const size_t n = static_cast<size_t>(len);
    const auto* u = reinterpret_cast<const uint8_t*>(arr->elems.data() + off);
    if (cs == mcj_charset_utf8() || cs == mcj_charset_us_ascii()) {
        if (scan_ascii_prefix(u, n) == n) {
            assign_string_init_bytes_widen(s, u, n, 0u);
            return;
        }
        if (cs == mcj_charset_utf8()) {
            std::u16string u16 = decode_utf8_to_u16(reinterpret_cast<const char*>(u), n);
            assign_string_init_u16(s, u16.data(), u16.size());
            return;
        }
    } else if (cs == mcj_charset_iso8859_1()) {
        assign_string_init_bytes_widen(s, u, n, 0u);
        return;
    }
    std::string cn = uppercase_ascii(mcj_rt_internal::charset_canonical_name(cs));
    std::u16string u16 = decode_bytes_with_charset(arr->elems.data() + off, n, cn);
    assign_string_init_u16(s, u16.data(), u16.size());
}
void rt_String_init_BS(McjObj* self, McjObj* bytes, McjObj* cs_name) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    rt_String_init_BIIS(self, arr, 0, arr->length, cs_name);
}
void rt_String_init_BIIS(McjObj* self, McjObj* bytes, int32_t off, int32_t len, McjObj* cs_name) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    mcj_check_null(cs_name);
    if (off < 0 || len < 0 || static_cast<int64_t>(off) + len > arr->length) {
        mcj_throw_sioobe(off < 0 ? off : off + len, arr->length);
    }
    std::string cn = uppercase_ascii(static_cast<McjString*>(cs_name)->to_utf8());
    std::u16string u16 = decode_bytes_with_charset(arr->elems.data() + off, static_cast<size_t>(len), cn);
    assign_string_init_u16(s, u16.data(), u16.size());
}
void rt_String_init_I_arr(McjObj* self, McjObj* cps, int32_t off, int32_t count) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* arr = static_cast<McjIntArray*>(mcj_check_null(cps));
    if (off < 0 || count < 0 || static_cast<int64_t>(off) + count > arr->length) {
        mcj_throw_sioobe(off < 0 ? off : off + count, arr->length);
    }
    std::u16string tmp;
    tmp.reserve(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) {
        int32_t cp = arr->elems[static_cast<size_t>(off + i)];
        if (cp < 0 || cp > 0x10FFFF) mcj_throw_iae("Invalid code point");
        if (cp < 0x10000) {
            tmp.push_back(static_cast<char16_t>(cp));
        } else {
            uint32_t u = static_cast<uint32_t>(cp - 0x10000);
            tmp.push_back(static_cast<char16_t>(0xD800 + (u >> 10)));
            tmp.push_back(static_cast<char16_t>(0xDC00 + (u & 0x3FF)));
        }
    }
    assign_string_init_u16(s, tmp.data(), tmp.size());
}
void rt_String_init_SB(McjObj* self, McjObj* sb) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* b = static_cast<McjStringBuilder*>(mcj_check_null(sb));
    assign_string_init_u16(s, b->buf.data(), b->buf.size());
}

int32_t rt_String_length(McjObj* self) { return static_cast<McjString*>(mcj_check_null(self))->length(); }
int32_t rt_String_isEmpty(McjObj* self) { return static_cast<McjString*>(mcj_check_null(self))->data.empty() ? 1 : 0; }
int32_t rt_String_isBlank(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    for (char16_t c : s->data) {
        if (!rt_Character_isWhitespace(static_cast<uint16_t>(c))) return 0;
    }
    return 1;
}
int32_t rt_String_charAt(McjObj* self, int32_t idx) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    const uint32_t n = static_cast<uint32_t>(s->data.size());
    if (static_cast<uint32_t>(idx) >= n) [[unlikely]] {
        mcj_throw_sioobe(idx, static_cast<int32_t>(n));
    }
    return static_cast<uint16_t>(s->data.data()[static_cast<uint32_t>(idx)]);
}
int32_t rt_String_codePointAt(McjObj* self, int32_t idx) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    int32_t n = s->length();
    if (idx < 0 || idx >= n) mcj_throw_sioobe(idx, n);
    uint16_t c1 = static_cast<uint16_t>(s->data[static_cast<size_t>(idx)]);
    if (c1 >= 0xD800 && c1 <= 0xDBFF && idx + 1 < n) {
        uint16_t c2 = static_cast<uint16_t>(s->data[static_cast<size_t>(idx + 1)]);
        if (c2 >= 0xDC00 && c2 <= 0xDFFF) {
            return 0x10000 + (((int32_t(c1) - 0xD800) << 10) | (int32_t(c2) - 0xDC00));
        }
    }
    return c1;
}
int32_t rt_String_codePointBefore(McjObj* self, int32_t idx) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    int32_t n = s->length();
    int32_t i = idx - 1;
    if (i < 0 || i >= n) mcj_throw_sioobe(idx, n);
    uint16_t c2 = static_cast<uint16_t>(s->data[static_cast<size_t>(i)]);
    if (c2 >= 0xDC00 && c2 <= 0xDFFF && i > 0) {
        uint16_t c1 = static_cast<uint16_t>(s->data[static_cast<size_t>(i - 1)]);
        if (c1 >= 0xD800 && c1 <= 0xDBFF) {
            return 0x10000 + (((int32_t(c1) - 0xD800) << 10) | (int32_t(c2) - 0xDC00));
        }
    }
    return c2;
}
int32_t rt_String_codePointCount(McjObj* self, int32_t begin, int32_t end) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    int32_t n = s->length();
    if (begin < 0 || end > n || begin > end) mcj_throw_ioobe("begin/end out of range");
    int32_t count = end - begin;
    for (int32_t i = begin; i < end - 1; ++i) {
        uint16_t c1 = static_cast<uint16_t>(s->data[static_cast<size_t>(i)]);
        uint16_t c2 = static_cast<uint16_t>(s->data[static_cast<size_t>(i + 1)]);
        if (c1 >= 0xD800 && c1 <= 0xDBFF && c2 >= 0xDC00 && c2 <= 0xDFFF) {
            --count;
            ++i;
        }
    }
    return count;
}
McjObj* rt_String_chars(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    int32_t n = s->length();
    auto* arr = mcj_alloc<McjIntArray>(&MCJ_CLS_ARR_I, n);
    for (int32_t i = 0; i < n; ++i) {
        arr->elems[static_cast<size_t>(i)] = static_cast<int32_t>(static_cast<uint16_t>(s->data[static_cast<size_t>(i)]));
    }
    McjGcKeep _ka(arr);
    return rt_IntStream_of_arr(arr);
}
int32_t rt_String_offsetByCodePoints(McjObj* self, int32_t idx, int32_t offset) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    int32_t n = s->length();
    if (idx < 0 || idx > n) mcj_throw_ioobe();
    int32_t x = idx;
    if (offset >= 0) {
        for (int32_t i = 0; i < offset; ++i) {
            if (x >= n) mcj_throw_ioobe();
            uint16_t c1 = static_cast<uint16_t>(s->data[static_cast<size_t>(x++)]);
            if (c1 >= 0xD800 && c1 <= 0xDBFF && x < n) {
                uint16_t c2 = static_cast<uint16_t>(s->data[static_cast<size_t>(x)]);
                if (c2 >= 0xDC00 && c2 <= 0xDFFF) ++x;
            }
        }
    } else {
        for (int32_t i = offset; i < 0; ++i) {
            if (x <= 0) mcj_throw_ioobe();
            uint16_t c2 = static_cast<uint16_t>(s->data[static_cast<size_t>(--x)]);
            if (c2 >= 0xDC00 && c2 <= 0xDFFF && x > 0) {
                uint16_t c1 = static_cast<uint16_t>(s->data[static_cast<size_t>(x - 1)]);
                if (c1 >= 0xD800 && c1 <= 0xDBFF) --x;
            }
        }
    }
    return x;
}
void rt_String_getChars(McjObj* self, int32_t src_begin, int32_t src_end, McjObj* dst, int32_t dst_begin) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(dst));
    int32_t n = s->length();
    if (src_begin < 0) mcj_throw_sioobe(src_begin, n);
    if (src_end > n) mcj_throw_sioobe(src_end, n);
    if (src_begin > src_end) mcj_throw_sioobe(src_end - src_begin, n);
    int32_t len = src_end - src_begin;
    if (dst_begin < 0 || static_cast<int64_t>(dst_begin) + len > arr->length) {
        mcj_throw_sioobe(dst_begin, arr->length);
    }
    for (int32_t i = 0; i < len; ++i) {
        arr->elems[static_cast<size_t>(dst_begin + i)] = static_cast<uint16_t>(s->data[static_cast<size_t>(src_begin + i)]);
    }
}
McjObj* rt_String_getBytes(McjObj* self) {
    return rt_String_getBytes_Cs(self, mcj_charset_utf8());
}
McjObj* rt_String_getBytes_Cs(McjObj* self, McjObj* cs) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    mcj_check_null(cs);
    std::string cn = uppercase_ascii(mcj_rt_internal::charset_canonical_name(cs));
    auto bytes = encode_u16_with_charset(s->data, cn);
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(bytes.size()));
    arr->elems = std::move(bytes);
    return arr;
}
McjObj* rt_String_getBytes_S(McjObj* self, McjObj* cs_name) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    mcj_check_null(cs_name);
    std::string cn = uppercase_ascii(static_cast<McjString*>(cs_name)->to_utf8());
    auto bytes = encode_u16_with_charset(s->data, cn);
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(bytes.size()));
    arr->elems = std::move(bytes);
    return arr;
}
int32_t rt_String_equals(McjObj* self, McjObj* other) {
    return static_cast<McjString*>(mcj_check_null(self))->McjString::j_equals(other) ? 1 : 0;
}
int32_t rt_String_equalsIgnoreCase(McjObj* self, McjObj* other) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    if (!other || other->klass->cls_id != MCJ_CID_STRING) return 0;
    auto* o = static_cast<McjString*>(other);
    if (s->data.size() != o->data.size()) return 0;
    for (size_t i = 0; i < s->data.size(); ++i) {
        uint32_t c1 = static_cast<uint16_t>(s->data[i]);
        uint32_t c2 = static_cast<uint16_t>(o->data[i]);
        if (c1 == c2) continue;
        uint32_t u1 = unicode_to_upper(c1);
        uint32_t u2 = unicode_to_upper(c2);
        if (u1 == u2) continue;
        if (unicode_to_lower(u1) == unicode_to_lower(u2)) continue;
        return 0;
    }
    return 1;
}
int32_t rt_String_contentEquals(McjObj* self, McjObj* cs) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    mcj_check_null(cs);
    return s->data == obj_to_u16(cs) ? 1 : 0;
}
int32_t rt_String_compareTo(McjObj* self, McjObj* other) {
    return static_cast<McjString*>(mcj_check_null(self))->McjString::j_compareTo(other);
}
int32_t rt_String_compareToIgnoreCase(McjObj* self, McjObj* other) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* o = static_cast<McjString*>(mcj_check_null(other));
    size_t lim = std::min(s->data.size(), o->data.size());
    for (size_t i = 0; i < lim; ++i) {
        uint32_t c1 = static_cast<uint16_t>(s->data[i]);
        uint32_t c2 = static_cast<uint16_t>(o->data[i]);
        if (c1 != c2) {
            c1 = unicode_to_upper(c1);
            c2 = unicode_to_upper(c2);
            if (c1 != c2) {
                c1 = unicode_to_lower(c1);
                c2 = unicode_to_lower(c2);
                if (c1 != c2) return static_cast<int32_t>(c1) - static_cast<int32_t>(c2);
            }
        }
    }
    return static_cast<int32_t>(s->data.size()) - static_cast<int32_t>(o->data.size());
}
int32_t rt_String_regionMatches(McjObj* self, int32_t toff, McjObj* other, int32_t ooff, int32_t len) {
    return rt_String_regionMatches_ic(self, 0, toff, other, ooff, len);
}
int32_t rt_String_regionMatches_ic(McjObj* self, int32_t ic, int32_t toff, McjObj* other, int32_t ooff, int32_t len) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* o = static_cast<McjString*>(mcj_check_null(other));
    if (toff < 0 || ooff < 0 || static_cast<int64_t>(toff) + len > s->length() ||
        static_cast<int64_t>(ooff) + len > o->length()) return 0;
    for (int32_t i = 0; i < len; ++i) {
        uint32_t c1 = static_cast<uint16_t>(s->data[static_cast<size_t>(toff + i)]);
        uint32_t c2 = static_cast<uint16_t>(o->data[static_cast<size_t>(ooff + i)]);
        if (c1 == c2) continue;
        if (!ic) return 0;
        if (unicode_to_upper(c1) != unicode_to_upper(c2) &&
            unicode_to_lower(c1) != unicode_to_lower(c2)) return 0;
    }
    return 1;
}
int32_t rt_String_startsWith(McjObj* self, McjObj* prefix) { return rt_String_startsWith_I(self, prefix, 0); }
int32_t rt_String_startsWith_I(McjObj* self, McjObj* prefix, int32_t toff) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* p = static_cast<McjString*>(mcj_check_null(prefix));
    if (toff < 0 || static_cast<int64_t>(toff) + p->length() > s->length()) return 0;
    return s->data.compare(static_cast<size_t>(toff), p->data.size(), p->data) == 0 ? 1 : 0;
}
int32_t rt_String_endsWith(McjObj* self, McjObj* suffix) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* suf = static_cast<McjString*>(mcj_check_null(suffix));
    if (suf->data.size() > s->data.size()) return 0;
    return s->data.compare(s->data.size() - suf->data.size(), suf->data.size(), suf->data) == 0 ? 1 : 0;
}
int32_t rt_String_hashCode(McjObj* self) {
    return static_cast<McjString*>(mcj_check_null(self))->McjString::j_hashCode();
}

int32_t rt_String_indexOf_I(McjObj* self, int32_t ch) { return rt_String_indexOf_II(self, ch, 0); }
int32_t rt_String_indexOf_II(McjObj* self, int32_t ch, int32_t from) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    int32_t n = s->length();
    if (from < 0) from = 0;
    if (from >= n) return -1;
    if (ch < 0) return -1;
    if (ch < 0x10000) {
        size_t pos = s->data.find(static_cast<char16_t>(ch), static_cast<size_t>(from));
        return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
    }
    if (ch <= 0x10FFFF) {
        uint32_t u = static_cast<uint32_t>(ch - 0x10000);
        char16_t pair[2] = { static_cast<char16_t>(0xD800 + (u >> 10)), static_cast<char16_t>(0xDC00 + (u & 0x3FF)) };
        size_t pos = s->data.find(pair, static_cast<size_t>(from), 2);
        return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
    }
    return -1;
}
int32_t rt_String_indexOf_S(McjObj* self, McjObj* str) { return rt_String_indexOf_SI(self, str, 0); }
int32_t rt_String_indexOf_SI(McjObj* self, McjObj* str, int32_t from) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* t = static_cast<McjString*>(mcj_check_null(str));
    int32_t n = s->length();
    if (from < 0) from = 0;
    if (from > n) return t->data.empty() ? n : -1;
    if (t->data.empty()) return from;
    size_t pos = s->data.find(t->data, static_cast<size_t>(from));
    return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
}
int32_t rt_String_lastIndexOf_I(McjObj* self, int32_t ch) {
    return rt_String_lastIndexOf_II(self, ch, static_cast<McjString*>(mcj_check_null(self))->length() - 1);
}
int32_t rt_String_lastIndexOf_II(McjObj* self, int32_t ch, int32_t from) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    if (from < 0 || ch < 0) return -1;
    if (ch < 0x10000) {
        size_t pos = s->data.rfind(static_cast<char16_t>(ch), static_cast<size_t>(from));
        return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
    }
    if (ch <= 0x10FFFF) {
        uint32_t u = static_cast<uint32_t>(ch - 0x10000);
        char16_t pair[2] = { static_cast<char16_t>(0xD800 + (u >> 10)), static_cast<char16_t>(0xDC00 + (u & 0x3FF)) };
        size_t pos = s->data.rfind(pair, static_cast<size_t>(from), 2);
        return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
    }
    return -1;
}
int32_t rt_String_lastIndexOf_S(McjObj* self, McjObj* str) {
    return rt_String_lastIndexOf_SI(self, str, static_cast<McjString*>(mcj_check_null(self))->length());
}
int32_t rt_String_lastIndexOf_SI(McjObj* self, McjObj* str, int32_t from) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* t = static_cast<McjString*>(mcj_check_null(str));
    if (from < 0) return -1;
    int32_t max_pos = s->length() - t->length();
    if (from > max_pos) from = max_pos;
    if (from < 0) return -1;
    if (t->data.empty()) return from;
    size_t pos = s->data.rfind(t->data, static_cast<size_t>(from));
    return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
}

McjObj* rt_String_substring_I(McjObj* self, int32_t begin) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    return rt_String_substring_II(s, begin, s->length());
}
McjObj* rt_String_substring_II(McjObj* self, int32_t begin, int32_t end) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    int32_t n = s->length();
    if (begin < 0 || end > n || begin > end) {
        mcj_throw_sioobe(begin < 0 ? begin : (end > n ? end : end - begin), n);
    }
    if (begin == 0 && end == n) return s;
    if (begin == end) return empty_str_singleton();
    McjGcKeep _ks(s);
    return mcj_str_from_u16_copy(s->data.data() + static_cast<size_t>(begin), static_cast<size_t>(end - begin));
}
McjObj* rt_String_concat(McjObj* self, McjObj* str) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* o = static_cast<McjString*>(mcj_check_null(str));
    if (o->data.empty()) return s;
    if (s->data.empty()) return o;
    const size_t n1 = s->data.size();
    const size_t n2 = o->data.size();
    if (n2 > static_cast<size_t>(INT32_MAX) - n1) mcj_throw_oom("Required length exceeds implementation limit");
    McjGcKeep _ks(s), _ko(o);
    return alloc_string_fill(n1 + n2, [s, o, n1, n2](char16_t* dst) noexcept {
        std::memcpy(dst, s->data.data(), n1 * sizeof(char16_t));
        std::memcpy(dst + n1, o->data.data(), n2 * sizeof(char16_t));
    });
}
McjObj* rt_String_replace_CC(McjObj* self, int32_t old_c, int32_t new_c) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    char16_t oc = static_cast<char16_t>(old_c & 0xFFFF);
    char16_t nc = static_cast<char16_t>(new_c & 0xFFFF);
    if (oc == nc || s->data.find(oc) == McjStringStorage::npos) return s;
    const size_t n = s->data.size();
    McjGcKeep _ks(s);
    return alloc_string_fill(n, [s, n, oc, nc](char16_t* dst) noexcept {
        const char16_t* src = s->data.data();
        for (size_t i = 0; i < n; ++i) dst[i] = (src[i] == oc) ? nc : src[i];
    });
}
McjObj* rt_String_replace_CS(McjObj* self, McjObj* target, McjObj* repl) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    mcj_check_null(target);
    mcj_check_null(repl);
    std::u16string t = obj_to_u16(target);
    std::u16string r = obj_to_u16(repl);
    if (t.empty()) {
        std::u16string out;
        out += r;
        for (char16_t c : s->data) { out.push_back(c); out += r; }
        return mcj_str_from_u16_copy(out.data(), out.size());
    }
    std::u16string out;
    size_t pos = 0;
    while (true) {
        size_t f = s->data.find(t, pos);
        if (f == std::u16string::npos) {
            out.append(s->data, pos, std::string::npos);
            break;
        }
        out.append(s->data, pos, f - pos);
        out += r;
        pos = f + t.size();
    }
    return mcj_str_from_u16_copy(out.data(), out.size());
}
int32_t rt_String_matches(McjObj* self, McjObj* regex) {
    mcj_check_null(self);
    return rt_Pattern_matches(regex, self);
}
int32_t rt_String_contains(McjObj* self, McjObj* cs) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    mcj_check_null(cs);
    return s->data.find(obj_to_u16(cs)) != std::u16string::npos ? 1 : 0;
}
McjObj* rt_String_replaceFirst(McjObj* self, McjObj* regex, McjObj* repl) {
    mcj_check_null(self);
    McjObj* p = rt_Pattern_compile(regex);
    McjObj* m = rt_Pattern_matcher(p, self);
    return rt_Matcher_replaceFirst(m, repl);
}
McjObj* rt_String_replaceAll(McjObj* self, McjObj* regex, McjObj* repl) {
    mcj_check_null(self);
    McjObj* p = rt_Pattern_compile(regex);
    McjObj* m = rt_Pattern_matcher(p, self);
    return rt_Matcher_replaceAll(m, repl);
}
McjObj* rt_String_split(McjObj* self, McjObj* regex) { return rt_String_split_I(self, regex, 0); }
McjObj* rt_String_split_I(McjObj* self, McjObj* regex, int32_t limit) {
    mcj_check_null(self);
    McjObj* p = rt_Pattern_compile(regex);
    return rt_Pattern_split_I(p, self, limit);
}
McjObj* rt_String_toLowerCase(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    bool changed = false;
    for (char16_t c : s->data) {
        if (static_cast<char16_t>(unicode_to_lower(static_cast<uint16_t>(c))) != c) {
            changed = true;
            break;
        }
    }
    if (!changed) return s;
    const size_t n = s->data.size();
    McjGcKeep _ks(s);
    return alloc_string_fill(n, [s, n](char16_t* dst) noexcept {
        const char16_t* src = s->data.data();
        for (size_t i = 0; i < n; ++i) dst[i] = static_cast<char16_t>(unicode_to_lower(static_cast<uint16_t>(src[i])));
    });
}
McjObj* rt_String_toLowerCase_L(McjObj* self, McjObj* /*locale*/) { return rt_String_toLowerCase(self); }
McjObj* rt_String_toUpperCase(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    bool changed = false;
    for (char16_t c : s->data) {
        if (static_cast<char16_t>(unicode_to_upper(static_cast<uint16_t>(c))) != c) {
            changed = true;
            break;
        }
    }
    if (!changed) return s;
    const size_t n = s->data.size();
    McjGcKeep _ks(s);
    return alloc_string_fill(n, [s, n](char16_t* dst) noexcept {
        const char16_t* src = s->data.data();
        for (size_t i = 0; i < n; ++i) dst[i] = static_cast<char16_t>(unicode_to_upper(static_cast<uint16_t>(src[i])));
    });
}
McjObj* rt_String_toUpperCase_L(McjObj* self, McjObj* /*locale*/) { return rt_String_toUpperCase(self); }
McjObj* rt_String_trim(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    size_t a = 0, b = s->data.size();
    while (a < b && static_cast<uint16_t>(s->data[a]) <= 0x20) ++a;
    while (b > a && static_cast<uint16_t>(s->data[b - 1]) <= 0x20) --b;
    if (a == 0 && b == s->data.size()) return s;
    McjGcKeep _ks(s);
    return mcj_str_from_u16_copy(s->data.data() + a, b - a);
}
McjObj* rt_String_strip(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    size_t a = 0, b = s->data.size();
    while (a < b && rt_Character_isWhitespace(static_cast<uint16_t>(s->data[a]))) ++a;
    while (b > a && rt_Character_isWhitespace(static_cast<uint16_t>(s->data[b - 1]))) --b;
    if (a == 0 && b == s->data.size()) return s;
    McjGcKeep _ks(s);
    return mcj_str_from_u16_copy(s->data.data() + a, b - a);
}
McjObj* rt_String_stripLeading(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    size_t a = 0;
    while (a < s->data.size() && rt_Character_isWhitespace(static_cast<uint16_t>(s->data[a]))) ++a;
    if (a == 0) return s;
    McjGcKeep _ks(s);
    return mcj_str_from_u16_copy(s->data.data() + a, s->data.size() - a);
}
McjObj* rt_String_stripTrailing(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    size_t b = s->data.size();
    while (b > 0 && rt_Character_isWhitespace(static_cast<uint16_t>(s->data[b - 1]))) --b;
    if (b == s->data.size()) return s;
    McjGcKeep _ks(s);
    return mcj_str_from_u16_copy(s->data.data(), b);
}
McjObj* rt_String_stripIndent(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    const char16_t* p = s->data.data();
    const size_t n = s->data.size();
    if (n == 0) return self;

    const bool opt_out = (p[n - 1] == u'\n' || p[n - 1] == u'\r');
    size_t outdent = 0;
    if (!opt_out) {
        outdent = SIZE_MAX;
        size_t last_len = 0;
        bool last_blank = false;
        size_t i = 0;
        while (i < n) {
            const size_t start = i;
            while (i < n && p[i] != u'\n' && p[i] != u'\r') ++i;
            const size_t end = i;
            size_t first = start;
            while (first < end && rt_Character_isWhitespace(static_cast<uint16_t>(p[first]))) ++first;
            if (first < end) {
                const size_t lead = first - start;
                if (lead < outdent) outdent = lead;
                last_blank = false;
            } else {
                last_blank = true;
                last_len = end - start;
            }
            if (i < n) {
                if (p[i] == u'\r' && i + 1 < n && p[i + 1] == u'\n') i += 2;
                else ++i;
            }
        }
        if (last_blank && last_len < outdent) outdent = last_len;
    }

    McjGcKeep _ks(s);
    char16_t stack_buf[256];
    std::vector<char16_t> heap_buf;
    char16_t* dst = stack_buf;
    if (n > sizeof(stack_buf) / sizeof(stack_buf[0])) {
        heap_buf.resize(n);
        dst = heap_buf.data();
    }

    size_t out_len = 0;
    bool changed = false;
    bool need_nl = false;
    size_t i = 0;
    while (i < n) {
        if (need_nl) dst[out_len++] = u'\n';
        need_nl = true;
        const size_t start = i;
        while (i < n && p[i] != u'\n' && p[i] != u'\r') ++i;
        const size_t end = i;
        if (i < n) {
            if (p[i] == u'\r') {
                changed = true;
                if (i + 1 < n && p[i + 1] == u'\n') i += 2;
                else ++i;
            } else {
                ++i;
            }
        }
        size_t first = start;
        while (first < end && rt_Character_isWhitespace(static_cast<uint16_t>(p[first]))) ++first;
        if (first < end) {
            size_t last = end;
            while (last > first && rt_Character_isWhitespace(static_cast<uint16_t>(p[last - 1]))) --last;
            const size_t keep_start = start + std::min(outdent, first - start);
            if (keep_start > start || last < end) changed = true;
            const size_t len = last - keep_start;
            std::memcpy(dst + out_len, p + keep_start, len * sizeof(char16_t));
            out_len += len;
        } else if (start < end) {
            changed = true;
        }
    }
    if (opt_out) dst[out_len++] = u'\n';
    if (out_len == 0) return empty_str_singleton();
    if (!changed) return self;
    return mcj_str_from_u16_copy(dst, out_len);
}
McjObj* rt_String_repeat(McjObj* self, int32_t count) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    if (count < 0) mcj_throw_iae(("count is negative: " + std::to_string(count)).c_str());
    if (count == 0 || s->data.empty()) return mcj_str_literal("", 0);
    if (count == 1) return s;
    size_t len = s->data.size();
    if (len > static_cast<size_t>(std::numeric_limits<int32_t>::max()) / static_cast<size_t>(count)) {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
    size_t total = len * static_cast<size_t>(count);
    std::u16string out;
    try {
        out.resize(total);
    } catch (const std::bad_alloc&) {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
    std::memcpy(out.data(), s->data.data(), len * sizeof(char16_t));
    size_t copied = len;
    while (copied < total) {
        size_t chunk = std::min(copied, total - copied);
        std::memcpy(out.data() + copied, out.data(), chunk * sizeof(char16_t));
        copied += chunk;
    }
    return mcj_str_from_u16_copy(out.data(), out.size());
}
McjObj* rt_String_toCharArray(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    int32_t n = s->length();
    auto* arr = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, n);
    if (n > 0) std::memcpy(arr->elems.data(), s->data.data(), static_cast<size_t>(n) * sizeof(char16_t));
    return arr;
}
McjObj* rt_String_intern(McjObj* self) { return mcj_str_intern(static_cast<McjString*>(mcj_check_null(self))); }
McjObj* rt_String_toString(McjObj* self) { return mcj_check_null(self); }

McjObj* rt_String_join_arr(McjObj* delim, McjObj* elems) {
    mcj_check_null(delim);
    mcj_check_null(elems);
    std::u16string d = obj_to_u16(delim);
    auto* arr = static_cast<McjObjArray*>(elems);
    std::u16string out;
    for (int32_t i = 0; i < arr->length; ++i) {
        if (i > 0) out += d;
        out += obj_to_u16(arr->elems[static_cast<size_t>(i)]);
    }
    return mcj_str_from_u16_copy(out.data(), out.size());
}
McjObj* rt_String_join_iter(McjObj* delim, McjObj* iter) {
    mcj_check_null(delim);
    mcj_check_null(iter);
    std::u16string d = obj_to_u16(delim);
    McjObj* it = iter->j_iterator();
    std::u16string out;
    bool first = true;
    while (it->j_hasNext()) {
        if (!first) out += d;
        first = false;
        out += obj_to_u16(it->j_next());
    }
    return mcj_str_from_u16_copy(out.data(), out.size());
}

// java.util.IllegalFormatException & subclasses (cls_ids 641..646)
namespace {
struct McjFormatExObj : McjThrowable {
    McjString* extra_str = nullptr;
    McjObj* extra_obj = nullptr;
    int32_t extra_int = 0;
    explicit McjFormatExObj(const McjClassInfo* k) : McjThrowable(k) {}
    void mcj_trace(McjGcVisitor& v) override {
        McjThrowable::mcj_trace(v);
        if (extra_str) v.visit(extra_str);
        if (extra_obj) v.visit(extra_obj);
    }
};
} // namespace

const McjClassInfo MCJ_CLS_java_util_IllegalFormatException = {
    641, "java/util/IllegalFormatException", "java.util.IllegalFormatException",
    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_IllegalArgumentException,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjThrowable), nullptr, mcj_new_IllegalFormatException, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_MissingFormatArgumentException = {
    642, "java/util/MissingFormatArgumentException", "java.util.MissingFormatArgumentException",
    MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_IllegalFormatException,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjFormatExObj), nullptr, mcj_new_MissingFormatArgumentException, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_UnknownFormatConversionException = {
    643, "java/util/UnknownFormatConversionException", "java.util.UnknownFormatConversionException",
    MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_IllegalFormatException,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjFormatExObj), nullptr, mcj_new_UnknownFormatConversionException, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_IllegalFormatConversionException = {
    644, "java/util/IllegalFormatConversionException", "java.util.IllegalFormatConversionException",
    MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_IllegalFormatException,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjFormatExObj), nullptr, mcj_new_IllegalFormatConversionException, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_MissingFormatWidthException = {
    645, "java/util/MissingFormatWidthException", "java.util.MissingFormatWidthException",
    MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_IllegalFormatException,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjFormatExObj), nullptr, mcj_new_MissingFormatWidthException, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_IllegalFormatArgumentIndexException = {
    646, "java/util/IllegalFormatArgumentIndexException", "java.util.IllegalFormatArgumentIndexException",
    MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_IllegalFormatException,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjFormatExObj), nullptr, mcj_new_IllegalFormatArgumentIndexException, nullptr, 0, nullptr, 0, nullptr, nullptr
};

namespace {
struct FormatExClassRegistrar {
    FormatExClassRegistrar() {
        mcj_register_class(&MCJ_CLS_java_util_IllegalFormatException);
        mcj_register_class(&MCJ_CLS_java_util_MissingFormatArgumentException);
        mcj_register_class(&MCJ_CLS_java_util_UnknownFormatConversionException);
        mcj_register_class(&MCJ_CLS_java_util_IllegalFormatConversionException);
        mcj_register_class(&MCJ_CLS_java_util_MissingFormatWidthException);
        mcj_register_class(&MCJ_CLS_java_util_IllegalFormatArgumentIndexException);
    }
};
const FormatExClassRegistrar g_format_ex_class_registrar{};
} // namespace

McjObj* mcj_new_IllegalFormatException() { return mcj_alloc<McjThrowable>(&MCJ_CLS_java_util_IllegalFormatException); }
McjObj* mcj_new_MissingFormatArgumentException() { return mcj_alloc<McjFormatExObj>(&MCJ_CLS_java_util_MissingFormatArgumentException); }
McjObj* mcj_new_UnknownFormatConversionException() { return mcj_alloc<McjFormatExObj>(&MCJ_CLS_java_util_UnknownFormatConversionException); }
McjObj* mcj_new_IllegalFormatConversionException() { return mcj_alloc<McjFormatExObj>(&MCJ_CLS_java_util_IllegalFormatConversionException); }
McjObj* mcj_new_MissingFormatWidthException() { return mcj_alloc<McjFormatExObj>(&MCJ_CLS_java_util_MissingFormatWidthException); }
McjObj* mcj_new_IllegalFormatArgumentIndexException() { return mcj_alloc<McjFormatExObj>(&MCJ_CLS_java_util_IllegalFormatArgumentIndexException); }

void rt_MissingFormatArgumentException_init_S(McjObj* self, McjObj* s) {
    auto* ex = static_cast<McjFormatExObj*>(mcj_check_null(self));
    auto* ms = static_cast<McjString*>(mcj_check_null(s));
    McjGcKeep _ke(ex), _ks(ms);
    ex->extra_str = ms;
    ex->detail_message = mcj_str_from_utf8("Format specifier '" + ms->to_utf8() + "'");
}
void rt_UnknownFormatConversionException_init_S(McjObj* self, McjObj* s) {
    auto* ex = static_cast<McjFormatExObj*>(mcj_check_null(self));
    auto* ms = static_cast<McjString*>(mcj_check_null(s));
    McjGcKeep _ke(ex), _ks(ms);
    ex->extra_str = ms;
    ex->detail_message = mcj_str_from_utf8("Conversion = '" + ms->to_utf8() + "'");
}
void rt_IllegalFormatConversionException_init_CCls(McjObj* self, int32_t c, McjObj* cls_obj) {
    auto* ex = static_cast<McjFormatExObj*>(mcj_check_null(self));
    mcj_check_null(cls_obj);
    McjGcKeep _ke(ex), _kc(cls_obj);
    ex->extra_int = c;
    ex->extra_obj = cls_obj;
    McjObj* cname = rt_Class_getName(cls_obj);
    McjGcKeep _kn(cname);
    std::string msg;
    msg.push_back(static_cast<char>(c));
    msg += " != ";
    msg += cname ? static_cast<McjString*>(cname)->to_utf8() : "null";
    ex->detail_message = mcj_str_from_utf8(msg);
}
void rt_MissingFormatWidthException_init_S(McjObj* self, McjObj* s) {
    auto* ex = static_cast<McjFormatExObj*>(mcj_check_null(self));
    auto* ms = static_cast<McjString*>(mcj_check_null(s));
    ex->extra_str = ms;
    ex->detail_message = ms;
}
void rt_IllegalFormatArgumentIndexException_init_I(McjObj* self, int32_t idx) {
    auto* ex = static_cast<McjFormatExObj*>(mcj_check_null(self));
    McjGcKeep _ke(ex);
    ex->extra_int = idx;
    ex->detail_message = mcj_str_from_utf8("Illegal format argument index = " + std::to_string(idx));
}
McjObj* rt_FormatEx_getExtraStr(McjObj* self) {
    return static_cast<McjFormatExObj*>(mcj_check_null(self))->extra_str;
}
int32_t rt_FormatEx_getExtraInt(McjObj* self) {
    return static_cast<McjFormatExObj*>(mcj_check_null(self))->extra_int;
}
McjObj* rt_FormatEx_getExtraObj(McjObj* self) {
    return static_cast<McjFormatExObj*>(mcj_check_null(self))->extra_obj;
}

[[noreturn]] static void throw_missing_format_arg(const std::string& spec) {
    McjString* ms = mcj_str_from_utf8(spec);
    McjGcKeep _ks(ms);
    McjObj* ex = mcj_new_MissingFormatArgumentException();
    McjGcKeep _ke(ex);
    rt_MissingFormatArgumentException_init_S(ex, ms);
    mcj_throw(ex);
}
[[noreturn]] static void throw_unknown_format_conv(const std::string& conv) {
    McjString* ms = mcj_str_from_utf8(conv);
    McjGcKeep _ks(ms);
    McjObj* ex = mcj_new_UnknownFormatConversionException();
    McjGcKeep _ke(ex);
    rt_UnknownFormatConversionException_init_S(ex, ms);
    mcj_throw(ex);
}
[[noreturn]] static void throw_illegal_format_conv(char conv, const McjClassInfo* ci) {
    McjObj* co = mcj_get_class_obj(ci);
    McjGcKeep _kc(co);
    McjObj* ex = mcj_new_IllegalFormatConversionException();
    McjGcKeep _ke(ex);
    rt_IllegalFormatConversionException_init_CCls(ex, static_cast<unsigned char>(conv), co);
    mcj_throw(ex);
}
[[noreturn]] static void throw_missing_format_width(const std::string& spec) {
    McjString* ms = mcj_str_from_utf8(spec);
    McjGcKeep _ks(ms);
    McjObj* ex = mcj_new_MissingFormatWidthException();
    McjGcKeep _ke(ex);
    rt_MissingFormatWidthException_init_S(ex, ms);
    mcj_throw(ex);
}
[[noreturn]] static void throw_illegal_format_arg_index(int32_t idx) {
    McjObj* ex = mcj_new_IllegalFormatArgumentIndexException();
    McjGcKeep _ke(ex);
    rt_IllegalFormatArgumentIndexException_init_I(ex, idx);
    mcj_throw(ex);
}

// Java String.format implementation
McjObj* rt_String_format(McjObj* fmt_obj, McjObj* args_obj) {
    mcj_check_null(fmt_obj);
    auto* args = args_obj ? static_cast<McjObjArray*>(args_obj) : nullptr;
    McjGcKeep _kf(fmt_obj), _ka(args);
    std::string fmt = static_cast<McjString*>(fmt_obj)->to_utf8();
    int32_t nargs = args ? args->length : 0;

    std::string out;
    int32_t auto_idx = 0;
    int32_t last_idx = -1;

    for (size_t i = 0; i < fmt.size(); ) {
        if (fmt[i] != '%') {
            out.push_back(fmt[i++]);
            continue;
        }
        const size_t spec_start = i++;
        if (i >= fmt.size()) throw_unknown_format_conv("%");
        if (fmt[i] == '%') { out.push_back('%'); ++i; continue; }
        if (fmt[i] == 'n') { out.push_back('\n'); ++i; continue; }

        // Parse optional argument index N$
        bool has_explicit_idx = false;
        int32_t explicit_idx = 0;
        bool use_prev = false;
        size_t save = i;
        while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') ++i;
        if (i > save && i < fmt.size() && fmt[i] == '$') {
            has_explicit_idx = true;
            int64_t val = 0;
            for (size_t k = save; k < i; ++k) {
                val = val * 10 + (fmt[k] - '0');
                if (val > INT32_MAX) { val = INT32_MAX; break; }
            }
            explicit_idx = static_cast<int32_t>(val);
            ++i;
        } else {
            i = save;
        }

        // Parse flags
        bool fl_left = false, fl_plus = false, fl_space = false, fl_zero = false, fl_hash = false, fl_comma = false, fl_paren = false;
        while (i < fmt.size()) {
            char c = fmt[i];
            if (c == '-') fl_left = true;
            else if (c == '+') fl_plus = true;
            else if (c == ' ') fl_space = true;
            else if (c == '0') fl_zero = true;
            else if (c == '#') fl_hash = true;
            else if (c == ',') fl_comma = true;
            else if (c == '(') fl_paren = true;
            else if (c == '<') use_prev = true;
            else break;
            ++i;
        }
        (void)fl_paren;

        // Parse width
        int width = -1;
        if (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') {
            width = 0;
            while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') {
                width = width * 10 + (fmt[i++] - '0');
            }
        }
        // Parse precision
        int prec = -1;
        if (i < fmt.size() && fmt[i] == '.') {
            ++i;
            prec = 0;
            while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') {
                prec = prec * 10 + (fmt[i++] - '0');
            }
        }
        if (i >= fmt.size()) throw_unknown_format_conv(fmt.substr(spec_start + 1, 1));
        char conv = fmt[i++];
        if (conv == '%') { out.push_back('%'); continue; }
        if (conv == 'n') { out.push_back('\n'); continue; }
        if (conv == 't' || conv == 'T') {
            if (i >= fmt.size()) throw_unknown_format_conv(std::string(1, conv));
            ++i; // consume date/time conversion suffix
        } else if (!std::strchr("sSbBhHcCdoxXeEfgGaA", conv)) {
            throw_unknown_format_conv(std::string(1, conv));
        }

        const std::string spec = fmt.substr(spec_start, i - spec_start);
        if ((fl_left || fl_zero) && width < 0) throw_missing_format_width(spec);

        int32_t arg_idx = -1;
        if (use_prev) {
            if (last_idx < 0) throw_missing_format_arg(spec);
            arg_idx = last_idx;
        } else if (!has_explicit_idx) {
            arg_idx = auto_idx++;
        } else {
            if (explicit_idx <= 0) throw_illegal_format_arg_index(explicit_idx);
            arg_idx = explicit_idx - 1;
        }
        last_idx = arg_idx;
        // In Java Formatter, a null varargs array supplies null for every specifier;
        // a non-null array that is too short throws MissingFormatArgumentException.
        if (args && arg_idx >= nargs) throw_missing_format_arg(spec);
        McjObj* arg = args ? args->elems[static_cast<size_t>(arg_idx)] : nullptr;

        std::string piece;
        auto as_int64 = [](McjObj* o) -> int64_t {
            if (!o) return 0;
            if (auto* n = dynamic_cast<McjNumber*>(o)) return n->num_long_value();
            return 0;
        };
        auto as_double = [](McjObj* o) -> double {
            if (!o) return 0.0;
            if (auto* n = dynamic_cast<McjNumber*>(o)) return n->num_double_value();
            return 0.0;
        };

        switch (conv) {
            case 's':
            case 'S': {
                piece = arg ? mcj_obj_to_utf8(arg) : "null";
                if (prec >= 0 && static_cast<int>(piece.size()) > prec) piece.resize(static_cast<size_t>(prec));
                if (conv == 'S') piece = uppercase_ascii(piece);
                break;
            }
            case 'b':
            case 'B': {
                bool b = false;
                if (arg) {
                    if (arg->klass->cls_id == MCJ_CID_BOOLEAN) b = static_cast<McjBoxBool*>(arg)->value != 0;
                    else b = true;
                }
                piece = b ? "true" : "false";
                if (conv == 'B') piece = uppercase_ascii(piece);
                break;
            }
            case 'c':
            case 'C': {
                uint32_t cp = 0;
                if (!arg) { piece = "null"; break; }
                const int32_t cid = arg->klass->cls_id;
                if (cid == MCJ_CID_CHARACTER) cp = static_cast<McjBoxChar*>(arg)->value;
                else if (cid == MCJ_CID_BYTE || cid == MCJ_CID_SHORT || cid == MCJ_CID_INTEGER) {
                    cp = static_cast<uint32_t>(static_cast<McjNumber*>(arg)->num_int_value());
                } else {
                    throw_illegal_format_conv(conv, arg->klass);
                }
                if (conv == 'C') cp = unicode_to_upper(cp);
                std::u16string u;
                if (cp < 0x10000) u.push_back(static_cast<char16_t>(cp));
                else {
                    uint32_t x = cp - 0x10000;
                    u.push_back(static_cast<char16_t>(0xD800 + (x >> 10)));
                    u.push_back(static_cast<char16_t>(0xDC00 + (x & 0x3FF)));
                }
                piece = encode_u16_to_utf8(u);
                break;
            }
            case 'd': {
                if (!arg) { piece = "null"; break; }
                const int32_t cid = arg->klass->cls_id;
                if (!dynamic_cast<McjNumber*>(arg) || cid == MCJ_CID_FLOAT || cid == MCJ_CID_DOUBLE ||
                    arg->klass == &MCJ_CLS_java_math_BigDecimal) {
                    throw_illegal_format_conv(conv, arg->klass);
                }
                int64_t v = as_int64(arg);
                bool neg = v < 0;
                uint64_t uv = neg ? (0ULL - static_cast<uint64_t>(v)) : static_cast<uint64_t>(v);
                std::string digs = std::to_string(uv);
                if (fl_comma && digs.size() > 3) {
                    std::string grouped;
                    size_t rem = digs.size() % 3;
                    for (size_t k = 0; k < digs.size(); ++k) {
                        if (k > 0 && (k % 3) == rem) grouped.push_back(',');
                        grouped.push_back(digs[k]);
                    }
                    digs = std::move(grouped);
                }
                std::string sign = neg ? "-" : (fl_plus ? "+" : (fl_space ? " " : ""));
                if (fl_zero && !fl_left && width > static_cast<int>(sign.size() + digs.size())) {
                    piece = sign + std::string(static_cast<size_t>(width - int(sign.size() + digs.size())), '0') + digs;
                } else {
                    piece = sign + digs;
                }
                break;
            }
            case 'x': case 'X': case 'o': {
                if (!arg) { piece = "null"; break; }
                const int32_t cid = arg->klass->cls_id;
                if (!dynamic_cast<McjNumber*>(arg) || cid == MCJ_CID_FLOAT || cid == MCJ_CID_DOUBLE ||
                    arg->klass == &MCJ_CLS_java_math_BigDecimal) {
                    throw_illegal_format_conv(conv, arg->klass);
                }
                uint64_t uv = static_cast<uint64_t>(as_int64(arg));
                // Match Java masking for Byte/Short/Integer
                if (cid == MCJ_CID_BYTE) uv &= 0xFFULL;
                else if (cid == MCJ_CID_SHORT) uv &= 0xFFFFULL;
                else if (cid == MCJ_CID_INTEGER) uv &= 0xFFFFFFFFULL;
                char tmp[64];
                std::string cfmt = "%";
                if (fl_hash) cfmt += '#';
                cfmt += "ll";
                cfmt += conv;
                std::snprintf(tmp, sizeof(tmp), cfmt.c_str(), static_cast<unsigned long long>(uv));
                piece = tmp;
                if (fl_zero && !fl_left && width > static_cast<int>(piece.size())) {
                    size_t pfx = (fl_hash && conv != 'o' && piece.size() >= 2) ? 2 : 0;
                    piece.insert(pfx, static_cast<size_t>(width - int(piece.size())), '0');
                }
                break;
            }
            case 'h': case 'H': {
                if (!arg) { piece = (conv == 'H') ? "NULL" : "null"; break; }
                char tmp[32];
                std::snprintf(tmp, sizeof(tmp), conv == 'H' ? "%X" : "%x", static_cast<uint32_t>(arg->j_hashCode()));
                piece = tmp;
                break;
            }
            case 'f': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                if (!arg) { piece = "null"; break; }
                const int32_t cid = arg->klass->cls_id;
                if (cid != MCJ_CID_FLOAT && cid != MCJ_CID_DOUBLE && arg->klass != &MCJ_CLS_java_math_BigDecimal) {
                    throw_illegal_format_conv(conv, arg->klass);
                }
                double dv = as_double(arg);
                if (std::isnan(dv)) { piece = "NaN"; break; }
                if (std::isinf(dv)) { piece = std::signbit(dv) ? "-Infinity" : "Infinity"; break; }
                std::string cfmt = "%";
                if (fl_plus) cfmt += '+';
                else if (fl_space) cfmt += ' ';
                if (fl_hash) cfmt += '#';
                if (fl_zero && !fl_left) cfmt += '0';
                if (width >= 0 && !fl_left) cfmt += std::to_string(width);
                if (prec >= 0) { cfmt += '.'; cfmt += std::to_string(prec); }
                cfmt += conv;
                char tmp[512];
                std::snprintf(tmp, sizeof(tmp), cfmt.c_str(), dv);
                piece = tmp;
                break;
            }
            default:
                piece = arg ? mcj_obj_to_utf8(arg) : "null";
                break;
        }

        if (width > static_cast<int>(piece.size())) {
            size_t pad = static_cast<size_t>(width - static_cast<int>(piece.size()));
            if (fl_left) {
                out += piece;
                out.append(pad, ' ');
            } else {
                out.append(pad, ' ');
                out += piece;
            }
        } else {
            out += piece;
        }
    }
    return mcj_str_from_utf8(out);
}
McjObj* rt_String_format_L(McjObj* /*locale*/, McjObj* fmt, McjObj* args) { return rt_String_format(fmt, args); }
McjObj* rt_String_formatted(McjObj* self, McjObj* args) { return rt_String_format(self, args); }
McjObj* rt_String_translateEscapes(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    const char16_t* p = s->data.data();
    const size_t n = s->data.size();
    size_t first = 0;
    while (first < n && p[first] != u'\\') ++first;
    if (first == n) return self;

    McjGcKeep _ks(s);
    char16_t stack_buf[256];
    std::vector<char16_t> heap_buf;
    char16_t* dst = stack_buf;
    if (n > sizeof(stack_buf) / sizeof(stack_buf[0])) {
        heap_buf.resize(n);
        dst = heap_buf.data();
    }
    if (first > 0) std::memcpy(dst, p, first * sizeof(char16_t));
    size_t out_len = first;
    for (size_t i = first; i < n; ) {
        char16_t c = p[i++];
        if (c != u'\\') {
            dst[out_len++] = c;
            continue;
        }
        if (i >= n) mcj_throw_iae("Escape sequence at end of string");
        char16_t ch = p[i++];
        switch (ch) {
            case u'b':  dst[out_len++] = u'\b'; break;
            case u'f':  dst[out_len++] = u'\f'; break;
            case u'n':  dst[out_len++] = u'\n'; break;
            case u'r':  dst[out_len++] = u'\r'; break;
            case u's':  dst[out_len++] = u' ';  break;
            case u't':  dst[out_len++] = u'\t'; break;
            case u'\'': dst[out_len++] = u'\''; break;
            case u'"':  dst[out_len++] = u'"';  break;
            case u'\\': dst[out_len++] = u'\\'; break;
            case u'0': case u'1': case u'2': case u'3':
            case u'4': case u'5': case u'6': case u'7': {
                int code = static_cast<int>(ch - u'0');
                if (i < n && p[i] >= u'0' && p[i] <= u'7') {
                    code = (code << 3) | static_cast<int>(p[i++] - u'0');
                    if (ch <= u'3' && i < n && p[i] >= u'0' && p[i] <= u'7') {
                        code = (code << 3) | static_cast<int>(p[i++] - u'0');
                    }
                }
                dst[out_len++] = static_cast<char16_t>(code);
                break;
            }
            case u'\n':
                break;
            case u'\r':
                if (i < n && p[i] == u'\n') ++i;
                break;
            default:
                mcj_throw_iae("Invalid escape sequence");
        }
    }
    if (out_len == 0) return empty_str_singleton();
    return mcj_str_from_u16_copy(dst, out_len);
}

McjObj* rt_String_valueOf_Obj(McjObj* o) { return mcj_val_str_r(o); }
McjObj* rt_String_valueOf_C_arr(McjObj* arr) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    return rt_String_valueOf_C_arr_II(a, 0, a->length);
}
McjObj* rt_String_valueOf_C_arr_II(McjObj* arr, int32_t off, int32_t count) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    if (off < 0 || count < 0 || static_cast<int64_t>(off) + count > a->length) {
        mcj_throw_sioobe(off < 0 ? off : off + count, a->length);
    }
    if (count == 0) return empty_str_singleton();
    McjGcKeep _ka(a);
    return mcj_str_from_u16_copy(reinterpret_cast<const char16_t*>(a->elems.data() + off), static_cast<size_t>(count));
}
McjObj* rt_String_valueOf_Z(int32_t v) { return mcj_val_str_z(v); }
McjObj* rt_String_valueOf_C(int32_t v) { return mcj_val_str_c(v); }
McjObj* rt_String_valueOf_I(int32_t v) { return mcj_val_str_i(v); }
McjObj* rt_String_valueOf_J(int64_t v) { return mcj_val_str_j(v); }
McjObj* rt_String_valueOf_F(float v) { return mcj_val_str_f(v); }
McjObj* rt_String_valueOf_D(double v) { return mcj_val_str_d(v); }

// ===========================================================================
// 3. StringBuilder / StringBuffer / CharSequence
// ===========================================================================
void McjSbBuf::reserve_slow(size_t min_cap) {
    if (min_cap > static_cast<size_t>(INT32_MAX)) {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
    const size_t cur_cap = capacity();
    size_t target = (cur_cap < 32u) ? 64u : (cur_cap * 2u);
    if (target < min_cap) target = min_cap;
    if (target > static_cast<size_t>(INT32_MAX)) target = static_cast<size_t>(INT32_MAX);
#if MCJ_GC_MODE == 0
    auto* np = static_cast<char16_t*>(mcj_tlab_alloc(target * sizeof(char16_t), 8u));
    if (len_ > 0u) std::memcpy(np, data(), static_cast<size_t>(len_) * sizeof(char16_t));
    heap_.backing = nullptr;
    heap_.ptr = np;
    heap_.cap = static_cast<uint32_t>(target);
    is_heap_ = true;
#else
    McjObj* owner = reinterpret_cast<McjObj*>(reinterpret_cast<uint8_t*>(this) - sizeof(McjObj));
    McjObj* old_backing = is_heap_ ? heap_.backing : nullptr;
    McjGcKeep _ko(owner), _kb(old_backing);
    auto* arr = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, static_cast<int32_t>(target));
    auto* np = reinterpret_cast<char16_t*>(arr->elems.data());
    if (len_ > 0u) std::memcpy(np, data(), static_cast<size_t>(len_) * sizeof(char16_t));
    {
        McjGcDeferGuard _gd;
        heap_.backing = arr;
        heap_.ptr = np;
        heap_.cap = static_cast<uint32_t>(target);
        is_heap_ = true;
    }
#endif
}

void McjSbBuf::shrink_to_fit() {
    if (!is_heap_) return;
    if (len_ <= kInlineCap) {
        char16_t tmp[kInlineCap];
        if (len_ > 0u) std::memcpy(tmp, heap_.ptr, static_cast<size_t>(len_) * sizeof(char16_t));
#if MCJ_GC_MODE != 0
        McjGcDeferGuard _gd;
#endif
        is_heap_ = false;
        if (len_ > 0u) std::memcpy(inl_, tmp, static_cast<size_t>(len_) * sizeof(char16_t));
        else inl_[0] = u'\0';
        return;
    }
    if (len_ == heap_.cap) return;
#if MCJ_GC_MODE == 0
    auto* np = static_cast<char16_t*>(mcj_tlab_alloc(static_cast<size_t>(len_) * sizeof(char16_t), 8u));
    std::memcpy(np, heap_.ptr, static_cast<size_t>(len_) * sizeof(char16_t));
    heap_.backing = nullptr;
    heap_.ptr = np;
    heap_.cap = len_;
#else
    McjObj* owner = reinterpret_cast<McjObj*>(reinterpret_cast<uint8_t*>(this) - sizeof(McjObj));
    McjObj* old_backing = heap_.backing;
    McjGcKeep _ko(owner), _kb(old_backing);
    auto* arr = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, static_cast<int32_t>(len_));
    auto* np = reinterpret_cast<char16_t*>(arr->elems.data());
    std::memcpy(np, heap_.ptr, static_cast<size_t>(len_) * sizeof(char16_t));
    {
        McjGcDeferGuard _gd;
        heap_.backing = arr;
        heap_.ptr = np;
        heap_.cap = len_;
    }
#endif
}

McjString* McjStringBuilder::j_toString() {
    if (buf.empty()) return empty_str_singleton();
    McjGcKeep _kself(this);
    return mcj_str_from_u16_copy(buf.data(), buf.size());
}
uint16_t McjStringBuilder::j_charSequenceCharAt(int32_t idx) {
    if (idx < 0 || static_cast<size_t>(idx) >= buf.size()) {
        mcj_throw_sioobe(idx, static_cast<int32_t>(buf.size()));
    }
    return static_cast<uint16_t>(buf[static_cast<size_t>(idx)]);
}
void McjStringBuilder::mcj_trace(McjGcVisitor& v) {
    if (buf.is_heap_ && buf.heap_.backing) v.visit(buf.heap_.backing);
}

static inline void sync_sb_dtor(McjStringBuilder*) noexcept {}

static inline void sb_reserve_grow(McjStringBuilder* sb, size_t extra) {
    const size_t cur = sb->buf.size();
    if (cur > static_cast<size_t>(INT32_MAX) || extra > static_cast<size_t>(INT32_MAX) - cur) {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
    sb->buf.reserve(cur + extra);
}

static inline void sb_sync_dtor_if_grown(McjStringBuilder*, bool) noexcept {}

void rt_SB_init(McjObj* self) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    sb->buf.clear();
    sync_sb_dtor(sb);
}
void rt_SB_init_I(McjObj* self, int32_t cap) {
    if (cap < 0) mcj_throw_neg_array_size(cap);
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    sb->buf.reserve(static_cast<size_t>(cap));
    sync_sb_dtor(sb);
}
void rt_SB_init_S(McjObj* self, McjObj* str) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    auto* s = static_cast<McjString*>(mcj_check_null(str));
    McjGcKeep _ks(s);
    sb->buf.assign(s->data.data(), s->data.size());
}
void rt_SB_init_CS(McjObj* self, McjObj* cs) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    mcj_check_null(cs);
    McjGcKeep _ksb(sb);
    std::u16string u = obj_to_u16(cs);
    sb->buf.assign(u.data(), u.size());
}
int32_t rt_SB_length(McjObj* self) { return static_cast<int32_t>(static_cast<McjStringBuilder*>(mcj_check_null(self))->buf.size()); }
int32_t rt_SB_isEmpty(McjObj* self) { return static_cast<McjStringBuilder*>(mcj_check_null(self))->buf.empty() ? 1 : 0; }
int32_t rt_SB_capacity(McjObj* self) { return static_cast<int32_t>(static_cast<McjStringBuilder*>(mcj_check_null(self))->buf.capacity()); }
void rt_SB_ensureCapacity(McjObj* self, int32_t min_cap) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (min_cap > 0) {
        sb->buf.reserve(static_cast<size_t>(min_cap));
        sync_sb_dtor(sb);
    }
}
void rt_SB_setLength(McjObj* self, int32_t new_len) {
    if (new_len < 0) mcj_throw_sioobe(new_len, rt_SB_length(self));
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    sb->buf.resize(static_cast<size_t>(new_len), u'\0');
    sync_sb_dtor(sb);
}
int32_t rt_SB_charAt(McjObj* self, int32_t idx) {
    return static_cast<McjStringBuilder*>(mcj_check_null(self))->McjStringBuilder::j_charSequenceCharAt(idx);
}
void rt_SB_setCharAt(McjObj* self, int32_t idx, int32_t ch) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (idx < 0 || static_cast<size_t>(idx) >= sb->buf.size()) mcj_throw_sioobe(idx, static_cast<int32_t>(sb->buf.size()));
    sb->buf[static_cast<size_t>(idx)] = static_cast<char16_t>(ch & 0xFFFF);
}
void rt_SB_getChars(McjObj* self, int32_t sb_begin, int32_t sb_end, McjObj* dst, int32_t dst_begin) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(dst));
    int32_t n = static_cast<int32_t>(sb->buf.size());
    if (sb_begin < 0 || sb_end > n || sb_begin > sb_end) mcj_throw_sioobe(sb_begin, n);
    int32_t len = sb_end - sb_begin;
    if (dst_begin < 0 || static_cast<int64_t>(dst_begin) + len > arr->length) mcj_throw_ioobe();
    for (int32_t i = 0; i < len; ++i) arr->elems[static_cast<size_t>(dst_begin + i)] = static_cast<uint16_t>(sb->buf[static_cast<size_t>(sb_begin + i)]);
}
McjObj* rt_SB_append_Obj(McjObj* self, McjObj* o) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    McjGcKeep _ksb(sb);
    McjString* ms = mcj_val_str_r(o);
    McjGcKeep _kms(ms);
    sb->buf.append(ms->data.data(), ms->data.size());
    return sb;
}
McjObj* rt_SB_append_S(McjObj* self, McjObj* s) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    const char16_t* ptr = s ? static_cast<McjString*>(s)->data.data() : u"null";
    const size_t extra = s ? static_cast<McjString*>(s)->data.size() : 4u;
    sb_reserve_grow(sb, extra);
    sb->buf.append(ptr, extra);
    return sb;
}
McjObj* rt_SB_append_CS(McjObj* self, McjObj* cs) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (!cs) return rt_SB_append_S(self, nullptr);
    if (cs->klass->cls_id == MCJ_CID_STRING) return rt_SB_append_S(self, cs);
    McjGcKeep _ksb(sb);
    std::u16string u = (cs == self) ? std::u16string(sb->buf.data(), sb->buf.size()) : obj_to_u16(cs);
    sb_reserve_grow(sb, u.size());
    sb->buf.append(u);
    return sb;
}
McjObj* rt_SB_repeat_CS_I(McjObj* self, McjObj* cs, int32_t count) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (count < 0) mcj_throw_iae("count is negative");
    if (count == 0) return sb;
    McjGcKeep _ksb(sb);
    std::u16string u = cs ? obj_to_u16(cs) : std::u16string(u"null");
    if (u.empty()) return sb;
    if (static_cast<uint64_t>(u.size()) * static_cast<uint64_t>(count) > static_cast<uint64_t>(INT32_MAX - sb->buf.size())) {
        mcj_throw_oom("Required length exceeds implementation limit");
    }
    sb->buf.reserve(sb->buf.size() + u.size() * static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) sb->buf.append(u.data(), u.size());
    return sb;
}
McjObj* rt_SB_repeat_II(McjObj* self, int32_t cp, int32_t count) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (count < 0) mcj_throw_iae("count is negative");
    if (cp < 0 || cp > 0x10FFFF) mcj_throw_iae("Not a valid Unicode code point");
    if (count == 0) return sb;
    if (cp < 0x10000) {
        sb->buf.append(static_cast<size_t>(count), static_cast<char16_t>(cp));
    } else {
        uint32_t u = static_cast<uint32_t>(cp - 0x10000);
        char16_t hi = static_cast<char16_t>(0xD800u + (u >> 10));
        char16_t lo = static_cast<char16_t>(0xDC00u + (u & 0x3FFu));
        sb->buf.reserve(sb->buf.size() + static_cast<size_t>(count) * 2);
        for (int32_t i = 0; i < count; ++i) { sb->buf.push_back(hi); sb->buf.push_back(lo); }
    }
    sync_sb_dtor(sb);
    return sb;
}
McjObj* rt_SB_append_CS_II(McjObj* self, McjObj* cs, int32_t start, int32_t end) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    std::u16string u = obj_to_u16(cs);
    int32_t n = static_cast<int32_t>(u.size());
    if (start < 0 || end > n || start > end) mcj_throw_ioobe();
    sb->buf.append(u, static_cast<size_t>(start), static_cast<size_t>(end - start));
    sync_sb_dtor(sb);
    return sb;
}
McjObj* rt_SB_append_C_arr(McjObj* self, McjObj* arr) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    return rt_SB_append_C_arr_II(self, a, 0, a->length);
}
McjObj* rt_SB_append_C_arr_II(McjObj* self, McjObj* arr, int32_t off, int32_t len) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    if (off < 0 || len < 0 || static_cast<int64_t>(off) + len > a->length) mcj_throw_ioobe();
    if (len == 0) return sb;
    McjGcKeep _ka(a);
    const size_t n = static_cast<size_t>(len);
    const size_t cur = sb->buf.size();
    sb_reserve_grow(sb, n);
    sb->buf.resize(cur + n);
    std::memcpy(sb->buf.data() + cur, a->elems.data() + static_cast<size_t>(off), n * sizeof(char16_t));
    return sb;
}
McjObj* rt_SB_append_Z(McjObj* self, int32_t v) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    const char16_t* ptr = v ? u"true" : u"false";
    const size_t extra = v ? 4u : 5u;
    const bool was_heap = sb->gc_needs_dtor();
    sb_reserve_grow(sb, extra);
    sb->buf.append(ptr, extra);
    sb_sync_dtor_if_grown(sb, was_heap);
    return sb;
}
McjObj* rt_SB_append_C(McjObj* self, int32_t v) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    const bool was_heap = sb->gc_needs_dtor();
    sb_reserve_grow(sb, 1u);
    sb->buf.push_back(static_cast<char16_t>(v & 0xFFFF));
    sb_sync_dtor_if_grown(sb, was_heap);
    return sb;
}
McjObj* rt_SB_append_I(McjObj* self, int32_t v) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    char tmp[16];
    auto [end, ec] = std::to_chars(tmp, tmp + sizeof(tmp), v);
    (void)ec;
    const size_t n = static_cast<size_t>(end - tmp);
    const bool was_heap = sb->gc_needs_dtor();
    const size_t cur = sb->buf.size();
    sb_reserve_grow(sb, n);
    sb->buf.resize(cur + n);
    widen_ascii(sb->buf.data() + cur, reinterpret_cast<const uint8_t*>(tmp), n);
    sb_sync_dtor_if_grown(sb, was_heap);
    return sb;
}
McjObj* rt_SB_append_J(McjObj* self, int64_t v) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    char tmp[24];
    auto [end, ec] = std::to_chars(tmp, tmp + sizeof(tmp), v);
    (void)ec;
    const size_t n = static_cast<size_t>(end - tmp);
    const bool was_heap = sb->gc_needs_dtor();
    const size_t cur = sb->buf.size();
    sb_reserve_grow(sb, n);
    sb->buf.resize(cur + n);
    widen_ascii(sb->buf.data() + cur, reinterpret_cast<const uint8_t*>(tmp), n);
    sb_sync_dtor_if_grown(sb, was_heap);
    return sb;
}
McjObj* rt_SB_append_F(McjObj* self, float v) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    McjGcKeep _ksb(sb);
    McjString* ms = mcj_val_str_f(v);
    McjGcKeep _kms(ms);
    sb->buf.append(ms->data.data(), ms->data.size());
    return sb;
}
McjObj* rt_SB_append_D(McjObj* self, double v) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    McjGcKeep _ksb(sb);
    McjString* ms = mcj_val_str_d(v);
    McjGcKeep _kms(ms);
    sb->buf.append(ms->data.data(), ms->data.size());
    return sb;
}
McjObj* rt_SB_appendCodePoint(McjObj* self, int32_t cp) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (cp < 0 || cp > 0x10FFFF) mcj_throw_iae("Invalid code point");
    const bool was_heap = sb->gc_needs_dtor();
    if (cp < 0x10000) {
        sb_reserve_grow(sb, 1u);
        sb->buf.push_back(static_cast<char16_t>(cp));
    } else {
        uint32_t u = static_cast<uint32_t>(cp - 0x10000);
        sb_reserve_grow(sb, 2u);
        sb->buf.push_back(static_cast<char16_t>(0xD800 + (u >> 10)));
        sb->buf.push_back(static_cast<char16_t>(0xDC00 + (u & 0x3FF)));
    }
    sb_sync_dtor_if_grown(sb, was_heap);
    return sb;
}
McjObj* rt_SB_delete(McjObj* self, int32_t start, int32_t end) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    int32_t n = static_cast<int32_t>(sb->buf.size());
    if (end > n) end = n;
    if (start < 0 || start > end) mcj_throw_sioobe_range(start, end, n);
    sb->buf.erase(static_cast<size_t>(start), static_cast<size_t>(end - start));
    return sb;
}
McjObj* rt_SB_deleteCharAt(McjObj* self, int32_t idx) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (idx < 0 || static_cast<size_t>(idx) >= sb->buf.size()) mcj_throw_sioobe(idx, static_cast<int32_t>(sb->buf.size()));
    sb->buf.erase(static_cast<size_t>(idx), 1);
    return sb;
}
McjObj* rt_SB_replace(McjObj* self, int32_t start, int32_t end, McjObj* s) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    int32_t n = static_cast<int32_t>(sb->buf.size());
    if (end > n) end = n;
    if (start < 0 || start > end) mcj_throw_sioobe_range(start, end, n);
    McjGcKeep _ks(str);
    sb->buf.replace(static_cast<size_t>(start), static_cast<size_t>(end - start), str->data.data(), str->data.size());
    return sb;
}
static McjObj* sb_insert_u16(McjObj* self, int32_t off, const std::u16string& u) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (off < 0 || static_cast<size_t>(off) > sb->buf.size()) mcj_throw_sioobe(off, static_cast<int32_t>(sb->buf.size()));
    sb->buf.insert(static_cast<size_t>(off), u);
    sync_sb_dtor(sb);
    return sb;
}
McjObj* rt_SB_insert_I_Obj(McjObj* self, int32_t off, McjObj* o) { McjGcKeep _ks(self); return sb_insert_u16(self, off, mcj_val_str_r(o)->data); }
McjObj* rt_SB_insert_I_S(McjObj* self, int32_t off, McjObj* s) { McjGcKeep _ks(self); return sb_insert_u16(self, off, s ? std::u16string(static_cast<McjString*>(s)->data) : std::u16string(u"null")); }
McjObj* rt_SB_insert_I_C(McjObj* self, int32_t off, int32_t c) { return sb_insert_u16(self, off, std::u16string(1, static_cast<char16_t>(c & 0xFFFF))); }
McjObj* rt_SB_insert_I_I(McjObj* self, int32_t off, int32_t v) { McjGcKeep _ks(self); return sb_insert_u16(self, off, mcj_val_str_i(v)->data); }
McjObj* rt_SB_insert_I_J(McjObj* self, int32_t off, int64_t v) { McjGcKeep _ks(self); return sb_insert_u16(self, off, mcj_val_str_j(v)->data); }
McjObj* rt_SB_insert_I_Z(McjObj* self, int32_t off, int32_t v) { return sb_insert_u16(self, off, v ? u"true" : u"false"); }
McjObj* rt_SB_insert_I_F(McjObj* self, int32_t off, float v) { McjGcKeep _ks(self); return sb_insert_u16(self, off, mcj_val_str_f(v)->data); }
McjObj* rt_SB_insert_I_D(McjObj* self, int32_t off, double v) { McjGcKeep _ks(self); return sb_insert_u16(self, off, mcj_val_str_d(v)->data); }
McjObj* rt_SB_insert_I_C_arr(McjObj* self, int32_t off, McjObj* arr) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    std::u16string u(static_cast<size_t>(a->length), u'\0');
    for (int32_t i = 0; i < a->length; ++i) u[static_cast<size_t>(i)] = static_cast<char16_t>(a->elems[static_cast<size_t>(i)]);
    return sb_insert_u16(self, off, u);
}
McjObj* rt_SB_insert_I_C_arr_II(McjObj* self, int32_t index, McjObj* arr, int32_t off, int32_t len) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    if (index < 0 || static_cast<size_t>(index) > sb->buf.size()) {
        mcj_throw_sioobe(index, static_cast<int32_t>(sb->buf.size()));
    }
    if (off < 0 || len < 0 || off > a->length - len) {
        mcj_throw_sioobe(off < 0 ? off : len, a->length);
    }
    std::u16string u(static_cast<size_t>(len), u'\0');
    for (int32_t i = 0; i < len; ++i) {
        u[static_cast<size_t>(i)] = static_cast<char16_t>(a->elems[static_cast<size_t>(off + i)]);
    }
    sb->buf.insert(static_cast<size_t>(index), u);
    sync_sb_dtor(sb);
    return sb;
}
McjObj* rt_SB_insert_I_CS_II(McjObj* self, int32_t dst_off, McjObj* cs, int32_t start, int32_t end) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    if (dst_off < 0 || static_cast<size_t>(dst_off) > sb->buf.size()) {
        mcj_throw_ioobe();
    }
    McjGcKeep _ksb(sb);
    std::u16string u = !cs ? std::u16string(u"null") : ((cs == self) ? std::u16string(sb->buf.data(), sb->buf.size()) : obj_to_u16(cs));
    int32_t n = static_cast<int32_t>(u.size());
    if (start < 0 || end < 0 || start > end || end > n) {
        mcj_throw_ioobe();
    }
    if (static_cast<size_t>(dst_off) > sb->buf.size()) {
        mcj_throw_ioobe();
    }
    sb->buf.insert(static_cast<size_t>(dst_off), u, static_cast<size_t>(start), static_cast<size_t>(end - start));
    sync_sb_dtor(sb);
    return sb;
}
int32_t rt_SB_indexOf_S(McjObj* self, McjObj* s) { return rt_SB_indexOf_SI(self, s, 0); }
int32_t rt_SB_indexOf_SI(McjObj* self, McjObj* s, int32_t from) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    auto* t = static_cast<McjString*>(mcj_check_null(s));
    if (from < 0) from = 0;
    size_t pos = sb->buf.find(t->data, static_cast<size_t>(from));
    return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
}
int32_t rt_SB_lastIndexOf_S(McjObj* self, McjObj* s) {
    return rt_SB_lastIndexOf_SI(self, s, rt_SB_length(self));
}
int32_t rt_SB_lastIndexOf_SI(McjObj* self, McjObj* s, int32_t from) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    auto* t = static_cast<McjString*>(mcj_check_null(s));
    if (from < 0) return -1;
    size_t pos = sb->buf.rfind(t->data, static_cast<size_t>(from));
    return pos == std::u16string::npos ? -1 : static_cast<int32_t>(pos);
}
McjObj* rt_SB_reverse(McjObj* self) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    std::reverse(sb->buf.begin(), sb->buf.end());
    // Preserve UTF-16 surrogate pairs (Java spec AbstractStringBuilder.reverse)
    for (size_t i = 0; i + 1 < sb->buf.size(); ++i) {
        uint16_t c1 = static_cast<uint16_t>(sb->buf[i]);
        uint16_t c2 = static_cast<uint16_t>(sb->buf[i + 1]);
        if (c1 >= 0xDC00 && c1 <= 0xDFFF && c2 >= 0xD800 && c2 <= 0xDBFF) {
            std::swap(sb->buf[i], sb->buf[i + 1]);
            ++i;
        }
    }
    return sb;
}
McjObj* rt_SB_substring_I(McjObj* self, int32_t start) {
    return rt_SB_substring_II(self, start, rt_SB_length(self));
}
McjObj* rt_SB_substring_II(McjObj* self, int32_t start, int32_t end) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    int32_t n = static_cast<int32_t>(sb->buf.size());
    if (start < 0 || end > n || start > end) mcj_throw_sioobe(start < 0 ? start : end, n);
    if (start == end) return empty_str_singleton();
    McjGcKeep _ksb(sb);
    return mcj_str_from_u16_copy(sb->buf.data() + static_cast<size_t>(start), static_cast<size_t>(end - start));
}
McjObj* rt_SB_toString(McjObj* self) {
    return static_cast<McjStringBuilder*>(mcj_check_null(self))->McjStringBuilder::j_toString();
}

int32_t rt_CharSequence_length(McjObj* self) { return mcj_check_null(self)->j_charSequenceLength(); }
int32_t rt_CharSequence_charAt(McjObj* self, int32_t idx) { return mcj_check_null(self)->j_charSequenceCharAt(idx); }
McjObj* rt_CharSequence_subSequence(McjObj* self, int32_t start, int32_t end) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_STRING) return rt_String_substring_II(self, start, end);
    std::u16string u = obj_to_u16(self);
    int32_t n = static_cast<int32_t>(u.size());
    if (start < 0 || end > n || start > end) mcj_throw_ioobe();
    return mcj_str_from_u16_copy(u.data() + static_cast<size_t>(start), static_cast<size_t>(end - start));
}
McjObj* rt_CharSequence_toString(McjObj* self) { return mcj_check_null(self)->j_toString(); }

// ===========================================================================
// 4. Primitives, Boxing, Number & Character
// ===========================================================================
void rt_Number_init(McjObj* self) { mcj_check_null(self); }
int32_t rt_Number_intValue(McjObj* self) { return static_cast<McjNumber*>(mcj_check_null(self))->num_int_value(); }
int64_t rt_Number_longValue(McjObj* self) { return static_cast<McjNumber*>(mcj_check_null(self))->num_long_value(); }
float rt_Number_floatValue(McjObj* self) { return static_cast<McjNumber*>(mcj_check_null(self))->num_float_value(); }
double rt_Number_doubleValue(McjObj* self) { return static_cast<McjNumber*>(mcj_check_null(self))->num_double_value(); }
int32_t rt_Number_byteValue(McjObj* self) { return static_cast<int8_t>(rt_Number_intValue(self)); }
int32_t rt_Number_shortValue(McjObj* self) { return static_cast<int16_t>(rt_Number_intValue(self)); }

// Boolean
McjObj* mcj_bool_true() { static McjBoxBool t(1); return &t; }
McjObj* mcj_bool_false() { static McjBoxBool f(0); return &f; }
McjObj* mcj_new_Boolean() { return mcj_alloc<McjBoxBool>(0); }
McjString* McjBoxBool::j_toString() { return mcj_val_str_z(value); }
bool McjBoxBool::j_equals(McjObj* o) { return o && o->klass->cls_id == MCJ_CID_BOOLEAN && static_cast<McjBoxBool*>(o)->value == value; }
int32_t McjBoxBool::j_hashCode() { return value ? 1231 : 1237; }
int32_t McjBoxBool::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_BOOLEAN) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Boolean);
    return rt_Boolean_compare(value, static_cast<McjBoxBool*>(o)->value);
}
void rt_Boolean_init_Z(McjObj* self, int32_t v) { static_cast<McjBoxBool*>(mcj_check_null(self))->value = v ? 1 : 0; }
void rt_Boolean_init_S(McjObj* self, McjObj* s) { static_cast<McjBoxBool*>(mcj_check_null(self))->value = rt_Boolean_parseBoolean(s); }
McjObj* rt_Boolean_valueOf_Z(int32_t v) { return v ? mcj_bool_true() : mcj_bool_false(); }
McjObj* rt_Boolean_valueOf_S(McjObj* s) { return rt_Boolean_valueOf_Z(rt_Boolean_parseBoolean(s)); }
int32_t rt_Boolean_booleanValue(McjObj* self) { return static_cast<McjBoxBool*>(mcj_check_null(self))->value; }
int32_t rt_Boolean_parseBoolean(McjObj* s) {
    if (!s) return 0;
    return rt_String_equalsIgnoreCase(s, mcj_str_literal("true", 4));
}
McjObj* rt_Boolean_toString_Z(int32_t v) { return mcj_val_str_z(v); }
int32_t rt_Boolean_hashCode_Z(int32_t v) { return v ? 1231 : 1237; }
int32_t rt_Boolean_compare(int32_t x, int32_t y) { return (x ? 1 : 0) - (y ? 1 : 0); }
int32_t rt_Boolean_logicalAnd(int32_t a, int32_t b) { return (a && b) ? 1 : 0; }
int32_t rt_Boolean_logicalOr(int32_t a, int32_t b) { return (a || b) ? 1 : 0; }
int32_t rt_Boolean_logicalXor(int32_t a, int32_t b) { return ((a ? 1 : 0) ^ (b ? 1 : 0)); }

// Character
McjObj* mcj_new_Character() { return mcj_alloc<McjBoxChar>(0); }
McjString* McjBoxChar::j_toString() { return mcj_val_str_c(value); }
bool McjBoxChar::j_equals(McjObj* o) { return o && o->klass->cls_id == MCJ_CID_CHARACTER && static_cast<McjBoxChar*>(o)->value == value; }
int32_t McjBoxChar::j_hashCode() { return value; }
int32_t McjBoxChar::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_CHARACTER) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Character);
    return int32_t(value) - int32_t(static_cast<McjBoxChar*>(o)->value);
}
void rt_Character_init_C(McjObj* self, int32_t v) { static_cast<McjBoxChar*>(mcj_check_null(self))->value = static_cast<uint16_t>(v); }
McjObj* rt_Character_valueOf(int32_t v) {
    uint16_t c = static_cast<uint16_t>(v);
    if (c < 128) {
        static McjBoxChar* cache[128] = {};
        static std::once_flag once;
        std::call_once(once, [] {
            for (int i = 0; i < 128; ++i) {
                cache[i] = new McjBoxChar(static_cast<uint16_t>(i));
                mcj_gc_pin_object(cache[i]);
            }
        });
        return cache[c];
    }
    return mcj_alloc<McjBoxChar>(c);
}
int32_t rt_Character_charValue(McjObj* self) { return static_cast<McjBoxChar*>(mcj_check_null(self))->value; }
McjObj* rt_Character_toString_C(int32_t v) { return mcj_val_str_c(v); }
McjObj* rt_Character_toString_I(int32_t cp) {
    if (cp < 0 || cp > 0x10FFFF) mcj_throw_iae("Not a valid Unicode code point");
    std::u16string u;
    if (cp < 0x10000) u.push_back(static_cast<char16_t>(cp));
    else {
        uint32_t x = static_cast<uint32_t>(cp - 0x10000);
        u.push_back(static_cast<char16_t>(0xD800 + (x >> 10)));
        u.push_back(static_cast<char16_t>(0xDC00 + (x & 0x3FF)));
    }
    return mcj_str_from_u16_copy(u.data(), u.size());
}
int32_t rt_Character_hashCode_C(int32_t v) { return static_cast<uint16_t>(v); }
int32_t rt_Character_compare(int32_t x, int32_t y) { return int32_t(uint16_t(x)) - int32_t(uint16_t(y)); }
int32_t rt_Character_isDigit(int32_t c) { return (c >= '0' && c <= '9') ? 1 : 0; }
int32_t rt_Character_isUpperCase(int32_t c) {
    return ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xDE) ||
            (c >= 0x0391 && c <= 0x03A1) || (c >= 0x03A3 && c <= 0x03AB) || (c >= 0x0410 && c <= 0x042F)) ? 1 : 0;
}
int32_t rt_Character_isLowerCase(int32_t c) {
    return ((c >= 'a' && c <= 'z') || (c >= 0xDF && c <= 0xF6) || (c >= 0xF8 && c <= 0xFF) ||
            (c >= 0x03B1 && c <= 0x03CB) || (c >= 0x0430 && c <= 0x044F)) ? 1 : 0;
}
int32_t rt_Character_isLetter(int32_t c) {
    if (rt_Character_isUpperCase(c) || rt_Character_isLowerCase(c)) return 1;
    if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3040 && c <= 0x30FF) || (c >= 0xAC00 && c <= 0xD7AF)) return 1;
    return 0;
}
int32_t rt_Character_isLetterOrDigit(int32_t c) { return (rt_Character_isLetter(c) || rt_Character_isDigit(c)) ? 1 : 0; }
int32_t rt_Character_isSpaceChar(int32_t c) {
    return (c == 0x20 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
            c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000) ? 1 : 0;
}
int32_t rt_Character_isWhitespace(int32_t c) {
    if (c == 0xA0 || c == 0x2007 || c == 0x202F) return 0; // NBSP is NOT Java whitespace
    if (rt_Character_isSpaceChar(c)) return 1;
    return (c == '\t' || c == '\n' || c == 0x0B || c == '\f' || c == '\r' ||
            c == 0x1C || c == 0x1D || c == 0x1E || c == 0x1F) ? 1 : 0;
}
int32_t rt_Character_toUpperCase(int32_t c) { return static_cast<int32_t>(unicode_to_upper(static_cast<uint32_t>(c))); }
int32_t rt_Character_toLowerCase(int32_t c) { return static_cast<int32_t>(unicode_to_lower(static_cast<uint32_t>(c))); }
int32_t rt_Character_digit(int32_t c, int32_t radix) {
    if (radix < 2 || radix > 36) return -1;
    int32_t d = -1;
    if (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
    return (d >= 0 && d < radix) ? d : -1;
}
int32_t rt_Character_forDigit(int32_t d, int32_t radix) {
    if (d < 0 || d >= radix || radix < 2 || radix > 36) return 0;
    return d < 10 ? ('0' + d) : ('a' + d - 10);
}
int32_t rt_Character_getNumericValue(int32_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return -1;
}
int32_t rt_Character_isISOControl(int32_t c) { return ((c >= 0 && c <= 0x1F) || (c >= 0x7F && c <= 0x9F)) ? 1 : 0; }
int32_t rt_Character_isJavaIdentifierStart(int32_t c) { return (rt_Character_isLetter(c) || c == '_' || c == '$') ? 1 : 0; }
int32_t rt_Character_isJavaIdentifierPart(int32_t c) { return (rt_Character_isLetterOrDigit(c) || c == '_' || c == '$') ? 1 : 0; }
int32_t rt_Character_isHighSurrogate(int32_t c) { return (c >= 0xD800 && c <= 0xDBFF) ? 1 : 0; }
int32_t rt_Character_isLowSurrogate(int32_t c) { return (c >= 0xDC00 && c <= 0xDFFF) ? 1 : 0; }
int32_t rt_Character_isSurrogate(int32_t c) { return (c >= 0xD800 && c <= 0xDFFF) ? 1 : 0; }
int32_t rt_Character_isSurrogatePair(int32_t hi, int32_t lo) { return (rt_Character_isHighSurrogate(hi) && rt_Character_isLowSurrogate(lo)) ? 1 : 0; }
int32_t rt_Character_isSupplementaryCodePoint(int32_t cp) { return (cp >= 0x10000 && cp <= 0x10FFFF) ? 1 : 0; }
int32_t rt_Character_isBmpCodePoint(int32_t cp) { return (static_cast<uint32_t>(cp) >> 16) == 0 ? 1 : 0; }
int32_t rt_Character_isValidCodePoint(int32_t cp) { return (cp >= 0 && cp <= 0x10FFFF) ? 1 : 0; }
int32_t rt_Character_charCount(int32_t cp) { return cp >= 0x10000 ? 2 : 1; }
int32_t rt_Character_toCodePoint(int32_t hi, int32_t lo) { return ((hi << 10) + lo) + (0x10000 - (0xD800 << 10) - 0xDC00); }
int32_t rt_Character_highSurrogate(int32_t cp) { return static_cast<uint16_t>((cp >> 10) + (0xD800 - (0x10000 >> 10))); }
int32_t rt_Character_lowSurrogate(int32_t cp) { return static_cast<uint16_t>((cp & 0x3FF) + 0xDC00); }
McjObj* rt_Character_toChars(int32_t cp) {
    if (!rt_Character_isValidCodePoint(cp)) mcj_throw_iae("Not a valid Unicode code point");
    if (cp < 0x10000) {
        auto* a = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, 1);
        a->elems[0] = static_cast<uint16_t>(cp);
        return a;
    }
    auto* a = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, 2);
    a->elems[0] = static_cast<uint16_t>(rt_Character_highSurrogate(cp));
    a->elems[1] = static_cast<uint16_t>(rt_Character_lowSurrogate(cp));
    return a;
}
int32_t rt_Character_toChars_dst(int32_t cp, McjObj* dst, int32_t dst_idx) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(dst));
    if (!rt_Character_isValidCodePoint(cp)) mcj_throw_iae("Not a valid Unicode code point");
    if (cp < 0x10000) {
        mcj_castore(a, dst_idx, cp);
        return 1;
    }
    mcj_castore(a, dst_idx, rt_Character_highSurrogate(cp));
    mcj_castore(a, dst_idx + 1, rt_Character_lowSurrogate(cp));
    return 2;
}
int32_t rt_Character_reverseBytes(int32_t c) {
    uint16_t u = static_cast<uint16_t>(c);
    return static_cast<uint16_t>((u >> 8) | (u << 8));
}

// Signed / unsigned radix parsing helpers (exact Java NumberFormatException rules)
static int64_t parse_signed_radix(McjObj* str_obj, int32_t radix, int64_t min_val, int64_t max_val) {
    if (!str_obj) mcj_throw_nfe("null");
    if (radix < 2 || radix > 36) mcj_throw_nfe("radix out of range");
    const auto& u16 = static_cast<McjString*>(str_obj)->data;
    if (u16.empty()) mcj_throw_nfe("For input string: \"\"");

    size_t i = 0;
    bool neg = false;
    uint64_t limit = static_cast<uint64_t>(max_val);
    if (u16[0] == u'-') {
        neg = true;
        limit = static_cast<uint64_t>(0ULL - static_cast<uint64_t>(min_val));
        i = 1;
    } else if (u16[0] == u'+') {
        i = 1;
    }
    if (i >= u16.size()) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());

    uint64_t mult_max = limit / static_cast<uint64_t>(radix);
    uint64_t acc = 0;
    for (; i < u16.size(); ++i) {
        int32_t d = rt_Character_digit(static_cast<uint16_t>(u16[i]), radix);
        if (d < 0) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());
        if (acc > mult_max) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());
        acc *= static_cast<uint64_t>(radix);
        if (static_cast<uint64_t>(d) > limit - acc) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());
        acc += static_cast<uint64_t>(d);
    }
    return neg ? static_cast<int64_t>(0ULL - acc) : static_cast<int64_t>(acc);
}

static uint64_t parse_unsigned_radix(McjObj* str_obj, int32_t radix, uint64_t max_val) {
    if (!str_obj) mcj_throw_nfe("null");
    if (radix < 2 || radix > 36) mcj_throw_nfe("radix out of range");
    const auto& u16 = static_cast<McjString*>(str_obj)->data;
    if (u16.empty()) mcj_throw_nfe("For input string: \"\"");
    size_t i = 0;
    if (u16[0] == u'-') mcj_throw_nfe("Illegal leading minus sign on unsigned string");
    if (u16[0] == u'+') i = 1;
    if (i >= u16.size()) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());
    uint64_t mult_max = max_val / static_cast<uint64_t>(radix);
    uint64_t acc = 0;
    for (; i < u16.size(); ++i) {
        int32_t d = rt_Character_digit(static_cast<uint16_t>(u16[i]), radix);
        if (d < 0) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());
        if (acc > mult_max) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());
        acc *= static_cast<uint64_t>(radix);
        if (static_cast<uint64_t>(d) > max_val - acc) mcj_throw_nfe(static_cast<McjString*>(str_obj)->to_utf8().c_str());
        acc += static_cast<uint64_t>(d);
    }
    return acc;
}

static std::string format_unsigned_radix(uint64_t u, int32_t radix) {
    static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    if (radix < 2 || radix > 36) radix = 10;
    if (u == 0) return "0";
    char buf[72];
    int pos = 72;
    while (u > 0) {
        buf[--pos] = digits[u % static_cast<uint64_t>(radix)];
        u /= static_cast<uint64_t>(radix);
    }
    return std::string(buf + pos, static_cast<size_t>(72 - pos));
}

static std::string format_signed_radix(int64_t v, int32_t radix) {
    if (radix < 2 || radix > 36) radix = 10;
    if (v >= 0) return format_unsigned_radix(static_cast<uint64_t>(v), radix);
    uint64_t uv = 0ULL - static_cast<uint64_t>(v);
    return "-" + format_unsigned_radix(uv, radix);
}

static int64_t decode_integer_str(McjObj* str_obj, int64_t min_val, int64_t max_val) {
    if (!str_obj) mcj_throw_npe();
    std::string s = static_cast<McjString*>(str_obj)->to_utf8();
    if (s.empty()) mcj_throw_nfe("Zero length string");
    size_t idx = 0;
    bool neg = false;
    if (s[0] == '-') { neg = true; idx = 1; }
    else if (s[0] == '+') { idx = 1; }
    int32_t radix = 10;
    if (idx + 1 < s.size() && s[idx] == '0' && (s[idx + 1] == 'x' || s[idx + 1] == 'X')) {
        radix = 16; idx += 2;
    } else if (idx < s.size() && s[idx] == '#') {
        radix = 16; idx += 1;
    } else if (idx + 1 < s.size() && s[idx] == '0') {
        radix = 8; idx += 1;
    }
    if (idx < s.size() && (s[idx] == '+' || s[idx] == '-')) mcj_throw_nfe("Sign character in wrong position");
    std::string sub = (neg ? "-" : "") + s.substr(idx);
    return parse_signed_radix(mcj_str_from_utf8(sub), radix, min_val, max_val);
}

// Byte
McjObj* mcj_new_Byte() { return mcj_alloc<McjBoxByte>(0); }
McjString* McjBoxByte::j_toString() { return mcj_val_str_b(value); }
bool McjBoxByte::j_equals(McjObj* o) { return o && o->klass->cls_id == MCJ_CID_BYTE && static_cast<McjBoxByte*>(o)->value == value; }
int32_t McjBoxByte::j_hashCode() { return value; }
int32_t McjBoxByte::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_BYTE) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Byte);
    return int32_t(value) - int32_t(static_cast<McjBoxByte*>(o)->value);
}
void rt_Byte_init_B(McjObj* self, int32_t v) { static_cast<McjBoxByte*>(mcj_check_null(self))->value = static_cast<int8_t>(v); }
void rt_Byte_init_S(McjObj* self, McjObj* s) { static_cast<McjBoxByte*>(mcj_check_null(self))->value = static_cast<int8_t>(rt_Byte_parseByte(s)); }
McjObj* rt_Byte_valueOf_B(int32_t v) {
    int8_t b = static_cast<int8_t>(v);
    static McjBoxByte* cache[256] = {};
    static std::once_flag once;
    std::call_once(once, [] {
        for (int i = 0; i < 256; ++i) {
            cache[i] = new McjBoxByte(static_cast<int8_t>(i - 128));
            mcj_gc_pin_object(cache[i]);
        }
    });
    return cache[int(b) + 128];
}
McjObj* rt_Byte_valueOf_S(McjObj* s) { return rt_Byte_valueOf_B(rt_Byte_parseByte(s)); }
McjObj* rt_Byte_valueOf_SI(McjObj* s, int32_t radix) { return rt_Byte_valueOf_B(rt_Byte_parseByte_I(s, radix)); }
int32_t rt_Byte_parseByte(McjObj* s) { return rt_Byte_parseByte_I(s, 10); }
int32_t rt_Byte_parseByte_I(McjObj* s, int32_t radix) { return static_cast<int32_t>(parse_signed_radix(s, radix, -128, 127)); }
McjObj* rt_Byte_toString_B(int32_t v) { return mcj_val_str_b(v); }
int32_t rt_Byte_hashCode_B(int32_t v) { return static_cast<int8_t>(v); }
int32_t rt_Byte_compare(int32_t x, int32_t y) { return int32_t(int8_t(x)) - int32_t(int8_t(y)); }
int32_t rt_Byte_compareUnsigned(int32_t x, int32_t y) { return int32_t(uint8_t(x)) - int32_t(uint8_t(y)); }
int32_t rt_Byte_toUnsignedInt(int32_t x) { return x & 0xFF; }
int64_t rt_Byte_toUnsignedLong(int32_t x) { return static_cast<int64_t>(x & 0xFF); }

// Short
McjObj* mcj_new_Short() { return mcj_alloc<McjBoxShort>(0); }
McjString* McjBoxShort::j_toString() { return mcj_val_str_s(value); }
bool McjBoxShort::j_equals(McjObj* o) { return o && o->klass->cls_id == MCJ_CID_SHORT && static_cast<McjBoxShort*>(o)->value == value; }
int32_t McjBoxShort::j_hashCode() { return value; }
int32_t McjBoxShort::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_SHORT) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Short);
    return int32_t(value) - int32_t(static_cast<McjBoxShort*>(o)->value);
}
void rt_Short_init_S(McjObj* self, int32_t v) { static_cast<McjBoxShort*>(mcj_check_null(self))->value = static_cast<int16_t>(v); }
void rt_Short_init_Str(McjObj* self, McjObj* s) { static_cast<McjBoxShort*>(mcj_check_null(self))->value = static_cast<int16_t>(rt_Short_parseShort(s)); }
McjObj* rt_Short_valueOf_S(int32_t v) {
    int16_t sv = static_cast<int16_t>(v);
    if (sv >= -128 && sv <= 127) {
        static McjBoxShort* cache[256] = {};
        static std::once_flag once;
        std::call_once(once, [] {
            for (int i = 0; i < 256; ++i) {
                cache[i] = new McjBoxShort(static_cast<int16_t>(i - 128));
                mcj_gc_pin_object(cache[i]);
            }
        });
        return cache[int(sv) + 128];
    }
    return mcj_alloc<McjBoxShort>(sv);
}
McjObj* rt_Short_valueOf_Str(McjObj* s) { return rt_Short_valueOf_S(rt_Short_parseShort(s)); }
McjObj* rt_Short_valueOf_StrI(McjObj* s, int32_t radix) { return rt_Short_valueOf_S(rt_Short_parseShort_I(s, radix)); }
int32_t rt_Short_parseShort(McjObj* s) { return rt_Short_parseShort_I(s, 10); }
int32_t rt_Short_parseShort_I(McjObj* s, int32_t radix) { return static_cast<int32_t>(parse_signed_radix(s, radix, -32768, 32767)); }
McjObj* rt_Short_toString_S(int32_t v) { return mcj_val_str_s(v); }
int32_t rt_Short_hashCode_S(int32_t v) { return static_cast<int16_t>(v); }
int32_t rt_Short_compare(int32_t x, int32_t y) { return int32_t(int16_t(x)) - int32_t(int16_t(y)); }
int32_t rt_Short_compareUnsigned(int32_t x, int32_t y) { return int32_t(uint16_t(x)) - int32_t(uint16_t(y)); }
int32_t rt_Short_reverseBytes(int32_t v) {
    uint16_t u = static_cast<uint16_t>(v);
    return static_cast<int16_t>((u >> 8) | (u << 8));
}
int32_t rt_Short_toUnsignedInt(int32_t x) { return x & 0xFFFF; }
int64_t rt_Short_toUnsignedLong(int32_t x) { return static_cast<int64_t>(x & 0xFFFF); }

// Integer
McjObj* mcj_new_Integer() { return mcj_alloc<McjBoxInt>(0); }
McjString* McjBoxInt::j_toString() { return mcj_val_str_i(value); }
bool McjBoxInt::j_equals(McjObj* o) { return o && o->klass->cls_id == MCJ_CID_INTEGER && static_cast<McjBoxInt*>(o)->value == value; }
int32_t McjBoxInt::j_hashCode() { return value; }
int32_t McjBoxInt::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_INTEGER) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Integer);
    return rt_Integer_compare(value, static_cast<McjBoxInt*>(o)->value);
}
void rt_Integer_init_I(McjObj* self, int32_t v) { static_cast<McjBoxInt*>(mcj_check_null(self))->value = v; }
void rt_Integer_init_S(McjObj* self, McjObj* s) { static_cast<McjBoxInt*>(mcj_check_null(self))->value = rt_Integer_parseInt(s); }
McjObj* rt_Integer_valueOf_I(int32_t v) {
    if (v >= -128 && v <= 127) {
        static McjBoxInt* cache[256] = {};
        static std::once_flag once;
        std::call_once(once, [] {
            for (int i = 0; i < 256; ++i) {
                cache[i] = new McjBoxInt(i - 128);
                mcj_gc_pin_object(cache[i]);
            }
        });
        return cache[v + 128];
    }
    return mcj_alloc<McjBoxInt>(v);
}
McjObj* rt_Integer_valueOf_S(McjObj* s) { return rt_Integer_valueOf_I(rt_Integer_parseInt(s)); }
McjObj* rt_Integer_valueOf_SI(McjObj* s, int32_t radix) { return rt_Integer_valueOf_I(rt_Integer_parseInt_I(s, radix)); }
int32_t rt_Integer_parseInt(McjObj* s) { return rt_Integer_parseInt_I(s, 10); }
int32_t rt_Integer_parseInt_I(McjObj* s, int32_t radix) {
    return static_cast<int32_t>(parse_signed_radix(s, radix, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
}
int32_t rt_Integer_parseUnsignedInt(McjObj* s) { return rt_Integer_parseUnsignedInt_I(s, 10); }
int32_t rt_Integer_parseUnsignedInt_I(McjObj* s, int32_t radix) {
    return static_cast<int32_t>(parse_unsigned_radix(s, radix, 0xFFFFFFFFULL));
}
McjObj* rt_Integer_decode(McjObj* s) {
    return rt_Integer_valueOf_I(static_cast<int32_t>(decode_integer_str(s, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max())));
}
McjObj* rt_Integer_toString_I(int32_t v) { return mcj_val_str_i(v); }
McjObj* rt_Integer_toString_II(int32_t v, int32_t radix) { return mcj_str_from_utf8(format_signed_radix(v, radix)); }
McjObj* rt_Integer_toUnsignedString_I(int32_t v) { return rt_Integer_toUnsignedString_II(v, 10); }
McjObj* rt_Integer_toUnsignedString_II(int32_t v, int32_t radix) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint32_t>(v), radix)); }
McjObj* rt_Integer_toHexString(int32_t v) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint32_t>(v), 16)); }
McjObj* rt_Integer_toOctalString(int32_t v) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint32_t>(v), 8)); }
McjObj* rt_Integer_toBinaryString(int32_t v) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint32_t>(v), 2)); }
int32_t rt_Integer_hashCode_I(int32_t v) { return v; }
int32_t rt_Integer_compare(int32_t x, int32_t y) { return (x < y) ? -1 : ((x > y) ? 1 : 0); }
int32_t rt_Integer_compareUnsigned(int32_t x, int32_t y) {
    uint32_t ux = static_cast<uint32_t>(x), uy = static_cast<uint32_t>(y);
    return (ux < uy) ? -1 : ((ux > uy) ? 1 : 0);
}
int32_t rt_Integer_divideUnsigned(int32_t dividend, int32_t divisor) {
    if (divisor == 0) mcj_throw_arith("/ by zero");
    return static_cast<int32_t>(static_cast<uint32_t>(dividend) / static_cast<uint32_t>(divisor));
}
int32_t rt_Integer_remainderUnsigned(int32_t dividend, int32_t divisor) {
    if (divisor == 0) mcj_throw_arith("/ by zero");
    return static_cast<int32_t>(static_cast<uint32_t>(dividend) % static_cast<uint32_t>(divisor));
}
int64_t rt_Integer_toUnsignedLong(int32_t x) { return static_cast<int64_t>(static_cast<uint32_t>(x)); }
int32_t rt_Integer_bitCount(int32_t i) { return std::popcount(static_cast<uint32_t>(i)); }
int32_t rt_Integer_numberOfLeadingZeros(int32_t i) { return std::countl_zero(static_cast<uint32_t>(i)); }
int32_t rt_Integer_numberOfTrailingZeros(int32_t i) { return std::countr_zero(static_cast<uint32_t>(i)); }
int32_t rt_Integer_highestOneBit(int32_t i) {
    uint32_t u = static_cast<uint32_t>(i);
    return u == 0 ? 0 : static_cast<int32_t>(0x80000000u >> std::countl_zero(u));
}
int32_t rt_Integer_lowestOneBit(int32_t i) {
    uint32_t u = static_cast<uint32_t>(i);
    return static_cast<int32_t>(u & (0u - u));
}
int32_t rt_Integer_rotateLeft(int32_t i, int32_t dist) { return static_cast<int32_t>(std::rotl(static_cast<uint32_t>(i), dist & 31)); }
int32_t rt_Integer_rotateRight(int32_t i, int32_t dist) { return static_cast<int32_t>(std::rotr(static_cast<uint32_t>(i), dist & 31)); }
int32_t rt_Integer_reverse(int32_t i) {
    uint32_t u = static_cast<uint32_t>(i);
    u = ((u & 0x55555555u) << 1) | ((u >> 1) & 0x55555555u);
    u = ((u & 0x33333333u) << 2) | ((u >> 2) & 0x33333333u);
    u = ((u & 0x0F0F0F0Fu) << 4) | ((u >> 4) & 0x0F0F0F0Fu);
    return static_cast<int32_t>(__builtin_bswap32(u));
}
int32_t rt_Integer_reverseBytes(int32_t i) { return static_cast<int32_t>(__builtin_bswap32(static_cast<uint32_t>(i))); }
int32_t rt_Integer_signum(int32_t i) { return (i > 0) - (i < 0); }
int32_t rt_Integer_sum(int32_t a, int32_t b) { return static_cast<int32_t>(uint32_t(a) + uint32_t(b)); }
int32_t rt_Integer_max(int32_t a, int32_t b) { return a >= b ? a : b; }
int32_t rt_Integer_min(int32_t a, int32_t b) { return a <= b ? a : b; }

// Long
McjObj* mcj_new_Long() { return mcj_alloc<McjBoxLong>(0); }
McjString* McjBoxLong::j_toString() { return mcj_val_str_j(value); }
bool McjBoxLong::j_equals(McjObj* o) { return o && o->klass->cls_id == MCJ_CID_LONG && static_cast<McjBoxLong*>(o)->value == value; }
int32_t McjBoxLong::j_hashCode() { return rt_Long_hashCode_J(value); }
int32_t McjBoxLong::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_LONG) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Long);
    return rt_Long_compare(value, static_cast<McjBoxLong*>(o)->value);
}
void rt_Long_init_J(McjObj* self, int64_t v) { static_cast<McjBoxLong*>(mcj_check_null(self))->value = v; }
void rt_Long_init_S(McjObj* self, McjObj* s) { static_cast<McjBoxLong*>(mcj_check_null(self))->value = rt_Long_parseLong(s); }
McjObj* rt_Long_valueOf_J(int64_t v) {
    if (v >= -128 && v <= 127) {
        static McjBoxLong* cache[256] = {};
        static std::once_flag once;
        std::call_once(once, [] {
            for (int i = 0; i < 256; ++i) {
                cache[i] = new McjBoxLong(i - 128);
                mcj_gc_pin_object(cache[i]);
            }
        });
        return cache[v + 128];
    }
    return mcj_alloc<McjBoxLong>(v);
}
McjObj* rt_Long_valueOf_S(McjObj* s) { return rt_Long_valueOf_J(rt_Long_parseLong(s)); }
McjObj* rt_Long_valueOf_SI(McjObj* s, int32_t radix) { return rt_Long_valueOf_J(rt_Long_parseLong_I(s, radix)); }
int64_t rt_Long_parseLong(McjObj* s) { return rt_Long_parseLong_I(s, 10); }
int64_t rt_Long_parseLong_I(McjObj* s, int32_t radix) {
    return parse_signed_radix(s, radix, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max());
}
int64_t rt_Long_parseUnsignedLong(McjObj* s) { return rt_Long_parseUnsignedLong_I(s, 10); }
int64_t rt_Long_parseUnsignedLong_I(McjObj* s, int32_t radix) {
    return static_cast<int64_t>(parse_unsigned_radix(s, radix, std::numeric_limits<uint64_t>::max()));
}
McjObj* rt_Long_decode(McjObj* s) {
    return rt_Long_valueOf_J(decode_integer_str(s, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()));
}
McjObj* rt_Long_toString_J(int64_t v) { return mcj_val_str_j(v); }
McjObj* rt_Long_toString_JI(int64_t v, int32_t radix) { return mcj_str_from_utf8(format_signed_radix(v, radix)); }
McjObj* rt_Long_toUnsignedString_J(int64_t v) { return rt_Long_toUnsignedString_JI(v, 10); }
McjObj* rt_Long_toUnsignedString_JI(int64_t v, int32_t radix) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint64_t>(v), radix)); }
McjObj* rt_Long_toHexString(int64_t v) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint64_t>(v), 16)); }
McjObj* rt_Long_toOctalString(int64_t v) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint64_t>(v), 8)); }
McjObj* rt_Long_toBinaryString(int64_t v) { return mcj_str_from_utf8(format_unsigned_radix(static_cast<uint64_t>(v), 2)); }
int32_t rt_Long_hashCode_J(int64_t v) { uint64_t u = static_cast<uint64_t>(v); return static_cast<int32_t>(u ^ (u >> 32)); }
int32_t rt_Long_compare(int64_t x, int64_t y) { return (x < y) ? -1 : ((x > y) ? 1 : 0); }
int32_t rt_Long_compareUnsigned(int64_t x, int64_t y) {
    uint64_t ux = static_cast<uint64_t>(x), uy = static_cast<uint64_t>(y);
    return (ux < uy) ? -1 : ((ux > uy) ? 1 : 0);
}
int64_t rt_Long_divideUnsigned(int64_t dividend, int64_t divisor) {
    if (divisor == 0) mcj_throw_arith("/ by zero");
    return static_cast<int64_t>(static_cast<uint64_t>(dividend) / static_cast<uint64_t>(divisor));
}
int64_t rt_Long_remainderUnsigned(int64_t dividend, int64_t divisor) {
    if (divisor == 0) mcj_throw_arith("/ by zero");
    return static_cast<int64_t>(static_cast<uint64_t>(dividend) % static_cast<uint64_t>(divisor));
}
int32_t rt_Long_bitCount(int64_t i) { return std::popcount(static_cast<uint64_t>(i)); }
int32_t rt_Long_numberOfLeadingZeros(int64_t i) { return std::countl_zero(static_cast<uint64_t>(i)); }
int32_t rt_Long_numberOfTrailingZeros(int64_t i) { return std::countr_zero(static_cast<uint64_t>(i)); }
int64_t rt_Long_highestOneBit(int64_t i) {
    uint64_t u = static_cast<uint64_t>(i);
    return u == 0 ? 0 : static_cast<int64_t>(0x8000000000000000ULL >> std::countl_zero(u));
}
int64_t rt_Long_lowestOneBit(int64_t i) {
    uint64_t u = static_cast<uint64_t>(i);
    return static_cast<int64_t>(u & (0ULL - u));
}
int64_t rt_Long_rotateLeft(int64_t i, int32_t dist) { return static_cast<int64_t>(std::rotl(static_cast<uint64_t>(i), dist & 63)); }
int64_t rt_Long_rotateRight(int64_t i, int32_t dist) { return static_cast<int64_t>(std::rotr(static_cast<uint64_t>(i), dist & 63)); }
int64_t rt_Long_reverse(int64_t i) {
    uint64_t u = static_cast<uint64_t>(i);
    u = ((u & 0x5555555555555555ULL) << 1) | ((u >> 1) & 0x5555555555555555ULL);
    u = ((u & 0x3333333333333333ULL) << 2) | ((u >> 2) & 0x3333333333333333ULL);
    u = ((u & 0x0F0F0F0F0F0F0F0FULL) << 4) | ((u >> 4) & 0x0F0F0F0F0F0F0F0FULL);
    return static_cast<int64_t>(__builtin_bswap64(u));
}
int64_t rt_Long_reverseBytes(int64_t i) { return static_cast<int64_t>(__builtin_bswap64(static_cast<uint64_t>(i))); }
int32_t rt_Long_signum(int64_t i) { return (i > 0) - (i < 0); }
int64_t rt_Long_sum(int64_t a, int64_t b) { return static_cast<int64_t>(uint64_t(a) + uint64_t(b)); }
int64_t rt_Long_max(int64_t a, int64_t b) { return a >= b ? a : b; }
int64_t rt_Long_min(int64_t a, int64_t b) { return a <= b ? a : b; }

// Float
McjObj* mcj_new_Float() { return mcj_alloc<McjBoxFloat>(0.0f); }
McjString* McjBoxFloat::j_toString() { return mcj_val_str_f(value); }
bool McjBoxFloat::j_equals(McjObj* o) {
    return o && o->klass->cls_id == MCJ_CID_FLOAT &&
           rt_Float_floatToIntBits(value) == rt_Float_floatToIntBits(static_cast<McjBoxFloat*>(o)->value);
}
int32_t McjBoxFloat::j_hashCode() { return rt_Float_floatToIntBits(value); }
int32_t McjBoxFloat::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_FLOAT) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Float);
    return rt_Float_compare(value, static_cast<McjBoxFloat*>(o)->value);
}
void rt_Float_init_F(McjObj* self, float v) { static_cast<McjBoxFloat*>(mcj_check_null(self))->value = v; }
void rt_Float_init_D(McjObj* self, double v) { static_cast<McjBoxFloat*>(mcj_check_null(self))->value = static_cast<float>(v); }
void rt_Float_init_S(McjObj* self, McjObj* s) { static_cast<McjBoxFloat*>(mcj_check_null(self))->value = rt_Float_parseFloat(s); }
McjObj* rt_Float_valueOf_F(float v) { return mcj_alloc<McjBoxFloat>(v); }
McjObj* rt_Float_valueOf_S(McjObj* s) { return mcj_alloc<McjBoxFloat>(rt_Float_parseFloat(s)); }
float rt_Float_parseFloat(McjObj* s) {
    if (!s) mcj_throw_npe();
    std::string raw = static_cast<McjString*>(s)->to_utf8();
    std::string norm;
    if (!is_valid_java_float_str(raw, norm)) mcj_throw_nfe(raw.c_str());
    if (norm == "NaN" || norm == "+NaN" || norm == "-NaN") return std::numeric_limits<float>::quiet_NaN();
    if (norm == "Infinity" || norm == "+Infinity") return std::numeric_limits<float>::infinity();
    if (norm == "-Infinity") return -std::numeric_limits<float>::infinity();
    char* end = nullptr;
    float v = std::strtof(norm.c_str(), &end);
    if (end != norm.c_str() + norm.size()) mcj_throw_nfe(raw.c_str());
    return v;
}
McjObj* rt_Float_toString_F(float v) { return mcj_val_str_f(v); }
McjObj* rt_Float_toHexString(float v) {
    if (!std::isfinite(v)) return mcj_val_str_f(v);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%a", static_cast<double>(v));
    return mcj_str_from_utf8(buf);
}
int32_t rt_Float_floatToIntBits(float v) {
    if (std::isnan(v)) return 0x7fc00000;
    return static_cast<int32_t>(std::bit_cast<uint32_t>(v));
}
int32_t rt_Float_floatToRawIntBits(float v) { return static_cast<int32_t>(std::bit_cast<uint32_t>(v)); }
float rt_Float_intBitsToFloat(int32_t bits) { return std::bit_cast<float>(static_cast<uint32_t>(bits)); }
int32_t rt_Float_isNaN_F(float v) { return std::isnan(v) ? 1 : 0; }
int32_t rt_Float_isNaN_inst(McjObj* self) { return std::isnan(static_cast<McjBoxFloat*>(mcj_check_null(self))->value) ? 1 : 0; }
int32_t rt_Float_isInfinite_F(float v) { return std::isinf(v) ? 1 : 0; }
int32_t rt_Float_isInfinite_inst(McjObj* self) { return std::isinf(static_cast<McjBoxFloat*>(mcj_check_null(self))->value) ? 1 : 0; }
int32_t rt_Float_isFinite(float v) { return std::isfinite(v) ? 1 : 0; }
int32_t rt_Float_hashCode_F(float v) { return rt_Float_floatToIntBits(v); }
int32_t rt_Float_compare(float f1, float f2) {
    if (f1 < f2) return -1;
    if (f1 > f2) return 1;
    int32_t b1 = rt_Float_floatToIntBits(f1);
    int32_t b2 = rt_Float_floatToIntBits(f2);
    return (b1 == b2) ? 0 : ((b1 < b2) ? -1 : 1);
}
float rt_Float_sum(float a, float b) { return a + b; }
float rt_Float_max(float a, float b) { return rt_Math_max_F(a, b); }
float rt_Float_min(float a, float b) { return rt_Math_min_F(a, b); }

// Double
McjObj* mcj_new_Double() { return mcj_alloc<McjBoxDouble>(0.0); }
McjString* McjBoxDouble::j_toString() { return mcj_val_str_d(value); }
bool McjBoxDouble::j_equals(McjObj* o) {
    return o && o->klass->cls_id == MCJ_CID_DOUBLE &&
           rt_Double_doubleToLongBits(value) == rt_Double_doubleToLongBits(static_cast<McjBoxDouble*>(o)->value);
}
int32_t McjBoxDouble::j_hashCode() { return rt_Double_hashCode_D(value); }
int32_t McjBoxDouble::j_compareTo(McjObj* o) {
    mcj_check_null(o);
    if (o->klass->cls_id != MCJ_CID_DOUBLE) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Double);
    return rt_Double_compare(value, static_cast<McjBoxDouble*>(o)->value);
}
void rt_Double_init_D(McjObj* self, double v) { static_cast<McjBoxDouble*>(mcj_check_null(self))->value = v; }
void rt_Double_init_S(McjObj* self, McjObj* s) { static_cast<McjBoxDouble*>(mcj_check_null(self))->value = rt_Double_parseDouble(s); }
McjObj* rt_Double_valueOf_D(double v) { return mcj_alloc<McjBoxDouble>(v); }
McjObj* rt_Double_valueOf_S(McjObj* s) { return mcj_alloc<McjBoxDouble>(rt_Double_parseDouble(s)); }
double rt_Double_parseDouble(McjObj* s) {
    if (!s) mcj_throw_npe();
    std::string raw = static_cast<McjString*>(s)->to_utf8();
    std::string norm;
    if (!is_valid_java_float_str(raw, norm)) mcj_throw_nfe(raw.c_str());
    if (norm == "NaN" || norm == "+NaN" || norm == "-NaN") return std::numeric_limits<double>::quiet_NaN();
    if (norm == "Infinity" || norm == "+Infinity") return std::numeric_limits<double>::infinity();
    if (norm == "-Infinity") return -std::numeric_limits<double>::infinity();
    char* end = nullptr;
    double v = std::strtod(norm.c_str(), &end);
    if (end != norm.c_str() + norm.size()) mcj_throw_nfe(raw.c_str());
    return v;
}
McjObj* rt_Double_toString_D(double v) { return mcj_val_str_d(v); }
McjObj* rt_Double_toHexString(double v) {
    if (!std::isfinite(v)) return mcj_val_str_d(v);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%a", v);
    return mcj_str_from_utf8(buf);
}
int64_t rt_Double_doubleToLongBits(double v) {
    if (std::isnan(v)) return 0x7ff8000000000000LL;
    return static_cast<int64_t>(std::bit_cast<uint64_t>(v));
}
int64_t rt_Double_doubleToRawLongBits(double v) { return static_cast<int64_t>(std::bit_cast<uint64_t>(v)); }
double rt_Double_longBitsToDouble(int64_t bits) { return std::bit_cast<double>(static_cast<uint64_t>(bits)); }
int32_t rt_Double_isNaN_D(double v) { return std::isnan(v) ? 1 : 0; }
int32_t rt_Double_isNaN_inst(McjObj* self) { return std::isnan(static_cast<McjBoxDouble*>(mcj_check_null(self))->value) ? 1 : 0; }
int32_t rt_Double_isInfinite_D(double v) { return std::isinf(v) ? 1 : 0; }
int32_t rt_Double_isInfinite_inst(McjObj* self) { return std::isinf(static_cast<McjBoxDouble*>(mcj_check_null(self))->value) ? 1 : 0; }
int32_t rt_Double_isFinite(double v) { return std::isfinite(v) ? 1 : 0; }
int32_t rt_Double_hashCode_D(double v) {
    uint64_t u = static_cast<uint64_t>(rt_Double_doubleToLongBits(v));
    return static_cast<int32_t>(u ^ (u >> 32));
}
int32_t rt_Double_compare(double d1, double d2) {
    if (d1 < d2) return -1;
    if (d1 > d2) return 1;
    int64_t b1 = rt_Double_doubleToLongBits(d1);
    int64_t b2 = rt_Double_doubleToLongBits(d2);
    return (b1 == b2) ? 0 : ((b1 < b2) ? -1 : 1);
}
double rt_Double_sum(double a, double b) { return a + b; }
double rt_Double_max(double a, double b) { return rt_Math_max_D(a, b); }
double rt_Double_min(double a, double b) { return rt_Math_min_D(a, b); }

// ===========================================================================
// 5. java.lang.Math & StrictMath
// ===========================================================================
double rt_Math_sin(double a) { return std::sin(a); }
double rt_Math_cos(double a) { return std::cos(a); }
double rt_Math_tan(double a) { return std::tan(a); }
double rt_Math_asin(double a) { return std::asin(a); }
double rt_Math_acos(double a) { return std::acos(a); }
double rt_Math_atan(double a) { return std::atan(a); }
double rt_Math_atan2(double y, double x) { return std::atan2(y, x); }
double rt_Math_sinh(double x) { return std::sinh(x); }
double rt_Math_cosh(double x) { return std::cosh(x); }
double rt_Math_tanh(double x) { return std::tanh(x); }
double rt_Math_toRadians(double deg) { return deg * (3.14159265358979323846 / 180.0); }
double rt_Math_toDegrees(double rad) { return rad * (180.0 / 3.14159265358979323846); }
double rt_Math_exp(double a) { return std::exp(a); }
double rt_Math_expm1(double x) { return std::expm1(x); }
double rt_Math_log(double a) { return std::log(a); }
double rt_Math_log10(double a) { return std::log10(a); }
double rt_Math_log1p(double x) { return std::log1p(x); }
double rt_Math_sqrt(double a) { return std::sqrt(a); }
double rt_Math_cbrt(double a) { return std::cbrt(a); }
double rt_Math_pow(double a, double b) {
    // Java Math.pow special cases (e.g. pow(NaN, 0.0) == 1.0, pow(1.0, NaN) == NaN)
    if (b == 0.0) return 1.0;
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<double>::quiet_NaN();
    if (std::fabs(a) == 1.0 && std::isinf(b)) return std::numeric_limits<double>::quiet_NaN();
    return std::pow(a, b);
}
double rt_Math_hypot(double x, double y) {
    if (std::isinf(x) || std::isinf(y)) return std::numeric_limits<double>::infinity();
    return std::hypot(x, y);
}
double rt_Math_IEEEremainder(double f1, double f2) { return std::remainder(f1, f2); }
double rt_Math_ceil(double a) { return std::ceil(a); }
double rt_Math_floor(double a) { return std::floor(a); }
double rt_Math_rint(double a) { return std::nearbyint(a); }

int32_t rt_Math_round_F(float a) {
    if (std::isnan(a)) return 0;
    if (a >= 2147483647.5f) return std::numeric_limits<int32_t>::max();
    if (a <= -2147483648.0f) return std::numeric_limits<int32_t>::min();
    // Exact Java Math.round(float) avoiding 0.49999997f + 0.5f == 1.0f rounding bug
    int32_t bits = rt_Float_floatToRawIntBits(a);
    int32_t biased_exp = (bits & 0x7f800000) >> 23;
    int32_t shift = (127 + 23 - 1) - biased_exp;
    if ((shift & -32) == 0) {
        int32_t r = (bits & 0x007fffff) | 0x00800000;
        if (bits < 0) r = -r;
        return ((r >> shift) + 1) >> 1;
    }
    return mcj_f2i(a);
}

int64_t rt_Math_round_D(double a) {
    if (std::isnan(a)) return 0;
    if (a >= 9223372036854775808.0) return std::numeric_limits<int64_t>::max();
    if (a <= -9223372036854775808.0) return std::numeric_limits<int64_t>::min();
    int64_t bits = rt_Double_doubleToRawLongBits(a);
    int64_t biased_exp = (bits & 0x7ff0000000000000LL) >> 52;
    int64_t shift = (1023 + 52 - 1) - biased_exp;
    if ((shift & -64LL) == 0) {
        int64_t r = (bits & 0x000fffffffffffffLL) | 0x0010000000000000LL;
        if (bits < 0) r = -r;
        return ((r >> shift) + 1LL) >> 1;
    }
    return mcj_d2l(a);
}

int32_t rt_Math_abs_I(int32_t a) { return a < 0 ? static_cast<int32_t>(0u - static_cast<uint32_t>(a)) : a; }
int64_t rt_Math_abs_J(int64_t a) { return a < 0 ? static_cast<int64_t>(0ULL - static_cast<uint64_t>(a)) : a; }
float rt_Math_abs_F(float a) { return std::bit_cast<float>(std::bit_cast<uint32_t>(a) & 0x7fffffffu); }
double rt_Math_abs_D(double a) { return std::bit_cast<double>(std::bit_cast<uint64_t>(a) & 0x7fffffffffffffffULL); }
int32_t rt_Math_absExact_I(int32_t a) {
    if (a == std::numeric_limits<int32_t>::min()) mcj_throw_arith("Overflow to represent absolute value of Integer.MIN_VALUE");
    return a < 0 ? -a : a;
}
int64_t rt_Math_absExact_J(int64_t a) {
    if (a == std::numeric_limits<int64_t>::min()) mcj_throw_arith("Overflow to represent absolute value of Long.MIN_VALUE");
    return a < 0 ? -a : a;
}
int32_t rt_Math_max_I(int32_t a, int32_t b) { return a >= b ? a : b; }
int64_t rt_Math_max_J(int64_t a, int64_t b) { return a >= b ? a : b; }
float rt_Math_max_F(float a, float b) {
    if (std::isnan(a)) return a;
    if (std::isnan(b)) return b;
    if (a == 0.0f && b == 0.0f) return std::signbit(a) ? b : a;
    return a >= b ? a : b;
}
double rt_Math_max_D(double a, double b) {
    if (std::isnan(a)) return a;
    if (std::isnan(b)) return b;
    if (a == 0.0 && b == 0.0) return std::signbit(a) ? b : a;
    return a >= b ? a : b;
}
int32_t rt_Math_min_I(int32_t a, int32_t b) { return a <= b ? a : b; }
int64_t rt_Math_min_J(int64_t a, int64_t b) { return a <= b ? a : b; }
float rt_Math_min_F(float a, float b) {
    if (std::isnan(a)) return a;
    if (std::isnan(b)) return b;
    if (a == 0.0f && b == 0.0f) return std::signbit(a) ? a : b;
    return a <= b ? a : b;
}
double rt_Math_min_D(double a, double b) {
    if (std::isnan(a)) return a;
    if (std::isnan(b)) return b;
    if (a == 0.0 && b == 0.0) return std::signbit(a) ? a : b;
    return a <= b ? a : b;
}
int32_t rt_Math_clamp_I(int64_t v, int32_t lo, int32_t hi) {
    if (lo > hi) mcj_throw_iae("min > max");
    return static_cast<int32_t>(std::min<int64_t>(hi, std::max<int64_t>(v, lo)));
}
int64_t rt_Math_clamp_J(int64_t v, int64_t lo, int64_t hi) {
    if (lo > hi) mcj_throw_iae("min > max");
    return std::min(hi, std::max(v, lo));
}
float rt_Math_clamp_F(float v, float lo, float hi) {
    if (std::isnan(lo) || std::isnan(hi) || rt_Float_compare(lo, hi) > 0) mcj_throw_iae("invalid clamp bounds");
    return rt_Math_min_F(hi, rt_Math_max_F(v, lo));
}
double rt_Math_clamp_D(double v, double lo, double hi) {
    if (std::isnan(lo) || std::isnan(hi) || rt_Double_compare(lo, hi) > 0) mcj_throw_iae("invalid clamp bounds");
    return rt_Math_min_D(hi, rt_Math_max_D(v, lo));
}
int32_t rt_Math_addExact_I(int32_t x, int32_t y) {
    int32_t r = 0;
    if (__builtin_add_overflow(x, y, &r)) mcj_throw_arith("integer overflow");
    return r;
}
int64_t rt_Math_addExact_J(int64_t x, int64_t y) {
    int64_t r = 0;
    if (__builtin_add_overflow(x, y, &r)) mcj_throw_arith("long overflow");
    return r;
}
int32_t rt_Math_subtractExact_I(int32_t x, int32_t y) {
    int32_t r = 0;
    if (__builtin_sub_overflow(x, y, &r)) mcj_throw_arith("integer overflow");
    return r;
}
int64_t rt_Math_subtractExact_J(int64_t x, int64_t y) {
    int64_t r = 0;
    if (__builtin_sub_overflow(x, y, &r)) mcj_throw_arith("long overflow");
    return r;
}
int32_t rt_Math_multiplyExact_I(int32_t x, int32_t y) {
    int32_t r = 0;
    if (__builtin_mul_overflow(x, y, &r)) mcj_throw_arith("integer overflow");
    return r;
}
int64_t rt_Math_multiplyExact_JI(int64_t x, int32_t y) { return rt_Math_multiplyExact_J(x, static_cast<int64_t>(y)); }
int64_t rt_Math_multiplyExact_J(int64_t x, int64_t y) {
    int64_t r = 0;
    if (__builtin_mul_overflow(x, y, &r)) mcj_throw_arith("long overflow");
    return r;
}
int32_t rt_Math_incrementExact_I(int32_t a) { return rt_Math_addExact_I(a, 1); }
int64_t rt_Math_incrementExact_J(int64_t a) { return rt_Math_addExact_J(a, 1LL); }
int32_t rt_Math_decrementExact_I(int32_t a) { return rt_Math_subtractExact_I(a, 1); }
int64_t rt_Math_decrementExact_J(int64_t a) { return rt_Math_subtractExact_J(a, 1LL); }
int32_t rt_Math_negateExact_I(int32_t a) {
    if (a == std::numeric_limits<int32_t>::min()) mcj_throw_arith("integer overflow");
    return -a;
}
int64_t rt_Math_negateExact_J(int64_t a) {
    if (a == std::numeric_limits<int64_t>::min()) mcj_throw_arith("long overflow");
    return -a;
}
int32_t rt_Math_toIntExact(int64_t v) {
    if (v < std::numeric_limits<int32_t>::min() || v > std::numeric_limits<int32_t>::max()) {
        mcj_throw_arith("integer overflow");
    }
    return static_cast<int32_t>(v);
}
int64_t rt_Math_multiplyFull(int32_t x, int32_t y) { return static_cast<int64_t>(x) * static_cast<int64_t>(y); }
int64_t rt_Math_multiplyHigh(int64_t x, int64_t y) {
    return static_cast<int64_t>((static_cast<__int128>(x) * static_cast<__int128>(y)) >> 64);
}
int32_t rt_Math_floorDiv_I(int32_t x, int32_t y) {
    int32_t r = mcj_idiv(x, y);
    if ((x ^ y) < 0 && (r * y != x)) --r;
    return r;
}
int64_t rt_Math_floorDiv_JI(int64_t x, int32_t y) { return rt_Math_floorDiv_J(x, static_cast<int64_t>(y)); }
int64_t rt_Math_floorDiv_J(int64_t x, int64_t y) {
    int64_t r = mcj_ldiv(x, y);
    if ((x ^ y) < 0 && (r * y != x)) --r;
    return r;
}
int32_t rt_Math_floorMod_I(int32_t x, int32_t y) {
    int32_t mod = mcj_irem(x, y);
    if ((mod ^ y) < 0 && mod != 0) mod += y;
    return mod;
}
int32_t rt_Math_floorMod_JI(int64_t x, int32_t y) { return static_cast<int32_t>(rt_Math_floorMod_J(x, static_cast<int64_t>(y))); }
int64_t rt_Math_floorMod_J(int64_t x, int64_t y) {
    int64_t mod = mcj_lrem(x, y);
    if ((mod ^ y) < 0 && mod != 0) mod += y;
    return mod;
}
float rt_Math_ulp_F(float f) {
    if (std::isnan(f)) return f;
    f = std::fabs(f);
    if (std::isinf(f)) return std::numeric_limits<float>::infinity();
    if (f == 0.0f) return std::numeric_limits<float>::denorm_min();
    if (f == std::numeric_limits<float>::max()) return std::ldexp(1.0f, 104);
    return std::nextafter(f, std::numeric_limits<float>::infinity()) - f;
}
double rt_Math_ulp_D(double d) {
    if (std::isnan(d)) return d;
    d = std::fabs(d);
    if (std::isinf(d)) return std::numeric_limits<double>::infinity();
    if (d == 0.0) return std::numeric_limits<double>::denorm_min();
    if (d == std::numeric_limits<double>::max()) return std::ldexp(1.0, 971);
    return std::nextafter(d, std::numeric_limits<double>::infinity()) - d;
}
float rt_Math_signum_F(float f) {
    if (std::isnan(f) || f == 0.0f) return f;
    return f > 0.0f ? 1.0f : -1.0f;
}
double rt_Math_signum_D(double d) {
    if (std::isnan(d) || d == 0.0) return d;
    return d > 0.0 ? 1.0 : -1.0;
}
float rt_Math_copySign_F(float mag, float sign) { return std::copysign(mag, sign); }
double rt_Math_copySign_D(double mag, double sign) { return std::copysign(mag, sign); }
int32_t rt_Math_getExponent_F(float f) {
    uint32_t bits = std::bit_cast<uint32_t>(f);
    return static_cast<int32_t>((bits & 0x7f800000u) >> 23) - 127;
}
int32_t rt_Math_getExponent_D(double d) {
    uint64_t bits = std::bit_cast<uint64_t>(d);
    return static_cast<int32_t>((bits & 0x7ff0000000000000ULL) >> 52) - 1023;
}
float rt_Math_nextAfter_F(float start, double dir) {
    if (std::isnan(start) || std::isnan(dir)) return std::numeric_limits<float>::quiet_NaN();
    if (static_cast<double>(start) == dir) return static_cast<float>(dir);
    return std::nextafter(start, dir > static_cast<double>(start)
                                     ? std::numeric_limits<float>::infinity()
                                     : -std::numeric_limits<float>::infinity());
}
double rt_Math_nextAfter_D(double start, double dir) {
    if (std::isnan(start) || std::isnan(dir)) return std::numeric_limits<double>::quiet_NaN();
    if (start == dir) return dir;
    return std::nextafter(start, dir);
}
float rt_Math_nextUp_F(float f) {
    if (std::isnan(f) || f == std::numeric_limits<float>::infinity()) return f;
    f += 0.0f; // normalize -0.0f to +0.0f
    return std::nextafter(f, std::numeric_limits<float>::infinity());
}
double rt_Math_nextUp_D(double d) {
    if (std::isnan(d) || d == std::numeric_limits<double>::infinity()) return d;
    d += 0.0;
    return std::nextafter(d, std::numeric_limits<double>::infinity());
}
float rt_Math_nextDown_F(float f) {
    if (std::isnan(f) || f == -std::numeric_limits<float>::infinity()) return f;
    if (f == 0.0f) return -std::numeric_limits<float>::denorm_min();
    return std::nextafter(f, -std::numeric_limits<float>::infinity());
}
double rt_Math_nextDown_D(double d) {
    if (std::isnan(d) || d == -std::numeric_limits<double>::infinity()) return d;
    if (d == 0.0) return -std::numeric_limits<double>::denorm_min();
    return std::nextafter(d, -std::numeric_limits<double>::infinity());
}
float rt_Math_scalb_F(float f, int32_t scale) { return std::ldexp(f, scale); }
double rt_Math_scalb_D(double d, int32_t scale) { return std::ldexp(d, scale); }
float rt_Math_fma_F(float a, float b, float c) { return std::fma(a, b, c); }
double rt_Math_fma_D(double a, double b, double c) { return std::fma(a, b, c); }
double rt_Math_random() {
    static std::mutex mu;
    static std::mt19937_64 rng(std::random_device{}());
    std::lock_guard<std::mutex> lk(mu);
    std::uniform_real_distribution<double> dist(0.0, 1.0);
    return dist(rng);
}

// ===========================================================================
// 6. java.util.Objects
// ===========================================================================
int32_t rt_Objects_equals(McjObj* a, McjObj* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    return a->j_equals(b) ? 1 : 0;
}
int32_t rt_Objects_deepEquals(McjObj* a, McjObj* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (a->klass->array_dims > 0 && b->klass->array_dims > 0) {
        if (a->klass->cls_id == MCJ_CID_ARR_Z && b->klass->cls_id == MCJ_CID_ARR_Z) return rt_Arrays_equals_Z(a, b);
        if (a->klass->cls_id == MCJ_CID_ARR_B && b->klass->cls_id == MCJ_CID_ARR_B) return rt_Arrays_equals_B(a, b);
        if (a->klass->cls_id == MCJ_CID_ARR_C && b->klass->cls_id == MCJ_CID_ARR_C) return rt_Arrays_equals_C(a, b);
        if (a->klass->cls_id == MCJ_CID_ARR_S && b->klass->cls_id == MCJ_CID_ARR_S) return rt_Arrays_equals_S(a, b);
        if (a->klass->cls_id == MCJ_CID_ARR_I && b->klass->cls_id == MCJ_CID_ARR_I) return rt_Arrays_equals_I(a, b);
        if (a->klass->cls_id == MCJ_CID_ARR_J && b->klass->cls_id == MCJ_CID_ARR_J) return rt_Arrays_equals_J(a, b);
        if (a->klass->cls_id == MCJ_CID_ARR_F && b->klass->cls_id == MCJ_CID_ARR_F) return rt_Arrays_equals_F(a, b);
        if (a->klass->cls_id == MCJ_CID_ARR_D && b->klass->cls_id == MCJ_CID_ARR_D) return rt_Arrays_equals_D(a, b);
        if (a->klass->component_type->prim_kind == MCJ_PRIM_REF &&
            b->klass->component_type->prim_kind == MCJ_PRIM_REF) {
            return rt_Arrays_deepEquals(a, b);
        }
        return 0;
    }
    return a->j_equals(b) ? 1 : 0;
}
int32_t rt_Objects_hashCode(McjObj* o) { return o ? o->j_hashCode() : 0; }
int32_t rt_Objects_hash(McjObj* values) { return rt_Arrays_hashCode_Obj(values); }
McjObj* rt_Objects_toString(McjObj* o) { return mcj_val_str_r(o); }
McjObj* rt_Objects_toString_def(McjObj* o, McjObj* null_def) { return o ? o->j_toString() : null_def; }
int32_t rt_Objects_compare(McjObj* a, McjObj* b, McjObj* cmp) {
    if (a == b) return 0;
    mcj_check_null(cmp);
    return cmp->j_compare(a, b);
}
McjObj* rt_Objects_requireNonNull(McjObj* o) { return mcj_check_null(o); }
McjObj* rt_Objects_requireNonNull_msg(McjObj* o, McjObj* msg) {
    if (!o) {
        // Preserve exact String reference identity for message (checked by BasicObjectsTest)
        mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_NullPointerException,
                                          msg ? static_cast<McjString*>(msg) : nullptr, nullptr));
    }
    return o;
}
McjObj* rt_Objects_requireNonNullElse(McjObj* o, McjObj* def) {
    if (o) return o;
    if (!def) mcj_throw_npe("defaultObj");
    return def;
}
int32_t rt_Objects_isNull(McjObj* o) { return o == nullptr ? 1 : 0; }
int32_t rt_Objects_nonNull(McjObj* o) { return o != nullptr ? 1 : 0; }
int32_t rt_Objects_checkIndex(int32_t idx, int32_t len) {
    if (idx < 0 || idx >= len) mcj_throw_ioobe("Index out of bounds");
    return idx;
}
int32_t rt_Objects_checkFromToIndex(int32_t from, int32_t to, int32_t len) {
    if (from < 0 || from > to || to > len) mcj_throw_ioobe("Range out of bounds");
    return from;
}
int32_t rt_Objects_checkFromIndexSize(int32_t from, int32_t size, int32_t len) {
    if ((len | from | size) < 0 || size > len - from) mcj_throw_ioobe("Range out of bounds");
    return from;
}

// ===========================================================================
// Milestone 2: String/SB/Primitive/Character/Math/Objects additions
// ===========================================================================
void rt_String_init_BIII(McjObj* self, McjObj* bytes, int32_t hibyte, int32_t offset, int32_t count) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    if (offset < 0 || count < 0 || offset > arr->length - count) {
        mcj_throw_sioobe_range(offset, offset + count, arr->length);
    }
    uint16_t hi = static_cast<uint16_t>((hibyte & 0xFF) << 8);
    assign_string_init_bytes_widen(
        s, reinterpret_cast<const uint8_t*>(arr->elems.data() + offset), static_cast<size_t>(count), hi);
}
void rt_String_init_BI(McjObj* self, McjObj* bytes, int32_t hibyte) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    rt_String_init_BIII(self, bytes, hibyte, 0, arr->length);
}
McjObj* rt_String_transform(McjObj* self, McjObj* fn) {
    mcj_check_null(self);
    return mcj_check_null(fn)->j_apply(self);
}
McjObj* mcj_string_case_insensitive_order() {
    struct Cmp : McjObj {
        Cmp() : McjObj(&MCJ_CLS_java_util_Comparator) {}
        int32_t j_compare(McjObj* a, McjObj* b) override {
            mcj_checkcast(mcj_check_null(a), &MCJ_CLS_java_lang_String);
            mcj_checkcast(mcj_check_null(b), &MCJ_CLS_java_lang_String);
            return rt_String_compareToIgnoreCase(a, b);
        }
    };
    static Cmp c;
    return &c;
}

int32_t rt_SB_codePointAt(McjObj* self, int32_t idx) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    int32_t n = static_cast<int32_t>(sb->buf.size());
    if (idx < 0 || idx >= n) mcj_throw_sioobe(idx, n);
    uint16_t c1 = static_cast<uint16_t>(sb->buf[static_cast<size_t>(idx)]);
    if (c1 >= 0xD800 && c1 <= 0xDBFF && idx + 1 < n) {
        uint16_t c2 = static_cast<uint16_t>(sb->buf[static_cast<size_t>(idx + 1)]);
        if (c2 >= 0xDC00 && c2 <= 0xDFFF) return 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
    }
    return c1;
}
int32_t rt_SB_codePointBefore(McjObj* self, int32_t idx) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    int32_t n = static_cast<int32_t>(sb->buf.size());
    int32_t i = idx - 1;
    if (i < 0 || i >= n) mcj_throw_sioobe(i, n);
    uint16_t c2 = static_cast<uint16_t>(sb->buf[static_cast<size_t>(i)]);
    if (c2 >= 0xDC00 && c2 <= 0xDFFF && i > 0) {
        uint16_t c1 = static_cast<uint16_t>(sb->buf[static_cast<size_t>(i - 1)]);
        if (c1 >= 0xD800 && c1 <= 0xDBFF) return 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
    }
    return c2;
}
int32_t rt_SB_codePointCount(McjObj* self, int32_t begin, int32_t end) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    int32_t n = static_cast<int32_t>(sb->buf.size());
    if (begin < 0 || end > n || begin > end) mcj_throw_ioobe();
    int32_t cnt = end - begin;
    for (int32_t i = begin; i < end - 1; ++i) {
        uint16_t c1 = static_cast<uint16_t>(sb->buf[static_cast<size_t>(i)]);
        uint16_t c2 = static_cast<uint16_t>(sb->buf[static_cast<size_t>(i + 1)]);
        if (c1 >= 0xD800 && c1 <= 0xDBFF && c2 >= 0xDC00 && c2 <= 0xDFFF) { --cnt; ++i; }
    }
    return cnt;
}
int32_t rt_SB_offsetByCodePoints(McjObj* self, int32_t idx, int32_t offset) {
    return rt_String_offsetByCodePoints(rt_SB_toString(self), idx, offset);
}
void rt_SB_trimToSize(McjObj* self) {
    auto* sb = static_cast<McjStringBuilder*>(mcj_check_null(self));
    sb->buf.shrink_to_fit();
    sync_sb_dtor(sb);
}

int32_t rt_Boolean_getBoolean(McjObj* name) {
    if (!name) return 0;
    auto* s = static_cast<McjString*>(name);
    if (s->data.empty()) return 0;
    McjObj* v = rt_System_getProperty(name);
    return v ? rt_Boolean_parseBoolean(v) : 0;
}
McjObj* rt_Byte_decode(McjObj* nm) {
    return rt_Byte_valueOf_B(static_cast<int32_t>(decode_integer_str(nm, -128, 127)));
}
McjObj* rt_Short_decode(McjObj* nm) {
    return rt_Short_valueOf_S(static_cast<int32_t>(decode_integer_str(nm, -32768, 32767)));
}

static McjString* cs_sub_to_str(McjObj* s, int32_t begin, int32_t end) {
    mcj_check_null(s);
    int32_t n = s->j_charSequenceLength();
    if (begin < 0 || begin > end || end > n) mcj_throw_ioobe("Range out of bounds");
    std::u16string sub(static_cast<size_t>(end - begin), u'\0');
    for (int32_t i = begin; i < end; ++i) {
        sub[static_cast<size_t>(i - begin)] = static_cast<char16_t>(s->j_charSequenceCharAt(i));
    }
    return mcj_str_from_u16_copy(sub.data(), sub.size());
}
int32_t rt_Integer_parseInt_CS(McjObj* s, int32_t begin, int32_t end, int32_t radix) {
    return static_cast<int32_t>(parse_signed_radix(cs_sub_to_str(s, begin, end), radix,
                                                   std::numeric_limits<int32_t>::min(),
                                                   std::numeric_limits<int32_t>::max()));
}
int32_t rt_Integer_parseUnsignedInt_CS(McjObj* s, int32_t begin, int32_t end, int32_t radix) {
    return static_cast<int32_t>(parse_unsigned_radix(cs_sub_to_str(s, begin, end), radix, 0xFFFFFFFFULL));
}
int64_t rt_Long_parseLong_CS(McjObj* s, int32_t begin, int32_t end, int32_t radix) {
    return parse_signed_radix(cs_sub_to_str(s, begin, end), radix,
                              std::numeric_limits<int64_t>::min(),
                              std::numeric_limits<int64_t>::max());
}
int64_t rt_Long_parseUnsignedLong_CS(McjObj* s, int32_t begin, int32_t end, int32_t radix) {
    return static_cast<int64_t>(parse_unsigned_radix(cs_sub_to_str(s, begin, end), radix,
                                                     std::numeric_limits<uint64_t>::max()));
}
McjObj* rt_Integer_getInteger_S(McjObj* nm) {
    if (!nm || static_cast<McjString*>(nm)->data.empty()) return nullptr;
    McjObj* v = rt_System_getProperty(nm);
    if (!v) return nullptr;
    try { return rt_Integer_decode(v); } catch (McjObj*) { return nullptr; }
}
McjObj* rt_Integer_getInteger_SI(McjObj* nm, int32_t val) {
    McjObj* r = rt_Integer_getInteger_S(nm);
    return r ? r : rt_Integer_valueOf_I(val);
}
McjObj* rt_Long_getLong_S(McjObj* nm) {
    if (!nm || static_cast<McjString*>(nm)->data.empty()) return nullptr;
    McjObj* v = rt_System_getProperty(nm);
    if (!v) return nullptr;
    try { return rt_Long_decode(v); } catch (McjObj*) { return nullptr; }
}
McjObj* rt_Long_getLong_SJ(McjObj* nm, int64_t val) {
    McjObj* r = rt_Long_getLong_S(nm);
    return r ? r : rt_Long_valueOf_J(val);
}

int32_t rt_Character_isTitleCase(int32_t c) {
    if (c < 0 || c > 0x10FFFF) return 0;
    return (c == 0x01C5 || c == 0x01C8 || c == 0x01CB || c == 0x01F2) ? 1 : 0;
}
int32_t rt_Character_toTitleCase(int32_t c) {
    if (c < 0 || c > 0x10FFFF) return c;
    return rt_Character_toUpperCase(c);
}
int32_t rt_Character_isDefined(int32_t c) {
    return (c >= 0 && c <= 0x10FFFF && !(c >= 0xFDD0 && c <= 0xFDEF) && (c & 0xFFFE) != 0xFFFE) ? 1 : 0;
}
int32_t rt_Character_isAlphabetic(int32_t c) { return (c >= 0 && c <= 0x10FFFF) ? rt_Character_isLetter(c) : 0; }
int32_t rt_Character_isIdeographic(int32_t c) { return (c >= 0x4E00 && c <= 0x9FFF) ? 1 : 0; }
int32_t rt_Character_isMirrored(int32_t c) {
    return (c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}' || c == '<' || c == '>') ? 1 : 0;
}
int32_t rt_Character_isIdentifierIgnorable(int32_t c) {
    if (c < 0 || c > 0x10FFFF) return 0;
    return ((c >= 0x0000 && c <= 0x0008) || (c >= 0x000E && c <= 0x001B) || (c >= 0x007F && c <= 0x009F)) ? 1 : 0;
}
int32_t rt_Character_getType(int32_t c) {
    if (c < 0 || c > 0x10FFFF) return 0; // UNASSIGNED
    if (c >= 'A' && c <= 'Z') return 1;  // UPPERCASE_LETTER
    if (c >= 'a' && c <= 'z') return 2;  // LOWERCASE_LETTER
    if (c >= '0' && c <= '9') return 9;  // DECIMAL_DIGIT_NUMBER
    if (c == ' ') return 12;             // SPACE_SEPARATOR
    if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return 15; // CONTROL
    if (c >= 0xD800 && c <= 0xDFFF) return 19; // SURROGATE
    if (rt_Character_isUpperCase(c)) return 1;
    if (rt_Character_isLowerCase(c)) return 2;
    if (rt_Character_isLetter(c)) return 5; // OTHER_LETTER
    if (rt_Character_isDigit(c)) return 9;
    return 24; // OTHER_PUNCTUATION fallback
}
int32_t rt_Character_getDirectionality(int32_t c) {
    if (c < 0 || c > 0x10FFFF) return -1; // DIRECTIONALITY_UNDEFINED
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return 0; // L
    if (c >= '0' && c <= '9') return 3; // EN
    if (c == ' ') return 12; // WS
    return 0;
}

int32_t rt_Math_ceilDiv_I(int32_t x, int32_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int32_t>::min() && y == -1) return x;
    int32_t q = x / y;
    if ((x ^ y) >= 0 && (q * y != x)) ++q;
    return q;
}
int64_t rt_Math_ceilDiv_JI(int64_t x, int32_t y) { return rt_Math_ceilDiv_J(x, static_cast<int64_t>(y)); }
int64_t rt_Math_ceilDiv_J(int64_t x, int64_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int64_t>::min() && y == -1) return x;
    int64_t q = x / y;
    if ((x ^ y) >= 0 && (q * y != x)) ++q;
    return q;
}
int32_t rt_Math_ceilMod_I(int32_t x, int32_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int32_t>::min() && y == -1) return 0;
    int32_t r = x % y;
    if ((x ^ y) >= 0 && r != 0) r -= y;
    return r;
}
int32_t rt_Math_ceilMod_JI(int64_t x, int32_t y) { return static_cast<int32_t>(rt_Math_ceilMod_J(x, static_cast<int64_t>(y))); }
int64_t rt_Math_ceilMod_J(int64_t x, int64_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int64_t>::min() && y == -1) return 0;
    int64_t r = x % y;
    if ((x ^ y) >= 0 && r != 0) r -= y;
    return r;
}
int32_t rt_Math_divideExact_I(int32_t x, int32_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int32_t>::min() && y == -1) mcj_throw_arith("integer overflow");
    return x / y;
}
int64_t rt_Math_divideExact_J(int64_t x, int64_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int64_t>::min() && y == -1) mcj_throw_arith("long overflow");
    return x / y;
}
int32_t rt_Math_floorDivExact_I(int32_t x, int32_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int32_t>::min() && y == -1) mcj_throw_arith("integer overflow");
    return rt_Math_floorDiv_I(x, y);
}
int64_t rt_Math_floorDivExact_J(int64_t x, int64_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int64_t>::min() && y == -1) mcj_throw_arith("long overflow");
    return rt_Math_floorDiv_J(x, y);
}
int32_t rt_Math_ceilDivExact_I(int32_t x, int32_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int32_t>::min() && y == -1) mcj_throw_arith("integer overflow");
    return rt_Math_ceilDiv_I(x, y);
}
int64_t rt_Math_ceilDivExact_J(int64_t x, int64_t y) {
    if (y == 0) mcj_throw_arith("/ by zero");
    if (x == std::numeric_limits<int64_t>::min() && y == -1) mcj_throw_arith("long overflow");
    return rt_Math_ceilDiv_J(x, y);
}
int64_t rt_Math_unsignedMultiplyHigh(int64_t x, int64_t y) {
    unsigned __int128 p = static_cast<unsigned __int128>(static_cast<uint64_t>(x)) *
                          static_cast<unsigned __int128>(static_cast<uint64_t>(y));
    return static_cast<int64_t>(p >> 64);
}

McjObj* rt_Objects_toIdentityString(McjObj* o) {
    mcj_check_null(o);
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s@%x", o->klass->dot_name, static_cast<uint32_t>(rt_System_identityHashCode(o)));
    return mcj_str_from_utf8(buf);
}
int64_t rt_Objects_checkIndex_J(int64_t idx, int64_t len) {
    if (idx < 0 || idx >= len) mcj_throw_ioobe("Index out of bounds");
    return idx;
}
int64_t rt_Objects_checkFromToIndex_J(int64_t from, int64_t to, int64_t len) {
    if (from < 0 || from > to || to > len) mcj_throw_ioobe("Range out of bounds");
    return from;
}
int64_t rt_Objects_checkFromIndexSize_J(int64_t from, int64_t size, int64_t len) {
    if ((len | from | size) < 0 || size > len - from) mcj_throw_ioobe("Range out of bounds");
    return from;
}
McjObj* rt_Objects_requireNonNull_Sup(McjObj* o, McjObj* sup) {
    if (o) return o;
    McjObj* msg = sup ? sup->j_get() : nullptr;
    mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_NullPointerException,
                                      msg ? static_cast<McjString*>(msg) : nullptr, nullptr));
}
McjObj* rt_Objects_requireNonNullElseGet(McjObj* o, McjObj* sup) {
    if (o) return o;
    if (!sup) mcj_throw_npe("supplier");
    McjObj* r = sup->j_get();
    if (!r) mcj_throw_npe("supplier.get()");
    return r;
}

// Pass 2E: Character CharSequence/char[] code point helpers & String.lines
int32_t rt_Character_codePointAt_CS(McjObj* cs, int32_t idx) {
    mcj_check_null(cs);
    int32_t n = cs->j_charSequenceLength();
    if (idx < 0 || idx >= n) mcj_throw_ioobe();
    uint16_t c1 = cs->j_charSequenceCharAt(idx);
    if (c1 >= 0xD800 && c1 <= 0xDBFF && idx + 1 < n) {
        uint16_t c2 = cs->j_charSequenceCharAt(idx + 1);
        if (c2 >= 0xDC00 && c2 <= 0xDFFF) return 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
    }
    return c1;
}
int32_t rt_Character_codePointBefore_CS(McjObj* cs, int32_t idx) {
    mcj_check_null(cs);
    int32_t n = cs->j_charSequenceLength();
    int32_t i = idx - 1;
    if (i < 0 || i >= n) mcj_throw_ioobe();
    uint16_t c2 = cs->j_charSequenceCharAt(i);
    if (c2 >= 0xDC00 && c2 <= 0xDFFF && i > 0) {
        uint16_t c1 = cs->j_charSequenceCharAt(i - 1);
        if (c1 >= 0xD800 && c1 <= 0xDBFF) return 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
    }
    return c2;
}
int32_t rt_Character_codePointCount_CS(McjObj* cs, int32_t begin, int32_t end) {
    mcj_check_null(cs);
    int32_t n = cs->j_charSequenceLength();
    if (begin < 0 || end > n || begin > end) mcj_throw_ioobe();
    int32_t cnt = end - begin;
    for (int32_t i = begin; i < end - 1; ++i) {
        uint16_t c1 = cs->j_charSequenceCharAt(i);
        uint16_t c2 = cs->j_charSequenceCharAt(i + 1);
        if (c1 >= 0xD800 && c1 <= 0xDBFF && c2 >= 0xDC00 && c2 <= 0xDFFF) { --cnt; ++i; }
    }
    return cnt;
}
int32_t rt_Character_offsetByCodePoints_CS(McjObj* cs, int32_t idx, int32_t offset) {
    return rt_String_offsetByCodePoints(cs_sub_to_str(cs, 0, mcj_check_null(cs)->j_charSequenceLength()), idx, offset);
}
int32_t rt_Character_codePointAt_CII(McjObj* arr_obj, int32_t idx, int32_t limit) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr_obj));
    if (idx < 0 || idx >= limit || limit > a->length) mcj_throw_ioobe();
    uint16_t c1 = a->elems[static_cast<size_t>(idx)];
    if (c1 >= 0xD800 && c1 <= 0xDBFF && idx + 1 < limit) {
        uint16_t c2 = a->elems[static_cast<size_t>(idx + 1)];
        if (c2 >= 0xDC00 && c2 <= 0xDFFF) return 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
    }
    return c1;
}
int32_t rt_Character_codePointAt_C(McjObj* arr_obj, int32_t idx) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr_obj));
    return rt_Character_codePointAt_CII(arr_obj, idx, a->length);
}
int32_t rt_Character_codePointBefore_CII(McjObj* arr_obj, int32_t idx, int32_t start) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr_obj));
    if (idx <= start || start < 0 || idx > a->length) mcj_throw_ioobe();
    int32_t i = idx - 1;
    uint16_t c2 = a->elems[static_cast<size_t>(i)];
    if (c2 >= 0xDC00 && c2 <= 0xDFFF && i > start) {
        uint16_t c1 = a->elems[static_cast<size_t>(i - 1)];
        if (c1 >= 0xD800 && c1 <= 0xDBFF) return 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
    }
    return c2;
}
int32_t rt_Character_codePointBefore_C(McjObj* arr_obj, int32_t idx) {
    return rt_Character_codePointBefore_CII(arr_obj, idx, 0);
}
int32_t rt_Character_codePointCount_C(McjObj* arr_obj, int32_t off, int32_t count) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr_obj));
    if (off < 0 || count < 0 || off > a->length - count) mcj_throw_ioobe();
    int32_t cnt = count;
    int32_t end = off + count;
    for (int32_t i = off; i < end - 1; ++i) {
        uint16_t c1 = a->elems[static_cast<size_t>(i)];
        uint16_t c2 = a->elems[static_cast<size_t>(i + 1)];
        if (c1 >= 0xD800 && c1 <= 0xDBFF && c2 >= 0xDC00 && c2 <= 0xDFFF) { --cnt; ++i; }
    }
    return cnt;
}
McjObj* rt_String_lines(McjObj* self) {
    auto* s = static_cast<McjString*>(mcj_check_null(self));
    McjObj* list = mcj_new_ArrayList();
    rt_List_init(list);
    McjGcKeep _ks(s), _kl(list);
    size_t i = 0, n = s->data.size();
    while (i < n) {
        size_t start = i;
        while (i < n && s->data[i] != u'\n' && s->data[i] != u'\r') ++i;
        rt_Collection_add(list, mcj_str_from_u16_copy(s->data.data() + start, i - start));
        if (i < n) {
            if (s->data[i] == u'\r' && i + 1 < n && s->data[i + 1] == u'\n') i += 2;
            else ++i;
        }
    }
    return rt_Collection_stream(list);
}

// Milestone 3: Character Unicode identifier & UnicodeBlock support
int32_t rt_Character_isUnicodeIdentifierStart(int32_t cp) {
    if (cp < 0 || cp > 0x10FFFF) return 0;
    return rt_Character_isLetter(cp);
}
int32_t rt_Character_isUnicodeIdentifierPart(int32_t cp) {
    if (cp < 0 || cp > 0x10FFFF) return 0;
    return (rt_Character_isLetterOrDigit(cp) || cp == '_' || rt_Character_isIdentifierIgnorable(cp)) ? 1 : 0;
}

namespace {
struct McjUnicodeBlockObj : McjObj {
    const char* name;
    explicit McjUnicodeBlockObj(const char* n) : McjObj(&MCJ_CLS_java_lang_Character_UnicodeBlock), name(n) {}
    McjString* j_toString() override { return mcj_str_from_utf8(name); }
};
} // namespace

McjObj* mcj_unicode_block_basic_latin() { static McjUnicodeBlockObj b("BASIC_LATIN"); return &b; }
McjObj* mcj_unicode_block_latin_1_supplement() { static McjUnicodeBlockObj b("LATIN_1_SUPPLEMENT"); return &b; }
McjObj* mcj_unicode_block_general_punctuation() { static McjUnicodeBlockObj b("GENERAL_PUNCTUATION"); return &b; }
McjObj* mcj_unicode_block_cjk() { static McjUnicodeBlockObj b("CJK_UNIFIED_IDEOGRAPHS"); return &b; }
McjObj* mcj_unicode_block_high_surrogates() { static McjUnicodeBlockObj b("HIGH_SURROGATES"); return &b; }
McjObj* mcj_unicode_block_high_pua_surrogates() { static McjUnicodeBlockObj b("HIGH_PRIVATE_USE_SURROGATES"); return &b; }
McjObj* mcj_unicode_block_low_surrogates() { static McjUnicodeBlockObj b("LOW_SURROGATES"); return &b; }
McjObj* mcj_unicode_block_pua() { static McjUnicodeBlockObj b("PRIVATE_USE_AREA"); return &b; }
McjObj* mcj_unicode_block_specials() { static McjUnicodeBlockObj b("SPECIALS"); return &b; }

McjObj* rt_Character_UnicodeBlock_of_I(int32_t cp) {
    if (cp < 0 || cp > 0x10FFFF) mcj_throw_iae("Not a valid Unicode code point");
    if (cp <= 0x007F) return mcj_unicode_block_basic_latin();
    if (cp <= 0x00FF) return mcj_unicode_block_latin_1_supplement();
    if (cp >= 0x2000 && cp <= 0x206F) return mcj_unicode_block_general_punctuation();
    if (cp >= 0x4E00 && cp <= 0x9FFF) return mcj_unicode_block_cjk();
    if (cp >= 0xD800 && cp <= 0xDB7F) return mcj_unicode_block_high_surrogates();
    if (cp >= 0xDB80 && cp <= 0xDBFF) return mcj_unicode_block_high_pua_surrogates();
    if (cp >= 0xDC00 && cp <= 0xDFFF) return mcj_unicode_block_low_surrogates();
    if (cp >= 0xE000 && cp <= 0xF8FF) return mcj_unicode_block_pua();
    if (cp >= 0xFFF0 && cp <= 0xFFFF) return mcj_unicode_block_specials();
    return nullptr;
}
McjObj* rt_Character_UnicodeBlock_of_C(int32_t c) {
    return rt_Character_UnicodeBlock_of_I(c & 0xFFFF);
}
