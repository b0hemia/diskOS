/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef THEME_SELECTION_H
#define THEME_SELECTION_H

#include "theme_engine.h"

enum { THEME_CARD_MAX = 64 };
typedef enum { THEME_BUILTIN, THEME_CARD, THEME_LEGACY } theme_source_t;
typedef struct {
    theme_source_t source;
    int preset;
    char id[65], file[65], digest[65];
} theme_selection_t;

typedef struct {
    theme_selection_t selection;
    char name[65], author[49];
    uint32_t swatch[3];
    disktheme_finding_t error;
    bool missing;
} theme_picker_entry_t;

theme_selection_t theme_selection_get(void);
theme_selection_t theme_selection_builtin(int preset);
bool theme_selection_matches(const theme_selection_t *a, const theme_selection_t *b);
bool theme_selection_is_running(const theme_selection_t *selection);
bool theme_selection_startup(theme_selection_t *selection, int *preset);
void theme_selection_read_only(void);   /* from now on theme_selection_startup installs the saved choice and writes nothing */
void theme_selection_first_frame(void);
bool theme_selection_waiting(void);     /* the saved theme could not be read at the start, and now it can */
void theme_selection_painted(void);
void theme_selection_crashed(void);
void theme_selection_healthy(void);
theme_engine_t *theme_selection_load(theme_selection_t *selection, disktheme_finding_t *error, bool *missing);
unsigned theme_selection_scan(theme_picker_entry_t rows[THEME_CARD_MAX + 1], bool *more);

bool theme_selection_available(const theme_selection_t *selection);
bool theme_selection_same_bytes(const theme_selection_t *selection, bool *missing);

/* The picker passes the digest from the isolated candidate. */
bool theme_selection_apply(const theme_selection_t *selection, const char *destination);
void theme_selection_cycle(void);
void theme_selection_rollback(void);
bool ui_theme_reload_pending(void);

#endif
