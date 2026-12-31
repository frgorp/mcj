#pragma once

#include <cstdint>
#include <string>

#if MCJ_HAS_OPENSSL
#include <fstream>
#include <memory>
#include <openssl/evp.h>
#endif

namespace mcj {

#if MCJ_HAS_OPENSSL
inline std::string sha256_hex(const unsigned char* digest) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (int i = 0; i < 32; ++i) {
        result += hex[digest[i] >> 4];
        result += hex[digest[i] & 15];
    }
    return result;
}
#endif

// At build time hash the same bytes the ZIP reader saw (not a second open).
inline std::string bytes_sha256_hex(const uint8_t* data, size_t size) {
#if MCJ_HAS_OPENSSL
    unsigned char digest[EVP_MAX_MD_SIZE];
    if (EVP_Digest(data, size, digest, nullptr, EVP_sha256(), nullptr) == 1)
        return sha256_hex(digest);
#endif
    return {};
}

inline std::string file_sha256_hex(const std::string& path) {
#if MCJ_HAS_OPENSSL
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) return {};
    char buf[32768];
    while (in.read(buf, sizeof(buf)) || in.gcount()) {
        if (EVP_DigestUpdate(ctx.get(), buf, in.gcount()) != 1) return {};
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    if (in.eof() && !in.bad() && EVP_DigestFinal_ex(ctx.get(), digest, nullptr) == 1)
        return sha256_hex(digest);
#endif
    return {};
}

} // namespace mcj
