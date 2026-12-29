#include "wr_internal.h"

#define IMAGE_LIMIT (8u * 1024u * 1024u)
#define TAR_LIMIT (32u * 1024u * 1024u)
#define MAX_REFS 256
#define MAX_URL 768
#define IO_CHUNK 4096

/* Never use an archive name or a URL as a file name. The only public image
 * identifier is a cache key, scoped to the signed-in account on disk. */
typedef struct image_ref {
    struct image_ref *next;
    wr_image_ref_t info;
    char *src;
    char strings[];
} image_ref_t;

typedef struct transfer transfer_t;

struct wr_image_reader {
    wr_client_t *client;
    const wr_chapter_t *chapter;
    const wr_reader_t *reader;
    image_ref_t *first, *last;
    size_t count;
    wr_elements_t elements;
    char scope[WR_IMAGE_KEY_LEN];
    char written[MAX_REFS][WR_IMAGE_KEY_LEN];
    size_t nwritten;
    const char *document;
    wr_xhtml_cleaner_t cleaner;
    transfer_t *embedded;
    uint8_t prefix[8];
    size_t prefix_len;
    bool started;
};

static bool allowed_url(const char *url) {
    static const char *const prefixes[] = {
        "https://wrco-40036.sh.gfp.tencent-cloud.com/",
        "https://res.weread.qq.com/", "https://cdn.weread.qq.com/",
        "https://oss.weread.qq.com/", "https://download.weread.qq.com/",
        "https://wfqqreader-1252317822.image.myqcloud.com/",
        "https://wfqqreader-1252317822.picsh.myqcloud.com/",
        "https://weread-1258476243.file.myqcloud.com/",
        "https://bookcover.yuewen.com/", "https://mmbiz.qpic.cn/", "https://static.reader.qq.com/"
    };
    for (const unsigned char *p = (const unsigned char *)url; *p; p++) {
        if (*p <= 32 || *p == 127 || *p == '\\') return false;
    }
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++)
        if (!strncmp(url, prefixes[i], strlen(prefixes[i]))) return true;
    return false;
}

static bool image_bytes(const uint8_t *head, const uint8_t *tail, size_t n) {
    static const uint8_t png[] = {137,80,78,71,13,10,26,10};
    static const uint8_t end[] = {73,69,78,68,174,66,96,130};
    if (n < 16 || n > IMAGE_LIMIT) return false;
    return (head[0] == 255 && head[1] == 216 && head[2] == 255 &&
            tail[6] == 255 && tail[7] == 217) ||
           (n >= 45 && !memcmp(head, png, 8) && !memcmp(tail, end, 8));
}

static bool valid_file(FILE *fp) {
    uint8_t head[8], tail[8];
    if (fseek(fp, 0, SEEK_END)) return false;
    long n = ftell(fp);
    return n >= 16 && n <= (long)IMAGE_LIMIT && !fseek(fp, 0, SEEK_SET) &&
           fread(head, 1, 8, fp) == 8 && !fseek(fp, n - 8, SEEK_SET) &&
           fread(tail, 1, 8, fp) == 8 && image_bytes(head, tail, (size_t)n) &&
           !fseek(fp, 0, SEEK_SET);
}

static bool cached_ext(wr_client_t *c, const char *key, const char *ext) {
    char path[WR_PATH_CAP];
    if (!wr_cache_path(c, key, ext, path)) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    bool ok = valid_file(fp);
    fclose(fp);
    return ok;
}

static bool cached(wr_client_t *c, const char *key) {
    return cached_ext(c, key, "img");
}

wr_err_t wr_image_read(wr_client_t *c, const char *key, wr_data_cb cb, void *ctx) {
    if (!c || !key || !cb) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;
    char path[WR_PATH_CAP];
    if (!wr_cache_path(c, key, "img", path)) return WR_ERR_INVALID_ARG;
    FILE *fp = fopen(path, "rb");
    if (!fp && wr_cache_path(c, key, "cover", path)) fp = fopen(path, "rb");
    if (!fp) return WR_ERR_STORAGE;
    wr_err_t rc = WR_ERR_ARCHIVE;
    if (valid_file(fp)) {
        uint8_t *buf = wr_alloc(&c->hal, IO_CHUNK);
        rc = buf ? WR_OK : WR_ERR_NOMEM;
        size_t n;
        while (buf && (n = fread(buf, 1, IO_CHUNK, fp)) > 0) {
            if (!cb(buf, n, ctx)) { rc = WR_ERR_ABORTED; break; }
        }
        if (ferror(fp)) rc = WR_ERR_STORAGE;
        wr_free(&c->hal, buf);
    }
    fclose(fp);
    return rc;
}

struct transfer {
    wr_file_t output;
    size_t size, limit;
    uint8_t head[8], tail[8];
    bool failed;
    char redirect[1024];
};

static bool write_data(const uint8_t *data, size_t n, void *ctx) {
    transfer_t *t = ctx;
    if (t->failed || n > t->limit - t->size || (n && fwrite(data, 1, n, t->output.fp) != n)) {
        t->failed = true;
        return false;
    }
    if (!n) return true;
    if (t->size < 8) {
        size_t left = 8 - t->size;
        memcpy(t->head + t->size, data, n < left ? n : left);
    }
    if (n >= 8) memcpy(t->tail, data + (n - 8), 8);
    else {
        memmove(t->tail, t->tail + n, 8 - n);
        memcpy(t->tail + 8 - n, data, n);
    }
    t->size += n;
    return true;
}

static transfer_t *begin(wr_client_t *c, const char *key, const char *ext) {
    bool tar = strcmp(ext, "tar") == 0;
    char path[WR_PATH_CAP];
    if (!wr_cache_path(c, key, ext, path)) return NULL;
    transfer_t *t = wr_alloc(&c->hal, sizeof(*t));
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    if (!wr_file_begin(&t->output, path)) {
        wr_free(&c->hal, t);
        return NULL;
    }
    t->limit = tar ? TAR_LIMIT : IMAGE_LIMIT;
    return t;
}

static bool finish(wr_client_t *c, transfer_t *t, bool ok) {
    ok = ok && !t->failed && (t->limit == TAR_LIMIT ? t->size >= 512 :
                              image_bytes(t->head, t->tail, t->size));
    bool saved = wr_file_end(&t->output, ok);
    wr_free(&c->hal, t);
    return saved;
}

static void resource_header(const char *name, const char *value, void *ctx) {
    transfer_t *t = ctx;
    if (!wr_strcasecmp(name, "Location") && strlen(value) < sizeof(t->redirect))
        strcpy(t->redirect, value);
}

static wr_err_t fetch(wr_client_t *c, const char *url, const char *key, const char *ext) {
    bool tar = strcmp(ext, "tar") == 0;
    char target[1024];
    if (strlen(url) >= sizeof(target)) return WR_ERR_INVALID_ARG;
    strcpy(target, url);
    for (int hop = 0; hop <= 2; hop++) {
        if (!allowed_url(target)) return WR_ERR_INVALID_ARG;
        transfer_t *t = begin(c, key, ext);
        if (!t) return WR_ERR_STORAGE;
        wr_http_resp_t resp = {0};
        wr_err_t rc = wr_http_get_resource(c, target, tar && hop == 0,
                                            resource_header, write_data, t, &resp);
        int status = resp.status_code;
        bool redirect = (status == 301 || status == 302 || status == 303 || status == 307 ||
                         status == 308) && t->redirect[0];
        if (redirect) strcpy(target, t->redirect);
        bool ok = finish(c, t, rc == WR_OK && status == 200);
        if (rc != WR_OK) return rc;
        if (redirect) continue;
        if (status != 200) return WR_ERR_HTTP;
        return ok ? WR_OK : WR_ERR_ARCHIVE;
    }
    return WR_ERR_HTTP;
}

bool wr_book_cover_key(const wr_book_t *book, char key[WR_IMAGE_KEY_LEN]) {
    if (!book || !key || !book->cover[0]) return false;
    char id[512];
    snprintf(id, sizeof(id), "cover|%s|%ld|%s", book->book_id, (long)book->version, book->cover);
    wr_cache_key(id, key);
    return true;
}

wr_err_t wr_book_cover(wr_client_t *c, const wr_book_t *book, char key[WR_IMAGE_KEY_LEN]) {
    if (!c || !book || !key || !book->cover[0]) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;
    wr_clear_last_error(c);
    if (!wr_book_cover_key(book, key)) return WR_ERR_INVALID_ARG;
    if (cached_ext(c, key, "cover")) return WR_OK;
    /* HttpsPicture.replaceCover in the Java client migrates the legacy CDN. */
    const char *legacy = "http://wfqqreader.3g.qq.com/";
    if (!strncmp(book->cover, legacy, strlen(legacy))) {
        char url[WR_MAX_COVER_URL_LEN + 16];
        snprintf(url, sizeof(url), "https://static.reader.qq.com/%s", book->cover + strlen(legacy));
        return fetch(c, url, key, "cover");
    }
    return fetch(c, book->cover, key, "cover");
}

wr_image_reader_t *wr_images_new(wr_client_t *c, const wr_book_t *book, const wr_chapter_t *chapter,
                                 const wr_download_opts_t *opts, const wr_reader_t *reader) {
    wr_image_reader_t *r = wr_alloc(&c->hal, sizeof(*r));
    if (!r) return NULL;
    memset(r, 0, sizeof(*r));
    r->client = c;
    r->chapter = chapter;
    r->reader = reader;
    r->elements.images = r;
    r->elements.ctx = reader->ctx;
    char id[256];
    snprintf(id, sizeof(id), "img|%s|%ld|%ld|%d|%d", book->book_id, (long)book->version,
             (long)chapter->chapter_uid, opts && opts->preview_only, opts && opts->include_epub_meta_chapter);
    wr_cache_key(id, r->scope);
    return r;
}

void wr_images_free(wr_image_reader_t *r) {
    if (r->embedded) finish(r->client, r->embedded, false);
    while (r->first) {
        image_ref_t *next = r->first->next;
        wr_free(&r->client->hal, r->first);
        r->first = next;
    }
    wr_free(&r->client->hal, r);
}

static void image_key(wr_image_reader_t *r, const char *src, char *out) {
    char id[WR_IMAGE_KEY_LEN * 2];
    memcpy(id, r->scope, WR_IMAGE_KEY_LEN - 1);
    wr_cache_key(src, id + WR_IMAGE_KEY_LEN - 1);
    wr_cache_key(id, out);
}

/* Resolve ../ against the XHTML entry, never against the host filesystem. */
static bool resolve(const char *doc, const char *src, char *out) {
    if (!src[0] || strchr(src, '\\') || src[0] == '/' || strlen(src) >= MAX_URL) return false;
    if (strchr(src, ':')) {
        if (!allowed_url(src)) return false;
        strcpy(out, src);
        return true;
    }
    size_t used = 0;
    const char *slash = strrchr(doc, '/');
    if (slash) {
        used = (size_t)(slash - doc) + 1;
        if (used >= MAX_URL) return false;
        memcpy(out, doc, used);
    }
    while (*src) {
        size_t n = strcspn(src, "/?#");
        if (n == 2 && !memcmp(src, "..", 2)) {
            if (!used) return false;
            used--;
            while (used && out[used - 1] != '/') used--;
        } else if (n && !(n == 1 && *src == '.')) {
            if (used + n + 1 >= MAX_URL) return false;
            memcpy(out + used, src, n);
            used += n;
            if (src[n] == '/') out[used++] = '/';
        }
        if (src[n] != '/') break;
        src += n + 1;
    }
    out[used] = 0;
    return used && out[used - 1] != '/';
}

/* Keep just the signature until we know this ZIP entry is an image.
 * The archive parser sends a NULL chunk at each successful entry boundary. */
void wr_images_embedded(wr_image_reader_t *r, const char *path, const uint8_t *data, size_t n) {
    if (!data) {
        if (r->embedded && finish(r->client, r->embedded, true)) r->nwritten++;
        r->embedded = NULL;
        r->prefix_len = 0;
        return;
    }
    if (r->nwritten >= MAX_REFS) return;
    if (r->prefix_len < 8) {
        size_t take = 8 - r->prefix_len;
        if (take > n) take = n;
        memcpy(r->prefix + r->prefix_len, data, take);
        r->prefix_len += take;
        data += take;
        n -= take;
        if (r->prefix_len < 8 || (memcmp(r->prefix, "\xff\xd8\xff", 3) &&
                                  memcmp(r->prefix, "\x89PNG\r\n\x1a\n", 8))) return;
        char name[MAX_URL];
        if (!resolve("", path, name) || strchr(name, ':')) return;
        char *key = r->written[r->nwritten];
        image_key(r, name, key);
        if (cached(r->client, key)) return;
        r->embedded = begin(r->client, key, "img");
        if (r->embedded) write_data(r->prefix, 8, r->embedded);
    }
    if (r->embedded && n) write_data(data, n, r->embedded);
}

static bool text_cb(const uint8_t *data, size_t n, void *ctx) {
    wr_image_reader_t *r = ctx;
    if (!wr_elements_text(&r->elements, data, n)) return false;
    return !r->reader->on_text || r->reader->on_text(data, n, r->reader->ctx);
}

static bool document_data(wr_image_reader_t *r, const uint8_t *data, size_t n) {
    if (!n) return true;
    if (r->reader->on_raw && !r->reader->on_raw(data, n, r->reader->ctx)) return false;
    return wr_xhtml_cleaner_feed(&r->cleaner, data, n);
}

bool wr_images_document(wr_image_reader_t *r, const char *path, const uint8_t *data, size_t n) {
    if (!r->started && data) {
        if (r->elements.offset && !text_cb((const uint8_t *)"\n\n", 2, r)) return false;
        r->started = true;
        r->document = path;
        r->elements.nattrs = 0;
        r->elements.overflow = false;
        wr_xhtml_cleaner_init(&r->cleaner, text_cb, r);
        r->cleaner.elements = &r->elements;
    }
    if (!r->started) return true;
    if (r->prefix_len < 3) {
        size_t take = 3 - r->prefix_len;
        if (take > n) take = n;
        if (take) {
            memcpy(r->prefix + r->prefix_len, data, take);
            r->prefix_len += take;
            data += take;
            n -= take;
        }
        if (data && r->prefix_len < 3) return true;
        if ((r->prefix_len < 3 || memcmp(r->prefix, "\xef\xbb\xbf", 3)) &&
            !document_data(r, r->prefix, r->prefix_len)) return false;
    }
    if (data) return document_data(r, data, n);
    r->started = false;
    r->prefix_len = 0;
    return wr_xhtml_cleaner_finish(&r->cleaner) && wr_elements_boundary(&r->elements, "body", true);
}

void wr_images_set_element_cb(wr_image_reader_t *r, wr_element_cb on_element) {
    r->elements.cb = on_element;
}

bool wr_images_register(wr_image_reader_t *r, const char *src, const char *alt,
                        size_t offset, size_t *index) {
    if (r->count >= MAX_REFS) return false;
    *index = r->count;
    char resolved[MAX_URL];
    if (!resolve(r->document, src, resolved)) resolved[0] = 0;
    size_t n = strlen(resolved) + 1;
    image_ref_t *ref = wr_alloc(&r->client->hal, sizeof(*ref) + n + (alt ? strlen(alt) : 0) + 1);
    if (!ref) return false;
    memset(ref, 0, sizeof(*ref));
    ref->src = ref->strings;
    strcpy(ref->src, resolved);
    strcpy(ref->strings + n, alt ? alt : "");
    ref->info.alt = ref->strings + n;
    ref->info.text_offset = offset;
    if (*resolved) image_key(r, resolved, ref->info.key);
    if (r->last) r->last->next = ref;
    else r->first = ref;
    r->last = ref;
    r->count++;
    return true;
}

/* A chapter TAR contains files referenced as /wrepub/<basename>. Never
 * extract links, directories or arbitrary paths onto the SD card. */
static bool octal(const uint8_t *s, size_t n, size_t *out) {
    size_t v = 0;
    bool digit = false;
    for (size_t i = 0; i < n; i++) {
        if (!s[i] || s[i] == ' ') continue;
        if (s[i] < '0' || s[i] > '7' || v > TAR_LIMIT / 8) return false;
        v = v * 8 + s[i] - '0';
        digit = true;
    }
    *out = v;
    return digit;
}

static bool tar_name_matches(const char *src, const char *name) {
    const char *prefix = "https://res.weread.qq.com/wrepub/";
    if (strchr(src, ':')) {
        if (strncmp(src, prefix, strlen(prefix))) return false;
        src += strlen(prefix);
    } else {
        const char *slash = strrchr(src, '/');
        if (slash) src = slash + 1;
    }
    size_t n = strcspn(src, "?#");
    return n && n == strlen(name) && !memcmp(name, src, n);
}

static void unpack_images(wr_image_reader_t *r, FILE *fp, uint8_t *buf) {
    if (fseek(fp, 0, SEEK_END)) return;
    long length = ftell(fp);
    if (length < 512 || length > (long)TAR_LIMIT || length % 512) return;
    size_t pos = 0;
    for (size_t i = 0; i < 2048 && pos + 512 <= (size_t)length; ++i) {
        if (fseek(fp, (long)pos, SEEK_SET) || fread(buf, 1, 512, fp) != 512 || !buf[0]) return;
        size_t checksum, size, sum = 0;
        if (!octal(buf + 148, 8, &checksum) || !octal(buf + 124, 12, &size)) return;
        for (size_t k = 0; k < 512; k++) sum += (k >= 148 && k < 156) ? 32 : buf[k];
        pos += 512;
        if (sum != checksum || size > (size_t)length - pos) return;
        size_t start = pos;
        pos += (size + 511) & ~(size_t)511;
        if ((buf[156] && buf[156] != '0') || size > IMAGE_LIMIT || size < 16) continue;
        char path[101];
        memcpy(path, buf, 100);
        path[100] = 0;
        if (*path == '/' || strchr(path, '\\') || strstr(path, "../")) continue;
        const char *name = strrchr(path, '/');
        name = name ? name + 1 : path;
        for (image_ref_t *ref = r->first; ref; ref = ref->next) {
            if (ref->info.source || !tar_name_matches(ref->src, name)) continue;
            if (cached(r->client, ref->info.key)) {
                ref->info.source = WR_IMAGE_CACHE;
                continue;
            }
            if (fseek(fp, (long)start, SEEK_SET)) return;
            transfer_t *t = begin(r->client, ref->info.key, "img");
            if (!t) return;
            size_t remaining = size;
            while (remaining) {
                size_t n = remaining > IO_CHUNK ? IO_CHUNK : remaining;
                if (fread(buf, 1, n, fp) != n || !write_data(buf, n, t)) break;
                remaining -= n;
            }
            if (finish(r->client, t, remaining == 0)) ref->info.source = WR_IMAGE_TAR;
        }
    }
}

static void load_tar(wr_image_reader_t *r) {
    wr_client_t *c = r->client;
    char path[WR_PATH_CAP];
    if (!wr_cache_path(c, r->scope, "tar", path) ||
        fetch(c, r->chapter->tar, r->scope, "tar") != WR_OK) return;
    FILE *fp = fopen(path, "rb");
    if (fp) {
        uint8_t *buf = wr_alloc(&c->hal, IO_CHUNK);
        if (buf) unpack_images(r, fp, buf);
        wr_free(&c->hal, buf);
        fclose(fp);
    }
    remove(path);
}

bool wr_images_finish(wr_image_reader_t *r) {
    bool missing = false;
    for (image_ref_t *ref = r->first; ref; ref = ref->next) {
        if (!*ref->src) continue;
        if (!cached(r->client, ref->info.key)) {
            missing = true;
            continue;
        }
        ref->info.source = WR_IMAGE_CACHE;
        for (size_t i = 0; i < r->nwritten; i++) {
            if (!strcmp(ref->info.key, r->written[i])) ref->info.source = WR_IMAGE_EMBEDDED;
        }
    }
    if (missing && r->chapter->tar[0]) load_tar(r);
    size_t requests = 0;
    for (image_ref_t *ref = r->first; ref; ref = ref->next) {
        if (!ref->info.source && allowed_url(ref->src)) {
            if (cached(r->client, ref->info.key)) ref->info.source = WR_IMAGE_CACHE;
            else if (requests++ < 8 && fetch(r->client, ref->src, ref->info.key, "img") == WR_OK)
                ref->info.source = WR_IMAGE_REMOTE;
        }
        if (!ref->info.source) ref->info.key[0] = 0;
        if (r->reader->on_image && !r->reader->on_image(&ref->info, r->reader->ctx)) return false;
    }
    return true;
}

/* Offline image resolution: only uses embedded images or already-cached .img files,
 * never sends any network requests. */
bool wr_images_finish_offline(wr_image_reader_t *r) {
    for (image_ref_t *ref = r->first; ref; ref = ref->next) {
        if (!*ref->src) {
            ref->info.key[0] = 0;
        } else if (cached(r->client, ref->info.key)) {
            ref->info.source = WR_IMAGE_CACHE;
            for (size_t i = 0; i < r->nwritten; i++) {
                if (!strcmp(ref->info.key, r->written[i])) ref->info.source = WR_IMAGE_EMBEDDED;
            }
        } else {
            ref->info.source = WR_IMAGE_MISSING;
            ref->info.key[0] = 0;
        }
        if (r->reader->on_image && !r->reader->on_image(&ref->info, r->reader->ctx)) return false;
    }
    return true;
}

bool wr_images_complete(wr_image_reader_t *r) {
    return !r->elements.lost_resource;
}

/* Local reads never resolve an external URL or access the loose image cache. */
bool wr_image_probe_size(const uint8_t *data, size_t len, int *width, int *height) {
    if (width) *width = 0;
    if (height) *height = 0;
    if (!data || len < 16 || !width || !height) return false;
    static const uint8_t png[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (len >= 24 && !memcmp(data, png, 8) && !memcmp(data + 12, "IHDR", 4)) {
        uint32_t w = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16) |
                     ((uint32_t)data[18] << 8) | (uint32_t)data[19];
        uint32_t h = ((uint32_t)data[20] << 24) | ((uint32_t)data[21] << 16) |
                     ((uint32_t)data[22] << 8) | (uint32_t)data[23];
        if (w > 0 && h > 0 && w <= 16384 && h <= 16384) {
            *width = (int)w;
            *height = (int)h;
            return true;
        }
        return false;
    }
    if (data[0] == 0xff && data[1] == 0xd8) {
        size_t pos = 2;
        while (pos + 4 <= len) {
            while (pos < len && data[pos] != 0xff) pos++;
            while (pos < len && data[pos] == 0xff) pos++;
            if (pos >= len) break;
            uint8_t marker = data[pos++];
            if (marker == 0xd9 || marker == 0xda) break;
            if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) continue;
            if (pos + 2 > len) break;
            uint16_t seg = (uint16_t)(((uint16_t)data[pos] << 8) | data[pos + 1]);
            if (seg < 2 || pos + seg > len) break;
            bool sof = (marker >= 0xc0 && marker <= 0xc3) || (marker >= 0xc5 && marker <= 0xc7) ||
                       (marker >= 0xc9 && marker <= 0xcb) || (marker >= 0xcd && marker <= 0xcf);
            if (sof && seg >= 7) {
                int h = ((int)data[pos + 3] << 8) | data[pos + 4];
                int w = ((int)data[pos + 5] << 8) | data[pos + 6];
                if (w > 0 && h > 0 && w <= 16384 && h <= 16384) {
                    *width = w;
                    *height = h;
                    return true;
                }
                return false;
            }
            pos += seg;
        }
    }
    return false;
}

bool wr_images_local(wr_image_reader_t *r, wr_image_source_t source) {
    if (!wr_images_complete(r)) return false;
    for (image_ref_t *p = r->first; p; p = p->next) {
        if (strncmp(p->src, "images/", 7)) return false;
        const char *key = p->src + 7;
        if (!*key || strlen(key) >= sizeof(p->info.key) || strchr(key, '/')) return false;
        strcpy(p->info.key, key);
        p->info.source = source;
        if (!r->reader->on_image(&p->info, r->reader->ctx)) return false;
    }
    return true;
}
