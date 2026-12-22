#include "wr_internal.h"

#include <ctype.h>
#include <stdlib.h>

#define WR_KV_DEVICE_ID     "device_id"
#define WR_KV_VID           "vid"
#define WR_KV_ACCESS_TOKEN  "access_token"
#define WR_KV_REFRESH_TOKEN "refresh_token"
#define WR_KV_USER_NAME     "user_name"

#define WR_DEFAULT_BASE_URL    "https://i.weread.qq.com"
#define WR_DEFAULT_DEVICE_NAME "eink"
#define WR_DEFAULT_APP_VER     "2.1.2.10245900"
#define WR_DEFAULT_OS_VER      "12"
#define WR_DEFAULT_TIMEOUT_MS  15000u
#define WR_USER_AGENT          "WeRead/2.1.2 WRBrand/other Dalvik/2.1.0 (Linux; U; Android 12)"

#define WR_JSON_RESP_MAX_CAP   (4u * 1024u * 1024u)

/* ============================================================================
 * Error String & Utilities
 * ========================================================================== */

const char *wr_err_str(wr_err_t err) {
    switch (err) {
        case WR_OK:                   return "OK";
        case WR_ERR_INVALID_ARG:      return "invalid argument";
        case WR_ERR_NOMEM:            return "out of memory";
        case WR_ERR_HTTP:             return "HTTP/TLS transport error";
        case WR_ERR_JSON:             return "JSON parse error";
        case WR_ERR_CRYPTO:           return "crypto/decryption error";
        case WR_ERR_ARCHIVE:          return "archive unpack error";
        case WR_ERR_STORAGE:          return "storage error";
        case WR_ERR_NOT_LOGGED_IN:    return "not logged in";
        case WR_ERR_AUTH_EXPIRED:     return "authentication expired";
        case WR_ERR_CAPTCHA_REQUIRED: return "captcha verification required (-2041)";
        case WR_ERR_NEED_PAY:         return "chapter requires purchase (HTTP 402)";
        case WR_ERR_BOOK_VERSION:     return "book version updated (-2063)";
        case WR_ERR_BOOK_SOLDOUT:     return "book sold out (-2030)";
        case WR_ERR_SERVER:           return "server error";
        case WR_ERR_ABORTED:          return "aborted by callback";
        default:                      return "unknown error";
    }
}

int wr_strcasecmp(const char *a, const char *b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

bool wr_ends_with_ci(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t slen = strlen(s);
    size_t flen = strlen(suffix);
    if (slen < flen) return false;
    return wr_strcasecmp(s + slen - flen, suffix) == 0;
}

wr_book_format_t wr_parse_format(const char *fmt) {
    if (!fmt) return WR_FORMAT_UNKNOWN;
    if (wr_strcasecmp(fmt, "epub") == 0) return WR_FORMAT_EPUB;
    if (wr_strcasecmp(fmt, "txt") == 0)  return WR_FORMAT_TXT;
    if (wr_strcasecmp(fmt, "pdf") == 0)  return WR_FORMAT_PDF;
    return WR_FORMAT_UNKNOWN;
}

const char *wr_format_to_str(wr_book_format_t fmt) {
    switch (fmt) {
        case WR_FORMAT_EPUB: return "epub";
        case WR_FORMAT_TXT:  return "txt";
        case WR_FORMAT_PDF:  return "pdf";
        default:             return "epub";
    }
}

/* ============================================================================
 * Allocator, Logging & Dynamic Buffer
 * ========================================================================== */

void *wr_alloc(const wr_hal_t *hal, size_t size) {
    if (size == 0) size = 1;
    if (hal && hal->malloc_fn) {
        return hal->malloc_fn(hal->ctx, size);
    }
    return malloc(size);
}

void *wr_realloc(const wr_hal_t *hal, void *ptr, size_t size) {
    if (size == 0) size = 1;
    if (hal && hal->realloc_fn) {
        return hal->realloc_fn(hal->ctx, ptr, size);
    }
    return realloc(ptr, size);
}

void wr_free(const wr_hal_t *hal, void *ptr) {
    if (!ptr) return;
    if (hal && hal->free_fn) {
        hal->free_fn(hal->ctx, ptr);
    } else {
        free(ptr);
    }
}

void wr_logf(const wr_hal_t *hal, wr_log_level_t level, const char *tag, const char *fmt, ...) {
    if (!hal || !hal->log_fn) return;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    hal->log_fn(hal->ctx, level, tag ? tag : "weread", msg);
}

void wr_buf_init(wr_buf_t *b, const wr_hal_t *hal, size_t max_cap) {
    b->hal = hal;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->max_cap = max_cap;
    b->oom = false;
}

void wr_buf_free(wr_buf_t *b) {
    if (!b) return;
    wr_free(b->hal, b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = false;
}

static bool wr_buf_reserve(wr_buf_t *b, size_t extra) {
    if (b->oom) return false;
    if (extra > SIZE_MAX - b->len - 1) {
        b->oom = true;
        return false;
    }
    size_t need = b->len + extra + 1; /* +1 for optional NUL terminator */
    if (b->max_cap > 0 && need > b->max_cap + 1) {
        b->oom = true;
        return false;
    }
    if (need <= b->cap) return true;

    size_t new_cap = (b->cap == 0) ? 512u : b->cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = need;
            break;
        }
        new_cap *= 2u;
    }
    if (b->max_cap > 0 && new_cap > b->max_cap + 1) {
        new_cap = b->max_cap + 1;
    }
    uint8_t *p = (uint8_t *)wr_realloc(b->hal, b->data, new_cap);
    if (!p) {
        b->oom = true;
        return false;
    }
    b->data = p;
    b->cap = new_cap;
    return true;
}

bool wr_buf_append(wr_buf_t *b, const void *src, size_t n) {
    if (n == 0) return !b->oom;
    if (!wr_buf_reserve(b, n)) return false;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

bool wr_buf_append_str(wr_buf_t *b, const char *s) {
    if (!s) return true;
    return wr_buf_append(b, s, strlen(s));
}

bool wr_buf_append_ch(wr_buf_t *b, char ch) {
    return wr_buf_append(b, &ch, 1);
}

bool wr_buf_terminate(wr_buf_t *b) {
    if (!wr_buf_reserve(b, 0)) return false;
    b->data[b->len] = '\0';
    return true;
}

/* ============================================================================
 * Client Lifecycle & Session Management
 * ========================================================================== */

static void copy_str_safe(char *dst, size_t dst_cap, const char *src, const char *fallback) {
    const char *s = (src && src[0]) ? src : fallback;
    if (!s) s = "";
    snprintf(dst, dst_cap, "%s", s);
}

wr_client_t *wr_client_create(const wr_hal_t *hal, const wr_config_t *cfg) {
    if (!hal || !hal->http_request || !hal->now_ms || !hal->random_bytes) {
        return NULL;
    }

    wr_client_t *c = (wr_client_t *)wr_alloc(hal, sizeof(wr_client_t));
    if (!c) return NULL;
    memset(c, 0, sizeof(*c));
    c->hal = *hal;

    copy_str_safe(c->base_url, sizeof(c->base_url), cfg ? cfg->base_url : NULL, WR_DEFAULT_BASE_URL);
    copy_str_safe(c->device_name, sizeof(c->device_name), cfg ? cfg->device_name : NULL, WR_DEFAULT_DEVICE_NAME);
    copy_str_safe(c->app_ver, sizeof(c->app_ver), cfg ? cfg->app_ver : NULL, WR_DEFAULT_APP_VER);
    copy_str_safe(c->os_ver, sizeof(c->os_ver), cfg ? cfg->os_ver : NULL, WR_DEFAULT_OS_VER);
    c->channel_id = cfg ? cfg->channel_id : 0;
    c->timeout_ms = (cfg && cfg->timeout_ms > 0) ? cfg->timeout_ms : WR_DEFAULT_TIMEOUT_MS;

    /* Strip trailing slash from base_url if present */
    size_t blen = strlen(c->base_url);
    while (blen > 1 && c->base_url[blen - 1] == '/') {
        c->base_url[--blen] = '\0';
    }

    /* Load persisted deviceId and session from KV */
    if (c->hal.kv_get) {
        c->hal.kv_get(c->hal.ctx, WR_KV_DEVICE_ID, c->device_id, sizeof(c->device_id));
        bool has_vid = c->hal.kv_get(c->hal.ctx, WR_KV_VID, c->session.vid, sizeof(c->session.vid));
        bool has_at  = c->hal.kv_get(c->hal.ctx, WR_KV_ACCESS_TOKEN, c->session.access_token, sizeof(c->session.access_token));
        c->hal.kv_get(c->hal.ctx, WR_KV_REFRESH_TOKEN, c->session.refresh_token, sizeof(c->session.refresh_token));
        c->hal.kv_get(c->hal.ctx, WR_KV_USER_NAME, c->session.user_name, sizeof(c->session.user_name));
        if (has_vid && has_at && c->session.vid[0] && c->session.access_token[0]) {
            c->logged_in = true;
        }
    }

    return c;
}

void wr_client_destroy(wr_client_t *client) {
    if (!client) return;
    wr_hal_t hal_copy = client->hal;
    memset(client, 0, sizeof(*client));
    wr_free(&hal_copy, client);
}

void wr_clear_last_error(wr_client_t *c) {
    if (!c) return;
    memset(&c->last_err, 0, sizeof(c->last_err));
}

void wr_client_last_error(const wr_client_t *client, wr_error_detail_t *out) {
    if (!out) return;
    if (!client) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = client->last_err;
}

const char *wr_client_device_id(wr_client_t *client) {
    if (!client) return "";
    if (!client->device_id[0]) {
        uint8_t rnd[16];
        client->hal.random_bytes(client->hal.ctx, rnd, sizeof(rnd));
        char hex[33];
        wr_hex_lower(rnd, sizeof(rnd), hex);
        /* DeviceId.java: "eink" prefix */
        snprintf(client->device_id, sizeof(client->device_id), "eink%s", hex);
        if (client->hal.kv_set) {
            client->hal.kv_set(client->hal.ctx, WR_KV_DEVICE_ID, client->device_id);
        }
    }
    return client->device_id;
}

bool wr_client_is_logged_in(const wr_client_t *client) {
    return client && client->logged_in && client->session.vid[0] && client->session.access_token[0];
}

void wr_client_get_session(const wr_client_t *client, wr_session_t *out) {
    if (!out) return;
    if (!client) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = client->session;
}

wr_err_t wr_client_set_session(wr_client_t *client, const wr_session_t *session) {
    if (!client || !session || !session->vid[0] || !session->access_token[0]) {
        return WR_ERR_INVALID_ARG;
    }
    client->session = *session;
    client->logged_in = true;

    if (client->hal.kv_set) {
        client->hal.kv_set(client->hal.ctx, WR_KV_VID, client->session.vid);
        client->hal.kv_set(client->hal.ctx, WR_KV_ACCESS_TOKEN, client->session.access_token);
        if (client->session.refresh_token[0]) {
            client->hal.kv_set(client->hal.ctx, WR_KV_REFRESH_TOKEN, client->session.refresh_token);
        }
        if (client->session.user_name[0]) {
            client->hal.kv_set(client->hal.ctx, WR_KV_USER_NAME, client->session.user_name);
        }
    }
    return WR_OK;
}

void wr_client_logout_local(wr_client_t *client) {
    if (!client) return;
    memset(&client->session, 0, sizeof(client->session));
    client->logged_in = false;
    if (client->hal.kv_del) {
        client->hal.kv_del(client->hal.ctx, WR_KV_VID);
        client->hal.kv_del(client->hal.ctx, WR_KV_ACCESS_TOKEN);
        client->hal.kv_del(client->hal.ctx, WR_KV_REFRESH_TOKEN);
        client->hal.kv_del(client->hal.ctx, WR_KV_USER_NAME);
    }
}

/* ============================================================================
 * HTTP Request Plumbing & Error Mapping
 * ========================================================================== */

static bool collect_body_cb(const uint8_t *chunk, size_t len, void *user_ctx) {
    wr_buf_t *buf = (wr_buf_t *)user_ctx;
    return wr_buf_append(buf, chunk, len);
}

static void build_url(const wr_client_t *c, const char *path_or_url, char *out, size_t out_cap) {
    if (strncmp(path_or_url, "http://", 7) == 0 || strncmp(path_or_url, "https://", 8) == 0) {
        snprintf(out, out_cap, "%s", path_or_url);
    } else if (path_or_url[0] == '/') {
        snprintf(out, out_cap, "%s%s", c->base_url, path_or_url);
    } else {
        snprintf(out, out_cap, "%s/%s", c->base_url, path_or_url);
    }
}

static size_t build_headers(const wr_client_t *c,
                            bool is_weread_api,
                            bool need_auth,
                            bool has_json_body,
                            char channel_buf[16],
                            wr_http_header_t headers[10]) {
    size_t n = 0;
    headers[n++] = (wr_http_header_t){ "User-Agent", WR_USER_AGENT };
    if (is_weread_api) {
        snprintf(channel_buf, 16, "%d", c->channel_id);
        headers[n++] = (wr_http_header_t){ "appver", c->app_ver };
        headers[n++] = (wr_http_header_t){ "basever", c->app_ver };
        headers[n++] = (wr_http_header_t){ "osver", c->os_ver };
        headers[n++] = (wr_http_header_t){ "baseapi", "31" };
        headers[n++] = (wr_http_header_t){ "channelId", channel_buf };
        if (has_json_body) {
            headers[n++] = (wr_http_header_t){ "Content-Type", "application/json; charset=UTF-8" };
        }
        if (need_auth) {
            headers[n++] = (wr_http_header_t){ "vid", c->session.vid };
            headers[n++] = (wr_http_header_t){ "accessToken", c->session.access_token };
        }
    }
    return n;
}

static bool extract_weread_errcode(const char *body, size_t body_len,
                                   int *out_errcode,
                                   char *out_errmsg, size_t errmsg_cap,
                                   int32_t *out_book_ver) {
    if (!body || body_len == 0) return false;
    wr_json_val_t root;
    if (!wr_json_parse_root(body, body_len, &root) || root.type != WR_JSON_OBJECT) {
        return false;
    }

    bool found_code = false;
    wr_json_val_t v;
    int32_t ec = 0;
    if ((wr_json_obj_get(&root, "errcode", &v) || wr_json_obj_get(&root, "errCode", &v)) &&
        wr_json_get_i32(&v, &ec)) {
        if (out_errcode) *out_errcode = (int)ec;
        found_code = true;
    }
    if (out_errmsg && errmsg_cap > 0) {
        if (wr_json_obj_get(&root, "errmsg", &v) || wr_json_obj_get(&root, "errMsg", &v)) {
            wr_json_get_str(&v, out_errmsg, errmsg_cap);
        }
    }
    if (out_book_ver) {
        wr_json_val_t info;
        if (wr_json_obj_get(&root, "info", &info) && info.type == WR_JSON_OBJECT) {
            if (wr_json_obj_get(&info, "bookVersion", &v)) {
                wr_json_get_i32(&v, out_book_ver);
            }
        } else if (wr_json_obj_get(&root, "bookVersion", &v)) {
            wr_json_get_i32(&v, out_book_ver);
        }
    }
    return found_code;
}

wr_err_t wr_map_server_error(wr_client_t *c, int http_status, const char *body, size_t body_len) {
    wr_clear_last_error(c);
    c->last_err.http_status = http_status;

    int errcode = 0;
    int32_t new_ver = 0;
    extract_weread_errcode(body, body_len, &errcode,
                           c->last_err.server_errmsg, sizeof(c->last_err.server_errmsg),
                           &new_ver);
    c->last_err.server_errcode = errcode;
    c->last_err.new_book_version = new_ver;

    if (http_status == 402) {
        return WR_ERR_NEED_PAY;
    }
    if (errcode == -2013 || errcode == -2004) {
        wr_client_logout_local(c);
        return WR_ERR_AUTH_EXPIRED;
    }
    if (errcode == -2041) {
        return WR_ERR_CAPTCHA_REQUIRED;
    }
    if (errcode == -2063) {
        return WR_ERR_BOOK_VERSION;
    }
    if (errcode == -2030) {
        return WR_ERR_BOOK_SOLDOUT;
    }
    if (http_status == 401 || errcode == -2012) {
        return WR_ERR_AUTH_EXPIRED;
    }
    if (http_status >= 200 && http_status < 300 && errcode == 0) {
        return WR_OK;
    }
    return WR_ERR_SERVER;
}

wr_err_t wr_http_request_json(wr_client_t *c,
                              wr_http_method_t method,
                              const char *path_or_url,
                              bool is_weread_api,
                              bool need_auth,
                              const char *json_body,
                              uint32_t timeout_override_ms,
                              wr_buf_t *out_body) {
    if (!c || !path_or_url || !out_body) return WR_ERR_INVALID_ARG;
    if (need_auth && !wr_client_is_logged_in(c)) {
        return WR_ERR_NOT_LOGGED_IN;
    }

    wr_clear_last_error(c);
    char url[512];
    build_url(c, path_or_url, url, sizeof(url));

    for (int attempt = 0; attempt < 2; ++attempt) {
        out_body->len = 0;
        out_body->oom = false;
        if (out_body->max_cap == 0) {
            out_body->max_cap = WR_JSON_RESP_MAX_CAP;
        }

        char channel_buf[16];
        wr_http_header_t headers[10];
        size_t hcount = build_headers(c, is_weread_api, need_auth, json_body != NULL, channel_buf, headers);

        wr_http_req_t req;
        memset(&req, 0, sizeof(req));
        req.method = method;
        req.url = url;
        req.headers = headers;
        req.header_count = hcount;
        req.body = (const uint8_t *)json_body;
        req.body_len = json_body ? strlen(json_body) : 0;
        req.timeout_ms = (timeout_override_ms > 0) ? timeout_override_ms : c->timeout_ms;

        wr_http_resp_t resp;
        memset(&resp, 0, sizeof(resp));

        wr_err_t rc = c->hal.http_request(c->hal.ctx, &req, NULL, collect_body_cb, out_body, &resp);
        if (out_body->oom) {
            return WR_ERR_NOMEM;
        }
        if (rc != WR_OK) {
            c->last_err.http_status = resp.status_code;
            return rc;
        }
        if (!wr_buf_terminate(out_body)) {
            return WR_ERR_NOMEM;
        }

        if (!is_weread_api) {
            c->last_err.http_status = resp.status_code;
            return (resp.status_code >= 200 && resp.status_code < 300) ? WR_OK : WR_ERR_HTTP;
        }

        /* Check for expired accessToken (HTTP 401 or errcode -2012) and auto-refresh once */
        int ec = 0;
        extract_weread_errcode((const char *)out_body->data, out_body->len, &ec, NULL, 0, NULL);
        bool token_expired = (resp.status_code == 401 || ec == -2012);
        if (token_expired && need_auth && attempt == 0 && c->session.refresh_token[0]) {
            wr_logf(&c->hal, WR_LOG_INFO, "weread", "accessToken expired (http=%d, ec=%d), refreshing...",
                    resp.status_code, ec);
            wr_err_t rrc = wr_auth_refresh(c, path_or_url);
            if (rrc == WR_OK) {
                continue;
            }
            return rrc;
        }

        return wr_map_server_error(c, resp.status_code, (const char *)out_body->data, out_body->len);
    }

    return WR_ERR_AUTH_EXPIRED;
}

wr_err_t wr_http_request_stream(wr_client_t *c,
                                wr_http_method_t method,
                                const char *path_or_url,
                                bool need_auth,
                                wr_http_on_header_cb on_header,
                                wr_http_on_body_cb on_body,
                                void *cb_ctx,
                                wr_http_resp_t *out_resp) {
    if (!c || !path_or_url || !out_resp) return WR_ERR_INVALID_ARG;
    if (need_auth && !wr_client_is_logged_in(c)) {
        return WR_ERR_NOT_LOGGED_IN;
    }

    char url[512];
    build_url(c, path_or_url, url, sizeof(url));

    char channel_buf[16];
    wr_http_header_t headers[10];
    size_t hcount = build_headers(c, true, need_auth, false, channel_buf, headers);

    wr_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = method;
    req.url = url;
    req.headers = headers;
    req.header_count = hcount;
    req.timeout_ms = c->timeout_ms;

    memset(out_resp, 0, sizeof(*out_resp));
    return c->hal.http_request(c->hal.ctx, &req, on_header, on_body, cb_ctx, out_resp);
}
