#include "touch_scroll.h"
#include "indic.h"
/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "screens.h"
#include "i18n.h"
#include "rowpool.h"
#include "theme.h"
#include "theme_kit.h"
#include "sdio.h"
#include "folderbrowser.h"
#include "musicdb.h"
#include "scanner.h"
#include "fwcaps.h"
#include "ipc.h"
#include "playback.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>

/* File/folder browser (SCR_FOLDER).
 *
 * Parity item L24: a browsable directory tree of the SD card (mounted at
 * /tmp/sdcard), so a user can navigate folders and reach a track by its file
 * location rather than only by catalog axis (Songs/Albums/Artists/...).
 *
 * WHAT WORKS
 *   - Full folder navigation: folders (sorted first) then audio files (.mp3 /
 *     .flac / .wav, the set diskOS indexes - see scanner.c is_audio). Tap a
 *     folder to descend; the header back-chevron and the back swipe ascend one
 *     level and, at the SD root, leave the screen.
 *   - The folder and list position are kept across visits and restarts (FB_PLACE_PATH, written when the screen is
 *     left or the panel goes dark, only if changed). Going up shows the folder just left.
 *   - Use the stock browser order and slot IDs for a complete ordinary music
 *     folder. A tap can wait for the stock browse before starting playback.
 *   - Without a stock slot (the player lists no Opus, or did not answer), a tap plays through the folder's library songs
 *     in the order shown, as an exact type-5 queue; only if that cannot be built does the song play alone.
 *   - SACD .iso images the library has IS_ISO rows for, and .cue sheets, are listed too. Tapping one plays that
 *     file's tracks (SONG rows by PATH, TRACK order) as the exact type-5 queue the album drill uses (ui_play_plan).
 *     A sheet names its audio file(s) in FILE lines; the tracks live under that audio PATH.
 */

#define FB_ROOT        "/tmp/sdcard"
#define FB_MAXPATH     1024
#define FB_NAMELEN     IPC_FOLDER_NAME_CAP
/* Memory-safe ceiling on entries kept per folder. Folders are always retained (scan pass 0);
 * files fill the rest, so a flat music folder of a few thousand tracks shows in full. True
 * unlimited would need a row-recycling virtual list, which this device's RAM does not favour. */
#define FB_MAX_ENTRIES IPC_FOLDER_MAX
#define FB_STOCK_PAGE_MS 1200
#define FB_STOCK_TOTAL_MS 5000
#define FB_ROW_H         46
#define FB_ROW_GAP       6
#define FB_ROW_PITCH     (FB_ROW_H + FB_ROW_GAP)
#define FB_LIST_H        272
#ifndef FB_PLACE_PATH
#define FB_PLACE_PATH    "/usr/data/diskos-folder"
#endif
#ifndef FB_PLACE_DIR
#define FB_PLACE_DIR     "/usr/data"
#endif
#define FB_PLACE_MAGIC   "diskos-folder 1"

#define FB_K_AUDIO 0
#define FB_K_ISO   1     /* SACD image the library has IS_ISO rows for: opens its tracks */
#define FB_K_CUE   2     /* .cue sheet: opens the tracks of the file(s) it names */
typedef struct {
    char name[FB_NAMELEN];
    int  is_dir;
    int  kind;           /* FB_K_* for files */
    int  stock_id;
    mdb_cue_backing_t backing;
} fb_entry_t;

static char        g_dir[FB_MAXPATH];
static fb_entry_t *g_ent;                  /* grown on demand up to FB_MAX_ENTRIES */
static int         g_nent;
static int         g_opened;
static lv_obj_t   *g_list;
static lv_obj_t   *g_title;
static lv_obj_t   *g_play_all_row;
static row_pool_t g_rows;

/* audio files diskOS can play - mirror scanner.c is_audio() exactly. */
static int fb_has_ext(const char *name, const char *ext){
    size_t nl = strlen(name), el = strlen(ext);
    return nl > el && !strcasecmp(name + nl - el, ext);
}
static int fb_is_audio(const char *name){
    /* mirror scanner.c is_audio()'s music set (SONG-resident, folder-playable). .m4b is intentionally
     * NOT here: audiobooks are isolated in their own BOOKS table + Books menu, out of the folder queue. */
    return fb_has_ext(name, ".mp3") || fb_has_ext(name, ".flac")
        || fb_has_ext(name, ".wav") || fb_has_ext(name, ".m4a")
        /* the scanner's other formats (stock V2.57's list): a file Files shows must be one the scanner indexes */
        || fb_has_ext(name, ".aac") || fb_has_ext(name, ".ogg") || fb_has_ext(name, ".ape")
        || fb_has_ext(name, ".aif") || fb_has_ext(name, ".aiff") || fb_has_ext(name, ".wma")
        || fb_has_ext(name, ".dsf") || fb_has_ext(name, ".dff") || fb_has_ext(name, ".dts")
        || fb_has_ext(name, ".opus") || fb_has_ext(name, ".oga");
}

/* folders first, then files; case-insensitive within each group. */
static int fb_cmp(const void *a, const void *b){
    const fb_entry_t *x = a, *y = b;
    if(x->is_dir != y->is_dir) return y->is_dir - x->is_dir;   /* dir(1) sorts before file(0) */
    return strcasecmp(x->name, y->name);
}

static void fb_fill_stop(void){ row_pool_clear(&g_rows); }

/* The row that places the list when g_dir is shown: by name, by index if that name is gone. off = list top minus the
 * row's top, px. No name: the top of the list. */
typedef struct {
    char name[FB_NAMELEN];
    int  index, off;
} fb_mark_t;
typedef struct {
    char      path[FB_MAXPATH];
    fb_mark_t mark;
} fb_place_t;
static fb_mark_t g_fb_mark;
static int  g_fb_rows_y;              /* top of row 0 (below Play All) */
static int  g_fb_home_y;              /* where the last rebuild left the list: elsewhere, the user moved it */
static int  g_fb_mark_y;              /* the scroll offset g_fb_mark stands for */
static int  g_fb_climb;               /* g_dir may be gone: list its nearest existing parent instead */
static fb_place_t g_fb_want;          /* path set: g_dir only stands in for this place (no card, or the folder is missing).
                                       * It is stored and tried again; the user moving on from the stand-in drops it */
static int  g_fb_loaded;              /* the stored place was read (first open) */
static fb_place_t g_fb_saved = {.path = FB_ROOT};   /* what the file holds or is about to; [g_fb_mu] */
static int  g_fb_save_due;                          /* [g_fb_mu] */

static void fb_parent(char *dir){
    char *slash = strrchr(dir, '/');
    if(slash && (size_t)(slash - dir) >= strlen(FB_ROOT)) *slash = 0;
    else strcpy(dir, FB_ROOT);
}

/* Inside the card root, with no empty, "." or ".." component. */
static int fb_path_ok(const char *p){
    if(strlen(p) >= FB_MAXPATH || strncmp(p, FB_ROOT, strlen(FB_ROOT))) return 0;
    for(p += strlen(FB_ROOT); *p; ){
        if(*p++ != '/') return 0;
        size_t n = strcspn(p, "/");
        if(!n || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return 0;
        p += n;
    }
    return 1;
}

/* File: magic, index, off, path and name, each ended by a NUL. 0 = absent or not usable: the root is shown. */
static int fb_place_read(fb_place_t *out){
    char buf[64 + FB_MAXPATH + FB_NAMELEN], tail;
    FILE *f = fopen(FB_PLACE_PATH, "r");
    if(!f) return 0;
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if(!n || n == sizeof buf || buf[n - 1]) return 0;
    const char *path = buf + strlen(buf) + 1;
    if(path >= buf + n) return 0;
    const char *name = path + strlen(path) + 1;
    if(name >= buf + n || name + strlen(name) + 1 != buf + n) return 0;
    fb_place_t p = {0};
    if(sscanf(buf, FB_PLACE_MAGIC " %d %d%c", &p.mark.index, &p.mark.off, &tail) != 2 || !fb_path_ok(path) ||
       strlen(name) >= sizeof p.mark.name || p.mark.index < 0 || p.mark.index >= FB_MAX_ENTRIES ||
       p.mark.off < -FB_LIST_H || p.mark.off > FB_LIST_H) return 0;
    strcpy(p.path, path);
    strcpy(p.mark.name, name);
    *out = p;
    return 1;
}

/* Worker thread. Temp + fsync + rename + directory fsync: a power cut leaves the old place or the new one. */
static int fb_place_write(const fb_place_t *p){
    const char *tmp = FB_PLACE_PATH ".tmp";
    FILE *f = fopen(tmp, "w");
    if(!f) return 0;
    int ok = fprintf(f, FB_PLACE_MAGIC " %d %d%c%s%c%s%c", p->mark.index, p->mark.off, 0, p->path, 0, p->mark.name, 0) > 0;
    if(ok) ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    if(fclose(f) != 0) ok = 0;
    if(!ok || rename(tmp, FB_PLACE_PATH) != 0){ unlink(tmp); return 0; }
    int d = open(FB_PLACE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if(d >= 0){ fsync(d); close(d); }
    return 1;
}

/* Single worker, latest request wins; the UI timer owns all widgets. */
typedef struct {
    fb_entry_t *ent;
    int nent, cap, opened, cancelled, mixed, playable;
    int failed;          /* the card gave an error: not opened, or only read in part */
    uint64_t media;      /* sd_io_media_generation of the card it was read from */
    int up;              /* levels above the requested folder that this lists */
    unsigned gen;
} fb_result_t;
static pthread_mutex_t g_fb_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_fb_gen;
static int g_fb_running, g_fb_requested, g_fb_ready, g_fb_waiting;
static int g_fb_req_climb;            /* g_fb_climb of the request; [g_fb_mu] */
static int g_fb_error_shown;
#define FB_TRIES 5                    /* scans refused or cut off in a row before the message, or the part read, shows */
static int g_fb_tries;
static char g_fb_path[FB_MAXPATH];
static fb_result_t g_fb_res;
static lv_timer_t *g_fb_poll;
/* Main-thread snapshot of the listing currently on screen. */
static int g_fb_stock, g_fb_slots, g_fb_browsing, g_fb_offset, g_fb_total;
static int g_fb_order[FB_MAX_ENTRIES];
static int g_fb_order_count;
static int g_fb_playable, g_fb_can_browse, g_fb_retry;
static int g_fb_partial;               /* the player's listing is complete but lacks files shown here (Opus): asking again gives the same */
static struct {
    char name[FB_NAMELEN];
    unsigned transport;
} g_fb_pending;

static fb_entry_t *fb_display_entry(int row)
{
    return &g_ent[g_fb_stock ? g_fb_order[row] : row];
}
static unsigned g_fb_peer, g_fb_browse_at, g_fb_page_at;
static uint64_t g_fb_sd_gen, g_fb_library_epoch;

static int fb_current(unsigned gen){
    pthread_mutex_lock(&g_fb_mu);
    int ok = gen == g_fb_gen && g_fb_requested;
    pthread_mutex_unlock(&g_fb_mu);
    return ok && sd_io_allowed();
}

static int fb_find(const fb_entry_t *ent, int nent, const fb_entry_t *key){
    int lo = 0, hi = nent;
    while(lo < hi){
        int mid = lo + (hi - lo) / 2;
        if(fb_cmp(&ent[mid], key) < 0) lo = mid + 1;
        else hi = mid;
    }
    for(int i = lo; i < nent && !fb_cmp(&ent[i], key); ++i)
        if(!strcmp(ent[i].name, key->name)) return i;
    return -1;
}

/* Remember what is at the top of the shown list. Without rows the mark still says where they go. */
static void fb_mark_here(void){
    if(!g_rows.capacity) return;
    int y = lv_obj_get_scroll_y(g_list);
    if(y < 0) y = 0;
    if(y == g_fb_mark_y) return;          /* not moved: the mark stays, also one this list is too short to reach */
    g_fb_mark_y = y;
    g_fb_want.path[0] = 0;
    memset(&g_fb_mark, 0, sizeof g_fb_mark);
    if(y <= 0) return;
    int i = (y - g_fb_rows_y) / FB_ROW_PITCH;
    if(i < 0) i = 0;
    if(i >= g_nent) i = g_nent - 1;
    memcpy(g_fb_mark.name, fb_display_entry(i)->name, sizeof g_fb_mark.name);
    g_fb_mark.index = i;
    g_fb_mark.off = y - g_fb_rows_y - i * FB_ROW_PITCH;
}
/* The scroll offset that puts the mark back in the order shown now. */
static int fb_mark_y(void){
    if(!g_fb_mark.name[0]) return 0;
    fb_entry_t key = {.is_dir = 1};
    memcpy(key.name, g_fb_mark.name, sizeof key.name);
    int i = fb_find(g_ent, g_nent, &key);
    if(i < 0){ key.is_dir = 0; i = fb_find(g_ent, g_nent, &key); }
    if(i >= 0 && g_fb_stock){
        int row = 0;
        while(row < g_nent && g_fb_order[row] != i) row++;
        i = row;
    }
    if(i < 0) i = g_fb_mark.index;
    if(i >= g_nent) i = g_nent - 1;
    int y = g_fb_rows_y + i * FB_ROW_PITCH + g_fb_mark.off;
    return y > 0 ? y : 0;
}

static void fb_backing_match(void *ctx, const char *name, const mdb_cue_backing_t *backing){
    fb_result_t *res = ctx;
    fb_entry_t key = {0};
    if(strlen(name) >= sizeof key.name) return;
    memcpy(key.name, name, strlen(name) + 1);
    int i = fb_find(res->ent, res->nent, &key);
    if(i < 0 || res->ent[i].kind != FB_K_AUDIO || res->ent[i].backing.id) return;
    res->ent[i].backing = *backing;
    res->mixed = 1;
}

static int fb_indexed_cue(const char *path){
    return mdb_subtrack_count(path, 0) > 0;
}

/* Two passes and the original comparator preserve admission and ordering. */
static void fb_scan_leased(const char *dir, fb_result_t *res){
    DIR *d = opendir(dir);
    if(!d){
        res->failed = errno != ENOENT && errno != ENOTDIR;   /* only these say that the folder is gone */
        return;
    }
    struct dirent *e;
    /* Two passes so a user's folders are NEVER dropped by the entry cap in a huge directory:
     * pass 0 admits every subdirectory, pass 1 fills the remaining budget with audio files.
     * A flat Music/ with thousands of files (the user's has 3277) otherwise pushed folders past
     * FB_MAX_ENTRIES in readdir order and hid them entirely, because the folders-first ordering
     * only happens in the post-scan sort. We classify from the dirent d_type when the FS provides
     * it (exfat does) and fall back to lstat only on DT_UNKNOWN, so the extra pass adds no stat()
     * cost on the normal path. */
    for(int pass = 0; pass < 2; pass++){
        e = NULL;
        for(errno = 0; fb_current(res->gen) && (e = readdir(d)); errno = 0){
            const char *nm = e->d_name;
            if(nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;  /* skip . and .. */
            if(res->nent >= FB_MAX_ENTRIES) break;
            if(res->nent >= res->cap){                          /* grow the entry array as needed */
                int nc = res->cap ? res->cap * 2 : 128;
                if(nc > FB_MAX_ENTRIES) nc = FB_MAX_ENTRIES;
                fb_entry_t *ne = realloc(res->ent, (size_t)nc * sizeof *res->ent);
                if(!ne) break;                                /* OOM: keep what we have, never crash */
                res->ent = ne; res->cap = nc;
            }

            int is_dir;
            if(e->d_type == DT_DIR)      is_dir = 1;
            else if(e->d_type == DT_REG) is_dir = 0;
            else {                                            /* DT_UNKNOWN/other: stat to classify */
                char path[FB_MAXPATH];
                int pn = snprintf(path, sizeof path, "%s/%s", dir, nm);
                if(pn <= 0 || pn >= (int)sizeof path) continue;   /* path too long - skip */
                struct stat st;
                if(lstat(path, &st) != 0) continue;           /* orphaned / unreadable - skip (never fatal) */
                if(S_ISDIR(st.st_mode)) is_dir = 1;
                else if(S_ISREG(st.st_mode)) is_dir = 0;
                else continue;                                /* not a folder or a regular file */
            }
            if(is_dir != (pass == 0)) continue;               /* pass 0 = dirs only, pass 1 = files only */
            if(!is_dir && (fb_has_ext(nm, ".m4b") || fb_has_ext(nm, ".cue") ||
                           fb_has_ext(nm, ".iso") || fb_has_ext(nm, ".m3u") ||
                           fb_has_ext(nm, ".m3u8"))) res->mixed = 1;
            int kind = FB_K_AUDIO;
            if(!is_dir && !fb_is_audio(nm)){                  /* files: audio we can play, indexed .iso images, .cue sheets */
                if(fb_has_ext(nm, ".cue")) kind = FB_K_CUE;
                else if(fb_has_ext(nm, ".iso")){
                    char ip[FB_MAXPATH];
                    int pn = snprintf(ip, sizeof ip, "%s/%s", dir, nm);
                    if(pn <= 0 || pn >= (int)sizeof ip) continue;
                    int count=mdb_subtrack_count(ip,1);
                    if(count<0){ res->cancelled=1; closedir(d); return; }
                    if(!count) continue;
                    kind = FB_K_ISO;
                } else continue;
            }

            fb_entry_t *slot = &res->ent[res->nent];
            snprintf(slot->name, sizeof slot->name, "%s", nm);
            slot->is_dir = is_dir;
            slot->kind = kind;
            slot->stock_id = 0;
            slot->backing = (mdb_cue_backing_t){0};
            res->nent++;
            if (!is_dir && kind != FB_K_CUE) res->playable = 1;
        }
        if(!e && errno) res->failed = 1;
        if(pass == 0) rewinddir(d);
    }
    closedir(d);
    res->opened = 1;
    if(!fb_current(res->gen)){ res->cancelled = 1; return; }
    if(res->nent > 1) qsort(res->ent, res->nent, sizeof res->ent[0], fb_cmp);
    /* A sheet by itself is playable only if it resolves to indexed tracks. */
    if (!res->playable && fw_folder_play_all_supported()) {
        for (int i = 0; !res->playable && i < res->nent && fb_current(res->gen); ++i) {
            if (res->ent[i].kind != FB_K_CUE) continue;
            char sheet[FB_MAXPATH], backing[1][FB_MAXPATH];
            int n = snprintf(sheet, sizeof sheet, "%s/%s", dir, res->ent[i].name);
            if (n > 0 && n < (int)sizeof sheet)
                res->playable = scan_cue_files(sheet, backing, 1, fb_indexed_cue) > 0;
        }
    }
    if (res->nent && !res->ent[res->nent - 1].is_dir &&
        !mdb_folder_cue_backings(dir, fb_backing_match, res)) {
        res->mixed = 1;
        for (int i = 0; i < res->nent; ++i) {
            fb_entry_t *e = &res->ent[i];
            if (!e->is_dir && e->kind == FB_K_AUDIO && e->backing.id == 0)
                e->backing.id = -1;  /* discovery incomplete for this row */
        }
    }
}

static void *fb_worker(void *arg){
    (void)arg;
    for(;;){
        char dir[FB_MAXPATH];
        fb_result_t res = {0};
        pthread_mutex_lock(&g_fb_mu);
        if(!g_fb_requested || g_fb_ready){           /* no scan to do: store the place, then end */
            if(!g_fb_save_due){
                g_fb_running = 0;
                pthread_mutex_unlock(&g_fb_mu);
                return NULL;
            }
            fb_place_t place = g_fb_saved;
            g_fb_save_due = 0;
            pthread_mutex_unlock(&g_fb_mu);
            if(!fb_place_write(&place)){
                pthread_mutex_lock(&g_fb_mu);
                if(!g_fb_save_due) g_fb_saved.path[0] = 0;   /* unknown: the next visit writes again */
                pthread_mutex_unlock(&g_fb_mu);
            }
            continue;
        }
        res.gen = g_fb_gen;
        int climb = g_fb_req_climb;
        snprintf(dir, sizeof dir, "%s", g_fb_path);
        pthread_mutex_unlock(&g_fb_mu);
        if(sd_io_begin()){
            sd_io_check_media();
            res.media = sd_io_media_generation();
            fb_scan_leased(dir, &res);
            while(climb && !res.opened && !res.cancelled && !res.failed && strcmp(dir, FB_ROOT) && fb_current(res.gen)){
                fb_parent(dir);
                res.up++;
                fb_scan_leased(dir, &res);
            }
            /* With the card gone every folder looks missing or empty: believe that only if it is still there. */
            if(sd_io_begin()) sd_io_end();
            else res.cancelled = 1;
            if(!res.opened && !strcmp(dir, FB_ROOT)) res.cancelled = 1;
            sd_io_end();
        } else res.cancelled = 1;
        pthread_mutex_lock(&g_fb_mu);
        if(res.gen == g_fb_gen && g_fb_requested){
            g_fb_res = res;
            g_fb_ready = 1;
            pthread_mutex_unlock(&g_fb_mu);
            continue;
        }
        pthread_mutex_unlock(&g_fb_mu);
        free(res.ent);
    }
}

static const char *fb_basename(const char *p);
static void fb_rebuild(void);
static void fb_scan(void);
enum { FB_SCAN_NEW, FB_SCAN_REFRESH, FB_SCAN_RETRY };
static void fb_start_scan(int mode);
static void fb_send_play(const fb_entry_t *entry, int retry);

typedef struct {
    uint64_t media, library;
} fb_play_context_t;

static int fb_play_context_current(void *opaque){
    const fb_play_context_t *ctx = opaque;
    sd_io_check_media();
    return sd_io_generation() == ctx->media && !scanner_active() &&
           ipc_library_epoch() == ctx->library;
}

void folderbrowser_cancel_pending(void){
    g_fb_pending.name[0] = 0;
}

/* g_dir is about to stand in for the place it names now. */
static void fb_keep(void){
    strcpy(g_fb_want.path, g_dir);
    g_fb_want.mark = g_fb_mark;
}
/* No card to list a remembered folder from: show the root, as an empty slot always does, and keep the folder. */
static void fb_park(void){
    if(!strcmp(g_dir, FB_ROOT)) return;
    fb_keep();
    strcpy(g_dir, FB_ROOT);
}
static void fb_unpark(void){
    if(!g_fb_want.path[0]) return;
    strcpy(g_dir, g_fb_want.path);
    g_fb_mark = g_fb_want.mark;
    g_fb_want.path[0] = 0;
    g_fb_climb = 1;
}

static int fb_stock_context(void){
    return sd_io_generation() == g_fb_sd_gen && ipc_library_epoch() == g_fb_library_epoch &&
           ipc_generation() == g_fb_peer && !scanner_active();
}
static int fb_stock_begin(void){
    if(!fw_folder_list_supported()) return 0;
    if(playback_source() != PB_SRC_LOCAL || !ui_local_playback_allowed()) return 0;
    g_fb_offset = -1;
    g_fb_total = 0;
    g_fb_browse_at = g_fb_page_at = lv_tick_get();
    g_fb_order_count = 0;
    while (g_fb_order_count < g_nent && g_ent[g_fb_order_count].is_dir) {
        g_fb_order[g_fb_order_count] = g_fb_order_count;
        ++g_fb_order_count;
    }
    ipc_folder_always_replies(fw_folder_list_always_replies());
    g_fb_peer = ipc_generation();
    if (fb_stock_context() && !ipc_folder_prefix_pending() &&
        ipc_folder_request(g_dir, 0, g_fb_peer)) g_fb_offset = 0;
    return 1;
}

static int fb_stock_add(const ipc_folder_entry *entry){
    if(entry->special) return 0;    /* a hidden/expanded row would still be reachable by Next */
    fb_entry_t key = {.is_dir = entry->is_dir};
    memcpy(key.name, entry->name, sizeof key.name);
    int i = fb_find(g_ent, g_nent, &key);
    if(i < 0) return 0;
    fb_entry_t *local = &g_ent[i];
    if(local->stock_id || (!local->is_dir && local->kind != FB_K_AUDIO)) return 0;
    if (!local->is_dir) {
        if (g_fb_order_count >= g_nent)
            return 0;
        g_fb_order[g_fb_order_count++] = i;
    }
    local->stock_id = entry->id;
    return 1;
}
static void fb_finish(lv_timer_t *t)
{
    g_fb_browsing = 0;
    if (!g_fb_slots)
        ipc_folder_cancel();
    lv_timer_del(t);
    g_fb_poll = NULL;
    if (!g_fb_pending.name[0]) return;
    fb_entry_t key = {0};
    memcpy(key.name, g_fb_pending.name, sizeof key.name);
    folderbrowser_cancel_pending();
    if (g_fb_pending.transport != ipc_transport_seq() ||
        screen_current() != SCR_FOLDER || playback_source() != PB_SRC_LOCAL)
        return;
    int i = fb_find(g_ent, g_nent, &key);
    if (i >= 0 && g_ent[i].kind == FB_K_AUDIO && !g_ent[i].backing.id)
        fb_send_play(&g_ent[i], 0);
    else ui_toast("Folder queue unavailable - try again");
}
static void fb_stock_poll(lv_timer_t *t){
    ipc_folder_page page;
    if((g_fb_offset >= 0 && !fb_stock_context()) || lv_tick_elaps(g_fb_page_at) >= FB_STOCK_PAGE_MS ||
       lv_tick_elaps(g_fb_browse_at) >= FB_STOCK_TOTAL_MS){
        fb_finish(t);
        return;
    }
    if (g_fb_offset < 0) {
        if (ipc_folder_prefix_pending())
            return;
        if (playback_source() != PB_SRC_LOCAL || !ui_local_playback_allowed()) {
            fb_finish(t);
            return;
        }
        g_fb_peer = ipc_generation();
        if (fb_stock_context() && ipc_folder_request(g_dir, 0, g_fb_peer)) {
            g_fb_offset = 0;
            g_fb_page_at = lv_tick_get();
        }
        return;
    }
    int result = ipc_folder_take(&page);
    if(!result) return;
    if(result < 0 || (g_fb_total && page.total != g_fb_total)){
        fb_finish(t);
        return;
    }
    g_fb_total = page.total;
    for(int i = 0; i < page.count; i++){
        if(!fb_stock_add(&page.entry[i])){
            fb_finish(t);
            return;
        }
    }
    g_fb_offset += page.count;
    if(g_fb_offset < g_fb_total){
        g_fb_page_at = lv_tick_get();
        if(!ipc_folder_request(g_dir, g_fb_offset, g_fb_peer)) fb_finish(t);
        return;
    }
    for(int i = 0; i < g_nent; i++){
        if (!g_ent[i].stock_id) {
            g_fb_partial = 1;
            fb_finish(t);
            return;
        }
    }
    g_fb_slots = g_fb_order_count == g_nent;
    if (!g_fb_slots || touch_scroll_target() == g_list ||
        lv_obj_is_scrolling(g_list) ||
        lv_obj_get_scroll_y(g_list) != g_fb_home_y ||
        (g_play_all_row && lv_obj_has_state(g_play_all_row, LV_STATE_PRESSED))) {
        fb_finish(t);
        return;
    }
    for (int i = 0; i < g_rows.capacity; ++i) {
        if (g_rows.slots[i].pinned || g_rows.slots[i].releasing) {
            fb_finish(t);
            return;
        }
    }
    g_fb_stock = 1;
    fb_rebuild();
    fb_finish(t);
}

/* The listing failed: try it again from the poll. */
static void fb_retry_scan(lv_timer_t *t){
    g_opened = 0;
    g_fb_waiting = 1;
    if(g_fb_tries < FB_TRIES) g_fb_tries++;
    g_fb_error_shown = !g_fb_climb || g_fb_tries == FB_TRIES;   /* a remembered folder: silent at first */
    if(g_fb_error_shown) fb_rebuild();
    if(g_fb_tries == FB_TRIES && g_fb_pending.name[0]){   /* a song must not start long after its tap */
        ui_toast("Folder queue unavailable - try again");
        folderbrowser_cancel_pending();
    }
    lv_timer_set_period(t, g_fb_tries < FB_TRIES ? 200 : 2000);
}

/* The retry stops while the panel is dark and runs once on the wake. A listing under way goes on: a tap may wait for it. */
void folderbrowser_poll_sync(int lit){
    if(!g_fb_poll) return;
    if(!lit && g_fb_waiting) lv_timer_pause(g_fb_poll);
    else if(lv_timer_get_paused(g_fb_poll)){ lv_timer_ready(g_fb_poll); lv_timer_resume(g_fb_poll); }
}

static void fb_poll_cb(lv_timer_t *t){
    /* Admission alone misses a pulled card, so a visible poll also asks for a lease: a result
     * is only taken while the medium stayed local, and a card that returns needs a fresh scan. */
    int visible = screen_current() == SCR_FOLDER;
    int admitted = visible && sd_io_begin();
    if(admitted) sd_io_end();
    if(!admitted){
        if(g_fb_browsing) ipc_folder_cancel();
        g_fb_browsing = g_fb_stock = g_fb_slots = 0;
        folderbrowser_cancel_pending();
        fb_mark_here();
        pthread_mutex_lock(&g_fb_mu);
        if(g_fb_requested){ g_fb_gen++; g_fb_requested = 0; }
        free(g_fb_res.ent); memset(&g_fb_res, 0, sizeof g_fb_res); g_fb_ready = 0;
        pthread_mutex_unlock(&g_fb_mu);
        touch_scroll_model_reset(g_list);
        fb_fill_stop();
        /* hidden: just drop the scan; visible: show the error once */
        if(visible && !g_fb_error_shown){
            fb_fill_stop();
            free(g_ent); g_ent = NULL; g_nent = 0; g_opened = 0;
            if(g_fb_climb) fb_park();
            fb_rebuild(); g_fb_error_shown = 1;
        }
        g_fb_waiting = 1; g_fb_tries = 0;
        lv_timer_set_period(t, 200);
        return;
    }
    if(g_fb_waiting){ fb_unpark(); fb_start_scan(g_fb_tries ? FB_SCAN_RETRY : FB_SCAN_NEW); return; }
    if(g_fb_browsing){ fb_stock_poll(t); return; }
    fb_result_t res = {0}; int ready = 0;
    pthread_mutex_lock(&g_fb_mu);
    if(g_fb_ready && g_fb_res.gen == g_fb_gen){
        res = g_fb_res; memset(&g_fb_res, 0, sizeof g_fb_res);
        ready = 1; g_fb_ready = 0; g_fb_requested = 0;
    }
    pthread_mutex_unlock(&g_fb_mu);
    if(!ready) return;
    if(!res.cancelled){
        sd_io_check_media();
        if(res.media != sd_io_media_generation() || g_fb_sd_gen != sd_io_generation()){       /* another card since it was read */
            free(res.ent);
            if(g_fb_pending.name[0]) ui_toast("Folder queue unavailable - try again");
            folderbrowser_cancel_pending();
            fb_mark_here();
            free(g_ent);
            g_ent = NULL;
            g_nent = 0;
            g_fb_playable = 0;
            fb_retry_scan(t);
            lv_timer_reset(t);
            return;
        }
    }
    /* A folder the card can never read to its end shows the part that was read. */
    if(res.failed && (!res.opened || g_fb_tries < FB_TRIES)) res.cancelled = 1;
    if (res.cancelled && g_ent) {
        free(res.ent);
        fb_finish(t);
        return;
    }
    if(res.cancelled){
        free(res.ent);
        fb_retry_scan(t);
        return;
    }
    if(res.up){
        fb_keep();
        for(int i = 0; i < res.up; i++) fb_parent(g_dir);
        memset(&g_fb_mark, 0, sizeof g_fb_mark);
    }
    g_fb_climb = 0;
    int same_rows = g_ent && res.opened && g_nent == res.nent && g_fb_playable == res.playable;
    for (int i = 0; same_rows && i < g_nent; ++i) {
        same_rows = g_ent[i].is_dir == res.ent[i].is_dir &&
                    g_ent[i].kind == res.ent[i].kind &&
                    strcmp(g_ent[i].name, res.ent[i].name) == 0;
    }
    if (!same_rows) {
        touch_scroll_model_reset(g_list);
        fb_fill_stop();
    }
    free(g_ent);
    g_ent = res.ent;
    g_nent = res.nent;
    g_opened = res.opened;
    g_fb_playable = res.playable;
    if (!same_rows)
        fb_rebuild();

    g_fb_can_browse = res.opened && !res.mixed && g_nent && g_nent < FB_MAX_ENTRIES &&
                      !g_ent[g_nent - 1].is_dir && ipc_folder_dir_valid(g_dir);
    if (g_fb_can_browse && fb_stock_begin()) {
        g_fb_browsing = 1;
        return;
    }
    fb_finish(t);
}

static void fb_start_scan(int mode){
    int refresh = mode == FB_SCAN_REFRESH;
    sd_io_check_media();    /* a new card must not first show up in the worker: sd_gen would be out of date at once */
    uint64_t sd_gen = sd_io_generation();
    uint64_t epoch = ipc_library_epoch();
    int keep_rows = refresh && g_ent && !g_fb_stock &&
                    sd_gen == g_fb_sd_gen && epoch == g_fb_library_epoch;
    if(refresh) fb_mark_here();
    if(mode != FB_SCAN_RETRY) g_fb_tries = 0;
    ipc_folder_cancel();
    g_fb_stock = g_fb_browsing = g_fb_slots = 0;
    g_fb_can_browse = g_fb_retry = g_fb_partial = 0;
    if(mode != FB_SCAN_RETRY || sd_gen != g_fb_sd_gen || epoch != g_fb_library_epoch){
        if(mode == FB_SCAN_RETRY && g_fb_pending.name[0])
            ui_toast("Folder queue unavailable - try again");
        folderbrowser_cancel_pending();
    }
    g_fb_sd_gen = sd_gen;
    g_fb_library_epoch = epoch;
    g_fb_peer = ipc_generation();
    if (!keep_rows) {
        touch_scroll_model_reset(g_list);
        fb_fill_stop();
        free(g_ent);
        g_ent = NULL;
        g_nent = 0;
        g_fb_playable = 0;
        g_play_all_row = NULL;
        if (g_list && mode != FB_SCAN_RETRY) lv_obj_clean(g_list);   /* a message stays up while it is tried again */
    }
    if(g_title) theme_title_text(g_title, strcmp(g_dir, FB_ROOT) == 0 ? tr("Files") : fb_basename(g_dir));
    pthread_mutex_lock(&g_fb_mu);
    g_fb_gen++;
    free(g_fb_res.ent); memset(&g_fb_res, 0, sizeof g_fb_res); g_fb_ready = 0;
    snprintf(g_fb_path, sizeof g_fb_path, "%s", g_dir);
    g_fb_req_climb = g_fb_climb;
    g_fb_requested = 1;
    int start = !g_fb_running;
    if(start) g_fb_running = 1;
    pthread_mutex_unlock(&g_fb_mu);
    g_fb_waiting = 0;
    g_fb_error_shown = 0;
    if(!g_fb_poll) g_fb_poll = lv_timer_create(fb_poll_cb, 16, NULL);
    else lv_timer_set_period(g_fb_poll, 16);
    if(start){
        pthread_t th;
        if(pthread_create(&th, NULL, fb_worker, NULL) == 0) pthread_detach(th);
        else {
            pthread_mutex_lock(&g_fb_mu);
            g_fb_running = 0; g_fb_requested = 0;
            pthread_mutex_unlock(&g_fb_mu);
            if(!keep_rows){
                fb_retry_scan(g_fb_poll);
                return;
            }
            lv_timer_del(g_fb_poll); g_fb_poll = NULL;
        }
    }
}
static void fb_scan(void){
    fb_start_scan(FB_SCAN_NEW);
}
/* List g_dir again and keep the user's position in it. */
static void fb_rescan(void){
    fb_mark_here();
    fb_scan();
}
static const char *fb_basename(const char *p){
    const char *s = strrchr(p, '/');
    return (s && s[1]) ? s + 1 : p;
}

static void fb_empty_label(const char *msg){
    lv_obj_t *l = lv_label_create(g_list);
    lv_label_set_text(l, tr(msg));
    lv_obj_set_style_text_color(l, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_font(l, TF(UI_16), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
}

static void fb_row_cb(lv_event_t *e);
static void fb_play(const fb_entry_t *entry);

static void fb_play_all_cb(lv_event_t *e){
    if (lv_event_get_code(e) == LV_EVENT_CLICKED) fb_play(NULL);
}

static void fb_add_play_all(void){
    g_play_all_row = lv_button_create(g_list);
    lv_obj_remove_style_all(g_play_all_row);
    lv_obj_add_flag(g_play_all_row, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(g_play_all_row, LV_OBJ_FLAG_SCROLLABLE);
    kit_tag_fill(g_play_all_row, KIT_BUTTON, KIT_FILL_NEUTRAL);
    lv_obj_set_pos(g_play_all_row, 11, 0);
    lv_obj_set_size(g_play_all_row, 268, FB_ROW_H);
    lv_obj_set_style_radius(g_play_all_row, 12, 0);
    lv_obj_set_style_bg_opa(g_play_all_row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(g_play_all_row, TC(SURFACE), 0);
    lv_obj_set_style_bg_color(g_play_all_row, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    ui_on(g_play_all_row, fb_play_all_cb, LV_EVENT_CLICKED, NULL, "folderbrowser.play_all", UI_CORE);

    lv_obj_t *label = indic_label_create(g_play_all_row);
    lv_label_set_text(label, tr_sym(LV_SYMBOL_PLAY, "Play All"));
    lv_obj_set_style_text_font(label, TF(UI_14), 0);
    lv_obj_set_style_text_color(label, TC(TEXT_PRIMARY), 0);
    lv_obj_center(label);
}

static void fb_bind(row_slot_t *s, int fresh){
    fb_entry_t *en=fb_display_entry(s->index);
    if(fresh){
        s->row=lv_button_create(g_list);
        lv_obj_clear_flag(s->row,LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_ext_click_area(s->row,2);
        ui_on(s->row,fb_row_cb,LV_EVENT_CLICKED,s,"folderbrowser.fb_row",UI_CORE);
        for(int j=0;j<3;j++) s->label[j]=j==1?indic_label_create(s->row):lv_label_create(s->row);
    }
    row_slot_reset(s);
    lv_obj_t *r=s->row,*ic=s->label[0],*nm=s->label[1],*ch=s->label[2];
    lv_obj_set_size(r,268,FB_ROW_H); lv_obj_set_style_radius(r,8,0);
    lv_obj_set_style_bg_color(r,TC(LIST_PRESSED),LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r,LV_OPA_70,LV_STATE_PRESSED);
    kit_row_layout(r,KIT_ROW_ICON);
    lv_label_set_text(ic,en->is_dir?LV_SYMBOL_DIRECTORY:LV_SYMBOL_AUDIO);
    lv_obj_set_pos(ic,10,14); lv_obj_set_style_text_font(ic,TF(UI_16),0);
    lv_obj_set_style_text_color(ic,en->is_dir?TC(FOLDER_ICON):TC(TEXT_MUTED),0);
    lv_label_set_text(nm,en->name);
    lv_obj_set_pos(nm,40,14); lv_obj_set_width(nm, en->is_dir?194:216); theme_label_one_line(nm);
    lv_obj_set_style_text_font(nm,TF(USER_16),0); lv_obj_set_style_text_color(nm,TC(TEXT_PRIMARY),0);
    lv_label_set_text(ch,en->is_dir?LV_SYMBOL_RIGHT:"");
    kit_tag(ch, en->is_dir ? KIT_ROW_CHEVRON : KIT_ICON);
    lv_obj_set_pos(ch,244,15); lv_obj_set_style_text_font(ch,TF(UI_16),0);
    lv_obj_set_style_text_color(ch,TC(TEXT_DISABLED),0);
    if(!en->is_dir) lv_obj_add_flag(ch,LV_OBJ_FLAG_HIDDEN);
    indic_row_fit(r,nm,NULL);
    theme_list_row(r);
}

static void fb_rebuild(void){
    touch_scroll_model_reset(g_list);
    fb_fill_stop();
    if(g_title){
        int at_root = (strcmp(g_dir, FB_ROOT) == 0);
        theme_title_text(g_title, at_root ? tr("Files") : fb_basename(g_dir));
    }
    if(!g_list) return;
    lv_obj_clean(g_list);
    g_play_all_row = NULL;

    /* opendir failed at scan time -> either no SD or an unreadable dir. */
    if(g_nent == 0){
        if(!g_opened){
            fb_empty_label(strcmp(g_dir, FB_ROOT) == 0 ? "No SD card" : "Can't open folder");
            return;
        }
        fb_empty_label("Empty folder");
        return;
    }

    int header = g_fb_playable && fw_folder_play_all_supported();
    if (header) fb_add_play_all();
    g_fb_rows_y = header * FB_ROW_PITCH;
    lv_obj_scroll_to_y(g_list,0,LV_ANIM_OFF);
    if(!row_pool_start(&g_rows,g_list,g_nent,FB_ROW_H,FB_ROW_GAP,
                       g_fb_rows_y,11,header,0,1,fb_bind))
        ui_toast("Out of memory");
    int y = fb_mark_y();
    if(y) lv_obj_scroll_to_y(g_list,y,LV_ANIM_OFF);   /* bounded by the list's end */
    g_fb_home_y = g_fb_mark_y = lv_obj_get_scroll_y(g_list);
}

static void fb_descend(const char *name){
    char next[FB_MAXPATH];
    int n = snprintf(next, sizeof next, "%s/%s", g_dir, name);
    if(n <= 0 || n >= (int)sizeof next){ ui_toast("Path too long"); return; }
    snprintf(g_dir, sizeof g_dir, "%s", next);
    g_fb_want.path[0] = 0;
    memset(&g_fb_mark, 0, sizeof g_fb_mark);
    g_fb_climb = 0;
    fb_scan();
}

int folderbrowser_at_root(void){ return strcmp(g_dir, FB_ROOT) == 0; }

/* Go up one level, to the folder just left (mid-list): 1. At the SD root nothing changes: 0, and the caller leaves the
 * screen. We only ever descend from FB_ROOT, so the parent is always a valid ancestor >= FB_ROOT. */
int folderbrowser_back(void){
    if(folderbrowser_at_root()) return 0;
    g_fb_want.path[0] = 0;
    g_fb_mark = (fb_mark_t){.off = -(FB_LIST_H - FB_ROW_H) / 2};
    snprintf(g_fb_mark.name, sizeof g_fb_mark.name, "%s", fb_basename(g_dir));
    fb_parent(g_dir);
    g_fb_climb = 1;
    fb_scan();
    return 1;
}

static int fb_slots_current(void){
    return g_fb_slots && playback_source() == PB_SRC_LOCAL &&
           fb_stock_context() && ipc_folder_current(g_fb_peer);
}

static void fb_wait_play(const fb_entry_t *entry, int refresh){
    char name[FB_NAMELEN];
    memcpy(name, entry->name, sizeof name);
    if (refresh) fb_rescan();
    if (!g_fb_poll) {
        if (fw_folder_play_all_held()) ui_toast("Folder Play All is not available on this firmware");   /* held: no retry is armed, so promise none */
        else ui_toast("Folder queue unavailable - try again");
        return;
    }
    memcpy(g_fb_pending.name, name, sizeof name);
    g_fb_pending.transport = ipc_transport_seq();
    ui_toast("Starting...");
}

static void fb_song_match(void *ctx, const char *name, int id){
    int *ids = ctx;
    fb_entry_t key = {0};
    if(strlen(name) >= sizeof key.name) return;
    strcpy(key.name, name);
    int i = fb_find(g_ent, g_nent, &key);
    if(i >= 0 && g_ent[i].kind == FB_K_AUDIO) ids[i] = id;
}
/* The library's songs among the rows shown, in the order shown. A file with CUE tracks is not one of them: the player
 * would put it after the plain files. 1 = built (caller frees). */
static int fb_folder_plan(mdb_plan_t *plan){
    int *ids = calloc((size_t)g_nent, sizeof *ids);
    *plan = (mdb_plan_t){.list_type = 5, .ids = malloc((size_t)g_nent * sizeof *ids)};
    if(ids && plan->ids && mdb_folder_songs(g_dir, fb_song_match, ids))
        for(int row = 0; row < g_nent; row++){
            int id = ids[fb_display_entry(row) - g_ent];
            if(id > 0) plan->ids[plan->count++] = id;
        }
    free(ids);
    if(!plan->count) mdb_plan_free(plan);
    return plan->count > 0;
}

static void fb_play_entry(const fb_entry_t *entry, int retry){
    char full[FB_MAXPATH];
    int n = snprintf(full, sizeof full, "%s/%s", g_dir, entry->name);
    if(n <= 0 || n >= (int)sizeof full){ ui_toast("Folder queue unavailable - try again"); return; }

    if(entry->backing.id < 0){
        int id = mdb_song_id_by_path(full);
        if(id <= 0){
            if(id == 0 && !g_fb_poll) fb_start_scan(FB_SCAN_REFRESH);
            ui_toast("Library busy - try again");
            return;
        }
    }

    if(!entry->backing.id && entry->stock_id && fb_slots_current()){
        int subtracks = mdb_subtrack_count(full, 0);
        if(subtracks < 0 || !ipc_files_play_current()){
            ui_toast("Library busy - try again");
            return;
        }
        if(subtracks == 0 && fb_stock_context()){
            int started = ui_play_folder_track(g_dir, entry->stock_id);
            if(started != IPC_FOLDER_STALE){
                if(started > 0) screen_show(SCR_NOWPLAYING);
                return;
            }
            if(retry){
                fb_wait_play(entry, 1);
                return;
            }
        }
    }

    g_fb_retry = g_fb_can_browse && !g_fb_partial && fw_folder_list_supported();
    int started;
    mdb_plan_t folder;
    if(entry->backing.id > 0) started = ui_play_backing_track(full, &entry->backing, g_fb_library_epoch);
    else if(playback_source() == PB_SRC_LOCAL && fb_folder_plan(&folder)){
        started = ui_play_folder_song(full, &folder);
        mdb_plan_free(&folder);
    } else started = ui_play_song_by_path(full);
    if(started){
        screen_show(SCR_NOWPLAYING);
        if(started == 1 && playback_source() == PB_SRC_LOCAL && entry->backing.id <= 0){
            if(fw_folder_play_all_held()) ui_toast("Folder Play All is not available on this firmware");   /* held: no retry is armed, so promise none */
            else ui_toast("Folder queue unavailable - try again");
        }
    }
}

/* The player's own folder queue would leave out songs shown here (Opus): the row our folder queue starts at instead.
 * NULL = use the player's: our queue cannot be built, or a CUE sheet or disc image is shown (it has no tracks from those). */
static const fb_entry_t *fb_own_first(void){
    mdb_plan_t folder;
    int opus = 0;   /* tapped before the player's listing is complete: the names tell */
    if(playback_source() != PB_SRC_LOCAL) return NULL;
    for(int i = 0; i < g_nent; i++){
        if(!g_ent[i].is_dir && (g_ent[i].kind != FB_K_AUDIO || g_ent[i].backing.id)) return NULL;
        if(!g_ent[i].is_dir && (fb_has_ext(g_ent[i].name, ".opus") || fb_has_ext(g_ent[i].name, ".oga"))) opus = 1;
    }
    if(!g_fb_partial && (g_fb_slots || !opus || g_nent >= FB_MAX_ENTRIES)) return NULL;   /* a cut list is never played as the whole folder */
    if(!fb_folder_plan(&folder)) return NULL;
    const fb_entry_t *first = NULL;
    for(int row = 0; row < g_nent && !first; row++){
        const fb_entry_t *e = fb_display_entry(row);
        char full[FB_MAXPATH];
        int n = snprintf(full, sizeof full, "%s/%s", g_dir, e->name);
        if(!e->is_dir && n > 0 && n < (int)sizeof full && mdb_song_id_by_path(full) == folder.ids[0]) first = e;
    }
    mdb_plan_free(&folder);
    return first;
}
static void fb_play_all(void){
    const fb_entry_t *first = fb_own_first();
    if(first){ fb_play_entry(first, 0); return; }
    if (ui_play_folder_all(g_dir)) screen_show(SCR_NOWPLAYING);
}

/* Play the CUE/ISO tracks of `paths` (their SONG rows, TRACK order) through the exact queue the album drill uses. */
static void fb_play_tracks(const char *const *paths, int n){
    mdb_plan_t plan;
    if(!mdb_ui_read_begin()){ ui_toast("Library busy - try again"); return; }
    int found=mdb_subtrack_plan(paths,n,&plan);
    mdb_ui_read_end();
    if(found<=0){ ui_toast(found<0 ? "Library busy - try again" : "Not in library"); return; }
    if(!ipc_files_play_current()){
        mdb_plan_free(&plan);
        ui_toast("Library busy - try again");
        return;
    }
    int ok = ui_play_plan(&plan, plan.ids[0]);
    mdb_plan_free(&plan);
    if(ok) screen_show(SCR_NOWPLAYING);
}
/* A .cue sheet: the scanner's own bounded FILE resolver (256 KiB, 64 files, path normalisation, no ".."/absolute) names the
 * library files whose CUE rows are the sheet's tracks. */
#define FB_CUE_FILES 64
static char g_cue_paths[FB_CUE_FILES][FB_MAXPATH];
static int g_cue_failed;
static int fb_cue_seen(const char *path){
    int n=mdb_subtrack_count(path,0);
    if(n<0) g_cue_failed=1;
    return n>0;
}
static void fb_play_sheet(const char *name){
    char full[FB_MAXPATH];
    int n = snprintf(full, sizeof full, "%s/%s", g_dir, name);
    if(n <= 0 || n >= (int)sizeof full){ ui_toast("Path too long"); return; }
    int np = 0;
    g_cue_failed=0;
    if(sd_io_begin()){ np = scan_cue_files(full, g_cue_paths, FB_CUE_FILES, fb_cue_seen); sd_io_end(); }
    if(g_cue_failed){ ui_toast("Library busy - try again"); return; }
    const char *paths[FB_CUE_FILES];
    for(int i = 0; i < np; i++) paths[i] = g_cue_paths[i];
    fb_play_tracks(paths, np);   /* np == 0: "Not in library" */
}
static void fb_play_iso(const char *name){
    char full[FB_MAXPATH];
    int n = snprintf(full, sizeof full, "%s/%s", g_dir, name);
    if(n <= 0 || n >= (int)sizeof full){ ui_toast("Path too long"); return; }
    const char *paths[1] = { full };
    fb_play_tracks(paths, 1);
}

static void fb_send_play(const fb_entry_t *entry, int retry){
    fb_play_context_t ctx = {g_fb_sd_gen, retry ? ipc_library_epoch() : g_fb_library_epoch};
    if(!sd_io_begin()){
        ui_toast("Library busy - try again");
        return;
    }
    if(!fb_play_context_current(&ctx)){
        if(!retry) g_fb_retry = g_fb_can_browse;
        sd_io_end();
        if(sd_io_generation() != ctx.media) fb_rescan();
        ui_toast("Library busy - try again");
        return;
    }

    ipc_set_files_play_check(fb_play_context_current, &ctx);
    if(!entry) fb_play_all();
    else if(entry->kind == FB_K_ISO) fb_play_iso(entry->name);
    else if(entry->kind == FB_K_CUE) fb_play_sheet(entry->name);
    else fb_play_entry(entry, retry);
    ipc_set_files_play_check(NULL, NULL);
    sd_io_end();
}

static void fb_play(const fb_entry_t *entry){
    folderbrowser_cancel_pending();
    int needs_slots = entry && entry->kind == FB_K_AUDIO && !entry->backing.id;
    if (needs_slots && playback_source() == PB_SRC_LOCAL && ui_local_playback_allowed() &&
        sd_io_generation() == g_fb_sd_gen && !scanner_active()) {
        int stale = (g_fb_slots && !fb_slots_current()) ||
                    ((g_fb_slots || g_fb_browsing) && ipc_library_epoch() != g_fb_library_epoch) ||
                    (g_fb_browsing && g_fb_offset >= 0 && ipc_generation() != g_fb_peer);
        if (stale || g_fb_retry || g_fb_browsing) {
            fb_wait_play(entry, stale || g_fb_retry);
            return;
        }
    }
    fb_send_play(entry, 1);
}

static void fb_row_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    int i = row_slot_index(lv_event_get_user_data(e));
    if(i < 0 || i >= g_nent) return;
    fb_entry_t *en = fb_display_entry(i);
    if(en->is_dir) fb_descend(en->name);
    else fb_play(en);
}

static void fb_header_back_cb(lv_event_t *e){
    if(lv_event_get_code(e) == LV_EVENT_CLICKED && !folderbrowser_back()) screen_back();
}

void folderbrowser_create(lv_obj_t *root){
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    g_title = ui_header_cb(root, "Files", fb_header_back_cb);   /* back-chevron ascends a level */

    g_list = lv_obj_create(root);
    lv_obj_remove_style_all(g_list);
    lv_obj_set_pos(g_list, 41, 72);   /* its 268 px rows (5 px in) land centred on the screen */
    lv_obj_set_size(g_list, 290, FB_LIST_H);
    lv_obj_set_style_pad_bottom(g_list, 44, 0);   /* last row scrolls clear of the round bottom bezel */
    lv_obj_set_style_bg_opa(g_list, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(g_list, 6, 0);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    touch_scroll_attach(g_list);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_OFF);

    snprintf(g_dir, sizeof g_dir, "%s", FB_ROOT);   /* first content built on open() */
}

void folderbrowser_open(void){
    if(!g_fb_loaded){
        g_fb_loaded = 1;
        fb_place_t place;
        if(fb_place_read(&place)){
            strcpy(g_dir, place.path);
            g_fb_mark = place.mark;
            pthread_mutex_lock(&g_fb_mu);
            g_fb_saved = place;
            pthread_mutex_unlock(&g_fb_mu);
        }
    }
    fb_mark_here();
    fb_unpark();
    g_fb_climb = 1;
    fb_scan();
    screen_show(SCR_FOLDER);
}

/* The screen is left or the panel goes dark: hand a changed place to the worker, so no flash write runs here. */
void folderbrowser_save(void){
    if(!g_fb_loaded) return;
    fb_mark_here();
    int wanted = g_fb_want.path[0] != 0;
    const char *dir = wanted ? g_fb_want.path : g_dir;
    const fb_mark_t *mark = wanted ? &g_fb_want.mark : &g_fb_mark;
    pthread_mutex_lock(&g_fb_mu);
    if(strcmp(g_fb_saved.path, dir) || strcmp(g_fb_saved.mark.name, mark->name) ||
       g_fb_saved.mark.index != mark->index || g_fb_saved.mark.off != mark->off){
        strcpy(g_fb_saved.path, dir);
        g_fb_saved.mark = *mark;
        g_fb_save_due = 1;
    }
    int start = g_fb_save_due && !g_fb_running;   /* also one left due by a thread that did not start */
    if(start) g_fb_running = 1;
    pthread_mutex_unlock(&g_fb_mu);
    pthread_t th;
    if(!start) return;
    if(pthread_create(&th, NULL, fb_worker, NULL) == 0) pthread_detach(th);
    else {
        pthread_mutex_lock(&g_fb_mu);
        g_fb_running = 0;                   /* still due: the next worker, or the next call here, writes it */
        pthread_mutex_unlock(&g_fb_mu);
    }
}
