#ifndef WR_HAL_POSIX_H
#define WR_HAL_POSIX_H

#include "weread/weread_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wr_hal_posix wr_hal_posix_t;

/*
 * Create a POSIX HAL backed by libcurl (HTTPS), flat-file KV store,
 * clock_gettime(CLOCK_REALTIME), and /dev/urandom.
 *
 * kv_file_path: path to session KV file (NULL -> "$HOME/.weread_cli_kv" or "./.weread_cli_kv").
 * verbose_log:  if true, prints INFO/DEBUG logs to stderr; otherwise only WARN/ERROR.
 */
wr_hal_posix_t *wr_hal_posix_create(const char *kv_file_path, bool verbose_log);
void wr_hal_posix_fill(wr_hal_posix_t *p, wr_hal_t *out_hal);
/* Thread-safe interrupt for long polls. Clear it before starting the next task. */
void wr_hal_posix_set_cancelled(wr_hal_posix_t *posix_hal, bool cancelled);
void wr_hal_posix_destroy(wr_hal_posix_t *p);

#ifdef __cplusplus
}
#endif

#endif /* WR_HAL_POSIX_H */
