#ifndef WEREAD_IKB_H
#define WEREAD_IKB_H

#include "weread.h"
#include "ikb/ikb_types.h"
#include "ikb/ikb_chapter.h"
#include "ikb/ikb_book.h"

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * InkBook (.ikc / .ikb) Integration for libweread (Gated by WR_WITH_IKB)
 *
 * Pure data & storage layer: depends ONLY on libweread + inkbook (libikb),
 * never on ibreader.
 * ========================================================================== */

typedef enum {
    WR_IKC_MISSING      = 0, /* Not cached locally (.ikc / book.ikb / book.epub / .wrc / .wrz absent) */
    WR_IKC_SRC_NONE     = WR_IKC_MISSING,
    WR_IKC_SRC_IKC      = 1, /* Ready immediately: standalone chapters/<bkt>/<uid>[t].ikc */
    WR_IKC_SRC_BOOK_IKB = 2, /* Ready immediately: non-missing slice in v<ver>/book.ikb */
    WR_IKC_SRC_IKB      = WR_IKC_SRC_BOOK_IKB,
    WR_IKC_PENDING_EPUB = 3, /* Local legacy v<ver>/book.epub contains uid; needs background migration */
    WR_IKC_PENDING_WRC  = 4, /* Local legacy <uid>[t].wrc exists; needs background migration */
    WR_IKC_PENDING_WRZ  = 5  /* Local raw <uid>[t].wrz exists; needs background unpack */
} wr_ikc_source_t;

typedef struct {
    wr_ikc_source_t source;
    char            path[620];
    uint64_t        base_offset;
    uint32_t        slice_size;
    uint32_t        chapter_uid;
    uint16_t        ikc_flags;
    uint32_t        text_raw_size;
    uint32_t        char_count_utf16;
    uint16_t        image_count;
} wr_ikc_resolved_t;

static inline bool wr_ikc_resolved_is_ready(const wr_ikc_resolved_t *r) {
    return r != NULL &&
           (r->source == WR_IKC_SRC_IKC || r->source == WR_IKC_SRC_BOOK_IKB);
}

typedef struct {
    FILE           *fp;
    uint64_t        file_size;
    wr_ikc_source_t source;
    ikc_reader_t    reader;
} wr_ikb_stdio_chapter_t;

typedef struct {
    uint32_t bak_rolled_back;
    uint32_t bak_cleaned;
    uint32_t tmp_published;
    uint32_t tmp_removed;
} wr_ikb_recover_stats_t;

/* v2 path builders for <uid>[t].ikc and <vdir>/book.ikb (no mkdir side effects) */
wr_err_t wr_ikc_chapter_path(wr_client_t *client, const wr_book_t *book, int32_t uid,
                             char *out, size_t cap);
wr_err_t wr_ikb_book_path(wr_client_t *client, const wr_book_t *book,
                          char *out, size_t cap);

/* Offline .wrz -> .ikc unpack (TEXT_VERBATIM, IKB_CODEC_RAW, JPEG/PNG passthrough).
 * Missing image blobs emit IKB_PIX_NONE + IKB_IMG_FLAG_SOURCE_MISSING.
 * Preserves .wrz (D1) and removes obsolete .wrc / .wrt / .wrt.bak on commit. */
wr_err_t wr_raw_chapter_unpack_to_ikc(wr_client_t *client, const wr_book_t *book, int32_t uid);

/* Offline migration from legacy <vdir>/book.epub -> <uid>[t].ikc.
 * Preserves book.epub (multi-chapter archive) and removes obsolete .wrc / .wrt / .wrt.bak. */
wr_err_t wr_offline_epub_to_ikc(wr_client_t *client, const wr_book_t *book, int32_t uid);

/* Offline migration from legacy <uid>[t].wrc -> <uid>[t].ikc.
 * Removes .wrc / .wrt / .wrt.bak after .ikc is durably committed. */
wr_err_t wr_offline_wrc_to_ikc(wr_client_t *client, const wr_book_t *book, int32_t uid);

/* Online missing-image repair: warms cache/img/ from local .wrz (or fetches .wrz
 * if absent) using chapter->tar and allowed CDN URLs, then re-unpacks .wrz -> .ikc. */
wr_err_t wr_ikc_repair_missing_images(wr_client_t *client, const wr_book_t *book,
                                      const wr_chapter_t *chapter);

/* Zero-transcode streaming merge of cached chapters into <vdir>/book.ikb
 * using toc.jsonl catalog order and missing-chapter placeholders. */
wr_err_t wr_book_merge_to_ikb(wr_client_t *client, const wr_book_t *book,
                              const ikb_cover_input_t *cover_override);

/* Export merged IKB1 to an arbitrary user path, enforcing Decision D3:
 * allowed ONLY for user-uploaded CB_* books or books with >= 1 cached chapter
 * and zero encrypted chapters; returns WR_ERR_CRYPTO otherwise. */
wr_err_t wr_book_export_ikb(wr_client_t *client, const wr_book_t *book,
                            const char *dst_path,
                            const ikb_cover_input_t *cover_override);

/* Non-blocking chapter lookup for synchronous UI / open_chapter paths (§2.2, §6.2):
 *   1. standalone <uid>[t].ikc       -> WR_OK, source = WR_IKC_SRC_IKC
 *   2. non-missing slice in book.ikb -> WR_OK, source = WR_IKC_SRC_BOOK_IKB
 *   3. uid in legacy v<ver>/book.epub-> WR_OK, source = WR_IKC_PENDING_EPUB
 *   4. local <uid>[t].wrc present    -> WR_OK, source = WR_IKC_PENDING_WRC
 *   5. local <uid>[t].wrz present    -> WR_OK, source = WR_IKC_PENDING_WRZ
 *   6. not cached locally            -> WR_OK, source = WR_IKC_MISSING
 * Returns WR_ERR_STORAGE on filesystem I/O failure and WR_ERR_ARCHIVE on corrupt
 * cached data so callers never loop re-downloading a damaged file. */
wr_err_t wr_ikb_resolve_chapter(wr_client_t *client, const wr_book_t *book,
                                int32_t uid, wr_ikc_resolved_t *out);

/* Offline background materializer: if resolve finds WR_IKC_PENDING_EPUB,
 * WR_IKC_PENDING_WRC, or WR_IKC_PENDING_WRZ, migrates/unpacks to .ikc and resolves. */
wr_err_t wr_ikb_materialize_chapter(wr_client_t *client, const wr_book_t *book,
                                    int32_t uid, wr_ikc_resolved_t *out);

/* Convenience stdio slice openers (*out must remain at a stable address until closed). */
wr_err_t wr_ikb_open_resolved_stdio(const wr_ikc_resolved_t *resolved,
                                    const ikb_limits_t *limits,
                                    wr_ikb_stdio_chapter_t *out);
wr_err_t wr_ikb_open_stdio_chapter(wr_client_t *client, const wr_book_t *book,
                                   int32_t uid, const ikb_limits_t *limits,
                                   wr_ikb_stdio_chapter_t *out);
void     wr_ikb_close_stdio_chapter(wr_ikb_stdio_chapter_t *ch);

/* TEXT_VERBATIM chapter UTF-8 byte offset <-> cloud external UTF-16 offset helpers. */
wr_err_t wr_ikc_view_utf8_to_utf16(const ikc_chapter_view_t *view,
                                   uint32_t utf8_offset, int32_t *out_units);
wr_err_t wr_ikc_view_utf16_to_utf8(const ikc_chapter_view_t *view,
                                   int32_t units, uint32_t *out_utf8_offset);
wr_err_t wr_ikb_chapter_utf8_to_utf16(wr_client_t *client, const wr_book_t *book,
                                      int32_t uid, uint32_t utf8_offset,
                                      int32_t *out_units);
wr_err_t wr_ikb_chapter_utf16_to_utf8(wr_client_t *client, const wr_book_t *book,
                                      int32_t uid, int32_t units,
                                      uint32_t *out_utf8_offset);

/* InkBook-scoped recursive startup crash recovery (design.md §6.3):
 * inspects ONLY *.ikc.{tmp,bak} and *.ikb.{tmp,bak}, leaving .wrp.bak,
 * .wrq.bak, .wrt.bak, *.jsonl.bak, and all other files untouched. */
wr_err_t wr_ikb_recover_atomic_files(const char *root_dir);
wr_err_t wr_ikb_recover_atomic_files_ex(const char *root_dir,
                                         wr_ikb_recover_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_IKB_H */
