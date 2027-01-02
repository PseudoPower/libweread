#ifndef WEREAD_NOTES_H
#define WEREAD_NOTES_H

#include "weread.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * What other readers underlined and thought (read only)
 *
 * Checked with a real account in January 2027, except for plain text books. A
 * field that is missing reads as 0 or "", it is not an error.
 *
 * Ranges count the characters of the chapter as it came, tags included; see
 * wr_ikb_chapter_ranges() in weread_ikb.h.
 * ========================================================================== */

#define WR_MAX_REVIEW_ID_LEN 80
#define WR_MAX_THOUGHTS      20 /* in one request */
#define WR_MAX_ASKS          20 /* ranges in one request */

typedef struct {
    int32_t start, end;
    int32_t people; /* 0: only a proposal of the server */
} wr_underline_t;

typedef struct {
    char        id[WR_MAX_REVIEW_ID_LEN];
    char        author_id[WR_MAX_VID_LEN];
    char        author[WR_MAX_AUTHOR_LEN];
    char        reply_to[WR_MAX_AUTHOR_LEN]; /* of a reply: whom it answers, may be "" */
    int64_t     created;  /* Unix seconds */
    int32_t     likes;
    int32_t     replies;
    int32_t     start, end; /* its own range, which may only overlap the one asked for; both 0 = not told */
    const char *text;     /* only during the callback, never NULL */
    const char *quote;    /* the words of its own range, maybe shortened */
} wr_thought_t;

typedef struct {
    int32_t total;
    bool    more;
    int32_t next;    /* for the next page */
    int64_t synckey; /* as the server said it, not used for that */
} wr_thought_page_t;

typedef bool (*wr_underline_cb)(const wr_underline_t *u, void *user_ctx);
typedef bool (*wr_thought_cb)(const wr_thought_t *t, void *user_ctx);

typedef struct {
    int32_t             start, end;
    wr_thought_page_t   page;     /* as for one range; stays as it was without an answer */
    bool                answered; /* set by the request */
} wr_thought_ask_t;

typedef bool (*wr_thoughts_cb)(uint32_t which, const wr_thought_t *t, void *user_ctx);

/* GET /book/underlines: all of one chapter. */
wr_err_t wr_chapter_get_underlines(wr_client_t *client, const char *book_id, int32_t chapter_uid,
                                   wr_underline_cb on_underline, void *user_ctx);

/* POST /book/readreviews: what was written about one range. page says where to
 * begin, all 0 for the start, and is then set to what follows. */
wr_err_t wr_range_get_thoughts(wr_client_t *client, const char *book_id, int32_t chapter_uid,
                               int32_t start, int32_t end, int32_t count, wr_thought_page_t *page,
                               wr_thought_cb on_thought, void *user_ctx);

/* The same about up to WR_MAX_ASKS ranges of a chapter at once, at most count
 * thoughts for each. which: the place in asks. An answer takes about 1.5 KB for a
 * thought on its way, whatever its length. */
wr_err_t wr_ranges_get_thoughts(wr_client_t *client, const char *book_id, int32_t chapter_uid,
                                wr_thought_ask_t *asks, uint32_t asks_count, int32_t count,
                                wr_thoughts_cb on_thought, void *user_ctx);

/* GET /review/single: the replies to one thought, oldest first. */
wr_err_t wr_thought_get_replies(wr_client_t *client, const char *review_id, int32_t count,
                                wr_thought_page_t *page, wr_thought_cb on_reply, void *user_ctx);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_NOTES_H */
