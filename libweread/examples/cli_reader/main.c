#define _POSIX_C_SOURCE 200809L

#include "weread/weread.h"
#include "wr_hal_posix.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage(const char *prog) {
    fprintf(stderr,
            "weread_cli - libweread desktop / Raspberry Pi CLI reader\n\n"
            "Usage:\n"
            "  %s [--kv <path>] [--cache <dir>] [-v] <command> [args...]\n\n"
            "Commands:\n"
            "  status                                    Show deviceId and login state\n"
            "  logout                                    Clear saved local session\n"
            "  login [--qr-out <file.png>]               WeChat QR code login\n"
            "  shelf [--full] [--batch <N>]              List bookshelf (two-stage by default)\n"
            "  chapters <bookId>                         List book chapters\n"
            "  progress <bookId> [--version <int>]       Show local WRP/WRQ & cloud progress\n"
#ifdef WR_WITH_IKB
            "  unpack-ikc <bookId> <uid> [--format epub|txt] [--version <int>]\n"
            "                                            Unpack local .wrz/.wrc to .ikc\n"
            "  merge-ikb <bookId> [--format epub|txt] [--version <int>] [--out <file.ikb>]\n"
            "                                            Merge cached chapters to book.ikb\n"
#endif
            "  read <bookId> <chapterUid> [options]      Download, decrypt, and print chapter\n"
            "       --format epub|txt                    Book format (default: epub)\n"
            "       --version <int>                      Book version (default: 0)\n"
            "       --raw                                Output raw XHTML instead of plain text\n"
            "       --meta                               Request EPUB meta chapter 0,<uid>\n"
            "       --preview                            Request preview=1\n",
            prog);
}

static void print_last_error(const wr_client_t *client, wr_err_t rc) {
    wr_error_detail_t d;
    wr_client_last_error(client, &d);
    fprintf(stderr, "Error: %s (%d)", wr_err_str(rc), (int)rc);
    if (d.http_status != 0) fprintf(stderr, " [http=%d]", d.http_status);
    if (d.server_errcode != 0) fprintf(stderr, " [errcode=%d]", d.server_errcode);
    if (d.server_errmsg[0]) fprintf(stderr, " [%s]", d.server_errmsg);
    if (d.new_book_version != 0) fprintf(stderr, " [new_book_version=%d]", (int)d.new_book_version);
    fprintf(stderr, "\n");
}

/* ============================================================================
 * Command: login
 * ========================================================================== */

static int cmd_login(wr_client_t *client, int argc, char **argv) {
    const char *qr_path = "weread_qr.png";
    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--qr-out") == 0 && i + 1 < argc) {
            qr_path = argv[++i];
        }
    }

    wr_qr_session_t qr;
    wr_err_t rc = wr_auth_start_qr(client, &qr);
    if (rc != WR_OK) {
        print_last_error(client, rc);
        return 1;
    }

    FILE *fp = fopen(qr_path, "wb");
    if (!fp) {
        fprintf(stderr, "Failed to open %s for writing\n", qr_path);
        wr_qr_session_free(client, &qr);
        return 1;
    }
    fwrite(qr.qr_image, 1, qr.qr_image_len, fp);
    fclose(fp);

    fprintf(stderr, "QR code saved to %s (%zu bytes, uuid=%s).\n",
            qr_path, qr.qr_image_len, qr.uuid);
    fprintf(stderr, "Please open %s and scan with WeChat...\n", qr_path);

    char wx_code[256] = {0};
    for (;;) {
        wr_qr_status_t st = WR_QR_ERROR;
        rc = wr_auth_poll_qr(client, &qr, &st, wx_code, sizeof(wx_code));
        if (rc != WR_OK) {
            print_last_error(client, rc);
            wr_qr_session_free(client, &qr);
            return 1;
        }
        if (st == WR_QR_WAITING) {
            fprintf(stderr, "Waiting for scan...\n");
        } else if (st == WR_QR_SCANNED) {
            fprintf(stderr, "Scanned! Please confirm login on your phone...\n");
        } else if (st == WR_QR_CONFIRMED) {
            fprintf(stderr, "Confirmed! Exchanging wx_code for WeRead session...\n");
            break;
        } else if (st == WR_QR_TIMEOUT) {
            fprintf(stderr, "QR code expired. Please run login again.\n");
            wr_qr_session_free(client, &qr);
            return 1;
        } else if (st == WR_QR_CANCELED) {
            fprintf(stderr, "Login canceled by user.\n");
            wr_qr_session_free(client, &qr);
            return 1;
        } else {
            fprintf(stderr, "Unexpected QR status (%d).\n", (int)st);
            wr_qr_session_free(client, &qr);
            return 1;
        }
    }

    wr_qr_session_free(client, &qr);

    rc = wr_auth_login(client, wx_code);
    if (rc != WR_OK) {
        print_last_error(client, rc);
        return 1;
    }

    wr_session_t sess;
    wr_client_get_session(client, &sess);
    printf("Login successful! vid=%s user=%s\n",
           sess.vid, sess.user_name[0] ? sess.user_name : "(unknown)");
    return 0;
}

/* ============================================================================
 * Command: shelf
 * ========================================================================== */

typedef struct {
    char **ids;
    size_t count;
    size_t cap;
} id_vec_t;

static bool on_shelf_id(const wr_shelf_id_t *item, void *user_ctx) {
    if (item->type != 0) return true;
    id_vec_t *v = (id_vec_t *)user_ctx;
    if (v->count == v->cap) {
        size_t ncap = (v->cap == 0) ? 32 : v->cap * 2;
        char **nids = (char **)realloc(v->ids, ncap * sizeof(char *));
        if (!nids) return false;
        v->ids = nids;
        v->cap = ncap;
    }
    size_t len = strlen(item->book_id) + 1;
    char *copy = (char *)malloc(len);
    if (!copy) return false;
    memcpy(copy, item->book_id, len);
    v->ids[v->count++] = copy;
    return true;
}

static bool on_book_print(const wr_book_t *b, void *user_ctx) {
    size_t *idx = (size_t *)user_ctx;
    (*idx)++;
    printf("%3zu. [%s] %-4s v=%-10d %3d%%  %s — %s\n",
           *idx,
           b->book_id,
           b->format_str[0] ? b->format_str : "?",
           (int)b->version,
           (int)b->progress_percent,
           b->title[0] ? b->title : "(untitled)",
           b->author[0] ? b->author : "(unknown)");
    return true;
}

static int cmd_shelf(wr_client_t *client, int argc, char **argv) {
    bool full = false;
    size_t batch_size = 30;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--full") == 0) {
            full = true;
        } else if (strcmp(argv[i], "--batch") == 0 && i + 1 < argc) {
            long n = strtol(argv[++i], NULL, 10);
            if (n > 0 && n <= 200) batch_size = (size_t)n;
        }
    }

    size_t printed = 0;
    if (full) {
        int64_t synckey = 0;
        wr_err_t rc = wr_shelf_sync_full(client, 0, on_book_print, &printed, &synckey);
        if (rc != WR_OK) {
            print_last_error(client, rc);
            return 1;
        }
        fprintf(stderr, "Total %zu books (synckey=%lld)\n", printed, (long long)synckey);
        return 0;
    }

    id_vec_t vec = {0};
    int64_t synckey = 0;
    int32_t book_count = 0;
    wr_err_t rc = wr_shelf_sync_ids(client, 0, on_shelf_id, &vec, &synckey, &book_count);
    if (rc != WR_OK) {
        print_last_error(client, rc);
        for (size_t i = 0; i < vec.count; ++i) free(vec.ids[i]);
        free(vec.ids);
        return 1;
    }

    fprintf(stderr, "Synced %zu book IDs (server bookCount=%d, synckey=%lld). Fetching metadata in batches of %zu...\n",
            vec.count, (int)book_count, (long long)synckey, batch_size);

    for (size_t off = 0; off < vec.count; off += batch_size) {
        size_t chunk = vec.count - off;
        if (chunk > batch_size) chunk = batch_size;
        rc = wr_shelf_fetch_books(client, (const char *const *)(vec.ids + off), chunk,
                                  on_book_print, &printed);
        if (rc != WR_OK) {
            print_last_error(client, rc);
            break;
        }
    }

    for (size_t i = 0; i < vec.count; ++i) free(vec.ids[i]);
    free(vec.ids);
    return (rc == WR_OK) ? 0 : 1;
}

/* ============================================================================
 * Command: chapters
 * ========================================================================== */

static bool on_chapter_print(const wr_chapter_t *ch, void *user_ctx) {
    (void)user_ctx;
    printf("uid=%-6d idx=%-4d lv=%d words=%-6d %s  %s\n",
           (int)ch->chapter_uid,
           (int)ch->chapter_idx,
           (int)ch->level,
           (int)ch->word_count,
           ch->paid ? "[PAID]" : "[FREE]",
           ch->title);
    return true;
}

static int cmd_chapters(wr_client_t *client, int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: chapters <bookId>\n");
        return 1;
    }
    int64_t synckey = 0;
    wr_err_t rc = wr_book_get_chapters(client, argv[0], 0, on_chapter_print, NULL, &synckey);
    if (rc != WR_OK) {
        print_last_error(client, rc);
        return 1;
    }
    fprintf(stderr, "Chapter list synckey=%lld\n", (long long)synckey);
    return 0;
}

/* ============================================================================
 * Command: read
 * ========================================================================== */

static bool on_text_stdout(const uint8_t *data, size_t len, void *user_ctx) {
    (void)user_ctx;
    return fwrite(data, 1, len, stdout) == len;
}

static int cmd_read(wr_client_t *client, int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: read <bookId> <chapterUid> [--format epub|txt] [--version N] [--raw] [--meta] [--preview]\n");
        return 1;
    }

    wr_book_t book;
    memset(&book, 0, sizeof(book));
    snprintf(book.book_id, sizeof(book.book_id), "%s", argv[0]);
    book.format = WR_FORMAT_EPUB;
    snprintf(book.format_str, sizeof(book.format_str), "epub");

    int32_t chapter_uid = (int32_t)strtol(argv[1], NULL, 10);

    wr_download_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.strip_html_to_text = true;

    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            const char *f = argv[++i];
            snprintf(book.format_str, sizeof(book.format_str), "%s", f);
            book.format = (strcmp(f, "txt") == 0) ? WR_FORMAT_TXT : WR_FORMAT_EPUB;
        } else if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) {
            book.version = (int32_t)strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--raw") == 0) {
            opts.strip_html_to_text = false;
        } else if (strcmp(argv[i], "--meta") == 0) {
            opts.include_epub_meta_chapter = true;
        } else if (strcmp(argv[i], "--preview") == 0) {
            opts.preview_only = true;
        }
    }

    wr_err_t rc = wr_book_download_chapter(client, &book, chapter_uid, &opts, on_text_stdout, NULL);
    if (rc == WR_ERR_BOOK_VERSION) {
        wr_error_detail_t d;
        wr_client_last_error(client, &d);
        if (d.new_book_version > 0 && d.new_book_version != book.version) {
            fprintf(stderr, "Server updated bookVersion to %d, retrying...\n", (int)d.new_book_version);
            book.version = d.new_book_version;
            rc = wr_book_download_chapter(client, &book, chapter_uid, &opts, on_text_stdout, NULL);
        }
    }

    if (rc != WR_OK) {
        print_last_error(client, rc);
        return 1;
    }
    fputc('\n', stdout);
    return 0;
}

/* ============================================================================
 * Command: progress & optional InkBook subcommands
 * ========================================================================== */

static int cmd_progress(wr_client_t *client, int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: progress <bookId> [--version N]\n");
        return 1;
    }
    const char *book_id = argv[0];
    int32_t version = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) {
            version = (int32_t)strtol(argv[++i], NULL, 10);
        }
    }

    wr_position_t pos;
    if (wr_sync_load_position(client, book_id, version, &pos) == WR_OK) {
        printf("local.wrp : uid=%d offset=%u ch=%u/%u page=%u/%u seq=%u updated=%lld\n",
               (int)pos.uid, (unsigned)pos.offset,
               (unsigned)pos.chapter, (unsigned)pos.chapters,
               (unsigned)pos.page, (unsigned)pos.pages,
               (unsigned)pos.sequence, (long long)pos.updated);
    } else {
        printf("local.wrp : (none)\n");
    }

    wr_sync_record_t rec;
    if (wr_sync_load_record(client, book_id, version, &rec) == WR_OK) {
        printf("local.wrq : units=%d idx=%d pending=%d blocked=%d known=%d rt=%ds\n",
               (int)rec.units, (int)rec.chapter_idx,
               rec.pending ? 1 : 0, rec.blocked ? 1 : 0, rec.known ? 1 : 0,
               (int)rec.reading_time);
    }

    if (wr_client_is_logged_in(client)) {
        wr_progress_t cloud;
        wr_err_t rc = wr_book_get_progress(client, book_id, &cloud);
        if (rc == WR_OK) {
            printf("cloud     : present=%d uid=%d idx=%d offset=%d percent=%d updated=%lld\n",
                   cloud.present ? 1 : 0, (int)cloud.chapter_uid, (int)cloud.chapter_idx,
                   (int)cloud.chapter_offset, (int)cloud.percent, (long long)cloud.updated);
        } else {
            print_last_error(client, rc);
            return 1;
        }
    }
    return 0;
}

#ifdef WR_WITH_IKB
static int cmd_unpack_ikc(wr_client_t *client, int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: unpack-ikc <bookId> <chapterUid> [--format epub|txt] [--version N]\n");
        return 1;
    }
    wr_book_t book;
    memset(&book, 0, sizeof(book));
    snprintf(book.book_id, sizeof(book.book_id), "%s", argv[0]);
    book.format = WR_FORMAT_EPUB;
    int32_t uid = (int32_t)strtol(argv[1], NULL, 10);

    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            const char *f = argv[++i];
            book.format = (strcmp(f, "txt") == 0) ? WR_FORMAT_TXT : WR_FORMAT_EPUB;
        } else if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) {
            book.version = (int32_t)strtol(argv[++i], NULL, 10);
        }
    }

    wr_ikc_resolved_t res;
    wr_err_t rc = wr_ikb_materialize_chapter(client, &book, uid, &res);
    if (rc != WR_OK) {
        print_last_error(client, rc);
        return 1;
    }
    if (!wr_ikc_resolved_is_ready(&res)) {
        fprintf(stderr, "Chapter uid=%d is not cached locally (state=%d)\n",
                (int)uid, (int)res.source);
        return 1;
    }
    printf("Ready: %s (offset=%llu size=%u utf8=%u utf16=%u imgs=%u flags=0x%04x)\n",
           res.path, (unsigned long long)res.base_offset, (unsigned)res.slice_size,
           (unsigned)res.text_raw_size, (unsigned)res.char_count_utf16,
           (unsigned)res.image_count, (unsigned)res.ikc_flags);
    return 0;
}

static int cmd_merge_ikb(wr_client_t *client, int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "Usage: merge-ikb <bookId> [--format epub|txt] [--version N] [--out <file.ikb>]\n");
        return 1;
    }
    wr_book_t book;
    memset(&book, 0, sizeof(book));
    snprintf(book.book_id, sizeof(book.book_id), "%s", argv[0]);
    book.format = WR_FORMAT_EPUB;
    const char *out_path = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            const char *f = argv[++i];
            book.format = (strcmp(f, "txt") == 0) ? WR_FORMAT_TXT : WR_FORMAT_EPUB;
        } else if (strcmp(argv[i], "--version") == 0 && i + 1 < argc) {
            book.version = (int32_t)strtol(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        }
    }

    wr_err_t rc = out_path
                      ? wr_book_export_ikb(client, &book, out_path, NULL)
                      : wr_book_merge_to_ikb(client, &book, NULL);
    if (rc != WR_OK) {
        print_last_error(client, rc);
        return 1;
    }
    char ikb_path[620];
    if (!out_path && wr_ikb_book_path(client, &book, ikb_path, sizeof(ikb_path)) == WR_OK) {
        out_path = ikb_path;
    }
    printf("Merged IKB1 written to %s\n", out_path ? out_path : "(book.ikb)");
    return 0;
}
#endif

/* ============================================================================
 * Main Entry
 * ========================================================================== */

int main(int argc, char **argv) {
    const char *kv_path = NULL;
    const char *cache_dir = NULL;
    bool verbose = false;
    int argi = 1;

    while (argi < argc) {
        if (strcmp(argv[argi], "--kv") == 0 && argi + 1 < argc) {
            kv_path = argv[argi + 1];
            argi += 2;
        } else if (strcmp(argv[argi], "--cache") == 0 && argi + 1 < argc) {
            cache_dir = argv[argi + 1];
            argi += 2;
        } else if (strcmp(argv[argi], "-v") == 0 || strcmp(argv[argi], "--verbose") == 0) {
            verbose = true;
            argi += 1;
        } else if (strcmp(argv[argi], "-h") == 0 || strcmp(argv[argi], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            break;
        }
    }

    if (argi >= argc) {
        print_usage(argv[0]);
        return 1;
    }

    const char *cmd = argv[argi++];
    wr_hal_posix_t *posix = wr_hal_posix_create(kv_path, verbose);
    if (!posix) {
        fprintf(stderr, "Failed to initialize POSIX HAL\n");
        return 1;
    }

    wr_hal_t hal;
    wr_hal_posix_fill(posix, &hal);

    wr_client_t *client = wr_client_create(&hal, NULL);
    if (!client) {
        fprintf(stderr, "Failed to create wr_client\n");
        wr_hal_posix_destroy(posix);
        return 1;
    }

    if (cache_dir) {
        wr_err_t crc = wr_client_set_cache_dir(client, cache_dir);
        if (crc != WR_OK) {
            fprintf(stderr, "Failed to set cache dir %s: %s\n", cache_dir, wr_err_str(crc));
            wr_client_destroy(client);
            wr_hal_posix_destroy(posix);
            return 1;
        }
    }

    int exit_code = 0;
    if (strcmp(cmd, "status") == 0) {
        printf("deviceId : %s\n", wr_client_device_id(client));
        printf("loggedIn : %s\n", wr_client_is_logged_in(client) ? "yes" : "no");
        if (wr_client_is_logged_in(client)) {
            wr_session_t s;
            wr_client_get_session(client, &s);
            printf("vid      : %s\n", s.vid);
            printf("userName : %s\n", s.user_name[0] ? s.user_name : "(unknown)");
            printf("refresh  : %s\n", s.refresh_token[0] ? "(present)" : "(none)");
        }
    } else if (strcmp(cmd, "logout") == 0) {
        wr_client_logout_local(client);
        printf("Local session cleared.\n");
    } else if (strcmp(cmd, "login") == 0) {
        exit_code = cmd_login(client, argc - argi, argv + argi);
    } else if (strcmp(cmd, "shelf") == 0) {
        exit_code = cmd_shelf(client, argc - argi, argv + argi);
    } else if (strcmp(cmd, "chapters") == 0) {
        exit_code = cmd_chapters(client, argc - argi, argv + argi);
    } else if (strcmp(cmd, "progress") == 0) {
        exit_code = cmd_progress(client, argc - argi, argv + argi);
#ifdef WR_WITH_IKB
    } else if (strcmp(cmd, "unpack-ikc") == 0) {
        exit_code = cmd_unpack_ikc(client, argc - argi, argv + argi);
    } else if (strcmp(cmd, "merge-ikb") == 0) {
        exit_code = cmd_merge_ikb(client, argc - argi, argv + argi);
#endif
    } else if (strcmp(cmd, "read") == 0) {
        exit_code = cmd_read(client, argc - argi, argv + argi);
    } else {
        fprintf(stderr, "Unknown command: %s\n\n", cmd);
        print_usage(argv[0]);
        exit_code = 1;
    }

    wr_client_destroy(client);
    wr_hal_posix_destroy(posix);
    return exit_code;
}
