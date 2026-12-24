#include "wr_internal.h"

#define WR_WX_APPID    "wxab9b71ad2b90ff34"
#define WR_WX_NONCESTR "weread"
#define WR_WX_SCOPE    "snsapi_userinfo,snsapi_friend,snsapi_favorites"
#define WR_WX_POLL_TIMEOUT_MS 65000u

static int random_0_to_999(wr_client_t *c) {
    uint8_t b[2];
    c->hal.random_bytes(c->hal.ctx, b, sizeof(b));
    uint32_t v = ((uint32_t)b[0] << 8) | (uint32_t)b[1];
    return (int)(v % 1000u);
}

wr_err_t wr_auth_start_qr(wr_client_t *client, wr_qr_session_t *out_qr) {
    wr_clear_last_error(client);
    if (!client || !out_qr) return WR_ERR_INVALID_ARG;
    memset(out_qr, 0, sizeof(*out_qr));

    /* Step 1: GET /wxticket?nonceStr=weread */
    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 64u * 1024u);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_GET,
                                       "/wxticket?nonceStr=" WR_WX_NONCESTR,
                                       true, false, NULL, 0, &body);
    if (rc != WR_OK) {
        wr_buf_free(&body);
        return rc;
    }

    wr_json_val_t root, v_ts, v_sig;
    char timestamp[32] = {0};
    char signature[128] = {0};
    if (!wr_json_parse_root((const char *)body.data, body.len, &root) ||
        !wr_json_obj_get(&root, "timeStamp", &v_ts) ||
        !wr_json_get_str(&v_ts, timestamp, sizeof(timestamp)) ||
        !wr_json_obj_get(&root, "signature", &v_sig) ||
        !wr_json_get_str(&v_sig, signature, sizeof(signature))) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }
    wr_buf_free(&body);

    /* Step 2: GET open.weixin.qq.com/connect/sdk/qrconnect */
    char wx_url[512];
    snprintf(wx_url, sizeof(wx_url),
             "https://open.weixin.qq.com/connect/sdk/qrconnect"
             "?appid=" WR_WX_APPID
             "&noncestr=" WR_WX_NONCESTR
             "&timestamp=%s"
             "&scope=" WR_WX_SCOPE
             "&signature=%s",
             timestamp, signature);

    wr_buf_init(&body, &client->hal, 512u * 1024u);
    rc = wr_http_request_json(client, WR_HTTP_GET, wx_url, false, false, NULL, 0, &body);
    if (rc != WR_OK) {
        wr_buf_free(&body);
        return rc;
    }

    wr_json_val_t wx_root, v_ec, v_uuid, v_qrcode, v_b64;
    int32_t wx_ec = -1;
    if (!wr_json_parse_root((const char *)body.data, body.len, &wx_root) ||
        !wr_json_obj_get(&wx_root, "errcode", &v_ec) ||
        !wr_json_get_i32(&v_ec, &wx_ec) ||
        wx_ec != 0 ||
        !wr_json_obj_get(&wx_root, "uuid", &v_uuid) ||
        !wr_json_get_str(&v_uuid, out_qr->uuid, sizeof(out_qr->uuid)) ||
        !wr_json_obj_get(&wx_root, "qrcode", &v_qrcode) ||
        !wr_json_obj_get(&v_qrcode, "qrcodebase64", &v_b64) ||
        v_b64.type != WR_JSON_STRING) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }

    /* The JSON slice still contains escapes (notably \/ in JPEG base64).
     * All other fields are copied. Unescape forward into the beginning of
     * the response, always behind the input, to avoid a second large buffer. */
    char *b64 = (char *)body.data;
    if (!wr_json_get_str(&v_b64, b64, v_b64.len + 1)) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }
    size_t b64_len = strlen(b64);
    size_t max_img = (b64_len * 3u) / 4u + 4u;
    uint8_t *img = (uint8_t *)wr_alloc(&client->hal, max_img);
    if (!img) {
        wr_buf_free(&body);
        return WR_ERR_NOMEM;
    }
    size_t img_len = wr_base64_decode(b64, b64_len, img, max_img);
    wr_buf_free(&body);

    if (img_len == (size_t)-1 || img_len == 0) {
        wr_free(&client->hal, img);
        return WR_ERR_JSON;
    }

    out_qr->qr_image = img;
    out_qr->qr_image_len = img_len;
    out_qr->last_errcode = 0;
    return WR_OK;
}

void wr_qr_session_free(wr_client_t *client, wr_qr_session_t *qr) {
    if (!qr) return;
    if (client && qr->qr_image) {
        wr_free(&client->hal, qr->qr_image);
    }
    memset(qr, 0, sizeof(*qr));
}

wr_err_t wr_auth_poll_qr(wr_client_t *client,
                         wr_qr_session_t *qr,
                         wr_qr_status_t *out_status,
                         char *wx_code_buf,
                         size_t wx_code_buf_size) {
    wr_clear_last_error(client);
    if (!client || !qr || !qr->uuid[0] || !out_status) return WR_ERR_INVALID_ARG;
    *out_status = WR_QR_ERROR;
    if (wx_code_buf && wx_code_buf_size > 0) wx_code_buf[0] = '\0';

    char url[256];
    if (qr->last_errcode != 0) {
        snprintf(url, sizeof(url),
                 "https://long.open.weixin.qq.com/connect/l/qrconnect?f=json&uuid=%s&last=%d",
                 qr->uuid, qr->last_errcode);
    } else {
        snprintf(url, sizeof(url),
                 "https://long.open.weixin.qq.com/connect/l/qrconnect?f=json&uuid=%s",
                 qr->uuid);
    }

    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 16u * 1024u);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_GET, url, false, false, NULL,
                                       WR_WX_POLL_TIMEOUT_MS, &body);
    if (rc != WR_OK) {
        wr_buf_free(&body);
        return rc;
    }

    wr_json_val_t root, v_ec, v_code;
    int32_t wx_ec = 500;
    if (!wr_json_parse_root((const char *)body.data, body.len, &root) ||
        !wr_json_obj_get(&root, "wx_errcode", &v_ec) ||
        !wr_json_get_i32(&v_ec, &wx_ec)) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }

    qr->last_errcode = (int)wx_ec;
    switch (wx_ec) {
        case 408: *out_status = WR_QR_WAITING;   break;
        case 404: *out_status = WR_QR_SCANNED;   break;
        case 405:
            *out_status = WR_QR_CONFIRMED;
            if (wx_code_buf && wx_code_buf_size > 0) {
                if (!wr_json_obj_get(&root, "wx_code", &v_code) ||
                    !wr_json_get_str(&v_code, wx_code_buf, wx_code_buf_size)) {
                    wr_buf_free(&body);
                    *out_status = WR_QR_ERROR;
                    return WR_ERR_JSON;
                }
            }
            break;
        case 402: *out_status = WR_QR_TIMEOUT;   break;
        case 403: *out_status = WR_QR_CANCELED;  break;
        default:  *out_status = WR_QR_ERROR;     break;
    }

    wr_buf_free(&body);
    return WR_OK;
}

static wr_err_t parse_and_save_login_resp(wr_client_t *client, const char *json, size_t len, bool is_refresh) {
    wr_json_val_t root, v;
    if (!wr_json_parse_root(json, len, &root) || root.type != WR_JSON_OBJECT) {
        return WR_ERR_JSON;
    }

    wr_session_t sess;
    if (is_refresh) {
        sess = client->session;
    } else {
        memset(&sess, 0, sizeof(sess));
    }

    if (wr_json_obj_get(&root, "vid", &v)) {
        wr_json_get_str(&v, sess.vid, sizeof(sess.vid));
    }
    if (wr_json_obj_get(&root, "accessToken", &v)) {
        wr_json_get_str(&v, sess.access_token, sizeof(sess.access_token));
    }
    if (wr_json_obj_get(&root, "refreshToken", &v)) {
        wr_json_get_str(&v, sess.refresh_token, sizeof(sess.refresh_token));
    }
    if (wr_json_obj_get(&root, "name", &v) || wr_json_obj_get(&root, "userName", &v)) {
        wr_json_get_str(&v, sess.user_name, sizeof(sess.user_name));
    }

    if (!sess.vid[0] || !sess.access_token[0]) {
        return WR_ERR_JSON;
    }
    return wr_client_set_session(client, &sess);
}

static bool append_device_fields(wr_buf_t *out, int64_t ts, int rnd, const char *sig,
                                 const char *name, bool qr) {
    char numbers[80];
    int n = snprintf(numbers, sizeof(numbers), ",\"timestamp\":%lld,\"random\":%d",
                     (long long)ts, rnd);
    return n > 0 && (size_t)n < sizeof(numbers) &&
           wr_buf_append_str(out, numbers) &&
           wr_buf_append_str(out, ",\"signature\":") &&
           wr_json_write_escaped_str(out, sig) &&
           (!qr || wr_buf_append_str(out, ",\"isFromQrcode\":1,\"isAutoLogout\":0,\"deviceType\":3")) &&
           wr_buf_append_str(out, ",\"deviceName\":") &&
           wr_json_write_escaped_str(out, name) &&
           wr_buf_append_ch(out, '}') && wr_buf_terminate(out);
}

wr_err_t wr_auth_login(wr_client_t *client, const char *wx_code) {
    wr_clear_last_error(client);
    if (!client || !wx_code || !wx_code[0]) return WR_ERR_INVALID_ARG;

    const char *dev_id = wr_client_device_id(client);
    int64_t ts = client->hal.now_ms(client->hal.ctx);
    int rnd = random_0_to_999(client);
    char sig[65];
    wr_weread_anti_replay_sig(ts, dev_id, rnd, sig);

    wr_buf_t req_json;
    wr_buf_init(&req_json, &client->hal, 4096);
    wr_buf_append_str(&req_json, "{\"code\":");
    wr_json_write_escaped_str(&req_json, wx_code);
    wr_buf_append_str(&req_json, ",\"deviceId\":");
    wr_json_write_escaped_str(&req_json, dev_id);
    wr_buf_append_str(&req_json, ",\"trackId\":\"\"");

    if (!append_device_fields(&req_json, ts, rnd, sig, client->device_name, true)) {
        wr_buf_free(&req_json);
        return WR_ERR_NOMEM;
    }

    wr_buf_t resp_body;
    wr_buf_init(&resp_body, &client->hal, 64u * 1024u);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_POST, "/login", true, false,
                                       (const char *)req_json.data, 0, &resp_body);
    wr_buf_free(&req_json);
    if (rc != WR_OK) {
        wr_buf_free(&resp_body);
        return rc;
    }

    rc = parse_and_save_login_resp(client, (const char *)resp_body.data, resp_body.len, false);
    wr_buf_free(&resp_body);
    return rc;
}

wr_err_t wr_auth_refresh(wr_client_t *client, const char *ref_cgi) {
    wr_clear_last_error(client);
    if (!client) return WR_ERR_INVALID_ARG;
    if (!client->session.refresh_token[0]) {
        return WR_ERR_AUTH_EXPIRED;
    }

    const char *dev_id = wr_client_device_id(client);
    int64_t ts = client->hal.now_ms(client->hal.ctx);
    int rnd = random_0_to_999(client);
    char sig[65];
    wr_weread_anti_replay_sig(ts, dev_id, rnd, sig);

    wr_buf_t req_json;
    wr_buf_init(&req_json, &client->hal, 4096);
    wr_buf_append_str(&req_json, "{\"refreshToken\":");
    wr_json_write_escaped_str(&req_json, client->session.refresh_token);
    wr_buf_append_str(&req_json, ",\"deviceId\":");
    wr_json_write_escaped_str(&req_json, dev_id);
    wr_buf_append_str(&req_json, ",\"wxToken\":0,\"inBackground\":0,\"trackId\":\"\",\"kickType\":1,\"refCgi\":");
    wr_json_write_escaped_str(&req_json, ref_cgi ? ref_cgi : "");

    if (!append_device_fields(&req_json, ts, rnd, sig, client->device_name, false)) {
        wr_buf_free(&req_json);
        return WR_ERR_NOMEM;
    }

    wr_buf_t resp_body;
    wr_buf_init(&resp_body, &client->hal, 64u * 1024u);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_POST, "/login", true, false,
                                       (const char *)req_json.data, 0, &resp_body);
    wr_buf_free(&req_json);
    if (rc != WR_OK) {
        wr_buf_free(&resp_body);
        return rc;
    }

    rc = parse_and_save_login_resp(client, (const char *)resp_body.data, resp_body.len, true);
    wr_buf_free(&resp_body);
    return rc;
}
