#define _POSIX_C_SOURCE 200809L
#include "wr_internal.h"
#include "weread/weread_store.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define WR_STORE_MAX_BOOKS    4096
#define WR_STORE_MAX_CHAPTERS 16384
#define WR_STORE_LINE_CAP     4096
#define WR_STORE_META_CAP     4096

/* ============================================================================
 * CRC-32 (IEEE 802.3, nibble table — no zlib dependency on ESP32)
 * ========================================================================== */

uint32_t wr_crc32(uint32_t crc, const uint8_t *p, size_t n) {
    static const uint32_t tab[16] = {
        0,0x1db71064,0x3b6e20c8,0x26d930ac,0x76dc4190,0x6b6b51f4,0x4db26158,0x5005713c,
        0xedb88320,0xf00f9344,0xd6d6a3e8,0xcb61b38c,0x9b64c2b0,0x86d3d2d4,0xa00ae278,0xbdbdf21c
    };
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ tab[crc & 15u];
        crc = (crc >> 4) ^ tab[crc & 15u];
    }
    return ~crc;
}

/* ============================================================================
 * Path Validation & Zero-Stack-Buffer In-Place Path Builders
 * ========================================================================== */

static bool is_hex32(const char *s) {
    if (!s || strlen(s) != WR_IMAGE_KEY_LEN - 1) return false;
    return strspn(s, "0123456789abcdef") == WR_IMAGE_KEY_LEN - 1;
}

static bool valid_ext(const char *ext) {
    if (!ext || !*ext || strlen(ext) > 16) return false;
    if (ext[0] == '.' || strstr(ext, "..") || strchr(ext, '/') || strchr(ext, '\\')) return false;
    return strspn(ext, "abcdefghijklmnopqrstuvwxyz0123456789.") == strlen(ext);
}

bool wr_store_book_dir_name(const char *book_id, char *out, size_t cap) {
    if (!book_id || !*book_id || !out || cap < 36) return false;
    size_t n = strlen(book_id);
    if (n < WR_MAX_BOOK_ID_LEN &&
        strspn(book_id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == n) {
        if (n >= cap) return false;
        memcpy(out, book_id, n + 1);
        return true;
    }
    char hash[WR_IMAGE_KEY_LEN];
    wr_cache_key(book_id, hash);
    int k = snprintf(out, cap, "h_%s", hash);
    return k > 0 && (size_t)k < cap;
}

static wr_err_t ensure_dir_len(const char *dir, size_t len) {
    if (!dir || len == 0 || len >= WR_PATH_CAP) return WR_ERR_INVALID_ARG;
    while (len > 1 && dir[len - 1] == '/') len--;
    char *buf = malloc(len + 1);
    if (!buf) return WR_ERR_NOMEM;
    memcpy(buf, dir, len);
    buf[len] = '\0';

    struct stat st;
    if (stat(buf, &st) == 0) {
        free(buf);
        return S_ISDIR(st.st_mode) ? WR_OK : WR_ERR_STORAGE;
    }

    wr_err_t rc = WR_OK;
    char *p = buf + (buf[0] == '/' ? 1 : 0);
    for (; *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        if (buf[0] && (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode))) {
            if (mkdir(buf, 0700) != 0 && errno != EEXIST) {
                if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
                    rc = WR_ERR_STORAGE;
                    break;
                }
            }
        }
        *p = '/';
    }
    if (rc == WR_OK && mkdir(buf, 0700) != 0 && errno != EEXIST) {
        if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) rc = WR_ERR_STORAGE;
    }
    free(buf);
    return rc;
}

wr_err_t wr_store_ensure_dir(const char *dir) {
    if (!dir || !*dir) return WR_ERR_INVALID_ARG;
    return ensure_dir_len(dir, strlen(dir));
}

bool wr_ensure_parent_dir(const char *file_path) {
    if (!file_path || !*file_path) return false;
    const char *slash = strrchr(file_path, '/');
    if (!slash || slash == file_path) return true;
    return ensure_dir_len(file_path, (size_t)(slash - file_path)) == WR_OK;
}

static wr_err_t append_path(char *out, size_t cap, const char *fmt, ...) {
    size_t used = strlen(out);
    if (used >= cap) return WR_ERR_INVALID_ARG;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + used, cap - used, fmt, ap);
    va_end(ap);
    return (n > 0 && (size_t)n < cap - used) ? WR_OK : WR_ERR_INVALID_ARG;
}

wr_err_t wr_store_account_dir(wr_client_t *c, char *out, size_t cap) {
    if (!c || !out || cap == 0) return WR_ERR_INVALID_ARG;
    if (!wr_client_is_logged_in(c) || !c->session.vid[0]) return WR_ERR_NOT_LOGGED_IN;
    if (!c->cache_dir[0]) return WR_ERR_STORAGE;
    char user[WR_IMAGE_KEY_LEN];
    wr_cache_key(c->session.vid, user);
    int n = snprintf(out, cap, "%s/%s", c->cache_dir, user);
    return (n > 0 && (size_t)n < cap) ? WR_OK : WR_ERR_INVALID_ARG;
}

wr_err_t wr_store_shelf_path(wr_client_t *c, char *out, size_t cap) {
    wr_err_t rc = wr_store_account_dir(c, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/shelf.jsonl") : rc;
}

wr_err_t wr_store_covers_dir(wr_client_t *c, char *out, size_t cap) {
    wr_err_t rc = wr_store_account_dir(c, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/covers") : rc;
}

wr_err_t wr_store_cover_path(wr_client_t *c, const char *cover_key, const char *ext,
                             char *out, size_t cap) {
    if (!is_hex32(cover_key) || !valid_ext(ext)) return WR_ERR_INVALID_ARG;
    wr_err_t rc = wr_store_account_dir(c, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/covers/%s.%s", cover_key, ext) : rc;
}

wr_err_t wr_store_progress_dir(wr_client_t *c, char *out, size_t cap) {
    wr_err_t rc = wr_store_account_dir(c, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/progress") : rc;
}

wr_err_t wr_store_progress_path(wr_client_t *c, const char *book_id, int32_t version,
                                const char *ext, char *out, size_t cap) {
    char dir[72];
    if (!wr_store_book_dir_name(book_id, dir, sizeof(dir)) || !valid_ext(ext))
        return WR_ERR_INVALID_ARG;
    wr_err_t rc = wr_store_account_dir(c, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/progress/%s-v%ld.%s", dir, (long)version, ext) : rc;
}

wr_err_t wr_store_book_dir(wr_client_t *c, const char *book_id, char *out, size_t cap) {
    char dir[72];
    if (!wr_store_book_dir_name(book_id, dir, sizeof(dir))) return WR_ERR_INVALID_ARG;
    wr_err_t rc = wr_store_account_dir(c, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/books/%s", dir) : rc;
}

wr_err_t wr_store_book_meta_path(wr_client_t *c, const char *book_id, char *out, size_t cap) {
    wr_err_t rc = wr_store_book_dir(c, book_id, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/meta.json") : rc;
}

wr_err_t wr_store_version_dir(wr_client_t *c, const wr_book_t *book, char *out, size_t cap) {
    if (!book || !book->book_id[0]) return WR_ERR_INVALID_ARG;
    wr_err_t rc = wr_store_book_dir(c, book->book_id, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/v%ld", (long)book->version) : rc;
}

wr_err_t wr_store_toc_path(wr_client_t *c, const wr_book_t *book, char *out, size_t cap) {
    wr_err_t rc = wr_store_version_dir(c, book, out, cap);
    return rc == WR_OK ? append_path(out, cap, "/toc.jsonl") : rc;
}

wr_err_t wr_store_chapter_path(wr_client_t *c, const wr_book_t *book, int32_t uid,
                               const char *ext, char *out, size_t cap) {
    if (!book || !book->book_id[0] || uid < 0 || !valid_ext(ext)) return WR_ERR_INVALID_ARG;
    wr_err_t rc = wr_store_version_dir(c, book, out, cap);
    if (rc != WR_OK) return rc;
    long bucket = (long)uid / 256L;
    bool is_txt_ch = (book->format == WR_FORMAT_TXT &&
                      (strcmp(ext, "wrc") == 0 || strcmp(ext, "wrz") == 0 ||
                       strcmp(ext, "ikc") == 0));
    return append_path(out, cap, "/chapters/%ld/%ld%s.%s",
                       bucket, (long)uid, is_txt_ch ? "t" : "", ext);
}

/* ============================================================================
 * Atomic File Commit (heap path buffers — tiny stack footprint for ESP32)
 * ========================================================================== */

static bool commit_tmp_file(const char *tmp, const char *dst, bool keep_bak) {
    if (keep_bak) {
        size_t len = strlen(dst);
        char *bak = malloc(len + 5);
        if (bak) {
            memcpy(bak, dst, len);
            memcpy(bak + len, ".bak", 5);
            struct stat st;
            if (stat(dst, &st) == 0) {
                remove(bak);
                rename(dst, bak);
            }
            free(bak);
        }
    }
    if (rename(tmp, dst) == 0) return true;
    if (errno == EEXIST && remove(dst) == 0 && rename(tmp, dst) == 0) return true;
    remove(tmp);
    return false;
}

static bool write_atomic_bytes(const char *path, const uint8_t *data, size_t len, bool keep_bak) {
    if (!wr_ensure_parent_dir(path)) return false;
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 5);
    if (!tmp) return false;
    memcpy(tmp, path, plen);
    memcpy(tmp + plen, ".tmp", 5);

    FILE *fp = fopen(tmp, "wb");
    if (!fp) {
        free(tmp);
        return false;
    }
    bool ok = (len == 0 || fwrite(data, 1, len, fp) == len) &&
              fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        remove(tmp);
        free(tmp);
        return false;
    }
    bool committed = commit_tmp_file(tmp, path, keep_bak);
    free(tmp);
    return committed;
}

/* ============================================================================
 * Strict Zero-Malloc JSON Parsing Helpers
 * ========================================================================== */

static bool parse_hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return false;
    }
    *out = v;
    return true;
}

static bool json_strict_str(const wr_json_val_t *v, char *out, size_t cap) {
    if (!v || v->type != WR_JSON_STRING || !out || cap == 0) return false;
    size_t o = 0;
    for (size_t i = 0; i < v->len;) {
        unsigned char ch = (unsigned char)v->start[i++];
        if (ch != '\\') {
            if (o + 1 >= cap) return false;
            out[o++] = (char)ch;
            continue;
        }
        if (i >= v->len) return false;
        char esc = v->start[i++];
        char emit[4];
        size_t emit_len = 1;
        switch (esc) {
            case '"':  emit[0] = '"';  break;
            case '\\': emit[0] = '\\'; break;
            case '/':  emit[0] = '/';  break;
            case 'b':  emit[0] = '\b'; break;
            case 'f':  emit[0] = '\f'; break;
            case 'n':  emit[0] = '\n'; break;
            case 'r':  emit[0] = '\r'; break;
            case 't':  emit[0] = '\t'; break;
            case 'u': {
                if (i + 4 > v->len) return false;
                uint32_t cp = 0;
                if (!parse_hex4(v->start + i, &cp)) return false;
                i += 4;
                if (cp >= 0xD800u && cp <= 0xDBFFu && i + 6 <= v->len &&
                    v->start[i] == '\\' && v->start[i + 1] == 'u') {
                    uint32_t low = 0;
                    if (!parse_hex4(v->start + i + 2, &low) || low < 0xDC00u || low > 0xDFFFu)
                        return false;
                    i += 6;
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                }
                emit_len = wr_encode_utf8(cp, emit);
                if (emit_len == 0) return false;
                break;
            }
            default:
                return false;
        }
        if (o + emit_len >= cap) return false;
        memcpy(out + o, emit, emit_len);
        o += emit_len;
    }
    out[o] = '\0';
    return true;
}

static bool json_strict_i64(const wr_json_val_t *v, int64_t *out) {
    if (!v || v->type != WR_JSON_NUMBER || v->len == 0 || v->len >= 32 || !out) return false;
    char buf[32];
    memcpy(buf, v->start, v->len);
    buf[v->len] = '\0';
    for (size_t i = 0; i < v->len; ++i) {
        if (buf[i] == '.' || buf[i] == 'e' || buf[i] == 'E') return false;
    }
    errno = 0;
    char *end = NULL;
    long long val = strtoll(buf, &end, 10);
    if (errno != 0 || end != buf + v->len) return false;
    *out = (int64_t)val;
    return true;
}

static bool json_strict_i32(const wr_json_val_t *v, int32_t *out) {
    int64_t val = 0;
    if (!json_strict_i64(v, &val) || val < INT32_MIN || val > INT32_MAX) return false;
    *out = (int32_t)val;
    return true;
}

static bool json_strict_bool(const wr_json_val_t *v, bool *out) {
    if (!v || v->type != WR_JSON_BOOL || !out) return false;
    if (v->len == 4 && memcmp(v->start, "true", 4) == 0) { *out = true; return true; }
    if (v->len == 5 && memcmp(v->start, "false", 5) == 0) { *out = false; return true; }
    return false;
}

typedef bool (*kv_cb_t)(const char *key, size_t klen, const wr_json_val_t *val, void *ctx);

static void skip_ws_p(const char *s, size_t len, size_t *pos) {
    while (*pos < len) {
        char c = s[*pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') (*pos)++;
        else break;
    }
}

static bool parse_flat_object(const char *s, size_t len, kv_cb_t cb, void *ctx) {
    size_t pos = 0;
    skip_ws_p(s, len, &pos);
    if (pos >= len || s[pos] != '{') return false;
    pos++;
    skip_ws_p(s, len, &pos);
    if (pos < len && s[pos] == '}') {
        pos++;
        skip_ws_p(s, len, &pos);
        return pos == len;
    }
    while (pos < len) {
        skip_ws_p(s, len, &pos);
        if (pos >= len || s[pos] != '"') return false;
        pos++;
        size_t kstart = pos;
        while (pos < len && s[pos] != '"') {
            if ((unsigned char)s[pos] < 0x20u) return false;
            if (s[pos] == '\\') {
                pos++;
                if (pos >= len) return false;
            }
            pos++;
        }
        if (pos >= len || s[pos] != '"') return false;
        size_t klen = pos - kstart;
        pos++;
        skip_ws_p(s, len, &pos);
        if (pos >= len || s[pos] != ':') return false;
        pos++;
        skip_ws_p(s, len, &pos);
        if (pos >= len) return false;

        wr_json_val_t val = { WR_JSON_INVALID, s + pos, 0 };
        char c = s[pos];
        if (c == '"') {
            pos++;
            val.type = WR_JSON_STRING;
            val.start = s + pos;
            while (pos < len && s[pos] != '"') {
                if ((unsigned char)s[pos] < 0x20u) return false;
                if (s[pos] == '\\') {
                    pos++;
                    if (pos >= len) return false;
                }
                pos++;
            }
            if (pos >= len || s[pos] != '"') return false;
            val.len = (size_t)((s + pos) - val.start);
            pos++;
        } else if (c == 't' && pos + 4 <= len && memcmp(s + pos, "true", 4) == 0) {
            val.type = WR_JSON_BOOL;
            val.len = 4;
            pos += 4;
        } else if (c == 'f' && pos + 5 <= len && memcmp(s + pos, "false", 5) == 0) {
            val.type = WR_JSON_BOOL;
            val.len = 5;
            pos += 5;
        } else if (c == 'n' && pos + 4 <= len && memcmp(s + pos, "null", 4) == 0) {
            val.type = WR_JSON_NULL;
            val.len = 4;
            pos += 4;
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            size_t nstart = pos;
            if (s[pos] == '-') pos++;
            if (pos >= len || s[pos] < '0' || s[pos] > '9') return false;
            if (s[pos] == '0') {
                pos++;
                if (pos < len && s[pos] >= '0' && s[pos] <= '9') return false;
            } else {
                while (pos < len && s[pos] >= '0' && s[pos] <= '9') pos++;
            }
            if (pos < len && s[pos] == '.') {
                pos++;
                if (pos >= len || s[pos] < '0' || s[pos] > '9') return false;
                while (pos < len && s[pos] >= '0' && s[pos] <= '9') pos++;
            }
            if (pos < len && (s[pos] == 'e' || s[pos] == 'E')) {
                pos++;
                if (pos < len && (s[pos] == '+' || s[pos] == '-')) pos++;
                if (pos >= len || s[pos] < '0' || s[pos] > '9') return false;
                while (pos < len && s[pos] >= '0' && s[pos] <= '9') pos++;
            }
            val.type = WR_JSON_NUMBER;
            val.start = s + nstart;
            val.len = pos - nstart;
        } else {
            return false;
        }

        if (!cb(s + kstart, klen, &val, ctx)) return false;

        skip_ws_p(s, len, &pos);
        if (pos >= len) return false;
        if (s[pos] == ',') {
            pos++;
            continue;
        }
        if (s[pos] == '}') {
            pos++;
            skip_ws_p(s, len, &pos);
            return pos == len;
        }
        return false;
    }
    return false;
}

/* ============================================================================
 * Book meta.json (heap scratch buffers — < 256 B stack)
 * ========================================================================== */

static void resolve_cover_key_for_disk(const wr_book_t *book, char key[WR_IMAGE_KEY_LEN]) {
    key[0] = '\0';
    if (!book || !book->cover[0]) return;
    if (is_hex32(book->cover)) {
        memcpy(key, book->cover, WR_IMAGE_KEY_LEN);
    } else {
        wr_book_cover_key(book, key);
    }
}

typedef struct {
    wr_book_t book;
    char cover_key[WR_IMAGE_KEY_LEN];
    int32_t schema;
    unsigned seen;
    char buf[WR_STORE_META_CAP];
} meta_scratch_t;

static bool on_meta_kv(const char *k, size_t klen, const wr_json_val_t *v, void *ctx) {
    meta_scratch_t *m = ctx;
    if (klen == 6 && memcmp(k, "schema", 6) == 0) {
        if (!json_strict_i32(v, &m->schema)) return false;
        m->seen |= 1u;
    } else if (klen == 2 && memcmp(k, "id", 2) == 0) {
        if (!json_strict_str(v, m->book.book_id, sizeof(m->book.book_id))) return false;
        m->seen |= 2u;
    } else if (klen == 5 && memcmp(k, "title", 5) == 0) {
        if (!json_strict_str(v, m->book.title, sizeof(m->book.title))) return false;
        m->seen |= 4u;
    } else if (klen == 6 && memcmp(k, "author", 6) == 0) {
        if (!json_strict_str(v, m->book.author, sizeof(m->book.author))) return false;
        m->seen |= 8u;
    } else if (klen == 6 && memcmp(k, "format", 6) == 0) {
        if (!json_strict_str(v, m->book.format_str, sizeof(m->book.format_str))) return false;
        m->book.format = wr_parse_format(m->book.format_str);
        m->seen |= 16u;
    } else if (klen == 7 && memcmp(k, "version", 7) == 0) {
        if (!json_strict_i32(v, &m->book.version)) return false;
        m->seen |= 32u;
    } else if (klen == 8 && memcmp(k, "chapters", 8) == 0) {
        if (!json_strict_i32(v, &m->book.chapter_size)) return false;
        m->seen |= 64u;
    } else if (klen == 8 && memcmp(k, "coverKey", 8) == 0) {
        if (!json_strict_str(v, m->cover_key, sizeof(m->cover_key))) return false;
        if (m->cover_key[0] && !is_hex32(m->cover_key)) return false;
    }
    return true;
}

static wr_err_t load_meta_file(const wr_hal_t *hal, const char *path, wr_book_t *out,
                               char cover_key[WR_IMAGE_KEY_LEN]) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return WR_ERR_STORAGE;
    meta_scratch_t *m = wr_alloc(hal, sizeof(*m));
    if (!m) {
        fclose(fp);
        return WR_ERR_NOMEM;
    }
    memset(m, 0, sizeof(*m));
    size_t n = fread(m->buf, 1, sizeof(m->buf) - 1, fp);
    bool eof = (fgetc(fp) == EOF) && !ferror(fp);
    fclose(fp);
    if (!eof || n == 0) {
        wr_free(hal, m);
        return WR_ERR_JSON;
    }
    m->buf[n] = '\0';

    wr_err_t rc = WR_OK;
    if (!parse_flat_object(m->buf, n, on_meta_kv, m) || m->schema != 1 ||
        (m->seen & 0x23u) != 0x23u || !m->book.book_id[0]) {
        rc = WR_ERR_JSON;
    } else {
        if (out) *out = m->book;
        if (cover_key) memcpy(cover_key, m->cover_key, WR_IMAGE_KEY_LEN);
    }
    wr_free(hal, m);
    return rc;
}

wr_err_t wr_store_load_book_meta(wr_client_t *c, const char *book_id, wr_book_t *out,
                                 char cover_key[WR_IMAGE_KEY_LEN]) {
    if (!c || !book_id || !*book_id || !out) return WR_ERR_INVALID_ARG;
    char *path = wr_alloc(&c->hal, WR_PATH_CAP);
    if (!path) return WR_ERR_NOMEM;
    wr_err_t rc = wr_store_book_meta_path(c, book_id, path, WR_PATH_CAP);
    if (rc == WR_OK) rc = load_meta_file(&c->hal, path, out, cover_key);
    wr_free(&c->hal, path);
    return rc;
}

wr_err_t wr_store_save_book_meta(wr_client_t *c, const wr_book_t *book) {
    if (!c || !book || !book->book_id[0]) return WR_ERR_INVALID_ARG;
    char *path = wr_alloc(&c->hal, WR_PATH_CAP);
    if (!path) return WR_ERR_NOMEM;
    wr_err_t rc = wr_store_book_meta_path(c, book->book_id, path, WR_PATH_CAP);
    if (rc != WR_OK) {
        wr_free(&c->hal, path);
        return rc;
    }

    char cover_key[WR_IMAGE_KEY_LEN];
    resolve_cover_key_for_disk(book, cover_key);
    /* Preserve existing coverKey if caller only had partial offline book metadata. */
    if (!cover_key[0]) {
        char old_key[WR_IMAGE_KEY_LEN] = {0};
        if (load_meta_file(&c->hal, path, NULL, old_key) == WR_OK && old_key[0]) {
            memcpy(cover_key, old_key, sizeof(cover_key));
        }
    }

    wr_buf_t buf;
    wr_buf_init(&buf, &c->hal, 4096);
    char num[96];
    const char *fmt = wr_format_to_str(book->format == WR_FORMAT_UNKNOWN && book->format_str[0]
                                           ? wr_parse_format(book->format_str)
                                           : book->format);
    bool ok = wr_buf_append_str(&buf, "{\"schema\":1,\"id\":") &&
              wr_json_write_escaped_str(&buf, book->book_id) &&
              wr_buf_append_str(&buf, ",\"title\":") &&
              wr_json_write_escaped_str(&buf, book->title) &&
              wr_buf_append_str(&buf, ",\"author\":") &&
              wr_json_write_escaped_str(&buf, book->author) &&
              wr_buf_append_str(&buf, ",\"format\":") &&
              wr_json_write_escaped_str(&buf, fmt) &&
              snprintf(num, sizeof(num), ",\"version\":%ld,\"chapters\":%ld,\"coverKey\":",
                       (long)book->version, (long)book->chapter_size) > 0 &&
              wr_buf_append_str(&buf, num) &&
              wr_json_write_escaped_str(&buf, cover_key) &&
              wr_buf_append_str(&buf, "}\n");
    if (!ok) {
        wr_buf_free(&buf);
        wr_free(&c->hal, path);
        return WR_ERR_NOMEM;
    }

    /* Skip rewrite if meta.json already matches byte-for-byte. */
    struct stat st;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == buf.len) {
        FILE *fp = fopen(path, "rb");
        if (fp) {
            uint8_t *cur = wr_alloc(&c->hal, buf.len);
            bool same = cur && fread(cur, 1, buf.len, fp) == buf.len &&
                        memcmp(cur, buf.data, buf.len) == 0;
            wr_free(&c->hal, cur);
            fclose(fp);
            if (same) {
                wr_buf_free(&buf);
                wr_free(&c->hal, path);
                return WR_OK;
            }
        }
    }

    bool written = write_atomic_bytes(path, buf.data, buf.len, false);
    wr_buf_free(&buf);
    wr_free(&c->hal, path);
    return written ? WR_OK : WR_ERR_STORAGE;
}

/* ============================================================================
 * Streaming JSONL Shelf & Catalog Snapshots (Schema 1 + CRC32)
 * ========================================================================== */

typedef struct {
    int32_t schema;
    int32_t rows;
    char kind[16];
    unsigned seen;
} header_parse_t;

static bool on_header_kv(const char *k, size_t klen, const wr_json_val_t *v, void *ctx) {
    header_parse_t *h = ctx;
    if (klen == 6 && memcmp(k, "schema", 6) == 0) {
        if (!json_strict_i32(v, &h->schema)) return false;
        h->seen |= 1u;
    } else if (klen == 4 && memcmp(k, "kind", 4) == 0) {
        if (!json_strict_str(v, h->kind, sizeof(h->kind))) return false;
        h->seen |= 2u;
    } else if (klen == 4 && memcmp(k, "rows", 4) == 0) {
        if (!json_strict_i32(v, &h->rows)) return false;
        h->seen |= 4u;
    }
    return true;
}

static bool read_line_trimmed(FILE *fp, char *buf, size_t cap, size_t *out_len) {
    if (!fgets(buf, (int)cap, fp)) return false;
    size_t n = strlen(buf);
    if (n == 0 || buf[n - 1] != '\n') return false;
    buf[n - 1] = '\0';
    *out_len = n - 1;
    return true;
}

static bool verify_crc_trailer(FILE *fp, char *buf, size_t cap, uint32_t crc) {
    char expected[32];
    snprintf(expected, sizeof(expected), "{\"crc\":\"%08lx\"}\n", (unsigned long)crc);
    return fgets(buf, (int)cap, fp) != NULL &&
           strcmp(buf, expected) == 0 &&
           fgetc(fp) == EOF && !ferror(fp);
}

typedef struct {
    char buf[WR_STORE_LINE_CAP];
    wr_book_t book;
    unsigned seen;
    bool has_cloud;
    unsigned cloud_seen;
} shelf_reader_t;

static bool on_shelf_kv(const char *k, size_t klen, const wr_json_val_t *v, void *ctx) {
    shelf_reader_t *r = ctx;
    if (klen == 2 && memcmp(k, "id", 2) == 0) {
        if (!json_strict_str(v, r->book.book_id, sizeof(r->book.book_id))) return false;
        r->seen |= 1u;
    } else if (klen == 5 && memcmp(k, "title", 5) == 0) {
        if (!json_strict_str(v, r->book.title, sizeof(r->book.title))) return false;
        r->seen |= 2u;
    } else if (klen == 6 && memcmp(k, "author", 6) == 0) {
        if (!json_strict_str(v, r->book.author, sizeof(r->book.author))) return false;
        r->seen |= 4u;
    } else if (klen == 5 && memcmp(k, "cover", 5) == 0) {
        if (!json_strict_str(v, r->book.cover, WR_IMAGE_KEY_LEN)) return false;
        if (r->book.cover[0] && !is_hex32(r->book.cover)) return false;
        r->seen |= 8u;
    } else if (klen == 7 && memcmp(k, "version", 7) == 0) {
        if (!json_strict_i32(v, &r->book.version)) return false;
        r->seen |= 16u;
    } else if (klen == 5 && memcmp(k, "count", 5) == 0) {
        if (!json_strict_i32(v, &r->book.chapter_size)) return false;
        r->seen |= 32u;
    } else if (klen == 8 && memcmp(k, "progress", 8) == 0) {
        if (!json_strict_i32(v, &r->book.progress_percent)) return false;
        if (r->book.progress_percent < 0 || r->book.progress_percent > 100) return false;
        r->seen |= 64u;
    } else if (klen == 6 && memcmp(k, "format", 6) == 0) {
        int32_t f = 0;
        if (!json_strict_i32(v, &f) || f < WR_FORMAT_UNKNOWN || f > WR_FORMAT_PDF) return false;
        r->book.format = (wr_book_format_t)f;
        snprintf(r->book.format_str, sizeof(r->book.format_str), "%s", wr_format_to_str(r->book.format));
    } else if (klen == 8 && memcmp(k, "cloudUid", 8) == 0) {
        if (!json_strict_i32(v, &r->book.progress_chapter_uid)) return false;
        r->has_cloud = true;
        r->cloud_seen |= 1u;
    } else if (klen == 8 && memcmp(k, "cloudIdx", 8) == 0) {
        if (!json_strict_i32(v, &r->book.progress_chapter_idx)) return false;
        r->cloud_seen |= 2u;
    } else if (klen == 11 && memcmp(k, "cloudOffset", 11) == 0) {
        if (!json_strict_i32(v, &r->book.progress_chapter_offset)) return false;
        r->cloud_seen |= 4u;
    } else if (klen == 9 && memcmp(k, "cloudTime", 9) == 0) {
        if (!json_strict_i64(v, &r->book.read_update_time) || r->book.read_update_time < 0) return false;
        r->cloud_seen |= 8u;
    }
    return true;
}

static wr_err_t write_shelf_row(FILE *fp, wr_buf_t *line, uint32_t *crc, const wr_book_t *b) {
    char cover_key[WR_IMAGE_KEY_LEN];
    resolve_cover_key_for_disk(b, cover_key);
    int32_t prog = b->progress_percent;
    if (prog < 0) prog = 0;
    if (prog > 100) prog = 100;
    char num[192];
    int nn = snprintf(num, sizeof(num),
                      ",\"version\":%ld,\"count\":%ld,\"progress\":%ld,\"format\":%d"
                      ",\"cloudUid\":%ld,\"cloudIdx\":%ld,\"cloudOffset\":%ld,\"cloudTime\":%lld}",
                      (long)b->version, (long)b->chapter_size, (long)prog, (int)b->format,
                      (long)b->progress_chapter_uid, (long)b->progress_chapter_idx,
                      (long)b->progress_chapter_offset, (long long)b->read_update_time);
    line->len = 0;
    line->oom = false;
    bool ok = nn > 0 && (size_t)nn < sizeof(num) &&
              wr_buf_append_str(line, "{\"id\":") &&
              wr_json_write_escaped_str(line, b->book_id) &&
              wr_buf_append_str(line, ",\"title\":") &&
              wr_json_write_escaped_str(line, b->title) &&
              wr_buf_append_str(line, ",\"author\":") &&
              wr_json_write_escaped_str(line, b->author) &&
              wr_buf_append_str(line, ",\"cover\":") &&
              wr_json_write_escaped_str(line, cover_key) &&
              wr_buf_append(line, num, (size_t)nn);
    if (!ok || line->len >= WR_STORE_LINE_CAP) return WR_ERR_NOMEM;
    *crc = wr_crc32(*crc, line->data, line->len);
    if (!wr_buf_append_ch(line, '\n')) return WR_ERR_NOMEM;
    if (fwrite(line->data, 1, line->len, fp) != line->len)
        return WR_ERR_STORAGE;
    return WR_OK;
}

static bool write_formatted_line(FILE *fp, const char *buf, int len) {
    return len > 0 && fwrite(buf, 1, (size_t)len, fp) == (size_t)len;
}

wr_err_t wr_store_write_shelf_stream(FILE *fp, size_t count, wr_book_iter_cb next, void *ctx) {
    if (!fp || (!next && count > 0) || count > WR_STORE_MAX_BOOKS) return WR_ERR_INVALID_ARG;
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "{\"schema\":1,\"kind\":\"shelf\",\"rows\":%u}\n", (unsigned)count);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr) || !write_formatted_line(fp, hdr, hlen))
        return WR_ERR_STORAGE;
    wr_book_t *row = count > 0 ? malloc(sizeof(*row)) : NULL;
    if (count > 0 && !row) return WR_ERR_NOMEM;
    wr_buf_t line;
    wr_buf_init(&line, NULL, WR_STORE_LINE_CAP + 1);
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (size_t i = 0; i < count; ++i) {
        memset(row, 0, sizeof(*row));
        if (!next(i, row, ctx)) { rc = WR_ERR_ABORTED; break; }
        rc = write_shelf_row(fp, &line, &crc, row);
        if (rc != WR_OK) break;
    }
    wr_buf_free(&line);
    free(row);
    if (rc != WR_OK) return rc;
    char trl[32];
    int tlen = snprintf(trl, sizeof(trl), "{\"crc\":\"%08lx\"}\n", (unsigned long)crc);
    if (tlen <= 0 || (size_t)tlen >= sizeof(trl) || !write_formatted_line(fp, trl, tlen) || ferror(fp))
        return WR_ERR_STORAGE;
    return WR_OK;
}

wr_err_t wr_store_write_shelf_fp(FILE *fp, const wr_book_t *books, size_t count) {
    if (!fp || (!books && count > 0) || count > WR_STORE_MAX_BOOKS) return WR_ERR_INVALID_ARG;
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "{\"schema\":1,\"kind\":\"shelf\",\"rows\":%u}\n", (unsigned)count);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr) || !write_formatted_line(fp, hdr, hlen))
        return WR_ERR_STORAGE;
    wr_buf_t line;
    wr_buf_init(&line, NULL, WR_STORE_LINE_CAP + 1);
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (size_t i = 0; i < count; ++i) {
        rc = write_shelf_row(fp, &line, &crc, &books[i]);
        if (rc != WR_OK) break;
    }
    wr_buf_free(&line);
    if (rc != WR_OK) return rc;
    char trl[32];
    int tlen = snprintf(trl, sizeof(trl), "{\"crc\":\"%08lx\"}\n", (unsigned long)crc);
    if (tlen <= 0 || (size_t)tlen >= sizeof(trl) || !write_formatted_line(fp, trl, tlen) || ferror(fp))
        return WR_ERR_STORAGE;
    return WR_OK;
}

wr_err_t wr_store_read_shelf_fp(FILE *fp, wr_book_cb cb, void *ctx) {
    if (!fp) return WR_ERR_INVALID_ARG;
    shelf_reader_t *r = malloc(sizeof(*r));
    if (!r) return WR_ERR_NOMEM;
    size_t len = 0;
    header_parse_t h;
    memset(&h, 0, sizeof(h));
    if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len) ||
        !parse_flat_object(r->buf, len, on_header_kv, &h) ||
        h.seen != 7u || h.schema != 1 || strcmp(h.kind, "shelf") != 0 ||
        h.rows < 0 || h.rows > WR_STORE_MAX_BOOKS) {
        free(r);
        return WR_ERR_JSON;
    }
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (int32_t i = 0; i < h.rows; ++i) {
        if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len)) { rc = WR_ERR_JSON; break; }
        memset(&r->book, 0, sizeof(r->book));
        r->seen = 0;
        r->has_cloud = false;
        r->cloud_seen = 0;
        if (!parse_flat_object(r->buf, len, on_shelf_kv, r) ||
            r->seen != 127u || !r->book.book_id[0] ||
            (r->has_cloud && r->cloud_seen != 15u)) {
            rc = WR_ERR_JSON;
            break;
        }
        crc = wr_crc32(crc, (const uint8_t *)r->buf, len);
        if (cb && !cb(&r->book, ctx)) { rc = WR_ERR_ABORTED; break; }
    }
    if (rc == WR_OK && !verify_crc_trailer(fp, r->buf, sizeof(r->buf), crc))
        rc = WR_ERR_JSON;
    free(r);
    return rc;
}

typedef struct {
    char buf[WR_STORE_LINE_CAP];
    wr_chapter_t ch;
    unsigned seen;
} cat_reader_t;

static bool on_cat_kv(const char *k, size_t klen, const wr_json_val_t *v, void *ctx) {
    cat_reader_t *r = ctx;
    if (klen == 5 && memcmp(k, "title", 5) == 0) {
        if (!json_strict_str(v, r->ch.title, sizeof(r->ch.title))) return false;
        r->seen |= 1u;
    } else if (klen == 3 && memcmp(k, "uid", 3) == 0) {
        if (!json_strict_i32(v, &r->ch.chapter_uid)) return false;
        r->seen |= 2u;
    } else if (klen == 5 && memcmp(k, "index", 5) == 0) {
        if (!json_strict_i32(v, &r->ch.chapter_idx)) return false;
        r->seen |= 4u;
    } else if (klen == 5 && memcmp(k, "level", 5) == 0) {
        if (!json_strict_i32(v, &r->ch.level)) return false;
        r->seen |= 8u;
    } else if (klen == 4 && memcmp(k, "paid", 4) == 0) {
        if (!json_strict_bool(v, &r->ch.paid)) return false;
        r->seen |= 16u;
    }
    return true;
}

static wr_err_t write_catalog_row(FILE *fp, wr_buf_t *line, uint32_t *crc, const wr_chapter_t *ch) {
    char num[96];
    int nn = snprintf(num, sizeof(num), ",\"uid\":%ld,\"index\":%ld,\"level\":%ld,\"paid\":%s}",
                      (long)ch->chapter_uid, (long)ch->chapter_idx, (long)ch->level,
                      ch->paid ? "true" : "false");
    line->len = 0;
    line->oom = false;
    bool ok = nn > 0 && (size_t)nn < sizeof(num) &&
              wr_buf_append_str(line, "{\"title\":") &&
              wr_json_write_escaped_str(line, ch->title) &&
              wr_buf_append(line, num, (size_t)nn);
    if (!ok || line->len >= WR_STORE_LINE_CAP) return WR_ERR_NOMEM;
    *crc = wr_crc32(*crc, line->data, line->len);
    if (!wr_buf_append_ch(line, '\n')) return WR_ERR_NOMEM;
    if (fwrite(line->data, 1, line->len, fp) != line->len)
        return WR_ERR_STORAGE;
    return WR_OK;
}

wr_err_t wr_store_write_catalog_stream(FILE *fp, size_t count, wr_chapter_iter_cb next, void *ctx) {
    if (!fp || (!next && count > 0) || count > WR_STORE_MAX_CHAPTERS) return WR_ERR_INVALID_ARG;
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "{\"schema\":1,\"kind\":\"catalog\",\"rows\":%u}\n", (unsigned)count);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr) || !write_formatted_line(fp, hdr, hlen))
        return WR_ERR_STORAGE;
    wr_chapter_t *row = count > 0 ? malloc(sizeof(*row)) : NULL;
    if (count > 0 && !row) return WR_ERR_NOMEM;
    wr_buf_t line;
    wr_buf_init(&line, NULL, WR_STORE_LINE_CAP + 1);
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (size_t i = 0; i < count; ++i) {
        memset(row, 0, sizeof(*row));
        if (!next(i, row, ctx)) { rc = WR_ERR_ABORTED; break; }
        rc = write_catalog_row(fp, &line, &crc, row);
        if (rc != WR_OK) break;
    }
    wr_buf_free(&line);
    free(row);
    if (rc != WR_OK) return rc;
    char trl[32];
    int tlen = snprintf(trl, sizeof(trl), "{\"crc\":\"%08lx\"}\n", (unsigned long)crc);
    if (tlen <= 0 || (size_t)tlen >= sizeof(trl) || !write_formatted_line(fp, trl, tlen) || ferror(fp))
        return WR_ERR_STORAGE;
    return WR_OK;
}

wr_err_t wr_store_write_catalog_fp(FILE *fp, const wr_chapter_t *chapters, size_t count) {
    if (!fp || (!chapters && count > 0) || count > WR_STORE_MAX_CHAPTERS) return WR_ERR_INVALID_ARG;
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "{\"schema\":1,\"kind\":\"catalog\",\"rows\":%u}\n", (unsigned)count);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr) || !write_formatted_line(fp, hdr, hlen))
        return WR_ERR_STORAGE;
    wr_buf_t line;
    wr_buf_init(&line, NULL, WR_STORE_LINE_CAP + 1);
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (size_t i = 0; i < count; ++i) {
        rc = write_catalog_row(fp, &line, &crc, &chapters[i]);
        if (rc != WR_OK) break;
    }
    wr_buf_free(&line);
    if (rc != WR_OK) return rc;
    char trl[32];
    int tlen = snprintf(trl, sizeof(trl), "{\"crc\":\"%08lx\"}\n", (unsigned long)crc);
    if (tlen <= 0 || (size_t)tlen >= sizeof(trl) || !write_formatted_line(fp, trl, tlen) || ferror(fp))
        return WR_ERR_STORAGE;
    return WR_OK;
}

wr_err_t wr_store_read_catalog_fp(FILE *fp, wr_chapter_cb cb, void *ctx) {
    if (!fp) return WR_ERR_INVALID_ARG;
    cat_reader_t *r = malloc(sizeof(*r));
    if (!r) return WR_ERR_NOMEM;
    size_t len = 0;
    header_parse_t h;
    memset(&h, 0, sizeof(h));
    if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len) ||
        !parse_flat_object(r->buf, len, on_header_kv, &h) ||
        h.seen != 7u || h.schema != 1 || strcmp(h.kind, "catalog") != 0 ||
        h.rows < 0 || h.rows > WR_STORE_MAX_CHAPTERS) {
        free(r);
        return WR_ERR_JSON;
    }
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (int32_t i = 0; i < h.rows; ++i) {
        if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len)) { rc = WR_ERR_JSON; break; }
        memset(&r->ch, 0, sizeof(r->ch));
        r->seen = 0;
        if (!parse_flat_object(r->buf, len, on_cat_kv, r) || r->seen != 31u) {
            rc = WR_ERR_JSON;
            break;
        }
        crc = wr_crc32(crc, (const uint8_t *)r->buf, len);
        if (cb && !cb(&r->ch, ctx)) { rc = WR_ERR_ABORTED; break; }
    }
    if (rc == WR_OK && !verify_crc_trailer(fp, r->buf, sizeof(r->buf), crc))
        rc = WR_ERR_JSON;
    free(r);
    return rc;
}

typedef struct {
    char path[WR_PATH_CAP];
    char aux[WR_PATH_CAP + 8];
} path_pair_t;

wr_err_t wr_store_save_shelf(wr_client_t *c, const wr_book_t *books, size_t count) {
    if (!c) return WR_ERR_INVALID_ARG;
    path_pair_t *pp = wr_alloc(&c->hal, sizeof(*pp));
    if (!pp) return WR_ERR_NOMEM;
    wr_err_t rc = wr_store_shelf_path(c, pp->path, sizeof(pp->path));
    if (rc == WR_OK && !wr_ensure_parent_dir(pp->path)) rc = WR_ERR_STORAGE;
    if (rc == WR_OK && snprintf(pp->aux, sizeof(pp->aux), "%s.tmp", pp->path) >= (int)sizeof(pp->aux))
        rc = WR_ERR_INVALID_ARG;
    if (rc == WR_OK) {
        FILE *fp = fopen(pp->aux, "wb");
        if (!fp) {
            rc = WR_ERR_STORAGE;
        } else {
            char *io = wr_alloc(&c->hal, 8192);
            if (io) setvbuf(fp, io, _IOFBF, 8192);
            rc = wr_store_write_shelf_fp(fp, books, count);
            if (rc == WR_OK && (fflush(fp) != 0 || fsync(fileno(fp)) != 0)) rc = WR_ERR_STORAGE;
            if (fclose(fp) != 0 && rc == WR_OK) rc = WR_ERR_STORAGE;
            wr_free(&c->hal, io);
            if (rc == WR_OK) {
                if (!commit_tmp_file(pp->aux, pp->path, true)) rc = WR_ERR_STORAGE;
            } else {
                remove(pp->aux);
            }
        }
    }
    wr_free(&c->hal, pp);
    return rc;
}

static wr_err_t load_shelf_single_pass(FILE *fp, const wr_hal_t *hal,
                                       wr_book_cb cb, void *ctx) {
    shelf_reader_t *r = wr_alloc(hal, sizeof(*r));
    if (!r) return WR_ERR_NOMEM;
    size_t len = 0;
    header_parse_t h;
    memset(&h, 0, sizeof(h));
    if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len) ||
        !parse_flat_object(r->buf, len, on_header_kv, &h) ||
        h.seen != 7u || h.schema != 1 || strcmp(h.kind, "shelf") != 0 ||
        h.rows < 0 || h.rows > WR_STORE_MAX_BOOKS) {
        wr_free(hal, r);
        return WR_ERR_JSON;
    }
    wr_book_t *rows = NULL;
    if (cb && h.rows > 0 && h.rows <= 512) {
        rows = wr_alloc(hal, (size_t)h.rows * sizeof(*rows));
    }
    if (cb && h.rows > 0 && !rows) {
        wr_free(hal, r);
        if (fseek(fp, 0, SEEK_SET) != 0) return WR_ERR_STORAGE;
        wr_err_t vrc = wr_store_read_shelf_fp(fp, NULL, NULL);
        if (vrc != WR_OK) return vrc;
        return (fseek(fp, 0, SEEK_SET) == 0) ? wr_store_read_shelf_fp(fp, cb, ctx) : WR_ERR_STORAGE;
    }
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (int32_t i = 0; i < h.rows; ++i) {
        if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len)) { rc = WR_ERR_JSON; break; }
        memset(&r->book, 0, sizeof(r->book));
        r->seen = 0;
        r->has_cloud = false;
        r->cloud_seen = 0;
        if (!parse_flat_object(r->buf, len, on_shelf_kv, r) ||
            r->seen != 127u || !r->book.book_id[0] ||
            (r->has_cloud && r->cloud_seen != 15u)) {
            rc = WR_ERR_JSON;
            break;
        }
        crc = wr_crc32(crc, (const uint8_t *)r->buf, len);
        if (rows) rows[i] = r->book;
    }
    if (rc == WR_OK && !verify_crc_trailer(fp, r->buf, sizeof(r->buf), crc))
        rc = WR_ERR_JSON;
    wr_free(hal, r);
    if (rc == WR_OK && cb && rows) {
        for (int32_t i = 0; i < h.rows; ++i) {
            if (!cb(&rows[i], ctx)) { rc = WR_ERR_ABORTED; break; }
        }
    }
    wr_free(hal, rows);
    return rc;
}

wr_err_t wr_store_load_shelf(wr_client_t *c, wr_book_cb cb, void *ctx) {
    if (!c) return WR_ERR_INVALID_ARG;
    path_pair_t *pp = wr_alloc(&c->hal, sizeof(*pp));
    if (!pp) return WR_ERR_NOMEM;
    wr_err_t rc = wr_store_shelf_path(c, pp->path, sizeof(pp->path));
    if (rc != WR_OK) {
        wr_free(&c->hal, pp);
        return rc;
    }
    snprintf(pp->aux, sizeof(pp->aux), "%s.bak", pp->path);
    const char *candidates[2] = { pp->path, pp->aux };
    char *io = wr_alloc(&c->hal, 8192);
    wr_err_t last = WR_ERR_STORAGE;
    for (int i = 0; i < 2; ++i) {
        FILE *fp = fopen(candidates[i], "rb");
        if (!fp) continue;
        if (io) setvbuf(fp, io, _IOFBF, 8192);
        last = load_shelf_single_pass(fp, &c->hal, cb, ctx);
        fclose(fp);
        if (last == WR_OK || last == WR_ERR_ABORTED) break;
    }
    wr_free(&c->hal, io);
    wr_free(&c->hal, pp);
    return last;
}

static wr_err_t save_catalog_common(wr_client_t *c, const wr_book_t *book,
                                    const wr_chapter_t *chapters, size_t count,
                                    wr_chapter_iter_cb next, void *ctx) {
    if (!c) return WR_ERR_INVALID_ARG;
    path_pair_t *pp = wr_alloc(&c->hal, sizeof(*pp));
    if (!pp) return WR_ERR_NOMEM;
    wr_err_t rc = wr_store_toc_path(c, book, pp->path, sizeof(pp->path));
    if (rc == WR_OK && !wr_ensure_parent_dir(pp->path)) rc = WR_ERR_STORAGE;
    if (rc == WR_OK && snprintf(pp->aux, sizeof(pp->aux), "%s.tmp", pp->path) >= (int)sizeof(pp->aux))
        rc = WR_ERR_INVALID_ARG;
    if (rc == WR_OK) {
        FILE *fp = fopen(pp->aux, "wb");
        if (!fp) {
            rc = WR_ERR_STORAGE;
        } else {
            char *io = wr_alloc(&c->hal, 8192);
            if (io) setvbuf(fp, io, _IOFBF, 8192);
            rc = next ? wr_store_write_catalog_stream(fp, count, next, ctx)
                      : wr_store_write_catalog_fp(fp, chapters, count);
            if (rc == WR_OK && (fflush(fp) != 0 || fsync(fileno(fp)) != 0)) rc = WR_ERR_STORAGE;
            if (fclose(fp) != 0 && rc == WR_OK) rc = WR_ERR_STORAGE;
            wr_free(&c->hal, io);
            if (rc == WR_OK) {
                if (!commit_tmp_file(pp->aux, pp->path, true)) rc = WR_ERR_STORAGE;
            } else {
                remove(pp->aux);
            }
        }
    }
    wr_free(&c->hal, pp);
    if (rc == WR_OK) (void)wr_store_save_book_meta(c, book);
    return rc;
}

wr_err_t wr_store_save_catalog(wr_client_t *c, const wr_book_t *book,
                               const wr_chapter_t *chapters, size_t count) {
    return save_catalog_common(c, book, chapters, count, NULL, NULL);
}

wr_err_t wr_store_save_catalog_stream(wr_client_t *c, const wr_book_t *book,
                                      size_t count, wr_chapter_iter_cb next, void *ctx) {
    if (!next && count > 0) return WR_ERR_INVALID_ARG;
    return save_catalog_common(c, book, NULL, count, next, ctx);
}

typedef struct {
    int32_t chapter_uid;
    int32_t chapter_idx;
    int32_t level;
    bool paid;
    char title[WR_MAX_TITLE_LEN];
} cat_row_lite_t;

static wr_err_t load_catalog_single_pass(FILE *fp, const wr_hal_t *hal,
                                         wr_chapter_cb cb, void *ctx) {
    cat_reader_t *r = wr_alloc(hal, sizeof(*r));
    if (!r) return WR_ERR_NOMEM;
    size_t len = 0;
    header_parse_t h;
    memset(&h, 0, sizeof(h));
    if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len) ||
        !parse_flat_object(r->buf, len, on_header_kv, &h) ||
        h.seen != 7u || h.schema != 1 || strcmp(h.kind, "catalog") != 0 ||
        h.rows < 0 || h.rows > WR_STORE_MAX_CHAPTERS) {
        wr_free(hal, r);
        return WR_ERR_JSON;
    }
    cat_row_lite_t *rows = NULL;
    if (cb && h.rows > 0 && h.rows <= 4096) {
        rows = wr_alloc(hal, (size_t)h.rows * sizeof(*rows));
    }
    if (cb && h.rows > 0 && !rows) {
        wr_free(hal, r);
        if (fseek(fp, 0, SEEK_SET) != 0) return WR_ERR_STORAGE;
        wr_err_t vrc = wr_store_read_catalog_fp(fp, NULL, NULL);
        if (vrc != WR_OK) return vrc;
        return (fseek(fp, 0, SEEK_SET) == 0) ? wr_store_read_catalog_fp(fp, cb, ctx) : WR_ERR_STORAGE;
    }
    uint32_t crc = 0;
    wr_err_t rc = WR_OK;
    for (int32_t i = 0; i < h.rows; ++i) {
        if (!read_line_trimmed(fp, r->buf, sizeof(r->buf), &len)) { rc = WR_ERR_JSON; break; }
        memset(&r->ch, 0, sizeof(r->ch));
        r->seen = 0;
        if (!parse_flat_object(r->buf, len, on_cat_kv, r) || r->seen != 31u) {
            rc = WR_ERR_JSON;
            break;
        }
        crc = wr_crc32(crc, (const uint8_t *)r->buf, len);
        if (rows) {
            rows[i].chapter_uid = r->ch.chapter_uid;
            rows[i].chapter_idx = r->ch.chapter_idx;
            rows[i].level       = r->ch.level;
            rows[i].paid        = r->ch.paid;
            memcpy(rows[i].title, r->ch.title, sizeof(rows[i].title));
        }
    }
    if (rc == WR_OK && !verify_crc_trailer(fp, r->buf, sizeof(r->buf), crc))
        rc = WR_ERR_JSON;
    if (rc == WR_OK && cb && rows) {
        for (int32_t i = 0; i < h.rows; ++i) {
            memset(&r->ch, 0, sizeof(r->ch));
            r->ch.chapter_uid = rows[i].chapter_uid;
            r->ch.chapter_idx = rows[i].chapter_idx;
            r->ch.level       = rows[i].level;
            r->ch.paid        = rows[i].paid;
            memcpy(r->ch.title, rows[i].title, sizeof(r->ch.title));
            if (!cb(&r->ch, ctx)) { rc = WR_ERR_ABORTED; break; }
        }
    }
    wr_free(hal, r);
    wr_free(hal, rows);
    return rc;
}

wr_err_t wr_store_load_catalog(wr_client_t *c, const wr_book_t *book,
                               wr_chapter_cb cb, void *ctx) {
    if (!c) return WR_ERR_INVALID_ARG;
    path_pair_t *pp = wr_alloc(&c->hal, sizeof(*pp));
    if (!pp) return WR_ERR_NOMEM;
    wr_err_t rc = wr_store_toc_path(c, book, pp->path, sizeof(pp->path));
    if (rc != WR_OK) {
        wr_free(&c->hal, pp);
        return rc;
    }
    snprintf(pp->aux, sizeof(pp->aux), "%s.bak", pp->path);
    const char *candidates[2] = { pp->path, pp->aux };
    char *io = wr_alloc(&c->hal, 8192);
    wr_err_t last = WR_ERR_STORAGE;
    for (int i = 0; i < 2; ++i) {
        FILE *fp = fopen(candidates[i], "rb");
        if (!fp) continue;
        if (io) setvbuf(fp, io, _IOFBF, 8192);
        last = load_catalog_single_pass(fp, &c->hal, cb, ctx);
        fclose(fp);
        if (last == WR_OK || last == WR_ERR_ABORTED) break;
    }
    wr_free(&c->hal, io);
    wr_free(&c->hal, pp);
    return last;
}

/* ============================================================================
 * Per-Book Cache Scan, Deletion & Discovery (heap scratch — < 256 B stack)
 * ========================================================================== */

static bool parse_chapter_filename(const char *name, bool expect_txt, int32_t *uid_out,
                                   bool *is_wrc_out, bool *is_wrz_out,
                                   bool *is_ikc_out, bool *is_bak_out) {
    if (!name || name[0] < '0' || name[0] > '9') return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(name, &end, 10);
    if (errno != 0 || end == name || v < 0 || v > INT32_MAX) return false;
    *is_wrc_out = false;
    *is_wrz_out = false;
    *is_ikc_out = false;
    *is_bak_out = false;
    if (expect_txt) {
        if (strcmp(end, "t.wrc") == 0) {
            *uid_out = (int32_t)v;
            *is_wrc_out = true;
            return true;
        }
        if (strcmp(end, "t.wrz") == 0) {
            *uid_out = (int32_t)v;
            *is_wrz_out = true;
            return true;
        }
        if (strcmp(end, "t.ikc") == 0) {
            *uid_out = (int32_t)v;
            *is_ikc_out = true;
            return true;
        }
    } else {
        if (strcmp(end, ".wrc") == 0) {
            *uid_out = (int32_t)v;
            *is_wrc_out = true;
            return true;
        }
        if (strcmp(end, ".wrz") == 0) {
            *uid_out = (int32_t)v;
            *is_wrz_out = true;
            return true;
        }
        if (strcmp(end, ".ikc") == 0) {
            *uid_out = (int32_t)v;
            *is_ikc_out = true;
            return true;
        }
    }
    if (strcmp(end, ".wrt") == 0) {
        *uid_out = (int32_t)v;
        return true;
    }
    if (strcmp(end, ".wrt.bak") == 0) {
        *uid_out = (int32_t)v;
        *is_bak_out = true;
        return true;
    }
    return false;
}

typedef struct {
    char vdir[WR_PATH_CAP];
    char cdir[WR_PATH_CAP];
    char bpath[WR_PATH_CAP];
    char fpath[WR_PATH_CAP];
    char aux[WR_PATH_CAP];
} scan_scratch_t;

wr_err_t wr_store_scan_book(wr_client_t *c, const wr_book_t *book,
                            wr_store_book_stats_t *stats, wr_uid_cb cb, void *ctx) {
    if (!c || !book || !book->book_id[0]) return WR_ERR_INVALID_ARG;
    wr_store_book_stats_t local;
    memset(&local, 0, sizeof(local));

    scan_scratch_t *s = wr_alloc(&c->hal, sizeof(*s));
    if (!s) return WR_ERR_NOMEM;

    wr_err_t rc = wr_store_version_dir(c, book, s->vdir, sizeof(s->vdir));
    if (rc != WR_OK) {
        wr_free(&c->hal, s);
        return rc;
    }

    struct stat st;
    if (snprintf(s->fpath, sizeof(s->fpath), "%s/book.epub", s->vdir) < (int)sizeof(s->fpath) &&
        stat(s->fpath, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        local.epub_ready = true;
        local.total_bytes += (uint64_t)st.st_size;
    }
    if (snprintf(s->fpath, sizeof(s->fpath), "%s/book.ikb", s->vdir) < (int)sizeof(s->fpath) &&
        stat(s->fpath, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        local.ikb_ready = true;
        local.total_bytes += (uint64_t)st.st_size;
    }

    if (snprintf(s->cdir, sizeof(s->cdir), "%s/chapters", s->vdir) >= (int)sizeof(s->cdir)) {
        wr_free(&c->hal, s);
        return WR_ERR_INVALID_ARG;
    }

    DIR *root = opendir(s->cdir);
    if (root) {
        bool expect_txt = (book->format == WR_FORMAT_TXT);
        struct dirent *bde;
        while ((bde = readdir(root)) != NULL) {
            if (bde->d_name[0] == '.') continue;
            int bn = snprintf(s->bpath, sizeof(s->bpath), "%s/%s", s->cdir, bde->d_name);
            if (bn <= 0 || (size_t)bn >= sizeof(s->bpath)) continue;
            DIR *bdir = opendir(s->bpath);
            if (!bdir) continue;
            struct dirent *fde;
            while ((fde = readdir(bdir)) != NULL) {
                int32_t uid = -1;
                bool is_wrc = false, is_wrz = false, is_ikc = false, is_bak = false;
                if (!parse_chapter_filename(fde->d_name, expect_txt, &uid,
                                            &is_wrc, &is_wrz, &is_ikc, &is_bak)) continue;
                if (is_bak) {
                    if (snprintf(s->aux, sizeof(s->aux), "%s/%ld.wrt", s->bpath, (long)uid) < (int)sizeof(s->aux) &&
                        stat(s->aux, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                        continue;
                    }
                }
                int fn = snprintf(s->fpath, sizeof(s->fpath), "%s/%s", s->bpath, fde->d_name);
                if (fn <= 0 || (size_t)fn >= sizeof(s->fpath)) continue;
                if (stat(s->fpath, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) continue;
                uint32_t sz = (uint32_t)st.st_size;
                local.total_bytes += sz;
                if (is_wrc) local.wrc_count++;
                else if (is_wrz) local.wrz_count++;
                else if (is_ikc) local.ikc_count++;
                else local.wrt_count++;
                if (cb && !cb(uid, is_wrc || is_wrz || is_ikc, sz, ctx)) {
                    closedir(bdir);
                    closedir(root);
                    wr_free(&c->hal, s);
                    if (stats) *stats = local;
                    return WR_ERR_ABORTED;
                }
            }
            closedir(bdir);
        }
        closedir(root);
    }

    wr_free(&c->hal, s);
    if (stats) *stats = local;
    return WR_OK;
}

static bool remove_dir_flat(const char *dir, char child[WR_PATH_CAP]) {
    DIR *d = opendir(dir);
    if (!d) return errno == ENOENT;
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        int n = snprintf(child, WR_PATH_CAP, "%s/%s", dir, de->d_name);
        if (n <= 0 || (size_t)n >= WR_PATH_CAP) { ok = false; continue; }
        if (remove(child) != 0 && errno != ENOENT) ok = false;
    }
    closedir(d);
    if (rmdir(dir) != 0 && errno != ENOENT) ok = false;
    return ok;
}

wr_err_t wr_store_delete_book_cache(wr_client_t *c, const wr_book_t *book) {
    if (!c || !book || !book->book_id[0]) return WR_ERR_INVALID_ARG;
    scan_scratch_t *s = wr_alloc(&c->hal, sizeof(*s));
    if (!s) return WR_ERR_NOMEM;

    wr_err_t rc = wr_store_version_dir(c, book, s->vdir, sizeof(s->vdir));
    if (rc != WR_OK) {
        wr_free(&c->hal, s);
        return rc;
    }

    bool ok = true;
    static const char *const epub_files[] = {
        "book.epub", "book.epub.part", "book.epub.dir", "book.epub.toc", "book.epub.end",
        "book.ikb", "book.ikb.tmp", "book.ikb.bak",
        "offline.epub.json", "offline.epub.jsonl", "offline.txt.json", "offline.txt.jsonl"
    };
    for (size_t i = 0; i < sizeof(epub_files) / sizeof(*epub_files); ++i) {
        if (snprintf(s->fpath, sizeof(s->fpath), "%s/%s", s->vdir, epub_files[i]) < (int)sizeof(s->fpath)) {
            if (remove(s->fpath) != 0 && errno != ENOENT) ok = false;
        }
    }

    if (snprintf(s->cdir, sizeof(s->cdir), "%s/chapters", s->vdir) < (int)sizeof(s->cdir)) {
        DIR *root = opendir(s->cdir);
        if (root) {
            struct dirent *de;
            while ((de = readdir(root)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                int n = snprintf(s->bpath, sizeof(s->bpath), "%s/%s", s->cdir, de->d_name);
                if (n <= 0 || (size_t)n >= sizeof(s->bpath)) { ok = false; continue; }
                struct stat st;
                if (stat(s->bpath, &st) == 0 && S_ISDIR(st.st_mode)) {
                    if (!remove_dir_flat(s->bpath, s->aux)) ok = false;
                } else {
                    if (remove(s->bpath) != 0 && errno != ENOENT) ok = false;
                }
            }
            closedir(root);
            if (rmdir(s->cdir) != 0 && errno != ENOENT) ok = false;
        } else if (errno != ENOENT) {
            ok = false;
        }
    }
    wr_free(&c->hal, s);
    return ok ? WR_OK : WR_ERR_STORAGE;
}

wr_err_t wr_store_list_books(wr_client_t *c, wr_book_cb cb, void *ctx) {
    if (!c || !cb) return WR_ERR_INVALID_ARG;
    typedef struct {
        char bdir[WR_PATH_CAP];
        char mpath[WR_PATH_CAP];
        wr_book_t book;
    } list_scratch_t;
    list_scratch_t *s = wr_alloc(&c->hal, sizeof(*s));
    if (!s) return WR_ERR_NOMEM;

    wr_err_t rc = wr_store_account_dir(c, s->bdir, sizeof(s->bdir));
    if (rc == WR_OK) rc = append_path(s->bdir, sizeof(s->bdir), "/books");
    if (rc != WR_OK) {
        wr_free(&c->hal, s);
        return rc;
    }

    DIR *d = opendir(s->bdir);
    if (!d) {
        wr_err_t ret = (errno == ENOENT) ? WR_OK : WR_ERR_STORAGE;
        wr_free(&c->hal, s);
        return ret;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        int n = snprintf(s->mpath, sizeof(s->mpath), "%s/%s/meta.json", s->bdir, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(s->mpath)) continue;
        if (load_meta_file(&c->hal, s->mpath, &s->book, NULL) == WR_OK) {
            if (!cb(&s->book, ctx)) {
                closedir(d);
                wr_free(&c->hal, s);
                return WR_ERR_ABORTED;
            }
        }
    }
    closedir(d);
    wr_free(&c->hal, s);
    return WR_OK;
}

/* ============================================================================
 * One-Time Migration from Legacy Flat Layout -> v2 (Option B, < 256 B stack)
 * Preserves shelf.jsonl, migrates progress & catalogs, purges legacy flat caches.
 * ========================================================================== */

/* Move only files with a known owner. Never choose between conflicting
 * bookmarks or queues on the user's behalf. Successful renames are safe
 * to replay if the card disappears before the marker is committed. */
static bool move_if_exists(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) != 0) return errno == ENOENT;
    if (!S_ISREG(st.st_mode) || stat(dst, &st) == 0 || errno != ENOENT) return false;
    return wr_ensure_parent_dir(dst) && rename(src, dst) == 0;
}

typedef struct {
    wr_client_t *client;
    char account[WR_PATH_CAP];
    char src[WR_PATH_CAP];
    char dst[WR_PATH_CAP];
} migrate_ctx_t;

static bool on_migrate_book(const wr_book_t *book, void *ctx) {
    migrate_ctx_t *m = ctx;
    char id_ver[WR_MAX_BOOK_ID_LEN + 24], key[WR_IMAGE_KEY_LEN];
    int n = snprintf(id_ver, sizeof(id_ver), "%s|%ld", book->book_id, (long)book->version);
    if (n <= 0 || (size_t)n >= sizeof(id_ver)) return false;
    wr_cache_key(id_ver, key);
    static const char *const exts[] = { "wrp", "wrp.bak", "wrq", "wrq.bak" };
    for (size_t i = 0; i < sizeof(exts) / sizeof(*exts); ++i) {
        n = snprintf(m->src, sizeof(m->src), "%s/pos-%s.%s", m->account, key, exts[i]);
        if (n <= 0 || (size_t)n >= sizeof(m->src) ||
            wr_store_progress_path(m->client, book->book_id, book->version, exts[i],
                                   m->dst, sizeof(m->dst)) != WR_OK ||
            !move_if_exists(m->src, m->dst)) return false;
    }
    bool saved_meta = false;
    for (int i = 0; i < 2; ++i) {
        n = snprintf(m->src, sizeof(m->src), "%s/toc-%s.jsonl%s", m->account, key, i ? ".bak" : "");
        if (n <= 0 || (size_t)n >= sizeof(m->src)) return false;
        struct stat st;
        if (stat(m->src, &st) != 0) {
            if (errno == ENOENT) continue;
            return false;
        }
        if (!saved_meta && wr_store_save_book_meta(m->client, book) != WR_OK) return false;
        saved_meta = true;
        if (wr_store_toc_path(m->client, book, m->dst, sizeof(m->dst)) != WR_OK ||
            (i && append_path(m->dst, sizeof(m->dst), ".bak") != WR_OK) ||
            !move_if_exists(m->src, m->dst)) return false;
    }
    return true;
}

static bool legacy_cache(const char *name) {
    const bool cover = !strncmp(name, "cov-", 4);
    const bool text = !strncmp(name, "ch-", 3);
    const char *key = name + (cover ? 4 : text ? 3 : 0);
    if (strspn(key, "0123456789abcdef") != 32) return false;
    const char *ext = key + 32;
    if (cover) return !strcmp(ext, ".a2l8");
    if (text) {
        if (*ext != '-') return false;
        size_t digits = strspn(++ext, "0123456789");
        return digits && !strcmp(ext + digits, ".wrt");
    }
    return !strcmp(ext, ".wrc") || !strcmp(ext, ".img") || !strcmp(ext, ".epub");
}

/* Complete the inventory before any cleanup. A missing shelf is normal
 * on first use, but cannot be used to map legacy progress to book IDs. */
static bool inventory(migrate_ctx_t *m, bool *legacy, bool *shelf, bool purge) {
    DIR *d = opendir(m->account);
    if (!d) return false;
    bool ok = true;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) { ok = !errno; break; }
        const char *name = de->d_name;
        if (!strncmp(name, "pos-", 4) || !strncmp(name, "toc-", 4)) *legacy = true;
        if (!strcmp(name, "shelf.jsonl") || !strcmp(name, "shelf.jsonl.bak")) *shelf = true;
        if (!purge || !legacy_cache(name)) continue;
        int n = snprintf(m->src, sizeof(m->src), "%s/%s", m->account, name);
        struct stat st;
        if (n <= 0 || (size_t)n >= sizeof(m->src) || stat(m->src, &st) != 0 ||
            !S_ISREG(st.st_mode) || remove(m->src) != 0) {
            ok = false;
            break;
        }
    }
    return closedir(d) == 0 && ok;
}

static wr_err_t migrate_layout(migrate_ctx_t *m) {
    wr_err_t rc = wr_store_account_dir(m->client, m->account, sizeof(m->account));
    if (rc != WR_OK) return rc;
    int n = snprintf(m->dst, sizeof(m->dst), "%s/.layout_v2", m->account);
    if (n <= 0 || (size_t)n >= sizeof(m->dst)) return WR_ERR_INVALID_ARG;
    struct stat st;
    if (stat(m->dst, &st) == 0) return S_ISREG(st.st_mode) ? WR_OK : WR_ERR_STORAGE;
    if (errno != ENOENT || wr_store_ensure_dir(m->account) != WR_OK) return WR_ERR_STORAGE;
    static const char *const subdirs[] = {
        "covers", "progress", "books", "cache", "cache/img", "cache/meta", "cache/tmp"
    };
    for (size_t i = 0; i < sizeof(subdirs) / sizeof(*subdirs); ++i) {
        n = snprintf(m->src, sizeof(m->src), "%s/%s", m->account, subdirs[i]);
        if (n <= 0 || (size_t)n >= sizeof(m->src) ||
            wr_store_ensure_dir(m->src) != WR_OK) return WR_ERR_STORAGE;
    }
    bool legacy = false, shelf = false;
    if (!inventory(m, &legacy, &shelf, false)) return WR_ERR_STORAGE;
    if (legacy || shelf) {
        rc = wr_store_load_shelf(m->client, legacy ? on_migrate_book : NULL, m);
        if (rc != WR_OK) return rc == WR_ERR_ABORTED ? WR_ERR_STORAGE : rc;
        legacy = false;
        if (!inventory(m, &legacy, &shelf, false) || legacy) return WR_ERR_STORAGE;
        if (!inventory(m, &legacy, &shelf, true) || legacy) return WR_ERR_STORAGE;
    }
    static const uint8_t tag[] = "v2\n";
    n = snprintf(m->dst, sizeof(m->dst), "%s/.layout_v2", m->account);
    if (n <= 0 || (size_t)n >= sizeof(m->dst)) return WR_ERR_INVALID_ARG;
    return write_atomic_bytes(m->dst, tag, sizeof(tag) - 1, false) ? WR_OK : WR_ERR_STORAGE;
}

wr_err_t wr_store_migrate_v2(wr_client_t *c) {
    if (!c) return WR_ERR_INVALID_ARG;
    migrate_ctx_t *m = wr_alloc(&c->hal, sizeof(*m));
    if (!m) return WR_ERR_NOMEM;
    m->client = c;
    wr_err_t rc = migrate_layout(m);
    wr_free(&c->hal, m);
    return rc;
}
