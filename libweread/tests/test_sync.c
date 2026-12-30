#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "weread/weread.h"
#include "weread/weread_sync.h"
#include "wr_internal.h"

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

/* ============================================================================
 * Mock HAL for wr_sync_once state machine tests
 * ========================================================================== */

typedef struct {
    bool          net_fail_get;
    int           fail_get_on_call; /* 1-based get_calls index to fail (0 = disabled) */
    bool          net_fail_post;
    bool          apply_post_even_if_fail;
    bool          lag_after_post;
    wr_progress_t server_prog;
    int           get_calls;
    int           post_calls;
    char          last_post_body[2048];
    void        (*on_post_inflight)(void *ctx);
    void         *on_post_ctx;
} sync_mock_t;

static int64_t sync_mock_now_ms(void *ctx) {
    (void)ctx;
    return 1735500000000LL;
}

static void sync_mock_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; ++i) out[i] = (uint8_t)(0x42u + i);
}

static wr_err_t sync_mock_http(void *ctx, const wr_http_req_t *req,
                               wr_http_on_header_cb on_hdr,
                               wr_http_on_body_cb on_body,
                               void *cb_ctx,
                               wr_http_resp_t *resp) {
    (void)on_hdr;
    sync_mock_t *m = (sync_mock_t *)ctx;
    resp->status_code = 200;

    if (strstr(req->url, "/feature") != NULL) {
        const char *json = "{\"feature\":{\"guest_token\":\"gtok_sync_1\"}}";
        on_body((const uint8_t *)json, strlen(json), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/getProgress") != NULL) {
        m->get_calls++;
        if (m->net_fail_get || (m->fail_get_on_call > 0 && m->get_calls == m->fail_get_on_call)) {
            return WR_ERR_HTTP;
        }

        char json[512];
        if (!m->server_prog.present) {
            snprintf(json, sizeof(json), "{\"book\":null}");
        } else {
            snprintf(json, sizeof(json),
                     "{\"book\":{\"bookId\":\"B_SYNC\",\"chapterUid\":%d,\"chapterIdx\":%d,"
                     "\"chapterOffset\":%d,\"progress\":%d,\"updateTime\":%lld}}",
                     (int)m->server_prog.chapter_uid,
                     (int)m->server_prog.chapter_idx,
                     (int)m->server_prog.chapter_offset,
                     (int)m->server_prog.percent,
                     (long long)m->server_prog.updated);
        }
        on_body((const uint8_t *)json, strlen(json), cb_ctx);
        return WR_OK;
    }

    if (strstr(req->url, "/book/read") != NULL) {
        m->post_calls++;
        if (m->on_post_inflight) {
            void (*cb)(void *) = m->on_post_inflight;
            void *cb_arg = m->on_post_ctx;
            m->on_post_inflight = NULL;
            cb(cb_arg);
        }
        if (m->net_fail_post && !m->apply_post_even_if_fail) return WR_ERR_HTTP;

        size_t copy = req->body_len < sizeof(m->last_post_body) - 1u
                          ? req->body_len
                          : sizeof(m->last_post_body) - 1u;
        memcpy(m->last_post_body, req->body, copy);
        m->last_post_body[copy] = '\0';

        if (!m->lag_after_post) {
            wr_json_val_t root, v;
            if (wr_json_parse_root(m->last_post_body, copy, &root)) {
                m->server_prog.present = true;
                if (wr_json_obj_get(&root, "chapterUid", &v)) wr_json_get_i32(&v, &m->server_prog.chapter_uid);
                if (wr_json_obj_get(&root, "chapterIdx", &v)) wr_json_get_i32(&v, &m->server_prog.chapter_idx);
                if (wr_json_obj_get(&root, "chapterOffset", &v)) wr_json_get_i32(&v, &m->server_prog.chapter_offset);
                if (wr_json_obj_get(&root, "progress", &v)) wr_json_get_i32(&v, &m->server_prog.percent);
                m->server_prog.updated = 1735500000LL;
            }
        }
        if (m->net_fail_post) return WR_ERR_HTTP;
        const char *ok_json = "{\"succ\":1}";
        on_body((const uint8_t *)ok_json, strlen(ok_json), cb_ctx);
        return WR_OK;
    }

    resp->status_code = 404;
    return WR_OK;
}

/* ============================================================================
 * 1. WRP1 / WRP2 / WRP3 Wire Format & Corruption Tests
 * ========================================================================== */

static void test_wrp_wire_formats(void) {
    /* WRP1: 16 B, zeroed summary */
    wr_position_t p1 = { .uid = 42, .offset = 1024 };
    ASSERT_TRUE(wr_position_is_valid(&p1));

    FILE *fp = tmpfile();
    ASSERT_TRUE(fp != NULL);
    ASSERT_EQ_INT(wr_position_write_fp(fp, &p1), WR_OK);
    ASSERT_EQ_INT(ftell(fp), 16L);

    uint8_t raw[64];
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(fread(raw, 1, 16, fp), 16);
    ASSERT_TRUE(memcmp(raw, "WRP1", 4) == 0);

    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    wr_position_t out = {0};
    ASSERT_EQ_INT(wr_position_read_fp(fp, &out), WR_OK);
    ASSERT_EQ_INT(out.uid, 42);
    ASSERT_EQ_INT(out.offset, 1024);
    ASSERT_EQ_INT(out.sequence, 0);
    ASSERT_EQ_INT(out.updated, 0);
    fclose(fp);

    /* WRP2: 36 B, updated == 0, valid summary */
    wr_position_t p2 = {
        .uid = 7, .offset = 0,
        .chapter = 3, .chapters = 20, .page = 1, .pages = 15,
        .sequence = 9, .updated = 0
    };
    ASSERT_TRUE(wr_position_is_valid(&p2));
    fp = tmpfile();
    ASSERT_TRUE(fp != NULL);
    ASSERT_EQ_INT(wr_position_write_fp(fp, &p2), WR_OK);
    ASSERT_EQ_INT(ftell(fp), 36L);
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(fread(raw, 1, 4, fp), 4);
    ASSERT_TRUE(memcmp(raw, "WRP2", 4) == 0);
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(wr_position_read_fp(fp, &out), WR_OK);
    ASSERT_EQ_INT(out.chapter, 3);
    ASSERT_EQ_INT(out.chapters, 20);
    ASSERT_EQ_INT(out.sequence, 9);
    ASSERT_EQ_INT(out.updated, 0);
    fclose(fp);

    /* WRP3: 44 B, >32-bit 64-bit timestamp */
    wr_position_t p3 = {
        .uid = 100, .offset = 524287,
        .chapter = 10, .chapters = 10, .page = 50, .pages = 50,
        .sequence = 77, .updated = 5100000000LL /* > UINT32_MAX */
    };
    ASSERT_TRUE(wr_position_is_valid(&p3));
    fp = tmpfile();
    ASSERT_TRUE(fp != NULL);
    ASSERT_EQ_INT(wr_position_write_fp(fp, &p3), WR_OK);
    ASSERT_EQ_INT(ftell(fp), 44L);
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(fread(raw, 1, 44, fp), 44);
    ASSERT_TRUE(memcmp(raw, "WRP3", 4) == 0);

    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(wr_position_read_fp(fp, &out), WR_OK);
    ASSERT_EQ_INT(out.uid, 100);
    ASSERT_EQ_INT(out.offset, 524287);
    ASSERT_EQ_INT(out.sequence, 77);
    ASSERT_TRUE(out.updated == 5100000000LL);

    /* Trailing byte must fail exact EOF check */
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_END), 0);
    ASSERT_TRUE(fputc(0, fp) != EOF);
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(wr_position_read_fp(fp, &out), WR_ERR_ARCHIVE);
    fclose(fp);

    /* Bit flip in WRP3 must fail CRC */
    raw[17] ^= 0x01u;
    fp = tmpfile();
    ASSERT_TRUE(fp != NULL);
    ASSERT_EQ_INT(fwrite(raw, 1, 44, fp), 44);
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(wr_position_read_fp(fp, &out), WR_ERR_ARCHIVE);
    fclose(fp);

    /* Structural validation rejections */
    wr_position_t bad = p3;
    bad.uid = -1;
    ASSERT_TRUE(!wr_position_is_valid(&bad));
    bad = p3;
    bad.offset = WR_SYNC_MAX_TEXT_BYTES;
    ASSERT_TRUE(!wr_position_is_valid(&bad));
    bad = p3;
    bad.chapter = 11;
    ASSERT_TRUE(!wr_position_is_valid(&bad));
    bad = p1;
    bad.chapter = 1; /* partial summary without sequence/pages */
    ASSERT_TRUE(!wr_position_is_valid(&bad));
}

/* ============================================================================
 * 2. WRQ1 92-Byte Wire Format & Invariant Tests
 * ========================================================================== */

static void test_wrq_wire_and_invariants(void) {
    wr_sync_record_t rec = {
        .local = {
            .uid = 15, .offset = 900,
            .chapter = 4, .chapters = 32, .page = 3, .pages = 12,
            .sequence = 19, .updated = 4900000123LL
        },
        .units = 410,
        .chapter_idx = 4,
        .chapter_progress = 25,
        .book_progress = -1,
        .reading_time = 135,
        .pending = true,
        .blocked = true,
        .known = true,
        .base = {
            .present = true,
            .chapter_uid = 14,
            .chapter_idx = 3,
            .chapter_offset = 880,
            .percent = 10,
            .updated = 4800000999LL
        }
    };
    ASSERT_TRUE(wr_sync_record_is_valid(&rec));

    FILE *fp = tmpfile();
    ASSERT_TRUE(fp != NULL);
    ASSERT_EQ_INT(wr_sync_write_fp(fp, &rec), WR_OK);
    ASSERT_EQ_INT(ftell(fp), 92L);

    uint8_t raw[96];
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(fread(raw, 1, 92, fp), 92);
    ASSERT_TRUE(memcmp(raw, "WRQ1", 4) == 0);

    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    wr_sync_record_t got;
    memset(&got, 0, sizeof(got));
    ASSERT_EQ_INT(wr_sync_read_fp(fp, &got), WR_OK);
    ASSERT_EQ_INT(got.local.uid, 15);
    ASSERT_EQ_INT(got.local.offset, 900);
    ASSERT_TRUE(got.local.updated == 4900000123LL);
    ASSERT_EQ_INT(got.units, 410);
    ASSERT_EQ_INT(got.book_progress, -1);
    ASSERT_EQ_INT(got.reading_time, 135);
    ASSERT_TRUE(got.pending && got.blocked && got.known);
    ASSERT_TRUE(got.base.present);
    ASSERT_EQ_INT(got.base.chapter_uid, 14);
    ASSERT_TRUE(got.base.updated == 4800000999LL);
    fclose(fp);

    /* Corrupt byte -> WR_ERR_ARCHIVE */
    raw[44] ^= 0x80u;
    fp = tmpfile();
    ASSERT_EQ_INT(fwrite(raw, 1, 92, fp), 92);
    ASSERT_EQ_INT(fseek(fp, 0, SEEK_SET), 0);
    ASSERT_EQ_INT(wr_sync_read_fp(fp, &got), WR_ERR_ARCHIVE);
    fclose(fp);

    /* Invariant: blocked without pending is invalid */
    wr_sync_record_t bad = rec;
    bad.pending = false;
    bad.blocked = true;
    ASSERT_TRUE(!wr_sync_record_is_valid(&bad));

    /* Invariant: units > local.offset is invalid */
    bad = rec;
    bad.units = 901;
    ASSERT_TRUE(!wr_sync_record_is_valid(&bad));

    /* Invariant: reading_time > 600 is invalid */
    bad = rec;
    bad.reading_time = 601;
    ASSERT_TRUE(!wr_sync_record_is_valid(&bad));
}

/* ============================================================================
 * 3. Atomic Persistence, .bak Fallback, and WAL Recovery (.wrq ahead of .wrp)
 * ========================================================================== */

static void test_atomic_persistence_and_wal_recovery(void) {
    char root[] = "/tmp/wr_sync_test_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    sync_mock_t mock;
    memset(&mock, 0, sizeof(mock));
    wr_hal_t hal = {
        .ctx = &mock,
        .http_request = sync_mock_http,
        .now_ms = sync_mock_now_ms,
        .random_bytes = sync_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "10086", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_sync_record_t r1 = {
        .local = {
            .uid = 1, .offset = 120,
            .chapter = 1, .chapters = 5, .page = 2, .pages = 8,
            .sequence = 1, .updated = 1735500010LL
        },
        .units = 60, .chapter_idx = 1, .chapter_progress = 20,
        .book_progress = 4, .reading_time = 30,
        .pending = true, .blocked = false, .known = true,
        .base = { .present = false, .chapter_uid = -1 }
    };
    ASSERT_EQ_INT(wr_sync_save_record(c, "B001", 2, &r1, true), WR_OK);

    /* Second save via wr_sync_queue_local freezes baseline, accumulates reading_time, bumps seq */
    wr_sync_record_t r2 = r1;
    r2.local.offset = 300;
    r2.local.page   = 4;
    r2.local.sequence = 0; /* auto-increment to 2 */
    r2.units = 150;
    r2.reading_time = 45;
    r2.known = false;
    r2.base.present = true; /* should be ignored in favor of frozen r1.base */

    wr_sync_record_t committed = {0};
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B001", 2, &r2, &committed), WR_OK);
    ASSERT_EQ_INT(committed.local.sequence, 2);
    ASSERT_EQ_INT(committed.reading_time, 75);
    ASSERT_TRUE(committed.known && !committed.base.present);

    char wrp_p[WR_PATH_CAP], wrq_p[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_progress_path(c, "B001", 2, "wrp", wrp_p, sizeof(wrp_p)), WR_OK);
    ASSERT_EQ_INT(wr_store_progress_path(c, "B001", 2, "wrq", wrq_p, sizeof(wrq_p)), WR_OK);
    ASSERT_TRUE(file_exists_reg(wrp_p));
    ASSERT_TRUE(file_exists_reg(wrq_p));

    /* Corrupt primary .wrq -> wr_sync_load_record falls back to .wrq.bak (seq=1) */
    FILE *fp = fopen(wrq_p, "wb");
    ASSERT_TRUE(fp != NULL);
    fputs("corrupt", fp);
    fclose(fp);

    wr_sync_record_t loaded_rec = {0};
    ASSERT_EQ_INT(wr_sync_load_record(c, "B001", 2, &loaded_rec), WR_OK);
    ASSERT_EQ_INT(loaded_rec.local.sequence, 1);

    /* Simulate power failure right after .wrq (seq=5) committed, before .wrp (seq=2) updated */
    wr_sync_record_t r5 = committed;
    r5.local.sequence = 5;
    r5.local.offset   = 480;
    r5.units          = 240;
    ASSERT_EQ_INT(wr_sync_save_record(c, "B001", 2, &r5, false), WR_OK);

    wr_position_t loaded_pos = {0};
    ASSERT_EQ_INT(wr_sync_load_position(c, "B001", 2, &loaded_pos), WR_OK);
    ASSERT_EQ_INT(loaded_pos.sequence, 5);
    ASSERT_EQ_INT(loaded_pos.offset, 480);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* ============================================================================
 * 4. UTF-8 <-> UTF-16 Offset Conversions (ASCII, CJK, U+2028, Astral Surrogates)
 * ========================================================================== */

static void test_utf8_utf16_offsets(void) {
    /* "A" (1B,1u) + "é" (2B,1u) + "汉" (3B,1u) + "\xE2\x80\xA8" (3B,1u) + "📚" (4B,2u) + "Z" (1B,1u)
     * Byte boundaries: 0, 1, 3, 6, 9, 13, 14
     * UTF-16 offsets : 0, 1, 2, 3, 4,  6,  7 */
    const char *s = "A\xC3\xA9\xE6\xB1\x89\xE2\x80\xA8\xF0\x9F\x93\x9AZ";
    const size_t slen = strlen(s);
    ASSERT_EQ_INT((int)slen, 14);

    static const uint32_t k_u8[]  = { 0, 1, 3, 6, 9, 13, 14 };
    static const int32_t  k_u16[] = { 0, 1, 2, 3, 4,  6,  7 };

    for (size_t i = 0; i < sizeof(k_u8) / sizeof(k_u8[0]); ++i) {
        int32_t u16 = -1;
        uint32_t u8 = 999;
        ASSERT_TRUE(wr_utf8_to_utf16_offset(s, slen, k_u8[i], &u16));
        ASSERT_EQ_INT(u16, k_u16[i]);
        ASSERT_TRUE((uint32_t)u16 <= k_u8[i]);

        ASSERT_TRUE(wr_utf16_to_utf8_offset(s, slen, k_u16[i], &u8));
        ASSERT_EQ_INT(u8, k_u8[i]);
    }

    /* Mid-scalar UTF-8 offsets must be rejected */
    int32_t dummy_u16 = 0;
    ASSERT_TRUE(!wr_utf8_to_utf16_offset(s, slen, 2, &dummy_u16));
    ASSERT_TRUE(!wr_utf8_to_utf16_offset(s, slen, 4, &dummy_u16));
    ASSERT_TRUE(!wr_utf8_to_utf16_offset(s, slen, 10, &dummy_u16));
    ASSERT_TRUE(!wr_utf8_to_utf16_offset(s, slen, 15, &dummy_u16));

    /* Mid-surrogate UTF-16 offset (5 lands inside 📚 at 4..6) must be rejected */
    uint32_t dummy_u8 = 0;
    ASSERT_TRUE(!wr_utf16_to_utf8_offset(s, slen, 5, &dummy_u8));
    ASSERT_TRUE(!wr_utf16_to_utf8_offset(s, slen, -1, &dummy_u8));
    ASSERT_TRUE(!wr_utf16_to_utf8_offset(s, slen, 8, &dummy_u8));
}

/* ============================================================================
 * 5. Cloud Conflict Detection, Guard Callback, and Reconciliation State Machine
 * ========================================================================== */

static bool guard_deny(void *ctx) {
    int *calls = (int *)ctx;
    (*calls)++;
    return false;
}

static bool guard_allow(void *ctx) {
    int *calls = (int *)ctx;
    (*calls)++;
    return true;
}

static void test_sync_state_machine(void) {
    ASSERT_EQ_INT(wr_sync_normalize_ts_sec(-5), 0);
    ASSERT_EQ_INT(wr_sync_normalize_ts_sec(1735500000LL), 1735500000LL);
    ASSERT_EQ_INT(wr_sync_normalize_ts_sec(1735500000999LL), 1735500000LL);

    wr_book_t book = {
        .book_id = "B_SYNC",
        .version = 3,
        .format = WR_FORMAT_EPUB,
        .progress_percent = 12,
        .progress_chapter_uid = 2,
        .progress_chapter_idx = 2,
        .progress_chapter_offset = 100,
        .read_update_time = 1735400000LL
    };
    wr_progress_t hint;
    ASSERT_TRUE(wr_sync_shelf_cloud_hint(&book, &hint));
    ASSERT_TRUE(hint.present && hint.chapter_uid == 2 && hint.chapter_offset == 100);

    /* Cloud newer checks: WRP3 timestamp & legacy WRP2 timestamp-less */
    wr_position_t local_pos = {
        .uid = 2, .offset = 200, .chapter = 2, .chapters = 10,
        .page = 1, .pages = 5, .sequence = 1, .updated = 1735300000LL
    };
    ASSERT_TRUE(wr_sync_cloud_is_newer(&hint, &local_pos, 80));
    ASSERT_TRUE(!wr_sync_cloud_is_newer(&hint, &local_pos, 100)); /* exact same offset */
    local_pos.updated = 0; /* legacy WRP2 */
    ASSERT_TRUE(wr_sync_cloud_is_newer(&hint, &local_pos, 80));
    ASSERT_TRUE(!wr_sync_cloud_is_newer(&hint, &local_pos, 120));

    /* Set up client with mock server */
    sync_mock_t mock;
    memset(&mock, 0, sizeof(mock));
    wr_hal_t hal = {
        .ctx = &mock,
        .http_request = sync_mock_http,
        .now_ms = sync_mock_now_ms,
        .random_bytes = sync_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "90001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);

    wr_sync_record_t sent = {
        .local = {
            .uid = 3, .offset = 400, .chapter = 3, .chapters = 10,
            .page = 2, .pages = 6, .sequence = 10, .updated = 1735500000LL
        },
        .units = 220, .chapter_idx = 3, .chapter_progress = 40,
        .book_progress = 30, .reading_time = 50,
        .pending = true, .blocked = false, .known = true,
        .base = hint
    };

    /* (a) Network error on GET -> WR_SYNC_RETRY */
    mock.net_fail_get = true;
    wr_progress_t obs = {0};
    wr_err_t rc = WR_OK;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &sent, "+08:00", "snippet", NULL, NULL, &obs, &rc),
                  WR_SYNC_RETRY);
    ASSERT_EQ_INT(rc, WR_ERR_HTTP);
    mock.net_fail_get = false;

    /* (b) Remote moved ahead of frozen baseline -> WR_SYNC_CONFLICT, no POST */
    mock.server_prog = hint;
    mock.server_prog.chapter_offset = 105;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &sent, "+08:00", "snippet", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFLICT);
    ASSERT_EQ_INT(mock.post_calls, 0);

    wr_sync_record_t disk = sent;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFLICT, &obs));
    ASSERT_TRUE(disk.blocked && disk.pending);

    /* (c) Baseline matches, but guard rejects -> WR_SYNC_STALE, no POST */
    mock.server_prog = hint;
    int guard_calls = 0;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &sent, "+08:00", "snippet",
                               guard_deny, &guard_calls, &obs, &rc),
                  WR_SYNC_STALE);
    ASSERT_EQ_INT(guard_calls, 1);
    ASSERT_EQ_INT(mock.post_calls, 0);

    /* (d) Server lags after POST -> WR_SYNC_UNVERIFIED */
    mock.lag_after_post = true;
    guard_calls = 0;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &sent, "+08:00", "snippet",
                               guard_allow, &guard_calls, &obs, &rc),
                  WR_SYNC_UNVERIFIED);
    ASSERT_EQ_INT(mock.post_calls, 1);
    mock.lag_after_post = false;

    /* (e) Clean POST + confirmation -> WR_SYNC_CONFIRMED; reconcile with newer disk page */
    mock.server_prog = hint;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &sent, "+08:00", "snippet",
                               guard_allow, &guard_calls, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, 2);

    /* Case e1: User turned another page while sent was in flight */
    disk = sent;
    disk.local.sequence = 11;
    disk.local.offset   = 500;
    disk.units          = 260;
    disk.reading_time   = 80;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_TRUE(disk.pending && !disk.blocked && disk.known);
    ASSERT_EQ_INT(disk.base.chapter_uid, 3);
    ASSERT_EQ_INT(disk.base.chapter_offset, 220);
    ASSERT_EQ_INT(disk.reading_time, 30); /* 80 - 50 */

    /* Case e2: Exact anchor match clears pending & reading_time */
    disk = sent;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_TRUE(!disk.pending && !disk.blocked && disk.known);
    ASSERT_EQ_INT(disk.reading_time, 0);

    /* (f) Already at target on server -> WR_SYNC_CONFIRMED with zero extra POSTs */
    int posts_before = mock.post_calls;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &sent, "+08:00", "snippet", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, posts_before);

    wr_client_destroy(c);
}

/* ============================================================================
 * 6. Plan B P1 Acceptance Suite (All 4 Scenarios: Verified Baseline & Conflicts)
 * ========================================================================== */

static wr_sync_record_t make_local_update(int32_t uid, uint32_t byte_off, int32_t units,
                                          uint32_t page, int32_t reading_time) {
    wr_sync_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.local.uid      = uid;
    rec.local.offset   = byte_off;
    rec.local.chapter  = 2;
    rec.local.chapters = 10;
    rec.local.page     = page;
    rec.local.pages    = 20;
    rec.local.sequence = 0; /* auto-incremented by wr_sync_queue_local */
    rec.local.updated  = 1735500100LL;
    rec.units            = units;
    rec.chapter_idx      = 2;
    rec.chapter_progress = 30;
    rec.book_progress    = 25;
    rec.reading_time     = reading_time;
    rec.pending          = true;
    rec.blocked          = false;
    rec.known            = false;
    return rec;
}

/* Scenario 1: No old WRQ -> adopt verified 600 -> queue 610 -> reload keeps base=600
 * -> remote unchanged -> 1 POST of 610 -> readback matches -> advance base & clear flags. */
static void test_p1_scenario1_adopt_verified_and_sync(void) {
    char root[] = "/tmp/wr_sync_p1s1_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    sync_mock_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.server_prog.present        = true;
    mock.server_prog.chapter_uid    = 10;
    mock.server_prog.chapter_idx    = 2;
    mock.server_prog.chapter_offset = 600;
    mock.server_prog.percent        = 25;
    mock.server_prog.updated        = 1735490000LL;

    wr_hal_t hal = {
        .ctx = &mock, .http_request = sync_mock_http,
        .now_ms = sync_mock_now_ms, .random_bytes = sync_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "20001", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "B_SYNC", .version = 3, .format = WR_FORMAT_EPUB
    };

    /* Reject invalid/unverified cloud inputs before adoption */
    wr_position_t pos_600 = {
        .uid = 10, .offset = 900, .chapter = 2, .chapters = 10,
        .page = 4, .pages = 20, .sequence = 0, .updated = 1735490000LL
    };
    wr_progress_t bad_cloud = { .present = false, .chapter_uid = 10, .chapter_offset = 600 };
    wr_sync_record_t out = {0};
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, NULL, &out), WR_ERR_INVALID_ARG);
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, &bad_cloud, &out), WR_ERR_INVALID_ARG);
    bad_cloud.present = true;
    bad_cloud.chapter_uid = -1;
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, &bad_cloud, &out), WR_ERR_INVALID_ARG);
    bad_cloud.chapter_uid = 10;
    bad_cloud.chapter_offset = -1;
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, &bad_cloud, &out), WR_ERR_INVALID_ARG);
    bad_cloud.chapter_offset = 600;
    bad_cloud.percent = 101;
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, &bad_cloud, &out), WR_ERR_INVALID_ARG);

    /* Reject mismatched local_pos uid or UTF-8 offset < UTF-16 units */
    wr_position_t bad_pos = pos_600;
    bad_pos.uid = 11;
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &bad_pos, &mock.server_prog, &out), WR_ERR_INVALID_ARG);
    bad_pos = pos_600;
    bad_pos.offset = 599;
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &bad_pos, &mock.server_prog, &out), WR_ERR_INVALID_ARG);

    /* Verify adopt_cloud with local_pos == NULL writes .wrq only (no .wrp) */
    wr_progress_t verified = {0};
    ASSERT_EQ_INT(wr_book_get_progress(c, "B_SYNC", &verified), WR_OK);
    ASSERT_EQ_INT(mock.get_calls, 1);
    ASSERT_TRUE(verified.present && verified.chapter_offset == 600);

    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_NO_WRP", 1, NULL, &verified, &out), WR_OK);
    char no_wrp_path[WR_PATH_CAP], no_wrq_path[WR_PATH_CAP];
    ASSERT_EQ_INT(wr_store_progress_path(c, "B_NO_WRP", 1, "wrp", no_wrp_path, sizeof(no_wrp_path)), WR_OK);
    ASSERT_EQ_INT(wr_store_progress_path(c, "B_NO_WRP", 1, "wrq", no_wrq_path, sizeof(no_wrq_path)), WR_OK);
    ASSERT_TRUE(!file_exists_reg(no_wrp_path));
    ASSERT_TRUE(file_exists_reg(no_wrq_path));
    ASSERT_TRUE(out.known && !out.pending && !out.blocked && out.base.chapter_offset == 600);

    /* Adopt verified 600 with valid local_pos (no old WRQ/WRP) */
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, &verified, &out), WR_OK);
    ASSERT_TRUE(out.known && !out.pending && !out.blocked);
    ASSERT_EQ_INT(out.base.chapter_offset, 600);
    ASSERT_EQ_INT(out.local.sequence, 1);

    /* User reads 600 -> 610; queue local update with known=false, empty base, pending=false */
    wr_sync_record_t next_610 = make_local_update(10, 915, 610, 5, 25);
    next_610.pending = false; /* queue_local must still enqueue as pending */
    wr_sync_record_t queued = {0};
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 3, &next_610, &queued), WR_OK);
    ASSERT_TRUE(queued.known && queued.pending && !queued.blocked);
    ASSERT_EQ_INT(queued.base.chapter_offset, 600);
    ASSERT_EQ_INT(queued.units, 610);
    ASSERT_EQ_INT(queued.local.sequence, 2);

    /* Simulate restart: reload WRQ from disk and confirm frozen base=600 survived */
    wr_sync_record_t disk = {0};
    ASSERT_EQ_INT(wr_sync_load_record(c, "B_SYNC", 3, &disk), WR_OK);
    ASSERT_TRUE(disk.known && disk.pending && !disk.blocked);
    ASSERT_EQ_INT(disk.base.chapter_offset, 600);
    ASSERT_EQ_INT(disk.units, 610);
    ASSERT_EQ_INT(disk.local.offset, 915);

    /* Remote unchanged at 600 -> exactly 1 POST of 610 + 1 initial GET + 1 readback GET */
    int gets_before = mock.get_calls;
    int posts_before = mock.post_calls;
    wr_progress_t obs = {0};
    wr_err_t rc = WR_OK;
    wr_sync_outcome_t outcome = wr_sync_once(c, &book, &disk, "+08:00", "p1s1", NULL, NULL, &obs, &rc);
    ASSERT_EQ_INT(outcome, WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(rc, WR_OK);
    ASSERT_EQ_INT(mock.get_calls - gets_before, 2);
    ASSERT_EQ_INT(mock.post_calls - posts_before, 1);
    ASSERT_EQ_INT(obs.chapter_offset, 610);
    ASSERT_TRUE(strstr(mock.last_post_body, "\"chapterOffset\":610") != NULL);

    /* Reconcile & persist, then reload WRQ: base=610, pending=false, blocked=false */
    wr_sync_record_t sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, outcome, &obs));
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 3, &disk, false), WR_OK);

    wr_sync_record_t reloaded = {0};
    ASSERT_EQ_INT(wr_sync_load_record(c, "B_SYNC", 3, &reloaded), WR_OK);
    ASSERT_TRUE(reloaded.known && !reloaded.pending && !reloaded.blocked);
    ASSERT_EQ_INT(reloaded.base.chapter_offset, 610);
    ASSERT_EQ_INT(reloaded.reading_time, 0);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* Scenario 2: Unknown baseline + remote has different pos, OR another device moves 600->650:
 * Zero POSTs, preserves local pending record, marks blocked, reports WR_SYNC_CONFLICT.
 * Plain queue_local cannot clear blocked; both keep_local & use_cloud resolutions work. */
static void test_p1_scenario2_conflict_and_resolutions(void) {
    char root[] = "/tmp/wr_sync_p1s2_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    sync_mock_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.server_prog.present        = true;
    mock.server_prog.chapter_uid    = 10;
    mock.server_prog.chapter_idx    = 2;
    mock.server_prog.chapter_offset = 650;
    mock.server_prog.percent        = 28;
    mock.server_prog.updated        = 1735495000LL;

    wr_hal_t hal = {
        .ctx = &mock, .http_request = sync_mock_http,
        .now_ms = sync_mock_now_ms, .random_bytes = sync_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "20002", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = {
        .book_id = "B_SYNC", .version = 3, .format = WR_FORMAT_EPUB,
        .progress_chapter_uid = 10, .progress_chapter_idx = 2,
        .progress_chapter_offset = 650, .progress_percent = 28
    };

    /* Part A: Unknown baseline (no adopt_cloud) + remote already at 650 */
    wr_sync_record_t q610 = make_local_update(10, 915, 610, 5, 40);
    wr_sync_record_t disk = {0};
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 3, &q610, &disk), WR_OK);
    ASSERT_TRUE(!disk.known && disk.pending && !disk.blocked);

    wr_progress_t obs = {0};
    wr_err_t rc = WR_OK;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s2a", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFLICT);
    ASSERT_EQ_INT(mock.post_calls, 0);
    ASSERT_EQ_INT(obs.chapter_offset, 650);

    wr_sync_record_t sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFLICT, &obs));
    ASSERT_TRUE(disk.blocked && disk.pending);
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 3, &disk, false), WR_OK);

    /* Plain wr_sync_queue_local MUST NOT clear blocked=true */
    wr_sync_record_t q615 = make_local_update(10, 922, 615, 5, 10);
    q615.blocked = false;
    q615.known   = true; /* stale/unverified attempt must also be ignored */
    q615.base    = mock.server_prog;
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 3, &q615, &disk), WR_OK);
    ASSERT_TRUE(disk.blocked && disk.pending && !disk.known);
    ASSERT_EQ_INT(disk.units, 615);
    ASSERT_EQ_INT(disk.reading_time, 50);

    /* Automatic sync while blocked still sends ZERO POSTs */
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s2a2", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFLICT);
    ASSERT_EQ_INT(mock.post_calls, 0);

    /* Part B: Known baseline 600, another device moves remote 600 -> 650 */
    wr_progress_t base_600 = {
        .present = true, .chapter_uid = 10, .chapter_idx = 2,
        .chapter_offset = 600, .percent = 25, .updated = 1735490000LL
    };
    wr_position_t pos_600 = {
        .uid = 10, .offset = 900, .chapter = 2, .chapters = 10,
        .page = 4, .pages = 20, .sequence = 0, .updated = 1735490000LL
    };
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 4, &pos_600, &base_600, &disk), WR_OK);
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 4, &q610, &disk), WR_OK);
    ASSERT_TRUE(disk.known && disk.base.chapter_offset == 600 && disk.pending && !disk.blocked);

    book.version = 4;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s2b", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFLICT);
    ASSERT_EQ_INT(mock.post_calls, 0);
    ASSERT_EQ_INT(obs.chapter_offset, 650);

    sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFLICT, &obs));
    ASSERT_TRUE(disk.blocked && disk.pending && disk.units == 610);
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 4, &disk, false), WR_OK);

    /* Explicit Choice 1: Keep local -> updates base=650, clears blocked, keeps pending & local 610 */
    wr_sync_record_t resolved = {0};
    ASSERT_EQ_INT(wr_sync_resolve_keep_local(c, "B_SYNC", 4, &obs, &resolved), WR_OK);
    ASSERT_TRUE(resolved.known && resolved.pending && !resolved.blocked);
    ASSERT_EQ_INT(resolved.base.chapter_offset, 650);
    ASSERT_EQ_INT(resolved.units, 610);
    ASSERT_EQ_INT(resolved.reading_time, 40);

    /* Reload from disk & sync -> pushes 610 once and confirms */
    ASSERT_EQ_INT(wr_sync_load_record(c, "B_SYNC", 4, &disk), WR_OK);
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s2_keep", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, 1);
    ASSERT_EQ_INT(obs.chapter_offset, 610);
    sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 4, &disk, false), WR_OK);
    ASSERT_TRUE(disk.known && !disk.pending && !disk.blocked && disk.base.chapter_offset == 610);

    /* Explicit Choice 2: Trigger another conflict (remote jumps 610->650 while local queued 620)
     * -> resolve_use_cloud adopts 650 in .wrp + .wrq -> subsequent read 650->660 syncs cleanly! */
    wr_sync_record_t q620 = make_local_update(10, 930, 620, 6, 15);
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 4, &q620, &disk), WR_OK);
    mock.server_prog.chapter_offset = 650;
    mock.server_prog.percent        = 28;
    mock.server_prog.updated        = 1735500500LL;

    int posts_before = mock.post_calls;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s2_c2", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFLICT);
    ASSERT_EQ_INT(mock.post_calls, posts_before);
    sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFLICT, &obs));
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 4, &disk, false), WR_OK);

    wr_position_t pos_650 = {
        .uid = 10, .offset = 980, .chapter = 2, .chapters = 10,
        .page = 8, .pages = 20, .sequence = 0, .updated = 1735500500LL
    };
    ASSERT_EQ_INT(wr_sync_resolve_use_cloud(c, "B_SYNC", 4, &pos_650, &obs, &resolved), WR_OK);
    ASSERT_TRUE(resolved.known && !resolved.pending && !resolved.blocked);
    ASSERT_EQ_INT(resolved.base.chapter_offset, 650);
    ASSERT_EQ_INT(resolved.units, 650);
    ASSERT_EQ_INT(resolved.local.offset, 980);

    wr_position_t loaded_pos = {0};
    ASSERT_EQ_INT(wr_sync_load_position(c, "B_SYNC", 4, &loaded_pos), WR_OK);
    ASSERT_EQ_INT(loaded_pos.offset, 980);

    wr_sync_record_t q660 = make_local_update(10, 995, 660, 9, 20);
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 4, &q660, &disk), WR_OK);
    ASSERT_TRUE(disk.known && disk.pending && !disk.blocked && disk.base.chapter_offset == 650);

    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s2_use", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, posts_before + 1);
    ASSERT_EQ_INT(obs.chapter_offset, 660);

    /* Also verify resolve_keep_local accepts verified-empty cloud (stale shelf hint conflict) */
    mock.server_prog.present = false;
    mock.server_prog.chapter_uid = 0;
    mock.server_prog.chapter_idx = 0;
    mock.server_prog.chapter_offset = 0;
    mock.server_prog.percent = 0;
    mock.server_prog.updated = 0;
    book.version = 5;
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 5, &q610, &disk), WR_OK);
    posts_before = mock.post_calls;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "stale_hint", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFLICT);
    ASSERT_EQ_INT(mock.post_calls, posts_before);
    ASSERT_TRUE(!obs.present);
    ASSERT_EQ_INT(wr_sync_resolve_keep_local(c, "B_SYNC", 5, &obs, &disk), WR_OK);
    ASSERT_TRUE(disk.known && !disk.base.present && disk.pending && !disk.blocked);
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "stale_hint_ok", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, posts_before + 1);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* Scenario 3: Local advances 610 -> 620 while 610 POST is in flight.
 * 610 ack advances base=610, preserves local=620 & pending=true across restart;
 * old ack NEVER rolls back local position; next sync pushes 620 cleanly. */
typedef struct {
    wr_client_t *client;
    bool         queued_ok;
} inflight_advance_ctx_t;

static void on_inflight_advance_to_620(void *ctx) {
    inflight_advance_ctx_t *ic = (inflight_advance_ctx_t *)ctx;
    wr_sync_record_t q620 = make_local_update(10, 930, 620, 6, 15);
    wr_sync_record_t out = {0};
    ic->queued_ok = (wr_sync_queue_local(ic->client, "B_SYNC", 3, &q620, &out) == WR_OK) &&
                    out.known && out.base.chapter_offset == 600 &&
                    out.units == 620 && out.reading_time == 35 && out.local.sequence == 3;
}

static void test_p1_scenario3_inflight_advance_no_rollback(void) {
    char root[] = "/tmp/wr_sync_p1s3_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    sync_mock_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.server_prog.present        = true;
    mock.server_prog.chapter_uid    = 10;
    mock.server_prog.chapter_idx    = 2;
    mock.server_prog.chapter_offset = 600;
    mock.server_prog.percent        = 25;
    mock.server_prog.updated        = 1735490000LL;

    wr_hal_t hal = {
        .ctx = &mock, .http_request = sync_mock_http,
        .now_ms = sync_mock_now_ms, .random_bytes = sync_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "20003", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = { .book_id = "B_SYNC", .version = 3, .format = WR_FORMAT_EPUB };
    wr_position_t pos_600 = {
        .uid = 10, .offset = 900, .chapter = 2, .chapters = 10,
        .page = 4, .pages = 20, .sequence = 0, .updated = 1735490000LL
    };
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, &mock.server_prog, NULL), WR_OK);

    wr_sync_record_t q610 = make_local_update(10, 915, 610, 5, 20);
    wr_sync_record_t sent = {0};
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 3, &q610, &sent), WR_OK);
    ASSERT_EQ_INT(sent.local.sequence, 2);

    /* Hook: while POST(610) is in flight, user turns page to 620 (+15s -> 35s total) */
    inflight_advance_ctx_t ic = { .client = c, .queued_ok = false };
    mock.on_post_inflight = on_inflight_advance_to_620;
    mock.on_post_ctx      = &ic;

    wr_progress_t obs = {0};
    wr_err_t rc = WR_OK;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &sent, "+08:00", "p1s3_610", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_TRUE(ic.queued_ok);
    ASSERT_EQ_INT(mock.post_calls, 1);
    ASSERT_EQ_INT(obs.chapter_offset, 610);

    /* Reload disk (now at 620), reconcile 610 ack, persist & reload (simulate restart) */
    wr_sync_record_t disk = {0};
    ASSERT_EQ_INT(wr_sync_load_record(c, "B_SYNC", 3, &disk), WR_OK);
    ASSERT_EQ_INT(disk.units, 620);
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_TRUE(disk.known && disk.pending && !disk.blocked);
    ASSERT_EQ_INT(disk.base.chapter_offset, 610);
    ASSERT_EQ_INT(disk.units, 620);
    ASSERT_EQ_INT(disk.local.offset, 930);
    ASSERT_EQ_INT(disk.local.sequence, 3);
    ASSERT_EQ_INT(disk.reading_time, 15);
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 3, &disk, false), WR_OK);

    /* Post-restart reload: local position MUST still be 620 (never rolled back to 610!) */
    wr_position_t pos_after = {0};
    wr_sync_record_t rec_after = {0};
    ASSERT_EQ_INT(wr_sync_load_position(c, "B_SYNC", 3, &pos_after), WR_OK);
    ASSERT_EQ_INT(wr_sync_load_record(c, "B_SYNC", 3, &rec_after), WR_OK);
    ASSERT_EQ_INT(pos_after.offset, 930);
    ASSERT_EQ_INT(pos_after.sequence, 3);
    ASSERT_TRUE(rec_after.pending && rec_after.known && rec_after.base.chapter_offset == 610);
    ASSERT_EQ_INT(rec_after.units, 620);

    /* Next sync pushes 620 cleanly and clears pending */
    ASSERT_EQ_INT(wr_sync_once(c, &book, &rec_after, "+08:00", "p1s3_620", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, 2);
    ASSERT_EQ_INT(obs.chapter_offset, 620);
    sent = rec_after;
    ASSERT_TRUE(wr_sync_reconcile(&rec_after, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_TRUE(rec_after.known && !rec_after.pending && !rec_after.blocked);
    ASSERT_EQ_INT(rec_after.base.chapter_offset, 620);
    ASSERT_EQ_INT(rec_after.reading_time, 0);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

/* Scenario 4: Initial GET failure, POST failure (unapplied & applied-but-dropped),
 * and readback failure / lag. Never treats failure as empty progress, never clears
 * pending prematurely, and retry checks server first to avoid duplicate POSTs. */
static void test_p1_scenario4_failures_and_idempotent_retry(void) {
    char root[] = "/tmp/wr_sync_p1s4_XXXXXX";
    ASSERT_TRUE(mkdtemp(root) != NULL);

    sync_mock_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.server_prog.present        = true;
    mock.server_prog.chapter_uid    = 10;
    mock.server_prog.chapter_idx    = 2;
    mock.server_prog.chapter_offset = 600;
    mock.server_prog.percent        = 25;
    mock.server_prog.updated        = 1735490000LL;

    wr_hal_t hal = {
        .ctx = &mock, .http_request = sync_mock_http,
        .now_ms = sync_mock_now_ms, .random_bytes = sync_mock_random
    };
    wr_client_t *c = wr_client_create(&hal, NULL);
    ASSERT_TRUE(c != NULL);
    wr_session_t sess = { .vid = "20004", .access_token = "tok" };
    ASSERT_EQ_INT(wr_client_set_session(c, &sess), WR_OK);
    ASSERT_EQ_INT(wr_client_set_cache_dir(c, root), WR_OK);

    wr_book_t book = { .book_id = "B_SYNC", .version = 3, .format = WR_FORMAT_EPUB };
    wr_position_t pos_600 = {
        .uid = 10, .offset = 900, .chapter = 2, .chapters = 10,
        .page = 4, .pages = 20, .sequence = 0, .updated = 1735490000LL
    };
    ASSERT_EQ_INT(wr_sync_adopt_cloud(c, "B_SYNC", 3, &pos_600, &mock.server_prog, NULL), WR_OK);

    wr_sync_record_t q610 = make_local_update(10, 915, 610, 5, 25);
    wr_sync_record_t disk = {0};
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 3, &q610, &disk), WR_OK);

    /* (a) Initial GET fails: out_observed untouched (never treated as empty), 0 POSTs, pending stays */
    mock.net_fail_get = true;
    wr_progress_t sentinel = {
        .present = true, .chapter_uid = 777, .chapter_offset = 777
    };
    wr_progress_t obs = sentinel;
    wr_err_t rc = WR_OK;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4a", NULL, NULL, &obs, &rc),
                  WR_SYNC_RETRY);
    ASSERT_EQ_INT(rc, WR_ERR_HTTP);
    ASSERT_EQ_INT(mock.post_calls, 0);
    ASSERT_TRUE(obs.present && obs.chapter_uid == 777); /* untouched */
    ASSERT_TRUE(!wr_sync_reconcile(&disk, &disk, WR_SYNC_RETRY, &obs));
    ASSERT_TRUE(disk.pending && !disk.blocked);
    mock.net_fail_get = false;

    /* (b) POST fails before reaching server: pending stays true */
    mock.net_fail_post = true;
    mock.apply_post_even_if_fail = false;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4b", NULL, NULL, &obs, &rc),
                  WR_SYNC_RETRY);
    ASSERT_EQ_INT(rc, WR_ERR_HTTP);
    ASSERT_EQ_INT(mock.post_calls, 1);
    ASSERT_EQ_INT(mock.server_prog.chapter_offset, 600);
    ASSERT_TRUE(!wr_sync_reconcile(&disk, &disk, WR_SYNC_RETRY, &obs));
    ASSERT_TRUE(disk.pending);

    /* (c) POST applies 610 on server but HTTP response drops -> retry checks server first
     * and confirms with ZERO duplicate POSTs! */
    mock.net_fail_post = true;
    mock.apply_post_even_if_fail = true;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4c", NULL, NULL, &obs, &rc),
                  WR_SYNC_RETRY);
    ASSERT_EQ_INT(mock.post_calls, 2);
    ASSERT_EQ_INT(mock.server_prog.chapter_offset, 610);
    ASSERT_TRUE(!wr_sync_reconcile(&disk, &disk, WR_SYNC_RETRY, &obs));
    ASSERT_TRUE(disk.pending);

    mock.net_fail_post = false;
    mock.apply_post_even_if_fail = false;
    int posts_before = mock.post_calls;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4c_retry", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, posts_before); /* ZERO duplicate POSTs! */
    ASSERT_EQ_INT(obs.chapter_offset, 610);
    wr_sync_record_t sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 3, &disk, false), WR_OK);
    ASSERT_TRUE(!disk.pending && disk.base.chapter_offset == 610);

    /* (d) Readback GET fails after POST succeeded on 620 -> WR_SYNC_UNVERIFIED, pending stays;
     * retry checks GET first and confirms with ZERO duplicate POSTs! */
    wr_sync_record_t q620 = make_local_update(10, 930, 620, 6, 15);
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 3, &q620, &disk), WR_OK);
    mock.fail_get_on_call = mock.get_calls + 2; /* 1st GET succeeds, 2nd (readback) GET fails */
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4d", NULL, NULL, &obs, &rc),
                  WR_SYNC_UNVERIFIED);
    ASSERT_EQ_INT(rc, WR_ERR_HTTP);
    ASSERT_EQ_INT(mock.server_prog.chapter_offset, 620);
    ASSERT_TRUE(!wr_sync_reconcile(&disk, &disk, WR_SYNC_UNVERIFIED, &obs));
    ASSERT_TRUE(disk.pending);

    mock.fail_get_on_call = 0;
    posts_before = mock.post_calls;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4d_retry", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, posts_before); /* ZERO duplicate POSTs! */
    ASSERT_EQ_INT(obs.chapter_offset, 620);
    sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_EQ_INT(wr_sync_save_record(c, "B_SYNC", 3, &disk, false), WR_OK);
    ASSERT_TRUE(!disk.pending && disk.base.chapter_offset == 620);

    /* (e) Readback lags after POST on 630 -> WR_SYNC_UNVERIFIED, pending stays;
     * once server propagation finishes, retry confirms with ZERO duplicate POSTs! */
    wr_sync_record_t q630 = make_local_update(10, 945, 630, 7, 10);
    ASSERT_EQ_INT(wr_sync_queue_local(c, "B_SYNC", 3, &q630, &disk), WR_OK);
    mock.lag_after_post = true;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4e", NULL, NULL, &obs, &rc),
                  WR_SYNC_UNVERIFIED);
    ASSERT_EQ_INT(rc, WR_OK);
    ASSERT_EQ_INT(obs.chapter_offset, 620);
    ASSERT_TRUE(!wr_sync_reconcile(&disk, &disk, WR_SYNC_UNVERIFIED, &obs));
    ASSERT_TRUE(disk.pending);

    /* Server finishes applying 630 before retry */
    mock.lag_after_post = false;
    mock.server_prog.chapter_offset = 630;
    mock.server_prog.updated        = 1735500999LL;
    posts_before = mock.post_calls;
    ASSERT_EQ_INT(wr_sync_once(c, &book, &disk, "+08:00", "p1s4e_retry", NULL, NULL, &obs, &rc),
                  WR_SYNC_CONFIRMED);
    ASSERT_EQ_INT(mock.post_calls, posts_before); /* ZERO duplicate POSTs! */
    ASSERT_EQ_INT(obs.chapter_offset, 630);
    sent = disk;
    ASSERT_TRUE(wr_sync_reconcile(&disk, &sent, WR_SYNC_CONFIRMED, &obs));
    ASSERT_TRUE(!disk.pending && !disk.blocked && disk.base.chapter_offset == 630);

    wr_client_destroy(c);
    ASSERT_EQ_INT(rm_rf(root), 0);
}

int main(void) {
    RUN_TEST(test_wrp_wire_formats);
    RUN_TEST(test_wrq_wire_and_invariants);
    RUN_TEST(test_atomic_persistence_and_wal_recovery);
    RUN_TEST(test_utf8_utf16_offsets);
    RUN_TEST(test_sync_state_machine);
    RUN_TEST(test_p1_scenario1_adopt_verified_and_sync);
    RUN_TEST(test_p1_scenario2_conflict_and_resolutions);
    RUN_TEST(test_p1_scenario3_inflight_advance_no_rollback);
    RUN_TEST(test_p1_scenario4_failures_and_idempotent_retry);

    printf("\nSummary: %d/%d sync tests passed.\n", g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
