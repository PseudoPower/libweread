#ifndef WR_EPUB_ZIP_H
#define WR_EPUB_ZIP_H
#include "wr_internal.h"

/* ZIP32 STORE. The central directory is spooled to disk. All generated
 * entry names are short ASCII strings, without extras or data descriptors. */
#define EP_NAME 80
#define EP_BLOCK 4096
typedef struct {
    wr_file_t output;
    FILE *dir;
    char name[EP_NAME];
    long start;
    unsigned count;
    uint8_t block[EP_BLOCK];
} ep_zip_t;
bool ep_open(ep_zip_t *z, const char *path);
bool ep_start(ep_zip_t *z, const char *name);
bool ep_end(ep_zip_t *z);
bool ep_copy(ep_zip_t *z, FILE *src);
bool ep_close(ep_zip_t *z, bool commit);
bool ep_next(FILE *dir, char name[EP_NAME], uint32_t *offset, uint32_t *size, uint32_t *crc);
/* uid == -1 selects the complete EPUB. Other nonnegative UIDs select a chapter file. */
wr_err_t ep_path(wr_client_t *c, const wr_book_t *book, int32_t uid, char path[WR_PATH_CAP]);
wr_err_t ep_stream(wr_client_t *c, const wr_book_t *book, int32_t uid, const char *name,
                   wr_data_cb cb, void *ctx);
#endif
