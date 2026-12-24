#include "wr_internal.h"

#include <ctype.h>
#include <stdlib.h>

/* The cleaner may output single bytes. Coalesce adjacent text into ranges
 * and never retain a pointer into the input archive between callbacks. */
static bool emit(wr_elements_t *s, const wr_element_t *e) {
    return !s->cb || s->cb(e, s->ctx);
}

static bool open_block(wr_elements_t *s) {
    if (s->in_block) return true;
    s->in_block = true;
    return emit(s, &(wr_element_t){
        .type = s->heading ? WR_ELEMENT_HEADING : WR_ELEMENT_PARAGRAPH_BEGIN,
        .level = s->heading, .offset = s->offset
    });
}

static bool flush_text(wr_elements_t *s) {
    if (!s->text_len) return true;
    size_t n = s->text_len;
    s->text_len = 0;
    return emit(s, &(wr_element_t){
        .type = WR_ELEMENT_TEXT, .offset = s->offset - n, .length = n
    });
}

static bool close_block(wr_elements_t *s) {
    if (!flush_text(s)) return false;
    if (!s->in_block) return true;
    s->in_block = false;
    return emit(s, &(wr_element_t){.type = WR_ELEMENT_PARAGRAPH_END, .offset = s->offset});
}

bool wr_elements_text(wr_elements_t *s, const uint8_t *data, size_t n) {
    if (!s->cb) {
        s->offset += n;
        return true;
    }
    /* Deferred separators in the plain text stream belong to neither block.
     * Actual breaks have an explicit element at the corresponding tag. */
    if (n && data[0] == '\n') {
        if (!flush_text(s)) return false;
    } else if (n) {
        if (!open_block(s)) return false;
        s->text_len += n;
    }
    s->offset += n;
    return true;
}

bool wr_elements_boundary(wr_elements_t *s, const char *tag, bool closing) {
    if (!s->cb) return true;
    if (!strcmp(tag, "br")) {
        if (closing) return true;
        return open_block(s) && flush_text(s) &&
               emit(s, &(wr_element_t){.type = WR_ELEMENT_LINE_BREAK, .offset = s->offset});
    }
    if (!close_block(s)) return false;
    s->heading = !closing && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6' && !tag[2]
                     ? tag[1] - '0' : 0;
    return true;
}

void wr_elements_attr(wr_elements_t *s, unsigned char ch) {
    if (s->nattrs + 1 < sizeof(s->attrs)) s->attrs[s->nattrs++] = (char)ch;
    else s->overflow = true;
}

static bool has_class(const char *classes, const char *name) {
    const size_t n = strlen(name);
    while (classes && *classes) {
        classes += strspn(classes, " \r\n\t\f");
        size_t len = strcspn(classes, " \r\n\t\f");
        if (len == n && !memcmp(classes, name, n)) return true;
        classes += len;
    }
    return false;
}

/* Decode XML entities once, in place. Attribute values are always plain data. */
static void unescape(char *p) {
    if (!p) return;
    char *out = p;
    while (*p) {
        if (*p != '&') { *out++ = *p++; continue; }
        if (!strncmp(p, "&amp;", 5)) { *out++ = '&'; p += 5; }
        else if (!strncmp(p, "&quot;", 6)) { *out++ = '"'; p += 6; }
        else if (!strncmp(p, "&apos;", 6)) { *out++ = '\''; p += 6; }
        else if (!strncmp(p, "&lt;", 4)) { *out++ = '<'; p += 4; }
        else if (!strncmp(p, "&gt;", 4)) { *out++ = '>'; p += 4; }
        else if (!strncmp(p, "&nbsp;", 6)) { *out++ = ' '; p += 6; }
        else if (p[1] == '#') {
            bool hex = p[2] == 'x' || p[2] == 'X';
            char *end, *num = p + (hex ? 3 : 2);
            unsigned long cp = strtoul(num, &end, hex ? 16 : 10);
            size_t n = 0;
            if (end != num && *end == ';' && cp <= 0x10ffff)
                n = wr_encode_utf8((uint32_t)cp, out);
            if (!n) { *out++ = *p++; continue; }
            out += n;
            p = end + 1;
        } else *out++ = *p++;
    }
    *out = 0;
}

static char *trim(char *p) {
    while (isspace((unsigned char)*p)) ++p;
    size_t n = strlen(p);
    while (n && isspace((unsigned char)p[n - 1])) p[--n] = 0;
    return p;
}

/* Read only dimension hints. Never pass arbitrary CSS to a renderer. */
static void sizes(char *style, char **width, char **height) {
    while (style && *style) {
        char *field = style;
        style = strchr(field, ';');
        if (style) *style++ = 0;
        char *v = strchr(field, ':');
        if (!v) continue;
        *v++ = 0;
        field = trim(field);
        if (!wr_strcasecmp(field, "width")) *width = trim(v);
        if (!wr_strcasecmp(field, "height")) *height = trim(v);
    }
}

bool wr_elements_image(wr_elements_t *s, bool svg) {
    char *p = s->attrs;
    p[s->nattrs] = 0;
    s->nattrs = 0;
    if (s->overflow) { s->overflow = false; s->lost_resource = true; return true; }
    char *src = NULL, *lazy = NULL, *href = NULL, *alt = NULL, *classes = NULL;
    char *width = NULL, *height = NULL, *style = NULL;
    while (*p) {
        p += strspn(p, " \r\n\t/");
        if (!*p) break;
        char *name = p;
        p += strcspn(p, " \r\n\t=");
        char *end = p;
        p += strspn(p, " \r\n\t");
        if (*p != '=') continue;
        *end = 0;
        p++;
        p += strspn(p, " \r\n\t");
        char quote = (*p == '\'' || *p == '"') ? *p++ : 0;
        char *v = p;
        if (quote) { while (*p && *p != quote) p++; }
        else p += strcspn(p, " \r\n\t");
        if (*p) *p++ = 0;
        unescape(v);
        if (!wr_strcasecmp(name, "src")) src = v;
        else if (!wr_strcasecmp(name, "data-src")) lazy = v;
        else if (!wr_strcasecmp(name, "xlink:href") || (svg && !wr_strcasecmp(name, "href"))) href = v;
        else if (!wr_strcasecmp(name, "alt")) alt = v;
        else if (!wr_strcasecmp(name, "class")) classes = v;
        else if (!wr_strcasecmp(name, "width")) width = v;
        else if (!wr_strcasecmp(name, "height")) height = v;
        else if (!wr_strcasecmp(name, "style")) style = v;
    }
    if (!src || !*src) src = lazy && *lazy ? lazy : href;
    sizes(style, &width, &height);
    wr_element_t e = {.offset = s->offset, .class_name = classes, .width = width, .height = height};
    if (s->cb && has_class(classes, "qqreader-footnote")) {
        e.type = WR_ELEMENT_FOOTNOTE;
        e.note = alt ? alt : "";
    } else {
        if (!src || !*src || !wr_images_register(s->images, src, alt, e.offset, &e.image_index)) {
            s->lost_resource = true;
            return true;
        }
        if (!s->cb) return true;
        e.alt = alt;
        e.type = has_class(classes, "s-pic") ? WR_ELEMENT_INLINE_IMAGE : WR_ELEMENT_IMAGE;
    }
    if (e.type == WR_ELEMENT_IMAGE) return close_block(s) && emit(s, &e);
    return open_block(s) && flush_text(s) && emit(s, &e);
}
