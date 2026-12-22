#ifndef WEREAD_H
#define WEREAD_H

#include "weread_hal.h"
#include "weread_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wr_client wr_client_t;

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

/* POST /shelf/syncbook (recommended batch size: 20..50 books on ESP32-S3) */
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

/* POST /book/chapterInfos */
wr_err_t wr_book_get_chapters(wr_client_t *client,
                              const char *book_id,
                              int64_t synckey,
                              wr_chapter_cb on_chapter,
                              void *user_ctx,
                              int64_t *out_synckey);

typedef struct {
    bool include_epub_meta_chapter; /* If true and format==EPUB, sends chapters="0,<uid>" */
    bool strip_html_to_text;        /* If true, streams clean UTF-8 plain text; if false, raw XHTML/TXT */
    bool preview_only;              /* preview=1 query flag */
} wr_download_opts_t;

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

/* Streaming XHTML -> UTF-8 plain text converter (constant RAM, no DOM) */
typedef struct {
    int state;
    char tag_buf[32];
    size_t tag_len;
    bool is_closing_tag;
    int skip_depth;     /* >0 inside <head>, <style>, <script> */
    char skip_tag[16];
    char entity_buf[16];
    size_t entity_len;
    bool pending_space;
    int pending_newlines;
    bool emitted_any;
    wr_data_cb on_text;
    void *user_ctx;
    bool aborted;
} wr_xhtml_cleaner_t;

void wr_xhtml_cleaner_init(wr_xhtml_cleaner_t *cleaner, wr_data_cb on_text, void *user_ctx);
bool wr_xhtml_cleaner_feed(wr_xhtml_cleaner_t *cleaner, const uint8_t *data, size_t len);
bool wr_xhtml_cleaner_finish(wr_xhtml_cleaner_t *cleaner);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_H */
