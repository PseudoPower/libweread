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
/* Verify all ZIP32 STORE members in a WRC or a complete EPUB (uid = -1).
 * Discard the provisional UID list on failure. No network or extraction. */
typedef bool (*wr_verified_uid_cb)(int32_t uid, void *ctx);
wr_err_t wr_offline_verify_archive(wr_client_t *client, const wr_book_t *book, int32_t uid,
                                   wr_verified_uid_cb cb, void *ctx);
wr_err_t wr_offline_read_chapter(wr_client_t *client, const wr_book_t *book, int32_t uid,
                                  const wr_reader_t *reader, wr_element_cb on_element);
wr_err_t wr_offline_read_image(wr_client_t *client, const wr_book_t *book, int32_t uid,
                                const char *key, wr_data_cb cb, void *ctx);

/* Raw chapter package (.wrz): stores the original server chapter payload plus
 * optional encryptKey header verbatim (with CRC32 verification), supporting
 * both encrypted and clear chapters. During save, any external chapter images
 * referenced by XHTML are prefetched into the account image cache while the
 * catalog tar URL is still fresh. Unpacking a local .wrz materializes a .wrc
 * container offline without making network requests. */
wr_err_t wr_raw_chapter_path(wr_client_t *client, const wr_book_t *book, int32_t uid,
                             char *out, size_t cap);
wr_err_t wr_raw_chapter_save(wr_client_t *client, const wr_book_t *book,
                             const wr_chapter_t *chapter);
wr_err_t wr_raw_chapter_stat(wr_client_t *client, const wr_book_t *book, int32_t uid,
                             uint32_t *bytes, uint32_t *crc32);
wr_err_t wr_raw_chapter_is_encrypted(wr_client_t *client, const wr_book_t *book, int32_t uid,
                                     bool *out_encrypted);
wr_err_t wr_raw_chapter_unpack_to_wrc(wr_client_t *client, const wr_book_t *book, int32_t uid);
wr_err_t wr_raw_chapter_read_text(wr_client_t *client, const wr_book_t *book, int32_t uid,
                                  wr_data_cb on_text, void *ctx);

#ifdef __cplusplus
}
#endif
#endif
