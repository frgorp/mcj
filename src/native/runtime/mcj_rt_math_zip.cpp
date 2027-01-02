#include "mcj_rt.h"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// ===========================================================================
// Arbitrary-precision signed integer value (sign-magnitude, base 2^32 LE)
// ===========================================================================
struct BigVal {
    int32_t sign = 0; // -1, 0, +1
    std::vector<uint32_t> mag;

    void normalize() {
        while (!mag.empty() && mag.back() == 0) mag.pop_back();
        if (mag.empty()) sign = 0;
    }

    bool is_zero() const { return sign == 0; }

    static BigVal from_u64(uint64_t v) {
        BigVal r;
        if (v == 0) return r;
        r.sign = 1;
        r.mag.push_back(static_cast<uint32_t>(v & 0xFFFFFFFFu));
        uint32_t hi = static_cast<uint32_t>(v >> 32);
        if (hi) r.mag.push_back(hi);
        return r;
    }

    static BigVal from_i64(int64_t v) {
        if (v == 0) return {};
        if (v > 0) return from_u64(static_cast<uint64_t>(v));
        uint64_t uv = ~static_cast<uint64_t>(v) + 1ULL;
        BigVal r = from_u64(uv);
        r.sign = -1;
        return r;
    }

    static int cmp_mag(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
        for (size_t i = a.size(); i-- > 0;) {
            if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
        }
        return 0;
    }

    static std::vector<uint32_t> add_mag(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        size_t n = std::max(a.size(), b.size());
        std::vector<uint32_t> r(n, 0);
        uint64_t carry = 0;
        for (size_t i = 0; i < n; ++i) {
            uint64_t sum = carry;
            if (i < a.size()) sum += a[i];
            if (i < b.size()) sum += b[i];
            r[i] = static_cast<uint32_t>(sum & 0xFFFFFFFFu);
            carry = sum >> 32;
        }
        if (carry) r.push_back(static_cast<uint32_t>(carry));
        return r;
    }

    // Assumes a >= b
    static std::vector<uint32_t> sub_mag(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        std::vector<uint32_t> r(a.size(), 0);
        int64_t borrow = 0;
        for (size_t i = 0; i < a.size(); ++i) {
            int64_t diff = static_cast<int64_t>(a[i]) - (i < b.size() ? static_cast<int64_t>(b[i]) : 0) - borrow;
            if (diff < 0) {
                diff += (1LL << 32);
                borrow = 1;
            } else {
                borrow = 0;
            }
            r[i] = static_cast<uint32_t>(diff);
        }
        while (!r.empty() && r.back() == 0) r.pop_back();
        return r;
    }

    static std::vector<uint32_t> mul_mag(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        if (a.empty() || b.empty()) return {};
        std::vector<uint32_t> r(a.size() + b.size(), 0);
        for (size_t i = 0; i < a.size(); ++i) {
            uint64_t carry = 0;
            uint64_t ai = a[i];
            for (size_t j = 0; j < b.size(); ++j) {
                uint64_t cur = r[i + j] + ai * b[j] + carry;
                r[i + j] = static_cast<uint32_t>(cur & 0xFFFFFFFFu);
                carry = cur >> 32;
            }
            if (carry) r[i + b.size()] = static_cast<uint32_t>(carry);
        }
        while (!r.empty() && r.back() == 0) r.pop_back();
        return r;
    }

    static std::vector<uint32_t> mul_add_u32(const std::vector<uint32_t>& a, uint32_t mul, uint32_t add) {
        std::vector<uint32_t> r(a.size(), 0);
        uint64_t carry = add;
        for (size_t i = 0; i < a.size(); ++i) {
            uint64_t cur = static_cast<uint64_t>(a[i]) * mul + carry;
            r[i] = static_cast<uint32_t>(cur & 0xFFFFFFFFu);
            carry = cur >> 32;
        }
        if (carry) r.push_back(static_cast<uint32_t>(carry));
        while (!r.empty() && r.back() == 0) r.pop_back();
        return r;
    }

    static uint32_t div_mag_u32(const std::vector<uint32_t>& a, uint32_t d, std::vector<uint32_t>& q) {
        q.assign(a.size(), 0);
        uint64_t rem = 0;
        for (size_t i = a.size(); i-- > 0;) {
            uint64_t cur = (rem << 32) | a[i];
            q[i] = static_cast<uint32_t>(cur / d);
            rem = cur % d;
        }
        while (!q.empty() && q.back() == 0) q.pop_back();
        return static_cast<uint32_t>(rem);
    }

    // Knuth Algorithm D (unsigned base 2^32 LE). Assumes !v.empty().
    static std::pair<std::vector<uint32_t>, std::vector<uint32_t>>
    divmod_mag(const std::vector<uint32_t>& u_in, const std::vector<uint32_t>& v_in) {
        int c = cmp_mag(u_in, v_in);
        if (c < 0) return {{}, u_in};
        if (c == 0) return {{1u}, {}};
        if (v_in.size() == 1) {
            std::vector<uint32_t> q;
            uint32_t rem = div_mag_u32(u_in, v_in[0], q);
            std::vector<uint32_t> r;
            if (rem) r.push_back(rem);
            return {std::move(q), std::move(r)};
        }

        size_t n = v_in.size();
        size_t m = u_in.size() - n;
        int s = std::countl_zero(v_in[n - 1]);

        std::vector<uint32_t> vn(n, 0);
        if (s > 0) {
            for (size_t i = n - 1; i > 0; --i) {
                vn[i] = (v_in[i] << s) | (v_in[i - 1] >> (32 - s));
            }
            vn[0] = v_in[0] << s;
        } else {
            vn = v_in;
        }

        std::vector<uint32_t> un(u_in.size() + 1, 0);
        if (s > 0) {
            un[u_in.size()] = u_in[u_in.size() - 1] >> (32 - s);
            for (size_t i = u_in.size() - 1; i > 0; --i) {
                un[i] = (u_in[i] << s) | (u_in[i - 1] >> (32 - s));
            }
            un[0] = u_in[0] << s;
        } else {
            std::copy(u_in.begin(), u_in.end(), un.begin());
        }

        constexpr uint64_t BASE = 1ULL << 32;
        std::vector<uint32_t> q(m + 1, 0);

        for (size_t jj = m + 1; jj-- > 0;) {
            uint64_t num = (static_cast<uint64_t>(un[jj + n]) << 32) | un[jj + n - 1];
            uint64_t qhat = num / vn[n - 1];
            uint64_t rhat = num % vn[n - 1];
            while (qhat >= BASE || qhat * vn[n - 2] > BASE * rhat + un[jj + n - 2]) {
                --qhat;
                rhat += vn[n - 1];
                if (rhat >= BASE) break;
            }

            int64_t k = 0;
            int64_t t = 0;
            for (size_t i = 0; i < n; ++i) {
                uint64_t p = qhat * vn[i];
                t = static_cast<int64_t>(un[jj + i]) - k - static_cast<int64_t>(p & 0xFFFFFFFFu);
                un[jj + i] = static_cast<uint32_t>(t);
                k = static_cast<int64_t>(p >> 32) - (t >> 32);
            }
            t = static_cast<int64_t>(un[jj + n]) - k;
            un[jj + n] = static_cast<uint32_t>(t);

            q[jj] = static_cast<uint32_t>(qhat);
            if (t < 0) {
                --q[jj];
                uint64_t carry = 0;
                for (size_t i = 0; i < n; ++i) {
                    uint64_t sum = static_cast<uint64_t>(un[jj + i]) + vn[i] + carry;
                    un[jj + i] = static_cast<uint32_t>(sum);
                    carry = sum >> 32;
                }
                un[jj + n] = static_cast<uint32_t>(un[jj + n] + carry);
            }
        }

        std::vector<uint32_t> r(n, 0);
        if (s > 0) {
            for (size_t i = 0; i < n - 1; ++i) {
                r[i] = (un[i] >> s) | (un[i + 1] << (32 - s));
            }
            r[n - 1] = un[n - 1] >> s;
        } else {
            std::copy(un.begin(), un.begin() + static_cast<ptrdiff_t>(n), r.begin());
        }

        while (!q.empty() && q.back() == 0) q.pop_back();
        while (!r.empty() && r.back() == 0) r.pop_back();
        return {std::move(q), std::move(r)};
    }

    static std::vector<uint32_t> shl_mag(const std::vector<uint32_t>& a, size_t n) {
        if (a.empty() || n == 0) return a;
        size_t word_shift = n / 32;
        int bit_shift = static_cast<int>(n % 32);
        std::vector<uint32_t> r(a.size() + word_shift + (bit_shift ? 1 : 0), 0);
        if (bit_shift == 0) {
            std::copy(a.begin(), a.end(), r.begin() + static_cast<ptrdiff_t>(word_shift));
        } else {
            uint32_t carry = 0;
            for (size_t i = 0; i < a.size(); ++i) {
                r[i + word_shift] = (a[i] << bit_shift) | carry;
                carry = a[i] >> (32 - bit_shift);
            }
            if (carry) r[a.size() + word_shift] = carry;
        }
        while (!r.empty() && r.back() == 0) r.pop_back();
        return r;
    }

    static std::vector<uint32_t> shr_mag(const std::vector<uint32_t>& a, size_t n, bool* lost_bits = nullptr) {
        if (lost_bits) *lost_bits = false;
        if (a.empty() || n == 0) return a;
        size_t word_shift = n / 32;
        int bit_shift = static_cast<int>(n % 32);
        if (word_shift >= a.size()) {
            if (lost_bits) *lost_bits = true;
            return {};
        }
        if (lost_bits) {
            for (size_t i = 0; i < word_shift; ++i) {
                if (a[i] != 0) { *lost_bits = true; break; }
            }
            if (!*lost_bits && bit_shift > 0 && (a[word_shift] & ((1u << bit_shift) - 1u)) != 0) {
                *lost_bits = true;
            }
        }
        std::vector<uint32_t> r(a.size() - word_shift, 0);
        if (bit_shift == 0) {
            std::copy(a.begin() + static_cast<ptrdiff_t>(word_shift), a.end(), r.begin());
        } else {
            for (size_t i = word_shift; i < a.size(); ++i) {
                uint32_t lo = a[i] >> bit_shift;
                uint32_t hi = (i + 1 < a.size()) ? (a[i + 1] << (32 - bit_shift)) : 0u;
                r[i - word_shift] = lo | hi;
            }
        }
        while (!r.empty() && r.back() == 0) r.pop_back();
        return r;
    }

    int compare(const BigVal& o) const {
        if (sign != o.sign) return sign < o.sign ? -1 : 1;
        if (sign == 0) return 0;
        return sign * cmp_mag(mag, o.mag);
    }

    BigVal negate() const {
        BigVal r = *this;
        r.sign = -r.sign;
        return r;
    }

    BigVal abs() const {
        BigVal r = *this;
        if (r.sign < 0) r.sign = 1;
        return r;
    }

    BigVal add(const BigVal& o) const {
        if (sign == 0) return o;
        if (o.sign == 0) return *this;
        BigVal r;
        if (sign == o.sign) {
            r.sign = sign;
            r.mag = add_mag(mag, o.mag);
        } else {
            int c = cmp_mag(mag, o.mag);
            if (c == 0) return {};
            if (c > 0) {
                r.sign = sign;
                r.mag = sub_mag(mag, o.mag);
            } else {
                r.sign = o.sign;
                r.mag = sub_mag(o.mag, mag);
            }
        }
        r.normalize();
        return r;
    }

    BigVal sub(const BigVal& o) const { return add(o.negate()); }

    BigVal mul(const BigVal& o) const {
        if (sign == 0 || o.sign == 0) return {};
        BigVal r;
        r.sign = sign * o.sign;
        r.mag = mul_mag(mag, o.mag);
        r.normalize();
        return r;
    }

    std::pair<BigVal, BigVal> divmod(const BigVal& o) const {
        if (o.is_zero()) mcj_throw_arith("BigInteger divide by zero");
        if (is_zero()) return {{}, {}};
        auto [qm, rm] = divmod_mag(mag, o.mag);
        BigVal q, r;
        q.mag = std::move(qm);
        q.sign = q.mag.empty() ? 0 : (sign * o.sign);
        r.mag = std::move(rm);
        r.sign = r.mag.empty() ? 0 : sign;
        return {std::move(q), std::move(r)};
    }

    BigVal mod(const BigVal& m) const {
        if (m.sign <= 0) mcj_throw_arith("BigInteger: modulus not positive");
        BigVal r = divmod(m).second;
        if (r.sign < 0) r = r.add(m);
        return r;
    }

    // Two's complement word access (infinite sign extension)
    size_t first_nonzero_word() const {
        for (size_t i = 0; i < mag.size(); ++i) {
            if (mag[i] != 0) return i;
        }
        return mag.size();
    }

    uint32_t twos_word(size_t idx) const {
        if (sign == 0) return 0u;
        if (idx >= mag.size()) return sign < 0 ? 0xFFFFFFFFu : 0u;
        uint32_t w = mag[idx];
        if (sign > 0) return w;
        size_t fnz = first_nonzero_word();
        if (idx <= fnz) return static_cast<uint32_t>(0u - w);
        return ~w;
    }

    static BigVal from_twos_words(std::vector<uint32_t> words, bool negative) {
        BigVal r;
        if (!negative) {
            r.mag = std::move(words);
            r.sign = 1;
            r.normalize();
            return r;
        }
        // Negate two's complement
        uint64_t carry = 1;
        for (uint32_t& w : words) {
            uint64_t cur = static_cast<uint64_t>(~w) + carry;
            w = static_cast<uint32_t>(cur);
            carry = cur >> 32;
        }
        if (carry) words.push_back(static_cast<uint32_t>(carry));
        r.mag = std::move(words);
        r.sign = -1;
        r.normalize();
        return r;
    }

    template <typename Op>
    static BigVal bitwise(const BigVal& a, const BigVal& b, Op op) {
        size_t n = std::max(a.mag.size(), b.mag.size());
        std::vector<uint32_t> words(n);
        for (size_t i = 0; i < n; ++i) {
            words[i] = op(a.twos_word(i), b.twos_word(i));
        }
        uint32_t sign_word = op(a.sign < 0 ? 0xFFFFFFFFu : 0u, b.sign < 0 ? 0xFFFFFFFFu : 0u);
        return from_twos_words(std::move(words), sign_word != 0u);
    }

    BigVal shift_left(int32_t n) const {
        if (sign == 0 || n == 0) return *this;
        if (n < 0) {
            if (n == std::numeric_limits<int32_t>::min()) {
                return shift_right(std::numeric_limits<int32_t>::max()).shift_right(1);
            }
            return shift_right(-n);
        }
        BigVal r;
        r.sign = sign;
        r.mag = shl_mag(mag, static_cast<size_t>(n));
        r.normalize();
        return r;
    }

    BigVal shift_right(int32_t n) const {
        if (sign == 0 || n == 0) return *this;
        if (n < 0) {
            if (n == std::numeric_limits<int32_t>::min()) {
                mcj_throw_arith("Shift distance overflow");
            }
            return shift_left(-n);
        }
        bool lost = false;
        BigVal r;
        r.mag = shr_mag(mag, static_cast<size_t>(n), &lost);
        if (sign < 0 && lost) {
            r.mag = add_mag(r.mag, {1u});
        }
        r.sign = r.mag.empty() ? 0 : sign;
        return r;
    }

    static int32_t mag_bit_length(const std::vector<uint32_t>& m) {
        if (m.empty()) return 0;
        return static_cast<int32_t>((m.size() - 1) * 32 + (32 - std::countl_zero(m.back())));
    }

    int32_t bit_length() const {
        if (sign == 0) return 0;
        if (sign > 0) return mag_bit_length(mag);
        return mag_bit_length(sub_mag(mag, {1u}));
    }

    int32_t bit_count() const {
        if (sign == 0) return 0;
        const std::vector<uint32_t> tmp = (sign < 0) ? sub_mag(mag, {1u}) : std::vector<uint32_t>{};
        const auto& src = (sign < 0) ? tmp : mag;
        int32_t total = 0;
        for (uint32_t w : src) total += std::popcount(w);
        return total;
    }

    bool test_bit(int32_t n) const {
        if (n < 0) mcj_throw_arith("Negative bit address");
        uint32_t w = twos_word(static_cast<size_t>(n) / 32);
        return ((w >> (n % 32)) & 1u) != 0;
    }

    int32_t lowest_set_bit() const {
        if (sign == 0) return -1;
        size_t fnz = first_nonzero_word();
        return static_cast<int32_t>(fnz * 32 + std::countr_zero(mag[fnz]));
    }

    int64_t to_i64() const {
        uint64_t lo = twos_word(0);
        uint64_t hi = twos_word(1);
        return static_cast<int64_t>(lo | (hi << 32));
    }

    template <typename FloatT, typename BitsT, int32_t MantBits, int32_t ExpBias>
    FloatT to_ieee_float() const {
        if (sign == 0 || mag.empty()) return static_cast<FloatT>(0);
        int32_t bl = mag_bit_length(mag);
        const int32_t prec = MantBits + 1; // including implicit leading 1
        if (bl > ExpBias + 1) {
            return sign < 0 ? -std::numeric_limits<FloatT>::infinity()
                            : std::numeric_limits<FloatT>::infinity();
        }
        if (bl <= prec) {
            uint64_t v = mag[0];
            if (mag.size() > 1) v |= static_cast<uint64_t>(mag[1]) << 32;
            FloatT f = static_cast<FloatT>(v);
            return sign < 0 ? -f : f;
        }
        int32_t shift = bl - (prec + 1); // >= 0; keep prec bits + 1 round bit
        size_t sw = static_cast<size_t>(shift) / 32;
        int32_t sb = shift % 32;
        auto word_at = [&](size_t i) -> uint64_t {
            return i < mag.size() ? static_cast<uint64_t>(mag[i]) : 0ULL;
        };
        uint64_t top = 0;
        if (sb == 0) {
            top = word_at(sw) | (word_at(sw + 1) << 32);
        } else {
            top = (word_at(sw) >> sb) | (word_at(sw + 1) << (32 - sb));
            if (sw + 2 < mag.size()) top |= word_at(sw + 2) << (64 - sb);
        }
        uint64_t sig = top >> 1;
        bool round_bit = (top & 1ULL) != 0;
        bool sticky = (sb > 0) && ((word_at(sw) & ((1ULL << sb) - 1ULL)) != 0);
        if (!sticky) {
            for (size_t i = 0; i < sw; ++i) {
                if (mag[i] != 0) { sticky = true; break; }
            }
        }
        if (round_bit && (sticky || (sig & 1ULL) != 0)) {
            ++sig;
            if (sig == (1ULL << prec)) {
                sig >>= 1;
                ++bl;
                if (bl > ExpBias + 1) {
                    return sign < 0 ? -std::numeric_limits<FloatT>::infinity()
                                    : std::numeric_limits<FloatT>::infinity();
                }
            }
        }
        BitsT sign_bit = (sign < 0) ? (static_cast<BitsT>(1) << (sizeof(BitsT) * 8 - 1)) : 0;
        BitsT exp_bits = static_cast<BitsT>(bl - 1 + ExpBias) << MantBits;
        BitsT frac_bits = static_cast<BitsT>(sig & ((1ULL << MantBits) - 1ULL));
        BitsT bits = sign_bit | exp_bits | frac_bits;
        FloatT f = 0;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }

    float to_float() const { return to_ieee_float<float, uint32_t, 23, 127>(); }
    double to_double() const { return to_ieee_float<double, uint64_t, 52, 1023>(); }

    std::string to_string(int32_t radix) const {
        if (radix < 2 || radix > 36) radix = 10;
        if (sign == 0) return "0";
        static const char* DIGITS = "0123456789abcdefghijklmnopqrstuvwxyz";
        // Compute largest power of radix fitting in uint32_t
        uint32_t chunk_base = 1;
        int chunk_digits = 0;
        uint32_t ur = static_cast<uint32_t>(radix);
        while (chunk_base <= std::numeric_limits<uint32_t>::max() / ur) {
            chunk_base *= ur;
            ++chunk_digits;
        }
        std::vector<uint32_t> cur = mag;
        std::vector<uint32_t> chunks;
        while (!cur.empty()) {
            std::vector<uint32_t> q;
            uint32_t rem = div_mag_u32(cur, chunk_base, q);
            chunks.push_back(rem);
            cur = std::move(q);
        }
        std::string out;
        if (sign < 0) out.push_back('-');
        for (size_t i = chunks.size(); i-- > 0;) {
            uint32_t v = chunks[i];
            std::string part;
            if (v == 0) {
                part = "0";
            } else {
                while (v > 0) {
                    part.push_back(DIGITS[v % ur]);
                    v /= ur;
                }
                std::reverse(part.begin(), part.end());
            }
            if (i + 1 < chunks.size() && static_cast<int>(part.size()) < chunk_digits) {
                out.append(static_cast<size_t>(chunk_digits - static_cast<int>(part.size())), '0');
            }
            out += part;
        }
        return out;
    }

    static BigVal parse_string(const std::string& s, int32_t radix) {
        if (radix < 2 || radix > 36) mcj_throw_nfe("Radix out of range");
        if (s.empty()) mcj_throw_nfe("Zero length BigInteger");
        size_t i = 0;
        int32_t sgn = 1;
        if (s[0] == '-' || s[0] == '+') {
            if (s[0] == '-') sgn = -1;
            i = 1;
            if (i == s.size()) mcj_throw_nfe("Zero length BigInteger");
        }
        std::vector<uint32_t> mag;
        for (; i < s.size(); ++i) {
            char c = s[i];
            int32_t d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'z') d = 10 + (c - 'a');
            else if (c >= 'A' && c <= 'Z') d = 10 + (c - 'A');
            if (d < 0 || d >= radix) mcj_throw_nfe(("For input string: \"" + s + "\"").c_str());
            mag = mul_add_u32(mag, static_cast<uint32_t>(radix), static_cast<uint32_t>(d));
        }
        BigVal r;
        r.mag = std::move(mag);
        r.sign = r.mag.empty() ? 0 : sgn;
        return r;
    }

    static BigVal pow10(int32_t k) {
        if (k <= 0) return from_i64(1);
        BigVal base = from_i64(10);
        BigVal res = from_i64(1);
        int32_t e = k;
        while (e > 0) {
            if (e & 1) res = res.mul(base);
            e >>= 1;
            if (e > 0) base = base.mul(base);
        }
        return res;
    }

    BigVal pow_u32(int32_t exp) const {
        if (exp < 0) mcj_throw_arith("Negative exponent");
        if (exp == 0) return from_i64(1);
        if (is_zero()) return {};
        BigVal base = *this;
        BigVal res = from_i64(1);
        int32_t e = exp;
        while (e > 0) {
            if (e & 1) res = res.mul(base);
            e >>= 1;
            if (e > 0) base = base.mul(base);
        }
        return res;
    }

    static BigVal gcd(BigVal a, BigVal b) {
        a = a.abs();
        b = b.abs();
        while (!b.is_zero()) {
            BigVal r = a.divmod(b).second;
            a = std::move(b);
            b = std::move(r);
        }
        return a;
    }

    BigVal mod_inverse(const BigVal& m) const {
        if (m.sign <= 0) mcj_throw_arith("BigInteger: modulus not positive");
        BigVal one = from_i64(1);
        if (m.compare(one) == 0) return {};
        BigVal old_r = m, r = mod(m);
        BigVal old_t = {}, t = one;
        while (!r.is_zero()) {
            auto [q, nr] = old_r.divmod(r);
            old_r = std::move(r);
            r = std::move(nr);
            BigVal nt = old_t.sub(q.mul(t));
            old_t = std::move(t);
            t = std::move(nt);
        }
        if (old_r.compare(one) != 0) mcj_throw_arith("BigInteger not invertible.");
        if (old_t.sign < 0) old_t = old_t.add(m);
        return old_t;
    }

    BigVal mod_pow(const BigVal& exp, const BigVal& m) const {
        if (m.sign <= 0) mcj_throw_arith("BigInteger: modulus not positive");
        BigVal one = from_i64(1);
        if (m.compare(one) == 0) return {};
        if (exp.is_zero()) return one;
        bool neg_exp = exp.sign < 0;
        BigVal base = neg_exp ? mod_inverse(m) : mod(m);
        BigVal e = exp.abs();
        BigVal res = one;
        int32_t bl = e.bit_length();
        for (int32_t i = bl - 1; i >= 0; --i) {
            res = res.mul(res).mod(m);
            if (e.test_bit(i)) res = res.mul(base).mod(m);
        }
        return res;
    }

    bool is_probable_prime(int32_t certainty) const {
        if (certainty <= 0) return true;
        if (sign <= 0) return false;
        BigVal two = from_i64(2);
        if (compare(from_i64(1)) <= 0) return false;
        static const uint32_t SMALL[] = {
            2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37,
            41, 43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97
        };
        for (uint32_t p : SMALL) {
            BigVal bp = from_u64(p);
            int c = compare(bp);
            if (c == 0) return true;
            if (c < 0) return false;
            std::vector<uint32_t> q;
            if (div_mag_u32(mag, p, q) == 0) return false;
        }
        // Write n - 1 = d * 2^s
        BigVal one = from_i64(1);
        BigVal n_minus_1 = sub(one);
        int32_t s = n_minus_1.lowest_set_bit();
        BigVal d = n_minus_1.shift_right(s);

        int rounds = std::max(12, std::min(50, (certainty + 1) / 2));
        uint64_t seed = 0x9E3779B97F4A7C15ULL;
        for (int i = 0; i < rounds; ++i) {
            BigVal a;
            if (i < static_cast<int>(sizeof(SMALL) / sizeof(SMALL[0]))) {
                a = from_u64(SMALL[i]);
            } else {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                a = from_u64((seed % 1000000ULL) + 3ULL);
            }
            if (a.compare(n_minus_1) >= 0) continue;
            BigVal x = a.mod_pow(d, *this);
            if (x.compare(one) == 0 || x.compare(n_minus_1) == 0) continue;
            bool composite = true;
            for (int32_t r = 1; r < s; ++r) {
                x = x.mul(x).mod(*this);
                if (x.compare(n_minus_1) == 0) {
                    composite = false;
                    break;
                }
            }
            if (composite) return false;
        }
        return true;
    }

    static BigVal from_twos_bytes(const int8_t* bytes, size_t len) {
        if (len == 0) mcj_throw_nfe("Zero length BigInteger");
        bool neg = (bytes[0] < 0);
        size_t nwords = (len + 3) / 4;
        std::vector<uint32_t> words(nwords, 0);
        for (size_t i = 0; i < len; ++i) {
            size_t bi = len - 1 - i;
            words[i / 4] |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[bi])) << ((i % 4) * 8);
        }
        if (neg && (len % 4) != 0) {
            size_t rem_bits = (len % 4) * 8;
            words[nwords - 1] |= ~((1u << rem_bits) - 1u);
        }
        return from_twos_words(std::move(words), neg);
    }

    std::vector<int8_t> to_twos_bytes() const {
        int32_t nbits = bit_length() + 1;
        int32_t nbytes = (nbits + 7) / 8;
        std::vector<int8_t> out(static_cast<size_t>(nbytes), 0);
        for (int32_t i = 0; i < nbytes; ++i) {
            uint32_t w = twos_word(static_cast<size_t>(i) / 4);
            out[static_cast<size_t>(nbytes - 1 - i)] = static_cast<int8_t>((w >> ((i % 4) * 8)) & 0xFFu);
        }
        return out;
    }
};

struct McjBigIntegerObj : McjNumber {
    BigVal val;
    McjBigIntegerObj() : McjNumber(&MCJ_CLS_java_math_BigInteger) {}
    explicit McjBigIntegerObj(BigVal v) : McjNumber(&MCJ_CLS_java_math_BigInteger), val(std::move(v)) {}

    int32_t num_int_value() const override { return static_cast<int32_t>(val.twos_word(0)); }
    int64_t num_long_value() const override { return val.to_i64(); }
    float num_float_value() const override { return val.to_float(); }
    double num_double_value() const override { return val.to_double(); }

    McjString* j_toString() override { return mcj_str_from_utf8(val.to_string(10)); }
    bool j_equals(McjObj* other) override {
        if (!other || other->klass->cls_id != MCJ_CID_BIG_INTEGER) return false;
        return val.compare(static_cast<McjBigIntegerObj*>(other)->val) == 0;
    }
    int32_t j_hashCode() override {
        uint32_t h = 0;
        for (size_t i = val.mag.size(); i-- > 0;) {
            h = h * 31u + val.mag[i];
        }
        return static_cast<int32_t>(h) * val.sign;
    }
    int32_t j_compareTo(McjObj* other) override {
        mcj_check_null(other);
        if (other->klass->cls_id != MCJ_CID_BIG_INTEGER) {
            mcj_throw_class_cast(other->klass, &MCJ_CLS_java_math_BigInteger);
        }
        return val.compare(static_cast<McjBigIntegerObj*>(other)->val);
    }
};

inline const BigVal& bi_val(McjObj* o) {
    return static_cast<McjBigIntegerObj*>(mcj_check_null(o))->val;
}
inline McjObj* make_bi(BigVal v) {
    return mcj_alloc<McjBigIntegerObj>(std::move(v));
}

// Rounding helpers for BigDecimal (0=UP,1=DOWN,2=CEILING,3=FLOOR,4=HALF_UP,5=HALF_DOWN,6=HALF_EVEN,7=UNNECESSARY)
BigVal div_round(const BigVal& num, const BigVal& den, int32_t rm) {
    if (den.is_zero()) mcj_throw_arith("Division by zero");
    auto [q, r] = num.divmod(den);
    if (r.is_zero()) return q;
    int32_t q_sign = (num.sign * den.sign);
    bool inc = false;
    switch (rm) {
        case 0: inc = true; break; // UP
        case 1: inc = false; break; // DOWN
        case 2: inc = (q_sign > 0); break; // CEILING
        case 3: inc = (q_sign < 0); break; // FLOOR
        case 4:
        case 5:
        case 6: {
            BigVal two_r = r.abs().shift_left(1);
            int c = two_r.compare(den.abs());
            if (c > 0) inc = true;
            else if (c < 0) inc = false;
            else if (rm == 4) inc = true; // HALF_UP
            else if (rm == 5) inc = false; // HALF_DOWN
            else inc = (!q.is_zero() && (q.mag[0] & 1u) != 0); // HALF_EVEN
            break;
        }
        case 7: // UNNECESSARY
            mcj_throw_arith("Rounding necessary");
        default:
            mcj_throw_iae("Invalid rounding mode");
    }
    if (inc) {
        BigVal one = BigVal::from_i64(q_sign > 0 ? 1 : -1);
        q = q.add(one);
    }
    return q;
}

int32_t rm_ordinal(McjObj* rm) {
    mcj_check_null(rm);
    return static_cast<McjEnumBase*>(rm)->enum_ordinal;
}

struct McjBigDecimalObj : McjNumber {
    BigVal int_val;
    int32_t scale = 0;

    McjBigDecimalObj() : McjNumber(&MCJ_CLS_java_math_BigDecimal) {}
    McjBigDecimalObj(BigVal iv, int32_t sc)
        : McjNumber(&MCJ_CLS_java_math_BigDecimal), int_val(std::move(iv)), scale(sc) {}

    std::string to_plain_string() const {
        if (scale == 0) return int_val.to_string(10);
        std::string digits = int_val.abs().to_string(10);
        bool neg = (int_val.sign < 0);
        std::string sign_prefix = neg ? "-" : "";
        int64_t sign_len = neg ? 1 : 0;
        if (scale < 0) {
            if (int_val.is_zero()) return "0";
            int64_t zeros = -static_cast<int64_t>(scale);
            int64_t total = sign_len + static_cast<int64_t>(digits.size()) + zeros;
            if (total > std::numeric_limits<int32_t>::max()) {
                mcj_throw_oom("BigDecimal string representation exceeds maximum length");
            }
            digits.append(static_cast<size_t>(zeros), '0');
            return sign_prefix + digits;
        }
        int64_t sc = static_cast<int64_t>(scale);
        if (static_cast<int64_t>(digits.size()) <= sc) {
            int64_t total = sign_len + 2 + sc;
            if (total > std::numeric_limits<int32_t>::max()) {
                mcj_throw_oom("BigDecimal string representation exceeds maximum length");
            }
            return sign_prefix + "0." + std::string(static_cast<size_t>(sc) - digits.size(), '0') + digits;
        }
        size_t usc = static_cast<size_t>(scale);
        return sign_prefix + digits.substr(0, digits.size() - usc) + "." + digits.substr(digits.size() - usc);
    }

    std::string to_java_string() const {
        if (scale == 0) return int_val.to_string(10);
        std::string digits = int_val.abs().to_string(10);
        std::string sign_prefix = (int_val.sign < 0) ? "-" : "";
        int64_t adjusted = -static_cast<int64_t>(scale) + static_cast<int64_t>(digits.size()) - 1;
        if (scale >= 0 && adjusted >= -6) {
            return to_plain_string();
        }
        std::string out = sign_prefix;
        out.push_back(digits[0]);
        if (digits.size() > 1) {
            out.push_back('.');
            out.append(digits.substr(1));
        }
        if (adjusted != 0) {
            out.push_back('E');
            if (adjusted > 0) out.push_back('+');
            out += std::to_string(adjusted);
        }
        return out;
    }

    BigVal to_big_integer_val() const {
        if (scale == 0) return int_val;
        if (scale < 0) return int_val.mul(BigVal::pow10(-scale));
        return int_val.divmod(BigVal::pow10(scale)).first;
    }

    int compare(const McjBigDecimalObj& o) const {
        if (int_val.sign != o.int_val.sign) return int_val.sign < o.int_val.sign ? -1 : 1;
        if (int_val.sign == 0) return 0;
        if (scale == o.scale) return int_val.compare(o.int_val);
        if (scale > o.scale) {
            return int_val.compare(o.int_val.mul(BigVal::pow10(scale - o.scale)));
        }
        return int_val.mul(BigVal::pow10(o.scale - scale)).compare(o.int_val);
    }

    int32_t num_int_value() const override { return static_cast<int32_t>(to_big_integer_val().twos_word(0)); }
    int64_t num_long_value() const override { return to_big_integer_val().to_i64(); }
    float num_float_value() const override {
        try { return std::stof(to_java_string()); } catch (...) { return int_val.sign < 0 ? -INFINITY : INFINITY; }
    }
    double num_double_value() const override {
        try { return std::stod(to_java_string()); } catch (...) { return int_val.sign < 0 ? -INFINITY : INFINITY; }
    }

    McjString* j_toString() override { return mcj_str_from_utf8(to_java_string()); }
    bool j_equals(McjObj* other) override {
        // Java BigDecimal.equals checks BOTH value AND scale!
        if (!other || other->klass->cls_id != MCJ_CID_BIG_DECIMAL) return false;
        auto* o = static_cast<McjBigDecimalObj*>(other);
        return scale == o->scale && int_val.compare(o->int_val) == 0;
    }
    int32_t j_hashCode() override {
        uint32_t h = 0;
        for (size_t i = int_val.mag.size(); i-- > 0;) h = h * 31u + int_val.mag[i];
        return static_cast<int32_t>(h * static_cast<uint32_t>(int_val.sign)) * 31 + scale;
    }
    int32_t j_compareTo(McjObj* other) override {
        mcj_check_null(other);
        if (other->klass->cls_id != MCJ_CID_BIG_DECIMAL) {
            mcj_throw_class_cast(other->klass, &MCJ_CLS_java_math_BigDecimal);
        }
        return compare(*static_cast<McjBigDecimalObj*>(other));
    }
};

inline McjBigDecimalObj* as_bd(McjObj* o) { return static_cast<McjBigDecimalObj*>(mcj_check_null(o)); }

void parse_big_decimal(const std::string& s, BigVal& out_val, int32_t& out_scale) {
    if (s.empty()) mcj_throw_nfe("Zero length BigDecimal");
    size_t i = 0;
    int32_t sgn = 1;
    if (s[0] == '-' || s[0] == '+') {
        if (s[0] == '-') sgn = -1;
        i = 1;
    }
    std::string digits;
    bool seen_dot = false;
    int64_t frac_digits = 0;
    while (i < s.size() && s[i] != 'e' && s[i] != 'E') {
        char c = s[i++];
        if (c == '.') {
            if (seen_dot) mcj_throw_nfe(("Invalid BigDecimal: " + s).c_str());
            seen_dot = true;
        } else if (c >= '0' && c <= '9') {
            digits.push_back(c);
            if (seen_dot) ++frac_digits;
        } else {
            mcj_throw_nfe(("Invalid BigDecimal: " + s).c_str());
        }
    }
    if (digits.empty()) mcj_throw_nfe(("Invalid BigDecimal: " + s).c_str());
    int64_t exp = 0;
    if (i < s.size()) {
        ++i; // skip e/E
        int64_t esgn = 1;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
            if (s[i] == '-') esgn = -1;
            ++i;
        }
        if (i == s.size()) mcj_throw_nfe(("Invalid BigDecimal exponent: " + s).c_str());
        while (i < s.size()) {
            char c = s[i++];
            if (c < '0' || c > '9') mcj_throw_nfe(("Invalid BigDecimal exponent: " + s).c_str());
            exp = exp * 10 + (c - '0');
            if (exp > 100000000000LL) mcj_throw_nfe("Exponent overflow");
        }
        exp *= esgn;
    }
    int64_t sc = frac_digits - exp;
    if (sc < std::numeric_limits<int32_t>::min() || sc > std::numeric_limits<int32_t>::max()) {
        mcj_throw_nfe("Scale overflow");
    }
    out_val = BigVal::parse_string(digits, 10);
    if (!out_val.is_zero()) out_val.sign = sgn;
    out_scale = static_cast<int32_t>(sc);
}

struct McjMathContextObj : McjObj {
    int32_t precision = 9;
    int32_t rounding_mode = 4;
    McjMathContextObj() : McjObj(&MCJ_CLS_java_math_MathContext) {}
};

void check_byte_range(McjByteArray* arr, int32_t off, int32_t len) {
    mcj_check_null(arr);
    if (off < 0 || len < 0 || off > arr->length - len) {
        mcj_throw_aioobe(off < 0 ? off : off + len, arr->length);
    }
}

void write_u16_le(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
void write_u32_le(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}
uint16_t read_u16_le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void os_write_raw(McjOutputStream* out, const uint8_t* data, size_t len) {
    if (!out || len == 0) return;
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(len)));
    std::memcpy(arr->elems.data(), data, len);
    out->os_write_buf(arr, 0, static_cast<int32_t>(len));
}

bool is_read_exact(McjInputStream* in, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        int32_t b = in->is_read();
        if (b < 0) return false;
        dst[got++] = static_cast<uint8_t>(b);
    }
    return true;
}

} // namespace

// ===========================================================================
// 1. java.math.BigInteger
// ===========================================================================
McjObj* mcj_new_BigInteger() { return mcj_alloc<McjBigIntegerObj>(); }

McjObj* mcj_bigint_zero() {
    static McjBigIntegerObj* v = nullptr;
    if (!v) { v = new McjBigIntegerObj(BigVal::from_i64(0)); }
    return v;
}
McjObj* mcj_bigint_one() {
    static McjBigIntegerObj* v = nullptr;
    if (!v) { v = new McjBigIntegerObj(BigVal::from_i64(1)); }
    return v;
}
McjObj* mcj_bigint_two() {
    static McjBigIntegerObj* v = nullptr;
    if (!v) { v = new McjBigIntegerObj(BigVal::from_i64(2)); }
    return v;
}
McjObj* mcj_bigint_ten() {
    static McjBigIntegerObj* v = nullptr;
    if (!v) { v = new McjBigIntegerObj(BigVal::from_i64(10)); }
    return v;
}

void rt_BigInteger_init_SI(McjObj* self, McjObj* val, int32_t radix) {
    auto* bi = static_cast<McjBigIntegerObj*>(mcj_check_null(self));
    mcj_check_null(val);
    bi->val = BigVal::parse_string(static_cast<McjString*>(val)->to_utf8(), radix);
}
void rt_BigInteger_init_S(McjObj* self, McjObj* val) { rt_BigInteger_init_SI(self, val, 10); }
void rt_BigInteger_init_B(McjObj* self, McjObj* bytes) {
    auto* bi = static_cast<McjBigIntegerObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    bi->val = BigVal::from_twos_bytes(arr->elems.data(), arr->elems.size());
}
void rt_BigInteger_init_IB(McjObj* self, int32_t signum, McjObj* mag_obj) {
    auto* bi = static_cast<McjBigIntegerObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(mag_obj));
    if (signum < -1 || signum > 1) mcj_throw_nfe("Invalid signum value");
    size_t len = arr->elems.size();
    bool any_nonzero = false;
    for (size_t i = 0; i < len; ++i) {
        if (arr->elems[i] != 0) { any_nonzero = true; break; }
    }
    if (!any_nonzero) {
        bi->val = {};
        return;
    }
    if (signum == 0) mcj_throw_nfe("signum-magnitude mismatch");
    size_t nwords = (len + 3) / 4;
    std::vector<uint32_t> words(nwords, 0);
    for (size_t i = 0; i < len; ++i) {
        size_t bi_idx = len - 1 - i;
        words[i / 4] |= static_cast<uint32_t>(static_cast<uint8_t>(arr->elems[bi_idx])) << ((i % 4) * 8);
    }
    bi->val.mag = std::move(words);
    bi->val.sign = signum;
    bi->val.normalize();
}
void rt_BigInteger_init_IR(McjObj* self, int32_t numBits, McjObj* rnd) {
    (void)mcj_check_null(self);
    if (numBits < 0) mcj_throw_iae("numBits must be non-negative");
    mcj_check_null(rnd);
    int32_t numBytes = static_cast<int32_t>((static_cast<int64_t>(numBits) + 7) / 8);
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, numBytes);
    if (numBytes > 0) {
        rt_Random_nextBytes(rnd, arr);
        int32_t excess = 8 * numBytes - numBits;
        uint8_t mask = static_cast<uint8_t>((1u << (8 - excess)) - 1u);
        arr->elems[0] = static_cast<int8_t>(static_cast<uint8_t>(arr->elems[0]) & mask);
    }
    rt_BigInteger_init_IB(self, 1, arr);
}
McjObj* rt_BigInteger_valueOf(int64_t val) {
    if (val == 0) return mcj_bigint_zero();
    if (val == 1) return mcj_bigint_one();
    if (val == 2) return mcj_bigint_two();
    if (val == 10) return mcj_bigint_ten();
    return make_bi(BigVal::from_i64(val));
}
McjObj* rt_BigInteger_add(McjObj* self, McjObj* val) { return make_bi(bi_val(self).add(bi_val(val))); }
McjObj* rt_BigInteger_subtract(McjObj* self, McjObj* val) { return make_bi(bi_val(self).sub(bi_val(val))); }
McjObj* rt_BigInteger_multiply(McjObj* self, McjObj* val) { return make_bi(bi_val(self).mul(bi_val(val))); }
McjObj* rt_BigInteger_divide(McjObj* self, McjObj* val) { return make_bi(bi_val(self).divmod(bi_val(val)).first); }
McjObj* rt_BigInteger_remainder(McjObj* self, McjObj* val) { return make_bi(bi_val(self).divmod(bi_val(val)).second); }
McjObj* rt_BigInteger_divideAndRemainder(McjObj* self, McjObj* val) {
    auto [q, r] = bi_val(self).divmod(bi_val(val));
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_math_BigInteger, 2);
    arr->elems[0] = make_bi(std::move(q));
    arr->elems[1] = make_bi(std::move(r));
    return arr;
}
McjObj* rt_BigInteger_mod(McjObj* self, McjObj* m) { return make_bi(bi_val(self).mod(bi_val(m))); }
McjObj* rt_BigInteger_pow(McjObj* self, int32_t exp) { return make_bi(bi_val(self).pow_u32(exp)); }
McjObj* rt_BigInteger_modPow(McjObj* self, McjObj* exp, McjObj* m) {
    return make_bi(bi_val(self).mod_pow(bi_val(exp), bi_val(m)));
}
McjObj* rt_BigInteger_modInverse(McjObj* self, McjObj* m) {
    return make_bi(bi_val(self).mod_inverse(bi_val(m)));
}
McjObj* rt_BigInteger_gcd(McjObj* self, McjObj* val) { return make_bi(BigVal::gcd(bi_val(self), bi_val(val))); }
McjObj* rt_BigInteger_abs(McjObj* self) { return make_bi(bi_val(self).abs()); }
McjObj* rt_BigInteger_negate(McjObj* self) { return make_bi(bi_val(self).negate()); }
int32_t rt_BigInteger_signum(McjObj* self) { return bi_val(self).sign; }
McjObj* rt_BigInteger_and(McjObj* self, McjObj* val) {
    return make_bi(BigVal::bitwise(bi_val(self), bi_val(val), [](uint32_t a, uint32_t b) { return a & b; }));
}
McjObj* rt_BigInteger_or(McjObj* self, McjObj* val) {
    return make_bi(BigVal::bitwise(bi_val(self), bi_val(val), [](uint32_t a, uint32_t b) { return a | b; }));
}
McjObj* rt_BigInteger_xor(McjObj* self, McjObj* val) {
    return make_bi(BigVal::bitwise(bi_val(self), bi_val(val), [](uint32_t a, uint32_t b) { return a ^ b; }));
}
McjObj* rt_BigInteger_not(McjObj* self) {
    return make_bi(bi_val(self).negate().sub(BigVal::from_i64(1)));
}
McjObj* rt_BigInteger_andNot(McjObj* self, McjObj* val) {
    return make_bi(BigVal::bitwise(bi_val(self), bi_val(val), [](uint32_t a, uint32_t b) { return a & ~b; }));
}
McjObj* rt_BigInteger_shiftLeft(McjObj* self, int32_t n) { return make_bi(bi_val(self).shift_left(n)); }
McjObj* rt_BigInteger_shiftRight(McjObj* self, int32_t n) { return make_bi(bi_val(self).shift_right(n)); }
int32_t rt_BigInteger_testBit(McjObj* self, int32_t n) { return bi_val(self).test_bit(n) ? 1 : 0; }
McjObj* rt_BigInteger_setBit(McjObj* self, int32_t n) {
    if (n < 0) mcj_throw_arith("Negative bit address");
    return make_bi(BigVal::bitwise(bi_val(self), BigVal::from_i64(1).shift_left(n),
                                   [](uint32_t a, uint32_t b) { return a | b; }));
}
McjObj* rt_BigInteger_clearBit(McjObj* self, int32_t n) {
    if (n < 0) mcj_throw_arith("Negative bit address");
    return make_bi(BigVal::bitwise(bi_val(self), BigVal::from_i64(1).shift_left(n),
                                   [](uint32_t a, uint32_t b) { return a & ~b; }));
}
McjObj* rt_BigInteger_flipBit(McjObj* self, int32_t n) {
    if (n < 0) mcj_throw_arith("Negative bit address");
    return make_bi(BigVal::bitwise(bi_val(self), BigVal::from_i64(1).shift_left(n),
                                   [](uint32_t a, uint32_t b) { return a ^ b; }));
}
int32_t rt_BigInteger_getLowestSetBit(McjObj* self) { return bi_val(self).lowest_set_bit(); }
int32_t rt_BigInteger_bitLength(McjObj* self) { return bi_val(self).bit_length(); }
int32_t rt_BigInteger_bitCount(McjObj* self) { return bi_val(self).bit_count(); }
int32_t rt_BigInteger_isProbablePrime(McjObj* self, int32_t certainty) {
    return bi_val(self).is_probable_prime(certainty) ? 1 : 0;
}
int32_t rt_BigInteger_compareTo(McjObj* self, McjObj* val) { return bi_val(self).compare(bi_val(val)); }
McjObj* rt_BigInteger_min(McjObj* self, McjObj* val) {
    mcj_check_null(self); mcj_check_null(val);
    return bi_val(self).compare(bi_val(val)) <= 0 ? self : val;
}
McjObj* rt_BigInteger_max(McjObj* self, McjObj* val) {
    mcj_check_null(self); mcj_check_null(val);
    return bi_val(self).compare(bi_val(val)) >= 0 ? self : val;
}
McjObj* rt_BigInteger_toByteArray(McjObj* self) {
    auto bytes = bi_val(self).to_twos_bytes();
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(bytes.size())));
    std::memcpy(arr->elems.data(), bytes.data(), bytes.size());
    return arr;
}
McjObj* rt_BigInteger_toString(McjObj* self) { return mcj_str_from_utf8(bi_val(self).to_string(10)); }
McjObj* rt_BigInteger_toString_I(McjObj* self, int32_t radix) {
    return mcj_str_from_utf8(bi_val(self).to_string(radix));
}
int32_t rt_BigInteger_intValueExact(McjObj* self) {
    const auto& v = bi_val(self);
    if (v.bit_length() <= 31) return static_cast<int32_t>(v.twos_word(0));
    mcj_throw_arith("BigInteger out of int range");
}
int64_t rt_BigInteger_longValueExact(McjObj* self) {
    const auto& v = bi_val(self);
    if (v.bit_length() <= 63) return v.to_i64();
    mcj_throw_arith("BigInteger out of long range");
}
int32_t rt_BigInteger_byteValueExact(McjObj* self) {
    const auto& v = bi_val(self);
    if (v.bit_length() <= 7) return static_cast<int32_t>(static_cast<int8_t>(v.twos_word(0)));
    mcj_throw_arith("BigInteger out of byte range");
}
int32_t rt_BigInteger_shortValueExact(McjObj* self) {
    const auto& v = bi_val(self);
    if (v.bit_length() <= 15) return static_cast<int32_t>(static_cast<int16_t>(v.twos_word(0)));
    mcj_throw_arith("BigInteger out of short range");
}

// ===========================================================================
// 2. java.math.BigDecimal, RoundingMode, MathContext
// ===========================================================================
McjObj* mcj_new_BigDecimal() { return mcj_alloc<McjBigDecimalObj>(); }
McjObj* mcj_new_MathContext() { return mcj_alloc<McjMathContextObj>(); }

McjObj* mcj_bigdec_zero() {
    static McjBigDecimalObj* v = nullptr;
    if (!v) v = new McjBigDecimalObj(BigVal::from_i64(0), 0);
    return v;
}
McjObj* mcj_bigdec_one() {
    static McjBigDecimalObj* v = nullptr;
    if (!v) v = new McjBigDecimalObj(BigVal::from_i64(1), 0);
    return v;
}
McjObj* mcj_bigdec_ten() {
    static McjBigDecimalObj* v = nullptr;
    if (!v) v = new McjBigDecimalObj(BigVal::from_i64(10), 0);
    return v;
}

McjObj* mcj_rounding_mode(int32_t ordinal) {
    static std::once_flag once;
    static McjEnumBase* modes[8] = {};
    static const char* names[8] = {
        "UP", "DOWN", "CEILING", "FLOOR", "HALF_UP", "HALF_DOWN", "HALF_EVEN", "UNNECESSARY"
    };
    std::call_once(once, []() {
        for (int32_t i = 0; i < 8; ++i) {
            modes[i] = new McjEnumBase(&MCJ_CLS_java_math_RoundingMode);
            modes[i]->enum_name = mcj_str_from_utf8(names[i]);
            modes[i]->enum_ordinal = i;
            mcj_gc_pin_object(modes[i]->enum_name);
        }
    });
    if (ordinal < 0 || ordinal >= 8) return modes[4];
    return modes[ordinal];
}

void rt_BigDecimal_init_S(McjObj* self, McjObj* val) {
    auto* bd = as_bd(self);
    mcj_check_null(val);
    parse_big_decimal(static_cast<McjString*>(val)->to_utf8(), bd->int_val, bd->scale);
}
void rt_BigDecimal_init_I(McjObj* self, int32_t val) {
    auto* bd = as_bd(self);
    bd->int_val = BigVal::from_i64(val);
    bd->scale = 0;
}
void rt_BigDecimal_init_J(McjObj* self, int64_t val) {
    auto* bd = as_bd(self);
    bd->int_val = BigVal::from_i64(val);
    bd->scale = 0;
}
void rt_BigDecimal_init_D(McjObj* self, double val) {
    auto* bd = as_bd(self);
    if (std::isnan(val) || std::isinf(val)) mcj_throw_nfe("Infinite or NaN");
    uint64_t bits = std::bit_cast<uint64_t>(val);
    int32_t sgn = (bits >> 63) ? -1 : 1;
    int32_t exp = static_cast<int32_t>((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & ((1ULL << 52) - 1ULL);
    if (exp == 0) {
        if (frac == 0) {
            bd->int_val = {};
            bd->scale = 0;
            return;
        }
        exp = -1022 - 52;
    } else {
        frac |= (1ULL << 52);
        exp = (exp - 1023) - 52;
    }
    while ((frac & 1ULL) == 0ULL && exp < 0) {
        frac >>= 1;
        ++exp;
    }
    BigVal m = BigVal::from_u64(frac);
    m.sign = sgn;
    if (exp >= 0) {
        bd->int_val = m.shift_left(exp);
        bd->scale = 0;
    } else {
        bd->int_val = m.mul(BigVal::from_i64(5).pow_u32(-exp));
        bd->scale = -exp;
    }
}
void rt_BigDecimal_init_BI(McjObj* self, McjObj* bi) {
    auto* bd = as_bd(self);
    bd->int_val = bi_val(bi);
    bd->scale = 0;
}
void rt_BigDecimal_init_BII(McjObj* self, McjObj* bi, int32_t scale) {
    auto* bd = as_bd(self);
    bd->int_val = bi_val(bi);
    bd->scale = scale;
}
McjObj* rt_BigDecimal_valueOf_J(int64_t val) {
    if (val == 0) return mcj_bigdec_zero();
    if (val == 1) return mcj_bigdec_one();
    if (val == 10) return mcj_bigdec_ten();
    return mcj_alloc<McjBigDecimalObj>(BigVal::from_i64(val), 0);
}
McjObj* rt_BigDecimal_valueOf_JI(int64_t unscaled, int32_t scale) {
    return mcj_alloc<McjBigDecimalObj>(BigVal::from_i64(unscaled), scale);
}
McjObj* rt_BigDecimal_valueOf_D(double val) {
    McjString* s = mcj_val_str_d(val);
    auto* bd = mcj_alloc<McjBigDecimalObj>();
    parse_big_decimal(s->to_utf8(), bd->int_val, bd->scale);
    return bd;
}
McjObj* rt_BigDecimal_add(McjObj* self, McjObj* augend) {
    auto* a = as_bd(self);
    auto* b = as_bd(augend);
    int32_t sc = std::max(a->scale, b->scale);
    BigVal av = (sc > a->scale) ? a->int_val.mul(BigVal::pow10(sc - a->scale)) : a->int_val;
    BigVal bv = (sc > b->scale) ? b->int_val.mul(BigVal::pow10(sc - b->scale)) : b->int_val;
    return mcj_alloc<McjBigDecimalObj>(av.add(bv), sc);
}
McjObj* rt_BigDecimal_subtract(McjObj* self, McjObj* subtrahend) {
    auto* a = as_bd(self);
    auto* b = as_bd(subtrahend);
    int32_t sc = std::max(a->scale, b->scale);
    BigVal av = (sc > a->scale) ? a->int_val.mul(BigVal::pow10(sc - a->scale)) : a->int_val;
    BigVal bv = (sc > b->scale) ? b->int_val.mul(BigVal::pow10(sc - b->scale)) : b->int_val;
    return mcj_alloc<McjBigDecimalObj>(av.sub(bv), sc);
}
McjObj* rt_BigDecimal_multiply(McjObj* self, McjObj* multiplicand) {
    auto* a = as_bd(self);
    auto* b = as_bd(multiplicand);
    return mcj_alloc<McjBigDecimalObj>(a->int_val.mul(b->int_val), a->scale + b->scale);
}
McjObj* rt_BigDecimal_divide_IRM(McjObj* self, McjObj* divisor, int32_t scale, McjObj* rm) {
    auto* a = as_bd(self);
    auto* b = as_bd(divisor);
    int32_t mode = rm_ordinal(rm);
    if (b->int_val.is_zero()) mcj_throw_arith("Division by zero");
    int64_t diff = static_cast<int64_t>(scale) - (static_cast<int64_t>(a->scale) - static_cast<int64_t>(b->scale));
    BigVal num = a->int_val;
    BigVal den = b->int_val;
    if (diff > 0) num = num.mul(BigVal::pow10(static_cast<int32_t>(diff)));
    else if (diff < 0) den = den.mul(BigVal::pow10(static_cast<int32_t>(-diff)));
    return mcj_alloc<McjBigDecimalObj>(div_round(num, den, mode), scale);
}
McjObj* rt_BigDecimal_divide_RM(McjObj* self, McjObj* divisor, McjObj* rm) {
    auto* a = as_bd(self);
    return rt_BigDecimal_divide_IRM(self, divisor, a->scale, rm);
}
McjObj* rt_BigDecimal_divide(McjObj* self, McjObj* divisor) {
    auto* a = as_bd(self);
    auto* b = as_bd(divisor);
    if (b->int_val.is_zero()) mcj_throw_arith("Division by zero");
    int32_t pref_scale = a->scale - b->scale;
    if (a->int_val.is_zero()) return mcj_alloc<McjBigDecimalObj>(BigVal{}, pref_scale);
    BigVal g = BigVal::gcd(a->int_val, b->int_val);
    BigVal den_red = b->int_val.abs().divmod(g).first;
    int32_t p2 = 0, p5 = 0;
    while (!den_red.is_zero() && (den_red.mag[0] & 1u) == 0u) {
        den_red = den_red.shift_right(1);
        ++p2;
    }
    BigVal five = BigVal::from_i64(5);
    while (true) {
        auto [q, r] = den_red.divmod(five);
        if (!r.is_zero()) break;
        den_red = std::move(q);
        ++p5;
    }
    if (den_red.compare(BigVal::from_i64(1)) != 0) {
        mcj_throw_arith("Non-terminating decimal expansion; no exact representable decimal result.");
    }
    int32_t k = std::max(p2, p5);
    BigVal num = a->int_val.mul(BigVal::pow10(k));
    BigVal q = num.divmod(b->int_val).first;
    int32_t res_scale = pref_scale + k;
    // Strip excess trailing zeros down to preferred scale
    BigVal ten = BigVal::from_i64(10);
    while (res_scale > pref_scale && !q.is_zero()) {
        auto [nq, nr] = q.divmod(ten);
        if (!nr.is_zero()) break;
        q = std::move(nq);
        --res_scale;
    }
    return mcj_alloc<McjBigDecimalObj>(std::move(q), res_scale);
}
McjObj* rt_BigDecimal_setScale_II(McjObj* self, int32_t new_scale, int32_t rm_int) {
    auto* a = as_bd(self);
    if (new_scale == a->scale) return self;
    if (new_scale > a->scale) {
        return mcj_alloc<McjBigDecimalObj>(a->int_val.mul(BigVal::pow10(new_scale - a->scale)), new_scale);
    }
    BigVal factor = BigVal::pow10(a->scale - new_scale);
    return mcj_alloc<McjBigDecimalObj>(div_round(a->int_val, factor, rm_int), new_scale);
}
McjObj* rt_BigDecimal_setScale_IRM(McjObj* self, int32_t new_scale, McjObj* rm) {
    return rt_BigDecimal_setScale_II(self, new_scale, rm_ordinal(rm));
}
McjObj* rt_BigDecimal_setScale_I(McjObj* self, int32_t new_scale) {
    return rt_BigDecimal_setScale_II(self, new_scale, 7 /* UNNECESSARY */);
}
int32_t rt_BigDecimal_scale(McjObj* self) { return as_bd(self)->scale; }
int32_t rt_BigDecimal_precision(McjObj* self) {
    auto* a = as_bd(self);
    if (a->int_val.is_zero()) return 1;
    return static_cast<int32_t>(a->int_val.abs().to_string(10).size());
}
McjObj* rt_BigDecimal_unscaledValue(McjObj* self) { return make_bi(as_bd(self)->int_val); }
int32_t rt_BigDecimal_signum(McjObj* self) { return as_bd(self)->int_val.sign; }
McjObj* rt_BigDecimal_abs(McjObj* self) {
    auto* a = as_bd(self);
    return mcj_alloc<McjBigDecimalObj>(a->int_val.abs(), a->scale);
}
McjObj* rt_BigDecimal_negate(McjObj* self) {
    auto* a = as_bd(self);
    return mcj_alloc<McjBigDecimalObj>(a->int_val.negate(), a->scale);
}
McjObj* rt_BigDecimal_pow(McjObj* self, int32_t n) {
    if (n < 0 || n > 999999999) mcj_throw_arith("Invalid operation");
    auto* a = as_bd(self);
    return mcj_alloc<McjBigDecimalObj>(a->int_val.pow_u32(n), a->scale * n);
}
McjObj* rt_BigDecimal_movePointLeft(McjObj* self, int32_t n) {
    auto* a = as_bd(self);
    int32_t ns = a->scale + n;
    if (ns >= 0) return mcj_alloc<McjBigDecimalObj>(a->int_val, ns);
    return mcj_alloc<McjBigDecimalObj>(a->int_val.mul(BigVal::pow10(-ns)), 0);
}
McjObj* rt_BigDecimal_movePointRight(McjObj* self, int32_t n) {
    return rt_BigDecimal_movePointLeft(self, -n);
}
McjObj* rt_BigDecimal_stripTrailingZeros(McjObj* self) {
    auto* a = as_bd(self);
    if (a->int_val.is_zero()) return mcj_bigdec_zero();
    BigVal v = a->int_val;
    int32_t sc = a->scale;
    BigVal ten = BigVal::from_i64(10);
    while (true) {
        auto [q, r] = v.divmod(ten);
        if (!r.is_zero()) break;
        v = std::move(q);
        --sc;
    }
    return mcj_alloc<McjBigDecimalObj>(std::move(v), sc);
}
McjObj* rt_BigDecimal_toPlainString(McjObj* self) {
    return mcj_str_from_utf8(as_bd(self)->to_plain_string());
}
McjObj* rt_BigDecimal_toString(McjObj* self) {
    return mcj_str_from_utf8(as_bd(self)->to_java_string());
}
McjObj* rt_BigDecimal_toBigInteger(McjObj* self) {
    return make_bi(as_bd(self)->to_big_integer_val());
}
int32_t rt_BigDecimal_compareTo(McjObj* self, McjObj* val) {
    return as_bd(self)->compare(*as_bd(val));
}
McjObj* rt_BigDecimal_min(McjObj* self, McjObj* val) {
    return as_bd(self)->compare(*as_bd(val)) <= 0 ? self : val;
}
McjObj* rt_BigDecimal_max(McjObj* self, McjObj* val) {
    return as_bd(self)->compare(*as_bd(val)) >= 0 ? self : val;
}

void rt_MathContext_init_I(McjObj* self, int32_t prec) {
    auto* mc = static_cast<McjMathContextObj*>(mcj_check_null(self));
    if (prec < 0) mcj_throw_iae("Digits < 0");
    mc->precision = prec;
    mc->rounding_mode = 4;
}
void rt_MathContext_init_IRM(McjObj* self, int32_t prec, McjObj* rm) {
    auto* mc = static_cast<McjMathContextObj*>(mcj_check_null(self));
    if (prec < 0) mcj_throw_iae("Digits < 0");
    mc->precision = prec;
    mc->rounding_mode = rm_ordinal(rm);
}

// ===========================================================================
// 3. java.util.zip.* (zlib-backed)
// ===========================================================================
struct McjCrc32Obj : McjObj {
    uLong crc = 0;
    McjCrc32Obj() : McjObj(&MCJ_CLS_java_util_zip_CRC32), crc(crc32(0L, Z_NULL, 0)) {}
};
McjObj* mcj_new_CRC32() { return mcj_alloc<McjCrc32Obj>(); }
void rt_CRC32_init(McjObj* self) { mcj_check_null(self); }
void rt_CRC32_update_I(McjObj* self, int32_t b) {
    auto* c = static_cast<McjCrc32Obj*>(mcj_check_null(self));
    Bytef byte = static_cast<Bytef>(b & 0xFF);
    c->crc = crc32(c->crc, &byte, 1);
}
void rt_CRC32_update_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* c = static_cast<McjCrc32Obj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_byte_range(arr, off, len);
    if (len > 0) {
        c->crc = crc32(c->crc, reinterpret_cast<const Bytef*>(arr->elems.data() + off), static_cast<uInt>(len));
    }
}
void rt_CRC32_update_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    rt_CRC32_update_BII(self, b, 0, arr->length);
}
int64_t rt_CRC32_getValue(McjObj* self) {
    return static_cast<int64_t>(static_cast<McjCrc32Obj*>(mcj_check_null(self))->crc & 0xFFFFFFFFUL);
}
void rt_CRC32_reset(McjObj* self) {
    static_cast<McjCrc32Obj*>(mcj_check_null(self))->crc = crc32(0L, Z_NULL, 0);
}

struct McjAdler32Obj : McjObj {
    uLong val = 1;
    McjAdler32Obj() : McjObj(&MCJ_CLS_java_util_zip_Adler32), val(adler32(0L, Z_NULL, 0)) {}
};
McjObj* mcj_new_Adler32() { return mcj_alloc<McjAdler32Obj>(); }
void rt_Adler32_init(McjObj* self) { mcj_check_null(self); }
void rt_Adler32_update_I(McjObj* self, int32_t b) {
    auto* c = static_cast<McjAdler32Obj*>(mcj_check_null(self));
    Bytef byte = static_cast<Bytef>(b & 0xFF);
    c->val = adler32(c->val, &byte, 1);
}
void rt_Adler32_update_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* c = static_cast<McjAdler32Obj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_byte_range(arr, off, len);
    if (len > 0) {
        c->val = adler32(c->val, reinterpret_cast<const Bytef*>(arr->elems.data() + off), static_cast<uInt>(len));
    }
}
void rt_Adler32_update_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    rt_Adler32_update_BII(self, b, 0, arr->length);
}
int64_t rt_Adler32_getValue(McjObj* self) {
    return static_cast<int64_t>(static_cast<McjAdler32Obj*>(mcj_check_null(self))->val & 0xFFFFFFFFUL);
}
void rt_Adler32_reset(McjObj* self) {
    static_cast<McjAdler32Obj*>(mcj_check_null(self))->val = adler32(0L, Z_NULL, 0);
}

// Deflater
struct McjDeflaterObj : McjObj {
    z_stream zs{};
    bool initialized = false;
    bool finish_flag = false;
    bool finished_flag = false;
    std::vector<uint8_t> in_buf;
    size_t in_pos = 0;

    McjDeflaterObj() : McjObj(&MCJ_CLS_java_util_zip_Deflater) {}
    ~McjDeflaterObj() override {
        if (initialized) {
            deflateEnd(&zs);
            initialized = false;
        }
    }
};

McjObj* mcj_new_Deflater() { return mcj_alloc<McjDeflaterObj>(); }
void rt_Deflater_init_IZ(McjObj* self, int32_t level, int32_t nowrap) {
    auto* d = static_cast<McjDeflaterObj*>(mcj_check_null(self));
    if (d->initialized) deflateEnd(&d->zs);
    std::memset(&d->zs, 0, sizeof(d->zs));
    int wbits = nowrap ? -MAX_WBITS : MAX_WBITS;
    if (deflateInit2(&d->zs, level, Z_DEFLATED, wbits, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        mcj_throw_iae("Invalid Deflater level");
    }
    d->initialized = true;
    d->finish_flag = false;
    d->finished_flag = false;
}
void rt_Deflater_init_I(McjObj* self, int32_t level) { rt_Deflater_init_IZ(self, level, 0); }
void rt_Deflater_init(McjObj* self) { rt_Deflater_init_IZ(self, Z_DEFAULT_COMPRESSION, 0); }
void rt_Deflater_setInput_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* d = static_cast<McjDeflaterObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_byte_range(arr, off, len);
    d->in_buf.assign(reinterpret_cast<const uint8_t*>(arr->elems.data() + off),
                     reinterpret_cast<const uint8_t*>(arr->elems.data() + off + len));
    d->in_pos = 0;
}
void rt_Deflater_setInput_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    rt_Deflater_setInput_BII(self, b, 0, arr->length);
}
void rt_Deflater_finish(McjObj* self) { static_cast<McjDeflaterObj*>(mcj_check_null(self))->finish_flag = true; }
int32_t rt_Deflater_finished(McjObj* self) { return static_cast<McjDeflaterObj*>(mcj_check_null(self))->finished_flag ? 1 : 0; }
int32_t rt_Deflater_needsInput(McjObj* self) {
    auto* d = static_cast<McjDeflaterObj*>(mcj_check_null(self));
    return d->in_pos >= d->in_buf.size() ? 1 : 0;
}
int32_t rt_Deflater_deflate_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* d = static_cast<McjDeflaterObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_byte_range(arr, off, len);
    if (!d->initialized) mcj_throw_npe("Deflater has been closed");
    if (d->finished_flag || len == 0) return 0;
    size_t avail_in = d->in_buf.size() - d->in_pos;
    d->zs.next_in = avail_in ? d->in_buf.data() + d->in_pos : Z_NULL;
    d->zs.avail_in = static_cast<uInt>(avail_in);
    d->zs.next_out = reinterpret_cast<Bytef*>(arr->elems.data() + off);
    d->zs.avail_out = static_cast<uInt>(len);
    int ret = deflate(&d->zs, d->finish_flag ? Z_FINISH : Z_NO_FLUSH);
    d->in_pos = d->in_buf.size() - d->zs.avail_in;
    if (ret == Z_STREAM_END) d->finished_flag = true;
    return len - static_cast<int32_t>(d->zs.avail_out);
}
int32_t rt_Deflater_deflate_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    return rt_Deflater_deflate_BII(self, b, 0, arr->length);
}
void rt_Deflater_reset(McjObj* self) {
    auto* d = static_cast<McjDeflaterObj*>(mcj_check_null(self));
    if (d->initialized) deflateReset(&d->zs);
    d->in_buf.clear();
    d->in_pos = 0;
    d->finish_flag = false;
    d->finished_flag = false;
}
void rt_Deflater_end(McjObj* self) {
    auto* d = static_cast<McjDeflaterObj*>(mcj_check_null(self));
    if (d->initialized) {
        deflateEnd(&d->zs);
        d->initialized = false;
    }
}

// Inflater
struct McjInflaterObj : McjObj {
    z_stream zs{};
    bool initialized = false;
    bool finished_flag = false;
    std::vector<uint8_t> in_buf;
    size_t in_pos = 0;

    McjInflaterObj() : McjObj(&MCJ_CLS_java_util_zip_Inflater) {}
    ~McjInflaterObj() override {
        if (initialized) {
            inflateEnd(&zs);
            initialized = false;
        }
    }
};

McjObj* mcj_new_Inflater() { return mcj_alloc<McjInflaterObj>(); }
void rt_Inflater_init_Z(McjObj* self, int32_t nowrap) {
    auto* inf = static_cast<McjInflaterObj*>(mcj_check_null(self));
    if (inf->initialized) inflateEnd(&inf->zs);
    std::memset(&inf->zs, 0, sizeof(inf->zs));
    int wbits = nowrap ? -MAX_WBITS : MAX_WBITS;
    if (inflateInit2(&inf->zs, wbits) != Z_OK) {
        mcj_throw_ise("inflateInit2 failed");
    }
    inf->initialized = true;
    inf->finished_flag = false;
}
void rt_Inflater_init(McjObj* self) { rt_Inflater_init_Z(self, 0); }
void rt_Inflater_setInput_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* inf = static_cast<McjInflaterObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_byte_range(arr, off, len);
    inf->in_buf.assign(reinterpret_cast<const uint8_t*>(arr->elems.data() + off),
                       reinterpret_cast<const uint8_t*>(arr->elems.data() + off + len));
    inf->in_pos = 0;
}
void rt_Inflater_setInput_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    rt_Inflater_setInput_BII(self, b, 0, arr->length);
}
int32_t rt_Inflater_finished(McjObj* self) { return static_cast<McjInflaterObj*>(mcj_check_null(self))->finished_flag ? 1 : 0; }
int32_t rt_Inflater_needsInput(McjObj* self) {
    auto* inf = static_cast<McjInflaterObj*>(mcj_check_null(self));
    return inf->in_pos >= inf->in_buf.size() ? 1 : 0;
}
int32_t rt_Inflater_inflate_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* inf = static_cast<McjInflaterObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_byte_range(arr, off, len);
    if (!inf->initialized) mcj_throw_npe("Inflater has been closed");
    if (inf->finished_flag || len == 0) return 0;
    size_t avail_in = inf->in_buf.size() - inf->in_pos;
    if (avail_in == 0) return 0;
    inf->zs.next_in = inf->in_buf.data() + inf->in_pos;
    inf->zs.avail_in = static_cast<uInt>(avail_in);
    inf->zs.next_out = reinterpret_cast<Bytef*>(arr->elems.data() + off);
    inf->zs.avail_out = static_cast<uInt>(len);
    int ret = inflate(&inf->zs, Z_NO_FLUSH);
    inf->in_pos = inf->in_buf.size() - inf->zs.avail_in;
    if (ret == Z_STREAM_END) {
        inf->finished_flag = true;
    } else if (ret == Z_DATA_ERROR || ret == Z_MEM_ERROR) {
        mcj_throw_data_format(inf->zs.msg ? inf->zs.msg : "invalid compressed data");
    }
    return len - static_cast<int32_t>(inf->zs.avail_out);
}
int32_t rt_Inflater_inflate_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    return rt_Inflater_inflate_BII(self, b, 0, arr->length);
}
void rt_Inflater_reset(McjObj* self) {
    auto* inf = static_cast<McjInflaterObj*>(mcj_check_null(self));
    if (inf->initialized) inflateReset(&inf->zs);
    inf->in_buf.clear();
    inf->in_pos = 0;
    inf->finished_flag = false;
}
void rt_Inflater_end(McjObj* self) {
    auto* inf = static_cast<McjInflaterObj*>(mcj_check_null(self));
    if (inf->initialized) {
        inflateEnd(&inf->zs);
        inf->initialized = false;
    }
}

// GZIPOutputStream & GZIPInputStream
struct McjGzipOutObj : McjFilterOutputStream {
    z_stream zs{};
    bool initialized = false;
    bool finished = false;
    bool closed = false;

    McjGzipOutObj() : McjFilterOutputStream(&MCJ_CLS_java_util_zip_GZIPOutputStream, nullptr) {}
    ~McjGzipOutObj() override {
        if (initialized) {
            deflateEnd(&zs);
            initialized = false;
        }
    }

    void pump(const uint8_t* data, size_t len, int flush) {
        if (!initialized || closed) mcj_throw_ioe("Stream closed");
        uint8_t tmp[4096];
        zs.next_in = const_cast<Bytef*>(data);
        zs.avail_in = static_cast<uInt>(len);
        do {
            zs.next_out = tmp;
            zs.avail_out = sizeof(tmp);
            int ret = deflate(&zs, flush);
            if (ret == Z_STREAM_ERROR) mcj_throw_ioe("gzip deflate error");
            size_t produced = sizeof(tmp) - zs.avail_out;
            if (produced > 0) os_write_raw(out, tmp, produced);
            if (flush == Z_FINISH && ret == Z_STREAM_END) break;
        } while (zs.avail_out == 0 || (flush == Z_NO_FLUSH && zs.avail_in > 0));
    }

    void do_finish() {
        if (!finished && initialized) {
            pump(Z_NULL, 0, Z_FINISH);
            finished = true;
        }
    }

    void os_write(int32_t b) override {
        uint8_t byte = static_cast<uint8_t>(b & 0xFF);
        pump(&byte, 1, Z_NO_FLUSH);
    }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (len > 0) pump(reinterpret_cast<const uint8_t*>(b->elems.data() + off), static_cast<size_t>(len), Z_NO_FLUSH);
    }
    void os_flush() override {
        if (!closed && out) out->os_flush();
    }
    void os_close() override {
        if (!closed) {
            do_finish();
            closed = true;
            if (initialized) {
                deflateEnd(&zs);
                initialized = false;
            }
            if (out) out->os_close();
        }
    }
};

McjObj* mcj_new_GZIPOutputStream() { return mcj_alloc<McjGzipOutObj>(); }
void rt_GZIPOS_init_I(McjObj* self, McjObj* out_obj, int32_t sz) {
    auto* g = static_cast<McjGzipOutObj*>(mcj_check_null(self));
    if (!out_obj) mcj_throw_npe();
    if (sz <= 0) mcj_throw_iae("buffer size <= 0");
    g->out = static_cast<McjOutputStream*>(out_obj);
    std::memset(&g->zs, 0, sizeof(g->zs));
    if (deflateInit2(&g->zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        mcj_throw_ioe("Failed to initialize GZIPOutputStream");
    }
    g->initialized = true;
}
void rt_GZIPOS_init(McjObj* self, McjObj* out_obj) { rt_GZIPOS_init_I(self, out_obj, 512); }
void rt_GZIPOS_finish(McjObj* self) { static_cast<McjGzipOutObj*>(mcj_check_null(self))->do_finish(); }

struct McjGzipInObj : McjFilterInputStream {
    z_stream zs{};
    bool initialized = false;
    bool eof = false;
    bool closed = false;
    std::vector<uint8_t> in_buf;
    std::vector<uint8_t> out_buf;
    size_t out_pos = 0;

    McjGzipInObj() : McjFilterInputStream(&MCJ_CLS_java_util_zip_GZIPInputStream, nullptr) {}
    ~McjGzipInObj() override {
        if (initialized) {
            inflateEnd(&zs);
            initialized = false;
        }
    }

    bool refill() {
        out_buf.clear();
        out_pos = 0;
        if (eof || !initialized) return false;
        uint8_t tmp[4096];
        auto* chunk = static_cast<McjByteArray*>(mcj_new_prim_array(8, 4096));
        while (out_buf.empty() && !eof) {
            if (zs.avail_in == 0) {
                int32_t n = in->is_read_buf(chunk, 0, 4096);
                if (n <= 0) {
                    mcj_throw_eofe("Unexpected end of ZLIB input stream");
                }
                in_buf.assign(reinterpret_cast<const uint8_t*>(chunk->elems.data()),
                              reinterpret_cast<const uint8_t*>(chunk->elems.data() + n));
                zs.next_in = in_buf.data();
                zs.avail_in = static_cast<uInt>(n);
            }
            zs.next_out = tmp;
            zs.avail_out = sizeof(tmp);
            int ret = inflate(&zs, Z_NO_FLUSH);
            size_t produced = sizeof(tmp) - zs.avail_out;
            if (produced > 0) out_buf.insert(out_buf.end(), tmp, tmp + produced);
            if (ret == Z_STREAM_END) {
                eof = true;
            } else if (ret == Z_DATA_ERROR || ret == Z_MEM_ERROR || ret == Z_NEED_DICT) {
                mcj_throw_zip(zs.msg ? zs.msg : "Not in GZIP format");
            }
        }
        return !out_buf.empty();
    }

    int32_t is_read() override {
        if (closed) mcj_throw_ioe("Stream closed");
        if (out_pos >= out_buf.size() && !refill()) return -1;
        return out_buf[out_pos++];
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (closed) mcj_throw_ioe("Stream closed");
        if (len == 0) return 0;
        if (out_pos >= out_buf.size() && !refill()) return -1;
        size_t avail = out_buf.size() - out_pos;
        size_t take = std::min(avail, static_cast<size_t>(len));
        std::memcpy(b->elems.data() + off, out_buf.data() + out_pos, take);
        out_pos += take;
        return static_cast<int32_t>(take);
    }
    void is_close() override {
        if (!closed) {
            closed = true;
            if (initialized) {
                inflateEnd(&zs);
                initialized = false;
            }
            if (in) in->is_close();
        }
    }
};

McjObj* mcj_new_GZIPInputStream() { return mcj_alloc<McjGzipInObj>(); }
void rt_GZIPIS_init_I(McjObj* self, McjObj* in_obj, int32_t sz) {
    auto* g = static_cast<McjGzipInObj*>(mcj_check_null(self));
    if (!in_obj) mcj_throw_npe();
    if (sz <= 0) mcj_throw_iae("buffer size <= 0");
    g->in = static_cast<McjInputStream*>(in_obj);
    std::memset(&g->zs, 0, sizeof(g->zs));
    if (inflateInit2(&g->zs, 16 + MAX_WBITS) != Z_OK) {
        mcj_throw_ioe("Failed to initialize GZIPInputStream");
    }
    g->initialized = true;
}
void rt_GZIPIS_init(McjObj* self, McjObj* in_obj) { rt_GZIPIS_init_I(self, in_obj, 512); }

// ZipEntry, ZipOutputStream, JarEntry, JarOutputStream, ZipInputStream
static void encode_dos_datetime(int32_t y, int32_t mo, int32_t d, int32_t h, int32_t mi, int32_t s,
                                uint16_t& dos_time, uint16_t& dos_date) {
    if (y < 1980 || y > 2107) {
        dos_date = static_cast<uint16_t>((1u << 5) | 1u); // 1980-01-01
        dos_time = 0;
        return;
    }
    dos_date = static_cast<uint16_t>(((y - 1980) << 9) | (mo << 5) | d);
    dos_time = static_cast<uint16_t>((h << 11) | (mi << 5) | (s >> 1));
}

static bool has_jar_magic(const std::vector<uint8_t>& extra) {
    size_t i = 0;
    while (i + 4 <= extra.size()) {
        uint16_t tag = static_cast<uint16_t>(extra[i] | (extra[i + 1] << 8));
        uint16_t sz = static_cast<uint16_t>(extra[i + 2] | (extra[i + 3] << 8));
        if (tag == 0xCAFEu) return true;
        i += 4 + sz;
    }
    return false;
}

struct McjZipEntryObj : McjObj {
    McjString* name = nullptr;
    McjByteArray* extra = nullptr;
    int64_t size = -1;
    int64_t csize = -1;
    int64_t crc = -1;
    int64_t time_ms = -1;
    uint16_t dos_time = 0;
    uint16_t dos_date = 0;
    bool has_dos_time = false;
    int32_t method = 8; // DEFLATED
    explicit McjZipEntryObj(const McjClassInfo* k = &MCJ_CLS_java_util_zip_ZipEntry) : McjObj(k) {}
    McjString* j_toString() override { return name ? name : mcj_str_from_utf8(""); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(name); v.visit(extra); }
};

McjObj* mcj_new_ZipEntry() { return mcj_alloc<McjZipEntryObj>(); }
McjObj* mcj_new_JarEntry() { return mcj_alloc<McjZipEntryObj>(&MCJ_CLS_java_util_jar_JarEntry); }
void rt_ZipEntry_init_S(McjObj* self, McjObj* name) {
    auto* e = static_cast<McjZipEntryObj*>(mcj_check_null(self));
    mcj_check_null(name);
    e->name = static_cast<McjString*>(name);
}
void rt_ZipEntry_init_ZE(McjObj* self, McjObj* other_obj) {
    auto* e = static_cast<McjZipEntryObj*>(mcj_check_null(self));
    auto* o = static_cast<McjZipEntryObj*>(mcj_check_null(other_obj));
    e->name = o->name;
    e->extra = o->extra;
    e->size = o->size;
    e->csize = o->csize;
    e->crc = o->crc;
    e->time_ms = o->time_ms;
    e->dos_time = o->dos_time;
    e->dos_date = o->dos_date;
    e->has_dos_time = o->has_dos_time;
    e->method = o->method;
}
void rt_ZipEntry_setTimeLocal(McjObj* self, McjObj* ldt) {
    auto* e = static_cast<McjZipEntryObj*>(mcj_check_null(self));
    if (!ldt) {
        e->has_dos_time = false;
        e->dos_time = 0;
        e->dos_date = 0;
        return;
    }
    encode_dos_datetime(rt_LocalDateTime_getYear(ldt), rt_LocalDateTime_getMonthValue(ldt),
                        rt_LocalDateTime_getDayOfMonth(ldt), rt_LocalDateTime_getHour(ldt),
                        rt_LocalDateTime_getMinute(ldt), rt_LocalDateTime_getSecond(ldt),
                        e->dos_time, e->dos_date);
    e->has_dos_time = true;
}
McjObj* rt_ZipEntry_getTimeLocal(McjObj* self) {
    auto* e = static_cast<McjZipEntryObj*>(mcj_check_null(self));
    if (!e->has_dos_time) return nullptr;
    int32_t y = ((e->dos_date >> 9) & 0x7F) + 1980;
    int32_t mo = (e->dos_date >> 5) & 0x0F;
    int32_t d = e->dos_date & 0x1F;
    int32_t h = (e->dos_time >> 11) & 0x1F;
    int32_t mi = (e->dos_time >> 5) & 0x3F;
    int32_t s = (e->dos_time & 0x1F) * 2;
    return rt_LocalDateTime_of_6(y, mo, d, h, mi, s);
}
void rt_ZipEntry_setExtra(McjObj* self, McjObj* extra_obj) {
    auto* e = static_cast<McjZipEntryObj*>(mcj_check_null(self));
    if (!extra_obj) { e->extra = nullptr; return; }
    auto* arr = static_cast<McjByteArray*>(extra_obj);
    if (arr->length > 0xFFFF) mcj_throw_iae("invalid extra field length");
    e->extra = arr;
}
McjObj* rt_ZipEntry_getExtra(McjObj* self) { return static_cast<McjZipEntryObj*>(mcj_check_null(self))->extra; }
McjObj* rt_JarEntry_getAttributes(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_ZipEntry_getName(McjObj* self) { return static_cast<McjZipEntryObj*>(mcj_check_null(self))->name; }
int64_t rt_ZipEntry_getSize(McjObj* self) { return static_cast<McjZipEntryObj*>(mcj_check_null(self))->size; }
void rt_ZipEntry_setSize(McjObj* self, int64_t sz) {
    if (sz < 0) mcj_throw_iae("invalid entry size");
    static_cast<McjZipEntryObj*>(mcj_check_null(self))->size = sz;
}
int64_t rt_ZipEntry_getCompressedSize(McjObj* self) { return static_cast<McjZipEntryObj*>(mcj_check_null(self))->csize; }
int64_t rt_ZipEntry_getCrc(McjObj* self) { return static_cast<McjZipEntryObj*>(mcj_check_null(self))->crc; }
int32_t rt_ZipEntry_isDirectory(McjObj* self) {
    auto* e = static_cast<McjZipEntryObj*>(mcj_check_null(self));
    if (!e->name || e->name->data.empty()) return 0;
    return e->name->data.back() == u'/' ? 1 : 0;
}
void rt_ZipEntry_setMethod(McjObj* self, int32_t method) {
    if (method != 0 && method != 8) mcj_throw_iae("invalid compression method");
    static_cast<McjZipEntryObj*>(mcj_check_null(self))->method = method;
}
int32_t rt_ZipEntry_getMethod(McjObj* self) { return static_cast<McjZipEntryObj*>(mcj_check_null(self))->method; }

struct ZipCentralRec {
    std::string name;
    uint16_t version;
    uint16_t method;
    uint16_t dos_time;
    uint16_t dos_date;
    uint32_t crc;
    uint32_t csize;
    uint32_t usize;
    uint32_t offset;
    std::vector<uint8_t> extra;
};

struct McjZipOutObj : McjFilterOutputStream {
    McjZipEntryObj* current = nullptr;
    std::vector<uint8_t> cur_data;
    std::vector<uint8_t> cur_extra;
    std::vector<ZipCentralRec> records;
    uint32_t bytes_written = 0;
    bool finished = false;
    bool closed = false;
    bool is_jar = false;
    bool first_entry = true;

    explicit McjZipOutObj(const McjClassInfo* k = &MCJ_CLS_java_util_zip_ZipOutputStream, bool jar = false)
        : McjFilterOutputStream(k, nullptr), is_jar(jar) {}

    void write_bytes(const uint8_t* p, size_t n) {
        os_write_raw(out, p, n);
        bytes_written += static_cast<uint32_t>(n);
    }

    void close_current_entry() {
        if (!current) return;
        std::string nm = current->name ? current->name->to_utf8() : "";
        uint32_t c = static_cast<uint32_t>(crc32(0L, cur_data.empty() ? Z_NULL : cur_data.data(),
                                                 static_cast<uInt>(cur_data.size())));
        uint16_t method = static_cast<uint16_t>(current->method);
        uint16_t ver = (method == 0) ? 10 : 20;
        uint16_t dt = current->has_dos_time ? current->dos_time : 0;
        uint16_t dd = current->has_dos_time ? current->dos_date : 0;
        std::vector<uint8_t> payload;
        if (method == 0) {
            payload = cur_data;
        } else {
            z_stream zs{};
            if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
                mcj_throw_zip("deflateInit2 failed");
            }
            payload.resize(deflateBound(&zs, static_cast<uLong>(cur_data.size())) + 16);
            zs.next_in = cur_data.empty() ? Z_NULL : cur_data.data();
            zs.avail_in = static_cast<uInt>(cur_data.size());
            zs.next_out = payload.data();
            zs.avail_out = static_cast<uInt>(payload.size());
            int ret = deflate(&zs, Z_FINISH);
            size_t out_len = payload.size() - zs.avail_out;
            deflateEnd(&zs);
            if (ret != Z_STREAM_END) mcj_throw_zip("zip deflate failed");
            payload.resize(out_len);
        }

        uint32_t local_off = bytes_written;
        std::vector<uint8_t> hdr;
        write_u32_le(hdr, 0x04034b50u); // local file header sig
        write_u16_le(hdr, ver);         // version needed (10=STORED, 20=DEFLATED)
        write_u16_le(hdr, 0x0800);      // UTF-8 flag
        write_u16_le(hdr, method);
        write_u16_le(hdr, dt);
        write_u16_le(hdr, dd);
        write_u32_le(hdr, c);
        write_u32_le(hdr, static_cast<uint32_t>(payload.size()));
        write_u32_le(hdr, static_cast<uint32_t>(cur_data.size()));
        write_u16_le(hdr, static_cast<uint16_t>(nm.size()));
        write_u16_le(hdr, static_cast<uint16_t>(cur_extra.size()));
        hdr.insert(hdr.end(), nm.begin(), nm.end());
        hdr.insert(hdr.end(), cur_extra.begin(), cur_extra.end());
        write_bytes(hdr.data(), hdr.size());
        if (!payload.empty()) write_bytes(payload.data(), payload.size());

        current->crc = c;
        current->csize = static_cast<int64_t>(payload.size());
        current->size = static_cast<int64_t>(cur_data.size());
        records.push_back(ZipCentralRec{std::move(nm), ver, method, dt, dd, c,
                                        static_cast<uint32_t>(payload.size()),
                                        static_cast<uint32_t>(cur_data.size()), local_off,
                                        std::move(cur_extra)});
        cur_data.clear();
        cur_extra.clear();
        current = nullptr;
    }

    void do_finish() {
        if (finished) return;
        close_current_entry();
        if (records.empty()) mcj_throw_zip("ZIP file must have at least one entry");
        uint32_t cd_off = bytes_written;
        std::vector<uint8_t> cd;
        for (const auto& r : records) {
            write_u32_le(cd, 0x02014b50u); // central dir sig
            write_u16_le(cd, r.version);   // version made by
            write_u16_le(cd, r.version);   // version needed
            write_u16_le(cd, 0x0800);      // UTF-8 flag
            write_u16_le(cd, r.method);
            write_u16_le(cd, r.dos_time);
            write_u16_le(cd, r.dos_date);
            write_u32_le(cd, r.crc);
            write_u32_le(cd, r.csize);
            write_u32_le(cd, r.usize);
            write_u16_le(cd, static_cast<uint16_t>(r.name.size()));
            write_u16_le(cd, static_cast<uint16_t>(r.extra.size()));
            write_u16_le(cd, 0); // comment
            write_u16_le(cd, 0); // disk
            write_u16_le(cd, 0); // internal attrs
            write_u32_le(cd, 0); // external attrs
            write_u32_le(cd, r.offset);
            cd.insert(cd.end(), r.name.begin(), r.name.end());
            cd.insert(cd.end(), r.extra.begin(), r.extra.end());
        }
        uint32_t cd_size = static_cast<uint32_t>(cd.size());
        write_bytes(cd.data(), cd.size());

        std::vector<uint8_t> eocd;
        write_u32_le(eocd, 0x06054b50u);
        write_u16_le(eocd, 0);
        write_u16_le(eocd, 0);
        write_u16_le(eocd, static_cast<uint16_t>(records.size()));
        write_u16_le(eocd, static_cast<uint16_t>(records.size()));
        write_u32_le(eocd, cd_size);
        write_u32_le(eocd, cd_off);
        write_u16_le(eocd, 0);
        write_bytes(eocd.data(), eocd.size());
        finished = true;
    }

    void os_write(int32_t b) override {
        if (closed) mcj_throw_ioe("Stream closed");
        if (!current) mcj_throw_zip("no current ZIP entry");
        cur_data.push_back(static_cast<uint8_t>(b & 0xFF));
    }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (closed) mcj_throw_ioe("Stream closed");
        if (!current) mcj_throw_zip("no current ZIP entry");
        if (len > 0) {
            cur_data.insert(cur_data.end(),
                            reinterpret_cast<const uint8_t*>(b->elems.data() + off),
                            reinterpret_cast<const uint8_t*>(b->elems.data() + off + len));
        }
    }
    void os_close() override {
        if (!closed) {
            if (!finished && (!records.empty() || current)) do_finish();
            closed = true;
            if (out) out->os_close();
        }
    }
    void mcj_trace(McjGcVisitor& v) override {
        McjFilterOutputStream::mcj_trace(v);
        v.visit(current);
    }
};

McjObj* mcj_new_ZipOutputStream() { return mcj_alloc<McjZipOutObj>(); }
McjObj* mcj_new_JarOutputStream() { return mcj_alloc<McjZipOutObj>(&MCJ_CLS_java_util_jar_JarOutputStream, true); }
void rt_ZipOS_init(McjObj* self, McjObj* out_obj) {
    auto* z = static_cast<McjZipOutObj*>(mcj_check_null(self));
    if (!out_obj) mcj_throw_npe();
    z->out = static_cast<McjOutputStream*>(out_obj);
}
void rt_ZipOS_putNextEntry(McjObj* self, McjObj* entry) {
    auto* z = static_cast<McjZipOutObj*>(mcj_check_null(self));
    if (!entry) mcj_throw_npe();
    if (z->closed) mcj_throw_ioe("Stream closed");
    if (z->current) z->close_current_entry();
    auto* ze = static_cast<McjZipEntryObj*>(entry);
    z->current = ze;
    z->cur_data.clear();
    z->cur_extra.clear();
    if (ze->extra && ze->extra->length > 0) {
        z->cur_extra.assign(reinterpret_cast<const uint8_t*>(ze->extra->elems.data()),
                            reinterpret_cast<const uint8_t*>(ze->extra->elems.data() + ze->extra->length));
    }
    if (z->is_jar && z->first_entry) {
        if (!has_jar_magic(z->cur_extra)) {
            static constexpr uint8_t kJarMagic[4] = {0xFE, 0xCA, 0x00, 0x00};
            z->cur_extra.insert(z->cur_extra.begin(), kJarMagic, kJarMagic + 4);
        }
        z->first_entry = false;
    }
}
void rt_JarOS_init(McjObj* self, McjObj* out_obj) {
    rt_ZipOS_init(self, out_obj);
    static_cast<McjZipOutObj*>(self)->is_jar = true;
}
void rt_JarOS_init_M(McjObj* self, McjObj* out_obj, McjObj* man) {
    McjGcKeep _ks(self);
    McjGcKeep _km(man);
    rt_JarOS_init(self, out_obj);
    if (!man) mcj_throw_npe("man");
    McjObj* e = mcj_new_ZipEntry();
    McjGcKeep _ke(e);
    rt_ZipEntry_init_S(e, mcj_str_literal("META-INF/MANIFEST.MF", 20));
    rt_ZipOS_putNextEntry(self, e);
    rt_JarManifest_write(man, self);
    rt_ZipOS_closeEntry(self);
}
void rt_ZipOS_closeEntry(McjObj* self) { static_cast<McjZipOutObj*>(mcj_check_null(self))->close_current_entry(); }
void rt_ZipOS_finish(McjObj* self) { static_cast<McjZipOutObj*>(mcj_check_null(self))->do_finish(); }

struct McjZipInObj : McjFilterInputStream {
    std::vector<uint8_t> entry_data;
    size_t entry_pos = 0;
    bool has_entry = false;
    bool closed = false;
    // Small pushback buffer for streaming inflate of data-descriptor entries
    std::vector<uint8_t> pushback;

    McjZipInObj() : McjFilterInputStream(&MCJ_CLS_java_util_zip_ZipInputStream, nullptr) {}

    bool read_exact_pb(uint8_t* dst, size_t len) {
        size_t got = 0;
        while (got < len && !pushback.empty()) {
            dst[got++] = pushback.back();
            pushback.pop_back();
        }
        if (got < len) return is_read_exact(in, dst + got, len - got);
        return true;
    }

    int32_t read_one_pb() {
        if (!pushback.empty()) {
            uint8_t b = pushback.back();
            pushback.pop_back();
            return b;
        }
        return in->is_read();
    }

    McjObj* next_entry() {
        if (closed) mcj_throw_ioe("Stream closed");
        entry_data.clear();
        entry_pos = 0;
        has_entry = false;

        uint8_t hdr[30];
        if (!read_exact_pb(hdr, 4)) return nullptr;
        uint32_t sig = read_u32_le(hdr);
        if (sig != 0x04034b50u) {
            return nullptr; // Central directory or end
        }
        if (!read_exact_pb(hdr + 4, 26)) mcj_throw_eofe("Unexpected EOF in ZIP header");
        uint16_t flags = read_u16_le(hdr + 6);
        uint16_t method = read_u16_le(hdr + 8);
        uint32_t crc = read_u32_le(hdr + 14);
        uint32_t csize = read_u32_le(hdr + 18);
        uint32_t usize = read_u32_le(hdr + 22);
        uint16_t name_len = read_u16_le(hdr + 26);
        uint16_t extra_len = read_u16_le(hdr + 28);

        std::string name(name_len, '\0');
        if (name_len > 0 && !read_exact_pb(reinterpret_cast<uint8_t*>(name.data()), name_len)) {
            mcj_throw_eofe("Unexpected EOF reading ZIP entry name");
        }
        if (extra_len > 0) {
            std::vector<uint8_t> extra(extra_len);
            if (!read_exact_pb(extra.data(), extra_len)) mcj_throw_eofe("Unexpected EOF reading ZIP extra");
        }

        auto* e = mcj_alloc<McjZipEntryObj>();
        e->name = mcj_str_from_utf8(name);
        e->method = method;
        e->crc = crc;
        e->csize = csize;
        e->size = usize;

        bool has_dd = (flags & 0x0008) != 0;
        if (method == 0) {
            entry_data.resize(usize);
            if (usize > 0 && !read_exact_pb(entry_data.data(), usize)) {
                mcj_throw_eofe("Unexpected EOF reading STORED ZIP entry");
            }
        } else if (method == 8) {
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) mcj_throw_zip("inflateInit2 failed");
            uint8_t out_tmp[4096];
            if (!has_dd) {
                std::vector<uint8_t> comp(csize);
                if (csize > 0 && !read_exact_pb(comp.data(), csize)) {
                    inflateEnd(&zs);
                    mcj_throw_eofe("Unexpected EOF reading DEFLATED ZIP entry");
                }
                zs.next_in = comp.empty() ? Z_NULL : comp.data();
                zs.avail_in = static_cast<uInt>(comp.size());
                int ret = Z_OK;
                while (ret != Z_STREAM_END) {
                    zs.next_out = out_tmp;
                    zs.avail_out = sizeof(out_tmp);
                    ret = inflate(&zs, Z_NO_FLUSH);
                    size_t prod = sizeof(out_tmp) - zs.avail_out;
                    if (prod > 0) entry_data.insert(entry_data.end(), out_tmp, out_tmp + prod);
                    if (ret == Z_DATA_ERROR || ret == Z_MEM_ERROR) {
                        inflateEnd(&zs);
                        mcj_throw_zip("corrupt DEFLATED ZIP entry");
                    }
                    if (ret == Z_BUF_ERROR && zs.avail_in == 0) break;
                }
            } else {
                // Streaming inflate byte-by-byte / small chunks until Z_STREAM_END
                int ret = Z_OK;
                uint8_t in_byte = 0;
                while (ret != Z_STREAM_END) {
                    if (zs.avail_in == 0) {
                        int32_t b = read_one_pb();
                        if (b < 0) {
                            inflateEnd(&zs);
                            mcj_throw_eofe("Unexpected EOF in ZIP entry");
                        }
                        in_byte = static_cast<uint8_t>(b);
                        zs.next_in = &in_byte;
                        zs.avail_in = 1;
                    }
                    zs.next_out = out_tmp;
                    zs.avail_out = sizeof(out_tmp);
                    ret = inflate(&zs, Z_NO_FLUSH);
                    size_t prod = sizeof(out_tmp) - zs.avail_out;
                    if (prod > 0) entry_data.insert(entry_data.end(), out_tmp, out_tmp + prod);
                    if (ret == Z_DATA_ERROR || ret == Z_MEM_ERROR) {
                        inflateEnd(&zs);
                        mcj_throw_zip("corrupt DEFLATED ZIP entry");
                    }
                }
                // Consume data descriptor (12 bytes, or 16 if optional 0x08074b50 signature present)
                uint8_t dd[12];
                if (!read_exact_pb(dd, 12)) {
                    inflateEnd(&zs);
                    mcj_throw_eofe("Unexpected EOF in ZIP data descriptor");
                }
                if (read_u32_le(dd) == 0x08074b50u) {
                    uint8_t tail[4];
                    if (!read_exact_pb(tail, 4)) {
                        inflateEnd(&zs);
                        mcj_throw_eofe("Unexpected EOF in ZIP data descriptor");
                    }
                    e->crc = read_u32_le(dd + 4);
                    e->csize = read_u32_le(dd + 8);
                    e->size = read_u32_le(tail);
                } else {
                    e->crc = read_u32_le(dd);
                    e->csize = read_u32_le(dd + 4);
                    e->size = read_u32_le(dd + 8);
                }
            }
            inflateEnd(&zs);
        } else {
            mcj_throw_zip("unsupported compression method");
        }

        has_entry = true;
        return e;
    }

    int32_t is_read() override {
        if (closed) mcj_throw_ioe("Stream closed");
        if (!has_entry || entry_pos >= entry_data.size()) return -1;
        return entry_data[entry_pos++];
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (closed) mcj_throw_ioe("Stream closed");
        if (len == 0) return 0;
        if (!has_entry || entry_pos >= entry_data.size()) return -1;
        size_t take = std::min(entry_data.size() - entry_pos, static_cast<size_t>(len));
        std::memcpy(b->elems.data() + off, entry_data.data() + entry_pos, take);
        entry_pos += take;
        return static_cast<int32_t>(take);
    }
    void is_close() override {
        if (!closed) {
            closed = true;
            has_entry = false;
            entry_data.clear();
            if (in) in->is_close();
        }
    }
};

McjObj* mcj_new_ZipInputStream() { return mcj_alloc<McjZipInObj>(); }
void rt_ZipIS_init(McjObj* self, McjObj* in_obj) {
    auto* z = static_cast<McjZipInObj*>(mcj_check_null(self));
    if (!in_obj) mcj_throw_npe();
    z->in = static_cast<McjInputStream*>(in_obj);
}
McjObj* rt_ZipIS_getNextEntry(McjObj* self) {
    return static_cast<McjZipInObj*>(mcj_check_null(self))->next_entry();
}
void rt_ZipIS_closeEntry(McjObj* self) {
    auto* z = static_cast<McjZipInObj*>(mcj_check_null(self));
    z->has_entry = false;
    z->entry_data.clear();
    z->entry_pos = 0;
}

// SDK-tool Phase B: RoundingMode.values, ZipEntry.setCrc/setTime, thread-safe ZipFile
McjObj* rt_RoundingMode_values() {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_math_RoundingMode, 8);
    for (int32_t i = 0; i < 8; ++i) arr->elems[static_cast<size_t>(i)] = mcj_rounding_mode(i);
    return arr;
}
void rt_ZipEntry_setCrc(McjObj* self, int64_t crc) {
    if (crc < 0 || crc > 0xFFFFFFFFLL) mcj_throw_iae("invalid entry crc-32");
    static_cast<McjZipEntryObj*>(mcj_check_null(self))->crc = crc;
}
void rt_ZipEntry_setTime(McjObj* self, int64_t t) {
    auto* e = static_cast<McjZipEntryObj*>(mcj_check_null(self));
    e->time_ms = t;
    std::time_t tt = static_cast<std::time_t>(t / 1000LL);
    struct tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    encode_dos_datetime(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                        lt.tm_hour, lt.tm_min, lt.tm_sec > 59 ? 59 : lt.tm_sec,
                        e->dos_time, e->dos_date);
    e->has_dos_time = true;
}
int64_t rt_ZipEntry_getTime(McjObj* self) {
    return static_cast<McjZipEntryObj*>(mcj_check_null(self))->time_ms;
}

namespace {
struct ZipCdRecord {
    std::string name;
    uint16_t method = 0;
    uint32_t crc = 0;
    uint64_t csize = 0;
    uint64_t usize = 0;
    uint64_t local_off = 0;
};

static bool pread_all(int fd, uint8_t* dst, size_t len, uint64_t off) {
#ifdef _WIN32
    HANDLE h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t got = 0;
    while (got < len) {
        uint64_t cur_off = off + got;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(cur_off & 0xFFFFFFFFULL);
        ov.OffsetHigh = static_cast<DWORD>(cur_off >> 32);
        size_t rem = len - got;
        DWORD chunk = rem > 0x7FFFFFFFu ? 0x7FFFFFFFu : static_cast<DWORD>(rem);
        DWORD n = 0;
        if (!ReadFile(h, dst + got, chunk, &n, &ov) || n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
#else
    size_t got = 0;
    while (got < len) {
        ssize_t r = ::pread(fd, dst + got, len - got, static_cast<off_t>(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
#endif
}

struct ZipBacking {
    const uint8_t* data = nullptr; // non-null when read-only mmap succeeded
    size_t map_len = 0;
    uint64_t file_size = 0;
    int fd = -1; // fallback when empty/non-regular/unmappable
    std::vector<ZipCdRecord> records;
    std::unordered_map<std::string, size_t> index;

    ~ZipBacking() {
        if (data && map_len > 0) {
#ifdef _WIN32
            UnmapViewOfFile(data);
#else
            ::munmap(const_cast<uint8_t*>(data), map_len);
#endif
        }
        if (fd >= 0) {
#ifdef _WIN32
            ::_close(fd);
#else
            ::close(fd);
#endif
        }
    }

    const uint8_t* slice(uint64_t off, size_t len) const noexcept {
        if (!data || off > file_size || len > file_size - off) return nullptr;
        return data + off;
    }

    bool read_at(uint64_t off, uint8_t* dst, size_t len) const noexcept {
        if (len == 0) return off <= file_size;
        if (off > file_size || len > file_size - off) return false;
        if (data) {
            std::memcpy(dst, data + off, len);
            return true;
        }
        return fd >= 0 && pread_all(fd, dst, len, off);
    }
};

struct TlsZipInflate {
    z_stream zs {};
    bool initialized = false;
    std::vector<uint8_t> scratch;
    static constexpr size_t kMaxRetainedScratch = 4u * 1024u * 1024u;

    ~TlsZipInflate() {
        if (initialized) {
            inflateEnd(&zs);
            initialized = false;
        }
    }

    bool prepare() noexcept {
        if (!initialized) {
            std::memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
            initialized = true;
            return true;
        }
        zs.next_in = Z_NULL;
        zs.avail_in = 0;
        zs.next_out = Z_NULL;
        zs.avail_out = 0;
        if (inflateReset2(&zs, -MAX_WBITS) != Z_OK) {
            inflateEnd(&zs);
            std::memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                initialized = false;
                return false;
            }
        }
        return true;
    }

    void trim_scratch() {
        if (scratch.capacity() > kMaxRetainedScratch) {
            std::vector<uint8_t>().swap(scratch);
        }
    }
};

static TlsZipInflate& tls_zip_inflate() {
    static thread_local TlsZipInflate st;
    return st;
}

struct McjZipFileObj : McjObj {
    static constexpr uint64_t kOpenBit = 1ULL;
    static constexpr uint64_t kReaderInc = 2ULL;

    std::string path;
    // Bit 0: open flag (cleared at most once by j_close()).
    // Bits 1..63: active reader count holding a reference to `backing`.
    // Whichever of j_close() or release_backing() drops `state` to 0 deletes `backing`.
    std::atomic<uint64_t> state{0};
    ZipBacking* backing = nullptr;

    McjZipFileObj() : McjObj(&MCJ_CLS_java_util_zip_ZipFile) {}
    ~McjZipFileObj() override { j_close(); }

    ZipBacking* acquire_backing() noexcept {
        uint64_t s = state.load(std::memory_order_acquire);
        while (s & kOpenBit) {
            if (state.compare_exchange_weak(s, s + kReaderInc,
                                            std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
                return backing;
            }
        }
        return nullptr;
    }

    void release_backing() noexcept {
        uint64_t prev = state.fetch_sub(kReaderInc, std::memory_order_acq_rel);
        if (prev == kReaderInc) {
            ZipBacking* b = backing;
            backing = nullptr;
            delete b;
        }
    }

    void j_close() override {
        uint64_t prev = state.fetch_and(~kOpenBit, std::memory_order_acq_rel);
        if (prev == kOpenBit) {
            ZipBacking* b = backing;
            backing = nullptr;
            delete b;
        }
    }
};

// Caller must pin `zf` with McjGcKeep in an enclosing scope so `~ZipBackingGuard`
// can safely decrement `zf->state` even if a GC runs during the guarded call.
struct ZipBackingGuard {
    McjZipFileObj* zf = nullptr;
    ZipBacking* b = nullptr;
    explicit ZipBackingGuard(McjZipFileObj* z) : zf(z), b(z->acquire_backing()) {}
    ~ZipBackingGuard() {
        if (b) zf->release_backing();
    }
    ZipBackingGuard(const ZipBackingGuard&) = delete;
    ZipBackingGuard& operator=(const ZipBackingGuard&) = delete;
    explicit operator bool() const noexcept { return b != nullptr; }
    ZipBacking* operator->() const noexcept { return b; }
};

static uint64_t read_u64_le_z(const uint8_t* p) {
    return static_cast<uint64_t>(read_u32_le(p)) | (static_cast<uint64_t>(read_u32_le(p + 4)) << 32);
}
static McjZipEntryObj* record_to_entry(const ZipCdRecord& r) {
    auto* e = mcj_alloc<McjZipEntryObj>();
    McjGcKeep _ke(e);
    e->name = mcj_str_from_utf8(r.name);
    e->method = static_cast<int32_t>(r.method);
    e->crc = static_cast<int64_t>(r.crc);
    e->csize = static_cast<int64_t>(r.csize);
    e->size = static_cast<int64_t>(r.usize);
    return e;
}
} // namespace

McjObj* mcj_new_ZipFile() { return mcj_alloc<McjZipFileObj>(); }
void rt_ZipFile_init_S(McjObj* self, McjObj* path_obj) {
    auto* zf = static_cast<McjZipFileObj*>(mcj_check_null(self));
    McjGcKeep _kzf(zf);
    McjGcKeep _kp(path_obj);
    zf->j_close();
    zf->path = static_cast<McjString*>(mcj_check_null(path_obj))->to_utf8();
#ifdef _WIN32
    int fd = ::_open(zf->path.c_str(), _O_RDONLY | _O_BINARY);
    if (fd < 0) mcj_throw_fnfe(zf->path.c_str());
    struct __stat64 st {};
    if (::_fstat64(fd, &st) != 0 || st.st_size < 22) {
        ::_close(fd);
        mcj_throw_zip(("zip file too small: " + zf->path).c_str());
    }
#else
    int fd = ::open(zf->path.c_str(), O_RDONLY);
    if (fd < 0) mcj_throw_fnfe(zf->path.c_str());
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < 22) {
        ::close(fd);
        mcj_throw_zip(("zip file too small: " + zf->path).c_str());
    }
#endif
    uint64_t fsz = static_cast<uint64_t>(st.st_size);
    auto backing = std::make_unique<ZipBacking>();
    backing->file_size = fsz;
    if (S_ISREG(st.st_mode) && fsz <= static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        size_t mlen = static_cast<size_t>(fsz);
#ifdef _WIN32
        HANDLE h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
        if (h != INVALID_HANDLE_VALUE) {
            HANDLE mh = CreateFileMappingA(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
            if (mh != nullptr) {
                void* mapped = MapViewOfFile(mh, FILE_MAP_READ, 0, 0, mlen);
                CloseHandle(mh);
                if (mapped != nullptr) {
                    backing->data = static_cast<const uint8_t*>(mapped);
                    backing->map_len = mlen;
                    ::_close(fd);
                    fd = -1;
                }
            }
        }
#else
        void* mapped = ::mmap(nullptr, mlen, PROT_READ, MAP_PRIVATE, fd, 0);
        if (mapped != MAP_FAILED) {
            backing->data = static_cast<const uint8_t*>(mapped);
            backing->map_len = mlen;
            ::close(fd);
            fd = -1;
            // Hint prefault for typical archives; avoid pulling giant APKs eagerly.
            constexpr size_t kWillNeedLimit = 64u * 1024u * 1024u;
            ::madvise(mapped, mlen, mlen <= kWillNeedLimit ? MADV_WILLNEED : MADV_RANDOM);
        }
#endif
    }
    if (fd >= 0) backing->fd = fd;

    size_t tail_len = static_cast<size_t>(std::min<uint64_t>(fsz, 65557));
    uint64_t tail_off = fsz - tail_len;
    std::vector<uint8_t> tail_buf;
    const uint8_t* tail = backing->slice(tail_off, tail_len);
    if (!tail) {
        tail_buf.resize(tail_len);
        if (!backing->read_at(tail_off, tail_buf.data(), tail_len)) {
            mcj_throw_ioe("Failed to read ZIP EOCD");
        }
        tail = tail_buf.data();
    }
    int64_t eocd_pos = -1;
    int64_t eocd_fallback = -1;
    for (int64_t i = static_cast<int64_t>(tail_len) - 22; i >= 0; --i) {
        if (read_u32_le(tail + i) == 0x06054b50u) {
            if (eocd_fallback < 0) eocd_fallback = i;
            uint16_t comment_len = read_u16_le(tail + i + 20);
            if (static_cast<size_t>(comment_len) == tail_len - 22u - static_cast<size_t>(i)) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0) eocd_pos = eocd_fallback;
    if (eocd_pos < 0) {
        mcj_throw_zip(("zip END header not found: " + zf->path).c_str());
    }
    uint64_t total_entries = read_u16_le(tail + eocd_pos + 10);
    uint64_t cd_size = read_u32_le(tail + eocd_pos + 12);
    uint64_t cd_off = read_u32_le(tail + eocd_pos + 16);
    if (cd_off == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu || total_entries == 0xFFFFu) {
        if (eocd_pos >= 20 && read_u32_le(tail + eocd_pos - 20) == 0x07064b50u) {
            uint64_t z64_off = read_u64_le_z(tail + eocd_pos - 12);
            uint8_t z64[56];
            if (backing->read_at(z64_off, z64, 56) && read_u32_le(z64) == 0x06064b50u) {
                if (total_entries == 0xFFFFu) total_entries = read_u64_le_z(z64 + 32);
                if (cd_size == 0xFFFFFFFFu) cd_size = read_u64_le_z(z64 + 40);
                if (cd_off == 0xFFFFFFFFu) cd_off = read_u64_le_z(z64 + 48);
            }
        }
    }
    if (cd_off > fsz || cd_size > fsz - cd_off ||
        cd_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        mcj_throw_zip("Invalid ZIP central directory bounds");
    }
    size_t cd_len = static_cast<size_t>(cd_size);
    std::vector<uint8_t> cd_buf;
    const uint8_t* cd = backing->slice(cd_off, cd_len);
    if (!cd) {
        cd_buf.resize(cd_len);
        if (!backing->read_at(cd_off, cd_buf.data(), cd_len)) {
            mcj_throw_ioe("Failed to read ZIP central directory");
        }
        cd = cd_buf.data();
    }
    size_t hint = static_cast<size_t>(std::min<uint64_t>(total_entries, cd_len / 46u));
    if (hint > 0) {
        backing->records.reserve(hint);
        backing->index.reserve(hint);
    }
    size_t pos = 0;
    while (pos + 46 <= cd_len && read_u32_le(cd + pos) == 0x02014b50u) {
        ZipCdRecord r;
        r.method = read_u16_le(cd + pos + 10);
        r.crc = read_u32_le(cd + pos + 16);
        r.csize = read_u32_le(cd + pos + 20);
        r.usize = read_u32_le(cd + pos + 24);
        uint16_t nlen = read_u16_le(cd + pos + 28);
        uint16_t elen = read_u16_le(cd + pos + 30);
        uint16_t clen = read_u16_le(cd + pos + 32);
        r.local_off = read_u32_le(cd + pos + 42);
        size_t rec_len = 46u + static_cast<size_t>(nlen) + static_cast<size_t>(elen) + static_cast<size_t>(clen);
        if (rec_len > cd_len - pos) break;
        r.name.assign(reinterpret_cast<const char*>(cd + pos + 46), nlen);
        // Handle ZIP64 extra field if needed
        if (r.usize == 0xFFFFFFFFu || r.csize == 0xFFFFFFFFu || r.local_off == 0xFFFFFFFFu) {
            size_t ep = pos + 46u + nlen, eend = ep + elen;
            while (ep + 4 <= eend) {
                uint16_t eid = read_u16_le(cd + ep);
                uint16_t esz = read_u16_le(cd + ep + 2);
                ep += 4;
                if (esz > eend - ep) break;
                if (eid == 0x0001u) {
                    size_t zp = ep, zend = ep + esz;
                    if (r.usize == 0xFFFFFFFFu && zp + 8 <= zend) { r.usize = read_u64_le_z(cd + zp); zp += 8; }
                    if (r.csize == 0xFFFFFFFFu && zp + 8 <= zend) { r.csize = read_u64_le_z(cd + zp); zp += 8; }
                    if (r.local_off == 0xFFFFFFFFu && zp + 8 <= zend) { r.local_off = read_u64_le_z(cd + zp); }
                }
                ep += esz;
            }
        }
        backing->index[r.name] = backing->records.size();
        backing->records.push_back(std::move(r));
        pos += rec_len;
    }
    zf->backing = backing.release();
    zf->state.store(McjZipFileObj::kOpenBit, std::memory_order_release);
}
void rt_ZipFile_init_F(McjObj* self, McjObj* file_obj) { rt_ZipFile_init_S(self, rt_File_getPath(file_obj)); }
void rt_ZipFile_init_FCs(McjObj* self, McjObj* file_obj, McjObj* /*cs*/) { rt_ZipFile_init_S(self, rt_File_getPath(file_obj)); }
void rt_ZipFile_init_FI(McjObj* self, McjObj* file_obj, int32_t /*mode*/) { rt_ZipFile_init_S(self, rt_File_getPath(file_obj)); }
McjObj* rt_ZipFile_entries(McjObj* self) {
    auto* zf = static_cast<McjZipFileObj*>(mcj_check_null(self));
    McjGcKeep _kzf(zf);
    ZipBackingGuard b(zf);
    if (!b) mcj_throw_ise("zip file closed");
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    for (const auto& r : b->records) rt_Collection_add(list, record_to_entry(r));
    return mcj_wrap_enumeration(list->j_iterator());
}
McjObj* rt_ZipFile_getEntry(McjObj* self, McjObj* name_obj) {
    auto* zf = static_cast<McjZipFileObj*>(mcj_check_null(self));
    McjGcKeep _kzf(zf);
    McjGcKeep _kn(name_obj);
    ZipBackingGuard b(zf);
    if (!b) mcj_throw_ise("zip file closed");
    if (!name_obj) return nullptr;
    auto it = b->index.find(static_cast<McjString*>(name_obj)->to_utf8());
    if (it == b->index.end()) return nullptr;
    return record_to_entry(b->records[it->second]);
}
McjObj* rt_ZipFile_getInputStream(McjObj* self, McjObj* entry_obj) {
    auto* zf = static_cast<McjZipFileObj*>(mcj_check_null(self));
    auto* ze = static_cast<McjZipEntryObj*>(mcj_check_null(entry_obj));
    McjGcKeep _kzf(zf);
    McjGcKeep _kze(ze);
    ZipBackingGuard b(zf);
    if (!b) mcj_throw_ise("zip file closed");
    if (!ze->name) return nullptr;
    auto it = b->index.find(ze->name->to_utf8());
    if (it == b->index.end()) return nullptr;
    const ZipCdRecord& r = b->records[it->second];
    if (r.local_off > b->file_size || 30u > b->file_size - r.local_off) {
        mcj_throw_zip("Invalid ZIP local file header");
    }
    uint8_t lhdr_buf[30];
    const uint8_t* lhdr = b->slice(r.local_off, 30u);
    if (!lhdr) {
        if (!b->read_at(r.local_off, lhdr_buf, 30u)) {
            mcj_throw_zip("Invalid ZIP local file header");
        }
        lhdr = lhdr_buf;
    }
    if (read_u32_le(lhdr) != 0x04034b50u) {
        mcj_throw_zip("Invalid ZIP local file header");
    }
    uint64_t lhdr_len = 30ULL + read_u16_le(lhdr + 26) + read_u16_le(lhdr + 28);
    if (lhdr_len > b->file_size - r.local_off) {
        mcj_throw_zip("Invalid ZIP local file header bounds");
    }
    uint64_t data_off = r.local_off + lhdr_len;
    uint64_t rem = b->file_size - data_off;
    if (r.usize > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
        mcj_throw_zip("ZIP entry too large");
    }
    McjObj* out_arr = nullptr;
    if (r.method == 0) {
        if (r.usize > rem) mcj_throw_zip("Truncated stored ZIP entry");
        auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(r.usize)));
        McjGcKeep _ko(arr);
        if (r.usize > 0) {
            size_t ulen = static_cast<size_t>(r.usize);
            auto* dst = reinterpret_cast<uint8_t*>(arr->elems.data());
            if (!b->read_at(data_off, dst, ulen)) {
                mcj_throw_ioe("Failed to read stored ZIP entry");
            }
        }
        out_arr = arr;
    } else if (r.method == 8) {
        if (r.csize > rem) mcj_throw_zip("Truncated deflated ZIP entry");
        auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(r.usize)));
        McjGcKeep _ko(arr);
        if (r.usize > 0) {
            if (r.csize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
                mcj_throw_zip("ZIP compressed entry too large");
            }
            size_t clen = static_cast<size_t>(r.csize);
            size_t ulen = static_cast<size_t>(r.usize);
            TlsZipInflate& tls = tls_zip_inflate();
            if (!tls.prepare()) mcj_throw_zip("inflateInit2 failed");
            const uint8_t* comp_ptr = b->slice(data_off, clen);
            bool used_scratch = false;
            if (!comp_ptr && clen > 0) {
                tls.scratch.resize(clen);
                if (!b->read_at(data_off, tls.scratch.data(), clen)) {
                    tls.trim_scratch();
                    mcj_throw_ioe("Failed to read deflated ZIP entry");
                }
                comp_ptr = tls.scratch.data();
                used_scratch = true;
            }
            tls.zs.next_out = reinterpret_cast<Bytef*>(arr->elems.data());
            tls.zs.avail_out = static_cast<uInt>(ulen);
            size_t in_pos = 0;
            int rc = Z_OK;
            while (true) {
                if (tls.zs.avail_in == 0 && in_pos < clen) {
                    size_t chunk = std::min<size_t>(clen - in_pos, std::numeric_limits<uInt>::max());
                    tls.zs.next_in = const_cast<Bytef*>(comp_ptr + in_pos);
                    tls.zs.avail_in = static_cast<uInt>(chunk);
                    in_pos += chunk;
                }
                int flush = (in_pos == clen) ? Z_FINISH : Z_NO_FLUSH;
                rc = inflate(&tls.zs, flush);
                if (rc == Z_STREAM_END) break;
                if (rc == Z_OK && in_pos < clen) continue;
                break;
            }
            if (used_scratch) tls.trim_scratch();
            if (rc != Z_STREAM_END || tls.zs.total_out != static_cast<uLong>(ulen)) {
                mcj_throw_zip("inflate failed");
            }
        }
        out_arr = arr;
    } else {
        mcj_throw_zip("Unsupported ZIP compression method");
    }
    McjGcKeep _ko(out_arr);
    McjObj* bais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(bais, out_arr);
    return bais;
}
int32_t rt_ZipFile_size(McjObj* self) {
    auto* zf = static_cast<McjZipFileObj*>(mcj_check_null(self));
    McjGcKeep _kzf(zf);
    ZipBackingGuard b(zf);
    if (!b) mcj_throw_ise("zip file closed");
    return static_cast<int32_t>(b->records.size());
}
McjObj* rt_ZipFile_getName(McjObj* self) {
    auto* zf = static_cast<McjZipFileObj*>(mcj_check_null(self));
    McjGcKeep _kzf(zf);
    return mcj_str_from_utf8(zf->path);
}
void rt_ZipFile_close(McjObj* self) { mcj_check_null(self)->j_close(); }

// java.util.zip.InflaterInputStream
struct McjInflaterInObj : McjFilterInputStream {
    McjInflaterObj* inf = nullptr;
    McjByteArray* buf_arr = nullptr;
    bool uses_default_inflater = false;
    bool reach_eof = false;
    bool closed = false;
    McjInflaterInObj() : McjFilterInputStream(&MCJ_CLS_java_util_zip_InflaterInputStream, nullptr) {}
    void fill() {
        if (closed) mcj_throw_ioe("Stream closed");
        int32_t n = in->is_read_buf(buf_arr, 0, buf_arr->length);
        if (n <= 0) mcj_throw_eofe("Unexpected end of ZLIB input stream");
        rt_Inflater_setInput_BII(inf, buf_arr, 0, n);
    }
    int32_t is_read() override {
        uint8_t b = 0;
        auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, 1));
        McjGcKeep _ka(arr);
        int32_t n = is_read_buf(arr, 0, 1);
        if (n <= 0) return -1;
        b = static_cast<uint8_t>(arr->elems[0]);
        return static_cast<int32_t>(b);
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (closed) mcj_throw_ioe("Stream closed");
        mcj_check_null(b);
        check_byte_range(b, off, len);
        if (len == 0) return 0;
        if (reach_eof || !inf) return -1;
        McjGcKeep _ks(this);
        McjGcKeep _kb(b);
        while (true) {
            if (inf->finished_flag) {
                reach_eof = true;
                return -1;
            }
            if (inf->in_pos >= inf->in_buf.size()) {
                fill();
            }
            try {
                int32_t n = rt_Inflater_inflate_BII(inf, b, off, len);
                if (n > 0) return n;
                if (inf->finished_flag) {
                    reach_eof = true;
                    return -1;
                }
            } catch (McjObj* ex) {
                if (ex && mcj_instanceof(ex, &MCJ_CLS_java_util_zip_DataFormatException)) {
                    McjObj* msg = rt_Throwable_getMessage(ex);
                    std::string s = msg ? static_cast<McjString*>(msg)->to_utf8() : "Invalid ZLIB data format";
                    mcj_throw_zip(s.c_str());
                }
                throw;
            }
        }
    }
    int32_t is_available() override {
        if (closed) mcj_throw_ioe("Stream closed");
        return reach_eof ? 0 : 1;
    }
    void is_close() override {
        if (!closed) {
            closed = true;
            if (uses_default_inflater && inf) rt_Inflater_end(inf);
            if (in) in->is_close();
        }
    }
    void mcj_trace(McjGcVisitor& v) override {
        McjFilterInputStream::mcj_trace(v);
        v.visit(inf);
        v.visit(buf_arr);
    }
};
McjObj* mcj_new_InflaterInputStream() { return mcj_alloc<McjInflaterInObj>(); }
void rt_InflaterIS_init_3(McjObj* self, McjObj* in_obj, McjObj* inf_obj, int32_t size) {
    auto* s = static_cast<McjInflaterInObj*>(mcj_check_null(self));
    if (!in_obj || !inf_obj) mcj_throw_npe();
    if (size <= 0) mcj_throw_iae("buffer size <= 0");
    McjGcKeep _ks(s);
    s->in = static_cast<McjInputStream*>(in_obj);
    s->inf = static_cast<McjInflaterObj*>(inf_obj);
    s->buf_arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, size));
    s->uses_default_inflater = false;
}
void rt_InflaterIS_init_2(McjObj* self, McjObj* in_obj, McjObj* inf_obj) {
    rt_InflaterIS_init_3(self, in_obj, inf_obj, 512);
}
void rt_InflaterIS_init_1(McjObj* self, McjObj* in_obj) {
    McjGcKeep _ks(self);
    McjGcKeep _ki(in_obj);
    McjObj* inf = mcj_new_Inflater();
    McjGcKeep _kf(inf);
    rt_Inflater_init(inf);
    rt_InflaterIS_init_3(self, in_obj, inf, 512);
    static_cast<McjInflaterInObj*>(self)->uses_default_inflater = true;
}

// java.util.zip.Checksum interface dispatch
static McjTrampolineFn find_checksum_method(const McjClassInfo* ci, const char* name, const char* desc) {
    for (const McjClassInfo* c = ci; c; c = c->super_class) {
        for (uint32_t i = 0; i < c->method_count; ++i) {
            const auto& m = c->methods[i];
            if (m.invoke && !(m.flags & (MCJ_ACC_STATIC | MCJ_ACC_PRIVATE)) &&
                std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) {
                return m.invoke;
            }
        }
    }
    return nullptr;
}
void rt_Checksum_update_I(McjObj* self, int32_t b) {
    mcj_check_null(self);
    if (self->klass == &MCJ_CLS_java_util_zip_CRC32) { rt_CRC32_update_I(self, b); return; }
    if (self->klass == &MCJ_CLS_java_util_zip_Adler32) { rt_Adler32_update_I(self, b); return; }
    if (auto fn = find_checksum_method(self->klass, "update", "(I)V")) { McjSlot a[1]; a[0].i = b; fn(self, a, 1); return; }
    mcj_throw_abstract_method("java/util/zip/Checksum.update(I)V");
}
void rt_Checksum_update_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    rt_Checksum_update_BII(self, b, 0, arr->length);
}
void rt_Checksum_update_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    mcj_check_null(self);
    if (self->klass == &MCJ_CLS_java_util_zip_CRC32) { rt_CRC32_update_BII(self, b, off, len); return; }
    if (self->klass == &MCJ_CLS_java_util_zip_Adler32) { rt_Adler32_update_BII(self, b, off, len); return; }
    if (auto fn = find_checksum_method(self->klass, "update", "([BII)V")) {
        McjSlot a[3]; a[0].r = b; a[1].i = off; a[2].i = len; fn(self, a, 3); return;
    }
    mcj_throw_abstract_method("java/util/zip/Checksum.update([BII)V");
}
int64_t rt_Checksum_getValue(McjObj* self) {
    mcj_check_null(self);
    if (self->klass == &MCJ_CLS_java_util_zip_CRC32) return rt_CRC32_getValue(self);
    if (self->klass == &MCJ_CLS_java_util_zip_Adler32) return rt_Adler32_getValue(self);
    if (auto fn = find_checksum_method(self->klass, "getValue", "()J")) return fn(self, nullptr, 0).j;
    mcj_throw_abstract_method("java/util/zip/Checksum.getValue()J");
}
void rt_Checksum_reset(McjObj* self) {
    mcj_check_null(self);
    if (self->klass == &MCJ_CLS_java_util_zip_CRC32) { rt_CRC32_reset(self); return; }
    if (self->klass == &MCJ_CLS_java_util_zip_Adler32) { rt_Adler32_reset(self); return; }
    if (auto fn = find_checksum_method(self->klass, "reset", "()V")) { fn(self, nullptr, 0); return; }
    mcj_throw_abstract_method("java/util/zip/Checksum.reset()V");
}
