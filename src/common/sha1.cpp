#include "common/util.h"
#include <cstring>

namespace mcj {

static inline uint32_t rol32(uint32_t v, unsigned n) {
    return (v << n) | (v >> (32 - n));
}

void sha1_compute(const uint8_t* data, size_t len, uint8_t out20[20]) {
    uint32_t h0 = 0x67452301;
    uint32_t h1 = 0xEFCDAB89;
    uint32_t h2 = 0x98BADCFE;
    uint32_t h3 = 0x10325476;
    uint32_t h4 = 0xC3D2E1F0;

    auto process_block = [&](const uint8_t block[64]) {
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
    };

    size_t full_blocks = len / 64;
    for (size_t i = 0; i < full_blocks; ++i) {
        process_block(data + i * 64);
    }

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
    process_block(tail);
    if (total_len == 128) process_block(tail + 64);

    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out20[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFF);
        out20[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFF);
        out20[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFF);
        out20[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFF);
    }
}

} // namespace mcj
