/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Strict JSON reader for text we did not write: one pass, bounded depth, nothing allocated. */
#ifndef DISKOS_JSREAD_H
#define DISKOS_JSREAD_H
#include <stdlib.h>
#include <string.h>

#define JSON_DEPTH 8
typedef struct { const char *p, *end; int bad; } js_t;
typedef void (*js_field_fn)(void *ctx, const char *key, js_t *j);

static inline int js_peek(js_t *j){
    while(j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
    return !j->bad && j->p < j->end ? (unsigned char)*j->p : -1;
}
static inline int js_take(js_t *j, int c){ if(js_peek(j) != c) return 0; j->p++; return 1; }
static inline int js_hex4(js_t *j){
    int v = 0;
    if(j->end - j->p < 4) return -1;
    for(int i = 0; i < 4; i++){
        int c = (unsigned char)*j->p++, d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
        if(d < 0) return -1;
        v = v * 16 + d;
    }
    return v;
}
/* Decodes a string. 1 = it fits in cap and holds no NUL; 0 = it does not (out is ""), or j->bad. The text is never longer
 * than its source, so out may also be the place of the opening quote. */
static inline int js_str(js_t *j, char *out, size_t cap){
    size_t n = 0; int fits = 1;
    if(!js_take(j, '"')){ out[0] = 0; j->bad = 1; return 0; }
    for(;;){
        if(j->p >= j->end || (unsigned char)*j->p < 0x20){ j->bad = 1; break; }
        unsigned c = (unsigned char)*j->p++;
        if(c == '"'){ if(!fits) n = 0; out[n] = 0; return fits; }
        char b[4]; int k = 1; b[0] = (char)c;
        if(c == '\\'){
            if(j->p >= j->end){ j->bad = 1; break; }
            static const char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
            const char *e = memchr(from, *j->p, 8);
            if(e){ b[0] = to[e - from]; j->p++; }
            else if(*j->p == 'u'){
                j->p++;
                int u = js_hex4(j), lo;
                if(u >= 0xD800 && u < 0xDC00){
                    if(j->end - j->p < 6 || j->p[0] != '\\' || j->p[1] != 'u'){ j->bad = 1; break; }
                    j->p += 2; lo = js_hex4(j);
                    if(lo < 0xDC00 || lo > 0xDFFF){ j->bad = 1; break; }
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                } else if(u < 0 || (u >= 0xDC00 && u < 0xE000)){ j->bad = 1; break; }
                if(u == 0) fits = 0;
                if(u < 0x80) b[0] = (char)u;
                else if(u < 0x800){ k = 2; b[0] = (char)(0xC0 | u >> 6); b[1] = (char)(0x80 | (u & 63)); }
                else if(u < 0x10000){ k = 3; b[0] = (char)(0xE0 | u >> 12); b[1] = (char)(0x80 | (u >> 6 & 63)); b[2] = (char)(0x80 | (u & 63)); }
                else { k = 4; b[0] = (char)(0xF0 | u >> 18); b[1] = (char)(0x80 | (u >> 12 & 63)); b[2] = (char)(0x80 | (u >> 6 & 63)); b[3] = (char)(0x80 | (u & 63)); }
            } else { j->bad = 1; break; }
        }
        if(n + (size_t)k >= cap) fits = 0;
        if(fits){ memcpy(out + n, b, (size_t)k); n += (size_t)k; }
    }
    out[0] = 0;
    return 0;
}
static inline int js_word(js_t *j, const char *w){
    size_t n = strlen(w);
    if(js_peek(j) < 0 || (size_t)(j->end - j->p) < n || memcmp(j->p, w, n)) return 0;
    j->p += n; return 1;
}
static inline double js_num(js_t *j){
    char b[32]; size_t n = 0; char *e;
    (void)js_peek(j);
    while(j->p < j->end && n < sizeof b - 1 && *j->p && strchr("+-.0123456789eE", *j->p)) b[n++] = *j->p++;
    b[n] = 0;
    double v = strtod(b, &e);
    if(!n || *e || b[0] == '+' || b[0] == '.') j->bad = 1;
    return v;
}
static inline void js_object(js_t *j, js_field_fn fn, void *ctx, int depth);
static inline void js_skip(js_t *j, int depth){
    char s[1];
    int c = js_peek(j);
    if(depth > JSON_DEPTH) j->bad = 1;
    else if(c == '"') js_str(j, s, sizeof s);
    else if(c == '{') js_object(j, NULL, NULL, depth + 1);
    else if(c == '['){
        j->p++;
        if(js_take(j, ']')) return;
        do js_skip(j, depth + 1); while(!j->bad && js_take(j, ','));
        if(!js_take(j, ']')) j->bad = 1;
    } else if(!js_word(j, "true") && !js_word(j, "false") && !js_word(j, "null")) js_num(j);
}
static inline void js_object(js_t *j, js_field_fn fn, void *ctx, int depth){
    if(!js_take(j, '{')){ j->bad = 1; return; }
    if(js_take(j, '}')) return;
    do {
        char key[32];
        js_str(j, key, sizeof key);
        if(!js_take(j, ':')) j->bad = 1;
        if(j->bad) return;
        if(fn) fn(ctx, key, j); else js_skip(j, depth);
    } while(!j->bad && js_take(j, ','));
    if(!js_take(j, '}')) j->bad = 1;
}
static inline int js_end(js_t *j){ return js_peek(j) < 0 && !j->bad && j->p == j->end; }


/* Text we may show: valid UTF-8, no control characters, not empty. */
static inline int js_text_ok(const char *s){
    if(!*s) return 0;
    for(const unsigned char *p = (const unsigned char *)s; *p; ){
        unsigned c = *p++; int more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : -1;
        if(more < 0 || c < 0x20 || c == 0x7F) return 0;
        unsigned u = more == 0 ? c : c & (0x3Fu >> more);
        for(int i = 0; i < more; i++, p++){ if((*p & 0xC0) != 0x80) return 0; u = u << 6 | (*p & 0x3Fu); }
        if((u >= 0x80 && u < 0xA0) || (more == 2 && (u < 0x800 || (u >= 0xD800 && u < 0xE000))) || (more == 3 && (u < 0x10000 || u > 0x10FFFF))) return 0;
    }
    return 1;
}
#endif
