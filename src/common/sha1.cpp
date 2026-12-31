#include "common/util.h"
#include <cstring>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace mcj {

using Sha1State = uint32_t[5];

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
static bool has_sha_ni() {
    unsigned a, b, c, d;
    constexpr unsigned sse = bit_SSSE3 | bit_SSE4_1;
    return __get_cpuid(1, &a, &b, &c, &d) && (c & sse) == sse &&
           __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_SHA);
}

__attribute__((target("sha,sse4.1")))
static void sha1_blocks_ni(Sha1State& h, const uint8_t* data, size_t count) {
    // SHA-NI expects A and the earliest big-endian message word in the high lane.
    __m128i abcd = _mm_set_epi32(h[0], h[1], h[2], h[3]);
    __m128i e = _mm_set_epi32(h[4], 0, 0, 0);
    const __m128i reverse = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    for (size_t i = 0; i < count; ++i, data += 64) {
        const __m128i saved_abcd = abcd, saved_e = e;
        __m128i w[4];
        for (int j = 0; j < 4; ++j) {
            w[j] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + 16 * j)), reverse);
        }
        // Each group performs four rounds. Keep a rolling 16-word schedule.
#pragma GCC unroll 20
        for (int group = 0; group < 20; ++group) {
            const int j = group % 4;
            // After four rounds, E is the previous A rotated right by two.
            const __m128i ew = group == 0 ? _mm_add_epi32(e, w[j]) : _mm_sha1nexte_epu32(e, w[j]);
            e = abcd;
            if (group < 5) abcd = _mm_sha1rnds4_epu32(abcd, ew, 0);
            else if (group < 10) abcd = _mm_sha1rnds4_epu32(abcd, ew, 1);
            else if (group < 15) abcd = _mm_sha1rnds4_epu32(abcd, ew, 2);
            else abcd = _mm_sha1rnds4_epu32(abcd, ew, 3);
            if (group < 16) {
                __m128i next = _mm_sha1msg1_epu32(w[j], w[(j + 1) % 4]);
                next = _mm_xor_si128(next, w[(j + 2) % 4]);
                w[j] = _mm_sha1msg2_epu32(next, w[(j + 3) % 4]);
            }
        }
        abcd = _mm_add_epi32(abcd, saved_abcd);
        e = _mm_sha1nexte_epu32(e, saved_e);
    }
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h), _mm_shuffle_epi32(abcd, 0x1b));
    h[4] = _mm_extract_epi32(e, 3);
}
#endif

static inline uint32_t rol32(uint32_t v, unsigned n) {
    return (v << n) | (v >> (32 - n));
}

static void sha1_blocks_scalar(Sha1State& h, const uint8_t* block, size_t count) {
    auto& [h0, h1, h2, h3, h4] = h;
    for (size_t n = 0; n < count; ++n, block += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(block[i * 4]) << 24) |
                   (uint32_t(block[i * 4 + 1]) << 16) |
                   (uint32_t(block[i * 4 + 2]) << 8) |
                   uint32_t(block[i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            uint32_t temp = rol32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol32(b, 30);
            b = a;
            a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
}

void sha1_compute(const uint8_t* data, size_t len, uint8_t out20[20]) {
    Sha1State hs = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const auto process_blocks = has_sha_ni() ? sha1_blocks_ni : sha1_blocks_scalar;
#else
    constexpr auto process_blocks = sha1_blocks_scalar;
#endif
    size_t full_blocks = len / 64;
    if (full_blocks) process_blocks(hs, data, full_blocks);

    uint8_t tail[128];
    std::memset(tail, 0, sizeof(tail));
    size_t rem = len % 64;
    if (rem > 0) std::memcpy(tail, data + full_blocks * 64, rem);
    tail[rem] = 0x80;
    size_t total_len = (rem < 56) ? 64 : 128;
    uint64_t bit_len = uint64_t(len) * 8;
    for (int i = 0; i < 8; ++i) {
        tail[total_len - 1 - i] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFF);
    }
    process_blocks(hs, tail, total_len / 64);

    for (int i = 0; i < 5; ++i) {
        out20[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFF);
        out20[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFF);
        out20[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFF);
        out20[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFF);
    }
}

} // namespace mcj
