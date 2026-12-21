/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "fwcaps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

/* Verified RE data points (see RE_CATALOGUE / the V228 delta):
 *   V2.09  gain set = tag 0645   (no 0649 handler)
 *   V2.28  gain set = tag 0649   (the 0645 handler is a NULL pointer -> silent no-op)
 *   V2.40  gain set = tag 0649   (firmware audit 2026-09-05: on the v2.40 player, 0649 resolves
 *                                 0x413930 -> callback 0x4e8654 = the gain setter; 0645 is a NULL
 *                                 callback. Same tag as V2.28.)
 * We map only versions with RE data and fail closed on anything else (unknown/unreadable version ->
 * send no gain command) rather than guessing a tag that might hit an unrelated handler. Each new
 * firmware is gain-tested on-device before publish; add its verified {version, tag} entry here then.
 * NOTE: the v2.40 entry is RE-verified but the Low/High acoustic effect still wants an on-device check. */
static const struct { int ver; const char *tag; } GAIN_MAP[] = {
    { 209, "0645" },
    { 228, "0649" },
    { 240, "0649" },
    /* V2.57: 0649 (RE-confirmed handler identity), Low/High verified by ear on the owner's Disc 2026-09-29. */
    { 257, "0649" },
    /* V2.73: 0649 handler SAME as V2.57 (IPC.md:95); Low/High still wants a by-ear check on a V2.73 Disc. */
    { 273, "0649" },
};

/* V2.73 (MAIN_OS_VER=273) is decided per capability from docs/reports/fw273/IPC.md and the V2.73 mq_player
 * (P273@x): a capability is on only where its stock handler is unchanged, or changed with no effect diskOS sees.
 * Each predicate below names its V2.73 decision. Held back outside this file (gates stay V2.57-only or older):
 *   Bluetooth codec (bt.c ui_bt_codec_set, main.c route_bt, settings.c bt_codec row): 06b3 body changed, BT stack
 *     rebuilt (IPC.md:94).
 *   stock folder listing and folder Play All (folderbrowser.c fb_stock_begin / fb_play_entry / cue header, main.c
 *     ui_play_folder_all): 0624 now asynchronous, a408 format UNVERIFIED (IPC.md:86); a202 dir_pos (IPC.md:82).
 *   power-key UI (power.c power_key_ui_supported): aa03 0002 charge-off notice gone (IPC.md:101-104).
 *   key relay (main.c sender_keys) and BT auto-next (main.c ipc_bt_autonext_poll): player key and BT paths
 *     changed (IPC.md:94, :102-103).
 *   source and output switching (main.c source_send / ui_source_switch / ui_output_blocked / USB reissue): 06d5 defers
 *     the mode apply, standalone 0657 runs a state helper first, 0666 changes DSD/ISO open-mode; audible effect
 *     unverified (IPC.md:83-84, :116).
 *   USB audio out and its host-role restore (modes.c out_usb_capable, modes_usb_notice): new USB output path
 *     (IPC.md:171). */

static int parse_os_ver(void){
    FILE *f = fopen("/etc/product_version/version.in", "r");
    if(!f) return 0;
    char line[128];
    int ver = 0;
    while(fgets(line, sizeof line, f)){
        size_t ll = strlen(line);
        if(!(ll && line[ll-1]=='\n') && ll == sizeof(line)-1){   /* overlong physical line -> drain + skip, so a
                                                                  * padded/truncated value can't be read as a real
                                                                  * MAIN_OS_VER and enable a wrong-firmware capability */
            int c; while((c=fgetc(f))!=EOF && c!='\n'){}
            continue;
        }
        char *p = line;
        while(*p == ' ' || *p == '\t') p++;                 /* tolerate leading whitespace */
        if(strncmp(p, "MAIN_OS_VER=", 12) == 0){
            char *num = p + 12, *end = NULL;
            long n = strtol(num, &end, 10);
            if(end == num){ ver = 0; break; }               /* no digits -> unknown */
            while(*end==' '||*end=='\t'||*end=='\r'||*end=='\n') end++;
            ver = (*end == '\0' && n > 0 && n < 100000) ? (int)n : 0;  /* reject trailing garbage (e.g. "228junk") */
            break;
        }
    }
    fclose(f);
    return ver > 0 ? ver : 0;
}

static pthread_once_t version_once = PTHREAD_ONCE_INIT;
static int cached_version;

static void read_version_once(void){
    cached_version = parse_os_ver();
}

int fw_os_ver(void){
    pthread_once(&version_once, read_version_once);
    return cached_version;
}

/* The player generations whose local-init handshake / direct SD mount diskOS drives. Kept as two
 * distinct predicates (not a single >= check) so a future firmware can gain one without the other. */
/* V2.73 held for both: the player's local-start and SD-mount paths were not compared, and 0666 changed (IPC.md:84);
 * off until a V2.73 boot log shows the V2.57 handshake works. */
int fw_needs_localplayer_init(void){ int v = fw_os_ver(); return v == 240 || v == 257; }
int fw_needs_direct_sd_mount(void){  int v = fw_os_ver(); return v == 240 || v == 257; }

/* V2.57 uses stock single-control edits; older players retain write-and-select.
 * V2.73 held: 0675/0678/0689 changed, PEQ filter types now validated (IPC.md:91); filterType:0 survival UNVERIFIED. */
int fw_custom_peq_writable(void){ int v = fw_os_ver(); return v == 209 || v == 228 || v == 240 || v == 257; }
int fw_peq_band_edit(void){ return fw_os_ver() == 257; }

/* V2.57's player arbitrates the radios at boot: with both Wi-Fi and Bluetooth saved on it keeps Bluetooth, turns
 * Wi-Fi off and saves WIFI_STATUS=0 (P257@0x4ecf94..0x4ed030; absent from V2.40). diskOS waits for startup
 * arbitration before restoring its own saved Wi-Fi intent (wifi.c radio reconciliation). */
/* V2.73 on: the same both-on test and WIFI_STATUS=0 save, one byte lower (P273@0x52d620-0x52d6dc; shift IPC.md:187). */
int fw_has_radio_boot_arbitration(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* V2.73 on: 0100 keeps the type-6 MY_LOVE path (IPC.md:85); its new DLNA-mode branch hits every 0100 alike. */
int fw_fav_play_by_love_id(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* V2.73 held: the power-key handler tail was rewritten and aa23 now reaches /ui twice (IPC.md:102-103, :109). */
int fw_power_key_driveable(void){ return fw_os_ver() == 257; }
/* 0648 = set ARTIST_CLASS_TYPE (Artist / Album Artist grouping) on every supported player: resolved tag -> dispatch
 * entry -> handler with tools/fw_tag_handler.py (V2.57 0x4f1ed0, V2.40 0x4e8c68, V2.28 0x4da3bc: all
 * player_handle_set_artist_class_type; V2.09 the same table slot, thunk 0x4127b0, RE_CATALOGUE). Unknown: never. */
/* V2.73 on: 0648 only adds a list-version flag call before saving (IPC.md:93). */
int fw_artist_class_settable(void){ int v = fw_os_ver(); return v == 209 || v == 228 || v == 240 || v == 257 || v == 273; }
/* 0687 = player_handle_set_folder_jump_song on V2.28 0x4da28c, V2.40 0x4e8a84, V2.57 0x4f1c58 (tools/fw_tag_handler.py).
 * V2.09's 0687 reaches an unnamed handler that COMMAND_MAP lists as a media getter: never send it there. */
/* V2.73 on: 0687 SAME (IPC.md:96). */
int fw_folder_jump_settable(void){ int v = fw_os_ver(); return v == 228 || v == 240 || v == 257 || v == 273; }
/* 064d = player_handle_set_track_display on V2.40 0x4e8b24 and V2.57 0x4f1cf8; no 064d tag on V2.09/V2.28. The player
 * only stores it (stock's own UI draws the numbers), so diskOS's Track Numbers works everywhere and sends it here. */
/* V2.73 on: 064d SAME (IPC.md:96). */
int fw_track_display_settable(void){ int v = fw_os_ver(); return v == 240 || v == 257 || v == 273; }

const char *fw_gain_tag(void){
    int v = fw_os_ver();
    for(unsigned i = 0; i < sizeof GAIN_MAP / sizeof GAIN_MAP[0]; i++)
        if(GAIN_MAP[i].ver == v) return GAIN_MAP[i].tag;
    return NULL;   /* unverified/unreadable firmware -> caller must not send a gain command */
}

/* V2.40/V2.57 report source changes to /ui. V2.09/V2.28 use the socket only
 * (P240 0x4e8078; P209 0x496f0c; P228 0x4d9b10). Backend presence is insufficient. */
/* V2.73 held: 0201 has a new AirPlay (DACP) branch (IPC.md:87); receiver play/pause/next not checked. */
int fw_airplay_receiver(void){ int v = fw_os_ver(); return v == 240 || v == 257; }
/* V2.73 held: 0657 now defers during 06d5 and reorders its state helper (IPC.md:83); device-proven on V2.57 only. */
int fw_beam_interlock(void){ return fw_os_ver() == 257; }
