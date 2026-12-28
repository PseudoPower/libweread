#include "wr_internal.h"

static wr_err_t parse_progress(const wr_buf_t *body, const char *book_id, wr_progress_t *out) {
    wr_json_val_t root, book, v;
    if (!wr_json_parse_root((const char *)body->data, body->len, &root) ||
        root.type != WR_JSON_OBJECT || !wr_json_obj_get(&root, "book", &book)) return WR_ERR_JSON;
    wr_progress_t p = {0};
    if (book.type == WR_JSON_NULL) {
        *out = p;
        return WR_OK;
    }
    if (book.type != WR_JSON_OBJECT) return WR_ERR_JSON;
    if (wr_json_obj_get(&book, "bookId", &v)) {
        char id[WR_MAX_BOOK_ID_LEN];
        if (!wr_json_get_str(&v, id, sizeof(id)) || strcmp(id, book_id)) return WR_ERR_JSON;
    }
    if (!wr_json_obj_get(&book, "chapterUid", &v) || !wr_json_get_i32(&v, &p.chapter_uid) ||
        p.chapter_uid < -1) return WR_ERR_JSON;
    if (wr_json_obj_get(&book, "chapterIdx", &v) && !wr_json_get_i32(&v, &p.chapter_idx)) return WR_ERR_JSON;
    if (wr_json_obj_get(&book, "chapterOffset", &v) &&
        (!wr_json_get_i32(&v, &p.chapter_offset) || p.chapter_offset < 0)) return WR_ERR_JSON;
    if (wr_json_obj_get(&book, "progress", &v) &&
        (!wr_json_get_i32(&v, &p.percent) || p.percent < 0 || p.percent > 100)) return WR_ERR_JSON;
    if ((wr_json_obj_get(&book, "updateTime", &v) || wr_json_obj_get(&book, "readUpdateTime", &v)) &&
        (!wr_json_get_i64(&v, &p.updated) || p.updated < 0)) return WR_ERR_JSON;
    p.present = p.chapter_uid >= 0 || p.percent || p.chapter_offset || p.updated || p.chapter_idx > 0;
    *out = p;
    return WR_OK;
}

static bool valid_book_id(const char *book_id) {
    return book_id && *book_id && strlen(book_id) < WR_MAX_BOOK_ID_LEN &&
           !book_id[strspn(book_id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")];
}

wr_err_t wr_book_get_progress(wr_client_t *client, const char *book_id, wr_progress_t *out) {
    if (!client || !valid_book_id(book_id) || !out)
        return WR_ERR_INVALID_ARG;
    wr_clear_last_error(client);
    char path[WR_MAX_BOOK_ID_LEN + 32];
    snprintf(path, sizeof(path), "/book/getProgress?bookId=%s", book_id);
    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 64u * 1024u);
    wr_err_t rc = wr_metadata_request(client, path, NULL, &body);
    if (rc == WR_OK) rc = parse_progress(&body, book_id, out);
    wr_buf_free(&body);
    return rc;
}

#define WR_DEFAULT_GUEST_TOKEN "5ecdcfd7f"

static int read_random_0_to_999(wr_client_t *c) {
    uint8_t b[2];
    c->hal.random_bytes(c->hal.ctx, b, sizeof(b));
    uint32_t v = ((uint32_t)b[0] << 8) | (uint32_t)b[1];
    return (int)(v % 1000u);
}

static wr_err_t ensure_guest_token(wr_client_t *client, bool force_refresh) {
    if (!force_refresh && client->guest_token[0]) return WR_OK;

    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 128u * 1024u);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_GET, "/feature?synckey=0",
                                       true, true, NULL, 6000u, &body);
    if (rc == WR_ERR_AUTH_EXPIRED || rc == WR_ERR_NOT_LOGGED_IN) {
        wr_buf_free(&body);
        return rc;
    }

    char token[sizeof(client->guest_token)] = {0};
    if (rc == WR_OK) {
        wr_json_val_t root, feat, v;
        if (wr_json_parse_root((const char *)body.data, body.len, &root) &&
            root.type == WR_JSON_OBJECT &&
            wr_json_obj_get(&root, "feature", &feat) &&
            feat.type == WR_JSON_OBJECT &&
            wr_json_obj_get(&feat, "guest_token", &v)) {
            wr_json_get_str(&v, token, sizeof(token));
        }
    }
    wr_buf_free(&body);

    if (!token[0]) {
        snprintf(token, sizeof(token), "%s", WR_DEFAULT_GUEST_TOKEN);
    }
    snprintf(client->guest_token, sizeof(client->guest_token), "%s", token);
    if (client->hal.kv_set) {
        client->hal.kv_set(client->hal.ctx, "guest_token", client->guest_token);
    }
    return WR_OK;
}

static bool fetch_server_time_sec(wr_client_t *client, int64_t *out_sec) {
    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 16u * 1024u);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_GET, "/config?token=1",
                                       true, true, NULL, 6000u, &body);
    bool ok = false;
    if (rc == WR_OK) {
        wr_json_val_t root, v;
        int64_t ts = 0;
        if (wr_json_parse_root((const char *)body.data, body.len, &root) &&
            root.type == WR_JSON_OBJECT &&
            wr_json_obj_get(&root, "timestamp", &v) &&
            wr_json_get_i64(&v, &ts) && ts > 0) {
            if (ts > 100000000000LL) ts /= 1000LL;
            if (ts >= 1700000000LL) {
                *out_sec = ts;
                ok = true;
            }
        }
    }
    wr_buf_free(&body);
    return ok;
}

static bool valid_tz_offset(const char *tz) {
    if (!tz || strlen(tz) != 6u) return false;
    if (tz[0] != '+' && tz[0] != '-') return false;
    if (tz[3] != ':') return false;
    return tz[1] >= '0' && tz[1] <= '9' && tz[2] >= '0' && tz[2] <= '9' &&
           tz[4] >= '0' && tz[4] <= '9' && tz[5] >= '0' && tz[5] <= '9';
}

static bool append_read_body(wr_buf_t *out,
                             const char *book_id,
                             const wr_progress_update_t *u,
                             const char *dev_id,
                             const char *tz,
                             int64_t ts_sec,
                             int64_t hour_start,
                             int rnd,
                             const char *sig) {
    int32_t ch_prog = u->chapter_progress;
    if (ch_prog < 0) ch_prog = 0;
    if (ch_prog > 100) ch_prog = 100;

    char num[256];
    if (!wr_buf_append_str(out, "{\"bookId\":") ||
        !wr_json_write_escaped_str(out, book_id)) return false;

    int n = snprintf(num, sizeof(num),
                     ",\"chapterUid\":%d,\"chapterIdx\":%d,\"reviewId\":\"\""
                     ",\"chapterOffset\":%d,\"readingTime\":%d"
                     ",\"ttsTime\":0,\"lectureTime\":0,\"lectureTextTime\":0,\"novalTime\":0"
                     ",\"chapterProgress\":%d",
                     (int)u->chapter_uid, (int)u->chapter_idx,
                     (int)u->chapter_offset, (int)u->reading_time, (int)ch_prog);
    if (n <= 0 || (size_t)n >= sizeof(num) || !wr_buf_append(out, num, (size_t)n)) return false;

    if (u->progress >= 0) {
        n = snprintf(num, sizeof(num), ",\"progress\":%d,\"currentProgress\":%d",
                     (int)u->progress, (int)u->progress);
        if (n <= 0 || (size_t)n >= sizeof(num) || !wr_buf_append(out, num, (size_t)n)) return false;
    }

    if (!wr_buf_append_str(out, ",\"appId\":") ||
        !wr_json_write_escaped_str(out, dev_id) ||
        !wr_buf_append_str(out, ",\"installId\":") ||
        !wr_json_write_escaped_str(out, dev_id)) return false;

    n = snprintf(num, sizeof(num), ",\"bookVersion\":%d,\"summary\":", (int)u->book_version);
    if (n <= 0 || (size_t)n >= sizeof(num) || !wr_buf_append(out, num, (size_t)n)) return false;
    if (!wr_json_write_escaped_str(out, u->summary ? u->summary : "")) return false;

    n = snprintf(num, sizeof(num),
                 ",\"isLecture\":0,\"voiceType\":0,\"timestamp\":%lld,\"random\":%d,\"signature\":",
                 (long long)ts_sec, rnd);
    if (n <= 0 || (size_t)n >= sizeof(num) || !wr_buf_append(out, num, (size_t)n)) return false;
    if (!wr_json_write_escaped_str(out, sig)) return false;

    n = snprintf(num, sizeof(num),
                 ",\"autoTime\":0,\"isStoryFeed\":0,\"wordCount\":0"
                 ",\"hours\":[{\"startOfHour\":%lld,\"timeZone\":\"%s\",\"readingTime\":%d,\"ttsTime\":0}]"
                 ",\"deviceId\":",
                 (long long)hour_start, tz, (int)u->reading_time);
    if (n <= 0 || (size_t)n >= sizeof(num) || !wr_buf_append(out, num, (size_t)n)) return false;
    if (!wr_json_write_escaped_str(out, dev_id)) return false;

    n = snprintf(num, sizeof(num), ",\"risk\":0,\"recordCreateTimeZone\":\"%s\"}", tz);
    if (n <= 0 || (size_t)n >= sizeof(num) || !wr_buf_append(out, num, (size_t)n)) return false;
    return wr_buf_terminate(out);
}

wr_err_t wr_book_update_progress(wr_client_t *client,
                                 const char *book_id,
                                 const wr_progress_update_t *update) {
    if (!client || !valid_book_id(book_id) || !update ||
        update->chapter_uid < 0 || update->chapter_offset < 0 ||
        update->reading_time < 0 || update->progress < -1 || update->progress > 100) {
        return WR_ERR_INVALID_ARG;
    }
    wr_clear_last_error(client);
    if (!wr_client_is_logged_in(client)) {
        return WR_ERR_NOT_LOGGED_IN;
    }

    const char *dev_id = wr_client_device_id(client);
    const char *tz = valid_tz_offset(update->timezone) ? update->timezone : "+08:00";

    for (int attempt = 0; attempt < 2; ++attempt) {
        wr_err_t trc = ensure_guest_token(client, attempt > 0);
        if (trc != WR_OK) return trc;

        int64_t ts_sec = client->hal.now_ms(client->hal.ctx) / 1000LL;
        if (ts_sec < 1700000000LL || attempt > 0) {
            int64_t srv_sec = 0;
            if (fetch_server_time_sec(client, &srv_sec)) {
                ts_sec = srv_sec;
            }
        }
        if (ts_sec < 0) ts_sec = 0;
        int64_t hour_start = (ts_sec / 3600LL) * 3600LL;
        int rnd = read_random_0_to_999(client);

        char rnd_str[16];
        char ts_str[32];
        char payload[384];
        snprintf(rnd_str, sizeof(rnd_str), "%d", rnd);
        snprintf(ts_str, sizeof(ts_str), "%lld", (long long)ts_sec);
        int pn = snprintf(payload, sizeof(payload),
                          "%s_%s_%s_%s_0_%s_%d_0_%lld_%s_%d_0",
                          client->session.vid, dev_id, dev_id, book_id,
                          tz, (int)update->reading_time,
                          (long long)hour_start, tz, (int)update->reading_time);
        if (pn <= 0 || (size_t)pn >= sizeof(payload)) return WR_ERR_INVALID_ARG;

        const char *keys[4] = { client->guest_token, rnd_str, ts_str, payload };
        char sig[65];
        if (!wr_weread_read_sig(keys, 4u, sig)) return WR_ERR_CRYPTO;

        wr_buf_t req_json;
        wr_buf_init(&req_json, &client->hal, 4096u);
        if (!append_read_body(&req_json, book_id, update, dev_id, tz, ts_sec, hour_start, rnd, sig)) {
            wr_buf_free(&req_json);
            return WR_ERR_NOMEM;
        }

        wr_buf_t resp_body;
        wr_buf_init(&resp_body, &client->hal, 16u * 1024u);
        wr_err_t rc = wr_http_request_json(client, WR_HTTP_POST, "/book/read",
                                           true, true, (const char *)req_json.data, 0, &resp_body);
        wr_buf_free(&req_json);

        if (rc == WR_ERR_SERVER && client->last_err.server_errcode == -2054 && attempt == 0) {
            wr_buf_free(&resp_body);
            client->guest_token[0] = '\0';
            continue;
        }
        if (rc != WR_OK) {
            wr_buf_free(&resp_body);
            return rc;
        }

        wr_json_val_t root, v;
        int32_t succ_i = 0;
        bool succ_b = false;
        bool ok = wr_json_parse_root((const char *)resp_body.data, resp_body.len, &root) &&
                  root.type == WR_JSON_OBJECT &&
                  wr_json_obj_get(&root, "succ", &v) &&
                  ((wr_json_get_i32(&v, &succ_i) && succ_i == 1) ||
                   (wr_json_get_bool(&v, &succ_b) && succ_b));
        wr_buf_free(&resp_body);
        return ok ? WR_OK : WR_ERR_SERVER;
    }

    return WR_ERR_SERVER;
}

/* ============================================================================
 * Chapter Catalog (POST /book/chapterInfos)
 * ========================================================================== */

typedef struct {
    wr_chapter_cb cb;
    void *user_ctx;
    bool aborted;
} chapter_iter_ctx_t;

static bool on_chapter_elem(const wr_json_val_t *elem, size_t index, void *user_ctx) {
    (void)index;
    chapter_iter_ctx_t *ctx = (chapter_iter_ctx_t *)user_ctx;
    if (elem->type != WR_JSON_OBJECT) return true;

    wr_chapter_t ch;
    memset(&ch, 0, sizeof(ch));

    wr_json_val_t v;
    if (wr_json_obj_get(elem, "chapterUid", &v)) wr_json_get_i32(&v, &ch.chapter_uid);
    if (wr_json_obj_get(elem, "chapterIdx", &v)) wr_json_get_i32(&v, &ch.chapter_idx);
    if (wr_json_obj_get(elem, "level", &v))      wr_json_get_i32(&v, &ch.level);
    if (wr_json_obj_get(elem, "wordCount", &v))  wr_json_get_i32(&v, &ch.word_count);
    if (wr_json_obj_get(elem, "paid", &v))       wr_json_get_bool(&v, &ch.paid);
    if (wr_json_obj_get(elem, "title", &v))      wr_json_get_str(&v, ch.title, sizeof(ch.title));

    if (wr_json_obj_get(elem, "tar", &v) && v.type == WR_JSON_STRING && v.len < sizeof(ch.tar))
        wr_json_get_str(&v, ch.tar, sizeof(ch.tar));

    if (ctx->cb && !ctx->cb(&ch, ctx->user_ctx)) {
        ctx->aborted = true;
        return false;
    }
    return true;
}

typedef struct {
    wr_chapter_cb cb;
    void *user_ctx;
    int64_t *out_synckey;
    bool aborted;
    bool found_book;
    const char *book_id;
} chapter_data_iter_ctx_t;

static bool on_chapter_book_elem(const wr_json_val_t *elem, size_t index, void *user_ctx) {
    (void)index;
    chapter_data_iter_ctx_t *ctx = (chapter_data_iter_ctx_t *)user_ctx;
    if (elem->type != WR_JSON_OBJECT) return true;

    wr_json_val_t v;
    if (wr_json_obj_get(elem, "bookId", &v)) {
        char id[WR_MAX_BOOK_ID_LEN];
        if (!wr_json_get_str(&v, id, sizeof(id)) || strcmp(id, ctx->book_id)) return true;
    }
    if (ctx->out_synckey && wr_json_obj_get(elem, "synckey", &v)) {
        wr_json_get_i64(&v, ctx->out_synckey);
    }

    wr_json_val_t list;
    if ((wr_json_obj_get(elem, "updated", &list) ||
         wr_json_obj_get(elem, "chapters", &list) ||
         wr_json_obj_get(elem, "data", &list)) &&
        list.type == WR_JSON_ARRAY) {
        ctx->found_book = true;
        chapter_iter_ctx_t citer = { ctx->cb, ctx->user_ctx, false };
        wr_json_array_foreach(&list, on_chapter_elem, &citer);
        if (citer.aborted) {
            ctx->aborted = true;
            return false;
        }
    }
    return false; /* only requested a single bookId */
}

wr_err_t wr_book_get_chapters(wr_client_t *client,
                              const char *book_id,
                              int64_t synckey,
                              wr_chapter_cb on_chapter,
                              void *user_ctx,
                              int64_t *out_synckey) {
    wr_clear_last_error(client);
    if (!client || !book_id || !book_id[0]) return WR_ERR_INVALID_ARG;

    wr_buf_t req_json;
    wr_buf_init(&req_json, &client->hal, 1024);
    wr_buf_append_str(&req_json, "{\"bookIds\":[");
    wr_json_write_escaped_str(&req_json, book_id);
    char tail[64];
    snprintf(tail, sizeof(tail), "],\"synckeys\":[%lld]}", (long long)synckey);
    wr_buf_append_str(&req_json, tail);
    if (!wr_buf_terminate(&req_json)) {
        wr_buf_free(&req_json);
        return WR_ERR_NOMEM;
    }

    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 2u * 1024u * 1024u);
    wr_err_t rc = wr_metadata_request(client, "/book/chapterInfos", (const char *)req_json.data, &body);
    wr_buf_free(&req_json);
    if (rc != WR_OK) {
        wr_buf_free(&body);
        return rc;
    }

    wr_json_val_t root, data_arr;
    if (!wr_json_parse_root((const char *)body.data, body.len, &root) ||
        root.type != WR_JSON_OBJECT) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }

    wr_err_t final_rc = WR_OK;
    if (wr_json_obj_get(&root, "data", &data_arr) && data_arr.type == WR_JSON_ARRAY) {
        chapter_data_iter_ctx_t diter = { on_chapter, user_ctx, out_synckey, false, false, book_id };
        wr_json_array_foreach(&data_arr, on_chapter_book_elem, &diter);
        if (diter.aborted) final_rc = WR_ERR_ABORTED;
        else if (!synckey && !diter.found_book) final_rc = WR_ERR_JSON;
    } else {
        final_rc = WR_ERR_JSON;
    }

    wr_buf_free(&body);
    return final_rc;
}
