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

wr_err_t wr_book_get_progress(wr_client_t *client, const char *book_id, wr_progress_t *out) {
    if (!client || !book_id || !*book_id || !out || strlen(book_id) >= WR_MAX_BOOK_ID_LEN ||
        book_id[strspn(book_id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")])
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
