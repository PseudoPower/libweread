#include "wr_internal.h"

#include <stdlib.h>

#ifdef ESP_PLATFORM
#include <esp_idf_version.h>
#if ESP_IDF_VERSION_MAJOR >= 6
#include <psa/crypto.h>
#else
#include <mbedtls/aes.h>
#include <mbedtls/sha256.h>
#endif
#endif

/* ============================================================================
 * Hex Encoding
 * ========================================================================== */

void wr_hex_lower(const uint8_t *in, size_t len, char *out_hex) {
    static const char lut[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out_hex[i * 2]     = lut[(in[i] >> 4) & 0x0Fu];
        out_hex[i * 2 + 1] = lut[in[i] & 0x0Fu];
    }
    out_hex[len * 2] = '\0';
}

/* ============================================================================
 * SHA-256 (FIPS 180-4; hardware-accelerated via mbedTLS on ESP32-S3)
 * ========================================================================== */

#if defined(ESP_PLATFORM) && ESP_IDF_VERSION_MAJOR < 6

void wr_sha256(const uint8_t *data, size_t len, uint8_t out_hash[32]) {
    mbedtls_sha256(data, len, out_hash, 0);
}

#else

static inline uint32_t wr_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t wr_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void sha256_transform(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = wr_be32(block + i * 4);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = wr_rotr32(w[i - 15], 7) ^ wr_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = wr_rotr32(w[i - 2], 17) ^ wr_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = wr_rotr32(e, 6) ^ wr_rotr32(e, 11) ^ wr_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k_sha256_k[i] + w[i];
        uint32_t S0 = wr_rotr32(a, 2) ^ wr_rotr32(a, 13) ^ wr_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void wr_sha256(const uint8_t *data, size_t len, uint8_t out_hash[32]) {
#ifdef ESP_PLATFORM
    /* Cache keys must remain stable if PSA is temporarily unavailable. */
    size_t written = 0;
    if (psa_crypto_init() == PSA_SUCCESS &&
        psa_hash_compute(PSA_ALG_SHA_256, data, len, out_hash, 32, &written) == PSA_SUCCESS && written == 32)
        return;
#endif
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };

    size_t offset = 0;
    while (len - offset >= 64) {
        sha256_transform(state, data + offset);
        offset += 64;
    }

    uint8_t tail[64];
    size_t rem = len - offset;
    memset(tail, 0, sizeof(tail));
    if (rem > 0) {
        memcpy(tail, data + offset, rem);
    }
    tail[rem] = 0x80u;

    if (rem >= 56) {
        sha256_transform(state, tail);
        memset(tail, 0, sizeof(tail));
    }

    uint64_t bit_len = (uint64_t)len * 8u;
    for (int i = 0; i < 8; ++i) {
        tail[63 - i] = (uint8_t)(bit_len >> (i * 8));
    }
    sha256_transform(state, tail);

    for (int i = 0; i < 8; ++i) {
        out_hash[i * 4 + 0] = (uint8_t)(state[i] >> 24);
        out_hash[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        out_hash[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        out_hash[i * 4 + 3] = (uint8_t)(state[i]);
    }
}

#endif /* ESP_PLATFORM */

/* ============================================================================
 * Base64 Decode (RFC 4648, ignores ASCII whitespace)
 * ========================================================================== */

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

size_t wr_base64_decode(const char *b64, size_t b64_len, uint8_t *out, size_t out_cap) {
    if (!b64) return (size_t)-1;
    uint32_t acc = 0;
    int bits = 0;
    size_t out_len = 0;

    for (size_t i = 0; i < b64_len; ++i) {
        unsigned char c = (unsigned char)b64[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        if (c == '=') {
            break;
        }
        int v = b64_val(c);
        if (v < 0) {
            return (size_t)-1;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out) {
                if (out_len >= out_cap) {
                    return (size_t)-1;
                }
                out[out_len] = (uint8_t)((acc >> bits) & 0xFFu);
            }
            out_len++;
        }
    }
    return out_len;
}

/* ============================================================================
 * AES-128-CBC + PKCS7 (FIPS 197; uses mbedTLS hardware AES on ESP32-S3)
 * ========================================================================== */

#ifdef ESP_PLATFORM

/* Use the same caller-supplied IV and block padding on both IDF API generations. */
static bool wr_cbc_blocks(const uint8_t key[16], const uint8_t iv[16], const uint8_t *in,
                          size_t len, uint8_t *out, bool encrypt) {
#if ESP_IDF_VERSION_MAJOR >= 6
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attrs, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attrs, 128);
    psa_set_key_usage_flags(&attrs, encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attrs, PSA_ALG_CBC_NO_PADDING);
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    psa_status_t status = psa_import_key(&attrs, key, 16, &id);
    psa_reset_key_attributes(&attrs);
    if (status != PSA_SUCCESS) return false;
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    size_t bytes = 0, final = 0;
    uint8_t tail[16];
    bool ok = (encrypt ? psa_cipher_encrypt_setup(&op, id, PSA_ALG_CBC_NO_PADDING)
                       : psa_cipher_decrypt_setup(&op, id, PSA_ALG_CBC_NO_PADDING)) == PSA_SUCCESS &&
              psa_cipher_set_iv(&op, iv, 16) == PSA_SUCCESS &&
              psa_cipher_update(&op, in, len, out, len, &bytes) == PSA_SUCCESS &&
              psa_cipher_finish(&op, tail, sizeof(tail), &final) == PSA_SUCCESS && bytes + final == len;
    if (ok && final) memcpy(out + bytes, tail, final);
    psa_cipher_abort(&op);
    psa_destroy_key(id);
    return ok;
#else
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    uint8_t iv_copy[16];
    memcpy(iv_copy, iv, 16);
    int rc = encrypt ? mbedtls_aes_setkey_enc(&ctx, key, 128) : mbedtls_aes_setkey_dec(&ctx, key, 128);
    if (rc == 0) {
        rc = mbedtls_aes_crypt_cbc(&ctx, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT,
                                   len, iv_copy, in, out);
    }
    mbedtls_aes_free(&ctx);
    return rc == 0;
#endif
}

size_t wr_aes128_cbc_decrypt_pkcs7(const uint8_t key[16],
                                   const uint8_t iv[16],
                                   const uint8_t *in,
                                   size_t in_len,
                                   uint8_t *out,
                                   size_t out_cap) {
    if (!key || !iv || !in || !out || in_len == 0 || (in_len % 16u) != 0 || out_cap < in_len) {
        return (size_t)-1;
    }
    if (!wr_cbc_blocks(key, iv, in, in_len, out, false)) return (size_t)-1;

    uint8_t pad = out[in_len - 1];
    if (pad == 0 || pad > 16 || pad > in_len) {
        return (size_t)-1;
    }
    for (size_t i = 0; i < pad; ++i) {
        if (out[in_len - 1 - i] != pad) {
            return (size_t)-1;
        }
    }
    return in_len - pad;
}

size_t wr_aes128_cbc_encrypt_pkcs7(const uint8_t key[16],
                                   const uint8_t iv[16],
                                   const uint8_t *in,
                                   size_t in_len,
                                   uint8_t *out,
                                   size_t out_cap) {
    if (!key || !iv || (!in && in_len > 0) || !out) {
        return (size_t)-1;
    }
    size_t pad = 16u - (in_len % 16u);
    if (in_len > SIZE_MAX - pad) return (size_t)-1;
    size_t total = in_len + pad;
    if (out_cap < total) {
        return (size_t)-1;
    }

    uint8_t *tmp = (uint8_t *)malloc(total);
    if (!tmp) return (size_t)-1;
    if (in_len > 0) memcpy(tmp, in, in_len);
    memset(tmp + in_len, (int)pad, pad);

    bool ok = wr_cbc_blocks(key, iv, tmp, total, out, true);
    free(tmp);
    return ok ? total : (size_t)-1;
}

#else /* Portable C11 AES-128 */

static const uint8_t k_aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t k_aes_inv_sbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static const uint8_t k_aes_rcon[10] = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
};

static inline uint8_t gf_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) r ^= a;
        a = gf_xtime(a);
        b >>= 1;
    }
    return r;
}

static void aes128_expand_key(const uint8_t key[16], uint8_t rk[176]) {
    memcpy(rk, key, 16);
    for (int i = 4; i < 44; ++i) {
        uint8_t t[4];
        memcpy(t, rk + (i - 1) * 4, 4);
        if ((i % 4) == 0) {
            uint8_t tmp = t[0];
            t[0] = k_aes_sbox[t[1]] ^ k_aes_rcon[i / 4 - 1];
            t[1] = k_aes_sbox[t[2]];
            t[2] = k_aes_sbox[t[3]];
            t[3] = k_aes_sbox[tmp];
        }
        for (int j = 0; j < 4; ++j) {
            rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ t[j];
        }
    }
}

static void aes_add_round_key(uint8_t s[16], const uint8_t *rk) {
    for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
}

static void aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    aes_add_round_key(s, rk);

    for (int r = 1; r <= 10; ++r) {
        for (int i = 0; i < 16; ++i) s[i] = k_aes_sbox[s[i]];

        /* ShiftRows (column-major state) */
        uint8_t t;
        t = s[1];  s[1]  = s[5];  s[5]  = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7]  = s[3];  s[3]  = t;

        if (r < 10) {
            /* MixColumns */
            for (int c = 0; c < 4; ++c) {
                uint8_t *col = s + c * 4;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                uint8_t xo = a0 ^ a1 ^ a2 ^ a3;
                col[0] ^= xo ^ gf_xtime(a0 ^ a1);
                col[1] ^= xo ^ gf_xtime(a1 ^ a2);
                col[2] ^= xo ^ gf_xtime(a2 ^ a3);
                col[3] ^= xo ^ gf_xtime(a3 ^ a0);
            }
        }
        aes_add_round_key(s, rk + r * 16);
    }
    memcpy(out, s, 16);
}

static void aes128_decrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    aes_add_round_key(s, rk + 10 * 16);

    for (int r = 9; r >= 0; --r) {
        /* InvShiftRows */
        uint8_t t;
        t = s[13]; s[13] = s[9];  s[9]  = s[5];  s[5]  = s[1];  s[1]  = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[3];  s[3]  = s[7];  s[7]  = s[11]; s[11] = s[15]; s[15] = t;

        for (int i = 0; i < 16; ++i) s[i] = k_aes_inv_sbox[s[i]];

        aes_add_round_key(s, rk + r * 16);

        if (r > 0) {
            /* InvMixColumns */
            for (int c = 0; c < 4; ++c) {
                uint8_t *col = s + c * 4;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                col[0] = gf_mul(a0, 0x0e) ^ gf_mul(a1, 0x0b) ^ gf_mul(a2, 0x0d) ^ gf_mul(a3, 0x09);
                col[1] = gf_mul(a0, 0x09) ^ gf_mul(a1, 0x0e) ^ gf_mul(a2, 0x0b) ^ gf_mul(a3, 0x0d);
                col[2] = gf_mul(a0, 0x0d) ^ gf_mul(a1, 0x09) ^ gf_mul(a2, 0x0e) ^ gf_mul(a3, 0x0b);
                col[3] = gf_mul(a0, 0x0b) ^ gf_mul(a1, 0x0d) ^ gf_mul(a2, 0x09) ^ gf_mul(a3, 0x0e);
            }
        }
    }
    memcpy(out, s, 16);
}

size_t wr_aes128_cbc_decrypt_pkcs7(const uint8_t key[16],
                                   const uint8_t iv[16],
                                   const uint8_t *in,
                                   size_t in_len,
                                   uint8_t *out,
                                   size_t out_cap) {
    if (!key || !iv || !in || !out || in_len == 0 || (in_len % 16u) != 0 || out_cap < in_len) {
        return (size_t)-1;
    }

    uint8_t rk[176];
    aes128_expand_key(key, rk);

    uint8_t prev[16];
    memcpy(prev, iv, 16);

    for (size_t off = 0; off < in_len; off += 16) {
        uint8_t blk[16];
        aes128_decrypt_block(rk, in + off, blk);
        for (int i = 0; i < 16; ++i) {
            out[off + i] = blk[i] ^ prev[i];
        }
        memcpy(prev, in + off, 16);
    }

    uint8_t pad = out[in_len - 1];
    if (pad == 0 || pad > 16 || pad > in_len) {
        return (size_t)-1;
    }
    for (size_t i = 0; i < pad; ++i) {
        if (out[in_len - 1 - i] != pad) {
            return (size_t)-1;
        }
    }
    return in_len - pad;
}

size_t wr_aes128_cbc_encrypt_pkcs7(const uint8_t key[16],
                                   const uint8_t iv[16],
                                   const uint8_t *in,
                                   size_t in_len,
                                   uint8_t *out,
                                   size_t out_cap) {
    if (!key || !iv || (!in && in_len > 0) || !out) {
        return (size_t)-1;
    }
    size_t pad = 16u - (in_len % 16u);
    if (in_len > SIZE_MAX - pad) return (size_t)-1;
    size_t total = in_len + pad;
    if (out_cap < total) {
        return (size_t)-1;
    }

    uint8_t rk[176];
    aes128_expand_key(key, rk);

    uint8_t prev[16];
    memcpy(prev, iv, 16);

    for (size_t off = 0; off < total; off += 16) {
        uint8_t blk[16];
        for (size_t i = 0; i < 16; ++i) {
            size_t idx = off + i;
            uint8_t p = (idx < in_len) ? in[idx] : (uint8_t)pad;
            blk[i] = p ^ prev[i];
        }
        aes128_encrypt_block(rk, blk, out + off);
        memcpy(prev, out + off, 16);
    }
    return total;
}

#endif /* ESP_PLATFORM */

/* ============================================================================
 * WeRead-Specific Key Derivation & Anti-Replay Signature
 * ========================================================================== */

size_t wr_weread_decrypt_header_key(const char *vid,
                                    const char *encryptkey_b64,
                                    uint8_t *out_pwd,
                                    size_t out_cap) {
    if (!vid || !vid[0] || !encryptkey_b64 || !encryptkey_b64[0] || !out_pwd || out_cap == 0) {
        return (size_t)-1;
    }

    /* ChapterResp.java: repeat UTF-8 vid until >= 32 bytes; key=[0..15], iv=[16..31] */
    uint8_t key_iv[32];
    size_t vid_len = strlen(vid);
    for (size_t i = 0; i < 32; ++i) {
        key_iv[i] = (uint8_t)vid[i % vid_len];
    }

    uint8_t cipher[256];
    size_t cipher_len = wr_base64_decode(encryptkey_b64, strlen(encryptkey_b64), cipher, sizeof(cipher));
    if (cipher_len == (size_t)-1 || cipher_len == 0 || (cipher_len % 16u) != 0) {
        return (size_t)-1;
    }

    uint8_t plain[256];
    size_t plain_len = wr_aes128_cbc_decrypt_pkcs7(key_iv, key_iv + 16, cipher, cipher_len, plain, sizeof(plain));
    if (plain_len == (size_t)-1 || plain_len > out_cap) {
        return (size_t)-1;
    }

    memcpy(out_pwd, plain, plain_len);
    if (plain_len < out_cap) {
        out_pwd[plain_len] = '\0';
    }
    return plain_len;
}

void wr_weread_anti_replay_sig(int64_t timestamp_ms,
                               const char *device_id,
                               int random_val,
                               char out_hex[65]) {
    char buf[160];
    int n = snprintf(buf, sizeof(buf), "%lld%s%d",
                     (long long)timestamp_ms,
                     device_id ? device_id : "",
                     random_val);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1);

    uint8_t digest[32];
    wr_sha256((const uint8_t *)buf, (size_t)n, digest);
    wr_hex_lower(digest, 32, out_hex);
}

static const uint8_t k_read_remap[256] = {
    0x34u, 0xcau, 0x55u, 0x40u, 0x1du, 0xb6u, 0x93u, 0xc6u, 0x31u, 0x30u, 0x29u, 0x35u, 0x32u, 0xa7u, 0xb8u, 0x11u,
    0xc2u, 0xb5u, 0x16u, 0xfau, 0x8bu, 0xb1u, 0x24u, 0xa4u, 0x10u, 0x90u, 0x04u, 0xe9u, 0x08u, 0xf8u, 0x3bu, 0x8au,
    0x9cu, 0x8cu, 0x44u, 0xf9u, 0xbcu, 0x5cu, 0x69u, 0xe2u, 0xa1u, 0xdau, 0xd2u, 0xd3u, 0x75u, 0x89u, 0xf7u, 0x1eu,
    0x2du, 0x50u, 0x56u, 0xd7u, 0x72u, 0x53u, 0xbfu, 0x22u, 0xfbu, 0x20u, 0x0fu, 0x01u, 0x2eu, 0x45u, 0x87u, 0x6eu,
    0x66u, 0x48u, 0xf2u, 0xe0u, 0xcdu, 0xfeu, 0x67u, 0xa9u, 0x43u, 0xf4u, 0x94u, 0x51u, 0xceu, 0xa5u, 0x4au, 0xeeu,
    0x13u, 0x26u, 0x8eu, 0xccu, 0xaau, 0x33u, 0x14u, 0x5du, 0x0eu, 0x39u, 0xbbu, 0xcfu, 0x91u, 0x2bu, 0x81u, 0x4du,
    0xeau, 0x99u, 0xecu, 0x1au, 0x2cu, 0x85u, 0xc5u, 0xd9u, 0x36u, 0x74u, 0x4bu, 0x18u, 0xe1u, 0xf1u, 0x3du, 0x9du,
    0x41u, 0x9fu, 0xb4u, 0x17u, 0x0du, 0xd6u, 0x4cu, 0xbeu, 0xdcu, 0xafu, 0x97u, 0x28u, 0x77u, 0xf0u, 0x62u, 0xffu,
    0x71u, 0xc1u, 0xc8u, 0x27u, 0x8fu, 0x6cu, 0x68u, 0xa8u, 0x9bu, 0xe6u, 0x59u, 0x1cu, 0x1bu, 0x12u, 0x09u, 0x98u,
    0x4eu, 0x3fu, 0x06u, 0x37u, 0x00u, 0xbau, 0x1fu, 0x0au, 0x19u, 0x2fu, 0xc9u, 0xd5u, 0xd0u, 0x57u, 0x49u, 0x6fu,
    0xfdu, 0x25u, 0xe4u, 0x61u, 0x0cu, 0x42u, 0xcbu, 0x96u, 0x64u, 0x5fu, 0xdbu, 0xadu, 0x60u, 0x23u, 0x8du, 0x9au,
    0x6du, 0xc3u, 0xc4u, 0x5eu, 0x3eu, 0xb9u, 0x92u, 0x6au, 0xbdu, 0x5bu, 0x07u, 0x7fu, 0x76u, 0x95u, 0xedu, 0x4fu,
    0xabu, 0x84u, 0x7au, 0x80u, 0xe7u, 0x78u, 0xc7u, 0xe5u, 0xebu, 0x73u, 0x83u, 0x6bu, 0xfcu, 0x38u, 0x46u, 0x7du,
    0x47u, 0x65u, 0xb3u, 0x52u, 0x63u, 0x3au, 0x05u, 0xd1u, 0xefu, 0xa3u, 0xa6u, 0xdeu, 0x9eu, 0x3cu, 0x02u, 0xaeu,
    0xb2u, 0x7bu, 0xa0u, 0xf6u, 0xf3u, 0x2au, 0xc0u, 0xacu, 0x86u, 0x03u, 0x5au, 0x54u, 0x0bu, 0xf5u, 0x82u, 0xd4u,
    0x7eu, 0xe3u, 0xdfu, 0xb0u, 0xd8u, 0xddu, 0x21u, 0xe8u, 0x7cu, 0x88u, 0xa2u, 0x79u, 0x58u, 0x70u, 0xb7u, 0x15u,
};

typedef struct {
    const uint8_t *data;
    size_t len;
} wr_slice_t;

static int cmp_slice(const wr_slice_t *a, const wr_slice_t *b) {
    size_t n = a->len < b->len ? a->len : b->len;
    if (n > 0) {
        int d = memcmp(a->data, b->data, n);
        if (d != 0) return d;
    }
    if (a->len < b->len) return -1;
    if (a->len > b->len) return 1;
    return 0;
}

static void rotate_sha256_hex(const uint8_t *in, size_t len, uint8_t *scratch, char out_hex[65]) {
    uint8_t x = 0;
    for (size_t i = 0; i < len; ++i) {
        x ^= in[i];
    }
    if (len > 0) {
        size_t shift = (size_t)(x % 11u);
        for (size_t i = 0; i < len; ++i) {
            scratch[(i + shift) % len] = in[i];
        }
    }
    uint8_t digest[32];
    wr_sha256(len > 0 ? scratch : in, len, digest);
    wr_hex_lower(digest, 32, out_hex);
}

bool wr_weread_read_sig(const char *const *keys,
                        size_t key_count,
                        char out_hex[65]) {
    if (!keys || !key_count || key_count > 8u || !out_hex) return false;
    static const uint8_t k_salt[5] = { '5', 'a', '6', 'f', '1' };
    uint8_t buf_a[768];
    uint8_t buf_b[768];
    wr_slice_t items[9];
    size_t used = 0;

    for (size_t i = 0; i < key_count; ++i) {
        const char *s = keys[i] ? keys[i] : "";
        size_t len = strlen(s);
        if (len > sizeof(buf_a) - used) return false;
        items[i].data = buf_a + used;
        items[i].len = len;
        for (size_t j = 0; j < len; ++j) {
            buf_a[used + j] = k_read_remap[(uint8_t)s[j]];
        }
        used += len;
    }
    if (sizeof(k_salt) > sizeof(buf_a) - used) return false;
    items[key_count].data = k_salt;
    items[key_count].len = sizeof(k_salt);
    size_t count = key_count + 1u;

    /* Insertion sort (at most 9 items) */
    for (size_t i = 1; i < count; ++i) {
        wr_slice_t cur = items[i];
        size_t j = i;
        while (j > 0 && cmp_slice(&items[j - 1], &cur) > 0) {
            items[j] = items[j - 1];
            --j;
        }
        items[j] = cur;
    }

    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (items[i].len > 0) {
            memcpy(buf_b + total, items[i].data, items[i].len);
            total += items[i].len;
        }
    }

    char hex1[65];
    rotate_sha256_hex(buf_b, total, buf_a, hex1);
    rotate_sha256_hex((const uint8_t *)hex1, 64u, buf_a, out_hex);
    return true;
}

/* ============================================================================
 * PKWARE Traditional ZipCrypto (IEEE 802.3 CRC-32)
 * ========================================================================== */

static uint32_t k_crc32_tab[256];
static bool k_crc32_ready = false;

static void crc32_init_tab(void) {
    if (k_crc32_ready) return;
    for (uint32_t i = 0; i < 256u; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        k_crc32_tab[i] = c;
    }
    k_crc32_ready = true;
}

static inline uint32_t zipcrypto_crc32(uint32_t old_crc, uint8_t c) {
    return (old_crc >> 8) ^ k_crc32_tab[(old_crc ^ c) & 0xFFu];
}

static inline void zipcrypto_update_keys(wr_zipcrypto_t *z, uint8_t c) {
    z->keys[0] = zipcrypto_crc32(z->keys[0], c);
    z->keys[1] = (z->keys[1] + (z->keys[0] & 0xFFu)) * 134775813u + 1u;
    z->keys[2] = zipcrypto_crc32(z->keys[2], (uint8_t)(z->keys[1] >> 24));
}

static inline uint8_t zipcrypto_stream_byte(const wr_zipcrypto_t *z) {
    uint32_t temp = (z->keys[2] & 0xFFFFu) | 2u;
    return (uint8_t)((temp * (temp ^ 1u)) >> 8);
}

void wr_zipcrypto_init(wr_zipcrypto_t *z, const uint8_t *pwd, size_t pwd_len) {
    crc32_init_tab();
    z->keys[0] = 0x12345678u;
    z->keys[1] = 0x23456789u;
    z->keys[2] = 0x34567890u;
    for (size_t i = 0; i < pwd_len; ++i) {
        zipcrypto_update_keys(z, pwd[i]);
    }
}

uint8_t wr_zipcrypto_decrypt_byte(wr_zipcrypto_t *z, uint8_t cipher_byte) {
    uint8_t plain = cipher_byte ^ zipcrypto_stream_byte(z);
    zipcrypto_update_keys(z, plain);
    return plain;
}

uint8_t wr_zipcrypto_encrypt_byte(wr_zipcrypto_t *z, uint8_t plain_byte) {
    uint8_t cipher = plain_byte ^ zipcrypto_stream_byte(z);
    zipcrypto_update_keys(z, plain_byte);
    return cipher;
}
