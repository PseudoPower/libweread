#define _POSIX_C_SOURCE 200809L
#include "zip.h"
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t u32(const uint8_t *p) { return u16(p) | ((uint32_t)u16(p + 2) << 16); }
static void put16(uint8_t *p, unsigned n) { p[0] = (uint8_t)n; p[1] = (uint8_t)(n >> 8); }
static void put32(uint8_t *p, uint32_t n) { put16(p, n); put16(p + 2, n >> 16); }

bool wr_epub_key(const wr_book_t *b, char key[WR_IMAGE_KEY_LEN]) {
    if (!b || !*b->book_id || !key) return false;
    char id[128];
    int n = snprintf(id, sizeof(id), "epub|%s|%ld", b->book_id, (long)b->version);
    if (n <= 0 || n >= (int)sizeof(id)) return false;
    wr_cache_key(id, key);
    return true;
}

wr_err_t wr_epub_path(wr_client_t *c, const wr_book_t *b, char *out, size_t cap) {
    if (!c || !b || !*b->book_id || !out) return WR_ERR_INVALID_ARG;
    char vdir[WR_PATH_CAP];
    wr_err_t rc = wr_store_version_dir(c, b, vdir, sizeof(vdir));
    if (rc != WR_OK) return rc;
    int n = snprintf(out, cap, "%s/book.epub", vdir);
    return (n > 0 && (size_t)n < cap) ? WR_OK : WR_ERR_INVALID_ARG;
}

bool wr_offline_key(const wr_book_t *b, int32_t uid, char key[WR_IMAGE_KEY_LEN]) {
    if (!b || !*b->book_id || uid < 0 || !key) return false;
    char id[128];
    int n = snprintf(id, sizeof(id), "chapter1|%s|%ld|%d|%ld", b->book_id, (long)b->version,
                     (int)b->format, (long)uid);
    if (n <= 0 || n >= (int)sizeof(id)) return false;
    wr_cache_key(id, key);
    return true;
}

wr_err_t ep_path(wr_client_t *c, const wr_book_t *b, int32_t uid, char path[WR_PATH_CAP]) {
    if (uid == -1) return wr_epub_path(c, b, path, WR_PATH_CAP);
    if (!c || !b || !*b->book_id || uid < 0) return WR_ERR_INVALID_ARG;
    return wr_store_chapter_path(c, b, uid, "wrc", path, WR_PATH_CAP);
}

wr_err_t wr_offline_path(wr_client_t *c, const wr_book_t *b, int32_t uid, char *out, size_t cap) {
    if (!out || uid < 0) return WR_ERR_INVALID_ARG;
    char name[WR_PATH_CAP];
    wr_err_t rc = ep_path(c, b, uid, name);
    if (rc != WR_OK) return rc;
    if (strlen(name) >= cap) return WR_ERR_INVALID_ARG;
    strcpy(out, name);
    return WR_OK;
}

wr_err_t wr_offline_stat(wr_client_t *c, const wr_book_t *b, int32_t uid,
                          uint32_t *bytes, uint32_t *crc32) {
    if (!bytes || !crc32 || uid < 0) return WR_ERR_INVALID_ARG;
    char path[WR_PATH_CAP];
    wr_err_t rc = ep_path(c, b, uid, path);
    if (rc != WR_OK) return rc;
    FILE *f = fopen(path, "rb");
    if (!f) return WR_ERR_STORAGE;
    uint8_t *buf = wr_alloc(&c->hal, EP_BLOCK);
    if (!buf) { fclose(f); return WR_ERR_NOMEM; }
    uint32_t size = 0, crc = 0;
    size_t n;
    while ((n = fread(buf, 1, EP_BLOCK, f))) {
        if (n > INT32_MAX - size) { rc = WR_ERR_ARCHIVE; break; }
        size += (uint32_t)n;
        crc = wr_crc32(crc, buf, n);
    }
    if (ferror(f) || !size) rc = WR_ERR_STORAGE;
    wr_free(&c->hal, buf);
    fclose(f);
    if (rc == WR_OK) { *bytes = size; *crc32 = crc; }
    return rc;
}

bool ep_open(ep_zip_t *z, const char *path) {
    if (!path || strlen(path) + 6 > sizeof(z->output.temp)) return false;
    if (!wr_ensure_parent_dir(path)) return false;
    strcpy(z->output.path, path);
    snprintf(z->output.temp, sizeof(z->output.temp), "%s.part", path);
    z->output.fp = fopen(z->output.temp, "w+b");
    char tmp[WR_PATH_CAP];
    snprintf(tmp, sizeof(tmp), "%s.dir", path);
    if (z->output.fp) z->dir = fopen(tmp, "w+b");
    return z->dir != NULL;
}

bool ep_start(ep_zip_t *z, const char *name) {
    size_t len = strlen(name);
    if (!len || len >= EP_NAME || z->count >= 65534 || z->name[0]) return false;
    FILE *out = z->output.fp;
    z->start = ftell(out);
    if (z->start < 0 || z->start > INT32_MAX) return false;
    strcpy(z->name, name);
    uint8_t header[30] = {0x50,0x4b,3,4,20,0,0,0,0,0,0,0,33,0};
    put16(header + 26, (unsigned)len);
    return fwrite(header, 1, sizeof(header), out) == sizeof(header) && fwrite(name, 1, len, out) == len;
}

bool ep_end(ep_zip_t *z) {
    FILE *out = z->output.fp;
    long end = ftell(out);
    size_t len = strlen(z->name);
    if (!len || end < 0 || end > INT32_MAX || ferror(out)) return false;
    long start = z->start + 30 + (long)len;
    if (end < start || fseek(out, start, SEEK_SET)) return false;
    uint32_t size = (uint32_t)(end - start), crc = 0;
    for (uint32_t left = size; left;) {
        size_t n = left < EP_BLOCK ? left : EP_BLOCK;
        if (fread(z->block, 1, n, out) != n) return false;
        crc = wr_crc32(crc, z->block, n);
        left -= (uint32_t)n;
    }
    uint8_t central[46] = {0x50,0x4b,1,2,20,0,20,0,0,0,0,0,0,0,33,0};
    put32(central + 16, crc);
    put32(central + 20, size);
    put32(central + 24, size);
    put16(central + 28, (unsigned)len);
    put32(central + 42, (uint32_t)z->start);
    if (fseek(out, z->start + 14, SEEK_SET) || fwrite(central + 16, 1, 12, out) != 12 ||
        fseek(out, end, SEEK_SET) || fseek(z->dir, 0, SEEK_END) ||
        fwrite(central, 1, sizeof(central), z->dir) != sizeof(central) ||
        fwrite(z->name, 1, len, z->dir) != len) return false;
    z->name[0] = 0;
    z->count++;
    return true;
}

bool ep_copy(ep_zip_t *z, FILE *src) {
    if (ferror(src) || fseek(src, 0, SEEK_SET)) return false;
    size_t n;
    while ((n = fread(z->block, 1, EP_BLOCK, src)))
        if (fwrite(z->block, 1, n, z->output.fp) != n) return false;
    return !ferror(src);
}

static bool seal(ep_zip_t *z) {
    FILE *out = z->output.fp;
    long start = ftell(out);
    if (z->name[0] || start < 0 || !ep_copy(z, z->dir)) return false;
    long end = ftell(out);
    if (end <= start || end > INT32_MAX - 22) return false;
    uint8_t footer[22] = {0x50,0x4b,5,6};
    put16(footer + 8, z->count);
    put16(footer + 10, z->count);
    put32(footer + 12, (uint32_t)(end - start));
    put32(footer + 16, (uint32_t)start);
    return fwrite(footer, 1, sizeof(footer), out) == sizeof(footer) &&
           !ferror(out) && !fflush(out) && !fsync(fileno(out));
}

static bool verify_record(FILE *f, uint8_t *block, const char *name, uint32_t offset,
                          uint32_t left, uint32_t crc) {
    if (ftell(f) != (long)offset) return false;
    char actual[EP_NAME];
    uint8_t h[30];
    size_t len = strlen(name);
    if (fread(h, 1, 30, f) != 30 || u32(h) != 0x04034b50 || u32(h + 6) ||
        u32(h + 14) != crc || u32(h + 18) != left || u32(h + 22) != left ||
        u32(h + 26) != len || fread(actual, 1, len, f) != len || memcmp(name, actual, len))
        return false;
    uint32_t sum = 0;
    while (left) {
        size_t n = left < EP_BLOCK ? left : EP_BLOCK;
        if (fread(block, 1, n, f) != n) return false;
        sum = wr_crc32(sum, block, n);
        left -= (uint32_t)n;
    }
    if (sum != crc) return false;
    return true;
}

/* Re-read the completed file before publishing. The directory spool lets
 * us check each local record in one sequential pass even on small SD hosts. */
static bool verify(ep_zip_t *z) {
    FILE *f = z->output.fp;
    if (fseek(f, 0, SEEK_SET) || fseek(z->dir, 0, SEEK_SET)) return false;
    for (unsigned i = 0; i < z->count; ++i) {
        char name[EP_NAME];
        uint32_t offset, left, crc;
        if (!ep_next(z->dir, name, &offset, &left, &crc) ||
            !verify_record(f, z->block, name, offset, left, crc)) return false;
    }
    long pos = ftell(f);
    if (pos < 0 || fseek(z->dir, 0, SEEK_SET)) return false;
    size_t n;
    while ((n = fread(z->block, 1, EP_BLOCK / 2, z->dir))) {
        if (fread(z->block + EP_BLOCK / 2, 1, n, f) != n ||
            memcmp(z->block, z->block + EP_BLOCK / 2, n)) return false;
    }
    uint8_t footer[22];
    return !ferror(z->dir) && fread(footer, 1, 22, f) == 22 && u32(footer) == 0x06054b50 &&
           u16(footer + 10) == z->count && u32(footer + 16) == (uint32_t)pos &&
           (long)u32(footer + 12) == ftell(z->dir);
}

bool ep_close(ep_zip_t *z, bool commit) {
    bool ok = commit && seal(z) && verify(z);
    if (z->dir) {
        char name[WR_PATH_CAP + sizeof(".dir") - 1];
        snprintf(name, sizeof(name), "%s.dir", z->output.path);
        if (fclose(z->dir)) ok = false;
        remove(name);
    }
    if (!z->output.fp) return false;
    if (fclose(z->output.fp)) ok = false;
    /* Never delete a good copy if FatFS cannot replace it atomically. */
    if (ok && !rename(z->output.temp, z->output.path)) return true;
    remove(z->output.temp);
    return false;
}

bool ep_next(FILE *dir, char name[EP_NAME], uint32_t *offset, uint32_t *size, uint32_t *crc) {
    uint8_t h[46];
    if (fread(h, 1, 46, dir) != 46 || u32(h) != 0x02014b50 || u32(h + 8) ||
        u32(h + 20) != u32(h + 24) || u32(h + 30) || u16(h + 34)) return false;
    unsigned len = u16(h + 28);
    if (!len || len >= EP_NAME || fread(name, 1, len, dir) != len || memchr(name, 0, len)) return false;
    name[len] = 0;
    *offset = u32(h + 42);
    *size = u32(h + 24);
    *crc = u32(h + 16);
    return true;
}

/* Only the exact STORE profile we produce. Never extract an archive path. */
static bool locate(FILE *f, const char *target, uint32_t *size, uint32_t *crc) {
    uint8_t end[22], local[30];
    if (fseek(f, 0, SEEK_END)) return false;
    long total = ftell(f);
    if (total < 22 || total > INT32_MAX || fseek(f, -22, SEEK_END) ||
        fread(end, 1, 22, f) != 22 || u32(end) != 0x06054b50 || u32(end + 4) || u16(end + 20) ||
        u16(end + 8) != u16(end + 10)) return false;
    uint32_t dir = u32(end + 16);
    if (dir > (uint32_t)total - 22 || u32(end + 12) != (uint32_t)total - 22 - dir ||
        fseek(f, (long)dir, SEEK_SET)) return false;
    char name[EP_NAME];
    uint32_t offset;
    for (unsigned i = 0; i < u16(end + 10); i++) {
        if (!ep_next(f, name, &offset, size, crc)) return false;
        if (strcmp(name, target)) continue;
        size_t len = strlen(name);
        if ((uint64_t)offset + 30 + len + *size > dir || fseek(f, (long)offset, SEEK_SET) ||
            fread(local, 1, 30, f) != 30 || u32(local) != 0x04034b50 ||
            u32(local + 6) || u32(local + 14) != *crc || u32(local + 18) != *size ||
            u32(local + 22) != *size || u16(local + 26) != len || u16(local + 28) ||
            fread(name, 1, len, f) != len || memcmp(target, name, len)) return false;
        return true;
    }
    return false;
}

wr_err_t ep_stream(wr_client_t *c, const wr_book_t *b, int32_t uid, const char *name,
                   wr_data_cb cb, void *ctx) {
    if (!cb) return WR_ERR_INVALID_ARG;
    char path[WR_PATH_CAP];
    wr_err_t rc = ep_path(c, b, uid, path);
    if (rc != WR_OK) return rc;
    FILE *f = fopen(path, "rb");
    if (!f) return WR_ERR_STORAGE;
    uint32_t left, expected, crc = 0;
    if (!locate(f, name, &left, &expected) || !left) { fclose(f); return WR_ERR_ARCHIVE; }
    uint8_t *buf = wr_alloc(&c->hal, EP_BLOCK);
    if (!buf) rc = WR_ERR_NOMEM;
    while (rc == WR_OK && left) {
        size_t n = left < EP_BLOCK ? left : EP_BLOCK;
        if (fread(buf, 1, n, f) != n) { rc = WR_ERR_STORAGE; break; }
        crc = wr_crc32(crc, buf, n);
        if (!cb(buf, n, ctx)) rc = WR_ERR_ABORTED;
        left -= (uint32_t)n;
    }
    if (rc == WR_OK && crc != expected) rc = WR_ERR_ARCHIVE;
    wr_free(&c->hal, buf);
    fclose(f);
    return rc;
}

/* Validate the directory and all local records, including images. Walk
 * both streams once instead of searching the directory for every UID. */
wr_err_t wr_offline_verify_archive(wr_client_t *c, const wr_book_t *book, int32_t uid,
                                   wr_verified_uid_cb cb, void *ctx) {
    if (!c || !book || uid < -1) return WR_ERR_INVALID_ARG;
    char path[WR_PATH_CAP];
    wr_err_t rc = ep_path(c, book, uid, path);
    if (rc != WR_OK) return rc;
    FILE *f = fopen(path, "rb");
    FILE *dir = f ? fopen(path, "rb") : NULL;
    if (!dir) {
        if (f) fclose(f);
        return WR_ERR_STORAGE;
    }
    uint8_t *block = wr_alloc(&c->hal, EP_BLOCK);
    uint8_t footer[22];
    bool found = false;
    bool mime = false, container = false, manifest = false;
    rc = WR_ERR_ARCHIVE;
    if (!block) { rc = WR_ERR_NOMEM; goto done; }
    if (fseek(dir, -22, SEEK_END)) goto done;
    long end = ftell(dir);
    if (end <= 0 || fread(footer, 1, 22, dir) != 22 || u32(footer) != 0x06054b50 ||
        u32(footer + 4) || u16(footer + 20) || u16(footer + 8) != u16(footer + 10) ||
        (uint64_t)u32(footer + 16) + u32(footer + 12) != (uint64_t)end ||
        fseek(dir, u32(footer + 16), SEEK_SET)) goto done;
    for (unsigned i = 0; i < u16(footer + 10); ++i) {
        char name[EP_NAME];
        uint32_t offset, size, crc;
        if (!ep_next(dir, name, &offset, &size, &crc) ||
            !verify_record(f, block, name, offset, size, crc)) goto done;
        if (size && uid < 0) {
            if (!strcmp(name, "mimetype")) mime = true;
            if (!strcmp(name, "META-INF/container.xml")) container = true;
            if (!strcmp(name, "OEBPS/content.opf")) manifest = true;
        }
        if (!strncmp(name, "OEBPS/c", 7) && name[7] >= '0' && name[7] <= '9') {
            char *suffix;
            unsigned long id = strtoul(name + 7, &suffix, 10);
            if (strcmp(suffix, ".xhtml") || id > INT32_MAX) continue;
            if (!size || (name[7] == '0' && suffix != name + 8)) goto done;
            if (uid < 0 || id == (unsigned long)uid) found = true;
            if (cb && !cb((int32_t)id, ctx)) { rc = WR_ERR_ABORTED; goto done; }
        }
    }
    if (uid < 0 && !(mime && container && manifest)) goto done;
    if (found && ftell(dir) == end && ftell(f) == (long)u32(footer + 16)) rc = WR_OK;
done:
    wr_free(&c->hal, block);
    fclose(dir);
    fclose(f);
    return rc;
}
