#include "wr_internal.h"

#include <ctype.h>
#include <stdlib.h>

#define WR_JSON_MAX_DEPTH 64

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
    int depth;
} json_cur_t;

static void skip_ws(json_cur_t *c) {
    while (c->pos < c->len) {
        unsigned char ch = (unsigned char)c->s[c->pos];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->pos++;
        } else {
            break;
        }
    }
}

static bool parse_value(json_cur_t *c, wr_json_val_t *out);

static bool parse_string_slice(json_cur_t *c, wr_json_val_t *out) {
    if (c->pos >= c->len || c->s[c->pos] != '"') return false;
    c->pos++; /* skip opening quote */
    size_t start = c->pos;

    while (c->pos < c->len) {
        unsigned char ch = (unsigned char)c->s[c->pos];
        if (ch == '"') {
            if (out) {
                out->type = WR_JSON_STRING;
                out->start = c->s + start;
                out->len = c->pos - start;
            }
            c->pos++; /* skip closing quote */
            return true;
        }
        if (ch == '\\') {
            c->pos++;
            if (c->pos >= c->len) return false;
            if (c->s[c->pos] == 'u') {
                if (c->pos + 4 >= c->len) return false;
                c->pos += 5;
            } else {
                c->pos++;
            }
            continue;
        }
        if (ch < 0x20u) return false;
        c->pos++;
    }
    return false;
}

static bool parse_number_slice(json_cur_t *c, wr_json_val_t *out) {
    size_t start = c->pos;
    if (c->pos < c->len && c->s[c->pos] == '-') c->pos++;
    if (c->pos >= c->len || !isdigit((unsigned char)c->s[c->pos])) return false;

    if (c->s[c->pos] == '0') {
        c->pos++;
    } else {
        while (c->pos < c->len && isdigit((unsigned char)c->s[c->pos])) c->pos++;
    }

    if (c->pos < c->len && c->s[c->pos] == '.') {
        c->pos++;
        if (c->pos >= c->len || !isdigit((unsigned char)c->s[c->pos])) return false;
        while (c->pos < c->len && isdigit((unsigned char)c->s[c->pos])) c->pos++;
    }

    if (c->pos < c->len && (c->s[c->pos] == 'e' || c->s[c->pos] == 'E')) {
        c->pos++;
        if (c->pos < c->len && (c->s[c->pos] == '+' || c->s[c->pos] == '-')) c->pos++;
        if (c->pos >= c->len || !isdigit((unsigned char)c->s[c->pos])) return false;
        while (c->pos < c->len && isdigit((unsigned char)c->s[c->pos])) c->pos++;
    }

    if (out) {
        out->type = WR_JSON_NUMBER;
        out->start = c->s + start;
        out->len = c->pos - start;
    }
    return true;
}

static bool parse_array_slice(json_cur_t *c, wr_json_val_t *out) {
    if (c->depth >= WR_JSON_MAX_DEPTH) return false;
    size_t start = c->pos;
    c->pos++; /* '[' */
    c->depth++;

    skip_ws(c);
    if (c->pos < c->len && c->s[c->pos] == ']') {
        c->pos++;
        c->depth--;
        if (out) {
            out->type = WR_JSON_ARRAY;
            out->start = c->s + start;
            out->len = c->pos - start;
        }
        return true;
    }

    for (;;) {
        skip_ws(c);
        if (!parse_value(c, NULL)) return false;
        skip_ws(c);
        if (c->pos >= c->len) return false;
        if (c->s[c->pos] == ']') {
            c->pos++;
            break;
        }
        if (c->s[c->pos] != ',') return false;
        c->pos++;
    }

    c->depth--;
    if (out) {
        out->type = WR_JSON_ARRAY;
        out->start = c->s + start;
        out->len = c->pos - start;
    }
    return true;
}

static bool parse_object_slice(json_cur_t *c, wr_json_val_t *out) {
    if (c->depth >= WR_JSON_MAX_DEPTH) return false;
    size_t start = c->pos;
    c->pos++; /* '{' */
    c->depth++;

    skip_ws(c);
    if (c->pos < c->len && c->s[c->pos] == '}') {
        c->pos++;
        c->depth--;
        if (out) {
            out->type = WR_JSON_OBJECT;
            out->start = c->s + start;
            out->len = c->pos - start;
        }
        return true;
    }

    for (;;) {
        skip_ws(c);
        if (!parse_string_slice(c, NULL)) return false;
        skip_ws(c);
        if (c->pos >= c->len || c->s[c->pos] != ':') return false;
        c->pos++;
        skip_ws(c);
        if (!parse_value(c, NULL)) return false;
        skip_ws(c);
        if (c->pos >= c->len) return false;
        if (c->s[c->pos] == '}') {
            c->pos++;
            break;
        }
        if (c->s[c->pos] != ',') return false;
        c->pos++;
    }

    c->depth--;
    if (out) {
        out->type = WR_JSON_OBJECT;
        out->start = c->s + start;
        out->len = c->pos - start;
    }
    return true;
}

static bool parse_value(json_cur_t *c, wr_json_val_t *out) {
    skip_ws(c);
    if (c->pos >= c->len) return false;
    char ch = c->s[c->pos];

    if (ch == '"') return parse_string_slice(c, out);
    if (ch == '{') return parse_object_slice(c, out);
    if (ch == '[') return parse_array_slice(c, out);
    if (ch == '-' || isdigit((unsigned char)ch)) return parse_number_slice(c, out);

    if (c->len - c->pos >= 4 && memcmp(c->s + c->pos, "true", 4) == 0) {
        if (out) {
            out->type = WR_JSON_BOOL;
            out->start = c->s + c->pos;
            out->len = 4;
        }
        c->pos += 4;
        return true;
    }
    if (c->len - c->pos >= 5 && memcmp(c->s + c->pos, "false", 5) == 0) {
        if (out) {
            out->type = WR_JSON_BOOL;
            out->start = c->s + c->pos;
            out->len = 5;
        }
        c->pos += 5;
        return true;
    }
    if (c->len - c->pos >= 4 && memcmp(c->s + c->pos, "null", 4) == 0) {
        if (out) {
            out->type = WR_JSON_NULL;
            out->start = c->s + c->pos;
            out->len = 4;
        }
        c->pos += 4;
        return true;
    }
    return false;
}

bool wr_json_parse_root(const char *json, size_t len, wr_json_val_t *out) {
    if (!json || !out) return false;
    json_cur_t c = { json, len, 0, 0 };
    if (!parse_value(&c, out)) return false;
    skip_ws(&c);
    return c.pos == c.len;
}

/* ============================================================================
 * UTF-8 Encoding & String Unescaping
 * ========================================================================== */

static int hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static bool parse_hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        int n = hex_nibble(p[i]);
        if (n < 0) return false;
        v = (v << 4) | (uint32_t)n;
    }
    *out = v;
    return true;
}

static size_t encode_utf8(uint32_t cp, char out[4]) {
    if (cp <= 0x7Fu) {
        out[0] = (char)cp;
        return 1;
    } else if (cp <= 0x7FFu) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    } else if (cp <= 0xFFFFu) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    } else if (cp <= 0x10FFFFu) {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return 0;
}

static bool unescape_string(const char *src, size_t len, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return false;
    size_t o = 0;
    size_t i = 0;

    while (i < len) {
        char ch = src[i++];
        if (ch != '\\') {
            if (o + 1 < out_cap) out[o++] = ch;
            continue;
        }
        if (i >= len) break;
        char esc = src[i++];
        char emit[4];
        size_t emit_len = 1;

        switch (esc) {
            case '"':  emit[0] = '"';  break;
            case '\\': emit[0] = '\\'; break;
            case '/':  emit[0] = '/';  break;
            case 'b':  emit[0] = '\b'; break;
            case 'f':  emit[0] = '\f'; break;
            case 'n':  emit[0] = '\n'; break;
            case 'r':  emit[0] = '\r'; break;
            case 't':  emit[0] = '\t'; break;
            case 'u': {
                if (i + 4 > len) return false;
                uint32_t cp = 0;
                if (!parse_hex4(src + i, &cp)) return false;
                i += 4;
                /* UTF-16 surrogate pair */
                if (cp >= 0xD800u && cp <= 0xDBFFu && i + 6 <= len &&
                    src[i] == '\\' && src[i + 1] == 'u') {
                    uint32_t low = 0;
                    if (parse_hex4(src + i + 2, &low) && low >= 0xDC00u && low <= 0xDFFFu) {
                        i += 6;
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    }
                }
                emit_len = encode_utf8(cp, emit);
                break;
            }
            default:
                emit[0] = esc;
                break;
        }

        if (o + emit_len < out_cap) {
            memcpy(out + o, emit, emit_len);
            o += emit_len;
        }
    }

    out[o] = '\0';
    return true;
}

/* ============================================================================
 * Object / Array / Scalar Accessors
 * ========================================================================== */

bool wr_json_obj_get(const wr_json_val_t *obj, const char *key, wr_json_val_t *out) {
    if (!obj || obj->type != WR_JSON_OBJECT || !key || !out) return false;
    size_t key_len = strlen(key);

    json_cur_t c = { obj->start, obj->len, 1, 0 }; /* skip '{' */
    skip_ws(&c);
    if (c.pos < c.len && c.s[c.pos] == '}') return false;

    while (c.pos < c.len) {
        skip_ws(&c);
        wr_json_val_t k;
        if (!parse_string_slice(&c, &k)) return false;
        skip_ws(&c);
        if (c.pos >= c.len || c.s[c.pos] != ':') return false;
        c.pos++;
        skip_ws(&c);

        wr_json_val_t v;
        if (!parse_value(&c, &v)) return false;

        bool match = false;
        if (memchr(k.start, '\\', k.len) == NULL) {
            match = (k.len == key_len && memcmp(k.start, key, key_len) == 0);
        } else {
            char unesc[128];
            if (unescape_string(k.start, k.len, unesc, sizeof(unesc))) {
                match = (strcmp(unesc, key) == 0);
            }
        }
        if (match) {
            *out = v;
            return true;
        }

        skip_ws(&c);
        if (c.pos >= c.len || c.s[c.pos] == '}') break;
        if (c.s[c.pos] != ',') return false;
        c.pos++;
    }
    return false;
}

bool wr_json_get_str(const wr_json_val_t *val, char *out, size_t out_cap) {
    if (!val || !out || out_cap == 0) return false;
    if (val->type == WR_JSON_STRING) {
        return unescape_string(val->start, val->len, out, out_cap);
    }
    if (val->type == WR_JSON_NUMBER) {
        size_t n = (val->len < out_cap - 1) ? val->len : (out_cap - 1);
        memcpy(out, val->start, n);
        out[n] = '\0';
        return true;
    }
    return false;
}

bool wr_json_get_i64(const wr_json_val_t *val, int64_t *out) {
    if (!val || !out) return false;
    if (val->type != WR_JSON_NUMBER && val->type != WR_JSON_STRING) return false;

    char buf[64];
    if (val->len == 0 || val->len >= sizeof(buf)) return false;
    memcpy(buf, val->start, val->len);
    buf[val->len] = '\0';

    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf) return false;
    *out = (int64_t)v;
    return true;
}

bool wr_json_get_i32(const wr_json_val_t *val, int32_t *out) {
    int64_t v = 0;
    if (!wr_json_get_i64(val, &v)) return false;
    *out = (int32_t)v;
    return true;
}

bool wr_json_get_bool(const wr_json_val_t *val, bool *out) {
    if (!val || !out) return false;
    if (val->type == WR_JSON_BOOL) {
        *out = (val->len == 4 && memcmp(val->start, "true", 4) == 0);
        return true;
    }
    if (val->type == WR_JSON_NUMBER) {
        int64_t v = 0;
        if (!wr_json_get_i64(val, &v)) return false;
        *out = (v != 0);
        return true;
    }
    return false;
}

bool wr_json_array_foreach(const wr_json_val_t *arr, wr_json_array_cb cb, void *user_ctx) {
    if (!arr || arr->type != WR_JSON_ARRAY || !cb) return false;
    json_cur_t c = { arr->start, arr->len, 1, 0 }; /* skip '[' */
    skip_ws(&c);
    if (c.pos < c.len && c.s[c.pos] == ']') return true;

    size_t idx = 0;
    while (c.pos < c.len) {
        skip_ws(&c);
        wr_json_val_t elem;
        if (!parse_value(&c, &elem)) return false;
        if (!cb(&elem, idx++, user_ctx)) return false;

        skip_ws(&c);
        if (c.pos >= c.len || c.s[c.pos] == ']') break;
        if (c.s[c.pos] != ',') return false;
        c.pos++;
    }
    return true;
}

/* ============================================================================
 * JSON Writer Helper
 * ========================================================================== */

bool wr_json_write_escaped_str(wr_buf_t *b, const char *s) {
    if (!s) s = "";
    if (!wr_buf_append_ch(b, '"')) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        unsigned char ch = *p;
        switch (ch) {
            case '"':  if (!wr_buf_append_str(b, "\\\"")) return false; break;
            case '\\': if (!wr_buf_append_str(b, "\\\\")) return false; break;
            case '\b': if (!wr_buf_append_str(b, "\\b"))  return false; break;
            case '\f': if (!wr_buf_append_str(b, "\\f"))  return false; break;
            case '\n': if (!wr_buf_append_str(b, "\\n"))  return false; break;
            case '\r': if (!wr_buf_append_str(b, "\\r"))  return false; break;
            case '\t': if (!wr_buf_append_str(b, "\\t"))  return false; break;
            default:
                if (ch < 0x20u) {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)ch);
                    if (!wr_buf_append_str(b, esc)) return false;
                } else {
                    if (!wr_buf_append_ch(b, (char)ch)) return false;
                }
                break;
        }
    }
    return wr_buf_append_ch(b, '"');
}
