/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* theme.c - the active theme's palette. Stage 1: only the default dark theme, whose values are exactly the colours
 * the UI used before roles existed (so it renders pixel-identically). The only lv_color_hex() calls in the app. */
#include "indic.h"
#include "theme.h"
#include "theme_kit.h"
#include "theme_engine.h"
#include "theme_selection.h"
#include "theme_fonts.h"
#include "screens.h"   /* ui_font_cjk: the CJK-capable user-text chains (built in ui.c) */
#include "config.h"
#include "i18n.h"
#include "theme_model.h"
#include "fontft.h"
#include "fonts_intl.h"  /* font_pl_24: Polish letters for the 26 px header */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "lvgl/src/misc/lv_area_private.h"
#include "lvgl/src/themes/lv_theme_private.h"   /* lv_theme_t layout: our overlay copies the base theme */

LV_FONT_DECLARE(font_icons_20)
LV_FONT_DECLARE(font_icons_28)
/* "something" faces (SIL OFL 1.1, texts in licenses/): IBM Plex Mono SemiBold/Bold converted as "diskos_mono"
 * (the licence reserves the name "Plex"), and Doto (weight 700, square dots) as "diskos_dot" */
LV_FONT_DECLARE(diskos_mono_14)
LV_FONT_DECLARE(diskos_mono_16)
LV_FONT_DECLARE(diskos_mono_18)
LV_FONT_DECLARE(diskos_mono_20)
LV_FONT_DECLARE(diskos_mono_24)
LV_FONT_DECLARE(diskos_mono_bold_12)
LV_FONT_DECLARE(diskos_dot_18)
LV_FONT_DECLARE(diskos_dot_28)

static const uint32_t DEFAULT_DARK[THEME_CLR_COUNT] = {
    [THEME_CLR_CANVAS]                 = 0x000000,
    [THEME_CLR_SCRIM]                  = 0x000000,
    [THEME_CLR_IMAGE_TINT]             = 0x000000,
    [THEME_CLR_SURFACE]                = 0x1C1C1E,
    [THEME_CLR_SURFACE_RAISED]         = 0x2C2C2E,
    [THEME_CLR_SURFACE_STRONG]         = 0x3A3A3C,
    [THEME_CLR_SURFACE_SELECTED]       = 0x242426,
    [THEME_CLR_ART_PLACEHOLDER]        = 0x1C1C1E,
    [THEME_CLR_LIST_PRESSED]           = 0x1C1C1E,
    [THEME_CLR_SURFACE_PRESSED]        = 0x2C2C2E,
    [THEME_CLR_RAISED_PRESSED]         = 0x3A3A3C,
    [THEME_CLR_BORDER]                 = 0x2C2C2E,
    [THEME_CLR_BORDER_STRONG]          = 0x3A3A3C,
    [THEME_CLR_OUTLINE_BRIGHT]         = 0xFFFFFF,
    [THEME_CLR_CONNECTED_SURFACE]      = 0x0A2A4A,
    [THEME_CLR_CONTROL_TRACK]          = 0x2C2C2E,
    [THEME_CLR_CONTROL_TRACK_STRONG]   = 0x3A3A3C,
    [THEME_CLR_CONTROL_FILL]           = 0xFFFFFF,
    [THEME_CLR_CONTROL_KNOB]           = 0xFFFFFF,
    [THEME_CLR_CONTROL_FILL_MUTED]     = 0x8E8E93,
    [THEME_CLR_ON_CONTROL]             = 0x3A3A3C,
    [THEME_CLR_CONTROL_OFF]            = 0x3A3A3C,
    [THEME_CLR_GRABBER]                = 0x5A5A5E,
    [THEME_CLR_PAGE_DOT_ACTIVE]        = 0xFFFFFF,
    [THEME_CLR_PAGE_DOT_INACTIVE]      = 0x48484A,
    [THEME_CLR_PAGE_DOT_DIM]           = 0x2C2C2E,
    [THEME_CLR_KEY_SURFACE]            = 0x202022,
    [THEME_CLR_KEY_SELECTED]           = 0x425A78,
    [THEME_CLR_KEY_TEXT]               = 0xF0F0F0,
    [THEME_CLR_KEY_PRESSED]            = 0x3A3A3C,
    [THEME_CLR_SWITCH_OFF]             = 0xE0E0E0,
    [THEME_CLR_SWITCH_ON]              = 0x2196F3,
    [THEME_CLR_SWITCH_KNOB]            = 0xFFFFFF,
    [THEME_CLR_INPUT_CURSOR]           = 0x212121,
    [THEME_CLR_INPUT_PLACEHOLDER]      = 0xBDBDBD,
    [THEME_CLR_ACTION_SURFACE]         = 0x2196F3,
    [THEME_CLR_ON_ACTION]              = 0xFFFFFF,
    [THEME_CLR_ACTION_SHADOW]          = 0x9E9E9E,
    [THEME_CLR_WIDGET_PRIMARY]         = 0x2196F3,
    [THEME_CLR_WIDGET_TRACK]           = 0xE0E0E0,
    [THEME_CLR_SIGNAL_ACTIVE]          = 0xFFFFFF,
    [THEME_CLR_SIGNAL_INACTIVE]        = 0x3A3A3C,
    [THEME_CLR_ART_WALL_FRONT]         = 0x2C2C2E,
    [THEME_CLR_ART_WALL_SIDE]          = 0x1E1E20,
    [THEME_CLR_DOT_GRID]               = 0x000000,
    [THEME_CLR_DECOR_1]               = 0x000000,
    [THEME_CLR_DECOR_2]               = 0x000000,
    [THEME_CLR_TEXT_PRIMARY]           = 0xFFFFFF,
    [THEME_CLR_TEXT_SECONDARY]         = 0xC7C7CC,
    [THEME_CLR_TEXT_MUTED]             = 0x8E8E93,
    [THEME_CLR_TEXT_DISABLED]          = 0x636366,
    [THEME_CLR_TEXT_FOOTNOTE]          = 0x6E6E73,
    [THEME_CLR_TEXT_LYRICS]            = 0xE5E5EA,
    [THEME_CLR_TEXT_SEPARATOR]         = 0x2C2C2E,
    [THEME_CLR_TEXT_HINT]              = 0x48484A,
    [THEME_CLR_ON_ACCENT]              = 0xFFFFFF,
    [THEME_CLR_ACCENT_PRIMARY]         = 0xFF375F,
    [THEME_CLR_ACCENT_EMPHASIS]        = 0xF23260,
    [THEME_CLR_ACCENT_IDLE]            = 0xC4C6CB,
    [THEME_CLR_STATUS_INFO]            = 0x0A84FF,
    [THEME_CLR_STATUS_SUCCESS]         = 0x34C759,
    [THEME_CLR_STATUS_DANGER]          = 0xFF453A,
    [THEME_CLR_STATUS_DANGER_STRONG]   = 0xFF6961,
    [THEME_CLR_STATUS_WARNING]         = 0xFF5E5B,
    [THEME_CLR_FOLDER_ICON]            = 0xE5C158,
    [THEME_CLR_DANGER_SURFACE]         = 0x2A1416,
    [THEME_CLR_DANGER_SURFACE_PRESSED] = 0x3A1C1E,
    [THEME_CLR_DANGER_BUTTON_SURFACE]  = 0x3A1416,
    [THEME_CLR_DANGER_PANEL_SURFACE]   = 0x3A1417,
    [THEME_CLR_FIXED_LASTFM]           = 0xD51007,
    [THEME_CLR_FIXED_ON_LASTFM]        = 0xFFFFFF,
    [THEME_CLR_FIXED_QR_DARK]          = 0x000000,
    [THEME_CLR_FIXED_QR_LIGHT]         = 0xFFFFFF,
    [THEME_CLR_FIXED_DEBUG_TOUCH]      = 0x00FF66,
    [THEME_CLR_FIXED_SPLASH_BG]        = 0x07080A,
    [THEME_CLR_FIXED_SPLASH_SPINDLE]   = 0x1D1F24,
    [THEME_CLR_FIXED_SPLASH_HUB_LINE]  = 0x787D87,
    [THEME_CLR_FIXED_SPLASH_HOLE]      = 0x050506,
    [THEME_CLR_FIXED_SPLASH_BAND_1]    = 0xFF5D7E,
    [THEME_CLR_FIXED_SPLASH_BAND_2]    = 0xFFC15D,
    [THEME_CLR_FIXED_SPLASH_BAND_3]    = 0x9CF07A,
    [THEME_CLR_FIXED_SPLASH_BAND_4]    = 0x5DC8FF,
    [THEME_CLR_FIXED_SPLASH_BAND_5]    = 0x9A73FF,
    [THEME_CLR_FIXED_SPLASH_3]         = 0xF6F2F8,
};

/* The default theme's LIGHT variant (Outdoor mode forces it). Every text/control pair passes the contrast rules in
 * tests/release (text >= 4.5:1 on the surfaces it sits on, quiet text/controls >= 3:1). */
static const uint32_t DEFAULT_LIGHT[THEME_CLR_COUNT] = {
    [THEME_CLR_CANVAS]                 = 0xFFFFFF,
    [THEME_CLR_SCRIM]                  = 0x000000,
    [THEME_CLR_IMAGE_TINT]             = 0xFFFFFF,   /* lightens a background image so dark text stays readable */
    [THEME_CLR_SURFACE]                = 0xF2F2F7,
    [THEME_CLR_SURFACE_RAISED]         = 0xE5E5EA,
    [THEME_CLR_SURFACE_STRONG]         = 0xD1D1D6,
    [THEME_CLR_SURFACE_SELECTED]       = 0xE3E9F4,
    [THEME_CLR_ART_PLACEHOLDER]        = 0xE5E5EA,
    [THEME_CLR_LIST_PRESSED]           = 0xE5E5EA,
    [THEME_CLR_SURFACE_PRESSED]        = 0xD1D1D6,
    [THEME_CLR_RAISED_PRESSED]         = 0xC7C7CC,
    [THEME_CLR_BORDER]                 = 0xC7C7CC,
    [THEME_CLR_BORDER_STRONG]          = 0xAEAEB2,
    [THEME_CLR_OUTLINE_BRIGHT]         = 0x000000,
    [THEME_CLR_CONNECTED_SURFACE]      = 0xDCEBFF,
    [THEME_CLR_CONTROL_TRACK]          = 0xD1D1D6,
    [THEME_CLR_CONTROL_TRACK_STRONG]   = 0xC7C7CC,
    [THEME_CLR_CONTROL_FILL]           = 0x3A3A3C,
    [THEME_CLR_CONTROL_KNOB]           = 0x1C1C1E,
    [THEME_CLR_CONTROL_FILL_MUTED]     = 0x6C6C70,
    [THEME_CLR_ON_CONTROL]             = 0xF2F2F7,
    [THEME_CLR_CONTROL_OFF]            = 0xD1D1D6,
    [THEME_CLR_GRABBER]                = 0x7A7A7F,
    [THEME_CLR_PAGE_DOT_ACTIVE]        = 0x1C1C1E,
    [THEME_CLR_PAGE_DOT_INACTIVE]      = 0xAEAEB2,
    [THEME_CLR_PAGE_DOT_DIM]           = 0xC7C7CC,
    [THEME_CLR_KEY_SURFACE]            = 0xF2F2F7,
    [THEME_CLR_KEY_SELECTED]           = 0xB9D2F0,
    [THEME_CLR_KEY_TEXT]               = 0x1C1C1E,
    [THEME_CLR_KEY_PRESSED]            = 0xC7C7CC,
    [THEME_CLR_SWITCH_OFF]             = 0x87878C,
    [THEME_CLR_SWITCH_ON]              = 0xC8184A,
    [THEME_CLR_SWITCH_KNOB]            = 0xFFFFFF,
    [THEME_CLR_INPUT_CURSOR]           = 0x000000,
    [THEME_CLR_INPUT_PLACEHOLDER]      = 0x6C6C70,
    [THEME_CLR_ACTION_SURFACE]         = 0xC8184A,
    [THEME_CLR_ON_ACTION]              = 0xFFFFFF,
    [THEME_CLR_ACTION_SHADOW]          = 0xAEAEB2,
    [THEME_CLR_WIDGET_PRIMARY]         = 0xC8184A,
    [THEME_CLR_WIDGET_TRACK]           = 0xD1D1D6,
    [THEME_CLR_SIGNAL_ACTIVE]          = 0x1C1C1E,
    [THEME_CLR_SIGNAL_INACTIVE]        = 0x7C7C80,
    [THEME_CLR_ART_WALL_FRONT]         = 0xE5E5EA,
    [THEME_CLR_ART_WALL_SIDE]          = 0xD1D1D6,
    [THEME_CLR_DOT_GRID]               = 0xFFFFFF,
    [THEME_CLR_DECOR_1]               = 0xFFFFFF,
    [THEME_CLR_DECOR_2]               = 0xFFFFFF,
    [THEME_CLR_TEXT_PRIMARY]           = 0x000000,
    [THEME_CLR_TEXT_SECONDARY]         = 0x3A3A3C,
    [THEME_CLR_TEXT_MUTED]             = 0x5E5E63,
    [THEME_CLR_TEXT_DISABLED]          = 0x8A8A8F,
    [THEME_CLR_TEXT_FOOTNOTE]          = 0x6C6C70,
    [THEME_CLR_TEXT_LYRICS]            = 0x1C1C1E,
    [THEME_CLR_TEXT_SEPARATOR]         = 0x8A8A8F,
    [THEME_CLR_TEXT_HINT]              = 0x8A8A8F,
    [THEME_CLR_ON_ACCENT]              = 0xFFFFFF,
    [THEME_CLR_ACCENT_PRIMARY]         = 0xC8184A,
    [THEME_CLR_ACCENT_EMPHASIS]        = 0xC0144A,
    [THEME_CLR_ACCENT_IDLE]            = 0x6C6C70,
    [THEME_CLR_STATUS_INFO]            = 0x0059B8,
    [THEME_CLR_STATUS_SUCCESS]         = 0x1B7A34,
    [THEME_CLR_STATUS_DANGER]          = 0xC4121E,
    [THEME_CLR_STATUS_DANGER_STRONG]   = 0xA50E18,
    [THEME_CLR_STATUS_WARNING]         = 0xA93C00,
    [THEME_CLR_FOLDER_ICON]            = 0x8A6400,
    [THEME_CLR_DANGER_SURFACE]         = 0xFDE8EA,
    [THEME_CLR_DANGER_SURFACE_PRESSED] = 0xFADCDF,
    [THEME_CLR_DANGER_BUTTON_SURFACE]  = 0xFAD9DC,
    [THEME_CLR_DANGER_PANEL_SURFACE]   = 0xFDE8EA,
    [THEME_CLR_FIXED_LASTFM]           = 0xD51007,
    [THEME_CLR_FIXED_ON_LASTFM]        = 0xFFFFFF,
    [THEME_CLR_FIXED_QR_DARK]          = 0x000000,
    [THEME_CLR_FIXED_QR_LIGHT]         = 0xFFFFFF,
    [THEME_CLR_FIXED_DEBUG_TOUCH]      = 0x00FF66,
    [THEME_CLR_FIXED_SPLASH_BG]        = 0x07080A,
    [THEME_CLR_FIXED_SPLASH_SPINDLE]   = 0x1D1F24,
    [THEME_CLR_FIXED_SPLASH_HUB_LINE]  = 0x787D87,
    [THEME_CLR_FIXED_SPLASH_HOLE]      = 0x050506,
    [THEME_CLR_FIXED_SPLASH_BAND_1]    = 0xFF5D7E,
    [THEME_CLR_FIXED_SPLASH_BAND_2]    = 0xFFC15D,
    [THEME_CLR_FIXED_SPLASH_BAND_3]    = 0x9CF07A,
    [THEME_CLR_FIXED_SPLASH_BAND_4]    = 0x5DC8FF,
    [THEME_CLR_FIXED_SPLASH_BAND_5]    = 0x9A73FF,
    [THEME_CLR_FIXED_SPLASH_3]         = 0xF6F2F8,
};

#include "theme_presets.inc"   /* generated: tools/gen_theme_presets.py */

#ifdef DISKOS_HOST
typedef struct { const char *name; const uint32_t *dark, *light; } theme_preset_t;
static const theme_preset_t PRESETS[] = {
    { "halo", DEFAULT_DARK, DEFAULT_LIGHT },
    THEME_PRESETS_GENERATED
};
_Static_assert(sizeof PRESETS / sizeof PRESETS[0] == THEME_PRESET_COUNT, "THEME_PRESET_COUNT (theme.h) is stale");
#endif
const char *const theme_preset_names[THEME_PRESET_COUNT] = { "halo", THEME_PRESET_NAMES_GENERATED };
static int g_preset;
static int g_custom_on;
#ifdef DISKOS_HOST
static const theme_def_t *g_def;                     /* the active compiled reference, if any */
#else
static const theme_def_t *const g_def = NULL;        /* the fallback uses Halo's base layout */
#endif
static unsigned g_traits;
/* the active theme's fonts, as copies whose fallback is the matching international/CJK chain (symbols, accents, CJK):
 * text a face lacks renders in the chain instead of disappearing */
#ifdef DISKOS_HOST
static lv_font_t g_tf[THEME_FONT_COUNT];
static lv_font_t g_tf_ft[THEME_FONT_COUNT];
static const lv_font_t *g_tfp[THEME_FONT_COUNT];
#else
static const lv_font_t *const g_tfp[THEME_FONT_COUNT];
#endif
static const lv_font_t *chain_face(const lv_font_t *face, int px, lv_font_t *tf, lv_font_t *ft){
    *tf = *face;
    indic_font_register(tf, px);
    /* Standard text sizes keep the Montserrat/intl head for missing symbols.
     * Special face sizes have no Montserrat peer, so use TTC then compiled CJK. */
    if(px == 10 || px == 12 || px == 14 || px == 16 || px == 18 || px == 20 ||
       px == 22 || px == 24 || px == 28 || px == 32 || px == 36 || px == 40)
        tf->fallback = ui_font_cjk(px);
    else {
        /* zine's 26 px header: the Polish letters the face and the TTC lack come from the 24 px Polish face, not the
         * visibly smaller 16 px chain, which still follows it for everything else (Cyrillic, Hebrew, other accents) */
        static lv_font_t pl_24;
        const lv_font_t *chain = ui_font_cjk(16);
        if(px == 26 && !pl_24.get_glyph_dsc) { pl_24 = font_pl_24; pl_24.fallback = chain; }
        if(px == 26) chain = &pl_24;
        const lv_font_t *f = fontft_font(px);
        if(f) { *ft = *f; ft->fallback = chain; }
        tf->fallback = f ? ft : chain;
    }
    return tf;
}
#ifdef DISKOS_HOST
const lv_font_t *theme_font_chain(const theme_def_t *d, int r, lv_font_t *tf, lv_font_t *ft){
    if(!d || r < 0 || r >= THEME_FONT_COUNT || !d->font[r].face) return NULL;
    if(r == THEME_FONT_ICON_20 || r == THEME_FONT_ICON_28){
        *tf = *d->font[r].face;
        indic_font_register(tf, d->font[r].px);
        return tf;
    }
    return chain_face(d->font[r].face, d->font[r].px, tf, ft);
}
#endif

#define FACE(id, symbol, px) { id, &diskos_##symbol, px }
#define SIZES(id, symbol) FACE(id "-12", symbol##_12, 12), FACE(id "-14", symbol##_14, 14), \
    FACE(id "-16", symbol##_16, 16), FACE(id "-18", symbol##_18, 18), \
    FACE(id "-20", symbol##_20, 20), FACE(id "-24", symbol##_24, 24)
static const struct { const char *id; const lv_font_t *face; uint8_t px; } public_faces[] = {
    FACE("plexmono-bold-12", mono_bold_12, 12),
    FACE("plexmono-semibold-14", mono_14, 14), FACE("plexmono-semibold-16", mono_16, 16),
    FACE("plexmono-semibold-18", mono_18, 18), FACE("plexmono-semibold-20", mono_20, 20),
    FACE("plexmono-semibold-24", mono_24, 24),
    FACE("doto-bold-18", dot_18, 18), FACE("doto-bold-28", dot_28, 28),
    SIZES("inter-semibold", hifi_ui),
    FACE("dseg7-bold-20", hifi_seg_20, 20), FACE("dseg7-bold-64", hifi_seg_64, 64),
    SIZES("jbmono-medium", term_ui), FACE("jbmono-extrabold-72", term_clk_72, 72),
    SIZES("grotesk-medium", bauh_ui),
    FACE("grotesk-bold-22", bauh_bold_22, 22), FACE("grotesk-bold-32", bauh_bold_32, 32),
    FACE("grotesk-bold-96", bauh_clk_96, 96), FACE("grotesk-bold-140", bauh_clk_140, 140),
    FACE("plexsans-medium-14", blue_sans_14, 14), FACE("plexsans-medium-16", blue_sans_16, 16),
    FACE("plexsans-medium-18", blue_sans_18, 18), FACE("plexsans-medium-20", blue_sans_20, 20),
    FACE("plexmono-regular-56", blue_clk_56, 56),
    SIZES("nunito-bold", stone_ui), FACE("nunito-extrabold-64", stone_clk_64, 64),
    SIZES("courier-regular", zine_ui),
    FACE("courier-bold-16", zine_bold_16, 16), FACE("courier-bold-20", zine_bold_20, 20),
    FACE("glitch-regular-26", zine_glitch_26, 26), FACE("courier-bold-50", zine_clk_50, 50),
};
#undef SIZES
#undef FACE
#define PUBLIC_COUNT (sizeof public_faces / sizeof *public_faces)
_Static_assert(PUBLIC_COUNT <= UINT8_MAX, "public face index");
/* Face objects are shared by ID and live as long as the labels and Indic registry. */
static lv_font_t public_font[PUBLIC_COUNT], public_ft[PUBLIC_COUNT];
static lv_font_t preview_font[PUBLIC_COUNT];

void theme_preview_fonts_release(void){
    memset(preview_font, 0, sizeof preview_font);
}
static lv_font_t lang_fonts[41];

bool theme_face_lookup(const char *id, theme_face_t *out){
    if(!strncmp(id, "base-", 5) || !strncmp(id, "user-", 5)){
        char *end;
        long px = strtol(id + 5, &end, 10);
        bool user = id[0] == 'u';
        if(*end || px < 10 || px > 40 || (px != 16 && theme_font_base(px) == theme_font_base(16)) ||
           (user && (px < 14 || px > 20))) return false;
        *out = (theme_face_t){.role = -1, .px = px, .chained = user};
        return true;
    }
    for(unsigned i = 0; i < PUBLIC_COUNT; i++) if(!strcmp(id, public_faces[i].id)){
        *out = (theme_face_t){.role = -1, .px = public_faces[i].px, .catalogue = i + 1};
        return true;
    }
    return false;
}

#ifdef DISKOS_HOST
static void theme_fonts_install(void){
    for(int r = 0; r < THEME_FONT_COUNT; r++) g_tfp[r] = theme_font_chain(g_def, r, &g_tf[r], &g_tf_ft[r]);
    /* a text size the theme's set lacks takes the theme's nearest own face: otherwise Default's face shows through
     * (the weather's "Fetching..." in Montserrat on a monospace theme) */
    static const theme_font_role_t GAP[][3] = { { THEME_FONT_UI_22, THEME_FONT_UI_24, THEME_FONT_UI_20 },
                                                { THEME_FONT_UI_10, THEME_FONT_UI_12, THEME_FONT_UI_14 } };
    if(g_def) for(unsigned i = 0; i < sizeof GAP / sizeof GAP[0]; i++)
        if(!g_tfp[GAP[i][0]]) g_tfp[GAP[i][0]] = g_tfp[GAP[i][1]] ? g_tfp[GAP[i][1]] : g_tfp[GAP[i][2]];
}
#endif
const theme_def_t *theme_def(void){ return theme_engine_previewing() ? NULL : g_def; }
int theme_screen_plain(unsigned which){
    const theme_engine_t *engine = theme_engine_active();
    return engine ? (engine->plain & which) != 0 : g_def && (g_def->plain & which) != 0;
}
static const theme_font_role_t UI_ROLES_DOWN[] = {
    THEME_FONT_UI_24, THEME_FONT_UI_20, THEME_FONT_UI_18,
    THEME_FONT_UI_16, THEME_FONT_UI_14, THEME_FONT_UI_12
};
#define UI_ROLES_N (sizeof UI_ROLES_DOWN / sizeof UI_ROLES_DOWN[0])

const lv_font_t *theme_font_smaller(const lv_font_t *f){   /* the theme's next smaller text face (NULL = none) */
    const theme_engine_t *engine = theme_engine_active();
    bool theme_faces = g_def || (engine && theme_engine_widget_pass(engine));
    if(!theme_faces || !f) return NULL;
    int h = lv_font_get_line_height(f);
    for(unsigned i = 0; i < UI_ROLES_N; i++){
        theme_font_role_t role = UI_ROLES_DOWN[i];
        const lv_font_t *sm = engine ? theme_font_fixed(role) : g_tfp[role];
        if(sm && lv_font_get_line_height(sm) < h) return sm;
    }
    return NULL;
}
/* A label still in one of Default's Montserrat text sizes, under a theme with its own faces: the theme's face at the
 * nearest role size (NULL = keep). Glyph-only labels are the caller's to skip (the icons live in Montserrat). */
const lv_font_t *theme_font_substitute(const lv_font_t *f){
    static const struct { int px; theme_font_role_t role; } sizes[] = {
        {12, THEME_FONT_UI_12}, {14, THEME_FONT_UI_14}, {16, THEME_FONT_UI_16},
        {18, THEME_FONT_UI_18}, {20, THEME_FONT_UI_20}, {22, THEME_FONT_UI_24},
        {24, THEME_FONT_UI_24}, {28, THEME_FONT_UI_24}, {32, THEME_FONT_UI_24},
        {36, THEME_FONT_UI_24}, {40, THEME_FONT_UI_24},
    };
    const theme_engine_t *engine = theme_engine_active();
    if((!g_def && !engine) || !f) return NULL;
    for(unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++){
        int px = sizes[i].px;
        if(engine){
            if(!(px <= 24 ? engine->substitute_base_faces : engine->large_text_ui_24)) continue;
            if(f == theme_font_base(px) || f == &lang_fonts[px]){
                const lv_font_t *replacement = theme_font_fixed(sizes[i].role);
                return replacement == f ? NULL : replacement;
            }
        } else if(f == theme_font_base(px)) return g_tfp[sizes[i].role];
    }
    return NULL;
}
const uint32_t *theme_fixed_palette(void){ return DEFAULT_DARK; }

theme_engine_t *theme_legacy_engine(disktheme_finding_t *error)
{
    theme_model_t m;
    char message[128];
    if(theme_model_load(THEME_CUSTOM_PATH, &m, message, sizeof message) != THEME_OK){
        *error = (disktheme_finding_t){.code = DT_E_FILE, .path = "diskos-custom-theme.json"};
        snprintf(error->message, sizeof error->message, "%s", message);
        return NULL;
    }
    size_t length;
    const void *bytes = theme_engine_builtin(0, &length);
    theme_engine_t *engine = theme_engine_read(bytes, length, true, DEFAULT_DARK, error);
    if(!engine) return NULL;
    for(int v = 0; v < 2; ++v)
        for(int r = 0; r < THEME_CLR_COUNT; ++r)
            if(theme_role_key(r)) engine->palette[v][r] = m.pal[v][r];
    engine->builtin = false;
    engine->id[0] = 0;
    snprintf(engine->name, sizeof engine->name, "%s", m.name);
    engine->author[0] = engine->description[0] = 0;
    engine->contrast[0] = engine->contrast[1] = 0;
    engine->fixed_accent = m.accent_fixed;
    engine->light_fit = 0;
    engine->rx_base = 1;
    return engine;
}

static const uint32_t *g_pal = DEFAULT_DARK;

static int g_variant;   /* 0 dark, 1 light */
static int g_outdoor;   /* Outdoor mode was on at startup */

/* Called once at startup, after the config is loaded and before any screen is built (a theme change re-launches
 * the UI, so the palette never changes under live objects). Outdoor mode forces the light variant. */
static void theme_install_lvgl(void);
static bool g_reader;     /* theme_init_reader: a second program that only shows the saved theme */
void theme_init(void){
    static const int text_px[] = {10,12,14,16,18,20,22,24,28,32,36,40};
    for(unsigned i = 0; i < sizeof text_px / sizeof text_px[0]; i++)
        indic_font_register(theme_font_base(text_px[i]), text_px[i]);
    int outdoor = cfg_get_int("outdoor", 0) == 1;
    g_outdoor = outdoor;
    int sel = cfg_get_int("theme_variant", 0);
    /* Auto: the variant for this hour once the clock is set, else the one Auto installed last */
    int last_auto = cfg_get_int("theme_auto_variant", 0) == 1;
    int light = sel == THEME_VARIANT_AUTO
              ? g_reader ? last_auto : theme_auto_variant_at(time(NULL), last_auto) : sel == 1;
    g_variant = (outdoor || light) ? 1 : 0;
    theme_selection_t selection = theme_selection_get();
    bool loaded = theme_selection_startup(&selection, &g_preset);
    g_custom_on = loaded && selection.source == THEME_LEGACY;
    int compiled = (unsigned)g_preset < THEME_PRESET_COUNT ? g_preset : 0;
    if(!loaded) g_preset = compiled = theme_engine_activate(compiled, DEFAULT_DARK);
#ifdef DISKOS_HOST
    g_def = theme_def_find(PRESETS[compiled].name);
    g_pal = g_variant ? PRESETS[compiled].light : PRESETS[compiled].dark;
#else
    g_pal = g_variant ? DEFAULT_LIGHT : DEFAULT_DARK;
#endif
    const theme_engine_t *engine = theme_engine_active();
    if(engine) g_pal = engine->palette[g_variant];
#ifdef DISKOS_HOST
    if(engine) g_def = NULL;
#endif
    g_traits = g_def ? g_def->traits : 0;
    if((engine && engine->background[g_variant] >= 0) ||
       (engine ? engine->texture : g_def ? g_def->texture : THEME_TEX_NONE) != THEME_TEX_NONE) g_traits |= 1u << THEME_TRAIT_DOT_GRID;   /* textured screens */
#ifdef DISKOS_HOST
    theme_fonts_install();
#endif
    theme_install_lvgl();
    /* remember the palette Auto actually installed (not Outdoor's forced light, not a refused palette's dark) */
    if(!g_reader && sel == THEME_VARIANT_AUTO && !g_outdoor &&
       g_variant == light && g_variant != last_auto)
        cfg_set_int("theme_auto_variant", g_variant);
}
void theme_init_reader(void){ g_reader = true; theme_selection_read_only(); theme_init(); }
int theme_variant(void){ return g_variant; }
int theme_auto_variant_at(time_t now, int last){
    if(now < THEME_AUTO_CLOCK_SET) return last ? 1 : 0;   /* clock not set yet: keep what Auto applied last */
    struct tm lt;
    if(!localtime_r(&now, &lt)) return last ? 1 : 0;
    return lt.tm_hour >= THEME_AUTO_LIGHT_FROM && lt.tm_hour < THEME_AUTO_LIGHT_UNTIL;
}
int theme_outdoor(void){ return g_outdoor; }
int theme_preset(void){ return g_preset; }
int theme_custom_active(void){ return g_custom_on; }
lv_color_t theme_preset_color(int preset, theme_color_role_t role){
    if(preset < 0 || preset >= THEME_PRESET_COUNT || (unsigned)role >= THEME_CLR_COUNT) return lv_color_hex(0xFF00FF);
    const theme_engine_t *engine = theme_engine_active();
    if(preset == g_preset && engine && engine->builtin) return lv_color_hex(engine->palette[g_variant][role]);
#ifdef DISKOS_HOST
    return lv_color_hex((g_variant ? PRESETS[preset].light : PRESETS[preset].dark)[role]);
#else
    if(preset == 0) return lv_color_hex((g_variant ? DEFAULT_LIGHT : DEFAULT_DARK)[role]);
    size_t length;
    const void *bytes = theme_engine_builtin(preset, &length);
    theme_engine_t *candidate = theme_engine_load(bytes, length, true, DEFAULT_DARK, NULL);
    uint32_t rgb = candidate ? candidate->palette[g_variant][role] : 0xFF00FF;
    theme_engine_discard(candidate);
    return lv_color_hex(rgb);
#endif
}

uint32_t theme_rgb(theme_color_role_t role){
    const uint32_t *palette = theme_engine_previewing() ? theme_engine_active()->palette[g_variant] : g_pal;
    return ((unsigned)role < THEME_CLR_COUNT) ? palette[role] : 0xFF00FFu;   /* magenta = a bug, never a silent black */
}
lv_color_t theme_color(theme_color_role_t role){ return lv_color_hex(theme_rgb(role)); }
lv_color_t theme_color_from_rgb(uint32_t rgb){ return lv_color_hex(rgb & 0xFFFFFFu); }

const lv_font_t *theme_font_base(int px){
    switch(px) {
    case 10: return &lv_font_montserrat_10;
    case 12: return &lv_font_montserrat_12;
    case 14: return &lv_font_montserrat_14;
    case 16: return &lv_font_montserrat_16;
    case 18: return &lv_font_montserrat_18;
    case 20: return &lv_font_montserrat_20;
    case 22: return &lv_font_montserrat_22;
    case 24: return &lv_font_montserrat_24;
    case 28: return &lv_font_montserrat_28;
    case 32: return &lv_font_montserrat_32;
    case 36: return &lv_font_montserrat_36;
    case 40: return &lv_font_montserrat_40;
    default: return &lv_font_montserrat_16;
    }
}
#ifdef DISKOS_HOST
int theme_trait(theme_trait_t t){
#else
int theme_grid_active(void){
    const theme_trait_t t = THEME_TRAIT_DOT_GRID;
#endif
    if(theme_engine_previewing()){
        const theme_engine_t *engine = theme_engine_active();
        return t == THEME_TRAIT_DOT_GRID && (engine->texture != THEME_TEX_NONE || engine->background[g_variant] >= 0);
    }
    return (unsigned)t < THEME_TRAIT_COUNT && (g_traits >> t & 1u);
}

/* flat list rows: no card, a hairline underneath, accent drill-down chevrons, and the pressed row as an accent-outlined
 * pill (assets/reference/something/library_dark.png). Default theme: nothing changes. */
void theme_settings_switch(lv_obj_t *sw){
    lv_obj_set_size(sw, 44, 24);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(sw, TC(CONTROL_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, ui_current_accent(), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, TC(CONTROL_KNOB), LV_PART_KNOB);
    lv_obj_set_style_opa(sw, LV_OPA_40, LV_STATE_DISABLED);
    kit_isolate(sw);
}

void theme_list_row(lv_obj_t *row){
    kit_tag_list_row(row);
    if(!row) return;
    const theme_engine_t *engine = theme_engine_active();
    lv_color_t chevron;
    if(engine && engine->controls.hairline_pill_row){
        theme_engine_style_widget(row, KIT_ROW, KIT_FILL_NONE);
        int role = engine->controls.drill_role;
        if(role == THEME_ENGINE_SCREEN) role = engine->controls.row_chevron_role;
        chevron = theme_engine_ink(role, ui_current_accent());
    } else if(theme_trait(THEME_TRAIT_FLAT_LISTS)){
        int h = lv_obj_get_style_height(row, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, LV_STATE_PRESSED);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, TC(BORDER), 0);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_FULL, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(row, 2, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, TC(ACCENT_PRIMARY), LV_STATE_PRESSED);
        lv_obj_set_style_radius(row, h > 0 ? h / 2 : 24, 0);
        chevron = TC(ACCENT_PRIMARY);
    } else return;
    uint32_t n = lv_obj_get_child_count(row);
    for(uint32_t i = 0; i < n; i++){
        lv_obj_t *c = lv_obj_get_child(row, (int32_t)i);
        if(lv_obj_check_type(c, &lv_label_class) && !strcmp(lv_label_get_text(c), LV_SYMBOL_RIGHT))
            lv_obj_set_style_text_color(c, chevron, 0);
    }
}
/* Case of one two-byte UTF-8 letter: Latin-1, Latin Extended-A and Cyrillic, the scripts of the UI languages and of
 * most tags. Every pair maps two bytes to two bytes, so a case change never changes the length. 0 = no other case. */
static unsigned case2(unsigned cp, int upper){
    if(upper){
        if(cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) return cp - 0x20;
        if(cp == 0xFF) return 0x178;
        if(cp >= 0x430 && cp <= 0x44F) return cp - 0x20;
        if(cp >= 0x450 && cp <= 0x45F) return cp - 0x50;
    } else {
        if(cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) return cp + 0x20;
        if(cp == 0x178) return 0xFF;
        if(cp >= 0x410 && cp <= 0x42F) return cp + 0x20;
        if(cp >= 0x400 && cp <= 0x40F) return cp + 0x50;
    }
    /* Latin Extended-A: upper/lower pairs, lower odd in 0100-0137 and 014A-0177, even in 0139-0148 and 0179-017E */
    int odd_lower = (cp >= 0x100 && cp <= 0x137) || (cp >= 0x14A && cp <= 0x177);
    int even_lower = (cp >= 0x139 && cp <= 0x148) || (cp >= 0x179 && cp <= 0x17E);
    if(cp == 0x130 || cp == 0x131) return 0;            /* dotted/dotless i are not a pair */
    if(odd_lower) return ((cp & 1) == (unsigned)upper) ? (upper ? cp - 1 : cp + 1) : 0;
    if(even_lower) return ((cp & 1) != (unsigned)upper) ? (upper ? cp - 1 : cp + 1) : 0;
    return 0;
}
static char *theme_case_copy(char *dst, int cap, const char *src, int upper){
    if(!dst || cap <= 0) return dst;
    int n = 0;
    if(src) while(src[n]){
        unsigned char c = (unsigned char)src[n];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        for(int k = 1; k < len; k++)                   /* malformed (a missing or wrong continuation byte, or the */
            if(((unsigned char)src[n + k] & 0xC0) != 0x80){ len = 1; break; }   /* string ends early): one byte */
        if(n + len > cap - 1) break;                   /* would not fit whole: stop at the character boundary */
        for(int k = 0; k < len && src[n + k]; k++) dst[n + k] = src[n + k];
        if(len == 1 && upper && c >= 'a' && c <= 'z') dst[n] = (char)(c - 32);
        else if(len == 1 && !upper && c >= 'A' && c <= 'Z') dst[n] = (char)(c + 32);
        else if(len == 2){
            unsigned cp = ((c & 0x1F) << 6) | ((unsigned char)src[n + 1] & 0x3F);
            unsigned to = case2(cp, upper);
            if(to){ dst[n] = (char)(0xC0 | (to >> 6)); dst[n + 1] = (char)(0x80 | (to & 0x3F)); }
        }
        n += len;
    }
    dst[n] = 0;
    return dst;
}
char *theme_upper(char *dst, int cap, const char *src){ return theme_case_copy(dst, cap, src, 1); }
char *theme_lower(char *dst, int cap, const char *src){ return theme_case_copy(dst, cap, src, 0); }
static theme_case_t active_case(void){
    const theme_engine_t *engine = theme_engine_active();
    return engine ? engine->text_case : g_def ? g_def->title_case : THEME_CASE_KEEP;
}
void theme_case_text(lv_obj_t *label, const char *text){   /* the theme's case only (dates, captions) */
    if(!label) return;
    theme_case_t c = active_case();
    char buf[160];
    if(c == THEME_CASE_UPPER) theme_upper(buf, sizeof buf, text);
    else if(c == THEME_CASE_LOWER) theme_lower(buf, sizeof buf, text);
    else lv_snprintf(buf, sizeof buf, "%s", text ? text : "");
    lv_label_set_text(label, buf);
}
/* Dynamic page titles use the same case/form and shared fit as initial titles. */
#define TITLE_STEPPED THEME_TITLE_STEPPED
const char theme_title_tag = 0;
/* a title's next smaller face: a display-face theme steps inside its own face first (HEADER_SM), so titles don't
 * mix two families, then down the theme's text faces */
const lv_font_t *theme_title_smaller(const lv_font_t *f){
    const lv_font_t *hf = theme_font(THEME_FONT_HEADER), *hsm = g_def ? g_tfp[THEME_FONT_HEADER_SM] : NULL;
    if(f == hf && hsm && lv_font_get_line_height(hsm) < lv_font_get_line_height(hf)) return hsm;
    return theme_font_smaller(f);
}
void theme_title_text(lv_obj_t *label, const char *text){
    if(!label) return;
    theme_case_t c = active_case();
    char buf[160];
    if(c == THEME_CASE_UPPER) theme_upper(buf, sizeof buf, text);
    else if(c == THEME_CASE_LOWER) theme_lower(buf, sizeof buf, text);
    else lv_snprintf(buf, sizeof buf, "%s", text ? text : "");
    if(theme_kit()->title) theme_kit()->title(label, buf);
    else lv_label_set_text(label, buf);
    const theme_engine_t *engine = theme_engine_active();
    if(engine && lv_obj_get_user_data(label) != (void *)&theme_title_tag){
        if(engine->other_title_role != THEME_ENGINE_SCREEN)
            lv_obj_set_style_text_color(label, theme_engine_ink(engine->other_title_role, TC(ACCENT_PRIMARY)), 0);
        if(engine->other_title_tracking) lv_obj_set_style_text_letter_space(label, engine->other_title_tracking, 0);
    }
    ui_title_source_changed(label);
    if(lv_obj_get_user_data(label) == (void *)&theme_title_tag) ui_headers_fit(lv_obj_get_parent(label));
}

/* dot grid: one 2x2 dot every 12 px, DOT_GRID on CANVAS, pre-rendered ONCE as a full 360x360 image (a single blit
 * per redraw; tiling a small image would cost ~900 blits on this GPU-less CPU). Built on first use, never freed. */
#define GRID_W 360
#define GRID_H 360
static lv_image_dsc_t g_grid_img, preview_grid;
static bool preview_texture_failed;

bool theme_preview_texture_ok(void)
{
    return !preview_texture_failed;
}

void theme_preview_texture_release(void){
    preview_texture_failed = false;
    if(!preview_grid.data) return;
    lv_image_cache_drop(&preview_grid);
    disktheme_budget_free((void *)preview_grid.data);
    preview_grid = (lv_image_dsc_t){0};
}
static uint32_t mix(uint32_t a, uint32_t b, int k){   /* a -> b by k/256 */
    uint32_t o = 0;
    for(int sh = 0; sh <= 16; sh += 8){ int ca = a >> sh & 255, cb = b >> sh & 255; o |= (uint32_t)(ca + (cb - ca) * k / 256) << sh; }
    return o;
}

enum { BEZEL_TICKS = 60, BEZEL_MASK_SIDE = 12 };
static lv_area_t bezel_bounds[BEZEL_TICKS];
static lv_image_dsc_t bezel_masks[BEZEL_TICKS];
static LV_ATTRIBUTE_MEM_ALIGN uint8_t bezel_pixels[BEZEL_TICKS][BEZEL_MASK_SIDE * BEZEL_MASK_SIDE];

static int bezel_tick(int x, int y){
    int dx = x - 180, dy = y - 180, r2 = dx * dx + dy * dy;
    if(r2 < 166 * 166 || r2 > 176 * 176) return -1;
    double a = __builtin_atan2(dy, dx) * 60.0 / 6.283185307179586;
    int m = (int)__builtin_floor(a + 0.5);
    bool major = m % 5 == 0;
    if(!major && r2 < 170 * 170) return -1;
    double half = (major ? 0.9 : 0.5) / 2.0 * 60.0 / (6.283185307179586 * 171);
    return a - m > -half && a - m < half ? (m + BEZEL_TICKS) % BEZEL_TICKS : -1;
}

static void bezel_prepare(void){
    if(bezel_masks[0].data) return;
    for(int i = 0; i < BEZEL_TICKS; i++)
        bezel_bounds[i] = (lv_area_t){GRID_W, GRID_H, -1, -1};
    for(int y = 4; y <= 356; y++) for(int x = 4; x <= 356; x++){
        int i = bezel_tick(x, y);
        if(i < 0) continue;
        lv_area_t *a = &bezel_bounds[i];
        a->x1 = LV_MIN(a->x1, x);
        a->y1 = LV_MIN(a->y1, y);
        a->x2 = LV_MAX(a->x2, x);
        a->y2 = LV_MAX(a->y2, y);
    }
    for(int i = 0; i < BEZEL_TICKS; i++){
        const lv_area_t *a = &bezel_bounds[i];
        int w = lv_area_get_width(a), h = lv_area_get_height(a);
        int stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_A8);
        for(int y = 0; y < h; y++) for(int x = 0; x < w; x++)
            if(bezel_tick(a->x1 + x, a->y1 + y) == i)
                bezel_pixels[i][y * stride + x] = LV_OPA_COVER;
        bezel_masks[i] = (lv_image_dsc_t){
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8,
                       .w = w, .h = h, .stride = stride},
            .data_size = stride * h, .data = bezel_pixels[i]
        };
    }
}

/* Queue the marks immediately after the canvas fill, below the border and children. */
static void bezel_draw(lv_event_t *e){
    lv_draw_fill_dsc_t *fill = lv_draw_task_get_fill_dsc(lv_event_get_draw_task(e));
    if(!fill || fill->base.part != LV_PART_MAIN) return;
    lv_obj_t *root = fill->base.obj;
    lv_layer_t *layer = fill->base.layer;
    lv_area_t page, canvas, visible, clip = layer->_clip_area;
    lv_obj_get_coords(root, &page);
    if(!lv_area_intersect(&visible, &clip, &page)) return;
    layer->_clip_area = visible;
    lv_obj_get_coords(lv_obj_get_screen(root), &canvas);
    lv_draw_image_dsc_t draw;
    lv_draw_image_dsc_init(&draw);
    draw.recolor = lv_color_hex((uint32_t)(uintptr_t)lv_event_get_user_data(e));
    draw.opa = fill->opa;
    for(int i = 0; i < BEZEL_TICKS; i++){
        lv_area_t a = bezel_bounds[i];
        lv_area_move(&a, canvas.x1, canvas.y1);
        if(!lv_area_intersect(&visible, &a, &layer->_clip_area)) continue;
        draw.src = &bezel_masks[i];
        lv_draw_image(layer, &draw, &a);
    }
    layer->_clip_area = clip;
}

bool theme_screen_no_bezel(lv_obj_t *root){
    if(!lv_obj_remove_event_cb(root, bezel_draw)) return false;
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    lv_obj_invalidate(root);
    return true;
}

/* one texel of the active theme's background texture (the texture colour is DOT_GRID) */
static uint32_t texel(int x, int y, uint32_t bg, uint32_t tx, uint32_t ink){
    const theme_engine_t *engine = theme_engine_active();
    switch(engine ? engine->texture : g_def ? g_def->texture : THEME_TEX_NONE){
    case THEME_TEX_DOTS:      return (x % 12 >= 5 && x % 12 < 7 && y % 12 >= 5 && y % 12 < 7) ? tx : bg;
    case THEME_TEX_GRID:      /* drafting paper: a fine line every 12 px, a rule in the drawing ink every 60 */
        if(x % 60 == 0 || y % 60 == 0) return mix(bg, ink, 72);
        return (x % 12 == 0 || y % 12 == 0) ? tx : bg;
    case THEME_TEX_SCANLINES: return (y % 3 == 0) ? tx : bg;
    case THEME_TEX_PAPER: {   /* photocopy grain: sparse deterministic speckle */
        uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; h ^= h >> 16;
        return (h & 1023) < 22 ? tx : bg; }
    default: return bg;
    }
}
void theme_screen_bg(lv_obj_t *root){
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    theme_screen_no_bezel(root);
    if(lv_obj_get_style_bg_image_src(root, 0)) lv_obj_set_style_bg_image_src(root, NULL, 0);
    if(!theme_trait(THEME_TRAIT_DOT_GRID)) return;
    const theme_engine_t *engine = theme_engine_active();
    int asset = engine ? engine->background[g_variant] : -1;
    if(asset >= 0) {
        lv_obj_set_style_bg_image_src(root, &engine->images[asset], 0);
        return;
    }
    if((engine ? engine->texture : g_def ? g_def->texture : THEME_TEX_NONE) == THEME_TEX_BEZEL){
        bezel_prepare();
        lv_obj_add_flag(root, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
        lv_obj_add_event_cb(root, bezel_draw, LV_EVENT_DRAW_TASK_ADDED,
                            (void *)(uintptr_t)theme_rgb(THEME_CLR_DOT_GRID));
        return;
    }
    bool preview = theme_engine_previewing();
    lv_image_dsc_t *image = preview ? &preview_grid : &g_grid_img;
    if(!image->data){
        uint8_t *pixels = preview ? disktheme_budget_alloc(theme_engine_budget(), GRID_W * GRID_H * 4)
                                  : malloc(GRID_W * GRID_H * 4);
        if (!pixels) {
            if (preview) preview_texture_failed = true;
            return;
        }
        uint32_t bg = theme_rgb(THEME_CLR_CANVAS), dot = theme_rgb(THEME_CLR_DOT_GRID), ink = theme_rgb(THEME_CLR_DECOR_2);
        for(int y = 0; y < GRID_H; y++) for(int x = 0; x < GRID_W; x++){
            uint32_t c = texel(x, y, bg, dot, ink);
            uint8_t *p = pixels + (y * GRID_W + x) * 4;
            p[0] = c & 255; p[1] = c >> 8 & 255; p[2] = c >> 16 & 255; p[3] = 255;
        }
        *image = (lv_image_dsc_t){
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_XRGB8888,
                       .w = GRID_W, .h = GRID_H, .stride = GRID_W * 4},
            .data_size = GRID_W * GRID_H * 4, .data = pixels
        };
    }
    lv_obj_set_style_bg_image_src(root, image, 0);
}

void theme_screen_solid(lv_obj_t *root){
    if(!root) return;
    theme_screen_no_bezel(root);
    lv_obj_set_style_bg_image_src(root, NULL, 0);
}

/* Font size (Settings > Display > Screen, stock's Small / Medium / Large): body text roles move one rung where the
 * fixed-height layouts fit. Large keeps UI_12/UI_14 and USER_14/USER_16 at Medium: enlarging those clips Home
 * controls or overlaps Now Playing metadata. Titles, clocks and display sizes stay fixed. Read once at startup. */
int theme_font_size(void){
    static int v = -1;
    if(v < 0){ v = cfg_get_int("font_size", 1); if(v < 0 || v > 2) v = 1; }
    return v;
}
static theme_font_role_t sized_role(theme_font_role_t r){
    static const signed char STEP[THEME_FONT_COUNT][2] = {   /* {Small, Large} replacement, 0 = unchanged */
        [THEME_FONT_UI_14] = { THEME_FONT_UI_12, 0 },
        [THEME_FONT_UI_16] = { THEME_FONT_UI_14, THEME_FONT_UI_18 },
        [THEME_FONT_UI_18] = { THEME_FONT_UI_16, THEME_FONT_UI_20 },
        [THEME_FONT_UI_20] = { THEME_FONT_UI_18, 0 },
        [THEME_FONT_USER_16] = { THEME_FONT_USER_14, 0 },
        [THEME_FONT_USER_18] = { THEME_FONT_USER_16, THEME_FONT_USER_20 },
        [THEME_FONT_USER_20] = { THEME_FONT_USER_18, 0 },
        [THEME_FONT_USER_14] = { 0, 0 } };
    int sz = theme_font_size();
    if(sz == 1 || (unsigned)r >= THEME_FONT_COUNT) return r;
    int n = STEP[r][sz == 0 ? 0 : 1];
    return n ? (theme_font_role_t)n : r;
}
/* Default theme, a language that is not English: Montserrat has neither accents nor Cyrillic nor CJK, so its text
 * sizes get the same fallback chain the user-text fonts use (mutable copies; .fallback cannot be set on the const ones) */
static const lv_font_t *lang_font(int px, const lv_font_t *base){
    lv_font_t *font = &lang_fonts[px];
    if(!font->get_glyph_dsc) {
        *font = *base;
        font->fallback = ui_font_cjk(px);
        indic_font_register(font, px);
    }
    return font;
}
const lv_font_t *theme_face_font(theme_face_t face, bool force_chain){
    if(face.catalogue){
        unsigned i = face.catalogue - 1;
        if(theme_engine_previewing()){
            lv_font_t *font = &preview_font[i];
            if(!font->get_glyph_dsc){
                *font = *public_faces[i].face;
                font->fallback = theme_font_base(face.px);
            }
            return font;
        }
        if(!public_font[i].get_glyph_dsc)
            chain_face(public_faces[i].face, face.px, &public_font[i], &public_ft[i]);
        return &public_font[i];
    }
    if(theme_engine_previewing()) return theme_font_base(face.px);
    if(force_chain || face.chained) return ui_font_cjk(face.px);
    const lv_font_t *base = theme_font_base(face.px);
    return i18n_needs_fallback_font() ? lang_font(face.px, base) : base;
}
const lv_font_t *theme_engine_font(theme_face_t face){
    return face.role >= 0 ? theme_font(face.role) : theme_face_font(face, false);
}
static const lv_font_t *font_unsized(theme_font_role_t role){
    const theme_engine_t *engine = theme_engine_active();
    if(engine && (unsigned)role < THEME_FONT_ICON_20) return theme_face_font(engine->faces[role], false);
    if((unsigned)role < THEME_FONT_COUNT && g_tfp[role]) return g_tfp[role];
    if(i18n_needs_fallback_font()){
        switch(role){
        case THEME_FONT_UI_10: return lang_font(10, &lv_font_montserrat_10);
        case THEME_FONT_UI_12: return lang_font(12, &lv_font_montserrat_12);
        case THEME_FONT_UI_14: return lang_font(14, &lv_font_montserrat_14);
        case THEME_FONT_UI_16: return lang_font(16, &lv_font_montserrat_16);
        case THEME_FONT_UI_18: return lang_font(18, &lv_font_montserrat_18);
        case THEME_FONT_UI_20: return lang_font(20, &lv_font_montserrat_20);
        case THEME_FONT_UI_22: return lang_font(22, &lv_font_montserrat_22);
        case THEME_FONT_UI_24: return lang_font(24, &lv_font_montserrat_24);
        case THEME_FONT_UI_28: return lang_font(28, &lv_font_montserrat_28);
        case THEME_FONT_UI_32: return lang_font(32, &lv_font_montserrat_32);
        case THEME_FONT_UI_36: return lang_font(36, &lv_font_montserrat_36);
        case THEME_FONT_UI_40: return lang_font(40, &lv_font_montserrat_40);
        case THEME_FONT_CLOCK: return lang_font(28, &lv_font_montserrat_28);
        case THEME_FONT_SAVER_CLOCK: return lang_font(40, &lv_font_montserrat_40);
        case THEME_FONT_DATE: return lang_font(14, &lv_font_montserrat_14);
        default: break;
        }
    }
    switch(role){
    case THEME_FONT_UI_10: return &lv_font_montserrat_10;
    case THEME_FONT_UI_12: return &lv_font_montserrat_12;
    case THEME_FONT_UI_14: return &lv_font_montserrat_14;
    case THEME_FONT_UI_16: return &lv_font_montserrat_16;
    case THEME_FONT_UI_18: return &lv_font_montserrat_18;
    case THEME_FONT_UI_20: return &lv_font_montserrat_20;
    case THEME_FONT_UI_22: return &lv_font_montserrat_22;
    case THEME_FONT_UI_24: return &lv_font_montserrat_24;
    case THEME_FONT_UI_28: return &lv_font_montserrat_28;
    case THEME_FONT_UI_32: return &lv_font_montserrat_32;
    case THEME_FONT_UI_36: return &lv_font_montserrat_36;
    case THEME_FONT_UI_40: return &lv_font_montserrat_40;
    case THEME_FONT_USER_14: return ui_font_cjk(14);
    case THEME_FONT_USER_16: return ui_font_cjk(16);
    case THEME_FONT_USER_18: return ui_font_cjk(18);
    case THEME_FONT_USER_20: return ui_font_cjk(20);
    case THEME_FONT_HEADER: return ui_font_cjk(18);
    case THEME_FONT_HEADER_SM: return ui_font_cjk(16);
    case THEME_FONT_CLOCK: return &lv_font_montserrat_28;
    case THEME_FONT_SAVER_CLOCK: return &lv_font_montserrat_40;
    case THEME_FONT_DATE: return &lv_font_montserrat_14;
    case THEME_FONT_ICON_20: return &font_icons_20;
    case THEME_FONT_ICON_28: return &font_icons_28;
    default: return &lv_font_montserrat_16;
    }
}

const lv_font_t *theme_font(theme_font_role_t role){ return font_unsized(sized_role(role)); }
static int text_w(const char *t, const lv_font_t *f, int ls){
    lv_point_t sz; indic_text_get_size(&sz, t, f, ls, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE); return sz.x;
}
static int32_t one_line_height(lv_obj_t *l){
    /* LVGL sets the outer height; the font line must fit inside the style insets. */
    return lv_font_get_line_height(lv_obj_get_style_text_font(l, LV_PART_MAIN)) +
           lv_obj_get_style_space_top(l, LV_PART_MAIN) +
           lv_obj_get_style_space_bottom(l, LV_PART_MAIN);
}
static void one_line_cb(lv_event_t *e){
    lv_obj_t *l = lv_event_get_target(e);
    if(lv_label_get_long_mode(l) != LV_LABEL_LONG_DOT) return;
    int32_t h = one_line_height(l);
    if(lv_obj_get_style_height(l, 0) != h) lv_obj_set_height(l, h);   /* equal: no restyle, so no loop */
}
void theme_font_ink(const lv_font_t *f, int *top, int *bottom){
    static struct { const lv_font_t *f; int top, bottom; } cache[16];
    static unsigned next;
    for(unsigned i = 0; i < sizeof cache / sizeof cache[0]; i++)
        if(cache[i].f == f){ *top = cache[i].top; *bottom = cache[i].bottom; return; }
    static const uint32_t SAMPLE[] = { 0xC5, 0xC9, 0xD6, 0xC7, 'g', 'j', 'p', 'q', 'y',   /* accented capitals, descenders */
                                       0x419, 0x414, 0x401, 0x429, 0x443 };            /* Cyrillic capitals and descenders */
    int base = lv_font_get_line_height(f) - f->base_line, t = base, b = base;
    for(unsigned i = 0; i < sizeof SAMPLE / sizeof SAMPLE[0]; i++){
        lv_font_glyph_dsc_t g;
        if(!lv_font_get_glyph_dsc(f, &g, SAMPLE[i], 0)) continue;
        int gt = base - g.ofs_y - g.box_h, gb = base - g.ofs_y;
        if(gt < t) t = gt;
        if(gb > b) b = gb;
    }
    unsigned k = next++ % (sizeof cache / sizeof cache[0]);
    cache[k].f = f; cache[k].top = t; cache[k].bottom = b;
    *top = t; *bottom = b;
}
int theme_stack_y(const lv_font_t *top_font, int top_y, const lv_font_t *sub_font, int min_y){
    int t1, b1, t2, b2;
    theme_font_ink(top_font, &t1, &b1);
    theme_font_ink(sub_font, &t2, &b2);
    int y = top_y + b1 - t2 + 1;          /* one clear pixel between the deepest descender and the tallest accent */
    return y > min_y ? y : min_y;
}
/* Cheap to repeat on a rebound row: the mode and the hook are set once. */
void theme_label_one_line(lv_obj_t *l){
    if(lv_label_get_long_mode(l) != LV_LABEL_LONG_DOT) lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    int hooked = 0;
    for(uint32_t i = 0, n = lv_obj_get_event_count(l); i < n && !hooked; i++)
        hooked = lv_event_dsc_get_cb(lv_obj_get_event_dsc(l, i)) == one_line_cb;
    if(!hooked) lv_obj_add_event_cb(l, one_line_cb, LV_EVENT_STYLE_CHANGED, NULL);
    int32_t h = one_line_height(l);
    if(lv_obj_get_style_height(l, 0) != h) lv_obj_set_height(l, h);
}
void theme_label_cut(lv_obj_t *l, const char *text, int maxw){
    static const char dots[] = "...";
    const lv_font_t *f = lv_obj_get_style_text_font(l, 0);
    int ls = lv_obj_get_style_text_letter_space(l, 0);
    size_t len = strcspn(text, "\r\n");
    if(!text[len] && text_w(text, f, ls) <= maxw){
        if(text != lv_label_get_text(l)) lv_label_set_text(l, text);
        return;
    }
    if(text_w(dots, f, ls) > maxw){
        lv_label_set_text(l, "");
        return;
    }

    char small[132];
    char *out = len <= sizeof small - sizeof dots ? small : malloc(len + sizeof dots);
    if(!out){
        lv_label_set_text(l, dots);
        return;
    }

    /* Test a prefix ending at a character boundary in the original text. */
    size_t lo = 1, hi = len, best = 0;
    while(lo <= hi){
        size_t mid = lo + (hi - lo) / 2;
        size_t n = mid;
        while(n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
        while(n > 0 && text[n - 1] == ' ') n--;
        memcpy(out, text, n);
        memcpy(out + n, dots, sizeof dots);
        if(text_w(out, f, ls) <= maxw){
            best = n;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    memcpy(out, text, best);
    memcpy(out + best, dots, sizeof dots);
    lv_label_set_text(l, out);
    if(out != small) free(out);
}
static const lv_font_t *label_fit_font(const char *text, const lv_font_t *f, int maxw, int ls){
    /* Step through the active faces at their design sizes, measuring before restyling. */
    for(unsigned i = 0; i < UI_ROLES_N && text_w(text, f, ls) > maxw; i++){
        const lv_font_t *s = theme_font_fixed(UI_ROLES_DOWN[i]);
        if(s && lv_font_get_line_height(s) < lv_font_get_line_height(f)) f = s;
    }
    return f;
}
static void label_fit(lv_obj_t *l, const char *text, const lv_font_t *font, int maxw, bool relax_tracking){
    int ls = lv_obj_get_style_text_letter_space(l, 0);
    const lv_font_t *f = label_fit_font(text, font, maxw, ls);
    if(relax_tracking && ls > 0 && !strpbrk(text, "\r\n") && text_w(text, f, ls) > maxw){
        const lv_font_t *plain = label_fit_font(text, font, maxw, 0);
        if(text_w(text, plain, 0) <= maxw){
            lv_obj_set_style_text_letter_space(l, 0, 0);
            f = plain;
        }
    }
    lv_obj_set_style_text_font(l, f, 0);
    theme_label_cut(l, text, maxw);
}
void theme_label_fit(lv_obj_t *l, const char *text, const lv_font_t *f, int maxw){
    label_fit(l, text, f, maxw, false);
}
void theme_label_fit_relax_tracking(lv_obj_t *l, const char *text, const lv_font_t *f, int maxw){
    label_fit(l, text, f, maxw, true);
}
/* The active theme's face for a role at its design size: ignores the Font Size setting (Small/Large), for surfaces
 * that lay out against fixed pixel sizes (the custom saver overlay). */
const lv_font_t *theme_font_fixed(theme_font_role_t role){ return font_unsized(role); }

/* WCAG 2 relative luminance / contrast */
static float lin(unsigned c){ float v = c / 255.0f; return v <= 0.03928f ? v / 12.92f : __builtin_powf((v + 0.055f) / 1.055f, 2.4f); }
static float lum(uint32_t rgb){ return 0.2126f * lin(rgb >> 16 & 255) + 0.7152f * lin(rgb >> 8 & 255) + 0.0722f * lin(rgb & 255); }
static float contrast(uint32_t a, uint32_t b){ float x = lum(a), y = lum(b); return x > y ? (x + 0.05f) / (y + 0.05f) : (y + 0.05f) / (x + 0.05f); }
/* The canvas every screen root paints (theme_screen_bg) is dark when its luminance is below the point where white and
 * black give equal contrast, sqrt(1.05 * 0.05) - 0.05 = 0.1791 (interactive Back: a light edge line on dark canvases, a
 * soft shadow on light ones; custom themes follow the same rule). */
int theme_canvas_dark(void){ return lum(lv_color_to_u32(TC(CANVAS)) & 0xFFFFFFu) < 0.1791f; }
/* The interactive Back's edge colour: a white line and glow on a dark canvas, a black shadow on a light one */
lv_color_t theme_back_edge_color(int dark){ return dark ? lv_color_white() : lv_color_black(); }

/* Text on a fill of `bg`: keep the palette's ON_ACCENT at 4.5:1 for small button labels, else
 * black or white, whichever reads better
 * (Default dark passes album/user accents through unchecked, and a light one under white text is unreadable) */
lv_color_t theme_on_color(lv_color_t bg){
    uint32_t b = lv_color_to_u32(bg) & 0xFFFFFFu, on = theme_rgb(THEME_CLR_ON_ACCENT) & 0xFFFFFFu;
    if(contrast(on, b) >= 4.5f) return lv_color_hex(on);
    return lv_color_hex(contrast(0x000000u, b) >= contrast(0xFFFFFFu, b) ? 0x000000u : 0xFFFFFFu);
}
/* The album-art accent is fitted (and cached per song) for the default DARK surfaces. Default dark returns it
 * unchanged (the shipped look). Every other palette moves it in small steps, keeping its hue - toward white on a dark
 * palette, toward black on a light one - until it reads at 4.5:1 on the canvas and on surfaces AND glyphs drawn on it
 * (ON_ACCENT) read at 3:1. Both ends always pass (white on dark surfaces with black ON_ACCENT, black on light ones
 * with white ON_ACCENT), so the loop ends. */
lv_color_t theme_accent_from_rgb(uint32_t rgb){
    rgb &= 0xFFFFFFu;
    const theme_engine_t *engine = theme_engine_active();
    if(engine ? engine->fixed_accent : g_def && g_def->fixed_accent)
        return lv_color_hex(theme_rgb(THEME_CLR_ACCENT_PRIMARY));                  /* the theme's one accent */
    if(!g_variant && (engine ? engine->light_fit : g_preset == 0)) return lv_color_hex(rgb);
    uint32_t bg1 = theme_rgb(THEME_CLR_CANVAS), bg2 = theme_rgb(THEME_CLR_SURFACE), on = theme_rgb(THEME_CLR_ON_ACCENT);
    int lighten = !g_variant;
    float r = (float)(rgb >> 16 & 255), g = (float)(rgb >> 8 & 255), b = (float)(rgb & 255);
    uint32_t c = rgb;
    for(int i = 0; i < 200; i++){
        c = ((uint32_t)(r + 0.5f) << 16) | ((uint32_t)(g + 0.5f) << 8) | (uint32_t)(b + 0.5f);
        if(contrast(c, bg1) >= 4.5f && contrast(c, bg2) >= 4.5f && contrast(c, on) >= 3.0f) break;
        if(lighten){ r += (255.0f - r) * 0.05f; g += (255.0f - g) * 0.05f; b += (255.0f - b) * 0.05f; }
        else       { r *= 0.95f; g *= 0.95f; b *= 0.95f; }
    }
    return lv_color_hex(c);
}

/* a generated accent (the no-art fallback hue), fitted like an album accent */
lv_color_t theme_accent_from_hsv(uint16_t h, uint8_t s, uint8_t v){
    lv_color_t c = lv_color_hsv_to_rgb(h, s, v);
    return theme_accent_from_rgb(((uint32_t)c.red << 16) | ((uint32_t)c.green << 8) | c.blue);
}

/* ---- LVGL's built-in theme ---------------------------------------------------------------------------------------
 * LVGL styles every widget with its default theme before the app touches it. Screens that do not restyle a widget
 * (switches, the text-entry cursor/placeholder, plain buttons) would keep LVGL's own colours in every palette, so an
 * overlay theme on top of it re-colours exactly those parts from roles. It also sets a chained inherited font on
 * screen roots. Sizes, radii and animations stay LVGL's; screen-local styles still win. */
static lv_theme_t g_lv_overlay;
static lv_style_t st_sw_main, st_sw_on, st_sw_knob, st_ta_cursor, st_ta_placeholder, st_btn, st_btn_checked,
                  st_primary_bg, st_arc_track, st_arc_indic, st_screen_font;
static void overlay_apply(lv_theme_t *th, lv_obj_t *obj){
    (void)th;
    if(!lv_obj_get_parent(obj)) lv_obj_add_style(obj, &st_screen_font, 0);
#if LV_USE_SWITCH
    if(lv_obj_check_type(obj, &lv_switch_class)){
        lv_obj_add_style(obj, &st_sw_main, 0);
        lv_obj_add_style(obj, &st_sw_on, LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_add_style(obj, &st_sw_knob, LV_PART_KNOB);
        return;
    }
#endif
#if LV_USE_TEXTAREA
    if(lv_obj_check_type(obj, &lv_textarea_class)){
        lv_obj_add_style(obj, &st_ta_cursor, LV_PART_CURSOR | LV_STATE_FOCUSED);
        lv_obj_add_style(obj, &st_ta_placeholder, LV_PART_TEXTAREA_PLACEHOLDER);
        return;
    }
#endif
    if(lv_obj_check_type(obj, &lv_button_class)){
        lv_obj_add_style(obj, &st_btn, 0);
        lv_obj_add_style(obj, &st_btn_checked, LV_STATE_CHECKED);
        return;
    }
#if LV_USE_SLIDER
    if(lv_obj_check_type(obj, &lv_slider_class) || lv_obj_check_type(obj, &lv_bar_class)){
        lv_obj_add_style(obj, &st_primary_bg, 0);                   /* LVGL draws the track at 20% of this */
        lv_obj_add_style(obj, &st_primary_bg, LV_PART_INDICATOR);
        lv_obj_add_style(obj, &st_primary_bg, LV_PART_KNOB);
        return;
    }
#endif
#if LV_USE_ARC
    if(lv_obj_check_type(obj, &lv_arc_class)){
        lv_obj_add_style(obj, &st_arc_track, 0);
        lv_obj_add_style(obj, &st_arc_indic, LV_PART_INDICATOR);
        lv_obj_add_style(obj, &st_primary_bg, LV_PART_KNOB);
    }
#endif
    /* Not colours, so not roles: LVGL's pressed (darken 35/255) and disabled (50% toward grey) filters shade
     * whatever role colour is underneath, in every palette. Focus-key/edited outlines need a keypad or encoder,
     * which this UI never attaches. */
}
static void theme_install_lvgl(void){
    lv_display_t *d = lv_display_get_default();
    lv_theme_t *base = d ? lv_display_get_theme(d) : NULL;
    static int installed;
    if(!base || installed) return;     /* one-shot: a theme change re-launches the UI, so styles never go stale */
    installed = 1;
    lv_style_init(&st_sw_main);        lv_style_set_bg_color(&st_sw_main, TC(SWITCH_OFF));
    lv_style_init(&st_sw_on);          lv_style_set_bg_color(&st_sw_on, TC(SWITCH_ON));
    lv_style_init(&st_sw_knob);        lv_style_set_bg_color(&st_sw_knob, TC(SWITCH_KNOB));
    lv_style_init(&st_ta_cursor);      lv_style_set_border_color(&st_ta_cursor, TC(INPUT_CURSOR));
    lv_style_init(&st_ta_placeholder); lv_style_set_text_color(&st_ta_placeholder, TC(INPUT_PLACEHOLDER));
    lv_style_init(&st_btn);
    lv_style_set_bg_color(&st_btn, TC(ACTION_SURFACE));
    lv_style_set_text_color(&st_btn, TC(ON_ACTION));
    lv_style_set_shadow_color(&st_btn, TC(ACTION_SHADOW));
    lv_style_init(&st_btn_checked);
    lv_style_set_bg_color(&st_btn_checked, TC(WIDGET_PRIMARY));
    lv_style_set_text_color(&st_btn_checked, TC(WIDGET_PRIMARY));
    lv_style_init(&st_primary_bg);     lv_style_set_bg_color(&st_primary_bg, TC(WIDGET_PRIMARY));
    lv_style_init(&st_arc_track);      lv_style_set_arc_color(&st_arc_track, TC(WIDGET_TRACK));
    lv_style_init(&st_arc_indic);      lv_style_set_arc_color(&st_arc_indic, TC(WIDGET_PRIMARY));
    lv_style_init(&st_screen_font);
    lv_style_set_text_font(&st_screen_font, ui_font_cjk(16));
    g_lv_overlay = *base;
    g_lv_overlay.font_normal = ui_font_cjk(16);
    lv_theme_set_parent(&g_lv_overlay, base);
    lv_theme_set_apply_cb(&g_lv_overlay, overlay_apply);
    lv_display_set_theme(d, &g_lv_overlay);
    lv_obj_set_style_text_font(lv_layer_top(), ui_font_cjk(16), 0);
    lv_obj_set_style_text_font(lv_layer_sys(), ui_font_cjk(16), 0);
    lv_obj_set_style_text_font(lv_screen_active(), ui_font_cjk(16), 0);
}

/* the active preset's component kit (theme_kit.h); presets without their own kit use Default's builders */
const theme_kit_t *theme_kit_for_active(void){
    if(theme_engine_active()) return theme_engine_kit();
    return (g_def && g_def->kit) ? g_def->kit : &theme_kit_default;
}
