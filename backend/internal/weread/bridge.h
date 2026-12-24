#pragma once
#include "weread/weread.h"
#include "wr_hal_posix.h"
#include <stdlib.h>

typedef struct {
    char *data;
    size_t len, cap;
} buffer;

typedef struct {
    wr_hal_posix_t *posix;
    wr_hal_t base;
    wr_client_t *client;
    uintptr_t handle;
    bool mock, network_off;
    size_t live, peak, allocations;
    wr_qr_session_t qr;
    char code[256];
} bridge;

bridge *bridge_open(const char *path, uintptr_t handle, bool mock);
void bridge_close(bridge *b);
wr_err_t bridge_demo_session(bridge *b);
wr_err_t bridge_login(bridge *b);
wr_err_t bridge_poll(bridge *b, wr_qr_status_t *status);
wr_err_t bridge_shelf(bridge *b, bool full, int64_t *key);
wr_err_t bridge_catalog(bridge *b, const char *id, int64_t *key);
wr_err_t bridge_read(bridge *b, const char *id, int version, bool txt, int uid,
                     bool preview, bool meta, int source, const char *tar, buffer *raw, buffer *text);
wr_err_t bridge_image(bridge *b, const char *key, buffer *out);
wr_err_t bridge_cover(bridge *b, const char *id, int version, const char *url, buffer *out);
wr_err_t bridge_local_bytes(bridge *b, const wr_book_t *book, int uid, const char *image, buffer *out);
