/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "appicon.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FILE_MOST (256 * 1024)
#define SIDE_MOST 512

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_GIF
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_FAILURE_STRINGS
#define STBI_MAX_DIMENSIONS SIDE_MOST
/* A picture of 512 x 512 needs 2 MB in one piece at most; a small file can unpack to hundreds. */
static void *piece(void *p, size_t n){ return n > (4u << 20) ? NULL : realloc(p, n); }
#define STBI_MALLOC(n) piece(NULL, n)
#define STBI_REALLOC(p, n) piece(p, n)
#define STBI_FREE(p) free(p)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "tools/stb_image.h"
#pragma GCC diagnostic pop

static unsigned char *whole(const char *path, int *n){
    struct stat st; unsigned char *b = NULL;
    int f = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if(f < 0) return NULL;
    if(!fstat(f, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= FILE_MOST && (b = malloc((size_t)st.st_size))){
        ssize_t k; *n = 0;
        while(*n < st.st_size && (k = read(f, b + *n, (size_t)(st.st_size - *n))) > 0) *n += (int)k;
        if(*n != st.st_size){ free(b); b = NULL; }
    }
    close(f);
    return b;
}
/* How much of pixel x, y lies inside the round corners, 0 to 16. */
static unsigned inside(int px_all, int x, int y){
    unsigned in = 0; const int e = 8 * px_all, r = e * 11 / 48;
    for(int s = 0; s < 16; s++){
        int px = 8 * x + 1 + 2 * (s & 3), py = 8 * y + 1 + 2 * (s >> 2);
        int dx = px < r ? r - px : px > e - r ? px - (e - r) : 0, dy = py < r ? r - py : py > e - r ? py - (e - r) : 0;
        in += dx * dx + dy * dy <= r * r;
    }
    return in;
}
int appicon_read(const char *path, int px, unsigned char *out){
    int n = 0; unsigned char *file = whole(path, &n);
    int r = file ? appicon_make(file, n, px, out) : -1;
    free(file);
    return r;
}
int appicon_make(const unsigned char *png, int n, int px, unsigned char *out){
    int w = 0, h = 0, was;
    unsigned char *p = stbi_load_from_memory(png, n, &w, &h, &was, 4);
    if(!p) return -1;
    int side = w > h ? w : h, left = (side - w) / 2, top = (side - h) / 2;     /* one that is not square sits in the middle */
    for(int y = 0; y < px; y++) for(int x = 0; x < px; x++, out += 4){
        int x0 = x * side / px, x1 = (x + 1) * side / px, y0 = y * side / px, y1 = (y + 1) * side / px;
        unsigned c[4] = { 0, 0, 0, 0 }, all = 0;
        if(x1 == x0) x1++;
        if(y1 == y0) y1++;
        for(int sy = y0; sy < y1; sy++) for(int sx = x0; sx < x1; sx++, all++){
            int ix = sx - left, iy = sy - top;
            if(ix < 0 || iy < 0 || ix >= w || iy >= h) continue;
            const unsigned char *q = p + 4 * (iy * w + ix);
            for(int i = 0; i < 3; i++) c[i] += q[i] * q[3];                    /* a clear pixel gives no colour */
            c[3] += q[3];
        }
        for(int i = 0; i < 3; i++) out[2 - i] = c[3] ? (unsigned char)((c[i] + c[3] / 2) / c[3]) : 0;
        out[3] = (unsigned char)(c[3] / all * inside(px, x, y) / 16);
    }
    stbi_image_free(p);
    return 0;
}
