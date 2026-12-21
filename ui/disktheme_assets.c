/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "disktheme_assets.h"

#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef union {
    max_align_t align;
    struct {
        disktheme_budget_t *budget;
        size_t bytes;
        size_t charged;
    } value;
} budget_header_t;

typedef struct decode decode_t;
static _Thread_local decode_t *stbi_decode;
static void *stbi_count_alloc(size_t bytes);
static void *stbi_count_realloc(void *block, size_t old_bytes, size_t bytes);
static void stbi_count_free(void *block);

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_ZLIB
#define STBI_SUPPORT_ZLIB
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_FAILURE_STRINGS
#define STBI_MALLOC(bytes) stbi_count_alloc(bytes)
#define STBI_REALLOC_SIZED(block, old_bytes, bytes) \
    stbi_count_realloc(block, old_bytes, bytes)
#define STBI_FREE(block) stbi_count_free(block)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "tools/stb_image.h"
#pragma GCC diagnostic pop

enum { IMAGE_LIMIT = 8, PNG_LIMIT = 512 * 1024 };

struct disktheme_assets {
    disktheme_budget_t *budget;
    size_t decoded_bytes, scratch_peak;
    unsigned count;
    disktheme_decoded_asset_t item[IMAGE_LIMIT];
};

struct decode {
    disktheme_budget_t *budget;
    size_t scratch_live, scratch_peak;
};

static void *default_alloc(void *context, size_t bytes)
{
    (void)context;
    return malloc(bytes);
}

static void default_release(void *context, void *block)
{
    (void)context;
    free(block);
}

void disktheme_budget_init(disktheme_budget_t *budget,
    const disktheme_allocator_t *allocator, size_t already_live, size_t limit)
{
    if (!budget) return;
    budget->allocator = allocator ? *allocator :
        (disktheme_allocator_t){default_alloc, default_release, NULL};
    budget->limit = limit;
    budget->live = already_live;
    budget->peak = already_live;
}

bool disktheme_budget_charge(disktheme_budget_t *budget, size_t bytes)
{
    if (!budget || bytes > budget->limit ||
        budget->live > budget->limit - bytes)
        return false;
    budget->live += bytes;
    if (budget->live > budget->peak) budget->peak = budget->live;
    return true;
}

bool disktheme_budget_uncharge(disktheme_budget_t *budget, size_t bytes)
{
    if (!budget || bytes > budget->live) return false;
    budget->live -= bytes;
    return true;
}

void *disktheme_budget_alloc(disktheme_budget_t *budget, size_t bytes)
{
    if (!budget || !budget->allocator.alloc || !budget->allocator.release ||
        bytes > SIZE_MAX - sizeof(budget_header_t))
        return NULL;
    size_t charged = sizeof(budget_header_t) + bytes;
    if (!disktheme_budget_charge(budget, charged)) return NULL;
    budget_header_t *h = budget->allocator.alloc(budget->allocator.context,
        charged);
    if (!h) {
        bool ok = disktheme_budget_uncharge(budget, charged);
        assert(ok);
        (void)ok;
        return NULL;
    }
    h->value.budget = budget;
    h->value.bytes = bytes;
    h->value.charged = charged;
    return h + 1;
}

void disktheme_budget_free(void *block)
{
    if (!block) return;
    budget_header_t *h = (budget_header_t *)block - 1;
    disktheme_budget_t *budget = h->value.budget;
    bool ok = disktheme_budget_uncharge(budget, h->value.charged);
    assert(ok);
    (void)ok;
    budget->allocator.release(budget->allocator.context, h);
}

static void *scratch_alloc(decode_t *d, size_t bytes)
{
    if (!bytes || bytes > SIZE_MAX - sizeof(budget_header_t))
        return NULL;
    size_t charged = sizeof(budget_header_t) + bytes;
    if (charged > DISKTHEME_ASSET_SCRATCH_LIMIT ||
        d->scratch_live > DISKTHEME_ASSET_SCRATCH_LIMIT - charged)
        return NULL;
    void *p = disktheme_budget_alloc(d->budget, bytes);
    if (!p) return NULL;
    d->scratch_live += charged;
    if (d->scratch_live > d->scratch_peak) d->scratch_peak = d->scratch_live;
    return p;
}

static void scratch_free(decode_t *d, void *block)
{
    if (!block) return;
    budget_header_t *h = (budget_header_t *)block - 1;
    assert(d->scratch_live >= h->value.charged);
    d->scratch_live -= h->value.charged;
    disktheme_budget_free(block);
}

static void *stbi_count_alloc(size_t bytes)
{
    return stbi_decode ? scratch_alloc(stbi_decode, bytes) : NULL;
}

static void *stbi_count_realloc(void *block, size_t old_bytes, size_t bytes)
{
    if (!stbi_decode) return NULL;
    void *next = scratch_alloc(stbi_decode, bytes);
    if (!next) return NULL;
    if (block) {
        memcpy(next, block, old_bytes < bytes ? old_bytes : bytes);
        scratch_free(stbi_decode, block);
    }
    return next;
}

static void stbi_count_free(void *block)
{
    if (!block || !stbi_decode) return;
    scratch_free(stbi_decode, block);
}

static void set_error(disktheme_finding_t *error, disktheme_code_t code,
                      unsigned index, const char *message)
{
    if (!error) return;
    error->code = code;
    snprintf(error->path, sizeof(error->path), "assets[%u].png", index);
    snprintf(error->message, sizeof(error->message), "%s: %s",
             error->path, message);
}

static int b64_value(unsigned c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int hex_value(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool json_char(const unsigned char **p, const unsigned char *end,
                      unsigned *out)
{
    if (*p >= end) return false;
    unsigned c = *(*p)++;
    if (c != '\\') {
        *out = c;
        return true;
    }
    if (*p >= end) return false;
    c = *(*p)++;
    switch (c) {
    case '"':
    case '\\':
    case '/':
        break;
    case 'b':
        c = '\b';
        break;
    case 'f':
        c = '\f';
        break;
    case 'n':
        c = '\n';
        break;
    case 'r':
        c = '\r';
        break;
    case 't':
        c = '\t';
        break;
    case 'u':
        if ((size_t)(end - *p) < 4) return false;
        c = 0;
        for (unsigned i = 0; i < 4; i++) {
            int h = hex_value(*(*p)++);
            if (h < 0) return false;
            c = c * 16 + (unsigned)h;
        }
        break;
    default:
        return false;
    }
    *out = c;
    return true;
}

static bool base64_decode(const unsigned char *src, size_t length,
                          unsigned char *out, size_t out_bytes)
{
    const unsigned char *p = src;
    const unsigned char *end = src + length;
    size_t at = 0;

    while (p < end) {
        unsigned c[4];
        int v[4] = {0, 0, 0, 0};
        unsigned pad = 0;

        for (unsigned i = 0; i < 4; i++)
            if (!json_char(&p, end, &c[i])) return false;

        v[0] = b64_value(c[0]);
        v[1] = b64_value(c[1]);
        if (v[0] < 0 || v[1] < 0) return false;

        if (c[2] == '=') {
            if (c[3] != '=') return false;
            pad = 2;
        } else {
            v[2] = b64_value(c[2]);
            if (v[2] < 0) return false;
            if (c[3] == '=') {
                pad = 1;
            } else {
                v[3] = b64_value(c[3]);
                if (v[3] < 0) return false;
            }
        }
        if (pad && p != end) return false;
        if ((pad == 2 && (v[1] & 15)) ||
            (pad == 1 && (v[2] & 3)))
            return false;

        size_t emit = 3 - pad;
        if (at > out_bytes || emit > out_bytes - at) return false;
        unsigned value = (unsigned)v[0] << 18 |
                         (unsigned)v[1] << 12 |
                         (unsigned)v[2] << 6 |
                         (unsigned)v[3];
        out[at++] = (unsigned char)(value >> 16);
        if (emit > 1) out[at++] = (unsigned char)(value >> 8);
        if (emit > 2) out[at++] = (unsigned char)value;
    }
    return at == out_bytes;
}

static uint32_t be32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}

static uint32_t adler32(const unsigned char *p, size_t length)
{
    uint32_t a = 1, b = 0;
    while (length) {
        size_t n = length > 5552 ? 5552 : length;
        length -= n;
        while (n--) {
            a += *p++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return b << 16 | a;
}

static unsigned char paeth(unsigned char a, unsigned char b, unsigned char c)
{
    int p = (int)a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

static bool unfilter(unsigned char *raw, unsigned width, unsigned height,
                     unsigned channels)
{
    size_t row_bytes = (size_t)width * channels;
    for (unsigned y = 0; y < height; y++) {
        unsigned char *row = raw + (size_t)y * (row_bytes + 1);
        unsigned filter = *row++;
        unsigned char *prior = y ? row - row_bytes - 1 : NULL;
        if (filter > 4) return false;
        for (size_t x = 0; x < row_bytes; x++) {
            unsigned char left = x >= channels ? row[x - channels] : 0;
            unsigned char up = prior ? prior[x] : 0;
            unsigned char corner = prior && x >= channels ? prior[x - channels] : 0;
            if (filter == 1) row[x] = (unsigned char)(row[x] + left);
            else if (filter == 2) row[x] = (unsigned char)(row[x] + up);
            else if (filter == 3) row[x] = (unsigned char)(row[x] + ((left + up) >> 1));
            else if (filter == 4) row[x] = (unsigned char)(row[x] + paeth(left, up, corner));
        }
    }
    return true;
}

typedef struct {
    size_t idat_bytes;
    unsigned channels;
    bool transparent;
    uint16_t tr, tg, tb;
} png_info_t;

static bool png_info(const unsigned char *png, size_t length, png_info_t *info,
                     unsigned char *idat, size_t idat_capacity)
{
    static const unsigned char signature[] =
        {137, 'P', 'N', 'G', 13, 10, 26, 10};
    size_t pos = 8, at = 0;
    bool ihdr = false, iend = false;

    memset(info, 0, sizeof(*info));
    if (length < sizeof(signature) ||
        memcmp(png, signature, sizeof(signature)))
        return false;

    while (pos <= length && length - pos >= 12) {
        size_t n = be32(png + pos);
        if (n > length - pos - 12) return false;
        const unsigned char *type = png + pos + 4;
        const unsigned char *body = png + pos + 8;

        if (!memcmp(type, "IHDR", 4)) {
            if (ihdr || n != 13) return false;
            if (body[9] == 2) info->channels = 3;
            else if (body[9] == 6) info->channels = 4;
            else return false;
            ihdr = true;
        } else if (!memcmp(type, "tRNS", 4)) {
            if (n != 6) return false;
            info->transparent = true;
            info->tr = (uint16_t)(body[0] << 8 | body[1]);
            info->tg = (uint16_t)(body[2] << 8 | body[3]);
            info->tb = (uint16_t)(body[4] << 8 | body[5]);
        } else if (!memcmp(type, "IDAT", 4)) {
            if (at > SIZE_MAX - n) return false;
            if (idat) {
                if (at > idat_capacity || n > idat_capacity - at)
                    return false;
                memcpy(idat + at, body, n);
            }
            at += n;
        } else if (!memcmp(type, "IEND", 4)) {
            if (n) return false;
            iend = true;
        }
        pos += n + 12;
        if (iend) break;
    }
    info->idat_bytes = at;
    return ihdr && iend && pos == length && info->channels != 0;
}

static bool inflate_exact(const unsigned char *input, size_t input_bytes,
                          unsigned char *output, size_t output_bytes)
{
    if (input_bytes < 6 || input_bytes > INT_MAX || output_bytes > INT_MAX)
        return false;
    unsigned cmf = input[0], flg = input[1];
    if ((cmf & 15) != 8 || (cmf >> 4) > 7 || ((cmf << 8) + flg) % 31 ||
        (flg & 32))
        return false;
    stbi__zbuf z;
    memset(&z, 0, sizeof(z));
    z.zbuffer = (stbi_uc *)input;
    z.zbuffer_end = (stbi_uc *)input + input_bytes;
    if (!stbi__do_zlib(&z, (char *)output, (int)output_bytes, 0, 1))
        return false;
    size_t produced = (size_t)(z.zout - z.zout_start);
    size_t advanced = (size_t)(z.zbuffer - input);
    size_t unread_bytes = (unsigned)z.num_bits / 8;
    if (advanced < unread_bytes) return false;
    size_t checksum = advanced - unread_bytes;
    if (produced != output_bytes) return false;
    return checksum + 4 == input_bytes &&
           be32(input + checksum) == adler32(output, produced);
}

static disktheme_code_t decode_one(const unsigned char *bytes, size_t length,
    const disktheme_asset_t *asset, unsigned index, decode_t *d,
    disktheme_decoded_asset_t *out, disktheme_finding_t *error)
{
    if ((size_t)asset->png_offset > length ||
        (size_t)asset->png_length > length - asset->png_offset ||
        asset->encoded_bytes > PNG_LIMIT) {
        set_error(error, DT_E_ASSET, index, "asset span is unavailable");
        return DT_E_ASSET;
    }
    unsigned char *png = disktheme_budget_alloc(d->budget, asset->encoded_bytes);
    if (!png) {
        set_error(error, DT_E_RESOURCE, index, "theme allocation budget exceeded");
        return DT_E_RESOURCE;
    }
    png_info_t info;
    if (!base64_decode(bytes + asset->png_offset, asset->png_length,
                       png, asset->encoded_bytes) ||
        !png_info(png, asset->encoded_bytes, &info, NULL, 0) ||
        !info.idat_bytes) {
        disktheme_budget_free(png);
        set_error(error, DT_E_ASSET, index, "malformed decoded PNG");
        return DT_E_ASSET;
    }
    unsigned char *idat = scratch_alloc(d, info.idat_bytes);
    if (!idat) {
        disktheme_budget_free(png);
        set_error(error, DT_E_RESOURCE, index, "PNG workspace exceeds its limit");
        return DT_E_RESOURCE;
    }
    if (!png_info(png, asset->encoded_bytes, &info, idat,
                  info.idat_bytes)) {
        scratch_free(d, idat);
        disktheme_budget_free(png);
        set_error(error, DT_E_ASSET, index, "malformed decoded PNG");
        return DT_E_ASSET;
    }
    size_t row = (size_t)asset->width * info.channels;
    size_t raw_bytes = (row + 1) * asset->height;
    unsigned char *raw = scratch_alloc(d, raw_bytes);
    if (!raw) {
        scratch_free(d, idat);
        disktheme_budget_free(png);
        set_error(error, DT_E_RESOURCE, index, "PNG workspace exceeds its limit");
        return DT_E_RESOURCE;
    }
    stbi_decode = d;
    bool valid = inflate_exact(idat, info.idat_bytes, raw, raw_bytes);
    stbi_decode = NULL;
    if (!valid) {
        scratch_free(d, raw);
        scratch_free(d, idat);
        disktheme_budget_free(png);
        set_error(error, DT_E_ASSET, index, "corrupt or incorrectly sized image data");
        return DT_E_ASSET;
    }
    if (!unfilter(raw, asset->width, asset->height, info.channels)) {
        scratch_free(d, raw);
        scratch_free(d, idat);
        disktheme_budget_free(png);
        set_error(error, DT_E_ASSET, index, "invalid scanline filter");
        return DT_E_ASSET;
    }
    size_t pixels = (size_t)asset->width * asset->height * 4;
    unsigned char *bgra = disktheme_budget_alloc(d->budget, pixels);
    if (!bgra) {
        scratch_free(d, raw);
        scratch_free(d, idat);
        disktheme_budget_free(png);
        set_error(error, DT_E_RESOURCE, index, "theme allocation budget exceeded");
        return DT_E_RESOURCE;
    }
    for (size_t i = 0, j = 0; i < (size_t)asset->width * asset->height; i++) {
        size_t y = i / asset->width;
        size_t x = i % asset->width;
        const unsigned char *p = raw + y * (row + 1) + 1 + x * info.channels;
        bgra[j++] = p[2];
        bgra[j++] = p[1];
        bgra[j++] = p[0];
        bgra[j++] = info.channels == 4 ? p[3] :
            info.transparent &&
            p[0] == (unsigned char)info.tr &&
            p[1] == (unsigned char)info.tg &&
            p[2] == (unsigned char)info.tb ? 0 : 255;
    }
    memcpy(out->id, asset->id, sizeof(out->id));
    out->width = asset->width;
    out->height = asset->height;
    out->bytes = pixels;
    out->bgra = bgra;
    scratch_free(d, raw);
    scratch_free(d, idat);
    disktheme_budget_free(png);
    return DT_OK;
}

disktheme_code_t disktheme_assets_decode(const void *bytes, size_t length,
    const disktheme_t *theme, disktheme_budget_t *budget,
    disktheme_assets_t **out, disktheme_finding_t *error)
{
    if (out) *out = NULL;
    if (error) *error = (disktheme_finding_t){0};
    if (!out || !theme || !budget || (!bytes && length)) {
        if (error) {
            error->code = DT_E_RESOURCE;
            snprintf(error->path, sizeof(error->path), "$");
            snprintf(error->message, sizeof(error->message), "$: decoder inputs are unavailable");
        }
        return DT_E_RESOURCE;
    }
    disktheme_assets_t *assets = disktheme_budget_alloc(budget, sizeof(*assets));
    if (!assets) {
        if (error) {
            error->code = DT_E_RESOURCE;
            snprintf(error->path, sizeof(error->path), "assets");
            snprintf(error->message, sizeof(error->message),
                     "assets: theme allocation budget exceeded");
        }
        return DT_E_RESOURCE;
    }
    memset(assets, 0, sizeof(*assets));
    assets->budget = budget;
    decode_t d = {.budget = budget};
    for (unsigned i = 0; i < IMAGE_LIMIT; i++) {
        const disktheme_asset_t *asset = disktheme_asset(theme, i);
        if (!asset) break;
        size_t pixels = (size_t)asset->width * asset->height * 4;
        if (pixels > DISKTHEME_DECODED_LIMIT ||
            assets->decoded_bytes > DISKTHEME_DECODED_LIMIT - pixels) {
            set_error(error, DT_E_ASSET, i, "decoded PNGs exceed 2 MiB");
            disktheme_assets_free(assets);
            return DT_E_ASSET;
        }
        disktheme_code_t code = decode_one(bytes, length, asset, i, &d,
                                           &assets->item[i], error);
        if (code != DT_OK) {
            disktheme_assets_free(assets);
            return code;
        }
        assets->count++;
        assets->decoded_bytes += pixels;
    }
    assets->scratch_peak = d.scratch_peak;
    *out = assets;
    return DT_OK;
}

void disktheme_assets_free(disktheme_assets_t *assets)
{
    if (!assets) return;
    for (unsigned i = 0; i < assets->count; i++)
        disktheme_budget_free(assets->item[i].bgra);
    disktheme_budget_free(assets);
}

unsigned disktheme_assets_count(const disktheme_assets_t *assets)
{
    return assets ? assets->count : 0;
}

const disktheme_decoded_asset_t *disktheme_decoded_asset(
    const disktheme_assets_t *assets, unsigned index)
{
    return assets && index < assets->count ? &assets->item[index] : NULL;
}

size_t disktheme_assets_decoded_bytes(const disktheme_assets_t *assets)
{
    return assets ? assets->decoded_bytes : 0;
}

size_t disktheme_assets_scratch_peak(const disktheme_assets_t *assets)
{
    return assets ? assets->scratch_peak : 0;
}

#pragma GCC diagnostic ignored "-Wunused-function"
