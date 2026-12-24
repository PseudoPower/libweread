#include "wr_internal.h"

#include <ctype.h>
#include <stdlib.h>

enum {
    XH_TEXT = 0,
    XH_TAG_START,
    XH_TAG_NAME,
    XH_TAG_ATTR,
    XH_TAG_QUOTE_S,
    XH_TAG_QUOTE_D,
    XH_BANG,
    XH_COMMENT_DASH1,
    XH_COMMENT_BODY,
    XH_COMMENT_END1,
    XH_COMMENT_END2,
    XH_ENTITY
};

static bool emit_raw(wr_xhtml_cleaner_t *c, const char *s, size_t n) {
    if (c->aborted || n == 0) return !c->aborted;
    if (!c->on_text) return true;
    if (!c->on_text((const uint8_t *)s, n, c->user_ctx)) {
        c->aborted = true;
        return false;
    }
    c->emitted_any = true;
    return true;
}

static bool flush_pending_ws(wr_xhtml_cleaner_t *c) {
    if (!c->emitted_any) {
        c->pending_newlines = 0;
        c->pending_space = false;
        return true;
    }
    if (c->pending_newlines > 0) {
        const char *nl = (c->pending_newlines >= 2) ? "\n\n" : "\n";
        size_t n = (c->pending_newlines >= 2) ? 2 : 1;
        c->pending_newlines = 0;
        c->pending_space = false;
        return emit_raw(c, nl, n);
    }
    if (c->pending_space) {
        c->pending_space = false;
        return emit_raw(c, " ", 1);
    }
    return true;
}

static bool emit_text_bytes(wr_xhtml_cleaner_t *c, const char *s, size_t n) {
    if (c->skip_depth > 0 || n == 0) return true;
    if (!flush_pending_ws(c)) return false;
    return emit_raw(c, s, n);
}

static void request_newlines(wr_xhtml_cleaner_t *c, int count) {
    if (!c->emitted_any) return;
    if (count > c->pending_newlines) {
        c->pending_newlines = count;
    }
    c->pending_space = false;
}

static bool is_skip_tag(const char *tag) {
    return wr_strcasecmp(tag, "head") == 0 ||
           wr_strcasecmp(tag, "style") == 0 ||
           wr_strcasecmp(tag, "script") == 0 ||
           wr_strcasecmp(tag, "svg") == 0;
}

static int tag_newline_count(const char *tag, bool is_closing) {
    if (wr_strcasecmp(tag, "br") == 0) return 1;
    if (wr_strcasecmp(tag, "hr") == 0) return 2;

    bool is_para = (wr_strcasecmp(tag, "p") == 0 ||
                    wr_strcasecmp(tag, "div") == 0 ||
                    wr_strcasecmp(tag, "blockquote") == 0 ||
                    wr_strcasecmp(tag, "section") == 0 ||
                    wr_strcasecmp(tag, "article") == 0 ||
                    wr_strcasecmp(tag, "pre") == 0 ||
                    wr_strcasecmp(tag, "h1") == 0 ||
                    wr_strcasecmp(tag, "h2") == 0 ||
                    wr_strcasecmp(tag, "h3") == 0 ||
                    wr_strcasecmp(tag, "h4") == 0 ||
                    wr_strcasecmp(tag, "h5") == 0 ||
                    wr_strcasecmp(tag, "h6") == 0);
    if (is_para) return 2;

    bool is_line = (wr_strcasecmp(tag, "li") == 0 ||
                    wr_strcasecmp(tag, "tr") == 0 ||
                    wr_strcasecmp(tag, "dt") == 0 ||
                    wr_strcasecmp(tag, "dd") == 0);
    if (is_line) return is_closing ? 1 : 1;

    return 0;
}

static bool image_tag(wr_xhtml_cleaner_t *c) {
    if (!c->elements || c->is_closing_tag) return false;
    c->tag_buf[c->tag_len] = 0;
    return (c->skip_depth == 0 && !strcmp(c->tag_buf, "img")) ||
           ((c->skip_depth == 0 || !strcmp(c->skip_tag, "svg")) && !strcmp(c->tag_buf, "image"));
}

static void handle_tag_complete(wr_xhtml_cleaner_t *c) {
    c->tag_buf[c->tag_len] = '\0';
    if (c->tag_len == 0) return;
    if (image_tag(c)) {
        if (!wr_elements_image(c->elements, !strcmp(c->tag_buf, "image"))) c->aborted = true;
        return;
    }

    if (c->skip_depth > 0) {
        if (c->is_closing_tag && wr_strcasecmp(c->tag_buf, c->skip_tag) == 0) {
            c->skip_depth--;
            if (c->skip_depth == 0) c->skip_tag[0] = '\0';
        } else if (!c->is_closing_tag && wr_strcasecmp(c->tag_buf, c->skip_tag) == 0) {
            c->skip_depth++;
        }
        return;
    }

    if (!c->is_closing_tag && is_skip_tag(c->tag_buf)) {
        c->skip_depth = 1;
        size_t n = strlen(c->tag_buf);
        if (n >= sizeof(c->skip_tag)) n = sizeof(c->skip_tag) - 1;
        memcpy(c->skip_tag, c->tag_buf, n);
        c->skip_tag[n] = '\0';
        return;
    }

    int nl = tag_newline_count(c->tag_buf, c->is_closing_tag);
    if (nl > 0) {
        if (c->elements && !wr_elements_boundary(c->elements, c->tag_buf, c->is_closing_tag)) {
            c->aborted = true;
            return;
        }
        request_newlines(c, nl);
    }
}

size_t wr_encode_utf8(uint32_t cp, char out[4]) {
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xd800u && cp <= 0xdfffu)) return 0;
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
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

static bool handle_entity_complete(wr_xhtml_cleaner_t *c) {
    c->entity_buf[c->entity_len] = '\0';
    if (c->skip_depth > 0) return true;

    const char *e = c->entity_buf;
    if (e[0] == '#') {
        unsigned long cp = 0;
        char *end = NULL;
        if (e[1] == 'x' || e[1] == 'X') {
            cp = strtoul(e + 2, &end, 16);
        } else {
            cp = strtoul(e + 1, &end, 10);
        }
        if (end && *end == '\0' && cp > 0 && cp <= 0x10FFFFu) {
            char utf8[4];
            size_t n = wr_encode_utf8((uint32_t)cp, utf8);
            if (cp == '\n' && c->elements && !wr_elements_boundary(c->elements, "br", false)) {
                c->aborted = true;
                return false;
            }
            if (n > 0) return emit_text_bytes(c, utf8, n);
        }
    } else if (strcmp(e, "amp") == 0)    { return emit_text_bytes(c, "&", 1); }
    else if (strcmp(e, "lt") == 0)       { return emit_text_bytes(c, "<", 1); }
    else if (strcmp(e, "gt") == 0)       { return emit_text_bytes(c, ">", 1); }
    else if (strcmp(e, "quot") == 0)     { return emit_text_bytes(c, "\"", 1); }
    else if (strcmp(e, "apos") == 0)     { return emit_text_bytes(c, "'", 1); }
    else if (strcmp(e, "nbsp") == 0)     {
        if (c->emitted_any && c->pending_newlines == 0) c->pending_space = true;
        return true;
    }
    else if (strcmp(e, "mdash") == 0)    { return emit_text_bytes(c, "\xE2\x80\x94", 3); }
    else if (strcmp(e, "ndash") == 0)    { return emit_text_bytes(c, "\xE2\x80\x93", 3); }
    else if (strcmp(e, "hellip") == 0)   { return emit_text_bytes(c, "\xE2\x80\xA6", 3); }
    else if (strcmp(e, "ldquo") == 0)    { return emit_text_bytes(c, "\xE2\x80\x9C", 3); }
    else if (strcmp(e, "rdquo") == 0)    { return emit_text_bytes(c, "\xE2\x80\x9D", 3); }
    else if (strcmp(e, "lsquo") == 0)    { return emit_text_bytes(c, "\xE2\x80\x98", 3); }
    else if (strcmp(e, "rsquo") == 0)    { return emit_text_bytes(c, "\xE2\x80\x99", 3); }
    else if (strcmp(e, "middot") == 0)   { return emit_text_bytes(c, "\xC2\xB7", 2); }
    else if (strcmp(e, "copy") == 0)     { return emit_text_bytes(c, "\xC2\xA9", 2); }

    /* Unknown entity: emit verbatim */
    if (!emit_text_bytes(c, "&", 1)) return false;
    if (c->entity_len > 0 && !emit_text_bytes(c, c->entity_buf, c->entity_len)) return false;
    return emit_text_bytes(c, ";", 1);
}

void wr_xhtml_cleaner_init(wr_xhtml_cleaner_t *cleaner, wr_data_cb on_text, void *user_ctx) {
    memset(cleaner, 0, sizeof(*cleaner));
    cleaner->state = XH_TEXT;
    cleaner->on_text = on_text;
    cleaner->user_ctx = user_ctx;
}

bool wr_xhtml_cleaner_feed(wr_xhtml_cleaner_t *c, const uint8_t *data, size_t len) {
    if (!c || (!data && len > 0)) return false;
    if (c->aborted) return false;

    for (size_t i = 0; i < len; ++i) {
        if (c->aborted) return false;
        unsigned char ch = data[i];

        if ((c->state == XH_TAG_ATTR || c->state == XH_TAG_QUOTE_S || c->state == XH_TAG_QUOTE_D) &&
            !(ch == '>' && c->state == XH_TAG_ATTR) && image_tag(c)) wr_elements_attr(c->elements, ch);

        switch (c->state) {
            case XH_TEXT:
                if (ch == '<') {
                    c->state = XH_TAG_START;
                    c->tag_len = 0;
                    c->is_closing_tag = false;
                } else if (ch == '&') {
                    c->state = XH_ENTITY;
                    c->entity_len = 0;
                } else if (c->skip_depth == 0) {
                    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                        if (c->emitted_any && c->pending_newlines == 0) {
                            c->pending_space = true;
                        }
                    } else {
                        char byte = (char)ch;
                        if (!emit_text_bytes(c, &byte, 1)) return false;
                    }
                }
                break;

            case XH_TAG_START:
                if (ch == '/') {
                    c->is_closing_tag = true;
                    c->state = XH_TAG_NAME;
                } else if (ch == '!') {
                    c->state = XH_BANG;
                } else if (ch == '?') {
                    /* <?xml ... ?> processing instruction */
                    c->state = XH_TAG_ATTR;
                } else if (ch == '>') {
                    c->state = XH_TEXT;
                } else if (isalpha(ch)) {
                    c->tag_buf[0] = (char)tolower(ch);
                    c->tag_len = 1;
                    c->state = XH_TAG_NAME;
                } else {
                    c->state = XH_TAG_ATTR;
                }
                break;

            case XH_TAG_NAME:
                if (ch == '>') {
                    handle_tag_complete(c);
                    c->state = XH_TEXT;
                } else if (isalnum(ch) || ch == '-' || ch == '_' || ch == ':') {
                    if (c->tag_len + 1 < sizeof(c->tag_buf)) {
                        c->tag_buf[c->tag_len++] = (char)tolower(ch);
                    }
                } else if (ch == '/' || isspace(ch)) {
                    c->state = XH_TAG_ATTR;
                } else {
                    c->state = XH_TAG_ATTR;
                }
                break;

            case XH_TAG_ATTR:
                if (ch == '>') {
                    handle_tag_complete(c);
                    c->state = XH_TEXT;
                } else if (ch == '\'') {
                    c->state = XH_TAG_QUOTE_S;
                } else if (ch == '"') {
                    c->state = XH_TAG_QUOTE_D;
                }
                break;

            case XH_TAG_QUOTE_S:
                if (ch == '\'') c->state = XH_TAG_ATTR;
                break;

            case XH_TAG_QUOTE_D:
                if (ch == '"') c->state = XH_TAG_ATTR;
                break;

            case XH_BANG:
                if (ch == '-') {
                    c->state = XH_COMMENT_DASH1;
                } else if (ch == '>') {
                    c->state = XH_TEXT;
                } else {
                    /* <!DOCTYPE ...> */
                    c->state = XH_TAG_ATTR;
                }
                break;

            case XH_COMMENT_DASH1:
                if (ch == '-') {
                    c->state = XH_COMMENT_BODY;
                } else if (ch == '>') {
                    c->state = XH_TEXT;
                } else {
                    c->state = XH_TAG_ATTR;
                }
                break;

            case XH_COMMENT_BODY:
                if (ch == '-') c->state = XH_COMMENT_END1;
                break;

            case XH_COMMENT_END1:
                if (ch == '-') c->state = XH_COMMENT_END2;
                else c->state = XH_COMMENT_BODY;
                break;

            case XH_COMMENT_END2:
                if (ch == '>') c->state = XH_TEXT;
                else if (ch != '-') c->state = XH_COMMENT_BODY;
                break;

            case XH_ENTITY:
                if (ch == ';') {
                    if (!handle_entity_complete(c)) return false;
                    c->state = XH_TEXT;
                } else if (c->entity_len + 1 < sizeof(c->entity_buf) &&
                           (isalnum(ch) || ch == '#')) {
                    c->entity_buf[c->entity_len++] = (char)ch;
                } else {
                    /* Malformed entity: emit literally and reprocess ch */
                    if (c->skip_depth == 0) {
                        if (!emit_text_bytes(c, "&", 1)) return false;
                        if (c->entity_len > 0 &&
                            !emit_text_bytes(c, c->entity_buf, c->entity_len)) {
                            return false;
                        }
                    }
                    c->state = XH_TEXT;
                    i--; /* reprocess current byte */
                }
                break;

            default:
                c->state = XH_TEXT;
                break;
        }
    }
    return !c->aborted;
}

bool wr_xhtml_cleaner_finish(wr_xhtml_cleaner_t *c) {
    if (!c) return false;
    if (c->aborted) return false;
    if (c->state == XH_ENTITY && c->skip_depth == 0) {
        if (!emit_text_bytes(c, "&", 1)) return false;
        if (c->entity_len > 0 && !emit_text_bytes(c, c->entity_buf, c->entity_len)) return false;
    }
    c->state = XH_TEXT;
    return !c->aborted;
}
