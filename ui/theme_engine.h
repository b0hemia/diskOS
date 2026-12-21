/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef THEME_ENGINE_H
#define THEME_ENGINE_H

#include "theme.h"
#include "disktheme_assets.h"
#include "theme_kit.h"

typedef struct { int role; uint8_t px, chained, catalogue; } theme_face_t;
typedef struct { int role, drop; } theme_blob_edge_t;
typedef struct { int fill, pressed, edge, width, dx, dy; } theme_scrap_t;
typedef struct { char text[17]; theme_face_t font, large; int role; } theme_glyph_spec_t;
typedef struct {
    bool stepped, ghost, matrix, framed, text_block, digit_tile, stacked_numeral;
    int tiles[4][2], colon_role, meridiem_fill;
    int block_width, block_height, block_gap;
    int block_role, caption_role;
    int matrix_ink, matrix_colon;
    int well_role, well_radius, ghost_role, digit_role;
    theme_face_t meridiem_font;
    int hours_fill, hours_ink, minutes_fill, minutes_ink, meridiem_role;
} theme_clock_spec_t;
typedef struct { theme_face_t face; int role, tracking; } theme_rx_text_t;
typedef struct {
    bool custom, key_value, taped, split_art, explicit_rows, explicit_fonts, text_styles, chip, ring, round_frame, pill, glyph;
    int rows[8], transport[3], hint_width, side_role;
    int tag_width, tag_y, diameter, rim_width, rim_rounded, rim_track, rim_fill;
    bool plain_tag, paused_upper, no_rim, segment_times, plate, edged_frame;
    bool dotted_rim, disc, waiting_upper, bracketed, dashed_slot, crop_marks, ringed, times_below;
    int crop_role, key_role, times_box[3], waiting_image[2];
    int frame_radius, frame_fill, waiting_fill, frame_edge, frame_width;
    theme_face_t times_font;
    int times_role;
    theme_face_t fonts[3];
    theme_rx_text_t text[5], tag;
} theme_rx_spec_t;
typedef struct {
    bool cursor_row, bracket_button, flat_card, window_popup, bracket_switch, square_slider, square_entry;
    bool block_row, block_button, square_card, poster_popup;
    bool star, highlighter_row, scrap_button, scrap_popup, square_knob, paper_entry;
    int row_text, row_pressed_text, knob_role, knob_width, knob_edge;
    int selected_fill, selected_text;
    int search_query[2], search_hint[2];
    theme_scrap_t scrap;
    theme_face_t switch_font, star_font;
    int switch_on, switch_off, info_text_role;
    bool blob_row, pill_button, rounded_card, pebble_popup, round_slider, rounded_entry;
    int drill_role, row_fill, row_pressed_fill, row_press_dy, button_press_dy;
    int card_radius, popup_radius, entry_radius, entry_selected_radius;
    bool hairline_row, led_drill, plate_button, plate_card, plate_popup, rounded_switch, rounded_slider;
    int row_radius, row_rule_width, row_rule_role, row_tracking;
    bool hairline_pill_row, matrix_drill, hairline_button, rule_card, hairline_popup;
    int row_pressed_width, row_pressed_role, row_chevron_role;
    int button_fill, button_pressed_role;
    int led_size, led_inset, led_off, led_on, button_radius, button_tracking, card_edge;
    int switch_radii[3], slider_radii[3];
    bool outline_row, glyph_drill, outline_button, framed_card, framed_popup;
    bool square_switch, wash_slider, outlined_entry;
    int card_fill, popup_fill, wash_height, wash_role, wash_opa, entry_border;
    theme_glyph_spec_t drill;
    theme_blob_edge_t row_edge, button_edge, popup_edge;
} theme_controls_t;

typedef struct {
    char id[65], name[25], author[49], description[161];
    unsigned contrast[2];
    disktheme_assets_t *assets;
    lv_image_dsc_t images[8];
    int background[2], cover_image[2];
    bool builtin, substitute_base_faces, large_text_ui_24;
    uint32_t palette[2][THEME_CLR_COUNT];
    theme_face_t faces[THEME_FONT_COUNT];
    theme_case_t text_case;
    int fixed_accent, light_fit, home_backdrop, np_backdrop;
    unsigned plain;
    theme_texture_t texture;
    bool edge_header, matrix_back, category_face, choice_selected_only;
    bool path_title, block_cursor, duration_column;
    char back_text[3];
    int cursor_width, cursor_height, cursor_role;
    int duration_role, duration_title_width;
    theme_face_t duration_font;
    bool tape_title, underline, cap_title, shape_rows;
    int cap_pairs[3][2], shape_sequence[3], shape_pressed;
    int title_tape_role, underline_role, underline_length;
    bool figure_title, title_rule, registration, figure_numbers;
    int back_role, registration_role, rule_role;
    int number_min, number_role, number_x, number_shift;
    theme_face_t number_font;
    theme_face_t category_font;
    int paper[2], ink[2];
    int title_role, title_tracking, title_pad_x, headroom;
    int other_title_role, other_title_tracking;
    int home_clock_role, home_date_role, home_date_tracking, home_status_role, home_play_role;
    int positive_role;
    theme_controls_t controls;
    bool home_poster, thumb_none, np_split_art, triangle_placeholder, shape_tile, panel_song, block_empty;
    int art_field, split_rule, split_rule_width, triangle_role, tile_frame_width, song_cap, song_dot, empty_library_y;
    bool home_cutout, np_taped, paper_placeholder, scrap_tile, highlighter_date, tape_song, paper_empty, scrap_scan;
    int cover_tape, cover_tape_opa, np_title_role, placeholder_paper, date_fill, date_ink, empty_edge;
    theme_scrap_t scan_scrap;
    bool home_command, np_key_value, qs_checklist, empty_prompt;
    int key_value_role, transport_border_role, bar_track, bar_fill, bar_border, bar_width, bar_pad, prompt_role;
    bool home_stepped, segmented_progress, pebble_placeholder, pill_play;
    bool blob_tile, pebble_song, pebble_empty, stacked_scan;
    bool home_faceplate, thumb_indicator, bezel_progress, well_placeholder, plate_play, split_times;
    bool faceplate_tile, well_song, flow_scan;
    bool home_matrix, waveform_thumb, dotted_progress, matrix_placeholder, disc_play;
    bool ring_tile, thin_brightness;
    bool home_drafting, glyph_thumb, drafting_placeholder, ringed_play, crop_marks, dimension_rules;
    bool double_circle_tile, scale_song, dashed_empty;
    int crop_role, dimension_role, drafting_role, tile_lit, tile_line, scale_role;
    theme_glyph_spec_t thumb;
    int waveform_ring, waveform_bar, matrix_dot, matrix_note, qs_ring;
    int tick_lit, tick_unlit, play_size, times_role, qs_tracking, song_edge;
    theme_face_t times_font;
    theme_clock_spec_t home_clock, saver_clock;
    theme_rx_spec_t receiver;
    int home_perimeter, pebble_fill, song_fill, song_ink, empty_fill;
    int arc_diameter, arc_width, arc_rounded, arc_track, arc_fill, arc_knob_pad;
    int cover_radius, cover_border_width, cover_border_role, note_radius, note_loading, note_missing;
    int rows_y[3], np_tracking, transport_dx, transport_y, transport_role, play_role;
    theme_face_t np_title, np_play, empty_font;
    int rx_base, rx_hub_role, qs_off, empty_role, empty_measure_zero, scan_y;
    int saver_clock_role, saver_meridiem, saver_date_role, saver_date_tracking, saver_dy;
    int analog_y, analog_hands[3], analog_tick;
    int song_base[5], song_anchor[5], song_anchor_gap[5], song_width[5], song_artist_gap, song_fit_always;
    int song_track_role, song_artist_role;
    theme_face_t song_track, song_artist;
} theme_engine_t;

enum { THEME_ENGINE_ACCENT = -1, THEME_ENGINE_SCREEN = -2, THEME_ENGINE_PAPER = -3, THEME_ENGINE_INK = -4 };
enum { THEME_ANCHOR_NONE, THEME_ANCHOR_DATE, THEME_ANCHOR_WEATHER };

/* Caller owns a successful candidate. Loading and discarding do not select it. */
theme_engine_t *theme_engine_load(const void *bytes, size_t length, bool builtin,
                                  const uint32_t *fixed, const char **error);
void theme_engine_discard(theme_engine_t *candidate);
theme_engine_t *theme_engine_read(const void *bytes, size_t length, bool builtin,
                                 const uint32_t *fixed, disktheme_finding_t *error);
const void *theme_engine_builtin(unsigned preset, size_t *length);
void theme_engine_install(theme_engine_t *engine);
theme_engine_t *theme_legacy_engine(disktheme_finding_t *error);
bool theme_engine_previewing(void);
void theme_engine_render_with(const theme_engine_t *candidate);
disktheme_budget_t *theme_engine_budget(void);
/* Startup selection, before screens or styles reference the active record. */
int theme_engine_activate(int preset, const uint32_t *fixed);
const theme_engine_t *theme_engine_active(void);
const theme_kit_t *theme_engine_kit(void);
bool theme_face_lookup(const char *id, theme_face_t *out);
const lv_font_t *theme_face_font(theme_face_t face, bool force_chain);
const lv_font_t *theme_engine_font(theme_face_t face);
lv_color_t theme_engine_ink(int role, lv_color_t accent);
bool theme_engine_widget_pass(const theme_engine_t *engine);
void theme_engine_style_widget(lv_obj_t *obj, kit_role_t part, kit_fill_t fill);
void theme_engine_widget_accent(lv_obj_t *obj, kit_role_t part, kit_fill_t fill);
void theme_engine_clock_update(lv_obj_t *clock, const char *text);
void theme_engine_progress_create(lv_obj_t *ring);
void theme_engine_progress_update(lv_obj_t *ring, int value);
void theme_engine_progress_opa(lv_obj_t *ring, lv_opa_t opa);
void theme_engine_song_visibility(lv_obj_t *track, bool shown);
void theme_engine_empty_scan(lv_obj_t *message, lv_obj_t *button);
static inline lv_color_t theme_positive_color(void){
    const theme_engine_t *engine = theme_engine_active();
    if(engine) return theme_engine_ink(engine->positive_role, TC(ACCENT_PRIMARY));
    return theme_def() ? TC(ACCENT_PRIMARY) : TC(STATUS_SUCCESS);
}
void theme_capsule_perimeter(lv_obj_t *pill, int progress, int have_track, lv_color_t accent);
lv_obj_t *theme_corner_header(lv_obj_t *root, const char *title, lv_event_cb_t back_cb);

#endif
