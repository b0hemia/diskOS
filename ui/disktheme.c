/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "disktheme.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    FILE_LIMIT = 2 * 1024 * 1024, JSON_LIMIT = 128 * 1024, TOKEN_LIMIT = 8192,
    DEPTH_LIMIT = 12, STRING_LIMIT = 160, IMAGE_LIMIT = 8, PIXEL_LIMIT = 360,
    IMAGE_BYTES = 512 * 1024, IMAGES_BYTES = 1024 * 1024,
    DECODED_LIMIT = 2 * 1024 * 1024, MODEL_LIMIT = 64 * 1024
};

typedef uint16_t index_t;
#define NONE UINT16_MAX
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

enum json_kind { J_OBJECT, J_ARRAY, J_KEY, J_STRING, J_INT, J_REAL, J_BOOL, J_NULL };
enum { PNG_STRING = 1 };

typedef struct {
    uint32_t start, end;
    int32_t number;
    index_t next;
    uint8_t kind, flags;
} token_t;

typedef struct {
    const char *key, *text;
    int32_t number;
    uint16_t next;
    uint8_t kind;
} node_t;

typedef struct {
    token_t tokens[TOKEN_LIMIT];
    /* Only the container type is needed below the last recorded token. */
    uint8_t arrays[(FILE_LIMIT + 7) / 8];
    uint16_t keys[2 * TOKEN_LIMIT];
} workspace_t;

struct disktheme {
    disktheme_allocator_t allocator;
    uint16_t nodes, assets;
    disktheme_asset_t asset[IMAGE_LIMIT];
    node_t node[];
};

typedef struct {
    const unsigned char *data;
    size_t length, pos, payload;
    unsigned count, depth, max_depth;
    index_t frames[DEPTH_LIMIT];
    bool assets_key, png_key;
    workspace_t *work;
    disktheme_finding_t *error;
    disktheme_note_fn note;
    void *note_context;
    disktheme_code_t code;
    unsigned phase;
    bool builtin;
} reader_t;

static const char *const code_names[] = {
    "OK", "E-FILE", "E-TEXT", "E-JSON", "E-LIMIT", "E-FORMAT", "E-NEWER",
    "E-ID", "E-KEY-UNKNOWN", "E-KEY-DUP", "E-KEY-MISSING", "E-TYPE",
    "E-RANGE", "E-ENUM", "E-REF", "E-FONT", "E-COMPAT", "E-ASSET",
    "E-GEOMETRY", "E-RESOURCE", "W-CONTRAST", "W-CONTRAST-COMPONENT",
    "W-IMAGE-TEXT", "W-TARGET", "W-FONT-COVERAGE", "W-LICENSE",
    "W-ASSET-UNUSED", "W-MIXED-FACES"
};

const char *disktheme_code_name(disktheme_code_t code)
{
    return (unsigned)code < COUNT(code_names) ? code_names[code] : "E-UNKNOWN";
}

static const char *const error_text[] = {
    "", "cannot read theme bytes", "expected printable ASCII in UTF-8", "invalid JSON",
    "limit exceeded", "expected diskos.theme version 1", "theme needs a newer diskOS",
    "invalid or reserved theme id", "unknown key", "duplicate key", "missing key",
    "wrong value type", "value outside allowed bounds", "unknown value", "invalid reference",
    "face has clock glyphs only", "incompatible selection", "invalid PNG asset",
    "touch target is clipped", "theme allocation failed"
};

static void finding(disktheme_finding_t *out, disktheme_code_t code, const char *path,
                    const char *message)
{
    out->code = code;
    snprintf(out->path, sizeof(out->path), "%s", *path ? path : "$");
    snprintf(out->message, sizeof(out->message), "%.120s: %.132s", out->path, message);
}

static void fail(reader_t *r, disktheme_code_t code, const char *path, const char *message)
{
    unsigned phase = code == DT_E_KEY_UNKNOWN || code == DT_E_KEY_MISSING || code == DT_E_TYPE
                   ? 0 : code == DT_E_ASSET ? 2 : 1;
    if (r->code && phase >= r->phase)
        return;
    r->code = code;
    r->phase = phase;
    if (r->error)
        finding(r->error, code, path, message ? message : error_text[code]);
}

static void warn(reader_t *r, disktheme_code_t code, const char *path, const char *message)
{
    if (r->note) {
        disktheme_finding_t note = {0};
        finding(&note, code, path, message);
        r->note(r->note_context, &note);
    }
}

static bool owns(const char *s, unsigned char c)
{
    return c && strchr(s, c);
}

static bool digit(unsigned char c) { return c >= '0' && c <= '9'; }
static bool lower(unsigned char c) { return c >= 'a' && c <= 'z'; }
static bool upper(unsigned char c) { return c >= 'A' && c <= 'Z'; }

static int hex(unsigned char c)
{
    if (digit(c)) return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool text_ok(const unsigned char *p, size_t n)
{
    if (n >= 3 && !memcmp(p, "\xef\xbb\xbf", 3))
        return false;
    for (size_t i = 0; i < n;) {
        unsigned c = p[i++];
        if (!c) return false;
        if (c < 128) continue;
        unsigned extra, lo = 0x80, hi = 0xbf;
        if (c >= 0xc2 && c <= 0xdf) {
            extra = 1;
        } else if (c >= 0xe0 && c <= 0xef) {
            extra = 2;
            if (c == 0xe0) lo = 0xa0;
            if (c == 0xed) hi = 0x9f;
        } else if (c >= 0xf0 && c <= 0xf4) {
            extra = 3;
            if (c == 0xf0) lo = 0x90;
            if (c == 0xf4) hi = 0x8f;
        } else {
            return false;
        }
        if (extra > n - i || p[i] < lo || p[i] > hi)
            return false;
        i++;
        while (--extra) {
            if ((p[i++] & 0xc0) != 0x80)
                return false;
        }
    }
    return true;
}

static unsigned char peek(const reader_t *r)
{
    return r->pos < r->length ? r->data[r->pos] : 0;
}

static void space(reader_t *r)
{
    while (owns(" \t\r\n", peek(r)))
        r->pos++;
}

static bool take(reader_t *r, unsigned char c)
{
    if (peek(r) != c)
        return false;
    r->pos++;
    return true;
}

static bool word(reader_t *r, const char *s)
{
    size_t n = strlen(s);
    if (n > r->length - r->pos || memcmp(r->data + r->pos, s, n))
        return false;
    r->pos += n;
    return true;
}

/* Grammar checks the span first. Consumers only need the printable ASCII subset. */
static bool scan_string(reader_t *r)
{
    while (r->pos < r->length) {
        unsigned char c = r->data[r->pos++];
        if (c == '"') return true;
        if (c < 0x20) return false;
        if (c != '\\') continue;
        c = peek(r);
        if (!c) return false;
        r->pos++;
        if (c == 'u') {
            for (unsigned i = 0; i < 4; i++) {
                if (hex(peek(r)) < 0) return false;
                r->pos++;
            }
        } else if (!owns("\"\\/bfnrt", c)) {
            return false;
        }
    }
    return false;
}

typedef struct { const unsigned char *p, *end; } span_t;

static unsigned string_char(span_t *s)
{
    unsigned c = *s->p++;
    if (c != '\\') return c;
    c = *s->p++;
    if (c == 'u') {
        c = 0;
        for (unsigned i = 0; i < 4; i++)
            c = c * 16 + (unsigned)hex(*s->p++);
        return c;
    }
    switch (c) {
    case 'b': return '\b';
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    default: return c;
    }
}

static span_t string_span(reader_t *r, token_t t)
{
    return (span_t){r->data + t.start, r->data + t.end};
}

static bool span_eq(span_t s, const char *key)
{
    while (*key && s.p < s.end) {
        if (string_char(&s) != (unsigned char)*key++) return false;
    }
    return !*key && s.p == s.end;
}

static bool scan_number(reader_t *r, token_t *t)
{
    bool negative = take(r, '-');
    int32_t number = 0;
    if (!take(r, '0')) {
        if (!digit(peek(r))) return false;
        do {
            int d = peek(r) - '0';
            number = number > (INT32_MAX - d) / 10 ? INT32_MAX : number * 10 + d;
            r->pos++;
        } while (digit(peek(r)));
    }
    t->kind = J_INT;
    t->number = negative ? -number : number;
    if (take(r, '.')) {
        t->kind = J_REAL;
        if (!digit(peek(r))) return false;
        do r->pos++; while (digit(peek(r)));
    }
    if (take(r, 'e') || take(r, 'E')) {
        t->kind = J_REAL;
        if (!take(r, '+')) take(r, '-');
        if (!digit(peek(r))) return false;
        do r->pos++; while (digit(peek(r)));
    }
    return true;
}

static index_t record(reader_t *r, token_t t)
{
    unsigned i = r->count++;
    if (i >= TOKEN_LIMIT || r->depth >= DEPTH_LIMIT)
        return NONE;
    t.next = i + 1;
    r->work->tokens[i] = t;
    return (index_t)i;
}

static bool in_array(const reader_t *r, unsigned depth)
{
    return (r->work->arrays[depth / 8] >> (depth % 8)) & 1u;
}

static void open_container(reader_t *r, index_t i, bool array)
{
    unsigned d = r->depth++;
    uint8_t bit = 1u << (d % 8);
    if (!(d % 8)) r->work->arrays[d / 8] = 0;
    if (array) r->work->arrays[d / 8] |= bit;
    else r->work->arrays[d / 8] &= (uint8_t)~bit;
    if (d < DEPTH_LIMIT) r->frames[d] = i;
}

static void close_container(reader_t *r)
{
    unsigned d = --r->depth;
    if (d < DEPTH_LIMIT && r->frames[d] != NONE)
        r->work->tokens[r->frames[d]].next = r->count <= TOKEN_LIMIT ? r->count : TOKEN_LIMIT;
    r->pos++;
}

static bool scan_json(reader_t *r)
{
    enum { VALUE, FIRST, KEY, AFTER } state = VALUE;
    space(r);
    if (peek(r) != '{') return false;
    do {
        space(r);
        unsigned char c = peek(r);
        if (!c) return false;
        if (state == FIRST || state == AFTER) {
            bool array = in_array(r, r->depth - 1);
            if (c == (array ? ']' : '}')) {
                close_container(r);
                state = AFTER;
                continue;
            }
            if (state == AFTER && !take(r, ',')) return false;
            state = array ? VALUE : KEY;
            if (c == ',') continue;
        }
        if (state == KEY) {
            if (!take(r, '"')) return false;
            token_t key = {.start = r->pos, .kind = J_KEY};
            if (!scan_string(r)) return false;
            key.end = r->pos - 1;
            record(r, key);
            if (r->depth == 1)
                r->assets_key = span_eq(string_span(r, key), "assets");
            if (r->depth == 3)
                r->png_key = span_eq(string_span(r, key), "png");
            space(r);
            if (!take(r, ':')) return false;
            state = VALUE;
            continue;
        }
        if (r->depth + 1 > r->max_depth) r->max_depth = r->depth + 1;
        token_t t = {.start = r->pos};
        state = AFTER;
        if (c == '{' || c == '[') {
            r->pos++;
            t.kind = c == '{' ? J_OBJECT : J_ARRAY;
            open_container(r, record(r, t), c == '[');
            state = FIRST;
        } else {
            if (take(r, '"')) {
                t.start++;
                t.kind = J_STRING;
                if (!scan_string(r)) return false;
                t.end = r->pos - 1;
                if (r->depth == 3 && r->assets_key && in_array(r, 1) && !in_array(r, 2) && r->png_key) {
                    t.flags = PNG_STRING;
                    r->payload += t.end - t.start;
                }
            } else if (word(r, "true") || word(r, "false")) {
                t.kind = J_BOOL;
                t.number = c == 't';
            } else if (word(r, "null")) {
                t.kind = J_NULL;
            } else if (!scan_number(r, &t)) {
                return false;
            }
            record(r, t);
        }
    } while (r->depth);
    space(r);
    return r->pos == r->length;
}

static token_t *tok(reader_t *r, index_t i) { return &r->work->tokens[i]; }

static bool is(reader_t *r, index_t i, enum json_kind kind)
{
    return i != NONE && tok(r, i)->kind == kind;
}

static void string(reader_t *r, index_t i, char out[STRING_LIMIT + 1])
{
    size_t n = 0;
    if (is(r, i, J_STRING) || is(r, i, J_KEY)) {
        span_t s = string_span(r, *tok(r, i));
        while (s.p < s.end && n < STRING_LIMIT) {
            unsigned c = string_char(&s);
            out[n++] = c >= 0x20 && c <= 0x7e ? (char)c : '?';
        }
    }
    out[n] = 0;
}

static bool eq(reader_t *r, index_t i, const char *s)
{
    return is(r, i, J_STRING) && span_eq(string_span(r, *tok(r, i)), s);
}

static index_t member(reader_t *r, index_t obj, const char *key)
{
    if (is(r, obj, J_OBJECT))
        for (index_t i = obj + 1; i < tok(r, obj)->next; i = tok(r, i + 1)->next)
            if (span_eq(string_span(r, *tok(r, i)), key))
                return i + 1;
    return NONE;
}

static unsigned children(reader_t *r, index_t arr)
{
    unsigned count = 0;
    for (index_t i = arr + 1; i < tok(r, arr)->next; i = tok(r, i)->next)
        count++;
    return count;
}

static void key_path(char out[192], const char *base, const char *key)
{
    size_t used = strlen(base);
    if (used > 190) used = 190;
    memcpy(out, base, used);
    if (used) out[used++] = '.';
    size_t n = strlen(key);
    if (n > 191 - used) n = 191 - used;
    memcpy(out + used, key, n);
    out[used + n] = 0;
}

static void item_path(char out[192], const char *base, unsigned index)
{
    snprintf(out, 192, "%s[%u]", base, index);
}

static void token_path(reader_t *r, index_t obj, index_t target, char out[192])
{
    size_t used = 0;
    out[0] = 0;
    while (obj != target) {
        bool object = is(r, obj, J_OBJECT);
        unsigned index = 0;
        index_t i = obj + 1;
        for (;;) {
            if (i >= tok(r, obj)->next) goto offset;
            index_t val = object ? i + 1 : i;
            index_t next = tok(r, val)->next;
            if (target >= next) {
                i = next;
                index++;
                continue;
            }

            char part[192];
            int n;
            if (object) {
                span_t raw = string_span(r, *tok(r, i)), s = raw;
                size_t len = 0;
                bool simple = s.p < s.end;
                while (simple && s.p < s.end) {
                    unsigned c = string_char(&s);
                    bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
                    simple = letter || c == '_' ||
                             (len && ((c >= '0' && c <= '9') || c == '-'));
                    if (len >= sizeof(part) - 1) goto offset;
                    if (simple) part[len++] = (char)c;
                }
                if (simple) {
                    if (used) {
                        if (used == 191) goto offset;
                        out[used++] = '.';
                    }
                    n = (int)len;
                } else {
                    size_t bytes = (size_t)(raw.end - raw.p);
                    if (bytes > sizeof(part) - 5) goto offset;
                    for (const unsigned char *p = raw.p; p < raw.end; p++)
                        if (*p > 0x7e) goto offset;
                    n = snprintf(part, sizeof(part), "[\"%.*s\"]",
                                 (int)bytes, (const char *)raw.p);
                }
            } else {
                n = snprintf(part, sizeof(part), "[%u]", index);
            }
            if (n < 0 || (size_t)n > 191 - used) goto offset;
            memcpy(out + used, part, (size_t)n);
            used += (size_t)n;
            out[used] = 0;
            if (target <= val) return;
            obj = val;
            break;
        }
    }
    return;

offset:
    snprintf(out, 192, "byte %zu", (size_t)tok(r, target)->start);
}

static bool check_strings(reader_t *r)
{
    index_t long_string = NONE;
    for (index_t i = 0; i < r->count; i++) {
        token_t t = *tok(r, i);
        if ((t.kind != J_STRING && t.kind != J_KEY) || (t.flags & PNG_STRING)) continue;
        span_t s = string_span(r, t);
        unsigned n = 0;
        while (s.p < s.end) {
            unsigned c = string_char(&s);
            if (c < 0x20 || c > 0x7e) {
                char path[192];
                token_path(r, 0, i, path);
                fail(r, DT_E_TEXT, path, NULL);
                return false;
            }
            n++;
        }
        if (n > STRING_LIMIT && long_string == NONE) long_string = i;
    }
    if (long_string != NONE) {
        char path[192];
        token_path(r, 0, long_string, path);
        fail(r, DT_E_LIMIT, path, "string exceeds 160 bytes");
        return false;
    }
    return true;
}

static bool check_duplicates(reader_t *r)
{
    index_t objects[DEPTH_LIMIT];
    unsigned depth = 0;
    memset(r->work->keys, 0, sizeof(r->work->keys));
    for (index_t i = 0; i < r->count; i++) {
        while (depth && tok(r, objects[depth - 1])->next <= i)
            depth--;
        if (is(r, i, J_OBJECT)) {
            objects[depth++] = i;
        } else if (is(r, i, J_KEY)) {
            index_t parent = objects[depth - 1];
            char key[STRING_LIMIT + 1];
            string(r, i, key);
            uint32_t hash = 2166136261u ^ parent;
            for (const unsigned char *p = (const unsigned char *)key; *p; p++)
                hash = (hash ^ *p) * 16777619u;
            unsigned slot = hash % COUNT(r->work->keys);
            while (r->work->keys[slot]) {
                index_t old = r->work->keys[slot] - 1;
                if (tok(r, old)->number == parent && span_eq(string_span(r, *tok(r, old)), key)) {
                    char path[192];
                    token_path(r, 0, i, path);
                    fail(r, DT_E_KEY_DUP, path, NULL);
                    return false;
                }
                slot = (slot + 1) % COUNT(r->work->keys);
            }
            tok(r, i)->number = parent;
            r->work->keys[slot] = i + 1;
        }
    }
    return true;
}

enum spec_kind {
    S_OBJ, S_INT, S_BOOL, S_STR, S_ENUM, S_ROLE, S_COLOUR, S_FONT, S_GLYPH,
    S_RADIUS, S_INTS, S_LIST, S_SET, S_VPAIR, S_ASSET, S_SEL, S_FONTROLES,
    S_PALETTES, S_ASSETS
};
enum { F_REQ = 1, F_ACCENT = 2, F_VARIANT_PAIR = 4, F_NULLABLE = 8, F_CLOCK = 16, F_GAP16 = 32 };

typedef struct datum {
    const char *key, *text;
    const struct datum *child;
    int32_t number;
    uint16_t count;
    uint8_t kind;
} datum_t;
typedef struct spec spec_t;
typedef struct { const char *key; const spec_t *spec; } field_t;
typedef struct { int16_t min, max; } bounds_t;
struct spec {
    const char *entry_kind, *from;
    const char *const *v, *const *only, *const *lits, *const *icons;
    const spec_t *item;
    const field_t *fields;
    const bounds_t *bounds;
    const datum_t *def;
    int32_t min, max;
    uint8_t type, flags, n;
};
typedef struct { const char *name, *kind; const field_t *params; const char *header; } entry_t;
typedef struct { const char *name, *family; bool clock, ascii; } face_t;
typedef struct { int8_t fg, bg, under; uint8_t alpha, need; } contrast_t;
typedef struct { const char *layout, *action; int16_t w, h, reach; } target_t;

#include "disktheme_catalogue.inc"

typedef struct {
    reader_t *r;
    const face_t *faces[COUNT(base_faces)];
    disktheme_asset_t assets[IMAGE_LIMIT];
    unsigned asset_count;
    bool used[IMAGE_LIMIT];
    char missing_asset[192];
} validator_t;

static int lookup(const char *const *items, const char *s)
{
    if (items)
        for (int i = 0; items[i]; i++)
            if (!strcmp(items[i], s)) return i;
    return -1;
}

static const spec_t *field(const field_t *fields, const char *s)
{
    if (fields)
        for (; fields->key; fields++)
            if (!strcmp(fields->key, s)) return fields->spec;
    return NULL;
}

static const entry_t *entry(const char *name)
{
    for (unsigned i = 0; i < COUNT(entries); i++)
        if (!strcmp(entries[i].name, name)) return &entries[i];
    return NULL;
}

static const face_t *face(const char *name)
{
    for (unsigned i = 0; i < COUNT(faces); i++)
        if (!strcmp(faces[i].name, name)) return &faces[i];
    return NULL;
}

static bool entry_syntax(const char *s)
{
    for (;;) {
        const char *start = s;
        while (lower(*s) || digit(*s) || *s == '-') s++;
        if (s == start) return false;
        if (*s != '.') break;
        s++;
    }
    if (*s++ != '@' || !digit(*s)) return false;
    do s++; while (digit(*s));
    return !*s;
}

static bool id_chars(const char *s, bool dot)
{
    for (; *s; s++)
        if (!lower(*s) && !digit(*s) && *s != '-' && !(dot && *s == '.')) return false;
    return true;
}

bool disktheme_filename_valid(const char *s)
{
    if (!s || *s == '.') return false;
    size_t n = 0;
    for (; s[n] && n <= 64; n++)
        if (!lower(s[n]) && !upper(s[n]) && !digit(s[n]) && !owns("._-", s[n]))
            return false;
    return n >= 10 && n <= 64 && !strcmp(s + n - 10, ".disktheme");
}

static bool integer(reader_t *r, index_t i, const char *p, int32_t min, int32_t max)
{
    if (!is(r, i, J_INT)) {
        fail(r, DT_E_TYPE, p, "expected an integer");
        return false;
    }
    if (tok(r, i)->number < min || tok(r, i)->number > max) {
        char reason[80];
        snprintf(reason, sizeof reason, "%ld is outside %ld..%ld",
                 (long)tok(r, i)->number, (long)min, (long)max);
        fail(r, DT_E_RANGE, p, reason);
        return false;
    }
    return true;
}

static bool envelope(reader_t *r)
{
    index_t fmt = member(r, 0, "format"), ver = member(r, 0, "format_version");
    index_t cat = member(r, 0, "catalogue");
    if (!eq(r, fmt, "diskos.theme")) {
        fail(r, DT_E_FORMAT, "format", NULL);
    } else if (!is(r, ver, J_INT) || tok(r, ver)->number < 1) {
        fail(r, DT_E_FORMAT, "format_version", NULL);
    } else if (tok(r, ver)->number > 1) {
        fail(r, DT_E_NEWER, "format_version", NULL);
    } else if (cat == NONE) {
        fail(r, DT_E_KEY_MISSING, "catalogue", NULL);
    } else if (is(r, cat, J_INT) && tok(r, cat)->number > 1) {
        fail(r, DT_E_NEWER, "catalogue", NULL);
    } else {
        integer(r, cat, "catalogue", 1, 1);
    }
    return !r->code;
}

static void glyph(reader_t *r, index_t i, const char *s, const char *p,
                  unsigned max, const char *const *allowed)
{
    if (!is(r, i, J_STRING)) {
        fail(r, DT_E_TYPE, p, "expected glyph text");
    } else if (!strncmp(s, "icon:", 5)) {
        if (lookup(allowed, s + 5) < 0) fail(r, DT_E_REF, p, "unknown icon");
    } else if (!*s || strlen(s) > max) {
        fail(r, DT_E_RANGE, p, "glyph text length outside allowed bounds");
    }
}

static const face_t *font_ref(const validator_t *v, const char *ref, bool role_allowed)
{
    if (!strncmp(ref, "face:", 5)) return face(ref + 5);
    if (role_allowed && !strncmp(ref, "role:", 5)) {
        int i = lookup(font_roles, ref + 5);
        if (i >= 0) return v->faces[i];
    }
    return NULL;
}

static void font_check(validator_t *v, index_t i, const char *s, const char *p,
                       bool text, int role)
{
    reader_t *r = v->r;
    if (!is(r, i, J_STRING)) {
        fail(r, DT_E_TYPE, p, "expected a font reference");
        return;
    }
    const face_t *f = font_ref(v, s, role < 0);
    if (!f) {
        fail(r, DT_E_REF, p, "unknown font reference");
    } else if (text && f->clock) {
        fail(r, DT_E_FONT, p, NULL);
    } else {
        if (text && f->ascii) warn(r, DT_W_FONT_COVERAGE, p, "face has ASCII glyphs only");
        if (role >= 0) v->faces[role] = f;
    }
}

static void validate(validator_t *v, index_t i, const spec_t *s, const char *p);

static void object(validator_t *v, index_t i, const field_t *fields, const char *p,
                   bool skip_use)
{
    reader_t *r = v->r;
    char key[STRING_LIMIT + 1], path[192];
    for (index_t k = i + 1; i != NONE && k < tok(r, i)->next; k = tok(r, k + 1)->next) {
        string(r, k, key);
        if (skip_use && !strcmp(key, "use")) continue;
        key_path(path, p, key);
        const spec_t *f = field(fields, key);
        if (f) validate(v, k + 1, f, path);
        else fail(r, DT_E_KEY_UNKNOWN, path, NULL);
    }
    for (const field_t *f = fields; f && f->key; f++) {
        if ((f->spec->flags & F_REQ) && member(r, i, f->key) == NONE) {
            key_path(path, p, f->key);
            fail(r, DT_E_KEY_MISSING, path, NULL);
        }
    }
}

static index_t use(reader_t *r, index_t i)
{
    return is(r, i, J_OBJECT) ? member(r, i, "use") : i;
}

static void selection(validator_t *v, index_t i, const spec_t *s, const char *p)
{
    reader_t *r = v->r;
    char name[STRING_LIMIT + 1], path[192];
    bool obj = is(r, i, J_OBJECT);
    index_t which = use(r, i);
    if (obj) key_path(path, p, "use");
    else snprintf(path, sizeof(path), "%s", p);
    if (which == NONE) {
        fail(r, DT_E_KEY_MISSING, path, NULL);
        return;
    }
    if (!is(r, which, J_STRING)) {
        fail(r, DT_E_TYPE, path, "expected an entry selection");
        return;
    }
    string(r, which, name);
    if (!obj && s->n && !entry_syntax(name)) {
        glyph(r, which, name, p, s->n, s->icons);
        return;
    }
    const entry_t *e = entry(name);
    if (!e) {
        fail(r, DT_E_ENUM, path, "unknown entry");
    } else if (strcmp(e->kind, s->entry_kind) || (s->only && lookup(s->only, name) < 0)) {
        fail(r, DT_E_COMPAT, path, NULL);
    } else {
        object(v, obj ? i : NONE, e->params, p, true);
    }
}

static const char *const variants[] = {"dark", "light"};
static const char *const aliases[] = {"paper", "ink", "accent", NULL};

static void vpair(validator_t *v, index_t i, const spec_t *item, const char *p)
{
    reader_t *r = v->r;
    if (!is(r, i, J_OBJECT)) {
        fail(r, DT_E_TYPE, p, "expected dark and light references");
        return;
    }
    char key[STRING_LIMIT + 1], path[192];
    for (index_t k = i + 1; k < tok(r, i)->next; k = tok(r, k + 1)->next) {
        string(r, k, key);
        if (strcmp(key, "dark") && strcmp(key, "light")) {
            key_path(path, p, key);
            fail(r, DT_E_KEY_UNKNOWN, path, NULL);
        }
    }
    for (unsigned j = 0; j < COUNT(variants); j++) {
        index_t val = member(r, i, variants[j]);
        key_path(path, p, variants[j]);
        if (val == NONE) fail(r, DT_E_KEY_MISSING, path, NULL);
        else validate(v, val, item, path);
    }
}

static void list(validator_t *v, index_t i, const spec_t *s, const char *p)
{
    reader_t *r = v->r;
    if (!is(r, i, J_ARRAY) || (s->type != S_SET && children(r, i) != s->n)) {
        fail(r, DT_E_TYPE, p, "wrong list type or length");
        return;
    }
    bool all_integers = true, gap = true;
    unsigned j = 0, seen = 0;
    char path[192];
    int32_t last = 0;
    for (index_t k = i + 1; k < tok(r, i)->next; k = tok(r, k)->next, j++) {
        item_path(path, p, j);
        if (s->type == S_INTS) {
            if (integer(r, k, path, s->bounds[j].min, s->bounds[j].max)) {
                int32_t n = tok(r, k)->number;
                if (j && n - last < 16) gap = false;
                last = n;
            } else {
                all_integers = false;
            }
        } else if (s->type == S_LIST) {
            validate(v, k, s->item, path);
        } else {
            char value[STRING_LIMIT + 1];
            string(r, k, value);
            int n = lookup(s->v, value);
            if (!is(r, k, J_STRING)) fail(r, DT_E_TYPE, path, "expected a string");
            else if (n < 0) fail(r, DT_E_ENUM, path, NULL);
            else if (seen & (1u << n)) fail(r, DT_E_RANGE, path, "value listed twice");
            else seen |= 1u << n;
        }
    }
    if ((s->flags & F_GAP16) && all_integers && !gap)
        fail(r, DT_E_RANGE, p, "values must increase by at least 16");
}

static bool asset_id(const char *id)
{
    return *id && strlen(id) <= 24 && id_chars(id, false);
}

static void asset_ref(validator_t *v, const char *s, const char *p)
{
    reader_t *r = v->r;
    index_t arr = member(r, 0, "assets");
    if (is(r, arr, J_ARRAY) && asset_id(s)) {
        unsigned j = 0;
        for (index_t a = arr + 1; a < tok(r, arr)->next; a = tok(r, a)->next, j++) {
            if (eq(r, member(r, a, "id"), s)) {
                if (j < IMAGE_LIMIT) v->used[j] = true;
                return;
            }
        }
    }
    if (!*v->missing_asset)
        snprintf(v->missing_asset, sizeof(v->missing_asset), "%s", p);
}

static void validate(validator_t *v, index_t i, const spec_t *s, const char *p)
{
    reader_t *r = v->r;
    char value[STRING_LIMIT + 1];
    string(r, i, value);
    if (is(r, i, J_STRING) && lookup(s->lits, value) >= 0) return;
    switch (s->type) {
    case S_INT: integer(r, i, p, s->min, s->max); return;
    case S_BOOL:
        if (!is(r, i, J_BOOL)) fail(r, DT_E_TYPE, p, "expected true or false");
        return;
    case S_RADIUS:
        if (!eq(r, i, "circle")) {
            if (is(r, i, J_STRING)) fail(r, DT_E_ENUM, p, NULL);
            else integer(r, i, p, s->min, s->max);
        }
        return;
    case S_INTS: case S_LIST: case S_SET: list(v, i, s, p); return;
    case S_OBJ:
        if (!is(r, i, J_OBJECT)) fail(r, DT_E_TYPE, p, "expected an object");
        else object(v, i, s->fields, p, false);
        return;
    case S_VPAIR:
        if (!(s->flags & F_NULLABLE) || !is(r, i, J_NULL)) vpair(v, i, s->item, p);
        return;
    case S_SEL: selection(v, i, s, p); return;
    case S_GLYPH: glyph(r, i, value, p, s->n, icons); return;
    case S_FONT: font_check(v, i, value, p, !(s->flags & F_CLOCK), -1); return;
    default: break;
    }
    if (s->type == S_COLOUR && (s->flags & F_VARIANT_PAIR) && is(r, i, J_OBJECT)) {
        spec_t item = {.type = S_COLOUR, .flags = s->flags & F_ACCENT};
        vpair(v, i, &item, p);
        return;
    }
    if (!is(r, i, J_STRING)) {
        fail(r, DT_E_TYPE, p, "expected a string");
    } else if (s->type == S_ENUM && lookup(s->v, value) < 0) {
        fail(r, DT_E_ENUM, p, NULL);
    } else if ((s->type == S_ROLE || s->type == S_COLOUR) && lookup(roles, value) < 0) {
        int a = lookup(aliases, value);
        if (s->type == S_ROLE || a < 0 || (a == 2 && !(s->flags & F_ACCENT)))
            fail(r, DT_E_REF, p, "unknown or disallowed colour role");
    } else if (s->type == S_ASSET) {
        asset_ref(v, value, p);
    }
}

static void text_field(reader_t *r, const char *key, unsigned min, unsigned max)
{
    index_t i = member(r, 0, key);
    if (i == NONE) return;
    if (!is(r, i, J_STRING)) {
        fail(r, DT_E_TYPE, key, "expected a string");
        return;
    }
    char buf[STRING_LIMIT + 1];
    string(r, i, buf);
    size_t n = strlen(buf);
    if (n < min || n > max) fail(r, DT_E_RANGE, key, "text length outside allowed bounds");
    else if (!strcmp(key, "license") && lookup(spdx, buf) < 0)
        warn(r, DT_W_LICENSE, key, "unknown SPDX licence identifier");
}

static void identity(reader_t *r)
{
    index_t id = member(r, 0, "id");
    if (id != NONE) {
        if (!is(r, id, J_STRING)) {
            fail(r, DT_E_TYPE, "id", "expected a string");
        } else {
            char name[STRING_LIMIT + 1];
            string(r, id, name);
            size_t n = strlen(name);
            if (n < 3 || n > 64 || !id_chars(name, true) || !strchr(name, '.') ||
                owns(".-", name[0]) || owns(".-", name[n - 1]) || strstr(name, "..") ||
                (!strncmp(name, "diskos.", 7) != r->builtin))
                fail(r, DT_E_ID, "id", NULL);
        }
    }
    text_field(r, "name", 1, 24);
    text_field(r, "author", 1, 48);
    text_field(r, "license", 1, 64);
    text_field(r, "description", 0, STRING_LIMIT);
    index_t rev = member(r, 0, "revision");
    if (rev != NONE) integer(r, rev, "revision", 1, 1000000000);
}

static void fonts(validator_t *v, index_t i)
{
    reader_t *r = v->r;
    for (unsigned j = 0; j < COUNT(base_faces); j++)
        v->faces[j] = face(base_faces[j]);
    if (i == NONE) return;
    if (!is(r, i, J_OBJECT)) {
        fail(r, DT_E_TYPE, "fonts", "expected an object");
        return;
    }
    const field_t *fields = field(top_fields, "fonts")->fields;
    char key[STRING_LIMIT + 1], path[192];
    for (index_t k = i + 1; k < tok(r, i)->next; k = tok(r, k + 1)->next) {
        string(r, k, key);
        key_path(path, "fonts", key);
        const spec_t *s = field(fields, key);
        if (!s) {
            fail(r, DT_E_KEY_UNKNOWN, path, NULL);
        } else if (s->type != S_FONTROLES) {
            validate(v, k + 1, s, path);
        } else if (!is(r, k + 1, J_OBJECT)) {
            fail(r, DT_E_TYPE, path, "expected an object");
        } else {
            for (index_t a = k + 2; a < tok(r, k + 1)->next; a = tok(r, a + 1)->next) {
                char ref[STRING_LIMIT + 1];
                string(r, a, key);
                string(r, a + 1, ref);
                key_path(path, "fonts.roles", key);
                int role = lookup(font_roles, key);
                if (role < 0) fail(r, DT_E_KEY_UNKNOWN, path, "unknown font role");
                else font_check(v, a + 1, ref, path, lookup(text_font_roles, key) >= 0, role);
            }
        }
    }
}

static bool rgb(reader_t *r, index_t i, uint32_t *out)
{
    if (!is(r, i, J_STRING)) return false;
    span_t s = string_span(r, *tok(r, i));
    uint32_t result = 0;
    for (unsigned j = 0; j < 6; j++) {
        if (s.p == s.end) return false;
        unsigned c = string_char(&s);
        if (c > 127 || hex(c) < 0) return false;
        result = result * 16 + (unsigned)hex(c);
    }
    *out = result;
    return s.p == s.end;
}

static void palettes(reader_t *r, index_t i)
{
    if (!is(r, i, J_OBJECT)) {
        fail(r, DT_E_TYPE, "palettes", "expected an object");
        return;
    }
    char key[STRING_LIMIT + 1], path[192], base[32];
    for (index_t k = i + 1; k < tok(r, i)->next; k = tok(r, k + 1)->next) {
        string(r, k, key);
        if (strcmp(key, "dark") && strcmp(key, "light")) {
            key_path(path, "palettes", key);
            fail(r, DT_E_KEY_UNKNOWN, path, NULL);
        }
    }
    for (unsigned j = 0; j < COUNT(variants); j++) {
        snprintf(base, sizeof(base), "palettes.%s", variants[j]);
        index_t obj = member(r, i, variants[j]);
        if (!is(r, obj, J_OBJECT)) {
            fail(r, obj == NONE ? DT_E_KEY_MISSING : DT_E_TYPE, base, NULL);
            continue;
        }
        for (index_t k = obj + 1; k < tok(r, obj)->next; k = tok(r, k + 1)->next) {
            uint32_t colour;
            string(r, k, key);
            key_path(path, base, key);
            if (lookup(roles, key) < 0) fail(r, DT_E_KEY_UNKNOWN, path, "unknown colour role");
            else if (!rgb(r, k + 1, &colour)) fail(r, DT_E_TYPE, path, "expected six hex digits RRGGBB");
        }
        for (unsigned k = 0; roles[k]; k++) {
            if (member(r, obj, roles[k]) == NONE) {
                key_path(path, base, roles[k]);
                fail(r, DT_E_KEY_MISSING, path, NULL);
            }
        }
    }
}

static void schema(validator_t *v)
{
    reader_t *r = v->r;
    char name[STRING_LIMIT + 1];
    for (index_t k = 1; k < tok(r, 0)->next; k = tok(r, k + 1)->next) {
        string(r, k, name);
        if (!field(top_fields, name)) fail(r, DT_E_KEY_UNKNOWN, name, NULL);
    }
    for (const field_t *f = top_fields; f->key; f++)
        if ((f->spec->flags & F_REQ) && member(r, 0, f->key) == NONE)
            fail(r, DT_E_KEY_MISSING, f->key, NULL);
    identity(r);
    fonts(v, member(r, 0, "fonts"));
    const char *const names[] = {"accent", "aliases", "text", "background", "controls",
                                 "header", "lists", "screens"};
    for (unsigned j = 0; j < COUNT(names); j++) {
        index_t i = member(r, 0, names[j]);
        if (i != NONE) validate(v, i, field(top_fields, names[j]), names[j]);
    }
    index_t pal = member(r, 0, "palettes");
    if (pal != NONE) palettes(r, pal);

    index_t ac = member(r, 0, "accent");
    if (member(r, ac, "album_fit") != NONE && !eq(r, member(r, ac, "policy"), "album"))
        fail(r, DT_E_COMPAT, "accent.album_fit", "needs an album accent policy");
    index_t bg = member(r, 0, "background"), texture = member(r, bg, "texture");
    if (is(r, member(r, bg, "image"), J_OBJECT) && texture != NONE &&
        !eq(r, use(r, texture), "texture.none@1"))
        fail(r, DT_E_COMPAT, "background.image", "needs texture.none@1");
    index_t hdr = member(r, 0, "header");
    string(r, use(r, member(r, hdr, "form")), name);
    const entry_t *e = entry(name);
    if (e && e->header && !eq(r, use(r, hdr), e->header))
        fail(r, DT_E_COMPAT, "header.form", "incompatible header form");
    if (*v->missing_asset)
        fail(r, DT_E_REF, v->missing_asset, "unknown asset id");
}

static int base64(unsigned c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static bool png_size(span_t s, uint32_t *size)
{
    unsigned digits = 0, pad = 0, tail = 0;
    while (s.p < s.end) {
        unsigned c = string_char(&s);
        if (c == '=') {
            if (++pad > 2) return false;
        } else {
            int b = base64(c);
            if (b < 0 || pad) return false;
            tail = b;
            digits++;
        }
    }
    if ((digits + pad) % 4 || (pad && (tail & (pad == 1 ? 3 : 15))))
        return false;
    *size = (digits + pad) / 4 * 3 - pad;
    return true;
}

typedef struct { span_t input; uint32_t bits; unsigned count; } png_stream_t;

static unsigned png_byte(png_stream_t *s)
{
    while (s->count < 8) {
        s->bits = (s->bits << 6) | (unsigned)base64(string_char(&s->input));
        s->count += 6;
    }
    s->count -= 8;
    return (s->bits >> s->count) & 255;
}

static uint32_t png_word(png_stream_t *s)
{
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; i++)
        word = (word << 8) | png_byte(s);
    return word;
}

static uint32_t be32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Walk every chunk: names, order, CRCs and IEND. The sandboxed decoder owns
 * compressed data, scanlines and filters. */
static uint32_t png_crc_byte(uint32_t crc, unsigned byte)
{
    crc ^= byte;
    for (unsigned bit = 0; bit < 8; bit++)
        crc = (crc >> 1) ^ ((crc & 1u) ? UINT32_C(0xedb88320) : 0);
    return crc;
}

static const char *png_headers(span_t input, disktheme_asset_t *asset)
{
    static const unsigned char signature[] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    png_stream_t s = {.input = input};
    uint32_t left = asset->encoded_bytes;
    bool header = false, palette = false, transparent = false;
    bool data = false, data_closed = false;
    unsigned colour = 0;

    if (left < sizeof(signature)) return "truncated PNG signature";
    for (unsigned i = 0; i < sizeof(signature); i++)
        if (png_byte(&s) != signature[i]) return "bad PNG signature";
    left -= sizeof(signature);

    while (left) {
        if (left < 12) return "truncated PNG chunk";
        uint32_t length = png_word(&s);
        if (length > left - 12) return "truncated PNG chunk";
        left -= 12 + length;

        char name[5] = {0};
        uint32_t crc = UINT32_MAX;
        for (unsigned i = 0; i < 4; i++) {
            unsigned char c = (unsigned char)png_byte(&s);
            if (!upper(c) && (i == 2 || !lower(c))) return "invalid PNG chunk name";
            name[i] = (char)c;
            crc = png_crc_byte(crc, c);
        }

        bool ihdr = !strcmp(name, "IHDR");
        bool idat = !strcmp(name, "IDAT");
        bool iend = !strcmp(name, "IEND");
        if (!header && !ihdr) return "missing initial IHDR";
        if (data && !idat) data_closed = true;

        if (ihdr) {
            if (header || length != 13) return "bad IHDR";
        } else if (!strcmp(name, "acTL") || !strcmp(name, "fcTL") ||
                   !strcmp(name, "fdAT")) {
            return "animated PNG";
        } else if (!strcmp(name, "PLTE")) {
            if (palette || transparent || data || length < 3 ||
                length > 768 || length % 3) return "bad PLTE";
            palette = true;
        } else if (!strcmp(name, "tRNS")) {
            if (transparent || data || colour != 2 || length != 6) return "bad tRNS";
            transparent = true;
        } else if (idat) {
            if (data_closed) return "IDAT chunks must be consecutive";
            data = true;
        } else if (iend) {
            if (length || left) return "invalid IEND or data after IEND";
        } else if (upper((unsigned char)name[0])) {
            return "unknown critical PNG chunk";
        }

        unsigned char body[13];
        for (uint32_t i = 0; i < length; i++) {
            unsigned byte = png_byte(&s);
            crc = png_crc_byte(crc, byte);
            if (ihdr) body[i] = (unsigned char)byte;
        }
        if ((crc ^ UINT32_MAX) != png_word(&s)) return "bad PNG chunk CRC";

        if (ihdr) {
            uint32_t w = be32(body), h = be32(body + 4);
            if (!w || !h || w > PIXEL_LIMIT || h > PIXEL_LIMIT)
                return "PNG dimensions outside 1..360";
            colour = body[9];
            if (body[8] != 8 || (colour != 2 && colour != 6) ||
                body[10] || body[11] || body[12])
                return "expected non-interlaced 8-bit RGB or RGBA PNG";
            asset->width = (uint16_t)w;
            asset->height = (uint16_t)h;
            header = true;
        }
        if (iend) return data ? NULL : "no image data";
    }
    return "no IEND";
}

static void assets(validator_t *v)
{
    reader_t *r = v->r;
    index_t arr = member(r, 0, "assets");
    if (arr == NONE) return;
    if (!is(r, arr, J_ARRAY)) {
        fail(r, DT_E_TYPE, "assets", "expected a list");
        return;
    }
    unsigned count = children(r, arr);
    if (count > IMAGE_LIMIT) fail(r, DT_E_ASSET, "assets", "too many embedded images");
    char base[192], path[192], name[STRING_LIMIT + 1];
    index_t payloads[IMAGE_LIMIT];
    unsigned j = 0;
    for (index_t i = arr + 1; i < tok(r, arr)->next; i = tok(r, i)->next, j++) {
        item_path(base, "assets", j);
        if (!is(r, i, J_OBJECT)) {
            fail(r, DT_E_TYPE, base, "expected an object");
            continue;
        }
        for (index_t k = i + 1; k < tok(r, i)->next; k = tok(r, k + 1)->next) {
            string(r, k, name);
            if (strcmp(name, "id") && strcmp(name, "png")) {
                key_path(path, base, name);
                fail(r, DT_E_KEY_UNKNOWN, path, NULL);
            }
        }
        index_t id = member(r, i, "id"), png = member(r, i, "png");
        key_path(path, base, "id");
        if (id == NONE) fail(r, DT_E_KEY_MISSING, path, NULL);
        if (png == NONE) {
            key_path(path, base, "png");
            fail(r, DT_E_KEY_MISSING, path, NULL);
        }
        key_path(path, base, "id");
        if (id != NONE) {
            string(r, id, name);
            if (!is(r, id, J_STRING)) fail(r, DT_E_TYPE, path, "expected an asset id");
            else if (!asset_id(name)) fail(r, DT_E_ASSET, path, "invalid asset id");
            else if (j < IMAGE_LIMIT) {
                for (unsigned k = 0; k < j; k++)
                    if (!strcmp(v->assets[k].id, name))
                        fail(r, DT_E_ASSET, path, "asset id already used");
                memcpy(v->assets[j].id, name, strlen(name) + 1);
            }
        }
        if (png != NONE && !is(r, png, J_STRING)) {
            key_path(path, base, "png");
            fail(r, DT_E_TYPE, path, "expected a base64 string");
        }
        if (j < IMAGE_LIMIT) payloads[j] = png;
    }
    if (r->code) return;
    v->asset_count = count;
    uint32_t total = 0, decoded = 0;
    for (j = 0; j < count; j++) {
        token_t t = *tok(r, payloads[j]);
        span_t s = string_span(r, t);
        disktheme_asset_t *a = &v->assets[j];
        snprintf(path, sizeof(path), "assets[%u].png", j);
        a->png_offset = t.start;
        a->png_length = t.end - t.start;
        if (!png_size(s, &a->encoded_bytes)) {
            fail(r, DT_E_ASSET, path, "expected canonical base64");
            return;
        }
        if (a->encoded_bytes > IMAGE_BYTES) {
            fail(r, DT_E_ASSET, path, "PNG exceeds 512 KiB");
            return;
        }
        const char *reason = png_headers(s, a);
        if (reason) {
            fail(r, DT_E_ASSET, path, reason);
            return;
        }
        total += a->encoded_bytes;
        decoded += (uint32_t)a->width * a->height * 4;
    }
    if (total > IMAGES_BYTES) fail(r, DT_E_ASSET, "assets", "encoded PNGs exceed 1 MiB");
    if (decoded > DECODED_LIMIT) fail(r, DT_E_ASSET, "assets", "decoded PNGs exceed 2 MiB");
}

static void unused_asset_notes(validator_t *v)
{
    reader_t *r = v->r;
    unsigned count = v->asset_count, j;
    char name[STRING_LIMIT + 1];

    /* The reference lists unused assets in id order. */
    for (unsigned n = 0; n < count; n++) {
        unsigned first = count;
        for (j = 0; j < count; j++)
            if (!v->used[j] && (first == count || strcmp(v->assets[j].id, v->assets[first].id) < 0))
                first = j;
        if (first == count) break;
        snprintf(name, sizeof(name), "unused asset %.24s", v->assets[first].id);
        warn(r, DT_W_ASSET_UNUSED, "assets", name);
        v->used[first] = true;
    }
}

typedef struct {
    const validator_t *v;
    disktheme_t *model;
    unsigned nodes;
    size_t strings;
    char *text;
} builder_t;

static unsigned append(builder_t *b, const char *key, disktheme_kind_t kind,
                       int32_t number, const char *text, bool copy)
{
    unsigned i = b->nodes++;
    const char *stored = text;
    if (copy) {
        size_t len = strlen(text) + 1;
        if (b->model) {
            memcpy(b->text + b->strings, text, len);
            stored = b->text + b->strings;
        }
        b->strings += len;
    }
    if (b->model)
        b->model->node[i] = (node_t){.key = key, .kind = kind, .number = number, .text = stored};
    return i;
}

static void finish(builder_t *b, unsigned i)
{
    if (b->model)
        b->model->node[i].next = b->nodes;
}

static const datum_t *default_member(const datum_t *d, const char *key)
{
    if (d && d->kind == DT_OBJECT)
        for (unsigned i = 0; i < d->count; i++)
            if (!strcmp(d->child[i].key, key)) return &d->child[i];
    return NULL;
}

static void build_value(builder_t *b, const char *key, index_t i, const spec_t *s,
                        const datum_t *d);

static void build_fields(builder_t *b, index_t i, const field_t *fields, const datum_t *d)
{
    reader_t *r = b->v->r;
    for (const field_t *f = fields; f && f->key; f++) {
        index_t j = member(r, i, f->key);
        const datum_t *def = default_member(d, f->key);
        if (j == NONE && !def && f->spec->from) {
            const spec_t *source = field(fields, f->spec->from);
            if (!source && strchr(f->spec->from, '.')) {
                unsigned n = append(b, f->key, DT_ABSENT, 0, f->spec->from, false);
                finish(b, n);
                continue;
            }
            j = member(r, i, f->spec->from);
            def = default_member(d, f->spec->from);
            if (source && !def) def = source->def;
        }
        build_value(b, f->key, j, f->spec, def);
    }
}

static void build_palettes(builder_t *b, index_t i)
{
    reader_t *r = b->v->r;
    for (unsigned variant = 0; variant < COUNT(variants); variant++) {
        unsigned obj = append(b, variants[variant], DT_OBJECT, 0, NULL, false);
        index_t pal = member(r, i, variants[variant]);
        for (unsigned k = 0; roles[k]; k++) {
            uint32_t colour = 0;
            rgb(r, member(r, pal, roles[k]), &colour);
            finish(b, append(b, roles[k], DT_RGB, colour, NULL, false));
        }
        finish(b, obj);
    }
}

static void build_assets(builder_t *b)
{
    for (unsigned i = 0; i < b->v->asset_count; i++) {
        unsigned obj = append(b, NULL, DT_OBJECT, 0, NULL, false);
        finish(b, append(b, "id", DT_STRING, 0, b->v->assets[i].id, true));
        finish(b, append(b, "png", DT_PNG, i, NULL, false));
        finish(b, obj);
    }
}

static disktheme_kind_t text_kind(const spec_t *s, const char *text, bool literal)
{
    if (literal) return DT_ENUM;
    switch (s->type) {
    case S_ENUM: case S_RADIUS: case S_SET: return DT_ENUM;
    case S_ROLE: return DT_COLOUR_ROLE;
    case S_COLOUR: return DT_COLOUR_REF;
    case S_FONT: return DT_FONT_REF;
    case S_ASSET: return DT_ASSET_REF;
    case S_GLYPH: return DT_GLYPH;
    case S_SEL: return entry(text) ? DT_SELECTION : DT_GLYPH;
    default: return DT_STRING;
    }
}

static int32_t text_index(const validator_t *v, disktheme_kind_t kind, const char *text)
{
    switch (kind) {
    case DT_COLOUR_ROLE: case DT_COLOUR_REF: {
        int i = lookup(roles, text);
        if (i >= 0) return i;
        return (int)COUNT(receiver_base[0]) + lookup(aliases, text);
    }
    case DT_FONT_REF: {
        const face_t *f = font_ref(v, text, true);
        return f ? f - faces : -1;
    }
    case DT_SELECTION: return entry(text) - entries;
    case DT_ASSET_REF:
        for (unsigned i = 0; i < v->asset_count; i++)
            if (!strcmp(v->assets[i].id, text)) return i;
        return -1;
    default: return 0;
    }
}

static void build_value(builder_t *b, const char *key, index_t i, const spec_t *s,
                        const datum_t *d)
{
    reader_t *r = b->v->r;
    if (!d) d = s->def;
    if (i == NONE && !d && s->type != S_OBJ && s->type != S_FONTROLES) return;

    char buf[STRING_LIMIT + 1];
    const char *text = NULL;
    if (is(r, i, J_STRING) || (i != NONE && s->type == S_SEL)) {
        string(r, s->type == S_SEL ? use(r, i) : i, buf);
        text = buf;
    } else if (i == NONE && d && s->type == S_SEL && d->kind == DT_OBJECT) {
        const datum_t *selected = default_member(d, "use");
        if (selected && selected->kind == DT_STRING) text = selected->text;
    } else if (i == NONE && d && d->kind == DT_STRING) {
        text = d->text;
    }

    if (text) {
        disktheme_kind_t kind = text_kind(s, text, lookup(s->lits, text) >= 0);
        const entry_t *e = kind == DT_SELECTION ? entry(text) : NULL;
        unsigned node = append(b, key, kind, text_index(b->v, kind, text),
                               e ? e->name : text, !e && text == buf);
        if (e) build_fields(b, i, e->params, i == NONE ? d : NULL);
        finish(b, node);
        return;
    }
    if (is(r, i, J_INT) || is(r, i, J_BOOL) || is(r, i, J_NULL) ||
        (i == NONE && d && (d->kind == DT_INTEGER || d->kind == DT_BOOLEAN || d->kind == DT_NULL))) {
        disktheme_kind_t kind = i == NONE ? d->kind : is(r, i, J_INT) ? DT_INTEGER :
            is(r, i, J_BOOL) ? DT_BOOLEAN : DT_NULL;
        finish(b, append(b, key, kind, i == NONE ? d->number : tok(r, i)->number, NULL, false));
        return;
    }

    bool array = s->type == S_ASSETS || s->type == S_SET || s->type == S_LIST || s->type == S_INTS;
    unsigned node = append(b, key, array ? DT_ARRAY : DT_OBJECT, 0, NULL, false);
    switch (s->type) {
    case S_PALETTES: build_palettes(b, i); break;
    case S_ASSETS: build_assets(b); break;
    case S_OBJ: build_fields(b, i, s->fields, d); break;
    case S_FONTROLES:
        for (unsigned j = 0; j < COUNT(base_faces); j++)
            finish(b, append(b, font_roles[j], DT_FONT_REF, b->v->faces[j] - faces,
                             b->v->faces[j]->name, false));
        break;
    case S_VPAIR: case S_COLOUR: {
        spec_t item = {.type = S_COLOUR};
        for (unsigned j = 0; j < COUNT(variants); j++)
            build_value(b, variants[j], member(r, i, variants[j]), s->item ? s->item : &item,
                        default_member(d, variants[j]));
        break;
    }
    case S_INTS: case S_SET: case S_LIST: {
        spec_t item = {.type = s->type == S_SET ? S_ENUM : S_INT};
        const spec_t *item_spec = s->item ? s->item : &item;
        if (i == NONE) {
            for (unsigned j = 0; j < d->count; j++)
                build_value(b, NULL, NONE, item_spec, &d->child[j]);
        } else {
            for (index_t j = i + 1; j < tok(r, i)->next; j = tok(r, j)->next)
                build_value(b, NULL, j, item_spec, NULL);
        }
        break;
    }
    default: break;
    }
    finish(b, node);
}

static void build_model(builder_t *b)
{
    unsigned root = append(b, NULL, DT_OBJECT, 0, NULL, false);
    build_fields(b, 0, top_fields, NULL);
    finish(b, root);
}

uint16_t disktheme_member(const disktheme_t *t, uint16_t node, const char *key)
{
    if (t && key && node < t->nodes)
        for (unsigned i = node + 1; i < t->node[node].next; i = t->node[i].next)
            if (t->node[i].key && !strcmp(t->node[i].key, key)) return i;
    return NONE;
}

uint16_t disktheme_item(const disktheme_t *t, uint16_t node, unsigned index)
{
    if (t && node < t->nodes && t->node[node].kind == DT_ARRAY)
        for (unsigned i = node + 1; i < t->node[node].next; i = t->node[i].next)
            if (!index--) return i;
    return NONE;
}

disktheme_value_t disktheme_value(const disktheme_t *t, uint16_t node)
{
    if (!t || node >= t->nodes) return (disktheme_value_t){0};
    const node_t *n = &t->node[node];
    return (disktheme_value_t){.kind = n->kind, .number = n->number, .text = n->text};
}

const disktheme_asset_t *disktheme_asset(const disktheme_t *t, unsigned i)
{
    return t && i < t->assets ? &t->asset[i] : NULL;
}

static uint16_t path_node(const disktheme_t *t, const char *path)
{
    uint16_t i = 0;
    do {
        const char *dot = strchr(path, '.');
        size_t n = dot ? (size_t)(dot - path) : strlen(path);
        char key[40];
        if (n >= sizeof(key)) return NONE;
        memcpy(key, path, n);
        key[n] = 0;
        i = disktheme_member(t, i, key);
        if (!dot) break;
        path = dot + 1;
    } while (i != NONE);
    return i;
}

/* Frozen v1 absolute defaults refer to scalar leaves, optionally indexed. */
static bool bind_defaults(disktheme_t *theme)
{
    for (unsigned i = 0; i < theme->nodes; i++) {
        node_t *dst = &theme->node[i];
        if (dst->kind != DT_ABSENT) continue;
        const char *path = dst->text;
        size_t n = strcspn(path, "[");
        char prefix[192];
        if (!n || n >= sizeof(prefix)) return false;
        memcpy(prefix, path, n);
        prefix[n] = 0;
        uint16_t src = path_node(theme, prefix);
        if (path[n]) {
            const char *first = path + n + 1;
            char *end;
            unsigned long index = strtoul(first, &end, 10);
            if (!digit(*first) || strcmp(end, "]") || index > UINT_MAX) return false;
            src = disktheme_item(theme, src, (unsigned)index);
        }
        if (src == NONE) return false;
        const node_t *leaf = &theme->node[src];
        if (leaf->next != src + 1 || leaf->kind == DT_ABSENT) return false;
        dst->kind = leaf->kind;
        dst->number = leaf->number;
        dst->text = leaf->text;
    }
    return true;
}

static disktheme_value_t get(const disktheme_t *t, uint16_t i, const char *key)
{
    return disktheme_value(t, disktheme_member(t, i, key));
}

static const char *get_text(const disktheme_t *t, uint16_t i, const char *key)
{
    return get(t, i, key).text;
}

static bool selected(const disktheme_t *t, uint16_t i, const char *entry_name)
{
    disktheme_value_t v = disktheme_value(t, i);
    return v.kind == DT_SELECTION && !strcmp(v.text, entry_name);
}

static int clamp(int x, int lo, int hi)
{
    return x < lo ? lo : x > hi ? hi : x;
}

static void geometry(reader_t *r)
{
    index_t np = member(r, member(r, 0, "screens"), "now_playing");
    if (np != NONE && !eq(r, use(r, np), "np.centred-cover@1")) return;
    index_t tr = member(r, np, "transport");
    index_t dy = member(r, tr, "y"), distance = member(r, tr, "dx");
    const field_t *fields = field(entry("np.centred-cover@1")->params, "transport")->fields;
    int dx = distance == NONE ? field(fields, "dx")->def->number : tok(r, distance)->number;
    int y = dy == NONE ? field(fields, "y")->def->number : tok(r, dy)->number;
    /* Place the 28 px square as near the centre as each tap box allows.
     * The right box is the mirror of the left box. */
    int x0 = clamp(166, 180 + dx - 32, 180 + dx + 32 - 28);
    int y0 = clamp(166, y - 18, y + 30 + 18 - 28);
    int far_x = 14 + abs(x0 - 166), far_y = 14 + abs(y0 - 166);
    if (far_x * far_x + far_y * far_y > 180 * 180)
        fail(r, DT_E_GEOMETRY, "screens.now_playing.transport", NULL);
}

static double channel(unsigned v)
{
    double c = v / 255.0;
    return c <= 0.03928 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static double luminance(uint32_t colour)
{
    return 0.2126 * channel((colour >> 16) & 255) +
           0.7152 * channel((colour >> 8) & 255) + 0.0722 * channel(colour & 255);
}

static double ratio(uint32_t fg, uint32_t bg)
{
    double x = luminance(fg), y = luminance(bg);
    return x > y ? (x + 0.05) / (y + 0.05) : (y + 0.05) / (x + 0.05);
}

static uint32_t over(uint32_t top, uint32_t bottom, unsigned opacity)
{
    uint32_t out = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        double c = ((top >> shift) & 255) * opacity / 100.0 +
                   ((bottom >> shift) & 255) * (100 - opacity) / 100.0;
        out |= (uint32_t)floor(c + 0.5) << shift;
    }
    return out;
}

typedef struct {
    reader_t *r;
    const disktheme_t *theme;
    uint32_t palette[COUNT(receiver_base[0])];
    const char *paper, *ink;
    unsigned variant;
} diagnostics_t;

static const char *colour_role(const diagnostics_t *d, const char *ref)
{
    if (!ref || !strcmp(ref, "screen")) return NULL;
    if (!strcmp(ref, "paper")) return d->paper;
    if (!strcmp(ref, "ink")) return d->ink;
    if (!strcmp(ref, "accent")) return "accent_primary";
    return ref;
}

static void contrast_note(diagnostics_t *d, disktheme_code_t code, const char *path,
                          const char *fg, const char *bg, double got, unsigned min10)
{
    char message[132];
    snprintf(message, sizeof(message), "%s: %.2f:1, guideline %.1f:1 (%s on %s)",
             variants[d->variant], got, min10 / 10.0, fg, bg);
    warn(d->r, code, path, message);
}

typedef struct { const char *label, *fg, *bg; uint8_t need; } pair_t;

static void component(diagnostics_t *d, uint16_t node, const pair_t *p, bool receiver)
{
    const char *fg = p->fg[0] == '$' ? get_text(d->theme, node, p->fg + 1) : p->fg;
    const char *bg = p->bg[0] == '$' ? get_text(d->theme, node, p->bg + 1) : p->bg;
    fg = colour_role(d, fg);
    bg = colour_role(d, bg);
    if (!fg || !bg) return;
    int f = lookup(roles, fg), b = lookup(roles, bg);
    if (f < 0 || b < 0) return;
    const uint32_t *pal = receiver ? receiver_base[d->variant] : d->palette;
    double got = ratio(pal[f], pal[b]);
    if (got + 1e-6 < p->need / 10.0)
        contrast_note(d, DT_W_CONTRAST_COMPONENT, p->label, fg, bg, got, p->need);
}

#define PAIR(label, fg, bg) {label, fg, bg, 45}

static void single_pair(diagnostics_t *d, uint16_t node, const char *label, const char *fg,
                        const char *bg)
{
    pair_t p = PAIR(label, fg, bg);
    component(d, node, &p, false);
}

static void pair_list(diagnostics_t *d, uint16_t node, const char *label, const char *key)
{
    const disktheme_t *t = d->theme;
    uint16_t list_node = disktheme_member(t, node, key);
    for (unsigned i = 0;; i++) {
        uint16_t pair = disktheme_item(t, list_node, i);
        if (pair == NONE) break;
        char path[120];
        snprintf(path, sizeof(path), "%s %u", label, i + 1);
        disktheme_value_t bg = disktheme_value(t, disktheme_item(t, pair, 0));
        disktheme_value_t fg = disktheme_value(t, disktheme_item(t, pair, 1));
        if (fg.text && bg.text) single_pair(d, node, path, fg.text, bg.text);
    }
}

static void scrap(diagnostics_t *d, uint16_t node, const char *label)
{
    if (!selected(d->theme, node, "button.scrap@1")) return;
    single_pair(d, node, label, "ink", "$fill_role");
    const char *pressed = get_text(d->theme, node, "pressed_fill_role");
    if (pressed && strcmp(pressed, "keep")) {
        char path[120];
        snprintf(path, sizeof(path), "%s pressed", label);
        single_pair(d, node, path, "ink", pressed);
    }
}

static void clock_pairs(diagnostics_t *d, uint16_t node, const char *label)
{
    const disktheme_t *t = d->theme;
    if (selected(t, node, "clock.ghost-segment@1")) {
        single_pair(d, node, label, "$digit_role", "$well_role");
    } else if (selected(t, node, "clock.digit-tile@1")) {
        char path[120];
        snprintf(path, sizeof(path), "%s tile", label);
        pair_list(d, node, path, "tiles");
        snprintf(path, sizeof(path), "%s meridiem", label);
        single_pair(d, node, path, "$meridiem_ink", "$meridiem_fill");
    } else if (selected(t, node, "clock.stepped-pill@1")) {
        char path[120];
        snprintf(path, sizeof(path), "%s hours", label);
        single_pair(d, node, path, "$hours_ink", "$hours_fill");
        snprintf(path, sizeof(path), "%s minutes", label);
        single_pair(d, node, path, "$minutes_ink", "$minutes_fill");
    }
}

static void tile_pairs(diagnostics_t *d, uint16_t tile)
{
    static const struct {
        const char *name;
        const char *refs[8];
    } tiles[] = {
        {"fill", {"on_accent", "accent_primary", "text_primary", "$off_role",
                  "text_muted", "canvas", "text_muted", "canvas"}},
        {"blob", {"on_accent", "accent_primary", "text_primary", "surface",
                  "text_secondary", "canvas", "text_secondary", "canvas"}},
        {"ring", {"accent_primary", "surface", "text_primary", "surface_raised",
                  "accent_primary", "canvas", "text_secondary", "canvas"}},
        {"faceplate", {"accent_primary", "surface_raised", "text_primary", "surface_raised",
                       "accent_primary", "canvas", "text_muted", "canvas"}},
        {"checkbox", {"accent_primary", "canvas", "text_secondary", "canvas",
                      "accent_primary", "canvas", "text_primary", "canvas"}},
        {"double-circle", {"$lit_role", "canvas", "$line_role", "canvas",
                           "$lit_role", "canvas", "text_secondary", "canvas"}},
        {"shape", {"on_accent", "accent_primary", "text_primary", "canvas",
                   "accent_primary", "canvas", "text_secondary", "canvas"}},
        {"scrap", {"decor_2", "decor_1", "ink", "paper",
                   "decor_2", "decor_1", "text_secondary", "canvas"}}
    };
    static const char *const states[] = {
        "lit glyph", "unlit glyph", "lit caption", "unlit caption"
    };
    char name[40];
    for (unsigned i = 0; i < COUNT(tiles); i++) {
        snprintf(name, sizeof(name), "qs-tile.%s@1", tiles[i].name);
        if (!selected(d->theme, tile, name)) continue;
        for (unsigned j = 0; j < COUNT(states); j++) {
            char label[80];
            snprintf(label, sizeof(label), "screens.quick_settings.tile %s", states[j]);
            pair_t p = {label, tiles[i].refs[j * 2], tiles[i].refs[j * 2 + 1], j < 2 ? 30 : 45};
            component(d, tile, &p, false);
        }
        return;
    }
}

static void play_pair(diagnostics_t *d, uint16_t layout, bool receiver)
{
    const disktheme_t *t = d->theme;
    if (!selected(t, layout, receiver ? "rx.centred@1" : "np.centred-cover@1")) return;
    uint16_t node = disktheme_member(t, layout, "play_key");
    const char *label = receiver ? "screens.receiver.play_key" : "screens.now_playing.play_key";
    const char *pal = get_text(t, layout, "palette");
    bool use_base = receiver && pal && !strcmp(pal, "base");
    if (selected(t, node, "key.disc@1") || selected(t, node, "key.pill@1")) {
        pair_t p = {label, "on_accent", "accent_primary", 30};
        component(d, node, &p, use_base);
    } else if (selected(t, node, "key.plate@1")) {
        pair_t p = {label, "accent_primary", "surface_raised", 30};
        component(d, node, &p, use_base);
    }
}

static void component_notes(diagnostics_t *d)
{
    const disktheme_t *t = d->theme;
    uint16_t row = path_node(t, "controls.row");
    if (selected(t, row, "row.blob@1") || selected(t, row, "row.block@1")) {
        single_pair(d, row, "controls.row", "text_primary", "$fill_role");
        single_pair(d, row, "controls.row pressed", "text_primary", "$pressed_fill_role");
    } else if (selected(t, row, "row.hairline-fill@1") || selected(t, row, "row.cursor-bar@1")) {
        single_pair(d, row, "controls.row pressed", "text_primary", "$pressed_fill_role");
    } else if (selected(t, row, "row.highlighter@1")) {
        single_pair(d, row, "controls.row pressed", "$pressed_text_role", "$pressed_fill_role");
    }
    scrap(d, path_node(t, "controls.button"), "controls.button");
    uint16_t popup = path_node(t, "controls.popup");
    if (selected(t, popup, "popup.scrap@1"))
        single_pair(d, popup, "controls.popup", "ink", "paper");
    uint16_t ent = path_node(t, "controls.entry");
    if (selected(t, ent, "entry.paper@1")) {
        single_pair(d, ent, "controls.entry text", "ink", "paper");
        single_pair(d, ent, "controls.entry placeholder", "ink", "paper");
        single_pair(d, ent, "controls.entry cursor", "paper", "ink");
        single_pair(d, ent, "controls.entry selected", "$selected_text_role", "$selected_role");
    }
    uint16_t hdr = path_node(t, "header"), form = disktheme_member(t, hdr, "form");
    if (selected(t, form, "title.cap@1"))
        pair_list(d, form, "header.form cap", "pairs");
    else if (selected(t, form, "title.tape@1")) {
        const char *title = get_text(t, hdr, "title_role");
        if (title) single_pair(d, form, "header.form tape", title, "$role");
    }
    clock_pairs(d, path_node(t, "screens.home.clock"), "screens.home.clock");
    clock_pairs(d, path_node(t, "screens.saver.clock"), "screens.saver.clock");
    play_pair(d, path_node(t, "screens.now_playing"), false);
    play_pair(d, path_node(t, "screens.receiver"), true);
    tile_pairs(d, path_node(t, "screens.quick_settings.tile"));
    uint16_t song = path_node(t, "screens.saver.song");
    if (selected(t, song, "song.well@1")) {
        single_pair(d, song, "screens.saver.song track", "$track_role", "$well_role");
        single_pair(d, song, "screens.saver.song artist", "text_secondary", "$well_role");
    } else if (selected(t, song, "song.pebble@1")) {
        single_pair(d, song, "screens.saver.song", "$ink_role", "$fill_role");
    } else if (selected(t, song, "song.tape@1")) {
        single_pair(d, song, "screens.saver.song", "$ink_role", "$tape_role");
    } else if (selected(t, song, "song.panel@1")) {
        single_pair(d, song, "screens.saver.song", "$ink_role", "$panel_role");
    }
    uint16_t mark = path_node(t, "screens.saver.date_mark");
    if (selected(t, mark, "mark.highlighter@1"))
        single_pair(d, mark, "screens.saver.date_mark", "$ink_role", "$fill_role");
    uint16_t empty = path_node(t, "screens.empty");
    if (selected(t, empty, "empty.block@1")) {
        single_pair(d, empty, "screens.empty", "$ink_role", "$fill_role");
    } else if (selected(t, empty, "empty.pebble@1")) {
        single_pair(d, empty, "screens.empty", "text_primary", "$fill_role");
    } else if (selected(t, empty, "empty.paper@1")) {
        single_pair(d, empty, "screens.empty", "ink", "$paper_role");
    }
    uint16_t scan = disktheme_member(t, empty, "scan");
    if (selected(t, scan, "stacked@1"))
        scrap(d, disktheme_member(t, scan, "button"), "screens.empty.scan.button");
}

static void target_note(reader_t *r, const char *path, const char *action, int w, int h, int reach)
{
    if (w && h && (w + 2 * reach < 44 || h + 2 * reach < 44)) {
        char message[100];
        snprintf(message, sizeof(message), "%s is %dx%d px including reach, guideline 44 px",
                 action, w + 2 * reach, h + 2 * reach);
        warn(r, DT_W_TARGET, path, message);
    }
}

static void target_notes(reader_t *r, const disktheme_t *t)
{
    static const char *const paths[] = {"header", "screens.home", "screens.now_playing",
                                       "screens.receiver", "screens.quick_settings"};
    for (unsigned i = 0; i < COUNT(paths); i++) {
        uint16_t node = path_node(t, paths[i]);
        for (unsigned j = 0; j < COUNT(targets); j++) {
            const target_t *a = &targets[j];
            if (selected(t, node, a->layout))
                target_note(r, paths[i], a->action, a->w, a->h, a->reach);
        }
        uint16_t key = disktheme_member(t, node, "play_key");
        bool pill = selected(t, key, "key.pill@1");
        if (selected(t, node, "np.centred-cover@1")) {
            int size = get(t, key, "size").number;
            int reach = selected(t, key, "key.disc@1") ? 18 : 4;
            if (pill) target_note(r, paths[i], "np.play", 64, 44, 4);
            else if (selected(t, key, "key.disc@1") || selected(t, key, "key.plate@1") ||
                     selected(t, key, "key.ringed@1"))
                target_note(r, paths[i], "np.play", size, size, reach);
        } else if (selected(t, node, "rx.centred@1")) {
            uint16_t tr = disktheme_member(t, node, "transport");
            disktheme_value_t h = disktheme_value(t, disktheme_item(t, tr, 1));
            int height = h.kind == DT_INTEGER ? h.number : 44;
            target_note(r, paths[i], "rx.play", pill ? 64 : height, height, 0);
        }
    }
}

static void diagnostics(validator_t *v, const disktheme_t *t)
{
    reader_t *r = v->r;
    diagnostics_t d = {.r = r, .theme = t};
    for (unsigned var = 0; var < COUNT(variants); var++) {
        d.variant = var;
        d.paper = get_text(t, path_node(t, "aliases.paper"), variants[var]);
        d.ink = get_text(t, path_node(t, "aliases.ink"), variants[var]);
        uint16_t pal = disktheme_member(t, path_node(t, "palettes"), variants[var]);
        for (unsigned i = 0; i < COUNT(d.palette); i++)
            d.palette[i] = get(t, pal, roles[i]).number;
        char path[24];
        snprintf(path, sizeof(path), "palettes.%s", variants[var]);
        for (unsigned i = 0; i < COUNT(contrast_rules); i++) {
            const contrast_t *c = &contrast_rules[i];
            uint32_t bg = d.palette[c->bg];
            if (c->under >= 0) bg = over(bg, d.palette[c->under], c->alpha);
            double got = ratio(d.palette[c->fg], bg);
            if (got * 10.0 + 1e-6 < c->need)
                contrast_note(&d, DT_W_CONTRAST, path, roles[c->fg], roles[c->bg], got, c->need);
        }
        component_notes(&d);
    }
    const char *image_warning = "text contrast over an image needs rendering";
    if (disktheme_value(t, path_node(t, "background.image")).kind == DT_OBJECT)
        warn(r, DT_W_IMAGE_TEXT, "background.image", image_warning);
    if (selected(t, path_node(t, "screens.receiver.waiting"), "waiting.image@1"))
        warn(r, DT_W_IMAGE_TEXT, "screens.receiver.waiting", image_warning);
    target_notes(r, t);
    unsigned families = 0;
    for (unsigned i = 0; i < COUNT(v->faces); i++) {
        bool seen = false;
        for (unsigned j = 0; j < i; j++)
            if (!strcmp(v->faces[i]->family, v->faces[j]->family)) seen = true;
        if (!seen) families++;
    }
    if (families > 3) warn(r, DT_W_MIXED_FACES, "fonts.roles", "more than three font families");
}

static void *default_alloc(void *ctx, size_t bytes)
{
    (void)ctx;
    return malloc(bytes);
}

static void default_release(void *ctx, void *block)
{
    (void)ctx;
    free(block);
}

size_t disktheme_workspace_size(void)
{
    return sizeof(workspace_t);
}

disktheme_code_t disktheme_read(const void *data, size_t length, bool builtin,
    void *workspace, size_t workspace_bytes, const disktheme_allocator_t *allocator,
    disktheme_note_fn note, void *note_context, disktheme_t **out, disktheme_finding_t *error)
{
    reader_t r = {.data = data, .length = length, .builtin = builtin, .work = workspace,
                  .note_context = note_context, .error = error};
    if (out) *out = NULL;
    if (error) *error = (disktheme_finding_t){0};
    if (length > FILE_LIMIT || (!data && length)) {
        fail(&r, DT_E_FILE, "", "input exceeds 2 MiB or is unavailable");
        return r.code;
    }
    if (!workspace || workspace_bytes < sizeof(workspace_t) ||
        (uintptr_t)workspace % _Alignof(workspace_t) || !out ||
        (allocator && (!allocator->alloc || !allocator->release))) {
        fail(&r, DT_E_RESOURCE, "", "reader needs an aligned workspace and allocator");
        return r.code;
    }
    if (!text_ok(data, length)) {
        fail(&r, DT_E_TEXT, "", "expected UTF-8 without BOM or NUL");
        return r.code;
    }
    if (!scan_json(&r)) {
        char path[40];
        snprintf(path, sizeof(path), "byte %zu", r.pos);
        fail(&r, DT_E_JSON, path, NULL);
        return r.code;
    }
    if (length - r.payload > JSON_LIMIT) fail(&r, DT_E_LIMIT, "", "structural JSON exceeds 128 KiB");
    if (r.max_depth > DEPTH_LIMIT) fail(&r, DT_E_LIMIT, "", "JSON depth exceeds 12");
    if (r.count > TOKEN_LIMIT) fail(&r, DT_E_LIMIT, "", "JSON exceeds 8192 tokens");
    if (r.code || !check_strings(&r) || !check_duplicates(&r) || !envelope(&r))
        return r.code;

    if (error) {
        char name[STRING_LIMIT + 1];
        string(&r, member(&r, 0, "name"), name);
        size_t n = strlen(name);
        if (n < sizeof error->display_name) memcpy(error->display_name, name, n + 1);
    }
    validator_t v = {.r = &r};
    schema(&v);
    assets(&v);
    if (r.code) return r.code;
    geometry(&r);
    if (r.code) return r.code;

    builder_t b = {.v = &v};
    build_model(&b);
    size_t nodes_bytes = b.nodes * sizeof(node_t);
    if (nodes_bytes > MODEL_LIMIT - sizeof(disktheme_t) ||
        b.strings > MODEL_LIMIT - sizeof(disktheme_t) - nodes_bytes) {
        fail(&r, DT_E_LIMIT, "", "resolved theme exceeds 64 KiB");
        return r.code;
    }
    size_t size = sizeof(disktheme_t) + nodes_bytes + b.strings;
    disktheme_allocator_t a = allocator ? *allocator :
        (disktheme_allocator_t){default_alloc, default_release, NULL};
    disktheme_t *theme = a.alloc(a.context, size);
    if (!theme) {
        fail(&r, DT_E_RESOURCE, "", NULL);
        return r.code;
    }
    *theme = (disktheme_t){.allocator = a, .nodes = b.nodes, .assets = v.asset_count};
    memcpy(theme->asset, v.assets, v.asset_count * sizeof(v.assets[0]));
    b = (builder_t){.v = &v, .model = theme, .text = (char *)theme->node + nodes_bytes};
    build_model(&b);
    if (!bind_defaults(theme)) {
        disktheme_free(theme);
        fail(&r, DT_E_REF, "", "unresolved catalogue default");
        return r.code;
    }
    if (note) {
        r.note = note;
        schema(&v);
        unused_asset_notes(&v);
        diagnostics(&v, theme);
    }
    *out = theme;
    return DT_OK;
}

void disktheme_free(disktheme_t *theme)
{
    if (theme) theme->allocator.release(theme->allocator.context, theme);
}
