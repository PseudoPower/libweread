#ifndef WEREAD_OFFLINE_H
#define WEREAD_OFFLINE_H
#include "weread_reader.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A single full, clear chapter together with all its illustrations. Call
 * save once per UID. The old file survives if the request or commit fails.
 * Store the size and CRC returned by stat in the task's completion record.
 * No network access in stat, read_chapter or read_image. As for EPUB, discard
 * provisional callback output if a reader returns an error. */
bool wr_offline_key(const wr_book_t *book, int32_t uid, char key[WR_IMAGE_KEY_LEN]);
wr_err_t wr_offline_path(wr_client_t *client, const wr_book_t *book, int32_t uid,
                         char *out, size_t cap);
wr_err_t wr_offline_save(wr_client_t *client, const wr_book_t *book, const wr_chapter_t *chapter);
wr_err_t wr_offline_stat(wr_client_t *client, const wr_book_t *book, int32_t uid,
                          uint32_t *bytes, uint32_t *crc32);
wr_err_t wr_offline_read_chapter(wr_client_t *client, const wr_book_t *book, int32_t uid,
                                  const wr_reader_t *reader, wr_element_cb on_element);
wr_err_t wr_offline_read_image(wr_client_t *client, const wr_book_t *book, int32_t uid,
                                const char *key, wr_data_cb cb, void *ctx);

#ifdef __cplusplus
}
#endif
#endif
