#ifndef WEREAD_STORE_H
#define WEREAD_STORE_H

#include "weread_reader.h"
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Safe ASCII folder name for book_id ([a-zA-Z0-9_-]{1,63}, else h_<32hex>). */
bool wr_store_book_dir_name(const char *book_id, char *out, size_t cap);

/* v2 directory layout path builders (no network, no mkdir side effects):
 *   <cache_dir>/<account>/
 *     .layout_v2
 *     shelf.jsonl
 *     covers/<cover_key>.<ext>
 *     progress/<book_dir>-v<version>.<ext>
 *     cache/{img,meta,tmp}/<key>.<ext>
 *     books/<book_dir>/meta.json
 *     books/<book_dir>/v<version>/toc.jsonl
 *     books/<book_dir>/v<version>/book.epub
 *     books/<book_dir>/v<version>/chapters/<uid/256>/<uid>[t].<ext>
 */
wr_err_t wr_store_account_dir(wr_client_t *client, char *out, size_t cap);
wr_err_t wr_store_shelf_path(wr_client_t *client, char *out, size_t cap);
wr_err_t wr_store_covers_dir(wr_client_t *client, char *out, size_t cap);
wr_err_t wr_store_cover_path(wr_client_t *client, const char *cover_key, const char *ext,
                             char *out, size_t cap);
wr_err_t wr_store_progress_dir(wr_client_t *client, char *out, size_t cap);
wr_err_t wr_store_progress_path(wr_client_t *client, const char *book_id, int32_t version,
                                const char *ext, char *out, size_t cap);
wr_err_t wr_store_book_dir(wr_client_t *client, const char *book_id, char *out, size_t cap);
wr_err_t wr_store_book_meta_path(wr_client_t *client, const char *book_id, char *out, size_t cap);
wr_err_t wr_store_version_dir(wr_client_t *client, const wr_book_t *book, char *out, size_t cap);
wr_err_t wr_store_toc_path(wr_client_t *client, const wr_book_t *book, char *out, size_t cap);
wr_err_t wr_store_chapter_path(wr_client_t *client, const wr_book_t *book, int32_t uid,
                               const char *ext, char *out, size_t cap);

/* Create directory and any missing parent directories. */
wr_err_t wr_store_ensure_dir(const char *dir);

/* Self-describing books/<book_dir>/meta.json (display fields + coverKey only). */
wr_err_t wr_store_save_book_meta(wr_client_t *client, const wr_book_t *book);
wr_err_t wr_store_load_book_meta(wr_client_t *client, const char *book_id, wr_book_t *out,
                                 char cover_key[WR_IMAGE_KEY_LEN]);

/* Zero-malloc streaming JSONL snapshots (schema 1 + CRC32 trailer, no tokens/URLs).
 * On save, book->cover URLs are hashed via wr_book_cover_key(); existing 32-hex keys are kept.
 * On load, book->cover receives the opaque 32-hex cover key (or empty string). */
typedef bool (*wr_book_iter_cb)(size_t index, wr_book_t *out, void *ctx);
typedef bool (*wr_chapter_iter_cb)(size_t index, wr_chapter_t *out, void *ctx);

wr_err_t wr_store_write_shelf_stream(FILE *fp, size_t count, wr_book_iter_cb next, void *ctx);
wr_err_t wr_store_write_catalog_stream(FILE *fp, size_t count, wr_chapter_iter_cb next, void *ctx);
wr_err_t wr_store_write_shelf_fp(FILE *fp, const wr_book_t *books, size_t count);
wr_err_t wr_store_read_shelf_fp(FILE *fp, wr_book_cb cb, void *ctx);
wr_err_t wr_store_write_catalog_fp(FILE *fp, const wr_chapter_t *chapters, size_t count);
wr_err_t wr_store_read_catalog_fp(FILE *fp, wr_chapter_cb cb, void *ctx);

wr_err_t wr_store_save_shelf(wr_client_t *client, const wr_book_t *books, size_t count);
wr_err_t wr_store_load_shelf(wr_client_t *client, wr_book_cb cb, void *ctx);
wr_err_t wr_store_save_catalog(wr_client_t *client, const wr_book_t *book,
                               const wr_chapter_t *chapters, size_t count);
wr_err_t wr_store_save_catalog_stream(wr_client_t *client, const wr_book_t *book,
                                      size_t count, wr_chapter_iter_cb next, void *ctx);
wr_err_t wr_store_load_catalog(wr_client_t *client, const wr_book_t *book,
                               wr_chapter_cb cb, void *ctx);

typedef struct {
    bool epub_ready;
    bool ikb_ready;
    uint32_t wrc_count;
    uint32_t wrt_count;
    uint32_t wrz_count;
    uint32_t ikc_count;
    uint64_t total_bytes;
} wr_store_book_stats_t;

typedef bool (*wr_uid_cb)(int32_t uid, bool is_wrc, uint32_t bytes, void *ctx);

/* Physical inventory only. The callback includes zero-byte chapter files
 * for damage detection. Its second argument is true for WRC, WRZ, and IKC.
 * Check archive/receipt integrity before treating a UID as complete. */
wr_err_t wr_store_scan_book(wr_client_t *client, const wr_book_t *book,
                            wr_store_book_stats_t *stats, wr_uid_cb cb, void *ctx);

/* Delete a book version's book.epub, book.ikb*, and chapters/ tree; preserves progress/, toc.jsonl, meta.json. */
wr_err_t wr_store_delete_book_cache(wr_client_t *client, const wr_book_t *book);

/* Discover locally stored books via books/<dir>/meta.json. */
wr_err_t wr_store_list_books(wr_client_t *client, wr_book_cb cb, void *ctx);

/* One-time idempotent migration from flat <account>/ layout to v2 layout:
 * preserves shelf.jsonl, migrates pos-*.wrp/.wrq -> progress/ and toc-*.jsonl -> books/,
 * Unknown files and unmatched progress are retained. The marker is committed
 * only after all mappings succeed. Restore the shelf and retry on failure. */
wr_err_t wr_store_migrate_v2(wr_client_t *client);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_STORE_H */
