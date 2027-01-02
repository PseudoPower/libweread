#include "weread/weread_notes.h"
#include "wr_internal.h"

#include <stdlib.h>

#define MAX_BODY (1024u * 1024u)

static bool valid_id(const char *s, size_t cap) {
    if (!s || !*s || strlen(s) >= cap) return false;
    return !s[strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")];
}

static bool parse_range(const char *s, int32_t *start, int32_t *end) {
    char *rest = NULL;
    if (*s < '0' || *s > '9') return false;
    const long a = strtol(s, &rest, 10);
    if (*rest != '-' || rest[1] < '0' || rest[1] > '9') return false;
    const long b = strtol(rest + 1, &rest, 10);
    if (*rest || b <= a || b > INT32_MAX) return false;
    *start = (int32_t)a;
    *end = (int32_t)b;
    return true;
}

static int32_t get_int(const wr_json_val_t *obj, const char *key) {
    wr_json_val_t v;
    int32_t n = 0;
    return wr_json_obj_get(obj, key, &v) && wr_json_get_i32(&v, &n) ? n : 0;
}

static int64_t get_long(const wr_json_val_t *obj, const char *key) {
    wr_json_val_t v;
    int64_t n = 0;
    return wr_json_obj_get(obj, key, &v) && wr_json_get_i64(&v, &n) ? n : 0;
}

/* Numbers too: ids come as either. */
static void get_id(const wr_json_val_t *obj, const char *key, char *out, size_t cap) {
    wr_json_val_t v;
    int64_t n = 0;
    out[0] = '\0';
    if (!wr_json_obj_get(obj, key, &v)) return;
    if (v.type == WR_JSON_STRING) {
        if (!wr_json_get_str(&v, out, cap)) out[0] = '\0';
    } else if (wr_json_get_i64(&v, &n)) {
        snprintf(out, cap, "%lld", (long long)n);
    }
}

static bool get_obj(const wr_json_val_t *obj, const char *key, wr_json_val_t *out) {
    return wr_json_obj_get(obj, key, out) && out->type == WR_JSON_OBJECT;
}

/* ---- Underlines ---- */

typedef struct {
    wr_underline_cb cb;
    void *ctx;
    bool aborted;
} underline_iter_t;

static bool on_underline_elem(const wr_json_val_t *e, size_t index, void *ctx) {
    (void)index;
    underline_iter_t *it = (underline_iter_t *)ctx;
    wr_json_val_t v;
    char range[32];
    wr_underline_t u = {0};
    if (e->type != WR_JSON_OBJECT || !wr_json_obj_get(e, "range", &v) ||
        !wr_json_get_str(&v, range, sizeof(range)) || !parse_range(range, &u.start, &u.end)) return true;
    u.people = get_int(e, "count");
    if (it->cb(&u, it->ctx)) return true;
    it->aborted = true;
    return false;
}

wr_err_t wr_chapter_get_underlines(wr_client_t *client, const char *book_id, int32_t uid,
                                   wr_underline_cb on_underline, void *ctx) {
    if (!client || !valid_id(book_id, WR_MAX_BOOK_ID_LEN) || uid < 0 || !on_underline) return WR_ERR_INVALID_ARG;
    wr_clear_last_error(client);
    char path[WR_MAX_BOOK_ID_LEN + 80];
    snprintf(path, sizeof(path), "/book/underlines?bookId=%s&chapterUid=%ld&synckey=0", book_id, (long)uid);
    wr_buf_t body;
    wr_buf_init(&body, &client->hal, MAX_BODY);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_GET, path, true, true, NULL, 0u, &body);
    if (rc == WR_OK) {
        wr_json_val_t root, list;
        underline_iter_t it = {on_underline, ctx, false};
        if (!wr_json_parse_root((const char *)body.data, body.len, &root) || root.type != WR_JSON_OBJECT) {
            rc = WR_ERR_JSON;
        } else if (wr_json_obj_get(&root, "underlines", &list) && list.type == WR_JSON_ARRAY) {
            wr_json_array_foreach(&list, on_underline_elem, &it);
            if (it.aborted) rc = WR_ERR_ABORTED;
        }
    }
    wr_buf_free(&body);
    return rc;
}

/* ---- Thoughts and replies ---- */

typedef struct {
    wr_client_t *client;
    wr_thought_cb cb;
    void *ctx;
    wr_err_t rc;
    int32_t seen;
} thought_iter_t;

/* A copy without escapes, NULL when there is no memory. */
static char *get_text(wr_client_t *c, const wr_json_val_t *obj, const char *key) {
    wr_json_val_t v;
    const bool there = wr_json_obj_get(obj, key, &v) && v.type == WR_JSON_STRING;
    const size_t cap = there ? v.len + 1u : 1u;
    char *s = (char *)wr_alloc(&c->hal, cap);
    if (s && (!there || !wr_json_get_str(&v, s, cap))) s[0] = '\0';
    return s;
}

/* outer has the counts, inner what was written; for a reply both are the same. */
static bool give(thought_iter_t *it, const wr_json_val_t *outer, const wr_json_val_t *inner, bool reply) {
    wr_json_val_t who;
    wr_thought_t t;
    memset(&t, 0, sizeof(t));
    const char *id = reply ? "commentId" : "reviewId";
    get_id(outer, id, t.id, sizeof(t.id));
    if (!t.id[0]) get_id(inner, id, t.id, sizeof(t.id));
    get_id(inner, "userVid", t.author_id, sizeof(t.author_id));
    if (get_obj(inner, "author", &who)) {
        get_id(&who, "name", t.author, sizeof(t.author));
        if (!t.author_id[0]) get_id(&who, "userVid", t.author_id, sizeof(t.author_id));
    }
    if (reply && get_obj(inner, "replyUser", &who)) get_id(&who, "name", t.reply_to, sizeof(t.reply_to));
    wr_json_val_t range;
    char at[32];
    if (wr_json_obj_get(inner, "range", &range) && range.type == WR_JSON_STRING && wr_json_get_str(&range, at, sizeof(at)) &&
        !parse_range(at, &t.start, &t.end)) t.start = t.end = 0;
    t.created = get_long(inner, "createTime");
    t.likes = get_int(outer, "likesCount");
    t.replies = get_int(outer, "commentsCount");
    char *text = get_text(it->client, inner, "content");
    char *quote = get_text(it->client, inner, "abstract");
    t.text = text;
    t.quote = quote;
    bool on = true;
    if (!text || !quote) {
        it->rc = WR_ERR_NOMEM;
        on = false;
    } else if (t.id[0] && text[0] && !it->cb(&t, it->ctx)) {
        it->rc = WR_ERR_ABORTED;
        on = false;
    }
    wr_free(&it->client->hal, text);
    wr_free(&it->client->hal, quote);
    return on;
}

static bool on_thought_elem(const wr_json_val_t *e, size_t index, void *ctx) {
    (void)index;
    wr_json_val_t inner;
    if (e->type != WR_JSON_OBJECT) return true;
    return give((thought_iter_t *)ctx, e, get_obj(e, "review", &inner) ? &inner : e, false);
}

static bool on_reply_elem(const wr_json_val_t *e, size_t index, void *ctx) {
    (void)index;
    ++((thought_iter_t *)ctx)->seen;
    return e->type != WR_JSON_OBJECT || give((thought_iter_t *)ctx, e, e, true);
}

static bool first_elem(const wr_json_val_t *e, size_t index, void *ctx) {
    (void)index;
    *(wr_json_val_t *)ctx = *e;
    return false;
}

static void page_of(const wr_json_val_t *o, wr_thought_page_t *page) {
    page->total = get_int(o, "totalCount");
    page->more = get_int(o, "hasMore") != 0;
    page->next = get_int(o, "maxIdx");
    page->synckey = get_long(o, "synckey");
}

static int32_t clamp_count(int32_t n) { return n < 1 ? 1 : n > WR_MAX_THOUGHTS ? WR_MAX_THOUGHTS : n; }

wr_err_t wr_range_get_thoughts(wr_client_t *client, const char *book_id, int32_t uid,
                               int32_t start, int32_t end, int32_t count, wr_thought_page_t *page,
                               wr_thought_cb on_thought, void *ctx) {
    if (!client || !valid_id(book_id, WR_MAX_BOOK_ID_LEN) || uid < 0 || start < 0 || end <= start ||
        !page || !on_thought) return WR_ERR_INVALID_ARG;
    wr_clear_last_error(client);
    char req[WR_MAX_BOOK_ID_LEN + 192];
    snprintf(req, sizeof(req),
             "{\"bookId\":\"%s\",\"chapterUid\":%ld,\"reviews\":[{\"range\":\"%ld-%ld\","
             "\"maxIdx\":%ld,\"count\":%ld,\"synckey\":%lld}]}",
             book_id, (long)uid, (long)start, (long)end, (long)page->next, (long)clamp_count(count),
             (long long)page->synckey);
    wr_buf_t body;
    wr_buf_init(&body, &client->hal, MAX_BODY);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_POST, "/book/readreviews", true, true, req, 0u, &body);
    if (rc == WR_OK) {
        wr_json_val_t root, list, entry = {WR_JSON_INVALID, NULL, 0};
        thought_iter_t it = {client, on_thought, ctx, WR_OK, 0};
        if (!wr_json_parse_root((const char *)body.data, body.len, &root) || root.type != WR_JSON_OBJECT) {
            rc = WR_ERR_JSON;
        } else {
            memset(page, 0, sizeof(*page));
            if (wr_json_obj_get(&root, "reviews", &list) && list.type == WR_JSON_ARRAY) {
                wr_json_array_foreach(&list, first_elem, &entry);
            }
            if (entry.type == WR_JSON_OBJECT) {
                page_of(&entry, page);
                if (wr_json_obj_get(&entry, "pageReviews", &list) && list.type == WR_JSON_ARRAY) {
                    wr_json_array_foreach(&list, on_thought_elem, &it);
                }
            }
            rc = it.rc;
        }
    }
    wr_buf_free(&body);
    return rc;
}

wr_err_t wr_thought_get_replies(wr_client_t *client, const char *review_id, int32_t count,
                                wr_thought_page_t *page, wr_thought_cb on_reply, void *ctx) {
    if (!client || !valid_id(review_id, WR_MAX_REVIEW_ID_LEN) || !page || !on_reply) return WR_ERR_INVALID_ARG;
    wr_clear_last_error(client);
    char path[WR_MAX_REVIEW_ID_LEN + 160];
    snprintf(path, sizeof(path),
             "/review/single?reviewId=%s&commentsCount=%ld&commentsDirection=0&commentsMaxIdx=%ld"
             "&likesCount=0&likesDirection=0&synckey=0",
             review_id, (long)clamp_count(count), (long)page->next);
    wr_buf_t body;
    wr_buf_init(&body, &client->hal, MAX_BODY);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_GET, path, true, true, NULL, 0u, &body);
    if (rc == WR_OK) {
        wr_json_val_t root, at, list;
        const int32_t from = page->next;
        thought_iter_t it = {client, on_reply, ctx, WR_OK, 0};
        if (!wr_json_parse_root((const char *)body.data, body.len, &root) || root.type != WR_JSON_OBJECT) {
            rc = WR_ERR_JSON;
        } else {
            /* Beside the thought or inside it. */
            at = root;
            for (int depth = 0; depth < 2; ++depth) {
                if (wr_json_obj_get(&at, "comments", &list)) break;
                if (!get_obj(&at, "review", &at)) break;
            }
            page->total = get_int(&at, "commentsCount");
            page->synckey = 0;
            if (wr_json_obj_get(&at, "comments", &list) && list.type == WR_JSON_ARRAY) {
                wr_json_array_foreach(&list, on_reply_elem, &it);
            }
            /* The answer does not say so; the index is that of a reply. */
            page->next = from + it.seen;
            page->more = it.seen > 0 && page->next < page->total;
            rc = it.rc;
        }
    }
    wr_buf_free(&body);
    return rc;
}
