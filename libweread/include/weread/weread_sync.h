#ifndef WEREAD_SYNC_H
#define WEREAD_SYNC_H

#include "weread.h"
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Crash-Safe Progress & Cloud Sync (WRP1/2/3 + WRQ1/2, pure C11, < 512 B stack)
 * ========================================================================== */

#define WR_WRP1_MAGIC 0x31505257u /* "WRP1" (16 B) */
#define WR_WRP2_MAGIC 0x32505257u /* "WRP2" (36 B) */
#define WR_WRP3_MAGIC 0x33505257u /* "WRP3" (44 B) */
#define WR_WRQ1_MAGIC 0x31515257u /* "WRQ1" (92 B, 23 LE uint32 words) */
#define WR_WRQ2_MAGIC 0x32515257u /* "WRQ2" (96 B, 24 LE uint32 words) */

#define WR_SYNC_MAX_TEXT_BYTES   (512u * 1024u)
#define WR_SYNC_MAX_CHAPTERS     16384u
#define WR_SYNC_MAX_READING_TIME 600

typedef struct {
    int32_t  uid;       /* chapter UID (>= 0 when valid; -1 when unset) */
    uint32_t offset;    /* local chapter UTF-8 byte anchor (< WR_SYNC_MAX_TEXT_BYTES) */
    uint32_t chapter;   /* 1-based chapter display summary (0 in legacy WRP1) */
    uint32_t chapters;  /* total chapters in book (0 in legacy WRP1) */
    uint32_t page;      /* 1-based page display summary (0 in legacy WRP1) */
    uint32_t pages;     /* total pages in chapter (0 in legacy WRP1) */
    uint32_t sequence;  /* monotonic local save counter (> 0 in WRP2/WRP3/WRQ1) */
    int64_t  updated;   /* Unix seconds when saved (0 for legacy WRP1/WRP2 or unsynced clock) */
} wr_position_t;

typedef enum {
    WR_SYNC_UNIT_NONE  = 0,
    WR_SYNC_UNIT_UTF16 = 1,
    WR_SYNC_UNIT_UTF8  = 2
} wr_sync_offset_unit_t;

/* Durable write-ahead sync record per account & book edition.
 * Freezes the last acknowledged cloud baseline while local changes are pending.
 * When a verified cloud position is adopted before the target chapter is unpacked
 * (local_pos == NULL), WRQ2 persists local_unresolved=true, cloud_target_pending=true,
 * and cloud_target_unit=WR_SYNC_UNIT_UTF16 so callers can convert and restore after
 * restart without ever storing an unconverted UTF-16 offset in local.offset or .wrp.
 * Resolved records continue to serialize as 92-byte WRQ1 for backward compatibility.
 * Never persists session tokens or book text. */
typedef struct {
    wr_position_t         local;
    int32_t               units;                /* WeRead external UTF-16 chapter_offset (>= 0; <= local.offset when resolved) */
    int32_t               chapter_idx;          /* 1-based chapter index (> 0) */
    int32_t               chapter_progress;     /* 0..100 */
    int32_t               book_progress;        /* -1..100 (-1 omits overall percent) */
    int32_t               reading_time;         /* 0..WR_SYNC_MAX_READING_TIME seconds */
    bool                  pending;
    bool                  blocked;
    bool                  known;
    wr_progress_t         base;
    bool                  local_unresolved;     /* true when local.* is unset (WRQ2 pending cloud adoption) */
    bool                  cloud_target_pending; /* true when base/units hold an unconverted cloud target */
    wr_sync_offset_unit_t cloud_target_unit;    /* unit of pending cloud target (WR_SYNC_UNIT_UTF16 when pending) */
} wr_sync_record_t;

typedef enum {
    WR_SYNC_RETRY      = 0,
    WR_SYNC_CONFLICT   = 1,
    WR_SYNC_CONFIRMED  = 2,
    WR_SYNC_UNVERIFIED = 3,
    WR_SYNC_STALE      = 4
} wr_sync_outcome_t;

typedef bool (*wr_sync_guard_cb)(void *ctx);

/* Structural invariant checks */
bool wr_position_is_valid(const wr_position_t *pos);
bool wr_sync_record_is_valid(const wr_sync_record_t *rec);

static inline bool wr_sync_record_has_local_position(const wr_sync_record_t *rec) {
    return rec != NULL && !rec->local_unresolved && wr_sync_record_is_valid(rec);
}

static inline bool wr_sync_record_has_pending_cloud_target(const wr_sync_record_t *rec) {
    return rec != NULL && rec->cloud_target_pending && wr_sync_record_is_valid(rec);
}

/* Exact little-endian wire serialization & parsing (IEEE CRC-32 + exact EOF check) */
wr_err_t wr_position_write_fp(FILE *fp, const wr_position_t *pos);
wr_err_t wr_position_read_fp(FILE *fp, wr_position_t *out);
wr_err_t wr_sync_write_fp(FILE *fp, const wr_sync_record_t *rec);
wr_err_t wr_sync_read_fp(FILE *fp, wr_sync_record_t *out);

/* Atomic file-level persistence in <account>/progress/<book_dir>-v<version>.{wrp,wrq}
 * with .bak fallback. wr_sync_load_position recovers a newer local anchor from .wrq
 * if power failed between committing .wrq and .wrp. */
wr_err_t wr_sync_load_position(wr_client_t *client, const char *book_id, int32_t version,
                               wr_position_t *out);
wr_err_t wr_sync_save_position(wr_client_t *client, const char *book_id, int32_t version,
                               const wr_position_t *pos);
wr_err_t wr_sync_load_record(wr_client_t *client, const char *book_id, int32_t version,
                             wr_sync_record_t *out);
wr_err_t wr_sync_save_record(wr_client_t *client, const char *book_id, int32_t version,
                             const wr_sync_record_t *rec, bool write_wrp);

/* Enqueue a local reading position update while preserving any frozen cloud baseline,
 * conflict flag, monotonic sequence, and accumulated reading_time from a prior .wrq
 * record (including non-pending baselines established via wr_sync_adopt_cloud or prior
 * confirmed syncs), committing .wrq first and then .wrp. Never clears blocked=true. */
wr_err_t wr_sync_queue_local(wr_client_t *client, const char *book_id, int32_t version,
                             const wr_sync_record_t *next, wr_sync_record_t *out_committed);

/* Adopt a server-verified cloud progress (from GET /book/getProgress, NEVER from an
 * unverified shelf hint) as the confirmed baseline in .wrq (known=true, pending=false,
 * blocked=false). Rejects absent or invalid cloud progress (present=false,
 * chapter_uid < 0, or chapter_offset < 0). Refuses to overwrite an existing unconfirmed
 * pending local update on disk (returns WR_ERR_ABORTED, leaving disk untouched).
 * When local_pos is provided and valid, writes WRQ1 + .wrp; when local_pos is NULL
 * (or uid == -1), persists an unconverted WRQ2 cloud target without writing .wrp. */
wr_err_t wr_sync_adopt_cloud(wr_client_t *client, const char *book_id, int32_t version,
                             const wr_position_t *local_pos,
                             const wr_progress_t *verified_cloud,
                             wr_sync_record_t *out_committed);

/* Explicit conflict resolution ("Use cloud"): allowed to clear existing pending/blocked
 * local state on disk and adopt observed_cloud as confirmed baseline (known=true,
 * pending=false, blocked=false). Rejects absent or invalid observed_cloud.
 * Writes WRQ1 + .wrp when cloud_local_pos is provided and converted; when
 * cloud_local_pos is NULL (chapter not unpacked yet), writes WRQ2 without touching .wrp. */
wr_err_t wr_sync_resolve_use_cloud(wr_client_t *client, const char *book_id, int32_t version,
                                   const wr_position_t *cloud_local_pos,
                                   const wr_progress_t *observed_cloud,
                                   wr_sync_record_t *out_committed);

/* Explicit conflict resolution ("Keep local"): preserves the existing local position,
 * units, and reading_time in .wrq, updates the confirmed baseline to *observed_cloud
 * (known=true), and authorizes the next wr_sync_once to push (pending=true, blocked=false). */
wr_err_t wr_sync_resolve_keep_local(wr_client_t *client, const char *book_id, int32_t version,
                                    const wr_progress_t *observed_cloud,
                                    wr_sync_record_t *out_committed);

/* Plain UTF-8 byte offset <-> UTF-16 code unit offset helpers (never split scalars) */
bool wr_utf8_to_utf16_offset(const char *text, size_t text_len,
                             uint32_t utf8_bytes, int32_t *out_units);
bool wr_utf16_to_utf8_offset(const char *text, size_t text_len,
                             int32_t units, uint32_t *out_utf8_bytes);

/* Timestamp normalization, shelf hint extraction, and conflict/reconciliation state machine */
int64_t wr_sync_normalize_ts_sec(int64_t ts);
bool    wr_sync_shelf_cloud_hint(const wr_book_t *book, wr_progress_t *out);
bool    wr_sync_cloud_is_newer(const wr_progress_t *cloud, const wr_position_t *local,
                               int32_t local_units);
bool    wr_sync_same_anchor(const wr_position_t *a, const wr_position_t *b);
bool    wr_sync_same_progress(const wr_progress_t *a, const wr_progress_t *b);
bool    wr_sync_at_target(const wr_sync_record_t *rec, const wr_progress_t *cloud);
bool    wr_sync_reconcile(wr_sync_record_t *disk, const wr_sync_record_t *sent,
                          wr_sync_outcome_t outcome, const wr_progress_t *observed);
wr_sync_outcome_t wr_sync_once(wr_client_t *client, const wr_book_t *book,
                               const wr_sync_record_t *rec,
                               const char *timezone, const char *summary,
                               wr_sync_guard_cb guard, void *guard_ctx,
                               wr_progress_t *out_observed, wr_err_t *out_err);

#ifdef __cplusplus
}
#endif

#endif /* WEREAD_SYNC_H */
