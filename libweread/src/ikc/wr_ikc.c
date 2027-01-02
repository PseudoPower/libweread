#define _POSIX_C_SOURCE 200809L
#include "wr_internal.h"
#include "weread/weread_ikb.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* ============================================================================
 * Error Mapping & HAL-Backed ikb_alloc_t + Portable FILE* ikb_io_t
 * Every function in this file keeps its stack frame strictly < 512 B.
 * ========================================================================== */

static wr_err_t map_ikb_err(ikb_err_t err) {
    switch (err) {
        case IKB_OK:              return WR_OK;
        case IKB_ERR_INVALID_ARG: return WR_ERR_INVALID_ARG;
        case IKB_ERR_IO:          return WR_ERR_STORAGE;
        case IKB_ERR_NOMEM:       return WR_ERR_NOMEM;
        case IKB_ERR_ABORTED:     return WR_ERR_ABORTED;
        case IKB_ERR_NOT_FOUND:   return WR_ERR_STORAGE;
        case IKB_ERR_FORMAT:
        case IKB_ERR_CRC:
        case IKB_ERR_UNSUPPORTED:
        case IKB_ERR_LIMIT:
        default:                  return WR_ERR_ARCHIVE;
    }
}

static void *hal_ikb_alloc(void *ctx, size_t size) {
    const wr_hal_t *hal = (const wr_hal_t *)ctx;
    return wr_alloc(hal, size == 0u ? 1u : size);
}

static void hal_ikb_free(void *ctx, void *ptr) {
    const wr_hal_t *hal = (const wr_hal_t *)ctx;
    wr_free(hal, ptr);
}

static ikb_alloc_t make_hal_ikb_alloc(const wr_hal_t *hal) {
    ikb_alloc_t a;
    a.alloc = hal_ikb_alloc;
    a.free  = hal_ikb_free;
    a.ctx   = (void *)hal;
    return a;
}

typedef struct {
    FILE    *fp;
    uint64_t size;
    bool     writable;
} wr_file_io_ctx_t;

static ikb_err_t file_io_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    wr_file_io_ctx_t *f = (wr_file_io_ctx_t *)ctx;
    if (!f || !f->fp || (n > 0u && !buf)) return IKB_ERR_INVALID_ARG;
    if (n == 0u) return IKB_OK;
    if (offset > f->size || (uint64_t)n > f->size - offset || offset > (uint64_t)LONG_MAX) {
        return IKB_ERR_FORMAT;
    }
    if (fseek(f->fp, (long)offset, SEEK_SET) != 0) {
        return IKB_ERR_IO;
    }
    size_t got = fread(buf, 1u, n, f->fp);
    if (got < n) {
        return feof(f->fp) ? IKB_ERR_FORMAT : IKB_ERR_IO;
    }
    return IKB_OK;
}

static ikb_err_t file_io_write_at(void *ctx, uint64_t offset, const void *buf, size_t n) {
    wr_file_io_ctx_t *f = (wr_file_io_ctx_t *)ctx;
    if (!f || !f->fp || !f->writable || (n > 0u && !buf)) return IKB_ERR_INVALID_ARG;
    if (n == 0u) return IKB_OK;
    if (offset > (uint64_t)LONG_MAX || (uint64_t)n > (uint64_t)LONG_MAX - offset) {
        return IKB_ERR_LIMIT;
    }

    /* Zero-extend explicitly when seeking past current end (FatFS / VFS safe) */
    if (offset > f->size) {
        if (fseek(f->fp, (long)f->size, SEEK_SET) != 0) return IKB_ERR_IO;
        uint8_t zbuf[128];
        memset(zbuf, 0, sizeof(zbuf));
        uint64_t gap = offset - f->size;
        while (gap > 0ull) {
            size_t take = (gap > sizeof(zbuf)) ? sizeof(zbuf) : (size_t)gap;
            if (fwrite(zbuf, 1u, take, f->fp) != take) return IKB_ERR_IO;
            gap -= (uint64_t)take;
        }
        f->size = offset;
    }

    if (fseek(f->fp, (long)offset, SEEK_SET) != 0) return IKB_ERR_IO;
    if (fwrite(buf, 1u, n, f->fp) != n) return IKB_ERR_IO;
    if (offset + (uint64_t)n > f->size) {
        f->size = offset + (uint64_t)n;
    }
    return IKB_OK;
}

static ikb_err_t file_io_get_size(void *ctx, uint64_t *out_size) {
    wr_file_io_ctx_t *f = (wr_file_io_ctx_t *)ctx;
    if (!f || !out_size) return IKB_ERR_INVALID_ARG;
    *out_size = f->size;
    return IKB_OK;
}

static ikb_err_t file_io_sync(void *ctx) {
    wr_file_io_ctx_t *f = (wr_file_io_ctx_t *)ctx;
    if (!f || !f->fp) return IKB_ERR_INVALID_ARG;
    if (fflush(f->fp) != 0) return IKB_ERR_IO;
    if (fsync(fileno(f->fp)) != 0) return IKB_ERR_IO;
    return IKB_OK;
}

static wr_err_t open_file_ro(const char *path, wr_file_io_ctx_t *fctx, ikb_io_t *out_io) {
    memset(fctx, 0, sizeof(*fctx));
    memset(out_io, 0, sizeof(*out_io));

    struct stat st;
    if (stat(path, &st) != 0) {
        return WR_ERR_STORAGE;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0) {
        return WR_ERR_STORAGE;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) return WR_ERR_STORAGE;

    fctx->fp       = fp;
    fctx->size     = (uint64_t)st.st_size;
    fctx->writable = false;

    out_io->read_at  = file_io_read_at;
    out_io->write_at = NULL;
    out_io->get_size = file_io_get_size;
    out_io->sync     = NULL;
    out_io->ctx      = fctx;
    return WR_OK;
}

static wr_err_t open_file_rw_trunc(const char *path, wr_file_io_ctx_t *fctx, ikb_io_t *out_io) {
    memset(fctx, 0, sizeof(*fctx));
    memset(out_io, 0, sizeof(*out_io));

    if (!wr_ensure_parent_dir(path)) return WR_ERR_STORAGE;
    FILE *fp = fopen(path, "w+b");
    if (!fp) return WR_ERR_STORAGE;

    fctx->fp       = fp;
    fctx->size     = 0ull;
    fctx->writable = true;

    out_io->read_at  = file_io_read_at;
    out_io->write_at = file_io_write_at;
    out_io->get_size = file_io_get_size;
    out_io->sync     = file_io_sync;
    out_io->ctx      = fctx;
    return WR_OK;
}

static bool close_file_io(wr_file_io_ctx_t *fctx) {
    if (!fctx || !fctx->fp) return true;
    int rc = fclose(fctx->fp);
    fctx->fp = NULL;
    return rc == 0;
}

/* Slice ikb_io_t wrapper (for re-merging an existing book.ikb chapter slice) */
typedef struct {
    const ikb_io_t *base;
    uint64_t        offset;
    uint64_t        size;
} slice_io_ctx_t;

static ikb_err_t slice_io_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    const slice_io_ctx_t *s = (const slice_io_ctx_t *)ctx;
    if (offset > s->size || (uint64_t)n > s->size - offset) return IKB_ERR_FORMAT;
    return s->base->read_at(s->base->ctx, s->offset + offset, buf, n);
}

static ikb_err_t slice_io_get_size(void *ctx, uint64_t *out_size) {
    const slice_io_ctx_t *s = (const slice_io_ctx_t *)ctx;
    *out_size = s->size;
    return IKB_OK;
}

/* ============================================================================
 * Atomic InkBook File Publish (design.md §6.3: .tmp + fsync + POSIX/FatFS .bak)
 * ========================================================================== */

static void fsync_parent_best_effort(const char *file_path) {
#ifndef ESP_PLATFORM
    const char *slash = strrchr(file_path, '/');
    if (!slash) return;
    size_t dlen = (slash == file_path) ? 1u : (size_t)(slash - file_path);
    char *dir = (char *)malloc(dlen + 1u);
    if (!dir) return;
    memcpy(dir, file_path, dlen);
    dir[dlen] = '\0';
    int dfd = open(dir, O_RDONLY);
    free(dir);
    if (dfd >= 0) {
        (void)fsync(dfd);
        (void)close(dfd);
    }
#else
    (void)file_path;
#endif
}

static bool commit_ikb_tmp_file(const char *tmp_path, const char *dst_path, const char *bak_path) {
    /* Fast single-syscall atomic replacement on POSIX */
    if (rename(tmp_path, dst_path) == 0) {
        (void)remove(bak_path);
        fsync_parent_best_effort(dst_path);
        return true;
    }

    /* FatFS two-step replacement via .bak when dst_path already exists */
    struct stat st;
    if (stat(dst_path, &st) == 0) {
        (void)remove(bak_path);
        if (rename(dst_path, bak_path) == 0) {
            if (rename(tmp_path, dst_path) == 0) {
                (void)remove(bak_path);
                fsync_parent_best_effort(dst_path);
                return true;
            }
            (void)rename(bak_path, dst_path);
        }
    }
    (void)remove(tmp_path);
    return false;
}

/* ============================================================================
 * Book Format Normalization & Path Builders
 * ========================================================================== */

static bool normalize_book_format(const wr_book_t *in, wr_book_t *out) {
    if (!in || !in->book_id[0]) return false;
    *out = *in;
    if (out->format == WR_FORMAT_UNKNOWN && out->format_str[0]) {
        out->format = wr_parse_format(out->format_str);
    }
    return out->format == WR_FORMAT_EPUB || out->format == WR_FORMAT_TXT;
}

wr_err_t wr_ikc_chapter_path(wr_client_t *client, const wr_book_t *book, int32_t uid,
                             char *out, size_t cap) {
    if (!client || !book || !book->book_id[0] || uid < 0 || !out || cap == 0u) {
        return WR_ERR_INVALID_ARG;
    }
    wr_book_t *nb = wr_alloc(&client->hal, sizeof(*nb));
    if (!nb) return WR_ERR_NOMEM;
    if (!normalize_book_format(book, nb)) {
        wr_free(&client->hal, nb);
        return WR_ERR_INVALID_ARG;
    }
    wr_err_t rc = wr_store_chapter_path(client, nb, uid, "ikc", out, cap);
    wr_free(&client->hal, nb);
    return rc;
}

wr_err_t wr_ikb_book_path(wr_client_t *client, const wr_book_t *book,
                          char *out, size_t cap) {
    if (!client || !book || !book->book_id[0] || !out || cap == 0u) {
        return WR_ERR_INVALID_ARG;
    }
    char *vdir = wr_alloc(&client->hal, WR_PATH_CAP);
    if (!vdir) return WR_ERR_NOMEM;
    wr_err_t rc = wr_store_version_dir(client, book, vdir, WR_PATH_CAP);
    if (rc == WR_OK) {
        int n = snprintf(out, cap, "%s/book.ikb", vdir);
        if (n <= 0 || (size_t)n >= cap) rc = WR_ERR_INVALID_ARG;
    }
    wr_free(&client->hal, vdir);
    return rc;
}

/* ============================================================================
 * UTF-8 Scalar Decoding & StringPool Sanitization Helpers
 * ========================================================================== */

static size_t decode_utf8_scalar(const uint8_t *s, size_t rem, uint32_t *out_cp) {
    if (rem == 0u) return 0u;
    uint8_t b0 = s[0];
    if (b0 < 0x80u) {
        *out_cp = (uint32_t)b0;
        return 1u;
    }
    if (b0 < 0xC2u || b0 > 0xF4u) return 0u;
    size_t need = (b0 < 0xE0u) ? 2u : ((b0 < 0xF0u) ? 3u : 4u);
    if (rem < need) return 0u;
    uint32_t cp = (uint32_t)(b0 & (uint8_t)(0x7Fu >> need));
    for (size_t i = 1u; i < need; ++i) {
        if ((s[i] & 0xC0u) != 0x80u) return 0u;
        cp = (cp << 6) | (uint32_t)(s[i] & 0x3Fu);
    }
    if ((need == 3u && cp < 0x800u) ||
        (need == 4u && cp < 0x10000u) ||
        (cp >= 0xD800u && cp <= 0xDFFFu) ||
        cp > 0x10FFFFu) {
        return 0u;
    }
    *out_cp = cp;
    return need;
}

/* Sanitize footnote text or image alt/TOC title into valid UTF-8 without C0/DEL/C1.
 * If allow_line_sep is true (footnotes), '\r\n' / '\r' / '\n' map to U+2028;
 * otherwise they collapse to ' '. Clamps output on a UTF-8 scalar boundary <= max_bytes. */
static char *sanitize_pool_string(const wr_hal_t *hal, const char *raw,
                                  bool allow_line_sep, uint16_t max_bytes,
                                  uint16_t *out_len) {
    *out_len = 0u;
    if (!raw || !raw[0] || max_bytes == 0u) return NULL;

    size_t rlen = strlen(raw);
    size_t cap  = (rlen * 3u + 4u > (size_t)max_bytes) ? (size_t)max_bytes : (rlen * 3u + 4u);
    char *dst = (char *)wr_alloc(hal, cap + 1u);
    if (!dst) return NULL;

    const uint8_t *in = (const uint8_t *)raw;
    size_t ip = 0u;
    size_t op = 0u;

    while (ip < rlen) {
        uint32_t cp = 0u;
        size_t adv = decode_utf8_scalar(in + ip, rlen - ip, &cp);
        if (adv == 0u) {
            /* Replace malformed byte with U+FFFD if it fits */
            if (op + 3u > cap) break;
            dst[op++] = (char)0xEF;
            dst[op++] = (char)0xBF;
            dst[op++] = (char)0xBD;
            ip++;
            continue;
        }

        if (cp == 0x0Du || cp == 0x0Au) {
            if (cp == 0x0Du && ip + 1u < rlen && in[ip + 1u] == 0x0Au) {
                adv = 2u;
            }
            if (allow_line_sep) {
                if (op + 3u > cap) break;
                dst[op++] = (char)0xE2;
                dst[op++] = (char)0x80;
                dst[op++] = (char)0xA8; /* U+2028 */
            } else if (op > 0u && dst[op - 1u] != ' ') {
                if (op + 1u > cap) break;
                dst[op++] = ' ';
            }
            ip += adv;
            continue;
        }

        if (cp == 0x09u) {
            if (op + 1u > cap) break;
            dst[op++] = ' ';
            ip += adv;
            continue;
        }

        if (cp < 0x20u || (cp >= 0x7Fu && cp <= 0x9Fu)) {
            ip += adv;
            continue;
        }

        if (op + adv > cap) break;
        memcpy(dst + op, in + ip, adv);
        op += adv;
        ip += adv;
    }

    if (!allow_line_sep) {
        while (op > 0u && dst[op - 1u] == ' ') op--;
    }

    dst[op] = '\0';
    *out_len = (uint16_t)op;
    return dst;
}

/* ============================================================================
 * .wrz / .wrc -> .ikc Element & Text Collector (integration-weread.md §2.3)
 * ========================================================================== */

typedef enum {
    UNPACK_EV_HEADING_BEGIN = 1,
    UNPACK_EV_HEADING_END   = 2,
    UNPACK_EV_IMAGE         = 3,
    UNPACK_EV_FOOTNOTE      = 4
} unpack_ev_kind_t;

typedef struct {
    unpack_ev_kind_t kind;
    size_t           raw_off;
    size_t           adj_off;
    uint32_t         seq;
    uint32_t         aux_idx; /* heading slot, image index, or footnote index */
    uint8_t          level;
    bool             after_break;
} unpack_event_t;

typedef struct {
    uint32_t out_start;
    uint32_t out_end;
    uint8_t  level;
    bool     closed;
} heading_cand_t;

typedef struct {
    uint32_t text_offset;
    bool     is_inline;
    char     key[WR_IMAGE_KEY_LEN];
    char    *alt;
    uint16_t alt_len;
    uint16_t width;
    uint16_t height;
    uint8_t  pixel_fmt;
    uint16_t flags;
    uint32_t raw_size;
} img_build_item_t;

typedef struct {
    uint32_t text_offset;
    char    *text;
    uint16_t text_len;
} fn_build_item_t;

typedef struct {
    wr_client_t      *client;
    wr_buf_t          raw_text;

    size_t           *br_offs;
    size_t            br_count;
    size_t            br_cap;

    unpack_event_t   *events;
    size_t            ev_count;
    size_t            ev_cap;
    uint32_t          ev_seq;

    heading_cand_t   *headings;
    size_t            hd_count;
    size_t            hd_cap;
    bool              in_heading;
    uint32_t          cur_hd_idx;

    img_build_item_t *images;
    size_t            img_count;
    size_t            img_cap;
    size_t            img_resolved;

    fn_build_item_t  *footnotes;
    size_t            fn_count;
    size_t            fn_cap;

    bool              after_break;
    size_t            break_off;
    bool              oom;
} ikc_collector_t;

static bool grow_array(const wr_hal_t *hal, void **ptr, size_t *cap,
                       size_t count, size_t elem_size) {
    if (count < *cap) return true;
    size_t new_cap = (*cap == 0u) ? 16u : (*cap * 2u);
    if (new_cap > SIZE_MAX / elem_size) return false;
    void *np = wr_realloc(hal, *ptr, new_cap * elem_size);
    if (!np) return false;
    *ptr = np;
    *cap = new_cap;
    return true;
}

static bool push_event(ikc_collector_t *c, unpack_ev_kind_t kind,
                       size_t raw_off, uint32_t aux_idx, uint8_t level, bool after_break) {
    if (!grow_array(&c->client->hal, (void **)&c->events, &c->ev_cap,
                    c->ev_count, sizeof(*c->events))) {
        c->oom = true;
        return false;
    }
    unpack_event_t *ev = &c->events[c->ev_count++];
    ev->kind        = kind;
    ev->raw_off     = raw_off;
    ev->adj_off     = raw_off;
    ev->seq         = c->ev_seq++;
    ev->aux_idx     = aux_idx;
    ev->level       = level;
    ev->after_break = after_break;
    return true;
}

static void collector_free(ikc_collector_t *c) {
    const wr_hal_t *hal = &c->client->hal;
    wr_buf_free(&c->raw_text);
    wr_free(hal, c->br_offs);
    wr_free(hal, c->events);
    wr_free(hal, c->headings);
    for (size_t i = 0u; i < c->img_count; ++i) {
        wr_free(hal, c->images[i].alt);
    }
    wr_free(hal, c->images);
    for (size_t i = 0u; i < c->fn_count; ++i) {
        wr_free(hal, c->footnotes[i].text);
    }
    wr_free(hal, c->footnotes);
}

static bool on_collect_text(const uint8_t *data, size_t len, void *ctx) {
    ikc_collector_t *c = (ikc_collector_t *)ctx;
    if (len == 0u) return true;
    if (!wr_buf_append(&c->raw_text, data, len)) {
        c->oom = true;
        return false;
    }
    return true;
}

static bool on_collect_element(const wr_element_t *e, void *ctx) {
    ikc_collector_t *c = (ikc_collector_t *)ctx;
    if (!e) return true;

    const wr_hal_t *hal = &c->client->hal;

    switch (e->type) {
        case WR_ELEMENT_PARAGRAPH_BEGIN:
            c->in_heading = false;
            if (e->offset != c->break_off) c->after_break = false;
            break;

        case WR_ELEMENT_HEADING: {
            if (e->offset != c->break_off) c->after_break = false;
            if (!grow_array(hal, (void **)&c->headings, &c->hd_cap,
                            c->hd_count, sizeof(*c->headings))) {
                c->oom = true;
                return false;
            }
            int lv = e->level;
            if (lv < 1) lv = 1;
            if (lv > 6) lv = 6;
            uint32_t hidx = (uint32_t)c->hd_count++;
            c->headings[hidx].out_start = 0u;
            c->headings[hidx].out_end   = 0u;
            c->headings[hidx].level     = (uint8_t)lv;
            c->headings[hidx].closed    = false;
            c->in_heading               = true;
            c->cur_hd_idx               = hidx;
            bool ab = c->after_break && (e->offset == c->break_off);
            return push_event(c, UNPACK_EV_HEADING_BEGIN, e->offset, hidx, (uint8_t)lv, ab);
        }

        case WR_ELEMENT_TEXT:
            c->after_break = false;
            break;

        case WR_ELEMENT_PARAGRAPH_END: {
            bool ok = true;
            if (c->in_heading) {
                ok = push_event(c, UNPACK_EV_HEADING_END, e->offset, c->cur_hd_idx, 0u, false);
                c->in_heading = false;
            }
            c->after_break = true;
            c->break_off   = e->offset;
            return ok;
        }

        case WR_ELEMENT_LINE_BREAK:
            if (c->br_count == 0u || c->br_offs[c->br_count - 1u] != e->offset) {
                if (!grow_array(hal, (void **)&c->br_offs, &c->br_cap,
                                c->br_count, sizeof(*c->br_offs))) {
                    c->oom = true;
                    return false;
                }
                c->br_offs[c->br_count++] = e->offset;
            }
            c->after_break = true;
            c->break_off   = e->offset;
            break;

        case WR_ELEMENT_FOOTNOTE: {
            if (c->fn_count >= (size_t)UINT16_MAX) break;
            if (!grow_array(hal, (void **)&c->footnotes, &c->fn_cap,
                            c->fn_count, sizeof(*c->footnotes))) {
                c->oom = true;
                return false;
            }
            uint16_t nlen = 0u;
            char *ntext = sanitize_pool_string(hal, e->note ? e->note : "", true, 16384u, &nlen);
            if (e->note && e->note[0] && !ntext) {
                c->oom = true;
                return false;
            }
            uint32_t fidx = (uint32_t)c->fn_count++;
            c->footnotes[fidx].text_offset = 0u;
            c->footnotes[fidx].text        = ntext;
            c->footnotes[fidx].text_len    = nlen;
            bool ab = c->after_break && (e->offset == c->break_off);
            return push_event(c, UNPACK_EV_FOOTNOTE, e->offset, fidx, 0u, ab);
        }

        case WR_ELEMENT_IMAGE:
        case WR_ELEMENT_INLINE_IMAGE: {
            if (c->img_count >= (size_t)UINT16_MAX) break;
            if (!grow_array(hal, (void **)&c->images, &c->img_cap,
                            c->img_count, sizeof(*c->images))) {
                c->oom = true;
                return false;
            }
            uint16_t alen = 0u;
            char *atext = sanitize_pool_string(hal, e->alt ? e->alt : "", false, 4096u, &alen);
            if (e->alt && e->alt[0] && !atext) {
                c->oom = true;
                return false;
            }
            uint32_t iidx = (uint32_t)c->img_count++;
            memset(&c->images[iidx], 0, sizeof(c->images[iidx]));
            c->images[iidx].is_inline = (e->type == WR_ELEMENT_INLINE_IMAGE);
            c->images[iidx].alt       = atext;
            c->images[iidx].alt_len   = alen;
            bool ab = (e->type == WR_ELEMENT_IMAGE) ||
                      (c->after_break && e->offset == c->break_off);
            return push_event(c, UNPACK_EV_IMAGE, e->offset, iidx, 0u, ab);
        }
    }
    return true;
}

static bool on_collect_image(const wr_image_ref_t *ref, void *ctx) {
    ikc_collector_t *c = (ikc_collector_t *)ctx;
    if (!ref) return true;
    const wr_hal_t *hal = &c->client->hal;

    if (c->img_resolved < c->img_count) {
        img_build_item_t *it = &c->images[c->img_resolved++];
        snprintf(it->key, sizeof(it->key), "%s", ref->key);
        if (it->alt_len == 0u && ref->alt && ref->alt[0]) {
            wr_free(hal, it->alt);
            it->alt = sanitize_pool_string(hal, ref->alt, false, 4096u, &it->alt_len);
            if (!it->alt) {
                c->oom = true;
                return false;
            }
        }
        return true;
    }

    /* Fallback if reader was invoked without prior image element */
    if (c->img_count >= (size_t)UINT16_MAX) return true;
    if (!grow_array(hal, (void **)&c->images, &c->img_cap,
                    c->img_count, sizeof(*c->images))) {
        c->oom = true;
        return false;
    }
    uint32_t iidx = (uint32_t)c->img_count++;
    memset(&c->images[iidx], 0, sizeof(c->images[iidx]));
    snprintf(c->images[iidx].key, sizeof(c->images[iidx].key), "%s", ref->key);
    if (ref->alt && ref->alt[0]) {
        c->images[iidx].alt = sanitize_pool_string(hal, ref->alt, false, 4096u, &c->images[iidx].alt_len);
        if (!c->images[iidx].alt) {
            c->oom = true;
            return false;
        }
    }
    c->img_resolved = c->img_count;
    return push_event(c, UNPACK_EV_IMAGE, ref->text_offset, iidx, 0u, true);
}

static void sort_events_by_adj_off(unpack_event_t *evs, size_t n) {
    /* Stable insertion sort: events are already chronological, only local 1..2 byte
     * deferred-newline adjustments ever reorder adjacent entries at the same break. */
    for (size_t i = 1u; i < n; ++i) {
        unpack_event_t key = evs[i];
        size_t j = i;
        while (j > 0u &&
               (evs[j - 1u].adj_off > key.adj_off ||
                (evs[j - 1u].adj_off == key.adj_off && evs[j - 1u].seq > key.seq))) {
            evs[j] = evs[j - 1u];
            j--;
        }
        evs[j] = key;
    }
}

static bool has_br_offset(const ikc_collector_t *c, size_t pos) {
    size_t lo = 0u;
    size_t hi = c->br_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (c->br_offs[mid] < pos) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo < c->br_count && c->br_offs[lo] == pos;
}

static bool is_single_br_at(const ikc_collector_t *c, const uint8_t *raw,
                            size_t raw_len, size_t pos) {
    if (raw[pos] != (uint8_t)'\n') return false;
    if (pos > 0u && raw[pos - 1u] == (uint8_t)'\n') return false;
    if (pos + 1u < raw_len && raw[pos + 1u] == (uint8_t)'\n') return false;
    return has_br_offset(c, pos);
}

static bool is_single_br_newline(const ikc_collector_t *c, const uint8_t *raw,
                                 size_t raw_len, size_t pos, size_t *inout_br_cursor) {
    while (*inout_br_cursor < c->br_count && c->br_offs[*inout_br_cursor] < pos) {
        (*inout_br_cursor)++;
    }
    if (*inout_br_cursor >= c->br_count || c->br_offs[*inout_br_cursor] != pos) {
        return false;
    }
    if (raw[pos] != (uint8_t)'\n') return false;
    if (pos > 0u && raw[pos - 1u] == (uint8_t)'\n') return false;
    if (pos + 1u < raw_len && raw[pos + 1u] == (uint8_t)'\n') return false;
    return true;
}

static void dispatch_unpack_event(ikc_collector_t *c, const unpack_event_t *ev,
                                  wr_buf_t *out_text) {
    static const uint8_t k_ufffc[3] = { 0xEFu, 0xBFu, 0xBCu };
    switch (ev->kind) {
        case UNPACK_EV_HEADING_BEGIN:
            c->headings[ev->aux_idx].out_start = (uint32_t)out_text->len;
            break;
        case UNPACK_EV_HEADING_END:
            c->headings[ev->aux_idx].out_end = (uint32_t)out_text->len;
            c->headings[ev->aux_idx].closed  = true;
            break;
        case UNPACK_EV_FOOTNOTE:
            c->footnotes[ev->aux_idx].text_offset = (uint32_t)out_text->len;
            break;
        case UNPACK_EV_IMAGE:
            c->images[ev->aux_idx].text_offset = (uint32_t)out_text->len;
            (void)wr_buf_append(out_text, k_ufffc, 3u);
            break;
    }
}

static bool span_contains_block_image(const img_build_item_t *imgs, size_t img_count,
                                      uint32_t start, uint32_t end) {
    for (size_t i = 0u; i < img_count; ++i) {
        if (imgs[i].text_offset >= end) break;
        if (imgs[i].text_offset >= start && !imgs[i].is_inline) {
            return true;
        }
    }
    return false;
}

static wr_err_t build_ikc_text_and_tables(ikc_collector_t *c,
                                          wr_buf_t *out_text,
                                          ikb_span_t **out_spans,
                                          uint32_t *out_span_count) {
    const wr_hal_t *hal = &c->client->hal;
    *out_spans      = NULL;
    *out_span_count = 0u;

    uint8_t *raw = c->raw_text.data;
    size_t raw_len = c->raw_text.len;

    /* Adjust deferred-newline offsets for post-break images and footnotes */
    for (size_t i = 0u; i < c->ev_count; ++i) {
        unpack_event_t *ev = &c->events[i];
        size_t off = (ev->raw_off > raw_len) ? raw_len : ev->raw_off;
        if (ev->after_break && off < raw_len && raw[off] == (uint8_t)'\n') {
            if (ev->kind == UNPACK_EV_IMAGE && !c->images[ev->aux_idx].is_inline) {
                /* Block image after block/br: advance past first '\n' so preceding
                 * heading/paragraph remains '\n'-terminated. */
                off++;
            } else {
                /* Inline image or footnote after block/br: advance past deferred '\n's
                 * to the start of the new line/paragraph. */
                while (off < raw_len && raw[off] == (uint8_t)'\n') {
                    off++;
                }
            }
        }
        if (i > 0u && off < c->events[i - 1u].adj_off) {
            off = c->events[i - 1u].adj_off;
        }
        ev->adj_off = off;
    }
    sort_events_by_adj_off(c->events, c->ev_count);

    /* Identify any trailing '\r'/'\n' suffix in raw that has no image U+FFFC emitted
     * after it. Mapping those trailing line breaks 1-for-1 to U+200B satisfies IKC1 §4.5
     * rule 1 (Text never ends with '\n'), rule 7 (TEXT_VERBATIM preserves exact UTF-16
     * code unit count without stripping), and rule 9 (default-ignorable zero-width/height). */
    size_t max_img_adj_off = 0u;
    bool   has_img_ev      = false;
    for (size_t i = 0u; i < c->ev_count; ++i) {
        if (c->events[i].kind == UNPACK_EV_IMAGE) {
            has_img_ev      = true;
            max_img_adj_off = c->events[i].adj_off;
        }
    }
    size_t trailing_nl_start = raw_len;
    while (trailing_nl_start > 0u) {
        if (has_img_ev && trailing_nl_start <= max_img_adj_off) {
            break;
        }
        uint8_t b = raw[trailing_nl_start - 1u];
        if (b == (uint8_t)'\r') {
            trailing_nl_start--;
        } else if (b == (uint8_t)'\n') {
            if (is_single_br_at(c, raw, raw_len, trailing_nl_start - 1u)) {
                /* Emits U+2028 (non-'\n'), so earlier bytes cannot end out_text in '\n' */
                break;
            }
            trailing_nl_start--;
        } else {
            break;
        }
    }

    size_t max_out = raw_len * 3u + c->img_count * 3u + 16u;
    if (max_out < 64u) max_out = 64u;
    wr_buf_init(out_text, hal, max_out);

    static const uint8_t k_zwsp[3]  = { 0xE2u, 0x80u, 0x8Bu }; /* U+200B */
    static const uint8_t k_lsep[3]  = { 0xE2u, 0x80u, 0xA8u }; /* U+2028 */
    static const uint8_t k_ufffd[3] = { 0xEFu, 0xBFu, 0xBDu }; /* U+FFFD */

    size_t ev_idx = 0u;
    size_t br_idx = 0u;
    size_t ip     = 0u;

    while (ip < raw_len) {
        uint32_t cp = 0u;
        size_t adv = decode_utf8_scalar(raw + ip, raw_len - ip, &cp);
        bool invalid_utf8 = false;
        if (adv == 0u) {
            /* Substitute stray invalid UTF-8 byte with U+FFFD rather than failing
             * the entire chapter (matches sanitize_pool_string). */
            adv = 1u;
            cp = 0xFFFDu;
            invalid_utf8 = true;
        }

        /* Flush all events anchored at or before the end of any mid-scalar snap */
        while (ev_idx < c->ev_count && c->events[ev_idx].adj_off < ip + adv) {
            dispatch_unpack_event(c, &c->events[ev_idx], out_text);
            ev_idx++;
        }

        const uint8_t *rep = invalid_utf8 ? k_ufffd : (raw + ip);
        size_t rep_len = invalid_utf8 ? 3u : adv;
        uint8_t single = 0u;

        if (cp == 0x0Au) {
            if (is_single_br_newline(c, raw, raw_len, ip, &br_idx)) {
                rep     = k_lsep;
                rep_len = 3u;
            } else if (ip >= trailing_nl_start) {
                rep     = k_zwsp;
                rep_len = 3u;
            } else {
                single  = 0x0Au;
                rep     = &single;
                rep_len = 1u;
            }
        } else if (cp == 0x0Du) {
            if ((ip + 1u < raw_len && raw[ip + 1u] == 0x0Au) || ip >= trailing_nl_start) {
                rep     = k_zwsp;
                rep_len = 3u;
            } else {
                single  = 0x0Au;
                rep     = &single;
                rep_len = 1u;
            }
        } else if (cp == 0x09u) {
            single  = 0x20u;
            rep     = &single;
            rep_len = 1u;
        } else if (cp < 0x20u || (cp >= 0x7Fu && cp <= 0x9Fu)) {
            rep     = k_zwsp;
            rep_len = 3u;
        } else if (cp == 0xFFFCu) {
            /* Pre-existing literal U+FFFC in raw text -> U+FFFD (equal UTF-16 length)
             * so U+FFFC in IKC1 Text remains strictly 1-to-1 with Images[]. */
            rep     = k_ufffd;
            rep_len = 3u;
        }

        if (!wr_buf_append(out_text, rep, rep_len)) {
            wr_buf_free(out_text);
            return WR_ERR_NOMEM;
        }
        ip += adv;
    }

    while (ev_idx < c->ev_count) {
        dispatch_unpack_event(c, &c->events[ev_idx], out_text);
        ev_idx++;
    }

    if (out_text->oom) {
        wr_buf_free(out_text);
        return WR_ERR_NOMEM;
    }

    uint32_t final_len = (uint32_t)out_text->len;
    for (size_t i = 0u; i < c->fn_count; ++i) {
        if (c->footnotes[i].text_offset > final_len) {
            c->footnotes[i].text_offset = final_len;
        }
    }

    /* Ensure Footnotes[] is monotonically non-decreasing in text_offset */
    for (size_t i = 1u; i < c->fn_count; ++i) {
        fn_build_item_t cur = c->footnotes[i];
        size_t j = i;
        while (j > 0u && c->footnotes[j - 1u].text_offset > cur.text_offset) {
            c->footnotes[j] = c->footnotes[j - 1u];
            j--;
        }
        c->footnotes[j] = cur;
    }

    /* Materialize validated, non-overlapping, paragraph-aligned HEADING spans */
    if (c->hd_count > 0u && final_len > 0u) {
        ikb_span_t *spans = (ikb_span_t *)wr_alloc(hal, c->hd_count * sizeof(*spans));
        if (!spans) {
            wr_buf_free(out_text);
            return WR_ERR_NOMEM;
        }
        uint32_t scount = 0u;
        uint32_t prev_end = 0u;
        const uint8_t *txt = out_text->data;

        for (size_t i = 0u; i < c->hd_count; ++i) {
            if (!c->headings[i].closed) continue;
            uint32_t s = c->headings[i].out_start;
            uint32_t e = c->headings[i].out_end;
            if (e > final_len) e = final_len;
            while (s < e && txt[s] == (uint8_t)'\n') s++;
            while (e > s && txt[e - 1u] == (uint8_t)'\n') e--;
            if (s >= e || s < prev_end) continue;

            bool start_ok = (s == 0u) || (txt[s - 1u] == (uint8_t)'\n');
            bool end_ok   = (e == final_len) || (txt[e] == (uint8_t)'\n');
            if (!start_ok || !end_ok) continue;
            if (span_contains_block_image(c->images, c->img_count, s, e)) continue;

            spans[scount].text_offset = s;
            spans[scount].length      = e - s;
            spans[scount].kind        = (uint8_t)IKB_SPAN_HEADING;
            spans[scount].arg         = c->headings[i].level;
            spans[scount].flags       = 0u;
            scount++;
            prev_end = e;
        }

        if (scount == 0u) {
            wr_free(hal, spans);
        } else {
            *out_spans      = spans;
            *out_span_count = scount;
        }
    }

    return WR_OK;
}

/* ============================================================================
 * Image Probing & Streaming Emission into ikc_write()
 * ========================================================================== */

typedef enum {
    IKC_IMG_SRC_CACHE = 0,
    IKC_IMG_SRC_WRC   = 1,
    IKC_IMG_SRC_EPUB  = 2
} ikc_img_src_t;

typedef struct {
    wr_client_t            *client;
    const wr_book_t        *book;
    int32_t                 uid;
    ikc_img_src_t           img_src;
    const img_build_item_t *images;
    size_t                  image_count;
} ikc_img_emit_ctx_t;

static bool append_probe_chunk(const uint8_t *data, size_t len, void *ctx) {
    wr_buf_t *b = (wr_buf_t *)ctx;
    return wr_buf_append(b, data, len);
}

static wr_err_t read_chapter_image_data(const ikc_img_emit_ctx_t *ectx, const char *key,
                                        wr_data_cb cb, void *cb_ctx) {
    if (ectx->img_src == IKC_IMG_SRC_WRC) {
        return wr_offline_read_image(ectx->client, ectx->book, ectx->uid, key, cb, cb_ctx);
    }
    if (ectx->img_src == IKC_IMG_SRC_EPUB) {
        return wr_epub_read_image(ectx->client, ectx->book, key, cb, cb_ctx);
    }
    return wr_image_read(ectx->client, key, cb, cb_ctx);
}

static void probe_all_chapter_images(ikc_collector_t *c, const ikc_img_emit_ctx_t *ectx) {
    wr_buf_t probe_buf;
    wr_buf_init(&probe_buf, &c->client->hal, IKB_DEFAULT_MAX_IMAGE_RAW_BYTES);

    for (size_t i = 0u; i < c->img_count; ++i) {
        img_build_item_t *im = &c->images[i];
        uint16_t base_flags = im->is_inline ? (uint16_t)IKB_IMG_FLAG_IS_INLINE : 0u;

        probe_buf.len = 0u;
        probe_buf.oom = false;

        bool valid_blob = false;
        int w = 0, h = 0;
        uint8_t pix_fmt = (uint8_t)IKB_PIX_NONE;

        if (im->key[0] != '\0' &&
            read_chapter_image_data(ectx, im->key, append_probe_chunk, &probe_buf) == WR_OK &&
            !probe_buf.oom &&
            probe_buf.len >= 16u &&
            probe_buf.len <= IKB_DEFAULT_MAX_IMAGE_RAW_BYTES &&
            wr_image_probe_size(probe_buf.data, probe_buf.len, &w, &h) &&
            w > 0 && w <= (int)UINT16_MAX &&
            h > 0 && h <= (int)UINT16_MAX) {
            static const uint8_t k_png_sig[8] = { 137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u };
            if (probe_buf.len >= 24u && memcmp(probe_buf.data, k_png_sig, 8u) == 0) {
                pix_fmt    = (uint8_t)IKB_PIX_PNG;
                valid_blob = true;
            } else if (probe_buf.data[0] == 0xFFu && probe_buf.data[1] == 0xD8u &&
                       probe_buf.data[2] == 0xFFu) {
                pix_fmt    = (uint8_t)IKB_PIX_JPEG;
                valid_blob = true;
            }
        }

        if (valid_blob) {
            im->width     = (uint16_t)w;
            im->height    = (uint16_t)h;
            im->pixel_fmt = pix_fmt;
            im->flags     = base_flags;
            im->raw_size  = (uint32_t)probe_buf.len;
        } else {
            im->width     = 0u;
            im->height    = 0u;
            im->pixel_fmt = (uint8_t)IKB_PIX_NONE;
            im->flags     = (uint16_t)(base_flags | IKB_IMG_FLAG_SOURCE_MISSING);
            im->raw_size  = 0u;
        }
    }

    wr_buf_free(&probe_buf);
}

typedef struct {
    ikb_sink_fn write_fn;
    void       *sink;
    ikb_err_t   err;
} blob_forward_t;

static bool forward_blob_chunk(const uint8_t *data, size_t len, void *ctx) {
    blob_forward_t *bf = (blob_forward_t *)ctx;
    bf->err = bf->write_fn(bf->sink, data, len);
    return bf->err == IKB_OK;
}

static ikb_err_t emit_ikc_image_cb(uint16_t image_index,
                                   ikb_sink_fn write_fn, void *sink, void *ctx) {
    const ikc_img_emit_ctx_t *ectx = (const ikc_img_emit_ctx_t *)ctx;
    if ((size_t)image_index >= ectx->image_count) return IKB_ERR_INVALID_ARG;
    const img_build_item_t *im = &ectx->images[image_index];

    blob_forward_t bf;
    bf.write_fn = write_fn;
    bf.sink     = sink;
    bf.err      = IKB_OK;

    wr_err_t rc = read_chapter_image_data(ectx, im->key, forward_blob_chunk, &bf);
    if (bf.err != IKB_OK) return bf.err;
    return (rc == WR_OK) ? IKB_OK : IKB_ERR_IO;
}

/* ============================================================================
 * Shared Unpack / Migrate Pipeline -> Atomic .ikc Commit + Legacy Cleanup
 * ========================================================================== */

typedef struct {
    wr_book_t        book;
    char             ikc_path[WR_PATH_CAP];
    char             tmp_path[WR_PATH_CAP + 8];
    char             bak_path[WR_PATH_CAP + 8];
    char             aux_path[WR_PATH_CAP + 8];
    ikc_collector_t  col;
    wr_file_io_ctx_t fio;
    ikb_io_t         dst_io;
    ikc_build_meta_t meta;
    ikc_header_t     out_hdr;
} unpack_work_t;

static void remove_obsolete_wrc_wrt(wr_client_t *client, const wr_book_t *book,
                                    int32_t uid, char *path_buf, size_t cap) {
    if (wr_store_chapter_path(client, book, uid, "wrc", path_buf, cap) == WR_OK) {
        (void)remove(path_buf);
    }
    if (wr_store_chapter_path(client, book, uid, "wrt", path_buf, cap) == WR_OK) {
        (void)remove(path_buf);
        size_t len = strlen(path_buf);
        if (len + 5u <= cap) {
            memcpy(path_buf + len, ".bak", 5u);
            (void)remove(path_buf);
        }
    }
}

static wr_err_t write_collector_to_ikc(wr_client_t *client, unpack_work_t *w,
                                       int32_t uid, ikc_img_src_t img_src) {
    const wr_hal_t *hal = &client->hal;

    wr_buf_t out_text;
    memset(&out_text, 0, sizeof(out_text));
    ikb_span_t *spans = NULL;
    uint32_t span_count = 0u;

    wr_err_t rc = build_ikc_text_and_tables(&w->col, &out_text, &spans, &span_count);
    if (rc != WR_OK) return rc;

    ikc_img_emit_ctx_t ectx;
    ectx.client      = client;
    ectx.book        = &w->book;
    ectx.uid         = uid;
    ectx.img_src     = img_src;
    ectx.images      = w->col.images;
    ectx.image_count = w->col.img_count;

    probe_all_chapter_images(&w->col, &ectx);

    ikc_footnote_input_t *fn_in = NULL;
    if (w->col.fn_count > 0u) {
        fn_in = (ikc_footnote_input_t *)wr_alloc(hal, w->col.fn_count * sizeof(*fn_in));
        if (!fn_in) {
            wr_free(hal, spans);
            wr_buf_free(&out_text);
            return WR_ERR_NOMEM;
        }
        for (size_t i = 0u; i < w->col.fn_count; ++i) {
            fn_in[i].text_offset = w->col.footnotes[i].text_offset;
            fn_in[i].text        = w->col.footnotes[i].text ? w->col.footnotes[i].text : "";
            fn_in[i].text_len    = w->col.footnotes[i].text_len;
            fn_in[i].flags       = 0u;
        }
    }

    ikc_image_input_t *img_in = NULL;
    if (w->col.img_count > 0u) {
        img_in = (ikc_image_input_t *)wr_alloc(hal, w->col.img_count * sizeof(*img_in));
        if (!img_in) {
            wr_free(hal, fn_in);
            wr_free(hal, spans);
            wr_buf_free(&out_text);
            return WR_ERR_NOMEM;
        }
        for (size_t i = 0u; i < w->col.img_count; ++i) {
            const img_build_item_t *src = &w->col.images[i];
            memset(&img_in[i], 0, sizeof(img_in[i]));
            img_in[i].text_offset = src->text_offset;
            img_in[i].orig_w      = src->width;
            img_in[i].orig_h      = src->height;
            img_in[i].enc_w       = src->width;
            img_in[i].enc_h       = src->height;
            img_in[i].stride      = 0u;
            img_in[i].pixel_fmt   = src->pixel_fmt;
            img_in[i].codec       = (uint8_t)IKB_CODEC_RAW;
            img_in[i].flags       = src->flags;
            img_in[i].alt         = src->alt ? src->alt : "";
            img_in[i].alt_len     = src->alt_len;
            img_in[i].raw_size    = src->raw_size;
        }
    }

    rc = open_file_rw_trunc(w->tmp_path, &w->fio, &w->dst_io);
    if (rc == WR_OK) {
        memset(&w->meta, 0, sizeof(w->meta));
        w->meta.chapter_uid      = (uint32_t)uid;
        w->meta.flags            = IKC_FLAG_TEXT_VERBATIM;
        w->meta.text_codec       = (uint8_t)IKB_CODEC_RAW;
        w->meta.compute_utf16    = true;
        w->meta.char_count_utf16 = 0u;
        w->meta.text             = (out_text.len > 0u) ? (const char *)out_text.data : "";
        w->meta.text_size        = (uint32_t)out_text.len;
        w->meta.spans            = spans;
        w->meta.span_count       = span_count;
        w->meta.footnotes        = fn_in;
        w->meta.footnote_count   = (uint16_t)w->col.fn_count;
        w->meta.images           = img_in;
        w->meta.image_count      = (uint16_t)w->col.img_count;

        ikb_alloc_t ikb_alloc = make_hal_ikb_alloc(hal);
        ikb_err_t ierr = ikc_write(&w->dst_io, &w->meta, emit_ikc_image_cb, &ectx,
                                   &ikb_alloc, &w->out_hdr);
        bool closed_ok = close_file_io(&w->fio);
        if (ierr != IKB_OK) {
            rc = map_ikb_err(ierr);
            (void)remove(w->tmp_path);
        } else if (!closed_ok || !commit_ikb_tmp_file(w->tmp_path, w->ikc_path, w->bak_path)) {
            rc = WR_ERR_STORAGE;
            (void)remove(w->tmp_path);
        }
    }

    wr_free(hal, img_in);
    wr_free(hal, fn_in);
    wr_free(hal, spans);
    wr_buf_free(&out_text);

    if (rc == WR_OK) {
        /* D1: Preserve .wrz, clean obsolete .wrc / .wrt / .wrt.bak */
        remove_obsolete_wrc_wrt(client, &w->book, uid, w->aux_path, sizeof(w->aux_path));
    }
    return rc;
}

wr_err_t wr_raw_chapter_unpack_to_ikc(wr_client_t *client, const wr_book_t *book, int32_t uid) {
    if (!client || !book || !book->book_id[0] || uid < 0) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(client)) return WR_ERR_NOT_LOGGED_IN;

    unpack_work_t *w = (unpack_work_t *)wr_alloc(&client->hal, sizeof(*w));
    if (!w) return WR_ERR_NOMEM;
    memset(w, 0, sizeof(*w));

    if (!normalize_book_format(book, &w->book)) {
        wr_free(&client->hal, w);
        return WR_ERR_INVALID_ARG;
    }

    uint32_t wrz_bytes = 0u, wrz_crc = 0u;
    wr_err_t rc = wr_raw_chapter_stat(client, &w->book, uid, &wrz_bytes, &wrz_crc);
    if (rc == WR_OK) {
        rc = wr_store_chapter_path(client, &w->book, uid, "ikc", w->ikc_path, sizeof(w->ikc_path));
    }
    if (rc == WR_OK) {
        snprintf(w->tmp_path, sizeof(w->tmp_path), "%s.tmp", w->ikc_path);
        snprintf(w->bak_path, sizeof(w->bak_path), "%s.bak", w->ikc_path);

        w->col.client = client;
        wr_buf_init(&w->col.raw_text, &client->hal, IKB_DEFAULT_MAX_TEXT_BYTES);

        if (w->book.format == WR_FORMAT_TXT) {
            rc = wr_raw_chapter_read_text(client, &w->book, uid, on_collect_text, &w->col);
        } else {
            wr_reader_t reader = {
                .on_raw   = NULL,
                .on_text  = on_collect_text,
                .on_image = on_collect_image,
                .ctx      = &w->col
            };
            rc = wr_unpack_raw_chapter(client, &w->book, uid, &reader, on_collect_element, false);
        }

        if (w->col.oom) rc = WR_ERR_NOMEM;
        if (rc == WR_OK) {
            rc = write_collector_to_ikc(client, w, uid, IKC_IMG_SRC_CACHE);
        }
        collector_free(&w->col);
    }

    wr_free(&client->hal, w);
    return rc;
}

typedef struct {
    int32_t target_uid;
    bool    found;
} epub_uid_find_t;

static bool on_verify_epub_uid_match(int32_t verified_uid, void *ctx) {
    epub_uid_find_t *f = (epub_uid_find_t *)ctx;
    if (verified_uid == f->target_uid) {
        f->found = true;
    }
    return true;
}

wr_err_t wr_offline_epub_to_ikc(wr_client_t *client, const wr_book_t *book, int32_t uid) {
    if (!client || !book || !book->book_id[0] || uid < 0) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(client)) return WR_ERR_NOT_LOGGED_IN;

    unpack_work_t *w = (unpack_work_t *)wr_alloc(&client->hal, sizeof(*w));
    if (!w) return WR_ERR_NOMEM;
    memset(w, 0, sizeof(*w));

    if (!normalize_book_format(book, &w->book)) {
        wr_free(&client->hal, w);
        return WR_ERR_INVALID_ARG;
    }

    epub_uid_find_t fctx = { .target_uid = uid, .found = false };
    wr_err_t rc = wr_offline_verify_archive(client, &w->book, -1, on_verify_epub_uid_match, &fctx);
    if (rc == WR_OK && !fctx.found) {
        rc = WR_ERR_ARCHIVE;
    }
    if (rc == WR_OK) {
        rc = wr_store_chapter_path(client, &w->book, uid, "ikc", w->ikc_path, sizeof(w->ikc_path));
    }
    if (rc == WR_OK) {
        snprintf(w->tmp_path, sizeof(w->tmp_path), "%s.tmp", w->ikc_path);
        snprintf(w->bak_path, sizeof(w->bak_path), "%s.bak", w->ikc_path);

        w->col.client = client;
        wr_buf_init(&w->col.raw_text, &client->hal, IKB_DEFAULT_MAX_TEXT_BYTES);

        wr_reader_t reader = {
            .on_raw   = NULL,
            .on_text  = on_collect_text,
            .on_image = on_collect_image,
            .ctx      = &w->col
        };
        rc = wr_epub_read_chapter(client, &w->book, uid, &reader, on_collect_element);
        if (w->col.oom) rc = WR_ERR_NOMEM;
        if (rc == WR_OK) {
            /* Preserves <vdir>/book.epub; only cleans obsolete .wrc / .wrt* */
            rc = write_collector_to_ikc(client, w, uid, IKC_IMG_SRC_EPUB);
        }
        collector_free(&w->col);
    }

    wr_free(&client->hal, w);
    return rc;
}

wr_err_t wr_offline_wrc_to_ikc(wr_client_t *client, const wr_book_t *book, int32_t uid) {
    if (!client || !book || !book->book_id[0] || uid < 0) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(client)) return WR_ERR_NOT_LOGGED_IN;

    unpack_work_t *w = (unpack_work_t *)wr_alloc(&client->hal, sizeof(*w));
    if (!w) return WR_ERR_NOMEM;
    memset(w, 0, sizeof(*w));

    if (!normalize_book_format(book, &w->book)) {
        wr_free(&client->hal, w);
        return WR_ERR_INVALID_ARG;
    }

    wr_err_t rc = wr_offline_verify_archive(client, &w->book, uid, NULL, NULL);
    if (rc == WR_OK) {
        rc = wr_store_chapter_path(client, &w->book, uid, "ikc", w->ikc_path, sizeof(w->ikc_path));
    }
    if (rc == WR_OK) {
        snprintf(w->tmp_path, sizeof(w->tmp_path), "%s.tmp", w->ikc_path);
        snprintf(w->bak_path, sizeof(w->bak_path), "%s.bak", w->ikc_path);

        w->col.client = client;
        wr_buf_init(&w->col.raw_text, &client->hal, IKB_DEFAULT_MAX_TEXT_BYTES);

        wr_reader_t reader = {
            .on_raw   = NULL,
            .on_text  = on_collect_text,
            .on_image = on_collect_image,
            .ctx      = &w->col
        };
        rc = wr_offline_read_chapter(client, &w->book, uid, &reader, on_collect_element);
        if (w->col.oom) rc = WR_ERR_NOMEM;
        if (rc == WR_OK) {
            rc = write_collector_to_ikc(client, w, uid, IKC_IMG_SRC_WRC);
        }
        collector_free(&w->col);
    }

    wr_free(&client->hal, w);
    return rc;
}

/* ============================================================================
 * Online Missing-Image Repair (integration-weread.md §2.4)
 * ========================================================================== */

typedef struct {
    wr_book_t        book;
    char             ikc_path[WR_PATH_CAP];
    wr_file_io_ctx_t fio;
    ikb_io_t         io;
    ikc_reader_t     cr;
} repair_work_t;

wr_err_t wr_ikc_repair_missing_images(wr_client_t *client, const wr_book_t *book,
                                      const wr_chapter_t *chapter) {
    if (!client || !book || !book->book_id[0] || !chapter || chapter->chapter_uid < 0) {
        return WR_ERR_INVALID_ARG;
    }
    if (!wr_client_is_logged_in(client)) return WR_ERR_NOT_LOGGED_IN;

    repair_work_t *rw = (repair_work_t *)wr_alloc(&client->hal, sizeof(*rw));
    if (!rw) return WR_ERR_NOMEM;
    memset(rw, 0, sizeof(*rw));

    if (!normalize_book_format(book, &rw->book)) {
        wr_free(&client->hal, rw);
        return WR_ERR_INVALID_ARG;
    }

    int32_t uid = chapter->chapter_uid;
    wr_err_t rc = wr_store_chapter_path(client, &rw->book, uid, "ikc",
                                        rw->ikc_path, sizeof(rw->ikc_path));
    if (rc != WR_OK) {
        wr_free(&client->hal, rw);
        return rc;
    }

    /* Fast skip if standalone .ikc is already valid and has zero missing images */
    struct stat st;
    if (stat(rw->ikc_path, &st) == 0 && S_ISREG(st.st_mode)) {
        if (open_file_ro(rw->ikc_path, &rw->fio, &rw->io) == WR_OK) {
            ikb_err_t ierr = ikc_open(&rw->cr, &rw->io, NULL);
            close_file_io(&rw->fio);
            if (ierr == IKB_OK &&
                rw->cr.hdr.chapter_uid == (uint32_t)uid &&
                (rw->cr.hdr.flags & IKC_FLAG_HAS_MISSING_IMAGES) == 0u) {
                wr_free(&client->hal, rw);
                return WR_OK;
            }
        }
    }

    /* Warm cache/img/ from local .wrz without re-downloading chapter body if valid;
     * falls back to wr_raw_chapter_save if .wrz is absent or damaged. */
    rc = wr_raw_chapter_warm_images(client, &rw->book, chapter);
    if (rc == WR_ERR_STORAGE || rc == WR_ERR_ARCHIVE) {
        rc = wr_raw_chapter_save(client, &rw->book, chapter);
    }
    wr_free(&client->hal, rw);
    if (rc != WR_OK) return rc;

    return wr_raw_chapter_unpack_to_ikc(client, book, uid);
}

/* ============================================================================
 * Non-Blocking Chapter Resolver & Background Offline Materializer (§2.2, §6.2)
 * ========================================================================== */

typedef struct {
    wr_book_t           book;
    char                ikc_path[WR_PATH_CAP];
    char                ikb_path[WR_PATH_CAP];
    char                epub_path[WR_PATH_CAP];
    char                wrc_path[WR_PATH_CAP];
    char                wrz_path[WR_PATH_CAP];
    struct stat         st;
    wr_file_io_ctx_t    fio;
    ikb_io_t            io;
    ikc_reader_t        cr;
    ikb_reader_t        br;
    ikb_chapter_entry_t entry;
} resolve_work_t;

static bool on_epub_catalog_find_uid(const wr_chapter_t *ch, void *ctx) {
    epub_uid_find_t *f = (epub_uid_find_t *)ctx;
    if (ch->chapter_uid == f->target_uid) {
        f->found = true;
    }
    return true;
}

/* Fast 22 B EOCD header check for .wrc (< 1 ms, no central-dir scan or decompression) */
static wr_err_t fast_probe_wrc(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) {
        return (errno == ENOENT) ? WR_OK : WR_ERR_STORAGE;
    }
    if (!S_ISREG(st.st_mode)) return WR_ERR_STORAGE;
    if (st.st_size < 22 || st.st_size > (off_t)INT32_MAX) return WR_ERR_ARCHIVE;

    FILE *fp = fopen(path, "rb");
    if (!fp) return WR_ERR_STORAGE;
    uint8_t eocd[22];
    bool seek_ok = (fseek(fp, -22L, SEEK_END) == 0);
    size_t got   = seek_ok ? fread(eocd, 1u, 22u, fp) : 0u;
    bool io_err  = ferror(fp) != 0;
    fclose(fp);
    if (!seek_ok || io_err) return WR_ERR_STORAGE;
    if (got != 22u) return WR_ERR_ARCHIVE;
    if (eocd[0] != 0x50u || eocd[1] != 0x4Bu || eocd[2] != 0x05u || eocd[3] != 0x06u) {
        return WR_ERR_ARCHIVE;
    }
    return WR_OK;
}

/* Fast 16 B WRZ1 header + file-length sanity check (< 1 ms, no payload scan) */
static wr_err_t fast_probe_wrz(const char *path, wr_book_format_t fmt, int32_t uid) {
    struct stat st;
    if (stat(path, &st) != 0) {
        return (errno == ENOENT) ? WR_OK : WR_ERR_STORAGE;
    }
    if (!S_ISREG(st.st_mode)) return WR_ERR_STORAGE;
    if (st.st_size < 21) return WR_ERR_ARCHIVE;

    FILE *fp = fopen(path, "rb");
    if (!fp) return WR_ERR_STORAGE;
    uint8_t hdr[16];
    size_t got  = fread(hdr, 1u, 16u, fp);
    bool io_err = ferror(fp) != 0;
    fclose(fp);
    if (io_err) return WR_ERR_STORAGE;
    if (got != 16u || memcmp(hdr, "WRZ1", 4u) != 0) return WR_ERR_ARCHIVE;

    int32_t stored_uid   = (int32_t)((uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                                     ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24));
    uint16_t key_len     = (uint16_t)((uint16_t)hdr[10] | ((uint16_t)hdr[11] << 8));
    uint32_t payload_len = (uint32_t)hdr[12] | ((uint32_t)hdr[13] << 8) |
                           ((uint32_t)hdr[14] << 16) | ((uint32_t)hdr[15] << 24);
    uint64_t expected_sz = 16ull + (uint64_t)key_len + (uint64_t)payload_len + 4ull;

    if (stored_uid != uid ||
        hdr[8] != (uint8_t)fmt ||
        hdr[9] != (uint8_t)(key_len != 0u) ||
        key_len >= 256u ||
        payload_len == 0u ||
        (uint64_t)st.st_size != expected_sz) {
        return WR_ERR_ARCHIVE;
    }
    return WR_OK;
}

static void fill_resolved_from_ikc(wr_ikc_resolved_t *out, wr_ikc_source_t src,
                                   const char *path, const ikc_reader_t *cr) {
    out->source           = src;
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->base_offset      = cr->base_offset;
    out->slice_size       = cr->slice_size;
    out->chapter_uid      = cr->hdr.chapter_uid;
    out->ikc_flags        = cr->hdr.flags;
    out->text_raw_size    = cr->hdr.text_raw_size;
    out->char_count_utf16 = cr->hdr.char_count_utf16;
    out->image_count      = cr->hdr.image_count;
}

wr_err_t wr_ikb_resolve_chapter(wr_client_t *client, const wr_book_t *book,
                                int32_t uid, wr_ikc_resolved_t *out) {
    if (!client || !book || !book->book_id[0] || uid < 0 || !out) {
        return WR_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->source      = WR_IKC_MISSING;
    out->chapter_uid = (uint32_t)uid;

    if (!wr_client_is_logged_in(client)) return WR_ERR_NOT_LOGGED_IN;
    if (!client->cache_dir[0]) return WR_ERR_STORAGE;

    resolve_work_t *rw = (resolve_work_t *)wr_alloc(&client->hal, sizeof(*rw));
    if (!rw) return WR_ERR_NOMEM;
    memset(rw, 0, sizeof(*rw));

    if (!normalize_book_format(book, &rw->book)) {
        wr_free(&client->hal, rw);
        return WR_ERR_INVALID_ARG;
    }

    wr_err_t rc = wr_store_chapter_path(client, &rw->book, uid, "ikc",
                                        rw->ikc_path, sizeof(rw->ikc_path));
    if (rc == WR_OK) rc = wr_ikb_book_path(client, &rw->book, rw->ikb_path, sizeof(rw->ikb_path));
    if (rc == WR_OK) rc = wr_epub_path(client, &rw->book, rw->epub_path, sizeof(rw->epub_path));
    if (rc == WR_OK) rc = wr_store_chapter_path(client, &rw->book, uid, "wrc",
                                                rw->wrc_path, sizeof(rw->wrc_path));
    if (rc == WR_OK) rc = wr_store_chapter_path(client, &rw->book, uid, "wrz",
                                                rw->wrz_path, sizeof(rw->wrz_path));
    if (rc != WR_OK) {
        wr_free(&client->hal, rw);
        return rc;
    }

    /* 1. Standalone <uid>[t].ikc (immediately ready) */
    if (stat(rw->ikc_path, &rw->st) == 0) {
        if (!S_ISREG(rw->st.st_mode)) {
            wr_free(&client->hal, rw);
            return WR_ERR_STORAGE;
        }
        rc = open_file_ro(rw->ikc_path, &rw->fio, &rw->io);
        if (rc != WR_OK) {
            wr_free(&client->hal, rw);
            return rc;
        }
        ikb_err_t ierr = ikc_open(&rw->cr, &rw->io, NULL);
        close_file_io(&rw->fio);
        if (ierr != IKB_OK) {
            wr_free(&client->hal, rw);
            return map_ikb_err(ierr);
        }
        if (rw->cr.hdr.chapter_uid != (uint32_t)uid) {
            wr_free(&client->hal, rw);
            return WR_ERR_ARCHIVE;
        }
        fill_resolved_from_ikc(out, WR_IKC_SRC_IKC, rw->ikc_path, &rw->cr);
        wr_free(&client->hal, rw);
        return WR_OK;
    } else if (errno != ENOENT) {
        wr_free(&client->hal, rw);
        return WR_ERR_STORAGE;
    }

    /* 2. Non-missing slice inside <vdir>/book.ikb (immediately ready) */
    if (stat(rw->ikb_path, &rw->st) == 0) {
        if (!S_ISREG(rw->st.st_mode)) {
            wr_free(&client->hal, rw);
            return WR_ERR_STORAGE;
        }
        rc = open_file_ro(rw->ikb_path, &rw->fio, &rw->io);
        if (rc != WR_OK) {
            wr_free(&client->hal, rw);
            return rc;
        }
        ikb_err_t ierr = ikb_open(&rw->br, &rw->io, NULL);
        if (ierr != IKB_OK) {
            close_file_io(&rw->fio);
            wr_free(&client->hal, rw);
            return map_ikb_err(ierr);
        }
        uint32_t ch_idx = 0u;
        ierr = ikb_find_chapter_by_uid(&rw->br, (uint32_t)uid, &ch_idx, &rw->entry);
        if (ierr == IKB_OK && !ikb_chapter_entry_is_missing(&rw->entry)) {
            ierr = ikb_open_chapter(&rw->br, ch_idx, &rw->cr);
            close_file_io(&rw->fio);
            if (ierr != IKB_OK) {
                wr_free(&client->hal, rw);
                return map_ikb_err(ierr);
            }
            fill_resolved_from_ikc(out, WR_IKC_SRC_BOOK_IKB, rw->ikb_path, &rw->cr);
            wr_free(&client->hal, rw);
            return WR_OK;
        }
        close_file_io(&rw->fio);
        if (ierr != IKB_OK && ierr != IKB_ERR_NOT_FOUND) {
            wr_free(&client->hal, rw);
            return map_ikb_err(ierr);
        }
    } else if (errno != ENOENT) {
        wr_free(&client->hal, rw);
        return WR_ERR_STORAGE;
    }

    /* 3. Pending legacy <vdir>/book.epub (§2.2 step 3: non-blocking index probe) */
    if (stat(rw->epub_path, &rw->st) == 0) {
        rc = fast_probe_wrc(rw->epub_path);
        if (rc != WR_OK) {
            wr_free(&client->hal, rw);
            return rc;
        }
        epub_uid_find_t fctx = { .target_uid = uid, .found = false };
        rc = wr_epub_catalog(client, &rw->book, on_epub_catalog_find_uid, &fctx);
        if (rc != WR_OK) {
            wr_free(&client->hal, rw);
            return rc;
        }
        if (fctx.found) {
            out->source = WR_IKC_PENDING_EPUB;
            snprintf(out->path, sizeof(out->path), "%s", rw->epub_path);
            wr_free(&client->hal, rw);
            return WR_OK;
        }
    } else if (errno != ENOENT) {
        wr_free(&client->hal, rw);
        return WR_ERR_STORAGE;
    }

    /* 4. Pending legacy <uid>[t].wrc (non-blocking: signals background migration) */
    if (stat(rw->wrc_path, &rw->st) == 0) {
        rc = fast_probe_wrc(rw->wrc_path);
        if (rc != WR_OK) {
            wr_free(&client->hal, rw);
            return rc;
        }
        out->source = WR_IKC_PENDING_WRC;
        snprintf(out->path, sizeof(out->path), "%s", rw->wrc_path);
        wr_free(&client->hal, rw);
        return WR_OK;
    } else if (errno != ENOENT) {
        wr_free(&client->hal, rw);
        return WR_ERR_STORAGE;
    }

    /* 5. Pending raw <uid>[t].wrz (non-blocking: signals background unpack) */
    if (stat(rw->wrz_path, &rw->st) == 0) {
        rc = fast_probe_wrz(rw->wrz_path, rw->book.format, uid);
        if (rc != WR_OK) {
            wr_free(&client->hal, rw);
            return rc;
        }
        out->source = WR_IKC_PENDING_WRZ;
        snprintf(out->path, sizeof(out->path), "%s", rw->wrz_path);
        wr_free(&client->hal, rw);
        return WR_OK;
    } else if (errno != ENOENT) {
        wr_free(&client->hal, rw);
        return WR_ERR_STORAGE;
    }

    /* 6. Not cached locally */
    wr_free(&client->hal, rw);
    return WR_OK;
}

/* ============================================================================
 * Single-Pass Batch Chapter Status Query (O(N log N), 1 book.ikb open/scan)
 * ========================================================================== */

typedef struct {
    int32_t uid;
    size_t  out_idx;
} batch_uid_map_t;

typedef struct {
    const ikb_io_t       *inner;
    wr_ikb_batch_stats_t *stats;
    uint64_t              index_offset;
    uint64_t              index_end;
    bool                  have_header;
} batch_ikb_io_ctx_t;

typedef struct {
    const batch_uid_map_t   *sorted;
    size_t                   sorted_count;
    wr_ikc_chapter_status_t *prov;
    uint8_t                 *resolved;
    size_t                  *unresolved_count;
} batch_scan_ctx_t;

typedef struct {
    wr_book_t            book;
    char                 path[WR_PATH_CAP];
    struct stat          st;
    wr_file_io_ctx_t     fio;
    ikb_io_t             io;
    ikb_io_t             counting_io;
    batch_ikb_io_ctx_t   count_ctx;
    ikc_reader_t         cr;
    ikb_reader_t         br;
    wr_ikb_batch_stats_t stats;
    batch_scan_ctx_t     scan_ctx;
} batch_work_t;

static bool uid_map_less(const batch_uid_map_t *a, const batch_uid_map_t *b) {
    return (a->uid < b->uid) || (a->uid == b->uid && a->out_idx < b->out_idx);
}

/* Iterative O(N log N) heapsort: zero recursion, < 64 B stack */
static void heapsort_uid_map(batch_uid_map_t *a, size_t n) {
    if (n < 2u) return;
    size_t start = n / 2u;
    size_t end   = n;
    while (end > 1u) {
        if (start > 0u) {
            start--;
        } else {
            end--;
            batch_uid_map_t tmp = a[end];
            a[end] = a[0];
            a[0]   = tmp;
        }
        size_t root = start;
        while (root * 2u + 1u < end) {
            size_t child = root * 2u + 1u;
            if (child + 1u < end && uid_map_less(&a[child], &a[child + 1u])) {
                child++;
            }
            if (uid_map_less(&a[root], &a[child])) {
                batch_uid_map_t tmp = a[root];
                a[root]  = a[child];
                a[child] = tmp;
                root = child;
            } else {
                break;
            }
        }
    }
}

static size_t find_uid_map_first(const batch_uid_map_t *sorted, size_t n, int32_t uid) {
    size_t lo = 0u;
    size_t hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (sorted[mid].uid < uid) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static ikb_err_t batch_io_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    batch_ikb_io_ctx_t *c = (batch_ikb_io_ctx_t *)ctx;
    if (!c || !c->inner || !c->inner->read_at) return IKB_ERR_INVALID_ARG;
    if (c->stats) {
        if (!c->have_header && offset == 0ull && n == IKB_HEADER_SIZE) {
            c->stats->book_ikb_header_reads++;
        } else if (c->have_header &&
                   offset >= c->index_offset &&
                   offset <= c->index_end &&
                   (uint64_t)n <= c->index_end - offset) {
            c->stats->book_ikb_index_reads++;
        }
    }
    return c->inner->read_at(c->inner->ctx, offset, buf, n);
}

static ikb_err_t batch_io_get_size(void *ctx, uint64_t *out_size) {
    batch_ikb_io_ctx_t *c = (batch_ikb_io_ctx_t *)ctx;
    if (!c || !c->inner || !c->inner->get_size) return IKB_ERR_INVALID_ARG;
    return c->inner->get_size(c->inner->ctx, out_size);
}

static void on_batch_index_entry(uint32_t index, const ikb_chapter_entry_t *entry, void *ctx) {
    (void)index;
    batch_scan_ctx_t *sc = (batch_scan_ctx_t *)ctx;
    if (!entry || ikb_chapter_entry_is_missing(entry) || entry->chapter_uid > (uint32_t)INT32_MAX) {
        return;
    }
    int32_t uid = (int32_t)entry->chapter_uid;
    size_t pos  = find_uid_map_first(sc->sorted, sc->sorted_count, uid);
    while (pos < sc->sorted_count && sc->sorted[pos].uid == uid) {
        size_t out_idx = sc->sorted[pos].out_idx;
        if (sc->resolved[out_idx] == 0u) {
            wr_ikc_chapter_status_t *st = &sc->prov[out_idx];
            st->source        = WR_IKC_SRC_BOOK_IKB;
            st->err           = WR_OK;
            st->ikc_flags     = entry->flags;
            st->slice_size    = entry->size;
            st->text_raw_size = entry->text_raw_size;
            st->image_count   = entry->image_count;
            sc->resolved[out_idx] = 2u; /* tentative until full book.ikb index verification passes */
            (*sc->unresolved_count)--;
        }
        pos++;
    }
}

static bool on_batch_epub_chapter(const wr_chapter_t *ch, void *ctx) {
    batch_scan_ctx_t *sc = (batch_scan_ctx_t *)ctx;
    if (!ch || ch->chapter_uid < 0) return true;
    size_t pos = find_uid_map_first(sc->sorted, sc->sorted_count, ch->chapter_uid);
    while (pos < sc->sorted_count && sc->sorted[pos].uid == ch->chapter_uid) {
        size_t out_idx = sc->sorted[pos].out_idx;
        if (sc->resolved[out_idx] == 0u) {
            sc->resolved[out_idx] = 2u; /* tentative match until catalog parse finishes */
        }
        pos++;
    }
    return true;
}

static void reset_batch_output_on_error(wr_ikc_chapter_status_t *out_status,
                                        const int32_t *uids, size_t count,
                                        wr_err_t err) {
    if (!out_status || count == 0u) return;
    memset(out_status, 0, count * sizeof(*out_status));
    for (size_t i = 0u; i < count; ++i) {
        out_status[i].uid    = uids ? uids[i] : -1;
        out_status[i].source = WR_IKC_MISSING;
        out_status[i].err    = err;
    }
}

#define CH_IDX_HAS_IKC  0x01u
#define CH_IDX_HAS_WRC  0x02u
#define CH_IDX_HAS_WRZ  0x04u

typedef struct {
    int32_t uid;
    uint8_t flags;
} ch_dir_entry_t;

typedef struct {
    bool            valid;
    bool            dir_absent;
    ch_dir_entry_t *entries;
    size_t          count;
    size_t          cap;
} ch_dir_index_t;

static void ch_dir_index_free(const wr_hal_t *hal, ch_dir_index_t *idx) {
    if (!idx) return;
    wr_free(hal, idx->entries);
    idx->entries    = NULL;
    idx->count      = 0u;
    idx->cap        = 0u;
    idx->valid      = false;
    idx->dir_absent = false;
}

static bool ch_dir_parse_bucket(const char *name, long *bucket_out) {
    if (!name || name[0] < '0' || name[0] > '9') return false;
    if (name[0] == '0' && name[1] != '\0') return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(name, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < 0L) return false;
    *bucket_out = v;
    return true;
}

static bool ch_dir_parse_file(const char *name, bool expect_txt, long expected_bucket,
                              int32_t *uid_out, uint8_t *flag_out) {
    if (!name || name[0] < '0' || name[0] > '9') return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(name, &end, 10);
    if (errno != 0 || end == name || v < 0L || v > INT32_MAX) return false;
    if (name[0] == '0' && end != name + 1) return false;
    if (v / 256L != expected_bucket) return false;

    uint8_t flag = 0u;
    if (expect_txt) {
        if (strcmp(end, "t.ikc") == 0)      flag = CH_IDX_HAS_IKC;
        else if (strcmp(end, "t.wrc") == 0) flag = CH_IDX_HAS_WRC;
        else if (strcmp(end, "t.wrz") == 0) flag = CH_IDX_HAS_WRZ;
        else return false;
    } else {
        if (strcmp(end, ".ikc") == 0)      flag = CH_IDX_HAS_IKC;
        else if (strcmp(end, ".wrc") == 0) flag = CH_IDX_HAS_WRC;
        else if (strcmp(end, ".wrz") == 0) flag = CH_IDX_HAS_WRZ;
        else return false;
    }
    *uid_out  = (int32_t)v;
    *flag_out = flag;
    return true;
}

static bool ch_dir_index_push(const wr_hal_t *hal, ch_dir_index_t *idx,
                              int32_t uid, uint8_t flag) {
    if (idx->count >= idx->cap) {
        size_t ncap = (idx->cap == 0u) ? 32u : (idx->cap * 2u);
        if (ncap > SIZE_MAX / sizeof(ch_dir_entry_t)) return false;
        ch_dir_entry_t *ne = (ch_dir_entry_t *)wr_alloc(hal, ncap * sizeof(*ne));
        if (!ne) return false;
        if (idx->count > 0u) {
            memcpy(ne, idx->entries, idx->count * sizeof(*ne));
        }
        wr_free(hal, idx->entries);
        idx->entries = ne;
        idx->cap     = ncap;
    }
    idx->entries[idx->count].uid   = uid;
    idx->entries[idx->count].flags = flag;
    idx->count++;
    return true;
}

static void heapsort_ch_dir_entries(ch_dir_entry_t *a, size_t n) {
    if (n < 2u) return;
    for (size_t start = n / 2u; start > 0u; ) {
        start--;
        size_t root = start;
        while (root * 2u + 1u < n) {
            size_t child = root * 2u + 1u;
            if (child + 1u < n && a[child].uid < a[child + 1u].uid) {
                child++;
            }
            if (a[root].uid < a[child].uid) {
                ch_dir_entry_t tmp = a[root];
                a[root]  = a[child];
                a[child] = tmp;
                root = child;
            } else {
                break;
            }
        }
    }
    for (size_t end = n - 1u; end > 0u; --end) {
        ch_dir_entry_t tmp = a[end];
        a[end] = a[0];
        a[0]   = tmp;
        size_t root = 0u;
        while (root * 2u + 1u < end) {
            size_t child = root * 2u + 1u;
            if (child + 1u < end && a[child].uid < a[child + 1u].uid) {
                child++;
            }
            if (a[root].uid < a[child].uid) {
                ch_dir_entry_t tmp2 = a[root];
                a[root]  = a[child];
                a[child] = tmp2;
                root = child;
            } else {
                break;
            }
        }
    }
}

static uint8_t ch_dir_index_flags(const ch_dir_index_t *idx, int32_t uid) {
    if (!idx || !idx->valid || idx->count == 0u) return 0u;
    size_t lo = 0u;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (idx->entries[mid].uid < uid) {
            lo = mid + 1u;
        } else if (idx->entries[mid].uid > uid) {
            hi = mid;
        } else {
            return idx->entries[mid].flags;
        }
    }
    return 0u;
}

typedef struct {
    char cdir[WR_PATH_CAP];
    char bpath[WR_PATH_CAP];
} ch_dir_scan_paths_t;

static void build_chapter_dir_index(wr_client_t *client, const wr_book_t *book,
                                    ch_dir_index_t *idx) {
    memset(idx, 0, sizeof(*idx));
    const wr_hal_t *hal = &client->hal;

    ch_dir_scan_paths_t *sp = (ch_dir_scan_paths_t *)wr_alloc(hal, sizeof(*sp));
    if (!sp) return;

    if (wr_store_version_dir(client, book, sp->cdir, sizeof(sp->cdir)) != WR_OK) {
        wr_free(hal, sp);
        return;
    }
    size_t vlen = strlen(sp->cdir);
    /* Guarantee wr_store_chapter_path("<vdir>/chapters/<bucket>/<uid>t.<ext>") fits in WR_PATH_CAP */
    if (vlen + 48u >= WR_PATH_CAP) {
        wr_free(hal, sp);
        return;
    }
    memcpy(sp->cdir + vlen, "/chapters", 10u);

    DIR *root = opendir(sp->cdir);
    if (!root) {
        if (errno == ENOENT) {
            idx->valid      = true;
            idx->dir_absent = true;
        }
        wr_free(hal, sp);
        return;
    }

    bool expect_txt = (book->format == WR_FORMAT_TXT);
    bool ok = true;
    struct dirent *bde;
    while ((bde = readdir(root)) != NULL) {
        if (bde->d_name[0] == '.') continue;
        long bucket = -1L;
        if (!ch_dir_parse_bucket(bde->d_name, &bucket)) continue;
        int bn = snprintf(sp->bpath, sizeof(sp->bpath), "%s/%s", sp->cdir, bde->d_name);
        if (bn <= 0 || (size_t)bn >= sizeof(sp->bpath)) {
            ok = false;
            break;
        }
        DIR *bdir = opendir(sp->bpath);
        if (!bdir) {
            if (errno != ENOENT) {
                /* Preserve exact non-ENOENT error propagation by falling back to per-UID stat(). */
                ok = false;
                break;
            }
            continue;
        }
        struct dirent *fde;
        while ((fde = readdir(bdir)) != NULL) {
            int32_t uid = -1;
            uint8_t flag = 0u;
            if (!ch_dir_parse_file(fde->d_name, expect_txt, bucket, &uid, &flag)) continue;
            if (!ch_dir_index_push(hal, idx, uid, flag)) {
                ok = false;
                break;
            }
        }
        closedir(bdir);
        if (!ok) break;
    }
    closedir(root);
    wr_free(hal, sp);

    if (!ok) {
        ch_dir_index_free(hal, idx);
        return;
    }

    if (idx->count > 1u) {
        heapsort_ch_dir_entries(idx->entries, idx->count);
        size_t w = 0u;
        for (size_t r = 0u; r < idx->count; ++r) {
            if (w > 0u && idx->entries[w - 1u].uid == idx->entries[r].uid) {
                idx->entries[w - 1u].flags |= idx->entries[r].flags;
            } else {
                idx->entries[w++] = idx->entries[r];
            }
        }
        idx->count = w;
    }
    idx->valid = true;
}

static wr_err_t resolve_chapters_batch_impl(wr_client_t *client, const wr_book_t *book,
                                            const int32_t *uids, size_t count,
                                            const ikb_io_t *book_ikb_io_override,
                                            bool preserve_standalone,
                                            wr_ikc_chapter_status_t *out_status,
                                            wr_ikb_batch_stats_t *out_stats,
                                            wr_ikb_batch_report_t *out_report) {
    if (out_stats) memset(out_stats, 0, sizeof(*out_stats));
    if (out_report) memset(out_report, 0, sizeof(*out_report));
    if (!client || !book || !book->book_id[0]) return WR_ERR_INVALID_ARG;
    if (count > 0u && (!uids || !out_status)) return WR_ERR_INVALID_ARG;
    if (book_ikb_io_override &&
        (!book_ikb_io_override->read_at || !book_ikb_io_override->get_size)) {
        return WR_ERR_INVALID_ARG;
    }
    for (size_t i = 0u; i < count; ++i) {
        if (uids[i] < 0) return WR_ERR_INVALID_ARG;
    }

    if (!wr_client_is_logged_in(client)) {
        reset_batch_output_on_error(out_status, uids, count, WR_ERR_NOT_LOGGED_IN);
        return WR_ERR_NOT_LOGGED_IN;
    }
    if (!client->cache_dir[0]) {
        reset_batch_output_on_error(out_status, uids, count, WR_ERR_STORAGE);
        return WR_ERR_STORAGE;
    }

    const wr_hal_t *hal = &client->hal;
    batch_work_t *bw = (batch_work_t *)wr_alloc(hal, sizeof(*bw));
    if (!bw) {
        reset_batch_output_on_error(out_status, uids, count, WR_ERR_NOMEM);
        return WR_ERR_NOMEM;
    }
    memset(bw, 0, sizeof(*bw));

    if (!normalize_book_format(book, &bw->book)) {
        wr_free(hal, bw);
        reset_batch_output_on_error(out_status, uids, count, WR_ERR_INVALID_ARG);
        return WR_ERR_INVALID_ARG;
    }
    if (count == 0u) {
        wr_free(hal, bw);
        return WR_OK;
    }
    if (count > SIZE_MAX / sizeof(wr_ikc_chapter_status_t) ||
        count > SIZE_MAX / sizeof(batch_uid_map_t)) {
        wr_free(hal, bw);
        reset_batch_output_on_error(out_status, uids, count, WR_ERR_NOMEM);
        return WR_ERR_NOMEM;
    }
    reset_batch_output_on_error(out_status, uids, count, WR_OK);

    wr_ikc_chapter_status_t *prov =
        (wr_ikc_chapter_status_t *)wr_alloc(hal, count * sizeof(*prov));
    uint8_t *resolved = (uint8_t *)wr_alloc(hal, count);
    batch_uid_map_t *sorted =
        (batch_uid_map_t *)wr_alloc(hal, count * sizeof(*sorted));
    if (!prov || !resolved || !sorted) {
        wr_free(hal, sorted);
        wr_free(hal, resolved);
        wr_free(hal, prov);
        wr_free(hal, bw);
        reset_batch_output_on_error(out_status, uids, count, WR_ERR_NOMEM);
        return WR_ERR_NOMEM;
    }

    memset(prov, 0, count * sizeof(*prov));
    memset(resolved, 0, count);
    for (size_t i = 0u; i < count; ++i) {
        prov[i].uid        = uids[i];
        prov[i].source     = WR_IKC_MISSING;
        prov[i].err        = WR_OK;
        sorted[i].uid      = uids[i];
        sorted[i].out_idx  = i;
    }
    heapsort_uid_map(sorted, count);

    size_t unresolved = count;
    size_t standalone_resolved = 0u;
    wr_ikb_batch_report_t report;
    memset(&report, 0, sizeof(report));
    wr_err_t rc = WR_OK;

    /* Pre-index <vdir>/chapters/ once so large catalogs (1,000+ chapters) avoid
     * O(3*N) blind stat() syscalls on missing .ikc/.wrc/.wrz files. */
    ch_dir_index_t dir_idx;
    memset(&dir_idx, 0, sizeof(dir_idx));
    if (count >= 8u) {
        build_chapter_dir_index(client, &bw->book, &dir_idx);
    }

    /* 1. Standalone <uid>[t].ikc (highest priority, §2.2 step 1) */
    for (size_t i = 0u; i < count; ++i) {
        bw->stats.standalone_ikc_checks++;
        if (dir_idx.valid && (ch_dir_index_flags(&dir_idx, uids[i]) & CH_IDX_HAS_IKC) == 0u) {
            continue;
        }
        rc = wr_store_chapter_path(client, &bw->book, uids[i], "ikc",
                                   bw->path, sizeof(bw->path));
        if (rc != WR_OK) goto fail;

        if (stat(bw->path, &bw->st) == 0) {
            if (!S_ISREG(bw->st.st_mode)) {
                prov[i].err = WR_ERR_STORAGE;
                resolved[i] = 1u;
                unresolved--;
                standalone_resolved++;
                continue;
            }
            wr_err_t orc = open_file_ro(bw->path, &bw->fio, &bw->io);
            if (orc != WR_OK) {
                prov[i].err = orc;
                resolved[i] = 1u;
                unresolved--;
                standalone_resolved++;
                continue;
            }
            ikb_err_t ierr = ikc_open(&bw->cr, &bw->io, NULL);
            close_file_io(&bw->fio);
            if (ierr != IKB_OK) {
                prov[i].err = map_ikb_err(ierr);
            } else if (bw->cr.hdr.chapter_uid != (uint32_t)uids[i]) {
                prov[i].err = WR_ERR_ARCHIVE;
            } else {
                prov[i].source        = WR_IKC_SRC_IKC;
                prov[i].err           = WR_OK;
                prov[i].ikc_flags     = bw->cr.hdr.flags;
                prov[i].slice_size    = bw->cr.slice_size;
                prov[i].text_raw_size = bw->cr.hdr.text_raw_size;
                prov[i].image_count   = bw->cr.hdr.image_count;
            }
            resolved[i] = 1u;
            unresolved--;
            standalone_resolved++;
        } else if (errno != ENOENT) {
            prov[i].err = WR_ERR_STORAGE;
            resolved[i] = 1u;
            unresolved--;
            standalone_resolved++;
        }
    }
    report.standalone_resolved = standalone_resolved;

    /* 2. Single-open, single-pass <vdir>/book.ikb index scan (§2.2 step 2) */
    if (unresolved > 0u) {
        const ikb_io_t *inner_io = NULL;
        bool opened_file = false;
        wr_err_t ikb_err = WR_OK;

        if (book_ikb_io_override != NULL) {
            report.book_ikb_present = true;
            inner_io = book_ikb_io_override;
            bw->stats.book_ikb_opens++;
        } else {
            rc = wr_ikb_book_path(client, &bw->book, bw->path, sizeof(bw->path));
            if (rc != WR_OK) goto fail;

            if (stat(bw->path, &bw->st) == 0) {
                report.book_ikb_present = true;
                if (!S_ISREG(bw->st.st_mode)) {
                    ikb_err = WR_ERR_STORAGE;
                } else {
                    ikb_err = open_file_ro(bw->path, &bw->fio, &bw->io);
                    if (ikb_err == WR_OK) {
                        opened_file = true;
                        inner_io    = &bw->io;
                        bw->stats.book_ikb_opens++;
                    }
                }
            } else if (errno != ENOENT) {
                report.book_ikb_present = true;
                ikb_err = WR_ERR_STORAGE;
            }
        }

        if (ikb_err == WR_OK && inner_io != NULL) {
            bw->count_ctx.inner        = inner_io;
            bw->count_ctx.stats        = &bw->stats;
            bw->count_ctx.index_offset = 0ull;
            bw->count_ctx.index_end    = 0ull;
            bw->count_ctx.have_header  = false;

            memset(&bw->counting_io, 0, sizeof(bw->counting_io));
            bw->counting_io.read_at  = batch_io_read_at;
            bw->counting_io.get_size = batch_io_get_size;
            bw->counting_io.ctx      = &bw->count_ctx;

            ikb_err_t ierr = ikb_open(&bw->br, &bw->counting_io, NULL);
            if (ierr == IKB_OK) {
                bw->count_ctx.index_offset = bw->br.hdr.index_offset;
                bw->count_ctx.index_end    = bw->br.hdr.index_offset + (uint64_t)bw->br.hdr.index_size;
                bw->count_ctx.have_header  = true;

                bw->scan_ctx.sorted           = sorted;
                bw->scan_ctx.sorted_count     = count;
                bw->scan_ctx.prov             = prov;
                bw->scan_ctx.resolved         = resolved;
                bw->scan_ctx.unresolved_count = &unresolved;

                bw->stats.book_ikb_index_scans++;
                ierr = ikb_scan_index(&bw->br, on_batch_index_entry, &bw->scan_ctx);
            }

            if (opened_file) {
                close_file_io(&bw->fio);
            }

            if (ierr != IKB_OK) {
                ikb_err = map_ikb_err(ierr);
            } else {
                report.book_ikb_verified = true;
                for (size_t i = 0u; i < count; ++i) {
                    if (resolved[i] == 2u) {
                        resolved[i] = 1u;
                    }
                }
            }
        }

        if (ikb_err != WR_OK) {
            report.book_ikb_err      = ikb_err;
            report.book_ikb_verified = false;
            if (!preserve_standalone) {
                /* Strict transactional mode: discard ALL provisional results on error. */
                rc = ikb_err;
                goto fail;
            }
            /* Extended mode: discard ALL tentative book.ikb slices (resolved[i] == 2u)
             * and report ikb_err for every entry not independently resolved in Step 1. */
            for (size_t i = 0u; i < count; ++i) {
                if (resolved[i] != 1u) {
                    memset(&prov[i], 0, sizeof(prov[i]));
                    prov[i].uid    = uids[i];
                    prov[i].source = WR_IKC_MISSING;
                    prov[i].err    = ikb_err;
                }
            }
            unresolved = 0u;
        }
    }

    /* 3. Legacy <vdir>/book.epub (probed at most once for all unresolved UIDs, §2.2 step 3) */
    if (unresolved > 0u) {
        rc = wr_epub_path(client, &bw->book, bw->path, sizeof(bw->path));
        if (rc != WR_OK) goto fail;

        if (stat(bw->path, &bw->st) == 0) {
            wr_err_t erc = fast_probe_wrc(bw->path);
            if (erc == WR_OK) {
                bw->scan_ctx.sorted           = sorted;
                bw->scan_ctx.sorted_count     = count;
                bw->scan_ctx.prov             = prov;
                bw->scan_ctx.resolved         = resolved;
                bw->scan_ctx.unresolved_count = &unresolved;
                erc = wr_epub_catalog(client, &bw->book, on_batch_epub_chapter, &bw->scan_ctx);
            }
            if (erc == WR_OK) {
                for (size_t i = 0u; i < count; ++i) {
                    if (resolved[i] == 2u) {
                        prov[i].source = WR_IKC_PENDING_EPUB;
                        prov[i].err    = WR_OK;
                        resolved[i]    = 1u;
                        unresolved--;
                    }
                }
            } else {
                for (size_t i = 0u; i < count; ++i) {
                    if (resolved[i] != 1u) {
                        prov[i].source = WR_IKC_MISSING;
                        prov[i].err    = erc;
                        resolved[i]    = 1u;
                    }
                }
                unresolved = 0u;
            }
        } else if (errno != ENOENT) {
            for (size_t i = 0u; i < count; ++i) {
                if (resolved[i] != 1u) {
                    prov[i].source = WR_IKC_MISSING;
                    prov[i].err    = WR_ERR_STORAGE;
                    resolved[i]    = 1u;
                }
            }
            unresolved = 0u;
        }
    }

    /* 4 & 5. Per-UID legacy <uid>[t].wrc and raw <uid>[t].wrz (§2.2 steps 4–5) */
    if (unresolved > 0u && !(dir_idx.valid && dir_idx.dir_absent)) {
        for (size_t i = 0u; i < count && unresolved > 0u; ++i) {
            if (resolved[i] != 0u) continue;

            uint8_t dflags = dir_idx.valid
                           ? ch_dir_index_flags(&dir_idx, uids[i])
                           : (uint8_t)(CH_IDX_HAS_WRC | CH_IDX_HAS_WRZ);
            if ((dflags & (CH_IDX_HAS_WRC | CH_IDX_HAS_WRZ)) == 0u) continue;

            if ((dflags & CH_IDX_HAS_WRC) != 0u) {
                rc = wr_store_chapter_path(client, &bw->book, uids[i], "wrc",
                                           bw->path, sizeof(bw->path));
                if (rc != WR_OK) goto fail;
                if (stat(bw->path, &bw->st) == 0) {
                    wr_err_t wrc_rc = fast_probe_wrc(bw->path);
                    prov[i].source = (wrc_rc == WR_OK) ? WR_IKC_PENDING_WRC : WR_IKC_MISSING;
                    prov[i].err    = wrc_rc;
                    resolved[i]    = 1u;
                    unresolved--;
                    continue;
                } else if (errno != ENOENT) {
                    prov[i].source = WR_IKC_MISSING;
                    prov[i].err    = WR_ERR_STORAGE;
                    resolved[i]    = 1u;
                    unresolved--;
                    continue;
                }
            }

            if ((dflags & CH_IDX_HAS_WRZ) != 0u) {
                rc = wr_store_chapter_path(client, &bw->book, uids[i], "wrz",
                                           bw->path, sizeof(bw->path));
                if (rc != WR_OK) goto fail;
                if (stat(bw->path, &bw->st) == 0) {
                    wr_err_t wrz_rc = fast_probe_wrz(bw->path, bw->book.format, uids[i]);
                    prov[i].source = (wrz_rc == WR_OK) ? WR_IKC_PENDING_WRZ : WR_IKC_MISSING;
                    prov[i].err    = wrz_rc;
                    resolved[i]    = 1u;
                    unresolved--;
                    continue;
                } else if (errno != ENOENT) {
                    prov[i].source = WR_IKC_MISSING;
                    prov[i].err    = WR_ERR_STORAGE;
                    resolved[i]    = 1u;
                    unresolved--;
                    continue;
                }
            }
        }
    }

    /* Publish verified batch atomically */
    memcpy(out_status, prov, count * sizeof(*out_status));
    if (out_stats) *out_stats = bw->stats;
    if (out_report) *out_report = report;

    ch_dir_index_free(hal, &dir_idx);
    wr_free(hal, sorted);
    wr_free(hal, resolved);
    wr_free(hal, prov);
    wr_free(hal, bw);
    return WR_OK;

fail:
    reset_batch_output_on_error(out_status, uids, count, rc);
    if (out_stats) *out_stats = bw->stats;
    if (out_report) *out_report = report;
    ch_dir_index_free(hal, &dir_idx);
    wr_free(hal, sorted);
    wr_free(hal, resolved);
    wr_free(hal, prov);
    wr_free(hal, bw);
    return rc;
}

wr_err_t wr_ikb_resolve_chapters_batch_io(wr_client_t *client, const wr_book_t *book,
                                          const int32_t *uids, size_t count,
                                          const ikb_io_t *book_ikb_io_override,
                                          wr_ikc_chapter_status_t *out_status,
                                          wr_ikb_batch_stats_t *out_stats) {
    return resolve_chapters_batch_impl(client, book, uids, count,
                                       book_ikb_io_override, false,
                                       out_status, out_stats, NULL);
}

wr_err_t wr_ikb_resolve_chapters_batch(wr_client_t *client, const wr_book_t *book,
                                       const int32_t *uids, size_t count,
                                       wr_ikc_chapter_status_t *out_status,
                                       wr_ikb_batch_stats_t *out_stats) {
    return resolve_chapters_batch_impl(client, book, uids, count,
                                       NULL, false,
                                       out_status, out_stats, NULL);
}

wr_err_t wr_ikb_resolve_chapters_batch_ex(wr_client_t *client, const wr_book_t *book,
                                          const int32_t *uids, size_t count,
                                          const ikb_io_t *book_ikb_io_override,
                                          wr_ikc_chapter_status_t *out_status,
                                          wr_ikb_batch_stats_t *out_stats,
                                          wr_ikb_batch_report_t *out_report) {
    return resolve_chapters_batch_impl(client, book, uids, count,
                                       book_ikb_io_override, true,
                                       out_status, out_stats, out_report);
}

wr_err_t wr_ikb_materialize_chapter(wr_client_t *client, const wr_book_t *book,
                                    int32_t uid, wr_ikc_resolved_t *out) {
    if (!client || !book || !book->book_id[0] || uid < 0 || !out) {
        return WR_ERR_INVALID_ARG;
    }
    wr_err_t rc = wr_ikb_resolve_chapter(client, book, uid, out);
    if (rc != WR_OK) return rc;

    if (out->source == WR_IKC_PENDING_EPUB) {
        rc = wr_offline_epub_to_ikc(client, book, uid);
        if (rc != WR_OK) return rc;
        return wr_ikb_resolve_chapter(client, book, uid, out);
    }
    if (out->source == WR_IKC_PENDING_WRC) {
        rc = wr_offline_wrc_to_ikc(client, book, uid);
        if (rc != WR_OK) return rc;
        return wr_ikb_resolve_chapter(client, book, uid, out);
    }
    if (out->source == WR_IKC_PENDING_WRZ) {
        rc = wr_raw_chapter_unpack_to_ikc(client, book, uid);
        if (rc != WR_OK) return rc;
        return wr_ikb_resolve_chapter(client, book, uid, out);
    }
    return WR_OK;
}

/* ============================================================================
 * Stdio Chapter Slice Openers & External UTF-16 Offset Conversions
 * ========================================================================== */

static ikb_err_t stdio_ch_read_at(void *ctx, uint64_t offset, void *buf, size_t n) {
    wr_ikb_stdio_chapter_t *ch = (wr_ikb_stdio_chapter_t *)ctx;
    if (!ch || !ch->fp || (n > 0u && !buf)) return IKB_ERR_INVALID_ARG;
    if (n == 0u) return IKB_OK;
    if (offset > ch->file_size || (uint64_t)n > ch->file_size - offset ||
        offset > (uint64_t)LONG_MAX) {
        return IKB_ERR_FORMAT;
    }
    if (fseek(ch->fp, (long)offset, SEEK_SET) != 0) return IKB_ERR_IO;
    size_t got = fread(buf, 1u, n, ch->fp);
    if (got < n) return feof(ch->fp) ? IKB_ERR_FORMAT : IKB_ERR_IO;
    return IKB_OK;
}

static ikb_err_t stdio_ch_get_size(void *ctx, uint64_t *out_size) {
    wr_ikb_stdio_chapter_t *ch = (wr_ikb_stdio_chapter_t *)ctx;
    if (!ch || !out_size) return IKB_ERR_INVALID_ARG;
    *out_size = ch->file_size;
    return IKB_OK;
}

wr_err_t wr_ikb_open_resolved_stdio(const wr_ikc_resolved_t *resolved,
                                    const ikb_limits_t *limits,
                                    wr_ikb_stdio_chapter_t *out) {
    if (!resolved || !out) return WR_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->source = resolved->source;
    if (!wr_ikc_resolved_is_ready(resolved)) {
        return WR_ERR_STORAGE;
    }

    struct stat st;
    if (stat(resolved->path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return WR_ERR_STORAGE;
    }
    FILE *fp = fopen(resolved->path, "rb");
    if (!fp) return WR_ERR_STORAGE;

    out->fp        = fp;
    out->file_size = (uint64_t)st.st_size;

    ikb_io_t io;
    memset(&io, 0, sizeof(io));
    io.read_at  = stdio_ch_read_at;
    io.get_size = stdio_ch_get_size;
    io.ctx      = out;

    ikb_err_t ierr = ikc_open_slice(&out->reader, &io,
                                    resolved->base_offset, resolved->slice_size, limits);
    if (ierr != IKB_OK) {
        fclose(fp);
        memset(out, 0, sizeof(*out));
        return map_ikb_err(ierr);
    }
    if (out->reader.hdr.chapter_uid != resolved->chapter_uid) {
        fclose(fp);
        memset(out, 0, sizeof(*out));
        return WR_ERR_ARCHIVE;
    }
    return WR_OK;
}

wr_err_t wr_ikb_open_stdio_chapter(wr_client_t *client, const wr_book_t *book,
                                   int32_t uid, const ikb_limits_t *limits,
                                   wr_ikb_stdio_chapter_t *out) {
    if (!client || !book || uid < 0 || !out) return WR_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    wr_ikc_resolved_t *res = (wr_ikc_resolved_t *)wr_alloc(&client->hal, sizeof(*res));
    if (!res) return WR_ERR_NOMEM;

    wr_err_t rc = wr_ikb_resolve_chapter(client, book, uid, res);
    if (rc == WR_OK) {
        rc = wr_ikb_open_resolved_stdio(res, limits, out);
    }
    wr_free(&client->hal, res);
    return rc;
}

void wr_ikb_close_stdio_chapter(wr_ikb_stdio_chapter_t *ch) {
    if (!ch) return;
    if (ch->fp) {
        (void)fclose(ch->fp);
    }
    memset(ch, 0, sizeof(*ch));
}

wr_err_t wr_ikc_view_utf8_to_utf16(const ikc_chapter_view_t *view,
                                   uint32_t utf8_offset, int32_t *out_units) {
    if (!view || !out_units) return WR_ERR_INVALID_ARG;
    uint32_t ext_u16 = 0u;
    ikb_err_t ierr = ikc_utf8_to_ext_utf16(view, utf8_offset, &ext_u16);
    if (ierr != IKB_OK) return map_ikb_err(ierr);
    if (ext_u16 > (uint32_t)INT32_MAX) return WR_ERR_INVALID_ARG;
    *out_units = (int32_t)ext_u16;
    return WR_OK;
}

wr_err_t wr_ikc_view_utf16_to_utf8(const ikc_chapter_view_t *view,
                                   int32_t units, uint32_t *out_utf8_offset) {
    if (!view || units < 0 || !out_utf8_offset) return WR_ERR_INVALID_ARG;
    uint32_t u8 = 0u;
    ikb_err_t ierr = ikc_ext_utf16_to_utf8(view, (uint32_t)units, &u8);
    if (ierr != IKB_OK) return map_ikb_err(ierr);
    *out_utf8_offset = u8;
    return WR_OK;
}

typedef struct {
    wr_ikb_stdio_chapter_t ch;
    ikc_chapter_view_t     view;
    void                  *owner;
} offset_conv_work_t;

static wr_err_t convert_chapter_offset_common(wr_client_t *client, const wr_book_t *book,
                                              int32_t uid, bool to_utf16,
                                              uint32_t in_utf8, int32_t in_units,
                                              uint32_t *out_utf8, int32_t *out_units) {
    if (!client || !book || !book->book_id[0] || uid < 0) return WR_ERR_INVALID_ARG;
    if (to_utf16 ? (out_units == NULL) : (out_utf8 == NULL || in_units < 0)) {
        return WR_ERR_INVALID_ARG;
    }

    offset_conv_work_t *cw = (offset_conv_work_t *)wr_alloc(&client->hal, sizeof(*cw));
    if (!cw) return WR_ERR_NOMEM;
    memset(cw, 0, sizeof(*cw));

    wr_err_t rc = wr_ikb_open_stdio_chapter(client, book, uid, NULL, &cw->ch);
    if (rc == WR_OK) {
        ikb_alloc_t ikb_alloc = make_hal_ikb_alloc(&client->hal);
        ikb_err_t ierr = ikc_load_meta_and_text(&cw->ch.reader, &ikb_alloc, &ikb_alloc,
                                                &cw->owner, &cw->view);
        if (ierr != IKB_OK) {
            rc = map_ikb_err(ierr);
        } else if (to_utf16) {
            rc = wr_ikc_view_utf8_to_utf16(&cw->view, in_utf8, out_units);
        } else {
            rc = wr_ikc_view_utf16_to_utf8(&cw->view, in_units, out_utf8);
        }
        if (cw->owner) {
            ikb_alloc.free(ikb_alloc.ctx, cw->owner);
        }
        wr_ikb_close_stdio_chapter(&cw->ch);
    }

    wr_free(&client->hal, cw);
    return rc;
}

wr_err_t wr_ikb_chapter_utf8_to_utf16(wr_client_t *client, const wr_book_t *book,
                                      int32_t uid, uint32_t utf8_offset,
                                      int32_t *out_units) {
    return convert_chapter_offset_common(client, book, uid, true,
                                         utf8_offset, 0, NULL, out_units);
}

wr_err_t wr_ikb_chapter_utf16_to_utf8(wr_client_t *client, const wr_book_t *book,
                                      int32_t uid, int32_t units,
                                      uint32_t *out_utf8_offset) {
    return convert_chapter_offset_common(client, book, uid, false,
                                         0u, units, out_utf8_offset, NULL);
}

/* ============================================================================
 * Ranges of the server (characters of the raw chapter) -> bytes of the text
 * ========================================================================== */

typedef struct {
    int32_t  at;
    uint32_t index; /* of the range */
} range_end_t;

typedef struct {
    wr_client_t       *client;
    wr_xhtml_cleaner_t cleaner;
    wr_range_t        *ranges;
    range_end_t       *start, *end; /* both in order */
    size_t             count, starts, ends;
    bool               plain;
    int32_t            at;       /* characters so far */
    int32_t            token;    /* where the entity or character began */
    uint32_t           units;    /* UTF-16 units of the text so far */
    uint32_t           theirs;   /* the same as the .ikc was made from */
    uint32_t           last;     /* units after the last thing to be seen */
    uint32_t           seen_from, seen_to; /* what the last byte brought */
    bool               seen;
} range_work_t;

static uint32_t units_of(const uint8_t *p, size_t n) {
    uint32_t u = 0u;
    for (size_t i = 0; i < n; ++i) u += (p[i] & 0xC0u) == 0x80u ? 0u : p[i] >= 0xF0u ? 2u : 1u;
    return u;
}

static bool on_range_text(const uint8_t *p, size_t n, void *ctx) {
    range_work_t *w = (range_work_t *)ctx;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t u = units_of(p + i, 1u);
        const bool blank = p[i] == ' ' || p[i] == '\n' || p[i] == '\r' || p[i] == '\t';
        if (u && !blank && !w->seen) {
            w->seen = true;
            w->seen_from = w->units;
        }
        w->units += u;
        if (!blank) w->seen_to = w->units;
    }
    return true;
}

static void settle_ranges(range_work_t *w, int32_t token, int32_t after) {
    while (w->ends < w->count && w->end[w->ends].at < after) {
        w->ranges[w->end[w->ends++].index].to = w->last;
    }
    while (w->starts < w->count && w->start[w->starts].at <= token) {
        w->ranges[w->start[w->starts++].index].from = w->seen_from;
    }
}

static bool on_range_raw(const uint8_t *p, size_t n, void *ctx) {
    range_work_t *w = (range_work_t *)ctx;
    if (w->units != w->theirs) { /* another document of the same chapter */
        wr_xhtml_cleaner_init(&w->cleaner, on_range_text, w);
        w->units = w->theirs;
    }
    for (size_t i = 0; i < n; ++i) {
        const bool first = (p[i] & 0xC0u) != 0x80u;
        if (first) {
            if (w->plain || w->cleaner.state == 0 /* in text */) w->token = w->at;
            ++w->at;
            w->seen = false;
        }
        if (w->plain ? !on_range_text(p + i, 1u, w) : !wr_xhtml_cleaner_feed(&w->cleaner, p + i, 1u)) return false;
        if (!w->seen) continue;
        if (first) settle_ranges(w, w->token, w->at);
        w->last = w->seen_to;
    }
    return true;
}

static bool on_range_theirs(const uint8_t *p, size_t n, void *ctx) {
    range_work_t *w = (range_work_t *)ctx;
    if (w->plain) return on_range_raw(p, n, ctx);
    w->theirs += units_of(p, n);
    return true;
}

static int by_place(const void *a, const void *b) {
    const range_end_t *x = (const range_end_t *)a, *y = (const range_end_t *)b;
    return x->at != y->at ? (x->at < y->at ? -1 : 1) : x->index < y->index ? -1 : x->index > y->index;
}

wr_err_t wr_ikb_chapter_ranges(wr_client_t *client, const wr_book_t *book, int32_t uid,
                               wr_range_t *ranges, size_t count) {
    if (!client || !book || !book->book_id[0] || uid < 0 || (count && !ranges)) return WR_ERR_INVALID_ARG;
    if (!count) return WR_OK;
    range_work_t *w = (range_work_t *)wr_alloc(&client->hal, sizeof(*w));
    range_end_t *ends = (range_end_t *)wr_alloc(&client->hal, 2u * count * sizeof(*ends));
    offset_conv_work_t *cw = (offset_conv_work_t *)wr_alloc(&client->hal, sizeof(*cw));
    wr_err_t rc = w && ends && cw ? WR_OK : WR_ERR_NOMEM;
    if (rc == WR_OK) {
        memset(w, 0, sizeof(*w));
        memset(cw, 0, sizeof(*cw));
        w->client = client;
        w->ranges = ranges;
        w->start = ends;
        w->end = ends + count;
        w->count = count;
        w->plain = book->format == WR_FORMAT_TXT;
        for (size_t i = 0; i < count; ++i) {
            w->start[i] = (range_end_t){ranges[i].start, (uint32_t)i};
            w->end[i] = (range_end_t){ranges[i].end, (uint32_t)i};
            ranges[i].from = ranges[i].to = UINT32_MAX;
        }
        qsort(w->start, count, sizeof(*ends), by_place);
        qsort(w->end, count, sizeof(*ends), by_place);
        wr_xhtml_cleaner_init(&w->cleaner, on_range_text, w);
        const wr_reader_t reader = {.on_raw = on_range_raw, .on_text = on_range_theirs, .ctx = w};
        rc = wr_unpack_raw_chapter(client, book, uid, &reader, NULL, false);
    }
    if (rc == WR_OK) {
        while (w->ends < count) ranges[w->end[w->ends++].index].to = w->last;
        rc = wr_ikb_open_stdio_chapter(client, book, uid, NULL, &cw->ch);
    }
    if (rc == WR_OK) {
        ikb_alloc_t alloc = make_hal_ikb_alloc(&client->hal);
        rc = map_ikb_err(ikc_load_meta_and_text(&cw->ch.reader, &alloc, &alloc, &cw->owner, &cw->view));
        for (size_t i = 0; rc == WR_OK && i < count; ++i) {
            wr_range_t *r = &ranges[i];
            uint32_t from = 0u, to = 0u;
            const bool there = r->from < r->to && r->to != UINT32_MAX &&
                               ikc_ext_utf16_to_utf8(&cw->view, r->from, &from) == IKB_OK &&
                               ikc_ext_utf16_to_utf8(&cw->view, r->to, &to) == IKB_OK && from < to;
            /* A picture right before the first letter. */
            while (there && to - from > 3u && memcmp(cw->view.text + from, "\xEF\xBF\xBC", 3) == 0) from += 3u;
            r->from = there ? from : 0u;
            r->to = there ? to : 0u;
        }
        if (cw->owner) alloc.free(alloc.ctx, cw->owner);
        wr_ikb_close_stdio_chapter(&cw->ch);
    }
    wr_free(&client->hal, cw);
    wr_free(&client->hal, ends);
    wr_free(&client->hal, w);
    return rc;
}

/* ============================================================================
 * Book Merger & Export (Decision D3 Provenance Enforcement, §3)
 * ========================================================================== */

typedef struct {
    wr_chapter_t *items;
    size_t        count;
    size_t        cap;
    const wr_hal_t *hal;
    bool          oom;
} cat_vec_t;

static bool on_merge_cat_row(const wr_chapter_t *ch, void *ctx) {
    cat_vec_t *v = (cat_vec_t *)ctx;
    if (!grow_array(v->hal, (void **)&v->items, &v->cap, v->count, sizeof(*v->items))) {
        v->oom = true;
        return false;
    }
    v->items[v->count++] = *ch;
    return true;
}

static bool is_hex32_str(const char *s) {
    if (!s || strlen(s) != WR_IMAGE_KEY_LEN - 1u) return false;
    return strspn(s, "0123456789abcdef") == WR_IMAGE_KEY_LEN - 1u;
}

typedef struct {
    int32_t        *items;
    size_t          count;
    size_t          cap;
    const wr_hal_t *hal;
    bool            oom;
} epub_uid_vec_t;

static bool on_collect_verified_epub_uid(int32_t uid, void *ctx) {
    epub_uid_vec_t *v = (epub_uid_vec_t *)ctx;
    if (!grow_array(v->hal, (void **)&v->items, &v->cap, v->count, sizeof(*v->items))) {
        v->oom = true;
        return false;
    }
    v->items[v->count++] = uid;
    return true;
}

static bool epub_uid_vec_contains(const epub_uid_vec_t *v, int32_t uid) {
    for (size_t i = 0u; i < v->count; ++i) {
        if (v->items[i] == uid) return true;
    }
    return false;
}

typedef struct {
    wr_book_t           book;
    wr_book_t           disk_meta;
    char                cover_key[WR_IMAGE_KEY_LEN];
    char                vdir_ikb[WR_PATH_CAP];
    char                tmp_path[WR_PATH_CAP + 8];
    char                bak_path[WR_PATH_CAP + 8];
    char                ch_path[WR_PATH_CAP];
    char                prov_path[WR_PATH_CAP];
    char                fallback_title[32];
    struct stat         st;
    cat_vec_t           cat;
    epub_uid_vec_t      epub_uids;
    bool                epub_checked;
    bool                epub_absent;
    wr_err_t            epub_rc;
    wr_buf_t            cover_buf;
    ikb_cover_input_t   auto_cover;
    wr_file_io_ctx_t    prev_ikb_fio;
    ikb_io_t            prev_ikb_io;
    ikb_reader_t        prev_ikb_rdr;
    bool                have_prev_ikb;
    wr_file_io_ctx_t    dst_fio;
    ikb_io_t            dst_io;
    wr_file_io_ctx_t    src_fio;
    ikb_io_t            src_io;
    ikc_reader_t        src_cr;
    ikb_chapter_entry_t prev_entry;
    slice_io_ctx_t      slice_ctx;
    ikb_io_t            slice_io;
    ikb_merger_t        merger;
} merge_work_t;

static wr_err_t build_book_meta_tlv(const wr_hal_t *hal, const wr_book_t *book,
                                    uint8_t **out_buf, uint32_t *out_len) {
    *out_buf = NULL;
    *out_len = 0u;

    char ver_str[32];
    snprintf(ver_str, sizeof(ver_str), "%ld", (long)book->version);

    uint16_t t_len = 0u, a_len = 0u, id_len = 0u;
    char *t_clean  = sanitize_pool_string(hal, book->title, false, 4096u, &t_len);
    char *a_clean  = sanitize_pool_string(hal, book->author, false, 4096u, &a_len);
    char *id_clean = sanitize_pool_string(hal, book->book_id, false, 1024u, &id_len);

    size_t cap = (size_t)t_len + (size_t)a_len + (size_t)id_len + strlen(ver_str) + 64u;
    uint8_t *buf = (uint8_t *)wr_alloc(hal, cap);
    if (!buf) {
        wr_free(hal, t_clean);
        wr_free(hal, a_clean);
        wr_free(hal, id_clean);
        return WR_ERR_NOMEM;
    }

    size_t len = 0u;
    ikb_err_t ierr = IKB_OK;
    if (t_len > 0u) {
        ierr = ikb_meta_append_str(buf, cap, &len, (uint16_t)IKB_META_TITLE, t_clean, t_len);
    }
    if (ierr == IKB_OK && a_len > 0u) {
        ierr = ikb_meta_append_str(buf, cap, &len, (uint16_t)IKB_META_AUTHOR, a_clean, a_len);
    }
    if (ierr == IKB_OK && id_len > 0u) {
        ierr = ikb_meta_append_str(buf, cap, &len, (uint16_t)IKB_META_BOOK_ID, id_clean, id_len);
    }
    if (ierr == IKB_OK) {
        ierr = ikb_meta_append_str(buf, cap, &len, (uint16_t)IKB_META_SOURCE_VER,
                                   ver_str, strlen(ver_str));
    }

    wr_free(hal, t_clean);
    wr_free(hal, a_clean);
    wr_free(hal, id_clean);

    if (ierr != IKB_OK) {
        wr_free(hal, buf);
        return map_ikb_err(ierr);
    }
    *out_buf = buf;
    *out_len = (uint32_t)len;
    return WR_OK;
}

static const ikb_cover_input_t *prepare_merge_cover(wr_client_t *client, merge_work_t *mw,
                                                    const ikb_cover_input_t *cover_override) {
    if (cover_override != NULL) return cover_override;

    char key[WR_IMAGE_KEY_LEN];
    key[0] = '\0';
    if (is_hex32_str(mw->book.cover)) {
        memcpy(key, mw->book.cover, WR_IMAGE_KEY_LEN);
    } else if (mw->book.cover[0]) {
        (void)wr_book_cover_key(&mw->book, key);
    } else if (mw->cover_key[0]) {
        memcpy(key, mw->cover_key, WR_IMAGE_KEY_LEN);
    }
    if (!key[0]) return NULL;

    wr_buf_init(&mw->cover_buf, &client->hal, IKB_DEFAULT_MAX_IMAGE_RAW_BYTES);
    if (wr_image_read(client, key, append_probe_chunk, &mw->cover_buf) != WR_OK ||
        mw->cover_buf.oom || mw->cover_buf.len < 16u) {
        return NULL;
    }

    int w = 0, h = 0;
    if (!wr_image_probe_size(mw->cover_buf.data, mw->cover_buf.len, &w, &h) ||
        w <= 0 || w > (int)UINT16_MAX || h <= 0 || h > (int)UINT16_MAX) {
        return NULL;
    }

    static const uint8_t k_png_sig[8] = { 137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u };
    uint8_t fmt = (uint8_t)IKB_PIX_NONE;
    if (mw->cover_buf.len >= 24u && memcmp(mw->cover_buf.data, k_png_sig, 8u) == 0) {
        fmt = (uint8_t)IKB_PIX_PNG;
    } else if (mw->cover_buf.data[0] == 0xFFu && mw->cover_buf.data[1] == 0xD8u &&
               mw->cover_buf.data[2] == 0xFFu) {
        fmt = (uint8_t)IKB_PIX_JPEG;
    } else {
        return NULL;
    }

    memset(&mw->auto_cover, 0, sizeof(mw->auto_cover));
    mw->auto_cover.orig_w    = (uint16_t)w;
    mw->auto_cover.orig_h    = (uint16_t)h;
    mw->auto_cover.enc_w     = (uint16_t)w;
    mw->auto_cover.enc_h     = (uint16_t)h;
    mw->auto_cover.stride    = 0u;
    mw->auto_cover.pixel_fmt = fmt;
    mw->auto_cover.codec     = (uint8_t)IKB_CODEC_RAW;
    mw->auto_cover.flags     = 0u;
    mw->auto_cover.data      = mw->cover_buf.data;
    mw->auto_cover.data_size = (uint32_t)mw->cover_buf.len;
    return &mw->auto_cover;
}

static void ensure_verified_epub_uids(wr_client_t *client, merge_work_t *mw) {
    if (mw->epub_checked) return;
    mw->epub_checked = true;
    mw->epub_absent  = false;
    mw->epub_rc      = WR_OK;

    wr_err_t rc = wr_epub_path(client, &mw->book, mw->prov_path, sizeof(mw->prov_path));
    if (rc != WR_OK) {
        mw->epub_rc = rc;
        return;
    }
    if (stat(mw->prov_path, &mw->st) != 0) {
        if (errno == ENOENT) {
            mw->epub_absent = true;
        } else {
            mw->epub_rc = WR_ERR_STORAGE;
        }
        return;
    }
    if (!S_ISREG(mw->st.st_mode)) {
        mw->epub_rc = WR_ERR_STORAGE;
        return;
    }
    rc = wr_offline_verify_archive(client, &mw->book, -1,
                                   on_collect_verified_epub_uid, &mw->epub_uids);
    if (mw->epub_uids.oom) rc = WR_ERR_NOMEM;
    mw->epub_rc = rc;
}

static wr_err_t check_export_chapter_provenance(wr_client_t *client, merge_work_t *mw) {
    if (strncmp(mw->book.book_id, "CB_", 3u) == 0) {
        return WR_OK; /* User-uploaded CB_* books are always exportable (D3) */
    }

    for (size_t i = 0u; i < mw->cat.count; ++i) {
        int32_t uid = mw->cat.items[i].chapter_uid;
        wr_err_t rc = wr_raw_chapter_path(client, &mw->book, uid,
                                          mw->prov_path, sizeof(mw->prov_path));
        if (rc != WR_OK) return rc;
        if (stat(mw->prov_path, &mw->st) == 0) {
            if (!S_ISREG(mw->st.st_mode)) return WR_ERR_STORAGE;
            uint32_t wrz_bytes = 0u, wrz_crc = 0u;
            rc = wr_raw_chapter_stat(client, &mw->book, uid, &wrz_bytes, &wrz_crc);
            if (rc != WR_OK) return rc;
            bool enc = true;
            rc = wr_raw_chapter_is_encrypted(client, &mw->book, uid, &enc);
            if (rc != WR_OK) return rc;
            if (enc) return WR_ERR_CRYPTO;
        } else if (errno != ENOENT) {
            return WR_ERR_STORAGE;
        }
    }
    return WR_OK;
}

/* Fail-closed Decision D3 provenance check for each chapter included in an export:
 * non-CB_* chapters MUST be backed on disk by either a CRC-verified clear .wrz
 * OR a once-per-merge CRC-verified legacy <vdir>/book.epub containing uid. */
static wr_err_t verify_chapter_clear_export_provenance(wr_client_t *client,
                                                       merge_work_t *mw,
                                                       int32_t uid) {
    if (strncmp(mw->book.book_id, "CB_", 3u) == 0) {
        return WR_OK;
    }

    wr_err_t rc = wr_raw_chapter_path(client, &mw->book, uid,
                                      mw->prov_path, sizeof(mw->prov_path));
    if (rc != WR_OK) return rc;
    if (stat(mw->prov_path, &mw->st) == 0) {
        if (!S_ISREG(mw->st.st_mode)) return WR_ERR_STORAGE;
        uint32_t wrz_bytes = 0u, wrz_crc = 0u;
        rc = wr_raw_chapter_stat(client, &mw->book, uid, &wrz_bytes, &wrz_crc);
        if (rc != WR_OK) return rc;
        bool enc = true;
        rc = wr_raw_chapter_is_encrypted(client, &mw->book, uid, &enc);
        if (rc != WR_OK) return rc;
        return enc ? WR_ERR_CRYPTO : WR_OK;
    } else if (errno != ENOENT) {
        return WR_ERR_STORAGE;
    }

    /* No .wrz on disk: allow ONLY if certified by verified legacy <vdir>/book.epub */
    ensure_verified_epub_uids(client, mw);
    if (!mw->epub_absent) {
        if (mw->epub_rc == WR_ERR_NOMEM || mw->epub_rc == WR_ERR_STORAGE) {
            return mw->epub_rc;
        }
        if (mw->epub_rc == WR_OK && epub_uid_vec_contains(&mw->epub_uids, uid)) {
            return WR_OK;
        }
    }
    return WR_ERR_CRYPTO;
}

static wr_err_t merge_book_to_path(wr_client_t *client, const wr_book_t *book,
                                   const char *dst_path,
                                   const ikb_cover_input_t *cover_override,
                                   bool enforce_export_policy) {
    if (!client || !book || !book->book_id[0] || !dst_path || !dst_path[0]) {
        return WR_ERR_INVALID_ARG;
    }
    if (!wr_client_is_logged_in(client)) return WR_ERR_NOT_LOGGED_IN;
    if (strlen(dst_path) + 6u >= WR_PATH_CAP) return WR_ERR_INVALID_ARG;

    const wr_hal_t *hal = &client->hal;
    merge_work_t *mw = (merge_work_t *)wr_alloc(hal, sizeof(*mw));
    if (!mw) return WR_ERR_NOMEM;
    memset(mw, 0, sizeof(*mw));
    mw->cat.hal       = hal;
    mw->epub_uids.hal = hal;

    /* Backfill missing display/format metadata from meta.json when available */
    mw->book = *book;
    if (wr_store_load_book_meta(client, book->book_id, &mw->disk_meta, mw->cover_key) == WR_OK) {
        if (!mw->book.title[0])  snprintf(mw->book.title, sizeof(mw->book.title), "%s", mw->disk_meta.title);
        if (!mw->book.author[0]) snprintf(mw->book.author, sizeof(mw->book.author), "%s", mw->disk_meta.author);
        if (mw->book.format == WR_FORMAT_UNKNOWN && !mw->book.format_str[0]) {
            mw->book.format = mw->disk_meta.format;
            snprintf(mw->book.format_str, sizeof(mw->book.format_str), "%s", mw->disk_meta.format_str);
        }
    }
    if (!normalize_book_format(&mw->book, &mw->book)) {
        wr_free(hal, mw);
        return WR_ERR_INVALID_ARG;
    }

    wr_err_t rc = wr_store_load_catalog(client, &mw->book, on_merge_cat_row, &mw->cat);
    if (mw->cat.oom) rc = WR_ERR_NOMEM;
    if (rc != WR_OK) {
        wr_free(hal, mw->cat.items);
        wr_free(hal, mw);
        return rc;
    }
    if (mw->cat.count == 0u || mw->cat.count > IKB_DEFAULT_MAX_CHAPTERS) {
        wr_free(hal, mw->cat.items);
        wr_free(hal, mw);
        return WR_ERR_ARCHIVE;
    }

    if (enforce_export_policy) {
        rc = check_export_chapter_provenance(client, mw);
        if (rc != WR_OK) {
            wr_free(hal, mw->epub_uids.items);
            wr_free(hal, mw->cat.items);
            wr_free(hal, mw);
            return rc;
        }
    }

    /* Build canonical 0-based TOC entries */
    ikb_toc_input_t *toc_in = (ikb_toc_input_t *)wr_alloc(hal, mw->cat.count * sizeof(*toc_in));
    char **toc_titles       = (char **)wr_alloc(hal, mw->cat.count * sizeof(char *));
    if (!toc_in || !toc_titles) {
        wr_free(hal, toc_in);
        wr_free(hal, toc_titles);
        wr_free(hal, mw->cat.items);
        wr_free(hal, mw);
        return WR_ERR_NOMEM;
    }
    memset(toc_in, 0, mw->cat.count * sizeof(*toc_in));
    memset(toc_titles, 0, mw->cat.count * sizeof(char *));

    int32_t min_lv = INT32_MAX;
    for (size_t i = 0u; i < mw->cat.count; ++i) {
        int32_t lv = mw->cat.items[i].level < 0 ? 0 : mw->cat.items[i].level;
        if (lv < min_lv) min_lv = lv;
    }
    if (min_lv == INT32_MAX) min_lv = 0;

    for (size_t i = 0u; i < mw->cat.count; ++i) {
        const char *raw_t = mw->cat.items[i].title;
        if (!raw_t[0]) {
            snprintf(mw->fallback_title, sizeof(mw->fallback_title),
                     "第 %u 章", (unsigned)(i + 1u));
            raw_t = mw->fallback_title;
        }
        uint16_t tlen = 0u;
        toc_titles[i] = sanitize_pool_string(hal, raw_t, false, 1024u, &tlen);
        if (!toc_titles[i]) {
            rc = WR_ERR_NOMEM;
            break;
        }
        int32_t adj_lv = (mw->cat.items[i].level < min_lv) ? 0 : (mw->cat.items[i].level - min_lv);
        if (adj_lv > 255) adj_lv = 255;
        if (i == 0u) {
            adj_lv = 0;
        } else if ((uint32_t)adj_lv > (uint32_t)toc_in[i - 1u].level + 1u) {
            adj_lv = (int32_t)toc_in[i - 1u].level + 1;
        }
        toc_in[i].chapter_index = (uint32_t)i;
        toc_in[i].text_offset   = 0u;
        toc_in[i].title         = toc_titles[i];
        toc_in[i].title_len     = tlen;
        toc_in[i].level         = (uint8_t)adj_lv;
        toc_in[i].flags         = 0u;
    }

    uint8_t *meta_tlv = NULL;
    uint32_t meta_tlv_len = 0u;
    if (rc == WR_OK) {
        rc = build_book_meta_tlv(hal, &mw->book, &meta_tlv, &meta_tlv_len);
    }

    const ikb_cover_input_t *cover_in = NULL;
    if (rc == WR_OK) {
        cover_in = prepare_merge_cover(client, mw, cover_override);
    }

    /* Open existing <vdir>/book.ikb if present so previously merged chapters whose
     * standalone .ikc was cleaned up remain preserved across incremental re-merges. */
    if (rc == WR_OK &&
        wr_ikb_book_path(client, &mw->book, mw->vdir_ikb, sizeof(mw->vdir_ikb)) == WR_OK) {
        if (stat(mw->vdir_ikb, &mw->st) == 0 && S_ISREG(mw->st.st_mode) &&
            open_file_ro(mw->vdir_ikb, &mw->prev_ikb_fio, &mw->prev_ikb_io) == WR_OK) {
            if (ikb_open(&mw->prev_ikb_rdr, &mw->prev_ikb_io, NULL) == IKB_OK) {
                mw->have_prev_ikb = true;
            } else {
                close_file_io(&mw->prev_ikb_fio);
            }
        }
    }

    snprintf(mw->tmp_path, sizeof(mw->tmp_path), "%s.tmp", dst_path);
    snprintf(mw->bak_path, sizeof(mw->bak_path), "%s.bak", dst_path);

    if (rc == WR_OK) {
        rc = open_file_rw_trunc(mw->tmp_path, &mw->dst_fio, &mw->dst_io);
    }

    uint32_t present_chapters = 0u;
    if (rc == WR_OK) {
        ikb_book_meta_buf_t mbuf;
        mbuf.data       = meta_tlv;
        mbuf.size       = meta_tlv_len;
        mbuf.book_flags = 0u;

        ikb_alloc_t ikb_alloc = make_hal_ikb_alloc(hal);
        ikb_err_t ierr = ikb_merge_begin(&mw->merger, &mw->dst_io, &mbuf, cover_in,
                                         toc_in, (uint32_t)mw->cat.count,
                                         (uint32_t)mw->cat.count, &ikb_alloc);
        if (ierr != IKB_OK) {
            rc = map_ikb_err(ierr);
        }

        for (size_t i = 0u; rc == WR_OK && i < mw->cat.count; ++i) {
            int32_t uid = mw->cat.items[i].chapter_uid;
            if (uid < 0) {
                rc = WR_ERR_ARCHIVE;
                break;
            }

            bool added = false;

            /* Ensure standalone .ikc exists by unpacking .wrz or migrating book.epub / .wrc */
            if (wr_store_chapter_path(client, &mw->book, uid, "ikc",
                                      mw->ch_path, sizeof(mw->ch_path)) == WR_OK) {
                bool have_ikc = (stat(mw->ch_path, &mw->st) == 0 && S_ISREG(mw->st.st_mode));
                if (have_ikc && enforce_export_policy) {
                    rc = verify_chapter_clear_export_provenance(client, mw, uid);
                    if (rc != WR_OK) break;
                }

                if (!have_ikc) {
                    char *src_p = mw->vdir_ikb; /* reuse scratch buffer */
                    if (wr_store_chapter_path(client, &mw->book, uid, "wrz", src_p, WR_PATH_CAP) == WR_OK &&
                        stat(src_p, &mw->st) == 0 && S_ISREG(mw->st.st_mode)) {
                        if (enforce_export_policy) {
                            rc = verify_chapter_clear_export_provenance(client, mw, uid);
                            if (rc != WR_OK) break;
                        }
                        rc = wr_raw_chapter_unpack_to_ikc(client, &mw->book, uid);
                        have_ikc = (rc == WR_OK);
                    } else {
                        ensure_verified_epub_uids(client, mw);
                        if (!mw->epub_absent && mw->epub_rc != WR_OK) {
                            rc = mw->epub_rc;
                            break;
                        }
                        if (!mw->epub_absent && epub_uid_vec_contains(&mw->epub_uids, uid)) {
                            rc = wr_offline_epub_to_ikc(client, &mw->book, uid);
                            have_ikc = (rc == WR_OK);
                        } else if (wr_store_chapter_path(client, &mw->book, uid, "wrc", src_p, WR_PATH_CAP) == WR_OK &&
                                   stat(src_p, &mw->st) == 0 && S_ISREG(mw->st.st_mode)) {
                            if (enforce_export_policy) {
                                rc = verify_chapter_clear_export_provenance(client, mw, uid);
                                if (rc != WR_OK) break;
                            }
                            rc = wr_offline_wrc_to_ikc(client, &mw->book, uid);
                            have_ikc = (rc == WR_OK);
                        }
                    }
                    if (rc != WR_OK) break;
                }

                if (have_ikc) {
                    rc = open_file_ro(mw->ch_path, &mw->src_fio, &mw->src_io);
                    if (rc != WR_OK) break;
                    ierr = ikb_merge_add_ikc(&mw->merger, &mw->src_io, true);
                    close_file_io(&mw->src_fio);
                    if (ierr != IKB_OK) {
                        rc = map_ikb_err(ierr);
                        break;
                    }
                    added = true;
                }
            }

            /* Fallback to slice inside existing book.ikb if standalone .ikc was cleaned */
            if (!added && mw->have_prev_ikb) {
                uint32_t pidx = 0u;
                if (ikb_find_chapter_by_uid(&mw->prev_ikb_rdr, (uint32_t)uid,
                                            &pidx, &mw->prev_entry) == IKB_OK &&
                    !ikb_chapter_entry_is_missing(&mw->prev_entry)) {
                    if (enforce_export_policy) {
                        rc = verify_chapter_clear_export_provenance(client, mw, uid);
                        if (rc != WR_OK) break;
                    }
                    mw->slice_ctx.base   = &mw->prev_ikb_io;
                    mw->slice_ctx.offset = mw->prev_entry.offset;
                    mw->slice_ctx.size   = mw->prev_entry.size;
                    memset(&mw->slice_io, 0, sizeof(mw->slice_io));
                    mw->slice_io.read_at  = slice_io_read_at;
                    mw->slice_io.get_size = slice_io_get_size;
                    mw->slice_io.ctx      = &mw->slice_ctx;

                    ierr = ikb_merge_add_ikc(&mw->merger, &mw->slice_io, true);
                    if (ierr != IKB_OK) {
                        rc = map_ikb_err(ierr);
                        break;
                    }
                    added = true;
                }
            }

            if (added) {
                if (enforce_export_policy) {
                    rc = verify_chapter_clear_export_provenance(client, mw, uid);
                    if (rc != WR_OK) break;
                }
                present_chapters++;
            } else {
                ierr = ikb_merge_add_missing(&mw->merger, (uint32_t)uid, 0u);
                if (ierr != IKB_OK) {
                    rc = map_ikb_err(ierr);
                    break;
                }
            }
        }

        if (rc == WR_OK && enforce_export_policy &&
            strncmp(mw->book.book_id, "CB_", 3u) != 0 && present_chapters == 0u) {
            /* Non-CB_* book with zero available chapters cannot prove unencrypted provenance */
            rc = WR_ERR_CRYPTO;
        }

        if (rc == WR_OK) {
            ierr = ikb_merge_finish(&mw->merger);
            if (ierr != IKB_OK) rc = map_ikb_err(ierr);
        } else {
            ikb_merge_abort(&mw->merger);
        }
    }

    if (mw->have_prev_ikb) {
        close_file_io(&mw->prev_ikb_fio);
    }
    bool dst_closed = close_file_io(&mw->dst_fio);
    if (rc == WR_OK) {
        if (!dst_closed || !commit_ikb_tmp_file(mw->tmp_path, dst_path, mw->bak_path)) {
            rc = WR_ERR_STORAGE;
            (void)remove(mw->tmp_path);
        }
    } else if (mw->tmp_path[0]) {
        (void)remove(mw->tmp_path);
    }

    wr_buf_free(&mw->cover_buf);
    wr_free(hal, meta_tlv);
    for (size_t i = 0u; i < mw->cat.count; ++i) {
        wr_free(hal, toc_titles[i]);
    }
    wr_free(hal, toc_titles);
    wr_free(hal, toc_in);
    wr_free(hal, mw->epub_uids.items);
    wr_free(hal, mw->cat.items);
    wr_free(hal, mw);
    return rc;
}

wr_err_t wr_book_merge_to_ikb(wr_client_t *client, const wr_book_t *book,
                              const ikb_cover_input_t *cover_override) {
    if (!client || !book || !book->book_id[0]) return WR_ERR_INVALID_ARG;
    char *dst = (char *)wr_alloc(&client->hal, WR_PATH_CAP);
    if (!dst) return WR_ERR_NOMEM;
    wr_err_t rc = wr_ikb_book_path(client, book, dst, WR_PATH_CAP);
    if (rc == WR_OK) {
        rc = merge_book_to_path(client, book, dst, cover_override, false);
    }
    wr_free(&client->hal, dst);
    return rc;
}

wr_err_t wr_book_export_ikb(wr_client_t *client, const wr_book_t *book,
                            const char *dst_path,
                            const ikb_cover_input_t *cover_override) {
    return merge_book_to_path(client, book, dst_path, cover_override, true);
}

/* ============================================================================
 * InkBook-Scoped Recursive Startup Crash Recovery (design.md §6.3)
 * Uses an explicit heap directory queue -> ZERO recursion, < 256 B stack!
 * Strictly touches ONLY *.ikc.{tmp,bak} and *.ikb.{tmp,bak}.
 * ========================================================================== */

#define WR_RECOVER_MAX_DEPTH 16u

typedef struct dir_node {
    struct dir_node *next;
    uint32_t         depth;
    char             path[];
} dir_node_t;

static char ascii_lower_ch(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool has_inkbook_aux_suffix(const char *name, size_t nlen, const char *suf8) {
    /* Require >= 1 char before ".ikc.tmp" / ".ikc.bak" / ".ikb.tmp" / ".ikb.bak" (8 chars) */
    if (nlen <= 8u) return false;
    const char *tail = name + (nlen - 8u);
    for (size_t i = 0u; i < 8u; ++i) {
        if (ascii_lower_ch(tail[i]) != suf8[i]) return false;
    }
    return true;
}

static char *alloc_child_path(const char *dir, const char *name, size_t nlen) {
    size_t dlen = strlen(dir);
    bool slash = (dlen > 0u && dir[dlen - 1u] != '/');
    char *p = (char *)malloc(dlen + (slash ? 1u : 0u) + nlen + 1u);
    if (!p) return NULL;
    memcpy(p, dir, dlen);
    size_t pos = dlen;
    if (slash) p[pos++] = '/';
    memcpy(p + pos, name, nlen);
    p[pos + nlen] = '\0';
    return p;
}

static void *std_ikb_alloc(void *ctx, size_t size) {
    (void)ctx;
    return malloc(size == 0u ? 1u : size);
}

static void std_ikb_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

typedef struct {
    wr_file_io_ctx_t   fio;
    ikb_io_t           io;
    ikc_reader_t       cr;
    ikb_reader_t       br;
    ikc_chapter_view_t view;
    ikb_image_info_t   img;
    void              *owner;
    uint8_t            chunk[512];
} tmp_verify_work_t;

static bool validate_tmp_inkbook_artifact(const char *tmp_path, bool is_ikb) {
    tmp_verify_work_t *vw = (tmp_verify_work_t *)malloc(sizeof(*vw));
    if (!vw) return false;
    memset(vw, 0, sizeof(*vw));

    if (open_file_ro(tmp_path, &vw->fio, &vw->io) != WR_OK) {
        free(vw);
        return false;
    }

    ikb_limits_t unlim;
    memset(&unlim, 0, sizeof(unlim));
    bool ok = false;

    if (is_ikb) {
        ok = (ikb_open(&vw->br, &vw->io, &unlim) == IKB_OK) &&
             (ikb_verify_index(&vw->br) == IKB_OK);
    } else {
        ikb_alloc_t std_alloc = { std_ikb_alloc, std_ikb_free, NULL };
        if (ikc_open(&vw->cr, &vw->io, &unlim) == IKB_OK &&
            ikc_load_meta_and_text(&vw->cr, &std_alloc, &std_alloc,
                                   &vw->owner, &vw->view) == IKB_OK) {
            bool blobs_ok = true;
            for (uint16_t i = 0u; i < vw->view.image_count; ++i) {
                if (ikc_view_image(&vw->view, i, &vw->img, NULL) != IKB_OK) {
                    blobs_ok = false;
                    break;
                }
                if (vw->img.pixel_fmt == (uint8_t)IKB_PIX_NONE) continue;
                if (vw->img.data_offset < vw->cr.hdr.meta_text_size ||
                    (vw->img.data_offset & 3u) != 0u ||
                    vw->img.data_size > vw->cr.hdr.total_size - vw->img.data_offset) {
                    blobs_ok = false;
                    break;
                }
                uint32_t rem = vw->img.data_size;
                uint64_t off = (uint64_t)vw->img.data_offset;
                uint32_t crc = 0u;
                ikb_err_t ierr = IKB_OK;
                while (rem > 0u) {
                    size_t take = (rem > sizeof(vw->chunk)) ? sizeof(vw->chunk) : (size_t)rem;
                    ierr = vw->io.read_at(vw->io.ctx, off, vw->chunk, take);
                    if (ierr != IKB_OK) break;
                    crc = wr_crc32(crc, vw->chunk, take);
                    off += (uint64_t)take;
                    rem -= (uint32_t)take;
                }
                if (ierr != IKB_OK || crc != vw->img.data_crc32) {
                    blobs_ok = false;
                    break;
                }
                uint32_t pad = (4u - (vw->img.data_size & 3u)) & 3u;
                if (pad > 0u) {
                    if (off + (uint64_t)pad > (uint64_t)vw->cr.hdr.total_size ||
                        vw->io.read_at(vw->io.ctx, off, vw->chunk, (size_t)pad) != IKB_OK) {
                        blobs_ok = false;
                        break;
                    }
                    for (uint32_t p = 0u; p < pad; ++p) {
                        if (vw->chunk[p] != 0u) {
                            blobs_ok = false;
                            break;
                        }
                    }
                    if (!blobs_ok) break;
                }
            }
            free(vw->owner);
            ok = blobs_ok;
        }
    }

    close_file_io(&vw->fio);
    free(vw);
    return ok;
}

static wr_err_t enqueue_dir(dir_node_t **head, dir_node_t **tail,
                            const char *path, uint32_t depth) {
    size_t plen = strlen(path);
    dir_node_t *node = (dir_node_t *)malloc(sizeof(*node) + plen + 1u);
    if (!node) return WR_ERR_NOMEM;
    node->next  = NULL;
    node->depth = depth;
    memcpy(node->path, path, plen + 1u);
    if (*tail) (*tail)->next = node;
    else       *head = node;
    *tail = node;
    return WR_OK;
}

static wr_err_t recover_single_dir(const char *dir_path, uint32_t depth,
                                   dir_node_t **q_head, dir_node_t **q_tail,
                                   wr_ikb_recover_stats_t *stats,
                                   struct stat *st_buf) {
    DIR *dir = opendir(dir_path);
    if (!dir) return WR_ERR_STORAGE;

    bool mutated = false;
    bool saw_bak = false;
    struct dirent *de;

    /* Pass 1: publish/clean *.ikc.tmp & *.ikb.tmp first, record whether any
     * *.ikc.bak / *.ikb.bak exist, and enqueue child directories using d_type
     * when available so regular files never trigger redundant stat() syscalls. */
    while ((de = readdir(dir)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        size_t nlen = strlen(name);
        bool is_ikb_tmp = has_inkbook_aux_suffix(name, nlen, ".ikb.tmp");
        bool is_ikc_tmp = has_inkbook_aux_suffix(name, nlen, ".ikc.tmp");
        if (is_ikb_tmp || is_ikc_tmp) {
            char *tmp_p  = alloc_child_path(dir_path, name, nlen);
            char *base_p = alloc_child_path(dir_path, name, nlen - 4u);
            if (!tmp_p || !base_p) {
                free(tmp_p);
                free(base_p);
                closedir(dir);
                return WR_ERR_NOMEM;
            }
            if (stat(tmp_p, st_buf) == 0 && S_ISREG(st_buf->st_mode)) {
                bool base_exists = (stat(base_p, st_buf) == 0);
                bool base_valid  = base_exists && S_ISREG(st_buf->st_mode) &&
                                   validate_tmp_inkbook_artifact(base_p, is_ikb_tmp);
                if (!base_valid && validate_tmp_inkbook_artifact(tmp_p, is_ikb_tmp)) {
                    if (base_exists) {
                        (void)remove(base_p);
                    }
                    if (rename(tmp_p, base_p) == 0) {
                        stats->tmp_published++;
                        mutated = true;
                    }
                } else {
                    if (remove(tmp_p) == 0) {
                        stats->tmp_removed++;
                        mutated = true;
                    }
                }
            }
            free(tmp_p);
            free(base_p);
            continue;
        }

        if (has_inkbook_aux_suffix(name, nlen, ".ikb.bak") ||
            has_inkbook_aux_suffix(name, nlen, ".ikc.bak")) {
            saw_bak = true;
            continue;
        }

        if (depth < WR_RECOVER_MAX_DEPTH) {
            bool is_dir = false;
            bool need_stat = true;
#if defined(DT_DIR) && defined(DT_UNKNOWN)
            if (de->d_type == DT_DIR) {
                is_dir    = true;
                need_stat = false;
            } else if (de->d_type != DT_UNKNOWN) {
                need_stat = false;
            }
#endif
            if (is_dir || need_stat) {
                char *child = alloc_child_path(dir_path, name, nlen);
                if (!child) {
                    closedir(dir);
                    return WR_ERR_NOMEM;
                }
                if (need_stat) {
#ifndef ESP_PLATFORM
                    int s_rc = lstat(child, st_buf);
#else
                    int s_rc = stat(child, st_buf);
#endif
                    is_dir = (s_rc == 0 && S_ISDIR(st_buf->st_mode));
                }
                if (is_dir) {
                    wr_err_t qrc = enqueue_dir(q_head, q_tail, child, depth + 1u);
                    if (qrc != WR_OK) {
                        free(child);
                        closedir(dir);
                        return qrc;
                    }
                }
                free(child);
            }
        }
    }
    closedir(dir);

    /* Pass 2: ONLY if Pass 1 observed *.ikc.bak or *.ikb.bak, process them now
     * (after all .tmp files in this directory have been published/cleaned). */
    if (saw_bak) {
        dir = opendir(dir_path);
        if (!dir) return WR_ERR_STORAGE;
        while ((de = readdir(dir)) != NULL) {
            const char *name = de->d_name;
            size_t nlen = strlen(name);
            bool is_ikb_bak = has_inkbook_aux_suffix(name, nlen, ".ikb.bak");
            bool is_ikc_bak = has_inkbook_aux_suffix(name, nlen, ".ikc.bak");
            if (!is_ikb_bak && !is_ikc_bak) continue;

            char *bak_p  = alloc_child_path(dir_path, name, nlen);
            char *base_p = alloc_child_path(dir_path, name, nlen - 4u);
            if (!bak_p || !base_p) {
                free(bak_p);
                free(base_p);
                closedir(dir);
                return WR_ERR_NOMEM;
            }
            if (stat(bak_p, st_buf) == 0 && S_ISREG(st_buf->st_mode)) {
                bool base_exists = (stat(base_p, st_buf) == 0);
                bool base_valid  = base_exists && S_ISREG(st_buf->st_mode) &&
                                   validate_tmp_inkbook_artifact(base_p, is_ikb_bak);
                if (base_valid) {
                    if (remove(bak_p) == 0) {
                        stats->bak_cleaned++;
                        mutated = true;
                    }
                } else if (validate_tmp_inkbook_artifact(bak_p, is_ikb_bak)) {
                    if (base_exists) {
                        (void)remove(base_p);
                    }
                    if (rename(bak_p, base_p) == 0) {
                        stats->bak_rolled_back++;
                        mutated = true;
                    }
                } else {
                    if (remove(bak_p) == 0) {
                        stats->bak_cleaned++;
                        mutated = true;
                    }
                }
            }
            free(bak_p);
            free(base_p);
        }
        closedir(dir);
    }

    if (mutated) {
#ifndef ESP_PLATFORM
        int dfd = open(dir_path, O_RDONLY);
        if (dfd >= 0) {
            (void)fsync(dfd);
            (void)close(dfd);
        }
#endif
    }
    return WR_OK;
}

wr_err_t wr_ikb_recover_atomic_files_ex(const char *root_dir,
                                         wr_ikb_recover_stats_t *out_stats) {
    if (!root_dir || !root_dir[0]) return WR_ERR_INVALID_ARG;

    struct stat *st_buf = (struct stat *)malloc(sizeof(*st_buf));
    if (!st_buf) return WR_ERR_NOMEM;

    if (stat(root_dir, st_buf) != 0 || !S_ISDIR(st_buf->st_mode)) {
        free(st_buf);
        return WR_ERR_STORAGE;
    }

    wr_ikb_recover_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    dir_node_t *head = NULL;
    dir_node_t *tail = NULL;
    wr_err_t rc = enqueue_dir(&head, &tail, root_dir, 0u);

    while (rc == WR_OK && head != NULL) {
        dir_node_t *cur = head;
        head = cur->next;
        if (!head) tail = NULL;

        rc = recover_single_dir(cur->path, cur->depth, &head, &tail, &stats, st_buf);
        free(cur);
    }

    while (head != NULL) {
        dir_node_t *nxt = head->next;
        free(head);
        head = nxt;
    }

    free(st_buf);
    if (rc == WR_OK && out_stats) {
        *out_stats = stats;
    }
    return rc;
}

wr_err_t wr_ikb_recover_atomic_files(const char *root_dir) {
    return wr_ikb_recover_atomic_files_ex(root_dir, NULL);
}
