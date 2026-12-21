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
 *     folder to descend; the header back-chevron ascends one level and, at the
 *     SD root, leaves the screen.
 *   - Use the stock browser order and slot IDs for a complete ordinary music
 *     folder. A tap can wait for the stock browse before starting playback.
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

/* Single worker, latest request wins; the UI timer owns all widgets. */
typedef struct {
    fb_entry_t *ent;
    int nent, cap, opened, cancelled, mixed, playable;
    unsigned gen;
} fb_result_t;
static pthread_mutex_t g_fb_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_fb_gen;
static int g_fb_running, g_fb_requested, g_fb_ready, g_fb_waiting;
static int g_fb_error_shown;
static char g_fb_path[FB_MAXPATH];
static fb_result_t g_fb_res;
static lv_timer_t *g_fb_poll;
/* Main-thread snapshot of the listing currently on screen. */
static int g_fb_stock, g_fb_slots, g_fb_browsing, g_fb_offset, g_fb_total;
static int g_fb_order[FB_MAX_ENTRIES];
static int g_fb_order_count;
static int g_fb_playable, g_fb_can_browse, g_fb_retry;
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
        if(fb_current(res->gen)){
            d = opendir(dir); res->opened = d != NULL;
            if(d) closedir(d);
        }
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
        if(pass == 0) rewinddir(d);
    }
    closedir(d);
    res->opened = 1;
    if(res->nent == 0 && fb_current(res->gen)){
        d = opendir(dir);
        res->opened = d != NULL;
        if(d) closedir(d);
    }
    if(!fb_current(res->gen)){ res->cancelled = 1; return; }
    if(res->nent > 1) qsort(res->ent, res->nent, sizeof res->ent[0], fb_cmp);
    /* A sheet by itself is playable only if it resolves to indexed tracks. */
    if (!res->playable && fw_os_ver() == 257) {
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
        if(!g_fb_requested){
            g_fb_running = 0;
            pthread_mutex_unlock(&g_fb_mu);
            return NULL;
        }
        res.gen = g_fb_gen;
        snprintf(dir, sizeof dir, "%s", g_fb_path);
        pthread_mutex_unlock(&g_fb_mu);
        if(sd_io_begin()){
            fb_scan_leased(dir, &res);
            sd_io_end();
        }
        pthread_mutex_lock(&g_fb_mu);
        if(res.gen == g_fb_gen && g_fb_requested){
            g_fb_res = res;
            g_fb_ready = 1;
            g_fb_running = 0;
            pthread_mutex_unlock(&g_fb_mu);
            return NULL;
        }
        pthread_mutex_unlock(&g_fb_mu);
        free(res.ent);
    }
}

static const char *fb_basename(const char *p);
static void fb_rebuild(void);
static void fb_scan(void);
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

static int fb_stock_context(void){
    return sd_io_generation() == g_fb_sd_gen && ipc_library_epoch() == g_fb_library_epoch &&
           ipc_generation() == g_fb_peer && !scanner_active();
}
static int fb_stock_begin(void){
    int version = fw_os_ver();
    if(version != 228 && version != 240 && version != 257) return 0;
    if(playback_source() != PB_SRC_LOCAL || !ui_local_playback_allowed()) return 0;
    g_fb_offset = -1;
    g_fb_total = 0;
    g_fb_browse_at = g_fb_page_at = lv_tick_get();
    g_fb_order_count = 0;
    while (g_fb_order_count < g_nent && g_ent[g_fb_order_count].is_dir) {
        g_fb_order[g_fb_order_count] = g_fb_order_count;
        ++g_fb_order_count;
    }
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
            fb_finish(t);
            return;
        }
    }
    g_fb_slots = g_fb_order_count == g_nent;
    if (!g_fb_slots || touch_scroll_target() == g_list ||
        lv_obj_is_scrolling(g_list) ||
        lv_obj_get_scroll_y(g_list) != 0 ||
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
            fb_rebuild(); g_fb_error_shown = 1;
        }
        g_fb_waiting = 1;
        lv_timer_set_period(t, 200);
        return;
    }
    if(g_fb_waiting){ fb_scan(); return; }
    if(g_fb_browsing){ fb_stock_poll(t); return; }
    fb_result_t res = {0}; int ready = 0;
    pthread_mutex_lock(&g_fb_mu);
    if(g_fb_ready && g_fb_res.gen == g_fb_gen){
        res = g_fb_res; memset(&g_fb_res, 0, sizeof g_fb_res);
        ready = 1; g_fb_ready = 0; g_fb_requested = 0;
    }
    pthread_mutex_unlock(&g_fb_mu);
    if(!ready) return;
    if (res.cancelled && g_ent) {
        free(res.ent);
        fb_finish(t);
        return;
    }
    if(res.cancelled){
        free(res.ent); g_opened = 0; fb_rebuild(); g_fb_waiting = 1; g_fb_error_shown = 1;
        lv_timer_set_period(t, 200);
        return;
    }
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

static void fb_start_scan(int refresh){
    uint64_t sd_gen = sd_io_generation();
    uint64_t epoch = ipc_library_epoch();
    int keep_rows = refresh && g_ent && !g_fb_stock &&
                    sd_gen == g_fb_sd_gen && epoch == g_fb_library_epoch;
    ipc_folder_cancel();
    g_fb_stock = g_fb_browsing = g_fb_slots = 0;
    g_fb_can_browse = g_fb_retry = 0;
    folderbrowser_cancel_pending();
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
        if (g_list) lv_obj_clean(g_list);
    }
    if(g_title) theme_title_text(g_title, strcmp(g_dir, FB_ROOT) == 0 ? tr("Files") : fb_basename(g_dir));
    pthread_mutex_lock(&g_fb_mu);
    g_fb_gen++;
    free(g_fb_res.ent); memset(&g_fb_res, 0, sizeof g_fb_res); g_fb_ready = 0;
    snprintf(g_fb_path, sizeof g_fb_path, "%s", g_dir);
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
            if (!keep_rows) {
                g_opened = 0;
                fb_rebuild();
            }
            lv_timer_del(g_fb_poll); g_fb_poll = NULL;
        }
    }
}
static void fb_scan(void){
    fb_start_scan(0);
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

    int header = g_fb_playable && fw_os_ver() == 257;
    if (header) fb_add_play_all();
    lv_obj_scroll_to_y(g_list,0,LV_ANIM_OFF);
    if(!row_pool_start(&g_rows,g_list,g_nent,FB_ROW_H,FB_ROW_GAP,
                       header * (FB_ROW_H + FB_ROW_GAP),11,header,0,1,fb_bind))
        ui_toast("Out of memory");
}

static void fb_descend(const char *name){
    char next[FB_MAXPATH];
    int n = snprintf(next, sizeof next, "%s/%s", g_dir, name);
    if(n <= 0 || n >= (int)sizeof next){ ui_toast("Path too long"); return; }
    snprintf(g_dir, sizeof g_dir, "%s", next);
    fb_scan();
}

/* Go up one level. At the SD root, leave the screen (the header chevron is the
 * screen's back affordance there). We only ever descend from FB_ROOT, so the
 * parent is always a valid ancestor >= FB_ROOT. */
static void fb_ascend(void){
    if(strcmp(g_dir, FB_ROOT) == 0){ screen_back(); return; }
    char *slash = strrchr(g_dir, '/');
    if(!slash || slash == g_dir || (size_t)(slash - g_dir) < strlen(FB_ROOT)){
        snprintf(g_dir, sizeof g_dir, "%s", FB_ROOT);
    } else {
        *slash = 0;
    }
    fb_scan();
}

static int fb_slots_current(void){
    return g_fb_slots && playback_source() == PB_SRC_LOCAL &&
           fb_stock_context() && ipc_folder_current(g_fb_peer);
}

static void fb_wait_play(const fb_entry_t *entry, int refresh){
    char name[FB_NAMELEN];
    memcpy(name, entry->name, sizeof name);
    if (refresh) fb_scan();
    if (!g_fb_poll) {
        ui_toast("Folder queue unavailable - try again");
        return;
    }
    memcpy(g_fb_pending.name, name, sizeof name);
    g_fb_pending.transport = ipc_transport_seq();
    ui_toast("Starting...");
}

static void fb_play_entry(const fb_entry_t *entry, int retry){
    char full[FB_MAXPATH];
    int n = snprintf(full, sizeof full, "%s/%s", g_dir, entry->name);
    if(n <= 0 || n >= (int)sizeof full){ ui_toast("Folder queue unavailable - try again"); return; }

    if(entry->backing.id < 0){
        int id = mdb_song_id_by_path(full);
        if(id <= 0){
            if(id == 0 && !g_fb_poll) fb_start_scan(1);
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

    int version = fw_os_ver();
    g_fb_retry = g_fb_can_browse && (version == 228 || version == 240 || version == 257);
    int started = entry->backing.id > 0
        ? ui_play_backing_track(full, &entry->backing, g_fb_library_epoch)
        : ui_play_song_by_path(full);
    if(started){
        screen_show(SCR_NOWPLAYING);
        if(playback_source() == PB_SRC_LOCAL && entry->backing.id <= 0)
            ui_toast("Folder queue unavailable - try again");
    }
}

static void fb_play_all(void){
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
        if(sd_io_generation() != ctx.media) fb_scan();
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
    if(lv_event_get_code(e) == LV_EVENT_CLICKED) fb_ascend();
}

void folderbrowser_create(lv_obj_t *root){
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    g_title = ui_header_cb(root, "Files", fb_header_back_cb);   /* back-chevron ascends a level */

    g_list = lv_obj_create(root);
    lv_obj_remove_style_all(g_list);
    lv_obj_set_pos(g_list, 41, 72);   /* its 268 px rows (5 px in) land centred on the screen */
    lv_obj_set_size(g_list, 290, 272);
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
    snprintf(g_dir, sizeof g_dir, "%s", FB_ROOT);   /* always (re)enter at the SD root */
    fb_scan();
    screen_show(SCR_FOLDER);
}
