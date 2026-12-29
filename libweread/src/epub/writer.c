#define _POSIX_C_SOURCE 200809L
#include "zip.h"
#include <sys/stat.h>
#include <time.h>

/* The catalog, central directory and endnotes use SD scratch files. Only the
 * current chapter's resource keys and extension patch positions stay in RAM. */
typedef struct {
    int32_t uid, index, level, words;
    char title[WR_MAX_TITLE_LEN];
} row_t;
typedef struct {
    long pos;
    char key[WR_IMAGE_KEY_LEN], ext[4];
} picture_t;

struct wr_epub_writer {
    wr_client_t *c;
    wr_book_t book;
    ep_zip_t zip;
    FILE *toc, *notes;
    size_t expected, count, note_count;
    int32_t uid, last_uid;
    picture_t images[256];
    size_t refs, resolved;
    char cover[4];
    int heading;
    bool has_content, new_para;
    bool allow_missing_images;
    wr_err_t error;
};

static bool xml(FILE *f, const uint8_t *p, size_t n) {
    while (n--) {
        unsigned ch = *p++;
        switch (ch) {
            case '<': fputs("&lt;", f); break;
            case '>': fputs("&gt;", f); break;
            case '&': fputs("&amp;", f); break;
            case '"': fputs("&quot;", f); break;
            case '\n': fputs("&#10;", f); break;
            default: if (ch >= 32 || ch == '\t') fputc((int)ch, f);
        }
    }
    return !ferror(f);
}

static void label(FILE *f, const char *s) {
    if (s) xml(f, (const uint8_t *)s, strlen(s));
}

static void header(FILE *f, const char *title) {
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
          "<html xmlns=\"http://www.w3.org/1999/xhtml\" xmlns:epub=\"http://www.idpf.org/2007/ops\" "
          "xml:lang=\"zh-CN\"><head><title>", f);
    label(f, title);
    fputs("</title><link rel=\"stylesheet\" type=\"text/css\" href=\"style.css\"/></head><body>", f);
}

static bool element(const wr_element_t *e, void *ctx) {
    wr_epub_writer_t *w = ctx;
    FILE *f = w->zip.output.fp;
    switch (e->type) {
        case WR_ELEMENT_PARAGRAPH_BEGIN: fputs("<p>", f); break;
        case WR_ELEMENT_HEADING:
            w->heading = e->level;
            fprintf(f, "<h%d>", e->level);
            break;
        case WR_ELEMENT_PARAGRAPH_END:
            if (w->heading) fprintf(f, "</h%d>\n", w->heading);
            else fputs("</p>\n", f);
            w->heading = 0;
            break;
        case WR_ELEMENT_LINE_BREAK: fputs("<br/>", f); break;
        case WR_ELEMENT_TEXT: break;
        case WR_ELEMENT_FOOTNOTE: {
            if (!w->notes) {
                fputs("<img class=\"qqreader-footnote\" alt=\"", f);
                label(f, e->note);
                fputs("\"/>", f);
                w->has_content = true;
                break;
            }
            if (!w->note_count) header(w->notes, "注释");
            unsigned id = (unsigned)++w->note_count;
            fprintf(f, "<a epub:type=\"noteref\" href=\"notes.xhtml#n%u\" id=\"r%u\">"
                       "<img class=\"qqreader-footnote\" src=\"note.svg\" alt=\"", id, id);
            label(f, e->note);
            fputs("\"/></a>", f);
            fprintf(w->notes, "<aside epub:type=\"footnote\" id=\"n%u\"><p>"
                    "<a href=\"c%ld.xhtml#r%u\">[%u]</a> ", id, (long)w->uid, id, id);
            label(w->notes, e->note);
            fputs("</p></aside>\n", w->notes);
            if (ferror(w->notes)) return false;
            w->has_content = true;
            break;
        }
        case WR_ELEMENT_IMAGE:
        case WR_ELEMENT_INLINE_IMAGE: {
            if (e->image_index != w->refs || w->refs >= 256) return false;
            bool block = e->type == WR_ELEMENT_IMAGE;
            if (block) fputs("<figure>", f);
            fprintf(f, "<img class=\"%s\" src=\"images/i%ld-%u.", block ? "figure" : "s-pic",
                    (long)w->uid, (unsigned)w->refs);
            long pos = ftell(f);
            if (pos < 0) return false;
            w->images[w->refs++].pos = pos;
            fputs("xxx\" alt=\"", f);
            label(f, e->alt);
            fputs("\"/>", f);
            if (block) fputs("</figure>\n", f);
            w->has_content = true;
            break;
        }
    }
    return !ferror(f);
}

static bool text(const uint8_t *p, size_t n, void *ctx) {
    wr_epub_writer_t *w = ctx;
    FILE *f = w->zip.output.fp;
    if (w->book.format == WR_FORMAT_TXT) {
        for (size_t i = 0; i < n; i++) {
            if (p[i] == '\r' || p[i] == '\n') { w->new_para = true; continue; }
            if (w->new_para) {
                fputs(w->has_content ? "</p>\n<p>" : "<p>", f);
                w->new_para = false;
            }
            w->has_content = true;
            if (!xml(f, p + i, 1)) return false;
        }
        return true;
    }
    if (n && *p == '\n') return true; /* Already represented by block or br. */
    if (n) w->has_content = true;
    return xml(f, p, n);
}

static bool extension(wr_client_t *c, const char *key, char ext[4]) {
    char path[WR_PATH_CAP];
    FILE *f = NULL;
    if (wr_cache_path(c, key, "img", path)) f = fopen(path, "rb");
    if (!f && wr_cache_path(c, key, "cover", path)) f = fopen(path, "rb");
    if (!f) return false;
    int first = fgetc(f);
    fclose(f);
    if (first != 0xff && first != 0x89) return false;
    strcpy(ext, first == 0xff ? "jpg" : "png");
    return true;
}

static bool image(const wr_image_ref_t *ref, void *ctx) {
    wr_epub_writer_t *w = ctx;
    if (w->resolved >= w->refs) return false;
    picture_t *p = &w->images[w->resolved++];
    if (!*ref->key || !extension(w->c, ref->key, p->ext)) {
        if (w->allow_missing_images) {
            p->key[0] = '\0';
            strcpy(p->ext, "png");
            return true;
        }
        w->error = WR_ERR_ARCHIVE;
        return false;
    }
    strcpy(p->key, ref->key);
    return true;
}

static bool write_chunk(const uint8_t *data, size_t n, void *ctx) {
    return fwrite(data, 1, n, ctx) == n;
}

static bool add_image(wr_epub_writer_t *w, const char *name, const char *key) {
    return ep_start(&w->zip, name) &&
           wr_image_read(w->c, key, write_chunk, w->zip.output.fp) == WR_OK && ep_end(&w->zip);
}

static bool entry(ep_zip_t *z, const char *name, const char *body) {
    return ep_start(z, name) && fputs(body, z->output.fp) >= 0 && ep_end(z);
}

static wr_err_t init(wr_epub_writer_t *w) {
    ep_zip_t *z = &w->zip;
    char path[WR_PATH_CAP + sizeof(".toc") - 1];
    if (wr_epub_path(w->c, &w->book, path, sizeof(path)) != WR_OK || !ep_open(z, path))
        return WR_ERR_STORAGE;
    snprintf(path, sizeof(path), "%s.toc", z->output.path);
    w->toc = fopen(path, "w+b");
    snprintf(path, sizeof(path), "%s.end", z->output.path);
    w->notes = fopen(path, "w+b");
    if (!w->toc || !w->notes ||
        !entry(z, "mimetype", "application/epub+zip") ||
        !entry(z, "META-INF/container.xml",
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
               "<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
               "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/>"
               "</rootfiles></container>") ||
        !entry(z, "OEBPS/style.css",
               "p{text-indent:2em;line-height:1.75}figure{text-align:center;margin:1em 0}"
               "img{max-width:100%;height:auto}.s-pic{height:1em;vertical-align:middle}"
               ".qqreader-footnote{width:.85em;height:.85em;vertical-align:super}"))
        return WR_ERR_STORAGE;
    if (w->book.cover[0]) {
        char key[WR_IMAGE_KEY_LEN], name[EP_NAME];
        wr_err_t rc = wr_book_cover(w->c, &w->book, key);
        if (rc != WR_OK) return rc;
        if (!extension(w->c, key, w->cover)) return WR_ERR_ARCHIVE;
        snprintf(name, sizeof(name), "OEBPS/images/cover.%s", w->cover);
        if (!add_image(w, name, key) || !ep_start(z, "OEBPS/cover.xhtml")) return WR_ERR_STORAGE;
        header(z->output.fp, w->book.title);
        fprintf(z->output.fp, "<img src=\"images/cover.%s\" alt=\"封面\"/></body></html>", w->cover);
        if (!ep_end(z)) return WR_ERR_STORAGE;
    }
    return WR_OK;
}

wr_err_t wr_epub_begin(wr_client_t *c, const wr_book_t *b, size_t chapters, wr_epub_writer_t **out) {
    if (!c || !b || !*b->book_id || !out || !chapters || chapters > 65000 ||
        (b->format != WR_FORMAT_EPUB && b->format != WR_FORMAT_TXT)) return WR_ERR_INVALID_ARG;
    *out = NULL;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;
    wr_epub_writer_t *w = wr_alloc(&c->hal, sizeof(*w));
    if (!w) return WR_ERR_NOMEM;
    memset(w, 0, sizeof(*w));
    w->book = *b;
    w->c = c;
    w->expected = chapters;
    wr_err_t rc = init(w);
    if (rc != WR_OK) { wr_epub_abort(w); return rc; }
    *out = w;
    return WR_OK;
}

static bool append_row(wr_epub_writer_t *w, const wr_chapter_t *ch) {
    row_t row;
    if (w->count && ch->chapter_uid <= w->last_uid) {
        if (fseek(w->toc, 0, SEEK_SET)) return false;
        for (size_t i = 0; i < w->count; i++)
            if (fread(&row, sizeof(row), 1, w->toc) != 1 || row.uid == ch->chapter_uid) return false;
        if (fseek(w->toc, 0, SEEK_END)) return false;
    }
    if (ch->chapter_uid > w->last_uid) w->last_uid = ch->chapter_uid;
    row = (row_t){.uid=ch->chapter_uid, .index=ch->chapter_idx, .level=ch->level, .words=ch->word_count};
    if (ch->title[0]) strcpy(row.title, ch->title);
    else snprintf(row.title, sizeof(row.title), "第 %u 章", (unsigned)w->count + 1);
    return fwrite(&row, sizeof(row), 1, w->toc) == 1;
}

static bool same_account(wr_epub_writer_t *w) {
    char name[WR_PATH_CAP];
    return wr_epub_path(w->c, &w->book, name, sizeof(name)) == WR_OK &&
           !strcmp(name, w->zip.output.path);
}

static wr_err_t write_chapter_source(wr_epub_writer_t *w, const wr_chapter_t *ch,
                                     bool offline, bool from_raw) {
    char name[EP_NAME];
    w->uid = ch->chapter_uid;
    w->refs = w->resolved = 0;
    w->new_para = true;
    w->has_content = false;
    snprintf(name, sizeof(name), "OEBPS/c%ld.xhtml", (long)w->uid);
    if (!ep_start(&w->zip, name)) return w->error = WR_ERR_STORAGE;
    FILE *f = w->zip.output.fp;
    if (offline) fputs("<html><body>", f);
    else header(f, ch->title[0] ? ch->title : w->book.title);
    wr_reader_t reader = {.on_text=text, .on_image=image, .ctx=w};
    wr_err_t rc = from_raw
                      ? wr_unpack_raw_chapter(w->c, &w->book, ch->chapter_uid, &reader, element, false)
                      : wr_export_chapter(w->c, &w->book, ch, &reader, element, offline);
    if (w->error) return w->error;
    if (rc != WR_OK) return w->error = rc;
    if (!w->has_content || w->resolved != w->refs) return w->error = WR_ERR_ARCHIVE;
    if (w->book.format == WR_FORMAT_TXT) fputs("</p>", f);
    fputs("</body></html>", f);
    long end = ftell(f);
    for (size_t i = 0; i < w->refs; i++) {
        picture_t *p = &w->images[i];
        if (fseek(f, p->pos, SEEK_SET) || fputs(p->ext, f) < 0) return w->error = WR_ERR_STORAGE;
    }
    if (end < 0 || fseek(f, end, SEEK_SET) || !ep_end(&w->zip)) return w->error = WR_ERR_STORAGE;
    for (size_t i = 0; i < w->refs; i++) {
        picture_t *p = &w->images[i];
        if (!p->key[0]) continue;
        snprintf(name, sizeof(name), "OEBPS/images/i%ld-%u.%s", (long)w->uid, (unsigned)i, p->ext);
        if (!add_image(w, name, p->key)) return w->error = WR_ERR_STORAGE;
    }
    w->count++;
    return WR_OK;
}

static wr_err_t write_chapter(wr_epub_writer_t *w, const wr_chapter_t *ch, bool offline) {
    return write_chapter_source(w, ch, offline, false);
}

wr_err_t wr_epub_add(wr_epub_writer_t *w, const wr_chapter_t *ch) {
    if (!w || !ch || ch->chapter_uid < 0 || w->count >= w->expected) return WR_ERR_INVALID_ARG;
    if (w->error != WR_OK) return w->error;
    if (!same_account(w)) return w->error = WR_ERR_NOT_LOGGED_IN;
    if (!append_row(w, ch)) return w->error = WR_ERR_STORAGE;
    return write_chapter(w, ch, false);
}

static bool json_string(wr_epub_writer_t *w, const char *s) {
    wr_buf_t buf;
    wr_buf_init(&buf, &w->c->hal, 2048);
    bool ok = wr_json_write_escaped_str(&buf, s) && wr_buf_terminate(&buf) &&
              fputs((const char *)buf.data, w->zip.output.fp) >= 0;
    wr_buf_free(&buf);
    return ok;
}

enum section { INDEX, NAV, SPINE };
static bool rows(wr_epub_writer_t *w, enum section section) {
    FILE *f = w->zip.output.fp;
    if (ferror(w->toc) || fseek(w->toc, 0, SEEK_SET)) return false;
    for (size_t i = 0; i < w->count; i++) {
        row_t row;
        if (fread(&row, sizeof(row), 1, w->toc) != 1) return false;
        if (section == INDEX) {
            fprintf(f, "%s\n{\"uid\":%ld,\"index\":%ld,\"level\":%ld,\"wordCount\":%ld,\"title\":",
                    i ? "," : "", (long)row.uid, (long)row.index, (long)row.level, (long)row.words);
            if (!json_string(w, row.title)) return false;
            fputc('}', f);
        } else if (section == NAV) {
            fprintf(f, "<li><a href=\"c%ld.xhtml\">", (long)row.uid);
            label(f, row.title);
            fputs("</a></li>\n", f);
        } else fprintf(f, "<itemref idref=\"c%ld\"/>\n", (long)row.uid);
    }
    return !ferror(f);
}

static bool manifest(wr_epub_writer_t *w) {
    ep_zip_t *z = &w->zip;
    FILE *f = z->output.fp;
    if (fseek(z->dir, 0, SEEK_SET)) return false;
    for (unsigned i = 0; i < z->count; i++) {
        char name[EP_NAME];
        uint32_t offset, size, crc;
        if (!ep_next(z->dir, name, &offset, &size, &crc)) return false;
        if (strncmp(name, "OEBPS/", 6)) continue;
        char *href = name + 6;
        const char *type = wr_ends_with_ci(href, ".jpg") ? "image/jpeg" :
                           wr_ends_with_ci(href, ".png") ? "image/png" :
                           wr_ends_with_ci(href, ".svg") ? "image/svg+xml" :
                           wr_ends_with_ci(href, ".css") ? "text/css" : "application/xhtml+xml";
        const char *prop = !strcmp(href, "nav.xhtml") ? " properties=\"nav\"" :
                           !strncmp(href, "images/cover.", 13) ? " properties=\"cover-image\"" : "";
        if (*href == 'c' && href[1] >= '0' && href[1] <= '9')
            fprintf(f, "<item id=\"%.*s\"", (int)strcspn(href, "."), href);
        else if (!strcmp(href, "cover.xhtml")) fputs("<item id=\"cover\"", f);
        else if (!strcmp(href, "notes.xhtml")) fputs("<item id=\"notes\"", f);
        else fprintf(f, "<item id=\"e%u\"", i);
        fprintf(f, " href=\"%s\" media-type=\"%s\"%s/>\n", href, type, prop);
    }
    return !ferror(f);
}

static bool documents(wr_epub_writer_t *w) {
    ep_zip_t *z = &w->zip;
    FILE *f = z->output.fp;
    const wr_book_t *b = &w->book;
    if (w->note_count) {
        fputs("</body></html>", w->notes);
        if (!ep_start(z, "OEBPS/notes.xhtml") || !ep_copy(z, w->notes) || !ep_end(z) ||
            !entry(z, "OEBPS/note.svg",
                   "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 20 20\" width=\"20\" height=\"20\">"
                   "<rect x=\"1\" y=\"1\" width=\"18\" height=\"18\" rx=\"4\" fill=\"#deece5\"/>"
                   "<text x=\"10\" y=\"15\" text-anchor=\"middle\" font-size=\"14\" fill=\"#175941\">注</text></svg>"))
            return false;
    }
    if (!ep_start(z, "META-INF/weread.json")) return false;
    fputs("{\"schema\":1,\"book\":{\"id\":", f);
    if (!json_string(w, b->book_id)) return false;
    fputs(",\"title\":", f);
    if (!json_string(w, b->title)) return false;
    fputs(",\"author\":", f);
    if (!json_string(w, b->author)) return false;
    fprintf(f, ",\"format\":\"%s\",\"version\":%ld,\"hasCover\":%s,\"chapterSize\":%u},"
            "\"cover\":\"%s%s\",\"chapters\":[", b->format == WR_FORMAT_TXT ? "txt" : "epub",
            (long)b->version, *w->cover ? "true" : "false", (unsigned)w->count,
            *w->cover ? "cover." : "", w->cover);
    if (!rows(w, INDEX)) return false;
    fputs("\n]}", f);
    if (ftell(f) - z->start > 16L * 1024 * 1024 ||
        !ep_end(z) || !ep_start(z, "OEBPS/nav.xhtml")) return false;
    header(f, "目录");
    fputs("<nav epub:type=\"toc\" id=\"toc\"><h1>目录</h1><ol>", f);
    if (!rows(w, NAV)) return false;
    fputs("</ol></nav></body></html>", f);
    if (!ep_end(z) || !ep_start(z, "OEBPS/content.opf")) return false;
    time_t now = (time_t)(w->c->hal.now_ms(w->c->hal.ctx) / 1000);
    char date[32];
    struct tm utc;
    if (!gmtime_r(&now, &utc) || !strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", &utc)) return false;
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
          "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" unique-identifier=\"book-id\">"
          "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
          "<dc:identifier id=\"book-id\">weread:", f);
    label(f, b->book_id);
    fprintf(f, ":%ld</dc:identifier><dc:title>", (long)b->version);
    label(f, *b->title ? b->title : b->book_id);
    fputs("</dc:title><dc:language>zh-CN</dc:language>", f);
    if (b->author[0]) { fputs("<dc:creator>", f); label(f, b->author); fputs("</dc:creator>", f); }
    fprintf(f, "<meta property=\"dcterms:modified\">%s</meta></metadata><manifest>\n", date);
    if (!manifest(w)) return false;
    fputs("</manifest><spine>", f);
    if (*w->cover) fputs("<itemref idref=\"cover\"/>", f);
    if (!rows(w, SPINE)) return false;
    if (w->note_count) fputs("<itemref idref=\"notes\" linear=\"no\"/>", f);
    fputs("</spine></package>", f);
    return ep_end(z);
}

static bool dispose(wr_epub_writer_t *w, bool commit) {
    char path[WR_PATH_CAP + sizeof(".toc") - 1];
    if (w->toc) {
        if (fclose(w->toc)) commit = false;
        snprintf(path, sizeof(path), "%s.toc", w->zip.output.path);
        remove(path);
    }
    if (w->notes) {
        if (fclose(w->notes)) commit = false;
        snprintf(path, sizeof(path), "%s.end", w->zip.output.path);
        remove(path);
    }
    bool ok = ep_close(&w->zip, commit);
    wr_free(&w->c->hal, w);
    return ok;
}

/* The private chapter container needs only XHTML and the referenced images.
 * No cover, book index, navigation, notes spool or global chapter list. */
wr_err_t wr_offline_save(wr_client_t *c, const wr_book_t *b, const wr_chapter_t *ch) {
    if (!ch || ch->chapter_uid < 0 || !b ||
        (b->format != WR_FORMAT_EPUB && b->format != WR_FORMAT_TXT)) return WR_ERR_INVALID_ARG;
    char path[WR_PATH_CAP];
    wr_err_t rc = ep_path(c, b, ch->chapter_uid, path);
    if (rc != WR_OK) return rc;
    wr_epub_writer_t *w = wr_alloc(&c->hal, sizeof(*w));
    if (!w) return WR_ERR_NOMEM;
    memset(w, 0, sizeof(*w));
    w->c = c;
    w->book = *b;
    rc = ep_open(&w->zip, path) ? write_chapter(w, ch, true) : WR_ERR_STORAGE;
    if (!dispose(w, rc == WR_OK) && rc == WR_OK) rc = WR_ERR_STORAGE;
    if (rc == WR_OK && b->title[0]) {
        struct stat st;
        if (wr_store_book_meta_path(c, b->book_id, path, sizeof(path)) == WR_OK &&
            stat(path, &st) != 0) {
            (void)wr_store_save_book_meta(c, b);
        }
    }
    return rc;
}

wr_err_t wr_raw_chapter_unpack_to_wrc(wr_client_t *c, const wr_book_t *b, int32_t uid) {
    if (!c || !b || !*b->book_id || uid < 0 ||
        (b->format != WR_FORMAT_EPUB && b->format != WR_FORMAT_TXT)) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c)) return WR_ERR_NOT_LOGGED_IN;
    char *path = wr_alloc(&c->hal, WR_PATH_CAP);
    if (!path) return WR_ERR_NOMEM;
    wr_err_t rc = ep_path(c, b, uid, path);
    if (rc != WR_OK) { wr_free(&c->hal, path); return rc; }
    wr_epub_writer_t *w = wr_alloc(&c->hal, sizeof(*w));
    if (!w) { wr_free(&c->hal, path); return WR_ERR_NOMEM; }
    memset(w, 0, sizeof(*w));
    w->c = c;
    w->book = *b;
    w->allow_missing_images = true;
    wr_chapter_t ch;
    memset(&ch, 0, sizeof(ch));
    ch.chapter_uid = uid;
    rc = ep_open(&w->zip, path) ? write_chapter_source(w, &ch, true, true) : WR_ERR_STORAGE;
    if (!dispose(w, rc == WR_OK) && rc == WR_OK) rc = WR_ERR_STORAGE;
    wr_free(&c->hal, path);
    return rc;
}

wr_err_t wr_epub_finish(wr_epub_writer_t *w) {
    if (!w) return WR_ERR_INVALID_ARG;
    wr_client_t *c = w->c;
    wr_book_t book = w->book;
    wr_err_t rc = w->error;
    if (rc == WR_OK && !same_account(w)) rc = WR_ERR_NOT_LOGGED_IN;
    if (rc == WR_OK && w->count != w->expected) rc = WR_ERR_ARCHIVE;
    if (rc == WR_OK && !documents(w)) rc = WR_ERR_STORAGE;
    if (!dispose(w, rc == WR_OK) && rc == WR_OK) rc = WR_ERR_STORAGE;
    if (rc == WR_OK && book.title[0]) (void)wr_store_save_book_meta(c, &book);
    return rc;
}

void wr_epub_abort(wr_epub_writer_t *w) {
    if (w) dispose(w, false);
}
