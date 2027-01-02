#include "wr_hal_esp32.h"

#ifdef ESP_PLATFORM

#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_idf_version.h>
#include <esp_timer.h>
#include <limits.h>
#include <stdio.h>
#include <esp_random.h>
#include <nvs.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

struct wr_hal_esp32 {
    char nvs_ns[16]; /* NVS namespace max 15 chars + NUL */
    bool use_psram;
    void *request_ctx;
    bool (*cancelled)(void *);
    void (*socket_changed)(void *, int);
    bool keep_connection;
    esp_http_client_handle_t kept; /* connected and idle, or NULL */
    int64_t kept_at;
};

/* ============================================================================
 * esp_http_client Streaming HTTPS Implementation
 * ========================================================================== */

typedef struct {
    wr_http_on_header_cb on_header;
    void *cb_ctx;
} esp_http_cb_ctx_t;

static esp_err_t esp_http_event_handler(esp_http_client_event_t *evt) {
    esp_http_cb_ctx_t *ctx = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_HEADER && ctx && ctx->on_header &&
        evt->header_key && evt->header_value) {
        ctx->on_header(evt->header_key, evt->header_value, ctx->cb_ctx);
    }
    return ESP_OK;
}

static bool cancelled(const wr_hal_esp32_t *p) {
    return p->cancelled && p->cancelled(p->request_ctx);
}

#define KEEP_US (10 * 1000000LL)

static void drop_kept(wr_hal_esp32_t *p) {
    if (p->kept) esp_http_client_cleanup(p->kept);
    p->kept = NULL;
}

/* The client of the last request, if its connection may still be up. Takes it out of p. */
static esp_http_client_handle_t take_kept(wr_hal_esp32_t *p, const esp_http_client_config_t *cfg) {
    if (p->kept && (esp_timer_get_time() - p->kept_at > KEEP_US ||
                    esp_http_client_set_url(p->kept, cfg->url) != ESP_OK ||
                    esp_http_client_set_method(p->kept, cfg->method) != ESP_OK ||
                    esp_http_client_set_timeout_ms(p->kept, cfg->timeout_ms) != ESP_OK ||
                    esp_http_client_set_user_data(p->kept, cfg->user_data) != ESP_OK))
        drop_kept(p);
    esp_http_client_handle_t client = p->kept;
    p->kept = NULL;
    return client;
}

/* *stale: an old connection turned out to be closed, nothing was answered. */
static wr_err_t request_once(wr_hal_esp32_t *p,
                             const wr_http_req_t *req,
                             wr_http_on_header_cb on_header,
                             wr_http_on_body_cb on_body,
                             void *cb_ctx,
                             wr_http_resp_t *resp,
                             bool *stale) {
    *stale = false;
    if (!p || !req || !req->url || !resp || req->body_len > INT_MAX ||
        (req->body_len && !req->body) || strncmp(req->url, "https://", 8)) return WR_ERR_INVALID_ARG;
    resp->status_code = 0;
    if (cancelled(p)) return WR_ERR_ABORTED;

    const int timeout = req->timeout_ms && req->timeout_ms <= INT_MAX ? (int)req->timeout_ms : 15000;
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout * 1000;
    esp_http_cb_ctx_t cb = { on_header, cb_ctx };
    esp_http_client_config_t cfg = {
        .url = req->url,
        .disable_auto_redirect = true, /* redirect policy belongs to the core */
        .method = req->method == WR_HTTP_POST ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = timeout < 10000 ? timeout : 10000,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = esp_http_event_handler,
        .user_data = &cb,
    };
    esp_http_client_handle_t client = take_kept(p, &cfg);
    const bool reused = client != NULL;
    if (!client) client = esp_http_client_init(&cfg);
    if (!client) return WR_ERR_NOMEM;
    wr_err_t rc = WR_ERR_HTTP;
    char *buffer = NULL;
    for (size_t i = 0; i < req->header_count; i++) {
        if (!req->headers[i].name || !req->headers[i].value ||
            esp_http_client_set_header(client, req->headers[i].name, req->headers[i].value) != ESP_OK)
            goto done;
    }

    /* perform() handles 401 as HTTP authentication and can swallow the
     * response needed for token refresh. Stream the original status/body. */
    if (esp_http_client_open(client, (int)req->body_len) != ESP_OK) {
        *stale = reused;
        goto done;
    }
#if ESP_IDF_VERSION_MAJOR >= 6
    if (p->socket_changed) p->socket_changed(p->request_ctx, esp_http_client_get_socket(client));
#endif
    for (size_t sent = 0; sent < req->body_len;) {
        if (cancelled(p) || esp_timer_get_time() >= deadline) goto done;
        int n = esp_http_client_write(client, (const char *)req->body + sent, (int)(req->body_len - sent));
        if (n <= 0) goto done;
        sent += n;
    }
    int64_t left = (deadline - esp_timer_get_time()) / 1000;
    if (cancelled(p) || left <= 0 || esp_http_client_set_timeout_ms(client, (int)left) != ESP_OK) goto done;
    int64_t length = esp_http_client_fetch_headers(client);
    if (length < 0) {
        *stale = reused && length != -ESP_ERR_HTTP_EAGAIN; /* not after a timeout */
        goto done;
    }
    resp->status_code = esp_http_client_get_status_code(client);
    if (resp->status_code <= 0) goto done;
    if (resp->status_code == 204 || resp->status_code == 304 ||
        (resp->status_code >= 300 && resp->status_code < 400 && req->no_redirect)) {
        rc = WR_OK;
        goto done;
    }
    buffer = malloc(2048);
    if (!buffer) {
        rc = WR_ERR_NOMEM;
        goto done;
    }
    int64_t received = 0;
    for (;;) {
        left = (deadline - esp_timer_get_time()) / 1000;
        if (cancelled(p) || left <= 0 || esp_http_client_set_timeout_ms(client, (int)left) != ESP_OK) break;
        int n = esp_http_client_read(client, buffer, 2048);
        if (n <= 0) {
            if ((n == 0 && esp_http_client_is_complete_data_received(client) &&
                 (length == 0 || received == length)) || (resp->status_code == 401 && !received)) rc = WR_OK;
            break;
        }
        received += n;
        if (on_body && !on_body((const uint8_t *)buffer, (size_t)n, cb_ctx)) {
            rc = WR_ERR_ABORTED;
            break;
        }
        if (length > 0 && received == length && esp_http_client_is_complete_data_received(client)) {
            rc = WR_OK;
            break;
        }
    }
done:
    if (p->socket_changed) p->socket_changed(p->request_ctx, -1);
    free(buffer);
    if (cancelled(p)) rc = WR_ERR_ABORTED;
    bool keep = p->keep_connection && rc == WR_OK && resp->status_code == 200 &&
                esp_http_client_is_complete_data_received(client) && esp_http_client_is_persistent_connection(client);
    for (size_t i = 0; keep && i < req->header_count; i++)
        keep = esp_http_client_delete_header(client, req->headers[i].name) == ESP_OK;
    if (keep) {
        esp_http_client_set_user_data(client, NULL); /* cb ends here */
        p->kept = client;
        p->kept_at = esp_timer_get_time();
    } else {
        esp_http_client_cleanup(client);
    }
    return rc;
}

static wr_err_t esp32_http_request(void *ctx,
                                   const wr_http_req_t *req,
                                   wr_http_on_header_cb on_header,
                                   wr_http_on_body_cb on_body,
                                   void *cb_ctx,
                                   wr_http_resp_t *resp) {
    bool stale;
    wr_err_t rc = request_once(ctx, req, on_header, on_body, cb_ctx, resp, &stale);
    if (stale && rc != WR_ERR_ABORTED) rc = request_once(ctx, req, on_header, on_body, cb_ctx, resp, &stale);
    return rc;
}

/* ============================================================================
 * NVS KV Store
 * ========================================================================== */

static bool esp32_kv_get(void *ctx, const char *key, char *buf, size_t buf_size) {
    wr_hal_esp32_t *p = (wr_hal_esp32_t *)ctx;
    if (!p || !key || !buf || buf_size == 0) return false;

    nvs_handle_t h;
    if (nvs_open(p->nvs_ns, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t required = buf_size;
    esp_err_t err = nvs_get_str(h, key, buf, &required);
    nvs_close(h);
    return err == ESP_OK;
}

static bool esp32_kv_set(void *ctx, const char *key, const char *value) {
    wr_hal_esp32_t *p = (wr_hal_esp32_t *)ctx;
    if (!p || !key || !value) return false;

    nvs_handle_t h;
    if (nvs_open(p->nvs_ns, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_str(h, key, value);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

static bool esp32_kv_del(void *ctx, const char *key) {
    wr_hal_esp32_t *p = (wr_hal_esp32_t *)ctx;
    if (!p || !key) return false;

    nvs_handle_t h;
    if (nvs_open(p->nvs_ns, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND);
}

/* ============================================================================
 * Time, Hardware RNG, PSRAM Allocator & ESP_LOG
 * ========================================================================== */

static int64_t esp32_now_ms(void *ctx) {
    (void)ctx;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000L);
}

static void esp32_random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    if (out && len > 0) {
        esp_fill_random(out, len);
    }
}

static void *esp32_malloc(void *ctx, size_t size) {
    wr_hal_esp32_t *p = (wr_hal_esp32_t *)ctx;
    if (p && p->use_psram) {
        void *ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ptr) return ptr;
    }
    return malloc(size);
}

static void *esp32_realloc(void *ctx, void *ptr, size_t size) {
    wr_hal_esp32_t *p = (wr_hal_esp32_t *)ctx;
    if (p && p->use_psram) {
        void *nptr = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (nptr) return nptr;
    }
    return realloc(ptr, size);
}

static void esp32_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

static void esp32_log(void *ctx, wr_log_level_t level, const char *tag, const char *msg) {
    (void)ctx;
    const char *t = tag ? tag : "weread";
    const char *m = msg ? msg : "";
    switch (level) {
        case WR_LOG_ERROR: ESP_LOGE(t, "%s", m); break;
        case WR_LOG_WARN:  ESP_LOGW(t, "%s", m); break;
        case WR_LOG_INFO:  ESP_LOGI(t, "%s", m); break;
        case WR_LOG_DEBUG: ESP_LOGD(t, "%s", m); break;
    }
}

/* ============================================================================
 * Public Lifecycle
 * ========================================================================== */

wr_hal_esp32_t *wr_hal_esp32_create(const wr_hal_esp32_cfg_t *cfg) {
    wr_hal_esp32_t *p = (wr_hal_esp32_t *)calloc(1, sizeof(wr_hal_esp32_t));
    if (!p) return NULL;
    const char *ns = (cfg && cfg->nvs_namespace && cfg->nvs_namespace[0]) ? cfg->nvs_namespace : "weread";
    snprintf(p->nvs_ns, sizeof(p->nvs_ns), "%s", ns);
    p->use_psram = cfg ? cfg->use_psram : true;
    if (cfg) {
        p->request_ctx = cfg->request_ctx;
        p->cancelled = cfg->cancelled;
        p->socket_changed = cfg->socket_changed;
        p->keep_connection = cfg->keep_connection;
    }
    return p;
}

void wr_hal_esp32_fill(wr_hal_esp32_t *p, wr_hal_t *out_hal) {
    if (!out_hal) return;
    memset(out_hal, 0, sizeof(*out_hal));
    out_hal->ctx = p;
    out_hal->http_request = esp32_http_request;
    out_hal->kv_get = esp32_kv_get;
    out_hal->kv_set = esp32_kv_set;
    out_hal->kv_del = esp32_kv_del;
    out_hal->now_ms = esp32_now_ms;
    out_hal->random_bytes = esp32_random_bytes;
    out_hal->malloc_fn = esp32_malloc;
    out_hal->realloc_fn = esp32_realloc;
    out_hal->free_fn = esp32_free;
    out_hal->log_fn = esp32_log;
}

void wr_hal_esp32_destroy(wr_hal_esp32_t *p) {
    if (p) drop_kept(p);
    free(p);
}

#endif /* ESP_PLATFORM */
