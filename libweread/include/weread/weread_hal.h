#ifndef WEREAD_HAL_H
#define WEREAD_HAL_H

#include "weread_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WR_HTTP_GET = 0,
    WR_HTTP_POST = 1
} wr_http_method_t;

typedef struct {
    const char *name;
    const char *value;
} wr_http_header_t;

typedef struct {
    wr_http_method_t method;
    const char *url;
    const wr_http_header_t *headers;
    size_t header_count;
    const uint8_t *body;
    size_t body_len;
    uint32_t timeout_ms;
    bool no_redirect; /* Resource requests must stay on the validated host. */
} wr_http_req_t;

/* Called for each response header (name/value are NUL-terminated) */
typedef void (*wr_http_on_header_cb)(const char *name, const char *value, void *user_ctx);

/* Called for each response body chunk. Return true to continue, false to abort. */
typedef bool (*wr_http_on_body_cb)(const uint8_t *chunk, size_t len, void *user_ctx);

typedef struct {
    int status_code; /* HTTP status code, e.g. 200, 401, 402, 499 */
} wr_http_resp_t;

typedef enum {
    WR_LOG_ERROR = 1,
    WR_LOG_WARN  = 2,
    WR_LOG_INFO  = 3,
    WR_LOG_DEBUG = 4
} wr_log_level_t;

/*
 * Platform Abstraction Layer (HAL).
 * Implement these callbacks for your target platform (see ports/posix and ports/esp32).
 */
typedef struct {
    void *ctx;

    /* Required: perform synchronous streaming HTTPS request.
     * Returns WR_OK if an HTTP response was received (even 4xx/5xx, reported in resp->status_code).
     * Returns WR_ERR_HTTP on transport/TLS/timeout failure. */
    wr_err_t (*http_request)(void *ctx,
                             const wr_http_req_t *req,
                             wr_http_on_header_cb on_header,
                             wr_http_on_body_cb on_body,
                             void *cb_ctx,
                             wr_http_resp_t *resp);

    /* Optional (recommended): persistent KV store for deviceId & session tokens.
     * kv_get writes NUL-terminated string to buf (capacity buf_size) and returns true if found. */
    bool (*kv_get)(void *ctx, const char *key, char *buf, size_t buf_size);
    bool (*kv_set)(void *ctx, const char *key, const char *value);
    bool (*kv_del)(void *ctx, const char *key);

    /* Required: current Unix epoch time in milliseconds (ESP32 must sync SNTP first). */
    int64_t (*now_ms)(void *ctx);

    /* Required: fill buffer with cryptographically/hardware-strong random bytes. */
    void (*random_bytes)(void *ctx, uint8_t *out, size_t len);

    /* Optional: custom heap allocator (e.g. heap_caps_malloc(MALLOC_CAP_SPIRAM) on ESP32-S3).
     * Defaults to stdlib malloc/realloc/free if NULL. */
    void *(*malloc_fn)(void *ctx, size_t size);
    void *(*realloc_fn)(void *ctx, void *ptr, size_t size);
    void  (*free_fn)(void *ctx, void *ptr);

    /* Optional: logger callback. */
    void (*log_fn)(void *ctx, wr_log_level_t level, const char *tag, const char *msg);
} wr_hal_t;

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_HAL_H */
