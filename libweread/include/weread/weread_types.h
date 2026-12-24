#ifndef WEREAD_TYPES_H
#define WEREAD_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wr_client wr_client_t;

/* ============================================================================
 * Error Codes
 * ========================================================================== */

typedef enum {
    WR_OK = 0,
    WR_ERR_INVALID_ARG = -1,
    WR_ERR_NOMEM = -2,
    WR_ERR_HTTP = -3,
    WR_ERR_JSON = -4,
    WR_ERR_CRYPTO = -5,
    WR_ERR_ARCHIVE = -6,
    WR_ERR_STORAGE = -7,
    WR_ERR_NOT_LOGGED_IN = -8,
    WR_ERR_AUTH_EXPIRED = -9,      /* refreshToken invalid or kicked out (-2013 / -2004) */
    WR_ERR_CAPTCHA_REQUIRED = -10, /* TCaptcha triggered (-2041) */
    WR_ERR_NEED_PAY = -11,         /* HTTP 402 paid chapter */
    WR_ERR_BOOK_VERSION = -12,     /* HTTP 499 / -2063 bookVersion updated */
    WR_ERR_BOOK_SOLDOUT = -13,     /* HTTP 499 / -2030 book sold out */
    WR_ERR_SERVER = -14,           /* Other server error */
    WR_ERR_ABORTED = -15           /* Aborted by user callback */
} wr_err_t;

const char *wr_err_str(wr_err_t err);

/* ============================================================================
 * Domain Constants & Limits (sized for ESP32-S3 friendliness)
 * ========================================================================== */

#define WR_MAX_VID_LEN          32
#define WR_MAX_TOKEN_LEN        256
#define WR_MAX_DEVICE_ID_LEN    80
#define WR_MAX_BOOK_ID_LEN      64
#define WR_MAX_UUID_LEN         96
#define WR_MAX_TITLE_LEN        192
#define WR_MAX_AUTHOR_LEN       128
#define WR_MAX_FORMAT_LEN       16
#define WR_MAX_COVER_URL_LEN    256
#define WR_MAX_ERRMSG_LEN       192

typedef enum {
    WR_FORMAT_UNKNOWN = 0,
    WR_FORMAT_EPUB = 1,
    WR_FORMAT_TXT = 2,
    WR_FORMAT_PDF = 3
} wr_book_format_t;

typedef enum {
    WR_QR_WAITING = 0,   /* wx_errcode 408: keep polling */
    WR_QR_SCANNED = 1,   /* wx_errcode 404: scanned, waiting confirmation */
    WR_QR_CONFIRMED = 2, /* wx_errcode 405: confirmed, wx_code is ready */
    WR_QR_TIMEOUT = 3,   /* wx_errcode 402: QR expired */
    WR_QR_CANCELED = 4,  /* wx_errcode 403: user canceled */
    WR_QR_ERROR = 5      /* wx_errcode 500 or network/parse error */
} wr_qr_status_t;

/* ============================================================================
 * Domain Structs
 * ========================================================================== */

typedef struct {
    char vid[WR_MAX_VID_LEN];
    char access_token[WR_MAX_TOKEN_LEN];
    char refresh_token[WR_MAX_TOKEN_LEN];
    char user_name[WR_MAX_AUTHOR_LEN];
} wr_session_t;

typedef struct {
    char uuid[WR_MAX_UUID_LEN];
    int last_errcode;
    uint8_t *qr_image;     /* Decoded QR image bytes (PNG/JPEG); caller frees via wr_qr_session_free() */
    size_t qr_image_len;
} wr_qr_session_t;

typedef struct {
    char book_id[WR_MAX_BOOK_ID_LEN];
    int32_t type;
} wr_shelf_id_t;

typedef struct {
    char book_id[WR_MAX_BOOK_ID_LEN];
    char title[WR_MAX_TITLE_LEN];
    char author[WR_MAX_AUTHOR_LEN];
    char format_str[WR_MAX_FORMAT_LEN];
    wr_book_format_t format;
    int32_t version;
    int32_t chapter_size;
    int32_t soldout;
    int64_t read_update_time;
    /* Optional reading progress matched from bookProgress */
    int32_t progress_percent;
    int32_t progress_chapter_uid;
    int32_t progress_chapter_idx;
    int32_t progress_chapter_offset;
    char cover[WR_MAX_COVER_URL_LEN];
} wr_book_t;

typedef struct {
    int32_t chapter_uid;
    int32_t chapter_idx;
    int32_t level;
    int32_t word_count;
    bool paid;
    char title[WR_MAX_TITLE_LEN];
    char tar[512]; /* Optional chapter image archive URL */
} wr_chapter_t;

typedef struct {
    int http_status;
    int server_errcode;
    char server_errmsg[WR_MAX_ERRMSG_LEN];
    int32_t new_book_version; /* populated on WR_ERR_BOOK_VERSION (-2063) */
} wr_error_detail_t;

/* ============================================================================
 * Streaming Callbacks
 * Return true to continue, false to abort early (returns WR_ERR_ABORTED).
 * ========================================================================== */

typedef bool (*wr_shelf_id_cb)(const wr_shelf_id_t *item, void *user_ctx);
typedef bool (*wr_book_cb)(const wr_book_t *book, void *user_ctx);
typedef bool (*wr_chapter_cb)(const wr_chapter_t *chapter, void *user_ctx);
typedef bool (*wr_data_cb)(const uint8_t *data, size_t len, void *user_ctx);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_TYPES_H */
