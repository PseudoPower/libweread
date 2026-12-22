#include "wr_internal.h"

/* ============================================================================
 * 1. Chapter Catalog (POST /book/chapterInfos)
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
} chapter_data_iter_ctx_t;

static bool on_chapter_book_elem(const wr_json_val_t *elem, size_t index, void *user_ctx) {
    (void)index;
    chapter_data_iter_ctx_t *ctx = (chapter_data_iter_ctx_t *)user_ctx;
    if (elem->type != WR_JSON_OBJECT) return true;

    ctx->found_book = true;
    wr_json_val_t v;
    if (ctx->out_synckey && wr_json_obj_get(elem, "synckey", &v)) {
        wr_json_get_i64(&v, ctx->out_synckey);
    }

    wr_json_val_t list;
    if ((wr_json_obj_get(elem, "updated", &list) ||
         wr_json_obj_get(elem, "chapters", &list) ||
         wr_json_obj_get(elem, "data", &list)) &&
        list.type == WR_JSON_ARRAY) {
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
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_POST, "/book/chapterInfos", true, true,
                                       (const char *)req_json.data, 0, &body);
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
        chapter_data_iter_ctx_t diter = { on_chapter, user_ctx, out_synckey, false, false };
        wr_json_array_foreach(&data_arr, on_chapter_book_elem, &diter);
        if (diter.aborted) final_rc = WR_ERR_ABORTED;
    } else {
        final_rc = WR_ERR_JSON;
    }

    wr_buf_free(&body);
    return final_rc;
}

/* ============================================================================
 * 2. Chapter Download + Decrypt + Unpack (GET /book/chapterdownload)
 * ========================================================================== */

#define WR_CHAPTER_ARCHIVE_MAX_CAP (4u * 1024u * 1024u)

typedef struct {
    char encrypt_key[256];
    wr_buf_t raw_body;
} dl_capture_t;

static void on_dl_header(const char *name, const char *value, void *user_ctx) {
    dl_capture_t *cap = (dl_capture_t *)user_ctx;
    if (!name || !value) return;
    if (wr_strcasecmp(name, "encryptkey") == 0) {
        /* Trim leading/trailing whitespace */
        while (*value == ' ' || *value == '\t') value++;
        snprintf(cap->encrypt_key, sizeof(cap->encrypt_key), "%s", value);
        size_t len = strlen(cap->encrypt_key);
        while (len > 0 && (cap->encrypt_key[len - 1] == ' ' ||
                           cap->encrypt_key[len - 1] == '\t' ||
                           cap->encrypt_key[len - 1] == '\r' ||
                           cap->encrypt_key[len - 1] == '\n')) {
            cap->encrypt_key[--len] = '\0';
        }
    }
}

static bool on_dl_body(const uint8_t *chunk, size_t len, void *user_ctx) {
    dl_capture_t *cap = (dl_capture_t *)user_ctx;
    return wr_buf_append(&cap->raw_body, chunk, len);
}

static const char *basename_ptr(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static void strip_utf8_bom(const uint8_t **data, size_t *len) {
    if (*len >= 3 && (*data)[0] == 0xEFu && (*data)[1] == 0xBBu && (*data)[2] == 0xBFu) {
        *data += 3;
        *len -= 3;
    }
}

typedef struct {
    bool strip_html;
    wr_xhtml_cleaner_t cleaner;
    wr_data_cb on_output;
    void *user_ctx;
    size_t entries_emitted;
} unpack_emit_ctx_t;

static bool on_txt_tar_entry(const char *entry_name, const uint8_t *data, size_t len, void *user_ctx) {
    unpack_emit_ctx_t *ctx = (unpack_emit_ctx_t *)user_ctx;
    const char *base = basename_ptr(entry_name);
    if (wr_strcasecmp(base, "info.txt") == 0 || len == 0) {
        return true;
    }
    strip_utf8_bom(&data, &len);
    ctx->entries_emitted++;
    if (ctx->on_output) {
        return ctx->on_output(data, len, ctx->user_ctx);
    }
    return true;
}

static bool on_epub_zip_entry(const char *entry_name, const uint8_t *data, size_t len, void *user_ctx) {
    unpack_emit_ctx_t *ctx = (unpack_emit_ctx_t *)user_ctx;
    const char *base = basename_ptr(entry_name);
    if (wr_strcasecmp(base, "info.txt") == 0 || len == 0) {
        return true;
    }
    if (!wr_ends_with_ci(base, ".xhtml") &&
        !wr_ends_with_ci(base, ".html") &&
        !wr_ends_with_ci(base, ".htm")) {
        return true;
    }

    strip_utf8_bom(&data, &len);

    if (ctx->strip_html) {
        if (ctx->entries_emitted > 0 && ctx->cleaner.emitted_any) {
            ctx->cleaner.pending_newlines = 2;
        }
        ctx->entries_emitted++;
        return wr_xhtml_cleaner_feed(&ctx->cleaner, data, len);
    }

    ctx->entries_emitted++;
    if (ctx->on_output) {
        return ctx->on_output(data, len, ctx->user_ctx);
    }
    return true;
}

static bool body_looks_like_json_error(const uint8_t *data, size_t len) {
    if (!data || len < 2 || len > 8192) return false;
    size_t i = 0;
    while (i < len && (data[i] == ' ' || data[i] == '\t' || data[i] == '\r' || data[i] == '\n')) i++;
    if (i >= len || data[i] != '{') return false;
    wr_json_val_t root, v;
    if (!wr_json_parse_root((const char *)data, len, &root) || root.type != WR_JSON_OBJECT) {
        return false;
    }
    return wr_json_obj_get(&root, "errcode", &v) || wr_json_obj_get(&root, "errCode", &v);
}

wr_err_t wr_book_download_chapter(wr_client_t *client,
                                  const wr_book_t *book,
                                  int32_t chapter_uid,
                                  const wr_download_opts_t *opts,
                                  wr_data_cb on_output,
                                  void *user_ctx) {
    if (!client || !book || !book->book_id[0] || !on_output) {
        return WR_ERR_INVALID_ARG;
    }
    if (!wr_client_is_logged_in(client)) {
        return WR_ERR_NOT_LOGGED_IN;
    }

    wr_book_format_t fmt = book->format;
    if (fmt == WR_FORMAT_UNKNOWN && book->format_str[0]) {
        fmt = wr_parse_format(book->format_str);
    }
    if (fmt == WR_FORMAT_UNKNOWN) {
        fmt = WR_FORMAT_EPUB;
    }
    if (fmt == WR_FORMAT_PDF) {
        return WR_ERR_INVALID_ARG;
    }

    bool include_meta = opts ? opts->include_epub_meta_chapter : false;
    bool strip_html   = opts ? opts->strip_html_to_text : true;
    bool preview_only = opts ? opts->preview_only : false;

    char chapters_param[32];
    if (fmt == WR_FORMAT_EPUB && include_meta && chapter_uid != 0) {
        snprintf(chapters_param, sizeof(chapters_param), "0,%d", (int)chapter_uid);
    } else {
        snprintf(chapters_param, sizeof(chapters_param), "%d", (int)chapter_uid);
    }

    char path[384];
    snprintf(path, sizeof(path),
             "/book/chapterdownload"
             "?bookId=%s"
             "&chapters=%s"
             "&pf=wechat_wx-2001-android-100-weread"
             "&pfkey=pfKey"
             "&zoneId=1"
             "&bookVersion=%d"
             "&bookType=%s"
             "&quote="
             "&release=1"
             "&stopAutoPayWhenBNE=1"
             "&preload=0"
             "&preview=%d"
             "&offline=0",
             book->book_id,
             chapters_param,
             (int)book->version,
             wr_format_to_str(fmt),
             preview_only ? 1 : 0);

    dl_capture_t cap;
    memset(&cap, 0, sizeof(cap));
    wr_buf_init(&cap.raw_body, &client->hal, WR_CHAPTER_ARCHIVE_MAX_CAP);

    wr_err_t rc = WR_OK;
    wr_http_resp_t resp;

    for (int attempt = 0; attempt < 2; ++attempt) {
        cap.encrypt_key[0] = '\0';
        cap.raw_body.len = 0;
        cap.raw_body.oom = false;
        wr_clear_last_error(client);

        rc = wr_http_request_stream(client, WR_HTTP_GET, path, true,
                                    on_dl_header, on_dl_body, &cap, &resp);
        if (cap.raw_body.oom) {
            wr_buf_free(&cap.raw_body);
            return WR_ERR_NOMEM;
        }
        if (rc != WR_OK) {
            client->last_err.http_status = resp.status_code;
            wr_buf_free(&cap.raw_body);
            return rc;
        }

        bool is_err_json = body_looks_like_json_error(cap.raw_body.data, cap.raw_body.len);
        if (resp.status_code != 200 || is_err_json) {
            wr_err_t mapped = wr_map_server_error(client, resp.status_code,
                                                  (const char *)cap.raw_body.data, cap.raw_body.len);
            if ((resp.status_code == 401 || client->last_err.server_errcode == -2012) &&
                attempt == 0 && client->session.refresh_token[0]) {
                wr_err_t rrc = wr_auth_refresh(client, "/book/chapterdownload");
                if (rrc == WR_OK) {
                    continue;
                }
                wr_buf_free(&cap.raw_body);
                return rrc;
            }
            wr_buf_free(&cap.raw_body);
            return (mapped != WR_OK) ? mapped : WR_ERR_SERVER;
        }
        break;
    }

    if (cap.raw_body.len == 0) {
        wr_buf_free(&cap.raw_body);
        return WR_ERR_ARCHIVE;
    }

    unpack_emit_ctx_t emit;
    memset(&emit, 0, sizeof(emit));
    emit.strip_html = strip_html;
    emit.on_output = on_output;
    emit.user_ctx = user_ctx;

    if (fmt == WR_FORMAT_TXT) {
        rc = wr_archive_unpack_tar(cap.raw_body.data, cap.raw_body.len, on_txt_tar_entry, &emit);
    } else {
        uint8_t zip_pwd[128];
        size_t zip_pwd_len = 0;
        if (cap.encrypt_key[0] != '\0') {
            zip_pwd_len = wr_weread_decrypt_header_key(client->session.vid, cap.encrypt_key,
                                                       zip_pwd, sizeof(zip_pwd));
            if (zip_pwd_len == (size_t)-1 || zip_pwd_len == 0) {
                wr_buf_free(&cap.raw_body);
                return WR_ERR_CRYPTO;
            }
        }
        if (strip_html) {
            wr_xhtml_cleaner_init(&emit.cleaner, on_output, user_ctx);
        }
        rc = wr_archive_unpack_zip(&client->hal, cap.raw_body.data, cap.raw_body.len,
                                   zip_pwd_len > 0 ? zip_pwd : NULL, zip_pwd_len,
                                   on_epub_zip_entry, &emit);
        if (rc == WR_OK && strip_html) {
            if (!wr_xhtml_cleaner_finish(&emit.cleaner)) {
                rc = WR_ERR_ABORTED;
            }
        }
    }

    wr_buf_free(&cap.raw_body);
    if (rc == WR_OK && emit.entries_emitted == 0) {
        return WR_ERR_ARCHIVE;
    }
    return rc;
}
