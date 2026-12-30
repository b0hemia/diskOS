/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#ifndef FWCAPS_H
#define FWCAPS_H
/* Firmware-capability layer.
 *
 * The diskOS installer is version-AGNOSTIC (it gates on the boot-hook structure, not the version
 * number), so ONE diskOS binary may run on top of different stock firmware versions. A few stock
 * IPC command tags moved between firmware generations, so where behaviour differs we detect the
 * stock MAIN_OS_VER at runtime and adapt. Each firmware is still tested on-device before we
 * publish a base built on it.
 *
 * Source of truth = /etc/product_version/version.in (MAIN_OS_VER=NNN), read once and cached. */

/* Stock main-OS version (e.g. 209, 228); 0 if it can't be read. Cached after the first call. */
int fw_os_ver(void);

/* True for firmware generations whose player needs diskOS's runtime LOCALPLAYER init handshake
 * (0666 route + 0657 work-mode, sent once per player generation), and separately for those that
 * need diskOS to mount the SD directly. Both are false for unknown firmware. They are independent
 * capabilities that currently cover the same firmware set (V2.40 and V2.57). */
int fw_needs_localplayer_init(void);
int fw_needs_direct_sd_mount(void);

/* DAC gain-set command tag for the running firmware, or NULL if the firmware is not a verified
 * version (unknown/unreadable) - in which case the caller MUST NOT send a gain command (fail closed;
 * a guessed tag could hit an unrelated handler). V2.09 uses 0645; V2.28 uses 0649 (its 0645 handler
 * is a NULL no-op). Verified by RE of both mq_player dispatch tables. Returns a 4-hex-char prefix. */
const char *fw_gain_tag(void);

/* True where the Custom EQ editor may write + select its USER PEQ slots (see fwcaps.c); false = view-only. */
int fw_custom_peq_writable(void);
int fw_peq_band_edit(void);   /* V2.57 and V2.73 single-control commands + authoritative DB readback */

/* True where the stock player turns Wi-Fi off at boot when both radios were saved on (V2.57 only). */
int fw_has_radio_boot_arbitration(void);

/* True where a favourites (0100 type 6) play takes the MY_LOVE.ID of the first track as its start index and
 * queues MY_LOVE in title order (V2.57, device-verified 2026-09-27; index 0 or an unknown ID is refused).
 * False elsewhere: the V2.40 type-6 contract is static RE only, so those builds keep the older path. */
int fw_fav_play_by_love_id(void);
/* 1 = the player's power-button screen toggle is known well enough for diskOS to drive it (V2.57 static RE):
 * it announces sleep/wake as aa23 frames, does not grab event0, and toggles on an
 * EV_KEY 265/259 value 1. Other firmware: diskOS only follows the player's brightness writes. */
int fw_power_key_driveable(void);
/* 1 = this player takes 0648 (Artist / Album Artist grouping); 0 = unknown firmware, never send it */
int fw_artist_class_settable(void);
int fw_folder_jump_settable(void);    /* 0687 = folder jump (V2.28/V2.40/V2.57) */
int fw_track_display_settable(void);  /* 064d = track display (V2.40/V2.57) */

/* Initial receiver target only; older/unknown firmware has no qualified contract. */
int fw_airplay_receiver(void);
int fw_receiver_one_step(void);      /* V2.73: receiver entry/return = one 06d5 frame; else the legacy sequence */
/* Beam interlock (cast_handoff.h local_lock): 0657000C0002 keeps the stock play/pause key from starting the Disc while a song
 * beams. Device-verified on V2.57; V2.73 is on by static evidence (fwcaps.c) plus the a607 proof (fw_beam_lock_report).
 * V2.40: static evidence says the same table maps wire mode 2 to NO_WORK_MODE, but it is NOT device-tested and diskOS does not read the key there, so it stays OFF until the V2.40 device check in HANDOFF passes. */
int fw_beam_interlock(void);
int fw_beam_lock_report(void);       /* V2.73: the lock is confirmed only by the player's a607 mode-2 report after the send */
/* 1 = the Audio Source picker can switch sources (V2.09/V2.28/V2.40/V2.57). V2.73 is held (fwcaps.c): the picker
 * would refuse every tap, so the Settings row and the Source entries show "Not on this firmware" instead. */
int fw_source_switchable(void);
/* 1 = the Internal DAC / SPDIF route may be switched (0666 + 0657). */
int fw_output_switchable(void);
/* 1 = V2.73: route changes are 0666 + 0657 only, and a SPDIF output restored at boot is found with 0824. */
int fw_output_boot_query(void);
/* True only on V2.73, where the source picker is held (a known firmware that refuses every tap). */
int fw_source_switch_held(void);
/* 1 = the player lists a folder (0624 -> a408) and starts one listed file by its slot (V2.28/V2.40/V2.57/V2.73) */
int fw_folder_list_supported(void);
/* 1 = the player starts a whole folder with one frame (0101 type 4, V2.57/V2.73) */
int fw_folder_play_all_supported(void);
/* 1 = every 0624 is answered, a failed one by an empty a408 without a path (V2.73) */
int fw_folder_list_always_replies(void);
/* 1 = stock folder Play All is held (a V2.73 without it; none today): a tapped folder track plays alone and no retry is
 * ever armed, so the "try again" toast must not be shown there. */
int fw_folder_play_all_held(void);
/* 1 = the Settings Bluetooth Codec row is live and 06b3000C000V (V = 0..4) may be sent (V2.57, V2.73). */
int fw_bt_codec_settable(void);
/* 1 = 06b5000C0000 ends the device search the player starts whenever it opens Bluetooth (V2.57, V2.73). */
int fw_bt_search_stop(void);
/* 1 = open the x2000_key reader so the volume keys steer a beamed receiver (V2.57, V2.73). Not the play/pause interlock. */
int fw_beam_volume_keys(void);

#endif /* FWCAPS_H */
