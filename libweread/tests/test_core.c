#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <unistd.h>
#include "wr_internal.h"
#include "epub/zip.h"
#include "weread/weread_notes.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

static int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return remove(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[1024];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (rm_rf(child) != 0) rc = -1;
    }
    closedir(d);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

static void write_stub_file(const char *path, const char *content) {
    wr_ensure_parent_dir(path);
    FILE *fp = fopen(path, "wb");
    if (fp) {
        fwrite(content, 1, strlen(content), fp);
        fclose(fp);
    }
}

static bool file_exists_reg(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int g_tests_run = 0;
static int g_tests_failed = 0;

#define ASSERT_TRUE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define ASSERT_EQ_INT(a, b) do { \
    long long _va = (long long)(a), _vb = (long long)(b); \
    if (_va != _vb) { \
        fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", \
                __FILE__, __LINE__, #a, _va, #b, _vb); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define ASSERT_EQ_STR(a, b) do { \
    if (strcmp((a), (b)) != 0) { \
        fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b)); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    int _before = g_tests_failed; \
    g_tests_run++; \
    fn(); \
    if (g_tests_failed == _before) { \
        printf("[PASS] %s\n", #fn); \
    } \
} while (0)

/* ============================================================================
 * Test Helpers: Base64 Encode, ZIP Builder, USTAR TAR Builder
 * ========================================================================== */

static size_t test_base64_encode(const uint8_t *in, size_t len, char *out) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) |
                     ((i + 1 < len) ? ((uint32_t)in[i + 1] << 8) : 0u) |
                     ((i + 2 < len) ? (uint32_t)in[i + 2] : 0u);
        out[o++] = tab[(v >> 18) & 0x3Fu];
        out[o++] = tab[(v >> 12) & 0x3Fu];
        out[o++] = (i + 1 < len) ? tab[(v >> 6) & 0x3Fu] : '=';
        out[o++] = (i + 2 < len) ? tab[v & 0x3Fu] : '=';
    }
    out[o] = '\0';
    return o;
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void append_zip_entry(wr_buf_t *zip,
                             const char *name,
                             const uint8_t *plain,
                             size_t plain_len,
                             bool use_deflate,
                             bool use_dd,
                             const char *pwd) {
    uint8_t *comp_buf = NULL;
    const uint8_t *payload = plain;
    size_t payload_len = plain_len;

    if (use_deflate) {
        uLongf bound = compressBound((uLong)plain_len) + 64u;
        comp_buf = (uint8_t *)malloc(bound);
        if (!comp_buf) abort();
        z_stream s;
        memset(&s, 0, sizeof(s));
        deflateInit2(&s, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
        s.next_in = (Bytef *)plain;
        s.avail_in = (uInt)plain_len;
        s.next_out = comp_buf;
        s.avail_out = (uInt)bound;
        int zrc = deflate(&s, Z_FINISH);
        deflateEnd(&s);
        if (zrc != Z_STREAM_END) abort();
        payload = comp_buf;
        payload_len = bound - s.avail_out;
    }

    uint32_t crc = (uint32_t)crc32(0L, plain, (uInt)plain_len);
    bool enc = (pwd != NULL && pwd[0] != '\0');
    uint16_t flags = (uint16_t)((enc ? 1u : 0u) | (use_dd ? 8u : 0u));
    uint32_t total_comp = (uint32_t)(payload_len + (enc ? 12u : 0u));

    uint8_t lfh[30];
    memset(lfh, 0, sizeof(lfh));
    wr_le32(lfh + 0, 0x04034B50u);
    wr_le16(lfh + 4, 20);
    wr_le16(lfh + 6, flags);
    wr_le16(lfh + 8, use_deflate ? 8 : 0);
    wr_le32(lfh + 14, use_dd ? 0u : crc);
    wr_le32(lfh + 18, use_dd ? 0u : total_comp);
    wr_le32(lfh + 22, use_dd ? 0u : (uint32_t)plain_len);
    wr_le16(lfh + 26, (uint16_t)strlen(name));
    wr_le16(lfh + 28, 0);

    wr_buf_append(zip, lfh, sizeof(lfh));
    wr_buf_append(zip, name, strlen(name));

    if (enc) {
        wr_zipcrypto_t zc;
        wr_zipcrypto_init(&zc, (const uint8_t *)pwd, strlen(pwd));
        uint8_t hdr12[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, (uint8_t)(crc >> 24) };
        for (int i = 0; i < 12; ++i) {
            uint8_t c = wr_zipcrypto_encrypt_byte(&zc, hdr12[i]);
            wr_buf_append(zip, &c, 1);
        }
        for (size_t i = 0; i < payload_len; ++i) {
            uint8_t c = wr_zipcrypto_encrypt_byte(&zc, payload[i]);
            wr_buf_append(zip, &c, 1);
        }
    } else {
        wr_buf_append(zip, payload, payload_len);
    }

    if (use_dd) {
        uint8_t dd[16];
        wr_le32(dd + 0, 0x08074B50u);
        wr_le32(dd + 4, crc);
        wr_le32(dd + 8, total_comp);
        wr_le32(dd + 12, (uint32_t)plain_len);
        wr_buf_append(zip, dd, sizeof(dd));
    }
    free(comp_buf);
}

static void append_tar_entry(wr_buf_t *tar, const char *name, const uint8_t *data, size_t len) {
    uint8_t hdr[512];
    memset(hdr, 0, sizeof(hdr));
    snprintf((char *)hdr, 100, "%s", name);
    snprintf((char *)hdr + 100, 8, "%07o", 0644);
    snprintf((char *)hdr + 124, 12, "%011lo", (unsigned long)len);
    hdr[156] = '0';
    memcpy(hdr + 257, "ustar", 6);
    memset(hdr + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; ++i) sum += hdr[i];
    snprintf((char *)hdr + 148, 8, "%06o", sum);

    wr_buf_append(tar, hdr, 512);
    wr_buf_append(tar, data, len);
    size_t pad = (512 - (len % 512)) % 512;
    if (pad > 0) {
        uint8_t zeros[512];
        memset(zeros, 0, pad);
        wr_buf_append(tar, zeros, pad);
    }
}

/* ============================================================================
 * 1. SHA-256 & Anti-Replay Signature Tests
 * ========================================================================== */

static void test_sha256_and_anti_replay(void) {
    uint8_t digest[32];
    char hex[65];

    /* FIPS 180-4 vector: "" */
    wr_sha256((const uint8_t *)"", 0, digest);
    wr_hex_lower(digest, 32, hex);
    ASSERT_EQ_STR(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    /* FIPS 180-4 vector: "abc" */
    wr_sha256((const uint8_t *)"abc", 3, digest);
    wr_hex_lower(digest, 32, hex);
    ASSERT_EQ_STR(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    /* FIPS 180-4 2-block vector */
    const char *v2 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    wr_sha256((const uint8_t *)v2, strlen(v2), digest);
    wr_hex_lower(digest, 32, hex);
    ASSERT_EQ_STR(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* Anti-replay sig: SHA256("1700000000000" + "eink001" + "42") */
    wr_weread_anti_replay_sig(1700000000000LL, "eink001", 42, hex);
    const char *concat = "1700000000000eink00142";
    char expected[65];
    wr_sha256((const uint8_t *)concat, strlen(concat), digest);
    wr_hex_lower(digest, 32, expected);
    ASSERT_EQ_STR(hex, expected);

    /* POST /book/read signature golden vectors (verified against libencrypt.so) */
    const char *rk1[4] = {
        "5ecdcfd7f", "123", "1735000000",
        "91_eink01_eink01_B001_0_+08:00_0_0_1734998400_+08:00_0_0"
    };
    ASSERT_TRUE(wr_weread_read_sig(rk1, 4, hex));
    ASSERT_EQ_STR(hex, "1c5afc3218a9389247ca821805ab8f26b34b894add258d3aeda4af42ff4ac95d");

    const char *rk2[4] = {
        "tok", "42", "1700000000",
        "u_d_d_b_0_+08:00_30_0_1699999200_+08:00_30_0"
    };
    ASSERT_TRUE(wr_weread_read_sig(rk2, 4, hex));
    ASSERT_EQ_STR(hex, "22819472e1ecc63b8a43393b553a6dc849227c64fdbfd753cdf92c53b0677ea7");
}

/* ============================================================================
 * 2. Base64, FIPS 197 AES-128-CBC & WeRead encryptkey Derivation Tests
 * ========================================================================== */

static void test_base64_and_aes128(void) {
    /* FIPS 197 Appendix B known-answer check via CBC with zero IV */
    const uint8_t key[16] = {
        0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
        0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c
    };
    const uint8_t zero_iv[16] = {0};
    const uint8_t pt[16] = {
        0x32,0x43,0xf6,0xa8,0x88,0x5a,0x30,0x8d,
        0x31,0x31,0x98,0xa2,0xe0,0x37,0x07,0x34
    };
    const uint8_t expected_blk0[16] = {
        0x39,0x25,0x84,0x1d,0x02,0xdc,0x09,0xfb,
        0xdc,0x11,0x85,0x97,0x19,0x6a,0x0b,0x32
    };

    uint8_t ct[64];
    size_t ct_len = wr_aes128_cbc_encrypt_pkcs7(key, zero_iv, pt, 16, ct, sizeof(ct));
    ASSERT_EQ_INT(ct_len, 32);
    ASSERT_TRUE(memcmp(ct, expected_blk0, 16) == 0);

    uint8_t dec[64];
    size_t dec_len = wr_aes128_cbc_decrypt_pkcs7(key, zero_iv, ct, ct_len, dec, sizeof(dec));
    ASSERT_EQ_INT(dec_len, 16);
    ASSERT_TRUE(memcmp(dec, pt, 16) == 0);

    /* Corrupt padding must be rejected */
    ct[ct_len - 1] ^= 0x01;
    ASSERT_TRUE(wr_aes128_cbc_decrypt_pkcs7(key, zero_iv, ct, ct_len, dec, sizeof(dec)) == (size_t)-1);

    /* WeRead ChapterResp.aesDecryptKey test with non-divisor vid "100861234" */
    const char *vid = "100861234";
    uint8_t kv[32];
    size_t vlen = strlen(vid);
    for (size_t i = 0; i < 32; ++i) kv[i] = (uint8_t)vid[i % vlen];

    const char *secret_pwd = "wr_zip_pass_2026!";
    ct_len = wr_aes128_cbc_encrypt_pkcs7(kv, kv + 16,
                                         (const uint8_t *)secret_pwd, strlen(secret_pwd),
                                         ct, sizeof(ct));
    ASSERT_EQ_INT(ct_len, 32);

    char b64[128];
    test_base64_encode(ct, ct_len, b64);

    uint8_t out_pwd[64];
    size_t out_len = wr_weread_decrypt_header_key(vid, b64, out_pwd, sizeof(out_pwd));
    ASSERT_EQ_INT(out_len, strlen(secret_pwd));
    ASSERT_EQ_STR((const char *)out_pwd, secret_pwd);
}

/* ============================================================================
 * 3. JSON Parser Tests
 * ========================================================================== */

typedef struct {
    int sum;
    int count;
} arr_sum_ctx_t;

static bool on_num_elem(const wr_json_val_t *elem, size_t idx, void *ctx) {
    (void)idx;
    arr_sum_ctx_t *s = (arr_sum_ctx_t *)ctx;
    int32_t v = 0;
    if (!wr_json_get_i32(elem, &v)) return false;
    s->sum += v;
    s->count++;
    return true;
}

static void test_json_parser(void) {
    const char *sample =
        "{"
        "  \"vid\": 12345678,"
        "  \"title\": \"\\u4E09\\u4F53 \\uD83D\\uDE00\","
        "  \"paid\": true,"
        "  \"neg\": -2063,"
        "  \"nums\": [10, 20, 30],"
        "  \"nested\": {\"bookVersion\": \"998877\"}"
        "}";

    wr_json_val_t root, v, nested;
    ASSERT_TRUE(wr_json_parse_root(sample, strlen(sample), &root));
    ASSERT_EQ_INT(root.type, WR_JSON_OBJECT);

    char buf[64];
    ASSERT_TRUE(wr_json_obj_get(&root, "vid", &v));
    ASSERT_TRUE(wr_json_get_str(&v, buf, sizeof(buf)));
    ASSERT_EQ_STR(buf, "12345678");

    ASSERT_TRUE(wr_json_obj_get(&root, "title", &v));
    ASSERT_TRUE(wr_json_get_str(&v, buf, sizeof(buf)));
    ASSERT_EQ_STR(buf, "\xE4\xB8\x89\xE4\xBD\x93 \xF0\x9F\x98\x80"); /* 三体 😀 */

    bool paid = false;
    ASSERT_TRUE(wr_json_obj_get(&root, "paid", &v));
    ASSERT_TRUE(wr_json_get_bool(&v, &paid));
    ASSERT_TRUE(paid);

    int32_t neg = 0;
    ASSERT_TRUE(wr_json_obj_get(&root, "neg", &v));
    ASSERT_TRUE(wr_json_get_i32(&v, &neg));
    ASSERT_EQ_INT(neg, -2063);

    ASSERT_TRUE(wr_json_obj_get(&root, "nested", &nested));
    int32_t bver = 0;
    ASSERT_TRUE(wr_json_obj_get(&nested, "bookVersion", &v));
    ASSERT_TRUE(wr_json_get_i32(&v, &bver));
    ASSERT_EQ_INT(bver, 998877);

    arr_sum_ctx_t sum_ctx = {0, 0};
    ASSERT_TRUE(wr_json_obj_get(&root, "nums", &v));
    ASSERT_TRUE(wr_json_array_foreach(&v, on_num_elem, &sum_ctx));
    ASSERT_EQ_INT(sum_ctx.count, 3);
    ASSERT_EQ_INT(sum_ctx.sum, 60);

    /* Reject malformed JSON */
    ASSERT_TRUE(!wr_json_parse_root("{\"a\":", 5, &root));
}

/* ============================================================================
 * 4. Streaming XHTML Cleaner Tests
 * ========================================================================== */

static bool append_text_cb(const uint8_t *data, size_t len, void *ctx) {
    wr_buf_t *b = (wr_buf_t *)ctx;
    return wr_buf_append(b, data, len);
}

static void test_xhtml_cleaner(void) {
    const char *html =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<!DOCTYPE html>"
        "<html><head><title>Ignored Title</title>"
        "<style>p { font-size: 16px; }</style>"
        "<script>var x = 1 < 2;</script></head>"
        "<body>"
        "<!-- hidden comment -->"
        "<h1>\xE7\xAC\xAC\xE4\xB8\x80\xE7\xAB\xA0</h1>"
        "<p>Hello&nbsp;&amp;&nbsp;World<br/>Line&mdash;2 &#x4E2D;&#25991;</p>"
        "</body></html>";

    wr_buf_t out;
    wr_buf_init(&out, NULL, 4096);

    wr_xhtml_cleaner_t cleaner;
    wr_xhtml_cleaner_init(&cleaner, append_text_cb, &out);

    /* Feed in tiny 5-byte chunks to exercise cross-boundary state transitions */
    size_t total = strlen(html);
    for (size_t off = 0; off < total; off += 5) {
        size_t chunk = (total - off < 5) ? (total - off) : 5;
        ASSERT_TRUE(wr_xhtml_cleaner_feed(&cleaner, (const uint8_t *)(html + off), chunk));
    }
    ASSERT_TRUE(wr_xhtml_cleaner_finish(&cleaner));
    wr_buf_terminate(&out);

    const char *expected =
        "\xE7\xAC\xAC\xE4\xB8\x80\xE7\xAB\xA0\n\n"
        "Hello & World\n"
        "Line\xE2\x80\x94""2 \xE4\xB8\xAD\xE6\x96\x87";
    ASSERT_EQ_STR((const char *)out.data, expected);
    wr_buf_free(&out);
}

/* ============================================================================
 * 5. Archive Tests (ZipCrypto + DEFLATE + Data Descriptor, and USTAR TAR)
 * ========================================================================== */

typedef struct {
    int count;
    char last_name[64];
    char last_content[256];
} archive_cap_t;

static bool on_test_entry(const char *name, const uint8_t *data, size_t len, void *ctx) {
    archive_cap_t *c = (archive_cap_t *)ctx;
    c->count++;
    snprintf(c->last_name, sizeof(c->last_name), "%s", name);
    size_t n = (len < sizeof(c->last_content) - 1) ? len : (sizeof(c->last_content) - 1);
    memcpy(c->last_content, data, n);
    c->last_content[n] = '\0';
    return true;
}

typedef struct {
    int count;
    wr_buf_t main_body;
    char tail_content[64];
} large_archive_cap_t;

static bool on_large_test_entry(const char *name, const uint8_t *data, size_t len, void *ctx) {
    large_archive_cap_t *c = (large_archive_cap_t *)ctx;
    c->count++;
    if (strcmp(name, "ch27.xhtml") == 0) {
        return wr_buf_append(&c->main_body, data, len);
    }
    if (strcmp(name, "tail.txt") == 0) {
        size_t n = (len < sizeof(c->tail_content) - 1u) ? len : (sizeof(c->tail_content) - 1u);
        memcpy(c->tail_content, data, n);
        c->tail_content[n] = '\0';
    }
    return true;
}

static void test_zip_and_tar_archives(void) {
    const char *pwd = "SecretZipPwd#42";
    const char *info = "meta=1";
    const char *body = "<p>Encrypted EPUB chapter payload!</p>";

    /* Variant A: encrypted ZIP with explicit LFH sizes + STORED and DEFLATE */
    wr_buf_t zip;
    wr_buf_init(&zip, NULL, 16384);
    append_zip_entry(&zip, "info.txt", (const uint8_t *)info, strlen(info), false, false, pwd);
    append_zip_entry(&zip, "ch1.xhtml", (const uint8_t *)body, strlen(body), true, false, pwd);

    archive_cap_t cap = {0};
    wr_err_t rc = wr_archive_unpack_zip(NULL, zip.data, zip.len,
                                        (const uint8_t *)pwd, strlen(pwd),
                                        on_test_entry, &cap);
    ASSERT_EQ_INT(rc, WR_OK);
    ASSERT_EQ_INT(cap.count, 2);
    ASSERT_EQ_STR(cap.last_name, "ch1.xhtml");
    ASSERT_EQ_STR(cap.last_content, body);

    /* Wrong password must fail with WR_ERR_CRYPTO */
    memset(&cap, 0, sizeof(cap));
    rc = wr_archive_unpack_zip(NULL, zip.data, zip.len,
                               (const uint8_t *)"wrong_pwd", 9,
                               on_test_entry, &cap);
    ASSERT_EQ_INT(rc, WR_ERR_CRYPTO);
    wr_buf_free(&zip);

    /* Variant B: encrypted ZIP with bit-3 Data Descriptor (comp_size=0 in LFH) */
    wr_buf_init(&zip, NULL, 16384);
    append_zip_entry(&zip, "info.txt", (const uint8_t *)info, strlen(info), true, true, pwd);
    append_zip_entry(&zip, "ch2.xhtml", (const uint8_t *)body, strlen(body), true, true, pwd);

    memset(&cap, 0, sizeof(cap));
    rc = wr_archive_unpack_zip(NULL, zip.data, zip.len,
                               (const uint8_t *)pwd, strlen(pwd),
                               on_test_entry, &cap);
    ASSERT_EQ_INT(rc, WR_OK);
    ASSERT_EQ_INT(cap.count, 2);
    ASSERT_EQ_STR(cap.last_name, "ch2.xhtml");
    ASSERT_EQ_STR(cap.last_content, body);
    wr_buf_free(&zip);

    /* Variant C: USTAR TAR */
    wr_buf_t tar;
    wr_buf_init(&tar, NULL, 8192);
    append_tar_entry(&tar, "info.txt", (const uint8_t *)"v=1", 3);
    append_tar_entry(&tar, "99_1.txt", (const uint8_t *)"\xEF\xBB\xBF""TXT Chapter", 14);
    uint8_t eof_zeros[1024] = {0};
    wr_buf_append(&tar, eof_zeros, sizeof(eof_zeros));

    memset(&cap, 0, sizeof(cap));
    rc = wr_archive_unpack_tar(tar.data, tar.len, on_test_entry, &cap);
    ASSERT_EQ_INT(rc, WR_OK);
    ASSERT_EQ_INT(cap.count, 2);
    ASSERT_EQ_STR(cap.last_name, "99_1.txt");
    wr_buf_free(&tar);

    /* Variant D: large (> 32 KiB LZ dict wrap) encrypted multi-entry ZIPs.
     * Exercises streaming ZipCrypto + DEFLATE across multiple 32 KiB dictionary
     * wraps (both explicit sizes and bit-3 Data Descriptors) plus RLE expansion. */
    {
        const size_t n_rand = 70000u;
        uint8_t *big_rand = (uint8_t *)malloc(n_rand);
        ASSERT_TRUE(big_rand != NULL);
        uint32_t st = 0x13579BDFu;
        for (size_t i = 0; i < n_rand; ++i) {
            if ((i % 72u) == 0u) big_rand[i] = '\n';
            else {
                st = st * 1664525u + 1013904223u;
                big_rand[i] = (uint8_t)('a' + ((st >> 24) % 26u));
            }
        }

        const size_t n_rle = 98304u; /* 3x 32 KiB dictionary, compresses to < 512 B */
        uint8_t *big_rle = (uint8_t *)malloc(n_rle);
        ASSERT_TRUE(big_rle != NULL);
        for (size_t i = 0; i < n_rle; ++i) {
            big_rle[i] = (uint8_t)("0123456789ABCDEF"[i & 15u]);
        }

        const uint8_t *payloads[2] = { big_rand, big_rle };
        const size_t   lens[2]     = { n_rand,   n_rle   };
        const char    *tail_txt    = "tail-entry-ok";

        for (int p = 0; p < 2; ++p) {
            for (int use_dd = 0; use_dd <= 1; ++use_dd) {
                for (int enc = 0; enc <= 1; ++enc) {
                    const char *epwd = enc ? pwd : NULL;
                    wr_buf_t lzip;
                    wr_buf_init(&lzip, NULL, 256u * 1024u);
                    append_zip_entry(&lzip, "info.txt", (const uint8_t *)info, strlen(info),
                                     true, use_dd != 0, epwd);
                    append_zip_entry(&lzip, "ch27.xhtml", payloads[p], lens[p],
                                     true, use_dd != 0, epwd);
                    append_zip_entry(&lzip, "tail.txt", (const uint8_t *)tail_txt, strlen(tail_txt),
                                     true, use_dd != 0, epwd);

                    large_archive_cap_t lcap;
                    memset(&lcap, 0, sizeof(lcap));
                    wr_buf_init(&lcap.main_body, NULL, 256u * 1024u);

                    rc = wr_archive_unpack_zip(NULL, lzip.data, lzip.len,
                                               (const uint8_t *)epwd, epwd ? strlen(epwd) : 0u,
                                               on_large_test_entry, &lcap);
                    ASSERT_EQ_INT(rc, WR_OK);
                    ASSERT_EQ_INT(lcap.count, 3);
                    ASSERT_EQ_INT((int)lcap.main_body.len, (int)lens[p]);
                    ASSERT_TRUE(memcmp(lcap.main_body.data, payloads[p], lens[p]) == 0);
                    ASSERT_EQ_STR(lcap.tail_content, tail_txt);

                    if (enc) {
                        /* Wrong password on large encrypted ZIP -> WR_ERR_CRYPTO */
                        lcap.count = 0;
                        lcap.main_body.len = 0;
                        rc = wr_archive_unpack_zip(NULL, lzip.data, lzip.len,
                                                   (const uint8_t *)"bad_pwd", 7u,
                                                   on_large_test_entry, &lcap);
                        ASSERT_EQ_INT(rc, WR_ERR_CRYPTO);

                        /* Truncated large encrypted ZIP -> error (never infinite loop) */
                        lcap.count = 0;
                        lcap.main_body.len = 0;
                        rc = wr_archive_unpack_zip(NULL, lzip.data, lzip.len / 2u,
                                                   (const uint8_t *)epwd, strlen(epwd),
                                                   on_large_test_entry, &lcap);
                        ASSERT_TRUE(rc == WR_ERR_CRYPTO || rc == WR_ERR_ARCHIVE);
                    }

                    wr_buf_free(&lcap.main_body);
                    wr_buf_free(&lzip);
                }
            }
        }
        free(big_rand);
        free(big_rle);
    }
}

/* ============================================================================
 * 6. Full End-to-End Mock HAL Client Tests
 * ========================================================================== */

typedef struct {
    char keys[16][32];
    char vals[16][256];
    size_t kv_count;

    int poll_step;
    int syncbook_calls;
    int refresh_calls;
    int feature_calls;
    int config_calls;
    int read_calls;
    int64_t now_ms_override;
    char last_read_body[2048];
    int force_error_mode; /* 0=normal, 1=402, 2=499/-2063, 3=-2041, 4=-2013, 5=-2054 once, 6=succ:0 */
} mock_ctx_t;

static bool mock_kv_get(void *ctx, const char *k, char *buf, size_t cap) {
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    for (size_t i = 0; i < m->kv_count; ++i) {
        if (strcmp(m->keys[i], k) == 0) {
            snprintf(buf, cap, "%s", m->vals[i]);
            return true;
        }
    }
    return false;
}

static bool mock_kv_set(void *ctx, const char *k, const char *v) {
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    for (size_t i = 0; i < m->kv_count; ++i) {
        if (strcmp(m->keys[i], k) == 0) {
            snprintf(m->vals[i], sizeof(m->vals[i]), "%s", v);
            return true;
        }
    }
    if (m->kv_count >= 16) return false;
    snprintf(m->keys[m->kv_count], sizeof(m->keys[0]), "%s", k);
    snprintf(m->vals[m->kv_count], sizeof(m->vals[0]), "%s", v);
    m->kv_count++;
    return true;
}

static bool mock_kv_del(void *ctx, const char *k) {
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    for (size_t i = 0; i < m->kv_count; ++i) {
        if (strcmp(m->keys[i], k) == 0) {
            for (size_t j = i + 1; j < m->kv_count; ++j) {
                memcpy(m->keys[j - 1], m->keys[j], sizeof(m->keys[0]));
                memcpy(m->vals[j - 1], m->vals[j], sizeof(m->vals[0]));
            }
            m->kv_count--;
            return true;
        }
    }
    return true;
}

static int64_t mock_now_ms(void *ctx) {
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    return (m && m->now_ms_override > 0) ? m->now_ms_override : 1735000000123LL;
}

static void mock_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; ++i) out[i] = (uint8_t)(0xA0u + i);
}

static const char *find_req_header(const wr_http_req_t *req, const char *name) {
    for (size_t i = 0; i < req->header_count; ++i) {
        if (wr_strcasecmp(req->headers[i].name, name) == 0) return req->headers[i].value;
    }
    return NULL;
}

static wr_err_t mock_http(void *ctx,
                          const wr_http_req_t *req,
                          wr_http_on_header_cb on_header,
                          wr_http_on_body_cb on_body,
                          void *cb_ctx,
                          wr_http_resp_t *resp) {
    mock_ctx_t *m = (mock_ctx_t *)ctx;
    resp->status_code = 200;

    if (strstr(req->url, "/wxticket")) {
        const char *j = "{\"timeStamp\":\"1735000000\",\"signature\":\"sig_abc\",\"expires_in\":300}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "open.weixin.qq.com/connect/sdk/qrconnect")) {
        /* The service JSON-escapes slashes inside qrcodebase64. */
        const char *j = "{\"errcode\":0,\"uuid\":\"wx_uuid_99\",\"qrcode\":{\"qrcodebase64\":\"UE5HX1FS\\r\\n\\/\\/\\/\\/\"}}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "long.open.weixin.qq.com/connect/l/qrconnect")) {
        const char *j = NULL;
        if (m->poll_step == 0)      j = "{\"wx_errcode\":408,\"wx_code\":\"\"}";
        else if (m->poll_step == 1) j = "{\"wx_errcode\":404,\"wx_code\":\"\"}";
        else                        j = "{\"wx_errcode\":405,\"wx_code\":\"wx_auth_code_777\"}";
        m->poll_step++;
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/login")) {
        const char *av = find_req_header(req, "appver");
        const char *bv = find_req_header(req, "basever");
        if (!av || strcmp(av, "2.1.2.10245900") != 0 || !bv || strcmp(bv, "2.1.2.10245900") != 0) {
            return WR_ERR_HTTP;
        }
        wr_json_val_t login, field;
        char name[64];
        if (!wr_json_parse_root((const char *)req->body, req->body_len, &login) ||
            !wr_json_obj_get(&login, "deviceName", &field) ||
            !wr_json_get_str(&field, name, sizeof(name)) || strcmp(name, "eink") != 0) {
            return WR_ERR_JSON;
        }
        if (wr_json_obj_get(&login, "refreshToken", &field)) {
            m->refresh_calls++;
            const char *j = "{\"vid\":888001,\"accessToken\":\"tok_fresh_2\",\"refreshToken\":\"ref_2\"}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
        } else {
            const char *j = "{\"vid\":888001,\"accessToken\":\"tok_old_1\",\"refreshToken\":\"ref_1\",\"name\":\"EInkReader\"}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
        }
        return WR_OK;
    }
    if (strstr(req->url, "/shelf/sync?synckey=") && strstr(req->url, "onlyBookid=1")) {
        const char *av = find_req_header(req, "appver");
        const char *bv = find_req_header(req, "basever");
        if (!av || strcmp(av, "8.3.0.10164151") != 0 || !bv || strcmp(bv, "2.1.2.10245900") != 0) {
            return WR_ERR_HTTP;
        }
        const char *j = "{\"synckey\":101,\"bookCount\":2,\"bookIds\":[{\"bookId\":\"B001\",\"type\":0},{\"bookId\":\"B002\",\"type\":0},{\"bookId\":\"L001\",\"type\":1}]}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/book/getProgress?bookId=")) {
        const char *j = strstr(req->url, "B001") ?
            "{\"book\":{\"bookId\":\"B001\",\"chapterUid\":5,\"chapterIdx\":3,\"chapterOffset\":234,"
            "\"progress\":0,\"updateTime\":1700000001}}" :
            strstr(req->url, "EMPTY") ? "{\"book\":null}" :
            strstr(req->url, "MISMATCH") ? "{\"book\":{\"bookId\":\"X\",\"chapterUid\":2}}" :
            strstr(req->url, "BAD") ? "{\"book\":{\"chapterUid\":2,\"chapterOffset\":-5}}" : "{}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/feature?synckey=0")) {
        m->feature_calls++;
        const char *j = m->feature_calls > 1
            ? "{\"feature\":{\"guest_token\":\"fresh_tok_2\"}}"
            : "{\"feature\":{\"guest_token\":\"tok_from_feature\"}}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/config?token=1")) {
        m->config_calls++;
        const char *j = "{\"timestamp\":1735001234000,\"token\":\"cfg_tok\"}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/book/read")) {
        m->read_calls++;
        size_t n = req->body_len < sizeof(m->last_read_body) - 1 ? req->body_len : sizeof(m->last_read_body) - 1;
        if (req->body && n > 0) memcpy(m->last_read_body, req->body, n);
        m->last_read_body[n] = '\0';
        if (m->force_error_mode == 5 && m->read_calls == 1) {
            const char *j = "{\"errcode\":-2054,\"errmsg\":\"replay\"}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
            return WR_OK;
        }
        if (m->force_error_mode == 6) {
            const char *j = "{\"succ\":0}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
            return WR_OK;
        }
        const char *j = "{\"succ\":1}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/shelf/syncbook")) {
        const char *av = find_req_header(req, "appver");
        if (!av || strcmp(av, "2.1.2.10245900") != 0) {
            return WR_ERR_HTTP;
        }
        m->syncbook_calls++;
        const char *tok = find_req_header(req, "accessToken");
        if (tok && strcmp(tok, "tok_old_1") == 0) {
            /* Simulate expired accessToken to test auto-refresh + retry */
            resp->status_code = 401;
            const char *j = "{\"errcode\":-2012,\"errmsg\":\"accessToken expired\"}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
            return WR_OK;
        }
        const char *j =
            "{"
            "  \"books\":["
            "    {\"bookId\":\"B001\",\"title\":\"Three Body\",\"author\":\"Liu\",\"format\":\"epub\",\"version\":123,\"chapterSize\":30,\"soldout\":0},"
            "    {\"bookId\":\"B002\",\"title\":\"Notes\",\"author\":\"Han\",\"format\":\"txt\",\"version\":7,\"chapterSize\":5,\"soldout\":0}"
            "  ],"
            "  \"bookProgress\":["
            "    {\"bookId\":\"B001\",\"progress\":45,\"chapterUid\":12,\"chapterIdx\":11,\"chapterOffset\":200,\"updateTime\":1735000500}"
            "  ]"
            "}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/book/chapterInfos")) {
        if (m->force_error_mode == 3) {
            const char *j = "{\"errcode\":-2041,\"errmsg\":\"captcha\"}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
            return WR_OK;
        }
        if (m->force_error_mode == 4) {
            resp->status_code = 401;
            const char *j = "{\"errcode\":-2013,\"errmsg\":\"refresh expired\"}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
            return WR_OK;
        }
        const char *j =
            "{\"data\":[{\"bookId\":\"B001\",\"synckey\":555,\"updated\":["
            "  {\"chapterUid\":1,\"chapterIdx\":1,\"level\":1,\"wordCount\":2500,\"paid\":0,\"title\":\"Chapter 1\"},"
            "  {\"chapterUid\":2,\"chapterIdx\":2,\"level\":1,\"wordCount\":3200,\"paid\":1,\"title\":\"Chapter 2\"}"
            "]}]}";
        on_body((const uint8_t *)j, strlen(j), cb_ctx);
        return WR_OK;
    }
    if (strstr(req->url, "/book/chapterdownload")) {
        if (m->force_error_mode == 1) {
            resp->status_code = 402;
            const char *j = "{\"errcode\":-2020,\"errmsg\":\"need pay\"}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
            return WR_OK;
        }
        if (m->force_error_mode == 2) {
            resp->status_code = 499;
            const char *j = "{\"errcode\":-2063,\"errmsg\":\"version mismatch\",\"info\":{\"bookVersion\":\"987654\"}}";
            on_body((const uint8_t *)j, strlen(j), cb_ctx);
            return WR_OK;
        }
        if (strstr(req->url, "bookType=txt")) {
            wr_buf_t tar;
            wr_buf_init(&tar, NULL, 4096);
            append_tar_entry(&tar, "info.txt", (const uint8_t *)"info", 4);
            const char *txt = "\xEF\xBB\xBF""Hello TXT Reader";
            append_tar_entry(&tar, "B002_1.txt", (const uint8_t *)txt, strlen(txt));
            uint8_t z[1024] = {0};
            wr_buf_append(&tar, z, sizeof(z));
            on_body(tar.data, tar.len, cb_ctx);
            wr_buf_free(&tar);
            return WR_OK;
        }
        /* EPUB encrypted ZIP response */
        const char *vid = "888001";
        uint8_t kv[32];
        for (size_t i = 0; i < 32; ++i) kv[i] = (uint8_t)vid[i % strlen(vid)];
        const char *zpwd = "chapter_zip_key";
        uint8_t ct[64];
        size_t ct_len = wr_aes128_cbc_encrypt_pkcs7(kv, kv + 16,
                                                    (const uint8_t *)zpwd, strlen(zpwd),
                                                    ct, sizeof(ct));
        char b64[128];
        test_base64_encode(ct, ct_len, b64);
        if (on_header) on_header("EncryptKey", b64, cb_ctx);

        wr_buf_t zip;
        wr_buf_init(&zip, NULL, 8192);
        append_zip_entry(&zip, "info.txt", (const uint8_t *)"info", 4, false, false, zpwd);
        const char *xhtml = "<html><head><style>b{}</style></head><body><h1>Title</h1><p>Body&nbsp;Text</p></body></html>";
        append_zip_entry(&zip, "ch1.xhtml", (const uint8_t *)xhtml, strlen(xhtml), true, true, zpwd);
        on_body(zip.data, zip.len, cb_ctx);
        wr_buf_free(&zip);
        return WR_OK;
    }

    resp->status_code = 404;
    return WR_OK;
}

typedef struct {
    wr_shelf_id_t items[8];
    size_t count;
} shelf_ids_cap_t;

static bool cap_shelf_id(const wr_shelf_id_t *it, void *ctx) {
    shelf_ids_cap_t *c = (shelf_ids_cap_t *)ctx;
    if (c->count < 8) c->items[c->count++] = *it;
    return true;
}

typedef struct {
    wr_book_t books[8];
    size_t count;
} books_cap_t;

static bool cap_book(const wr_book_t *b, void *ctx) {
    books_cap_t *c = (books_cap_t *)ctx;
    if (c->count < 8) c->books[c->count++] = *b;
    return true;
}

typedef struct {
    wr_chapter_t chapters[8];
    size_t count;
} chapters_cap_t;

static bool cap_chapter(const wr_chapter_t *ch, void *ctx) {
    chapters_cap_t *c = (chapters_cap_t *)ctx;
    if (c->count < 8) c->chapters[c->count++] = *ch;
    return true;
}

static void test_e2e_mock_hal(void) {
    mock_ctx_t m;
    memset(&m, 0, sizeof(m));

    wr_hal_t hal;
    memset(&hal, 0, sizeof(hal));
    hal.ctx = &m;
    hal.http_request = mock_http;
    hal.kv_get = mock_kv_get;
    hal.kv_set = mock_kv_set;
    hal.kv_del = mock_kv_del;
    hal.now_ms = mock_now_ms;
    hal.random_bytes = mock_random;

    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(!wr_client_is_logged_in(c));
    ASSERT_TRUE(strncmp(wr_client_device_id(c), "eink", 4) == 0);

    /* 1. QR Login flow */
    wr_qr_session_t qr;
    ASSERT_EQ_INT(wr_auth_start_qr(c, &qr), WR_OK);
    ASSERT_EQ_STR(qr.uuid, "wx_uuid_99");
    ASSERT_EQ_INT(qr.qr_image_len, 9);
    ASSERT_TRUE(memcmp(qr.qr_image, "PNG_QR\xff\xff\xff", 9) == 0);

    wr_qr_status_t st = WR_QR_ERROR;
    char code[64] = {0};
    ASSERT_EQ_INT(wr_auth_poll_qr(c, &qr, &st, code, sizeof(code)), WR_OK);
    ASSERT_EQ_INT(st, WR_QR_WAITING);
    ASSERT_EQ_INT(wr_auth_poll_qr(c, &qr, &st, code, sizeof(code)), WR_OK);
    ASSERT_EQ_INT(st, WR_QR_SCANNED);
    ASSERT_EQ_INT(wr_auth_poll_qr(c, &qr, &st, code, sizeof(code)), WR_OK);
    ASSERT_EQ_INT(st, WR_QR_CONFIRMED);
    ASSERT_EQ_STR(code, "wx_auth_code_777");
    wr_qr_session_free(c, &qr);

    ASSERT_EQ_INT(wr_auth_login(c, code), WR_OK);
    ASSERT_TRUE(wr_client_is_logged_in(c));

    /* Verify session reload from KV on a fresh client instance */
    wr_client_destroy(c);
    c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(wr_client_is_logged_in(c));
    wr_session_t sess;
    wr_client_get_session(c, &sess);
    ASSERT_EQ_STR(sess.vid, "888001");
    ASSERT_EQ_STR(sess.user_name, "EInkReader");

    /* 2. Two-stage shelf sync + auto token refresh on 401/-2012 */
    shelf_ids_cap_t id_cap = {0};
    int64_t sk = 0;
    int32_t bcnt = 0;
    ASSERT_EQ_INT(wr_shelf_sync_ids(c, 0, cap_shelf_id, &id_cap, &sk, &bcnt), WR_OK);
    ASSERT_EQ_INT(sk, 101);
    ASSERT_EQ_INT(bcnt, 2);
    ASSERT_EQ_INT(id_cap.count, 3);
    ASSERT_EQ_INT(id_cap.items[0].type, 0);
    ASSERT_EQ_INT(id_cap.items[2].type, 1);

    const char *req_ids[2] = { id_cap.items[0].book_id, id_cap.items[1].book_id };
    books_cap_t bcap = {0};
    ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 2, cap_book, &bcap), WR_OK);
    ASSERT_EQ_INT(m.refresh_calls, 1);
    ASSERT_EQ_INT(m.syncbook_calls, 2);
    ASSERT_EQ_INT(bcap.count, 2);
    ASSERT_EQ_STR(bcap.books[0].title, "Three Body");
    ASSERT_EQ_INT(bcap.books[0].format, WR_FORMAT_EPUB);
    ASSERT_EQ_INT(bcap.books[0].progress_percent, 45);
    ASSERT_EQ_INT(bcap.books[0].progress_chapter_uid, 12);
    ASSERT_EQ_INT(bcap.books[1].format, WR_FORMAT_TXT);

    wr_progress_t progress = {0};
    ASSERT_EQ_INT(wr_book_get_progress(c, "B001", &progress), WR_OK);
    ASSERT_TRUE(progress.present && progress.chapter_uid == 5 && progress.chapter_idx == 3);
    ASSERT_TRUE(progress.chapter_offset == 234 && progress.updated == 1700000001 && !progress.percent);
    ASSERT_EQ_INT(wr_book_get_progress(c, "BAD", &progress), WR_ERR_JSON);
    ASSERT_EQ_INT(wr_book_get_progress(c, "MISMATCH", &progress), WR_ERR_JSON);
    ASSERT_EQ_INT(wr_book_get_progress(c, "MISSING", &progress), WR_ERR_JSON);
    ASSERT_EQ_INT(wr_book_get_progress(c, "x&y", &progress), WR_ERR_INVALID_ARG);
    ASSERT_TRUE(progress.present && progress.chapter_uid == 5);
    ASSERT_EQ_INT(wr_book_get_progress(c, "EMPTY", &progress), WR_OK);
    ASSERT_TRUE(!progress.present);

    /* 3. Chapters */
    chapters_cap_t ccap = {0};
    int64_t ch_sk = 0;
    ASSERT_EQ_INT(wr_book_get_chapters(c, "B001", 0, cap_chapter, &ccap, &ch_sk), WR_OK);
    ASSERT_EQ_INT(ch_sk, 555);
    ASSERT_EQ_INT(ccap.count, 2);
    ASSERT_EQ_STR(ccap.chapters[0].title, "Chapter 1");
    ASSERT_TRUE(!ccap.chapters[0].paid);
    ASSERT_TRUE(ccap.chapters[1].paid);

    /* 4. Encrypted EPUB chapter download -> cleaned plain text */
    wr_buf_t out;
    wr_buf_init(&out, NULL, 4096);
    wr_download_opts_t opts = { false, true, false };
    ASSERT_EQ_INT(wr_book_download_chapter(c, &bcap.books[0], 1, &opts, append_text_cb, &out), WR_OK);
    wr_buf_terminate(&out);
    ASSERT_EQ_STR((const char *)out.data, "Title\n\nBody Text");
    wr_buf_free(&out);

    /* 5. TXT chapter download -> USTAR + BOM stripped */
    wr_buf_init(&out, NULL, 4096);
    ASSERT_EQ_INT(wr_book_download_chapter(c, &bcap.books[1], 1, &opts, append_text_cb, &out), WR_OK);
    wr_buf_terminate(&out);
    ASSERT_EQ_STR((const char *)out.data, "Hello TXT Reader");
    wr_buf_free(&out);

    /* 6. Error mapping checks */
    wr_buf_init(&out, NULL, 4096);
    m.force_error_mode = 1; /* HTTP 402 */
    ASSERT_EQ_INT(wr_book_download_chapter(c, &bcap.books[0], 2, &opts, append_text_cb, &out), WR_ERR_NEED_PAY);

    m.force_error_mode = 2; /* HTTP 499 + -2063 */
    ASSERT_EQ_INT(wr_book_download_chapter(c, &bcap.books[0], 1, &opts, append_text_cb, &out), WR_ERR_BOOK_VERSION);
    wr_error_detail_t ed;
    wr_client_last_error(c, &ed);
    ASSERT_EQ_INT(ed.http_status, 499);
    ASSERT_EQ_INT(ed.server_errcode, -2063);
    ASSERT_EQ_INT(ed.new_book_version, 987654);

    m.force_error_mode = 3; /* -2041 captcha */
    ASSERT_EQ_INT(wr_book_get_chapters(c, "B001", 0, cap_chapter, &ccap, &ch_sk), WR_ERR_CAPTCHA_REQUIRED);

    m.force_error_mode = 4; /* -2013 refresh expired -> triggers local logout */
    ASSERT_EQ_INT(wr_book_get_chapters(c, "B001", 0, cap_chapter, &ccap, &ch_sk), WR_ERR_AUTH_EXPIRED);
    ASSERT_TRUE(!wr_client_is_logged_in(c));

    ASSERT_EQ_INT(wr_book_get_chapters(c, "B001", 0, NULL, NULL, NULL), WR_ERR_NOT_LOGGED_IN);
    wr_client_last_error(c, &ed);
    ASSERT_EQ_INT(ed.http_status, 0);
    ASSERT_EQ_INT(ed.server_errcode, 0);

    /* Exhaust mock KV and check that a failed save does not create a session. */
    m.kv_count = 16;
    memset(m.keys, 0, sizeof(m.keys));
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_ERR_STORAGE);
    ASSERT_TRUE(!wr_client_is_logged_in(c));
    wr_buf_free(&out);
    wr_client_destroy(c);
}

typedef struct {
    unsigned gets;
    bool valid_request;
    bool authenticated_tar;
    bool redirected_without_session;
} image_mock_t;

static const uint8_t sample_png[] = {
    137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,1,0,0,0,1,
    8,4,0,0,0,181,28,12,2,0,0,0,11,73,68,65,84,120,218,99,100,248,
    15,0,1,5,1,1,39,24,227,102,0,0,0,0,73,69,78,68,174,66,96,130
};

static wr_err_t image_http(void *ctx, const wr_http_req_t *req, wr_http_on_header_cb header,
                           wr_http_on_body_cb body, void *user, wr_http_resp_t *resp) {
    image_mock_t *m = ctx;
    m->gets++;
    if (!strcmp(req->url, "https://res.weread.qq.com/wrco/pack")) {
        bool token = false, vid = false;
        for (size_t i = 0; i < req->header_count; ++i) {
            const wr_http_header_t *h = &req->headers[i];
            if (!strcmp(h->name, "accessToken") && !strcmp(h->value, "private")) token = true;
            if (!strcmp(h->name, "vid") && !strcmp(h->value, "reader1")) vid = true;
        }
        m->authenticated_tar = req->no_redirect && token && vid;
        resp->status_code = 302;
        header("Location", "https://res.weread.qq.com/wrco/signed", user);
        return WR_OK;
    }
    if (!strcmp(req->url, "https://res.weread.qq.com/wrco/signed")) {
        m->redirected_without_session = req->no_redirect && !req->header_count;
        resp->status_code = 302;
        header("Location", "https://res.weread.qq.com@localhost/blocked", user);
        return WR_OK;
    }
    if (!strcmp(req->url, "https://res.weread.qq.com/wrepub/photo") && !req->header_count) {
        resp->status_code = 302;
        header("location", "https://wrco-40036.sh.gfp.tencent-cloud.com/fixture", user);
        return WR_OK;
    }
    m->valid_request = req->method == WR_HTTP_GET && req->no_redirect &&
                       !req->header_count && !req->body_len &&
                       (!strcmp(req->url, "https://static.reader.qq.com/cover/1") ||
                        !strcmp(req->url, "https://weread-1258476243.file.myqcloud.com/app/assets/bookcover/book_cover_default_imported_eink.png") ||
                        !strcmp(req->url, "https://wrco-40036.sh.gfp.tencent-cloud.com/fixture"));
    resp->status_code = 200;
    for (size_t i = 0; i < sizeof(sample_png); i++)
        if (!body(sample_png + i, 1, user)) return WR_ERR_ABORTED;
    return WR_OK;
}

static bool cancel_data(const uint8_t *data, size_t n, void *ctx) {
    (void)data; (void)n; (void)ctx;
    return false;
}

static bool image_result(const wr_image_ref_t *image, void *ctx) {
    if (image->source != WR_IMAGE_REMOTE) return false;
    strcpy(ctx, image->key);
    return true;
}

typedef struct {
    wr_element_type_t types[16];
    size_t count;
    size_t text_bytes;
    char note[64];
    bool stop;
} element_capture_t;

static bool record_element(const wr_element_t *e, void *ctx) {
    element_capture_t *capture = ctx;
    if (capture->count >= sizeof(capture->types) / sizeof(capture->types[0])) return false;
    capture->types[capture->count++] = e->type;
    if (e->type == WR_ELEMENT_TEXT) capture->text_bytes += e->length;
    if (e->type == WR_ELEMENT_FOOTNOTE) {
        snprintf(capture->note, sizeof(capture->note), "%s", e->note);
        if (capture->stop) return false;
    }
    return true;
}

static void test_element_stream(void) {
    image_mock_t mock = {0};
    wr_hal_t hal = {.ctx=&mock, .http_request=image_http, .now_ms=mock_now_ms, .random_bytes=mock_random};
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c);
    wr_book_t book = {.book_id="note"};
    wr_chapter_t chapter = {.chapter_uid=1};
    element_capture_t capture = {0};
    wr_reader_t reader = {.ctx=&capture};
    const char *doc = "<p>纸<img class='x qqreader-footnote' alt='A &amp; &#x6ce8; > B'/>上<br/>字</p>";
    wr_image_reader_t *r = wr_images_new(c, &book, &chapter, NULL, &reader);
    ASSERT_TRUE(r);
    wr_images_set_element_cb(r, record_element);
    for (size_t i = 0; doc[i]; ++i)
        ASSERT_TRUE(wr_images_document(r, "a.xhtml", (const uint8_t *)doc + i, 1));
    ASSERT_TRUE(wr_images_document(r, "a.xhtml", NULL, 0));
    const wr_element_type_t sequence[] = {
        WR_ELEMENT_PARAGRAPH_BEGIN, WR_ELEMENT_TEXT, WR_ELEMENT_FOOTNOTE,
        WR_ELEMENT_TEXT, WR_ELEMENT_LINE_BREAK, WR_ELEMENT_TEXT, WR_ELEMENT_PARAGRAPH_END
    };
    ASSERT_EQ_INT(capture.count, sizeof(sequence) / sizeof(sequence[0]));
    ASSERT_TRUE(!memcmp(capture.types, sequence, sizeof(sequence)));
    ASSERT_EQ_INT(capture.text_bytes, strlen("纸上字"));
    ASSERT_EQ_STR(capture.note, "A & 注 > B");
    ASSERT_TRUE(wr_images_finish(r));
    ASSERT_EQ_INT(mock.gets, 0);
    wr_images_free(r);

    capture = (element_capture_t){.stop = true};
    r = wr_images_new(c, &book, &chapter, NULL, &reader);
    ASSERT_TRUE(r);
    wr_images_set_element_cb(r, record_element);
    ASSERT_TRUE(!wr_images_document(r, "a.xhtml", (const uint8_t *)doc, strlen(doc)));
    ASSERT_EQ_INT(capture.count, 3);
    ASSERT_EQ_INT(capture.types[2], WR_ELEMENT_FOOTNOTE);
    wr_images_free(r);
    wr_client_destroy(c);
}

static void test_image_cache(void) {
    image_mock_t mock = {0};
    wr_hal_t hal = {.ctx=&mock, .http_request=image_http, .now_ms=mock_now_ms, .random_bytes=mock_random};
    wr_client_t *c = wr_client_create(&hal, NULL);
    char root[] = "./image-test-XXXXXX";
    ASSERT_TRUE(c && mkdtemp(root));
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);
    wr_session_t session = {.vid="reader1", .access_token="private"};
    wr_book_t book = {.book_id="book1", .cover="http://wfqqreader.3g.qq.com/cover/1"};
    char key[WR_IMAGE_KEY_LEN], path[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_book_cover(c, &book, key), WR_ERR_NOT_LOGGED_IN);
    ASSERT_EQ_INT(wr_client_set_session(c, &session), WR_OK);
    ASSERT_EQ_INT(wr_book_cover(c, &book, key), WR_OK);
    ASSERT_TRUE(mock.valid_request);
    ASSERT_EQ_INT(wr_book_cover(c, &book, key), WR_OK);
    ASSERT_EQ_INT(mock.gets, 1);
    wr_buf_t bytes;
    wr_buf_init(&bytes, NULL, 1024);
    ASSERT_EQ_INT(wr_image_read(c, key, cancel_data, NULL), WR_ERR_ABORTED);
    ASSERT_EQ_INT(wr_image_read(c, key, append_text_cb, &bytes), WR_OK);
    ASSERT_EQ_INT(bytes.len, sizeof(sample_png));
    ASSERT_TRUE(!memcmp(bytes.data, sample_png, bytes.len));
    wr_buf_free(&bytes);
    ASSERT_TRUE(wr_cache_path(c, key, "cover", path));
    ASSERT_TRUE(strstr(path, "/covers/") != NULL);
    ASSERT_TRUE(file_exists_reg(path));
    wr_chapter_t chapter = {.chapter_uid = 3, .tar="https://res.weread.qq.com/wrco/pack"};
    char inline_key[WR_IMAGE_KEY_LEN] = {0}, inline_path[WR_PATH_CAP];
    wr_reader_t reader = {.on_image = image_result, .ctx = inline_key};
    wr_image_reader_t *images = wr_images_new(c, &book, &chapter, NULL, &reader);
    ASSERT_TRUE(images);
    const char *doc = "<img src='https://res.weread.qq.com/wrepub/photo'/>";
    for (size_t i = 0; doc[i]; ++i)
        ASSERT_TRUE(wr_images_document(images, "doc.xhtml", (const uint8_t *)doc + i, 1));
    ASSERT_TRUE(wr_images_document(images, "doc.xhtml", NULL, 0));
    ASSERT_TRUE(wr_images_finish(images));
    ASSERT_TRUE(mock.authenticated_tar && mock.redirected_without_session && mock.valid_request);
    ASSERT_EQ_INT(mock.gets, 5);
    ASSERT_TRUE(wr_cache_path(c, inline_key, "img", inline_path));
    ASSERT_TRUE(strstr(inline_path, "/cache/img/") != NULL);
    ASSERT_EQ_INT(remove(inline_path), 0);
    wr_images_free(images);
    wr_book_t imported = {.book_id="CB_test1", .cover="https://weread-1258476243.file.myqcloud.com/app/assets/bookcover/book_cover_default_imported_eink.png"};
    char imported_key[WR_IMAGE_KEY_LEN], imported_path[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_book_cover(c, &imported, imported_key), WR_OK);
    ASSERT_TRUE(mock.valid_request);
    ASSERT_EQ_INT(mock.gets, 6);
    ASSERT_TRUE(wr_cache_path(c, imported_key, "cover", imported_path));
    ASSERT_EQ_INT(remove(imported_path), 0);
    strcpy(session.vid, "reader2");
    ASSERT_EQ_INT(wr_client_set_session(c, &session), WR_OK);
    ASSERT_EQ_INT(wr_image_read(c, key, cancel_data, NULL), WR_ERR_STORAGE);
    ASSERT_EQ_INT(wr_image_read(c, "../private", cancel_data, NULL), WR_ERR_INVALID_ARG);
    strcpy(book.cover, "https://static.reader.qq.com@localhost/1");
    ASSERT_EQ_INT(wr_book_cover(c, &book, key), WR_ERR_INVALID_ARG);
    ASSERT_EQ_INT(mock.gets, 6);
    char other[WR_PATH_CAP];
    ASSERT_TRUE(wr_cache_path(c, key, "cover", other));
    ASSERT_TRUE(strcmp(path, other));
    wr_client_destroy(c);
    ASSERT_EQ_INT(remove(path), 0);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

static bool no_picture(const wr_image_ref_t *image, void *ctx) {
    (void)image; (void)ctx;
    return false;
}

static bool no_note(const wr_element_t *e, void *ctx) {
    (void)ctx;
    return e->type != WR_ELEMENT_FOOTNOTE;
}

static bool collect_verified(int32_t uid, void *ctx) {
    unsigned *seen = ctx;
    if (!seen || uid < 0 || uid >= 32) return false;
    *seen |= 1u << uid;
    return true;
}

static void test_epub_file(void) {
    mock_ctx_t mock = {0};
    wr_hal_t hal = {.ctx=&mock, .http_request=mock_http, .now_ms=mock_now_ms, .random_bytes=mock_random};
    wr_client_t *c = wr_client_create(&hal, NULL);
    char root[] = "./epub-test-XXXXXX";
    ASSERT_TRUE(c && mkdtemp(root));
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);
    wr_session_t user = {.vid="reader", .access_token="test"};
    ASSERT_EQ_INT(wr_client_set_session(c, &user), WR_OK);
    wr_book_t b = {.format=WR_FORMAT_TXT, .book_id="B002", .version=1, .title="A & B"};
    wr_chapter_t ch = {.chapter_uid=7, .title="一 < 二 \"三\""};
    wr_epub_writer_t *w = NULL;
    ASSERT_EQ_INT(wr_epub_begin(c, &b, 2, &w), WR_OK);
    ASSERT_EQ_INT(wr_epub_add(w, &ch), WR_OK);
    ch.chapter_uid = 4;
    ASSERT_EQ_INT(wr_epub_add(w, &ch), WR_OK);
    ASSERT_EQ_INT(wr_epub_finish(w), WR_OK);
    unsigned seen = 0;
    ASSERT_EQ_INT(wr_offline_verify_archive(c, &b, -1, collect_verified, &seen), WR_OK);
    ASSERT_EQ_INT(seen, (1u << 4) | (1u << 7));
    ASSERT_EQ_INT(wr_offline_verify_archive(c, &b, -1, collect_verified, NULL), WR_ERR_ABORTED);
    chapters_cap_t list = {0};
    ASSERT_EQ_INT(wr_epub_catalog(c, &b, cap_chapter, &list), WR_OK);
    ASSERT_EQ_INT(list.count, 2);
    ASSERT_EQ_INT(list.chapters[0].chapter_uid, 7);
    ASSERT_EQ_INT(list.chapters[1].chapter_uid, 4);
    ASSERT_EQ_STR(list.chapters[0].title, ch.title);
    wr_buf_t text;
    wr_buf_init(&text, NULL, 256);
    wr_reader_t reader = {.on_text=append_text_cb, .on_image=no_picture, .ctx=&text};
    ASSERT_EQ_INT(wr_epub_read_chapter(c, &b, 4, &reader, no_note), WR_OK);
    ASSERT_TRUE(wr_buf_terminate(&text));
    ASSERT_EQ_STR((char *)text.data, "Hello TXT Reader");
    wr_buf_free(&text);
    ASSERT_EQ_INT(wr_epub_read_index(c, &b, cancel_data, NULL), WR_ERR_ABORTED);
    ASSERT_EQ_INT(wr_epub_read_image(c, &b, "../other.jpg", cancel_data, NULL), WR_ERR_INVALID_ARG);
    char path[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_epub_path(c, &b, path, sizeof(path)), WR_OK);
    ASSERT_TRUE(strstr(path, "/books/B002/v1/book.epub") != NULL);
    wr_book_t meta_check = {0};
    ASSERT_EQ_INT(wr_store_load_book_meta(c, "B002", &meta_check, NULL), WR_OK);
    ASSERT_EQ_STR(meta_check.title, "A & B");

    uint32_t size = 0, crc = 0, old_size, old_crc;
    char chapter_path[WR_PATH_CAP];
    ASSERT_EQ_INT(ep_path(c, &b, 4, chapter_path), WR_OK);
    ASSERT_TRUE(strstr(chapter_path, "/books/B002/v1/chapters/0/4t.wrc") != NULL);
    ASSERT_EQ_INT(wr_offline_save(c, &b, &ch), WR_OK);
    ASSERT_EQ_INT(wr_offline_stat(c, &b, 4, &old_size, &old_crc), WR_OK);
    ASSERT_TRUE(old_size > 0 && old_crc != 0);
    ASSERT_EQ_INT(wr_offline_stat(c, &b, -1, &size, &crc), WR_ERR_INVALID_ARG);
    ASSERT_EQ_INT(wr_offline_read_image(c, &b, 4, "../other.jpg", cancel_data, NULL), WR_ERR_INVALID_ARG);
    wr_buf_init(&text, NULL, 256);
    ASSERT_EQ_INT(wr_offline_read_chapter(c, &b, 4, &reader, no_note), WR_OK);
    ASSERT_TRUE(wr_buf_terminate(&text));
    ASSERT_EQ_STR((char *)text.data, "Hello TXT Reader");
    wr_buf_free(&text);
    mock.force_error_mode = 1;
    ASSERT_EQ_INT(wr_offline_save(c, &b, &ch), WR_ERR_NEED_PAY);
    ASSERT_EQ_INT(wr_offline_stat(c, &b, 4, &size, &crc), WR_OK);
    ASSERT_TRUE(old_size == size && old_crc == crc);
    mock.force_error_mode = 0;
    wr_client_logout_local(c);
    ASSERT_EQ_INT(wr_offline_stat(c, &b, 4, &size, &crc), WR_ERR_NOT_LOGGED_IN);
    wr_session_t other = {.vid="other", .access_token="test"};
    ASSERT_EQ_INT(wr_client_set_session(c, &other), WR_OK);
    ASSERT_EQ_INT(wr_offline_stat(c, &b, 4, &size, &crc), WR_ERR_STORAGE);
    char other_path[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_offline_path(c, &b, 4, other_path, sizeof(other_path)), WR_OK);
    ASSERT_TRUE(!file_exists_reg(other_path));
    ASSERT_EQ_INT(wr_client_set_session(c, &user), WR_OK);
    b.format = WR_FORMAT_EPUB;
    ASSERT_EQ_INT(wr_offline_save(c, &b, &ch), WR_ERR_CRYPTO);
    ASSERT_EQ_INT(wr_offline_stat(c, &b, 4, &size, &crc), WR_ERR_STORAGE);
    ASSERT_EQ_INT(remove(chapter_path), 0);
    ASSERT_EQ_INT(wr_epub_begin(c, &b, 1, &w), WR_OK);
    ASSERT_EQ_INT(wr_epub_add(w, &ch), WR_ERR_CRYPTO);
    wr_epub_abort(w);
    mock.force_error_mode = 1;
    ASSERT_EQ_INT(wr_epub_begin(c, &b, 1, &w), WR_OK);
    ASSERT_EQ_INT(wr_epub_add(w, &ch), WR_ERR_NEED_PAY);
    ASSERT_EQ_INT(wr_epub_finish(w), WR_ERR_NEED_PAY);
    wr_client_destroy(c);
    ASSERT_EQ_INT(remove(path), 0);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

static void test_keys_and_image_probe(void) {
    wr_book_t b = {.book_id = "demo", .version = 3, .format = WR_FORMAT_EPUB};
    char ekey[WR_IMAGE_KEY_LEN] = {0}, okey[WR_IMAGE_KEY_LEN] = {0};
    ASSERT_TRUE(wr_epub_key(&b, ekey));
    ASSERT_TRUE(wr_offline_key(&b, 12, okey));
    ASSERT_EQ_INT((int)strlen(ekey), WR_IMAGE_KEY_LEN - 1);
    ASSERT_EQ_INT((int)strlen(okey), WR_IMAGE_KEY_LEN - 1);
    ASSERT_TRUE(strcmp(ekey, okey) != 0);
    ASSERT_TRUE(!wr_offline_key(&b, -1, okey));
    ASSERT_TRUE(!wr_epub_key(NULL, ekey));

    const uint8_t png[24] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R',
                             0, 0, 0x01, 0x90, 0, 0, 0x00, 0xc8};
    const uint8_t jpg[17] = {0xff, 0xd8, 0xff, 0xe0, 0, 4, 0, 0, 0xff, 0xc0, 0, 7, 8, 0x01, 0x2c, 0x02, 0x58};
    int w = 0, h = 0;
    ASSERT_TRUE(wr_image_probe_size(png, sizeof(png), &w, &h));
    ASSERT_EQ_INT(w, 400);
    ASSERT_EQ_INT(h, 200);
    ASSERT_TRUE(wr_image_probe_size(jpg, sizeof(jpg), &w, &h));
    ASSERT_EQ_INT(w, 600);
    ASSERT_EQ_INT(h, 300);
    ASSERT_TRUE(!wr_image_probe_size(jpg, sizeof(jpg) - 1, &w, &h));
}

static void test_book_update_progress(void) {
    mock_ctx_t mock;
    memset(&mock, 0, sizeof(mock));
    wr_hal_t hal = {
        .ctx = &mock,
        .http_request = mock_http,
        .kv_get = mock_kv_get,
        .kv_set = mock_kv_set,
        .kv_del = mock_kv_del,
        .now_ms = mock_now_ms,
        .random_bytes = mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);

    wr_progress_update_t upd = {
        .book_version = 123,
        .chapter_uid = 12,
        .chapter_idx = 11,
        .chapter_offset = 456,
        .chapter_progress = 60,
        .progress = 48,
        .reading_time = 25,
        .summary = "Sample text",
        .timezone = "+08:00"
    };
    /* Not logged in */
    ASSERT_EQ_INT(wr_book_update_progress(c, "B001", &upd), WR_ERR_NOT_LOGGED_IN);

    wr_session_t sess = { .vid = "888001", .access_token = "tok_fresh_2", .refresh_token = "ref_2" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);

    /* Invalid args */
    ASSERT_EQ_INT(wr_book_update_progress(c, "../bad", &upd), WR_ERR_INVALID_ARG);
    upd.chapter_offset = -1;
    ASSERT_EQ_INT(wr_book_update_progress(c, "B001", &upd), WR_ERR_INVALID_ARG);
    upd.chapter_offset = 456;

    /* Normal upload: fetches guest_token once, posts /book/read with valid signature */
    ASSERT_EQ_INT(wr_book_update_progress(c, "B001", &upd), WR_OK);
    ASSERT_EQ_INT(mock.feature_calls, 1);
    ASSERT_EQ_INT(mock.config_calls, 0);
    ASSERT_EQ_INT(mock.read_calls, 1);

    wr_json_val_t root, v;
    ASSERT_TRUE(wr_json_parse_root(mock.last_read_body, strlen(mock.last_read_body), &root));
    int32_t iv = 0;
    int64_t ts = 0;
    char sig_got[80] = {0};
    ASSERT_TRUE(wr_json_obj_get(&root, "chapterUid", &v) && wr_json_get_i32(&v, &iv) && iv == 12);
    ASSERT_TRUE(wr_json_obj_get(&root, "chapterOffset", &v) && wr_json_get_i32(&v, &iv) && iv == 456);
    ASSERT_TRUE(wr_json_obj_get(&root, "progress", &v) && wr_json_get_i32(&v, &iv) && iv == 48);
    ASSERT_TRUE(wr_json_obj_get(&root, "currentProgress", &v) && wr_json_get_i32(&v, &iv) && iv == 48);
    ASSERT_TRUE(wr_json_obj_get(&root, "novalTime", &v) && wr_json_get_i32(&v, &iv) && iv == 0);
    ASSERT_TRUE(wr_json_obj_get(&root, "readingTime", &v) && wr_json_get_i32(&v, &iv) && iv == 25);
    ASSERT_TRUE(wr_json_obj_get(&root, "timestamp", &v) && wr_json_get_i64(&v, &ts) && ts == 1735000000LL);
    ASSERT_TRUE(wr_json_obj_get(&root, "random", &v) && wr_json_get_i32(&v, &iv));
    ASSERT_TRUE(wr_json_obj_get(&root, "signature", &v) && wr_json_get_str(&v, sig_got, sizeof(sig_got)) &&
                strlen(sig_got) == 64);

    /* Verify exact signature matches wr_weread_read_sig */
    const char *dev = wr_client_device_id(c);
    char rnd_s[16], ts_s[32], pay[384], sig_exp[65];
    snprintf(rnd_s, sizeof(rnd_s), "%d", (int)iv);
    snprintf(ts_s, sizeof(ts_s), "%lld", (long long)ts);
    snprintf(pay, sizeof(pay), "888001_%s_%s_B001_0_+08:00_25_0_1734998400_+08:00_25_0", dev, dev);
    const char *ks[4] = { "tok_from_feature", rnd_s, ts_s, pay };
    ASSERT_TRUE(wr_weread_read_sig(ks, 4, sig_exp));
    ASSERT_EQ_STR(sig_got, sig_exp);

    /* Second upload reuses cached guest_token (no extra /feature GET) */
    upd.progress = -1;
    ASSERT_EQ_INT(wr_book_update_progress(c, "B001", &upd), WR_OK);
    ASSERT_EQ_INT(mock.feature_calls, 1);
    ASSERT_TRUE(wr_json_parse_root(mock.last_read_body, strlen(mock.last_read_body), &root));
    ASSERT_TRUE(!wr_json_obj_get(&root, "progress", &v));

    /* Unsynced local clock falls back to GET /config?token=1 server timestamp */
    mock.now_ms_override = 1000LL;
    ASSERT_EQ_INT(wr_book_update_progress(c, "B001", &upd), WR_OK);
    ASSERT_EQ_INT(mock.config_calls, 1);
    ASSERT_TRUE(wr_json_parse_root(mock.last_read_body, strlen(mock.last_read_body), &root));
    ASSERT_TRUE(wr_json_obj_get(&root, "timestamp", &v) && wr_json_get_i64(&v, &ts) && ts == 1735001234LL);
    mock.now_ms_override = 0;

    /* -2054 triggers guest_token + server time refresh and retries once */
    mock.read_calls = 0;
    mock.force_error_mode = 5;
    ASSERT_EQ_INT(wr_book_update_progress(c, "B001", &upd), WR_OK);
    ASSERT_EQ_INT(mock.read_calls, 2);
    ASSERT_EQ_INT(mock.feature_calls, 2);

    /* succ == 0 returns WR_ERR_SERVER */
    mock.force_error_mode = 6;
    ASSERT_EQ_INT(wr_book_update_progress(c, "B001", &upd), WR_ERR_SERVER);

    /* Shelf syncbook also captures bookProgress[].updateTime into read_update_time */
    mock.force_error_mode = 0;
    books_cap_t bcap;
    memset(&bcap, 0, sizeof(bcap));
    const char *ids[2] = { "B001", "B002" };
    ASSERT_EQ_INT(wr_shelf_fetch_books(c, ids, 2, cap_book, &bcap), WR_OK);
    ASSERT_EQ_INT((int)bcap.count, 2);
    ASSERT_TRUE(bcap.books[0].read_update_time == 1735000500LL);

    wr_client_destroy(c);
}

typedef struct {
    int32_t uids[16];
    bool is_wrc[16];
    size_t count;
} uid_cap_t;

static bool cap_uid(int32_t uid, bool is_wrc, uint32_t bytes, void *ctx) {
    uid_cap_t *u = (uid_cap_t *)ctx;
    (void)bytes;
    if (u->count < 16) {
        u->uids[u->count] = uid;
        u->is_wrc[u->count] = is_wrc;
        u->count++;
    }
    return true;
}

static void test_store_v2(void) {
    /* 1. Safe book directory name rules */
    char dir[72];
    ASSERT_TRUE(wr_store_book_dir_name("31503072", dir, sizeof(dir)));
    ASSERT_EQ_STR(dir, "31503072");
    ASSERT_TRUE(wr_store_book_dir_name("CB_DBh38D3A-1", dir, sizeof(dir)));
    ASSERT_EQ_STR(dir, "CB_DBh38D3A-1");
    ASSERT_TRUE(wr_store_book_dir_name("../escape", dir, sizeof(dir)));
    ASSERT_TRUE(strncmp(dir, "h_", 2) == 0 && strlen(dir) == 34);
    ASSERT_TRUE(!wr_store_book_dir_name("", dir, sizeof(dir)));

    /* 2. Client setup */
    mock_ctx_t mock;
    memset(&mock, 0, sizeof(mock));
    wr_hal_t hal = {
        .ctx = &mock, .http_request = mock_http, .now_ms = mock_now_ms, .random_bytes = mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    char root[] = "./store-v2-XXXXXX";
    ASSERT_TRUE(c && mkdtemp(root));
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);
    wr_session_t sess = { .vid = "99001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);

    /* 3. Path builders (no mkdir side effect) */
    wr_book_t b1 = {
        .book_id = "31503072", .title = "三体 \"全集\"", .author = "刘慈欣",
        .cover = "https://static.reader.qq.com/cover/santi?sign=secret",
        .format = WR_FORMAT_EPUB, .version = 12, .chapter_size = 30,
        .progress_percent = 45, .progress_chapter_uid = 9, .progress_chapter_idx = 9,
        .progress_chapter_offset = 120, .read_update_time = 1735000900LL
    };
    wr_book_t b2 = {
        .book_id = "CB_novel01", .title = "长篇小说", .author = "佚名",
        .format = WR_FORMAT_TXT, .version = 0, .chapter_size = 600
    };
    char p[WR_PATH_CAP], acct[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_account_dir(c, acct, sizeof(acct)), WR_OK);
    ASSERT_EQ_INT(wr_store_chapter_path(c, &b1, 5, "wrc", p, sizeof(p)), WR_OK);
    ASSERT_TRUE(strstr(p, "/books/31503072/v12/chapters/0/5.wrc") != NULL);
    ASSERT_EQ_INT(wr_store_chapter_path(c, &b2, 520, "wrc", p, sizeof(p)), WR_OK);
    ASSERT_TRUE(strstr(p, "/books/CB_novel01/v0/chapters/2/520t.wrc") != NULL);
    ASSERT_EQ_INT(wr_store_chapter_path(c, &b2, 520, "wrt", p, sizeof(p)), WR_OK);
    ASSERT_TRUE(strstr(p, "/books/CB_novel01/v0/chapters/2/520.wrt") != NULL);
    ASSERT_EQ_INT(wr_store_progress_path(c, b1.book_id, b1.version, "wrp", p, sizeof(p)), WR_OK);
    ASSERT_TRUE(strstr(p, "/progress/31503072-v12.wrp") != NULL);
    /* Ensure account dir was NOT created by path builders */
    struct stat st;
    ASSERT_TRUE(stat(acct, &st) != 0);

    /* 4. Shelf & Catalog save/load + corruption fallback to .bak */
    wr_book_t books_in[2] = { b1, b2 };
    ASSERT_EQ_INT(wr_store_save_shelf(c, books_in, 2), WR_OK);
    /* Save twice so .bak exists */
    ASSERT_EQ_INT(wr_store_save_shelf(c, books_in, 2), WR_OK);

    books_cap_t bcap;
    memset(&bcap, 0, sizeof(bcap));
    ASSERT_EQ_INT(wr_store_load_shelf(c, cap_book, &bcap), WR_OK);
    ASSERT_EQ_INT(bcap.count, 2);
    ASSERT_EQ_STR(bcap.books[0].book_id, "31503072");
    ASSERT_EQ_STR(bcap.books[0].title, "三体 \"全集\"");
    ASSERT_TRUE(strlen(bcap.books[0].cover) == 32 && strstr(bcap.books[0].cover, "secret") == NULL);
    ASSERT_EQ_INT(bcap.books[0].read_update_time, 1735000900LL);

    /* Corrupt primary shelf.jsonl; verify .bak fallback delivers exact 2 books (no duplicates) */
    char shelf_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_shelf_path(c, shelf_p, sizeof(shelf_p)), WR_OK);
    FILE *sfp = fopen(shelf_p, "r+b");
    ASSERT_TRUE(sfp != NULL);
    ASSERT_EQ_INT(fseek(sfp, -6, SEEK_END), 0);
    fputs("0000", sfp);
    fclose(sfp);
    memset(&bcap, 0, sizeof(bcap));
    ASSERT_EQ_INT(wr_store_load_shelf(c, cap_book, &bcap), WR_OK);
    ASSERT_EQ_INT(bcap.count, 2);

    /* Catalog save/load + auto meta.json */
    wr_chapter_t chs[2] = {
        { .chapter_uid = 1, .chapter_idx = 1, .level = 1, .paid = false, .title = "序章" },
        { .chapter_uid = 520, .chapter_idx = 2, .level = 2, .paid = true, .title = "第520章" }
    };
    ASSERT_EQ_INT(wr_store_save_catalog(c, &b2, chs, 2), WR_OK);
    chapters_cap_t ccap;
    memset(&ccap, 0, sizeof(ccap));
    ASSERT_EQ_INT(wr_store_load_catalog(c, &b2, cap_chapter, &ccap), WR_OK);
    ASSERT_EQ_INT(ccap.count, 2);
    ASSERT_EQ_STR(ccap.chapters[1].title, "第520章");
    ASSERT_TRUE(ccap.chapters[1].paid);

    wr_book_t meta_out = {0};
    char ckey[WR_IMAGE_KEY_LEN] = {0};
    ASSERT_EQ_INT(wr_store_load_book_meta(c, b2.book_id, &meta_out, ckey), WR_OK);
    ASSERT_EQ_STR(meta_out.title, "长篇小说");
    ASSERT_EQ_INT(meta_out.format, WR_FORMAT_TXT);

    /* 5. Scan book across multiple buckets + dedup .wrt.bak + delete cache preserving progress & toc */
    char ch0[WR_PATH_CAP], ch1[WR_PATH_CAP], ch1_bak[WR_PATH_CAP], ch2[WR_PATH_CAP], ep_p[WR_PATH_CAP], prog_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_chapter_path(c, &b2, 1, "wrc", ch0, sizeof(ch0)), WR_OK);
    ASSERT_EQ_INT(wr_store_chapter_path(c, &b2, 520, "wrt", ch1, sizeof(ch1)), WR_OK);
    snprintf(ch1_bak, sizeof(ch1_bak), "%s.bak", ch1);
    ASSERT_EQ_INT(wr_store_chapter_path(c, &b2, 521, "wrt", ch2, sizeof(ch2)), WR_OK);
    strcat(ch2, ".bak");
    ASSERT_EQ_INT(wr_epub_path(c, &b2, ep_p, sizeof(ep_p)), WR_OK);
    ASSERT_EQ_INT(wr_store_progress_path(c, b2.book_id, b2.version, "wrp", prog_p, sizeof(prog_p)), WR_OK);
    write_stub_file(ch0, "wrc-bytes");
    write_stub_file(ch1, "wrt-bytes");
    write_stub_file(ch1_bak, "wrt-bak-dup");
    write_stub_file(ch2, "wrt-bak-only");
    write_stub_file(ep_p, "epub-bytes");
    write_stub_file(prog_p, "WRP3-keep");

    wr_store_book_stats_t stats;
    uid_cap_t ucap;
    memset(&ucap, 0, sizeof(ucap));
    ASSERT_EQ_INT(wr_store_scan_book(c, &b2, &stats, cap_uid, &ucap), WR_OK);
    ASSERT_TRUE(stats.epub_ready);
    ASSERT_EQ_INT(stats.wrc_count, 1);
    ASSERT_EQ_INT(stats.wrt_count, 2); /* 520.wrt (deduped from .bak) + 521.wrt.bak */
    ASSERT_EQ_INT(ucap.count, 3);
    write_stub_file(ch0, "");
    memset(&ucap, 0, sizeof(ucap));
    ASSERT_EQ_INT(wr_store_scan_book(c, &b2, &stats, cap_uid, &ucap), WR_OK);
    ASSERT_EQ_INT(ucap.count, 3); /* a zero-byte file still needs a health check */
    write_stub_file(ch0, "wrc-bytes");

    /* List books discovers meta.json */
    memset(&bcap, 0, sizeof(bcap));
    ASSERT_EQ_INT(wr_store_list_books(c, cap_book, &bcap), WR_OK);
    ASSERT_EQ_INT(bcap.count, 1);
    ASSERT_EQ_STR(bcap.books[0].book_id, "CB_novel01");

    /* Delete book cache removes epub & chapters, preserves progress, toc.jsonl, meta.json */
    ASSERT_EQ_INT(wr_store_delete_book_cache(c, &b2), WR_OK);
    ASSERT_TRUE(!file_exists_reg(ep_p));
    ASSERT_TRUE(!file_exists_reg(ch0));
    ASSERT_TRUE(!file_exists_reg(ch1));
    ASSERT_TRUE(file_exists_reg(prog_p));
    char toc_p[WR_PATH_CAP], meta_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_toc_path(c, &b2, toc_p, sizeof(toc_p)), WR_OK);
    ASSERT_EQ_INT(wr_store_book_meta_path(c, b2.book_id, meta_p, sizeof(meta_p)), WR_OK);
    ASSERT_TRUE(file_exists_reg(toc_p));
    ASSERT_TRUE(file_exists_reg(meta_p));

    /* 6. Option B migration: fresh account with legacy flat files */
    wr_session_t sess2 = { .vid = "legacy_user", .access_token = "tok2" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess2), WR_OK);
    ASSERT_EQ_INT(wr_store_account_dir(c, acct, sizeof(acct)), WR_OK);
    ASSERT_EQ_INT(wr_store_save_shelf(c, books_in, 2), WR_OK);

    char bkey[WR_IMAGE_KEY_LEN], idver[96];
    snprintf(idver, sizeof(idver), "%s|%ld", b1.book_id, (long)b1.version);
    wr_cache_key(idver, bkey);

    char old_wrp[WR_PATH_CAP], old_wrq[WR_PATH_CAP], old_toc[WR_PATH_CAP];
    char old_wrc[WR_PATH_CAP], old_cov[WR_PATH_CAP], old_img[WR_PATH_CAP];
    snprintf(old_wrp, sizeof(old_wrp), "%s/pos-%s.wrp", acct, bkey);
    snprintf(old_wrq, sizeof(old_wrq), "%s/pos-%s.wrq", acct, bkey);
    snprintf(old_toc, sizeof(old_toc), "%s/toc-%s.jsonl", acct, bkey);
    snprintf(old_wrc, sizeof(old_wrc), "%s/0123456789abcdef0123456789abcdef.wrc", acct);
    snprintf(old_cov, sizeof(old_cov), "%s/cov-0123456789abcdef0123456789abcdef.a2l8", acct);
    snprintf(old_img, sizeof(old_img), "%s/0123456789abcdef0123456789abcdef.img", acct);
    write_stub_file(old_wrp, "WRP3-data");
    write_stub_file(old_wrq, "WRQ1-data");
    write_stub_file(old_toc, "TOC-data");
    write_stub_file(old_wrc, "OLD-WRC");
    write_stub_file(old_cov, "OLD-COV");
    write_stub_file(old_img, "OLD-IMG");

    ASSERT_EQ_INT(wr_store_migrate_v2(c), WR_OK);

    /* Verify preserved & migrated files */
    char marker[WR_PATH_CAP], new_wrp[WR_PATH_CAP], new_wrq[WR_PATH_CAP], new_toc[WR_PATH_CAP], new_meta[WR_PATH_CAP];
    snprintf(marker, sizeof(marker), "%s/.layout_v2", acct);
    ASSERT_TRUE(file_exists_reg(marker));
    ASSERT_EQ_INT(wr_store_shelf_path(c, shelf_p, sizeof(shelf_p)), WR_OK);
    ASSERT_TRUE(file_exists_reg(shelf_p));
    ASSERT_EQ_INT(wr_store_progress_path(c, b1.book_id, b1.version, "wrp", new_wrp, sizeof(new_wrp)), WR_OK);
    ASSERT_EQ_INT(wr_store_progress_path(c, b1.book_id, b1.version, "wrq", new_wrq, sizeof(new_wrq)), WR_OK);
    ASSERT_EQ_INT(wr_store_toc_path(c, &b1, new_toc, sizeof(new_toc)), WR_OK);
    ASSERT_EQ_INT(wr_store_book_meta_path(c, b1.book_id, new_meta, sizeof(new_meta)), WR_OK);
    ASSERT_TRUE(file_exists_reg(new_wrp));
    ASSERT_TRUE(file_exists_reg(new_wrq));
    ASSERT_TRUE(file_exists_reg(new_toc));
    ASSERT_TRUE(file_exists_reg(new_meta));
    /* Verify legacy flat caches purged */
    ASSERT_TRUE(!file_exists_reg(old_wrp));
    ASSERT_TRUE(!file_exists_reg(old_wrq));
    ASSERT_TRUE(!file_exists_reg(old_toc));
    ASSERT_TRUE(!file_exists_reg(old_wrc));
    ASSERT_TRUE(!file_exists_reg(old_cov));
    ASSERT_TRUE(!file_exists_reg(old_img));
    /* Second migration call is an idempotent no-op */
    ASSERT_EQ_INT(wr_store_migrate_v2(c), WR_OK);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

static void test_v2_migration_recovery(void) {
    mock_ctx_t mock = {0};
    wr_hal_t hal = {.ctx=&mock, .http_request=mock_http, .now_ms=mock_now_ms, .random_bytes=mock_random};
    wr_client_t *c = wr_client_create(&hal, NULL);
    char root[] = "./migration-test-XXXXXX";
    ASSERT_TRUE(c && mkdtemp(root));
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);
    wr_book_t book = {.book_id="demo", .version=1, .title="demo", .format=WR_FORMAT_TXT};
    for (int i = 0; i < 6; ++i) {
        wr_session_t session = {.access_token="mock"};
        snprintf(session.vid, sizeof(session.vid), "mock_%d", i);
        ASSERT_EQ_INT(wr_client_set_session(c, &session), WR_OK);
        char dir[WR_PATH_CAP], shelf[WR_PATH_CAP], marker[WR_PATH_CAP], path[WR_PATH_CAP];
        char key[WR_IMAGE_KEY_LEN], p[WR_PATH_CAP], q[WR_PATH_CAP], vp[WR_PATH_CAP], vq[WR_PATH_CAP];
        ASSERT_EQ_INT(wr_store_account_dir(c, dir, sizeof(dir)), WR_OK);
        ASSERT_EQ_INT(wr_store_ensure_dir(dir), WR_OK);
        ASSERT_EQ_INT(wr_store_shelf_path(c, shelf, sizeof(shelf)), WR_OK);
        if (i == 0) write_stub_file(shelf, "{");
        else if (i != 1) ASSERT_EQ_INT(wr_store_save_shelf(c, &book, 1), WR_OK);
        int version = i == 2 ? 2 : 1;
        wr_cache_key(i == 2 ? "demo|2" : "demo|1", key);
        snprintf(p, sizeof(p), "%s/pos-%s.wrp", dir, key);
        snprintf(q, sizeof(q), "%s/pos-%s.wrq.bak", dir, key);
        snprintf(marker, sizeof(marker), "%s/.layout_v2", dir);
        ASSERT_EQ_INT(wr_store_progress_path(c, "demo", version, "wrp", vp, sizeof(vp)), WR_OK);
        ASSERT_EQ_INT(wr_store_progress_path(c, "demo", version, "wrq.bak", vq, sizeof(vq)), WR_OK);
        if (i == 5) {
            ASSERT_EQ_INT(wr_store_migrate_v2(c), WR_OK);
            ASSERT_TRUE(file_exists_reg(marker));
            continue;
        }
        write_stub_file(p, "WRP3-local");
        write_stub_file(q, "WRQ1-pending");
        snprintf(path, sizeof(path), "%s/progress", dir);
        if (i == 3) write_stub_file(path, "not a directory");
        if (i == 4) {
            ASSERT_EQ_INT(wr_store_ensure_dir(path), WR_OK);
            write_stub_file(vp, "different");
        }
        ASSERT_TRUE(wr_store_migrate_v2(c) != WR_OK);
        ASSERT_TRUE(!file_exists_reg(marker) && file_exists_reg(p) && file_exists_reg(q));
        if (i == 3) ASSERT_EQ_INT(remove(path), 0);
        if (i == 4) ASSERT_EQ_INT(remove(vp), 0);
        wr_book_t restored = book;
        restored.version = version;
        ASSERT_EQ_INT(wr_store_save_shelf(c, &restored, 1), WR_OK);
        snprintf(path, sizeof(path), "%s/unknown.keep", dir);
        write_stub_file(path, "untouched");
        ASSERT_EQ_INT(wr_store_migrate_v2(c), WR_OK);
        ASSERT_TRUE(file_exists_reg(marker) && file_exists_reg(vp) && file_exists_reg(vq));
        ASSERT_TRUE(file_exists_reg(path));
    }
    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

static bool test_wrz_element_cb(const wr_element_t *e, void *ctx) {
    (void)e; (void)ctx;
    return true;
}

static bool test_wrz_image_cb(const wr_image_ref_t *ref, void *ctx) {
    (void)ref; (void)ctx;
    return true;
}

static void test_raw_chapter_wrz(void) {
    char root[128];
    snprintf(root, sizeof(root), "/tmp/wr_wrz_%d", (int)getpid());
    rm_rf(root);
    ASSERT_EQ_INT(mkdir(root, 0700), 0);

    mock_ctx_t m;
    memset(&m, 0, sizeof(m));
    wr_hal_t hal = {
        .ctx = &m,
        .http_request = mock_http,
        .now_ms = mock_now_ms,
        .random_bytes = mock_random,
        .kv_get = mock_kv_get,
        .kv_set = mock_kv_set,
        .kv_del = mock_kv_del,
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "888001", .access_token = "tok_new" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    /* 1. Encrypted EPUB book: save .wrz online, then unpack to .wrc and read text offline */
    wr_book_t epub_book = { .book_id = "B001", .title = "Encrypted Book", .version = 5, .format = WR_FORMAT_EPUB };
    wr_chapter_t ch1 = { .chapter_uid = 1, .chapter_idx = 1, .title = "Chapter 1" };
    /* wr_offline_save still refuses encrypted books */
    ASSERT_EQ_INT(wr_offline_save(c, &epub_book, &ch1), WR_ERR_CRYPTO);
    /* wr_raw_chapter_save accepts encrypted books and writes valid WRZ1 */
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &epub_book, &ch1), WR_OK);

    uint32_t bytes = 0, crc = 0;
    ASSERT_EQ_INT(wr_raw_chapter_stat(c, &epub_book, 1, &bytes, &crc), WR_OK);
    ASSERT_TRUE(bytes > 20 && crc != 0);

    /* Scan book sees 1 wrz chapter */
    wr_store_book_stats_t stats = {0};
    ASSERT_EQ_INT(wr_store_scan_book(c, &epub_book, &stats, NULL, NULL), WR_OK);
    ASSERT_EQ_INT(stats.wrz_count, 1);
    ASSERT_EQ_INT(stats.wrc_count, 0);

    /* Go offline (force HTTP error) and unpack .wrz -> .wrc */
    m.force_error_mode = 1;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_wrc(c, &epub_book, 1), WR_OK);

    /* Read unpacked .wrc offline */
    wr_buf_t out;
    wr_buf_init(&out, NULL, 4096);
    int headings = 0;
    wr_reader_t rdr = { .on_text = append_text_cb, .on_image = test_wrz_image_cb, .ctx = &out };
    ASSERT_EQ_INT(wr_offline_read_chapter(c, &epub_book, 1, &rdr, test_wrz_element_cb), WR_OK);
    wr_buf_terminate(&out);
    ASSERT_TRUE(strstr((const char *)out.data, "Title") != NULL);
    ASSERT_TRUE(strstr((const char *)out.data, "Body Text") != NULL);
    wr_buf_free(&out);

    /* Read plain text directly from .wrz offline */
    wr_buf_init(&out, NULL, 4096);
    ASSERT_EQ_INT(wr_raw_chapter_read_text(c, &epub_book, 1, append_text_cb, &out), WR_OK);
    wr_buf_terminate(&out);
    ASSERT_EQ_STR((const char *)out.data, "Title\n\nBody Text");
    wr_buf_free(&out);

    /* 2. TXT book: save .wrz online, unpack to t.wrc offline */
    m.force_error_mode = 0;
    wr_book_t txt_book = { .book_id = "B002", .title = "TXT Book", .version = 2, .format = WR_FORMAT_TXT };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &txt_book, &ch1), WR_OK);
    m.force_error_mode = 1;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_wrc(c, &txt_book, 1), WR_OK);
    wr_buf_init(&out, NULL, 4096);
    ASSERT_EQ_INT(wr_raw_chapter_read_text(c, &txt_book, 1, append_text_cb, &out), WR_OK);
    wr_buf_terminate(&out);
    ASSERT_EQ_STR((const char *)out.data, "Hello TXT Reader");
    wr_buf_free(&out);

    ASSERT_EQ_INT(wr_offline_verify_archive(c, &txt_book, 1, NULL, NULL), WR_OK);
    char cache_path[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_offline_path(c, &txt_book, 1, cache_path, sizeof(cache_path)), WR_OK);
    write_stub_file(cache_path, "damaged");
    ASSERT_EQ_INT(wr_offline_verify_archive(c, &txt_book, 1, NULL, NULL), WR_ERR_ARCHIVE);

    /* 3. Corrupted .wrz fails CRC verification */
    char wrz_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_raw_chapter_path(c, &epub_book, 1, wrz_p, sizeof(wrz_p)), WR_OK);
    /* A valid checksum cannot turn the wrong format or flags into a match. */
    uint8_t *raw = malloc(bytes);
    FILE *src = fopen(wrz_p, "rb");
    ASSERT_TRUE(src && raw && bytes > 20 && fread(raw, 1, bytes, src) == bytes);
    fclose(src);
    for (int field = 8; field <= 9; ++field) {
        uint8_t old = raw[field];
        raw[field] = field == 8 ? WR_FORMAT_TXT : 0;
        uint32_t sum = wr_crc32(0, raw, bytes - 4);
        FILE *dst = fopen(wrz_p, "wb");
        ASSERT_TRUE(dst && fwrite(raw, 1, bytes - 4, dst) == bytes - 4);
        for (int i = 0; i < 4; ++i) ASSERT_TRUE(fputc((sum >> (8 * i)) & 255, dst) != EOF);
        fclose(dst);
        uint32_t invalid_size = 0, invalid_crc = 0;
        ASSERT_EQ_INT(wr_raw_chapter_stat(c, &epub_book, 1, &invalid_size, &invalid_crc), WR_ERR_ARCHIVE);
        ASSERT_EQ_INT(wr_raw_chapter_unpack_to_wrc(c, &epub_book, 1), WR_ERR_ARCHIVE);
        raw[field] = old;
    }
    FILE *restore = fopen(wrz_p, "wb");
    ASSERT_TRUE(restore && fwrite(raw, 1, bytes, restore) == bytes);
    fclose(restore);
    free(raw);
    FILE *fp = fopen(wrz_p, "r+b");
    ASSERT_TRUE(fp != NULL);
    ASSERT_EQ_INT(fseek(fp, 20, SEEK_SET), 0);
    int bch = fgetc(fp);
    ASSERT_TRUE(bch != EOF);
    ASSERT_EQ_INT(fseek(fp, 20, SEEK_SET), 0);
    ASSERT_TRUE(fputc(bch ^ 0xFF, fp) != EOF);
    fclose(fp);
    ASSERT_EQ_INT(wr_raw_chapter_stat(c, &epub_book, 1, &bytes, &crc), WR_ERR_ARCHIVE);
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_wrc(c, &epub_book, 1), WR_ERR_ARCHIVE);

    (void)headings;
    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 15. Plan B Round-2 P0-2: wr_shelf_fetch_books Protocol Success vs Completeness
 * ========================================================================== */

typedef struct {
    const char *response_json;
    int         http_status;
} shelf_fetch_mock_t;

static wr_err_t shelf_fetch_mock_http(void *ctx,
                                      const wr_http_req_t *req,
                                      wr_http_on_header_cb on_header,
                                      wr_http_on_body_cb on_body,
                                      void *cb_ctx,
                                      wr_http_resp_t *resp) {
    (void)on_header;
    shelf_fetch_mock_t *m = (shelf_fetch_mock_t *)ctx;
    resp->status_code = (m->http_status > 0) ? m->http_status : 200;
    if (strstr(req->url, "/shelf/syncbook") != NULL && m->response_json != NULL) {
        on_body((const uint8_t *)m->response_json, strlen(m->response_json), cb_ctx);
        return WR_OK;
    }
    resp->status_code = 404;
    return WR_OK;
}

typedef struct {
    const char *const *req_ids;
    size_t             req_count;
    bool               seen[8];
    size_t             callback_calls;
    size_t             matched_unique;
    size_t             duplicate_hits;
    size_t             unexpected_ids;
    size_t             abort_after; /* 0 = never abort */
} shelf_completeness_ctx_t;

static bool on_shelf_completeness_book(const wr_book_t *b, void *ctx) {
    shelf_completeness_ctx_t *sc = (shelf_completeness_ctx_t *)ctx;
    sc->callback_calls++;
    bool found = false;
    for (size_t i = 0u; i < sc->req_count; ++i) {
        if (strcmp(b->book_id, sc->req_ids[i]) == 0) {
            found = true;
            if (sc->seen[i]) {
                sc->duplicate_hits++;
            } else {
                sc->seen[i] = true;
                sc->matched_unique++;
            }
            break;
        }
    }
    if (!found) {
        sc->unexpected_ids++;
    }
    if (sc->abort_after > 0u && sc->callback_calls >= sc->abort_after) {
        return false;
    }
    return true;
}

static bool shelf_batch_is_complete(const shelf_completeness_ctx_t *sc) {
    return sc->matched_unique == sc->req_count;
}

static void test_p0_2_shelf_fetch_completeness(void) {
    shelf_fetch_mock_t m = { .response_json = NULL, .http_status = 200 };
    wr_hal_t hal;
    memset(&hal, 0, sizeof(hal));
    hal.ctx          = &m;
    hal.http_request = shelf_fetch_mock_http;
    hal.now_ms       = mock_now_ms;
    hal.random_bytes = mock_random;

    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "888001", .access_token = "tok_ok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);

    const char *req_ids[4] = { "B101", "B102", "B103", "B104" };

    /* 1. HTTP 200 {"books":[]} -> protocol WR_OK, 0 callbacks, caller detects incomplete */
    {
        m.response_json = "{\"books\":[]}";
        shelf_completeness_ctx_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.req_ids   = req_ids;
        sc.req_count = 4u;
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc), WR_OK);
        ASSERT_EQ_INT(sc.callback_calls, 0);
        ASSERT_EQ_INT(sc.matched_unique, 0);
        ASSERT_TRUE(!shelf_batch_is_complete(&sc));
    }

    /* 2. Missing 1 of 4 requested IDs -> WR_OK, 3 callbacks, caller detects incomplete */
    {
        m.response_json =
            "{\"books\":["
            "{\"bookId\":\"B101\",\"title\":\"T1\"},"
            "{\"bookId\":\"B102\",\"title\":\"T2\"},"
            "{\"bookId\":\"B104\",\"title\":\"T4\"}"
            "]}";
        shelf_completeness_ctx_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.req_ids   = req_ids;
        sc.req_count = 4u;
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc), WR_OK);
        ASSERT_EQ_INT(sc.callback_calls, 3);
        ASSERT_EQ_INT(sc.matched_unique, 3);
        ASSERT_TRUE(!sc.seen[2]);
        ASSERT_TRUE(!shelf_batch_is_complete(&sc));
    }

    /* 3. Duplicate substituting for missing ID (count==4, B101 twice, B104 missing) */
    {
        m.response_json =
            "{\"books\":["
            "{\"bookId\":\"B101\",\"title\":\"T1\"},"
            "{\"bookId\":\"B101\",\"title\":\"T1-dup\"},"
            "{\"bookId\":\"B102\",\"title\":\"T2\"},"
            "{\"bookId\":\"B103\",\"title\":\"T3\"}"
            "]}";
        shelf_completeness_ctx_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.req_ids   = req_ids;
        sc.req_count = 4u;
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc), WR_OK);
        ASSERT_EQ_INT(sc.callback_calls, 4);
        ASSERT_EQ_INT(sc.matched_unique, 3);
        ASSERT_EQ_INT(sc.duplicate_hits, 1);
        ASSERT_TRUE(!sc.seen[3]);
        ASSERT_TRUE(!shelf_batch_is_complete(&sc));
    }

    /* 4. Equal-count 4 wrong IDs (count==4, 0 requested IDs matched) */
    {
        m.response_json =
            "{\"books\":["
            "{\"bookId\":\"X901\",\"title\":\"W1\"},"
            "{\"bookId\":\"X902\",\"title\":\"W2\"},"
            "{\"bookId\":\"X903\",\"title\":\"W3\"},"
            "{\"bookId\":\"X904\",\"title\":\"W4\"}"
            "]}";
        shelf_completeness_ctx_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.req_ids   = req_ids;
        sc.req_count = 4u;
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc), WR_OK);
        ASSERT_EQ_INT(sc.callback_calls, 4);
        ASSERT_EQ_INT(sc.matched_unique, 0);
        ASSERT_EQ_INT(sc.unexpected_ids, 4);
        ASSERT_TRUE(!shelf_batch_is_complete(&sc));
    }

    /* 5. Complete out-of-order response passes ID-set completeness verification */
    {
        m.response_json =
            "{\"books\":["
            "{\"bookId\":\"B104\",\"title\":\"T4\"},"
            "{\"bookId\":\"B102\",\"title\":\"T2\"},"
            "{\"bookId\":\"B101\",\"title\":\"T1\"},"
            "{\"bookId\":\"B103\",\"title\":\"T3\"}"
            "]}";
        shelf_completeness_ctx_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.req_ids   = req_ids;
        sc.req_count = 4u;
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc), WR_OK);
        ASSERT_EQ_INT(sc.callback_calls, 4);
        ASSERT_EQ_INT(sc.matched_unique, 4);
        ASSERT_EQ_INT(sc.duplicate_hits, 0);
        ASSERT_EQ_INT(sc.unexpected_ids, 0);
        ASSERT_TRUE(shelf_batch_is_complete(&sc));
    }

    /* 6. Malformed JSON & missing "books" array -> WR_ERR_JSON */
    {
        shelf_completeness_ctx_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.req_ids   = req_ids;
        sc.req_count = 4u;
        m.response_json = "{\"books\":[{\"bookId\":\"B101\"";
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc),
                      WR_ERR_JSON);
        ASSERT_EQ_INT(sc.callback_calls, 0);

        m.response_json = "{}";
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc),
                      WR_ERR_JSON);
        ASSERT_EQ_INT(sc.callback_calls, 0);
    }

    /* 7. Callback returning false -> WR_ERR_ABORTED, stops immediately */
    {
        m.response_json =
            "{\"books\":["
            "{\"bookId\":\"B101\",\"title\":\"T1\"},"
            "{\"bookId\":\"B102\",\"title\":\"T2\"},"
            "{\"bookId\":\"B103\",\"title\":\"T3\"},"
            "{\"bookId\":\"B104\",\"title\":\"T4\"}"
            "]}";
        shelf_completeness_ctx_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.req_ids     = req_ids;
        sc.req_count   = 4u;
        sc.abort_after = 2u;
        ASSERT_EQ_INT(wr_shelf_fetch_books(c, req_ids, 4u, on_shelf_completeness_book, &sc),
                      WR_ERR_ABORTED);
        ASSERT_EQ_INT(sc.callback_calls, 2);
        ASSERT_EQ_INT(sc.matched_unique, 2);
        ASSERT_TRUE(!shelf_batch_is_complete(&sc));
    }

    wr_client_destroy(c);
}

typedef struct {
    size_t total;
    size_t seen;
    bool   mismatch;
} large_cat_verify_t;

static bool large_cat_iter(size_t index, wr_chapter_t *out, void *ctx) {
    large_cat_verify_t *v = (large_cat_verify_t *)ctx;
    if (index >= v->total) return false;
    out->chapter_uid = (int32_t)(1000 + index);
    out->chapter_idx = (int32_t)(index + 1);
    out->level       = (index % 50 == 0) ? 1 : 2;
    out->paid        = (index >= 100);
    snprintf(out->title, sizeof(out->title), "第%u章 末日家园测试", (unsigned)(index + 1));
    return true;
}

static bool large_cat_check_cb(const wr_chapter_t *ch, void *ctx) {
    large_cat_verify_t *v = (large_cat_verify_t *)ctx;
    size_t i = v->seen;
    char expect[64];
    snprintf(expect, sizeof(expect), "第%u章 末日家园测试", (unsigned)(i + 1));
    if (ch->chapter_uid != (int32_t)(1000 + i) ||
        ch->chapter_idx != (int32_t)(i + 1) ||
        ch->level != ((i % 50 == 0) ? 1 : 2) ||
        ch->paid != (i >= 100) ||
        strcmp(ch->title, expect) != 0 ||
        ch->tar[0] != '\0') {
        v->mismatch = true;
        return false;
    }
    v->seen++;
    return true;
}

static void *capped_alloc_fn(void *ctx, size_t size) {
    size_t *max_single = (size_t *)ctx;
    if (max_single && *max_single > 0 && size > *max_single) return NULL;
    return malloc(size);
}

static void test_store_catalog_stream_large(void) {
    char tmp[128] = "/tmp/libweread_catstream_XXXXXX";
    ASSERT_TRUE(mkdtemp(tmp) != NULL);

    size_t alloc_cap = 0; /* unlimited first */
    wr_hal_t hal;
    memset(&hal, 0, sizeof(hal));
    hal.ctx = &alloc_cap;
    hal.http_request = mock_http;
    hal.now_ms = mock_now_ms;
    hal.random_bytes = mock_random;
    hal.malloc_fn = capped_alloc_fn;

    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, tmp), WR_OK);
    wr_session_t sess = { .vid = "cat_u1", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);

    wr_book_t book = {
        .book_id = "LARGE3000",
        .title = "末日家园",
        .author = "测试作者",
        .format = WR_FORMAT_TXT,
        .version = 7,
        .chapter_size = 3000
    };

    /* Stream-save 3000 chapters with zero flat wr_chapter_t[] allocation */
    large_cat_verify_t gen = { .total = 3000, .seen = 0, .mismatch = false };
    alloc_cap = 64u * 1024u; /* strictly below 3000 * sizeof(wr_chapter_t) = 2.17 MiB */
    ASSERT_EQ_INT(wr_store_save_catalog_stream(c, &book, 3000, large_cat_iter, &gen), WR_OK);

    /* Single-pass compact load (~624 KiB instead of 2.17 MiB) */
    alloc_cap = 900u * 1024u;
    large_cat_verify_t chk1 = { .total = 3000, .seen = 0, .mismatch = false };
    ASSERT_EQ_INT(wr_store_load_catalog(c, &book, large_cat_check_cb, &chk1), WR_OK);
    ASSERT_TRUE(!chk1.mismatch);
    ASSERT_EQ_INT((int)chk1.seen, 3000);

    /* Tight-memory 2-pass fallback load (cap < 64 KiB) */
    alloc_cap = 64u * 1024u;
    large_cat_verify_t chk2 = { .total = 3000, .seen = 0, .mismatch = false };
    ASSERT_EQ_INT(wr_store_load_catalog(c, &book, large_cat_check_cb, &chk2), WR_OK);
    ASSERT_TRUE(!chk2.mismatch);
    ASSERT_EQ_INT((int)chk2.seen, 3000);

    wr_client_destroy(c);
}

/* ---- Underlines, thoughts, replies ---- */

static char notes_url[512], notes_body[512];

static wr_err_t notes_http(void *ctx, const wr_http_req_t *req, wr_http_on_header_cb on_hdr,
                           wr_http_on_body_cb on_body, void *cb_ctx, wr_http_resp_t *resp) {
    (void)ctx;
    (void)on_hdr;
    snprintf(notes_url, sizeof(notes_url), "%s", req->url);
    snprintf(notes_body, sizeof(notes_body), "%.*s", (int)req->body_len, req->body ? (const char *)req->body : "");
    resp->status_code = 200;
    const char *out = "{\"errcode\":-2010,\"errmsg\":\"no\"}";
    if (strstr(req->url, "/book/underlines")) {
        out = "{\"synckey\":1,\"bookId\":\"695233\",\"chapterUid\":94,\"underlines\":["
              "{\"range\":\"389-528\",\"count\":30600,\"score\":877.63,\"type\":2},"
              "{\"range\":\"12\"},{\"range\":\"9-9\",\"count\":1},{\"count\":1},"
              "{\"range\":\"695-706\",\"count\":0,\"type\":0}]}";
    } else if (strstr(req->url, "/book/readreviews") && strstr(notes_body, "\"range\":\"7-9\"")) {
        out = "{\"reviews\":[{\"range\":\"12-15\",\"totalCount\":1,\"pageReviews\":["
              "{\"reviewId\":\"r3\",\"review\":{\"content\":\"third\"}}]},"
              "{\"range\":\"100-200\",\"pageReviews\":[{\"reviewId\":\"no\",\"review\":{\"content\":\"not asked\"}}]},7,"
              "{\"pageReviews\":[{\"reviewId\":\"no\",\"review\":{\"content\":\"about what\"}}]},"
              "{\"range\":\"1-5\",\"totalCount\":9,\"hasMore\":1,\"maxIdx\":2,\"synckey\":4,\"pageReviews\":["
              "{\"reviewId\":\"r1\",\"review\":{\"content\":\"first\"}},{\"reviewId\":\"r2\",\"review\":{\"content\":\"second\"}}]},"
              "{\"range\":\"1-5\",\"pageReviews\":[{\"reviewId\":\"no\",\"review\":{\"content\":\"twice\"}}]}]}";
    } else if (strstr(req->url, "/book/readreviews")) {
        out = "{\"bookId\":\"695233\",\"reviews\":[{\"range\":\"389-528\",\"totalCount\":2660,\"hasMore\":1,"
              "\"maxIdx\":2,\"synckey\":1779233188,\"pageReviews\":["
              "{\"reviewId\":\"378_86Qiq9XLA\",\"likesCount\":193,\"commentsCount\":4,\"review\":{\"userVid\":378001216,\"range\":\"392-528\","
              "\"content\":\"a \\\"b\\\"\\n\\ud83d\\udcda\",\"abstract\":\"quoted\",\"createTime\":1770821022,"
              "\"author\":{\"userVid\":378001216,\"name\":\"someone\"}}},"
              "{\"review\":{\"reviewId\":\"2_B\",\"content\":\"bare\"}},"
              "{\"reviewId\":\"3_C\",\"review\":{\"content\":\"\"}}]}]}";
    } else if (strstr(req->url, "/review/single")) {
        out = "{\"reviewId\":\"378_86Qiq9XLA\",\"review\":{\"content\":\"a\",\"commentsCount\":3,\"comments\":["
              "{\"commentId\":\"c1\",\"content\":\"first\",\"createTime\":5,\"author\":{\"userVid\":7,\"name\":\"x\"}},"
              "{\"commentId\":22,\"content\":\"second\",\"replyUser\":{\"name\":\"x\"}}]}}";
    }
    on_body((const uint8_t *)out, strlen(out), cb_ctx);
    return WR_OK;
}

typedef struct {
    int n;
    wr_underline_t u[4];
    wr_thought_t t[4];
    char text[4][64], quote[4][64];
} notes_got_t;

static bool on_got_underline(const wr_underline_t *u, void *ctx) {
    notes_got_t *g = (notes_got_t *)ctx;
    if (g->n == 4) return false;
    g->u[g->n++] = *u;
    return true;
}

static bool on_got_thought(const wr_thought_t *t, void *ctx) {
    notes_got_t *g = (notes_got_t *)ctx;
    if (g->n == 4) return false;
    g->t[g->n] = *t;
    snprintf(g->text[g->n], sizeof(g->text[0]), "%s", t->text);
    snprintf(g->quote[g->n++], sizeof(g->quote[0]), "%s", t->quote);
    return true;
}

static bool on_got_no_more(const wr_thought_t *t, void *ctx) {
    (void)t;
    return ++*(int *)ctx < 1;
}

static bool on_got_asked(uint32_t which, const wr_thought_t *t, void *ctx) {
    char *all = (char *)ctx;
    const size_t n = strlen(all);
    snprintf(all + n, 64u - n, "%u:%s ", (unsigned)which, t->id);
    return true;
}

static bool on_got_enough(uint32_t which, const wr_thought_t *t, void *ctx) {
    (void)which;
    (void)t;
    return ++*(int *)ctx < 2;
}

static void test_notes(void) {
    wr_hal_t hal = {.http_request = notes_http, .now_ms = mock_now_ms, .random_bytes = mock_random};
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    notes_got_t g = {0};
    wr_thought_page_t page = {0};
    ASSERT_EQ_INT(wr_chapter_get_underlines(c, "695233", 94, on_got_underline, &g), WR_ERR_NOT_LOGGED_IN);
    wr_session_t sess = {.vid = "1", .access_token = "tok"};
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_chapter_get_underlines(c, "6&x=1", 94, on_got_underline, &g), WR_ERR_INVALID_ARG);

    ASSERT_EQ_INT(wr_chapter_get_underlines(c, "695233", 94, on_got_underline, &g), WR_OK);
    ASSERT_TRUE(strstr(notes_url, "/book/underlines?bookId=695233&chapterUid=94") != NULL);
    ASSERT_EQ_INT(g.n, 2);
    ASSERT_EQ_INT(g.u[0].start, 389);
    ASSERT_EQ_INT(g.u[0].end, 528);
    ASSERT_EQ_INT(g.u[0].people, 30600);
    ASSERT_EQ_INT(g.u[1].people, 0);

    memset(&g, 0, sizeof(g));
    ASSERT_EQ_INT(wr_range_get_thoughts(c, "695233", 94, 389, 528, 99, &page, on_got_thought, &g), WR_OK);
    ASSERT_TRUE(strstr(notes_body, "\"range\":\"389-528\",\"maxIdx\":0,\"count\":20,\"synckey\":0") != NULL);
    ASSERT_EQ_INT(g.n, 2);
    ASSERT_EQ_STR(g.t[0].id, "378_86Qiq9XLA");
    ASSERT_EQ_STR(g.t[0].author, "someone");
    ASSERT_EQ_STR(g.t[0].author_id, "378001216");
    ASSERT_EQ_STR(g.text[0], "a \"b\"\n\xF0\x9F\x93\x9A");
    ASSERT_EQ_STR(g.quote[0], "quoted");
    ASSERT_EQ_INT(g.t[0].start, 392);
    ASSERT_EQ_INT(g.t[0].end, 528);
    ASSERT_EQ_INT(g.t[1].end, 0);
    ASSERT_EQ_INT(g.t[0].likes, 193);
    ASSERT_EQ_INT(g.t[0].replies, 4);
    ASSERT_EQ_INT(g.t[0].created, 1770821022);
    ASSERT_EQ_STR(g.t[1].id, "2_B");
    ASSERT_EQ_STR(g.t[1].author, "");
    ASSERT_EQ_INT(page.total, 2660);
    ASSERT_TRUE(page.more);
    ASSERT_EQ_INT(page.next, 2);
    int n = 0;
    ASSERT_EQ_INT(wr_range_get_thoughts(c, "695233", 94, 389, 528, 2, &page, on_got_no_more, &n), WR_ERR_ABORTED);
    ASSERT_TRUE(strstr(notes_body, "\"maxIdx\":2,\"count\":2,\"synckey\":0") != NULL);

    wr_thought_ask_t asks[WR_MAX_ASKS + 1] = {{1, 5, {0}, true}, {7, 9, {8, true, 3, 6}, true}, {12, 15, {0}, false}};
    char all[64] = "";
    ASSERT_EQ_INT(wr_ranges_get_thoughts(c, "695233", 94, asks, 3, 3, on_got_asked, all), WR_OK);
    ASSERT_EQ_STR(notes_body, "{\"bookId\":\"695233\",\"chapterUid\":94,\"reviews\":["
                              "{\"range\":\"1-5\",\"maxIdx\":0,\"count\":3,\"synckey\":0},"
                              "{\"range\":\"7-9\",\"maxIdx\":3,\"count\":3,\"synckey\":0},"
                              "{\"range\":\"12-15\",\"maxIdx\":0,\"count\":3,\"synckey\":0}]}");
    ASSERT_EQ_STR(all, "2:r3 0:r1 0:r2 ");
    ASSERT_TRUE(asks[0].answered && !asks[1].answered && asks[2].answered);
    ASSERT_EQ_INT(asks[0].page.total, 9);
    ASSERT_EQ_INT(asks[0].page.next, 2);
    ASSERT_EQ_INT(asks[1].page.next, 3);
    ASSERT_TRUE(asks[0].page.more && !asks[2].page.more);
    n = 0;
    ASSERT_EQ_INT(wr_ranges_get_thoughts(c, "695233", 94, asks, 3, 3, on_got_enough, &n), WR_ERR_ABORTED);
    ASSERT_EQ_INT(n, 2);
    ASSERT_EQ_INT(wr_ranges_get_thoughts(c, "695233", 94, asks, WR_MAX_ASKS + 1, 3, on_got_asked, all), WR_ERR_INVALID_ARG);
    ASSERT_EQ_INT(wr_ranges_get_thoughts(c, "695233", 94, asks, 4, 3, on_got_asked, all), WR_ERR_INVALID_ARG);

    memset(&g, 0, sizeof(g));
    memset(&page, 0, sizeof(page));
    ASSERT_EQ_INT(wr_thought_get_replies(c, "378_86Qiq9XLA", 10, &page, on_got_thought, &g), WR_OK);
    ASSERT_EQ_INT(g.n, 2);
    ASSERT_EQ_STR(g.t[0].id, "c1");
    ASSERT_EQ_STR(g.t[0].author, "x");
    ASSERT_EQ_STR(g.t[1].id, "22");
    ASSERT_EQ_STR(g.t[1].reply_to, "x");
    ASSERT_EQ_STR(g.text[1], "second");
    ASSERT_EQ_INT(page.total, 3);
    ASSERT_TRUE(page.more);
    ASSERT_EQ_INT(page.next, 2);
    memset(&g, 0, sizeof(g));
    ASSERT_EQ_INT(wr_thought_get_replies(c, "378_86Qiq9XLA", 10, &page, on_got_thought, &g), WR_OK);
    ASSERT_TRUE(strstr(notes_url, "commentsMaxIdx=2&") != NULL);
    ASSERT_TRUE(!page.more);
    wr_client_destroy(c);
}

int main(void) {
    RUN_TEST(test_notes);
    RUN_TEST(test_sha256_and_anti_replay);
    RUN_TEST(test_base64_and_aes128);
    RUN_TEST(test_json_parser);
    RUN_TEST(test_xhtml_cleaner);
    RUN_TEST(test_zip_and_tar_archives);
    RUN_TEST(test_e2e_mock_hal);
    RUN_TEST(test_image_cache);
    RUN_TEST(test_element_stream);
    RUN_TEST(test_epub_file);
    RUN_TEST(test_keys_and_image_probe);
    RUN_TEST(test_book_update_progress);
    RUN_TEST(test_store_v2);
    RUN_TEST(test_v2_migration_recovery);
    RUN_TEST(test_raw_chapter_wrz);
    RUN_TEST(test_p0_2_shelf_fetch_completeness);
    RUN_TEST(test_store_catalog_stream_large);

    printf("\nSummary: %d/%d tests passed.\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
