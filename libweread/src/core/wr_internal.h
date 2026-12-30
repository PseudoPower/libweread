#ifndef WR_INTERNAL_H
#define WR_INTERNAL_H

#include "weread/weread.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ============================================================================
 * Client Internal Representation
 * ========================================================================== */

struct wr_client {
    wr_hal_t hal;
    char base_url[128];
    char device_name[64];
    char app_ver[32];
    char os_ver[16];
    int channel_id;
    uint32_t timeout_ms;

    char device_id[WR_MAX_DEVICE_ID_LEN];
    char guest_token[64];
    wr_session_t session;
    bool logged_in;

    wr_error_detail_t last_err;
    char cache_dir[512];
    uint32_t metadata_max_age_ms;
};

/* ============================================================================
 * Allocator & Logging Helpers
 * ========================================================================== */

void *wr_alloc(const wr_hal_t *hal, size_t size);
void *wr_realloc(const wr_hal_t *hal, void *ptr, size_t size);
void  wr_free(const wr_hal_t *hal, void *ptr);
void  wr_logf(const wr_hal_t *hal, wr_log_level_t level, const char *tag, const char *fmt, ...);

/* Dynamic Growable Byte Buffer */
typedef struct {
    const wr_hal_t *hal;
    uint8_t *data;
    size_t len;
    size_t cap;
    size_t max_cap;
    bool oom;
} wr_buf_t;

void wr_buf_init(wr_buf_t *b, const wr_hal_t *hal, size_t max_cap);
void wr_buf_free(wr_buf_t *b);
bool wr_buf_append(wr_buf_t *b, const void *src, size_t n);
bool wr_buf_append_str(wr_buf_t *b, const char *s);
bool wr_buf_append_ch(wr_buf_t *b, char ch);
bool wr_buf_terminate(wr_buf_t *b);

/* ============================================================================
 * HTTP Request Helpers (with common headers, auth headers, 401/-2012 retry)
 * ========================================================================== */

wr_err_t wr_http_request_json(wr_client_t *c,
                              wr_http_method_t method,
                              const char *path_or_url,
                              bool is_weread_api,
                              bool need_auth,
                              const char *json_body,
                              uint32_t timeout_override_ms,
                              wr_buf_t *out_body);

wr_err_t wr_http_request_stream(wr_client_t *c,
                                wr_http_method_t method,
                                const char *path_or_url,
                                bool need_auth,
                                wr_http_on_header_cb on_header,
                                wr_http_on_body_cb on_body,
                                void *cb_ctx,
                                wr_http_resp_t *out_resp);

wr_err_t wr_http_get_resource(wr_client_t *c, const char *url, bool chapter_tar,
                              wr_http_on_header_cb on_header, wr_http_on_body_cb on_body,
                              void *ctx, wr_http_resp_t *resp);

wr_err_t wr_map_server_error(wr_client_t *c, int http_status, const char *body, size_t body_len);
void wr_clear_last_error(wr_client_t *c);

/* ============================================================================
 * Crypto Primitives (wr_crypto.c)
 * ========================================================================== */

void wr_sha256(const uint8_t *data, size_t len, uint8_t out_hash[32]);
void wr_hex_lower(const uint8_t *in, size_t len, char *out_hex);

/* Base64 decode; returns decoded length or (size_t)-1 on invalid input */
size_t wr_base64_decode(const char *b64, size_t b64_len, uint8_t *out, size_t out_cap);

/* AES-128-CBC with PKCS7 unpadding. Returns plaintext length or (size_t)-1 on error. */
size_t wr_aes128_cbc_decrypt_pkcs7(const uint8_t key[16],
                                   const uint8_t iv[16],
                                   const uint8_t *in,
                                   size_t in_len,
                                   uint8_t *out,
                                   size_t out_cap);

/* AES-128-CBC with PKCS7 padding (used by unit tests). Returns ciphertext length or (size_t)-1. */
size_t wr_aes128_cbc_encrypt_pkcs7(const uint8_t key[16],
                                   const uint8_t iv[16],
                                   const uint8_t *in,
                                   size_t in_len,
                                   uint8_t *out,
                                   size_t out_cap);

/* WeRead ChapterResp.aesDecryptKey: Base64(encryptkey) -> AES-128-CBC(vid*32) -> zip_pwd */
size_t wr_weread_decrypt_header_key(const char *vid,
                                    const char *encryptkey_b64,
                                    uint8_t *out_pwd,
                                    size_t out_cap);

/* WeRead AntiReplayAction: lowercase hex SHA-256(str(timestamp) + device_id + str(random)) */
void wr_weread_anti_replay_sig(int64_t timestamp_ms,
                               const char *device_id,
                               int random_val,
                               char out_hex[65]);

/* WeRead POST /book/read signature (EncryptUtils.nativeGetSignatures):
 * remap each key -> append "5a6f1" -> lexicographical sort -> concat ->
 * double (XOR%11 right-rotate + lowercase hex SHA-256). */
bool wr_weread_read_sig(const char *const *keys,
                        size_t key_count,
                        char out_hex[65]);

/* PKWARE Traditional ZipCrypto */
typedef struct {
    uint32_t keys[3];
} wr_zipcrypto_t;

void    wr_zipcrypto_init(wr_zipcrypto_t *z, const uint8_t *pwd, size_t pwd_len);
uint8_t wr_zipcrypto_decrypt_byte(wr_zipcrypto_t *z, uint8_t cipher_byte);
uint8_t wr_zipcrypto_encrypt_byte(wr_zipcrypto_t *z, uint8_t plain_byte);

/* ============================================================================
 * Zero-Dependency JSON Parser & Writer (wr_json.c)
 * ========================================================================== */

typedef enum {
    WR_JSON_INVALID = 0,
    WR_JSON_NULL,
    WR_JSON_BOOL,
    WR_JSON_NUMBER,
    WR_JSON_STRING,
    WR_JSON_ARRAY,
    WR_JSON_OBJECT
} wr_json_type_t;

typedef struct {
    wr_json_type_t type;
    const char *start; /* points into source JSON buffer */
    size_t len;        /* raw slice length (for strings, excludes outer quotes) */
} wr_json_val_t;

bool wr_json_parse_root(const char *json, size_t len, wr_json_val_t *out);
bool wr_json_obj_get(const wr_json_val_t *obj, const char *key, wr_json_val_t *out);
bool wr_json_get_str(const wr_json_val_t *val, char *out, size_t out_cap);
bool wr_json_get_i64(const wr_json_val_t *val, int64_t *out);
bool wr_json_get_i32(const wr_json_val_t *val, int32_t *out);
bool wr_json_get_bool(const wr_json_val_t *val, bool *out);

typedef bool (*wr_json_array_cb)(const wr_json_val_t *elem, size_t index, void *user_ctx);
bool wr_json_array_foreach(const wr_json_val_t *arr, wr_json_array_cb cb, void *user_ctx);

/* JSON writer helpers */
bool wr_json_write_escaped_str(wr_buf_t *b, const char *s);

/* ============================================================================
 * Archive Unpacking: USTAR (TXT) & ZipCrypto+ZIP/DEFLATE (EPUB) (wr_archive.c)
 * ========================================================================== */

typedef bool (*wr_archive_entry_cb)(const char *entry_name,
                                    const uint8_t *data,
                                    size_t len,
                                    void *user_ctx);

wr_err_t wr_archive_unpack_tar(const uint8_t *tar_data,
                               size_t tar_len,
                               wr_archive_entry_cb on_entry,
                               void *user_ctx);

wr_err_t wr_archive_unpack_zip(const wr_hal_t *hal,
                               const uint8_t *zip_data,
                               size_t zip_len,
                               const uint8_t *zip_pwd,
                               size_t zip_pwd_len,
                               wr_archive_entry_cb on_entry,
                               void *user_ctx);

/* The last call for each completed ZIP entry is (name, NULL, 0, ctx). */
wr_err_t wr_archive_stream_zip(const wr_hal_t *hal, const uint8_t *zip_data, size_t zip_len,
                               const uint8_t *zip_pwd, size_t zip_pwd_len,
                               wr_archive_entry_cb on_chunk, void *ctx);

/* Utility: case-insensitive ASCII compare & format string conversion */
int wr_strcasecmp(const char *a, const char *b);
bool wr_ends_with_ci(const char *s, const char *suffix);
wr_book_format_t wr_parse_format(const char *fmt);
const char *wr_format_to_str(wr_book_format_t fmt);

/* File names are derived locally, never copied from resource URLs. */
#define WR_PATH_CAP 620
typedef struct {
    FILE *fp;
    char path[WR_PATH_CAP];
    char temp[WR_PATH_CAP];
} wr_file_t;
void wr_cache_key(const char *identity, char key[WR_IMAGE_KEY_LEN]);
bool wr_cache_path(wr_client_t *c, const char *key, const char *ext, char *path);
bool wr_ensure_parent_dir(const char *file_path);
uint32_t wr_crc32(uint32_t crc, const uint8_t *p, size_t n);
bool wr_file_begin(wr_file_t *f, const char *path);
bool wr_file_end(wr_file_t *f, bool commit);
wr_err_t wr_metadata_request(wr_client_t *c, const char *path, const char *request, wr_buf_t *out);

typedef struct wr_image_reader wr_image_reader_t;
wr_image_reader_t *wr_images_new(wr_client_t *c, const wr_book_t *book, const wr_chapter_t *chapter,
                                 const wr_download_opts_t *opts, const wr_reader_t *reader);
void wr_images_free(wr_image_reader_t *r);
bool wr_images_document(wr_image_reader_t *r, const char *path, const uint8_t *data, size_t len);
void wr_images_embedded(wr_image_reader_t *r, const char *path, const uint8_t *data, size_t len);
bool wr_images_finish(wr_image_reader_t *r);
bool wr_images_finish_offline(wr_image_reader_t *r);
bool wr_images_local(wr_image_reader_t *r, wr_image_source_t source);
bool wr_images_complete(wr_image_reader_t *r);
wr_err_t wr_export_chapter(wr_client_t *client, const wr_book_t *book,
                           const wr_chapter_t *chapter, const wr_reader_t *reader, wr_element_cb cb, bool offline);
wr_err_t wr_unpack_raw_chapter(wr_client_t *client, const wr_book_t *book, int32_t uid,
                               const wr_reader_t *reader, wr_element_cb cb, bool strip_html_only);
wr_err_t wr_raw_chapter_warm_images(wr_client_t *client, const wr_book_t *book,
                                    const wr_chapter_t *chapter);
void wr_images_set_element_cb(wr_image_reader_t *r, wr_element_cb on_element);
bool wr_images_register(wr_image_reader_t *r, const char *src, const char *alt,
                        size_t offset, size_t *index);

typedef struct wr_elements {
    wr_image_reader_t *images;
    wr_element_cb cb;
    void *ctx;
    size_t offset;
    size_t text_len;
    bool in_block;
    int heading;
    char attrs[4096];
    size_t nattrs;
    bool overflow;
    bool lost_resource;
} wr_elements_t;

size_t wr_encode_utf8(uint32_t cp, char out[4]);
bool wr_elements_text(wr_elements_t *s, const uint8_t *data, size_t n);
bool wr_elements_boundary(wr_elements_t *s, const char *tag, bool closing);
void wr_elements_attr(wr_elements_t *s, unsigned char ch);
bool wr_elements_image(wr_elements_t *s, bool svg);

#endif /* WR_INTERNAL_H */
