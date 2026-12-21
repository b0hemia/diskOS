/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISKTHEME_H
#define DISKTHEME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct disktheme disktheme_t;

typedef enum {
    DT_OK, DT_E_FILE, DT_E_TEXT, DT_E_JSON, DT_E_LIMIT, DT_E_FORMAT, DT_E_NEWER,
    DT_E_ID, DT_E_KEY_UNKNOWN, DT_E_KEY_DUP, DT_E_KEY_MISSING, DT_E_TYPE,
    DT_E_RANGE, DT_E_ENUM, DT_E_REF, DT_E_FONT, DT_E_COMPAT, DT_E_ASSET,
    DT_E_GEOMETRY, DT_E_RESOURCE, DT_W_CONTRAST, DT_W_CONTRAST_COMPONENT,
    DT_W_IMAGE_TEXT, DT_W_TARGET, DT_W_FONT_COVERAGE, DT_W_LICENSE,
    DT_W_ASSET_UNUSED, DT_W_MIXED_FACES
} disktheme_code_t;

typedef struct {
    disktheme_code_t code;
    char path[192];
    char message[256];
    char display_name[25];  /* For rejected files with a safe top-level name. */
} disktheme_finding_t;

const char *disktheme_code_name(disktheme_code_t code);

typedef struct {
    void *(*alloc)(void *context, size_t bytes);
    void (*release)(void *context, void *block);
    void *context;
} disktheme_allocator_t;

typedef void (*disktheme_note_fn)(void *context, const disktheme_finding_t *note);

typedef struct {
    uint32_t png_offset, png_length; /* Base64 JSON string contents in the original bytes. */
    uint32_t encoded_bytes;
    uint16_t width, height;
    char id[25];
} disktheme_asset_t;

typedef enum {
    DT_ABSENT, DT_OBJECT, DT_ARRAY, DT_NULL, DT_BOOLEAN, DT_INTEGER, DT_STRING,
    DT_ENUM, DT_RGB, DT_COLOUR_ROLE, DT_COLOUR_REF, DT_FONT_REF, DT_GLYPH,
    DT_ASSET_REF, DT_SELECTION, DT_PNG
} disktheme_kind_t;

typedef struct {
    disktheme_kind_t kind;
    int32_t number;       /* Integer, Boolean, RGB, asset index, or entry index. */
    const char *text;     /* Named values and literal text. */
} disktheme_value_t;

/* Use one workspace per concurrent read. It can be reused immediately after a read. */
size_t disktheme_workspace_size(void);

/* Bytes stay immutable during the call. Keep the same snapshot for the asset hook.
 * Allocator may be NULL for malloc/free. Successful reads own exactly one block. */
disktheme_code_t disktheme_read(const void *bytes, size_t length, bool builtin,
    void *workspace, size_t workspace_bytes, const disktheme_allocator_t *allocator,
    disktheme_note_fn note, void *note_context, disktheme_t **out, disktheme_finding_t *error);
void disktheme_free(disktheme_t *theme);
bool disktheme_filename_valid(const char *name);

/* Node zero is the root. A missing node is UINT16_MAX. */
uint16_t disktheme_member(const disktheme_t *theme, uint16_t node, const char *key);
uint16_t disktheme_item(const disktheme_t *theme, uint16_t node, unsigned index);
disktheme_value_t disktheme_value(const disktheme_t *theme, uint16_t node);
const disktheme_asset_t *disktheme_asset(const disktheme_t *theme, unsigned index);

/* Later decode/render stages own dispatch and sandboxing. The asset hook receives
 * the original bounded base64 span and dimensions so it can check the pixel stream. */
typedef bool (*disktheme_check_asset_pixels_fn)(void *context,
    const void *base64_span, const disktheme_asset_t *asset);
typedef bool (*disktheme_check_render_fn)(void *context, const disktheme_t *theme);

#endif
