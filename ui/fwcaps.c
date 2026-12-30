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
 *   Bluetooth codec connect-time frame (main.c route_bt): V2.73 never sends 06b3 at connect; stock owns the saved
 *     choice and its negotiation. The Settings row and its 06b3 send are ON (fw_bt_codec_settable, below).
 *   charge-off dialog (power.c power_key_ui_supported): V2.73 has no charge-off mode to show. A hold on USB power is the
 *     normal power-off (aa03 0000), then the player reboots into the stock charge screen (P273@0x5261f4, 0x5263cc-0x5264c8).
 *   BT auto-next (main.c ipc_bt_autonext_poll): BT path changed (IPC.md:94, :102-103). The volume-key reader is ON
 *     (fw_beam_volume_keys, below); the play/pause interlock is on too (fw_beam_interlock, with a607 proof).
 *   USB audio out, its host-role restore and the Storage return that needs it (modes.c out_usb_capable, modes_usb_notice,
 *     main.c storage_tick USB reissue): the USB host thread was rewritten (P273@0x524964 vs P257@0x4e5af4, IPC.md:171).
 * Output routes (Internal DAC / SPDIF) are ON (fw_output_switchable, below); sources use 06d5 (main.c source_send). */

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
 * V2.73 on, same frames: band worker P273@0x46f0fc = P257@0x45e9e4 plus a stored filterType (0..6 ok, above 6 -> 0 = peak,
 * P273@0x46f264-0x46f27c, 0x46f578). Stock's UI still sends 0678 count 1 + one-band JSON and 0675 value 0 (U273@0x49cd4c, 0x47ad00).
 * Ranges, per-band reset, PEQ save by STYLE_PRESET (P273@0x46f2d0-0x46f374, 0x46f3c4), 0675 (P273@0x46f720) and 0630
 * (P273@0x532260) are unchanged. musicdb.c refuses any row that is not filterType 0. */
int fw_custom_peq_writable(void){ int v = fw_os_ver(); return v == 209 || v == 228 || v == 240 || v == 257 || v == 273; }
int fw_peq_band_edit(void){ int v = fw_os_ver(); return v == 257 || v == 273; }

/* V2.57's player arbitrates the radios at boot: with both Wi-Fi and Bluetooth saved on it keeps Bluetooth, turns
 * Wi-Fi off and saves WIFI_STATUS=0 (P257@0x4ecf94..0x4ed030; absent from V2.40). diskOS waits for startup
 * arbitration before restoring its own saved Wi-Fi intent (wifi.c radio reconciliation). */
/* V2.73 on: the same both-on test and WIFI_STATUS=0 save, one byte lower (P273@0x52d620-0x52d6dc; shift IPC.md:187). */
int fw_has_radio_boot_arbitration(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* V2.73 on: 0100 keeps the type-6 MY_LOVE path (IPC.md:85); its new DLNA-mode branch hits every 0100 alike. */
int fw_fav_play_by_love_id(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* V2.73 on: key 265 toggles the same screen flag (P273@0x5269c4 = P257@0x4e7570), sleep sends aa23 0 then waits twice 120 ms
 * (P273@0x5260a8-0x5260dc = P257@0x4e6e04-0x4e6e38), wake sends aa23 1 (P273@0x525d20 = P257@0x4e6a60), both to /ui on both
 * versions; the extra aa29 after a wake is ignored. The frames also keep a boot lit that starts late: the stock charge
 * screen (init.d/S22chargeanim) runs before the UI, so uptime can be hours then (main.c powerkey_defer_startup). */
int fw_power_key_driveable(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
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
/* V2.73 on: the receiver is entered and left with the one-step 06d5 work mode (5 = AirPlay, 0 = Local; P273@0x5342b8,
 * IPC.md:116). 0201 gains an AirPlay (DACP) branch (P273@0x42e384 -> 0x42e574: toggle = play/pause, 1 = next, 2 = previous). */
int fw_airplay_receiver(void){ int v = fw_os_ver(); return v == 240 || v == 257 || v == 273; }
/* 1 = receiver entry and return use one 06d5 frame (V2.73); 0 = the legacy 0666/0642/0657 sequence (V2.40/V2.57). */
int fw_receiver_one_step(void){ return fw_os_ver() == 273; }
/* Beam interlock: 0657 wire 2 = NO_WORK_MODE, so the stock play/pause key is a no-op. V2.57 device-proven. V2.73 on (P273@0x72d334,
 * P257@0x6e0b70): wire 2 maps to internal mode 0 on both, key dispatch returns for mode 0 on both (P273@0x42e320, P257@0x42a198),
 * the handler keeps the boot mode (P273@0x5332f4). 0657 now defers during 06d5 and reorders its helper (IPC.md:83), so V2.73 also
 * needs fw_beam_lock_report. Still a Disc check on V2.73. */
int fw_beam_interlock(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* V2.73 (P273@0x53326c-0x533298): the lock also needs the player's own a607 mode-2 report after the send; it is sent only on an
 * internal mode change. V2.57 keeps the closed-PCM proof alone. */
int fw_beam_lock_report(void){ return fw_os_ver() == 273 && fw_beam_interlock(); }

/* Source switching (Local, USB DAC, Bluetooth receiving, USB storage). V2.73 uses the stock 06d5 work-mode command
 * (IPC.md:116, P273@0x5342b8) instead of the legacy 0666/0642/0657 sequence; main.c source_send picks the frames. */
int fw_source_switchable(void){
    int v = fw_os_ver();
    return v == 209 || v == 228 || v == 240 || v == 257 || v == 273;
}

/* Output route switching (0666 4 SPDIF / 6 Internal DAC, then 0657 8). V2.73 on (IPC.md:83-84): the stock toggle still sends
 * exactly these two frames (U273@0x46caf8 = U257@0x464f0c) and the 0666 handler keeps its order (P273@0x53336c vs
 * P257@0x4f1294: save volume, close, set output, DAC power, reopen, apply volume). The DSD mode it stores is 3, the value V2.73
 * already sets at boot (P273@0x52d2dc), so a switch does not change how DSD or SACD ISO files open. Unknown firmware: never. */
int fw_output_switchable(void){
    int v = fw_os_ver();
    return v == 209 || v == 228 || v == 240 || v == 257 || v == 273;
}
/* V2.73 only: a saved SPDIF output is restored at boot (P273@0x52d324-0x52d344); 0824 asks for it without changing anything
 * (P273@0x533068, answer a824). V2.40/V2.57 clear it with the local init instead (fw_needs_localplayer_init). Route
 * changes there use the stock two frames only (no 0642). */
int fw_output_boot_query(void){ return fw_os_ver() == 273; }

/* Source picker held on V2.73 only for a mode 06d5 cannot do; none today, so this is 0 everywhere. */
int fw_source_switch_held(void){
    return fw_os_ver() == 273 && !fw_source_switchable();
}

/* Stock folder listing (0624 -> a408) and the type-4 start of one listed file (0100 .. 0004 <dir>), folderbrowser.c.
 * V2.73 on: 0624 keeps offset + path (P273@0x5324bc = P257@0x4f0488) but only queues a job (P273@0x42ec18 -> 0x486030);
 * callback P273@0x42453c sends the same a408 total + JSON (builder P273@0x50b6a0 = P257@0x4d8b68: same 8 keys, id = offset
 * + 1 + row, 4096-byte cap). Slots: LIST_SONG POS_ID = slot + 1, directories skipped (P273@0x43e814), looked up as index
 * + 1 (P273@0x42ca08), and stock's own tap sends the same frame (U273@0x459a98-0x459ab4 = U257@0x453040-0x45305c). */
int fw_folder_list_supported(void){ int v = fw_os_ver(); return v == 228 || v == 240 || v == 257 || v == 273; }
/* Folder Play All (0101 .. 0004 <dir>). V2.73 on: type 4 reaches P273@0x42c578 with play-all set, takes the first entry
 * that is not a directory (0x42c680-0x42c6ac) and expands .cue sheets in the loader (P273@0x47db60); an empty or failed
 * listing returns before the queue is touched. Path limit 511 bytes after cleaning (0x42c5e0); diskOS sends up to 379. */
int fw_folder_play_all_supported(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* V2.73 only (P273@0x42453c, 0x42ed5c): a failed listing (30 s deadline, open error, over the 1 MiB budget) is answered
 * too, as a408 with total 0 and no JSON. V2.57 may send nothing, so an empty reply proves nothing there. */
int fw_folder_list_always_replies(void){ return fw_os_ver() == 273; }

/* Folder Play All held on V2.73 only while it is not supported there; it is, so this is 0 everywhere. */
int fw_folder_play_all_held(void){ return fw_os_ver() == 273 && !fw_folder_play_all_supported(); }

/* Bluetooth codec choice (Settings row + 06b3000C000V sender). V2.73 on (IPC.md:94): the stock UI still sends payload-free
 * 06b3 values 0..4 (U273@0x45cb78-0x45cbfc, same case order as U257@0x455c08-0x455c8c) and the player handler keeps the
 * same value -> codec mapping (0 sbc, 1 aac, 2 ldac/mobile, 3 ldac/standard, 4 ldac/high), a6d4 reply and tail
 * (P273@0x532974 vs P257@0x4f0980); only its callee close_player_internal P273@0x47a7b0 changed. The handler closes
 * playback first on both versions. Unknown firmware: never. */
int fw_bt_codec_settable(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* 06b5 = BlueZ StopDiscovery and nothing else (P257@0x4f14dc -> 0x40fadc). V2.73 on, unchanged (P273@0x53360c -> 0x4111ac).
 * The player calls StartDiscovery every time it opens Bluetooth (P257@0x40f05c, P273@0x41072c). Unknown firmware: never. */
int fw_bt_search_stop(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
/* Physical volume keys steer the Cast / AirPlay receiver while beaming (main.c sender_keys). V2.73 on (P273@0x52d580, SYSTEM.md:12): same
 * x2000_key device and the same 20-entry key-code table 250..269 with the same populated codes
 * (P273@0x727730/0x727780 vs P257@0x6db9b0/0x6dba00); the kernel input driver is unchanged (SYSTEM.md:79-80). The
 * play/pause interlock is a separate capability (fw_beam_interlock). Unknown firmware: never. */
int fw_beam_volume_keys(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
