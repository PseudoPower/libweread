#ifndef WEREAD_READER_H
#define WEREAD_READER_H

#include "weread_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool include_epub_meta_chapter; /* If true and format==EPUB, sends chapters="0,<uid>" */
    bool strip_html_to_text;        /* If true, streams clean UTF-8 plain text; if false, raw XHTML/TXT */
    bool preview_only;              /* preview=1 query flag */
} wr_download_opts_t;

typedef enum {
    WR_ELEMENT_PARAGRAPH_BEGIN,
    WR_ELEMENT_PARAGRAPH_END,
    WR_ELEMENT_TEXT,
    WR_ELEMENT_HEADING,       /* opens a heading, closed by PARAGRAPH_END */
    WR_ELEMENT_LINE_BREAK,
    WR_ELEMENT_IMAGE,
    WR_ELEMENT_INLINE_IMAGE,
    WR_ELEMENT_FOOTNOTE
} wr_element_type_t;

/* TEXT refers to a byte range of the same UTF-8 stream delivered to on_text.
 * image_index refers to the zero-based on_image callback sequence. Footnotes
 * are independent of images and carry their own text. Strings are borrowed
 * until the callback returns. Size hints are untrusted strings, not CSS. */
typedef struct {
    wr_element_type_t type;
    size_t offset, length;
    int level;
    size_t image_index;
    const char *note;
    const char *alt;
    const char *class_name;
    const char *width;
    const char *height;
} wr_element_t;

typedef bool (*wr_element_cb)(const wr_element_t *element, void *ctx);

#define WR_IMAGE_KEY_LEN 33
typedef enum {
    WR_IMAGE_MISSING, WR_IMAGE_CACHE, WR_IMAGE_EMBEDDED, WR_IMAGE_TAR, WR_IMAGE_REMOTE, WR_IMAGE_EPUB,
    WR_IMAGE_OFFLINE
} wr_image_source_t;

typedef struct {
    size_t text_offset; /* byte offset in the UTF-8 text stream */
    char key[WR_IMAGE_KEY_LEN]; /* empty if unavailable */
    const char *alt;
    wr_image_source_t source;
} wr_image_ref_t;

typedef bool (*wr_image_cb)(const wr_image_ref_t *image, void *ctx);
typedef struct {
    wr_data_cb on_raw;
    wr_data_cb on_text;
    wr_image_cb on_image;
    void *ctx;
} wr_reader_t;

/* Raw and text callbacks run during unpacking. Image callbacks follow in
 * document order after resolution. References are valid only in the callback.
 * Missing optional images do not prevent reading the chapter. */
wr_err_t wr_book_read_illustrated(wr_client_t *client, const wr_book_t *book,
                                 const wr_chapter_t *chapter, const wr_download_opts_t *opts,
                                 const wr_reader_t *reader);
/* Emit semantic events while parsing EPUB. The callback shares reader->ctx.
 * Returning false aborts the read. Resource callbacks follow parsing. */
wr_err_t wr_book_read_elements(wr_client_t *client, const wr_book_t *book,
                               const wr_chapter_t *chapter, const wr_download_opts_t *opts,
                               const wr_reader_t *reader, wr_element_cb on_element);
/* Stable lookup key for displaying an already cached cover offline.
 * No I/O. Store this key rather than a potentially signed URL in a snapshot. */
bool wr_book_cover_key(const wr_book_t *book, char key[WR_IMAGE_KEY_LEN]);
wr_err_t wr_book_cover(wr_client_t *client, const wr_book_t *book, char key[WR_IMAGE_KEY_LEN]);
wr_err_t wr_image_read(wr_client_t *client, const char *key, wr_data_cb on_data, void *ctx);
/* Inspect PNG IHDR or JPEG SOF headers without decoding pixels. No I/O. */
bool wr_image_probe_size(const uint8_t *data, size_t len, int *width, int *height);

/* Streaming XHTML -> UTF-8 plain text converter (constant RAM, no DOM) */
typedef struct {
    int state;
    char tag_buf[32];
    size_t tag_len;
    bool is_closing_tag;
    int skip_depth;     /* >0 inside <head>, <style>, <script> */
    char skip_tag[16];
    char entity_buf[16];
    size_t entity_len;
    bool pending_space;
    int pending_newlines;
    bool emitted_any;
    wr_data_cb on_text;
    void *user_ctx;
    bool aborted;
    struct wr_elements *elements; /* internal, initialized by reader APIs */
} wr_xhtml_cleaner_t;

void wr_xhtml_cleaner_init(wr_xhtml_cleaner_t *cleaner, wr_data_cb on_text, void *user_ctx);
bool wr_xhtml_cleaner_feed(wr_xhtml_cleaner_t *cleaner, const uint8_t *data, size_t len);
bool wr_xhtml_cleaner_finish(wr_xhtml_cleaner_t *cleaner);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_READER_H */
