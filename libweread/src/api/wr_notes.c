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

static void page_of(const wr_json_val_t *o, wr_thought_page_t *page) {
    page->total = get_int(o, "totalCount");
    page->more = get_int(o, "hasMore") != 0;
    page->next = get_int(o, "maxIdx");
    page->synckey = get_long(o, "synckey");
}

static int32_t clamp_count(int32_t n) { return n < 1 ? 1 : n > WR_MAX_THOUGHTS ? WR_MAX_THOUGHTS : n; }

typedef struct {
    thought_iter_t it;
    wr_thoughts_cb cb;
    void *ctx;
    wr_thought_ask_t *asks;
    uint32_t count, which;
} asks_iter_t;

static bool on_asked_thought(const wr_thought_t *t, void *ctx) {
    asks_iter_t *k = (asks_iter_t *)ctx;
    return k->cb(k->which, t, k->ctx);
}

static bool on_entry(const wr_json_val_t *e, size_t index, void *ctx) {
    asks_iter_t *k = (asks_iter_t *)ctx;
    wr_json_val_t v;
    char at[32];
    int32_t start, end;
    (void)index;
    if (e->type != WR_JSON_OBJECT) return true;
    uint32_t i = 0;
    if (k->count != 1u) { /* one is the answer, whatever it says it is about */
        if (!wr_json_obj_get(e, "range", &v) || v.type != WR_JSON_STRING || !wr_json_get_str(&v, at, sizeof(at)) ||
            !parse_range(at, &start, &end)) return true;
        while (i < k->count && (k->asks[i].start != start || k->asks[i].end != end)) i++;
        if (i == k->count) return true;
    }
    if (k->asks[i].answered) return true;
    k->asks[i].answered = true;
    k->which = i;
    memset(&k->asks[i].page, 0, sizeof(k->asks[i].page));
    page_of(e, &k->asks[i].page);
    if (wr_json_obj_get(e, "pageReviews", &v) && v.type == WR_JSON_ARRAY) wr_json_array_foreach(&v, on_thought_elem, &k->it);
    return k->it.rc == WR_OK;
}

wr_err_t wr_ranges_get_thoughts(wr_client_t *client, const char *book_id, int32_t uid,
                                wr_thought_ask_t *asks, uint32_t asks_count, int32_t count,
                                wr_thoughts_cb on_thought, void *ctx) {
    if (!client || !valid_id(book_id, WR_MAX_BOOK_ID_LEN) || uid < 0 || !asks || asks_count == 0u ||
        asks_count > WR_MAX_ASKS || !on_thought) return WR_ERR_INVALID_ARG;
    for (uint32_t i = 0; i < asks_count; i++) {
        if (asks[i].start < 0 || asks[i].end <= asks[i].start) return WR_ERR_INVALID_ARG;
        asks[i].answered = false;
    }
    wr_clear_last_error(client);
    const size_t cap = WR_MAX_BOOK_ID_LEN + 64u + asks_count * 128u;
    char *req = (char *)wr_alloc(&client->hal, cap);
    if (!req) return WR_ERR_NOMEM;
    size_t n = (size_t)snprintf(req, cap, "{\"bookId\":\"%s\",\"chapterUid\":%ld,\"reviews\":[", book_id, (long)uid);
    /* With the synckey of the page before, the server says only what is new since: nothing. */
    for (uint32_t i = 0; i < asks_count; i++) {
        n += (size_t)snprintf(req + n, cap - n, "%s{\"range\":\"%ld-%ld\",\"maxIdx\":%ld,\"count\":%ld,\"synckey\":0}",
                              i ? "," : "", (long)asks[i].start, (long)asks[i].end, (long)asks[i].page.next,
                              (long)clamp_count(count));
    }
    snprintf(req + n, cap - n, "]}");
    wr_buf_t body;
    wr_buf_init(&body, &client->hal, MAX_BODY);
    wr_err_t rc = wr_http_request_json(client, WR_HTTP_POST, "/book/readreviews", true, true, req, 0u, &body);
    wr_free(&client->hal, req);
    if (rc == WR_OK) {
        wr_json_val_t root, list;
        asks_iter_t k = {{client, on_asked_thought, NULL, WR_OK, 0}, on_thought, ctx, asks, asks_count, 0u};
        k.it.ctx = &k;
        if (!wr_json_parse_root((const char *)body.data, body.len, &root) || root.type != WR_JSON_OBJECT) {
            rc = WR_ERR_JSON;
        } else {
            if (wr_json_obj_get(&root, "reviews", &list) && list.type == WR_JSON_ARRAY) {
                wr_json_array_foreach(&list, on_entry, &k);
            }
            rc = k.it.rc;
        }
    }
    wr_buf_free(&body);
    return rc;
}

typedef struct {
    wr_thought_cb cb;
    void *ctx;
} one_iter_t;

static bool on_one(uint32_t which, const wr_thought_t *t, void *ctx) {
    (void)which;
    return ((one_iter_t *)ctx)->cb(t, ((one_iter_t *)ctx)->ctx);
}

wr_err_t wr_range_get_thoughts(wr_client_t *client, const char *book_id, int32_t uid,
                               int32_t start, int32_t end, int32_t count, wr_thought_page_t *page,
                               wr_thought_cb on_thought, void *ctx) {
    if (!page || !on_thought) return WR_ERR_INVALID_ARG;
    wr_thought_ask_t ask = {start, end, *page, false};
    one_iter_t one = {on_thought, ctx};
    const wr_err_t rc = wr_ranges_get_thoughts(client, book_id, uid, &ask, 1u, count, on_one, &one);
    if (rc == WR_OK && !ask.answered) memset(&ask.page, 0, sizeof(ask.page));
    *page = ask.page;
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
