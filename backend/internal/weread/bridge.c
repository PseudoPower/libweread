#include "bridge.h"
#include "_cgo_export.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <time.h>

/* Keep measurements limited to allocations requested through the C library's HAL. */
typedef union { max_align_t align; size_t size; } prefix;
static void *resize(void *ctx, void *ptr, size_t n) {
    bridge *b = ctx;
    if (n > SIZE_MAX - sizeof(prefix)) return NULL;
    prefix *p = ptr ? (prefix *)ptr - 1 : NULL;
    size_t old = p ? p->size : 0;
    p = realloc(p, sizeof(prefix) + n);
    if (!p) return NULL;
    p->size = n;
    b->live = b->live - old + n;
    if (b->live > b->peak) b->peak = b->live;
    b->allocations++;
    return p + 1;
}
static void *allocate(void *ctx, size_t n) { return resize(ctx, NULL, n); }
static void release(void *ctx, void *ptr) {
    if (!ptr) return;
    prefix *p = (prefix *)ptr - 1;
    ((bridge *)ctx)->live -= p->size;
    free(p);
}

static bool get(void *ctx, const char *key, char *out, size_t n) {
    bridge *b = ctx;
    return b->base.kv_get(b->posix, key, out, n);
}
static bool set(void *ctx, const char *key, const char *value) {
    bridge *b = ctx;
    return b->base.kv_set(b->posix, key, value);
}
static bool del(void *ctx, const char *key) {
    bridge *b = ctx;
    return b->base.kv_del(b->posix, key);
}
static int64_t now(void *ctx) {
    bridge *b = ctx;
    return b->base.now_ms(b->posix);
}
static void random_bytes(void *ctx, uint8_t *out, size_t n) {
    bridge *b = ctx;
    b->base.random_bytes(b->posix, out, n);
}

typedef struct {
    wr_http_on_header_cb header;
    wr_http_on_body_cb body;
    void *ctx;
    size_t bytes;
    char redirect[1024];
} capture;
static void header_cb(const char *key, const char *value, void *ctx) {
    capture *c = ctx;
    if (!strcasecmp(key, "Location") && strlen(value) < sizeof(c->redirect)) strcpy(c->redirect, value);
    if (c->header) c->header(key, value, c->ctx);
}
static bool body_cb(const uint8_t *data, size_t n, void *ctx) {
    capture *c = ctx;
    c->bytes += n;
    return !c->body || c->body(data, n, c->ctx);
}

static int64_t micros(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
static wr_err_t request(void *ctx, const wr_http_req_t *req, wr_http_on_header_cb header,
                        wr_http_on_body_cb body, void *user, wr_http_resp_t *resp) {
    bridge *b = ctx;
    capture c = {.header=header, .body=body, .ctx=user};
    int64_t start = micros();
    wr_err_t rc;
    if (b->network_off) {
        resp->status_code = 0;
        return WR_ERR_HTTP;
    }
    if (b->mock) {
        buffer reply = {0};
        resp->status_code = goMock(b->handle, (char *)req->url, (char *)req->body, req->body_len, &reply);
        rc = WR_OK;
        for (size_t pos = 0; pos < reply.len;) {
            size_t n = reply.len - pos;
            if (n > 4096) n = 4096;
            if (!body_cb((uint8_t *)reply.data + pos, n, &c)) {
                rc = WR_ERR_ABORTED;
                break;
            }
            pos += n;
        }
        free(reply.data);
    } else {
        rc = b->base.http_request(b->posix, req, header_cb, body_cb, &c, resp);
    }
    goTrace(b->handle, req->no_redirect ? "/resource" : (char *)req->url, c.redirect, req->method, resp->status_code, rc, c.bytes, micros() - start);
    return rc;
}

bridge *bridge_open(const char *path, uintptr_t handle, bool mock) {
    bridge *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->handle = handle;
    b->mock = mock;
    b->posix = wr_hal_posix_create(path, false);
    if (!b->posix) { free(b); return NULL; }
    wr_hal_posix_fill(b->posix, &b->base);
    wr_hal_t hal = {
        .ctx = b, .http_request = request, .now_ms = now, .random_bytes = random_bytes,
        .malloc_fn = allocate, .free_fn = release, .realloc_fn = resize
    };
    if (!mock) { hal.kv_get = get; hal.kv_set = set; hal.kv_del = del; }
    b->client = wr_client_create(&hal, NULL);
    if (!b->client) { bridge_close(b); return NULL; }
    return b;
}

void bridge_close(bridge *b) {
    wr_qr_session_free(b->client, &b->qr);
    wr_client_destroy(b->client);
    wr_hal_posix_destroy(b->posix);
    free(b);
}

wr_err_t bridge_demo_session(bridge *b) {
    if (!b->mock) return WR_ERR_INVALID_ARG;
    wr_session_t s = {.vid="sample", .access_token="offline", .user_name="离线演示"};
    return wr_client_set_session(b->client, &s);
}

wr_err_t bridge_poll(bridge *b, wr_qr_status_t *status) {
    return wr_auth_poll_qr(b->client, &b->qr, status, b->code, sizeof(b->code));
}

wr_err_t bridge_login(bridge *b) {
    wr_err_t rc = wr_auth_login(b->client, b->code);
    memset(b->code, 0, sizeof(b->code));
    return rc;
}

static bool on_book(const wr_book_t *item, void *ctx) {
    goBook(((bridge *)ctx)->handle, (wr_book_t *)item);
    return true;
}
static bool on_chapter(const wr_chapter_t *item, void *ctx) {
    goChapter(((bridge *)ctx)->handle, (wr_chapter_t *)item);
    return true;
}

typedef struct { wr_shelf_id_t *items; size_t count, cap; } ids;
static bool on_id(const wr_shelf_id_t *item, void *ctx) {
    if (item->type != 0) return true;
    ids *v = ctx;
    if (v->count == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 64;
        void *p = realloc(v->items, cap * sizeof(*v->items));
        if (!p) return false;
        v->items = p;
        v->cap = cap;
    }
    v->items[v->count++] = *item;
    return true;
}

wr_err_t bridge_shelf(bridge *b, bool full, int64_t *key) {
    if (full) return wr_shelf_sync_full(b->client, 0, on_book, b, key);
    ids v = {0};
    wr_err_t rc = wr_shelf_sync_ids(b->client, 0, on_id, &v, key, NULL);
    if (rc == WR_ERR_ABORTED) rc = WR_ERR_NOMEM;
    for (size_t i = 0; rc == WR_OK && i < v.count;) {
        const char *batch[30];
        size_t n = 0;
        while (n < 30 && i < v.count) batch[n++] = v.items[i++].book_id;
        rc = wr_shelf_fetch_books(b->client, batch, n, on_book, b);
    }
    free(v.items);
    return rc;
}

wr_err_t bridge_catalog(bridge *b, const char *id, int64_t *key) {
    return wr_book_get_chapters(b->client, id, 0, on_chapter, b, key);
}

/* The cleaner can emit single UTF-8 bytes. Accumulate them on the C side. */
static bool append(const uint8_t *data, size_t n, void *ctx) {
    buffer *buf = ctx;
    if (n > 16 * 1024 * 1024 - buf->len) return false;
    if (buf->len + n > buf->cap) {
        size_t cap = buf->cap ? buf->cap : 4096;
        while (cap < buf->len + n) cap *= 2;
        char *p = realloc(buf->data, cap);
        if (!p) return false;
        buf->data = p;
        buf->cap = cap;
    }
    if (n) memcpy(buf->data + buf->len, data, n);
    buf->len += n;
    return true;
}

typedef struct {
    bridge *b;
    buffer *raw, *text;
} reading;

static bool on_raw(const uint8_t *data, size_t n, void *ctx) {
    return append(data, n, ((reading *)ctx)->raw);
}
static bool on_text(const uint8_t *data, size_t n, void *ctx) {
    return append(data, n, ((reading *)ctx)->text);
}
static bool on_image(const wr_image_ref_t *image, void *ctx) {
    goImage(((reading *)ctx)->b->handle, (wr_image_ref_t *)image);
    return true;
}

static bool on_element(const wr_element_t *element, void *ctx) {
    return goElement(((reading *)ctx)->b->handle, (wr_element_t *)element);
}

wr_err_t bridge_read(bridge *b, const char *id, int version, bool txt, int uid,
                     bool preview, bool meta, int source, const char *tar, buffer *raw, buffer *text) {
    wr_book_t book = {.version = version, .format = txt ? WR_FORMAT_TXT : WR_FORMAT_EPUB};
    wr_chapter_t chapter = {.chapter_uid = uid};
    if (strlen(id) >= sizeof(book.book_id) || strlen(tar) >= sizeof(chapter.tar)) return WR_ERR_INVALID_ARG;
    strcpy(book.book_id, id);
    strcpy(chapter.tar, tar);
    wr_download_opts_t opts = {.preview_only = preview, .include_epub_meta_chapter = meta};
    reading r = {b, raw, text};
    wr_reader_t reader = {on_raw, on_text, on_image, &r};
    if (source == WR_IMAGE_OFFLINE) return wr_offline_read_chapter(b->client, &book, uid, &reader, on_element);
    if (source == WR_IMAGE_EPUB) return wr_epub_read_chapter(b->client, &book, uid, &reader, on_element);
    wr_err_t rc = txt ? wr_book_download_chapter(b->client, &book, uid, &opts, append, raw)
                      : wr_book_read_elements(b->client, &book, &chapter, &opts, &reader, on_element);
    return rc == WR_ERR_ABORTED ? WR_ERR_NOMEM : rc;
}

wr_err_t bridge_image(bridge *b, const char *key, buffer *out) {
    return wr_image_read(b->client, key, append, out);
}

wr_err_t bridge_cover(bridge *b, const char *id, int version, const char *url, buffer *out) {
    wr_book_t book = {.version = version};
    if (strlen(id) >= sizeof(book.book_id) || strlen(url) >= sizeof(book.cover)) return WR_ERR_INVALID_ARG;
    strcpy(book.book_id, id);
    strcpy(book.cover, url);
    char key[WR_IMAGE_KEY_LEN];
    wr_err_t rc = wr_book_cover(b->client, &book, key);
    return rc == WR_OK ? bridge_image(b, key, out) : rc;
}

wr_err_t bridge_local_bytes(bridge *b, const wr_book_t *book, int uid, const char *image, buffer *out) {
    if (uid >= 0) return wr_offline_read_image(b->client, book, uid, image, append, out);
    if (!image) return wr_epub_read_index(b->client, book, append, out);
    return wr_epub_read_image(b->client, book, image, append, out);
}
