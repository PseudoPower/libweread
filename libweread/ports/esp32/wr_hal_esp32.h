#ifndef WR_HAL_ESP32_H
#define WR_HAL_ESP32_H

#include "weread/weread_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wr_hal_esp32 wr_hal_esp32_t;

typedef struct {
    const char *nvs_namespace; /* NULL -> default "weread" */
    bool use_psram;            /* Route dynamic buffers to PSRAM (MALLOC_CAP_SPIRAM) when available */
    /* Optional. The worker owns the client. Other tasks may only request
     * cancellation or shut down a registered socket, never close/free it.
     * The -1 notification precedes cleanup (socket reporting needs IDF 6). */
    void *request_ctx;
    bool (*cancelled)(void *ctx);
    void (*socket_changed)(void *ctx, int fd);
    /* Keep the connection for a next request to the same host within ten
     * seconds, which saves a TLS handshake. For one worker only. */
    bool keep_connection;
} wr_hal_esp32_cfg_t;

/*
 * Create an ESP-IDF (>= 5.0) HAL backed by:
 *   - esp_http_client + esp_crt_bundle (TLS CA bundle)
 *   - NVS flash KV store (call nvs_flash_init() before use)
 *   - gettimeofday() (ensure SNTP is synced before login/refresh)
 *   - esp_fill_random() hardware RNG
 *   - Optional PSRAM allocator via heap_caps_malloc
 */
wr_hal_esp32_t *wr_hal_esp32_create(const wr_hal_esp32_cfg_t *cfg);
void wr_hal_esp32_fill(wr_hal_esp32_t *p, wr_hal_t *out_hal);
void wr_hal_esp32_destroy(wr_hal_esp32_t *p);

#ifdef __cplusplus
}
#endif

#endif /* WR_HAL_ESP32_H */
