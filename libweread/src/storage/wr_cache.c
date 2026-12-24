#define _POSIX_C_SOURCE 200809L
#include "wr_internal.h"

#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

wr_err_t wr_client_set_cache_dir(wr_client_t *c, const char *dir) {
    if (!c) return WR_ERR_INVALID_ARG;
    if (!dir) {
        c->cache_dir[0] = 0;
        return WR_OK;
    }
    if (!*dir || strlen(dir) >= sizeof(c->cache_dir)) return WR_ERR_INVALID_ARG;
    struct stat st;
    if (stat(dir, &st) || !S_ISDIR(st.st_mode)) return WR_ERR_STORAGE;
    strcpy(c->cache_dir, dir);
    return WR_OK;
}

void wr_client_set_metadata_max_age(wr_client_t *c, uint32_t age) {
    if (c) c->metadata_max_age_ms = age;
}

void wr_cache_key(const char *identity, char key[WR_IMAGE_KEY_LEN]) {
    uint8_t digest[32];
    wr_sha256((const uint8_t *)identity, strlen(identity), digest);
    wr_hex_lower(digest, 16, key);
}

bool wr_cache_path(wr_client_t *c, const char *key, const char *ext, char *path) {
    if (!c || !c->cache_dir[0] || !c->logged_in || !c->session.vid[0] || !key ||
        strlen(key) != WR_IMAGE_KEY_LEN - 1 || strspn(key, "0123456789abcdef") != strlen(key)) return false;
    char user[WR_IMAGE_KEY_LEN];
    wr_cache_key(c->session.vid, user);
    int n = snprintf(path, WR_PATH_CAP, "%s/%s", c->cache_dir, user);
    if (n < 0 || n >= WR_PATH_CAP || (mkdir(path, 0700) && errno != EEXIST)) return false;
    int k = snprintf(path + n, WR_PATH_CAP - n, "/%s.%s", key, ext);
    return k > 0 && k < WR_PATH_CAP - n;
}

bool wr_file_begin(wr_file_t *f, const char *path) {
    f->fp = NULL;
    if (strlen(path) + 5 >= sizeof(f->temp)) return false;
    strcpy(f->path, path);
    snprintf(f->temp, sizeof(f->temp), "%s.part", path);
    f->fp = fopen(f->temp, "wb");
    return f->fp != NULL;
}

bool wr_file_end(wr_file_t *f, bool commit) {
    if (!f->fp) return false;
    bool ok = commit && !ferror(f->fp) && !fflush(f->fp) && !fsync(fileno(f->fp));
    if (fclose(f->fp)) ok = false;
    f->fp = NULL;
    if (ok) {
        if (!rename(f->temp, f->path)) return true;
        /* FatFS may reject replacement. The old copy is expendable only
         * after the new file has been completely written and synced. */
        if (errno == EEXIST && !remove(f->path) && !rename(f->temp, f->path)) return true;
    }
    remove(f->temp);
    return false;
}

static bool read_snapshot(wr_client_t *c, const char *path, wr_buf_t *out) {
    struct stat st;
    if (!c->metadata_max_age_ms || stat(path, &st) || st.st_size <= 0 ||
        (uint64_t)st.st_size >= out->max_cap) return false;
    int64_t age = c->hal.now_ms(c->hal.ctx) - (int64_t)st.st_mtime * 1000;
    if (c->metadata_max_age_ms != UINT32_MAX && (age < 0 || age > c->metadata_max_age_ms)) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    size_t n = (size_t)st.st_size;
    uint8_t *data = wr_alloc(&c->hal, n + 1);
    wr_json_val_t root;
    bool ok = data && fread(data, 1, n, fp) == n &&
              wr_json_parse_root((char *)data, n, &root) && root.type == WR_JSON_OBJECT;
    fclose(fp);
    if (!ok) {
        wr_free(&c->hal, data);
        return false;
    }
    data[n] = 0;
    out->data = data;
    out->len = n;
    out->cap = n + 1;
    return true;
}

/* Only shelf/catalog callers opt in. Never cache auth, errors or chapter bodies.
 * Batch identifiers include the complete ordered list of requested book IDs. */
wr_err_t wr_metadata_request(wr_client_t *c, const char *path, const char *request, wr_buf_t *out) {
    char filename[WR_PATH_CAP], key[WR_IMAGE_KEY_LEN], identity[320], body_key[WR_IMAGE_KEY_LEN];
    bool cache = false;
    if (c->cache_dir[0] && c->logged_in) {
        wr_cache_key(request ? request : "", body_key);
        int n = snprintf(identity, sizeof(identity), "%s|%s|%s", c->base_url, path, body_key);
        if (n > 0 && n < (int)sizeof(identity)) {
            wr_cache_key(identity, key);
            cache = wr_cache_path(c, key, "json", filename);
            if (cache && read_snapshot(c, filename, out)) return WR_OK;
        }
    }
    if (c->metadata_max_age_ms == UINT32_MAX) return WR_ERR_STORAGE;
    wr_err_t rc = wr_http_request_json(c, request ? WR_HTTP_POST : WR_HTTP_GET,
                                       path, true, true, request, 0, out);
    wr_json_val_t root;
    if (cache && rc == WR_OK && wr_json_parse_root((char *)out->data, out->len, &root) &&
        root.type == WR_JSON_OBJECT) {
        wr_file_t *f = wr_alloc(&c->hal, sizeof(*f));
        if (f && wr_file_begin(f, filename)) {
            bool written = fwrite(out->data, 1, out->len, f->fp) == out->len;
            wr_file_end(f, written);
        }
        wr_free(&c->hal, f);
    }
    return rc;
}
