#include "wr_internal.h"
#include <sys/stat.h>

/* ============================================================================
 * Chapter Download + Decrypt + Unpack (GET /book/chapterdownload)
 * ========================================================================== */

#ifndef WR_CHAPTER_ARCHIVE_MAX_CAP
#define WR_CHAPTER_ARCHIVE_MAX_CAP (4u * 1024u * 1024u)
#endif

static uint16_t wrz_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t wrz_u32(const uint8_t *p) { return wrz_u16(p) | ((uint32_t)wrz_u16(p + 2) << 16); }
static void wrz_put16(uint8_t *p, uint16_t n) { p[0] = (uint8_t)n; p[1] = (uint8_t)(n >> 8); }
static void wrz_put32(uint8_t *p, uint32_t n) { wrz_put16(p, (uint16_t)n); wrz_put16(p + 2, (uint16_t)(n >> 16)); }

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
    wr_image_reader_t *images;
    bool started;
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

static bool html_entry(const char *base) {
    return wr_ends_with_ci(base, ".xhtml") || wr_ends_with_ci(base, ".html") || wr_ends_with_ci(base, ".htm");
}

static bool on_illustrated_chunk(const char *name, const uint8_t *data, size_t n, void *ctx) {
    unpack_emit_ctx_t *emit = ctx;
    if (!html_entry(basename_ptr(name))) {
        wr_images_embedded(emit->images, name, data, n);
        return true;
    }
    if (data && n) emit->started = true;
    if (!data && emit->started) {
        emit->entries_emitted++;
        emit->started = false;
    }
    return wr_images_document(emit->images, name, data, n);
}

static bool on_epub_zip_entry(const char *entry_name, const uint8_t *data, size_t len, void *user_ctx) {
    unpack_emit_ctx_t *ctx = (unpack_emit_ctx_t *)user_ctx;
    const char *base = basename_ptr(entry_name);
    if (!len || !html_entry(base)) return true;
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

typedef enum { READ_ONLINE, EXPORT_EPUB, SAVE_OFFLINE } chapter_mode_t;

static wr_err_t unpack_chapter_buffer(wr_client_t *client, wr_book_format_t fmt,
                                      const char *encrypt_key, const uint8_t *raw_data, size_t raw_len,
                                      bool strip_html, wr_data_cb on_output, void *user_ctx,
                                      wr_image_reader_t *images) {
    unpack_emit_ctx_t emit;
    memset(&emit, 0, sizeof(emit));
    emit.strip_html = strip_html;
    emit.images = images;
    emit.on_output = on_output;
    emit.user_ctx = user_ctx;

    wr_err_t rc = WR_OK;
    if (fmt == WR_FORMAT_TXT) {
        rc = wr_archive_unpack_tar(raw_data, raw_len, on_txt_tar_entry, &emit);
    } else {
        uint8_t zip_pwd[128];
        size_t zip_pwd_len = 0;
        if (encrypt_key && encrypt_key[0] != '\0') {
            zip_pwd_len = wr_weread_decrypt_header_key(client->session.vid, encrypt_key,
                                                       zip_pwd, sizeof(zip_pwd));
            if (zip_pwd_len == (size_t)-1 || zip_pwd_len == 0) {
                return WR_ERR_CRYPTO;
            }
        }
        if (strip_html) {
            wr_xhtml_cleaner_init(&emit.cleaner, on_output, user_ctx);
        }
        const uint8_t *password = zip_pwd_len > 0 ? zip_pwd : NULL;
        if (images) {
            rc = wr_archive_stream_zip(&client->hal, raw_data, raw_len,
                                       password, zip_pwd_len, on_illustrated_chunk, &emit);
        } else {
            rc = wr_archive_unpack_zip(&client->hal, raw_data, raw_len,
                                       password, zip_pwd_len, on_epub_zip_entry, &emit);
        }
        if (rc == WR_OK && strip_html) {
            if (!wr_xhtml_cleaner_finish(&emit.cleaner)) {
                rc = WR_ERR_ABORTED;
            }
        }
    }

    if (rc == WR_OK && emit.entries_emitted == 0) {
        return WR_ERR_ARCHIVE;
    }
    return rc;
}

static wr_err_t fetch_chapter_raw(wr_client_t *client, const wr_book_t *book,
                                  int32_t chapter_uid, wr_book_format_t fmt,
                                  bool include_meta, bool preview_only, bool offline_flag,
                                  dl_capture_t *cap) {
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
             "&offline=%d",
             book->book_id,
             chapters_param,
             (int)book->version,
             wr_format_to_str(fmt),
             preview_only ? 1 : 0, offline_flag ? 1 : 0);

    wr_err_t rc = WR_OK;
    wr_http_resp_t resp;
    memset(&resp, 0, sizeof(resp));

    for (int attempt = 0; attempt < 2; ++attempt) {
        cap->encrypt_key[0] = '\0';
        cap->raw_body.len = 0;
        cap->raw_body.oom = false;
        wr_clear_last_error(client);

        rc = wr_http_request_stream(client, WR_HTTP_GET, path, true,
                                    on_dl_header, on_dl_body, cap, &resp);
        if (cap->raw_body.oom) return WR_ERR_NOMEM;
        if (rc != WR_OK) {
            client->last_err.http_status = resp.status_code;
            return rc;
        }

        bool is_err_json = body_looks_like_json_error(cap->raw_body.data, cap->raw_body.len);
        if (resp.status_code != 200 || is_err_json) {
            wr_err_t mapped = wr_map_server_error(client, resp.status_code,
                                                  (const char *)cap->raw_body.data, cap->raw_body.len);
            if ((resp.status_code == 401 || client->last_err.server_errcode == -2012) &&
                attempt == 0 && client->session.refresh_token[0]) {
                wr_err_t rrc = wr_auth_refresh(client, "/book/chapterdownload");
                if (rrc == WR_OK) continue;
                return rrc;
            }
            return (mapped != WR_OK) ? mapped : WR_ERR_SERVER;
        }
        break;
    }

    client->last_err.http_status = resp.status_code;
    return cap->raw_body.len > 0 ? WR_OK : WR_ERR_ARCHIVE;
}

static wr_err_t download_chapter(wr_client_t *client, const wr_book_t *book,
                                 int32_t chapter_uid, const wr_download_opts_t *opts,
                                 wr_data_cb on_output, void *user_ctx, wr_image_reader_t *images, chapter_mode_t mode) {
    wr_clear_last_error(client);
    if (!client || !book || !book->book_id[0] || (!on_output && !images)) {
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

    dl_capture_t cap;
    memset(&cap, 0, sizeof(cap));
    wr_buf_init(&cap.raw_body, &client->hal, WR_CHAPTER_ARCHIVE_MAX_CAP);

    wr_err_t rc = fetch_chapter_raw(client, book, chapter_uid, fmt,
                                    include_meta, preview_only, mode == SAVE_OFFLINE, &cap);
    if (rc != WR_OK) {
        wr_buf_free(&cap.raw_body);
        return rc;
    }

    /* Export is restricted to clear, full chapter responses. */
    if (mode != READ_ONLINE && cap.encrypt_key[0]) {
        wr_buf_free(&cap.raw_body);
        return WR_ERR_CRYPTO;
    }

    rc = unpack_chapter_buffer(client, fmt, cap.encrypt_key, cap.raw_body.data, cap.raw_body.len,
                               strip_html, on_output, user_ctx, images);
    wr_buf_free(&cap.raw_body);
    return rc;
}

wr_err_t wr_book_download_chapter(wr_client_t *client, const wr_book_t *book,
                                  int32_t uid, const wr_download_opts_t *opts,
                                  wr_data_cb on_output, void *ctx) {
    return download_chapter(client, book, uid, opts, on_output, ctx, NULL, READ_ONLINE);
}

wr_err_t wr_book_read_illustrated(wr_client_t *client, const wr_book_t *book,
                                 const wr_chapter_t *chapter, const wr_download_opts_t *opts,
                                 const wr_reader_t *reader) {
    return wr_book_read_elements(client, book, chapter, opts, reader, NULL);
}

wr_err_t wr_book_read_elements(wr_client_t *client, const wr_book_t *book,
                               const wr_chapter_t *chapter, const wr_download_opts_t *opts,
                               const wr_reader_t *reader, wr_element_cb on_element) {
    if (!client || !book || !chapter || !reader || !reader->on_image ||
        book->format != WR_FORMAT_EPUB) return WR_ERR_INVALID_ARG;
    wr_image_reader_t *r = wr_images_new(client, book, chapter, opts, reader);
    if (!r) return WR_ERR_NOMEM;
    wr_images_set_element_cb(r, on_element);
    wr_download_opts_t options = {0};
    if (opts) options = *opts;
    options.strip_html_to_text = false;
    wr_err_t rc = download_chapter(client, book, chapter->chapter_uid, &options, NULL, NULL, r, READ_ONLINE);
    if (rc == WR_OK && !wr_images_finish(r)) rc = WR_ERR_ABORTED;
    wr_images_free(r);
    return rc;
}

wr_err_t wr_export_chapter(wr_client_t *c, const wr_book_t *book, const wr_chapter_t *ch,
                           const wr_reader_t *reader, wr_element_cb cb, bool offline) {
    wr_download_opts_t opts = {0};
    chapter_mode_t mode = offline ? SAVE_OFFLINE : EXPORT_EPUB;
    if (book->format == WR_FORMAT_TXT)
        return download_chapter(c, book, ch->chapter_uid, &opts, reader->on_text, reader->ctx, NULL, mode);
    wr_image_reader_t *r = wr_images_new(c, book, ch, &opts, reader);
    if (!r) return WR_ERR_NOMEM;
    wr_images_set_element_cb(r, cb);
    wr_err_t rc = download_chapter(c, book, ch->chapter_uid, &opts, NULL, NULL, r, mode);
    if (rc == WR_OK && !wr_images_complete(r)) rc = WR_ERR_ARCHIVE;
    if (rc == WR_OK && !wr_images_finish(r)) rc = WR_ERR_ABORTED;
    wr_images_free(r);
    return rc;
}

/* ============================================================================
 * Raw Chapter Package (.wrz): "WRZ1" header + encryptKey + raw payload + CRC32
 * Layout (little-endian):
 *   [0..3]   "WRZ1"
 *   [4..7]   uid (int32)
 *   [8]      format (uint8: WR_FORMAT_EPUB / WR_FORMAT_TXT)
 *   [9]      flags (uint8: bit0 = encrypted)
 *   [10..11] key_len (uint16, 0..255)
 *   [12..15] payload_len (uint32, 1..WR_CHAPTER_ARCHIVE_MAX_CAP)
 *   [16..16+key_len-1] encrypt_key UTF-8 bytes (no NUL)
 *   [16+key_len..16+key_len+payload_len-1] raw server ZIP/TAR bytes
 *   [last 4 bytes] CRC32 over all preceding bytes
 * ========================================================================== */

#define WRZ_HEADER_LEN 16u

static bool wrz_discard_text(const uint8_t *data, size_t len, void *ctx) {
    (void)data; (void)len;
    bool *saw = ctx;
    if (len > 0) *saw = true;
    return true;
}

static bool wrz_discard_image(const wr_image_ref_t *ref, void *ctx) {
    (void)ref; (void)ctx;
    return true;
}

wr_err_t wr_raw_chapter_path(wr_client_t *c, const wr_book_t *b, int32_t uid,
                             char *out, size_t cap) {
    if (!c || !b || !*b->book_id || uid < 0 || !out || cap == 0) return WR_ERR_INVALID_ARG;
    if (b->format != WR_FORMAT_EPUB && b->format != WR_FORMAT_TXT) return WR_ERR_INVALID_ARG;
    return wr_store_chapter_path(c, b, uid, "wrz", out, cap);
}

wr_err_t wr_raw_chapter_stat(wr_client_t *c, const wr_book_t *b, int32_t uid,
                             uint32_t *bytes, uint32_t *crc32_out) {
    if (!c || !b || uid < 0 || !bytes || !crc32_out) return WR_ERR_INVALID_ARG;
    char *path = wr_alloc(&c->hal, WR_PATH_CAP);
    if (!path) return WR_ERR_NOMEM;
    wr_err_t rc = wr_raw_chapter_path(c, b, uid, path, WR_PATH_CAP);
    if (rc != WR_OK) { wr_free(&c->hal, path); return rc; }
    FILE *f = fopen(path, "rb");
    wr_free(&c->hal, path);
    if (!f) return WR_ERR_STORAGE;
    uint8_t *buf = wr_alloc(&c->hal, 4096);
    if (!buf) { fclose(f); return WR_ERR_NOMEM; }

    uint8_t hdr[WRZ_HEADER_LEN];
    if (fread(hdr, 1, WRZ_HEADER_LEN, f) != WRZ_HEADER_LEN || memcmp(hdr, "WRZ1", 4) != 0) {
        wr_free(&c->hal, buf);
        fclose(f);
        return WR_ERR_ARCHIVE;
    }
    int32_t stored_uid = (int32_t)wrz_u32(hdr + 4);
    uint16_t key_len = wrz_u16(hdr + 10);
    uint32_t payload_len = wrz_u32(hdr + 12);
    if (stored_uid != uid || (hdr[8] != WR_FORMAT_EPUB && hdr[8] != WR_FORMAT_TXT) ||
        (b->format != WR_FORMAT_UNKNOWN && hdr[8] != b->format) || hdr[9] != (key_len != 0) ||
        key_len >= 256 || payload_len == 0 || payload_len > WR_CHAPTER_ARCHIVE_MAX_CAP) {
        wr_free(&c->hal, buf);
        fclose(f);
        return WR_ERR_ARCHIVE;
    }
    uint32_t body_left = (uint32_t)key_len + payload_len;
    uint32_t running_crc = wr_crc32(0, hdr, WRZ_HEADER_LEN);
    uint32_t total = WRZ_HEADER_LEN;
    rc = WR_OK;
    while (body_left) {
        size_t chunk = body_left < 4096u ? (size_t)body_left : 4096u;
        if (fread(buf, 1, chunk, f) != chunk) { rc = WR_ERR_ARCHIVE; break; }
        running_crc = wr_crc32(running_crc, buf, chunk);
        body_left -= (uint32_t)chunk;
        total += (uint32_t)chunk;
    }
    uint8_t tail[5];
    if (rc == WR_OK) {
        size_t tn = fread(tail, 1, sizeof(tail), f);
        if (tn != 4 || wrz_u32(tail) != running_crc) rc = WR_ERR_ARCHIVE;
        else total += 4;
    }
    if (rc == WR_OK) {
        uint32_t full_crc = wr_crc32(running_crc, tail, 4);
        *bytes = total;
        *crc32_out = full_crc;
    }
    wr_free(&c->hal, buf);
    fclose(f);
    return rc;
}

wr_err_t wr_raw_chapter_is_encrypted(wr_client_t *c, const wr_book_t *b, int32_t uid,
                                     bool *out_encrypted) {
    if (!c || !b || !*b->book_id || uid < 0 || !out_encrypted) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;

    uint32_t bytes = 0, crc = 0;
    wr_err_t rc = wr_raw_chapter_stat(c, b, uid, &bytes, &crc);
    if (rc != WR_OK) return rc;

    char *path = wr_alloc(&c->hal, WR_PATH_CAP);
    if (!path) return WR_ERR_NOMEM;
    rc = wr_raw_chapter_path(c, b, uid, path, WR_PATH_CAP);
    if (rc != WR_OK) {
        wr_free(&c->hal, path);
        return rc;
    }
    FILE *f = fopen(path, "rb");
    wr_free(&c->hal, path);
    if (!f) return WR_ERR_STORAGE;

    uint8_t hdr[WRZ_HEADER_LEN];
    if (fread(hdr, 1, WRZ_HEADER_LEN, f) != WRZ_HEADER_LEN) {
        fclose(f);
        return WR_ERR_ARCHIVE;
    }
    fclose(f);
    *out_encrypted = (hdr[9] != 0);
    return WR_OK;
}

static wr_err_t read_wrz_file(wr_client_t *c, const wr_book_t *b, int32_t uid,
                              wr_book_format_t *fmt_out, char key_out[256], wr_buf_t *payload_out) {
    char *path = wr_alloc(&c->hal, WR_PATH_CAP);
    if (!path) return WR_ERR_NOMEM;
    wr_err_t rc = wr_raw_chapter_path(c, b, uid, path, WR_PATH_CAP);
    if (rc != WR_OK) { wr_free(&c->hal, path); return rc; }
    FILE *f = fopen(path, "rb");
    wr_free(&c->hal, path);
    if (!f) return WR_ERR_STORAGE;

    uint8_t hdr[WRZ_HEADER_LEN];
    if (fread(hdr, 1, WRZ_HEADER_LEN, f) != WRZ_HEADER_LEN || memcmp(hdr, "WRZ1", 4) != 0) {
        fclose(f);
        return WR_ERR_ARCHIVE;
    }
    int32_t stored_uid = (int32_t)wrz_u32(hdr + 4);
    wr_book_format_t fmt = (wr_book_format_t)hdr[8];
    uint16_t key_len = wrz_u16(hdr + 10);
    uint32_t payload_len = wrz_u32(hdr + 12);
    if (stored_uid != uid || (fmt != WR_FORMAT_EPUB && fmt != WR_FORMAT_TXT) ||
        (b->format != WR_FORMAT_UNKNOWN && fmt != b->format) || hdr[9] != (key_len != 0) ||
        key_len >= 256 || payload_len == 0 || payload_len > WR_CHAPTER_ARCHIVE_MAX_CAP) {
        fclose(f);
        return WR_ERR_ARCHIVE;
    }

    uint32_t crc = wr_crc32(0, hdr, WRZ_HEADER_LEN);
    key_out[0] = '\0';
    if (key_len > 0) {
        if (fread(key_out, 1, key_len, f) != key_len) { fclose(f); return WR_ERR_ARCHIVE; }
        key_out[key_len] = '\0';
        crc = wr_crc32(crc, (const uint8_t *)key_out, key_len);
    }

    uint8_t *data = wr_alloc(&c->hal, payload_len);
    if (!data) { fclose(f); return WR_ERR_NOMEM; }
    if (fread(data, 1, payload_len, f) != payload_len) {
        wr_free(&c->hal, data);
        fclose(f);
        return WR_ERR_ARCHIVE;
    }
    crc = wr_crc32(crc, data, payload_len);

    uint8_t tail[5];
    size_t tn = fread(tail, 1, sizeof(tail), f);
    fclose(f);
    if (tn != 4 || wrz_u32(tail) != crc) {
        wr_free(&c->hal, data);
        return WR_ERR_ARCHIVE;
    }

    payload_out->hal = &c->hal;
    payload_out->data = data;
    payload_out->len = payload_len;
    payload_out->cap = payload_len;
    payload_out->max_cap = payload_len;
    payload_out->oom = false;
    *fmt_out = fmt;
    return WR_OK;
}

wr_err_t wr_raw_chapter_save(wr_client_t *c, const wr_book_t *b, const wr_chapter_t *ch) {
    if (!c || !b || !*b->book_id || !ch || ch->chapter_uid < 0) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;
    wr_book_format_t fmt = b->format;
    if (fmt == WR_FORMAT_UNKNOWN && b->format_str[0]) fmt = wr_parse_format(b->format_str);
    if (fmt == WR_FORMAT_UNKNOWN) fmt = WR_FORMAT_EPUB;
    if (fmt != WR_FORMAT_EPUB && fmt != WR_FORMAT_TXT) return WR_ERR_INVALID_ARG;

    wr_book_t book = *b;
    book.format = fmt;
    char *path = wr_alloc(&c->hal, WR_PATH_CAP);
    if (!path) return WR_ERR_NOMEM;
    wr_err_t rc = wr_raw_chapter_path(c, &book, ch->chapter_uid, path, WR_PATH_CAP);
    if (rc != WR_OK) { wr_free(&c->hal, path); return rc; }

    dl_capture_t cap;
    memset(&cap, 0, sizeof(cap));
    wr_buf_init(&cap.raw_body, &c->hal, WR_CHAPTER_ARCHIVE_MAX_CAP);

    /* Try offline=1 first; if the server declines offline entitlement with a
     * non-auth/non-pay error, do not retry unless needed — keep exact error. */
    rc = fetch_chapter_raw(c, &book, ch->chapter_uid, fmt, false, false, true, &cap);
    if (rc != WR_OK) {
        wr_buf_free(&cap.raw_body);
        wr_free(&c->hal, path);
        return rc;
    }

    /* Validate decrypt + unpack before committing to disk. For EPUB, also warm
     * embedded/tar/external chapter images into cache/img while tar URL is fresh. */
    bool saw_text = false;
    if (fmt == WR_FORMAT_EPUB) {
        wr_reader_t probe = {.on_text = wrz_discard_text, .on_image = wrz_discard_image, .ctx = &saw_text};
        wr_download_opts_t opts = {0};
        wr_image_reader_t *ir = wr_images_new(c, &book, ch, &opts, &probe);
        if (!ir) {
            wr_buf_free(&cap.raw_body);
            wr_free(&c->hal, path);
            return WR_ERR_NOMEM;
        }
        rc = unpack_chapter_buffer(c, fmt, cap.encrypt_key, cap.raw_body.data, cap.raw_body.len,
                                   false, NULL, NULL, ir);
        if (rc == WR_OK) {
            (void)wr_images_finish(ir);
        }
        wr_images_free(ir);
    } else {
        rc = unpack_chapter_buffer(c, fmt, cap.encrypt_key, cap.raw_body.data, cap.raw_body.len,
                                   true, wrz_discard_text, &saw_text, NULL);
    }
    if (rc != WR_OK) {
        wr_buf_free(&cap.raw_body);
        wr_free(&c->hal, path);
        return rc;
    }

    uint16_t key_len = (uint16_t)strlen(cap.encrypt_key);
    uint8_t hdr[WRZ_HEADER_LEN];
    memcpy(hdr, "WRZ1", 4);
    wrz_put32(hdr + 4, (uint32_t)ch->chapter_uid);
    hdr[8] = (uint8_t)fmt;
    hdr[9] = key_len > 0 ? 1u : 0u;
    wrz_put16(hdr + 10, key_len);
    wrz_put32(hdr + 12, (uint32_t)cap.raw_body.len);

    uint32_t crc = wr_crc32(0, hdr, WRZ_HEADER_LEN);
    if (key_len > 0) crc = wr_crc32(crc, (const uint8_t *)cap.encrypt_key, key_len);
    crc = wr_crc32(crc, cap.raw_body.data, cap.raw_body.len);
    uint8_t tail[4];
    wrz_put32(tail, crc);

    wr_file_t *wf = wr_alloc(&c->hal, sizeof(*wf));
    if (!wf) {
        wr_buf_free(&cap.raw_body);
        wr_free(&c->hal, path);
        return WR_ERR_NOMEM;
    }
    bool ok = wr_file_begin(wf, path);
    if (ok) {
        ok = fwrite(hdr, 1, WRZ_HEADER_LEN, wf->fp) == WRZ_HEADER_LEN &&
             (key_len == 0 || fwrite(cap.encrypt_key, 1, key_len, wf->fp) == key_len) &&
             fwrite(cap.raw_body.data, 1, cap.raw_body.len, wf->fp) == cap.raw_body.len &&
             fwrite(tail, 1, 4, wf->fp) == 4;
        ok = wr_file_end(wf, ok);
    }
    wr_free(&c->hal, wf);
    wr_buf_free(&cap.raw_body);

    if (ok && book.title[0]) {
        struct stat st;
        if (wr_store_book_meta_path(c, book.book_id, path, WR_PATH_CAP) == WR_OK &&
            stat(path, &st) != 0) {
            (void)wr_store_save_book_meta(c, &book);
        }
    }
    wr_free(&c->hal, path);
    return ok ? WR_OK : WR_ERR_STORAGE;
}

wr_err_t wr_unpack_raw_chapter(wr_client_t *c, const wr_book_t *b, int32_t uid,
                               const wr_reader_t *reader, wr_element_cb cb, bool strip_html_only) {
    if (!c || !b || !*b->book_id || uid < 0 || !reader) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;

    wr_book_format_t fmt = WR_FORMAT_UNKNOWN;
    char key[256];
    wr_buf_t raw;
    memset(&raw, 0, sizeof(raw));
    wr_err_t rc = read_wrz_file(c, b, uid, &fmt, key, &raw);
    if (rc != WR_OK) return rc;

    if (fmt == WR_FORMAT_TXT || strip_html_only) {
        rc = unpack_chapter_buffer(c, fmt, key, raw.data, raw.len, true, reader->on_text, reader->ctx, NULL);
        wr_buf_free(&raw);
        return rc;
    }

    wr_chapter_t ch;
    memset(&ch, 0, sizeof(ch));
    ch.chapter_uid = uid;
    wr_download_opts_t opts = {0};
    wr_image_reader_t *ir = wr_images_new(c, b, &ch, &opts, reader);
    if (!ir) {
        wr_buf_free(&raw);
        return WR_ERR_NOMEM;
    }
    wr_images_set_element_cb(ir, cb);
    rc = unpack_chapter_buffer(c, fmt, key, raw.data, raw.len, false, NULL, NULL, ir);
    if (rc == WR_OK && !wr_images_finish_offline(ir)) rc = WR_ERR_ABORTED;
    wr_images_free(ir);
    wr_buf_free(&raw);
    return rc;
}

wr_err_t wr_raw_chapter_read_text(wr_client_t *c, const wr_book_t *b, int32_t uid,
                                  wr_data_cb on_text, void *ctx) {
    if (!on_text) return WR_ERR_INVALID_ARG;
    wr_reader_t reader = {.on_text = on_text, .on_image = NULL, .ctx = ctx};
    return wr_unpack_raw_chapter(c, b, uid, &reader, NULL, true);
}

wr_err_t wr_raw_chapter_warm_images(wr_client_t *c, const wr_book_t *b,
                                    const wr_chapter_t *ch) {
    if (!c || !b || !*b->book_id || !ch || ch->chapter_uid < 0) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;

    wr_book_format_t fmt = WR_FORMAT_UNKNOWN;
    char key[256];
    wr_buf_t raw;
    memset(&raw, 0, sizeof(raw));
    wr_err_t rc = read_wrz_file(c, b, ch->chapter_uid, &fmt, key, &raw);
    if (rc != WR_OK) return rc;

    if (fmt != WR_FORMAT_EPUB) {
        wr_buf_free(&raw);
        return WR_OK;
    }

    bool saw_text = false;
    wr_reader_t probe = { .on_text = wrz_discard_text, .on_image = wrz_discard_image, .ctx = &saw_text };
    wr_download_opts_t opts = {0};
    wr_image_reader_t *ir = wr_images_new(c, b, ch, &opts, &probe);
    if (!ir) {
        wr_buf_free(&raw);
        return WR_ERR_NOMEM;
    }
    rc = unpack_chapter_buffer(c, fmt, key, raw.data, raw.len, false, NULL, NULL, ir);
    if (rc == WR_OK && !wr_images_finish(ir)) rc = WR_ERR_ABORTED;
    wr_images_free(ir);
    wr_buf_free(&raw);
    return rc;
}
