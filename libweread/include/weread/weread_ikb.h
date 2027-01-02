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

typedef struct {
    int32_t         uid;
    wr_ikc_source_t source;
    wr_err_t        err;          /* WR_OK, or WR_ERR_ARCHIVE (corrupt), WR_ERR_STORAGE (I/O) */
    uint16_t        ikc_flags;
    uint32_t        slice_size;
    uint32_t        text_raw_size;
    uint16_t        image_count;
} wr_ikc_chapter_status_t;

typedef struct {
    uint32_t book_ikb_opens;
    uint32_t book_ikb_index_scans;
    uint32_t book_ikb_header_reads;
    uint32_t book_ikb_index_reads;
    uint32_t standalone_ikc_checks;
} wr_ikb_batch_stats_t;

typedef struct {
    wr_err_t book_ikb_err;        /* WR_OK if book.ikb absent or verified; WR_ERR_ARCHIVE / WR_ERR_STORAGE on failure */
    bool     book_ikb_present;    /* true if book.ikb (or io override) was present and probed in Step 2 */
    bool     book_ikb_verified;   /* true if book.ikb was probed and passed full header + index CRC verification */
    size_t   standalone_resolved; /* count of UIDs independently resolved in Step 1 (standalone <uid>[t].ikc) */
} wr_ikb_batch_report_t;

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

/* Single-pass batch chapter status query following the exact §2.2 priority above:
 * opens <vdir>/book.ikb at most once, scans its index at most once via ikb_scan_index()
 * without decoding chapter bodies or images, maps arbitrary catalog UID order in O(N log N),
 * and publishes out_status[0..count-1] only after full index CRC and invariant verification.
 * On book.ikb open/scan corruption or I/O error, closes the handle, discards provisional
 * results (leaving no entry marked ready/complete), and returns WR_ERR_ARCHIVE or WR_ERR_STORAGE. */
wr_err_t wr_ikb_resolve_chapters_batch(wr_client_t *client, const wr_book_t *book,
                                       const int32_t *uids, size_t count,
                                       wr_ikc_chapter_status_t *out_status,
                                       wr_ikb_batch_stats_t *out_stats);

/* Same as wr_ikb_resolve_chapters_batch(), with an optional ikb_io_t override for the
 * book.ikb stream (primarily for deterministic I/O fault injection and instrumentation). */
wr_err_t wr_ikb_resolve_chapters_batch_io(wr_client_t *client, const wr_book_t *book,
                                          const int32_t *uids, size_t count,
                                          const ikb_io_t *book_ikb_io_override,
                                          wr_ikc_chapter_status_t *out_status,
                                          wr_ikb_batch_stats_t *out_stats);

/* Extended single-pass batch query that distinguishes independently verified standalone
 * <uid>[t].ikc entries (Step 1) from book.ikb container failures (Step 2):
 *   - Opens and scans book.ikb at most once (never reopens corrupt book.ikb per UID).
 *   - When book.ikb succeeds (or is absent), behaves identically to _batch_io and sets
 *     out_report->book_ikb_err = WR_OK.
 *   - When book.ikb fails open/header/CRC/IO verification: closes the handle immediately,
 *     discards ALL tentative book.ikb slice matches (never publishing unverified slices),
 *     publishes independently verified Step-1 standalone .ikc results (ready, missing-image,
 *     or corrupt standalone) into out_status, marks all remaining non-standalone entries as
 *     source = WR_IKC_MISSING with err = out_report->book_ikb_err (WR_ERR_ARCHIVE or
 *     WR_ERR_STORAGE), sets out_report->book_ikb_verified = false, and returns WR_OK.
 *   - Returns a fatal error (WR_ERR_INVALID_ARG, WR_ERR_NOT_LOGGED_IN, WR_ERR_STORAGE for
 *     missing cache_dir, or WR_ERR_NOMEM) only when no batch output can be produced. */
wr_err_t wr_ikb_resolve_chapters_batch_ex(wr_client_t *client, const wr_book_t *book,
                                          const int32_t *uids, size_t count,
                                          const ikb_io_t *book_ikb_io_override,
                                          wr_ikc_chapter_status_t *out_status,
                                          wr_ikb_batch_stats_t *out_stats,
                                          wr_ikb_batch_report_t *out_report);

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

/* The ranges of weread_notes.h count the characters of the chapter as it came:
 * HTML with its tags, or plain text, without a BOM. Turns them into bytes of the
 * text of its .ikc, for which the .wrz has to be there as well. A place inside a
 * tag or an entity moves inwards; nothing between the two leaves from == to. */
typedef struct {
    int32_t  start, end;
    uint32_t from, to;
} wr_range_t;
wr_err_t wr_ikb_chapter_ranges(wr_client_t *client, const wr_book_t *book, int32_t uid,
                               wr_range_t *ranges, size_t count);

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
