#include "wr_internal.h"

#include <stdlib.h>

/* ============================================================================
 * Allocator, Logging & Dynamic Buffer
 * ========================================================================== */

void *wr_alloc(const wr_hal_t *hal, size_t size) {
    if (size == 0) size = 1;
    if (hal && hal->malloc_fn) {
        return hal->malloc_fn(hal->ctx, size);
    }
    return malloc(size);
}

void *wr_realloc(const wr_hal_t *hal, void *ptr, size_t size) {
    if (size == 0) size = 1;
    if (hal && hal->realloc_fn) {
        return hal->realloc_fn(hal->ctx, ptr, size);
    }
    return realloc(ptr, size);
}

void wr_free(const wr_hal_t *hal, void *ptr) {
    if (!ptr) return;
    if (hal && hal->free_fn) {
        hal->free_fn(hal->ctx, ptr);
    } else {
        free(ptr);
    }
}

void wr_logf(const wr_hal_t *hal, wr_log_level_t level, const char *tag, const char *fmt, ...) {
    if (!hal || !hal->log_fn) return;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    hal->log_fn(hal->ctx, level, tag ? tag : "weread", msg);
}

void wr_buf_init(wr_buf_t *b, const wr_hal_t *hal, size_t max_cap) {
    b->hal = hal;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->max_cap = max_cap;
    b->oom = false;
}

void wr_buf_free(wr_buf_t *b) {
    if (!b) return;
    wr_free(b->hal, b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = false;
}

static bool wr_buf_reserve(wr_buf_t *b, size_t extra) {
    if (b->oom) return false;
    if (extra > SIZE_MAX - b->len - 1) {
        b->oom = true;
        return false;
    }
    size_t need = b->len + extra + 1; /* +1 for optional NUL terminator */
    if (b->max_cap > 0 && need > b->max_cap + 1) {
        b->oom = true;
        return false;
    }
    if (need <= b->cap) return true;

    size_t new_cap = (b->cap == 0) ? 512u : b->cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = need;
            break;
        }
        new_cap *= 2u;
    }
    if (b->max_cap > 0 && new_cap > b->max_cap + 1) {
        new_cap = b->max_cap + 1;
    }
    uint8_t *p = (uint8_t *)wr_realloc(b->hal, b->data, new_cap);
    if (!p) {
        b->oom = true;
        return false;
    }
    b->data = p;
    b->cap = new_cap;
    return true;
}

bool wr_buf_append(wr_buf_t *b, const void *src, size_t n) {
    if (n == 0) return !b->oom;
    if (!wr_buf_reserve(b, n)) return false;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

bool wr_buf_append_str(wr_buf_t *b, const char *s) {
    if (!s) return true;
    return wr_buf_append(b, s, strlen(s));
}

bool wr_buf_append_ch(wr_buf_t *b, char ch) {
    return wr_buf_append(b, &ch, 1);
}

bool wr_buf_terminate(wr_buf_t *b) {
    if (!wr_buf_reserve(b, 0)) return false;
    b->data[b->len] = '\0';
    return true;
}
