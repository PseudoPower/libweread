#include "wr_hal_esp32.h"

#ifdef ESP_PLATFORM

#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_random.h>
#include <nvs.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

struct wr_hal_esp32 {
    char nvs_ns[16]; /* NVS namespace max 15 chars + NUL */
    bool use_psram;
};

/* ============================================================================
 * esp_http_client Streaming HTTPS Implementation
 * ========================================================================== */

typedef struct {
    wr_http_on_header_cb on_header;
    wr_http_on_body_cb on_body;
    void *cb_ctx;
    bool aborted;
} esp_http_cb_ctx_t;

static esp_err_t esp_http_event_handler(esp_http_client_event_t *evt) {
    esp_http_cb_ctx_t *ctx = (esp_http_cb_ctx_t *)evt->user_data;
    if (!ctx) return ESP_OK;

    switch (evt->event_id) {
        case HTTP_EVENT_ON_HEADER:
            if (ctx->on_header && evt->header_key && evt->header_value) {
                ctx->on_header(evt->header_key, evt->header_value, ctx->cb_ctx);
            }
            break;

        case HTTP_EVENT_ON_DATA:
            if (ctx->aborted) return ESP_FAIL;
            if (ctx->on_body && evt->data && evt->data_len > 0) {
                if (!ctx->on_body((const uint8_t *)evt->data, (size_t)evt->data_len, ctx->cb_ctx)) {
                    ctx->aborted = true;
                    return ESP_FAIL;
                }
            }
            break;

        default:
            break;
    }
    return ESP_OK;
}

static wr_err_t esp32_http_request(void *ctx,
                                   const wr_http_req_t *req,
                                   wr_http_on_header_cb on_header,
                                   wr_http_on_body_cb on_body,
                                   void *cb_ctx,
                                   wr_http_resp_t *resp) {
    (void)ctx;
    if (!req || !req->url || !resp) return WR_ERR_INVALID_ARG;
    resp->status_code = 0;

    esp_http_cb_ctx_t cb = { on_header, on_body, cb_ctx, false };

    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = req->url;
    cfg.disable_auto_redirect = req->no_redirect;
    cfg.method = (req->method == WR_HTTP_POST) ? HTTP_METHOD_POST : HTTP_METHOD_GET;
    cfg.timeout_ms = (req->timeout_ms > 0) ? (int)req->timeout_ms : 15000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = esp_http_event_handler;
    cfg.user_data = &cb;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return WR_ERR_NOMEM;

    for (size_t i = 0; i < req->header_count; ++i) {
        if (req->headers[i].name && req->headers[i].value) {
            esp_http_client_set_header(client, req->headers[i].name, req->headers[i].value);
        }
    }

    if (req->method == WR_HTTP_POST && req->body && req->body_len > 0) {
        esp_http_client_set_post_field(client, (const char *)req->body, (int)req->body_len);
    }

    esp_err_t err = esp_http_client_perform(client);
    resp->status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (cb.aborted) return WR_ERR_ABORTED;
    if (err != ESP_OK) return WR_ERR_HTTP;
    return WR_OK;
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
    free(p);
}

#endif /* ESP_PLATFORM */
