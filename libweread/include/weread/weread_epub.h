#ifndef WEREAD_EPUB_H
#define WEREAD_EPUB_H

#include "weread_reader.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A single writer per client. Feed the complete catalog in reading order.
 * finish and abort consume the writer. No borrowed book/chapter is retained.
 * Only full, exportable chapters are accepted. */
typedef struct wr_epub_writer wr_epub_writer_t;
wr_err_t wr_epub_begin(wr_client_t *client, const wr_book_t *book, size_t chapters,
                       wr_epub_writer_t **out);
wr_err_t wr_epub_add(wr_epub_writer_t *writer, const wr_chapter_t *chapter);
wr_err_t wr_epub_finish(wr_epub_writer_t *writer);
void wr_epub_abort(wr_epub_writer_t *writer);

/* Local-only operations on the current account's versioned, stored EPUBs.
 * The index is META-INF/weread.json. Image keys are relative to OEBPS/images/.
 * Callbacks stream provisional data: discard the result on any error. */
bool wr_epub_key(const wr_book_t *book, char key[WR_IMAGE_KEY_LEN]);
wr_err_t wr_epub_path(wr_client_t *client, const wr_book_t *book, char *out, size_t cap);
wr_err_t wr_epub_read_index(wr_client_t *client, const wr_book_t *book, wr_data_cb cb, void *ctx);
wr_err_t wr_epub_catalog(wr_client_t *client, const wr_book_t *book, wr_chapter_cb cb, void *ctx);
wr_err_t wr_epub_read_chapter(wr_client_t *client, const wr_book_t *book, int32_t uid,
                              const wr_reader_t *reader, wr_element_cb on_element);
wr_err_t wr_epub_read_image(wr_client_t *client, const wr_book_t *book, const char *key,
                            wr_data_cb cb, void *ctx);

#ifdef __cplusplus
}
#endif
#endif
