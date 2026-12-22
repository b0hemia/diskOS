/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 diskOS contributors */
/* nand_chip.h - which flash chip this Disc has, and what the ECC field of its status register C0 means after a page read.
 * The one rule for every build of my_write6.c; diskos_installer/flashresult.py has the same table for its messages.
 *
 *   ID C8 92, GD5F2GM7   C0 bits 5:4: 0 clean, 1 corrected, 2 not correctable, 3 corrected at the limit
 *   ID 0B 12, XT26G02C   C0 bits 7:4: the number of corrected bits, 0 to 8; 15 not correctable; 9 to 14 are not described
 * and what FiiO's kernels (V2.57 and V2.73, deal_ecc_status of each manufacturer) do: C8 92 is a read error at 2 and 3,
 * 0B 12 only at 15, so there 9 to 14 count as corrected; the writer reports such pages (K_ODD). An ID that is not listed
 * gets the C8 92 rule, as every chip did before the ID was looked at, and is reported.
 * The rule of one chip is wrong for the other: 2, 6 and 10 corrected bits of an XT26G02C look like "not correctable". */
#define CHIP_OTHER 0u
#define CHIP_GM7   1u
#define CHIP_XT26  2u
#define ECC_CLEAN     0u
#define ECC_CORRECTED 1u
#define ECC_LOST      2u    /* not correctable */
#define ECC_REFUSED   3u    /* the chip corrected it, FiiO's kernel takes it as a read error all the same */
static u32 g_chip;          /* CHIP_*, set before the first page whose status counts */

/* READ ID, first byte lowest; 0xFFFFFFFF when the transfer failed. t = the command template: 12 sends 8 dummy clocks
 * before the answer, 2 an address byte 0 in their place. FiiO's kernels (ingenic_sfc_nand_try_id, V2.57 and V2.73) read
 * the ID with no byte in between and then with that address byte, never with dummy clocks. */
static u32 chip_id(u32 t){
    u32 v = 0;
    CMD_TICK();
    g_arg0 = g_arg1 = g_arg2 = g_arg3 = 0; g_id = t; g_len = 4; send_raw(0);
    return rd(&v, 4) ? 0xFFFFFFFFu : v;
}
static u32 chip_of(u32 a){
    return (a & 0xFFFFu) == 0x92C8u ? CHIP_GM7 : (a & 0xFFFFu) == 0x120Bu ? CHIP_XT26 : CHIP_OTHER;
}
static u32 ecc_verdict(u32 c0){
    u32 n = (c0 >> 4) & 15u;
    if(g_chip != CHIP_XT26) return n & 3u;
    return n == 0u ? ECC_CLEAN : n == 15u ? ECC_LOST : ECC_CORRECTED;
}
