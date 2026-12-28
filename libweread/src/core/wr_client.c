#include "wr_internal.h"

#include <ctype.h>
#include <stdlib.h>

#define WR_KV_DEVICE_ID     "device_id"
#define WR_KV_GUEST_TOKEN   "guest_token"
#define WR_KV_VID           "vid"
#define WR_KV_ACCESS_TOKEN  "access_token"
#define WR_KV_REFRESH_TOKEN "refresh_token"
#define WR_KV_USER_NAME     "user_name"

#define WR_DEFAULT_BASE_URL    "https://i.weread.qq.com"
#define WR_DEFAULT_DEVICE_NAME "eink"
#define WR_DEFAULT_APP_VER     "2.1.2.10245900"
#define WR_DEFAULT_OS_VER      "12"
#define WR_DEFAULT_TIMEOUT_MS  15000u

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
        c->hal.kv_get(c->hal.ctx, WR_KV_GUEST_TOKEN, c->guest_token, sizeof(c->guest_token));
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
    if (client->hal.kv_set) {
        const wr_hal_t *h = &client->hal;
        /* Write vid last so a partial session cannot be loaded on restart. */
        if (!h->kv_set(h->ctx, WR_KV_VID, "") ||
            !h->kv_set(h->ctx, WR_KV_ACCESS_TOKEN, session->access_token) ||
            !h->kv_set(h->ctx, WR_KV_REFRESH_TOKEN, session->refresh_token) ||
            !h->kv_set(h->ctx, WR_KV_USER_NAME, session->user_name) ||
            !h->kv_set(h->ctx, WR_KV_VID, session->vid)) {
            wr_client_logout_local(client);
            return WR_ERR_STORAGE;
        }
    }
    client->session = *session;
    client->logged_in = true;
    return WR_OK;
}

void wr_client_logout_local(wr_client_t *client) {
    if (!client) return;
    memset(&client->session, 0, sizeof(client->session));
    client->guest_token[0] = '\0';
    client->logged_in = false;
    if (client->hal.kv_del) {
        client->hal.kv_del(client->hal.ctx, WR_KV_VID);
        client->hal.kv_del(client->hal.ctx, WR_KV_ACCESS_TOKEN);
        client->hal.kv_del(client->hal.ctx, WR_KV_REFRESH_TOKEN);
        client->hal.kv_del(client->hal.ctx, WR_KV_USER_NAME);
        client->hal.kv_del(client->hal.ctx, WR_KV_GUEST_TOKEN);
    }
}
