/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISKTHEME_ASSETS_H
#define DISKTHEME_ASSETS_H

#include "disktheme.h"

#include <stddef.h>
#include <stdint.h>

enum {
    DISKTHEME_DECODED_LIMIT = 2 * 1024 * 1024,
    DISKTHEME_ASSET_SCRATCH_LIMIT = 1024 * 1024,
    DISKTHEME_THEME_BUDGET = 8 * 1024 * 1024
};

typedef struct {
    disktheme_allocator_t allocator;
    size_t limit;
    size_t live;
    size_t peak;
} disktheme_budget_t;

typedef struct disktheme_assets disktheme_assets_t;

typedef struct {
    uint8_t *bgra;
    size_t bytes;
    uint16_t width, height;
    char id[25];
} disktheme_decoded_asset_t;

void disktheme_budget_init(disktheme_budget_t *budget,
    const disktheme_allocator_t *allocator, size_t already_live, size_t limit);
bool disktheme_budget_charge(disktheme_budget_t *budget, size_t bytes);
bool disktheme_budget_uncharge(disktheme_budget_t *budget, size_t bytes);
void *disktheme_budget_alloc(disktheme_budget_t *budget, size_t bytes);
void disktheme_budget_free(void *block);

/* One long-lived budget covers active and candidate ownership. Its owner
 * serializes mutations across worker/UI handoff. It must outlive every block.
 * Bytes are the same immutable snapshot passed to disktheme_read().
 * Failure leaves the starting live count. */
disktheme_code_t disktheme_assets_decode(const void *bytes, size_t length,
    const disktheme_t *theme, disktheme_budget_t *budget,
    disktheme_assets_t **out, disktheme_finding_t *error);
void disktheme_assets_free(disktheme_assets_t *assets);
unsigned disktheme_assets_count(const disktheme_assets_t *assets);
const disktheme_decoded_asset_t *disktheme_decoded_asset(
    const disktheme_assets_t *assets, unsigned index);
size_t disktheme_assets_decoded_bytes(const disktheme_assets_t *assets);
size_t disktheme_assets_scratch_peak(const disktheme_assets_t *assets);

#endif
