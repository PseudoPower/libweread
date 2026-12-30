#ifndef WEREAD_H
#define WEREAD_H

#include "weread_hal.h"
#include "weread_types.h"
#include "weread_reader.h"
#include "weread_epub.h"
#include "weread_offline.h"
#include "weread_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *base_url;    /* NULL -> default "https://i.weread.qq.com" */
    const char *device_name; /* NULL -> default "eink" */
    const char *app_ver;     /* NULL -> default "2.1.2.10245900" */
    const char *os_ver;      /* NULL -> default "12" */
    int channel_id;          /* default 0 */
    uint32_t timeout_ms;     /* 0 -> default 15000 ms */
} wr_config_t;

/* ============================================================================
 * Lifecycle & Session Management
 * ========================================================================== */

wr_client_t *wr_client_create(const wr_hal_t *hal, const wr_config_t *cfg);
void wr_client_destroy(wr_client_t *client);

/* Returns last HTTP/server error details for diagnostics */
void wr_client_last_error(const wr_client_t *client, wr_error_detail_t *out);

/* Returns persistent deviceId (e.g. "eink<hex>"), auto-generating on first call */
const char *wr_client_device_id(wr_client_t *client);

/* Session inspection & manual override */
bool wr_client_is_logged_in(const wr_client_t *client);
void wr_client_get_session(const wr_client_t *client, wr_session_t *out);
wr_err_t wr_client_set_session(wr_client_t *client, const wr_session_t *session);
void wr_client_logout_local(wr_client_t *client);

/* ============================================================================
 * 1. WeChat QR Code Authentication
 * ========================================================================== */

/* Step 1+2: /wxticket -> open.weixin.qq.com/connect/sdk/qrconnect */
wr_err_t wr_auth_start_qr(wr_client_t *client, wr_qr_session_t *out_qr);
void wr_qr_session_free(wr_client_t *client, wr_qr_session_t *qr);

/* Step 3: single long-poll iteration against long.open.weixin.qq.com (up to 60s).
 * When *out_status == WR_QR_CONFIRMED, wx_code_buf receives the auth code. */
wr_err_t wr_auth_poll_qr(wr_client_t *client,
                         wr_qr_session_t *qr,
                         wr_qr_status_t *out_status,
                         char *wx_code_buf,
                         size_t wx_code_buf_size);

/* Step 4: POST /login with wx_code, populates & persists session */
wr_err_t wr_auth_login(wr_client_t *client, const char *wx_code);

/* Step 5: POST /login with refreshToken (also triggered automatically on 401/-2012) */
wr_err_t wr_auth_refresh(wr_client_t *client, const char *ref_cgi);

/* ============================================================================
 * 2. Bookshelf Listing (Two-Stage Memory-Friendly Sync)
 * ========================================================================== */

/* GET /shelf/sync?synckey=<synckey>&onlyBookid=1 */
wr_err_t wr_shelf_sync_ids(wr_client_t *client,
                           int64_t synckey,
                           wr_shelf_id_cb on_id,
                           void *user_ctx,
                           int64_t *out_synckey,
                           int32_t *out_book_count);

/* POST /shelf/syncbook (recommended batch size: 20..50 books on ESP32-S3).
 * WR_OK indicates only that the HTTP transport and JSON response parsing succeeded
 * (for example, HTTP 200 with {"books":[]} or a partial/mismatched books array still
 * returns WR_OK); it does NOT guarantee that every requested book_id was returned.
 * Callers must verify completeness of the actual book_id set delivered via on_book
 * against book_ids[0..book_id_count-1] before committing or replacing shelf snapshots. */
wr_err_t wr_shelf_fetch_books(wr_client_t *client,
                              const char *const *book_ids,
                              size_t book_id_count,
                              wr_book_cb on_book,
                              void *user_ctx);

/* Convenience one-shot sync: GET /shelf/sync?synckey=<synckey>&lectureSynckey=0 */
wr_err_t wr_shelf_sync_full(wr_client_t *client,
                            int64_t synckey,
                            wr_book_cb on_book,
                            void *user_ctx,
                            int64_t *out_synckey);

/* ============================================================================
 * 3. Chapter Catalog & Download + Decrypt + Unpack
 * ========================================================================== */

/* Read a single book's current server position using the active session.
 * An explicit empty record is distinct from a missing/invalid response.
 * On failure the destination is untouched. No reading time is reported. */
typedef struct {
    bool present;
    int32_t chapter_uid, chapter_idx, chapter_offset;
    int32_t percent;
    int64_t updated;
} wr_progress_t;

typedef struct {
    int32_t book_version;     /* wr_book_t.version (0 allowed for uploaded CB_* books) */
    int32_t chapter_uid;      /* >= 0 */
    int32_t chapter_idx;      /* 1-based chapter index */
    int32_t chapter_offset;   /* UTF-16 code units within chapter, >= 0 */
    int32_t chapter_progress; /* 0..100 */
    int32_t progress;         /* 0..100 overall book percent, or -1 to omit */
    int32_t reading_time;     /* elapsed reading seconds >= 0 (0 for position-only sync) */
    const char *summary;      /* optional short text snippet (NULL -> "") */
    const char *timezone;     /* optional "+08:00" offset string (NULL -> "+08:00") */
} wr_progress_update_t;

wr_err_t wr_book_get_progress(wr_client_t *client, const char *book_id, wr_progress_t *out);
wr_err_t wr_book_update_progress(wr_client_t *client,
                                 const char *book_id,
                                 const wr_progress_update_t *update);

/* POST /book/chapterInfos */
wr_err_t wr_book_get_chapters(wr_client_t *client,
                              const char *book_id,
                              int64_t synckey,
                              wr_chapter_cb on_chapter,
                              void *user_ctx,
                              int64_t *out_synckey);

/* GET /book/chapterdownload -> decrypt (AES encryptkey + ZipCrypto) -> unpack (ZIP/TAR) -> stream */
wr_err_t wr_book_download_chapter(wr_client_t *client,
                                  const wr_book_t *book,
                                  int32_t chapter_uid,
                                  const wr_download_opts_t *opts,
                                  wr_data_cb on_output,
                                  void *user_ctx);

/* ============================================================================
 * 4. Standalone Utilities (exposed for custom pipelines / testing)
 * ========================================================================== */

/* Optional file cache. Pass an existing private directory on POSIX or a
 * mounted ESP-IDF VFS. Each client is single-writer. NULL disables caching.
 * Metadata reads default to network; set max_age_ms > 0 to reuse recent JSON.
 * UINT32_MAX reads snapshots of any age without accessing the network. */
wr_err_t wr_client_set_cache_dir(wr_client_t *client, const char *directory);
void wr_client_set_metadata_max_age(wr_client_t *client, uint32_t max_age_ms);

#ifdef __cplusplus
}
#endif

#include "weread_sync.h"
#ifdef WR_WITH_IKB
#include "weread_ikb.h"
#endif

#endif /* WEREAD_H */
