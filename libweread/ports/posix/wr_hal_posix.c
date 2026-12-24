#define _POSIX_C_SOURCE 200809L

#include "wr_hal_posix.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

struct wr_hal_posix {
    char kv_path[512];
    bool verbose_log;
    atomic_bool cancelled;
};

/* ============================================================================
 * libcurl Streaming HTTP Implementation
 * ========================================================================== */

typedef struct {
    wr_http_on_header_cb on_header;
    wr_http_on_body_cb on_body;
    void *cb_ctx;
    bool aborted;
} curl_cb_ctx_t;

static size_t curl_header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
    size_t total = size * nitems;
    curl_cb_ctx_t *ctx = (curl_cb_ctx_t *)userdata;
    if (!ctx || !ctx->on_header || total == 0) return total;

    const char *colon = (const char *)memchr(buffer, ':', total);
    if (!colon) return total;

    size_t name_len = (size_t)(colon - buffer);
    char name[128];
    if (name_len >= sizeof(name)) name_len = sizeof(name) - 1;
    memcpy(name, buffer, name_len);
    name[name_len] = '\0';

    const char *val_start = colon + 1;
    size_t val_len = total - (size_t)(val_start - buffer);
    while (val_len > 0 && (*val_start == ' ' || *val_start == '\t')) {
        val_start++;
        val_len--;
    }
    while (val_len > 0 && (val_start[val_len - 1] == '\r' ||
                           val_start[val_len - 1] == '\n' ||
                           val_start[val_len - 1] == ' ' ||
                           val_start[val_len - 1] == '\t')) {
        val_len--;
    }

    char value[1024];
    if (val_len >= sizeof(value) && !strcasecmp(name, "Location")) return total;
    if (val_len >= sizeof(value)) val_len = sizeof(value) - 1;
    memcpy(value, val_start, val_len);
    value[val_len] = '\0';

    ctx->on_header(name, value, ctx->cb_ctx);
    return total;
}

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    curl_cb_ctx_t *ctx = (curl_cb_ctx_t *)userdata;
    if (!ctx || !ctx->on_body || total == 0) return total;

    if (!ctx->on_body((const uint8_t *)ptr, total, ctx->cb_ctx)) {
        ctx->aborted = true;
        return 0; /* aborts curl_easy_perform with CURLE_WRITE_ERROR */
    }
    return total;
}

void wr_hal_posix_set_cancelled(wr_hal_posix_t *p, bool cancelled) {
    atomic_store(&p->cancelled, cancelled);
}

static int check_cancel(void *ctx, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    wr_hal_posix_t *p = ctx;
    return atomic_load(&p->cancelled) ? 1 : 0;
}

static wr_err_t posix_http_request(void *ctx,
                                   const wr_http_req_t *req,
                                   wr_http_on_header_cb on_header,
                                   wr_http_on_body_cb on_body,
                                   void *cb_ctx,
                                   wr_http_resp_t *resp) {
    if (!req || !req->url || !resp) return WR_ERR_INVALID_ARG;
    resp->status_code = 0;

    CURL *curl = curl_easy_init();
    if (!curl) return WR_ERR_NOMEM;

    bool follow_redirects = req->method == WR_HTTP_GET && !req->no_redirect;
    struct curl_slist *hdrs = NULL;
    for (size_t i = 0; i < req->header_count; ++i) {
        if (req->headers[i].name && strcmp(req->headers[i].name, "accessToken") == 0) {
            follow_redirects = false;
        }
        char line[768];
        snprintf(line, sizeof(line), "%s: %s",
                 req->headers[i].name ? req->headers[i].name : "",
                 req->headers[i].value ? req->headers[i].value : "");
        hdrs = curl_slist_append(hdrs, line);
    }

    curl_cb_ctx_t cb = { on_header, on_body, cb_ctx, false };

    curl_easy_setopt(curl, CURLOPT_URL, req->url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &cb);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &cb);
    /* Never forward custom session headers to a redirect target. */
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, follow_redirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, check_cancel);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");

    long timeout_ms = (req->timeout_ms > 0) ? (long)req->timeout_ms : 15000L;
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);

    if (req->method == WR_HTTP_POST) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req->body ? (const char *)req->body : "");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)req->body_len);
    } else {
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    resp->status_code = (int)code;

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (cb.aborted || res == CURLE_ABORTED_BY_CALLBACK) {
        return WR_ERR_ABORTED;
    }
    if (res != CURLE_OK) {
        return WR_ERR_HTTP;
    }
    return WR_OK;
}

/* ============================================================================
 * Simple Line-Based KV Store (key=value per line, atomic rename, mode 0600)
 * ========================================================================== */

#define KV_MAX_ENTRIES 32
#define KV_KEY_CAP     64
#define KV_VAL_CAP     512

typedef struct {
    char key[KV_KEY_CAP];
    char val[KV_VAL_CAP];
} kv_pair_t;

static size_t kv_load_all(const char *path, kv_pair_t entries[KV_MAX_ENTRIES]) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;

    size_t count = 0;
    char line[KV_KEY_CAP + KV_VAL_CAP + 4];
    while (count < KV_MAX_ENTRIES && fgets(line, sizeof(line), fp)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        char *eq = strchr(line, '=');
        if (!eq || eq == line) continue;
        *eq = '\0';
        snprintf(entries[count].key, KV_KEY_CAP, "%s", line);
        snprintf(entries[count].val, KV_VAL_CAP, "%s", eq + 1);
        count++;
    }
    fclose(fp);
    return count;
}

static bool kv_save_all(const char *path, const kv_pair_t *entries, size_t count) {
    char tmp_path[544];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return false;

    for (size_t i = 0; i < count; ++i) {
        fprintf(fp, "%s=%s\n", entries[i].key, entries[i].val);
    }
    if (fclose(fp) != 0) {
        remove(tmp_path);
        return false;
    }
    (void)chmod(tmp_path, 0600);
    if (rename(tmp_path, path) != 0) {
        remove(tmp_path);
        return false;
    }
    return true;
}

static bool posix_kv_get(void *ctx, const char *key, char *buf, size_t buf_size) {
    wr_hal_posix_t *p = (wr_hal_posix_t *)ctx;
    if (!p || !key || !buf || buf_size == 0) return false;

    kv_pair_t entries[KV_MAX_ENTRIES];
    size_t n = kv_load_all(p->kv_path, entries);
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(entries[i].key, key) == 0) {
            snprintf(buf, buf_size, "%s", entries[i].val);
            return true;
        }
    }
    return false;
}

static bool posix_kv_set(void *ctx, const char *key, const char *value) {
    wr_hal_posix_t *p = (wr_hal_posix_t *)ctx;
    if (!p || !key || !value) return false;

    kv_pair_t entries[KV_MAX_ENTRIES];
    size_t n = kv_load_all(p->kv_path, entries);
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(entries[i].key, key) == 0) {
            snprintf(entries[i].val, KV_VAL_CAP, "%s", value);
            return kv_save_all(p->kv_path, entries, n);
        }
    }
    if (n >= KV_MAX_ENTRIES) return false;
    snprintf(entries[n].key, KV_KEY_CAP, "%s", key);
    snprintf(entries[n].val, KV_VAL_CAP, "%s", value);
    return kv_save_all(p->kv_path, entries, n + 1);
}

static bool posix_kv_del(void *ctx, const char *key) {
    wr_hal_posix_t *p = (wr_hal_posix_t *)ctx;
    if (!p || !key) return false;

    kv_pair_t entries[KV_MAX_ENTRIES];
    size_t n = kv_load_all(p->kv_path, entries);
    bool removed = false;
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(entries[i].key, key) == 0) {
            for (size_t j = i + 1; j < n; ++j) {
                entries[j - 1] = entries[j];
            }
            n--;
            removed = true;
            break;
        }
    }
    if (!removed) return true;
    return kv_save_all(p->kv_path, entries, n);
}

/* ============================================================================
 * Clock, Entropy & Logging
 * ========================================================================== */

static int64_t posix_now_ms(void *ctx) {
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
    return (int64_t)time(NULL) * 1000LL;
}

static void posix_random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    if (!out || len == 0) return;

    FILE *fp = fopen("/dev/urandom", "rb");
    if (fp) {
        size_t got = fread(out, 1, len, fp);
        fclose(fp);
        if (got == len) return;
    }

    static bool seeded = false;
    if (!seeded) {
        srand((unsigned)time(NULL));
        seeded = true;
    }
    for (size_t i = 0; i < len; ++i) {
        out[i] = (uint8_t)(rand() & 0xFF);
    }
}

static void posix_log(void *ctx, wr_log_level_t level, const char *tag, const char *msg) {
    wr_hal_posix_t *p = (wr_hal_posix_t *)ctx;
    if (!p) return;
    if (!p->verbose_log && level > WR_LOG_WARN) return;

    const char *lvl = "INFO";
    switch (level) {
        case WR_LOG_ERROR: lvl = "ERR"; break;
        case WR_LOG_WARN:  lvl = "WRN"; break;
        case WR_LOG_INFO:  lvl = "INF"; break;
        case WR_LOG_DEBUG: lvl = "DBG"; break;
    }
    fprintf(stderr, "[%s][%s] %s\n", lvl, tag ? tag : "weread", msg ? msg : "");
}

/* ============================================================================
 * Public Lifecycle
 * ========================================================================== */

wr_hal_posix_t *wr_hal_posix_create(const char *kv_file_path, bool verbose_log) {
    static bool curl_inited = false;
    if (!curl_inited) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        curl_inited = true;
    }

    wr_hal_posix_t *p = (wr_hal_posix_t *)calloc(1, sizeof(wr_hal_posix_t));
    if (!p) return NULL;
    atomic_init(&p->cancelled, false);
    p->verbose_log = verbose_log;

    if (kv_file_path && kv_file_path[0]) {
        snprintf(p->kv_path, sizeof(p->kv_path), "%s", kv_file_path);
    } else {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            snprintf(p->kv_path, sizeof(p->kv_path), "%s/.weread_cli_kv", home);
        } else {
            snprintf(p->kv_path, sizeof(p->kv_path), ".weread_cli_kv");
        }
    }
    return p;
}

void wr_hal_posix_fill(wr_hal_posix_t *p, wr_hal_t *out_hal) {
    if (!out_hal) return;
    memset(out_hal, 0, sizeof(*out_hal));
    out_hal->ctx = p;
    out_hal->http_request = posix_http_request;
    out_hal->kv_get = posix_kv_get;
    out_hal->kv_set = posix_kv_set;
    out_hal->kv_del = posix_kv_del;
    out_hal->now_ms = posix_now_ms;
    out_hal->random_bytes = posix_random_bytes;
    out_hal->log_fn = posix_log;
}

void wr_hal_posix_destroy(wr_hal_posix_t *p) {
    free(p);
}
