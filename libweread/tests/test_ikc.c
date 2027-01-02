#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "weread/weread.h"
#include "weread/weread_ikb.h"
#include "weread/weread_sync.h"
#include "wr_internal.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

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

static bool file_exists_reg(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void write_stub_file(const char *path, const char *content) {
    wr_ensure_parent_dir(path);
    FILE *fp = fopen(path, "wb");
    if (fp) {
        fwrite(content, 1, strlen(content), fp);
        fclose(fp);
    }
}

static bool copy_file_exact(const char *src, const char *dst) {
    wr_ensure_parent_dir(dst);
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return false;
    }
    uint8_t buf[2048];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0u) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = false;
            break;
        }
    }
    if (ferror(in)) ok = false;
    if (fclose(out) != 0) ok = false;
    fclose(in);
    return ok;
}

static bool file_equals_str(const char *path, const char *expected) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    char buf[256];
    size_t n = fread(buf, 1, sizeof(buf) - 1u, fp);
    bool eof = (fgetc(fp) == EOF) && !ferror(fp);
    fclose(fp);
    buf[n] = '\0';
    return eof && strcmp(buf, expected) == 0;
}

/* ============================================================================
 * Valid Minimal PNG (400x200) & JPEG (600x300) Fixtures
 * ========================================================================== */

static const uint8_t k_valid_png[] = {
    137, 80, 78, 71, 13, 10, 26, 10,
    0, 0, 0, 13, 'I', 'H', 'D', 'R',
    0, 0, 0x01, 0x90, /* width  = 400 */
    0, 0, 0x00, 0xC8, /* height = 200 */
    8, 2, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 'I', 'E', 'N', 'D', 174, 66, 96, 130
};

static const uint8_t k_valid_jpg[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00,
    0xFF, 0xC0, 0x00, 0x07, 0x08,
    0x01, 0x2C, /* height = 300 */
    0x02, 0x58, /* width  = 600 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xD9
};

/* ============================================================================
 * Archive & WeRead Encryption Fixture Builders
 * ========================================================================== */

static size_t b64_encode(const uint8_t *in, size_t len, char *out) {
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

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void append_zip_entry(wr_buf_t *zip, const char *name,
                             const uint8_t *plain, size_t plain_len,
                             bool use_deflate, const char *pwd) {
    uint8_t comp_buf[8192];
    const uint8_t *payload = plain;
    size_t payload_len = plain_len;

    if (use_deflate) {
        z_stream s;
        memset(&s, 0, sizeof(s));
        deflateInit2(&s, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
        s.next_in = (Bytef *)plain;
        s.avail_in = (uInt)plain_len;
        s.next_out = comp_buf;
        s.avail_out = (uInt)sizeof(comp_buf);
        int zrc = deflate(&s, Z_FINISH);
        deflateEnd(&s);
        if (zrc != Z_STREAM_END) abort();
        payload = comp_buf;
        payload_len = sizeof(comp_buf) - s.avail_out;
    }

    uint32_t crc = (uint32_t)crc32(0L, plain, (uInt)plain_len);
    bool enc = (pwd != NULL && pwd[0] != '\0');
    uint16_t flags = (uint16_t)(enc ? 1u : 0u);
    uint32_t total_comp = (uint32_t)(payload_len + (enc ? 12u : 0u));

    uint8_t lfh[30];
    memset(lfh, 0, sizeof(lfh));
    put_le32(lfh + 0, 0x04034B50u);
    put_le16(lfh + 4, 20);
    put_le16(lfh + 6, flags);
    put_le16(lfh + 8, use_deflate ? 8 : 0);
    put_le32(lfh + 14, crc);
    put_le32(lfh + 18, total_comp);
    put_le32(lfh + 22, (uint32_t)plain_len);
    put_le16(lfh + 26, (uint16_t)strlen(name));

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
}

static void append_tar_entry(wr_buf_t *tar, const char *name,
                             const uint8_t *data, size_t len) {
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
    size_t pad = (512u - (len % 512u)) % 512u;
    if (pad > 0u) {
        uint8_t zeros[512];
        memset(zeros, 0, pad);
        wr_buf_append(tar, zeros, pad);
    }
}

static void make_weread_encryptkey(const char *vid, const char *zip_pwd, char out_b64[128]) {
    uint8_t key_iv[32];
    size_t vlen = strlen(vid);
    for (size_t i = 0; i < 32u; ++i) {
        key_iv[i] = (uint8_t)vid[i % vlen];
    }
    uint8_t ct[64];
    size_t ct_len = wr_aes128_cbc_encrypt_pkcs7(key_iv, key_iv + 16,
                                                (const uint8_t *)zip_pwd, strlen(zip_pwd),
                                                ct, sizeof(ct));
    b64_encode(ct, ct_len, out_b64);
}

/* ============================================================================
 * Mock HTTP HAL for .wrz / .wrc / tar / cover / repair tests
 * ========================================================================== */

typedef struct {
    bool network_off;
    bool block_chapter_dl;
    bool block_tar_dl;
    int  chapter_dl_calls;
    int  tar_dl_calls;
} ikc_mock_t;

static int64_t ikc_mock_now_ms(void *ctx) {
    (void)ctx;
    return 1735600000000LL;
}

static void ikc_mock_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; ++i) out[i] = (uint8_t)(0x11u + i);
}

static wr_err_t ikc_mock_http(void *ctx, const wr_http_req_t *req,
                              wr_http_on_header_cb on_hdr,
                              wr_http_on_body_cb on_body,
                              void *cb_ctx,
                              wr_http_resp_t *resp) {
    ikc_mock_t *m = (ikc_mock_t *)ctx;
    if (m->network_off) return WR_ERR_HTTP;
    resp->status_code = 200;

    /* Cover endpoint */
    if (strstr(req->url, "https://static.reader.qq.com/cover.jpg") != NULL) {
        on_body(k_valid_jpg, sizeof(k_valid_jpg), cb_ctx);
        return WR_OK;
    }

    /* Chapter TAR image archive */
    if (strstr(req->url, "https://res.weread.qq.com/wrco/ch_imgs.tar") != NULL) {
        m->tar_dl_calls++;
        if (m->block_tar_dl) {
            resp->status_code = 503;
            return WR_OK;
        }
        wr_buf_t tar;
        wr_buf_init(&tar, NULL, 16384);
        append_tar_entry(&tar, "tar_fig.jpg", k_valid_jpg, sizeof(k_valid_jpg));
        uint8_t eof_blk[1024];
        memset(eof_blk, 0, sizeof(eof_blk));
        wr_buf_append(&tar, eof_blk, sizeof(eof_blk));
        on_body(tar.data, tar.len, cb_ctx);
        wr_buf_free(&tar);
        return WR_OK;
    }

    /* Chapter download endpoint */
    if (strstr(req->url, "/book/chapterdownload") != NULL) {
        m->chapter_dl_calls++;
        if (m->block_chapter_dl) return WR_ERR_HTTP;

        /* TXT book (bookType=txt) */
        if (strstr(req->url, "bookType=txt") != NULL) {
            const char *txt = (strstr(req->url, "bookId=CB_crlf14") != NULL)
                            ? "Line1\r\nLine2\r\n"
                            : (strstr(req->url, "bookId=B_BADUTF8") != NULL)
                            ? "前缀\xFF\x80中间\xE4\xB8结尾"
                            : "第一段\t文本\r\n第二段📚\xEF\xBF\xBC结尾\r\n";
            wr_buf_t tar;
            wr_buf_init(&tar, NULL, 8192);
            append_tar_entry(&tar, "1.txt", (const uint8_t *)txt, strlen(txt));
            uint8_t eof_blk[1024];
            memset(eof_blk, 0, sizeof(eof_blk));
            wr_buf_append(&tar, eof_blk, sizeof(eof_blk));
            on_body(tar.data, tar.len, cb_ctx);
            wr_buf_free(&tar);
            return WR_OK;
        }

        /* Encrypted rich EPUB chapter (B_ENC or CB_enc01) vs Clear EPUB chapter (B_CLEAR) */
        bool encrypted = (strstr(req->url, "bookId=B_ENC") != NULL) ||
                         (strstr(req->url, "bookId=CB_enc01") != NULL);

        const char *xhtml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<html><body>"
            "<h1>第一章 <img class=\"s-pic\" src=\"../images/in.png\" alt=\"内联图\"/></h1>"
            "<img src=\"https://res.weread.qq.com/wrepub/tar_fig.jpg\" alt=\"外链\n插图\"/>"
            "<p>首行&#13;正文<br/>次行📚\xEF\xBF\xBC字"
            "<img class=\"qqreader-footnote\" alt=\"注一第一行&#13;&#10;\t注一第二行\"/>"
            "<img src=\"../images/in.png\" alt=\"双图1\"/>"
            "<img class=\"s-pic\" src=\"../images/in.png\" alt=\"双图2\"/>"
            "末句<br/></p>"
            "<h3>小节标题</h3>"
            "<p>尾段内容</p>"
            "</body></html>";

        const char *pwd = encrypted ? "zip_secret_99" : NULL;
        if (encrypted && on_hdr) {
            char ek[128];
            make_weread_encryptkey("77001", pwd, ek);
            on_hdr("encryptkey", ek, cb_ctx);
        }

        wr_buf_t zip;
        wr_buf_init(&zip, NULL, 32768);
        append_zip_entry(&zip, "OEBPS/images/in.png", k_valid_png, sizeof(k_valid_png), false, pwd);
        append_zip_entry(&zip, "OEBPS/Text/ch1.xhtml",
                         (const uint8_t *)xhtml, strlen(xhtml), true, pwd);
        on_body(zip.data, zip.len, cb_ctx);
        wr_buf_free(&zip);
        return WR_OK;
    }

    resp->status_code = 404;
    return WR_OK;
}

static bool collect_buf_cb(const uint8_t *data, size_t len, void *ctx) {
    wr_buf_t *b = (wr_buf_t *)ctx;
    return wr_buf_append(b, data, len);
}

/* ============================================================================
 * 1. Storage Scan & Delete for .ikc and book.ikb
 * ========================================================================== */

typedef struct {
    int32_t uids[16];
    bool    pkg[16];
    size_t  count;
} scan_cap_t;

static bool on_scan_uid(int32_t uid, bool is_pkg, uint32_t bytes, void *ctx) {
    (void)bytes;
    scan_cap_t *sc = (scan_cap_t *)ctx;
    if (sc->count < 16u) {
        sc->uids[sc->count] = uid;
        sc->pkg[sc->count]  = is_pkg;
        sc->count++;
    }
    return true;
}

static void test_store_ikc_ikb_inventory_and_cleanup(void) {
    char root[] = "/tmp/wr_ikc_store_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t epub_b = { .book_id = "B_EP", .version = 1, .format = WR_FORMAT_EPUB, .title = "EP" };
    wr_book_t txt_b  = { .book_id = "B_TX", .version = 2, .format = WR_FORMAT_TXT,  .title = "TX" };

    char p_ep_ikc[WR_PATH_CAP], p_tx_ikc[WR_PATH_CAP], p_ikb[WR_PATH_CAP];
    char p_ikb_tmp[WR_PATH_CAP + 8], p_ikb_bak[WR_PATH_CAP + 8];
    char p_ikc_tmp[WR_PATH_CAP + 8], p_ikc_bak[WR_PATH_CAP + 8];
    char p_prog[WR_PATH_CAP];

    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &epub_b, 8, p_ep_ikc, sizeof(p_ep_ikc)), WR_OK);
    ASSERT_TRUE(strstr(p_ep_ikc, "/chapters/0/8.ikc") != NULL);
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &txt_b, 300, p_tx_ikc, sizeof(p_tx_ikc)), WR_OK);
    ASSERT_TRUE(strstr(p_tx_ikc, "/chapters/1/300t.ikc") != NULL);
    ASSERT_EQ_INT(wr_ikb_book_path(c, &txt_b, p_ikb, sizeof(p_ikb)), WR_OK);
    ASSERT_TRUE(strstr(p_ikb, "/books/B_TX/v2/book.ikb") != NULL);

    snprintf(p_ikb_tmp, sizeof(p_ikb_tmp), "%s.tmp", p_ikb);
    snprintf(p_ikb_bak, sizeof(p_ikb_bak), "%s.bak", p_ikb);
    snprintf(p_ikc_tmp, sizeof(p_ikc_tmp), "%s.tmp", p_tx_ikc);
    snprintf(p_ikc_bak, sizeof(p_ikc_bak), "%s.bak", p_tx_ikc);
    ASSERT_EQ_INT(wr_store_progress_path(c, txt_b.book_id, txt_b.version, "wrp",
                                         p_prog, sizeof(p_prog)), WR_OK);

    write_stub_file(p_tx_ikc, "ikc-payload");
    write_stub_file(p_ikc_tmp, "ignore-tmp");
    write_stub_file(p_ikc_bak, "ignore-bak");
    write_stub_file(p_ikb, "ikb-payload");
    write_stub_file(p_ikb_tmp, "ikb-tmp");
    write_stub_file(p_ikb_bak, "ikb-bak");
    write_stub_file(p_prog, "keep-wrp");

    wr_store_book_stats_t stats = {0};
    scan_cap_t sc = {0};
    ASSERT_EQ_INT(wr_store_scan_book(c, &txt_b, &stats, on_scan_uid, &sc), WR_OK);
    ASSERT_TRUE(stats.ikb_ready);
    ASSERT_EQ_INT(stats.ikc_count, 1);
    ASSERT_EQ_INT(sc.count, 1);
    ASSERT_EQ_INT(sc.uids[0], 300);
    ASSERT_TRUE(sc.pkg[0]);

    ASSERT_EQ_INT(wr_store_delete_book_cache(c, &txt_b), WR_OK);
    ASSERT_TRUE(!file_exists_reg(p_tx_ikc));
    ASSERT_TRUE(!file_exists_reg(p_ikb));
    ASSERT_TRUE(!file_exists_reg(p_ikb_tmp));
    ASSERT_TRUE(!file_exists_reg(p_ikb_bak));
    ASSERT_TRUE(file_exists_reg(p_prog));

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 2. Rich .wrz -> .ikc Unpack, Element Mapping & Exact External UTF-16 Proof
 * ========================================================================== */

static void test_wrz_unpack_mapping_and_utf16_equivalence(void) {
    char root[] = "/tmp/wr_ikc_unpack_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "B_ENC", .title = "加密图文书", .author = "测试作者",
        .version = 5, .format = WR_FORMAT_EPUB
    };
    wr_chapter_t ch = {
        .chapter_uid = 10, .chapter_idx = 1, .level = 1, .title = "第一章",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };

    /* Online save of encrypted .wrz warms embedded PNG + tar JPEG into cache/img/ */
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch), WR_OK);
    bool is_enc = false;
    ASSERT_EQ_INT(wr_raw_chapter_is_encrypted(c, &book, 10, &is_enc), WR_OK);
    ASSERT_TRUE(is_enc);

    /* Plant obsolete .wrc / .wrt / .wrt.bak to verify cleanup upon .ikc commit */
    char wrz_p[WR_PATH_CAP], ikc_p[WR_PATH_CAP], wrc_p[WR_PATH_CAP], wrt_p[WR_PATH_CAP], wrt_bak[WR_PATH_CAP + 8];
    ASSERT_EQ_INT(wr_raw_chapter_path(c, &book, 10, wrz_p, sizeof(wrz_p)), WR_OK);
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 10, ikc_p, sizeof(ikc_p)), WR_OK);
    ASSERT_EQ_INT(wr_offline_path(c, &book, 10, wrc_p, sizeof(wrc_p)), WR_OK);
    ASSERT_EQ_INT(wr_store_chapter_path(c, &book, 10, "wrt", wrt_p, sizeof(wrt_p)), WR_OK);
    snprintf(wrt_bak, sizeof(wrt_bak), "%s.bak", wrt_p);
    write_stub_file(wrc_p, "old-wrc");
    write_stub_file(wrt_p, "old-wrt");
    write_stub_file(wrt_bak, "old-wrt-bak");

    /* Disable network completely and unpack .wrz -> .ikc offline */
    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 10), WR_OK);

    /* D1 & cleanup verification */
    ASSERT_TRUE(file_exists_reg(ikc_p));
    ASSERT_TRUE(file_exists_reg(wrz_p));
    ASSERT_TRUE(!file_exists_reg(wrc_p));
    ASSERT_TRUE(!file_exists_reg(wrt_p));
    ASSERT_TRUE(!file_exists_reg(wrt_bak));

    /* Inspect generated IKC1 container */
    wr_ikb_stdio_chapter_t sch;
    ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &book, 10, NULL, &sch), WR_OK);
    ASSERT_EQ_INT(sch.source, WR_IKC_SRC_IKC);
    ASSERT_TRUE((sch.reader.hdr.flags & IKC_FLAG_TEXT_VERBATIM) != 0u);
    ASSERT_TRUE((sch.reader.hdr.flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u);
    ASSERT_EQ_INT(sch.reader.hdr.span_count, 2);
    ASSERT_EQ_INT(sch.reader.hdr.footnote_count, 1);
    ASSERT_EQ_INT(sch.reader.hdr.image_count, 4);
    wr_ikb_close_stdio_chapter(&sch);

    /* Verify UTF-16 offset round-trip across EVERY UTF-8 codepoint boundary in raw plain text! */
    wr_buf_t raw_plain;
    wr_buf_init(&raw_plain, NULL, 8192);
    ASSERT_EQ_INT(wr_raw_chapter_read_text(c, &book, 10, collect_buf_cb, &raw_plain), WR_OK);
    ASSERT_TRUE(raw_plain.len > 0u);

    int32_t total_raw_u16 = -1;
    ASSERT_TRUE(wr_utf8_to_utf16_offset((const char *)raw_plain.data, raw_plain.len,
                                        (uint32_t)raw_plain.len, &total_raw_u16));
    ASSERT_TRUE(total_raw_u16 > 10);

    for (int32_t u = 0; u <= total_raw_u16; ++u) {
        uint32_t raw_u8 = 0;
        if (!wr_utf16_to_utf8_offset((const char *)raw_plain.data, raw_plain.len, u, &raw_u8)) {
            /* Only skipped when u lands inside the surrogate pair of 📚 */
            continue;
        }
        uint32_t ikc_u8 = 0;
        int32_t  back_u16 = -1;
        ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &book, 10, u, &ikc_u8), WR_OK);
        ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &book, 10, ikc_u8, &back_u16), WR_OK);
        ASSERT_EQ_INT(back_u16, u);
    }
    wr_buf_free(&raw_plain);

    /* Also verify TXT .wrz -> <uid>t.ikc unpack + exhaustive trailing-\r\n UTF-16 round-trip */
    mock.network_off = false;
    wr_book_t txt_book = { .book_id = "CB_txt01", .title = "TXT自传书", .version = 0, .format = WR_FORMAT_TXT };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &txt_book, &ch), WR_OK);
    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &txt_book, 10), WR_OK);
    ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &txt_book, 10, NULL, &sch), WR_OK);
    ASSERT_TRUE((sch.reader.hdr.flags & IKC_FLAG_TEXT_VERBATIM) != 0u);
    ASSERT_EQ_INT(sch.reader.hdr.image_count, 0);
    uint32_t txt_ikc_u16 = sch.reader.hdr.char_count_utf16;
    wr_ikb_close_stdio_chapter(&sch);

    wr_buf_t txt_raw;
    wr_buf_init(&txt_raw, NULL, 1024);
    ASSERT_EQ_INT(wr_raw_chapter_read_text(c, &txt_book, 10, collect_buf_cb, &txt_raw), WR_OK);
    int32_t total_txt_u16 = -1;
    ASSERT_TRUE(wr_utf8_to_utf16_offset((const char *)txt_raw.data, txt_raw.len,
                                        (uint32_t)txt_raw.len, &total_txt_u16));
    ASSERT_EQ_INT((int32_t)txt_ikc_u16, total_txt_u16);
    for (int32_t u = 0; u <= total_txt_u16; ++u) {
        uint32_t raw_u8 = 0;
        if (!wr_utf16_to_utf8_offset((const char *)txt_raw.data, txt_raw.len, u, &raw_u8)) {
            continue;
        }
        uint32_t ikc_u8 = 0;
        int32_t  back_u16 = -1;
        ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &txt_book, 10, u, &ikc_u8), WR_OK);
        ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &txt_book, 10, ikc_u8, &back_u16), WR_OK);
        ASSERT_EQ_INT(back_u16, u);
    }
    wr_buf_free(&txt_raw);

    /* Exact 14-unit "Line1\r\nLine2\r\n" regression check (offsets 0..14 inclusive) */
    mock.network_off = false;
    wr_book_t crlf_book = { .book_id = "CB_crlf14", .title = "CRLF14", .version = 0, .format = WR_FORMAT_TXT };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &crlf_book, &ch), WR_OK);
    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &crlf_book, 10), WR_OK);
    ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &crlf_book, 10, NULL, &sch), WR_OK);
    ASSERT_EQ_INT(sch.reader.hdr.char_count_utf16, 14);
    wr_ikb_close_stdio_chapter(&sch);
    for (int32_t u = 0; u <= 14; ++u) {
        uint32_t ikc_u8 = 0;
        int32_t  back_u16 = -1;
        ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &crlf_book, 10, u, &ikc_u8), WR_OK);
        ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &crlf_book, 10, ikc_u8, &back_u16), WR_OK);
        ASSERT_EQ_INT(back_u16, u);
    }

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

static void *test_malloc_cb(void *ctx, size_t n) {
    (void)ctx;
    return malloc(n == 0u ? 1u : n);
}

static void test_free_cb(void *ctx, void *p) {
    (void)ctx;
    free(p);
}

static void test_ikc_loaded_view_details(void) {
    char root[] = "/tmp/wr_ikc_view_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = { .book_id = "B_ENC", .version = 5, .format = WR_FORMAT_EPUB };
    wr_chapter_t ch = {
        .chapter_uid = 10, .chapter_idx = 1, .level = 1, .title = "第一章",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch), WR_OK);
    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 10), WR_OK);

    wr_ikb_stdio_chapter_t sch;
    ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &book, 10, NULL, &sch), WR_OK);

    ikb_alloc_t alloc = { test_malloc_cb, test_free_cb, NULL };
    void *owner = NULL;
    ikc_chapter_view_t v;
    ASSERT_EQ_INT(ikc_load_meta_and_text(&sch.reader, &alloc, &alloc, &owner, &v), IKB_OK);

    /* Verify headings: H1 and H3 */
    ikb_span_t sp0, sp1;
    ASSERT_EQ_INT(ikc_view_span(&v, 0, &sp0), IKB_OK);
    ASSERT_EQ_INT(ikc_view_span(&v, 1, &sp1), IKB_OK);
    ASSERT_EQ_INT(sp0.kind, IKB_SPAN_HEADING);
    ASSERT_EQ_INT(sp0.arg, 1);
    ASSERT_EQ_INT(sp1.kind, IKB_SPAN_HEADING);
    ASSERT_EQ_INT(sp1.arg, 3);

    /* Verify footnote: zero literal '[注1]' in v.text, U+2028 line break inside StringPool */
    ikb_footnote_t fn;
    const char *fn_txt = NULL;
    ASSERT_EQ_INT(ikc_view_footnote(&v, 0, &fn, &fn_txt), IKB_OK);
    ASSERT_TRUE(fn.str_len > 0u);
    /* Must contain U+2028 (\xE2\x80\xA8) and space (from \t) */
    bool found_lsep = false;
    for (uint16_t i = 0; i + 2 < fn.str_len; ++i) {
        if ((uint8_t)fn_txt[i] == 0xE2u &&
            (uint8_t)fn_txt[i + 1] == 0x80u &&
            (uint8_t)fn_txt[i + 2] == 0xA8u) {
            found_lsep = true;
            break;
        }
    }
    ASSERT_TRUE(found_lsep);

    /* Verify Text contains U+2028 from single <br/> and U+FFFD from pre-existing literal U+FFFC */
    bool text_has_lsep = false, text_has_ufffd = false;
    for (uint32_t i = 0; i + 2 < v.text_size; ++i) {
        const uint8_t *p = (const uint8_t *)v.text + i;
        if (p[0] == 0xE2u && p[1] == 0x80u && p[2] == 0xA8u) text_has_lsep = true;
        if (p[0] == 0xEFu && p[1] == 0xBFu && p[2] == 0xBDu) text_has_ufffd = true;
    }
    ASSERT_TRUE(text_has_lsep);
    ASSERT_TRUE(text_has_ufffd);

    /* Verify 4 images: [0]=inline PNG (400x200), [1]=block JPEG (600x300), [2]=block PNG, [3]=inline PNG */
    ikb_image_info_t im0, im1, im2, im3;
    const char *alt1 = NULL;
    ASSERT_EQ_INT(ikc_view_image(&v, 0, &im0, NULL), IKB_OK);
    ASSERT_EQ_INT(ikc_view_image(&v, 1, &im1, &alt1), IKB_OK);
    ASSERT_EQ_INT(ikc_view_image(&v, 2, &im2, NULL), IKB_OK);
    ASSERT_EQ_INT(ikc_view_image(&v, 3, &im3, NULL), IKB_OK);

    ASSERT_EQ_INT(im0.pixel_fmt, IKB_PIX_PNG);
    ASSERT_EQ_INT(im0.enc_w, 400);
    ASSERT_EQ_INT(im0.enc_h, 200);
    ASSERT_TRUE((im0.flags & IKB_IMG_FLAG_IS_INLINE) != 0u);

    ASSERT_EQ_INT(im1.pixel_fmt, IKB_PIX_JPEG);
    ASSERT_EQ_INT(im1.enc_w, 600);
    ASSERT_EQ_INT(im1.enc_h, 300);
    ASSERT_TRUE((im1.flags & IKB_IMG_FLAG_IS_INLINE) == 0u);

    /* Consecutive images at same raw offset -> consecutive U+FFFCs (text_offset differs by +3) */
    ASSERT_EQ_INT(im3.text_offset, im2.text_offset + 3u);
    ASSERT_TRUE((im2.flags & IKB_IMG_FLAG_IS_INLINE) == 0u);
    ASSERT_TRUE((im3.flags & IKB_IMG_FLAG_IS_INLINE) != 0u);

    uint8_t blob[128];
    ASSERT_EQ_INT(ikc_read_image_blob(&sch.reader, &im1, blob, sizeof(blob)), IKB_OK);
    ASSERT_TRUE(memcmp(blob, k_valid_jpg, sizeof(k_valid_jpg)) == 0);

    free(owner);
    wr_ikb_close_stdio_chapter(&sch);
    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 3. Legacy .wrc -> .ikc Offline Migration (EPUB & TXT)
 * ========================================================================== */

static void test_legacy_wrc_migration(void) {
    char root[] = "/tmp/wr_ikc_wrc_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t epub_b = { .book_id = "B_CLEAR", .title = "明文书", .version = 1, .format = WR_FORMAT_EPUB };
    wr_book_t txt_b  = { .book_id = "B_TX",    .title = "TXT书",  .version = 1, .format = WR_FORMAT_TXT };
    wr_chapter_t ch  = {
        .chapter_uid = 5, .chapter_idx = 1, .level = 1, .title = "Ch5",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };

    ASSERT_EQ_INT(wr_offline_save(c, &epub_b, &ch), WR_OK);
    ASSERT_EQ_INT(wr_offline_save(c, &txt_b, &ch), WR_OK);

    mock.network_off = true;

    /* Non-blocking resolver sees WR_IKC_PENDING_WRC without blocking to migrate */
    wr_ikc_resolved_t res;
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &epub_b, 5, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_PENDING_WRC);
    ASSERT_TRUE(!wr_ikc_resolved_is_ready(&res));

    /* Background materializer migrates .wrc -> .ikc and removes .wrc */
    ASSERT_EQ_INT(wr_ikb_materialize_chapter(c, &epub_b, 5, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_SRC_IKC);
    ASSERT_TRUE(wr_ikc_resolved_is_ready(&res));
    ASSERT_EQ_INT(res.image_count, 4);

    char wrc_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_offline_path(c, &epub_b, 5, wrc_p, sizeof(wrc_p)), WR_OK);
    ASSERT_TRUE(!file_exists_reg(wrc_p));

    /* TXT t.wrc migration -> t.ikc */
    ASSERT_EQ_INT(wr_offline_wrc_to_ikc(c, &txt_b, 5), WR_OK);
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &txt_b, 5, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_SRC_IKC);
    ASSERT_TRUE(res.text_raw_size > 0u);
    ASSERT_EQ_INT(wr_offline_path(c, &txt_b, 5, wrc_p, sizeof(wrc_p)), WR_OK);
    ASSERT_TRUE(!file_exists_reg(wrc_p));

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 4. Missing-Image Unpack (SOURCE_MISSING) & Zero-Redownload Online Repair
 * ========================================================================== */

static void test_missing_image_and_online_repair(void) {
    char root[] = "/tmp/wr_ikc_repair_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = { .block_tar_dl = true };
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = { .book_id = "B_ENC", .version = 5, .format = WR_FORMAT_EPUB };
    wr_chapter_t ch = {
        .chapter_uid = 22, .chapter_idx = 2, .level = 1, .title = "缺图章",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };

    /* Save .wrz while TAR endpoint returns 503 -> tar_fig.jpg is missing from cache/img/ */
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch), WR_OK);
    ASSERT_EQ_INT(mock.chapter_dl_calls, 1);

    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 22), WR_OK);

    wr_ikc_resolved_t res;
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &book, 22, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_SRC_IKC);
    ASSERT_TRUE((res.ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);

    /* Inspect missing image entry: pixel_fmt == NONE, SOURCE_MISSING set, alt preserved */
    wr_ikb_stdio_chapter_t sch;
    ASSERT_EQ_INT(wr_ikb_open_resolved_stdio(&res, NULL, &sch), WR_OK);
    ikb_alloc_t alloc = { test_malloc_cb, test_free_cb, NULL };
    void *owner = NULL;
    ikc_chapter_view_t v;
    ASSERT_EQ_INT(ikc_load_meta_and_text(&sch.reader, &alloc, &alloc, &owner, &v), IKB_OK);
    ikb_image_info_t im1;
    const char *alt1 = NULL;
    ASSERT_EQ_INT(ikc_view_image(&v, 1, &im1, &alt1), IKB_OK);
    ASSERT_EQ_INT(im1.pixel_fmt, IKB_PIX_NONE);
    ASSERT_TRUE((im1.flags & IKB_IMG_FLAG_SOURCE_MISSING) != 0u);
    ASSERT_TRUE(im1.alt_len > 0u);
    free(owner);
    wr_ikb_close_stdio_chapter(&sch);

    /* Reconnect network ONLY for TAR (block /book/chapterdownload!) and repair */
    mock.network_off      = false;
    mock.block_tar_dl     = false;
    mock.block_chapter_dl = true;
    ASSERT_EQ_INT(wr_ikc_repair_missing_images(c, &book, &ch), WR_OK);
    ASSERT_EQ_INT(mock.chapter_dl_calls, 1); /* local .wrz reused without chapter re-download! */

    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &book, 22, &res), WR_OK);
    ASSERT_TRUE((res.ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u);

    /* Second repair call is a fast no-op even when network is off */
    mock.network_off = true;
    ASSERT_EQ_INT(wr_ikc_repair_missing_images(c, &book, &ch), WR_OK);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 5. Book Merge, Export Policy D3, Non-Blocking Resolver & Corrupt Detection
 * ========================================================================== */

static void test_merge_export_d3_and_resolver(void) {
    char root[] = "/tmp/wr_ikc_merge_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    /* 1. Encrypted commercial book: internal book.ikb merge succeeds, external export fails (D3) */
    wr_book_t enc_b = {
        .book_id = "B_ENC", .title = "三体", .author = "刘慈欣",
        .cover = "https://static.reader.qq.com/cover.jpg",
        .version = 3, .format = WR_FORMAT_EPUB
    };
    char ckey[WR_IMAGE_KEY_LEN];
    ASSERT_EQ_INT(wr_book_cover(c, &enc_b, ckey), WR_OK);

    wr_chapter_t chs[3] = {
        { .chapter_uid = 10, .chapter_idx = 1, .level = 1, .title = "第一部",
          .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar" },
        { .chapter_uid = 20, .chapter_idx = 2, .level = 2, .title = "第二章",
          .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar" },
        { .chapter_uid = 30, .chapter_idx = 3, .level = 4, .paid = true, .title = "未购章" }
    };
    ASSERT_EQ_INT(wr_store_save_catalog(c, &enc_b, chs, 3), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &enc_b, &chs[0]), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &enc_b, &chs[1]), WR_OK);

    mock.network_off = true;
    /* Unpack ch 10 ahead of time; leave ch 20 as .wrz (auto-unpacked by merge); ch 30 missing */
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &enc_b, 10), WR_OK);
    ASSERT_EQ_INT(wr_book_merge_to_ikb(c, &enc_b, NULL), WR_OK);

    char export_enc[WR_PATH_CAP];
    snprintf(export_enc, sizeof(export_enc), "%s/exported_enc.ikb", root);
    ASSERT_EQ_INT(wr_book_export_ikb(c, &enc_b, export_enc, NULL), WR_ERR_CRYPTO);
    ASSERT_TRUE(!file_exists_reg(export_enc));

    /* Remove standalone 10.ikc -> resolver hits WR_IKC_SRC_BOOK_IKB slice inside book.ikb! */
    char ikc10[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &enc_b, 10, ikc10, sizeof(ikc10)), WR_OK);
    ASSERT_EQ_INT(remove(ikc10), 0);

    wr_ikc_resolved_t res;
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &enc_b, 10, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_SRC_BOOK_IKB);
    ASSERT_TRUE(res.base_offset >= IKB_HEADER_SIZE);

    /* Missing placeholder uid 30 in book.ikb falls through to WR_IKC_MISSING */
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &enc_b, 30, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_MISSING);

    /* Offset conversion works transparently against the embedded book.ikb slice! */
    uint32_t u8_off = 0;
    int32_t u16_off = -1;
    ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &enc_b, 10, 5, &u8_off), WR_OK);
    ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &enc_b, 10, u8_off, &u16_off), WR_OK);
    ASSERT_EQ_INT(u16_off, 5);

    /* Incremental re-merge preserves uid 10 from existing book.ikb even without standalone 10.ikc! */
    char wrz10[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_raw_chapter_path(c, &enc_b, 10, wrz10, sizeof(wrz10)), WR_OK);
    ASSERT_EQ_INT(remove(wrz10), 0);
    ASSERT_EQ_INT(wr_book_merge_to_ikb(c, &enc_b, NULL), WR_OK);
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &enc_b, 10, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_SRC_BOOK_IKB);

    /* Corrupt standalone 20.ikc -> resolver reports WR_ERR_ARCHIVE (never WR_IKC_MISSING!) */
    char ikc20[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &enc_b, 20, ikc20, sizeof(ikc20)), WR_OK);
    write_stub_file(ikc20, "damaged-ikc");
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &enc_b, 20, &res), WR_ERR_ARCHIVE);

    /* 2. Clear unencrypted book & CB_* user-uploaded book: export succeeds (D3) */
    mock.network_off = false;
    wr_book_t clear_b = { .book_id = "B_CLEAR", .title = "公开书", .version = 1, .format = WR_FORMAT_EPUB };
    ASSERT_EQ_INT(wr_store_save_catalog(c, &clear_b, chs, 1), WR_OK);
    /* Before any chapter is cached, non-CB_* export fails with WR_ERR_CRYPTO */
    char export_clear[WR_PATH_CAP];
    snprintf(export_clear, sizeof(export_clear), "%s/exported_clear.ikb", root);
    ASSERT_EQ_INT(wr_book_export_ikb(c, &clear_b, export_clear, NULL), WR_ERR_CRYPTO);

    ASSERT_EQ_INT(wr_raw_chapter_save(c, &clear_b, &chs[0]), WR_OK);
    mock.network_off = true;
    ASSERT_EQ_INT(wr_book_export_ikb(c, &clear_b, export_clear, NULL), WR_OK);
    ASSERT_TRUE(file_exists_reg(export_clear));

    mock.network_off = false;
    wr_book_t cb_b = { .book_id = "CB_enc01", .title = "用户自传书", .version = 0, .format = WR_FORMAT_EPUB };
    ASSERT_EQ_INT(wr_store_save_catalog(c, &cb_b, chs, 1), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &cb_b, &chs[0]), WR_OK);
    mock.network_off = true;
    char export_cb[WR_PATH_CAP];
    snprintf(export_cb, sizeof(export_cb), "%s/exported_cb.ikb", root);
    ASSERT_EQ_INT(wr_book_export_ikb(c, &cb_b, export_cb, NULL), WR_OK);
    ASSERT_TRUE(file_exists_reg(export_cb));

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 6. Scoped Startup Atomic Crash Recovery (design.md §6.3)
 * ========================================================================== */

static void test_scoped_atomic_recovery(void) {
    char root[] = "/tmp/wr_ikc_recover_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    /* Generate a real valid .ikc and real valid .ikb to use as .tmp / .bak fixtures */
    wr_book_t book = { .book_id = "B_CLEAR", .title = "恢复测试", .version = 1, .format = WR_FORMAT_EPUB };
    wr_chapter_t ch = {
        .chapter_uid = 1, .chapter_idx = 1, .level = 1, .title = "一",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_store_save_catalog(c, &book, &ch, 1), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 1), WR_OK);
    ASSERT_EQ_INT(wr_book_merge_to_ikb(c, &book, NULL), WR_OK);

    char ikc1[WR_PATH_CAP], ikb_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 1, ikc1, sizeof(ikc1)), WR_OK);
    ASSERT_EQ_INT(wr_ikb_book_path(c, &book, ikb_p, sizeof(ikb_p)), WR_OK);

    /* Case 1: valid book.ikb.tmp with missing book.ikb -> should publish */
    char ikb_tmp[WR_PATH_CAP + 8];
    snprintf(ikb_tmp, sizeof(ikb_tmp), "%s.tmp", ikb_p);
    ASSERT_EQ_INT(rename(ikb_p, ikb_tmp), 0);

    /* Case 2: orphan 1.ikc.bak with missing 1.ikc -> should roll back to 1.ikc */
    char ikc1_bak[WR_PATH_CAP + 8];
    snprintf(ikc1_bak, sizeof(ikc1_bak), "%s.bak", ikc1);
    ASSERT_EQ_INT(rename(ikc1, ikc1_bak), 0);

    /* Case 3: stale 2.ikc.bak alongside existing 2.ikc -> should delete 2.ikc.bak */
    char ikc2[WR_PATH_CAP], ikc2_bak[WR_PATH_CAP + 8];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 2, ikc2, sizeof(ikc2)), WR_OK);
    snprintf(ikc2_bak, sizeof(ikc2_bak), "%s.bak", ikc2);
    write_stub_file(ikc2, "existing-2");
    write_stub_file(ikc2_bak, "stale-2-bak");

    /* Case 4: torn/corrupt 3.ikc.tmp with missing 3.ikc -> should remove 3.ikc.tmp */
    char ikc3[WR_PATH_CAP], ikc3_tmp[WR_PATH_CAP + 8];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 3, ikc3, sizeof(ikc3)), WR_OK);
    snprintf(ikc3_tmp, sizeof(ikc3_tmp), "%s.tmp", ikc3);
    write_stub_file(ikc3_tmp, "IKC1-torn-garbage");

    /* Case 5: Non-InkBook .bak and .tmp files MUST NOT be touched! */
    char wrp_bak[WR_PATH_CAP], wrq_bak[WR_PATH_CAP], wrt_bak[WR_PATH_CAP];
    char shelf_bak[WR_PATH_CAP + 8], other_tmp[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_progress_path(c, "B_CLEAR", 1, "wrp.bak", wrp_bak, sizeof(wrp_bak)), WR_OK);
    ASSERT_EQ_INT(wr_store_progress_path(c, "B_CLEAR", 1, "wrq.bak", wrq_bak, sizeof(wrq_bak)), WR_OK);
    ASSERT_EQ_INT(wr_store_chapter_path(c, &book, 9, "wrt.bak", wrt_bak, sizeof(wrt_bak)), WR_OK);
    ASSERT_EQ_INT(wr_store_shelf_path(c, shelf_bak, sizeof(shelf_bak) - 5u), WR_OK);
    strcat(shelf_bak, ".bak");
    snprintf(other_tmp, sizeof(other_tmp), "%s/custom.dat.tmp", root);

    write_stub_file(wrp_bak, "KEEP-WRP-BAK");
    write_stub_file(wrq_bak, "KEEP-WRQ-BAK");
    write_stub_file(wrt_bak, "KEEP-WRT-BAK");
    write_stub_file(shelf_bak, "KEEP-SHELF-BAK");
    write_stub_file(other_tmp, "KEEP-OTHER-TMP");

    wr_ikb_recover_stats_t stats = {0};
    ASSERT_EQ_INT(wr_ikb_recover_atomic_files_ex(root, &stats), WR_OK);
    ASSERT_EQ_INT(stats.bak_rolled_back, 1);
    ASSERT_EQ_INT(stats.bak_cleaned, 1);
    ASSERT_EQ_INT(stats.tmp_published, 1);
    ASSERT_EQ_INT(stats.tmp_removed, 1);

    /* Verify InkBook artifacts recovered */
    ASSERT_TRUE(file_exists_reg(ikb_p) && !file_exists_reg(ikb_tmp));
    ASSERT_TRUE(file_exists_reg(ikc1) && !file_exists_reg(ikc1_bak));
    ASSERT_TRUE(file_equals_str(ikc2, "existing-2") && !file_exists_reg(ikc2_bak));
    ASSERT_TRUE(!file_exists_reg(ikc3) && !file_exists_reg(ikc3_tmp));

    /* Verify ALL non-InkBook .bak / .tmp files are 100% untouched */
    ASSERT_TRUE(file_equals_str(wrp_bak, "KEEP-WRP-BAK"));
    ASSERT_TRUE(file_equals_str(wrq_bak, "KEEP-WRQ-BAK"));
    ASSERT_TRUE(file_equals_str(wrt_bak, "KEEP-WRT-BAK"));
    ASSERT_TRUE(file_equals_str(shelf_bak, "KEEP-SHELF-BAK"));
    ASSERT_TRUE(file_equals_str(other_tmp, "KEEP-OTHER-TMP"));

    /* Round 2: corrupt base + valid .tmp, corrupt base + corrupt .tmp + valid .bak,
     * missing base + valid .tmp + valid .bak, and valid base + valid .bak! */
    char ikc4[WR_PATH_CAP], ikc4_tmp[WR_PATH_CAP + 8];
    char ikc5[WR_PATH_CAP], ikc5_tmp[WR_PATH_CAP + 8], ikc5_bak[WR_PATH_CAP + 8];
    char ikc6[WR_PATH_CAP], ikc6_tmp[WR_PATH_CAP + 8], ikc6_bak[WR_PATH_CAP + 8];
    char ikc7[WR_PATH_CAP], ikc7_bak[WR_PATH_CAP + 8];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 4, ikc4, sizeof(ikc4)), WR_OK);
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 5, ikc5, sizeof(ikc5)), WR_OK);
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 6, ikc6, sizeof(ikc6)), WR_OK);
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 7, ikc7, sizeof(ikc7)), WR_OK);
    snprintf(ikc4_tmp, sizeof(ikc4_tmp), "%s.tmp", ikc4);
    snprintf(ikc5_tmp, sizeof(ikc5_tmp), "%s.tmp", ikc5);
    snprintf(ikc5_bak, sizeof(ikc5_bak), "%s.bak", ikc5);
    snprintf(ikc6_tmp, sizeof(ikc6_tmp), "%s.tmp", ikc6);
    snprintf(ikc6_bak, sizeof(ikc6_bak), "%s.bak", ikc6);
    snprintf(ikc7_bak, sizeof(ikc7_bak), "%s.bak", ikc7);

    /* 4: corrupt base + valid .tmp -> replaces corrupt base with valid .tmp */
    write_stub_file(ikc4, "corrupt-base-4");
    ASSERT_TRUE(copy_file_exact(ikc1, ikc4_tmp));

    /* 5: corrupt base + corrupt .tmp + valid .bak -> removes .tmp and rolls back valid .bak */
    write_stub_file(ikc5, "corrupt-base-5");
    write_stub_file(ikc5_tmp, "corrupt-tmp-5");
    ASSERT_TRUE(copy_file_exact(ikc1, ikc5_bak));

    /* 6: missing base + valid .tmp + valid .bak -> publishes valid .tmp and cleans .bak */
    ASSERT_TRUE(copy_file_exact(ikc1, ikc6_tmp));
    ASSERT_TRUE(copy_file_exact(ikc1, ikc6_bak));

    /* 7: valid base + valid .bak -> keeps valid base and cleans .bak */
    ASSERT_TRUE(copy_file_exact(ikc1, ikc7));
    ASSERT_TRUE(copy_file_exact(ikc1, ikc7_bak));

    memset(&stats, 0, sizeof(stats));
    ASSERT_EQ_INT(wr_ikb_recover_atomic_files_ex(root, &stats), WR_OK);
    ASSERT_EQ_INT(stats.tmp_published, 2); /* ikc4_tmp + ikc6_tmp */
    ASSERT_EQ_INT(stats.tmp_removed, 1);   /* ikc5_tmp */
    ASSERT_EQ_INT(stats.bak_rolled_back, 1); /* ikc5_bak */
    ASSERT_EQ_INT(stats.bak_cleaned, 2);   /* ikc6_bak + ikc7_bak */

    ASSERT_TRUE(file_exists_reg(ikc4) && !file_exists_reg(ikc4_tmp));
    ASSERT_TRUE(file_exists_reg(ikc5) && !file_exists_reg(ikc5_tmp) && !file_exists_reg(ikc5_bak));
    ASSERT_TRUE(file_exists_reg(ikc6) && !file_exists_reg(ikc6_tmp) && !file_exists_reg(ikc6_bak));
    ASSERT_TRUE(file_exists_reg(ikc7) && !file_exists_reg(ikc7_bak));
    ASSERT_TRUE(!file_equals_str(ikc4, "corrupt-base-4"));
    ASSERT_TRUE(!file_equals_str(ikc5, "corrupt-base-5"));

    /* Non-InkBook .bak / .tmp files STILL untouched */
    ASSERT_TRUE(file_equals_str(wrp_bak, "KEEP-WRP-BAK"));
    ASSERT_TRUE(file_equals_str(wrq_bak, "KEEP-WRQ-BAK"));
    ASSERT_TRUE(file_equals_str(wrt_bak, "KEEP-WRT-BAK"));
    ASSERT_TRUE(file_equals_str(shelf_bak, "KEEP-SHELF-BAK"));
    ASSERT_TRUE(file_equals_str(other_tmp, "KEEP-OTHER-TMP"));

    /* Idempotent subsequent run */
    ASSERT_EQ_INT(wr_ikb_recover_atomic_files(root), WR_OK);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 7. Decision D3 Fail-Closed Commercial Export Bypass Regression Suite
 * ========================================================================== */

static void test_d3_export_bypass_variants(void) {
    char root[] = "/tmp/wr_ikc_d3_bypass_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t enc_b = {
        .book_id = "B_ENC", .title = "商业加密书", .author = "作者",
        .version = 1, .format = WR_FORMAT_EPUB
    };
    wr_chapter_t ch = {
        .chapter_uid = 10, .chapter_idx = 1, .level = 1, .title = "第一章",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_store_save_catalog(c, &enc_b, &ch, 1), WR_OK);

    char wrz_p[WR_PATH_CAP], ikc_p[WR_PATH_CAP], wrc_p[WR_PATH_CAP], ikb_p[WR_PATH_CAP];
    char dst_a[WR_PATH_CAP], dst_b[WR_PATH_CAP], dst_c[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_raw_chapter_path(c, &enc_b, 10, wrz_p, sizeof(wrz_p)), WR_OK);
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &enc_b, 10, ikc_p, sizeof(ikc_p)), WR_OK);
    ASSERT_EQ_INT(wr_offline_path(c, &enc_b, 10, wrc_p, sizeof(wrc_p)), WR_OK);
    ASSERT_EQ_INT(wr_ikb_book_path(c, &enc_b, ikb_p, sizeof(ikb_p)), WR_OK);
    snprintf(dst_a, sizeof(dst_a), "%s/bypass_a.ikb", root);
    snprintf(dst_b, sizeof(dst_b), "%s/bypass_b.ikb", root);
    snprintf(dst_c, sizeof(dst_c), "%s/bypass_c.ikb", root);

    /* Variant A: unpack encrypted .wrz -> .ikc, delete .wrz -> export MUST fail WR_ERR_CRYPTO */
    mock.network_off = false;
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &enc_b, &ch), WR_OK);
    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &enc_b, 10), WR_OK);
    ASSERT_EQ_INT(remove(wrz_p), 0);
    ASSERT_TRUE(file_exists_reg(ikc_p) && !file_exists_reg(wrz_p));
    ASSERT_EQ_INT(wr_book_export_ikb(c, &enc_b, dst_a, NULL), WR_ERR_CRYPTO);
    ASSERT_TRUE(!file_exists_reg(dst_a));

    /* Variant B: merge encrypted book to internal book.ikb, delete .wrz & .ikc -> WR_ERR_CRYPTO */
    ASSERT_EQ_INT(wr_book_merge_to_ikb(c, &enc_b, NULL), WR_OK);
    ASSERT_EQ_INT(remove(ikc_p), 0);
    ASSERT_TRUE(file_exists_reg(ikb_p) && !file_exists_reg(ikc_p) && !file_exists_reg(wrz_p));
    ASSERT_EQ_INT(wr_book_export_ikb(c, &enc_b, dst_b, NULL), WR_ERR_CRYPTO);
    ASSERT_TRUE(!file_exists_reg(dst_b));
    ASSERT_EQ_INT(remove(ikb_p), 0);

    /* Variant C: unpack encrypted .wrz -> .wrc, delete .wrz -> WR_ERR_CRYPTO */
    mock.network_off = false;
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &enc_b, &ch), WR_OK);
    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_wrc(c, &enc_b, 10), WR_OK);
    ASSERT_EQ_INT(remove(wrz_p), 0);
    ASSERT_TRUE(file_exists_reg(wrc_p) && !file_exists_reg(wrz_p));
    ASSERT_EQ_INT(wr_book_export_ikb(c, &enc_b, dst_c, NULL), WR_ERR_CRYPTO);
    ASSERT_TRUE(!file_exists_reg(dst_c));

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 8. Legacy <vdir>/book.epub Lookup (§2.2 Step 3), Migration & Clear Export
 * ========================================================================== */

static void test_legacy_epub_lookup_migration_and_export(void) {
    char root[] = "/tmp/wr_ikc_epub_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t clear_b = {
        .book_id = "B_CLEAR", .title = "传统EPUB归档书", .author = "明文作者",
        .cover = "https://static.reader.qq.com/cover.jpg",
        .version = 2, .format = WR_FORMAT_EPUB
    };
    wr_chapter_t chs[2] = {
        { .chapter_uid = 11, .chapter_idx = 1, .level = 1, .title = "第一章",
          .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar" },
        { .chapter_uid = 12, .chapter_idx = 2, .level = 1, .title = "第二章",
          .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar" }
    };
    ASSERT_EQ_INT(wr_store_save_catalog(c, &clear_b, chs, 2), WR_OK);

    wr_epub_writer_t *ew = NULL;
    ASSERT_EQ_INT(wr_epub_begin(c, &clear_b, 2, &ew), WR_OK);
    ASSERT_EQ_INT(wr_epub_add(ew, &chs[0]), WR_OK);
    ASSERT_EQ_INT(wr_epub_add(ew, &chs[1]), WR_OK);
    ASSERT_EQ_INT(wr_epub_finish(ew), WR_OK);

    mock.network_off = true;

    char epub_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_epub_path(c, &clear_b, epub_p, sizeof(epub_p)), WR_OK);
    ASSERT_TRUE(file_exists_reg(epub_p));

    /* Non-blocking resolver reports WR_IKC_PENDING_EPUB for present UIDs,
     * and falls through to WR_IKC_MISSING for absent UID 999 */
    wr_ikc_resolved_t res;
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &clear_b, 11, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_PENDING_EPUB);
    ASSERT_TRUE(!wr_ikc_resolved_is_ready(&res));
    ASSERT_EQ_STR(res.path, epub_p);

    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &clear_b, 999, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_MISSING);

    /* Materializer extracts uid 11 -> 11.ikc while preserving book.epub for uid 12 */
    ASSERT_EQ_INT(wr_ikb_materialize_chapter(c, &clear_b, 11, &res), WR_OK);
    ASSERT_EQ_INT(res.source, WR_IKC_SRC_IKC);
    ASSERT_TRUE(wr_ikc_resolved_is_ready(&res));
    ASSERT_EQ_INT(res.image_count, 4);
    ASSERT_TRUE((res.ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u);
    ASSERT_TRUE(file_exists_reg(epub_p));

    /* Clear legacy book.epub provides positive unencrypted provenance for wr_book_export_ikb */
    char export_p[WR_PATH_CAP];
    snprintf(export_p, sizeof(export_p), "%s/from_legacy_epub.ikb", root);
    ASSERT_EQ_INT(wr_book_export_ikb(c, &clear_b, export_p, NULL), WR_OK);
    ASSERT_TRUE(file_exists_reg(export_p));

    /* Corrupt book.epub reports WR_ERR_ARCHIVE when probing unmaterialized UID */
    char ikc12[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &clear_b, 12, ikc12, sizeof(ikc12)), WR_OK);
    ASSERT_EQ_INT(remove(ikc12), 0);
    write_stub_file(epub_p, "corrupted-legacy-book-epub");
    ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &clear_b, 12, &res), WR_ERR_ARCHIVE);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 9. Plan B P2 Single-Pass Batch Chapter Status Query Tests
 * ========================================================================== */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} mem_ikb_io_t;

static ikb_err_t mem_io_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    mem_ikb_io_t *m = (mem_ikb_io_t *)ctx;
    if (offset > (uint64_t)m->len || (uint64_t)n > (uint64_t)m->len - offset) {
        return IKB_ERR_FORMAT;
    }
    if (n > 0u) memcpy(buf, m->data + (size_t)offset, n);
    return IKB_OK;
}

static ikb_err_t mem_io_write_at(void *ctx, uint64_t offset, const void *buf, size_t n) {
    mem_ikb_io_t *m = (mem_ikb_io_t *)ctx;
    uint64_t end = offset + (uint64_t)n;
    if (end > (uint64_t)m->cap) return IKB_ERR_LIMIT;
    if (offset > (uint64_t)m->len) {
        memset(m->data + m->len, 0, (size_t)offset - m->len);
    }
    if (n > 0u) memcpy(m->data + (size_t)offset, buf, n);
    if (end > (uint64_t)m->len) m->len = (size_t)end;
    return IKB_OK;
}

static ikb_err_t mem_io_get_size(void *ctx, uint64_t *out_size) {
    mem_ikb_io_t *m = (mem_ikb_io_t *)ctx;
    *out_size = (uint64_t)m->len;
    return IKB_OK;
}

static ikb_err_t mem_io_sync(void *ctx) {
    (void)ctx;
    return IKB_OK;
}

typedef struct {
    FILE    *fp;
    uint64_t size;
} test_file_io_t;

static ikb_err_t test_fio_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    test_file_io_t *f = (test_file_io_t *)ctx;
    if (offset > f->size || (uint64_t)n > f->size - offset) return IKB_ERR_FORMAT;
    if (fseek(f->fp, (long)offset, SEEK_SET) != 0) return IKB_ERR_IO;
    if (n > 0u && fread(buf, 1u, n, f->fp) != n) return IKB_ERR_IO;
    return IKB_OK;
}

static ikb_err_t test_fio_write_at(void *ctx, uint64_t offset, const void *buf, size_t n) {
    test_file_io_t *f = (test_file_io_t *)ctx;
    if (offset > f->size) {
        if (fseek(f->fp, (long)f->size, SEEK_SET) != 0) return IKB_ERR_IO;
        uint8_t z[128] = {0};
        uint64_t gap = offset - f->size;
        while (gap > 0ull) {
            size_t take = (gap > sizeof(z)) ? sizeof(z) : (size_t)gap;
            if (fwrite(z, 1u, take, f->fp) != take) return IKB_ERR_IO;
            gap -= (uint64_t)take;
        }
        f->size = offset;
    }
    if (fseek(f->fp, (long)offset, SEEK_SET) != 0) return IKB_ERR_IO;
    if (n > 0u && fwrite(buf, 1u, n, f->fp) != n) return IKB_ERR_IO;
    if (offset + (uint64_t)n > f->size) f->size = offset + (uint64_t)n;
    return IKB_OK;
}

static ikb_err_t test_fio_get_size(void *ctx, uint64_t *out_size) {
    test_file_io_t *f = (test_file_io_t *)ctx;
    *out_size = f->size;
    return IKB_OK;
}

static ikb_err_t test_fio_sync(void *ctx) {
    test_file_io_t *f = (test_file_io_t *)ctx;
    return (fflush(f->fp) == 0) ? IKB_OK : IKB_ERR_IO;
}

static bool build_synthetic_ikb_file(const char *path,
                                     const int32_t *uids,
                                     const bool *present_mask,
                                     size_t count,
                                     const char *text_prefix) {
    wr_ensure_parent_dir(path);
    FILE *fp = fopen(path, "w+b");
    if (!fp) return false;

    test_file_io_t fctx = { .fp = fp, .size = 0ull };
    ikb_io_t dst_io = {
        .read_at = test_fio_read_at, .write_at = test_fio_write_at,
        .get_size = test_fio_get_size, .sync = test_fio_sync, .ctx = &fctx
    };
    ikb_alloc_t alloc = { test_malloc_cb, test_free_cb, NULL };

    uint8_t meta_buf[128];
    size_t meta_len = 0u;
    if (ikb_meta_append_str(meta_buf, sizeof(meta_buf), &meta_len,
                            (uint16_t)IKB_META_TITLE, "BatchBook", 9u) != IKB_OK) {
        fclose(fp);
        return false;
    }
    ikb_book_meta_buf_t mbuf = { .data = meta_buf, .size = (uint32_t)meta_len, .book_flags = 0u };

    ikb_merger_t merger;
    if (ikb_merge_begin(&merger, &dst_io, &mbuf, NULL, NULL, 0u, (uint32_t)count, &alloc) != IKB_OK) {
        fclose(fp);
        return false;
    }

    uint8_t ikc_raw[512];
    bool ok = true;
    for (size_t i = 0u; i < count; ++i) {
        if (present_mask != NULL && !present_mask[i]) {
            if (ikb_merge_add_missing(&merger, (uint32_t)uids[i], 0u) != IKB_OK) {
                ok = false;
                break;
            }
            continue;
        }
        char body[64];
        int blen = snprintf(body, sizeof(body), "%s-%d", text_prefix, (int)uids[i]);
        mem_ikb_io_t mctx = { .data = ikc_raw, .len = 0u, .cap = sizeof(ikc_raw) };
        ikb_io_t mio = {
            .read_at = mem_io_read_at, .write_at = mem_io_write_at,
            .get_size = mem_io_get_size, .sync = mem_io_sync, .ctx = &mctx
        };
        ikc_build_meta_t cm;
        memset(&cm, 0, sizeof(cm));
        cm.chapter_uid   = (uint32_t)uids[i];
        cm.flags         = IKC_FLAG_TEXT_VERBATIM;
        cm.text_codec    = IKB_CODEC_RAW;
        cm.compute_utf16 = true;
        cm.text          = body;
        cm.text_size     = (uint32_t)blen;

        ikc_header_t chdr;
        if (ikc_write(&mio, &cm, NULL, NULL, &alloc, &chdr) != IKB_OK ||
            ikb_merge_add_ikc(&merger, &mio, false) != IKB_OK) {
            ok = false;
            break;
        }
    }

    if (ok) {
        ok = (ikb_merge_finish(&merger) == IKB_OK);
    } else {
        ikb_merge_abort(&merger);
    }
    if (fclose(fp) != 0) ok = false;
    return ok;
}

typedef struct {
    const ikb_io_t *inner;
    uint32_t        total_reads;
    uint32_t        header_reads;
    uint32_t        index_reads;
    uint32_t        other_reads;
    uint64_t        index_offset;
    uint64_t        index_end;
    uint32_t        fail_on_read_num; /* 1-based; 0 disables fault injection */
    ikb_err_t       fail_err;
} spy_ikb_io_t;

static ikb_err_t spy_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    spy_ikb_io_t *s = (spy_ikb_io_t *)ctx;
    s->total_reads++;
    if (offset == 0ull && n == IKB_HEADER_SIZE) {
        s->header_reads++;
    } else if (offset >= s->index_offset && offset <= s->index_end &&
               (uint64_t)n <= s->index_end - offset) {
        s->index_reads++;
    } else {
        s->other_reads++;
    }
    if (s->fail_on_read_num > 0u && s->total_reads == s->fail_on_read_num) {
        return s->fail_err;
    }
    return s->inner->read_at(s->inner->ctx, offset, buf, n);
}

static ikb_err_t spy_get_size(void *ctx, uint64_t *out_size) {
    spy_ikb_io_t *s = (spy_ikb_io_t *)ctx;
    return s->inner->get_size(s->inner->ctx, out_size);
}

static int count_open_fds(void) {
    int n = 0;
    for (int fd = 0; fd < 256; ++fd) {
        if (fcntl(fd, F_GETFD) != -1) n++;
    }
    return n;
}

/* 9a. 1,000-chapter book.ikb-only fixture: 1 open, 1 scan, 1 header read,
 * exactly 125 index-region reads (at 256 B/8 entries), 0 body/image decodes. */
static void test_batch_1000_chapters_single_pass(void) {
    char root[] = "/tmp/wr_ikc_batch1000_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = { .network_off = true };
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "B_BIG1000", .title = "千章整书", .version = 1, .format = WR_FORMAT_EPUB
    };

    const size_t N = 1000u;
    int32_t *uids = (int32_t *)malloc(N * sizeof(int32_t));
    wr_ikc_chapter_status_t *status =
        (wr_ikc_chapter_status_t *)malloc(N * sizeof(wr_ikc_chapter_status_t));
    ASSERT_TRUE(uids != NULL && status != NULL);

    /* Deliberately permute catalog UIDs relative to numeric order (gcd(37, 1000) == 1) */
    for (size_t i = 0u; i < N; ++i) {
        uids[i] = (int32_t)(((i * 37u) % N) + 100u);
    }

    char ikb_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikb_book_path(c, &book, ikb_p, sizeof(ikb_p)), WR_OK);
    ASSERT_TRUE(build_synthetic_ikb_file(ikb_p, uids, NULL, N, "ChBody"));

    int fds_before = count_open_fds();
    wr_ikb_batch_stats_t stats = {0};
    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch(c, &book, uids, N, status, &stats), WR_OK);
    ASSERT_EQ_INT(count_open_fds(), fds_before);

    ASSERT_EQ_INT(stats.book_ikb_opens, 1);
    ASSERT_EQ_INT(stats.book_ikb_index_scans, 1);
    ASSERT_EQ_INT(stats.book_ikb_header_reads, 1);
    ASSERT_EQ_INT(stats.book_ikb_index_reads, 125); /* 1000 / 8 = 125 x 256 B reads */
    ASSERT_EQ_INT(stats.standalone_ikc_checks, 1000);

    for (size_t i = 0u; i < N; ++i) {
        ASSERT_EQ_INT(status[i].uid, uids[i]);
        ASSERT_EQ_INT(status[i].source, WR_IKC_SRC_BOOK_IKB);
        ASSERT_EQ_INT(status[i].err, WR_OK);
        ASSERT_TRUE((status[i].ikc_flags & IKC_FLAG_TEXT_VERBATIM) != 0u);
        ASSERT_TRUE(status[i].slice_size >= IKC_HEADER_SIZE);
        ASSERT_TRUE(status[i].text_raw_size > 0u);
        ASSERT_EQ_INT(status[i].image_count, 0);
    }

    /* Verify via spy ikb_io_t that ZERO chapter body/image/TOC/meta bytes are read */
    struct stat st;
    ASSERT_EQ_INT(stat(ikb_p, &st), 0);
    FILE *fp = fopen(ikb_p, "rb");
    ASSERT_TRUE(fp != NULL);
    test_file_io_t fctx = { .fp = fp, .size = (uint64_t)st.st_size };
    ikb_io_t raw_io = { .read_at = test_fio_read_at, .get_size = test_fio_get_size, .ctx = &fctx };
    ikb_reader_t tmp_rdr;
    ASSERT_EQ_INT(ikb_open(&tmp_rdr, &raw_io, NULL), IKB_OK);

    spy_ikb_io_t spy = {
        .inner = &raw_io,
        .index_offset = tmp_rdr.hdr.index_offset,
        .index_end = tmp_rdr.hdr.index_offset + (uint64_t)tmp_rdr.hdr.index_size
    };
    ikb_io_t spy_io = { .read_at = spy_read_at, .get_size = spy_get_size, .ctx = &spy };
    memset(&stats, 0, sizeof(stats));
    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_io(c, &book, uids, N, &spy_io, status, &stats), WR_OK);
    fclose(fp);

    ASSERT_EQ_INT(spy.header_reads, 1);
    ASSERT_EQ_INT(spy.index_reads, 125);
    ASSERT_EQ_INT(spy.other_reads, 0);  /* ZERO chapter body or image reads */
    ASSERT_EQ_INT(spy.total_reads, 126);

    /* Spot-check 1:1 parity against wr_ikb_resolve_chapter */
    static const size_t k_checks[] = { 0, 1, 27, 499, 999 };
    for (size_t k = 0u; k < sizeof(k_checks) / sizeof(k_checks[0]); ++k) {
        size_t idx = k_checks[k];
        wr_ikc_resolved_t single;
        ASSERT_EQ_INT(wr_ikb_resolve_chapter(c, &book, uids[idx], &single), WR_OK);
        ASSERT_EQ_INT(status[idx].source, single.source);
        ASSERT_EQ_INT(status[idx].ikc_flags, single.ikc_flags);
        ASSERT_EQ_INT(status[idx].slice_size, single.slice_size);
        ASSERT_EQ_INT(status[idx].text_raw_size, single.text_raw_size);
        ASSERT_EQ_INT(status[idx].image_count, single.image_count);
    }

    free(status);
    free(uids);
    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* 9b. Unordered catalog UIDs vs numeric UIDs: 100% parity with single-chapter resolver across
 * standalone .ikc override, book.ikb slice, missing placeholder -> epub/.wrc/.wrz/missing,
 * and corrupt / non-regular I/O errors (never misreported as WR_IKC_MISSING). */
static void test_batch_mixed_sources_unordered_parity(void) {
    char root[] = "/tmp/wr_ikc_batchmix_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "B_CLEAR", .title = "混合来源书", .version = 4, .format = WR_FORMAT_EPUB
    };

    /* Deliberately non-monotonic catalog order */
    const int32_t uids[10] = { 500, 10, 300, 20, 400, 30, 600, 40, 700, 50 };
    /* In book.ikb: 500 (overridden by .ikc), 10 (only in book.ikb), 600 (overridden by corrupt .ikc);
     * all other UIDs are missing placeholders in book.ikb! */
    const bool in_ikb[10]  = { true, true, false, false, false, false, true, false, false, false };

    char ikb_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikb_book_path(c, &book, ikb_p, sizeof(ikb_p)), WR_OK);
    ASSERT_TRUE(build_synthetic_ikb_file(ikb_p, uids, in_ikb, 10u, "OldIkb"));

    /* 500: standalone .ikc (rich chapter with 4 images) overrides book.ikb slice */
    wr_chapter_t ch500 = {
        .chapter_uid = 500, .chapter_idx = 1, .level = 1, .title = "500",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch500), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 500), WR_OK);

    /* 300: legacy book.epub contains uid 300 */
    wr_chapter_t ch300 = {
        .chapter_uid = 300, .chapter_idx = 3, .level = 1, .title = "300",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    wr_epub_writer_t *ew = NULL;
    ASSERT_EQ_INT(wr_epub_begin(c, &book, 1, &ew), WR_OK);
    ASSERT_EQ_INT(wr_epub_add(ew, &ch300), WR_OK);
    ASSERT_EQ_INT(wr_epub_finish(ew), WR_OK);

    /* 20: legacy .wrc */
    wr_chapter_t ch20 = {
        .chapter_uid = 20, .chapter_idx = 4, .level = 1, .title = "20",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_offline_save(c, &book, &ch20), WR_OK);

    /* 400: raw .wrz */
    wr_chapter_t ch400 = {
        .chapter_uid = 400, .chapter_idx = 5, .level = 1, .title = "400",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch400), WR_OK);

    /* 600: corrupt standalone .ikc (must report WR_ERR_ARCHIVE despite valid book.ikb slice) */
    char p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 600, p, sizeof(p)), WR_OK);
    write_stub_file(p, "corrupt-600-ikc");

    /* 40: corrupt .wrc (must report WR_ERR_ARCHIVE) */
    ASSERT_EQ_INT(wr_offline_path(c, &book, 40, p, sizeof(p)), WR_OK);
    write_stub_file(p, "corrupt-40-wrc");

    /* 700: corrupt .wrz (must report WR_ERR_ARCHIVE) */
    ASSERT_EQ_INT(wr_raw_chapter_path(c, &book, 700, p, sizeof(p)), WR_OK);
    write_stub_file(p, "corrupt-700-wrz-header");

    /* 50: directory planted at 50.ikc (non-regular -> WR_ERR_STORAGE, never WR_IKC_MISSING) */
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 50, p, sizeof(p)), WR_OK);
    ASSERT_TRUE(wr_ensure_parent_dir(p));
    ASSERT_EQ_INT(mkdir(p, 0755), 0);

    mock.network_off = true;

    wr_ikc_chapter_status_t batch[10];
    wr_ikb_batch_stats_t stats = {0};
    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch(c, &book, uids, 10u, batch, &stats), WR_OK);
    ASSERT_EQ_INT(stats.book_ikb_opens, 1);
    ASSERT_EQ_INT(stats.book_ikb_index_scans, 1);

    /* Verify expected status for every mixed source & error case */
    ASSERT_EQ_INT(batch[0].source, WR_IKC_SRC_IKC);       /* 500: standalone .ikc overrides book.ikb */
    ASSERT_EQ_INT(batch[0].image_count, 4);               /* came from standalone .ikc, not OldIkb! */
    ASSERT_EQ_INT(batch[1].source, WR_IKC_SRC_BOOK_IKB);  /* 10: book.ikb slice */
    ASSERT_EQ_INT(batch[2].source, WR_IKC_PENDING_EPUB);  /* 300: missing in ikb -> epub */
    ASSERT_EQ_INT(batch[3].source, WR_IKC_PENDING_WRC);   /* 20: missing in ikb -> .wrc */
    ASSERT_EQ_INT(batch[4].source, WR_IKC_PENDING_WRZ);   /* 400: missing in ikb -> .wrz */
    ASSERT_EQ_INT(batch[5].source, WR_IKC_MISSING);       /* 30: truly missing */
    ASSERT_EQ_INT(batch[5].err, WR_OK);
    ASSERT_EQ_INT(batch[6].err, WR_ERR_ARCHIVE);          /* 600: corrupt .ikc */
    ASSERT_EQ_INT(batch[7].err, WR_ERR_ARCHIVE);          /* 40: corrupt .wrc */
    ASSERT_EQ_INT(batch[8].err, WR_ERR_ARCHIVE);          /* 700: corrupt .wrz */
    ASSERT_EQ_INT(batch[9].err, WR_ERR_STORAGE);          /* 50: dir at .ikc path */

    /* Exhaustive 1:1 parity check against single-chapter wr_ikb_resolve_chapter */
    for (size_t i = 0u; i < 10u; ++i) {
        wr_ikc_resolved_t single;
        wr_err_t single_rc = wr_ikb_resolve_chapter(c, &book, uids[i], &single);
        ASSERT_EQ_INT(batch[i].uid, uids[i]);
        ASSERT_EQ_INT(batch[i].err, single_rc);
        if (single_rc == WR_OK) {
            ASSERT_EQ_INT(batch[i].source, single.source);
            if (wr_ikc_resolved_is_ready(&single)) {
                ASSERT_EQ_INT(batch[i].ikc_flags, single.ikc_flags);
                ASSERT_EQ_INT(batch[i].slice_size, single.slice_size);
                ASSERT_EQ_INT(batch[i].text_raw_size, single.text_raw_size);
                ASSERT_EQ_INT(batch[i].image_count, single.image_count);
            }
        }
    }

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* 9c. Index CRC corruption, mid-scan I/O error, FD leak check, and atomic book.ikb replacement. */
static void test_batch_crc_io_errors_and_atomic_replace(void) {
    char root[] = "/tmp/wr_ikc_batcherr_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = { .network_off = true };
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "B_ERR", .title = "故障恢复测试", .version = 1, .format = WR_FORMAT_EPUB
    };

    const size_t N = 24u; /* 3 full 256 B index chunks */
    int32_t uids[24];
    bool ed1_mask[24];
    for (size_t i = 0u; i < N; ++i) {
        uids[i] = (int32_t)(1000u - i * 10u); /* descending order */
        ed1_mask[i] = (i < 12u);              /* first 12 present, last 12 missing */
    }

    char ikb_p[WR_PATH_CAP], ikb_corrupt[WR_PATH_CAP + 8], ikb_v2[WR_PATH_CAP + 8];
    ASSERT_EQ_INT(wr_ikb_book_path(c, &book, ikb_p, sizeof(ikb_p)), WR_OK);
    snprintf(ikb_corrupt, sizeof(ikb_corrupt), "%s.corrupt", ikb_p);
    snprintf(ikb_v2, sizeof(ikb_v2), "%s.v2.tmp", ikb_p);

    ASSERT_TRUE(build_synthetic_ikb_file(ikb_p, uids, ed1_mask, N, "V1"));
    ASSERT_TRUE(copy_file_exact(ikb_p, ikb_corrupt));

    /* (a) Flip a bit inside the chapter index region (last byte of index) -> index CRC error */
    {
        struct stat st;
        ASSERT_EQ_INT(stat(ikb_corrupt, &st), 0);
        FILE *fp = fopen(ikb_corrupt, "r+b");
        ASSERT_TRUE(fp != NULL);
        test_file_io_t fctx = { .fp = fp, .size = (uint64_t)st.st_size };
        ikb_io_t raw_io = { .read_at = test_fio_read_at, .get_size = test_fio_get_size, .ctx = &fctx };
        ikb_reader_t tmp_rdr;
        ASSERT_EQ_INT(ikb_open(&tmp_rdr, &raw_io, NULL), IKB_OK);
        /* Corrupt the last entry's chapter_uid byte so CRC fails at the end of ikb_scan_index
         * (after earlier entries 0..22 were already visited into provisional results!). */
        long target_off = (long)(tmp_rdr.hdr.index_offset + (uint64_t)tmp_rdr.hdr.index_size - 20u);
        ASSERT_EQ_INT(fseek(fp, target_off, SEEK_SET), 0);
        int ch = fgetc(fp);
        ASSERT_TRUE(ch != EOF);
        ASSERT_EQ_INT(fseek(fp, target_off, SEEK_SET), 0);
        ASSERT_TRUE(fputc(ch ^ 0x01, fp) != EOF);
        fclose(fp);
    }

    char ikb_good_bak[WR_PATH_CAP + 8];
    snprintf(ikb_good_bak, sizeof(ikb_good_bak), "%s.good", ikb_p);
    ASSERT_EQ_INT(rename(ikb_p, ikb_good_bak), 0);
    ASSERT_EQ_INT(rename(ikb_corrupt, ikb_p), 0);

    wr_ikc_chapter_status_t status[24];
    for (size_t i = 0u; i < N; ++i) {
        /* Canary values that must be wiped on failure */
        status[i].uid = 99999;
        status[i].source = WR_IKC_SRC_BOOK_IKB;
        status[i].err = WR_OK;
        status[i].slice_size = 1234;
    }

    int fds_before = count_open_fds();
    wr_ikb_batch_stats_t stats = {0};
    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch(c, &book, uids, N, status, &stats), WR_ERR_ARCHIVE);
    ASSERT_EQ_INT(count_open_fds(), fds_before); /* handle released! */
    ASSERT_EQ_INT(stats.book_ikb_opens, 1);
    ASSERT_EQ_INT(stats.book_ikb_index_scans, 1);
    for (size_t i = 0u; i < N; ++i) {
        ASSERT_EQ_INT(status[i].uid, uids[i]);
        ASSERT_EQ_INT(status[i].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(status[i].err, WR_ERR_ARCHIVE);
        ASSERT_EQ_INT(status[i].slice_size, 0);
    }

    /* Restore valid Edition 1 book.ikb */
    ASSERT_EQ_INT(rename(ikb_good_bak, ikb_p), 0);

    /* (b) Mid-scan I/O error: allow header (#1) + first index chunk (#2, visits entries 0..7),
     * then return IKB_ERR_IO on chunk #3! Must return WR_ERR_STORAGE with zero partial results. */
    {
        struct stat st;
        ASSERT_EQ_INT(stat(ikb_p, &st), 0);
        FILE *fp = fopen(ikb_p, "rb");
        ASSERT_TRUE(fp != NULL);
        test_file_io_t fctx = { .fp = fp, .size = (uint64_t)st.st_size };
        ikb_io_t raw_io = { .read_at = test_fio_read_at, .get_size = test_fio_get_size, .ctx = &fctx };
        ikb_reader_t tmp_rdr;
        ASSERT_EQ_INT(ikb_open(&tmp_rdr, &raw_io, NULL), IKB_OK);

        spy_ikb_io_t spy = {
            .inner = &raw_io,
            .index_offset = tmp_rdr.hdr.index_offset,
            .index_end = tmp_rdr.hdr.index_offset + (uint64_t)tmp_rdr.hdr.index_size,
            .fail_on_read_num = 3u, /* read #1=hdr, #2=index[0..7], #3=index[8..15] -> FAIL */
            .fail_err = IKB_ERR_IO
        };
        ikb_io_t spy_io = { .read_at = spy_read_at, .get_size = spy_get_size, .ctx = &spy };
        for (size_t i = 0u; i < N; ++i) {
            status[i].source = WR_IKC_SRC_BOOK_IKB;
            status[i].err = WR_OK;
        }
        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_io(c, &book, uids, N, &spy_io, status, &stats),
                      WR_ERR_STORAGE);
        fclose(fp);
        for (size_t i = 0u; i < N; ++i) {
            ASSERT_EQ_INT(status[i].source, WR_IKC_MISSING);
            ASSERT_EQ_INT(status[i].err, WR_ERR_STORAGE);
            ASSERT_EQ_INT(status[i].slice_size, 0);
        }
    }

    /* (c) Edition 1 query -> atomic rename to Edition 2 -> re-query immediately reads Edition 2! */
    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch(c, &book, uids, N, status, &stats), WR_OK);
    ASSERT_EQ_INT(count_open_fds(), fds_before);
    uint32_t v1_text0 = status[0].text_raw_size;
    for (size_t i = 0u; i < 12u; ++i) {
        ASSERT_EQ_INT(status[i].source, WR_IKC_SRC_BOOK_IKB);
        ASSERT_EQ_INT(status[i].err, WR_OK);
    }
    for (size_t i = 12u; i < N; ++i) {
        ASSERT_EQ_INT(status[i].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(status[i].err, WR_OK);
    }

    /* Atomically replace book.ikb with Edition 2 (all 24 chapters present, longer text) */
    ASSERT_TRUE(build_synthetic_ikb_file(ikb_v2, uids, NULL, N, "EditionTwoMuchLongerBody"));
    ASSERT_EQ_INT(rename(ikb_v2, ikb_p), 0);

    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch(c, &book, uids, N, status, &stats), WR_OK);
    ASSERT_EQ_INT(count_open_fds(), fds_before);
    ASSERT_TRUE(status[0].text_raw_size > v1_text0);
    for (size_t i = 0u; i < N; ++i) {
        ASSERT_EQ_INT(status[i].source, WR_IKC_SRC_BOOK_IKB);
        ASSERT_EQ_INT(status[i].err, WR_OK);
    }

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 10. Plan B Round-2 P1-2 (WR_WITH_IKB=ON): UTF-16 -> UTF-8 Offset Conversion,
 *     Chinese (600 -> 1187), ASCII, Surrogate Pairs, Restart & Transient Retry
 * ========================================================================== */

static bool write_verbatim_standalone_ikc(const char *path, int32_t uid,
                                          const char *text, size_t text_len) {
    wr_ensure_parent_dir(path);
    FILE *fp = fopen(path, "w+b");
    if (!fp) return false;

    test_file_io_t fctx = { .fp = fp, .size = 0ull };
    ikb_io_t io = {
        .read_at = test_fio_read_at, .write_at = test_fio_write_at,
        .get_size = test_fio_get_size, .sync = test_fio_sync, .ctx = &fctx
    };
    ikb_alloc_t alloc = { test_malloc_cb, test_free_cb, NULL };

    ikc_build_meta_t cm;
    memset(&cm, 0, sizeof(cm));
    cm.chapter_uid   = (uint32_t)uid;
    cm.flags         = IKC_FLAG_TEXT_VERBATIM;
    cm.text_codec    = IKB_CODEC_RAW;
    cm.compute_utf16 = true;
    cm.text          = text;
    cm.text_size     = (uint32_t)text_len;

    ikc_header_t chdr;
    bool ok = (ikc_write(&io, &cm, NULL, NULL, &alloc, &chdr) == IKB_OK);
    if (fclose(fp) != 0) ok = false;
    return ok;
}

static wr_client_t *create_ikc_client(wr_hal_t *hal, const char *root) {
    wr_client_t *c = wr_client_create(hal, NULL);
    if (!c) return NULL;
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    if (wr_client_set_session(c, &sess) != WR_OK ||
        wr_client_set_cache_dir(c, root) != WR_OK) {
        wr_client_destroy(c);
        return NULL;
    }
    return c;
}

static void test_p1_2_ikb_utf16_conversion_restart_and_retry(void) {
    char root[] = "/tmp/wr_ikc_p12_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = { .network_off = true };
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);

    /* (a) Chinese + ASCII sample where UTF-16 offset 600 == exact UTF-8 byte offset 1187:
     * 293 x "汉" (3 B, 1 u16) + 1 x "·" (U+00B7: 2 B, 1 u16) + 306 x 'a' (1 B, 1 u16)
     * => 293 + 1 + 306 = 600 UTF-16 code units; 879 + 2 + 306 = 1187 UTF-8 bytes! */
    wr_buf_t zh_buf;
    wr_buf_init(&zh_buf, NULL, 4096);
    for (int i = 0; i < 293; ++i) ASSERT_TRUE(wr_buf_append(&zh_buf, "\xE6\xB1\x89", 3u));
    ASSERT_TRUE(wr_buf_append(&zh_buf, "\xC2\xB7", 2u));
    for (int i = 0; i < 306; ++i) ASSERT_TRUE(wr_buf_append(&zh_buf, "a", 1u));
    ASSERT_EQ_INT((int)zh_buf.len, 1187);
    /* Append tail content after offset 600 so offset 600 is mid-chapter */
    for (int i = 0; i < 80; ++i) ASSERT_TRUE(wr_buf_append(&zh_buf, "\xE5\xAD\x97", 3u));

    wr_book_t zh_book = {
        .book_id = "B_ZH1187", .title = "中文对照样本", .version = 1, .format = WR_FORMAT_EPUB
    };
    wr_progress_t cloud_600 = {
        .present = true, .chapter_uid = 102, .chapter_idx = 2,
        .chapter_offset = 600, .percent = 30, .updated = 1735600000LL
    };

    /* 1. Adopt cloud 600 before chapter 102 is unpacked */
    wr_sync_record_t rec = {0};
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, zh_book.book_id, zh_book.version, NULL, &cloud_600, &rec),
                  WR_OK);
    ASSERT_TRUE(wr_sync_record_has_pending_cloud_target(&rec));
    ASSERT_TRUE(!wr_sync_record_has_local_position(&rec));

    /* 2. Restart client: conversion fails while chapter 102 is still missing; pending target stays */
    wr_client_destroy(c);
    c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);

    wr_position_t pos = {0};
    ASSERT_EQ_INT(wr_sync_load_position(c, zh_book.book_id, zh_book.version, &pos), WR_ERR_STORAGE);
    ASSERT_EQ_INT(wr_sync_load_record(c, zh_book.book_id, zh_book.version, &rec), WR_OK);
    ASSERT_TRUE(wr_sync_record_has_pending_cloud_target(&rec));

    uint32_t u8_off = 0u;
    ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &zh_book, 102, rec.base.chapter_offset, &u8_off),
                  WR_ERR_STORAGE);

    /* 3. Unpack chapter 102 to standalone .ikc, then simulate transient save failure (.wrq.tmp dir) */
    char ikc_p[WR_PATH_CAP], wrq_p[WR_PATH_CAP], wrq_tmp[WR_PATH_CAP + 8];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &zh_book, 102, ikc_p, sizeof(ikc_p)), WR_OK);
    ASSERT_TRUE(write_verbatim_standalone_ikc(ikc_p, 102, (const char *)zh_buf.data, zh_buf.len));

    ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &zh_book, 102, 600, &u8_off), WR_OK);
    ASSERT_EQ_INT(u8_off, 1187);
    int32_t u16_back = -1;
    ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &zh_book, 102, u8_off, &u16_back), WR_OK);
    ASSERT_EQ_INT(u16_back, 600);

    wr_position_t pos_1187 = {
        .uid = 102, .offset = u8_off,
        .chapter = 2, .chapters = 10, .page = 1, .pages = 10,
        .sequence = 0, .updated = 1735600000LL
    };
    ASSERT_EQ_INT(wr_store_progress_path(c, zh_book.book_id, zh_book.version, "wrq",
                                         wrq_p, sizeof(wrq_p)), WR_OK);
    snprintf(wrq_tmp, sizeof(wrq_tmp), "%s.tmp", wrq_p);
    ASSERT_EQ_INT(mkdir(wrq_tmp, 0755), 0); /* causes fopen(.wrq.tmp, "wb") -> EISDIR */
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, zh_book.book_id, zh_book.version, &pos_1187, &cloud_600, &rec),
                  WR_ERR_STORAGE);
    ASSERT_EQ_INT(rmdir(wrq_tmp), 0);

    /* Pending WRQ2 survived the transient save failure, so retry succeeds! */
    ASSERT_EQ_INT(wr_sync_load_record(c, zh_book.book_id, zh_book.version, &rec), WR_OK);
    ASSERT_TRUE(wr_sync_record_has_pending_cloud_target(&rec));
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, zh_book.book_id, zh_book.version, &pos_1187, &cloud_600, &rec),
                  WR_OK);

    /* 4. Restart again: restored position is exact byte 1187, base=600, known=true, pending/blocked=false */
    wr_client_destroy(c);
    c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);

    ASSERT_EQ_INT(wr_sync_load_position(c, zh_book.book_id, zh_book.version, &pos), WR_OK);
    ASSERT_EQ_INT(pos.uid, 102);
    ASSERT_EQ_INT(pos.offset, 1187);
    ASSERT_EQ_INT(wr_sync_load_record(c, zh_book.book_id, zh_book.version, &rec), WR_OK);
    ASSERT_TRUE(wr_sync_record_has_local_position(&rec));
    ASSERT_TRUE(!wr_sync_record_has_pending_cloud_target(&rec));
    ASSERT_TRUE(rec.known && !rec.pending && !rec.blocked);
    ASSERT_EQ_INT(rec.base.chapter_offset, 600);
    ASSERT_EQ_INT(rec.units, 600);
    ASSERT_EQ_INT(rec.local.offset, 1187);
    wr_buf_free(&zh_buf);

    /* (b) Pure ASCII sample: UTF-16 600 -> UTF-8 600, distinct before & after conversion */
    wr_book_t asc_book = {
        .book_id = "B_ASC600", .title = "ASCII", .version = 1, .format = WR_FORMAT_EPUB
    };
    char asc_text[800];
    memset(asc_text, 'X', sizeof(asc_text));
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, asc_book.book_id, asc_book.version, NULL, &cloud_600, &rec),
                  WR_OK);
    ASSERT_TRUE(wr_sync_record_has_pending_cloud_target(&rec));
    ASSERT_EQ_INT(wr_sync_load_position(c, asc_book.book_id, asc_book.version, &pos), WR_ERR_STORAGE);

    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &asc_book, 102, ikc_p, sizeof(ikc_p)), WR_OK);
    ASSERT_TRUE(write_verbatim_standalone_ikc(ikc_p, 102, asc_text, sizeof(asc_text)));
    ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &asc_book, 102, 600, &u8_off), WR_OK);
    ASSERT_EQ_INT(u8_off, 600);
    ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &asc_book, 102, 600, &u16_back), WR_OK);
    ASSERT_EQ_INT(u16_back, 600);

    wr_position_t pos_asc = {
        .uid = 102, .offset = u8_off,
        .chapter = 2, .chapters = 10, .page = 1, .pages = 10,
        .sequence = 0, .updated = 1735600000LL
    };
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, asc_book.book_id, asc_book.version, &pos_asc, &cloud_600, &rec),
                  WR_OK);
    wr_client_destroy(c);
    c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ_INT(wr_sync_load_position(c, asc_book.book_id, asc_book.version, &pos), WR_OK);
    ASSERT_EQ_INT(pos.offset, 600);
    ASSERT_EQ_INT(wr_sync_load_record(c, asc_book.book_id, asc_book.version, &rec), WR_OK);
    ASSERT_TRUE(wr_sync_record_has_local_position(&rec));
    ASSERT_TRUE(!wr_sync_record_has_pending_cloud_target(&rec));

    /* (c) Surrogate-pair sample (astral U+1F4DA "📚": 4 UTF-8 bytes, 2 UTF-16 code units):
     * 100 x "📚" (400 B, 200 u16) + 200 x "汉" (600 B, 200 u16) + 200 x 'b' (200 B, 200 u16)
     * => UTF-16 600 maps to exact UTF-8 byte 1200; and UTF-16 199 (mid-surrogate of 100th 📚)
     * snaps safely to scalar start byte 396 (UTF-16 198) without splitting UTF-8! */
    wr_book_t sur_book = {
        .book_id = "B_SURR", .title = "代理对样本", .version = 1, .format = WR_FORMAT_EPUB
    };
    wr_buf_t sur_buf;
    wr_buf_init(&sur_buf, NULL, 2048);
    for (int i = 0; i < 100; ++i) ASSERT_TRUE(wr_buf_append(&sur_buf, "\xF0\x9F\x93\x9A", 4u));
    for (int i = 0; i < 200; ++i) ASSERT_TRUE(wr_buf_append(&sur_buf, "\xE6\xB1\x89", 3u));
    for (int i = 0; i < 200; ++i) ASSERT_TRUE(wr_buf_append(&sur_buf, "b", 1u));
    ASSERT_EQ_INT((int)sur_buf.len, 1200);
    ASSERT_TRUE(wr_buf_append(&sur_buf, "\xF0\x9F\x93\x9A""tail", 8u));

    /* Cover explicit resolve_use_cloud(NULL) -> restart -> convert -> commit -> restart */
    wr_sync_record_t pending_local = {
        .local = {
            .uid = 101, .offset = 50, .chapter = 1, .chapters = 10,
            .page = 1, .pages = 5, .sequence = 1, .updated = 1735590000LL
        },
        .units = 25, .chapter_idx = 1, .chapter_progress = 10,
        .book_progress = 5, .reading_time = 20,
        .pending = true, .blocked = true, .known = true,
        .base = { .present = true, .chapter_uid = 101, .chapter_idx = 1, .chapter_offset = 10 }
    };
    ASSERT_EQ_INT(wr_sync_save_record(c, sur_book.book_id, sur_book.version, &pending_local, true), WR_OK);
    ASSERT_EQ_INT(wr_sync_resolve_use_cloud(c, sur_book.book_id, sur_book.version, NULL, &cloud_600, &rec),
                  WR_OK);
    ASSERT_TRUE(wr_sync_record_has_pending_cloud_target(&rec));

    wr_client_destroy(c);
    c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);

    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &sur_book, 102, ikc_p, sizeof(ikc_p)), WR_OK);
    ASSERT_TRUE(write_verbatim_standalone_ikc(ikc_p, 102, (const char *)sur_buf.data, sur_buf.len));

    /* Mid-surrogate offset 199 snaps to scalar start 396 (UTF-16 198) */
    uint32_t snap_u8 = 0u;
    ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &sur_book, 102, 199, &snap_u8), WR_OK);
    ASSERT_EQ_INT(snap_u8, 396);
    ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &sur_book, 102, snap_u8, &u16_back), WR_OK);
    ASSERT_EQ_INT(u16_back, 198);

    /* Exact target UTF-16 600 -> UTF-8 1200 */
    ASSERT_EQ_INT(wr_ikb_chapter_utf16_to_utf8(c, &sur_book, 102, 600, &u8_off), WR_OK);
    ASSERT_EQ_INT(u8_off, 1200);
    ASSERT_EQ_INT(wr_ikb_chapter_utf8_to_utf16(c, &sur_book, 102, u8_off, &u16_back), WR_OK);
    ASSERT_EQ_INT(u16_back, 600);

    wr_position_t pos_sur = {
        .uid = 102, .offset = u8_off,
        .chapter = 2, .chapters = 10, .page = 1, .pages = 10,
        .sequence = 0, .updated = 1735600000LL
    };
    ASSERT_EQ_INT(wr_sync_resolve_use_cloud(c, sur_book.book_id, sur_book.version, &pos_sur, &cloud_600, &rec),
                  WR_OK);
    wr_client_destroy(c);
    c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);
    ASSERT_EQ_INT(wr_sync_load_position(c, sur_book.book_id, sur_book.version, &pos), WR_OK);
    ASSERT_EQ_INT(pos.uid, 102);
    ASSERT_EQ_INT(pos.offset, 1200);
    ASSERT_EQ_INT(wr_sync_load_record(c, sur_book.book_id, sur_book.version, &rec), WR_OK);
    ASSERT_TRUE(wr_sync_record_has_local_position(&rec));
    ASSERT_TRUE(!wr_sync_record_has_pending_cloud_target(&rec));
    ASSERT_TRUE(rec.known && !rec.pending && !rec.blocked);
    ASSERT_EQ_INT(rec.base.chapter_offset, 600);
    wr_buf_free(&sur_buf);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 11. Plan B Round-2 P2-1: Corrupt book.ikb vs Standalone .ikc Isolation (_ex)
 * ========================================================================== */

static void test_p2_1_batch_ex_corrupt_ikb_standalone_isolation(void) {
    char root[] = "/tmp/wr_ikc_p21_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);

    wr_book_t book = {
        .book_id = "B_CLEAR", .title = "P2-1隔离书", .version = 7, .format = WR_FORMAT_EPUB
    };

    /* 7-chapter mixed fixture:
     * 101: normal standalone .ikc (ready, all images present)
     * 102: absent locally (missing placeholder in book.ikb)
     * 103: standalone .ikc with IKC_FLAG_HAS_MISSING_IMAGES
     * 104: ONLY in book.ikb (plus extra filler UIDs so index spans >= 2 chunks for mid-scan IO)
     * 105: raw .wrz only
     * 106: legacy .wrc only
     * 107: corrupt standalone .ikc */
    const int32_t query_uids[7] = { 101, 102, 103, 104, 105, 106, 107 };

    /* Build an intact 16-entry book.ikb (2 full 256 B index chunks):
     * entry 3 = UID 104 (present in chunk 0 so mid-scan IO error on chunk 1 AND CRC error at
     * chunk 1 both happen AFTER UID 104 has already been tentatively matched!). */
    int32_t ikb_uids[16];
    bool    ikb_present[16];
    for (int i = 0; i < 7; ++i) {
        ikb_uids[i]    = query_uids[i];
        ikb_present[i] = (query_uids[i] == 104);
    }
    for (int i = 7; i < 16; ++i) {
        ikb_uids[i]    = 200 + i;
        ikb_present[i] = true;
    }

    char ikb_p[WR_PATH_CAP], ikb_good[WR_PATH_CAP + 12];
    ASSERT_EQ_INT(wr_ikb_book_path(c, &book, ikb_p, sizeof(ikb_p)), WR_OK);
    snprintf(ikb_good, sizeof(ikb_good), "%s.good", ikb_p);
    ASSERT_TRUE(build_synthetic_ikb_file(ikb_good, ikb_uids, ikb_present, 16u, "GoodIkb"));

    /* 101: normal standalone .ikc */
    wr_chapter_t ch101 = {
        .chapter_uid = 101, .chapter_idx = 1, .level = 1, .title = "101",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch101), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 101), WR_OK);

    /* 103: standalone .ikc with missing TAR image (clear image cache entry first so TAR fails) */
    char img_dir[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_account_dir(c, img_dir, sizeof(img_dir)), WR_OK);
    /* Remove cached tar_fig.jpg by deleting account cache/img so 103 misses tar image */
    char cache_img[WR_PATH_CAP + 16];
    snprintf(cache_img, sizeof(cache_img), "%s/cache/img", img_dir);
    ASSERT_EQ_INT(rm_rf(cache_img), 0);
    mock.block_tar_dl = true;
    wr_chapter_t ch103 = {
        .chapter_uid = 103, .chapter_idx = 3, .level = 1, .title = "103",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch103), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 103), WR_OK);
    mock.block_tar_dl = false;

    /* 105: raw .wrz only */
    wr_chapter_t ch105 = {
        .chapter_uid = 105, .chapter_idx = 5, .level = 1, .title = "105",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch105), WR_OK);

    /* 106: legacy .wrc only */
    wr_chapter_t ch106 = {
        .chapter_uid = 106, .chapter_idx = 6, .level = 1, .title = "106",
        .tar = "https://res.weread.qq.com/wrco/ch_imgs.tar"
    };
    ASSERT_EQ_INT(wr_offline_save(c, &book, &ch106), WR_OK);

    /* 107: corrupt standalone .ikc */
    char ikc107[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_ikc_chapter_path(c, &book, 107, ikc107, sizeof(ikc107)), WR_OK);
    write_stub_file(ikc107, "corrupt-107-standalone");

    mock.network_off = true;
    int fds_before = count_open_fds();

    /* Mode 1: Corrupt book.ikb header -> WR_ERR_ARCHIVE */
    write_stub_file(ikb_p, "BAD_IKB_HEADER_CORRUPT_BYTES_0123456789");
    {
        wr_ikc_chapter_status_t st_orig[7], st_ex[7];
        wr_ikb_batch_stats_t stats_orig = {0}, stats_ex = {0};
        wr_ikb_batch_report_t rep = {0};

        /* Original transactional API still fails whole batch with zero partial publish */
        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch(c, &book, query_uids, 7u, st_orig, &stats_orig),
                      WR_ERR_ARCHIVE);
        ASSERT_EQ_INT(count_open_fds(), fds_before);
        ASSERT_EQ_INT(stats_orig.book_ikb_opens, 1);
        for (size_t i = 0u; i < 7u; ++i) {
            ASSERT_EQ_INT(st_orig[i].source, WR_IKC_MISSING);
            ASSERT_EQ_INT(st_orig[i].err, WR_ERR_ARCHIVE);
            ASSERT_EQ_INT(st_orig[i].slice_size, 0);
        }

        /* Extended API preserves verified standalone 101/103/107 and reports book.ikb error */
        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_ex(c, &book, query_uids, 7u, NULL,
                                                       st_ex, &stats_ex, &rep),
                      WR_OK);
        ASSERT_EQ_INT(count_open_fds(), fds_before);
        ASSERT_EQ_INT(stats_ex.book_ikb_opens, 1); /* ZERO per-UID reopen! */
        ASSERT_EQ_INT(rep.book_ikb_err, WR_ERR_ARCHIVE);
        ASSERT_TRUE(rep.book_ikb_present);
        ASSERT_TRUE(!rep.book_ikb_verified);
        ASSERT_EQ_INT(rep.standalone_resolved, 3);

        ASSERT_EQ_INT(st_ex[0].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[0].err, WR_OK);
        ASSERT_TRUE((st_ex[0].ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u);
        ASSERT_EQ_INT(st_ex[2].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[2].err, WR_OK);
        ASSERT_TRUE((st_ex[2].ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);
        ASSERT_EQ_INT(st_ex[6].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_ex[6].err, WR_ERR_ARCHIVE);

        /* 104 (book.ikb-only) and 102/105/106 must NOT be ready or missing-with-WR_OK */
        const size_t ikb_affected[4] = { 1u, 3u, 4u, 5u };
        for (size_t k = 0u; k < 4u; ++k) {
            size_t idx = ikb_affected[k];
            ASSERT_EQ_INT(st_ex[idx].source, WR_IKC_MISSING);
            ASSERT_EQ_INT(st_ex[idx].err, WR_ERR_ARCHIVE);
            ASSERT_EQ_INT(st_ex[idx].slice_size, 0);
            ASSERT_EQ_INT(st_ex[idx].ikc_flags, 0);
            ASSERT_EQ_INT(st_ex[idx].text_raw_size, 0);
            ASSERT_EQ_INT(st_ex[idx].image_count, 0);
        }

        /* 101 actually opens & reads cleanly, and every UID matches single-chapter resolver */
        wr_ikb_stdio_chapter_t sch;
        ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &book, 101, NULL, &sch), WR_OK);
        ASSERT_EQ_INT(sch.source, WR_IKC_SRC_IKC);
        wr_ikb_close_stdio_chapter(&sch);

        for (size_t i = 0u; i < 7u; ++i) {
            wr_ikc_resolved_t single;
            wr_err_t src = wr_ikb_resolve_chapter(c, &book, query_uids[i], &single);
            ASSERT_EQ_INT(st_ex[i].err, src);
            if (src == WR_OK) ASSERT_EQ_INT(st_ex[i].source, single.source);
        }
    }

    /* Mode 2: Corrupt book.ikb index CRC at chunk 1 (AFTER UID 104 was visited in chunk 0!) */
    ASSERT_TRUE(copy_file_exact(ikb_good, ikb_p));
    {
        struct stat st;
        ASSERT_EQ_INT(stat(ikb_p, &st), 0);
        FILE *fp = fopen(ikb_p, "r+b");
        ASSERT_TRUE(fp != NULL);
        test_file_io_t fctx = { .fp = fp, .size = (uint64_t)st.st_size };
        ikb_io_t raw_io = { .read_at = test_fio_read_at, .get_size = test_fio_get_size, .ctx = &fctx };
        ikb_reader_t tmp_rdr;
        ASSERT_EQ_INT(ikb_open(&tmp_rdr, &raw_io, NULL), IKB_OK);
        long flip_off = (long)(tmp_rdr.hdr.index_offset + (uint64_t)tmp_rdr.hdr.index_size - 20u);
        ASSERT_EQ_INT(fseek(fp, flip_off, SEEK_SET), 0);
        int ch = fgetc(fp);
        ASSERT_TRUE(ch != EOF);
        ASSERT_EQ_INT(fseek(fp, flip_off, SEEK_SET), 0);
        ASSERT_TRUE(fputc(ch ^ 0x01, fp) != EOF);
        fclose(fp);
    }
    {
        wr_ikc_chapter_status_t st_orig[7], st_ex[7];
        wr_ikb_batch_stats_t stats_orig = {0}, stats_ex = {0};
        wr_ikb_batch_report_t rep = {0};

        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch(c, &book, query_uids, 7u, st_orig, &stats_orig),
                      WR_ERR_ARCHIVE);
        ASSERT_EQ_INT(count_open_fds(), fds_before);
        ASSERT_EQ_INT(st_orig[0].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_orig[3].source, WR_IKC_MISSING);

        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_ex(c, &book, query_uids, 7u, NULL,
                                                       st_ex, &stats_ex, &rep),
                      WR_OK);
        ASSERT_EQ_INT(count_open_fds(), fds_before);
        ASSERT_EQ_INT(stats_ex.book_ikb_opens, 1);
        ASSERT_EQ_INT(stats_ex.book_ikb_index_scans, 1);
        ASSERT_EQ_INT(rep.book_ikb_err, WR_ERR_ARCHIVE);
        ASSERT_TRUE(rep.book_ikb_present && !rep.book_ikb_verified);
        ASSERT_EQ_INT(rep.standalone_resolved, 3);

        ASSERT_EQ_INT(st_ex[0].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[0].err, WR_OK);
        ASSERT_EQ_INT(st_ex[2].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[2].err, WR_OK);
        ASSERT_TRUE((st_ex[2].ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);
        /* Tentative slice for 104 MUST be discarded completely! */
        ASSERT_EQ_INT(st_ex[3].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_ex[3].err, WR_ERR_ARCHIVE);
        ASSERT_EQ_INT(st_ex[3].slice_size, 0);
        ASSERT_EQ_INT(st_ex[3].text_raw_size, 0);
        ASSERT_EQ_INT(st_ex[3].ikc_flags, 0);
    }

    /* Mode 3: Mid-scan I/O error on chunk 1 (read #3) AFTER UID 104 visited in chunk 0 (read #2) */
    {
        struct stat st;
        ASSERT_EQ_INT(stat(ikb_good, &st), 0);
        FILE *fp = fopen(ikb_good, "rb");
        ASSERT_TRUE(fp != NULL);
        test_file_io_t fctx = { .fp = fp, .size = (uint64_t)st.st_size };
        ikb_io_t raw_io = { .read_at = test_fio_read_at, .get_size = test_fio_get_size, .ctx = &fctx };
        ikb_reader_t tmp_rdr;
        ASSERT_EQ_INT(ikb_open(&tmp_rdr, &raw_io, NULL), IKB_OK);

        spy_ikb_io_t spy1 = {
            .inner = &raw_io,
            .index_offset = tmp_rdr.hdr.index_offset,
            .index_end = tmp_rdr.hdr.index_offset + (uint64_t)tmp_rdr.hdr.index_size,
            .fail_on_read_num = 3u,
            .fail_err = IKB_ERR_IO
        };
        ikb_io_t spy_io1 = { .read_at = spy_read_at, .get_size = spy_get_size, .ctx = &spy1 };
        wr_ikc_chapter_status_t st_orig[7], st_ex[7];
        wr_ikb_batch_stats_t stats_orig = {0}, stats_ex = {0};
        wr_ikb_batch_report_t rep = {0};

        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_io(c, &book, query_uids, 7u, &spy_io1,
                                                       st_orig, &stats_orig),
                      WR_ERR_STORAGE);
        ASSERT_EQ_INT(st_orig[0].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_orig[0].err, WR_ERR_STORAGE);
        ASSERT_EQ_INT(st_orig[3].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_orig[3].err, WR_ERR_STORAGE);

        spy_ikb_io_t spy2 = {
            .inner = &raw_io,
            .index_offset = tmp_rdr.hdr.index_offset,
            .index_end = tmp_rdr.hdr.index_offset + (uint64_t)tmp_rdr.hdr.index_size,
            .fail_on_read_num = 3u,
            .fail_err = IKB_ERR_IO
        };
        ikb_io_t spy_io2 = { .read_at = spy_read_at, .get_size = spy_get_size, .ctx = &spy2 };
        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_ex(c, &book, query_uids, 7u, &spy_io2,
                                                       st_ex, &stats_ex, &rep),
                      WR_OK);
        fclose(fp);

        ASSERT_EQ_INT(stats_ex.book_ikb_opens, 1);
        ASSERT_EQ_INT(rep.book_ikb_err, WR_ERR_STORAGE);
        ASSERT_TRUE(rep.book_ikb_present && !rep.book_ikb_verified);
        ASSERT_EQ_INT(rep.standalone_resolved, 3);
        ASSERT_EQ_INT(st_ex[0].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[0].err, WR_OK);
        ASSERT_EQ_INT(st_ex[2].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[2].err, WR_OK);
        ASSERT_EQ_INT(st_ex[3].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_ex[3].err, WR_ERR_STORAGE);
        ASSERT_EQ_INT(st_ex[3].slice_size, 0);
        ASSERT_EQ_INT(st_ex[6].err, WR_ERR_ARCHIVE);
    }

    /* Mode 4: Atomic replace with intact book.ikb restores 104 + pending .wrz/.wrc/missing */
    ASSERT_EQ_INT(rename(ikb_good, ikb_p), 0);
    {
        wr_ikc_chapter_status_t st_ex[7];
        wr_ikb_batch_stats_t stats_ex = {0};
        wr_ikb_batch_report_t rep = {0};

        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_ex(c, &book, query_uids, 7u, NULL,
                                                       st_ex, &stats_ex, &rep),
                      WR_OK);
        ASSERT_EQ_INT(count_open_fds(), fds_before);
        ASSERT_EQ_INT(stats_ex.book_ikb_opens, 1);
        ASSERT_EQ_INT(stats_ex.book_ikb_index_scans, 1);
        ASSERT_EQ_INT(rep.book_ikb_err, WR_OK);
        ASSERT_TRUE(rep.book_ikb_present && rep.book_ikb_verified);
        ASSERT_EQ_INT(rep.standalone_resolved, 3);

        ASSERT_EQ_INT(st_ex[0].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[0].err, WR_OK);
        ASSERT_EQ_INT(st_ex[1].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_ex[1].err, WR_OK);
        ASSERT_EQ_INT(st_ex[2].source, WR_IKC_SRC_IKC);
        ASSERT_EQ_INT(st_ex[2].err, WR_OK);
        ASSERT_TRUE((st_ex[2].ikc_flags & IKC_FLAG_HAS_MISSING_IMAGES) != 0u);
        ASSERT_EQ_INT(st_ex[3].source, WR_IKC_SRC_BOOK_IKB);
        ASSERT_EQ_INT(st_ex[3].err, WR_OK);
        ASSERT_TRUE(st_ex[3].slice_size >= IKC_HEADER_SIZE);
        ASSERT_EQ_INT(st_ex[4].source, WR_IKC_PENDING_WRZ);
        ASSERT_EQ_INT(st_ex[4].err, WR_OK);
        ASSERT_EQ_INT(st_ex[5].source, WR_IKC_PENDING_WRC);
        ASSERT_EQ_INT(st_ex[5].err, WR_OK);
        ASSERT_EQ_INT(st_ex[6].source, WR_IKC_MISSING);
        ASSERT_EQ_INT(st_ex[6].err, WR_ERR_ARCHIVE);
    }

    /* Also confirm 1,000-chapter scan via _ex still takes 1 open, 1 scan, 125 index reads */
    {
        wr_book_t big = { .book_id = "B_BIG1000_EX", .title = "千章EX", .version = 1, .format = WR_FORMAT_EPUB };
        const size_t N = 1000u;
        int32_t *uids = (int32_t *)malloc(N * sizeof(int32_t));
        wr_ikc_chapter_status_t *st = (wr_ikc_chapter_status_t *)malloc(N * sizeof(*st));
        ASSERT_TRUE(uids != NULL && st != NULL);
        for (size_t i = 0u; i < N; ++i) uids[i] = (int32_t)(i + 1u);
        char big_p[WR_PATH_CAP];
        ASSERT_EQ_INT(wr_ikb_book_path(c, &big, big_p, sizeof(big_p)), WR_OK);
        ASSERT_TRUE(build_synthetic_ikb_file(big_p, uids, NULL, N, "Ex1000"));

        wr_ikb_batch_stats_t bstats = {0};
        wr_ikb_batch_report_t brep = {0};
        ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_ex(c, &big, uids, N, NULL, st, &bstats, &brep),
                      WR_OK);
        ASSERT_EQ_INT(bstats.book_ikb_opens, 1);
        ASSERT_EQ_INT(bstats.book_ikb_index_scans, 1);
        ASSERT_EQ_INT(bstats.book_ikb_header_reads, 1);
        ASSERT_EQ_INT(bstats.book_ikb_index_reads, 125);
        ASSERT_EQ_INT(brep.book_ikb_err, WR_OK);
        ASSERT_TRUE(brep.book_ikb_present && brep.book_ikb_verified);
        ASSERT_EQ_INT(brep.standalone_resolved, 0);
        free(st);
        free(uids);
    }

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

static void test_batch_sparse_txt_2428_dir_index_and_error_fallback(void) {
    char root[] = "/tmp/wr_ikc_sparse2428_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = { .network_off = false };
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77009", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "CB_sparse_txt_2428",
        .title   = "稀疏长篇TXT",
        .version = 0,
        .format  = WR_FORMAT_TXT
    };

    const size_t N = 2428u;
    int32_t *uids = (int32_t *)malloc(N * sizeof(int32_t));
    wr_ikc_chapter_status_t *st = (wr_ikc_chapter_status_t *)malloc(N * sizeof(*st));
    ASSERT_TRUE(uids != NULL && st != NULL);
    for (size_t i = 0u; i < N; ++i) uids[i] = (int32_t)(i + 1u);

    /* Materialize uid=2 as standalone 2t.ikc and uid=512 as raw 512t.wrz */
    char p2[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_chapter_path(c, &book, 2, "ikc", p2, sizeof(p2)), WR_OK);
    ASSERT_TRUE(write_verbatim_standalone_ikc(p2, 2, "第二章正文", strlen("第二章正文")));

    wr_chapter_t ch512 = { .chapter_uid = 512, .chapter_idx = 512, .title = "第512章" };
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch512), WR_OK);
    mock.network_off = true;

    wr_ikb_batch_stats_t bstats = {0};
    wr_ikb_batch_report_t brep = {0};
    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_ex(c, &book, uids, N, NULL, st, &bstats, &brep),
                  WR_OK);
    ASSERT_EQ_INT(bstats.standalone_ikc_checks, 2428);
    ASSERT_EQ_INT(brep.standalone_resolved, 1);
    ASSERT_EQ_INT(st[0].source, WR_IKC_MISSING);
    ASSERT_EQ_INT(st[0].err, WR_OK);
    ASSERT_EQ_INT(st[1].source, WR_IKC_SRC_IKC);
    ASSERT_EQ_INT(st[1].err, WR_OK);
    ASSERT_EQ_INT(st[511].source, WR_IKC_PENDING_WRZ);
    ASSERT_EQ_INT(st[511].err, WR_OK);
    ASSERT_EQ_INT(st[2427].source, WR_IKC_MISSING);
    ASSERT_EQ_INT(st[2427].err, WR_OK);

    /* Non-directory file at bucket "1" must trigger fallback and surface WR_ERR_STORAGE for bucket 1 UIDs */
    char b1[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_version_dir(c, &book, b1, sizeof(b1)), WR_OK);
    strncat(b1, "/chapters/1", sizeof(b1) - strlen(b1) - 1u);
    write_stub_file(b1, "not_a_dir");

    memset(&bstats, 0, sizeof(bstats));
    memset(&brep, 0, sizeof(brep));
    ASSERT_EQ_INT(wr_ikb_resolve_chapters_batch_ex(c, &book, uids, N, NULL, st, &bstats, &brep),
                  WR_OK);
    ASSERT_EQ_INT(st[1].source, WR_IKC_SRC_IKC);
    ASSERT_EQ_INT(st[255].source, WR_IKC_MISSING);
    ASSERT_EQ_INT(st[255].err, WR_ERR_STORAGE); /* uid=256 -> bucket 1 -> ENOTDIR */
    ASSERT_EQ_INT(st[511].source, WR_IKC_PENDING_WRZ);
    ASSERT_EQ_INT(st[511].err, WR_OK);

    free(st);
    free(uids);
    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

static void test_unpack_malformed_utf8_replaces_with_ufffd(void) {
    char root[] = "/tmp/wr_ikc_badutf8_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    ikc_mock_t mock = {0};
    wr_hal_t hal = {
        .ctx = &mock, .http_request = ikc_mock_http,
        .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "77001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "B_BADUTF8", .title = "非法字节测试", .author = "测试",
        .version = 1, .format = WR_FORMAT_TXT
    };
    wr_chapter_t ch = { .chapter_uid = 27, .chapter_idx = 27, .level = 1, .title = "译者记" };

    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch), WR_OK);
    mock.network_off = true;
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 27), WR_OK);

    wr_ikb_stdio_chapter_t sch;
    ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &book, 27, NULL, &sch), WR_OK);
    ASSERT_EQ_INT(sch.source, WR_IKC_SRC_IKC);
    ikb_alloc_t alloc = { test_malloc_cb, test_free_cb, NULL };
    void *owner = NULL;
    ikc_chapter_view_t view;
    memset(&view, 0, sizeof(view));
    ASSERT_EQ_INT(ikc_load_meta_and_text(&sch.reader, &alloc, &alloc, &owner, &view), IKB_OK);
    const char *expected = "前缀\xEF\xBF\xBD\xEF\xBF\xBD中间\xEF\xBF\xBD\xEF\xBF\xBD结尾";
    ASSERT_EQ_INT((int)view.text_size, (int)strlen(expected));
    ASSERT_TRUE(memcmp(view.text, expected, view.text_size) == 0);
    free(owner);
    wr_ikb_close_stdio_chapter(&sch);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ---- Ranges of the server ---- */

#define RANGE_HTML "<html><head><title>no</title></head><body><p>\xE4\xB8\x80\xE4\xBA\x8C&amp;\xF0\x9F\x93\x9A\xE4\xB8\x89</p>\r\n" \
                   "<p><img src=\"../images/in.png\" alt=\"x\"/>AB <b>CD</b></p></body></html>"

static wr_err_t range_http(void *ctx, const wr_http_req_t *req, wr_http_on_header_cb on_hdr,
                           wr_http_on_body_cb on_body, void *cb_ctx, wr_http_resp_t *resp) {
    (void)on_hdr;
    (void)ctx;
    resp->status_code = 200;
    wr_buf_t out;
    wr_buf_init(&out, NULL, 32768);
    if (strstr(req->url, "bookType=txt")) {
        const char *txt = "\xEF\xBB\xBFone\r\n\xF0\x9F\x93\x9Atwo";
        const uint8_t eof[1024] = {0};
        append_tar_entry(&out, "1.txt", (const uint8_t *)txt, strlen(txt));
        wr_buf_append(&out, eof, sizeof(eof));
    } else {
        const char *two[] = {"\xEF\xBB\xBF" RANGE_HTML, "<p>second</p>"};
        append_zip_entry(&out, "images/in.png", k_valid_png, sizeof(k_valid_png), false, NULL);
        append_zip_entry(&out, "Text/1.xhtml", (const uint8_t *)two[0], strlen(two[0]), true, NULL);
        append_zip_entry(&out, "Text/2.xhtml", (const uint8_t *)two[1], strlen(two[1]), true, NULL);
    }
    on_body(out.data, out.len, cb_ctx);
    wr_buf_free(&out);
    return WR_OK;
}

/* Characters before the first place where it says so. */
static int32_t chars_to(const char *in, const char *what) {
    int32_t n = 0;
    for (const char *end = strstr(in, what); in < end; ++in) n += ((uint8_t)*in & 0xC0u) != 0x80u;
    return n;
}

static void test_ranges(void) {
    char root[] = "/tmp/wr_ikc_ranges_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);
    wr_hal_t hal = {.http_request = range_http, .now_ms = ikc_mock_now_ms, .random_bytes = ikc_mock_random};
    wr_client_t *c = create_ikc_client(&hal, root);
    ASSERT_TRUE(c != NULL);

    wr_book_t book = {.book_id = "B_R", .title = "R", .version = 1, .format = WR_FORMAT_EPUB};
    wr_chapter_t ch = {.chapter_uid = 3, .chapter_idx = 1, .level = 1, .title = "1"};
    const char *h = RANGE_HTML;
    const int32_t one = chars_to(h, "\xE4\xB8\x80"), amp = chars_to(h, "&amp;"), ab = chars_to(h, "AB ");
    wr_range_t r[] = {
        {ab, ab + 6, 0, 0},              /* AB <b>: the blank at its end does not count */
        {one, one + 2, 0, 0},
        {amp + 2, amp + 6, 0, 0},        /* from inside the entity: only the book */
        {one + 1, amp + 3, 0, 0},        /* to inside the entity */
        {one - 3, one, 0, 0},            /* nothing but a tag */
        {one, ab + 1, 0, 0},             /* over two paragraphs and a picture */
        {chars_to(h, "<img"), ab + 2, 0, 0}, /* not from the picture on */
        {chars_to(h, "</html>") + 7, 1000000, 0, 0}  /* into the second document */
    };
    const char *want[] = {"AB", "\xE4\xB8\x80\xE4\xBA\x8C", "\xF0\x9F\x93\x9A", "\xE4\xBA\x8C", "",
                          "\xE4\xB8\x80\xE4\xBA\x8C&\xF0\x9F\x93\x9A\xE4\xB8\x89\n\xEF\xBF\xBC\nA", "AB", NULL};
    ASSERT_EQ_INT(wr_ikb_chapter_ranges(c, &book, 3, r, 1), WR_ERR_STORAGE);
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &book, &ch), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &book, 3), WR_OK);
    ASSERT_EQ_INT(wr_ikb_chapter_ranges(c, &book, 3, r, 8), WR_OK);

    ikb_alloc_t alloc = {test_malloc_cb, test_free_cb, NULL};
    wr_ikb_stdio_chapter_t sch;
    void *owner = NULL;
    ikc_chapter_view_t view;
    ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &book, 3, NULL, &sch), WR_OK);
    ASSERT_EQ_INT(ikc_load_meta_and_text(&sch.reader, &alloc, &alloc, &owner, &view), IKB_OK);
    for (int i = 0; i < 7; ++i) {
        ASSERT_EQ_INT(r[i].to - r[i].from, strlen(want[i]));
        ASSERT_TRUE(memcmp(view.text + r[i].from, want[i], strlen(want[i])) == 0);
    }
    ASSERT_EQ_INT(r[7].to, view.text_size);
    ASSERT_TRUE(memcmp(view.text + r[7].to - 6, "second", 6) == 0);
    free(owner);
    owner = NULL;
    wr_ikb_close_stdio_chapter(&sch);

    /* Plain text: each character counts, also the ends of lines. */
    wr_book_t txt = {.book_id = "B_T", .title = "T", .version = 1, .format = WR_FORMAT_TXT};
    wr_range_t t[] = {{3, 6, 0, 0}, {5, 9, 0, 0}};
    ASSERT_EQ_INT(wr_raw_chapter_save(c, &txt, &ch), WR_OK);
    ASSERT_EQ_INT(wr_raw_chapter_unpack_to_ikc(c, &txt, 3), WR_OK);
    ASSERT_EQ_INT(wr_ikb_chapter_ranges(c, &txt, 3, t, 2), WR_OK);
    const char *want_txt[] = {"\xF0\x9F\x93\x9A", "\xF0\x9F\x93\x9Atwo"};
    ASSERT_EQ_INT(wr_ikb_open_stdio_chapter(c, &txt, 3, NULL, &sch), WR_OK);
    ASSERT_EQ_INT(ikc_load_meta_and_text(&sch.reader, &alloc, &alloc, &owner, &view), IKB_OK);
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ_INT(t[i].to - t[i].from, strlen(want_txt[i]));
        ASSERT_TRUE(memcmp(view.text + t[i].from, want_txt[i], strlen(want_txt[i])) == 0);
    }
    free(owner);
    wr_ikb_close_stdio_chapter(&sch);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

int main(void) {
    RUN_TEST(test_ranges);
    RUN_TEST(test_store_ikc_ikb_inventory_and_cleanup);
    RUN_TEST(test_wrz_unpack_mapping_and_utf16_equivalence);
    RUN_TEST(test_ikc_loaded_view_details);
    RUN_TEST(test_legacy_wrc_migration);
    RUN_TEST(test_missing_image_and_online_repair);
    RUN_TEST(test_merge_export_d3_and_resolver);
    RUN_TEST(test_scoped_atomic_recovery);
    RUN_TEST(test_d3_export_bypass_variants);
    RUN_TEST(test_legacy_epub_lookup_migration_and_export);
    RUN_TEST(test_batch_1000_chapters_single_pass);
    RUN_TEST(test_batch_mixed_sources_unordered_parity);
    RUN_TEST(test_batch_crc_io_errors_and_atomic_replace);
    RUN_TEST(test_p1_2_ikb_utf16_conversion_restart_and_retry);
    RUN_TEST(test_p2_1_batch_ex_corrupt_ikb_standalone_isolation);
    RUN_TEST(test_batch_sparse_txt_2428_dir_index_and_error_fallback);
    RUN_TEST(test_unpack_malformed_utf8_replaces_with_ufffd);

    printf("\nSummary: %d/%d ikc/ikb tests passed.\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
