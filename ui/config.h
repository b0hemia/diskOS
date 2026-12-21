/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#ifndef CONFIG_H
#define CONFIG_H

/* A v1 card selection holds two 64-byte names and one SHA-256 in JSON. */
#define CFG_VALUE_CAP 240

/* Tiny key=value config persisted to /usr/data/diskos.conf.
 * Load once at startup; setters rewrite the whole file (it's small). */
void        cfg_load(void);
int         cfg_get_int(const char *key, int def);
int         cfg_set_int(const char *key, int v);   /* 0 ok, -1 save failed */
int cfg_unset(const char *key);
int cfg_unset_deferred(const char *key);
int cfg_save_error_pending(void);
int         cfg_set_int_deferred(const char *key, int v);  /* in-memory only; follow with cfg_flush() */
int         cfg_flush(void);                        /* one atomic rewrite/fsync of pending sets */
void        cfg_begin(void);                        /* start an atomic multi-key batch (snapshots the store) */
int cfg_commit(void); /* open batch: 0 durable; -1 snapshot restored;
                      * -2 file replaced, durability unconfirmed, memory follows file.
                      * Without a batch, behaves like cfg_flush(). */
const char *cfg_get_str(const char *key, const char *def);
int         cfg_set_str(const char *key, const char *v);   /* 0 ok, -1 save failed */
int         cfg_set_str_deferred(const char *key, const char *v);  /* in-memory only; follow with cfg_flush() */
/* returns 1 (and clears) if any cfg write failed since the last call - so the UI
 * can surface a "couldn't save" toast instead of losing the change silently. */
int         cfg_take_save_error(void);
int         cfg_remove_if(int (*match)(const char *key));  /* drop every key match() accepts, one atomic save; 0 ok, -1 nothing changed, -2 saved file changed but durability unconfirmed */

#endif
