#include "wr_internal.h"

#define WR_USER_AGENT          "WeRead/2.1.2 WRBrand/other Dalvik/2.1.0 (Linux; U; Android 12)"
/* Without "wr_eink" in User-Agent, /shelf/sync hides user-uploaded CB_* books
 * when appver < 4.8.0. Keep User-Agent and /login appver unchanged so existing
 * sessions stay valid and token refresh does not trigger -2041 captcha. */
#define WR_SHELF_SYNC_APP_VER  "8.3.0.10164151"

#define WR_JSON_RESP_MAX_CAP   (4u * 1024u * 1024u)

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

static bool is_shelf_sync_path(const char *path_or_url) {
    if (!path_or_url) return false;
    const char *p = path_or_url;
    if (strncmp(p, "http://", 7) == 0 || strncmp(p, "https://", 8) == 0) {
        p = strstr(p, "://");
        p = p ? strchr(p + 3, '/') : NULL;
        if (!p) return false;
    }
    if (*p == '/') p++;
    if (strncmp(p, "shelf/sync", 10) != 0) return false;
    return p[10] == '\0' || p[10] == '?';
}

static bool appver_supports_uploads(const char *ver) {
    if (!ver) return false;
    unsigned major = 0, minor = 0;
    if (sscanf(ver, "%u.%u", &major, &minor) < 2) return false;
    return major > 4u || (major == 4u && minor >= 8u);
}

static size_t build_headers(const wr_client_t *c,
                            bool is_weread_api,
                            bool need_auth,
                            bool has_json_body,
                            const char *app_ver_override,
                            char channel_buf[16],
                            wr_http_header_t headers[10]) {
    size_t n = 0;
    const char *app_ver = (app_ver_override && app_ver_override[0]) ? app_ver_override : c->app_ver;
    headers[n++] = (wr_http_header_t){ "User-Agent", WR_USER_AGENT };
    if (is_weread_api) {
        snprintf(channel_buf, 16, "%d", c->channel_id);
        headers[n++] = (wr_http_header_t){ "appver", app_ver };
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
    wr_clear_last_error(c);
    if (!c || !path_or_url || !out_body) return WR_ERR_INVALID_ARG;
    if (need_auth && !wr_client_is_logged_in(c)) {
        return WR_ERR_NOT_LOGGED_IN;
    }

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
        const char *app_ver_override = NULL;
        if (is_weread_api && method == WR_HTTP_GET &&
            is_shelf_sync_path(path_or_url) && !appver_supports_uploads(c->app_ver)) {
            app_ver_override = WR_SHELF_SYNC_APP_VER;
        }
        size_t hcount = build_headers(c, is_weread_api, need_auth, json_body != NULL,
                                      app_ver_override, channel_buf, headers);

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
    size_t hcount = build_headers(c, true, need_auth, false, NULL, channel_buf, headers);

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

wr_err_t wr_http_get_resource(wr_client_t *c, const char *url, bool chapter_tar,
                              wr_http_on_header_cb on_header, wr_http_on_body_cb on_body,
                              void *ctx, wr_http_resp_t *resp) {
    /* Java's preloadEpubImageByTar uses the logged-in client for the original
     * first-party request. Cover, markup and redirect URLs never get tokens. */
    static const char endpoint[] = "https://res.weread.qq.com/wrco/";
    wr_http_req_t req = {.method=WR_HTTP_GET, .url=url, .timeout_ms=c->timeout_ms, .no_redirect=true};
    wr_http_header_t headers[10];
    char channel[16];
    if (chapter_tar && !strncmp(url, endpoint, sizeof(endpoint) - 1) &&
        !strstr(url, "/../") && !strchr(url, '\\')) {
        if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;
        req.header_count = build_headers(c, true, true, false, NULL, channel, headers);
        req.headers = headers;
    }
    return c->hal.http_request(c->hal.ctx, &req, on_header, on_body, ctx, resp);
}
