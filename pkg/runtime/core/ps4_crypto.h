// SPDX-License-Identifier: GPL-2.0-or-later
//
// The few cryptographic primitives the runtime needs, on CommonCrypto (macOS) and mbedTLS (every
// other host): SHA-1, HMAC-SHA1 and AES-128-CFB128.

#ifndef PS4_CRYPTO_H
#define PS4_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PS4_SHA1_SIZE 20

// Whether two buffers are equal, in time that does not depend on where they differ.
static inline bool ps4_ct_equal(const void *a, const void *b, size_t len) {
    const volatile uint8_t *pa = (const volatile uint8_t *)a;
    const volatile uint8_t *pb = (const volatile uint8_t *)b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= (uint8_t)(pa[i] ^ pb[i]);
    return diff == 0;
}

#if defined(__APPLE__)

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>

typedef CC_SHA1_CTX Ps4Sha1;

static inline bool ps4_sha1_init(Ps4Sha1 *ctx) { return CC_SHA1_Init(ctx) == 1; }
static inline void ps4_sha1_update(Ps4Sha1 *ctx, const void *data, size_t len) { CC_SHA1_Update(ctx, data, len); }
static inline void ps4_sha1_final(Ps4Sha1 *ctx, uint8_t out[PS4_SHA1_SIZE]) { CC_SHA1_Final(out, ctx); }

static inline bool ps4_hmac_sha1(const void *key, size_t key_len, const void *data, size_t len,
                                 uint8_t out[PS4_SHA1_SIZE]) {
    CCHmac(kCCHmacAlgSHA1, key, key_len, data, len, out);
    return true;
}

// Encrypts or decrypts buf in place; the IV is the 16 bytes at iv.
static inline bool ps4_aes128_cfb128(bool encrypt, const uint8_t key[16], const uint8_t iv[16], uint8_t *buf,
                                     size_t len) {
    CCCryptorRef cryptor = NULL;
    if (CCCryptorCreateWithMode(encrypt ? kCCEncrypt : kCCDecrypt, kCCModeCFB, kCCAlgorithmAES, ccNoPadding, iv, key,
                                16, NULL, 0, 0, 0, &cryptor) != kCCSuccess) {
        return false;
    }
    size_t moved = 0;
    size_t final_moved = 0;
    const bool ok = CCCryptorUpdate(cryptor, buf, len, buf, len, &moved) == kCCSuccess &&
                    CCCryptorFinal(cryptor, buf + moved, len - moved, &final_moved) == kCCSuccess;
    CCCryptorRelease(cryptor);
    return ok && moved + final_moved == len;
}

#else

#include <mbedtls/aes.h>
#include <mbedtls/md.h>
#include <string.h>

typedef struct Ps4Sha1 {
    mbedtls_md_context_t md;
    bool ok;
} Ps4Sha1;

static inline bool ps4_sha1_init(Ps4Sha1 *ctx) {
    mbedtls_md_init(&ctx->md);
    ctx->ok = mbedtls_md_setup(&ctx->md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), 0) == 0 &&
              mbedtls_md_starts(&ctx->md) == 0;
    return ctx->ok;
}

static inline void ps4_sha1_update(Ps4Sha1 *ctx, const void *data, size_t len) {
    if (ctx->ok) ctx->ok = mbedtls_md_update(&ctx->md, (const unsigned char *)data, len) == 0;
}

static inline void ps4_sha1_final(Ps4Sha1 *ctx, uint8_t out[PS4_SHA1_SIZE]) {
    if (!ctx->ok || mbedtls_md_finish(&ctx->md, out) != 0) memset(out, 0, PS4_SHA1_SIZE);
    mbedtls_md_free(&ctx->md);
}

static inline bool ps4_hmac_sha1(const void *key, size_t key_len, const void *data, size_t len,
                                 uint8_t out[PS4_SHA1_SIZE]) {
    static const uint8_t empty = 0;
    return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), (const unsigned char *)key, key_len,
                           data ? (const unsigned char *)data : &empty, data ? len : 0, out) == 0;
}

// Encrypts or decrypts buf in place; the IV is the 16 bytes at iv. CFB uses the encryption key
// schedule in both directions.
static inline bool ps4_aes128_cfb128(bool encrypt, const uint8_t key[16], const uint8_t iv[16], uint8_t *buf,
                                     size_t len) {
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    uint8_t iv_work[16];
    memcpy(iv_work, iv, sizeof(iv_work));
    size_t iv_off = 0;
    const bool ok = mbedtls_aes_setkey_enc(&aes, key, 128) == 0 &&
                    mbedtls_aes_crypt_cfb128(&aes, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, len, &iv_off,
                                             iv_work, buf, buf) == 0;
    mbedtls_aes_free(&aes);
    return ok;
}

#endif

#endif
