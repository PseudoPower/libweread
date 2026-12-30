#define _POSIX_C_SOURCE 200809L
#include "wr_internal.h"
#include "weread/weread_sync.h"

#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

/* ============================================================================
 * Little-Endian Fixed-Width Wire Encoding / Decoding (Zero Struct Padding)
 * ========================================================================== */

static uint32_t sync_rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void sync_wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool sync_at_eof(FILE *fp) {
    return fgetc(fp) == EOF && !ferror(fp);
}

/* ============================================================================
 * Structural Validation (Matches eink-firmware ValidSummary / ValidSync)
 * ========================================================================== */

static bool valid_summary(const wr_position_t *p) {
    return p != NULL &&
           p->chapter > 0u && p->chapter <= p->chapters &&
           p->chapters <= WR_SYNC_MAX_CHAPTERS &&
           p->page > 0u && p->page <= p->pages &&
           p->pages <= WR_SYNC_MAX_TEXT_BYTES &&
           p->sequence > 0u;
}

static bool summary_all_zero(const wr_position_t *p) {
    return p->sequence == 0u &&
           p->chapter == 0u &&
           p->chapters == 0u &&
           p->page == 0u &&
           p->pages == 0u &&
           p->updated == 0;
}

bool wr_position_is_valid(const wr_position_t *pos) {
    if (!pos) return false;
    if (pos->uid < 0 || pos->offset >= WR_SYNC_MAX_TEXT_BYTES || pos->updated < 0) {
        return false;
    }
    if (summary_all_zero(pos)) {
        return true; /* WRP1 */
    }
    return valid_summary(pos); /* WRP2 / WRP3 */
}

bool wr_sync_record_is_valid(const wr_sync_record_t *rec) {
    if (!rec) return false;
    const wr_position_t *p = &rec->local;
    const wr_progress_t *b = &rec->base;

    if (rec->chapter_idx <= 0 ||
        rec->chapter_progress < 0 || rec->chapter_progress > 100 ||
        rec->book_progress < -1 || rec->book_progress > 100 ||
        rec->reading_time < 0 || rec->reading_time > WR_SYNC_MAX_READING_TIME ||
        (rec->blocked && !rec->pending) ||
        b->chapter_uid < -1 ||
        b->chapter_offset < 0 ||
        b->percent < 0 || b->percent > 100 ||
        b->updated < 0) {
        return false;
    }

    if (rec->local_unresolved) {
        if (rec->pending || rec->blocked || !rec->known || !rec->cloud_target_pending ||
            !b->present || rec->cloud_target_unit != WR_SYNC_UNIT_UTF16 ||
            b->chapter_uid < 0 || (uint32_t)b->chapter_offset >= WR_SYNC_MAX_TEXT_BYTES) {
            return false;
        }
        return p->uid == -1 &&
               p->offset == 0u &&
               p->chapter == 0u &&
               p->chapters == 0u &&
               p->page == 0u &&
               p->pages == 0u &&
               p->updated == 0 &&
               rec->units == b->chapter_offset;
    }

    if (rec->cloud_target_pending) {
        if (rec->pending || rec->blocked || !rec->known || !b->present ||
            rec->cloud_target_unit != WR_SYNC_UNIT_UTF16 ||
            b->chapter_uid < 0 || (uint32_t)b->chapter_offset >= WR_SYNC_MAX_TEXT_BYTES) {
            return false;
        }
    } else if (rec->cloud_target_unit != WR_SYNC_UNIT_NONE) {
        return false;
    }

    return valid_summary(p) &&
           p->uid >= 0 &&
           p->offset < WR_SYNC_MAX_TEXT_BYTES &&
           p->updated >= 0 &&
           rec->units >= 0 &&
           (uint32_t)rec->units <= p->offset;
}

/* ============================================================================
 * WRP1 (16 B) / WRP2 (36 B) / WRP3 (44 B) & WRQ1 (92 B) Wire Serialization
 * ========================================================================== */

wr_err_t wr_position_write_fp(FILE *fp, const wr_position_t *pos) {
    if (!fp || !wr_position_is_valid(pos)) return WR_ERR_INVALID_ARG;

    uint8_t buf[44];
    size_t body_bytes = 0u;

    if (summary_all_zero(pos)) {
        sync_wr_u32_le(buf + 0u, WR_WRP1_MAGIC);
        sync_wr_u32_le(buf + 4u, (uint32_t)pos->uid);
        sync_wr_u32_le(buf + 8u, pos->offset);
        body_bytes = 12u;
    } else if (pos->updated == 0) {
        sync_wr_u32_le(buf + 0u,  WR_WRP2_MAGIC);
        sync_wr_u32_le(buf + 4u,  (uint32_t)pos->uid);
        sync_wr_u32_le(buf + 8u,  pos->offset);
        sync_wr_u32_le(buf + 12u, pos->chapter);
        sync_wr_u32_le(buf + 16u, pos->chapters);
        sync_wr_u32_le(buf + 20u, pos->page);
        sync_wr_u32_le(buf + 24u, pos->pages);
        sync_wr_u32_le(buf + 28u, pos->sequence);
        body_bytes = 32u;
    } else {
        uint64_t ts = (uint64_t)pos->updated;
        sync_wr_u32_le(buf + 0u,  WR_WRP3_MAGIC);
        sync_wr_u32_le(buf + 4u,  (uint32_t)pos->uid);
        sync_wr_u32_le(buf + 8u,  pos->offset);
        sync_wr_u32_le(buf + 12u, pos->chapter);
        sync_wr_u32_le(buf + 16u, pos->chapters);
        sync_wr_u32_le(buf + 20u, pos->page);
        sync_wr_u32_le(buf + 24u, pos->pages);
        sync_wr_u32_le(buf + 28u, pos->sequence);
        sync_wr_u32_le(buf + 32u, (uint32_t)(ts & 0xFFFFFFFFu));
        sync_wr_u32_le(buf + 36u, (uint32_t)(ts >> 32));
        body_bytes = 40u;
    }

    uint32_t crc = wr_crc32(0u, buf, body_bytes);
    sync_wr_u32_le(buf + body_bytes, crc);
    size_t total = body_bytes + 4u;
    return (fwrite(buf, 1u, total, fp) == total && !ferror(fp)) ? WR_OK : WR_ERR_STORAGE;
}

wr_err_t wr_position_read_fp(FILE *fp, wr_position_t *out) {
    if (!fp || !out) return WR_ERR_INVALID_ARG;

    uint8_t buf[44];
    if (fread(buf, 1u, 12u, fp) != 12u) {
        return ferror(fp) ? WR_ERR_STORAGE : WR_ERR_ARCHIVE;
    }

    uint32_t magic  = sync_rd_u32_le(buf + 0u);
    uint32_t uid_u  = sync_rd_u32_le(buf + 4u);
    uint32_t offset = sync_rd_u32_le(buf + 8u);
    if (uid_u > (uint32_t)INT32_MAX || offset >= WR_SYNC_MAX_TEXT_BYTES) {
        return WR_ERR_ARCHIVE;
    }

    size_t total_words = 0u;
    if (magic == WR_WRP1_MAGIC)      total_words = 4u;
    else if (magic == WR_WRP2_MAGIC) total_words = 9u;
    else if (magic == WR_WRP3_MAGIC) total_words = 11u;
    else                             return WR_ERR_ARCHIVE;

    size_t rem_bytes = (total_words - 3u) * 4u;
    if (fread(buf + 12u, 1u, rem_bytes, fp) != rem_bytes) {
        return ferror(fp) ? WR_ERR_STORAGE : WR_ERR_ARCHIVE;
    }
    if (!sync_at_eof(fp)) {
        return ferror(fp) ? WR_ERR_STORAGE : WR_ERR_ARCHIVE;
    }

    size_t body_bytes = (total_words - 1u) * 4u;
    uint32_t expected_crc = sync_rd_u32_le(buf + body_bytes);
    if (wr_crc32(0u, buf, body_bytes) != expected_crc) {
        return WR_ERR_ARCHIVE;
    }

    wr_position_t p;
    memset(&p, 0, sizeof(p));
    p.uid    = (int32_t)uid_u;
    p.offset = offset;

    if (magic == WR_WRP2_MAGIC || magic == WR_WRP3_MAGIC) {
        p.chapter  = sync_rd_u32_le(buf + 12u);
        p.chapters = sync_rd_u32_le(buf + 16u);
        p.page     = sync_rd_u32_le(buf + 20u);
        p.pages    = sync_rd_u32_le(buf + 24u);
        p.sequence = sync_rd_u32_le(buf + 28u);
        if (magic == WR_WRP3_MAGIC) {
            uint64_t ts_lo = (uint64_t)sync_rd_u32_le(buf + 32u);
            uint64_t ts_hi = (uint64_t)sync_rd_u32_le(buf + 36u);
            uint64_t ts_u  = ts_lo | (ts_hi << 32);
            if (ts_u > (uint64_t)INT64_MAX) return WR_ERR_ARCHIVE;
            p.updated = (int64_t)ts_u;
        }
        if (!valid_summary(&p)) return WR_ERR_ARCHIVE;
    }

    *out = p;
    return WR_OK;
}

wr_err_t wr_sync_write_fp(FILE *fp, const wr_sync_record_t *rec) {
    if (!fp || !wr_sync_record_is_valid(rec)) return WR_ERR_INVALID_ARG;

    const wr_position_t *p = &rec->local;
    const wr_progress_t *b = &rec->base;
    bool use_wrq2 = rec->local_unresolved || rec->cloud_target_pending;
    uint32_t flags = (rec->pending              ?  1u : 0u) |
                     (rec->blocked              ?  2u : 0u) |
                     (rec->known                ?  4u : 0u) |
                     (b->present                ?  8u : 0u) |
                     (rec->local_unresolved     ? 16u : 0u) |
                     (rec->cloud_target_pending ? 32u : 0u);
    uint64_t p_ts = (uint64_t)p->updated;
    uint64_t b_ts = (uint64_t)b->updated;

    uint8_t buf[96];
    sync_wr_u32_le(buf +  0u, use_wrq2 ? WR_WRQ2_MAGIC : WR_WRQ1_MAGIC);
    sync_wr_u32_le(buf +  4u, (uint32_t)p->uid);
    sync_wr_u32_le(buf +  8u, p->offset);
    sync_wr_u32_le(buf + 12u, p->chapter);
    sync_wr_u32_le(buf + 16u, p->chapters);
    sync_wr_u32_le(buf + 20u, p->page);
    sync_wr_u32_le(buf + 24u, p->pages);
    sync_wr_u32_le(buf + 28u, p->sequence);
    sync_wr_u32_le(buf + 32u, (uint32_t)(p_ts & 0xFFFFFFFFu));
    sync_wr_u32_le(buf + 36u, (uint32_t)(p_ts >> 32));
    sync_wr_u32_le(buf + 40u, flags);
    sync_wr_u32_le(buf + 44u, (uint32_t)rec->units);
    sync_wr_u32_le(buf + 48u, (uint32_t)rec->chapter_idx);
    sync_wr_u32_le(buf + 52u, (uint32_t)rec->chapter_progress);
    sync_wr_u32_le(buf + 56u, (uint32_t)rec->book_progress);
    sync_wr_u32_le(buf + 60u, (uint32_t)rec->reading_time);
    sync_wr_u32_le(buf + 64u, (uint32_t)b->chapter_uid);
    sync_wr_u32_le(buf + 68u, (uint32_t)b->chapter_idx);
    sync_wr_u32_le(buf + 72u, (uint32_t)b->chapter_offset);
    sync_wr_u32_le(buf + 76u, (uint32_t)b->percent);
    sync_wr_u32_le(buf + 80u, (uint32_t)(b_ts & 0xFFFFFFFFu));
    sync_wr_u32_le(buf + 84u, (uint32_t)(b_ts >> 32));

    size_t total = 92u;
    if (use_wrq2) {
        sync_wr_u32_le(buf + 88u, (uint32_t)rec->cloud_target_unit);
        sync_wr_u32_le(buf + 92u, wr_crc32(0u, buf, 92u));
        total = 96u;
    } else {
        sync_wr_u32_le(buf + 88u, wr_crc32(0u, buf, 88u));
    }

    return (fwrite(buf, 1u, total, fp) == total && !ferror(fp))
               ? WR_OK
               : WR_ERR_STORAGE;
}

wr_err_t wr_sync_read_fp(FILE *fp, wr_sync_record_t *out) {
    if (!fp || !out) return WR_ERR_INVALID_ARG;

    uint8_t buf[96];
    if (fread(buf, 1u, 92u, fp) != 92u) {
        return ferror(fp) ? WR_ERR_STORAGE : WR_ERR_ARCHIVE;
    }

    uint32_t magic = sync_rd_u32_le(buf + 0u);
    uint32_t flags = sync_rd_u32_le(buf + 40u);
    wr_sync_offset_unit_t unit = WR_SYNC_UNIT_NONE;

    if (magic == WR_WRQ1_MAGIC) {
        if (!sync_at_eof(fp)) {
            return ferror(fp) ? WR_ERR_STORAGE : WR_ERR_ARCHIVE;
        }
        uint32_t crc = sync_rd_u32_le(buf + 88u);
        if (flags > 15u || wr_crc32(0u, buf, 88u) != crc) {
            return WR_ERR_ARCHIVE;
        }
    } else if (magic == WR_WRQ2_MAGIC) {
        if (fread(buf + 92u, 1u, 4u, fp) != 4u) {
            return ferror(fp) ? WR_ERR_STORAGE : WR_ERR_ARCHIVE;
        }
        if (!sync_at_eof(fp)) {
            return ferror(fp) ? WR_ERR_STORAGE : WR_ERR_ARCHIVE;
        }
        uint32_t crc = sync_rd_u32_le(buf + 92u);
        if (flags > 63u || wr_crc32(0u, buf, 92u) != crc) {
            return WR_ERR_ARCHIVE;
        }
        uint32_t unit_u = sync_rd_u32_le(buf + 88u);
        if (unit_u > (uint32_t)WR_SYNC_UNIT_UTF8) {
            return WR_ERR_ARCHIVE;
        }
        unit = (wr_sync_offset_unit_t)unit_u;
    } else {
        return WR_ERR_ARCHIVE;
    }

    uint64_t p_ts_u = (uint64_t)sync_rd_u32_le(buf + 32u) |
                      ((uint64_t)sync_rd_u32_le(buf + 36u) << 32);
    uint64_t b_ts_u = (uint64_t)sync_rd_u32_le(buf + 80u) |
                      ((uint64_t)sync_rd_u32_le(buf + 84u) << 32);
    if (p_ts_u > (uint64_t)INT64_MAX || b_ts_u > (uint64_t)INT64_MAX) {
        return WR_ERR_ARCHIVE;
    }

    wr_sync_record_t r;
    memset(&r, 0, sizeof(r));
    r.local.uid      = (int32_t)sync_rd_u32_le(buf +  4u);
    r.local.offset   = sync_rd_u32_le(buf +  8u);
    r.local.chapter  = sync_rd_u32_le(buf + 12u);
    r.local.chapters = sync_rd_u32_le(buf + 16u);
    r.local.page     = sync_rd_u32_le(buf + 20u);
    r.local.pages    = sync_rd_u32_le(buf + 24u);
    r.local.sequence = sync_rd_u32_le(buf + 28u);
    r.local.updated  = (int64_t)p_ts_u;

    r.pending = (flags & 1u) != 0u;
    r.blocked = (flags & 2u) != 0u;
    r.known   = (flags & 4u) != 0u;

    r.units            = (int32_t)sync_rd_u32_le(buf + 44u);
    r.chapter_idx      = (int32_t)sync_rd_u32_le(buf + 48u);
    r.chapter_progress = (int32_t)sync_rd_u32_le(buf + 52u);
    r.book_progress    = (int32_t)sync_rd_u32_le(buf + 56u);
    r.reading_time     = (int32_t)sync_rd_u32_le(buf + 60u);

    r.base.present        = (flags & 8u) != 0u;
    r.base.chapter_uid    = (int32_t)sync_rd_u32_le(buf + 64u);
    r.base.chapter_idx    = (int32_t)sync_rd_u32_le(buf + 68u);
    r.base.chapter_offset = (int32_t)sync_rd_u32_le(buf + 72u);
    r.base.percent        = (int32_t)sync_rd_u32_le(buf + 76u);
    r.base.updated        = (int64_t)b_ts_u;

    if (magic == WR_WRQ2_MAGIC) {
        r.local_unresolved     = (flags & 16u) != 0u;
        r.cloud_target_pending = (flags & 32u) != 0u;
        r.cloud_target_unit    = unit;
    } else {
        r.local_unresolved     = false;
        r.cloud_target_pending = false;
        r.cloud_target_unit    = WR_SYNC_UNIT_NONE;
    }

    if (!wr_sync_record_is_valid(&r)) {
        return WR_ERR_ARCHIVE;
    }
    *out = r;
    return WR_OK;
}

/* ============================================================================
 * File-Level Atomic Persistence (Heap Path Buffers -> < 256 B Stack)
 * ========================================================================== */

typedef struct {
    char primary[WR_PATH_CAP];
    char aux[WR_PATH_CAP + 8];
    char bak[WR_PATH_CAP + 8];
} sync_paths_t;

static bool sync_commit_tmp_with_bak(const char *tmp, const char *dst, const char *bak) {
    struct stat st;
    bool had_dst = (stat(dst, &st) == 0);
    if (had_dst) {
        (void)remove(bak);
        if (rename(dst, bak) != 0) {
            (void)remove(tmp);
            return false;
        }
    }
    if (rename(tmp, dst) == 0) {
        return true;
    }
    if (errno == EEXIST && remove(dst) == 0 && rename(tmp, dst) == 0) {
        return true;
    }
    if (had_dst) {
        (void)rename(bak, dst);
    }
    (void)remove(tmp);
    return false;
}

static wr_err_t sync_write_atomic(wr_client_t *client, const char *book_id, int32_t version,
                                  const char *ext, bool is_record, const void *payload) {
    sync_paths_t *sp = wr_alloc(&client->hal, sizeof(*sp));
    if (!sp) return WR_ERR_NOMEM;

    wr_err_t rc = wr_store_progress_path(client, book_id, version, ext,
                                         sp->primary, sizeof(sp->primary));
    if (rc == WR_OK && !wr_ensure_parent_dir(sp->primary)) {
        rc = WR_ERR_STORAGE;
    }
    if (rc == WR_OK) {
        int n1 = snprintf(sp->aux, sizeof(sp->aux), "%s.tmp", sp->primary);
        int n2 = snprintf(sp->bak, sizeof(sp->bak), "%s.bak", sp->primary);
        if (n1 <= 0 || (size_t)n1 >= sizeof(sp->aux) ||
            n2 <= 0 || (size_t)n2 >= sizeof(sp->bak)) {
            rc = WR_ERR_INVALID_ARG;
        }
    }
    if (rc == WR_OK) {
        FILE *fp = fopen(sp->aux, "wb");
        if (!fp) {
            rc = WR_ERR_STORAGE;
        } else {
            rc = is_record
                     ? wr_sync_write_fp(fp, (const wr_sync_record_t *)payload)
                     : wr_position_write_fp(fp, (const wr_position_t *)payload);
            if (rc == WR_OK && (fflush(fp) != 0 || fsync(fileno(fp)) != 0)) {
                rc = WR_ERR_STORAGE;
            }
            if (fclose(fp) != 0 && rc == WR_OK) {
                rc = WR_ERR_STORAGE;
            }
            if (rc == WR_OK) {
                if (!sync_commit_tmp_with_bak(sp->aux, sp->primary, sp->bak)) {
                    rc = WR_ERR_STORAGE;
                }
            } else {
                (void)remove(sp->aux);
            }
        }
    }

    wr_free(&client->hal, sp);
    return rc;
}

static wr_err_t sync_read_with_bak(wr_client_t *client, const char *book_id, int32_t version,
                                   const char *ext, bool is_record, void *out_payload) {
    sync_paths_t *sp = wr_alloc(&client->hal, sizeof(*sp));
    if (!sp) return WR_ERR_NOMEM;

    wr_err_t rc = wr_store_progress_path(client, book_id, version, ext,
                                         sp->primary, sizeof(sp->primary));
    if (rc != WR_OK) {
        wr_free(&client->hal, sp);
        return rc;
    }
    snprintf(sp->bak, sizeof(sp->bak), "%s.bak", sp->primary);

    const char *candidates[2] = { sp->primary, sp->bak };
    wr_err_t last = WR_ERR_STORAGE;
    for (int i = 0; i < 2; ++i) {
        FILE *fp = fopen(candidates[i], "rb");
        if (!fp) {
            continue;
        }
        wr_err_t cur = is_record
                           ? wr_sync_read_fp(fp, (wr_sync_record_t *)out_payload)
                           : wr_position_read_fp(fp, (wr_position_t *)out_payload);
        fclose(fp);
        if (cur == WR_OK) {
            last = WR_OK;
            break;
        }
        last = cur;
    }

    wr_free(&client->hal, sp);
    return last;
}

wr_err_t wr_sync_load_record(wr_client_t *client, const char *book_id, int32_t version,
                             wr_sync_record_t *out) {
    if (!client || !book_id || !book_id[0] || !out) return WR_ERR_INVALID_ARG;
    return sync_read_with_bak(client, book_id, version, "wrq", true, out);
}

wr_err_t wr_sync_save_position(wr_client_t *client, const char *book_id, int32_t version,
                               const wr_position_t *pos) {
    if (!client || !book_id || !book_id[0] || !wr_position_is_valid(pos)) {
        return WR_ERR_INVALID_ARG;
    }
    return sync_write_atomic(client, book_id, version, "wrp", false, pos);
}

wr_err_t wr_sync_load_position(wr_client_t *client, const char *book_id, int32_t version,
                               wr_position_t *out) {
    if (!client || !book_id || !book_id[0] || !out) return WR_ERR_INVALID_ARG;

    wr_position_t pos;
    memset(&pos, 0, sizeof(pos));
    wr_err_t rc_p = sync_read_with_bak(client, book_id, version, "wrp", false, &pos);
    if (rc_p == WR_ERR_INVALID_ARG || rc_p == WR_ERR_NOT_LOGGED_IN || rc_p == WR_ERR_NOMEM) {
        return rc_p;
    }

    wr_sync_record_t *rec = wr_alloc(&client->hal, sizeof(*rec));
    if (!rec) return WR_ERR_NOMEM;
    wr_err_t rc_q = sync_read_with_bak(client, book_id, version, "wrq", true, rec);

    if (rc_q == WR_OK && !rec->local_unresolved) {
        if (rc_p != WR_OK || rec->local.sequence > pos.sequence) {
            pos  = rec->local;
            rc_p = WR_OK;
        }
    } else if (rc_p != WR_OK && rc_q == WR_ERR_ARCHIVE) {
        rc_p = WR_ERR_ARCHIVE;
    }

    wr_free(&client->hal, rec);
    if (rc_p == WR_OK) {
        *out = pos;
    }
    return rc_p;
}

wr_err_t wr_sync_save_record(wr_client_t *client, const char *book_id, int32_t version,
                             const wr_sync_record_t *rec, bool write_wrp) {
    if (!client || !book_id || !book_id[0] || !wr_sync_record_is_valid(rec)) {
        return WR_ERR_INVALID_ARG;
    }
    if (write_wrp && rec->local_unresolved) {
        return WR_ERR_INVALID_ARG;
    }
    wr_err_t rc = sync_write_atomic(client, book_id, version, "wrq", true, rec);
    if (rc != WR_OK) return rc;
    if (write_wrp) {
        rc = sync_write_atomic(client, book_id, version, "wrp", false, &rec->local);
    }
    return rc;
}

static bool sync_cloud_is_adoptable(const wr_progress_t *p) {
    return p != NULL &&
           p->present &&
           p->chapter_uid >= 0 &&
           p->chapter_idx >= 0 &&
           p->chapter_offset >= 0 &&
           (uint32_t)p->chapter_offset < WR_SYNC_MAX_TEXT_BYTES &&
           p->percent >= 0 && p->percent <= 100 &&
           p->updated >= 0;
}

static bool sync_observed_cloud_is_valid(const wr_progress_t *p) {
    if (!p) return false;
    if (p->present) {
        return sync_cloud_is_adoptable(p);
    }
    return p->chapter_uid >= -1 &&
           p->chapter_idx >= 0 &&
           p->chapter_offset >= 0 &&
           (uint32_t)p->chapter_offset < WR_SYNC_MAX_TEXT_BYTES &&
           p->percent >= 0 && p->percent <= 100 &&
           p->updated >= 0;
}

static bool pos_has_valid_summary_fields(const wr_position_t *p) {
    return p != NULL &&
           p->chapter > 0u && p->chapter <= p->chapters &&
           p->chapters <= WR_SYNC_MAX_CHAPTERS &&
           p->page > 0u && p->page <= p->pages &&
           p->pages <= WR_SYNC_MAX_TEXT_BYTES;
}

wr_err_t wr_sync_queue_local(wr_client_t *client, const char *book_id, int32_t version,
                             const wr_sync_record_t *next, wr_sync_record_t *out_committed) {
    if (!client || !book_id || !book_id[0] || !next) return WR_ERR_INVALID_ARG;

    typedef struct {
        wr_sync_record_t prev;
        wr_sync_record_t merged;
        wr_position_t    prev_pos;
    } queue_scratch_t;

    queue_scratch_t *q = wr_alloc(&client->hal, sizeof(*q));
    if (!q) return WR_ERR_NOMEM;
    memset(q, 0, sizeof(*q));
    q->merged = *next;
    q->merged.pending              = true;
    q->merged.local_unresolved     = false;
    q->merged.cloud_target_pending = false;
    q->merged.cloud_target_unit    = WR_SYNC_UNIT_NONE;

    uint32_t max_prev_seq = 0u;
    if (wr_sync_load_position(client, book_id, version, &q->prev_pos) == WR_OK) {
        max_prev_seq = q->prev_pos.sequence;
    }

    bool had_wrq = (wr_sync_load_record(client, book_id, version, &q->prev) == WR_OK);
    if (had_wrq) {
        if (q->prev.local.sequence > max_prev_seq) {
            max_prev_seq = q->prev.local.sequence;
        }
        /* Preserve any frozen or confirmed cloud baseline from disk (pending OR non-pending). */
        if (q->prev.pending || q->prev.known || !q->merged.known) {
            q->merged.base  = q->prev.base;
            q->merged.known = q->prev.known;
        }
        if (q->prev.pending) {
            q->merged.pending = true;
            q->merged.blocked = q->prev.blocked;
            if (q->merged.reading_time < 0) {
                wr_free(&client->hal, q);
                return WR_ERR_INVALID_ARG;
            }
            int64_t sum_rt = (int64_t)q->prev.reading_time + (int64_t)q->merged.reading_time;
            if (sum_rt > WR_SYNC_MAX_READING_TIME) sum_rt = WR_SYNC_MAX_READING_TIME;
            q->merged.reading_time = (int32_t)sum_rt;
        } else if (q->prev.blocked) {
            q->merged.pending = true;
            q->merged.blocked = true;
        }
    }

    if (q->merged.local.sequence <= max_prev_seq) {
        if (max_prev_seq == UINT32_MAX) {
            wr_free(&client->hal, q);
            return WR_ERR_INVALID_ARG;
        }
        q->merged.local.sequence = max_prev_seq + 1u;
    }

    if (!wr_sync_record_is_valid(&q->merged)) {
        wr_free(&client->hal, q);
        return WR_ERR_INVALID_ARG;
    }

    wr_err_t rc = wr_sync_save_record(client, book_id, version, &q->merged, true);
    if (rc == WR_OK && out_committed) {
        *out_committed = q->merged;
    }
    wr_free(&client->hal, q);
    return rc;
}

static wr_err_t sync_commit_cloud_adoption(wr_client_t *client, const char *book_id,
                                           int32_t version,
                                           const wr_position_t *local_pos,
                                           const wr_progress_t *verified_cloud,
                                           bool allow_overwrite_pending,
                                           wr_sync_record_t *out_committed) {
    if (!client || !book_id || !book_id[0] || !sync_cloud_is_adoptable(verified_cloud)) {
        return WR_ERR_INVALID_ARG;
    }

    typedef struct {
        wr_sync_record_t prev_rec;
        wr_sync_record_t rec;
        wr_position_t    prev_pos;
    } adopt_scratch_t;

    adopt_scratch_t *s = wr_alloc(&client->hal, sizeof(*s));
    if (!s) return WR_ERR_NOMEM;
    memset(s, 0, sizeof(*s));

    bool had_prev_rec = false;
    wr_err_t prev_rec_rc = wr_sync_load_record(client, book_id, version, &s->prev_rec);
    if (prev_rec_rc == WR_OK) {
        had_prev_rec = true;
        if (!allow_overwrite_pending && s->prev_rec.pending) {
            wr_free(&client->hal, s);
            return WR_ERR_ABORTED;
        }
    } else if (prev_rec_rc == WR_ERR_NOT_LOGGED_IN || prev_rec_rc == WR_ERR_NOMEM ||
               prev_rec_rc == WR_ERR_INVALID_ARG) {
        wr_free(&client->hal, s);
        return prev_rec_rc;
    }

    uint32_t max_prev_seq = 0u;
    if (wr_sync_load_position(client, book_id, version, &s->prev_pos) == WR_OK) {
        max_prev_seq = s->prev_pos.sequence;
    }
    if (had_prev_rec && s->prev_rec.local.sequence > max_prev_seq) {
        max_prev_seq = s->prev_rec.local.sequence;
    }

    bool write_wrp = false;

    if (local_pos != NULL && local_pos->uid != -1) {
        if (local_pos->uid != verified_cloud->chapter_uid ||
            local_pos->offset >= WR_SYNC_MAX_TEXT_BYTES ||
            local_pos->offset < (uint32_t)verified_cloud->chapter_offset ||
            local_pos->updated < 0) {
            wr_free(&client->hal, s);
            return WR_ERR_INVALID_ARG;
        }
        uint32_t fallback_ch = (verified_cloud->chapter_idx > 0 &&
                                (uint32_t)verified_cloud->chapter_idx <= WR_SYNC_MAX_CHAPTERS)
                                   ? (uint32_t)verified_cloud->chapter_idx
                                   : 1u;
        if (pos_has_valid_summary_fields(local_pos)) {
            s->rec.local = *local_pos;
        } else if (summary_all_zero(local_pos)) {
            s->rec.local.uid      = local_pos->uid;
            s->rec.local.offset   = local_pos->offset;
            s->rec.local.chapter  = fallback_ch;
            s->rec.local.chapters = fallback_ch;
            s->rec.local.page     = 1u;
            s->rec.local.pages    = 1u;
            s->rec.local.updated  = wr_sync_normalize_ts_sec(verified_cloud->updated);
        } else {
            wr_free(&client->hal, s);
            return WR_ERR_INVALID_ARG;
        }
        if (s->rec.local.sequence <= max_prev_seq) {
            if (max_prev_seq == UINT32_MAX) {
                wr_free(&client->hal, s);
                return WR_ERR_INVALID_ARG;
            }
            s->rec.local.sequence = max_prev_seq + 1u;
        }
        s->rec.chapter_idx          = (verified_cloud->chapter_idx > 0)
                                          ? verified_cloud->chapter_idx
                                          : (int32_t)s->rec.local.chapter;
        s->rec.local_unresolved     = false;
        s->rec.cloud_target_pending = false;
        s->rec.cloud_target_unit    = WR_SYNC_UNIT_NONE;
        write_wrp                   = true;
    } else {
        /* Chapter not unpacked yet: persist unconverted UTF-16 cloud target as WRQ2.
         * Never write .wrp and never store an unconverted UTF-16 offset in local.offset. */
        s->rec.local.uid            = -1;
        s->rec.local.offset         = 0u;
        s->rec.local.chapter        = 0u;
        s->rec.local.chapters       = 0u;
        s->rec.local.page           = 0u;
        s->rec.local.pages          = 0u;
        s->rec.local.sequence       = max_prev_seq;
        s->rec.local.updated        = 0;
        s->rec.chapter_idx          = (verified_cloud->chapter_idx > 0)
                                          ? verified_cloud->chapter_idx
                                          : 1;
        s->rec.local_unresolved     = true;
        s->rec.cloud_target_pending = true;
        s->rec.cloud_target_unit    = WR_SYNC_UNIT_UTF16;
        write_wrp                   = false;
    }

    s->rec.units            = verified_cloud->chapter_offset;
    s->rec.chapter_progress = 0;
    s->rec.book_progress    = verified_cloud->percent;
    s->rec.reading_time     = 0;
    s->rec.pending          = false;
    s->rec.blocked          = false;
    s->rec.known            = true;
    s->rec.base             = *verified_cloud;

    if (!wr_sync_record_is_valid(&s->rec)) {
        wr_free(&client->hal, s);
        return WR_ERR_INVALID_ARG;
    }

    wr_err_t rc = wr_sync_save_record(client, book_id, version, &s->rec, write_wrp);
    if (rc == WR_OK && out_committed) {
        *out_committed = s->rec;
    }
    wr_free(&client->hal, s);
    return rc;
}

wr_err_t wr_sync_adopt_cloud(wr_client_t *client, const char *book_id, int32_t version,
                             const wr_position_t *local_pos,
                             const wr_progress_t *verified_cloud,
                             wr_sync_record_t *out_committed) {
    return sync_commit_cloud_adoption(client, book_id, version, local_pos,
                                      verified_cloud, false, out_committed);
}

wr_err_t wr_sync_resolve_use_cloud(wr_client_t *client, const char *book_id, int32_t version,
                                   const wr_position_t *cloud_local_pos,
                                   const wr_progress_t *observed_cloud,
                                   wr_sync_record_t *out_committed) {
    return sync_commit_cloud_adoption(client, book_id, version, cloud_local_pos,
                                      observed_cloud, true, out_committed);
}

wr_err_t wr_sync_resolve_keep_local(wr_client_t *client, const char *book_id, int32_t version,
                                    const wr_progress_t *observed_cloud,
                                    wr_sync_record_t *out_committed) {
    if (!client || !book_id || !book_id[0] || !sync_observed_cloud_is_valid(observed_cloud)) {
        return WR_ERR_INVALID_ARG;
    }

    wr_sync_record_t *rec = wr_alloc(&client->hal, sizeof(*rec));
    if (!rec) return WR_ERR_NOMEM;
    memset(rec, 0, sizeof(*rec));

    wr_err_t rc = wr_sync_load_record(client, book_id, version, rec);
    if (rc == WR_OK) {
        rec->known   = true;
        rec->base    = *observed_cloud;
        rec->pending = true;
        rec->blocked = false;
        if (!wr_sync_record_is_valid(rec)) {
            rc = WR_ERR_INVALID_ARG;
        } else {
            rc = wr_sync_save_record(client, book_id, version, rec, false);
            if (rc == WR_OK && out_committed) {
                *out_committed = *rec;
            }
        }
    }

    wr_free(&client->hal, rec);
    return rc;
}

/* ============================================================================
 * Strict UTF-8 <-> UTF-16 Offset Helpers
 * ========================================================================== */

static uint32_t sync_next_utf8(const uint8_t *s, size_t len, size_t *at) {
    if (*at >= len) return 0u;
    uint8_t b = s[(*at)++];
    if (b == 0u) return 0u;
    if (b < 0x80u) return (uint32_t)b;
    if (b < 0xC2u || b > 0xF4u) return 0u;
    int n = (b < 0xE0u) ? 1 : ((b < 0xF0u) ? 2 : 3);
    uint32_t cp = (uint32_t)(b & (uint8_t)(0x3Fu >> n));
    for (int i = 0; i < n; ++i) {
        if (*at >= len || (s[*at] & 0xC0u) != 0x80u) return 0u;
        cp = (cp << 6) | (uint32_t)(s[(*at)++] & 0x3Fu);
    }
    if ((n == 2 && cp < 0x800u) ||
        (n == 3 && cp < 0x10000u) ||
        (cp >= 0xD800u && cp <= 0xDFFFu) ||
        cp > 0x10FFFFu) {
        return 0u;
    }
    return cp;
}

bool wr_utf8_to_utf16_offset(const char *text, size_t text_len,
                             uint32_t utf8_bytes, int32_t *out_units) {
    if (!out_units || (text_len > 0u && !text)) return false;
    if ((size_t)utf8_bytes > text_len || text_len > WR_SYNC_MAX_TEXT_BYTES) return false;

    const uint8_t *s = (const uint8_t *)text;
    int32_t total = 0;
    size_t i = 0u;
    while (i < (size_t)utf8_bytes) {
        uint32_t cp = sync_next_utf8(s, text_len, &i);
        if (cp == 0u || i > (size_t)utf8_bytes) return false;
        total += (cp > 0xFFFFu) ? 2 : 1;
    }
    *out_units = total;
    return true;
}

bool wr_utf16_to_utf8_offset(const char *text, size_t text_len,
                             int32_t units, uint32_t *out_utf8_bytes) {
    if (!out_utf8_bytes || units < 0 || (text_len > 0u && !text)) return false;
    if (text_len > WR_SYNC_MAX_TEXT_BYTES) return false;

    const uint8_t *s = (const uint8_t *)text;
    int32_t rem = units;
    size_t i = 0u;
    while (rem > 0 && i < text_len) {
        uint32_t cp = sync_next_utf8(s, text_len, &i);
        if (cp == 0u) return false;
        rem -= (cp > 0xFFFFu) ? 2 : 1;
        if (rem < 0) return false; /* target split a surrogate pair */
    }
    if (rem != 0) return false;
    *out_utf8_bytes = (uint32_t)i;
    return true;
}

/* ============================================================================
 * Cloud Progress Conflict & Reconciliation State Machine
 * ========================================================================== */

int64_t wr_sync_normalize_ts_sec(int64_t ts) {
    if (ts <= 0) return 0;
    return (ts > 100000000000LL) ? (ts / 1000LL) : ts;
}

bool wr_sync_shelf_cloud_hint(const wr_book_t *book, wr_progress_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!book) return false;
    out->present        = book->progress_chapter_uid > 0;
    out->chapter_uid    = book->progress_chapter_uid;
    out->chapter_idx    = book->progress_chapter_idx;
    out->chapter_offset = book->progress_chapter_offset;
    out->percent        = book->progress_percent;
    out->updated        = book->read_update_time;
    return out->present;
}

bool wr_sync_cloud_is_newer(const wr_progress_t *cloud, const wr_position_t *local,
                            int32_t local_units) {
    if (!cloud || !cloud->present || cloud->chapter_uid <= 0) return false;
    if (!local || local->uid < 0) return true;

    bool same_chapter = (cloud->chapter_uid == local->uid);
    if (same_chapter && local_units >= 0 && cloud->chapter_offset == local_units) {
        return false;
    }

    int64_t cloud_ts = wr_sync_normalize_ts_sec(cloud->updated);
    int64_t local_ts = wr_sync_normalize_ts_sec(local->updated);
    if (local_ts > 0) {
        return cloud_ts > local_ts;
    }

    /* Legacy WRP1/WRP2 without local timestamp: adopt cloud only when strictly ahead. */
    if (cloud_ts <= 0) return false;
    if (!same_chapter) {
        if (local->chapter == 0u) return true;
        return (int64_t)cloud->chapter_idx > (int64_t)local->chapter;
    }
    return local_units >= 0 && cloud->chapter_offset > local_units;
}

bool wr_sync_same_anchor(const wr_position_t *a, const wr_position_t *b) {
    if (!a || !b) return false;
    return a->sequence != 0u &&
           a->sequence == b->sequence &&
           a->uid == b->uid &&
           a->offset == b->offset;
}

bool wr_sync_same_progress(const wr_progress_t *a, const wr_progress_t *b) {
    if (!a || !b) return false;
    return a->present == b->present &&
           a->chapter_uid == b->chapter_uid &&
           a->chapter_idx == b->chapter_idx &&
           a->chapter_offset == b->chapter_offset &&
           a->updated == b->updated &&
           a->percent == b->percent;
}

bool wr_sync_at_target(const wr_sync_record_t *rec, const wr_progress_t *cloud) {
    if (!rec || !cloud || rec->local_unresolved) return false;
    return cloud->present &&
           cloud->chapter_uid == rec->local.uid &&
           rec->units >= 0 &&
           cloud->chapter_offset == rec->units;
}

bool wr_sync_reconcile(wr_sync_record_t *disk, const wr_sync_record_t *sent,
                       wr_sync_outcome_t outcome, const wr_progress_t *observed) {
    if (!disk || !sent || disk->local_unresolved || sent->local_unresolved) return false;
    if (!disk->pending ||
        disk->known != sent->known ||
        !wr_sync_same_progress(&disk->base, &sent->base)) {
        return false;
    }
    if (outcome == WR_SYNC_CONFLICT) {
        disk->blocked = true;
        return true;
    }
    if (outcome != WR_SYNC_CONFIRMED || !observed || !wr_sync_at_target(sent, observed)) {
        return false;
    }
    /* Advance frozen baseline; keep pending if user turned another page while in flight. */
    disk->known   = true;
    disk->base    = *observed;
    disk->blocked = false;
    disk->pending = !wr_sync_same_anchor(&disk->local, &sent->local);
    if (disk->pending) {
        int32_t rem = disk->reading_time - sent->reading_time;
        disk->reading_time = (rem > 0) ? rem : 0;
    } else {
        disk->reading_time = 0;
    }
    return true;
}

wr_sync_outcome_t wr_sync_once(wr_client_t *client, const wr_book_t *book,
                               const wr_sync_record_t *rec,
                               const char *timezone, const char *summary,
                               wr_sync_guard_cb guard, void *guard_ctx,
                               wr_progress_t *out_observed, wr_err_t *out_err) {
    if (!client || !book || !book->book_id[0] || !rec || rec->local_unresolved) {
        if (out_err) *out_err = WR_ERR_INVALID_ARG;
        return WR_SYNC_RETRY;
    }

    wr_progress_t obs;
    memset(&obs, 0, sizeof(obs));
    wr_err_t rc = wr_book_get_progress(client, book->book_id, &obs);
    if (out_err) *out_err = rc;
    if (rc != WR_OK) return WR_SYNC_RETRY;
    if (out_observed) *out_observed = obs;

    if (wr_sync_at_target(rec, &obs)) {
        return WR_SYNC_CONFIRMED;
    }

    bool shelf_has_pos = (book->progress_chapter_uid > 0) ||
                         (book->progress_chapter_idx > 0) ||
                         (book->progress_chapter_offset > 0) ||
                         (book->progress_percent > 0);
    if (rec->blocked ||
        (!obs.present && !rec->known && shelf_has_pos) ||
        (rec->known ? !wr_sync_same_progress(&rec->base, &obs) : obs.present)) {
        return WR_SYNC_CONFLICT;
    }

    if (!wr_sync_record_is_valid(rec) || (guard && !guard(guard_ctx))) {
        return WR_SYNC_STALE;
    }

    wr_progress_update_t upd = {
        .book_version     = book->version,
        .chapter_uid      = rec->local.uid,
        .chapter_idx      = rec->chapter_idx,
        .chapter_offset   = rec->units,
        .chapter_progress = rec->chapter_progress,
        .progress         = rec->book_progress,
        .reading_time     = rec->reading_time,
        .summary          = summary,
        .timezone         = timezone
    };
    rc = wr_book_update_progress(client, book->book_id, &upd);
    if (out_err) *out_err = rc;
    if (rc != WR_OK) return WR_SYNC_RETRY;

    rc = wr_book_get_progress(client, book->book_id, &obs);
    if (out_err) *out_err = rc;
    if (rc == WR_OK && out_observed) *out_observed = obs;
    return (rc == WR_OK && wr_sync_at_target(rec, &obs))
               ? WR_SYNC_CONFIRMED
               : WR_SYNC_UNVERIFIED;
}
