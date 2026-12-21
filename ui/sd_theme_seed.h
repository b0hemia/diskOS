/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISKOS_SD_THEME_SEED_H
#define DISKOS_SD_THEME_SEED_H

#include <stdbool.h>

int sd_theme_open_dir(int root, bool create);

/* Start once, after the protected player launch has been confirmed. */
void sd_theme_seed_start(void);

int sd_theme_seed_reload_begin(void);
void sd_theme_seed_reload_end(void);

#endif
