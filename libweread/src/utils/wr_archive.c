#include "wr_internal.h"

#if defined(ESP_PLATFORM) || defined(WR_ARCHIVE_USE_TINFL)
#if __has_include(<miniz.h>)
#include <miniz.h>
#else
#include <rom/miniz.h>
#endif
#else
#include <zlib.h>
#endif

/* ============================================================================
 * Little-Endian Read Helpers
 * ========================================================================== */

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ============================================================================
 * USTAR TAR Unpacker (used by WeRead TXT chapters)
 * ========================================================================== */

static bool is_zero_block(const uint8_t blk[512]) {
    for (size_t i = 0; i < 512; ++i) {
        if (blk[i] != 0) return false;
    }
    return true;
}

static bool parse_tar_octal(const uint8_t *field, size_t field_len, uint64_t *out) {
    size_t i = 0;
    while (i < field_len && (field[i] == ' ' || field[i] == '\0')) i++;
    if (i == field_len) {
        *out = 0;
        return true;
    }
    /* GNU base-256 extension (high bit set) */
    if ((field[0] & 0x80u) != 0) {
        uint64_t val = field[0] & 0x7Fu;
        for (size_t j = 1; j < field_len; ++j) {
            val = (val << 8) | field[j];
        }
        *out = val;
        return true;
    }
    uint64_t val = 0;
    bool any = false;
    for (; i < field_len; ++i) {
        uint8_t c = field[i];
        if (c == '\0' || c == ' ') break;
        if (c < '0' || c > '7') return false;
        val = (val << 3) | (uint64_t)(c - '0');
        any = true;
    }
    *out = any ? val : 0;
    return true;
}

wr_err_t wr_archive_unpack_tar(const uint8_t *tar_data,
                               size_t tar_len,
                               wr_archive_entry_cb on_entry,
                               void *user_ctx) {
    if (!tar_data || tar_len < 512 || !on_entry) return WR_ERR_ARCHIVE;

    size_t pos = 0;
    size_t entries_seen = 0;

    while (pos + 512 <= tar_len) {
        const uint8_t *hdr = tar_data + pos;
        if (is_zero_block(hdr)) {
            break;
        }

        uint64_t file_size = 0;
        if (!parse_tar_octal(hdr + 124, 12, &file_size)) {
            return WR_ERR_ARCHIVE;
        }
        pos += 512;

        if (file_size > tar_len - pos) {
            return WR_ERR_ARCHIVE;
        }

        char typeflag = (char)hdr[156];
        char name[260];
        char prefix_part[156];
        char name_part[101];
        memcpy(name_part, hdr, 100);
        name_part[100] = '\0';
        memcpy(prefix_part, hdr + 345, 155);
        prefix_part[155] = '\0';

        if (prefix_part[0] != '\0' && memcmp(hdr + 257, "ustar", 5) == 0) {
            snprintf(name, sizeof(name), "%s/%s", prefix_part, name_part);
        } else {
            snprintf(name, sizeof(name), "%s", name_part);
        }

        entries_seen++;
        if (typeflag == '0' || typeflag == '\0') {
            if (!on_entry(name, tar_data + pos, (size_t)file_size, user_ctx)) {
                return WR_ERR_ABORTED;
            }
        }

        uint64_t padded = (file_size + 511u) & ~(uint64_t)511u;
        if (padded > tar_len - pos) {
            pos = tar_len;
        } else {
            pos += (size_t)padded;
        }
    }

    return (entries_seen > 0) ? WR_OK : WR_ERR_ARCHIVE;
}

/* ============================================================================
 * ZIP + PKWARE ZipCrypto + Raw DEFLATE Unpacker (used by WeRead EPUB chapters)
 * ========================================================================== */

#define WR_ZIP_LFH_SIG  0x04034B50u
#define WR_ZIP_DD_SIG   0x08074B50u
#define WR_ZIP_CD_SIG   0x02014B50u
#define WR_ZIP_EOCD_SIG 0x06054B50u

#define WR_ZIP_MAX_ENTRY_OUT (8u * 1024u * 1024u)
#define WR_ZIP_MAX_TOTAL_OUT (32u * 1024u * 1024u)

typedef struct {
    wr_archive_entry_cb cb;
    const char *name;
    void *ctx;
    size_t count;
    bool aborted;
    bool oversized;
    size_t remaining;
} zip_output_t;

static bool emit_chunk(zip_output_t *out, const uint8_t *data, size_t n) {
    if (n > WR_ZIP_MAX_ENTRY_OUT - out->count || n > out->remaining) {
        out->oversized = true;
        return false;
    }
    out->remaining -= n;
    out->count += n;
    if (out->cb && !out->cb(out->name, data, n, out->ctx)) {
        out->aborted = true;
        return false;
    }
    return true;
}

#if defined(ESP_PLATFORM) || defined(WR_ARCHIVE_USE_TINFL)

/* ESP32 ROM miniz raw DEFLATE streaming decompression */
static wr_err_t inflate_zip_entry(const wr_hal_t *hal,
                                  const uint8_t *in_ptr,
                                  size_t in_avail,
                                  bool encrypted,
                                  wr_zipcrypto_t *zc,
                                  zip_output_t *out_buf,
                                  size_t *out_consumed) {
    tinfl_decompressor *decomp = (tinfl_decompressor *)wr_alloc(hal, sizeof(tinfl_decompressor));
    uint8_t *dict = (uint8_t *)wr_alloc(hal, TINFL_LZ_DICT_SIZE);
    if (!decomp || !dict) {
        wr_free(hal, decomp);
        wr_free(hal, dict);
        return WR_ERR_NOMEM;
    }
    tinfl_init(decomp);

    uint8_t dec_chunk[512];
    size_t src_pos = 0;   /* bytes consumed (plain) or decrypted into dec_chunk (encrypted) */
    size_t dec_ofs = 0;   /* read cursor inside dec_chunk */
    size_t dec_avail = 0; /* unconsumed decrypted bytes remaining in dec_chunk */
    size_t dict_ofs = 0;
    tinfl_status status = TINFL_STATUS_NEEDS_MORE_INPUT;

    while (status > 0) {
        const uint8_t *chunk_ptr = NULL;
        size_t in_bytes = 0;
        int flags = 0;

        if (encrypted) {
            /* Only decrypt new bytes once dec_chunk is drained so ZipCrypto's
             * stateful stream cipher never re-decrypts unconsumed bytes after
             * TINFL_STATUS_HAS_MORE_OUTPUT wraps the 32 KiB LZ dictionary. */
            if (dec_avail == 0 && src_pos < in_avail) {
                size_t take = in_avail - src_pos;
                if (take > sizeof(dec_chunk)) take = sizeof(dec_chunk);
                for (size_t i = 0; i < take; ++i) {
                    dec_chunk[i] = wr_zipcrypto_decrypt_byte(zc, in_ptr[src_pos + i]);
                }
                src_pos += take;
                dec_ofs = 0;
                dec_avail = take;
            }
            chunk_ptr = dec_chunk + dec_ofs;
            in_bytes = dec_avail;
            flags = (src_pos < in_avail) ? TINFL_FLAG_HAS_MORE_INPUT : 0;
        } else {
            chunk_ptr = in_ptr + src_pos;
            in_bytes = in_avail - src_pos;
            flags = 0;
        }

        size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_ofs;
        status = tinfl_decompress(decomp, chunk_ptr, &in_bytes,
                                  dict, dict + dict_ofs, &out_bytes, flags);

        if (encrypted) {
            dec_ofs += in_bytes;
            dec_avail -= in_bytes;
        } else {
            src_pos += in_bytes;
        }

        if (out_bytes > 0) {
            if (!emit_chunk(out_buf, dict + dict_ofs, out_bytes)) {
                wr_free(hal, decomp);
                wr_free(hal, dict);
                return WR_ERR_NOMEM;
            }
            dict_ofs = (dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1u);
        }

        if (status == TINFL_STATUS_DONE) {
            break;
        }
        if (status < 0) {
            wr_free(hal, decomp);
            wr_free(hal, dict);
            return WR_ERR_ARCHIVE;
        }
        if (in_bytes == 0 && out_bytes == 0) {
            wr_free(hal, decomp);
            wr_free(hal, dict);
            return WR_ERR_ARCHIVE;
        }
    }

    size_t consumed = encrypted ? (src_pos - dec_avail) : src_pos;
    if (status == TINFL_STATUS_DONE) {
        /* Older ESP32 ROM miniz (v1.15) can leave 1-2 lookahead bytes in
         * m_bit_buf on TINFL_STATUS_DONE; on v1.16+ m_num_bits < 8 (excess=0). */
        size_t excess = (size_t)(decomp->m_num_bits >> 3);
        if (excess <= consumed) {
            consumed -= excess;
        }
    }

    wr_free(hal, decomp);
    wr_free(hal, dict);
    if (status != TINFL_STATUS_DONE) return WR_ERR_ARCHIVE;
    *out_consumed = consumed;
    return WR_OK;
}

#else /* POSIX / desktop zlib */

static wr_err_t inflate_zip_entry(const wr_hal_t *hal,
                                  const uint8_t *in_ptr,
                                  size_t in_avail,
                                  bool encrypted,
                                  wr_zipcrypto_t *zc,
                                  zip_output_t *out_buf,
                                  size_t *out_consumed) {
    (void)hal;
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
        return WR_ERR_ARCHIVE;
    }

    uint8_t dec_chunk[512];
    uint8_t out_chunk[2048];
    size_t src_pos = 0;
    size_t dec_ofs = 0;
    size_t dec_avail = 0;
    int zrc = Z_OK;

    while (zrc != Z_STREAM_END) {
        if (encrypted) {
            if (dec_avail == 0) {
                if (src_pos >= in_avail) {
                    inflateEnd(&strm);
                    return WR_ERR_ARCHIVE;
                }
                size_t take = in_avail - src_pos;
                if (take > sizeof(dec_chunk)) take = sizeof(dec_chunk);
                for (size_t i = 0; i < take; ++i) {
                    dec_chunk[i] = wr_zipcrypto_decrypt_byte(zc, in_ptr[src_pos + i]);
                }
                src_pos += take;
                dec_ofs = 0;
                dec_avail = take;
            }
            strm.next_in = dec_chunk + dec_ofs;
            strm.avail_in = (uInt)dec_avail;
        } else {
            if (src_pos >= in_avail) {
                inflateEnd(&strm);
                return WR_ERR_ARCHIVE;
            }
            size_t chunk_len = in_avail - src_pos;
            if (chunk_len > 65536u) chunk_len = 65536u;
            strm.next_in = (Bytef *)(in_ptr + src_pos);
            strm.avail_in = (uInt)chunk_len;
        }

        uInt in_before = strm.avail_in;
        size_t total_produced = 0;
        do {
            strm.next_out = out_chunk;
            strm.avail_out = (uInt)sizeof(out_chunk);
            zrc = inflate(&strm, Z_NO_FLUSH);
            if (zrc != Z_OK && zrc != Z_STREAM_END && zrc != Z_BUF_ERROR) {
                inflateEnd(&strm);
                return WR_ERR_ARCHIVE;
            }
            size_t produced = sizeof(out_chunk) - strm.avail_out;
            total_produced += produced;
            if (produced > 0 && !emit_chunk(out_buf, out_chunk, produced)) {
                inflateEnd(&strm);
                return WR_ERR_NOMEM;
            }
        } while (strm.avail_out == 0 && zrc != Z_STREAM_END);

        size_t used = (size_t)(in_before - strm.avail_in);
        if (encrypted) {
            dec_ofs += used;
            dec_avail -= used;
        } else {
            src_pos += used;
        }

        if (zrc != Z_STREAM_END && used == 0 && total_produced == 0) {
            inflateEnd(&strm);
            return WR_ERR_ARCHIVE;
        }
    }

    inflateEnd(&strm);
    *out_consumed = encrypted ? (src_pos - dec_avail) : src_pos;
    return WR_OK;
}

#endif /* ESP_PLATFORM || WR_ARCHIVE_USE_TINFL */

wr_err_t wr_archive_stream_zip(const wr_hal_t *hal,
                               const uint8_t *zip_data,
                               size_t zip_len,
                               const uint8_t *zip_pwd,
                               size_t zip_pwd_len,
                               wr_archive_entry_cb on_entry,
                               void *user_ctx) {
    if (!zip_data || zip_len < 30 || !on_entry) return WR_ERR_ARCHIVE;

    size_t pos = 0;
    size_t entries_seen = 0;

    size_t remaining = WR_ZIP_MAX_TOTAL_OUT;
    while (pos + 4 <= zip_len) {
        uint32_t sig = rd_le32(zip_data + pos);
        if (sig == WR_ZIP_CD_SIG || sig == WR_ZIP_EOCD_SIG) {
            break;
        }
        if (sig != WR_ZIP_LFH_SIG) {
            return (entries_seen > 0) ? WR_OK : WR_ERR_ARCHIVE;
        }
        if (pos + 30 > zip_len) {
            return WR_ERR_ARCHIVE;
        }

        const uint8_t *lfh = zip_data + pos;
        uint16_t flags       = rd_le16(lfh + 6);
        uint16_t method      = rd_le16(lfh + 8);
        uint32_t comp_size   = rd_le32(lfh + 18);
        uint16_t fname_len   = rd_le16(lfh + 26);
        uint16_t extra_len   = rd_le16(lfh + 28);

        pos += 30;
        if (pos + fname_len + extra_len > zip_len) {
            return WR_ERR_ARCHIVE;
        }

        char fname[256];
        if (!fname_len || fname_len >= sizeof(fname) || memchr(zip_data + pos, 0, fname_len))
            return WR_ERR_ARCHIVE;
        size_t copy_len = fname_len;
        memcpy(fname, zip_data + pos, copy_len);
        fname[copy_len] = '\0';
        pos += (size_t)fname_len + (size_t)extra_len;

        bool encrypted = (flags & 1u) != 0;
        bool has_dd    = (flags & 8u) != 0;
        bool is_dir    = (copy_len > 0 && fname[copy_len - 1] == '/');

        if (encrypted) {
            if ((flags & 64u) != 0) {
                /* Strong encryption not supported */
                return WR_ERR_CRYPTO;
            }
            if (!zip_pwd || zip_pwd_len == 0) {
                return WR_ERR_CRYPTO;
            }
        }

        size_t entry_data_start = pos;
        size_t payload_avail = zip_len - pos;
        if (!has_dd) {
            if (comp_size > payload_avail) {
                return WR_ERR_ARCHIVE;
            }
            payload_avail = comp_size;
        }

        wr_zipcrypto_t zc;
        if (encrypted) {
            if (payload_avail < 12) {
                return WR_ERR_CRYPTO;
            }
            wr_zipcrypto_init(&zc, zip_pwd, zip_pwd_len);
            for (int i = 0; i < 12; ++i) {
                (void)wr_zipcrypto_decrypt_byte(&zc, zip_data[pos + (size_t)i]);
            }
            pos += 12;
            payload_avail -= 12;
        }

        entries_seen++;

        zip_output_t out = {.cb = is_dir ? NULL : on_entry, .name = fname,
                            .ctx = user_ctx, .remaining = remaining};
        if (method == 0) {
            /* STORED */
            size_t data_len = payload_avail;
            if (has_dd && comp_size == 0) {
                /* Scan for PK\x07\x08 data descriptor signature */
                bool found_dd = false;
                for (size_t k = 0; k + 4 <= payload_avail; ++k) {
                    if (rd_le32(zip_data + pos + k) == WR_ZIP_DD_SIG) {
                        data_len = k;
                        found_dd = true;
                        break;
                    }
                }
                if (!found_dd) return WR_ERR_ARCHIVE;
            }

            if (!is_dir) {
                uint8_t plain[512];
                for (size_t off = 0; off < data_len;) {
                    size_t n = data_len - off;
                    if (n > sizeof(plain)) n = sizeof(plain);
                    const uint8_t *chunk = zip_data + pos + off;
                    if (encrypted) {
                        for (size_t k = 0; k < n; ++k)
                            plain[k] = wr_zipcrypto_decrypt_byte(&zc, chunk[k]);
                        chunk = plain;
                    }
                    if (!emit_chunk(&out, chunk, n)) return out.aborted ? WR_ERR_ABORTED : WR_ERR_ARCHIVE;
                    off += n;
                }
            }
            pos += data_len;
        } else if (method == 8) {
            /* DEFLATE */
            size_t consumed = 0;
            wr_err_t rc = inflate_zip_entry(hal, zip_data + pos, payload_avail,
                                            encrypted, &zc, &out, &consumed);
            if (out.aborted) return WR_ERR_ABORTED;
            if (out.oversized) return WR_ERR_ARCHIVE;
            if (rc != WR_OK) return (encrypted && rc == WR_ERR_ARCHIVE) ? WR_ERR_CRYPTO : rc;
            pos += consumed;
        } else {
            return WR_ERR_ARCHIVE;
        }

        if (!has_dd) {
            pos = entry_data_start + comp_size;
        } else {
            /* Skip Data Descriptor (16 bytes with PK\x07\x08 sig, or 12 bytes without) */
            if (pos + 4 <= zip_len && rd_le32(zip_data + pos) == WR_ZIP_DD_SIG) {
                if (pos + 16 > zip_len) return WR_ERR_ARCHIVE;
                pos += 16;
            } else {
                if (pos + 12 > zip_len) return WR_ERR_ARCHIVE;
                pos += 12;
            }
        }
        remaining = out.remaining;
        if (!is_dir && !on_entry(fname, NULL, 0, user_ctx)) return WR_ERR_ABORTED;
    }

    return (entries_seen > 0) ? WR_OK : WR_ERR_ARCHIVE;
}

/* Preserve the original whole-entry interface for existing callers. */
typedef struct {
    wr_buf_t bytes;
    wr_archive_entry_cb cb;
    void *ctx;
} joined_entry_t;

static bool join_chunk(const char *name, const uint8_t *data, size_t n, void *ctx) {
    joined_entry_t *entry = ctx;
    if (data) return wr_buf_append(&entry->bytes, data, n);
    bool ok = entry->cb(name, entry->bytes.data, entry->bytes.len, entry->ctx);
    entry->bytes.len = 0;
    return ok;
}

wr_err_t wr_archive_unpack_zip(const wr_hal_t *hal, const uint8_t *zip_data, size_t zip_len,
                               const uint8_t *zip_pwd, size_t zip_pwd_len,
                               wr_archive_entry_cb cb, void *ctx) {
    if (!cb) return WR_ERR_ARCHIVE;
    joined_entry_t entry = {.cb = cb, .ctx = ctx};
    wr_buf_init(&entry.bytes, hal, WR_ZIP_MAX_ENTRY_OUT);
    wr_err_t rc = wr_archive_stream_zip(hal, zip_data, zip_len, zip_pwd, zip_pwd_len, join_chunk, &entry);
    if (entry.bytes.oom) rc = WR_ERR_NOMEM;
    wr_buf_free(&entry.bytes);
    return rc;
}
