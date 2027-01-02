#include "mcj_rt.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if !defined(MCJ_RT_HAS_OPENSSL)
#  if defined(MCJ_HAS_OPENSSL)
#    define MCJ_RT_HAS_OPENSSL MCJ_HAS_OPENSSL
#  elif defined(__has_include) && !defined(MCJ_RT_NO_OPENSSL) && !defined(__ANDROID__)
#    if __has_include(<openssl/evp.h>)
#      define MCJ_RT_HAS_OPENSSL 1
#    endif
#  endif
#endif
#ifndef MCJ_RT_HAS_OPENSSL
#  define MCJ_RT_HAS_OPENSSL 0
#endif

#if MCJ_RT_HAS_OPENSSL
#  include <openssl/asn1.h>
#  include <openssl/bio.h>
#  include <openssl/bn.h>
#  include <openssl/core_names.h>
#  include <openssl/crypto.h>
#  include <openssl/dsa.h>
#  include <openssl/ec.h>
#  include <openssl/err.h>
#  include <openssl/evp.h>
#  include <openssl/objects.h>
#  include <openssl/pem.h>
#  include <openssl/pkcs12.h>
#  include <openssl/rand.h>
#  include <openssl/rsa.h>
#  include <openssl/x509.h>
#  include <openssl/x509v3.h>
namespace {
// Prevent OpenSSL 3's atexit() OPENSSL_cleanup() from tearing down global
// libcrypto state while detached ExecutorService / daemon worker threads are
// still running OPENSSL_thread_stop() at process exit (which races into glibc
// heap corruption / double-free / SIGSEGV). Defined in mcj_rt_security.o so
// binaries that do not reference security APIs never link libcrypto.
__attribute__((constructor)) void mcj_openssl_disable_atexit() {
#ifdef OPENSSL_INIT_NO_ATEXIT
    OPENSSL_init_crypto(OPENSSL_INIT_NO_ATEXIT, nullptr);
#endif
}
} // namespace
#else
#  ifdef _WIN32
#    ifndef WIN32_LEAN_AND_MEAN
#      define WIN32_LEAN_AND_MEAN
#    endif
#    ifndef NOMINMAX
#      define NOMINMAX
#    endif
#    include <windows.h>
#  else
#    include <cerrno>
#    include <fcntl.h>
#    include <unistd.h>
#    if defined(__linux__) || defined(__ANDROID__)
#      include <sys/syscall.h>
#    endif
#  endif
#endif

namespace mcj_rt_internal {
const uint8_t* bb_readable_ptr(McjObj* bb_obj, int32_t& out_rem);
void bb_advance(McjObj* bb_obj, int32_t n);
} // namespace mcj_rt_internal

namespace {

[[noreturn]] void throw_sec_ex(McjObj* (*factory)(), const char* msg) {
    McjObj* ex = factory();
    if (msg) rt_Throwable_init_S(ex, mcj_str_from_utf8(msg));
    else rt_Throwable_init(ex);
    mcj_throw(ex);
}

static McjObj* make_byte_array(const uint8_t* data, size_t len) {
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(len)));
    if (len > 0 && data) std::memcpy(arr->elems.data(), data, len);
    return arr;
}

static std::string chars_to_utf8(McjObj* chars_obj) {
    if (!chars_obj) return {};
    auto* arr = static_cast<McjCharArray*>(chars_obj);
    std::string out;
    out.reserve(arr->elems.size());
    for (size_t i = 0; i < arr->elems.size(); ++i) {
        uint16_t c = arr->elems[i];
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

// Always-available pure-data spec & parameter classes (zero OpenSSL dependency)
struct McjEncodedKeySpecObj : McjObj {
    std::vector<uint8_t> encoded;
    std::string format;
    McjEncodedKeySpecObj(const McjClassInfo* ci, std::string fmt) : McjObj(ci), format(std::move(fmt)) {}
};

struct McjMGF1ParamSpecObj : McjObj {
    std::string md_name;
    explicit McjMGF1ParamSpecObj(std::string md)
        : McjObj(&MCJ_CLS_java_security_spec_MGF1ParameterSpec), md_name(std::move(md)) {}
};

struct McjPSSParamSpecObj : McjObj {
    std::string md_name = "SHA-1";
    std::string mgf_name = "MGF1";
    std::string mgf1_md_name = "SHA-1";
    int32_t salt_len = 20;
    int32_t trailer_field = 1;
    McjPSSParamSpecObj() : McjObj(&MCJ_CLS_java_security_spec_PSSParameterSpec) {}
};

struct McjECParamSpecObj : McjObj {
    McjObj* order = nullptr;
    McjECParamSpecObj() : McjObj(&MCJ_CLS_java_security_spec_ECParameterSpec) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(order); }
};

static const McjClassInfo* const kIfDsaParams[] = { &MCJ_CLS_java_security_interfaces_DSAParams };
static const McjClassInfo kClsDsaParamsImpl = {
    MCJ_CID_DSA_PARAMS, "java/security/interfaces/DSAParams$Impl", "java.security.interfaces.DSAParams$Impl",
    MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kIfDsaParams, 1,
    nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};

struct McjDSAParamsObj : McjObj {
    McjObj* p = nullptr;
    McjDSAParamsObj() : McjObj(&kClsDsaParamsImpl) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(p); }
};

struct McjX500PrincipalObj : McjObj {
    std::vector<uint8_t> der;
    std::string name;
    McjX500PrincipalObj() : McjObj(&MCJ_CLS_javax_security_auth_x500_X500Principal) {}
    McjString* j_toString() override { return mcj_str_from_utf8(name); }
    int32_t j_hashCode() override {
        uint32_t h = 0;
        for (uint8_t b : der) h = h * 31u + b;
        return static_cast<int32_t>(h);
    }
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        auto* other = dynamic_cast<McjX500PrincipalObj*>(o);
        if (!other) return false;
        if (!der.empty() && !other->der.empty()) return der == other->der;
        return name == other->name;
    }
};

struct McjPBEKeySpecObj : McjObj {
    std::string password;
    McjPBEKeySpecObj() : McjObj(&MCJ_CLS_javax_crypto_spec_PBEKeySpec) {}
};

static const McjClassInfo* const kIfSecretKey[] = { &MCJ_CLS_javax_crypto_SecretKey };
static const McjClassInfo kClsSecretKeyImpl = {
    MCJ_CID_SECRET_KEY, "javax/crypto/SecretKey$Impl", "javax.crypto.SecretKey$Impl",
    MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kIfSecretKey, 1,
    nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};

struct McjSecretKeyObj : McjObj {
    std::string alg;
    std::string password;
    McjSecretKeyObj(std::string a, std::string pw)
        : McjObj(&kClsSecretKeyImpl), alg(std::move(a)), password(std::move(pw)) {}
};

struct McjSecretKeyFactoryObj : McjObj {
    std::string alg;
    explicit McjSecretKeyFactoryObj(std::string a)
        : McjObj(&MCJ_CLS_javax_crypto_SecretKeyFactory), alg(std::move(a)) {}
};

struct McjEncryptedPrivateKeyInfoObj : McjObj {
    std::vector<uint8_t> der;
    std::string alg_name;
    McjEncryptedPrivateKeyInfoObj() : McjObj(&MCJ_CLS_javax_crypto_EncryptedPrivateKeyInfo) {}
};

#if MCJ_RT_HAS_OPENSSL

static std::string to_upper_ascii(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

static std::string to_lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

static std::string ossl_err_str() {
    unsigned long e = ERR_get_error();
    if (!e) return "OpenSSL error";
    char buf[256];
    ERR_error_string_n(e, buf, sizeof(buf));
    return std::string(buf);
}

static const EVP_MD* lookup_evp_md(const std::string& raw) {
    std::string u = to_upper_ascii(raw);
    if (u == "MD5") return EVP_md5();
    if (u == "SHA" || u == "SHA1" || u == "SHA-1") return EVP_sha1();
    if (u == "SHA224" || u == "SHA-224") return EVP_sha224();
    if (u == "SHA256" || u == "SHA-256") return EVP_sha256();
    if (u == "SHA384" || u == "SHA-384") return EVP_sha384();
    if (u == "SHA512" || u == "SHA-512") return EVP_sha512();
    if (u == "SHA-512/224" || u == "SHA512/224") return EVP_sha512_224();
    if (u == "SHA-512/256" || u == "SHA512/256") return EVP_sha512_256();
    return nullptr;
}

static std::string x509_name_to_rfc2253(const X509_NAME* nm) {
    if (!nm) return {};
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) return {};
    X509_NAME_print_ex(bio, nm, 0, XN_FLAG_RFC2253);
    char* ptr = nullptr;
    long len = BIO_get_mem_data(bio, &ptr);
    std::string s = (ptr && len > 0) ? std::string(ptr, static_cast<size_t>(len)) : std::string();
    BIO_free(bio);
    return s;
}

static std::vector<uint8_t> x509_name_to_der(const X509_NAME* nm) {
    if (!nm) return {};
    int len = i2d_X509_NAME(const_cast<X509_NAME*>(nm), nullptr);
    if (len <= 0) return {};
    std::vector<uint8_t> out(static_cast<size_t>(len));
    unsigned char* p = out.data();
    i2d_X509_NAME(const_cast<X509_NAME*>(nm), &p);
    return out;
}

static McjObj* bn_to_biginteger(const BIGNUM* bn) {
    if (!bn || BN_is_zero(bn)) return rt_BigInteger_valueOf(0);
    int n = BN_num_bytes(bn);
    auto* mag = static_cast<McjByteArray*>(mcj_new_prim_array(8, n));
    if (n > 0) BN_bn2bin(bn, reinterpret_cast<unsigned char*>(mag->elems.data()));
    McjObj* bi = mcj_new_BigInteger();
    rt_BigInteger_init_IB(bi, BN_is_negative(bn) ? -1 : 1, mag);
    return bi;
}

// Concrete Key class infos implementing PublicKey/PrivateKey + RSAKey/ECKey/DSAKey
static const McjClassInfo* const kIfPubRsa[] = { &MCJ_CLS_java_security_PublicKey, &MCJ_CLS_java_security_interfaces_RSAKey };
static const McjClassInfo* const kIfPubEc[]  = { &MCJ_CLS_java_security_PublicKey, &MCJ_CLS_java_security_interfaces_ECKey };
static const McjClassInfo* const kIfPubDsa[] = { &MCJ_CLS_java_security_PublicKey, &MCJ_CLS_java_security_interfaces_DSAKey };
static const McjClassInfo* const kIfPubGen[] = { &MCJ_CLS_java_security_PublicKey };
static const McjClassInfo* const kIfPrvRsa[] = { &MCJ_CLS_java_security_PrivateKey, &MCJ_CLS_java_security_interfaces_RSAKey };
static const McjClassInfo* const kIfPrvEc[]  = { &MCJ_CLS_java_security_PrivateKey, &MCJ_CLS_java_security_interfaces_ECKey };
static const McjClassInfo* const kIfPrvDsa[] = { &MCJ_CLS_java_security_PrivateKey, &MCJ_CLS_java_security_interfaces_DSAKey };
static const McjClassInfo* const kIfPrvGen[] = { &MCJ_CLS_java_security_PrivateKey };

#define DEF_KEY_CI(var, cid, iname, dname, ifaces, n) \
    static const McjClassInfo var = { \
        cid, iname, dname, MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, \
        ifaces, n, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), \
        nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr \
    }

DEF_KEY_CI(kClsPubRsa, MCJ_CID_PUBLIC_KEY,  "java/security/interfaces/RSAPublicKeyImpl",  "java.security.interfaces.RSAPublicKeyImpl",  kIfPubRsa, 2);
DEF_KEY_CI(kClsPubEc,  MCJ_CID_PUBLIC_KEY,  "java/security/interfaces/ECPublicKeyImpl",   "java.security.interfaces.ECPublicKeyImpl",   kIfPubEc,  2);
DEF_KEY_CI(kClsPubDsa, MCJ_CID_PUBLIC_KEY,  "java/security/interfaces/DSAPublicKeyImpl",  "java.security.interfaces.DSAPublicKeyImpl",  kIfPubDsa, 2);
DEF_KEY_CI(kClsPubGen, MCJ_CID_PUBLIC_KEY,  "java/security/PublicKeyImpl",                "java.security.PublicKeyImpl",                kIfPubGen, 1);
DEF_KEY_CI(kClsPrvRsa, MCJ_CID_PRIVATE_KEY, "java/security/interfaces/RSAPrivateKeyImpl", "java.security.interfaces.RSAPrivateKeyImpl", kIfPrvRsa, 2);
DEF_KEY_CI(kClsPrvEc,  MCJ_CID_PRIVATE_KEY, "java/security/interfaces/ECPrivateKeyImpl",  "java.security.interfaces.ECPrivateKeyImpl",  kIfPrvEc,  2);
DEF_KEY_CI(kClsPrvDsa, MCJ_CID_PRIVATE_KEY, "java/security/interfaces/DSAPrivateKeyImpl", "java.security.interfaces.DSAPrivateKeyImpl", kIfPrvDsa, 2);
DEF_KEY_CI(kClsPrvGen, MCJ_CID_PRIVATE_KEY, "java/security/PrivateKeyImpl",               "java.security.PrivateKeyImpl",               kIfPrvGen, 1);
#undef DEF_KEY_CI

static const McjClassInfo* key_ci_for(EVP_PKEY* pkey, bool is_priv, std::string& out_alg) {
    int base = pkey ? EVP_PKEY_get_base_id(pkey) : NID_undef;
    if (base == EVP_PKEY_RSA || base == EVP_PKEY_RSA_PSS) {
        out_alg = "RSA";
        return is_priv ? &kClsPrvRsa : &kClsPubRsa;
    }
    if (base == EVP_PKEY_EC) {
        out_alg = "EC";
        return is_priv ? &kClsPrvEc : &kClsPubEc;
    }
    if (base == EVP_PKEY_DSA) {
        out_alg = "DSA";
        return is_priv ? &kClsPrvDsa : &kClsPubDsa;
    }
    if (base == EVP_PKEY_ED25519) {
        out_alg = "EdDSA";
        return is_priv ? &kClsPrvGen : &kClsPubGen;
    }
    if (base == EVP_PKEY_ED448) {
        out_alg = "EdDSA";
        return is_priv ? &kClsPrvGen : &kClsPubGen;
    }
    out_alg = "UNKNOWN";
    return is_priv ? &kClsPrvGen : &kClsPubGen;
}

struct McjKeyObj : McjObj {
    EVP_PKEY* pkey = nullptr; // owned
    bool is_private = false;
    std::string alg;
    McjKeyObj(const McjClassInfo* ci, EVP_PKEY* k, bool priv, std::string a)
        : McjObj(ci), pkey(k), is_private(priv), alg(std::move(a)) {}
    ~McjKeyObj() override { if (pkey) EVP_PKEY_free(pkey); }
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        auto* other = dynamic_cast<McjKeyObj*>(o);
        if (!other || is_private != other->is_private || !pkey || !other->pkey) return false;
        return EVP_PKEY_eq(pkey, other->pkey) == 1;
    }
    int32_t j_hashCode() override {
        if (!pkey) return 0;
        int len = i2d_PUBKEY(pkey, nullptr);
        if (len <= 0) return static_cast<int32_t>(std::hash<std::string>{}(alg));
        std::vector<uint8_t> buf(static_cast<size_t>(len));
        unsigned char* p = buf.data();
        i2d_PUBKEY(pkey, &p);
        uint32_t h = 0;
        for (uint8_t b : buf) h = h * 31u + b;
        return static_cast<int32_t>(h);
    }
    McjString* j_toString() override {
        return mcj_str_from_utf8(alg + (is_private ? " private key" : " public key"));
    }
};

static McjKeyObj* wrap_pkey_owned(EVP_PKEY* pkey, bool is_priv) {
    std::string alg;
    const McjClassInfo* ci = key_ci_for(pkey, is_priv, alg);
    return mcj_alloc<McjKeyObj>(ci, pkey, is_priv, std::move(alg));
}

struct McjMessageDigestObj : McjObj {
    std::string alg;
    const EVP_MD* md = nullptr;
    EVP_MD_CTX* ctx = nullptr;
    McjMessageDigestObj(std::string a, const EVP_MD* m, EVP_MD_CTX* c)
        : McjObj(&MCJ_CLS_java_security_MessageDigest), alg(std::move(a)), md(m), ctx(c) {}
    ~McjMessageDigestObj() override { if (ctx) EVP_MD_CTX_free(ctx); }
    McjObj* j_clone() override {
        EVP_MD_CTX* nc = EVP_MD_CTX_new();
        if (!nc || EVP_MD_CTX_copy_ex(nc, ctx) != 1) {
            if (nc) EVP_MD_CTX_free(nc);
            mcj_throw_clone_not_supported("MessageDigest clone failed");
        }
        return mcj_alloc<McjMessageDigestObj>(alg, md, nc);
    }
};

struct McjSignatureObj : McjObj {
    std::string alg;
    const EVP_MD* md = nullptr;
    bool is_pss = false;
    bool is_none_raw = false;
    bool is_eddsa = false;
    const EVP_MD* pss_mgf1_md = nullptr;
    int32_t pss_salt_len = -1;
    int mode = 0; // 0=uninit, 1=sign, 2=verify
    bool updated = false;
    EVP_MD_CTX* ctx = nullptr;
    EVP_PKEY_CTX* pctx = nullptr; // borrowed from ctx
    McjKeyObj* key = nullptr;
    std::vector<uint8_t> raw_buf;

    explicit McjSignatureObj(std::string a)
        : McjObj(&MCJ_CLS_java_security_Signature), alg(std::move(a)) {}
    ~McjSignatureObj() override { if (ctx) EVP_MD_CTX_free(ctx); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(key); }

    void apply_pss() {
        if (!is_pss || !pctx) return;
        if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) <= 0) {
            throw_sec_ex(mcj_new_InvalidAlgorithmParameterException, ossl_err_str().c_str());
        }
        const EVP_MD* mgf_md = pss_mgf1_md ? pss_mgf1_md : md;
        if (mgf_md && EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, mgf_md) <= 0) {
            throw_sec_ex(mcj_new_InvalidAlgorithmParameterException, ossl_err_str().c_str());
        }
        int sl = (pss_salt_len >= 0) ? pss_salt_len : RSA_PSS_SALTLEN_DIGEST;
        if (EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, sl) <= 0) {
            throw_sec_ex(mcj_new_InvalidAlgorithmParameterException, ossl_err_str().c_str());
        }
    }

    void reinit_ctx() {
        updated = false;
        raw_buf.clear();
        if (!key || !key->pkey || mode == 0) return;
        if (is_none_raw) return;
        if (!ctx) ctx = EVP_MD_CTX_new();
        else EVP_MD_CTX_reset(ctx);
        pctx = nullptr;
        int rc = (mode == 1)
            ? EVP_DigestSignInit(ctx, &pctx, is_eddsa ? nullptr : md, nullptr, key->pkey)
            : EVP_DigestVerifyInit(ctx, &pctx, is_eddsa ? nullptr : md, nullptr, key->pkey);
        if (rc != 1) {
            throw_sec_ex(mcj_new_InvalidKeyException, ossl_err_str().c_str());
        }
        apply_pss();
    }
};

struct McjKeyFactoryObj : McjObj {
    std::string alg;
    explicit McjKeyFactoryObj(std::string a)
        : McjObj(&MCJ_CLS_java_security_KeyFactory), alg(std::move(a)) {}
};

// Parse one ASN.1 DER TLV header starting at data[off..len). Returns total TLV length, or 0 on error.
static bool parse_der_tlv(const uint8_t* data, size_t len, size_t off,
                          uint8_t& tag, size_t& hdr_len, size_t& val_len) {
    if (off + 2 > len) return false;
    tag = data[off];
    uint8_t l0 = data[off + 1];
    if ((l0 & 0x80) == 0) {
        hdr_len = 2;
        val_len = l0;
    } else {
        size_t nb = l0 & 0x7F;
        if (nb == 0 || nb > 4 || off + 2 + nb > len) return false;
        val_len = 0;
        for (size_t i = 0; i < nb; ++i) val_len = (val_len << 8) | data[off + 2 + i];
        hdr_len = 2 + nb;
    }
    return off + hdr_len + val_len <= len;
}

static std::string sig_alg_oid_to_jca(const std::string& oid) {
    if (oid == "1.2.840.113549.1.1.4")  return "MD5withRSA";
    if (oid == "1.2.840.113549.1.1.5")  return "SHA1withRSA";
    if (oid == "1.2.840.113549.1.1.14") return "SHA224withRSA";
    if (oid == "1.2.840.113549.1.1.11") return "SHA256withRSA";
    if (oid == "1.2.840.113549.1.1.12") return "SHA384withRSA";
    if (oid == "1.2.840.113549.1.1.13") return "SHA512withRSA";
    if (oid == "1.2.840.113549.1.1.10") return "RSASSA-PSS";
    if (oid == "1.2.840.10045.4.1")     return "SHA1withECDSA";
    if (oid == "1.2.840.10045.4.3.1")   return "SHA224withECDSA";
    if (oid == "1.2.840.10045.4.3.2")   return "SHA256withECDSA";
    if (oid == "1.2.840.10045.4.3.3")   return "SHA384withECDSA";
    if (oid == "1.2.840.10045.4.3.4")   return "SHA512withECDSA";
    if (oid == "1.2.840.10040.4.3")     return "SHA1withDSA";
    if (oid == "2.16.840.1.101.3.4.3.1") return "SHA224withDSA";
    if (oid == "2.16.840.1.101.3.4.3.2") return "SHA256withDSA";
    if (oid == "1.3.101.112")           return "Ed25519";
    if (oid == "1.3.101.113")           return "Ed448";
    return oid;
}

static int64_t asn1_time_to_epoch_ms(const ASN1_TIME* t) {
    if (!t) return 0;
    struct tm tmv {};
    if (ASN1_TIME_to_tm(t, &tmv) != 1) return 0;
#ifdef _WIN32
    return static_cast<int64_t>(::_mkgmtime(&tmv)) * 1000LL;
#else
    return static_cast<int64_t>(::timegm(&tmv)) * 1000LL;
#endif
}

struct McjX509CertObj : McjObj {
    X509* x509 = nullptr; // owned
    std::vector<uint8_t> der;
    McjX509CertObj(X509* x, std::vector<uint8_t> raw_der)
        : McjObj(&MCJ_CLS_java_security_cert_X509Certificate), x509(x), der(std::move(raw_der)) {
        if (der.empty() && x509) {
            int len = i2d_X509(x509, nullptr);
            if (len > 0) {
                der.resize(static_cast<size_t>(len));
                unsigned char* p = der.data();
                i2d_X509(x509, &p);
            }
        }
    }
    ~McjX509CertObj() override { if (x509) X509_free(x509); }
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        auto* other = dynamic_cast<McjX509CertObj*>(o);
        if (!other) return false;
        return der == other->der;
    }
    int32_t j_hashCode() override {
        uint32_t h = 0;
        for (uint8_t b : der) h = h * 31u + b;
        return static_cast<int32_t>(h);
    }
    McjString* j_toString() override {
        if (!x509) return mcj_str_from_utf8("X509Certificate");
        return mcj_str_from_utf8("X509Certificate[subject=" + x509_name_to_rfc2253(X509_get_subject_name(x509)) + "]");
    }
};

static McjX509CertObj* parse_x509_der(const uint8_t* data, size_t len) {
    const unsigned char* p = data;
    X509* x = d2i_X509(nullptr, &p, static_cast<long>(len));
    if (!x) throw_sec_ex(mcj_new_CertificateException, ossl_err_str().c_str());
    return mcj_alloc<McjX509CertObj>(x, std::vector<uint8_t>(data, data + len));
}

static McjObj* make_x500_from_name(const X509_NAME* nm) {
    auto* p = mcj_alloc<McjX500PrincipalObj>();
    p->der = x509_name_to_der(nm);
    p->name = x509_name_to_rfc2253(nm);
    return p;
}

struct McjKeyStoreEntry {
    bool is_key = false;
    McjKeyObj* key = nullptr;               // eager for PKCS12
    std::vector<uint8_t> jks_protected_key; // lazy-decrypted for JKS
    std::vector<McjX509CertObj*> chain;
    McjX509CertObj* trusted_cert = nullptr;
};

struct McjKeyStoreObj : McjObj {
    std::string type;
    bool initialized = false;
    std::vector<std::string> alias_order;
    std::unordered_map<std::string, McjKeyStoreEntry> entries; // lowercased alias -> entry
    explicit McjKeyStoreObj(std::string t)
        : McjObj(&MCJ_CLS_java_security_KeyStore), type(std::move(t)) {}
    void mcj_trace(McjGcVisitor& v) override {
        for (auto& kv : entries) {
            v.visit(kv.second.key);
            v.visit(kv.second.trusted_cert);
            for (auto* c : kv.second.chain) v.visit(c);
        }
    }
};

static bool read_be16(const uint8_t* d, size_t n, size_t& off, uint16_t& out) {
    if (off + 2 > n) return false;
    out = static_cast<uint16_t>((d[off] << 8) | d[off + 1]);
    off += 2;
    return true;
}
static bool read_be32(const uint8_t* d, size_t n, size_t& off, uint32_t& out) {
    if (off + 4 > n) return false;
    out = (static_cast<uint32_t>(d[off]) << 24) | (static_cast<uint32_t>(d[off + 1]) << 16) |
          (static_cast<uint32_t>(d[off + 2]) << 8) | static_cast<uint32_t>(d[off + 3]);
    off += 4;
    return true;
}
static bool read_jks_utf(const uint8_t* d, size_t n, size_t& off, std::string& out) {
    uint16_t len = 0;
    if (!read_be16(d, n, off, len) || off + len > n) return false;
    out.assign(reinterpret_cast<const char*>(d + off), len);
    off += len;
    return true;
}

static void load_jks(McjKeyStoreObj* ks, const uint8_t* d, size_t n) {
    size_t off = 0;
    uint32_t magic = 0, version = 0, count = 0;
    if (!read_be32(d, n, off, magic) || magic != 0xFEEDFEEDu ||
        !read_be32(d, n, off, version) || (version != 1 && version != 2) ||
        !read_be32(d, n, off, count)) {
        mcj_throw_ioe("Invalid JKS keystore");
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t tag = 0;
        std::string alias;
        if (!read_be32(d, n, off, tag) || !read_jks_utf(d, n, off, alias) || off + 8 > n) {
            mcj_throw_ioe("Truncated JKS entry");
        }
        off += 8; // skip timestamp
        std::string key_alias = to_lower_ascii(alias);
        McjKeyStoreEntry entry;
        if (tag == 1) {
            entry.is_key = true;
            uint32_t klen = 0;
            if (!read_be32(d, n, off, klen) || off + klen > n) mcj_throw_ioe("Truncated JKS key");
            entry.jks_protected_key.assign(d + off, d + off + klen);
            off += klen;
            uint32_t clen = 0;
            if (!read_be32(d, n, off, clen)) mcj_throw_ioe("Truncated JKS chain");
            for (uint32_t c = 0; c < clen; ++c) {
                if (version == 2) {
                    std::string ctype;
                    if (!read_jks_utf(d, n, off, ctype)) mcj_throw_ioe("Truncated JKS cert type");
                }
                uint32_t dlen = 0;
                if (!read_be32(d, n, off, dlen) || off + dlen > n) mcj_throw_ioe("Truncated JKS cert");
                entry.chain.push_back(parse_x509_der(d + off, dlen));
                off += dlen;
            }
        } else if (tag == 2) {
            if (version == 2) {
                std::string ctype;
                if (!read_jks_utf(d, n, off, ctype)) mcj_throw_ioe("Truncated JKS cert type");
            }
            uint32_t dlen = 0;
            if (!read_be32(d, n, off, dlen) || off + dlen > n) mcj_throw_ioe("Truncated JKS cert");
            entry.trusted_cert = parse_x509_der(d + off, dlen);
            off += dlen;
        } else {
            mcj_throw_ioe("Unknown JKS entry tag");
        }
        if (ks->entries.find(key_alias) == ks->entries.end()) ks->alias_order.push_back(key_alias);
        ks->entries[key_alias] = std::move(entry);
    }
}

static void sha1_two(const uint8_t* a, size_t alen, const uint8_t* b, size_t blen, uint8_t out[20]) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    unsigned int olen = 20;
    EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr);
    if (alen > 0) EVP_DigestUpdate(ctx, a, alen);
    if (blen > 0) EVP_DigestUpdate(ctx, b, blen);
    EVP_DigestFinal_ex(ctx, out, &olen);
    EVP_MD_CTX_free(ctx);
}

static McjKeyObj* decrypt_jks_key(const std::vector<uint8_t>& epki_der, McjObj* pw_obj) {
    const unsigned char* p = epki_der.data();
    X509_SIG* sig = d2i_X509_SIG(nullptr, &p, static_cast<long>(epki_der.size()));
    if (!sig) throw_sec_ex(mcj_new_UnrecoverableKeyException, "Invalid JKS protected key");
    const ASN1_OCTET_STRING* oct = nullptr;
    X509_SIG_get0(sig, nullptr, &oct);
    const uint8_t* enc = oct ? ASN1_STRING_get0_data(oct) : nullptr;
    int elen = oct ? ASN1_STRING_length(oct) : 0;
    if (!enc || elen <= 40) {
        X509_SIG_free(sig);
        throw_sec_ex(mcj_new_UnrecoverableKeyException, "Corrupt JKS protected key");
    }
    std::vector<uint8_t> pw_be;
    if (pw_obj) {
        auto* arr = static_cast<McjCharArray*>(pw_obj);
        pw_be.reserve(arr->elems.size() * 2);
        for (size_t i = 0; i < arr->elems.size(); ++i) {
            pw_be.push_back(static_cast<uint8_t>(arr->elems[i] >> 8));
            pw_be.push_back(static_cast<uint8_t>(arr->elems[i] & 0xFF));
        }
    }
    size_t plain_len = static_cast<size_t>(elen - 40);
    std::vector<uint8_t> plain(plain_len);
    uint8_t digest[20];
    std::memcpy(digest, enc, 20);
    for (size_t off = 0; off < plain_len; off += 20) {
        sha1_two(pw_be.data(), pw_be.size(), digest, 20, digest);
        size_t chunk = std::min<size_t>(20, plain_len - off);
        for (size_t j = 0; j < chunk; ++j) {
            plain[off + j] = static_cast<uint8_t>(enc[20 + off + j] ^ digest[j]);
        }
    }
    uint8_t check[20];
    sha1_two(pw_be.data(), pw_be.size(), plain.data(), plain.size(), check);
    bool ok = (std::memcmp(check, enc + 20 + plain_len, 20) == 0);
    X509_SIG_free(sig);
    if (!ok) throw_sec_ex(mcj_new_UnrecoverableKeyException, "Cannot recover key");

    const unsigned char* kp = plain.data();
    PKCS8_PRIV_KEY_INFO* p8 = d2i_PKCS8_PRIV_KEY_INFO(nullptr, &kp, static_cast<long>(plain.size()));
    if (!p8) throw_sec_ex(mcj_new_UnrecoverableKeyException, ossl_err_str().c_str());
    EVP_PKEY* pkey = EVP_PKCS82PKEY(p8);
    PKCS8_PRIV_KEY_INFO_free(p8);
    if (!pkey) throw_sec_ex(mcj_new_UnrecoverableKeyException, ossl_err_str().c_str());
    return wrap_pkey_owned(pkey, true);
}

static void load_pkcs12(McjKeyStoreObj* ks, const uint8_t* d, size_t n, McjObj* pw_obj) {
    BIO* bio = BIO_new_mem_buf(d, static_cast<int>(n));
    if (!bio) mcj_throw_ioe("BIO allocation failed");
    PKCS12* p12 = d2i_PKCS12_bio(bio, nullptr);
    BIO_free(bio);
    if (!p12) mcj_throw_ioe(("Invalid PKCS12 keystore: " + ossl_err_str()).c_str());

    EVP_PKEY* pkey = nullptr;
    X509* cert = nullptr;
    STACK_OF(X509)* ca = nullptr;
    std::string pw = chars_to_utf8(pw_obj);
    int ok = PKCS12_parse(p12, pw_obj ? pw.c_str() : nullptr, &pkey, &cert, &ca);
    if (ok != 1 && !pw_obj) {
        ERR_clear_error();
        ok = PKCS12_parse(p12, "", &pkey, &cert, &ca);
    }
    PKCS12_free(p12);
    if (ok != 1) {
        mcj_throw_ioe(("Failed to parse PKCS12 keystore: " + ossl_err_str()).c_str());
    }

    std::string alias = "1";
    if (cert) {
        int alen = 0;
        unsigned char* aname = X509_alias_get0(cert, &alen);
        if (aname && alen > 0) alias.assign(reinterpret_cast<const char*>(aname), static_cast<size_t>(alen));
    }
    std::string key_alias = to_lower_ascii(alias);
    McjKeyStoreEntry entry;
    if (pkey) {
        entry.is_key = true;
        entry.key = wrap_pkey_owned(pkey, true);
        if (cert) entry.chain.push_back(mcj_alloc<McjX509CertObj>(cert, std::vector<uint8_t>{}));
        if (ca) {
            for (int i = 0; i < sk_X509_num(ca); ++i) {
                X509* cx = sk_X509_value(ca, i);
                if (cx) {
                    X509_up_ref(cx);
                    entry.chain.push_back(mcj_alloc<McjX509CertObj>(cx, std::vector<uint8_t>{}));
                }
            }
        }
    } else if (cert) {
        entry.trusted_cert = mcj_alloc<McjX509CertObj>(cert, std::vector<uint8_t>{});
    }
    if (ca) sk_X509_pop_free(ca, X509_free);
    if (ks->entries.find(key_alias) == ks->entries.end()) ks->alias_order.push_back(key_alias);
    ks->entries[key_alias] = std::move(entry);
}

#endif // MCJ_RT_HAS_OPENSSL

} // namespace

// ===========================================================================
// Conscrypt stub (throws UnsatisfiedLinkError so ApkSignerTool falls back)
// ===========================================================================
void rt_NativeCrypto_clinit() {
    mcj_throw_unsatisfied_link("conscrypt JNI not bundled; using mcj built-in JCA provider");
}
int32_t rt_NativeCrypto_EVP_has_aes_hardware() { return 0; }
McjObj* rt_NativeCrypto_get_cipher_names(McjObj* /*selector*/) {
    return mcj_new_obj_array(&MCJ_CLS_java_lang_String, 0);
}

// ===========================================================================
// Security & Provider
// ===========================================================================
int32_t rt_Security_addProvider(McjObj* /*provider*/) { return -1; }
int32_t rt_Security_insertProviderAt(McjObj* /*provider*/, int32_t /*pos*/) { return -1; }

namespace {
std::mutex& security_props_mu() { static std::mutex m; return m; }
std::unordered_map<std::string, std::string>& security_props() {
    static std::unordered_map<std::string, std::string> m = {
        {"keystore.type", "pkcs12"},
        {"securerandom.strongAlgorithms", "NativePRNGBlocking:SUN"},
    };
    return m;
}
std::string sec_upper_ascii(std::string s) {
    for (char& ch : s) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - ('a' - 'A'));
    }
    return s;
}
void fill_csprng(uint8_t* out, size_t len) {
    if (len == 0) return;
#if MCJ_RT_HAS_OPENSSL
    size_t off = 0;
    while (off < len) {
        int chunk = static_cast<int>(std::min<size_t>(len - off, static_cast<size_t>(INT_MAX)));
        if (RAND_bytes(out + off, chunk) != 1) {
            mcj_throw_ise("RAND_bytes failed");
        }
        off += static_cast<size_t>(chunk);
    }
#elif defined(_WIN32)
    using BCryptGenRandomFn = long (WINAPI *)(void*, unsigned char*, unsigned long, unsigned long);
    static BCryptGenRandomFn fn = []() -> BCryptGenRandomFn {
        HMODULE h = ::LoadLibraryA("bcrypt.dll");
        if (!h) return nullptr;
        return reinterpret_cast<BCryptGenRandomFn>(
            reinterpret_cast<void*>(::GetProcAddress(h, "BCryptGenRandom")));
    }();
    if (!fn) mcj_throw_ise("BCryptGenRandom unavailable");
    size_t off = 0;
    while (off < len) {
        unsigned long chunk = static_cast<unsigned long>(std::min<size_t>(len - off, 0x7FFFFFFFu));
        if (fn(nullptr, out + off, chunk, 0x00000002UL) < 0) {
            mcj_throw_ise("BCryptGenRandom failed");
        }
        off += static_cast<size_t>(chunk);
    }
#else
    size_t off = 0;
#  if (defined(__linux__) || defined(__ANDROID__)) && defined(SYS_getrandom)
    bool use_urandom = false;
    while (off < len) {
        long r = ::syscall(SYS_getrandom, out + off, len - off, 0u);
        if (r > 0) { off += static_cast<size_t>(r); continue; }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == ENOSYS) { use_urandom = true; break; }
        mcj_throw_ise("getrandom failed");
    }
    if (!use_urandom) return;
#  endif
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) mcj_throw_ise("Failed to open /dev/urandom");
    while (off < len) {
        ssize_t r = ::read(fd, out + off, len - off);
        if (r > 0) { off += static_cast<size_t>(r); continue; }
        if (r < 0 && errno == EINTR) continue;
        ::close(fd);
        mcj_throw_ise("Failed to read /dev/urandom");
    }
    ::close(fd);
#endif
}
struct McjSecureRandomObj : McjRandom {
    std::string alg;
    explicit McjSecureRandomObj(std::string a = "DRBG")
        : McjRandom(&MCJ_CLS_java_security_SecureRandom), alg(std::move(a)) {}
    int32_t rnd_next(int32_t bits) override {
        if (klass && klass->hooks && klass->hooks->rnd_next) {
            return klass->hooks->rnd_next(this, bits);
        }
        if (bits <= 0) return 0;
        if (bits > 32) bits = 32;
        uint32_t v = 0;
        fill_csprng(reinterpret_cast<uint8_t*>(&v), sizeof(v));
        return static_cast<int32_t>(v >> (32 - bits));
    }
};
struct McjKeyPairObj : McjObj {
    McjObj* pub = nullptr;
    McjObj* priv = nullptr;
    McjKeyPairObj(McjObj* pu = nullptr, McjObj* pr = nullptr)
        : McjObj(&MCJ_CLS_java_security_KeyPair), pub(pu), priv(pr) {}
    void mcj_trace(McjGcVisitor& v) override {
        if (pub) v.visit(pub);
        if (priv) v.visit(priv);
    }
};
struct McjKeyPairGeneratorObj : McjObj {
    std::string alg;
    std::string upper_alg;
    int32_t keysize = 0;
    explicit McjKeyPairGeneratorObj(std::string a = "")
        : McjObj(&MCJ_CLS_java_security_KeyPairGenerator),
          alg(std::move(a)), upper_alg(sec_upper_ascii(alg)) {}
};
} // namespace

McjObj* rt_Security_getProperty(McjObj* key_obj) {
    std::string key = static_cast<McjString*>(mcj_check_null(key_obj))->to_utf8();
    std::string val;
    {
        std::lock_guard<std::mutex> lk(security_props_mu());
        auto it = security_props().find(key);
        if (it == security_props().end()) return nullptr;
        val = it->second;
    }
    return mcj_str_from_utf8(val);
}
void rt_Security_setProperty(McjObj* key_obj, McjObj* val_obj) {
    std::string key = static_cast<McjString*>(mcj_check_null(key_obj))->to_utf8();
    std::string val = static_cast<McjString*>(mcj_check_null(val_obj))->to_utf8();
    std::lock_guard<std::mutex> lk(security_props_mu());
    security_props()[std::move(key)] = std::move(val);
}

McjObj* mcj_new_SecureRandom() { return mcj_alloc<McjSecureRandomObj>(); }
void rt_SecureRandom_init(McjObj* self) { mcj_check_null(self); }
void rt_SecureRandom_setSeed_B(McjObj* self, McjObj* seed_obj) {
    auto* sr = static_cast<McjRandom*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(seed_obj));
    sr->have_next_next_gaussian = false;
#if MCJ_RT_HAS_OPENSSL
    if (arr->length > 0) {
        RAND_add(arr->elems.data(), arr->length, 0.0);
    }
#else
    (void)arr;
#endif
}
void rt_SecureRandom_init_B(McjObj* self, McjObj* seed_obj) {
    rt_SecureRandom_setSeed_B(self, seed_obj);
}
void rt_SecureRandom_setSeed_J(McjObj* self, int64_t seed) {
    auto* sr = static_cast<McjRandom*>(mcj_check_null(self));
    sr->have_next_next_gaussian = false;
#if MCJ_RT_HAS_OPENSSL
    RAND_add(&seed, static_cast<int>(sizeof(seed)), 0.0);
#else
    (void)seed;
#endif
}
McjObj* rt_SecureRandom_getInstance(McjObj* alg_obj) {
    std::string alg = static_cast<McjString*>(mcj_check_null(alg_obj))->to_utf8();
    std::string u = sec_upper_ascii(alg);
    if (u != "DRBG" && u != "NATIVEPRNG" && u != "NATIVEPRNGBLOCKING" &&
        u != "NATIVEPRNGNONBLOCKING" && u != "SHA1PRNG" && u != "WINDOWS-PRNG" &&
        u != "DEFAULT") {
        throw_sec_ex(mcj_new_NoSuchAlgorithmException, (alg + " SecureRandom not available").c_str());
    }
    return mcj_alloc<McjSecureRandomObj>(std::move(alg));
}
McjObj* rt_SecureRandom_getInstance_SS(McjObj* alg_obj, McjObj* prov_obj) {
    std::string prov = static_cast<McjString*>(mcj_check_null(prov_obj))->to_utf8();
    if (prov.empty()) mcj_throw_iae("Missing provider");
    return rt_SecureRandom_getInstance(alg_obj);
}
McjObj* rt_SecureRandom_getInstanceStrong() {
    return mcj_alloc<McjSecureRandomObj>("DRBG");
}
McjObj* rt_SecureRandom_getAlgorithm(McjObj* self) {
    auto* sr = dynamic_cast<McjSecureRandomObj*>(mcj_check_null(self));
    return mcj_str_from_utf8(sr ? sr->alg : "unknown");
}
void rt_SecureRandom_nextBytes(McjObj* self, McjObj* bytes_obj) {
    mcj_check_null(self);
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes_obj));
    if (arr->length > 0) {
        fill_csprng(reinterpret_cast<uint8_t*>(arr->elems.data()), static_cast<size_t>(arr->length));
    }
}
McjObj* rt_SecureRandom_getSeed(int32_t num_bytes) {
    if (num_bytes < 0) mcj_throw_iae("numBytes must be non-negative");
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, num_bytes);
    if (num_bytes > 0) {
        fill_csprng(reinterpret_cast<uint8_t*>(arr->elems.data()), static_cast<size_t>(num_bytes));
    }
    return arr;
}
McjObj* rt_SecureRandom_generateSeed(McjObj* self, int32_t num_bytes) {
    mcj_check_null(self);
    return rt_SecureRandom_getSeed(num_bytes);
}
void rt_SecureRandom_reseed(McjObj* self) { mcj_check_null(self); }

McjObj* mcj_new_KeyPair() { return mcj_alloc<McjKeyPairObj>(); }
void rt_KeyPair_init(McjObj* self, McjObj* pub, McjObj* priv) {
    auto* kp = static_cast<McjKeyPairObj*>(mcj_check_null(self));
    kp->pub = pub;
    kp->priv = priv;
}
McjObj* rt_KeyPair_getPublic(McjObj* self) {
    return static_cast<McjKeyPairObj*>(mcj_check_null(self))->pub;
}
McjObj* rt_KeyPair_getPrivate(McjObj* self) {
    return static_cast<McjKeyPairObj*>(mcj_check_null(self))->priv;
}

void rt_KeyPairGenerator_init_S(McjObj* self, McjObj* alg_obj) {
    auto* kpg = dynamic_cast<McjKeyPairGeneratorObj*>(mcj_check_null(self));
    if (!kpg) return;
    kpg->alg = alg_obj ? static_cast<McjString*>(alg_obj)->to_utf8() : "";
    kpg->upper_alg = sec_upper_ascii(kpg->alg);
}
McjObj* rt_KeyPairGenerator_getAlgorithm(McjObj* self) {
    auto* kpg = dynamic_cast<McjKeyPairGeneratorObj*>(mcj_check_null(self));
    return mcj_str_from_utf8(kpg ? kpg->alg : "unknown");
}
void rt_KeyPairGenerator_initialize_I(McjObj* self, int32_t keysize) {
    auto* kpg = dynamic_cast<McjKeyPairGeneratorObj*>(mcj_check_null(self));
    if (!kpg) mcj_throw_uoe("KeyPairGenerator subclass must override initialize");
    const std::string& u = kpg->upper_alg;
    if (u == "RSA" || u == "RSASSA-PSS") {
        if (keysize < 512) mcj_throw_iae("RSA key size must be >= 512");
    } else if (u == "EC") {
        if (keysize != 224 && keysize != 256 && keysize != 384 && keysize != 521) {
            mcj_throw_iae("Unsupported EC key size");
        }
    } else if (u == "DSA") {
        if (keysize < 512 || (keysize % 64) != 0) mcj_throw_iae("Unsupported DSA key size");
    } else if (u == "ED25519") {
        if (keysize != 255) mcj_throw_iae("Ed25519 key size must be 255");
    } else if (u == "ED448") {
        if (keysize != 448) mcj_throw_iae("Ed448 key size must be 448");
    } else if (u == "EDDSA") {
        if (keysize != 255 && keysize != 448) mcj_throw_iae("EdDSA key size must be 255 or 448");
    }
    kpg->keysize = keysize;
}
void rt_KeyPairGenerator_initialize_ISR(McjObj* self, int32_t keysize, McjObj* /*random*/) {
    rt_KeyPairGenerator_initialize_I(self, keysize);
}
void rt_KeyPairGenerator_initialize_APS(McjObj* self, McjObj* /*params*/) {
    mcj_check_null(self);
    throw_sec_ex(mcj_new_InvalidAlgorithmParameterException, "Unsupported AlgorithmParameterSpec");
}
void rt_KeyPairGenerator_initialize_APSSR(McjObj* self, McjObj* params, McjObj* /*random*/) {
    rt_KeyPairGenerator_initialize_APS(self, params);
}
void rt_Provider_init_SDS(McjObj* self, McjObj* /*name*/, double /*ver*/, McjObj* /*info*/) {
    rt_Properties_init(self);
}
void rt_Provider_init_SSS(McjObj* self, McjObj* /*name*/, McjObj* /*ver*/, McjObj* /*info*/) {
    rt_Properties_init(self);
}
void rt_Certificate_init_S(McjObj* self, McjObj* /*type*/) { mcj_check_null(self); }

// ===========================================================================
// KeySpec / AlgorithmParameterSpec / X500Principal / PBEKeySpec / SecretKey
// ===========================================================================
McjObj* mcj_new_PKCS8EncodedKeySpec() {
    return mcj_alloc<McjEncodedKeySpecObj>(&MCJ_CLS_java_security_spec_PKCS8EncodedKeySpec, "PKCS#8");
}
McjObj* mcj_new_X509EncodedKeySpec() {
    return mcj_alloc<McjEncodedKeySpecObj>(&MCJ_CLS_java_security_spec_X509EncodedKeySpec, "X.509");
}
void rt_EncodedKeySpec_init_B(McjObj* self, McjObj* bytes_obj) {
    auto* ks = static_cast<McjEncodedKeySpecObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes_obj));
    ks->encoded.assign(reinterpret_cast<const uint8_t*>(arr->elems.data()),
                       reinterpret_cast<const uint8_t*>(arr->elems.data()) + arr->elems.size());
}
McjObj* rt_EncodedKeySpec_getEncoded(McjObj* self) {
    auto* ks = static_cast<McjEncodedKeySpecObj*>(mcj_check_null(self));
    return make_byte_array(ks->encoded.data(), ks->encoded.size());
}
McjObj* rt_EncodedKeySpec_getFormat(McjObj* self) {
    auto* ks = static_cast<McjEncodedKeySpecObj*>(mcj_check_null(self));
    return mcj_str_from_utf8(ks->format);
}

McjObj* mcj_mgf1_param_spec(int32_t id) {
    static std::once_flag once;
    static McjMGF1ParamSpecObj* specs[5] = {};
    std::call_once(once, []() {
        static const char* const kMds[5] = { "SHA-1", "SHA-224", "SHA-256", "SHA-384", "SHA-512" };
        for (int i = 0; i < 5; ++i) {
            specs[i] = new McjMGF1ParamSpecObj(kMds[i]);
            mcj_gc_pin_object(specs[i]);
        }
    });
    if (id < 0 || id >= 5) id = 2;
    return specs[id];
}
McjObj* rt_MGF1ParamSpec_getDigestAlgorithm(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjMGF1ParamSpecObj*>(mcj_check_null(self))->md_name);
}

McjObj* mcj_new_PSSParameterSpec() { return mcj_alloc<McjPSSParamSpecObj>(); }
void rt_PSSParamSpec_init_5(McjObj* self, McjObj* md_name, McjObj* mgf_name, McjObj* mgf_spec,
                            int32_t salt_len, int32_t trailer) {
    auto* p = static_cast<McjPSSParamSpecObj*>(mcj_check_null(self));
    if (md_name) p->md_name = static_cast<McjString*>(md_name)->to_utf8();
    if (mgf_name) p->mgf_name = static_cast<McjString*>(mgf_name)->to_utf8();
    if (auto* m = dynamic_cast<McjMGF1ParamSpecObj*>(mgf_spec)) p->mgf1_md_name = m->md_name;
    p->salt_len = salt_len;
    p->trailer_field = trailer;
}

McjObj* rt_ECParamSpec_getOrder(McjObj* self) {
    auto* s = dynamic_cast<McjECParamSpecObj*>(mcj_check_null(self));
    return s && s->order ? s->order : rt_BigInteger_valueOf(0);
}
McjObj* rt_DSAParams_getP(McjObj* self) {
    auto* s = dynamic_cast<McjDSAParamsObj*>(mcj_check_null(self));
    return s && s->p ? s->p : rt_BigInteger_valueOf(0);
}

McjObj* mcj_new_X500Principal() { return mcj_alloc<McjX500PrincipalObj>(); }
void rt_X500Principal_init_B(McjObj* self, McjObj* bytes_obj) {
    auto* p = static_cast<McjX500PrincipalObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes_obj));
    p->der.assign(reinterpret_cast<const uint8_t*>(arr->elems.data()),
                  reinterpret_cast<const uint8_t*>(arr->elems.data()) + arr->elems.size());
#if MCJ_RT_HAS_OPENSSL
    const unsigned char* dp = p->der.data();
    X509_NAME* nm = d2i_X509_NAME(nullptr, &dp, static_cast<long>(p->der.size()));
    if (!nm) mcj_throw_iae("Invalid X.500 principal DER");
    p->name = x509_name_to_rfc2253(nm);
    X509_NAME_free(nm);
#endif
}
McjObj* rt_X500Principal_getEncoded(McjObj* self) {
    auto* p = static_cast<McjX500PrincipalObj*>(mcj_check_null(self));
    return make_byte_array(p->der.data(), p->der.size());
}
McjObj* rt_Principal_getName(McjObj* self) {
    if (auto* p = dynamic_cast<McjX500PrincipalObj*>(mcj_check_null(self))) {
        return mcj_str_from_utf8(p->name);
    }
    return self->j_toString();
}

McjObj* mcj_new_PBEKeySpec() { return mcj_alloc<McjPBEKeySpecObj>(); }
void rt_PBEKeySpec_init_C(McjObj* self, McjObj* pw_obj) {
    static_cast<McjPBEKeySpecObj*>(mcj_check_null(self))->password = chars_to_utf8(pw_obj);
}
McjObj* rt_SecretKeyFactory_getInstance(McjObj* alg_obj) {
    return mcj_alloc<McjSecretKeyFactoryObj>(static_cast<McjString*>(mcj_check_null(alg_obj))->to_utf8());
}
McjObj* rt_SecretKeyFactory_generateSecret(McjObj* self, McjObj* spec_obj) {
    auto* f = static_cast<McjSecretKeyFactoryObj*>(mcj_check_null(self));
    auto* pbe = dynamic_cast<McjPBEKeySpecObj*>(mcj_check_null(spec_obj));
    if (!pbe) throw_sec_ex(mcj_new_InvalidKeySpecException, "Expected PBEKeySpec");
    return mcj_alloc<McjSecretKeyObj>(f->alg, pbe->password);
}
McjObj* mcj_new_EncryptedPrivateKeyInfo() { return mcj_alloc<McjEncryptedPrivateKeyInfoObj>(); }
void rt_EncryptedPrivateKeyInfo_init_B(McjObj* self, McjObj* bytes_obj) {
    auto* e = static_cast<McjEncryptedPrivateKeyInfoObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes_obj));
    e->der.assign(reinterpret_cast<const uint8_t*>(arr->elems.data()),
                  reinterpret_cast<const uint8_t*>(arr->elems.data()) + arr->elems.size());
#if MCJ_RT_HAS_OPENSSL
    const unsigned char* p = e->der.data();
    X509_SIG* sig = d2i_X509_SIG(nullptr, &p, static_cast<long>(e->der.size()));
    if (!sig) mcj_throw_ioe("Invalid EncryptedPrivateKeyInfo");
    const X509_ALGOR* alg = nullptr;
    X509_SIG_get0(sig, &alg, nullptr);
    if (alg && alg->algorithm) {
        char oid[128];
        OBJ_obj2txt(oid, sizeof(oid), alg->algorithm, 1);
        e->alg_name = oid;
    }
    X509_SIG_free(sig);
#else
    e->alg_name = "PBES2";
#endif
}
McjObj* rt_EncryptedPrivateKeyInfo_getAlgName(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjEncryptedPrivateKeyInfoObj*>(mcj_check_null(self))->alg_name);
}
McjObj* rt_EncryptedPrivateKeyInfo_getKeySpec(McjObj* self, McjObj* key_obj) {
#if MCJ_RT_HAS_OPENSSL
    auto* e = static_cast<McjEncryptedPrivateKeyInfoObj*>(mcj_check_null(self));
    auto* sk = dynamic_cast<McjSecretKeyObj*>(mcj_check_null(key_obj));
    if (!sk) throw_sec_ex(mcj_new_InvalidKeyException, "Expected SecretKey");
    const unsigned char* p = e->der.data();
    X509_SIG* sig = d2i_X509_SIG(nullptr, &p, static_cast<long>(e->der.size()));
    if (!sig) throw_sec_ex(mcj_new_InvalidKeyException, "Invalid EncryptedPrivateKeyInfo");
    PKCS8_PRIV_KEY_INFO* p8 = PKCS8_decrypt(sig, sk->password.c_str(), static_cast<int>(sk->password.size()));
    X509_SIG_free(sig);
    if (!p8) throw_sec_ex(mcj_new_InvalidKeyException, "Failed to decrypt private key");
    int len = i2d_PKCS8_PRIV_KEY_INFO(p8, nullptr);
    auto* spec = static_cast<McjEncodedKeySpecObj*>(mcj_new_PKCS8EncodedKeySpec());
    if (len > 0) {
        spec->encoded.resize(static_cast<size_t>(len));
        unsigned char* out = spec->encoded.data();
        i2d_PKCS8_PRIV_KEY_INFO(p8, &out);
    }
    PKCS8_PRIV_KEY_INFO_free(p8);
    return spec;
#else
    (void)self; (void)key_obj;
    throw_sec_ex(mcj_new_NoSuchAlgorithmException, "OpenSSL not available");
#endif
}

// ===========================================================================
// OpenSSL-backed MessageDigest, Key, KeyFactory, Signature, Certificate, KeyStore
// ===========================================================================
#if MCJ_RT_HAS_OPENSSL

McjObj* rt_MessageDigest_getInstance(McjObj* alg_obj) {
    std::string alg = static_cast<McjString*>(mcj_check_null(alg_obj))->to_utf8();
    const EVP_MD* md = lookup_evp_md(alg);
    if (!md) throw_sec_ex(mcj_new_NoSuchAlgorithmException, (alg + " MessageDigest not available").c_str());
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, md, nullptr) != 1) {
        if (ctx) EVP_MD_CTX_free(ctx);
        throw_sec_ex(mcj_new_NoSuchAlgorithmException, ossl_err_str().c_str());
    }
    return mcj_alloc<McjMessageDigestObj>(std::move(alg), md, ctx);
}
McjObj* rt_MessageDigest_getAlgorithm(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjMessageDigestObj*>(mcj_check_null(self))->alg);
}
int32_t rt_MessageDigest_getDigestLength(McjObj* self) {
    return EVP_MD_get_size(static_cast<McjMessageDigestObj*>(mcj_check_null(self))->md);
}
void rt_MessageDigest_reset(McjObj* self) {
    auto* d = static_cast<McjMessageDigestObj*>(mcj_check_null(self));
    EVP_DigestInit_ex(d->ctx, d->md, nullptr);
}
void rt_MessageDigest_update_B(McjObj* self, int32_t b) {
    auto* d = static_cast<McjMessageDigestObj*>(mcj_check_null(self));
    uint8_t byte = static_cast<uint8_t>(b & 0xFF);
    EVP_DigestUpdate(d->ctx, &byte, 1);
}
void rt_MessageDigest_update_Ba(McjObj* self, McjObj* arr_obj) {
    auto* d = static_cast<McjMessageDigestObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(arr_obj));
    if (!arr->elems.empty()) EVP_DigestUpdate(d->ctx, arr->elems.data(), arr->elems.size());
}
void rt_MessageDigest_update_BaII(McjObj* self, McjObj* arr_obj, int32_t off, int32_t len) {
    auto* d = static_cast<McjMessageDigestObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(arr_obj));
    int32_t n = static_cast<int32_t>(arr->elems.size());
    if (off < 0 || len < 0 || off > n - len) mcj_throw_iae("offset/len out of range");
    if (len > 0) EVP_DigestUpdate(d->ctx, arr->elems.data() + off, static_cast<size_t>(len));
}
void rt_MessageDigest_update_BB(McjObj* self, McjObj* bb_obj) {
    auto* d = static_cast<McjMessageDigestObj*>(mcj_check_null(self));
    int32_t rem = 0;
    const uint8_t* ptr = mcj_rt_internal::bb_readable_ptr(bb_obj, rem);
    if (ptr && rem > 0) {
        EVP_DigestUpdate(d->ctx, ptr, static_cast<size_t>(rem));
        mcj_rt_internal::bb_advance(bb_obj, rem);
    }
}
McjObj* rt_MessageDigest_digest(McjObj* self) {
    auto* d = static_cast<McjMessageDigestObj*>(mcj_check_null(self));
    unsigned char buf[EVP_MAX_MD_SIZE];
    unsigned int olen = 0;
    EVP_DigestFinal_ex(d->ctx, buf, &olen);
    EVP_DigestInit_ex(d->ctx, d->md, nullptr);
    return make_byte_array(buf, olen);
}
McjObj* rt_MessageDigest_digest_Ba(McjObj* self, McjObj* arr_obj) {
    rt_MessageDigest_update_Ba(self, arr_obj);
    return rt_MessageDigest_digest(self);
}
int32_t rt_MessageDigest_digest_BaII(McjObj* self, McjObj* buf_obj, int32_t off, int32_t len) {
    auto* d = static_cast<McjMessageDigestObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf_obj));
    int32_t dlen = EVP_MD_get_size(d->md);
    int32_t n = static_cast<int32_t>(arr->elems.size());
    if (len < dlen) throw_sec_ex(mcj_new_DigestException, "Buffer too short for digest");
    if (off < 0 || len < 0 || off > n - dlen) mcj_throw_iae("offset/len out of range");
    unsigned int olen = 0;
    EVP_DigestFinal_ex(d->ctx, reinterpret_cast<unsigned char*>(arr->elems.data() + off), &olen);
    EVP_DigestInit_ex(d->ctx, d->md, nullptr);
    return static_cast<int32_t>(olen);
}
McjObj* rt_MessageDigest_clone(McjObj* self) { return mcj_check_null(self)->j_clone(); }
int32_t rt_MessageDigest_isEqual(McjObj* a_obj, McjObj* b_obj) {
    if (a_obj == b_obj) return 1;
    if (!a_obj || !b_obj) return 0;
    auto* a = static_cast<McjByteArray*>(a_obj);
    auto* b = static_cast<McjByteArray*>(b_obj);
    if (a->elems.size() != b->elems.size()) return 0;
    uint8_t diff = 0;
    for (size_t i = 0; i < a->elems.size(); ++i) diff |= static_cast<uint8_t>(a->elems[i] ^ b->elems[i]);
    return diff == 0 ? 1 : 0;
}

// Key / RSAKey / ECKey / DSAKey
McjObj* rt_Key_getAlgorithm(McjObj* self) {
    mcj_check_null(self);
    if (auto* k = dynamic_cast<McjKeyObj*>(self)) return mcj_str_from_utf8(k->alg);
    if (auto* s = dynamic_cast<McjSecretKeyObj*>(self)) return mcj_str_from_utf8(s->alg);
    return mcj_str_from_utf8("UNKNOWN");
}
McjObj* rt_Key_getFormat(McjObj* self) {
    mcj_check_null(self);
    if (auto* k = dynamic_cast<McjKeyObj*>(self)) return mcj_str_from_utf8(k->is_private ? "PKCS#8" : "X.509");
    if (dynamic_cast<McjSecretKeyObj*>(self)) return mcj_str_from_utf8("RAW");
    return nullptr;
}
McjObj* rt_Key_getEncoded(McjObj* self) {
    mcj_check_null(self);
    if (auto* k = dynamic_cast<McjKeyObj*>(self)) {
        if (!k->pkey) return nullptr;
        if (!k->is_private) {
            int len = i2d_PUBKEY(k->pkey, nullptr);
            if (len <= 0) return nullptr;
            auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, len));
            unsigned char* p = reinterpret_cast<unsigned char*>(arr->elems.data());
            i2d_PUBKEY(k->pkey, &p);
            return arr;
        }
        PKCS8_PRIV_KEY_INFO* p8 = EVP_PKEY2PKCS8(k->pkey);
        if (!p8) return nullptr;
        int len = i2d_PKCS8_PRIV_KEY_INFO(p8, nullptr);
        auto* arr = (len > 0) ? static_cast<McjByteArray*>(mcj_new_prim_array(8, len)) : nullptr;
        if (arr) {
            unsigned char* p = reinterpret_cast<unsigned char*>(arr->elems.data());
            i2d_PKCS8_PRIV_KEY_INFO(p8, &p);
        }
        PKCS8_PRIV_KEY_INFO_free(p8);
        return arr;
    }
    return nullptr;
}
McjObj* rt_RSAKey_getModulus(McjObj* self) {
    auto* k = dynamic_cast<McjKeyObj*>(mcj_check_null(self));
    if (!k || !k->pkey) return rt_BigInteger_valueOf(0);
    BIGNUM* bn = nullptr;
    EVP_PKEY_get_bn_param(k->pkey, OSSL_PKEY_PARAM_RSA_N, &bn);
    McjObj* bi = bn_to_biginteger(bn);
    BN_free(bn);
    return bi;
}
McjObj* rt_ECKey_getParams(McjObj* self) {
    auto* k = dynamic_cast<McjKeyObj*>(mcj_check_null(self));
    auto* spec = mcj_alloc<McjECParamSpecObj>();
    if (k && k->pkey) {
        BIGNUM* bn = nullptr;
        EVP_PKEY_get_bn_param(k->pkey, OSSL_PKEY_PARAM_EC_ORDER, &bn);
        spec->order = bn_to_biginteger(bn);
        BN_free(bn);
    } else {
        spec->order = rt_BigInteger_valueOf(0);
    }
    return spec;
}
McjObj* rt_DSAKey_getParams(McjObj* self) {
    auto* k = dynamic_cast<McjKeyObj*>(mcj_check_null(self));
    auto* params = mcj_alloc<McjDSAParamsObj>();
    if (k && k->pkey) {
        BIGNUM* bn = nullptr;
        EVP_PKEY_get_bn_param(k->pkey, OSSL_PKEY_PARAM_FFC_P, &bn);
        params->p = bn_to_biginteger(bn);
        BN_free(bn);
    } else {
        params->p = rt_BigInteger_valueOf(0);
    }
    return params;
}

// KeyFactory
McjObj* rt_KeyPairGenerator_getInstance(McjObj* alg_obj) {
    std::string alg = static_cast<McjString*>(mcj_check_null(alg_obj))->to_utf8();
    std::string u = to_upper_ascii(alg);
    if (u != "RSA" && u != "RSASSA-PSS" && u != "EC" && u != "DSA" &&
        u != "EDDSA" && u != "ED25519" && u != "ED448") {
        throw_sec_ex(mcj_new_NoSuchAlgorithmException, (alg + " KeyPairGenerator not available").c_str());
    }
    return mcj_alloc<McjKeyPairGeneratorObj>(std::move(alg));
}
McjObj* rt_KeyPairGenerator_getInstance_SS(McjObj* alg_obj, McjObj* prov_obj) {
    std::string prov = static_cast<McjString*>(mcj_check_null(prov_obj))->to_utf8();
    if (prov.empty()) mcj_throw_iae("Missing provider");
    return rt_KeyPairGenerator_getInstance(alg_obj);
}
McjObj* rt_KeyPairGenerator_generateKeyPair(McjObj* self) {
    auto* kpg = dynamic_cast<McjKeyPairGeneratorObj*>(mcj_check_null(self));
    if (!kpg) mcj_throw_uoe("KeyPairGenerator subclass must override generateKeyPair");
    const std::string& u = kpg->upper_alg;
    int32_t bits = kpg->keysize;
    struct CtxGuard {
        EVP_PKEY_CTX* p = nullptr;
        ~CtxGuard() { if (p) EVP_PKEY_CTX_free(p); }
    };
    struct KeyGuard {
        EVP_PKEY* p = nullptr;
        ~KeyGuard() { if (p) EVP_PKEY_free(p); }
    };
    KeyGuard kg;
    if (u == "RSA" || u == "RSASSA-PSS") {
        int b = bits > 0 ? bits : 2048;
        CtxGuard cg{EVP_PKEY_CTX_new_id(u == "RSASSA-PSS" ? EVP_PKEY_RSA_PSS : EVP_PKEY_RSA, nullptr)};
        if (!cg.p || EVP_PKEY_keygen_init(cg.p) <= 0 ||
            EVP_PKEY_CTX_set_rsa_keygen_bits(cg.p, b) <= 0 ||
            EVP_PKEY_keygen(cg.p, &kg.p) <= 0) {
            mcj_throw_ise(ossl_err_str().c_str());
        }
    } else if (u == "EC") {
        int b = bits > 0 ? bits : 256;
        int nid = NID_X9_62_prime256v1;
        if (b == 224) nid = NID_secp224r1;
        else if (b == 256) nid = NID_X9_62_prime256v1;
        else if (b == 384) nid = NID_secp384r1;
        else if (b == 521) nid = NID_secp521r1;
        else mcj_throw_iae("Unsupported EC key size");
        CtxGuard cg{EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr)};
        if (!cg.p || EVP_PKEY_keygen_init(cg.p) <= 0 ||
            EVP_PKEY_CTX_set_ec_paramgen_curve_nid(cg.p, nid) <= 0 ||
            EVP_PKEY_CTX_set_ec_param_enc(cg.p, OPENSSL_EC_NAMED_CURVE) <= 0 ||
            EVP_PKEY_keygen(cg.p, &kg.p) <= 0) {
            mcj_throw_ise(ossl_err_str().c_str());
        }
    } else if (u == "DSA") {
        int b = bits > 0 ? bits : 2048;
        KeyGuard pg;
        {
            CtxGuard pcg{EVP_PKEY_CTX_new_id(EVP_PKEY_DSA, nullptr)};
            if (!pcg.p || EVP_PKEY_paramgen_init(pcg.p) <= 0 ||
                EVP_PKEY_CTX_set_dsa_paramgen_bits(pcg.p, b) <= 0 ||
                EVP_PKEY_paramgen(pcg.p, &pg.p) <= 0) {
                mcj_throw_ise(ossl_err_str().c_str());
            }
        }
        CtxGuard cg{EVP_PKEY_CTX_new(pg.p, nullptr)};
        if (!cg.p || EVP_PKEY_keygen_init(cg.p) <= 0 || EVP_PKEY_keygen(cg.p, &kg.p) <= 0) {
            mcj_throw_ise(ossl_err_str().c_str());
        }
    } else if (u == "ED25519" || (u == "EDDSA" && bits != 448)) {
        CtxGuard cg{EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr)};
        if (!cg.p || EVP_PKEY_keygen_init(cg.p) <= 0 || EVP_PKEY_keygen(cg.p, &kg.p) <= 0) {
            mcj_throw_ise(ossl_err_str().c_str());
        }
    } else if (u == "ED448" || (u == "EDDSA" && bits == 448)) {
        CtxGuard cg{EVP_PKEY_CTX_new_id(EVP_PKEY_ED448, nullptr)};
        if (!cg.p || EVP_PKEY_keygen_init(cg.p) <= 0 || EVP_PKEY_keygen(cg.p, &kg.p) <= 0) {
            mcj_throw_ise(ossl_err_str().c_str());
        }
    } else {
        throw_sec_ex(mcj_new_NoSuchAlgorithmException, (kpg->alg + " KeyPairGenerator not available").c_str());
    }
    KeyGuard kg2;
    if (EVP_PKEY_up_ref(kg.p) != 1) mcj_throw_ise("EVP_PKEY_up_ref failed");
    kg2.p = kg.p;
    std::string pub_alg, priv_alg;
    const McjClassInfo* pub_ci = key_ci_for(kg.p, false, pub_alg);
    const McjClassInfo* priv_ci = key_ci_for(kg2.p, true, priv_alg);
    auto* pub = mcj_alloc<McjKeyObj>(pub_ci, kg.p, false, std::move(pub_alg));
    kg.p = nullptr;
    McjGcKeep _kpub(pub);
    auto* priv = mcj_alloc<McjKeyObj>(priv_ci, kg2.p, true, std::move(priv_alg));
    kg2.p = nullptr;
    McjGcKeep _kpriv(priv);
    return mcj_alloc<McjKeyPairObj>(pub, priv);
}

McjObj* rt_KeyFactory_getInstance(McjObj* alg_obj) {
    std::string alg = static_cast<McjString*>(mcj_check_null(alg_obj))->to_utf8();
    std::string u = to_upper_ascii(alg);
    if (u != "RSA" && u != "RSASSA-PSS" && u != "EC" && u != "DSA" && u != "EDDSA" && u != "ED25519" && u != "ED448") {
        throw_sec_ex(mcj_new_NoSuchAlgorithmException, (alg + " KeyFactory not available").c_str());
    }
    return mcj_alloc<McjKeyFactoryObj>(std::move(alg));
}
McjObj* rt_KeyFactory_generatePublic(McjObj* self, McjObj* spec_obj) {
    mcj_check_null(self);
    auto* spec = dynamic_cast<McjEncodedKeySpecObj*>(mcj_check_null(spec_obj));
    if (!spec) throw_sec_ex(mcj_new_InvalidKeySpecException, "Unsupported KeySpec");
    const unsigned char* p = spec->encoded.data();
    EVP_PKEY* pkey = d2i_PUBKEY(nullptr, &p, static_cast<long>(spec->encoded.size()));
    if (!pkey) throw_sec_ex(mcj_new_InvalidKeySpecException, ossl_err_str().c_str());
    return wrap_pkey_owned(pkey, false);
}
McjObj* rt_KeyFactory_generatePrivate(McjObj* self, McjObj* spec_obj) {
    mcj_check_null(self);
    auto* spec = dynamic_cast<McjEncodedKeySpecObj*>(mcj_check_null(spec_obj));
    if (!spec) throw_sec_ex(mcj_new_InvalidKeySpecException, "Unsupported KeySpec");
    const unsigned char* p = spec->encoded.data();
    PKCS8_PRIV_KEY_INFO* p8 = d2i_PKCS8_PRIV_KEY_INFO(nullptr, &p, static_cast<long>(spec->encoded.size()));
    if (!p8) throw_sec_ex(mcj_new_InvalidKeySpecException, ossl_err_str().c_str());
    EVP_PKEY* pkey = EVP_PKCS82PKEY(p8);
    PKCS8_PRIV_KEY_INFO_free(p8);
    if (!pkey) throw_sec_ex(mcj_new_InvalidKeySpecException, ossl_err_str().c_str());
    return wrap_pkey_owned(pkey, true);
}
McjObj* rt_KeyFactory_getKeySpec(McjObj* self, McjObj* key_obj, McjObj* spec_cls_obj) {
    mcj_check_null(self);
    auto* k = dynamic_cast<McjKeyObj*>(mcj_check_null(key_obj));
    auto* cls = dynamic_cast<McjClass*>(mcj_check_null(spec_cls_obj));
    if (!k || !cls || !cls->target) throw_sec_ex(mcj_new_InvalidKeySpecException, "Invalid key or spec");
    if (mcj_is_assignable_from(cls->target, &MCJ_CLS_java_security_spec_X509EncodedKeySpec) && !k->is_private) {
        auto* enc = rt_Key_getEncoded(k);
        auto* out = mcj_new_X509EncodedKeySpec();
        rt_EncodedKeySpec_init_B(out, enc);
        return out;
    }
    if (mcj_is_assignable_from(cls->target, &MCJ_CLS_java_security_spec_PKCS8EncodedKeySpec) && k->is_private) {
        auto* enc = rt_Key_getEncoded(k);
        auto* out = mcj_new_PKCS8EncodedKeySpec();
        rt_EncodedKeySpec_init_B(out, enc);
        return out;
    }
    throw_sec_ex(mcj_new_InvalidKeySpecException, "Unsupported KeySpec class");
}

// Signature
McjObj* rt_Signature_getInstance(McjObj* alg_obj) {
    std::string alg = static_cast<McjString*>(mcj_check_null(alg_obj))->to_utf8();
    std::string u = to_upper_ascii(alg);
    auto* sig = mcj_alloc<McjSignatureObj>(alg);
    if (u == "ED25519" || u == "ED448" || u == "EDDSA") {
        sig->is_eddsa = true;
        return sig;
    }
    if (u == "RSASSA-PSS") {
        sig->is_pss = true;
        sig->md = EVP_sha1();
        return sig;
    }
    size_t wp = u.find("WITH");
    if (wp != std::string::npos) {
        std::string hash_part = u.substr(0, wp);
        std::string key_part = u.substr(wp + 4);
        if (key_part.find("PSS") != std::string::npos) sig->is_pss = true;
        if (hash_part == "NONE") {
            sig->is_none_raw = true;
            return sig;
        }
        sig->md = lookup_evp_md(hash_part);
        if (sig->md) return sig;
    }
    throw_sec_ex(mcj_new_NoSuchAlgorithmException, (alg + " Signature not available").c_str());
}
McjObj* rt_Signature_getAlgorithm(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjSignatureObj*>(mcj_check_null(self))->alg);
}
void rt_Signature_setParameter(McjObj* self, McjObj* param_obj) {
    auto* sig = static_cast<McjSignatureObj*>(mcj_check_null(self));
    if (auto* pss = dynamic_cast<McjPSSParamSpecObj*>(param_obj)) {
        sig->is_pss = true;
        if (const EVP_MD* m = lookup_evp_md(pss->md_name)) sig->md = m;
        sig->pss_mgf1_md = lookup_evp_md(pss->mgf1_md_name);
        sig->pss_salt_len = pss->salt_len;
        if (sig->mode != 0 && !sig->updated) sig->reinit_ctx();
    }
}
void rt_Signature_initSign(McjObj* self, McjObj* key_obj) {
    auto* sig = static_cast<McjSignatureObj*>(mcj_check_null(self));
    auto* k = dynamic_cast<McjKeyObj*>(mcj_check_null(key_obj));
    if (!k || !k->is_private) throw_sec_ex(mcj_new_InvalidKeyException, "Expected PrivateKey");
    sig->key = k;
    sig->mode = 1;
    sig->reinit_ctx();
}
void rt_Signature_initVerify_PK(McjObj* self, McjObj* key_obj) {
    auto* sig = static_cast<McjSignatureObj*>(mcj_check_null(self));
    auto* k = dynamic_cast<McjKeyObj*>(mcj_check_null(key_obj));
    if (!k || k->is_private) throw_sec_ex(mcj_new_InvalidKeyException, "Expected PublicKey");
    sig->key = k;
    sig->mode = 2;
    sig->reinit_ctx();
}
void rt_Signature_initVerify_Cert(McjObj* self, McjObj* cert_obj) {
    rt_Signature_initVerify_PK(self, rt_X509Cert_getPublicKey(cert_obj));
}
static void sig_feed(McjSignatureObj* sig, const uint8_t* ptr, size_t len) {
    if (sig->mode == 0) throw_sec_ex(mcj_new_SignatureException, "Signature not initialized");
    if (len == 0) return;
    sig->updated = true;
    if (sig->is_none_raw || sig->is_eddsa) {
        sig->raw_buf.insert(sig->raw_buf.end(), ptr, ptr + len);
        return;
    }
    int rc = (sig->mode == 1)
        ? EVP_DigestSignUpdate(sig->ctx, ptr, len)
        : EVP_DigestVerifyUpdate(sig->ctx, ptr, len);
    if (rc != 1) throw_sec_ex(mcj_new_SignatureException, ossl_err_str().c_str());
}
void rt_Signature_update_B(McjObj* self, int32_t b) {
    uint8_t byte = static_cast<uint8_t>(b & 0xFF);
    sig_feed(static_cast<McjSignatureObj*>(mcj_check_null(self)), &byte, 1);
}
void rt_Signature_update_Ba(McjObj* self, McjObj* arr_obj) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(arr_obj));
    sig_feed(static_cast<McjSignatureObj*>(mcj_check_null(self)),
             reinterpret_cast<const uint8_t*>(arr->elems.data()), arr->elems.size());
}
void rt_Signature_update_BaII(McjObj* self, McjObj* arr_obj, int32_t off, int32_t len) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(arr_obj));
    int32_t n = static_cast<int32_t>(arr->elems.size());
    if (off < 0 || len < 0 || off > n - len) mcj_throw_iae("offset/len out of range");
    sig_feed(static_cast<McjSignatureObj*>(mcj_check_null(self)),
             reinterpret_cast<const uint8_t*>(arr->elems.data() + off), static_cast<size_t>(len));
}
void rt_Signature_update_BB(McjObj* self, McjObj* bb_obj) {
    int32_t rem = 0;
    const uint8_t* ptr = mcj_rt_internal::bb_readable_ptr(bb_obj, rem);
    sig_feed(static_cast<McjSignatureObj*>(mcj_check_null(self)), ptr, static_cast<size_t>(rem));
    if (rem > 0) mcj_rt_internal::bb_advance(bb_obj, rem);
}
McjObj* rt_Signature_sign(McjObj* self) {
    auto* sig = static_cast<McjSignatureObj*>(mcj_check_null(self));
    if (sig->mode != 1) throw_sec_ex(mcj_new_SignatureException, "Not initialized for signing");
    std::vector<uint8_t> out;
    if (sig->is_none_raw) {
        EVP_PKEY_CTX* c = EVP_PKEY_CTX_new(sig->key->pkey, nullptr);
        size_t slen = 0;
        bool ok = c && EVP_PKEY_sign_init(c) == 1;
        if (ok && EVP_PKEY_get_base_id(sig->key->pkey) == EVP_PKEY_RSA) {
            ok = EVP_PKEY_CTX_set_rsa_padding(c, sig->is_pss ? RSA_PKCS1_PSS_PADDING : RSA_PKCS1_PADDING) > 0;
        }
        if (ok) ok = EVP_PKEY_sign(c, nullptr, &slen, sig->raw_buf.data(), sig->raw_buf.size()) == 1;
        if (ok) {
            out.resize(slen);
            ok = EVP_PKEY_sign(c, out.data(), &slen, sig->raw_buf.data(), sig->raw_buf.size()) == 1;
            out.resize(slen);
        }
        EVP_PKEY_CTX_free(c);
        sig->reinit_ctx();
        if (!ok) throw_sec_ex(mcj_new_SignatureException, ossl_err_str().c_str());
        return make_byte_array(out.data(), out.size());
    }
    size_t slen = 0;
    int rc = sig->is_eddsa
        ? EVP_DigestSign(sig->ctx, nullptr, &slen, sig->raw_buf.data(), sig->raw_buf.size())
        : EVP_DigestSignFinal(sig->ctx, nullptr, &slen);
    if (rc == 1) {
        out.resize(slen);
        rc = sig->is_eddsa
            ? EVP_DigestSign(sig->ctx, out.data(), &slen, sig->raw_buf.data(), sig->raw_buf.size())
            : EVP_DigestSignFinal(sig->ctx, out.data(), &slen);
        out.resize(slen);
    }
    sig->reinit_ctx();
    if (rc != 1) throw_sec_ex(mcj_new_SignatureException, ossl_err_str().c_str());
    return make_byte_array(out.data(), out.size());
}
int32_t rt_Signature_verify(McjObj* self, McjObj* sig_obj) {
    auto* sig = static_cast<McjSignatureObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(sig_obj));
    if (sig->mode != 2) throw_sec_ex(mcj_new_SignatureException, "Not initialized for verification");
    const unsigned char* sp = reinterpret_cast<const unsigned char*>(arr->elems.data());
    size_t slen = arr->elems.size();
    int rc = 0;
    if (sig->is_none_raw) {
        EVP_PKEY_CTX* c = EVP_PKEY_CTX_new(sig->key->pkey, nullptr);
        if (c && EVP_PKEY_verify_init(c) == 1) {
            if (EVP_PKEY_get_base_id(sig->key->pkey) == EVP_PKEY_RSA) {
                EVP_PKEY_CTX_set_rsa_padding(c, sig->is_pss ? RSA_PKCS1_PSS_PADDING : RSA_PKCS1_PADDING);
            }
            rc = EVP_PKEY_verify(c, sp, slen, sig->raw_buf.data(), sig->raw_buf.size());
        }
        EVP_PKEY_CTX_free(c);
    } else if (sig->is_eddsa) {
        rc = EVP_DigestVerify(sig->ctx, sp, slen, sig->raw_buf.data(), sig->raw_buf.size());
    } else {
        rc = EVP_DigestVerifyFinal(sig->ctx, sp, slen);
    }
    ERR_clear_error();
    sig->reinit_ctx();
    if (rc == 1) return 1;
    if (rc == 0) return 0;
    throw_sec_ex(mcj_new_SignatureException, "Malformed signature");
}

// CertificateFactory & X509Certificate
McjObj* rt_CertFactory_getInstance(McjObj* type_obj) {
    std::string t = to_upper_ascii(static_cast<McjString*>(mcj_check_null(type_obj))->to_utf8());
    if (t != "X.509" && t != "X509") {
        throw_sec_ex(mcj_new_CertificateException, (t + " not found").c_str());
    }
    return mcj_alloc<McjObj>(&MCJ_CLS_java_security_cert_CertificateFactory);
}
McjObj* rt_CertFactory_generateCertificate(McjObj* self, McjObj* is) {
    mcj_check_null(self);
    mcj_check_null(is);
    int32_t b0 = rt_InputStream_read(is);
    while (b0 == ' ' || b0 == '\t' || b0 == '\r' || b0 == '\n') b0 = rt_InputStream_read(is);
    if (b0 < 0) throw_sec_ex(mcj_new_CertificateException, "Empty input");
    if (b0 == 0x30) {
        std::vector<uint8_t> buf;
        buf.push_back(0x30);
        int32_t l0 = rt_InputStream_read(is);
        if (l0 < 0) throw_sec_ex(mcj_new_CertificateException, "Truncated DER certificate");
        buf.push_back(static_cast<uint8_t>(l0));
        size_t val_len = 0;
        if ((l0 & 0x80) == 0) {
            val_len = static_cast<size_t>(l0);
        } else {
            int nb = l0 & 0x7F;
            if (nb == 0 || nb > 4) throw_sec_ex(mcj_new_CertificateException, "Invalid DER length");
            for (int i = 0; i < nb; ++i) {
                int32_t lb = rt_InputStream_read(is);
                if (lb < 0) throw_sec_ex(mcj_new_CertificateException, "Truncated DER length");
                buf.push_back(static_cast<uint8_t>(lb));
                val_len = (val_len << 8) | static_cast<size_t>(lb);
            }
        }
        auto* body = static_cast<McjByteArray*>(rt_InputStream_readNBytes(is, static_cast<int32_t>(val_len)));
        if (body->elems.size() != val_len) throw_sec_ex(mcj_new_CertificateException, "Truncated DER body");
        buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(body->elems.data()),
                   reinterpret_cast<const uint8_t*>(body->elems.data()) + val_len);
        return parse_x509_der(buf.data(), buf.size());
    }
    // PEM path: read until end of certificate block or EOF
    std::string pem;
    pem.push_back(static_cast<char>(b0));
    const std::string end_marker = "-----END CERTIFICATE-----";
    int32_t ch = 0;
    while ((ch = rt_InputStream_read(is)) >= 0) {
        pem.push_back(static_cast<char>(ch));
        if (pem.size() >= end_marker.size() &&
            pem.compare(pem.size() - end_marker.size(), end_marker.size(), end_marker) == 0) {
            break;
        }
    }
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    X509* x = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
    if (bio) BIO_free(bio);
    if (!x) throw_sec_ex(mcj_new_CertificateException, ossl_err_str().c_str());
    return mcj_alloc<McjX509CertObj>(x, std::vector<uint8_t>{});
}
McjObj* rt_CertFactory_generateCertificates(McjObj* self, McjObj* is) {
    mcj_check_null(self);
    auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is));
    McjObj* list = mcj_new_ArrayList();
    if (bytes->elems.empty()) return list;
    const uint8_t* d = reinterpret_cast<const uint8_t*>(bytes->elems.data());
    size_t n = bytes->elems.size();
    std::string as_str(reinterpret_cast<const char*>(d), n);
    if (as_str.find("-----BEGIN CERTIFICATE-----") != std::string::npos) {
        BIO* bio = BIO_new_mem_buf(d, static_cast<int>(n));
        if (bio) {
            while (X509* x = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)) {
                rt_Collection_add(list, mcj_alloc<McjX509CertObj>(x, std::vector<uint8_t>{}));
            }
            ERR_clear_error();
            BIO_free(bio);
        }
        return list;
    }
    size_t off = 0;
    while (off < n) {
        uint8_t tag = 0;
        size_t hl = 0, vl = 0;
        if (tag == 0 && !parse_der_tlv(d, n, off, tag, hl, vl)) {
            throw_sec_ex(mcj_new_CertificateException, "Invalid DER certificate in stream");
        }
        if (tag != 0x30) throw_sec_ex(mcj_new_CertificateException, "Expected ASN.1 SEQUENCE");
        rt_Collection_add(list, parse_x509_der(d + off, hl + vl));
        off += hl + vl;
    }
    return list;
}

static McjX509CertObj* as_x509(McjObj* self) {
    auto* c = dynamic_cast<McjX509CertObj*>(mcj_check_null(self));
    if (!c || !c->x509) mcj_throw_uoe("Not a built-in X509Certificate");
    return c;
}
McjObj* rt_X509Cert_getEncoded(McjObj* self) {
    auto* c = as_x509(self);
    return make_byte_array(c->der.data(), c->der.size());
}
McjObj* rt_X509Cert_getTBSCertificate(McjObj* self) {
    auto* c = as_x509(self);
    uint8_t t1 = 0, t2 = 0;
    size_t h1 = 0, v1 = 0, h2 = 0, v2 = 0;
    if (parse_der_tlv(c->der.data(), c->der.size(), 0, t1, h1, v1) && t1 == 0x30 &&
        parse_der_tlv(c->der.data(), h1 + v1, h1, t2, h2, v2)) {
        return make_byte_array(c->der.data() + h1, h2 + v2);
    }
    unsigned char* buf = nullptr;
    int len = i2d_re_X509_tbs(c->x509, &buf);
    if (len <= 0 || !buf) throw_sec_ex(mcj_new_CertificateEncodingException, ossl_err_str().c_str());
    McjObj* out = make_byte_array(buf, static_cast<size_t>(len));
    OPENSSL_free(buf);
    return out;
}
McjObj* rt_X509Cert_getSignature(McjObj* self) {
    auto* c = as_x509(self);
    const ASN1_BIT_STRING* sig = nullptr;
    X509_get0_signature(&sig, nullptr, c->x509);
    if (!sig) return make_byte_array(nullptr, 0);
    return make_byte_array(ASN1_STRING_get0_data(sig), static_cast<size_t>(ASN1_STRING_length(sig)));
}
McjObj* rt_X509Cert_getPublicKey(McjObj* self) {
    auto* c = as_x509(self);
    EVP_PKEY* pk = X509_get0_pubkey(c->x509);
    if (!pk) return nullptr;
    EVP_PKEY_up_ref(pk);
    return wrap_pkey_owned(pk, false);
}
int32_t rt_X509Cert_getVersion(McjObj* self) {
    return static_cast<int32_t>(X509_get_version(as_x509(self)->x509)) + 1;
}
McjObj* rt_X509Cert_getSerialNumber(McjObj* self) {
    BIGNUM* bn = ASN1_INTEGER_to_BN(X509_get0_serialNumber(as_x509(self)->x509), nullptr);
    McjObj* bi = bn_to_biginteger(bn);
    BN_free(bn);
    return bi;
}
McjObj* rt_X509Cert_getSigAlgOID(McjObj* self) {
    const X509_ALGOR* alg = X509_get0_tbs_sigalg(as_x509(self)->x509);
    if (!alg || !alg->algorithm) return mcj_str_from_utf8("");
    char oid[128];
    OBJ_obj2txt(oid, sizeof(oid), alg->algorithm, 1);
    return mcj_str_from_utf8(oid);
}
McjObj* rt_X509Cert_getSigAlgName(McjObj* self) {
    const X509_ALGOR* alg = X509_get0_tbs_sigalg(as_x509(self)->x509);
    if (!alg || !alg->algorithm) return mcj_str_from_utf8("");
    char oid[128];
    OBJ_obj2txt(oid, sizeof(oid), alg->algorithm, 1);
    return mcj_str_from_utf8(sig_alg_oid_to_jca(oid));
}
McjObj* rt_X509Cert_getSigAlgParams(McjObj* self) {
    const X509_ALGOR* alg = X509_get0_tbs_sigalg(as_x509(self)->x509);
    if (!alg || !alg->parameter || alg->parameter->type == V_ASN1_NULL || alg->parameter->type == V_ASN1_UNDEF) {
        return nullptr;
    }
    int len = i2d_ASN1_TYPE(alg->parameter, nullptr);
    if (len <= 0) return nullptr;
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, len));
    unsigned char* p = reinterpret_cast<unsigned char*>(arr->elems.data());
    i2d_ASN1_TYPE(alg->parameter, &p);
    return arr;
}
McjObj* rt_X509Cert_getNotBefore(McjObj* self) {
    McjObj* d = mcj_new_Date();
    rt_Date_init_J(d, asn1_time_to_epoch_ms(X509_get0_notBefore(as_x509(self)->x509)));
    return d;
}
McjObj* rt_X509Cert_getNotAfter(McjObj* self) {
    McjObj* d = mcj_new_Date();
    rt_Date_init_J(d, asn1_time_to_epoch_ms(X509_get0_notAfter(as_x509(self)->x509)));
    return d;
}
McjObj* rt_X509Cert_getSubjectX500Principal(McjObj* self) {
    return make_x500_from_name(X509_get_subject_name(as_x509(self)->x509));
}
McjObj* rt_X509Cert_getIssuerX500Principal(McjObj* self) {
    return make_x500_from_name(X509_get_issuer_name(as_x509(self)->x509));
}
void rt_X509Cert_checkValidity_Date(McjObj* self, McjObj* date_obj) {
    auto* c = as_x509(self);
    int64_t t = date_obj ? rt_Date_getTime(date_obj) : rt_Instant_toEpochMilli(rt_Instant_now());
    int64_t nb = asn1_time_to_epoch_ms(X509_get0_notBefore(c->x509));
    int64_t na = asn1_time_to_epoch_ms(X509_get0_notAfter(c->x509));
    if (t < nb) throw_sec_ex(mcj_new_CertificateNotYetValidException, "Certificate not yet valid");
    if (t > na) throw_sec_ex(mcj_new_CertificateExpiredException, "Certificate expired");
}
void rt_X509Cert_checkValidity(McjObj* self) { rt_X509Cert_checkValidity_Date(self, nullptr); }
void rt_X509Cert_verify_PK(McjObj* self, McjObj* key_obj) {
    auto* c = as_x509(self);
    auto* k = dynamic_cast<McjKeyObj*>(mcj_check_null(key_obj));
    if (!k || !k->pkey) throw_sec_ex(mcj_new_InvalidKeyException, "Expected PublicKey");
    if (X509_verify(c->x509, k->pkey) != 1) {
        ERR_clear_error();
        throw_sec_ex(mcj_new_SignatureException, "Certificate verification failed");
    }
}
void rt_X509Cert_verify_PK_S(McjObj* self, McjObj* key_obj, McjObj* /*prov*/) { rt_X509Cert_verify_PK(self, key_obj); }
void rt_X509Cert_verify_PK_P(McjObj* self, McjObj* key_obj, McjObj* /*prov*/) { rt_X509Cert_verify_PK(self, key_obj); }
int32_t rt_X509Cert_getBasicConstraints(McjObj* self) {
    X509* x = as_x509(self)->x509;
    uint32_t flags = X509_get_extension_flags(x);
    if (!(flags & EXFLAG_CA)) return -1;
    long pl = X509_get_pathlen(x);
    return (pl < 0 || pl > INT32_MAX) ? INT32_MAX : static_cast<int32_t>(pl);
}
McjObj* rt_X509Cert_getKeyUsage(McjObj* self) {
    X509* x = as_x509(self)->x509;
    uint32_t flags = X509_get_extension_flags(x);
    if (!(flags & EXFLAG_KUSAGE)) return nullptr;
    uint32_t ku = X509_get_key_usage(x);
    static const uint32_t kBits[9] = {
        KU_DIGITAL_SIGNATURE, KU_NON_REPUDIATION, KU_KEY_ENCIPHERMENT,
        KU_DATA_ENCIPHERMENT, KU_KEY_AGREEMENT, KU_KEY_CERT_SIGN,
        KU_CRL_SIGN, KU_ENCIPHER_ONLY, KU_DECIPHER_ONLY,
    };
    auto* arr = static_cast<McjBoolArray*>(mcj_new_prim_array(4, 9));
    for (int i = 0; i < 9; ++i) arr->elems[static_cast<size_t>(i)] = (ku & kBits[i]) ? 1 : 0;
    return arr;
}
McjObj* rt_X509Cert_getExtendedKeyUsage(McjObj* self) {
    X509* x = as_x509(self)->x509;
    auto* eku = static_cast<EXTENDED_KEY_USAGE*>(X509_get_ext_d2i(x, NID_ext_key_usage, nullptr, nullptr));
    if (!eku) return nullptr;
    McjObj* list = mcj_new_ArrayList();
    for (int i = 0; i < sk_ASN1_OBJECT_num(eku); ++i) {
        char oid[128];
        OBJ_obj2txt(oid, sizeof(oid), sk_ASN1_OBJECT_value(eku, i), 1);
        rt_Collection_add(list, mcj_str_from_utf8(oid));
    }
    sk_ASN1_OBJECT_pop_free(eku, ASN1_OBJECT_free);
    return list;
}
static McjObj* ext_oids(McjObj* self, bool critical) {
    X509* x = as_x509(self)->x509;
    int cnt = X509_get_ext_count(x);
    if (cnt <= 0) return nullptr;
    McjObj* set = mcj_new_HashSet();
    for (int i = 0; i < cnt; ++i) {
        const X509_EXTENSION* ext = X509_get_ext(x, i);
        bool is_crit = X509_EXTENSION_get_critical(ext) != 0;
        if (is_crit == critical) {
            char oid[128];
            OBJ_obj2txt(oid, sizeof(oid), X509_EXTENSION_get_object(const_cast<X509_EXTENSION*>(ext)), 1);
            rt_Collection_add(set, mcj_str_from_utf8(oid));
        }
    }
    return set;
}
McjObj* rt_X509Cert_getCriticalExtensionOIDs(McjObj* self) { return ext_oids(self, true); }
McjObj* rt_X509Cert_getNonCriticalExtensionOIDs(McjObj* self) { return ext_oids(self, false); }
McjObj* rt_X509Cert_getExtensionValue(McjObj* self, McjObj* oid_obj) {
    X509* x = as_x509(self)->x509;
    if (!oid_obj) return nullptr;
    std::string target = static_cast<McjString*>(oid_obj)->to_utf8();
    int cnt = X509_get_ext_count(x);
    for (int i = 0; i < cnt; ++i) {
        const X509_EXTENSION* ext = X509_get_ext(x, i);
        char oid[128];
        OBJ_obj2txt(oid, sizeof(oid), X509_EXTENSION_get_object(const_cast<X509_EXTENSION*>(ext)), 1);
        if (target == oid) {
            const ASN1_OCTET_STRING* data = X509_EXTENSION_get_data(const_cast<X509_EXTENSION*>(ext));
            int len = i2d_ASN1_OCTET_STRING(data, nullptr);
            if (len <= 0) return nullptr;
            auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, len));
            unsigned char* p = reinterpret_cast<unsigned char*>(arr->elems.data());
            i2d_ASN1_OCTET_STRING(data, &p);
            return arr;
        }
    }
    return nullptr;
}
int32_t rt_X509Cert_hasUnsupportedCriticalExtension(McjObj* self) {
    (void)as_x509(self);
    return 0;
}
McjObj* rt_X509Cert_getNullBoolArr(McjObj* self) { (void)as_x509(self); return nullptr; }
McjObj* rt_X509Cert_getNullCol(McjObj* self) { (void)as_x509(self); return nullptr; }

// KeyStore
McjObj* rt_KeyStore_getDefaultType() { return mcj_str_from_utf8("pkcs12"); }
McjObj* rt_KeyStore_getInstance_S(McjObj* type_obj) {
    std::string t = static_cast<McjString*>(mcj_check_null(type_obj))->to_utf8();
    return mcj_alloc<McjKeyStoreObj>(std::move(t));
}
McjObj* rt_KeyStore_getInstance_SS(McjObj* type_obj, McjObj* /*prov*/) { return rt_KeyStore_getInstance_S(type_obj); }
McjObj* rt_KeyStore_getInstance_SP(McjObj* type_obj, McjObj* /*prov*/) { return rt_KeyStore_getInstance_S(type_obj); }
void rt_KeyStore_load(McjObj* self, McjObj* is, McjObj* pw_obj) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    ks->entries.clear();
    ks->alias_order.clear();
    if (!is) {
        ks->initialized = true;
        return;
    }
    auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is));
    const uint8_t* d = reinterpret_cast<const uint8_t*>(bytes->elems.data());
    size_t n = bytes->elems.size();
    if (n >= 4 && d[0] == 0xFE && d[1] == 0xED && d[2] == 0xFE && d[3] == 0xED) {
        load_jks(ks, d, n);
    } else {
        load_pkcs12(ks, d, n, pw_obj);
    }
    ks->initialized = true;
}
void rt_KeyStore_load_LSP(McjObj* self, McjObj* param) {
    mcj_check_null(self);
    if (!param) {
        rt_KeyStore_load(self, nullptr, nullptr);
        return;
    }
    mcj_throw_uoe("KeyStore.load(LoadStoreParameter) not supported for non-null parameter");
}
McjObj* rt_KeyStore_aliases(McjObj* self) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    if (!ks->initialized) throw_sec_ex(mcj_new_KeyStoreException, "Uninitialized keystore");
    McjObj* list = mcj_new_ArrayList();
    for (const auto& a : ks->alias_order) rt_Collection_add(list, mcj_str_from_utf8(a));
    return mcj_wrap_enumeration(list->j_iterator());
}
int32_t rt_KeyStore_isKeyEntry(McjObj* self, McjObj* alias_obj) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    if (!ks->initialized) throw_sec_ex(mcj_new_KeyStoreException, "Uninitialized keystore");
    if (!alias_obj) return 0;
    auto it = ks->entries.find(to_lower_ascii(static_cast<McjString*>(alias_obj)->to_utf8()));
    return (it != ks->entries.end() && it->second.is_key) ? 1 : 0;
}
int32_t rt_KeyStore_isCertificateEntry(McjObj* self, McjObj* alias_obj) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    if (!ks->initialized) throw_sec_ex(mcj_new_KeyStoreException, "Uninitialized keystore");
    if (!alias_obj) return 0;
    auto it = ks->entries.find(to_lower_ascii(static_cast<McjString*>(alias_obj)->to_utf8()));
    return (it != ks->entries.end() && !it->second.is_key && it->second.trusted_cert) ? 1 : 0;
}
McjObj* rt_KeyStore_getKey(McjObj* self, McjObj* alias_obj, McjObj* pw_obj) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    if (!ks->initialized) throw_sec_ex(mcj_new_KeyStoreException, "Uninitialized keystore");
    if (!alias_obj) return nullptr;
    auto it = ks->entries.find(to_lower_ascii(static_cast<McjString*>(alias_obj)->to_utf8()));
    if (it == ks->entries.end() || !it->second.is_key) return nullptr;
    if (it->second.key) return it->second.key;
    if (!it->second.jks_protected_key.empty()) {
        return decrypt_jks_key(it->second.jks_protected_key, pw_obj);
    }
    return nullptr;
}
McjObj* rt_KeyStore_getCertificateChain(McjObj* self, McjObj* alias_obj) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    if (!ks->initialized) throw_sec_ex(mcj_new_KeyStoreException, "Uninitialized keystore");
    if (!alias_obj) return nullptr;
    auto it = ks->entries.find(to_lower_ascii(static_cast<McjString*>(alias_obj)->to_utf8()));
    if (it == ks->entries.end() || !it->second.is_key || it->second.chain.empty()) return nullptr;
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_security_cert_Certificate, static_cast<int32_t>(it->second.chain.size()));
    for (size_t i = 0; i < it->second.chain.size(); ++i) arr->elems[i] = it->second.chain[i];
    return arr;
}
McjObj* rt_KeyStore_getCertificate(McjObj* self, McjObj* alias_obj) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    if (!ks->initialized) throw_sec_ex(mcj_new_KeyStoreException, "Uninitialized keystore");
    if (!alias_obj) return nullptr;
    auto it = ks->entries.find(to_lower_ascii(static_cast<McjString*>(alias_obj)->to_utf8()));
    if (it == ks->entries.end()) return nullptr;
    if (it->second.trusted_cert) return it->second.trusted_cert;
    return it->second.chain.empty() ? nullptr : it->second.chain[0];
}
int32_t rt_KeyStore_size(McjObj* self) {
    auto* ks = static_cast<McjKeyStoreObj*>(mcj_check_null(self));
    if (!ks->initialized) throw_sec_ex(mcj_new_KeyStoreException, "Uninitialized keystore");
    return static_cast<int32_t>(ks->entries.size());
}

#else // !MCJ_RT_HAS_OPENSSL (e.g. Android NDK without bundled OpenSSL)

static const char* kNoOssl = "OpenSSL not enabled in this runtime build";
McjObj* rt_MessageDigest_getInstance(McjObj* /*a*/) { throw_sec_ex(mcj_new_NoSuchAlgorithmException, kNoOssl); }
McjObj* rt_MessageDigest_getAlgorithm(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_MessageDigest_getDigestLength(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
void rt_MessageDigest_reset(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
void rt_MessageDigest_update_B(McjObj* /*s*/, int32_t /*b*/) { mcj_throw_uoe(kNoOssl); }
void rt_MessageDigest_update_Ba(McjObj* /*s*/, McjObj* /*a*/) { mcj_throw_uoe(kNoOssl); }
void rt_MessageDigest_update_BaII(McjObj* /*s*/, McjObj* /*a*/, int32_t /*o*/, int32_t /*l*/) { mcj_throw_uoe(kNoOssl); }
void rt_MessageDigest_update_BB(McjObj* /*s*/, McjObj* /*b*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_MessageDigest_digest(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_MessageDigest_digest_Ba(McjObj* /*s*/, McjObj* /*a*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_MessageDigest_digest_BaII(McjObj* /*s*/, McjObj* /*a*/, int32_t /*o*/, int32_t /*l*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_MessageDigest_clone(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_MessageDigest_isEqual(McjObj* a_obj, McjObj* b_obj) {
    if (a_obj == b_obj) return 1;
    if (!a_obj || !b_obj) return 0;
    auto* a = static_cast<McjByteArray*>(a_obj);
    auto* b = static_cast<McjByteArray*>(b_obj);
    if (a->elems.size() != b->elems.size()) return 0;
    uint8_t diff = 0;
    for (size_t i = 0; i < a->elems.size(); ++i) diff |= static_cast<uint8_t>(a->elems[i] ^ b->elems[i]);
    return diff == 0 ? 1 : 0;
}
McjObj* rt_Key_getAlgorithm(McjObj* /*s*/) { return mcj_str_from_utf8("UNKNOWN"); }
McjObj* rt_Key_getFormat(McjObj* /*s*/) { return nullptr; }
McjObj* rt_Key_getEncoded(McjObj* /*s*/) { return nullptr; }
McjObj* rt_RSAKey_getModulus(McjObj* /*s*/) { return rt_BigInteger_valueOf(0); }
McjObj* rt_ECKey_getParams(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_DSAKey_getParams(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_KeyPairGenerator_getInstance(McjObj* /*a*/) { throw_sec_ex(mcj_new_NoSuchAlgorithmException, kNoOssl); }
McjObj* rt_KeyPairGenerator_getInstance_SS(McjObj* /*a*/, McjObj* /*p*/) { throw_sec_ex(mcj_new_NoSuchAlgorithmException, kNoOssl); }
McjObj* rt_KeyPairGenerator_generateKeyPair(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_KeyFactory_getInstance(McjObj* /*a*/) { throw_sec_ex(mcj_new_NoSuchAlgorithmException, kNoOssl); }
McjObj* rt_KeyFactory_generatePublic(McjObj* /*s*/, McjObj* /*k*/) { throw_sec_ex(mcj_new_InvalidKeySpecException, kNoOssl); }
McjObj* rt_KeyFactory_generatePrivate(McjObj* /*s*/, McjObj* /*k*/) { throw_sec_ex(mcj_new_InvalidKeySpecException, kNoOssl); }
McjObj* rt_KeyFactory_getKeySpec(McjObj* /*s*/, McjObj* /*k*/, McjObj* /*c*/) { throw_sec_ex(mcj_new_InvalidKeySpecException, kNoOssl); }
McjObj* rt_Signature_getInstance(McjObj* /*a*/) { throw_sec_ex(mcj_new_NoSuchAlgorithmException, kNoOssl); }
McjObj* rt_Signature_getAlgorithm(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
void rt_Signature_setParameter(McjObj* /*s*/, McjObj* /*p*/) { mcj_throw_uoe(kNoOssl); }
void rt_Signature_initSign(McjObj* /*s*/, McjObj* /*k*/) { throw_sec_ex(mcj_new_InvalidKeyException, kNoOssl); }
void rt_Signature_initVerify_PK(McjObj* /*s*/, McjObj* /*k*/) { throw_sec_ex(mcj_new_InvalidKeyException, kNoOssl); }
void rt_Signature_initVerify_Cert(McjObj* /*s*/, McjObj* /*c*/) { throw_sec_ex(mcj_new_InvalidKeyException, kNoOssl); }
void rt_Signature_update_B(McjObj* /*s*/, int32_t /*b*/) { throw_sec_ex(mcj_new_SignatureException, kNoOssl); }
void rt_Signature_update_Ba(McjObj* /*s*/, McjObj* /*a*/) { throw_sec_ex(mcj_new_SignatureException, kNoOssl); }
void rt_Signature_update_BaII(McjObj* /*s*/, McjObj* /*a*/, int32_t /*o*/, int32_t /*l*/) { throw_sec_ex(mcj_new_SignatureException, kNoOssl); }
void rt_Signature_update_BB(McjObj* /*s*/, McjObj* /*b*/) { throw_sec_ex(mcj_new_SignatureException, kNoOssl); }
McjObj* rt_Signature_sign(McjObj* /*s*/) { throw_sec_ex(mcj_new_SignatureException, kNoOssl); }
int32_t rt_Signature_verify(McjObj* /*s*/, McjObj* /*a*/) { throw_sec_ex(mcj_new_SignatureException, kNoOssl); }
McjObj* rt_CertFactory_getInstance(McjObj* /*t*/) { throw_sec_ex(mcj_new_CertificateException, kNoOssl); }
McjObj* rt_CertFactory_generateCertificate(McjObj* /*s*/, McjObj* /*i*/) { throw_sec_ex(mcj_new_CertificateException, kNoOssl); }
McjObj* rt_CertFactory_generateCertificates(McjObj* /*s*/, McjObj* /*i*/) { throw_sec_ex(mcj_new_CertificateException, kNoOssl); }
McjObj* rt_X509Cert_getEncoded(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getTBSCertificate(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getSignature(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getPublicKey(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_X509Cert_getVersion(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getSerialNumber(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getSigAlgOID(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getSigAlgName(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getSigAlgParams(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getNotBefore(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getNotAfter(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getSubjectX500Principal(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getIssuerX500Principal(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
void rt_X509Cert_checkValidity_Date(McjObj* /*s*/, McjObj* /*d*/) { mcj_throw_uoe(kNoOssl); }
void rt_X509Cert_checkValidity(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
void rt_X509Cert_verify_PK(McjObj* /*s*/, McjObj* /*k*/) { mcj_throw_uoe(kNoOssl); }
void rt_X509Cert_verify_PK_S(McjObj* /*s*/, McjObj* /*k*/, McjObj* /*p*/) { mcj_throw_uoe(kNoOssl); }
void rt_X509Cert_verify_PK_P(McjObj* /*s*/, McjObj* /*k*/, McjObj* /*p*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_X509Cert_getBasicConstraints(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getKeyUsage(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getExtendedKeyUsage(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getCriticalExtensionOIDs(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getNonCriticalExtensionOIDs(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getExtensionValue(McjObj* /*s*/, McjObj* /*o*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_X509Cert_hasUnsupportedCriticalExtension(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_X509Cert_getNullBoolArr(McjObj* /*s*/) { return nullptr; }
McjObj* rt_X509Cert_getNullCol(McjObj* /*s*/) { return nullptr; }
McjObj* rt_KeyStore_getDefaultType() { return mcj_str_from_utf8("pkcs12"); }
McjObj* rt_KeyStore_getInstance_S(McjObj* /*t*/) { throw_sec_ex(mcj_new_KeyStoreException, kNoOssl); }
McjObj* rt_KeyStore_getInstance_SS(McjObj* /*t*/, McjObj* /*p*/) { throw_sec_ex(mcj_new_KeyStoreException, kNoOssl); }
McjObj* rt_KeyStore_getInstance_SP(McjObj* /*t*/, McjObj* /*p*/) { throw_sec_ex(mcj_new_KeyStoreException, kNoOssl); }
void rt_KeyStore_load(McjObj* /*s*/, McjObj* /*i*/, McjObj* /*p*/) { mcj_throw_uoe(kNoOssl); }
void rt_KeyStore_load_LSP(McjObj* /*s*/, McjObj* /*p*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_KeyStore_aliases(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_KeyStore_isKeyEntry(McjObj* /*s*/, McjObj* /*a*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_KeyStore_isCertificateEntry(McjObj* /*s*/, McjObj* /*a*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_KeyStore_getKey(McjObj* /*s*/, McjObj* /*a*/, McjObj* /*p*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_KeyStore_getCertificateChain(McjObj* /*s*/, McjObj* /*a*/) { mcj_throw_uoe(kNoOssl); }
McjObj* rt_KeyStore_getCertificate(McjObj* /*s*/, McjObj* /*a*/) { mcj_throw_uoe(kNoOssl); }
int32_t rt_KeyStore_size(McjObj* /*s*/) { mcj_throw_uoe(kNoOssl); }

#endif // MCJ_RT_HAS_OPENSSL
