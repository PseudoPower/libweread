#include "zip.h"

wr_err_t wr_epub_read_index(wr_client_t *c, const wr_book_t *book, wr_data_cb cb, void *ctx) {
    return ep_stream(c, book, -1, "META-INF/weread.json", cb, ctx);
}

static wr_err_t read_image(wr_client_t *c, const wr_book_t *book, int32_t file, const char *key,
                            wr_data_cb cb, void *ctx) {
    if (!key || !*key || strlen(key) >= WR_IMAGE_KEY_LEN ||
        strspn(key, "abcdefghijklmnopqrstuvwxyz0123456789.-") != strlen(key) ||
        (!wr_ends_with_ci(key, ".jpg") && !wr_ends_with_ci(key, ".png")))
        return WR_ERR_INVALID_ARG;
    char name[EP_NAME];
    snprintf(name, sizeof(name), "OEBPS/images/%s", key);
    return ep_stream(c, book, file, name, cb, ctx);
}

wr_err_t wr_epub_read_image(wr_client_t *c, const wr_book_t *book, const char *key,
                            wr_data_cb cb, void *ctx) {
    return read_image(c, book, -1, key, cb, ctx);
}

wr_err_t wr_offline_read_image(wr_client_t *c, const wr_book_t *book, int32_t uid,
                               const char *key, wr_data_cb cb, void *ctx) {
    if (uid < 0) return WR_ERR_INVALID_ARG;
    return read_image(c, book, uid, key, cb, ctx);
}

static bool feed(const uint8_t *data, size_t len, void *ctx) {
    return wr_images_document(ctx, "chapter.xhtml", data, len);
}

static wr_err_t read_chapter(wr_client_t *c, const wr_book_t *book, int32_t uid, bool offline,
                              const wr_reader_t *reader, wr_element_cb cb) {
    if (!c || !book || uid < 0 || !reader || !reader->on_image || !cb) return WR_ERR_INVALID_ARG;
    wr_clear_last_error(c);
    wr_chapter_t ch = {.chapter_uid = uid};
    wr_image_reader_t *r = wr_images_new(c, book, &ch, NULL, reader);
    if (!r) return WR_ERR_NOMEM;
    wr_images_set_element_cb(r, cb);
    char name[EP_NAME];
    snprintf(name, sizeof(name), "OEBPS/c%ld.xhtml", (long)uid);
    wr_err_t rc = ep_stream(c, book, offline ? uid : -1, name, feed, r);
    wr_image_source_t source = offline ? WR_IMAGE_OFFLINE : WR_IMAGE_EPUB;
    if (rc == WR_OK && (!wr_images_document(r, "chapter.xhtml", NULL, 0) || !wr_images_local(r, source)))
        rc = WR_ERR_ABORTED;
    wr_images_free(r);
    return rc;
}

wr_err_t wr_epub_read_chapter(wr_client_t *c, const wr_book_t *book, int32_t uid,
                              const wr_reader_t *reader, wr_element_cb cb) {
    return read_chapter(c, book, uid, false, reader, cb);
}

wr_err_t wr_offline_read_chapter(wr_client_t *c, const wr_book_t *book, int32_t uid,
                                 const wr_reader_t *reader, wr_element_cb cb) {
    return read_chapter(c, book, uid, true, reader, cb);
}

/* Our index contains one JSON object per chapter line. The book header and
 * closing bracket are on separate lines. A title can expand 6x when escaped. */
typedef struct {
    wr_chapter_cb cb;
    void *ctx;
    char line[3072];
    size_t len, rows;
    bool header, bad;
    wr_chapter_t chapter;
} index_reader_t;

static bool chapter_row(index_reader_t *r) {
    if (!r->header) {
        r->header = true;
        return r->len >= 13 && !memcmp(r->line, "{\"schema\":1,", 12);
    }
    if (r->len && r->line[r->len - 1] == ',') r->len--;
    wr_json_val_t root, v;
    wr_chapter_t *ch = &r->chapter;
    if (!wr_json_parse_root(r->line, r->len, &root) ||
        !wr_json_obj_get(&root, "uid", &v) || !wr_json_get_i32(&v, &ch->chapter_uid) ||
        !wr_json_obj_get(&root, "index", &v) || !wr_json_get_i32(&v, &ch->chapter_idx) ||
        !wr_json_obj_get(&root, "level", &v) || !wr_json_get_i32(&v, &ch->level) ||
        !wr_json_obj_get(&root, "wordCount", &v) || !wr_json_get_i32(&v, &ch->word_count) ||
        !wr_json_obj_get(&root, "title", &v) || !wr_json_get_str(&v, ch->title, sizeof(ch->title)))
        return false;
    r->rows++;
    return true;
}

static bool index_chunk(const uint8_t *p, size_t n, void *ctx) {
    index_reader_t *r = ctx;
    while (n--) {
        if (*p == '\n') {
            if (!chapter_row(r)) { r->bad = true; return false; }
            if (r->rows && !r->cb(&r->chapter, r->ctx)) return false;
            r->len = 0;
        } else {
            if (r->len == sizeof(r->line)) { r->bad = true; return false; }
            r->line[r->len++] = (char)*p;
        }
        p++;
    }
    return true;
}

wr_err_t wr_epub_catalog(wr_client_t *c, const wr_book_t *book, wr_chapter_cb cb, void *ctx) {
    if (!c || !cb) return WR_ERR_INVALID_ARG;
    index_reader_t *r = wr_alloc(&c->hal, sizeof(*r));
    if (!r) return WR_ERR_NOMEM;
    memset(r, 0, sizeof(*r));
    r->cb = cb;
    r->ctx = ctx;
    wr_err_t rc = wr_epub_read_index(c, book, index_chunk, r);
    if (r->bad || (rc == WR_OK && (!r->rows || r->len != 2 || memcmp(r->line, "]}", 2))))
        rc = WR_ERR_ARCHIVE;
    wr_free(&c->hal, r);
    return rc;
}
