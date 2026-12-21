/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* theme_kit.h - how a theme BUILDS things, beyond colours and fonts (theme.h).
 *
 * Every user action is wired with ui_on(), which names it (e.g. "np.fav") and says how essential it is. Themes may
 * rearrange a screen, but every CORE action must stay on its screen and every REACHABLE action must stay somewhere;
 * DECORATIVE things may be dropped. The host tests (tests/host) compare the named actions of every theme against
 * Default's, so a theme cannot lose a control without failing the gate.
 *
 * Components are built through the active theme's kit (theme_kit()). A theme overrides the builders it changes; any
 * builder it leaves NULL falls back to Default's, which is the UI's original code. */
#ifndef THEME_KIT_H
#define THEME_KIT_H
#include "lvgl/lvgl.h"

typedef enum {
    UI_CORE,        /* must be on the same screen in every theme (play/pause, seek, back, list rows, settings controls) */
    UI_REACHABLE,   /* must exist somewhere in every theme (favourite, sleep timer, lyrics, queue, song info) */
    UI_DECORATIVE,  /* a theme may drop it (tapping the art, the weather line when weather is reachable elsewhere) */
} ui_tier_t;

/* lv_obj_add_event_cb for a user action, with its stable name ("screen.thing[.gesture]") and tier */
void ui_on(lv_obj_t *obj, lv_event_cb_t cb, lv_event_code_t code, void *user_data, const char *action, ui_tier_t tier);
/* the action name of a player transport command ("np.prev", "np.pp", "np.next", else "np.cmd") */
const char *ui_transport_action(const char *cmd, const char *prefix, char *buf, int cap);

#ifdef DISKOS_HOST
const char *ui_action_of(const lv_obj_t *obj);   /* host tests: the action name(s) on obj, "a|b" (NULL = none) */
lv_obj_t   *ui_action_find(const char *name);    /* host tests: the newest object carrying that action (NULL = none) */
int         ui_action_tier(const lv_obj_t *obj); /* host tests: the strongest tier on obj (-1 = none) */
#endif

/* ---- the styling pass ----
 * When a screen is shown (and when a popup appears on the top layer) the active theme's styler visits every widget
 * once, with the widget's role worked out from what it is. Default has no styler: its widgets are never touched. */
typedef enum {
    KIT_SCREEN,          /* a screen root */
    KIT_TITLE,           /* a screen title (header font) */
    KIT_BACK,            /* the header back button */
    KIT_ROW,             /* a full-width tappable list row */
    KIT_ROW_TEXT,        /* the first label in a row (its title) */
    KIT_ROW_SUB,         /* further labels in a row (subtitle / value) */
    KIT_ROW_CHEVRON,     /* a row's drill-down chevron */
    KIT_BUTTON,          /* a tappable control with a text label */
    KIT_ICON_BUTTON,     /* a tappable control showing one glyph */
    KIT_CARD,            /* a non-tappable filled container with content */
    KIT_TEXT,            /* any other label */
    KIT_TOGGLE, KIT_SLIDER, KIT_ROLLER, KIT_ARC, KIT_BAR, KIT_TEXTAREA, KIT_KEYBOARD, KIT_IMAGE,
    KIT_SCRIM,           /* a full-screen dimmer on the top layer */
    KIT_POPUP,           /* a popup panel on the top layer (dialog, menu, toast) */
    KIT_SECTION,         /* a non-interactive heading above a group of list rows (kit_section) */
    KIT_ICON,            /* a label carrying a control icon */
    KIT_CATEGORY_TEXT, KIT_CHOICE_ROW,
    KIT_OTHER,
} kit_role_t;
typedef enum { KIT_FILL_UNKNOWN, KIT_FILL_NONE, KIT_FILL_NEUTRAL, KIT_FILL_PRIMARY, KIT_FILL_OTHER } kit_fill_t;
/* The catalogue pass uses builder tags for widgets with screen-specific roles. */
void kit_tag(lv_obj_t *obj, kit_role_t part);
void kit_tag_fill(lv_obj_t *obj, kit_role_t part, kit_fill_t fill);
void kit_tag_list_row(lv_obj_t *obj);
bool kit_choice_unselected(lv_obj_t *obj);
void kit_accent_changed(void);
typedef struct {
    int min_rows, x, shift;
    const lv_font_t *font;
    lv_color_t ink;
} kit_numbering_t;
bool kit_is_list_row(lv_obj_t *obj);
kit_role_t kit_widget_role(lv_obj_t *obj);
void kit_number_queue(lv_obj_t *parent, const kit_numbering_t *spec);
void kit_number_pass_end(const kit_numbering_t *spec);
typedef struct { int count; lv_obj_t *obj[]; } kit_parts_t;
void *kit_component_state(lv_obj_t *owner, lv_event_cb_t destroy);
void kit_parts_destroy(lv_event_t *e);
kit_parts_t *kit_parts_attach(lv_obj_t *owner, int count);
void kit_outline(lv_obj_t *obj, lv_color_t ink);
lv_obj_t *kit_rule(lv_obj_t *parent, int x, int y, int w, int h, lv_color_t ink);
void kit_draw_rule(lv_layer_t *layer, int x1, int y1, int x2, int y2, int dashed, lv_color_t ink);
void kit_figure_title(lv_obj_t *obj, const char *text, char *out, size_t cap);
void kit_framed_clock_update(lv_obj_t *clock, lv_obj_t *meridiem, const char *text);
void kit_draw_blob(lv_layer_t *layer, const lv_area_t *box, lv_color_t color, lv_opa_t opa);
void kit_pass(lv_obj_t *root);          /* style root and everything under it not yet styled (no-op for Default) */
void kit_list_model_changed(lv_obj_t *list);
void kit_restyle(lv_obj_t *root);       /* style root's tree again (content rebuilt in place) */
void kit_install(void);                 /* screens_init: start the per-redraw pass (styling; shared-dialog reflow) */
#ifdef DISKOS_HOST
int      kit_host_role(const lv_obj_t *obj);   /* host tests: the kit_role_t the pass gave obj (-1 = none yet) */
uint32_t kit_host_style_calls(void);           /* host tests: how many times a styler ran */
#endif
void kit_keep(lv_obj_t *obj);           /* a layout hook styled obj itself: the pass leaves it (not its children) */
void kit_isolate(lv_obj_t *obj);        /* reserve obj user_data; both passes leave its whole subtree alone */
void kit_button(lv_obj_t *obj);         /* explicit action identity: a wide button is never a list row */
void kit_section(lv_obj_t *label);      /* tag a label as a list section heading: the pass gives it KIT_SECTION (never a row) */
typedef enum { KIT_ROW_PLAIN, KIT_ROW_ICON, KIT_ROW_SWATCH, KIT_ROW_SYMBOL } kit_row_layout_t;
void kit_row_layout(lv_obj_t *row, kit_row_layout_t layout); /* tag leading content before the styling pass */
kit_row_layout_t kit_row_layout_get(const lv_obj_t *row);
void kit_matrix_arrow(lv_obj_t *glyph, int left, lv_color_t color);
typedef struct {
    lv_obj_t *canvas, *ampm, *colon[2];
    uint8_t *buf;
    uint32_t ink;
    int y, drawn;
    char time[16];
} kit_matrix_clock_t;
bool kit_matrix_clock_create(kit_matrix_clock_t *m, lv_obj_t *parent, int y, lv_color_t ink, lv_color_t colon);
void kit_matrix_clock_set(kit_matrix_clock_t *m, const char *text);
void kit_matrix_clock_place(kit_matrix_clock_t *m, int y, int shown);
void kit_matrix_cover(lv_obj_t *cover, lv_obj_t *note, int show, int loading, lv_color_t dots, lv_color_t mark);
lv_obj_t *kit_ring_dot(lv_obj_t *parent, int x, int y, lv_color_t color);
void kit_dotted_rim(lv_obj_t *arc, lv_color_t color);
void kit_ring_tile(lv_obj_t *tile, lv_obj_t *glyph, lv_obj_t *caption, int on, lv_color_t color);
void kit_disc_face(lv_obj_t *key, lv_obj_t *glyph, lv_color_t fill, lv_color_t ink);

/* Home's parts, as built by home.c, for a theme that lays Home out its own way. It may move, resize and restyle any
 * of them and hide only DECORATIVE ones (hint, thumb art/glyph, date); every control must stay reachable. */
typedef struct {
    lv_obj_t *root, *status, *clock, *date, *weather, *search, *library, *hint, *np, *np_thumb, *np_art, *np_glyph,
             *np_title, *np_artist, *pp, *pp_label;
} home_parts_t;
void kit_waveform_thumb(const home_parts_t *p, lv_color_t ring, lv_color_t bars);
void home_matrix_layout(const home_parts_t *p);

/* AirPlay receiving (ui.c) hides the local Now Playing and shows its own composition: no seek, no play-order, favourite,
 * bookmark or queue (ui_receiver_active() describes source ownership, including entry/recovery). A theme without a
 * `receiver` hook gets Default's composition. With one, the theme is drawn in its own colours and, for the three
 * states below, places the parts itself (always with guarded setters: this runs every tick). The hook is called once
 * at creation (first = 1, mode RX_OTHER: static styling, decoration) and each tick. In every state it may rewrite
 * the label texts and hide the frame/glyph; it must not add a knob, a seek handle or a local action. RX_OTHER
 * (starting, Wi-Fi lost, failed, returning) keeps Default's placement: the hook only hides its own decoration. */
typedef struct {
    lv_obj_t *root, *arc, *text[5], *frame, *art, *note, *icon, *warn, *key[5], *label[5];
    /* text[0] source tag, [1] title / heading, [2] artist / Disc name, [3] album / hint, [4] "Paused";
     * key[0..2] previous, play-pause, next; key[3] retry / Wi-Fi settings; key[4] return / cancel */
    lv_obj_t *bar, *elapsed, *remain;
    /* Progress parts, display only, all created hidden and unstyled: bar = a plain rectangle (the fill: the theme sets
     * its position, size, colour and visibility), elapsed / remain = labels ui.c keeps filled with the times. Default
     * draws its fill on `arc`; a theme that ignores these parts renders exactly as before. */
} rx_parts_t;
/* The hook's parts are borrowed LVGL objects and `s` lives on the caller's stack for one call: a hook must not retain
 * `s` (or its address) after it returns. */
typedef enum { RX_OTHER, RX_RECEIVING, RX_PAUSED, RX_WAITING } rx_mode_t;
typedef struct {
    int first, mode, has_title;
    int frame, icon;       /* in/out: show the cover frame / the AirPlay glyph */
    char text[5][96];      /* in/out: what each text label will say */
    /* in: the progress model (receiver_progress.h): show = 0 means a bar and times are never drawn; otherwise the
     * position is trusted. fraction in permille. elapsed / remain are "m:ss" (H:MM:SS from an hour) and "-m:ss";
     * both are empty while show = 0. Paused keeps the frozen position. */
    int show, fraction;
    long elapsed_ms, duration_ms;
    char elapsed[16], remain[16];
} rx_state_t;

/* Now Playing's parts (ui.c). CORE: prev, pp, next, mode, the seek (ring, or a bar the theme passes to
 * ui_np_seek_line), times. REACHABLE: fav, sleep (they may move, e.g. into the NP menu, only with a replacement path).
 * DECORATIVE: backdrop, cover art, dots, the separator. The cover's tap box follows wherever the cover is. */
typedef struct {
    lv_obj_t *root, *backdrop, *ring, *cover, *cover_img, *cover_note, *fav, *fav_icon, *sleep, *sleep_icon, *mode,
             *mode_icon, *mode_one, *title, *artist, *album, *prev, *pp, *next, *elapsed, *sep, *remain, *dots[2];
    lv_obj_t *pos;   /* the queue position on its own line: hidden unless a theme shows it (then the album line drops it) */
    lv_obj_t *beam;  /* the Beam button (CORE, always shown): a theme may move and restyle it but never drop it; glyph = its first child */
    void (*seek_line)(lv_obj_t *bar);
} np_parts_t;

/* The Quick Settings drawer (quicksettings.c), rebuilt on every open. CORE: every tile (short + long press), the
 * brightness slider, the transport buttons when the user turned them on. tile[i]'s first child is its glyph. */
#define QS_TILES_MAX 6
typedef struct {
    lv_obj_t *root, *grab, *bright, *prev, *pp, *next;
    int n; lv_obj_t *tile[QS_TILES_MAX], *cap[QS_TILES_MAX];
} qs_parts_t;

/* The screensaver (saver.c) after it laid out the user's saver style (0 Cover, 1 Analog, 2 Minimal, 3 Digital,
 * 4 Vinyl). Display only: any touch wakes it. */
typedef struct { lv_obj_t *root, *clock, *date, *weather, *track, *artist, *face; int style; } saver_parts_t;
typedef enum { KIT_EMPTY_LYRICS, KIT_EMPTY_UPNEXT, KIT_EMPTY_LIBRARY, KIT_EMPTY_SEARCH } kit_empty_kind_t;
typedef enum { KIT_VALUE_COUNT, KIT_VALUE_DURATION } kit_value_kind_t;
/* Called only by rows that actually have a separate right-hand value. */
void kit_row_recycle(lv_obj_t *row, lv_obj_t **labels, int count);
void kit_row_rebind(lv_obj_t *row);
void kit_row_decor_reset(lv_obj_t *row);
void kit_row_value(lv_obj_t *row, lv_obj_t *title, lv_obj_t *sub, lv_obj_t *value, kit_value_kind_t kind);
void kit_cursor_sync(int backlight_on);
void kit_title_cursor(lv_obj_t *title, int width, int height, lv_color_t ink);
void kit_title_cursor_place(lv_obj_t *title);
void kit_path_title(lv_obj_t *title, const char *text);
void kit_duration_column(lv_obj_t *title, lv_obj_t *sub, lv_obj_t *value,
                         const lv_font_t *font, lv_color_t ink, int width);
void kit_cursor_row(lv_obj_t *obj, int width, lv_color_t bar, lv_color_t pressed);
void kit_bracket_button(lv_obj_t *obj, bool neutral, lv_color_t border, lv_color_t pressed);
void kit_flat_card(lv_obj_t *obj, bool neutral);
void kit_window(lv_obj_t *obj, lv_color_t fill, lv_color_t border);
void kit_bracket_switch(lv_obj_t *obj, const lv_font_t *font, lv_color_t on, lv_color_t off);
void kit_empty_prompt(lv_obj_t *message, const lv_font_t *font, lv_color_t ink);
void kit_text_block(lv_obj_t *clock, int width, int height, int gap, lv_color_t ink,
                    const lv_font_t *font, lv_color_t meridiem_ink);
void kit_text_block_update(lv_obj_t *clock, const char *text);
void kit_command_home(const home_parts_t *p, lv_color_t date_ink, lv_color_t status_ink,
                      void (*clock_create)(lv_obj_t *));
typedef struct {
    lv_color_t key, play, transport, track, fill, bar_border;
    int bar_width, pad;
} kit_readout_t;
void kit_np_readout(const np_parts_t *p, const kit_readout_t *ink);
void kit_rx_readout(const rx_parts_t *p, rx_state_t *s, lv_color_t (*color)(int));
void kit_readout_state(lv_obj_t *title, int playing, int have_track);
void kit_qs_checklist(const qs_parts_t *p);
void kit_qs_checkbox(lv_obj_t *tile, lv_obj_t *glyph, lv_obj_t *caption, int on, int toggle);
#ifdef DISKOS_HOST
int kit_cursor_host_paused(void);
int kit_cursor_host_on(void);
void kit_cursor_host_phase(int on);
#endif

/* ---- the kit: component builders. NULL entries fall back to Default's. ---- */
typedef struct theme_kit {
    const char *id;
    bool path_title, cap_header, sharp_art, square_vinyl, panel_song;
    /* screen header: title + back. Returns the title label. back_cb NULL = screen_back(). */
    lv_obj_t *(*header)(lv_obj_t *root, const char *title, lv_event_cb_t back_cb);
    /* the styler: called once per widget by the styling pass (NULL = leave Default's look) */
    void (*style)(lv_obj_t *obj, kit_role_t role);
    void (*home)(const home_parts_t *p);      /* Home layout (after home.c built the default one) */
    void (*home_clock)(const char *time);     /* each Home clock update (after the clock label is set) */
    void (*home_clock_for)(lv_obj_t *clock, const char *time);
    void (*home_progress)(lv_obj_t *pill, int progress, int have_track, lv_color_t accent);
    void (*nowplaying)(const np_parts_t *p);  /* Now Playing layout (after ui.c built the default one) */
    void (*np_progress)(int value);           /* progress display; seek handling stays in ui.c */
    void (*np_cover_state)(lv_obj_t *cover, lv_obj_t *note, int show, int loading);
    void (*empty_state)(kit_empty_kind_t kind, lv_obj_t *message);
    void (*row_value)(lv_obj_t *row, lv_obj_t *title, lv_obj_t *sub, lv_obj_t *value, kit_value_kind_t kind);
    void (*row_decor)(lv_obj_t *row, lv_obj_t *title); /* true list row; decoration cannot own input */
    void (*quicksettings)(const qs_parts_t *p);   /* drawer layout (after each build) */
    void (*qs_tile)(lv_obj_t *tile, lv_obj_t *glyph, lv_obj_t *cap, int on, int toggle);   /* paint a tile lit / unlit (toggle: 0 = a one-shot action) */
    void (*saver)(const saver_parts_t *p);    /* screensaver touches (after each relayout) */
    void (*saver_clock)(const char *t);       /* the screensaver's time changed (a theme drawing its own clock) */
    void (*pass_end)(void);                   /* after a styling pass: work that needs the whole of a list at once */
    void (*receiver)(const rx_parts_t *p, rx_state_t *s);   /* AirPlay receiving composition (see rx_parts_t) */
    void (*np_state)(lv_obj_t *title, int playing, int have_track);   /* Now Playing's play state changed (a theme spelling it out) */
    void (*title)(lv_obj_t *label, const char *text);   /* set a screen title, already in the theme's case */
    void (*title_fit)(lv_obj_t *label, const char *text);   /* size a content-sized title for this text, BEFORE it is set
                                                            * (face, tracking, the box's width); the caller then sets it */
    void (*title_placed)(lv_obj_t *label);      /* final shared header geometry, for attached decoration */
    /* The kit draws the button's bg_color under its centred label. */
    bool (*paints_button_bg)(lv_obj_t *button);
    const char *back_text;                    /* Back as text (e.g. "<"), NULL = the arrow icon */
    int saver_mer_apart;                      /* the saver's AM/PM beside the digits instead of in the clock face: 1 = in a small
                                               * text face (hi-fi: its segment face has no letters), 2 = in the theme's date
                                               * face (bauhaus: as on its Home, and "5:53 PM" was too wide for the saver) */
} theme_kit_t;

lv_obj_t *kit_edge_header(lv_obj_t *root, const char *title, lv_event_cb_t back_cb);
void kit_plate_edge(lv_obj_t *o, int radius, lv_color_t edge);
void kit_press_led(lv_obj_t *led, int size, int inset, lv_color_t off, lv_color_t on);
void kit_faceplate_home(const home_parts_t *p);
void kit_faceplate_thumb(const home_parts_t *p);
void kit_faceplate_tile(lv_obj_t *tile, lv_obj_t *glyph, lv_obj_t *caption, int on, int tracking);
void kit_song_well(const saver_parts_t *p, lv_color_t fill, lv_color_t edge,
                   const lv_font_t *track_font, const lv_font_t *artist_font,
                   lv_color_t track_ink, lv_color_t artist_ink);
void kit_play_plate(lv_obj_t *key, int size);
void kit_split_times(const np_parts_t *p, const lv_font_t *font, lv_color_t ink);
void np_sides_on_cover(const np_parts_t *p, int times_y);

typedef struct { lv_obj_t *ghost, *meridiem; } kit_ghost_clock_t;
void kit_ghost_clock_create(lv_obj_t *clock, kit_ghost_clock_t *state, int radius,
                            lv_color_t fill, lv_color_t ghost_ink, lv_color_t digit_ink,
                            const lv_font_t *meridiem_font);
void kit_ghost_clock_update(lv_obj_t *clock, const kit_ghost_clock_t *state, const char *text);
#define KIT_BEZEL_TICKS 47
typedef struct {
    lv_obj_t *draw;
    lv_color_t off, on;
    lv_opa_t opa;
    int bucket;
} kit_bezel_ticks_t;
void kit_bezel_create(lv_obj_t *parent, kit_bezel_ticks_t *state, lv_color_t off);
void kit_bezel_update(kit_bezel_ticks_t *state, int value, lv_color_t off, lv_color_t on);
void kit_bezel_opa(kit_bezel_ticks_t *state, lv_opa_t opa);
#ifdef DISKOS_HOST
const kit_bezel_ticks_t *kit_bezel_state(lv_obj_t *draw);
#endif
void clock_parts(const char *t, char *hm, int hcap, char *mer, int mcap);
lv_obj_t *mer_label(lv_obj_t *parent, const lv_font_t *f, lv_color_t c);
void rx_place(lv_obj_t *o, lv_align_t al, int x, int y, int w, const lv_font_t *f);
void rx_show(lv_obj_t *o, int on);
void rx_box(lv_obj_t *k, int x, int y, int w, int h);
void rx_transport(const rx_parts_t *p, int y, int pp, int side);
void home_search_glyph(lv_obj_t *button, lv_color_t color);
void kit_cap_title(lv_obj_t *label, const char *text, const lv_color_t pairs[3][2]);
void kit_block_face(lv_obj_t *obj, lv_color_t fill);
void kit_shape_row(lv_obj_t *row, lv_obj_t *title, const lv_color_t sequence[3], lv_color_t pressed);
void kit_shape_row_reset(lv_obj_t *row);
void kit_poster_home(const home_parts_t *p, lv_color_t hours, lv_color_t minutes,
                     lv_color_t meridiem, lv_color_t play_ink, bool hide_thumb);
void kit_poster_clock(lv_obj_t *clock, const char *text);
typedef struct {
    lv_color_t field, rule, missing, play, track, fill, border;
    int rule_width, border_width, pad;
    bool triangle;
} kit_split_art_t;
void kit_split_art(const np_parts_t *p, const kit_split_art_t *paint);
void kit_split_cover(lv_obj_t *cover, lv_obj_t *note, int show, int loading);
void kit_split_receiver(const rx_parts_t *p, rx_state_t *s, lv_color_t (*color)(int));
void kit_shape_tile(lv_obj_t *tile, lv_obj_t *glyph, lv_obj_t *caption, int on, int toggle, int border_width);
void kit_song_panel(const saver_parts_t *p, const lv_font_t *track, const lv_font_t *artist,
                    lv_color_t fill, lv_color_t cap, lv_color_t dot, lv_color_t ink);
void kit_paper_rect(lv_layer_t *layer, int x1, int y1, int x2, int y2, lv_color_t color);
void kit_scrap(lv_obj_t *o, lv_color_t bg, lv_color_t ink, lv_color_t edge, int width, int dx, int dy);
lv_obj_t *kit_cover_tape(lv_obj_t *root, int x, int y, lv_color_t fill, lv_opa_t opa);
void rx_label(lv_obj_t *label, const lv_font_t *font, lv_color_t color);
void rx_fill(const rx_parts_t *p, const rx_state_t *s, int x, int y, int w, int h, lv_color_t color);
void rx_frame(lv_obj_t *frame, int x, int y, int w, int h);
void rx_recenter(const rx_parts_t *p, int *owned);
void kit_taped_receiver(const rx_parts_t *p, rx_state_t *s, lv_color_t (*color)(int),
                        lv_color_t paper, lv_color_t ink);
void rx_bg(lv_obj_t *o, lv_color_t c);
void rx_times(const rx_parts_t *p, const rx_state_t *s, int x, int y, int w);
void rx_times_style(const rx_parts_t *p, const lv_font_t *f, lv_color_t ink);
void rx_ring(const rx_parts_t *p, const rx_state_t *s);
void rx_rows(const rx_parts_t *p, const rx_state_t *s, const int y[8], const lv_font_t *const f[3]);
int saver_song_y(lv_obj_t *date, int base);
int saver_song_width(lv_obj_t *bottom_row, int width);
void home_library_fit(lv_obj_t *btn);
int kit_empty_center(lv_obj_t *message);
void kit_empty_at(lv_obj_t *message, int center);
void split_clock(const char *t, lv_obj_t *hl, lv_obj_t *ml);
void rx_wrap(lv_obj_t *label, int wrap);

const theme_kit_t *theme_kit(void);          /* the active theme's kit, entries already resolved (never NULL) */
#ifdef DISKOS_HOST
#include <string.h>
static inline bool theme_reference_is(const char *id){ return strcmp(theme_kit()->id, id) == 0; }
#else
static inline bool theme_reference_is(const char *id){ (void)id; return false; }
#endif
extern const theme_kit_t theme_kit_default;  /* the original diskOS components */
const theme_kit_t *theme_kit_for_active(void); /* theme.c: the active preset's kit (entries may be NULL) */
#endif
