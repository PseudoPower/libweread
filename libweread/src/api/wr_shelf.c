#include "wr_internal.h"

/* ============================================================================
 * Stage 1: Lightweight Book ID Sync (GET /shelf/sync?synckey=...&onlyBookid=1)
 * ========================================================================== */

typedef struct {
    wr_shelf_id_cb cb;
    void *user_ctx;
    bool aborted;
} shelf_id_iter_ctx_t;

static bool on_shelf_id_elem(const wr_json_val_t *elem, size_t index, void *user_ctx) {
    (void)index;
    shelf_id_iter_ctx_t *ctx = (shelf_id_iter_ctx_t *)user_ctx;
    wr_shelf_id_t item;
    memset(&item, 0, sizeof(item));

    if (elem->type == WR_JSON_STRING) {
        if (!wr_json_get_str(elem, item.book_id, sizeof(item.book_id))) return true;
    } else if (elem->type == WR_JSON_OBJECT) {
        wr_json_val_t v;
        if (!wr_json_obj_get(elem, "bookId", &v) ||
            !wr_json_get_str(&v, item.book_id, sizeof(item.book_id))) {
            return true;
        }
        if (wr_json_obj_get(elem, "type", &v)) {
            wr_json_get_i32(&v, &item.type);
        }
    } else {
        return true;
    }

    if (ctx->cb && !ctx->cb(&item, ctx->user_ctx)) {
        ctx->aborted = true;
        return false;
    }
    return true;
}

wr_err_t wr_shelf_sync_ids(wr_client_t *client,
                           int64_t synckey,
                           wr_shelf_id_cb on_id,
                           void *user_ctx,
                           int64_t *out_synckey,
                           int32_t *out_book_count) {
    wr_clear_last_error(client);
    if (!client) return WR_ERR_INVALID_ARG;

    char path[128];
    snprintf(path, sizeof(path), "/shelf/sync?synckey=%lld&onlyBookid=1", (long long)synckey);

    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 512u * 1024u);
    wr_err_t rc = wr_metadata_request(client, path, NULL, &body);
    if (rc != WR_OK) {
        wr_buf_free(&body);
        return rc;
    }

    wr_json_val_t root, v;
    if (!wr_json_parse_root((const char *)body.data, body.len, &root) ||
        root.type != WR_JSON_OBJECT) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }

    if (out_synckey && wr_json_obj_get(&root, "synckey", &v)) {
        wr_json_get_i64(&v, out_synckey);
    }
    if (out_book_count && wr_json_obj_get(&root, "bookCount", &v)) {
        wr_json_get_i32(&v, out_book_count);
    }

    wr_err_t final_rc = WR_OK;
    if (wr_json_obj_get(&root, "bookIds", &v) && v.type == WR_JSON_ARRAY) {
        shelf_id_iter_ctx_t iter = { on_id, user_ctx, false };
        wr_json_array_foreach(&v, on_shelf_id_elem, &iter);
        if (iter.aborted) final_rc = WR_ERR_ABORTED;
    } else if (!synckey) {
        /* An error envelope is not a successful empty full snapshot. */
        final_rc = WR_ERR_JSON;
    }

    wr_buf_free(&body);
    return final_rc;
}

/* ============================================================================
 * Book + Progress Parsing Helpers
 * ========================================================================== */

typedef struct {
    const char *target_book_id;
    wr_book_t *book;
    bool found;
} progress_find_ctx_t;

static bool on_progress_elem(const wr_json_val_t *elem, size_t index, void *user_ctx) {
    (void)index;
    progress_find_ctx_t *ctx = (progress_find_ctx_t *)user_ctx;
    if (elem->type != WR_JSON_OBJECT) return true;

    wr_json_val_t v;
    char bid[WR_MAX_BOOK_ID_LEN];
    if (!wr_json_obj_get(elem, "bookId", &v) || !wr_json_get_str(&v, bid, sizeof(bid))) {
        return true;
    }
    if (strcmp(bid, ctx->target_book_id) != 0) {
        return true;
    }

    if (wr_json_obj_get(elem, "progress", &v))      wr_json_get_i32(&v, &ctx->book->progress_percent);
    if (wr_json_obj_get(elem, "chapterUid", &v))    wr_json_get_i32(&v, &ctx->book->progress_chapter_uid);
    if (wr_json_obj_get(elem, "chapterIdx", &v))    wr_json_get_i32(&v, &ctx->book->progress_chapter_idx);
    if (wr_json_obj_get(elem, "chapterOffset", &v)) wr_json_get_i32(&v, &ctx->book->progress_chapter_offset);
    int64_t ut = 0;
    if ((wr_json_obj_get(elem, "updateTime", &v) || wr_json_obj_get(elem, "readUpdateTime", &v)) &&
        wr_json_get_i64(&v, &ut) && ut > ctx->book->read_update_time) {
        ctx->book->read_update_time = ut;
    }
    ctx->found = true;
    return false; /* stop searching */
}

typedef struct {
    const wr_json_val_t *progress_arr;
    wr_book_cb cb;
    void *user_ctx;
    bool aborted;
} book_iter_ctx_t;

static bool on_book_elem(const wr_json_val_t *elem, size_t index, void *user_ctx) {
    (void)index;
    book_iter_ctx_t *ctx = (book_iter_ctx_t *)user_ctx;
    if (elem->type != WR_JSON_OBJECT) return true;

    wr_book_t b;
    memset(&b, 0, sizeof(b));

    wr_json_val_t v;
    if (!wr_json_obj_get(elem, "bookId", &v) ||
        !wr_json_get_str(&v, b.book_id, sizeof(b.book_id))) {
        return true;
    }
    if (wr_json_obj_get(elem, "cover", &v) && v.type == WR_JSON_STRING && v.len < sizeof(b.cover))
        wr_json_get_str(&v, b.cover, sizeof(b.cover));
    if (wr_json_obj_get(elem, "title", &v))          wr_json_get_str(&v, b.title, sizeof(b.title));
    if (wr_json_obj_get(elem, "author", &v))         wr_json_get_str(&v, b.author, sizeof(b.author));
    if (wr_json_obj_get(elem, "format", &v)) {
        wr_json_get_str(&v, b.format_str, sizeof(b.format_str));
        b.format = wr_parse_format(b.format_str);
    }
    if (wr_json_obj_get(elem, "version", &v))        wr_json_get_i32(&v, &b.version);
    if (wr_json_obj_get(elem, "chapterSize", &v))    wr_json_get_i32(&v, &b.chapter_size);
    if (wr_json_obj_get(elem, "soldout", &v))        wr_json_get_i32(&v, &b.soldout);
    if (wr_json_obj_get(elem, "readUpdateTime", &v)) wr_json_get_i64(&v, &b.read_update_time);

    if (ctx->progress_arr && ctx->progress_arr->type == WR_JSON_ARRAY) {
        progress_find_ctx_t pctx = { b.book_id, &b, false };
        wr_json_array_foreach(ctx->progress_arr, on_progress_elem, &pctx);
    }

    if (ctx->cb && !ctx->cb(&b, ctx->user_ctx)) {
        ctx->aborted = true;
        return false;
    }
    return true;
}

static wr_err_t dispatch_books_from_root(const wr_json_val_t *root, wr_book_cb on_book,
                                         void *user_ctx, bool full) {
    wr_json_val_t books, prog;
    const wr_json_val_t *prog_ptr = NULL;
    if (wr_json_obj_get(root, "bookProgress", &prog) && prog.type == WR_JSON_ARRAY) {
        prog_ptr = &prog;
    }
    if (wr_json_obj_get(root, "books", &books) && books.type == WR_JSON_ARRAY) {
        book_iter_ctx_t iter = { prog_ptr, on_book, user_ctx, false };
        wr_json_array_foreach(&books, on_book_elem, &iter);
        if (iter.aborted) return WR_ERR_ABORTED;
        return WR_OK;
    }
    return full ? WR_ERR_JSON : WR_OK;
}

/* ============================================================================
 * Stage 2: Batched Book Metadata Fetch (POST /shelf/syncbook)
 * ========================================================================== */

wr_err_t wr_shelf_fetch_books(wr_client_t *client,
                              const char *const *book_ids,
                              size_t book_id_count,
                              wr_book_cb on_book,
                              void *user_ctx) {
    wr_clear_last_error(client);
    if (!client || (!book_ids && book_id_count > 0)) return WR_ERR_INVALID_ARG;
    if (book_id_count == 0) return WR_OK;

    wr_buf_t req_json;
    wr_buf_init(&req_json, &client->hal, 128u * 1024u);
    wr_buf_append_str(&req_json, "{\"bookIds\":[");
    for (size_t i = 0; i < book_id_count; ++i) {
        if (i > 0) wr_buf_append_ch(&req_json, ',');
        wr_json_write_escaped_str(&req_json, book_ids[i] ? book_ids[i] : "");
    }
    wr_buf_append_str(&req_json, "],\"albumIds\":[]}");
    if (!wr_buf_terminate(&req_json)) {
        wr_buf_free(&req_json);
        return WR_ERR_NOMEM;
    }

    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 2u * 1024u * 1024u);
    wr_err_t rc = wr_metadata_request(client, "/shelf/syncbook", (const char *)req_json.data, &body);
    wr_buf_free(&req_json);
    if (rc != WR_OK) {
        wr_buf_free(&body);
        return rc;
    }

    wr_json_val_t root;
    if (!wr_json_parse_root((const char *)body.data, body.len, &root) ||
        root.type != WR_JSON_OBJECT) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }

    rc = dispatch_books_from_root(&root, on_book, user_ctx, true);
    wr_buf_free(&body);
    return rc;
}

/* ============================================================================
 * Convenience One-Shot Sync (GET /shelf/sync?synckey=...&lectureSynckey=0)
 * ========================================================================== */

wr_err_t wr_shelf_sync_full(wr_client_t *client,
                            int64_t synckey,
                            wr_book_cb on_book,
                            void *user_ctx,
                            int64_t *out_synckey) {
    wr_clear_last_error(client);
    if (!client) return WR_ERR_INVALID_ARG;

    char path[128];
    snprintf(path, sizeof(path), "/shelf/sync?synckey=%lld&lectureSynckey=0", (long long)synckey);

    wr_buf_t body;
    wr_buf_init(&body, &client->hal, 4u * 1024u * 1024u);
    wr_err_t rc = wr_metadata_request(client, path, NULL, &body);
    if (rc != WR_OK) {
        wr_buf_free(&body);
        return rc;
    }

    wr_json_val_t root, v;
    if (!wr_json_parse_root((const char *)body.data, body.len, &root) ||
        root.type != WR_JSON_OBJECT) {
        wr_buf_free(&body);
        return WR_ERR_JSON;
    }

    if (out_synckey && wr_json_obj_get(&root, "synckey", &v)) {
        wr_json_get_i64(&v, out_synckey);
    }

    rc = dispatch_books_from_root(&root, on_book, user_ctx, synckey == 0);
    wr_buf_free(&body);
    return rc;
}
