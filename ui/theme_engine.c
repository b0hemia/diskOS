/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bind a validated v1 model before any screen is built. */
#include "theme_engine.h"
#include "disktheme.h"
#include "theme_model.h"
#include "screens.h"
#include "ui_dialog.h"
#include "indic.h"
#include "lvgl/src/misc/lv_text_private.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOB(name) extern const unsigned char disktheme_##name[], disktheme_##name##_end[]
BLOB(halo);
BLOB(something);
BLOB(hifi);
BLOB(terminal);
BLOB(bauhaus);
BLOB(blueprint);
BLOB(stone);
BLOB(zine);
#undef BLOB

#define BLOB(name) { disktheme_##name, disktheme_##name##_end }
static const struct { const unsigned char *start, *end; } builtins[] = {
    BLOB(halo), BLOB(something), BLOB(hifi), BLOB(terminal), BLOB(bauhaus),
    BLOB(blueprint), BLOB(stone), BLOB(zine)
};
_Static_assert(sizeof builtins / sizeof *builtins == THEME_PRESET_COUNT, "built-in presets");
#undef BLOB

#ifdef DISKOS_HOST
extern bool theme_host_blob(const void **bytes, size_t *length, bool *builtin) __attribute__((weak));
#endif

static theme_engine_t *live_engine;
static _Thread_local const theme_engine_t *render_engine;
#define active (render_engine ? render_engine : live_engine)

bool theme_engine_previewing(void) { return render_engine != NULL; }
void theme_engine_render_with(const theme_engine_t *candidate) { render_engine = candidate; }

disktheme_budget_t *theme_engine_budget(void)
{
    /* Reserve the live texture and the catalogue's Home, saver and cover canvases. */
    static disktheme_budget_t budget;
    if (!budget.limit)
        disktheme_budget_init(&budget, NULL, 360 * 360 * 4 + 2 * 90720 + 78400,
                              DISKTHEME_THEME_BUDGET);
    return &budget;
}

const void *theme_engine_builtin(unsigned preset, size_t *length)
{
    if (preset >= sizeof builtins / sizeof *builtins) {
        *length = 0;
        return NULL;
    }
    *length = (uintptr_t)builtins[preset].end - (uintptr_t)builtins[preset].start;
    return builtins[preset].start;
}

typedef struct {
    const disktheme_t *model;
    theme_engine_t *engine;
    bool ok;
} binding_t;

static uint16_t member(binding_t *b, uint16_t node, const char *key)
{
    return disktheme_member(b->model, node, key);
}

static disktheme_value_t field(binding_t *b, uint16_t node, const char *key)
{
    return disktheme_value(b->model, member(b, node, key));
}

static bool is(disktheme_value_t v, const char *text)
{
    return v.text && !strcmp(v.text, text);
}

static uint16_t expect(binding_t *b, uint16_t node, const char *key, const char *value)
{
    uint16_t child = member(b, node, key);
    b->ok &= is(disktheme_value(b->model, child), value);
    return child;
}

static int number(binding_t *b, disktheme_value_t v, disktheme_kind_t kind)
{
    b->ok &= v.kind == kind;
    return v.number;
}

static disktheme_value_t item(binding_t *b, uint16_t node, unsigned i)
{
    return disktheme_value(b->model, disktheme_item(b->model, node, i));
}

#define INT(n, key) number(b, field(b, n, key), DT_INTEGER)
#define BOOL(n, key) number(b, field(b, n, key), DT_BOOLEAN)

static int colour_value(binding_t *b, disktheme_value_t v)
{
    if (is(v, "accent")) return THEME_ENGINE_ACCENT;
    if (is(v, "screen")) return THEME_ENGINE_SCREEN;
    if (is(v, "paper")) return THEME_ENGINE_PAPER;
    if (is(v, "ink")) return THEME_ENGINE_INK;
    for (int i = 0; i < THEME_CLR_COUNT; i++) {
        const char *role = theme_role_key(i);
        if (role && is(v, role)) return i;
    }
    b->ok = false;
    return THEME_CLR_CANVAS;
}

static int colour(binding_t *b, uint16_t node, const char *key)
{
    return colour_value(b, field(b, node, key));
}

static void variant_colours(binding_t *b, uint16_t parent, const char *key, int out[2])
{
    uint16_t node = member(b, parent, key);
    if (field(b, parent, key).kind == DT_OBJECT) {
        out[0] = colour(b, node, "dark");
        out[1] = colour(b, node, "light");
    } else out[0] = out[1] = colour(b, parent, key);
}

static const char *const font_roles[] = {
    "ui_10", "ui_12", "ui_14", "ui_16", "ui_18", "ui_20", "ui_22", "ui_24",
    "ui_28", "ui_32", "ui_36", "ui_40", "user_14", "user_16", "user_18", "user_20",
    "header", "clock", "saver_clock", "date"
};
_Static_assert(sizeof font_roles / sizeof *font_roles == THEME_FONT_ICON_20, "public font roles");

static theme_face_t face(binding_t *b, disktheme_value_t v)
{
    theme_face_t result;
    if (v.kind == DT_FONT_REF && v.text) {
        if (!strncmp(v.text, "role:", 5)) {
            for (int i = 0; i < THEME_FONT_ICON_20; ++i)
                if (!strcmp(v.text + 5, font_roles[i])) return (theme_face_t){.role = i};
        } else if (theme_face_lookup(v.text + (!strncmp(v.text, "face:", 5) ? 5 : 0), &result)) {
            return result;
        }
    }
    b->ok = false;
    return (theme_face_t){0};
}

static theme_glyph_spec_t bind_glyph(binding_t *b, uint16_t node)
{
    static const struct {
        const char *name, *glyph;
        bool icon_face;
    } icons[] = {
        {"icon:arrow-left", "\xEF\x81\xA0", true},
        {"icon:chevron-right", LV_SYMBOL_RIGHT, false},
        {"icon:chevron-left", LV_SYMBOL_LEFT, false},
        {"icon:audio", LV_SYMBOL_AUDIO, false},
        {"icon:refresh", LV_SYMBOL_REFRESH, false},
        {"icon:search", "\xEF\x80\x82", true},
        {"icon:play", LV_SYMBOL_PLAY, false},
        {"icon:pause", LV_SYMBOL_PAUSE, false},
        {"icon:folder", LV_SYMBOL_DIRECTORY, false},
    };
    theme_glyph_spec_t spec = {0};
    disktheme_value_t text = field(b, node, "text");
    disktheme_value_t large = field(b, node, "font_large");
    spec.font = face(b, field(b, node, "font"));
    spec.large = large.kind == DT_ABSENT ? spec.font : face(b, large);
    spec.role = colour(b, node, "role");

    if (text.kind != DT_GLYPH || !text.text) {
        b->ok = false;
    } else if (!strncmp(text.text, "icon:", 5)) {
        for (size_t i = 0; i < sizeof icons / sizeof icons[0]; ++i) {
            if (!is(text, icons[i].name)) continue;
            lv_snprintf(spec.text, sizeof spec.text, "%s", icons[i].glyph);
            if (icons[i].icon_face)
                spec.font = spec.large = (theme_face_t){.role = THEME_FONT_ICON_20};
            return spec;
        }
        b->ok = false;
    } else if (strlen(text.text) >= sizeof spec.text) {
        b->ok = false;
    } else {
        lv_snprintf(spec.text, sizeof spec.text, "%s", text.text);
    }
    return spec;
}

static void image_variants(binding_t *b, uint16_t container, int ids[2])
{
    uint16_t image = member(b, container, "image");
    static const char *const variants[] = {"dark", "light"};
    for (int v = 0; v < 2; ++v) {
        disktheme_value_t asset = field(b, image, variants[v]);
        ids[v] = asset.kind == DT_ASSET_REF ? asset.number : -1;
    }
}

static void common(binding_t *b, const uint32_t *fixed)
{
    theme_engine_t *engine = b->engine;
    static const char *const variants[] = {"dark", "light"};
    uint16_t palettes = member(b, 0, "palettes"), aliases = member(b, 0, "aliases");
    uint16_t paper = member(b, aliases, "paper"), ink = member(b, aliases, "ink");
    for (int v = 0; v < 2; ++v) {
        uint16_t p = member(b, palettes, variants[v]);
        for (int r = 0; r < THEME_CLR_COUNT; ++r) {
            const char *key = theme_role_key(r);
            engine->palette[v][r] = key ? (uint32_t)number(b, field(b, p, key), DT_RGB) : fixed[r];
        }
        engine->paper[v] = colour(b, paper, variants[v]);
        engine->ink[v] = colour(b, ink, variants[v]);
    }
    uint16_t fonts = member(b, 0, "fonts"), roles = member(b, fonts, "roles");
    for (int r = 0; r < THEME_FONT_ICON_20; ++r)
        engine->faces[r] = face(b, field(b, roles, font_roles[r]));
    engine->substitute_base_faces = BOOL(fonts, "substitute_base_faces");
    engine->large_text_ui_24 = is(field(b, fonts, "large_text"), "ui_24");
    uint16_t text = member(b, 0, "text"), accent = member(b, 0, "accent");
    disktheme_value_t title_case = field(b, text, "case");
    engine->text_case = is(title_case, "upper") ? THEME_CASE_UPPER :
                       is(title_case, "lower") ? THEME_CASE_LOWER : THEME_CASE_KEEP;
    engine->fixed_accent = is(field(b, accent, "policy"), "fixed");
    engine->light_fit = is(field(b, accent, "album_fit"), "light_only");

    uint16_t bg = member(b, 0, "background"), backdrops = member(b, bg, "album_backdrop");
    if (is(field(b, bg, "texture"), "texture.bezel@1"))
        engine->texture = THEME_TEX_BEZEL;
    else if (is(field(b, bg, "texture"), "texture.dots@1"))
        engine->texture = THEME_TEX_DOTS;
    else if (is(field(b, bg, "texture"), "texture.grid@1"))
        engine->texture = THEME_TEX_GRID;
    else if (is(field(b, bg, "texture"), "texture.scanlines@1"))
        engine->texture = THEME_TEX_SCANLINES;
    else if (is(field(b, bg, "texture"), "texture.paper@1"))
        engine->texture = THEME_TEX_PAPER;
    else expect(b, bg, "texture", "texture.none@1");
    image_variants(b, bg, engine->background);
    uint16_t plain = member(b, bg, "plain");
    engine->plain = 0;
    for (unsigned i = 0; i < 3; ++i) {
        disktheme_value_t screen = item(b, plain, i);
        if (is(screen, "home")) engine->plain |= THEME_PLAIN_HOME;
        if (is(screen, "library")) engine->plain |= THEME_PLAIN_LIBRARY;
        if (is(screen, "now_playing")) engine->plain |= THEME_PLAIN_NOWPLAYING;
    }
    engine->home_backdrop = BOOL(backdrops, "home");
    engine->np_backdrop = BOOL(backdrops, "now_playing");
}

static bool control(binding_t *b, uint16_t controls, const char *key,
                    const char *base, const char *supported, uint16_t *node)
{
    *node = member(b, controls, key);
    if (is(disktheme_value(b->model, *node), base)) return false;
    expect(b, controls, key, supported);
    return true;
}

static bool selected(binding_t *b, uint16_t group, const char *key, const char *entry, uint16_t *node)
{
    *node = member(b, group, key);
    return is(disktheme_value(b->model, *node), entry);
}

static void bind_radii(binding_t *b, uint16_t node, int radii[3])
{
    radii[0] = INT(node, "radius_track");
    radii[1] = INT(node, "radius_indicator");
    radii[2] = INT(node, "radius_knob");
}

static theme_blob_edge_t edge(binding_t *b, uint16_t node)
{
    return (theme_blob_edge_t){colour(b, node, "edge_role"), INT(node, "edge_drop")};
}

static theme_scrap_t bind_scrap(binding_t *b, uint16_t node)
{
    return (theme_scrap_t){
        .fill = colour(b, node, "fill_role"),
        .pressed = is(field(b, node, "pressed_fill_role"), "keep") ?
            THEME_ENGINE_SCREEN : colour(b, node, "pressed_fill_role"),
        .edge = colour(b, node, "edge_role"),
        .width = INT(node, "edge_width"),
        .dx = INT(node, "press_dx"),
        .dy = INT(node, "press_dy"),
    };
}

static void bind_controls(binding_t *b)
{
    uint16_t controls = member(b, 0, "controls"), node;
    theme_controls_t *c = &b->engine->controls;
    if ((c->highlighter_row = selected(b, controls, "row", "row.highlighter@1", &node))) {
        c->row_pressed_fill = colour(b, node, "pressed_fill_role");
        c->row_text = colour(b, node, "text_role");
        c->row_pressed_text = colour(b, node, "pressed_text_role");
    } else if ((c->block_row = selected(b, controls, "row", "row.block@1", &node))) {
        c->row_fill = colour(b, node, "fill_role");
        c->row_pressed_fill = colour(b, node, "pressed_fill_role");
    } else if ((c->cursor_row = selected(b, controls, "row", "row.cursor-bar@1", &node))) {
        c->row_pressed_width = INT(node, "bar_width");
        c->row_pressed_role = colour(b, node, "bar_role");
        c->row_pressed_fill = colour(b, node, "pressed_fill_role");
    } else if ((c->outline_row = selected(b, controls, "row", "row.outline@1", &node))) {
        c->row_pressed_width = INT(node, "pressed_border_width");
        c->row_pressed_role = colour(b, node, "pressed_border_role");
    } else if ((c->hairline_row = selected(b, controls, "row", "row.hairline-fill@1", &node))) {
        c->row_radius = INT(node, "radius");
        c->row_rule_width = INT(node, "rule_width");
        c->row_rule_role = colour(b, node, "rule_role");
        c->row_tracking = INT(node, "text_tracking");
        c->row_pressed_fill = colour(b, node, "pressed_fill_role");
    } else if ((c->hairline_pill_row = selected(b, controls, "row", "row.hairline-pill@1", &node))) {
        c->row_rule_width = INT(node, "rule_width");
        c->row_rule_role = colour(b, node, "rule_role");
        c->row_pressed_width = INT(node, "pressed_border_width");
        c->row_pressed_role = colour(b, node, "pressed_border_role");
        c->row_chevron_role = colour(b, node, "chevron_role");
    } else if ((c->blob_row = control(b, controls, "row", "row.default@1", "row.blob@1", &node))) {
        c->row_fill = colour(b, node, "fill_role");
        c->row_pressed_fill = colour(b, node, "pressed_fill_role");
        c->row_edge = edge(b, node);
        c->row_press_dy = INT(node, "press_dy");
    }
    if ((c->led_drill = selected(b, controls, "row_drill", "drill.led@1", &node))) {
        c->led_size = INT(node, "size");
        c->led_inset = INT(node, "right_inset");
        c->led_off = colour(b, node, "off_role");
        c->led_on = colour(b, node, "on_role");
        c->drill_role = THEME_ENGINE_SCREEN;
    } else if ((c->glyph_drill = selected(b, controls, "row_drill", "drill.glyph@1", &node))) {
        c->drill = bind_glyph(b, node);
        c->drill_role = c->drill.role;
    } else {
        c->matrix_drill = selected(b, controls, "row_drill", "drill.matrix-arrow@1", &node);
        if (!c->matrix_drill) expect(b, controls, "row_drill", "drill.chevron@1");
        c->drill_role = colour(b, node, "role");
    }
    if ((c->scrap_button = selected(b, controls, "button", "button.scrap@1", &node))) {
        c->scrap = bind_scrap(b, node);
    } else if ((c->block_button = selected(b, controls, "button", "button.block@1", &node))) {
        c->button_radius = INT(node, "round_below");
    } else if ((c->bracket_button = selected(b, controls, "button", "button.bracket@1", &node))) {
        c->button_edge.role = colour(b, node, "border_role");
        c->button_pressed_role = colour(b, node, "pressed_fill_role");
    } else if ((c->outline_button = selected(b, controls, "button", "button.outline@1", &node))) {
        c->button_edge.role = colour(b, node, "outline_role");
        c->button_pressed_role = colour(b, node, "pressed_fill_role");
    } else if ((c->plate_button = selected(b, controls, "button", "button.plate@1", &node))) {
        c->button_radius = INT(node, "radius");
        c->button_edge.role = colour(b, node, "edge_role");
        c->button_tracking = INT(node, "label_tracking");
    } else if ((c->hairline_button = selected(b, controls, "button", "button.hairline-pill@1", &node))) {
        c->button_fill = colour(b, node, "fill_role");
        c->button_edge.role = colour(b, node, "border_role");
        c->button_pressed_role = colour(b, node, "pressed_border_role");
    } else if ((c->pill_button = control(b, controls, "button", "button.default@1", "button.pill@1", &node))) {
        c->button_edge = edge(b, node);
        c->button_press_dy = INT(node, "press_dy");
    }
    if ((c->framed_card = selected(b, controls, "card", "card.framed@1", &node))) {
        c->card_fill = colour(b, node, "fill_role");
        c->card_edge = colour(b, node, "border_role");
    } else if ((c->plate_card = selected(b, controls, "card", "card.plate@1", &node))) {
        c->card_radius = INT(node, "radius");
        c->card_edge = colour(b, node, "edge_role");
    } else if ((c->rule_card = selected(b, controls, "card", "card.rule@1", &node))) {
        c->card_edge = colour(b, node, "rule_role");
    } else if ((c->square_card = selected(b, controls, "card", "card.square@1", &node))) {
        c->card_radius = 0;
    } else if (!(c->flat_card = selected(b, controls, "card", "card.flat@1", &node)) &&
               (c->rounded_card = control(b, controls, "card", "card.default@1", "card.rounded@1", &node)))
        c->card_radius = INT(node, "radius");
    c->window_popup = selected(b, controls, "popup", "popup.window@1", &node);
    c->framed_popup = selected(b, controls, "popup", "popup.framed@1", &node);
    if (c->window_popup || c->framed_popup) {
        c->popup_fill = colour(b, node, "fill_role");
        c->popup_edge.role = colour(b, node, "frame_role");
    } else if ((c->poster_popup = selected(b, controls, "popup", "popup.poster@1", &node))) {
        c->popup_radius = INT(node, "frame_width");
        c->popup_edge.role = colour(b, node, "frame_role");
    } else if ((c->plate_popup = selected(b, controls, "popup", "popup.plate@1", &node))) {
        c->popup_radius = INT(node, "radius");
        c->popup_edge.role = colour(b, node, "edge_role");
    } else if ((c->hairline_popup = selected(b, controls, "popup", "popup.hairline@1", &node))) {
        c->popup_radius = INT(node, "radius");
        c->popup_edge.role = colour(b, node, "border_role");
    } else if (!(c->scrap_popup = selected(b, controls, "popup", "popup.scrap@1", &node)) &&
               (c->pebble_popup = control(b, controls, "popup", "popup.default@1", "popup.pebble@1", &node))) {
        c->popup_radius = INT(node, "radius");
        c->popup_edge = edge(b, node);
    }
    if ((c->bracket_switch = selected(b, controls, "switch", "switch.bracket-text@1", &node))) {
        c->switch_font = face(b, field(b, node, "font"));
        c->switch_on = colour(b, node, "on_role");
        c->switch_off = colour(b, node, "off_role");
    } else if ((c->rounded_switch = selected(b, controls, "switch", "switch.rounded@1", &node)))
        bind_radii(b, node, c->switch_radii);
    else if (!(c->square_switch = selected(b, controls, "switch", "switch.square@1", &node)))
        expect(b, controls, "switch", "switch.default@1");
    if ((c->square_knob = selected(b, controls, "slider", "slider.square-knob@1", &node))) {
        c->slider_radii[2] = is(field(b, node, "knob_radius"), "circle") ? LV_RADIUS_CIRCLE : INT(node, "knob_radius");
        c->knob_role = colour(b, node, "knob_role");
        c->knob_width = INT(node, "knob_border_width");
        c->knob_edge = colour(b, node, "knob_border_role");
    } else if ((c->rounded_slider = selected(b, controls, "slider", "slider.rounded@1", &node)))
        bind_radii(b, node, c->slider_radii);
    else if ((c->wash_slider = selected(b, controls, "slider", "slider.outline-wash@1", &node))) {
        c->wash_height = INT(node, "wash_min_height");
        c->wash_role = colour(b, node, "outline_role");
        c->wash_opa = INT(node, "wash_opa");
    } else if (!(c->square_slider = selected(b, controls, "slider", "slider.square@1", &node)))
        c->round_slider = control(b, controls, "slider", "slider.default@1", "slider.round@1", &node);
    if ((c->paper_entry = selected(b, controls, "entry", "entry.paper@1", &node))) {
        c->selected_fill = colour(b, node, "selected_role");
        c->selected_text = colour(b, node, "selected_text_role");
    } else if ((c->outlined_entry = selected(b, controls, "entry", "entry.outlined@1", &node))) {
        c->entry_border = colour(b, node, "border_role");
    } else if (!(c->square_entry = selected(b, controls, "entry", "entry.square@1", &node)) &&
               (c->rounded_entry = control(b, controls, "entry", "entry.default@1", "entry.rounded@1", &node))) {
        c->entry_radius = INT(node, "radius");
        disktheme_value_t selected = field(b, node, "selected_radius");
        c->entry_selected_radius = is(selected, "keep") ? -1 : number(b, selected, DT_INTEGER);
    }
    if ((c->star = selected(b, controls, "confirm_mark", "mark.star@1", &node)))
        c->star_font = face(b, field(b, node, "font"));
    else expect(b, controls, "confirm_mark", "mark.tick@1");
    b->engine->positive_role = colour(b, controls, "positive_role");
    c->info_text_role = colour(b, controls, "info_text_role");
    variant_colours(b, controls, "search_query_role", c->search_query);
    variant_colours(b, controls, "search_hint_role", c->search_hint);
}

static void header_and_lists(binding_t *b)
{
    theme_engine_t *engine = b->engine;
    uint16_t header;
    engine->edge_header = selected(b, 0, "header", "header.edge@1", &header);
    if (!engine->edge_header) expect(b, 0, "header", "header.corner@1");
    uint16_t node;
    engine->path_title = selected(b, header, "form", "title.path@1", &node);
    engine->figure_title = selected(b, header, "form", "title.figure@1", &node);
    if ((engine->tape_title = selected(b, header, "form", "title.tape@1", &node)))
        engine->title_tape_role = colour(b, node, "role");
    else if ((engine->cap_title = selected(b, header, "form", "title.cap@1", &node))) {
        uint16_t pairs = member(b, node, "pairs");
        for (unsigned i = 0; i < 3; ++i)
            for (unsigned j = 0; j < 2; ++j)
                engine->cap_pairs[i][j] = colour_value(b, item(b, disktheme_item(b->model, pairs, i), j));
    } else if (!engine->figure_title && !engine->path_title)
        expect(b, header, "form", "title.plain@1");
    uint16_t mark;
    engine->matrix_back = selected(b, header, "back_mark", "drill.matrix-arrow@1", &mark);
    if (engine->matrix_back) engine->back_role = colour(b, mark, "role");
    else if (engine->edge_header && is(field(b, header, "back_mark"), "<<"))
        memcpy(engine->back_text, "<<", 3);
    else if (engine->edge_header && is(field(b, header, "back_mark"), "<"))
        memcpy(engine->back_text, "<", 2);
    else expect(b, header, "back_mark", engine->edge_header ? "icon:arrow-left" : "icon:chevron-left");
    if (!(engine->title_rule = is(field(b, header, "rule"), "underline")))
        expect(b, header, "rule", "none");
    if ((engine->block_cursor = selected(b, header, "cursor", "cursor.block@1", &node))) {
        engine->cursor_width = INT(node, "width");
        engine->cursor_height = INT(node, "height");
        engine->cursor_role = colour(b, node, "role");
    } else expect(b, header, "cursor", "none");
    if (engine->title_rule) engine->rule_role = colour(b, header, "rule_role");
    engine->title_role = colour(b, header, "title_role");
    engine->title_tracking = INT(header, "title_tracking");
    engine->title_pad_x = INT(header, "title_pad_x");
    engine->headroom = INT(header, "headroom");
    engine->other_title_role = colour(b, header, "other_title_role");
    engine->other_title_tracking = INT(header, "other_title_tracking");
    bind_controls(b);
    uint16_t lists = member(b, 0, "lists");
    if ((engine->figure_numbers = selected(b, lists, "numbering", "numbering.figure@1", &node))) {
        engine->number_min = INT(node, "min_rows");
        engine->number_role = colour(b, node, "role");
        engine->number_x = INT(node, "x");
        engine->number_shift = INT(node, "shift");
        engine->number_font = face(b, field(b, node, "font"));
    } else expect(b, lists, "numbering", "none");
    if ((engine->registration = selected(b, lists, "ornament", "ornament.registration@1", &node)))
        engine->registration_role = colour(b, node, "role");
    else if ((engine->underline = selected(b, lists, "ornament", "ornament.underline@1", &node))) {
        engine->underline_role = colour(b, node, "role");
        engine->underline_length = INT(node, "max_length");
    } else if ((engine->shape_rows = selected(b, lists, "ornament", "ornament.shapes@1", &node))) {
        uint16_t sequence = member(b, node, "sequence");
        for (unsigned i = 0; i < 3; ++i)
            engine->shape_sequence[i] = colour_value(b, item(b, sequence, i));
        engine->shape_pressed = colour(b, node, "pressed_role");
    } else expect(b, lists, "ornament", "none");
    if ((engine->duration_column = selected(b, lists, "row_value", "value.duration-column@1", &node))) {
        engine->duration_font = face(b, field(b, node, "font"));
        engine->duration_role = colour(b, node, "role");
        engine->duration_title_width = INT(node, "title_width");
    } else expect(b, lists, "row_value", "none");
    disktheme_value_t category = field(b, lists, "category_font");
    if ((engine->category_face = !is(category, "screen")))
        engine->category_font = face(b, category);
    disktheme_value_t choices = field(b, lists, "choice_rows");
    engine->choice_selected_only = is(choices, "selected_only");
    b->ok &= engine->choice_selected_only || is(choices, "filled");
}

static uint16_t bind_clock(binding_t *b, uint16_t screen, theme_clock_spec_t *clock)
{
    uint16_t node;
    if ((clock->matrix = selected(b, screen, "clock", "clock.matrix@1", &node))) {
        clock->matrix_ink = colour(b, node, "ink_role");
        clock->matrix_colon = colour(b, node, "colon_role");
    } else clock->stepped = control(b, screen, "clock", "clock.text@1", "clock.stepped-pill@1", &node);
    if (clock->stepped) {
        clock->hours_fill = colour(b, node, "hours_fill");
        clock->hours_ink = colour(b, node, "hours_ink");
        clock->minutes_fill = colour(b, node, "minutes_fill");
        clock->minutes_ink = colour(b, node, "minutes_ink");
        clock->meridiem_role = colour(b, node, "meridiem_role");
    }
    return node;
}

static void local_player(binding_t *b, uint16_t screens)
{
    theme_engine_t *engine = b->engine;
    uint16_t home, arc, note, play;
    engine->home_faceplate = selected(b, screens, "home", "home.faceplate@1", &home);
    engine->home_matrix = selected(b, screens, "home", "home.matrix@1", &home);
    engine->home_drafting = selected(b, screens, "home", "home.drafting@1", &home);
    engine->home_cutout = selected(b, screens, "home", "home.cutout@1", &home);
    engine->home_command = selected(b, screens, "home", "home.command@1", &home);
    engine->home_poster = selected(b, screens, "home", "home.poster@1", &home);
    if (!engine->home_command && !engine->home_faceplate && !engine->home_matrix &&
        !engine->home_drafting && !engine->home_cutout && !engine->home_poster)
        engine->home_stepped = control(b, screens, "home", "home.centred@1", "home.stepped@1", &home);
    theme_clock_spec_t *spec = &engine->home_clock;
    uint16_t clock;
    if (engine->home_poster) {
        clock = expect(b, home, "clock", "clock.stacked-numeral@1");
        spec->stacked_numeral = true;
        spec->hours_ink = colour(b, clock, "hours_role");
        spec->minutes_ink = colour(b, clock, "minutes_role");
        spec->meridiem_role = colour(b, clock, "meridiem_role");
    } else if ((spec->digit_tile = selected(b, home, "clock", "clock.digit-tile@1", &clock))) {
        uint16_t tiles = member(b, clock, "tiles");
        for (unsigned i = 0; i < 4; ++i) {
            uint16_t pair = disktheme_item(b->model, tiles, i);
            for (unsigned j = 0; j < 2; ++j)
                spec->tiles[i][j] = colour_value(b, item(b, pair, j));
        }
        spec->colon_role = colour(b, clock, "colon_role");
        spec->meridiem_role = colour(b, clock, "meridiem_ink");
        spec->meridiem_fill = colour(b, clock, "meridiem_fill");
    } else if ((spec->text_block = selected(b, home, "clock", "clock.text-block@1", &clock))) {
        spec->block_width = INT(clock, "block_width");
        spec->block_height = INT(clock, "block_height");
        spec->block_gap = INT(clock, "gap");
        spec->block_role = colour(b, clock, "block_role");
        spec->meridiem_role = colour(b, clock, "meridiem_role");
        spec->meridiem_font = face(b, field(b, clock, "meridiem_font"));
    } else if ((spec->ghost = selected(b, home, "clock", "clock.ghost-segment@1", &clock))) {
        spec->well_role = colour(b, clock, "well_role");
        spec->well_radius = INT(clock, "well_radius");
        spec->ghost_role = colour(b, clock, "ghost_role");
        spec->digit_role = colour(b, clock, "digit_role");
        spec->meridiem_font = face(b, field(b, clock, "meridiem_font"));
        engine->home_clock_role = spec->digit_role;
    } else if ((spec->framed = selected(b, home, "clock", "clock.framed-text@1", &clock))) {
        spec->block_role = colour(b, clock, "block_role");
        spec->caption_role = colour(b, clock, "caption_role");
        spec->meridiem_role = colour(b, clock, "meridiem_role");
    } else clock = bind_clock(b, home, spec);
    if (!spec->stepped && !spec->ghost && !spec->matrix && !spec->framed && !spec->text_block && !spec->digit_tile && !spec->stacked_numeral) {
        expect(b, clock, "meridiem", "in_face");
        engine->home_clock_role = colour(b, clock, "role");
    } else if (!spec->ghost) engine->home_clock_role = THEME_CLR_TEXT_PRIMARY;
    uint16_t thumb;
    engine->thumb_none = engine->home_poster && selected(b, home, "thumb", "thumb.none@1", &thumb);
    if (engine->home_poster) b->ok &= engine->thumb_none;
    engine->thumb_indicator = selected(b, home, "thumb", "thumb.indicator@1", &thumb);
    if ((engine->waveform_thumb = selected(b, home, "thumb", "thumb.waveform@1", &thumb))) {
        engine->waveform_ring = colour(b, thumb, "ring_role");
        engine->waveform_bar = colour(b, thumb, "bar_role");
    } else if ((engine->glyph_thumb = selected(b, home, "thumb", "thumb.glyph@1", &thumb))) {
        engine->thumb = bind_glyph(b, thumb);
    } else if (!engine->thumb_indicator && !engine->thumb_none) expect(b, home, "thumb", "thumb.art@1");
    if (engine->home_command && !engine->glyph_thumb) b->ok = false;
    expect(b, home, "controls_style", "layout");
    engine->home_date_role = colour(b, home, "date_role");
    engine->home_date_tracking = INT(home, "date_tracking");
    engine->home_status_role = colour(b, home, "status_role");
    engine->home_play_role = colour(b, home, "play_role");
    engine->home_perimeter = is(field(b, home, "progress"), "progress.capsule-perimeter@1");

    uint16_t np;
    engine->np_taped = selected(b, screens, "now_playing", "np.taped-cover@1", &np);
    engine->np_key_value = selected(b, screens, "now_playing", "np.key-value@1", &np);
    engine->np_split_art = selected(b, screens, "now_playing", "np.split-art@1", &np);
    bool picture = selected(b, np, "placeholder", "placeholder.image@1", &note);
    image_variants(b, picture ? note : UINT16_MAX, engine->cover_image);
    if (engine->np_key_value || engine->np_taped || engine->np_split_art) {
        arc = expect(b, np, "progress", "progress.bar@1");
        if (engine->np_taped) {
            engine->cover_radius = 14;
            engine->cover_tape = colour(b, np, "tape_role");
            engine->cover_tape_opa = INT(np, "tape_opa");
            engine->np_title_role = colour(b, np, "title_role");
            engine->play_role = colour(b, np, "play_fill");
            if (engine->play_role == THEME_CLR_ACCENT_PRIMARY)
                engine->play_role = THEME_ENGINE_ACCENT;
            if ((engine->paper_placeholder = selected(b, np, "placeholder", "placeholder.paper@1", &note))) {
                engine->placeholder_paper = colour(b, note, "paper_role");
                engine->note_missing = engine->note_loading = colour(b, note, "glyph_role");
            } else if (!picture) {
                note = expect(b, np, "placeholder", "placeholder.note@1");
                engine->note_radius = INT(note, "radius");
                engine->note_missing = colour(b, note, "missing_role");
                engine->note_loading = colour(b, note, "loading_role");
            }
        } else if (engine->np_split_art) {
            engine->art_field = colour(b, np, "art_field_role");
            engine->split_rule = colour(b, np, "rule_role");
            engine->split_rule_width = INT(np, "rule_width");
            engine->play_role = colour(b, np, "play_role");
            engine->triangle_placeholder =
                selected(b, np, "placeholder", "placeholder.triangle@1", &note);
            if (engine->triangle_placeholder) {
                engine->triangle_role = colour(b, note, "role");
            } else if (!picture) {
                note = expect(b, np, "placeholder", "placeholder.note@1");
                engine->note_radius = INT(note, "radius");
                engine->note_loading = colour(b, note, "loading_role");
                engine->note_missing = colour(b, note, "missing_role");
            }
        } else {
            expect(b, np, "placeholder", "placeholder.none@1");
            engine->key_value_role = colour(b, np, "key_role");
            engine->transport_border_role = colour(b, np, "transport_border_role");
            engine->play_role = colour(b, np, "play_role");
        }
        engine->bar_track = colour(b, arc, "track_role");
        engine->bar_fill = colour(b, arc, "fill_role");
        engine->bar_border = colour(b, arc, "border_role");
        engine->bar_width = INT(arc, "border_width");
        engine->bar_pad = INT(arc, "pad");
        engine->arc_diameter = 332;
        engine->arc_width = 6;
        engine->arc_knob_pad = 5;
        engine->arc_rounded = true;
        engine->arc_track = THEME_CLR_CONTROL_TRACK;
        engine->arc_fill = THEME_ENGINE_ACCENT;
        engine->np_title = engine->np_taped ? face(b, field(b, np, "title_font")) : (theme_face_t){.role = THEME_FONT_USER_20};
        engine->np_play = (theme_face_t){.role = THEME_FONT_UI_32};
        engine->transport_role = THEME_CLR_TEXT_MUTED;
        engine->transport_dx = 114;
        engine->transport_y = 238;
        return;
    }
    expect(b, screens, "now_playing", "np.centred-cover@1");
    if ((engine->bezel_progress = selected(b, np, "progress", "progress.bezel-ticks@1", &arc))) {
        engine->tick_lit = colour(b, arc, "lit_role");
        engine->tick_unlit = colour(b, arc, "unlit_role");
    } else if ((engine->dotted_progress = selected(b, np, "progress", "progress.dotted@1", &arc))) {
        engine->tick_unlit = colour(b, arc, "unlit_role");
    } else engine->segmented_progress = control(b, np, "progress", "progress.arc@1", "progress.segmented-tail@1", &arc);
    engine->matrix_placeholder = selected(b, np, "placeholder", "placeholder.matrix@1", &note);
    engine->well_placeholder = selected(b, np, "placeholder", "placeholder.well@1", &note);
    engine->drafting_placeholder = selected(b, np, "placeholder", "placeholder.drafting@1", &note);
    if (!picture && !engine->well_placeholder && !engine->matrix_placeholder && !engine->drafting_placeholder)
        engine->pebble_placeholder = control(b, np, "placeholder", "placeholder.note@1", "placeholder.pebble@1", &note);
    if ((engine->plate_play = selected(b, np, "play_key", "key.plate@1", &play)))
        engine->play_size = INT(play, "size");
    else if ((engine->disc_play = selected(b, np, "play_key", "key.disc@1", &play)))
        engine->play_size = INT(play, "size");
    else if ((engine->ringed_play = selected(b, np, "play_key", "key.ringed@1", &play)))
        engine->play_size = INT(play, "size");
    else engine->pill_play = control(b, np, "play_key", "key.glyph@1", "key.pill@1", &play);
    uint16_t times;
    if ((engine->split_times = selected(b, np, "times", "times.split@1", &times))) {
        engine->times_font = face(b, field(b, times, "font"));
        engine->times_role = colour(b, times, "role");
    } else expect(b, np, "times", "times.pair@1");
    uint16_t marks;
    if ((engine->crop_marks = selected(b, np, "crop_marks", "marks.crop@1", &marks)))
        engine->crop_role = colour(b, marks, "role");
    else expect(b, np, "crop_marks", "none");
    if ((engine->dimension_rules = selected(b, np, "dimension_rules", "marks.dimension@1", &marks)))
        engine->dimension_role = colour(b, marks, "role");
    else expect(b, np, "dimension_rules", "none");
    if (engine->bezel_progress) {
        engine->arc_diameter = 332;
        engine->arc_width = engine->arc_knob_pad = 3;
        engine->arc_track = THEME_CLR_BORDER_STRONG;
        engine->arc_fill = THEME_CLR_CONTROL_FILL;
        engine->arc_rounded = true;
    } else if (engine->dotted_progress) {
        engine->arc_diameter = INT(arc, "diameter");
        engine->arc_width = 6;
        engine->arc_knob_pad = 5;
        engine->arc_rounded = true;
        engine->arc_track = engine->tick_unlit;
        engine->arc_fill = THEME_ENGINE_ACCENT;
    } else {
        engine->arc_diameter = engine->segmented_progress ? 332 : INT(arc, "diameter");
        engine->arc_width = engine->segmented_progress ? 12 : INT(arc, "width");
        engine->arc_rounded = engine->segmented_progress || BOOL(arc, "rounded");
        engine->arc_track = colour(b, arc, "track_role");
        engine->arc_fill = colour(b, arc, "fill_role");
        engine->arc_knob_pad = INT(arc, "knob_pad");
    }
    engine->cover_radius = INT(np, "cover_radius");
    engine->cover_border_width = INT(np, "cover_border_width");
    engine->cover_border_role = colour(b, np, "cover_border_role");
    if (engine->drafting_placeholder) engine->drafting_role = colour(b, note, "role");
    else if (engine->matrix_placeholder) {
        engine->matrix_dot = colour(b, note, "dot_role");
        engine->matrix_note = colour(b, note, "note_role");
    } else if (engine->well_placeholder || engine->pebble_placeholder) {
        engine->note_radius = 2;
        engine->pebble_fill = colour(b, note, "fill_role");
        engine->note_missing = engine->note_loading = colour(b, note, "glyph_role");
    } else if (!picture) {
        engine->note_radius = INT(note, "radius");
        engine->note_loading = colour(b, note, "loading_role");
        engine->note_missing = colour(b, note, "missing_role");
    }
    engine->np_title = face(b, field(b, np, "title_font"));
    engine->np_tracking = INT(np, "title_tracking");
    uint16_t rows = member(b, np, "rows_y"), transport = member(b, np, "transport");
    for (unsigned i = 0; i < 3; ++i) engine->rows_y[i] = number(b, item(b, rows, i), DT_INTEGER);
    engine->transport_dx = INT(transport, "dx");
    engine->transport_y = INT(transport, "y");
    engine->transport_role = colour(b, np, "transport_role");
    engine->np_play = engine->plate_play || engine->disc_play ? (theme_face_t){.role = THEME_FONT_UI_32} :
                      (engine->pill_play || engine->ringed_play) ? (theme_face_t){.role = THEME_FONT_UI_28} : face(b, field(b, play, "font"));
    engine->play_role = engine->ringed_play ? colour(b, play, "ring_role") :
                        engine->plate_play ? THEME_ENGINE_ACCENT :
                        engine->pill_play || engine->disc_play ? THEME_CLR_ON_ACCENT : colour(b, play, "role");
}

static void saver(binding_t *b, uint16_t screens)
{
    theme_engine_t *engine = b->engine;
    uint16_t s = expect(b, screens, "saver", "saver.standard@1");
    uint16_t clock = bind_clock(b, s, &engine->saver_clock);
    uint16_t analog = member(b, s, "analog"), hands = member(b, analog, "hands");
    uint16_t song;
    engine->scale_song = selected(b, s, "song", "song.scale@1", &song);
    engine->tape_song = selected(b, s, "song", "song.tape@1", &song);
    engine->panel_song = selected(b, s, "song", "song.panel@1", &song);
    if (!engine->scale_song && !engine->tape_song && !engine->panel_song && !(engine->well_song = selected(b, s, "song", "song.well@1", &song)))
        engine->pebble_song = control(b, s, "song", "song.pair@1", "song.pebble@1", &song);
    uint16_t mark;
    if ((engine->highlighter_date = selected(b, s, "date_mark", "mark.highlighter@1", &mark))) {
        engine->date_fill = colour(b, mark, "fill_role");
        engine->date_ink = colour(b, mark, "ink_role");
    } else expect(b, s, "date_mark", "none");
    disktheme_value_t mer = field(b, clock, "meridiem");
    engine->saver_meridiem = is(mer, "apart_small") ? 1 : is(mer, "apart_date") ? 2 : 0;
    engine->saver_clock_role = engine->saver_clock.stepped || engine->saver_clock.matrix ? THEME_CLR_TEXT_PRIMARY : colour(b, clock, "role");
    engine->saver_date_role = colour(b, s, "date_role");
    engine->saver_date_tracking = INT(s, "date_tracking");
    engine->saver_dy = INT(s, "stack_dy");
    engine->analog_y = INT(analog, "centre_y");
    engine->analog_tick = INT(analog, "tick_radius");
    for (unsigned i = 0; i < 3; ++i) engine->analog_hands[i] = number(b, item(b, hands, i), DT_INTEGER);
    if (engine->scale_song) {
        engine->scale_role = colour(b, song, "role");
        engine->song_track = (theme_face_t){.role = THEME_FONT_UI_14};
        engine->song_artist = (theme_face_t){.role = THEME_FONT_UI_12};
        engine->song_track_role = engine->scale_role;
        engine->song_artist_role = THEME_CLR_TEXT_MUTED;
        return;
    }
    if (engine->pebble_song || engine->well_song || engine->tape_song || engine->panel_song) {
        uint16_t fonts = member(b, s, "song_fonts");
        engine->song_track = face(b, item(b, fonts, 0));
        engine->song_artist = face(b, item(b, fonts, 1));
        if (engine->panel_song) {
            engine->song_fill = colour(b, song, "panel_role");
            engine->song_cap = colour(b, song, "cap_role");
            engine->song_dot = colour(b, song, "dot_role");
            engine->song_track_role = engine->song_artist_role = colour(b, song, "ink_role");
        } else if (engine->tape_song) {
            engine->song_fill = colour(b, song, "tape_role");
            engine->song_track_role = engine->song_artist_role = colour(b, song, "ink_role");
        } else if (engine->well_song) {
            engine->song_track_role = colour(b, song, "track_role");
            engine->song_artist_role = THEME_CLR_TEXT_SECONDARY;
            engine->song_fill = colour(b, song, "well_role");
            engine->song_edge = colour(b, song, "edge_role");
        } else {
            engine->song_track_role = THEME_CLR_TEXT_PRIMARY;
            engine->song_artist_role = THEME_CLR_TEXT_MUTED;
            engine->song_fill = colour(b, song, "fill_role");
            engine->song_ink = colour(b, song, "ink_role");
        }
        return;
    }
    uint16_t base = member(b, song, "base"), width = member(b, song, "width");
    uint16_t anchors = member(b, song, "anchor"), gaps = member(b, song, "anchor_gap");
    for (unsigned i = 0; i < 5; ++i) {
        engine->song_base[i] = number(b, item(b, base, i), DT_INTEGER);
        engine->song_width[i] = number(b, item(b, width, i), DT_INTEGER);
        engine->song_anchor_gap[i] = number(b, item(b, gaps, i), DT_INTEGER);
        disktheme_value_t a = item(b, anchors, i);
        engine->song_anchor[i] = is(a, "date") ? THEME_ANCHOR_DATE :
                                is(a, "weather") ? THEME_ANCHOR_WEATHER : THEME_ANCHOR_NONE;
    }
    engine->song_artist_gap = INT(song, "artist_gap");
    engine->song_fit_always = is(field(b, song, "fit"), "always");
    engine->song_track = face(b, field(b, song, "track_font"));
    engine->song_artist = face(b, field(b, song, "artist_font"));
    engine->song_track_role = colour(b, song, "track_role");
    engine->song_artist_role = colour(b, song, "artist_role");
}

static theme_rx_text_t rx_text(binding_t *b, uint16_t node)
{
    return (theme_rx_text_t){face(b, field(b, node, "font")), colour(b, node, "role"), INT(node, "tracking")};
}

static void bind_receiver(binding_t *b, uint16_t screens)
{
    theme_engine_t *engine = b->engine;
    theme_rx_spec_t *r = &engine->receiver;
    uint16_t rx;
    r->taped = selected(b, screens, "receiver", "rx.taped@1", &rx);
    r->key_value = selected(b, screens, "receiver", "rx.key-value@1", &rx);
    r->split_art = selected(b, screens, "receiver", "rx.split-art@1", &rx);
    engine->rx_base = is(field(b, rx, "palette"), "base");
    engine->rx_hub_role = is(field(b, rx, "hub_heading_role"), "base:accent_primary") ?
        THEME_ENGINE_SCREEN : colour(b, rx, "hub_heading_role");
    r->waiting_image[0] = r->waiting_image[1] = -1;
    if (r->key_value || r->taped || r->split_art) return;
    expect(b, screens, "receiver", "rx.centred@1");
    uint16_t rows = member(b, rx, "rows"), fonts = member(b, rx, "fonts");
    uint16_t styles = member(b, rx, "text_styles"), transport = member(b, rx, "transport");
    uint16_t tag, rim, node;
    if ((r->crop_marks = selected(b, rx, "marks", "marks.crop@1", &node)))
        r->crop_role = colour(b, node, "role");
    else if (!is(field(b, rx, "marks"), "none"))
        expect(b, rx, "marks", "base");
    r->waiting_upper = is(field(b, rx, "waiting_heading_case"), "upper");
    if (!r->waiting_upper) expect(b, rx, "waiting_heading_case", "base");
    r->bracketed = selected(b, rx, "tag", "tag.bracketed@1", &tag);
    if (!r->bracketed && !(r->plain_tag = selected(b, rx, "tag", "tag.plain@1", &tag)))
        r->chip = control(b, rx, "tag", "base", "tag.chip@1", &tag);
    r->no_rim = selected(b, rx, "rim", "none", &rim);
    if ((r->dotted_rim = selected(b, rx, "rim", "rim.dots@1", &rim)))
        r->rim_track = colour(b, rim, "role");
    else if (!r->no_rim)
        r->ring = control(b, rx, "rim", "base", "rim.ring@1", &rim);
    r->disc = selected(b, rx, "play_key", "key.disc@1", &node);
    r->plate = selected(b, rx, "play_key", "key.plate@1", &node);
    r->ringed = selected(b, rx, "play_key", "key.ringed@1", &node);
    if (r->ringed) r->key_role = colour(b, node, "ring_role");
    if (!r->plate && !r->disc && !r->ringed)
        r->pill = control(b, rx, "play_key", "base", "key.pill@1", &node);
    r->dashed_slot = selected(b, rx, "waiting", "waiting.dashed-slot@1", &node);
    bool image = selected(b, rx, "waiting", "waiting.image@1", &node);
    image_variants(b, image ? node : UINT16_MAX, r->waiting_image);
    if (!image && !r->dashed_slot) r->glyph = control(b, rx, "waiting", "base", "waiting.glyph@1", &node);
    bool inline_times = false;
    if ((r->segment_times = selected(b, rx, "times", "times.segment@1", &node))) {
        r->times_font = face(b, field(b, node, "font"));
        r->times_role = colour(b, node, "role");
    } else if ((r->times_below = selected(b, rx, "times", "times.below@1", &node))) {
        r->times_box[0] = INT(node, "x");
        r->times_box[1] = INT(node, "y");
        r->times_box[2] = INT(node, "width");
        r->times_font = face(b, field(b, node, "font"));
        r->times_role = colour(b, node, "role");
    } else inline_times = control(b, rx, "times", "base", "times.inline@1", &node);
    if (r->plain_tag) r->paused_upper = is(field(b, tag, "paused_case"), "upper");
    if (r->chip || r->plain_tag || r->bracketed) {
        r->tag = rx_text(b, tag);
        r->tag_y = INT(tag, "y");
        disktheme_value_t width = field(b, tag, "width");
        r->tag_width = is(width, "content") ? LV_SIZE_CONTENT : number(b, width, DT_INTEGER);
    }
    if (r->ring) {
        r->diameter = INT(rim, "diameter");
        r->rim_width = INT(rim, "width");
        r->rim_rounded = BOOL(rim, "rounded");
        r->rim_track = colour(b, rim, "track_role");
        r->rim_fill = colour(b, rim, "fill_role");
    }
    uint16_t frame = member(b, rx, "frame");
    r->edged_frame = field(b, frame, "radius").kind == DT_INTEGER;
    if (r->edged_frame) {
        r->frame_radius = INT(frame, "radius");
        r->frame_width = INT(frame, "border_width");
        r->frame_edge = r->frame_width ? colour(b, frame, "border_role") : THEME_CLR_BORDER_STRONG;
        b->ok &= field(b, frame, "fill_role").kind == DT_ABSENT &&
                 field(b, frame, "waiting_fill_role").kind == DT_ABSENT;
    }
    r->round_frame = !r->edged_frame && !is(field(b, rx, "frame"), "base");
    if (r->round_frame) {
        expect(b, frame, "radius", "circle");
        b->ok &= INT(frame, "border_width") == 0;
        r->frame_radius = LV_RADIUS_CIRCLE;
        r->frame_fill = colour(b, frame, "fill_role");
        r->waiting_fill = colour(b, frame, "waiting_fill_role");
    }
    r->explicit_rows = !is(field(b, rx, "rows"), "base");
    if (r->explicit_rows)
        for (unsigned i = 0; i < 8; ++i) r->rows[i] = number(b, item(b, rows, i), DT_INTEGER);
    r->explicit_fonts = !is(field(b, rx, "fonts"), "base");
    if (r->explicit_fonts)
        for (unsigned i = 0; i < 3; ++i) r->fonts[i] = face(b, item(b, fonts, i));
    r->text_styles = !is(field(b, rx, "text_styles"), "base");
    if (r->text_styles)
        for (unsigned i = 0; i < 5; ++i) r->text[i] = rx_text(b, disktheme_item(b->model, styles, i));
    if (!is(field(b, rx, "transport"), "base"))
        for (unsigned i = 0; i < 3; ++i) r->transport[i] = number(b, item(b, transport, i), DT_INTEGER);
    r->hint_width = is(field(b, rx, "hint_width"), "base") ? 0 : INT(rx, "hint_width");
    r->side_role = is(field(b, rx, "side_role"), "base") ? THEME_ENGINE_SCREEN : colour(b, rx, "side_role");
    r->custom = r->chip || r->ring || r->pill || r->glyph || inline_times || r->round_frame ||
                r->plain_tag || r->no_rim || r->plate || r->segment_times || r->edged_frame ||
                r->dotted_rim || r->disc || r->waiting_upper || r->ringed || r->bracketed ||
                r->times_below || r->crop_marks || r->dashed_slot || image ||
                r->explicit_rows || r->explicit_fonts || r->text_styles || r->transport[0] ||
                r->hint_width || r->side_role != THEME_ENGINE_SCREEN;
}

static bool bind(theme_engine_t *engine, const disktheme_t *model, const uint32_t *fixed)
{
    binding_t binding = {model, engine, true}, *b = &binding;
    common(b, fixed);
    header_and_lists(b);
    uint16_t screens = member(b, 0, "screens");
    local_player(b, screens);
    saver(b, screens);
    bind_receiver(b, screens);
    uint16_t qs, tile, empty, scan;
    engine->qs_checklist = selected(b, screens, "quick_settings", "qs.checklist@1", &qs);
    if (!engine->qs_checklist) expect(b, screens, "quick_settings", "qs.grid@1");
    engine->thin_brightness = is(field(b, qs, "brightness"), "bright.thin@1");
    if (!engine->thin_brightness) expect(b, qs, "brightness", "bright.standard@1");
    if (engine->qs_checklist) expect(b, qs, "tile", "qs-tile.checkbox@1");
    else if ((engine->faceplate_tile = selected(b, qs, "tile", "qs-tile.faceplate@1", &tile)))
        engine->qs_tracking = INT(tile, "caption_tracking");
    else if ((engine->shape_tile = selected(b, qs, "tile", "qs-tile.shape@1", &tile)))
        engine->tile_frame_width = INT(tile, "frame_width");
    else if ((engine->double_circle_tile = selected(b, qs, "tile", "qs-tile.double-circle@1", &tile))) {
        engine->tile_lit = colour(b, tile, "lit_role");
        engine->tile_line = colour(b, tile, "line_role");
    } else if ((engine->ring_tile = selected(b, qs, "tile", "qs-tile.ring@1", &tile)))
        engine->qs_ring = colour(b, tile, "ring_role");
    else if (!(engine->scrap_tile = selected(b, qs, "tile", "qs-tile.scrap@1", &tile))) {
        engine->blob_tile = control(b, qs, "tile", "qs-tile.fill@1", "qs-tile.blob@1", &tile);
        engine->qs_off = engine->blob_tile ? THEME_CLR_SURFACE : colour(b, tile, "off_role");
    }
    engine->dashed_empty = selected(b, screens, "empty", "empty.dashed-frame@1", &empty);
    engine->empty_prompt = selected(b, screens, "empty", "empty.prompt@1", &empty);
    engine->paper_empty = selected(b, screens, "empty", "empty.paper@1", &empty);
    engine->block_empty = selected(b, screens, "empty", "empty.block@1", &empty);
    if (!engine->dashed_empty && !engine->empty_prompt && !engine->paper_empty && !engine->block_empty)
        engine->pebble_empty = control(b, screens, "empty", "empty.centred@1", "empty.pebble@1", &empty);
    if (engine->empty_prompt) {
        engine->empty_font = face(b, field(b, empty, "font"));
        engine->prompt_role = colour(b, empty, "prompt_role");
    } else if (engine->block_empty) {
        engine->empty_font = (theme_face_t){.role = THEME_FONT_USER_16};
        engine->empty_fill = colour(b, empty, "fill_role");
        engine->empty_role = colour(b, empty, "ink_role");
        engine->empty_library_y = INT(empty, "library_y");
    } else if (engine->paper_empty) {
        engine->empty_font = (theme_face_t){.role = THEME_FONT_UI_14};
        engine->empty_role = THEME_ENGINE_INK;
        engine->empty_fill = colour(b, empty, "paper_role");
        engine->empty_edge = colour(b, empty, "edge_role");
    } else if (engine->pebble_empty) {
        engine->empty_fill = colour(b, empty, "fill_role");
        engine->empty_font = (theme_face_t){.role = THEME_FONT_UI_14};
        engine->empty_role = THEME_CLR_TEXT_PRIMARY;
    } else {
        engine->empty_font = engine->dashed_empty ? (theme_face_t){.role = THEME_FONT_UI_14} :
                             face(b, field(b, empty, "font"));
        engine->empty_role = colour(b, empty, "role");
    }
    engine->empty_measure_zero = is(field(b, empty, "measure_from"), "zero");
    if (!(engine->flow_scan = selected(b, empty, "scan", "flow", &scan))) {
        engine->stacked_scan = control(b, empty, "scan", "fixed@1", "stacked@1", &scan);
        if (engine->stacked_scan) {
            uint16_t button;
            if ((engine->scrap_scan = selected(b, scan, "button", "button.scrap@1", &button)))
                engine->scan_scrap = bind_scrap(b, button);
            else b->ok &= field(b, scan, "button").kind == DT_ABSENT;
        }
        else engine->scan_y = INT(scan, "y");
    }
    if (engine->block_empty && !engine->flow_scan && !engine->stacked_scan)
        b->ok = false;
    return binding.ok;
}

static void *model_alloc(void *ctx, size_t size) { return disktheme_budget_alloc(ctx, size); }
static void model_free(void *ctx, void *block) { (void)ctx; disktheme_budget_free(block); }

static void contrast_note(void *ctx, const disktheme_finding_t *note)
{
    unsigned *counts = ctx;
    if (note->code == DT_W_CONTRAST || note->code == DT_W_CONTRAST_COMPONENT)
        ++counts[strstr(note->message, ": light: ") != NULL];
}

static void copy_text(const disktheme_t *model, const char *key, char *dest, size_t size)
{
    const char *text = disktheme_value(model, disktheme_member(model, 0, key)).text;
    snprintf(dest, size, "%s", text ? text : "");
}

theme_engine_t *theme_engine_read(const void *bytes, size_t length, bool builtin,
                                 const uint32_t *fixed, disktheme_finding_t *error)
{
    disktheme_budget_t *budget = theme_engine_budget();
    disktheme_allocator_t allocator = { model_alloc, model_free, budget };
    size_t size = disktheme_workspace_size();
    void *workspace = disktheme_budget_alloc(budget, size);
    disktheme_t *model = NULL;
    unsigned counts[2] = {0};
    disktheme_code_t code = disktheme_read(bytes, length, builtin, workspace, size,
                                         &allocator, contrast_note, counts, &model, error);
    disktheme_budget_free(workspace);
    if (code != DT_OK) return NULL;

    theme_engine_t *candidate = disktheme_budget_alloc(budget, sizeof *candidate);
    if (!candidate) {
        *error = (disktheme_finding_t){.code = DT_E_RESOURCE, .path = "$", .message = "theme allocation budget exceeded"};
    } else {
        memset(candidate, 0, sizeof *candidate);
        copy_text(model, "name", candidate->name, sizeof candidate->name);
        if (!bind(candidate, model, fixed))
            *error = (disktheme_finding_t){.code = DT_E_COMPAT, .path = "$", .message = "unsupported layout or binding"};
        else code = disktheme_assets_decode(bytes, length, model, budget, &candidate->assets, error);
        if (error->code == DT_OK && code == DT_OK) {
            candidate->builtin = builtin;
            copy_text(model, "id", candidate->id, sizeof candidate->id);
            copy_text(model, "author", candidate->author, sizeof candidate->author);
            copy_text(model, "description", candidate->description, sizeof candidate->description);
            memcpy(candidate->contrast, counts, sizeof counts);
            for (unsigned i = 0; i < disktheme_assets_count(candidate->assets); ++i) {
                const disktheme_decoded_asset_t *a = disktheme_decoded_asset(candidate->assets, i);
                candidate->images[i] = (lv_image_dsc_t){
                    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888,
                               .w = a->width, .h = a->height, .stride = a->width * 4},
                    .data_size = a->bytes, .data = a->bgra
                };
            }
        } else {
            snprintf(error->display_name, sizeof error->display_name, "%s", candidate->name);
            theme_engine_discard(candidate);
            candidate = NULL;
        }
    }
    disktheme_free(model);
    return candidate;
}

theme_engine_t *theme_engine_load(const void *bytes, size_t length, bool builtin,
                                  const uint32_t *fixed, const char **error)
{
    disktheme_finding_t finding;
    theme_engine_t *engine = theme_engine_read(bytes, length, builtin, fixed, &finding);
    if (error) *error = engine ? NULL : disktheme_code_name(finding.code);
    return engine;
}

void theme_engine_discard(theme_engine_t *candidate)
{
    if (!candidate) return;
    for (unsigned i = 0; i < disktheme_assets_count(candidate->assets); ++i)
        lv_image_cache_drop(&candidate->images[i]);
    disktheme_assets_free(candidate->assets);
    disktheme_budget_free(candidate);
}

void theme_engine_install(theme_engine_t *engine)
{
    theme_engine_discard(live_engine);
    live_engine = engine;
}

int theme_engine_activate(int preset, const uint32_t *fixed)
{
    size_t length;
    const void *bytes = theme_engine_builtin(preset, &length);
    bool builtin = true, overridden = false;
#ifdef DISKOS_HOST
    if (theme_host_blob) overridden = theme_host_blob(&bytes, &length, &builtin);
    const char *expect_engine = getenv("DISKOS_HOST_EXPECT_THEME_ENGINE");
    if (!overridden && expect_engine && *expect_engine == '0') bytes = NULL;
#endif
    if (!bytes && !overridden) {
        theme_engine_install(NULL);
        return preset;
    }
    disktheme_finding_t error;
    theme_engine_t *engine = theme_engine_read(bytes, length, builtin, fixed, &error);
    if (!engine) {
        fprintf(stderr, "theme: %s preset %d: %s: %s: %s; %s\n", overridden ? "host" : "embedded", preset,
                disktheme_code_name(error.code), error.path, error.message,
                overridden || preset == 0 ? "using compiled layout" : "using Halo");
        if (!overridden && preset != 0) {
            preset = 0;
            bytes = theme_engine_builtin(0, &length);
            engine = theme_engine_load(bytes, length, true, fixed, NULL);
        }
    }
    theme_engine_install(engine);
    return preset;
}

const theme_engine_t *theme_engine_active(void) { return active; }

lv_color_t theme_engine_ink(int role, lv_color_t accent)
{
    if (role == THEME_ENGINE_ACCENT) return accent;
    if (role == THEME_ENGINE_PAPER) role = active->paper[theme_variant()];
    if (role == THEME_ENGINE_INK) role = active->ink[theme_variant()];
    return theme_color(role);
}

bool theme_engine_widget_pass(const theme_engine_t *engine)
{
    const theme_controls_t *c = &engine->controls;
    return engine->substitute_base_faces || engine->large_text_ui_24 ||
           engine->positive_role != THEME_CLR_STATUS_SUCCESS ||
           c->block_row || c->block_button || c->square_card || c->poster_popup || engine->shape_rows ||
           c->blob_row || c->drill_role != THEME_ENGINE_SCREEN || c->pill_button ||
           c->rounded_card || c->pebble_popup || c->round_slider || c->rounded_entry ||
           c->hairline_row || c->led_drill || c->plate_button || c->plate_card ||
           c->plate_popup || c->rounded_switch || c->rounded_slider ||
           c->hairline_pill_row || c->matrix_drill || c->hairline_button ||
           c->rule_card || c->hairline_popup || engine->category_face || engine->choice_selected_only ||
           c->outline_row || c->glyph_drill || c->outline_button || c->framed_card || c->framed_popup ||
           c->square_switch || c->wash_slider || c->outlined_entry || engine->title_rule ||
           engine->figure_numbers || engine->registration || engine->block_cursor || c->cursor_row ||
           c->bracket_button || c->flat_card || c->window_popup || c->bracket_switch ||
           engine->tape_title || engine->underline || c->highlighter_row || c->scrap_button ||
           c->scrap_popup || c->square_knob || c->paper_entry ||
           c->square_slider || c->square_entry || c->star || c->info_text_role != THEME_CLR_STATUS_INFO;
}

static const theme_blob_edge_t receiver_edge = {THEME_CLR_DOT_GRID, 3};

static lv_color_t receiver_ink(int role)
{
    if(!active->rx_base) return theme_engine_ink(role, ui_current_accent());
    if(role == THEME_ENGINE_PAPER) role = active->paper[theme_variant()];
    if(role == THEME_ENGINE_INK) role = active->ink[theme_variant()];
    if(role == THEME_ENGINE_ACCENT) return ui_current_accent();
    return theme_preset_color(0, role);
}

static lv_color_t edge_ink(lv_obj_t *o, int role)
{
    if (active->rx_base) {
        /* The receiver ground carries the address of this record's palette selector. */
        for (lv_obj_t *p = lv_obj_get_parent(o); p; p = lv_obj_get_parent(p))
            if (lv_obj_get_user_data(p) == &active->rx_base) return receiver_ink(role);
    }
    return theme_engine_ink(role, ui_current_accent());
}

static void draw_edge(lv_event_t *e)
{
    const theme_blob_edge_t *edge = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_REFR_EXT_DRAW_SIZE) {
        lv_event_set_ext_draw_size(e, LV_MAX(4, edge->drop));
        return;
    }
    lv_obj_t *o = lv_event_get_target(e);
    if (edge == &active->controls.row_edge &&
        kit_choice_unselected(o) && !lv_obj_has_state(o, LV_STATE_PRESSED))
        return;
    lv_area_t box;
    lv_obj_get_coords(o, &box);
    lv_area_t under = box;
    int drop = lv_obj_has_state(o, LV_STATE_PRESSED) ? LV_MIN(edge->drop, 1) : edge->drop;
    lv_opa_t opa = lv_obj_get_style_opa_recursive(o, LV_PART_MAIN);
    if (drop) {
        lv_area_move(&under, 0, drop);
        kit_draw_blob(lv_event_get_layer(e), &under, edge_ink(o, edge->role), opa);
    }
    kit_draw_blob(lv_event_get_layer(e), &box, lv_obj_get_style_bg_color(o, LV_PART_MAIN), opa);
}

static bool paints_button_bg(lv_obj_t *o)
{
    for (uint32_t i = 0; i < lv_obj_get_event_count(o); ++i)
        if (lv_event_dsc_get_cb(lv_obj_get_event_dsc(o, i)) == draw_edge) return true;
    return false;
}

static void blob_edge(lv_obj_t *o, const theme_blob_edge_t *edge)
{
    lv_obj_set_style_border_width(o, 0, LV_PART_MAIN);
    lv_obj_remove_event_cb_with_user_data(o, draw_edge, (void *)edge);
    lv_obj_add_event_cb(o, draw_edge, LV_EVENT_DRAW_MAIN_BEGIN, (void *)edge);
    lv_obj_add_event_cb(o, draw_edge, LV_EVENT_REFR_EXT_DRAW_SIZE, (void *)edge);
    lv_obj_refresh_ext_draw_size(o);
}

static void pill(lv_obj_t *o, const theme_blob_edge_t *edge, int press_dy)
{
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    /* Paint the current state's fill ourselves, retaining the caller's colour selectors. */
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_style_translate_y(o, press_dy, LV_STATE_PRESSED);
    blob_edge(o, edge);
}

static void draw_row_face(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target(e);
    if (lv_obj_has_state(o, LV_STATE_PRESSED)) return;
    lv_area_t box;
    lv_obj_get_coords(o, &box);
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.radius = LV_RADIUS_CIRCLE;
    d.bg_color = lv_obj_get_style_bg_color(o, LV_PART_MAIN);
    d.bg_opa = lv_obj_get_style_opa_recursive(o, LV_PART_MAIN);
    lv_draw_rect(lv_event_get_layer(e), &d, &box);
}

static void widget_ink(lv_obj_t *o, kit_role_t part, kit_fill_t fill, bool live_only)
{
    const theme_controls_t *c = &active->controls;
    lv_color_t accent = ui_current_accent();
    if (part == KIT_ROW && c->blob_row) {
        if (!live_only || c->row_fill == THEME_ENGINE_ACCENT) {
            lv_color_t bg = theme_engine_ink(c->row_fill, accent);
            lv_obj_set_style_bg_color(o, bg, LV_PART_MAIN);
            if (fill == KIT_FILL_NONE && lv_obj_get_local_style_prop(o, LV_STYLE_BG_COLOR,
                    &(lv_style_value_t){0}, LV_STATE_CHECKED) == LV_STYLE_RES_FOUND)
                lv_obj_set_style_bg_color(o, bg, LV_STATE_CHECKED);
        }
        if (!live_only || c->row_pressed_fill == THEME_ENGINE_ACCENT)
            lv_obj_set_style_bg_color(o, theme_engine_ink(c->row_pressed_fill, accent), LV_STATE_PRESSED);
    } else if (part == KIT_ROW_CHEVRON && c->drill_role != THEME_ENGINE_SCREEN &&
               (!live_only || c->drill_role == THEME_ENGINE_ACCENT))
        lv_obj_set_style_text_color(o, theme_engine_ink(c->drill_role, accent), LV_PART_MAIN);
}

void theme_engine_widget_accent(lv_obj_t *o, kit_role_t part, kit_fill_t fill)
{
    widget_ink(o, part, fill, true);
    const theme_controls_t *c = &active->controls;
    if ((part == KIT_ROW && c->blob_row && c->row_edge.role == THEME_ENGINE_ACCENT) ||
        ((part == KIT_BUTTON || part == KIT_ICON_BUTTON) && c->pill_button &&
         c->button_edge.role == THEME_ENGINE_ACCENT) ||
        (part == KIT_POPUP && c->pebble_popup && c->popup_edge.role == THEME_ENGINE_ACCENT))
        lv_obj_invalidate(o);
}

static void rounded_parts(lv_obj_t *o, const int radii[3])
{
    lv_obj_set_style_radius(o, radii[0], LV_PART_MAIN);
    lv_obj_set_style_radius(o, radii[1], LV_PART_INDICATOR);
    lv_obj_set_style_radius(o, radii[2], LV_PART_KNOB);
}

static void frame(lv_obj_t *obj, lv_color_t color)
{
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, color, 0);
    lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
}

static void style_frame(lv_obj_t *obj, int fill, int edge)
{
    if (lv_obj_get_style_bg_opa(obj, 0) <= LV_OPA_10) return;
    frame(obj, edge_ink(obj, edge));
    lv_obj_set_style_bg_color(obj, edge_ink(obj, fill), 0);
}

static void wash_slider(lv_obj_t *obj, const theme_controls_t *c)
{
    rounded_parts(obj, (const int[]){0, 0, LV_RADIUS_CIRCLE});
    if (lv_obj_get_height(obj) < c->wash_height) return;
    lv_color_t color = edge_ink(obj, c->wash_role);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, LV_PART_MAIN);
    frame(obj, color);
    lv_obj_set_style_bg_color(obj, color, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(obj, c->wash_opa * LV_OPA_COVER / 100, LV_PART_INDICATOR);
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        lv_obj_t *child = lv_obj_get_child(obj, i);
        if (lv_obj_check_type(child, &lv_label_class)) {
            lv_obj_set_style_text_color(child, color, 0);
            kit_keep(child);
        }
    }
}

static void title_tape_draw(lv_event_t *e){
    lv_obj_t *o = lv_event_get_target(e);
    if(lv_obj_get_user_data(o) != (void *)&theme_title_tag && lv_obj_get_y(o) >= 100) return;
    lv_area_t a; lv_obj_get_coords(o, &a);
    lv_point_t text;
    if(!indic_label_cached_size(o, &text, 0)) lv_text_get_size(&text, lv_label_get_text(o), lv_obj_get_style_text_font(o, 0),
                     lv_obj_get_style_text_letter_space(o, 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int w = text.x + 18;
    if(w > a.x2 - a.x1 - 2) w = a.x2 - a.x1 - 2;
    if(w < 28) w = 28;
    int x = (a.x1 + a.x2 - w)/2, y = a.y1 + 1;
    /* An offset at each end reads as hand-cut tape; all ink stays on top. */
    kit_paper_rect(lv_event_get_layer(e), x, y + 2, x + w - 1, a.y2 - 2, edge_ink(o, active->title_tape_role));
    kit_paper_rect(lv_event_get_layer(e), x + 4, y, x + w - 5, a.y2, edge_ink(o, active->title_tape_role));
}

static void title_rule(lv_obj_t *obj)
{
    lv_obj_set_style_text_letter_space(obj, lv_obj_get_user_data(obj) == &theme_title_tag ?
                                       active->title_tracking : active->other_title_tracking, 0);
    lv_obj_set_style_pad_hor(obj, active->title_pad_x, 0);
    lv_obj_set_style_pad_bottom(obj, 3, 0);
    lv_obj_set_style_border_side(obj, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, edge_ink(obj, active->rule_role), 0);
    lv_obj_set_size(obj, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(obj, LV_ALIGN_TOP_MID, 0, lv_obj_get_y(obj) - 3);
}

static void registration_draw(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    if (lv_area_get_width(&a) < 8 || lv_area_get_height(&a) < 8) return;
    lv_color_t color = edge_ink(obj, active->registration_role);
    lv_layer_t *layer = lv_event_get_layer(e);
    for (int i = 0; i < 4; ++i) {
        int x = i & 1 ? a.x2 - 3 : a.x1 + 3;
        int y = i & 2 ? a.y2 - 3 : a.y1 + 3;
        kit_draw_rule(layer, x - 2, y, x + 2, y, 0, color);
        kit_draw_rule(layer, x, y - 2, x, y + 2, 0, color);
    }
}

static kit_numbering_t numbering(void)
{
    return (kit_numbering_t){active->number_min, active->number_x, active->number_shift,
                             theme_engine_font(active->number_font),
                             theme_engine_ink(active->number_role, ui_current_accent())};
}

static void figure_pass_end(void)
{
    kit_numbering_t spec = numbering();
    kit_number_pass_end(&spec);
}

void kit_list_model_changed(lv_obj_t *list)
{
    if (!list || !active || !active->figure_numbers) return;
    kit_numbering_t spec = numbering();
    kit_number_queue(list, &spec);
    kit_pass(list);
}

typedef struct { lv_obj_t *title; int scroll_x, scroll_y; bool held; } underline_t;

static int row_scroll_x(lv_obj_t *row)
{
    int sum = 0;
    for(lv_obj_t *p = row; p; p = lv_obj_get_parent(p)) sum += lv_obj_get_scroll_x(p);
    return sum;
}

static int row_scroll_y(lv_obj_t *row)
{
    int sum = 0;
    for(lv_obj_t *p = row; p; p = lv_obj_get_parent(p)) sum += lv_obj_get_scroll_y(p);
    return sum;
}

static void underline_delete(lv_event_t *e) { free(lv_event_get_user_data(e)); }

static void underline_event(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_target(e);
    underline_t *state = lv_event_get_user_data(e);
    switch(lv_event_get_code(e)){
    case LV_EVENT_PRESSED:
        state->scroll_x = row_scroll_x(row);
        state->scroll_y = row_scroll_y(row);
        state->held = true;
        break;
    case LV_EVENT_RELEASED: case LV_EVENT_PRESS_LOST: case LV_EVENT_INDEV_RESET: case LV_EVENT_SCROLL_BEGIN:
        state->held = false;
        break;
    default: return;
    }
    lv_obj_invalidate(row);
}

static void underline_draw(lv_event_t *e){
    lv_obj_t *row = lv_event_get_target(e);
    underline_t *state = lv_event_get_user_data(e);
    lv_obj_t *title = state->title;
    if(!state->held || !lv_obj_has_state(row, LV_STATE_PRESSED)) return;
    for(lv_obj_t *p = row; p; p = lv_obj_get_parent(p))
        if(lv_obj_has_state(p, LV_STATE_SCROLLED)) { state->held = false; return; }
    if(row_scroll_x(row) != state->scroll_x || row_scroll_y(row) != state->scroll_y) {
        state->held = false;
        return;
    }
    lv_area_t a, t; lv_obj_get_coords(row, &a); lv_obj_get_coords(title, &t);
    lv_point_t text;
    if(!indic_label_cached_size(title, &text, 0)) lv_text_get_size(&text, lv_label_get_text(title), lv_obj_get_style_text_font(title, 0),
                     lv_obj_get_style_text_letter_space(title, 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int x1 = t.x1 + 2, x2 = x1 + LV_MIN(text.x, active->underline_length);
    if(x2 > a.x2 - 16) x2 = a.x2 - 16;
    if(x2 > x1 + 8){
        int y = t.y2 - 2;
        lv_draw_line_dsc_t d; lv_draw_line_dsc_init(&d);
        d.color = edge_ink(row, active->underline_role); d.opa = LV_OPA_COVER; d.width = 2;
        d.p1 = (lv_point_precise_t){x1, y}; d.p2 = (lv_point_precise_t){x1 + (x2-x1)*2/3, y + 1};
        lv_draw_line(lv_event_get_layer(e), &d);
        d.p1 = d.p2; d.p2 = (lv_point_precise_t){x2, y - 1};
        lv_draw_line(lv_event_get_layer(e), &d);
    }
}

static void underline_row(lv_obj_t *row, lv_obj_t *title)
{
    underline_t *state = kit_component_state(row, underline_delete);
    if (!state) {
        state = calloc(1, sizeof *state);
        if (!state) return;
        if (!lv_obj_add_event_cb(row, underline_delete, LV_EVENT_DELETE, state)) {
            free(state);
            return;
        }
        lv_obj_add_event_cb(row, underline_event, LV_EVENT_ALL, state);
        lv_obj_add_event_cb(row, underline_draw, LV_EVENT_DRAW_POST, state);
    }
    state->title = title;
    state->held = false;
}

static void row_decor(lv_obj_t *row, lv_obj_t *title)
{
    if (!kit_is_list_row(row)) return;
    if (active->underline && title) underline_row(row, title);
    if (active->shape_rows) {
        lv_color_t sequence[3];
        for (unsigned i = 0; i < 3; ++i) sequence[i] = edge_ink(row, active->shape_sequence[i]);
        kit_shape_row(row, title, sequence, edge_ink(row, active->shape_pressed));
    }
    if (active->registration && title) {
        lv_obj_remove_event_cb(row, registration_draw);
        lv_obj_add_event_cb(row, registration_draw, LV_EVENT_DRAW_MAIN_END, NULL);
    }
    lv_obj_t *parent = lv_obj_get_parent(row);
    if (active->figure_numbers && parent) {
        kit_numbering_t spec = numbering();
        kit_number_queue(parent, &spec);
    }
}

static void cap_title(lv_obj_t *obj, const char *text)
{
    lv_color_t pairs[3][2];
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 2; ++j)
            pairs[i][j] = edge_ink(obj, active->cap_pairs[i][j]);
    kit_cap_title(obj, text, pairs);
}

static void tape_title(lv_obj_t *obj, const char *text)
{
    lv_label_set_text(obj, text);
    lv_obj_set_style_text_color(obj, edge_ink(obj, active->title_role), 0);
    lv_obj_remove_event_cb(obj, title_tape_draw);
    lv_obj_add_event_cb(obj, title_tape_draw, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
}

static void figure_title(lv_obj_t *obj, const char *text)
{
    char shown[192];
    kit_figure_title(obj, text, shown, sizeof shown);
    lv_obj_set_style_text_font(obj, TF(HEADER), 0);
    lv_label_set_text(obj, shown);
}

static bool named_icon_fits(const lv_font_t *font, uint32_t codepoint,
                           lv_align_t align, int x, int y, int width, int height,
                           int clip_right, int clip_bottom)
{
    lv_font_glyph_dsc_t glyph;
    if (!lv_font_get_glyph_dsc(font, &glyph, codepoint, 0) ||
        glyph.is_placeholder || !glyph.box_w || !glyph.box_h)
        return false;

    if (align == LV_ALIGN_CENTER)
        x += width / 2 - glyph.adv_w / 2;
    else if (align == LV_ALIGN_RIGHT_MID)
        x += width - glyph.adv_w;
    if (align == LV_ALIGN_CENTER || align == LV_ALIGN_RIGHT_MID)
        y += height / 2 - font->line_height / 2;

    x += glyph.ofs_x;
    y += font->line_height - font->base_line - glyph.box_h - glyph.ofs_y;
    return x >= 0 && y >= 0 &&
           x + glyph.box_w <= clip_right && y + glyph.box_h <= clip_bottom;
}

static const lv_font_t *glyph_font(lv_obj_t *label, const char *text, theme_face_t face,
                                  const home_parts_t *home)
{
    const lv_font_t *font = theme_engine_font(face);
    if ((unsigned char)text[0] < 0x80) return font;

    lv_obj_t *parent = lv_obj_get_parent(label);
    int outer_width = lv_obj_get_style_width(parent, 0);
    int outer_height = lv_obj_get_style_height(parent, 0);
    int left = lv_obj_get_style_space_left(parent, 0);
    int right = lv_obj_get_style_space_right(parent, 0);
    int top = lv_obj_get_style_space_top(parent, 0);
    int bottom = lv_obj_get_style_space_bottom(parent, 0);
    int width = outer_width - left - right;
    int height = outer_height - top - bottom;
    int clip_right = width;
    int clip_bottom = height;
    int room_width = 0;
    int room_height = 0;
    lv_align_t align = lv_obj_get_style_align(label, 0);
    bool top_left = align == LV_ALIGN_DEFAULT || align == LV_ALIGN_TOP_LEFT;
    int x = lv_obj_get_style_x(label, 0);
    int y = lv_obj_get_style_y(label, 0);

    if (home) {
        lv_obj_t *capsule = home->np;
        int capsule_left = lv_obj_get_style_space_left(capsule, 0);
        int thumb_x = lv_obj_get_style_x(parent, 0) + capsule_left + left;
        int thumb_y = lv_obj_get_style_y(parent, 0) +
                      lv_obj_get_style_space_top(capsule, 0) + top;
        int capsule_right = lv_obj_get_style_width(capsule, 0) - thumb_x;
        int metadata_x = capsule_left + LV_MIN(lv_obj_get_style_x(home->np_title, 0),
                                               lv_obj_get_style_x(home->np_artist, 0));
        room_width = LV_MIN(capsule_right, metadata_x - thumb_x);
        room_height = lv_obj_get_style_height(capsule, 0) - thumb_y;
        clip_right = LV_MIN(clip_right, capsule_right);
        clip_bottom = LV_MIN(clip_bottom, room_height);
    } else if (top_left) {
        const lv_style_selector_t pressed = LV_PART_MAIN | LV_STATE_PRESSED;
        lv_style_value_t border_width, border_side;
        if (lv_obj_get_local_style_prop(parent, LV_STYLE_BORDER_WIDTH, &border_width,
                                        pressed) == LV_STYLE_RES_FOUND &&
            lv_obj_get_local_style_prop(parent, LV_STYLE_BORDER_SIDE, &border_side,
                                        pressed) == LV_STYLE_RES_FOUND) {
            int pressed_left = lv_obj_get_style_pad_left(parent, 0);
            int pressed_top = lv_obj_get_style_pad_top(parent, 0);
            if (border_side.num & LV_BORDER_SIDE_LEFT) pressed_left += border_width.num;
            if (border_side.num & LV_BORDER_SIDE_TOP) pressed_top += border_width.num;
            clip_right = LV_MIN(clip_right, outer_width - pressed_left);
            clip_bottom = LV_MIN(clip_bottom, outer_height - pressed_top);
        }
    }

    uint32_t offset = 0;
    uint32_t codepoint = lv_text_encoded_next(text, &offset);
    if (named_icon_fits(font, codepoint, align, x, y, width, height,
                       clip_right, clip_bottom))
        return font;

    static const int sizes[] = {40, 36, 32, 28, 24, 22, 20, 18, 16, 14, 12, 10};
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
        const lv_font_t *candidate = theme_font_base(sizes[i]);
        if (named_icon_fits(candidate, codepoint, align, x, y, width, height,
                           clip_right, clip_bottom))
            return candidate;
    }

    lv_font_glyph_dsc_t glyph;
    if (text[offset] || !lv_font_get_glyph_dsc(font, &glyph, codepoint, 0) ||
        glyph.is_placeholder || !glyph.box_w || !glyph.box_h)
        return font;

    if (home && align == LV_ALIGN_CENTER) {
        /* Measure from the centre of an even-sized slot, using LVGL's rounding. */
        int ink_x = x - glyph.adv_w / 2 + glyph.ofs_x;
        int ink_y = y - font->line_height / 2 + font->line_height -
                    font->base_line - glyph.box_h - glyph.ofs_y;
        int mark_width = LV_MAX(width, 2 * LV_MAX(-ink_x, ink_x + glyph.box_w));
        int mark_height = LV_MAX(height, 2 * LV_MAX(-ink_y, ink_y + glyph.box_h));
        if (mark_width + right <= room_width && mark_height + bottom <= room_height &&
            named_icon_fits(font, codepoint, align, x, y, mark_width, mark_height,
                            mark_width, mark_height))
            lv_obj_set_size(parent, mark_width + left + right, mark_height + top + bottom);
    } else if (!home && top_left) {
        int fitted_x = LV_MIN(x, clip_right - glyph.ofs_x - glyph.box_w);
        if (named_icon_fits(font, codepoint, align, fitted_x, y, width, height,
                            clip_right, clip_bottom))
            lv_obj_set_x(label, fitted_x);
    }
    return font;
}

static void apply_scrap(lv_obj_t *o, const theme_scrap_t *spec)
{
    kit_scrap(o, edge_ink(o, spec->fill), edge_ink(o, THEME_ENGINE_INK),
              edge_ink(o, spec->edge), spec->width, spec->dx, spec->dy);
    if (spec->pressed != THEME_ENGINE_SCREEN)
        lv_obj_set_style_bg_color(o, edge_ink(o, spec->pressed), LV_STATE_PRESSED);
}

static void style_highlighter(lv_obj_t *o, const theme_controls_t *c)
{
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_bg_color(o, edge_ink(o, c->row_pressed_fill), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_text_color(o, edge_ink(o, c->row_text), 0);
    lv_obj_set_style_text_color(o, edge_ink(o, c->row_pressed_text), LV_STATE_PRESSED);
    lv_color_t primary = edge_ink(o, THEME_CLR_TEXT_PRIMARY);
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
        lv_obj_t *label = lv_obj_get_child(o, i);
        if (!lv_obj_check_type(label, &lv_label_class)) continue;

        kit_role_t role = kit_widget_role(label);
        if (role == KIT_ROW_TEXT || role == KIT_CATEGORY_TEXT ||
            (role == KIT_OTHER && lv_color_eq(lv_obj_get_style_text_color(label, 0), primary)))
            lv_obj_remove_local_style_prop(label, LV_STYLE_TEXT_COLOR, 0);
    }
}

void theme_engine_style_widget(lv_obj_t *o, kit_role_t part, kit_fill_t fill)
{
    const theme_controls_t *c = &active->controls;
    widget_ink(o, part, fill, false);
    if (c->scrap_popup && ui_dialog_part_of(o) == UI_DLG_VIEWPORT)
        lv_obj_set_style_bg_color(o, edge_ink(o, THEME_ENGINE_INK), LV_PART_SCROLLBAR);
    if (c->info_text_role != THEME_CLR_STATUS_INFO &&
        lv_color_eq(lv_obj_get_style_text_color(o, 0), edge_ink(o, THEME_CLR_STATUS_INFO)))
        lv_obj_set_style_text_color(o, edge_ink(o, c->info_text_role), 0);
    switch (part) {
    case KIT_TITLE:
        if (active->tape_title) {
            bool header = lv_obj_get_user_data(o) == &theme_title_tag || lv_obj_get_y(o) < 100;
            int role = header ? active->title_role : active->other_title_role;
            if (role != THEME_ENGINE_SCREEN) lv_obj_set_style_text_color(o, edge_ink(o, role), 0);
            lv_obj_remove_event_cb(o, title_tape_draw);
            if (header) lv_obj_add_event_cb(o, title_tape_draw, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
        }
        if (active->title_rule) title_rule(o);
        if (active->block_cursor)
            kit_title_cursor(o, active->cursor_width, active->cursor_height, edge_ink(o, active->cursor_role));
        break;
    case KIT_CHOICE_ROW:
    case KIT_ROW:
        if (c->block_row) {
            kit_block_face(o, edge_ink(o, c->row_fill));
            lv_obj_set_style_bg_color(o, edge_ink(o, c->row_pressed_fill), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
        } else if (c->highlighter_row) {
            style_highlighter(o, c);
        } else if (c->cursor_row) {
            kit_cursor_row(o, c->row_pressed_width, edge_ink(o, c->row_pressed_role), edge_ink(o, c->row_pressed_fill));
        } else if (c->outline_row) {
            lv_obj_set_style_radius(o, 0, 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(o, 0, 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_STATE_PRESSED);
            lv_obj_set_style_border_width(o, c->row_pressed_width, LV_STATE_PRESSED);
            lv_obj_set_style_border_side(o, LV_BORDER_SIDE_FULL, LV_STATE_PRESSED);
            lv_obj_set_style_border_color(o, edge_ink(o, c->row_pressed_role), LV_STATE_PRESSED);
            lv_obj_set_style_border_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
        } else if (c->hairline_pill_row) {
            int h = lv_obj_get_style_height(o, 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_STATE_PRESSED);
            lv_obj_set_style_border_side(o, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(o, c->row_rule_width, 0);
            lv_obj_set_style_border_color(o, edge_ink(o, c->row_rule_role), 0);
            lv_obj_set_style_border_side(o, LV_BORDER_SIDE_FULL, LV_STATE_PRESSED);
            lv_obj_set_style_border_width(o, c->row_pressed_width, LV_STATE_PRESSED);
            lv_obj_set_style_border_color(o, edge_ink(o, c->row_pressed_role), LV_STATE_PRESSED);
            lv_obj_set_style_radius(o, h > 0 ? h / 2 : 24, 0);
        } else if (c->hairline_row) {
            lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_radius(o, c->row_radius, LV_PART_MAIN);
            lv_obj_set_style_border_side(o, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
            lv_obj_set_style_border_width(o, c->row_rule_width, LV_PART_MAIN);
            lv_obj_set_style_border_color(o, edge_ink(o, c->row_rule_role), LV_PART_MAIN);
            lv_obj_set_style_bg_color(o, edge_ink(o, c->row_pressed_fill), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
        } else if (c->blob_row) {
            pill(o, &c->row_edge, c->row_press_dy);
            lv_obj_remove_event_cb(o, draw_row_face);
            if (fill == KIT_FILL_OTHER)
                lv_obj_add_event_cb(o, draw_row_face, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
        }
        if (part == KIT_CHOICE_ROW && active->choice_selected_only && !c->blob_row)
            lv_obj_set_style_bg_opa(o, fill == KIT_FILL_PRIMARY ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        break;
    case KIT_CATEGORY_TEXT:
        if (active->category_face)
            lv_obj_set_style_text_font(o, theme_engine_font(active->category_font), 0);
        /* fall through */
    case KIT_ROW_TEXT:
        if (c->hairline_row) lv_obj_set_style_text_letter_space(o, c->row_tracking, 0);
        break;
    case KIT_ROW_CHEVRON:
        if (c->led_drill)
            kit_press_led(o, c->led_size, c->led_inset, edge_ink(o, c->led_off), edge_ink(o, c->led_on));
        else if (c->glyph_drill) {
            lv_label_set_text(o, c->drill.text);
            lv_obj_set_style_text_font(o, glyph_font(o, c->drill.text, c->drill.font, NULL), 0);
            lv_obj_set_style_text_color(o, edge_ink(o, c->drill.role), 0);
        } else if (c->matrix_drill) kit_matrix_arrow(o, 0, edge_ink(o, c->drill_role));
        else if (c->hairline_pill_row && c->drill_role == THEME_ENGINE_SCREEN)
            lv_obj_set_style_text_color(o, edge_ink(o, c->row_chevron_role), 0);
        break;
    case KIT_BUTTON: case KIT_ICON_BUTTON:
        if (c->block_button) {
            lv_obj_set_style_radius(o, part == KIT_ICON_BUTTON && lv_obj_get_width(o) < c->button_radius ?
                                    LV_RADIUS_CIRCLE : 0, 0);
            lv_obj_set_style_border_width(o, 0, 0);
            break;
        }
        if (c->scrap_button) {
            if (lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10 && fill == KIT_FILL_NEUTRAL)
                apply_scrap(o, &c->scrap);
            else if (part == KIT_ICON_BUTTON || lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10)
                lv_obj_set_style_radius(o, 0, 0);
        } else if (c->bracket_button) {
            kit_bracket_button(o, fill == KIT_FILL_NEUTRAL, edge_ink(o, c->button_edge.role),
                               edge_ink(o, c->button_pressed_role));
        } else if (c->outline_button) {
            if (lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10 &&
                (fill == KIT_FILL_NEUTRAL || fill == KIT_FILL_PRIMARY)) {
                lv_color_t color = edge_ink(o, c->button_edge.role);
                kit_outline(o, color);
                if (fill == KIT_FILL_PRIMARY)
                    for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
                        lv_obj_t *label = lv_obj_get_child(o, i);
                        if (lv_obj_check_type(label, &lv_label_class))
                            lv_obj_set_style_text_color(label, color, 0);
                    }
            } else lv_obj_set_style_radius(o, 0, 0);
            lv_obj_set_style_bg_color(o, edge_ink(o, c->button_pressed_role), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
        } else if (c->plate_button && part == KIT_BUTTON) {
            kit_plate_edge(o, c->button_radius, edge_ink(o, c->button_edge.role));
            lv_obj_t *label = lv_obj_get_child(o, 0);
            if (label) lv_obj_set_style_text_letter_space(label, c->button_tracking, 0);
        } else if (c->hairline_button && part == KIT_BUTTON && lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10) {
            lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
            if (fill == KIT_FILL_NEUTRAL) {
                lv_obj_set_style_bg_color(o, edge_ink(o, c->button_fill), 0);
                lv_obj_set_style_border_width(o, 1, 0);
                lv_obj_set_style_border_color(o, edge_ink(o, c->button_edge.role), 0);
                lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
                lv_obj_set_style_border_color(o, edge_ink(o, c->button_pressed_role), LV_STATE_PRESSED);
            }
        } else if (c->pill_button && fill != KIT_FILL_UNKNOWN) {
            if (fill != KIT_FILL_NONE) pill(o, &c->button_edge, c->button_press_dy);
            else lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        }
        break;
    case KIT_CARD:
        if (c->square_card) {
            if (lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10) lv_obj_set_style_radius(o, 0, 0);
        } else if (c->flat_card) kit_flat_card(o, fill == KIT_FILL_NEUTRAL);
        else if (c->framed_card) style_frame(o, c->card_fill, c->card_edge);
        else if (c->plate_card) kit_plate_edge(o, c->card_radius, edge_ink(o, c->card_edge));
        else if (c->rule_card && fill == KIT_FILL_NEUTRAL && lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10) {
            lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
            lv_obj_set_style_radius(o, 0, 0);
            lv_obj_set_style_border_side(o, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(o, 1, 0);
            lv_obj_set_style_border_color(o, edge_ink(o, c->card_edge), 0);
            lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
        } else if (c->rounded_card && lv_obj_get_style_bg_opa(o, LV_PART_MAIN) > LV_OPA_10)
            lv_obj_set_style_radius(o, c->card_radius, LV_PART_MAIN);
        break;
    case KIT_POPUP:
        if (c->poster_popup) {
            lv_obj_set_style_radius(o, 0, 0);
            if (lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10) {
                lv_obj_set_style_border_width(o, c->popup_radius, 0);
                lv_obj_set_style_border_color(o, edge_ink(o, c->popup_edge.role), 0);
                lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
            }
        } else if (c->window_popup) kit_window(o, edge_ink(o, c->popup_fill), edge_ink(o, c->popup_edge.role));
        else if (c->framed_popup) style_frame(o, c->popup_fill, c->popup_edge.role);
        else if (c->plate_popup) kit_plate_edge(o, c->popup_radius, edge_ink(o, c->popup_edge.role));
        else if (c->hairline_popup && lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10 && lv_obj_get_width(o) < 340) {
            lv_obj_set_style_radius(o, c->popup_radius, 0);
            lv_obj_set_style_border_width(o, 1, 0);
            lv_obj_set_style_border_color(o, edge_ink(o, c->popup_edge.role), 0);
            lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
        } else if (c->scrap_popup && lv_obj_get_style_bg_opa(o, 0) > LV_OPA_10 && lv_obj_get_width(o) < 340) {
            apply_scrap(o, &(const theme_scrap_t){THEME_ENGINE_PAPER, THEME_ENGINE_SCREEN, THEME_CLR_DECOR_2, 2, 2, 2});
        } else if (c->pebble_popup) {
            lv_obj_set_style_radius(o, c->popup_radius, LV_PART_MAIN);
            if (lv_obj_get_style_bg_opa(o, LV_PART_MAIN) > LV_OPA_10) blob_edge(o, &c->popup_edge);
        }
        break;
    case KIT_KEYBOARD:
        if (c->paper_entry) {
            lv_obj_set_style_radius(o, 0, LV_PART_ITEMS);
            lv_obj_set_style_bg_color(o, edge_ink(o, THEME_ENGINE_PAPER), LV_PART_ITEMS);
            lv_obj_set_style_text_color(o, edge_ink(o, THEME_ENGINE_INK), LV_PART_ITEMS);
        } else if (c->block_button) lv_obj_set_style_radius(o, 0, LV_PART_ITEMS);
        else if (c->hairline_button) lv_obj_set_style_radius(o, 10, LV_PART_ITEMS);
        break;
    case KIT_TOGGLE:
        if (c->bracket_switch)
            kit_bracket_switch(o, theme_engine_font(c->switch_font), edge_ink(o, c->switch_on), edge_ink(o, c->switch_off));
        else if (c->square_switch) rounded_parts(o, (const int[]){0, 0, 0});
        else if (c->rounded_switch) rounded_parts(o, c->switch_radii);
        break;
    case KIT_SLIDER: case KIT_BAR:
        if (c->square_knob) {
            rounded_parts(o, c->slider_radii);
            lv_obj_set_style_bg_color(o, edge_ink(o, c->knob_role), LV_PART_KNOB);
            lv_obj_set_style_border_width(o, c->knob_width, LV_PART_KNOB);
            lv_obj_set_style_border_color(o, edge_ink(o, c->knob_edge), LV_PART_KNOB);
        } else if (c->square_slider) rounded_parts(o, (const int[]){0, 0, 0});
        else if (c->wash_slider) wash_slider(o, c);
        else if (c->rounded_slider && part == KIT_SLIDER) rounded_parts(o, c->slider_radii);
        else if (c->round_slider) {
            lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
            lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, LV_PART_KNOB);
        }
        break;
    case KIT_TEXTAREA: case KIT_ROLLER:
        if (c->paper_entry) {
            if (part == KIT_TEXTAREA) {
                lv_color_t paper = edge_ink(o, THEME_ENGINE_PAPER), ink = edge_ink(o, THEME_ENGINE_INK);
                lv_obj_set_style_bg_color(o, paper, 0);
                lv_obj_set_style_text_color(o, ink, 0);
                lv_obj_set_style_text_color(o, ink, LV_PART_TEXTAREA_PLACEHOLDER);
                lv_obj_set_style_border_color(o, ink, LV_PART_CURSOR);
                lv_obj_set_style_border_width(o, 2, LV_PART_CURSOR);
                lv_obj_set_style_border_side(o, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
                lv_obj_set_style_bg_color(o, ink, LV_PART_CURSOR);
                lv_obj_set_style_text_color(o, paper, LV_PART_CURSOR);
            }
            lv_obj_set_style_radius(o, 0, LV_PART_MAIN);
            lv_obj_set_style_radius(o, 0, LV_PART_SELECTED);
            lv_obj_set_style_bg_color(o, edge_ink(o, c->selected_fill), LV_PART_SELECTED);
            lv_obj_set_style_text_color(o, edge_ink(o, c->selected_text), LV_PART_SELECTED);
        } else if (c->square_entry) {
            lv_obj_set_style_radius(o, 0, LV_PART_MAIN);
            lv_obj_set_style_radius(o, 0, LV_PART_SELECTED);
        } else if (c->outlined_entry) frame(o, edge_ink(o, c->entry_border));
        else if (c->rounded_entry) {
            lv_obj_set_style_radius(o, c->entry_radius, LV_PART_MAIN);
            if (c->entry_selected_radius >= 0)
                lv_obj_set_style_radius(o, c->entry_selected_radius, LV_PART_SELECTED);
        }
        break;
    case KIT_TEXT: case KIT_ROW_SUB: case KIT_ICON:
        if (c->star && lv_obj_check_type(o, &lv_label_class) && !strcmp(lv_label_get_text(o), LV_SYMBOL_OK)) {
            lv_label_set_text(o, "*");
            lv_obj_set_style_text_font(o, theme_engine_font(c->star_font), 0);
        }
        break;
    default: break;
    }
}

static const theme_blob_edge_t component_edge = {THEME_CLR_DOT_GRID, 3};

static lv_color_t ink(int role)
{
    return theme_engine_ink(role, ui_current_accent());
}

static void component_pill(lv_obj_t *o, lv_color_t fill)
{
    kit_keep(o);
    lv_obj_set_style_bg_color(o, fill, 0);
    pill(o, &component_edge, 2);
}

typedef struct { lv_obj_t *hours, *minutes, *meridiem; } stepped_clock_t;

static void clock_destroy(lv_event_t *e)
{
    stepped_clock_t *c = lv_event_get_user_data(e);
    if (lv_obj_is_valid(c->hours)) lv_obj_delete(lv_obj_get_parent(c->hours));
    if (lv_obj_is_valid(c->minutes)) lv_obj_delete(lv_obj_get_parent(c->minutes));
    if (lv_obj_is_valid(c->meridiem)) lv_obj_delete(c->meridiem);
    free(c);
}

static void framed_clock_create(lv_obj_t *clock, const theme_clock_spec_t *spec)
{
    if (kit_component_state(clock, kit_parts_destroy)) return;
    kit_parts_t *state = kit_parts_attach(clock, 2);
    if (!state) return;
    lv_obj_t *root = lv_obj_get_parent(clock);
    lv_obj_t *caption = state->obj[0] = lv_label_create(root);
    lv_label_set_text(caption, "fig.1  TIME");
    lv_obj_set_style_text_font(caption, TF(UI_12), 0);
    lv_obj_set_style_text_color(caption, ink(spec->caption_role), 0);
    lv_obj_set_pos(caption, 84, 68);

    lv_obj_set_style_bg_color(clock, ink(spec->block_role), 0);
    lv_obj_set_style_bg_opa(clock, LV_OPA_COVER, 0);
    lv_obj_set_size(clock, 192, 48);
    lv_obj_set_style_pad_all(clock, 0, 0);
    lv_obj_set_style_pad_top(clock, (48 - lv_font_get_line_height(lv_obj_get_style_text_font(clock, 0))) / 2, 0);
    lv_obj_set_style_text_align(clock, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(clock, 84, 84);
    state->obj[1] = mer_label(root, TF(UI_12), ink(spec->meridiem_role));
    kit_framed_clock_update(clock, state->obj[1], lv_label_get_text(clock));
}

static void ghost_destroy(lv_event_t *e) { free(lv_event_get_user_data(e)); }

static void matrix_destroy(lv_event_t *e)
{
    kit_matrix_clock_t *m = lv_event_get_user_data(e);
    lv_obj_t *parts[] = {m->canvas, m->colon[0], m->colon[1], m->ampm};
    for (unsigned i = 0; i < sizeof parts / sizeof *parts; ++i)
        if (lv_obj_is_valid(parts[i])) lv_obj_delete(parts[i]);
    free(m->buf);
    free(m);
}

static kit_matrix_clock_t *matrix_create(lv_obj_t *clock, const theme_clock_spec_t *spec, int y)
{
    kit_matrix_clock_t *m = kit_component_state(clock, matrix_destroy);
    if (m) return m;
    m = calloc(1, sizeof *m);
    if (!m) return NULL;
    if (!kit_matrix_clock_create(m, lv_obj_get_parent(clock), y, ink(spec->matrix_ink), ink(spec->matrix_colon))) {
        free(m);
        return NULL;
    }
    if (!lv_obj_add_event_cb(clock, matrix_destroy, LV_EVENT_DELETE, m)) {
        lv_obj_delete(m->canvas);
        lv_obj_delete(m->colon[0]);
        lv_obj_delete(m->colon[1]);
        lv_obj_delete(m->ampm);
        free(m->buf);
        free(m);
        return NULL;
    }
    kit_matrix_clock_set(m, lv_label_get_text(clock));
    lv_obj_add_flag(clock, LV_OBJ_FLAG_HIDDEN);
    return m;
}

void theme_engine_clock_update(lv_obj_t *clock, const char *text)
{
    kit_matrix_clock_t *matrix = kit_component_state(clock, matrix_destroy);
    if (matrix) {
        kit_matrix_clock_set(matrix, text);
        return;
    }
    kit_ghost_clock_t *ghost = kit_component_state(clock, ghost_destroy);
    if (ghost) {
        kit_ghost_clock_update(clock, ghost, text);
        return;
    }
    if (active->home_clock.framed) {
        kit_parts_t *framed = kit_component_state(clock, kit_parts_destroy);
        if (framed && framed->count == 2) {
            kit_framed_clock_update(clock, framed->obj[1], text);
            return;
        }
    }
    stepped_clock_t *c = kit_component_state(clock, clock_destroy);
    if (!c) return;
    split_clock(text, c->hours, c->minutes);
    char hm[16], meridiem[8], lower[8];
    clock_parts(text, hm, sizeof hm, meridiem, sizeof meridiem);
    lv_label_set_text(c->meridiem, theme_lower(lower, sizeof lower, meridiem));
}

static lv_obj_t *clock_pill(lv_obj_t *root, const lv_font_t *font,
                            int fill, int role, int x, int y)
{
    lv_obj_t *part = lv_obj_create(root);
    lv_obj_remove_style_all(part);
    lv_obj_clear_flag(part, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(part, 130, 76);
    lv_obj_set_pos(part, x, y);
    component_pill(part, ink(fill));
    lv_obj_t *label = lv_label_create(part);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, ink(role), 0);
    lv_obj_center(label);
    return label;
}

static stepped_clock_t *clock_create(lv_obj_t *clock, const theme_clock_spec_t *spec,
                                     const lv_font_t *font, int y)
{
    stepped_clock_t *c = kit_component_state(clock, clock_destroy);
    if (c) return c;
    c = malloc(sizeof *c);
    if (!c) return NULL;
    if (!lv_obj_add_event_cb(clock, clock_destroy, LV_EVENT_DELETE, c)) {
        free(c);
        return NULL;
    }
    lv_obj_t *root = lv_obj_get_parent(clock);
    c->hours = clock_pill(root, font, spec->hours_fill, spec->hours_ink, 62, y);
    c->minutes = clock_pill(root, font, spec->minutes_fill, spec->minutes_ink, 168, y + 28);
    c->meridiem = mer_label(root, TF(UI_16), ink(spec->meridiem_role));
    lv_obj_align_to(c->meridiem, lv_obj_get_parent(c->minutes), LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -6);
    theme_engine_clock_update(clock, lv_label_get_text(clock));
    lv_obj_add_flag(clock, LV_OBJ_FLAG_HIDDEN);
    return c;
}

static void ghost_create(lv_obj_t *clock, const theme_clock_spec_t *spec)
{
    if (kit_component_state(clock, ghost_destroy)) return;
    kit_ghost_clock_t *state = malloc(sizeof *state);
    if (!state) return;
    if (!lv_obj_add_event_cb(clock, ghost_destroy, LV_EVENT_DELETE, state)) {
        free(state);
        return;
    }
    kit_ghost_clock_create(clock, state, spec->well_radius, ink(spec->well_role),
                           ink(spec->ghost_role), ink(spec->digit_role),
                           theme_engine_font(spec->meridiem_font));
    if (active->controls.plate_card) {
        lv_obj_t *well = lv_obj_get_parent(clock);
        kit_plate_edge(well, spec->well_radius, edge_ink(well, active->controls.card_edge));
    }
}

static void drafting_home(const home_parts_t *p)
{
    if (!kit_component_state(p->status, kit_parts_destroy)) {
        kit_parts_t *rules = kit_parts_attach(p->status, 2);
        if (rules) {
            rules->obj[0] = kit_rule(p->root, 0, 144, 360, 1, TC(BORDER_STRONG));
            rules->obj[1] = kit_rule(p->root, 180, 0, 1, 360, TC(BORDER_STRONG));
            lv_obj_move_to_index(rules->obj[0], 0);
            lv_obj_move_to_index(rules->obj[1], 0);
        }
    }
    lv_obj_set_pos(p->status, 0, 40);
    lv_obj_set_pos(p->date, 0, 160);
    lv_obj_set_pos(p->weather, 0, 180);
    lv_obj_set_pos(p->library, 72, 216);
    lv_obj_set_size(p->library, 156, 40);
    kit_outline(p->library, TC(ACCENT_PRIMARY));
    home_library_fit(p->library);
    lv_obj_set_pos(p->search, 240, 216);
    lv_obj_set_size(p->search, 48, 40);
    kit_outline(p->search, TC(ACCENT_PRIMARY));
    lv_obj_set_pos(p->np, 60, 264);
    lv_obj_set_size(p->np, 240, 48);
    kit_outline(p->np, TC(ACCENT_PRIMARY));
    lv_obj_set_style_bg_color(p->np, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(p->np, LV_OPA_COVER, 0);
    lv_obj_set_pos(p->np_thumb, 8, active->waveform_thumb ? 2 : 12);
    if (!active->waveform_thumb) lv_obj_set_size(p->np_thumb, 24, 24);
    lv_obj_set_pos(p->np_title, 36, 6);
    lv_obj_set_width(p->np_title, 150);
    lv_obj_set_pos(p->np_artist, 36, 26);
    lv_obj_set_width(p->np_artist, 150);
    lv_obj_set_pos(p->pp, 190, 3);
    lv_obj_set_size(p->pp, 42, 42);
}

static void text_block_create(lv_obj_t *clock)
{
    const theme_clock_spec_t *spec = &active->home_clock;
    kit_text_block(clock, spec->block_width, spec->block_height, spec->block_gap, ink(spec->block_role),
                   theme_engine_font(spec->meridiem_font), ink(spec->meridiem_role));
}

static void paper_scrap(lv_obj_t *obj, lv_color_t fill)
{
    kit_scrap(obj, fill, ink(THEME_ENGINE_INK), TC(DECOR_2), 2, 2, 2);
}

static void digit_tile_update(lv_obj_t *clock, const char *t)
{
    kit_parts_t *tiles = kit_component_state(clock, kit_parts_destroy);
    if (!tiles) return;
    lv_obj_t *colon = tiles->obj[4], *meridiem = tiles->obj[5];
    char hm[16], mer[8]; clock_parts(t, hm, sizeof hm, mer, sizeof mer);
    char low[8]; lv_label_set_text(meridiem, theme_lower(low, sizeof low, mer));
    if(mer[0]) lv_obj_clear_flag(meridiem, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(meridiem, LV_OBJ_FLAG_HIDDEN);
    t = hm;
    char d[4] = { '-', '-', '-', '-' };
    const char *c = t ? strchr(t, ':') : NULL;
    if(c){
        int n = (int)(c - t);
        d[0] = n >= 2 ? t[n - 2] : ' '; d[1] = n >= 1 ? t[n - 1] : '-';
        d[2] = c[1] ? c[1] : '-'; d[3] = c[1] && c[2] ? c[2] : '-';
    }
    static const int X[4] = { 48, 112, 192, 256 };
    int shift = d[0] == ' ' ? -32 : 0;                          /* a one-digit hour: the tiles close up, centred */
    for(int i = 0; i < 4; i++){
        char s[2] = { d[i], 0 };
        lv_obj_t *tile = tiles->obj[i];
        lv_label_set_text(lv_obj_get_child(tile, 0), s);
        if(i == 0 && d[0] == ' ') lv_obj_add_flag(tile, LV_OBJ_FLAG_HIDDEN); else lv_obj_clear_flag(tile, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_x(tile, X[i] + shift);
    }
    lv_obj_set_x(colon, 165 + shift);             /* its 30 px cell centred between the pairs */
    lv_obj_align_to(meridiem, tiles->obj[3], LV_ALIGN_OUT_BOTTOM_RIGHT, 0, 4);
}

static void digit_tile_create(lv_obj_t *root, lv_obj_t *clock, const theme_clock_spec_t *spec)
{
    if (kit_component_state(clock, kit_parts_destroy)) return;
    kit_parts_t *tiles = kit_parts_attach(clock, 6);
    if (!tiles) return;
    lv_obj_add_flag(clock, LV_OBJ_FLAG_HIDDEN);
    /* 264 px wide, centred: 8 px between a pair, 24 for the colon; low enough that no corner meets the round glass.
     * Mirrored about the centre; the jitter is vertical */
    static const int X[4] = { 48, 112, 192, 256 }, Y[4] = { 64, 58, 66, 60 };
    for(int i = 0; i < 4; i++){
        lv_obj_t *tile = lv_obj_create(root);
        lv_obj_remove_style_all(tile);
        lv_obj_clear_flag(tile, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(tile, 56, 70);
        lv_obj_set_pos(tile, X[i], Y[i]);
        lv_obj_set_style_bg_color(tile, ink(spec->tiles[i][0]), 0);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
        kit_keep(tile);
        tiles->obj[i] = tile;
        lv_obj_t *digit = lv_label_create(tile);
        lv_obj_set_style_text_font(digit, TF(CLOCK), 0);
        lv_obj_set_style_text_color(digit, ink(spec->tiles[i][1]), 0);
        lv_obj_center(digit);
    }
    lv_obj_t *colon = lv_label_create(root);
    lv_label_set_text(colon, ":");
    lv_obj_set_style_text_font(colon, TF(CLOCK), 0);
    lv_obj_set_style_text_color(colon, ink(spec->colon_role), 0);
    lv_obj_set_pos(colon, 165, 68);
    tiles->obj[4] = colon;
    lv_obj_t *meridiem = tiles->obj[5] = mer_label(root, TF(UI_12), ink(spec->meridiem_role));
    lv_obj_set_style_bg_color(meridiem, ink(spec->meridiem_fill), 0);           /* "pm" on a strip of magenta tape */
    lv_obj_set_style_bg_opa(meridiem, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(meridiem, 4, 0);
    digit_tile_update(clock, lv_label_get_text(clock));
}

static void cutout_home(const home_parts_t *p)
{
    lv_obj_set_pos(p->status, 0, 22);
    if (active->home_clock.digit_tile)
        digit_tile_create(p->root, p->clock, &active->home_clock);
    else lv_obj_align(p->clock, LV_ALIGN_TOP_MID, 0, 58);
    /* the date on a highlighter stroke */
    lv_obj_set_style_bg_color(p->date, TC(DECOR_1), 0);
    lv_obj_set_style_bg_opa(p->date, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(p->date, ink(active->home_date_role), 0);
    lv_obj_set_style_pad_hor(p->date, 14, 0);
    lv_obj_set_style_pad_ver(p->date, 2, 0);
    lv_obj_set_width(p->date, LV_SIZE_CONTENT);
    lv_obj_align(p->date, LV_ALIGN_TOP_MID, -6, 146);
    lv_obj_set_pos(p->weather, 0, 176);
    lv_obj_set_pos(p->library, 66, 210); lv_obj_set_size(p->library, 150, 42);
    paper_scrap(p->library, ink(THEME_ENGINE_PAPER));
    home_library_fit(p->library);
    lv_obj_set_pos(p->search, 232, 210); lv_obj_set_size(p->search, 56, 42);
    paper_scrap(p->search, TC(DECOR_1));
    home_search_glyph(p->search, TC(DECOR_2));
    /* now playing: a paper scrap with a strip of magenta tape */
    lv_obj_set_pos(p->np, 58, 266); lv_obj_set_size(p->np, 236, 44);
    paper_scrap(p->np, ink(THEME_ENGINE_PAPER));
    int text_x = 34;
    if (active->glyph_thumb) {
        home_set_art_enabled(0);
        lv_obj_set_pos(p->np_thumb, 8, 12);
        lv_obj_set_size(p->np_thumb, 22, 20);
        lv_obj_set_style_radius(p->np_thumb, 0, 0);
        lv_obj_set_style_bg_opa(p->np_thumb, LV_OPA_TRANSP, 0);
    } else if (active->thumb_indicator) {
        home_set_art_enabled(0);
        lv_obj_set_pos(p->np_thumb, 10, 14);
        lv_obj_set_size(p->np_thumb, 16, 16);
        lv_obj_set_style_radius(p->np_thumb, 0, 0);
        lv_obj_add_flag(p->np_glyph, LV_OBJ_FLAG_HIDDEN);
    } else if (active->waveform_thumb) {
        home_set_art_enabled(0);
        kit_waveform_thumb(p, ink(active->waveform_ring), ink(active->waveform_bar));
        lv_obj_align(p->np_thumb, LV_ALIGN_LEFT_MID, 6, 0);
        text_x = 56;
    } else {
        home_set_art_enabled(1);
        lv_obj_set_size(p->np_thumb, 42, 42);
        lv_obj_align(p->np_thumb, LV_ALIGN_LEFT_MID, 6, 0);
        text_x = 56;
    }
    kit_keep(p->np_thumb);
    lv_obj_set_pos(p->np_title, text_x, 4);
    lv_obj_set_width(p->np_title, 184 - text_x);
    lv_obj_set_pos(p->np_artist, text_x, 23);
    lv_obj_set_width(p->np_artist, 184 - text_x);
    lv_obj_set_style_text_color(p->np_title, ink(THEME_ENGINE_INK), 0);
    lv_obj_set_style_text_color(p->np_artist, ink(THEME_ENGINE_INK), 0);
    lv_obj_set_pos(p->pp, 186, 0); lv_obj_set_size(p->pp, 42, 38);
    lv_obj_set_style_text_color(p->pp_label, ink(active->home_play_role), 0);
    kit_parts_t *parts = kit_component_state(p->np, kit_parts_destroy);
    if (parts) return;
    parts = kit_parts_attach(p->np, 1);
    if (!parts) return;
    lv_obj_t *tape = parts->obj[0] = lv_obj_create(p->root);
    lv_obj_remove_style_all(tape);
    lv_obj_clear_flag(tape, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(tape, 34, 10); lv_obj_set_pos(tape, 50, 260);
    lv_obj_set_style_bg_color(tape, TC(ACCENT_PRIMARY), 0);
    lv_obj_set_style_bg_opa(tape, LV_OPA_80, 0);
    lv_label_set_text(p->hint, ">>");
    lv_obj_set_style_text_font(p->hint, TF(UI_12), 0);
}

static void home_layout(const home_parts_t *p)
{
    if (active->home_cutout) { cutout_home(p); return; }
    if (active->home_clock.matrix) matrix_create(p->clock, &active->home_clock, 50);
    if (active->waveform_thumb) {
        kit_waveform_thumb(p, ink(active->waveform_ring), ink(active->waveform_bar));
        home_set_art_enabled(0);
    }
    if (active->home_command) {
        kit_command_home(p, ink(active->home_date_role), ink(active->home_status_role),
                         active->home_clock.text_block ? text_block_create : NULL);
        return;
    }
    if (active->home_drafting) {
        drafting_home(p);
        if (active->home_clock.framed) framed_clock_create(p->clock, &active->home_clock);
        return;
    }
    if (active->home_matrix) {
        if (!active->home_clock.matrix) lv_obj_set_pos(p->clock, 0, 50);
        home_matrix_layout(p);
        return;
    }
    if (active->thumb_indicator) {
        kit_faceplate_thumb(p);
        home_set_art_enabled(0);
    }
    if (active->home_faceplate) {
        lv_obj_set_pos(p->status, 0, 38);
        if (active->home_clock.ghost) ghost_create(p->clock, &active->home_clock);
        else lv_obj_align(p->clock, LV_ALIGN_TOP_MID, 0, 62);
        lv_obj_set_pos(p->date, 0, 162);
        lv_obj_set_pos(p->weather, 0, 186);
        kit_faceplate_home(p);
        if (active->waveform_thumb) lv_obj_set_pos(p->np_thumb, 9, 0);
        return;
    }
    if (active->home_clock.stepped)
        clock_create(p->clock, &active->home_clock, TF(CLOCK), 56);
    if (!active->home_stepped) return;
    if (!active->home_clock.stepped) {
        lv_obj_set_pos(p->clock, 62, 56);
        lv_obj_set_width(p->clock, 236);
    }
    lv_obj_set_pos(p->status, 0, 30);
    lv_obj_set_pos(p->date, 0, 168);
    lv_obj_set_pos(p->weather, 0, 188);
    lv_obj_set_pos(p->library, 62, 222);
    lv_obj_set_size(p->library, 186, 42);
    component_pill(p->library, TC(SURFACE));
    home_library_fit(p->library);
    lv_obj_set_pos(p->search, 256, 222);
    lv_obj_set_size(p->search, 42, 42);
    component_pill(p->search, TC(SURFACE));
    lv_obj_set_pos(p->np, 62, 274);
    lv_obj_set_size(p->np, 236, 48);
    component_pill(p->np, TC(SURFACE));
    if (active->waveform_thumb) {
        lv_obj_set_pos(p->np_thumb, 8, 2);
    } else {
        lv_obj_set_pos(p->np_thumb, 8, 6);
        lv_obj_set_size(p->np_thumb, 38, 38);
    }
    lv_obj_set_pos(p->np_title, 54, 6);
    lv_obj_set_width(p->np_title, 130);
    lv_obj_set_pos(p->np_artist, 54, 26);
    lv_obj_set_width(p->np_artist, 130);
    lv_obj_set_pos(p->pp, 184, 1);
    lv_obj_set_size(p->pp, 44, 44);
    lv_obj_set_style_bg_color(p->pp, TC(ACCENT_PRIMARY), 0);
    lv_obj_set_style_bg_opa(p->pp, LV_OPA_COVER, 0);
    kit_tag_fill(p->pp, KIT_ICON_BUTTON, KIT_FILL_PRIMARY);
}

static void home(const home_parts_t *p)
{
    if (active->home_poster) {
        const theme_clock_spec_t *clock = &active->home_clock;
        kit_poster_home(p, ink(clock->hours_ink), ink(clock->minutes_ink), ink(clock->meridiem_role),
                        ink(active->home_play_role), active->thumb_none);
        return;
    }
    home_layout(p);
    if (!active->glyph_thumb) return;

    const theme_glyph_spec_t *glyph = &active->thumb;
    theme_face_t face = theme_font_size() == 2 ? glyph->large : glyph->font;
    home_set_art_enabled(0);
    kit_keep(p->np_thumb);
    lv_obj_set_style_radius(p->np_thumb, 0, 0);
    lv_obj_set_style_bg_opa(p->np_thumb, LV_OPA_TRANSP, 0);
    lv_label_set_text(p->np_glyph, glyph->text);
    lv_obj_center(p->np_glyph);
    lv_obj_set_style_text_font(p->np_glyph,
                           glyph_font(p->np_glyph, glyph->text, face, p), 0);
    lv_obj_set_style_text_color(p->np_glyph, ink(glyph->role), 0);
    kit_keep(p->np_glyph);
}

#define TAIL_ARCS 5
typedef struct { lv_obj_t *arc[TAIL_ARCS]; int bucket; } segmented_progress_t;

static void progress_destroy(lv_event_t *e)
{
    segmented_progress_t *p = lv_event_get_user_data(e);
    for (int i = 0; i < TAIL_ARCS; ++i)
        if (lv_obj_is_valid(p->arc[i])) lv_obj_delete(p->arc[i]);
    free(p);
}

static void bezel_destroy(lv_event_t *e)
{
    kit_bezel_ticks_t *state = lv_event_get_user_data(e);
    if (state->draw) lv_obj_delete(state->draw);
    free(state);
}

static void bezel_create(lv_obj_t *ring)
{
    if (kit_component_state(ring, bezel_destroy)) return;
    kit_bezel_ticks_t *state = calloc(1, sizeof *state);
    if (!state) return;
    if (!lv_obj_add_event_cb(ring, bezel_destroy, LV_EVENT_DELETE, state)) {
        free(state);
        return;
    }
    kit_bezel_create(lv_obj_get_parent(ring), state, ink(active->tick_unlit));
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, LV_PART_KNOB);
}

enum { PROGRESS_DOTS = 112 };
typedef struct {
    lv_obj_t *dot[PROGRESS_DOTS];
    int bucket;
    lv_color_t lit;
} dotted_progress_t;

static void dotted_destroy(lv_event_t *e)
{
    dotted_progress_t *p = lv_event_get_user_data(e);
    for (int i = 0; i < PROGRESS_DOTS; ++i)
        if (lv_obj_is_valid(p->dot[i])) lv_obj_delete(p->dot[i]);
    free(p);
}

static void dotted_create(lv_obj_t *ring)
{
    if (kit_component_state(ring, dotted_destroy)) return;
    dotted_progress_t *p = calloc(1, sizeof *p);
    if (!p) return;
    if (!lv_obj_add_event_cb(ring, dotted_destroy, LV_EVENT_DELETE, p)) {
        free(p);
        return;
    }
    int radius = active->arc_diameter / 2 - 3;
    lv_color_t dim = ink(active->tick_unlit);
    for (int i = 0; i < PROGRESS_DOTS; ++i) {
        double a = (127 + 286.0 * i / (PROGRESS_DOTS - 1)) * 3.141592653589793 / 180.0;
        p->dot[i] = kit_ring_dot(lv_obj_get_parent(ring), 178 + (int)lround(radius * cos(a)),
                                178 + (int)lround(radius * sin(a)), dim);
    }
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, LV_PART_KNOB);
}

static void dotted_update(dotted_progress_t *p, int value)
{
    int bucket = LV_CLAMP(0, (value * PROGRESS_DOTS + 500) / 1000, PROGRESS_DOTS);
    lv_color_t lit = ui_current_accent(), dim = ink(active->tick_unlit);
    int lo = lv_color_eq(lit, p->lit) ? LV_MIN(bucket, p->bucket) : 0;
    int hi = LV_MAX(bucket, p->bucket);
    for (int i = lo; i < hi; ++i)
        lv_obj_set_style_bg_color(p->dot[i], i < bucket ? lit : dim, 0);
    p->bucket = bucket;
    p->lit = lit;
}

void theme_engine_progress_opa(lv_obj_t *ring, lv_opa_t opa)
{
    kit_bezel_ticks_t *state = kit_component_state(ring, bezel_destroy);
    if (state) kit_bezel_opa(state, opa);
    dotted_progress_t *p = kit_component_state(ring, dotted_destroy);
    if (p)
        for (int i = 0; i < PROGRESS_DOTS; ++i) lv_obj_set_style_opa(p->dot[i], opa, 0);
}

void theme_engine_progress_create(lv_obj_t *ring)
{
    if (active->dotted_progress) {
        dotted_create(ring);
        return;
    }
    if (active->bezel_progress) {
        bezel_create(ring);
        return;
    }
    if (kit_component_state(ring, progress_destroy)) return;
    segmented_progress_t *p = malloc(sizeof *p);
    if (!p) return;
    if (!lv_obj_add_event_cb(ring, progress_destroy, LV_EVENT_DELETE, p)) {
        free(p);
        return;
    }
    p->bucket = -1;
    for (int i = 0; i < TAIL_ARCS; ++i) {
        lv_obj_t *arc = lv_arc_create(lv_obj_get_parent(ring));
        lv_obj_set_size(arc, lv_obj_get_width(ring), lv_obj_get_height(ring));
        lv_obj_align(arc, LV_ALIGN_CENTER, 0, 0);
        lv_arc_set_rotation(arc, 127);
        lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_arc_width(arc, 12, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(arc, ink(active->arc_fill), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(arc, i == 0 ? LV_OPA_COVER : 190 - 43 * (i - 1), LV_PART_INDICATOR);
        lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(arc, LV_OBJ_FLAG_HIDDEN);
        p->arc[i] = arc;
    }
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_INDICATOR);
}

void theme_engine_progress_update(lv_obj_t *ring, int value)
{
    if (active->dotted_progress) {
        dotted_progress_t *dots = kit_component_state(ring, dotted_destroy);
        if (dots) dotted_update(dots, value);
        else if (lv_arc_get_value(ring) != value) lv_arc_set_value(ring, value);
        return;
    }
    kit_bezel_ticks_t *state = kit_component_state(ring, bezel_destroy);
    if (state) {
        kit_bezel_update(state, value, ink(active->tick_unlit), ink(active->tick_lit));
        return;
    }
    segmented_progress_t *p = kit_component_state(ring, progress_destroy);
    if (!p) return;
    int bucket = (value * 143 + 500) / 1000;
    if (bucket == p->bucket) return;
    p->bucket = bucket;
    int end = bucket * 2;
    for (int i = 0; i < TAIL_ARCS; ++i) {
        int from = i == 0 ? 0 : end - (TAIL_ARCS - i) * 5;
        int to = i == 0 ? end - 20 : from + 5;
        from = LV_MAX(0, from);
        to = LV_MIN(end, to);
        if (to > from) lv_arc_set_angles(p->arc[i], from, to);
        rx_show(p->arc[i], to > from);
    }
}

static void draw_cover(lv_event_t *e)
{
    lv_obj_t *note = lv_event_get_user_data(e);
    if (lv_obj_has_flag(note, LV_OBJ_FLAG_HIDDEN)) return;
    lv_area_t box;
    lv_obj_get_coords(lv_event_get_target(e), &box);
    kit_draw_blob(lv_event_get_layer(e), &box, ink(active->pebble_fill), LV_OPA_COVER);
}

static void ringed_key(lv_obj_t *key, lv_obj_t *label, lv_color_t fill, lv_color_t color)
{
    kit_keep(key);
    lv_obj_set_style_radius(key, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(key, fill, 0);
    lv_obj_set_style_bg_opa(key, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(key, 2, 0);
    lv_obj_set_style_border_color(key, color, 0);
    lv_obj_set_style_border_opa(key, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(label, color, 0);
}

static void cross(lv_obj_t *root, lv_obj_t **lines, int x, int y, lv_color_t color)
{
    lines[0] = kit_rule(root, x - 7, y, 15, 1, color);
    lines[1] = kit_rule(root, x, y - 7, 1, 15, color);
}

static void taped_np(const np_parts_t *p)
{
    if (kit_component_state(p->ring, kit_parts_destroy)) return;
    kit_parts_t *parts = kit_parts_attach(p->ring, 3);
    if (!parts) return;
    lv_obj_add_flag(p->ring, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(p->backdrop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(p->cover, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_update_layout(p->root);
    lv_area_t a; lv_obj_get_coords(p->cover, &a);
    lv_color_t tape = ink(active->cover_tape);
    lv_opa_t opa = (active->cover_tape_opa * 255) / 100;
    parts->obj[0] = kit_cover_tape(p->root, a.x1 + 6, a.y1 - 6, tape, opa);
    parts->obj[1] = kit_cover_tape(p->root, a.x2 - 44, a.y2 - 6, tape, opa);
    lv_obj_set_style_text_font(p->title, theme_engine_font(active->np_title), 0);
    lv_obj_set_style_text_color(p->title, ink(active->np_title_role), 0);
    kit_keep(p->title);
    lv_obj_align(p->title, LV_ALIGN_TOP_MID, 0, 190);
    lv_obj_align(p->artist, LV_ALIGN_TOP_MID, 0, 222);
    lv_obj_add_flag(p->album, LV_OBJ_FLAG_HIDDEN);          /* music albums stay on Song Info; book status uses the paper strip */
    /* The chapter and Beam status share the strip at the cover's foot. */
    lv_obj_set_width(p->album, 208);
    lv_obj_set_style_text_color(p->album, ink(THEME_ENGINE_INK), 0);
    lv_obj_set_style_pad_hor(p->album, 6, 0);
    lv_obj_set_style_text_align(p->album, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(p->album, ink(THEME_ENGINE_PAPER), 0);
    lv_obj_set_style_bg_opa(p->album, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_ver(p->album, 2, 0);
    lv_obj_align(p->album, LV_ALIGN_TOP_MID, 0, 152);
    lv_obj_t *bar = parts->obj[2] = lv_bar_create(p->root);                 /* the highlighter stroke is the seek bar */
    lv_obj_set_size(bar, 200, 10);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 246);
    lv_obj_set_style_radius(bar, 0, LV_PART_MAIN); lv_obj_set_style_radius(bar, 0, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, ink(active->bar_track), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, ink(active->bar_fill), LV_PART_INDICATOR);
    lv_obj_set_style_border_width(bar, active->bar_width, 0);
    lv_obj_set_style_border_color(bar, ink(active->bar_border), 0);
    lv_obj_set_style_pad_all(bar, active->bar_pad, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    if (p->seek_line) p->seek_line(bar);
    lv_obj_align(p->elapsed, LV_ALIGN_TOP_LEFT, 80, 258);
    lv_obj_set_style_text_align(p->elapsed, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_align(p->remain, LV_ALIGN_TOP_RIGHT, -80, 258);
    lv_obj_set_style_text_align(p->remain, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_add_flag(p->sep, LV_OBJ_FLAG_HIDDEN);
    /* stamped keys: prev / play / next on paper, play in magenta */
    lv_obj_t *tr[3] = { p->prev, p->pp, p->next };
    for(int i = 0; i < 3; i++){
        lv_obj_set_style_text_font(tr[i], TF(UI_20), 0);
        lv_obj_set_size(tr[i], i == 1 ? 56 : 48, 44);
        lv_obj_set_style_text_align(tr[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(tr[i], 6, 0);                  /* 44 - 6 - 2 x 2 border = 34 >= the glyph face */
        paper_scrap(tr[i], i == 1 ? ink(active->play_role) : ink(THEME_ENGINE_PAPER));
        lv_obj_set_style_text_color(tr[i], i == 1 ? TC(ON_ACCENT) : ink(THEME_ENGINE_INK), 0);
        lv_obj_align(tr[i], LV_ALIGN_TOP_MID, (i - 1) * 66, 280);
        lv_obj_set_ext_click_area(tr[i], 4);
    }
    ui_np_pp_filled(1);
    /* shuffle / heart (or moon) out towards the rim, clear of the taped cover (cover 106..254) */
    lv_obj_set_size(p->mode, 40, 36); lv_obj_align(p->mode, LV_ALIGN_TOP_MID, -118, 136);
    lv_obj_set_size(p->fav, 40, 36);  lv_obj_align(p->fav, LV_ALIGN_TOP_MID, 118, 136);
    lv_obj_set_size(p->sleep, 40, 36); lv_obj_align(p->sleep, LV_ALIGN_TOP_MID, 118, 136);
    lv_obj_set_size(p->beam, 40, 36); lv_obj_align(p->beam, LV_ALIGN_TOP_MID, 118, 94);    /* 18: above the heart: below it the title runs */
    lv_obj_add_flag(p->dots[0], LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(p->dots[1], LV_OBJ_FLAG_HIDDEN);
}

static void split_art(const np_parts_t *p)
{
    ui_np_backdrop_enabled(active->np_backdrop);
    const kit_split_art_t paint = {
        .field = ink(active->art_field), .rule = ink(active->split_rule), .rule_width = active->split_rule_width,
        .triangle = active->triangle_placeholder, .missing = ink(active->triangle_role), .play = ink(active->play_role),
        .track = ink(active->bar_track), .fill = ink(active->bar_fill), .border = ink(active->bar_border),
        .border_width = active->bar_width, .pad = active->bar_pad,
    };
    kit_split_art(p, &paint);
}

static void split_receiver(const rx_parts_t *p, rx_state_t *s)
{
    kit_split_receiver(p, s, receiver_ink);
}

static void taped_receiver(const rx_parts_t *p, rx_state_t *s)
{
    kit_taped_receiver(p, s, receiver_ink, receiver_ink(THEME_ENGINE_PAPER), receiver_ink(THEME_ENGINE_INK));
}

static void local_parts(const np_parts_t *p)
{
    if ((active->crop_marks || active->dimension_rules) && !kit_component_state(p->ring, kit_parts_destroy)) {
        int crop = active->crop_marks ? 8 : 0;
        kit_parts_t *marks = kit_parts_attach(p->ring, crop + (active->dimension_rules ? 6 : 0));
        if (marks && active->crop_marks) {
            lv_obj_update_layout(p->root);
            lv_area_t a;
            lv_obj_get_coords(p->cover, &a);
            for (int i = 0; i < 4; ++i)
                cross(p->root, marks->obj + 2 * i, i & 1 ? a.x2 + 10 : a.x1 - 10,
                      i & 2 ? a.y2 + 10 : a.y1 - 10, ink(active->crop_role));
        }
        if (marks && active->dimension_rules) {
            lv_color_t color = ink(active->dimension_role);
            for (int i = 0; i < 2; ++i) {
                int x = 112 + i * 86;
                marks->obj[crop + 3 * i] = kit_rule(p->root, x, 340, 50, 1, color);
                marks->obj[crop + 3 * i + 1] = kit_rule(p->root, x, 337, 1, 7, color);
                marks->obj[crop + 3 * i + 2] = kit_rule(p->root, x + 49, 337, 1, 7, color);
            }
        }
    }
    if (active->ringed_play) {
        lv_obj_set_size(p->pp, active->play_size, active->play_size);
        ringed_key(p->pp, p->pp, TC(CANVAS), ink(active->play_role));
        lv_obj_set_style_text_align(p->pp, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(p->pp, 8, 0);
        lv_obj_align(p->pp, LV_ALIGN_TOP_MID, 0, active->transport_y - 10);
        lv_obj_set_ext_click_area(p->pp, 4);
        np_sides_on_cover(p, 0);
    }
    if (active->plate_play) {
        kit_play_plate(p->pp, active->play_size);
        np_sides_on_cover(p, 0);
    }
    if (active->disc_play) {
        lv_obj_set_size(p->pp, active->play_size, active->play_size);
        kit_disc_face(p->pp, p->pp, ui_current_accent(), TC(ON_ACCENT));
        lv_obj_set_style_text_align(p->pp, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(p->pp, 9, 0);
        lv_obj_align(p->pp, LV_ALIGN_TOP_MID, 0, 264);
        ui_np_pp_filled(1);
        np_sides_on_cover(p, 0);
    }
    if (active->split_times)
        kit_split_times(p, theme_engine_font(active->times_font), ink(active->times_role));
    if (active->segmented_progress) {
        lv_obj_set_style_arc_rounded(p->ring, true, LV_PART_MAIN);
        lv_obj_set_style_arc_rounded(p->ring, true, LV_PART_INDICATOR);
        theme_engine_progress_create(p->ring);
    }
    if (active->pebble_placeholder) {
        lv_obj_set_style_bg_opa(p->cover, LV_OPA_TRANSP, 0);
        lv_obj_remove_event_cb(p->cover, draw_cover);
        lv_obj_add_event_cb(p->cover, draw_cover, LV_EVENT_DRAW_MAIN_BEGIN, p->cover_note);
    }
    if (active->pill_play) {
        lv_obj_set_size(p->pp, 64, 44);
        component_pill(p->pp, TC(ACCENT_PRIMARY));
        ui_np_pp_filled(1);
        lv_obj_set_style_pad_top(p->pp, 5, 0);
        lv_obj_align(p->pp, LV_ALIGN_TOP_MID, 0, 266);
        lv_obj_set_ext_click_area(p->pp, 4);
    }
}

static void np_readout(const np_parts_t *p)
{
    const kit_readout_t colors = {
        ink(active->key_value_role), ink(active->play_role), ink(active->transport_border_role),
        ink(active->bar_track), ink(active->bar_fill), ink(active->bar_border), active->bar_width, active->bar_pad
    };
    kit_np_readout(p, &colors);
}

static void receiver_readout(const rx_parts_t *p, rx_state_t *s)
{
    kit_rx_readout(p, s, receiver_ink);
}

static void duration_column(lv_obj_t *row, lv_obj_t *title, lv_obj_t *sub, lv_obj_t *value, kit_value_kind_t kind)
{
    if (kind != KIT_VALUE_DURATION) return;
    kit_duration_column(title, sub, value, theme_engine_font(active->duration_font),
                        edge_ink(row, active->duration_role), active->duration_title_width);
}

static void receiver_text(lv_obj_t *obj, theme_rx_text_t text)
{
    lv_obj_set_style_text_font(obj, theme_engine_font(text.face), 0);
    lv_obj_set_style_text_color(obj, receiver_ink(text.role), 0);
    lv_obj_set_style_text_letter_space(obj, text.tracking, 0);
}

static void receiver_marks_create(const rx_parts_t *p, const theme_rx_spec_t *r)
{
    if (kit_component_state(p->arc, kit_parts_destroy)) return;
    kit_parts_t *state = kit_parts_attach(p->arc, 5);
    if (!state) return;
    if (r->crop_marks) {
        lv_color_t color = receiver_ink(r->crop_role);
        cross(p->root, state->obj, 96, 34, color);
        cross(p->root, state->obj + 2, 274, 34, color);
    }
    if (r->dashed_slot) {
        static const lv_point_precise_t box[] = {{0, 0}, {88, 0}, {88, 88}, {0, 88}, {0, 0}};
        lv_obj_t *slot = state->obj[4] = lv_line_create(p->root);
        lv_line_set_points(slot, box, 5);
        lv_obj_set_pos(slot, 136, 62);
        lv_obj_set_style_line_width(slot, 1, 0);
        lv_obj_set_style_line_color(slot, receiver_ink(THEME_CLR_BORDER_STRONG), 0);
        lv_obj_set_style_line_dash_width(slot, 4, 0);
        lv_obj_set_style_line_dash_gap(slot, 3, 0);
    }
}

static const char image_tag;
static lv_obj_t *asset_widget(lv_obj_t *parent, int index)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
        lv_obj_t *obj = lv_obj_get_child(parent, i);
        if (lv_obj_get_user_data(obj) == &image_tag) return obj;
    }
    lv_obj_t *obj = lv_image_create(parent);
    if (!obj) return NULL;
    kit_keep(obj);
    lv_obj_set_user_data(obj, (void *)&image_tag);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_image_set_src(obj, &active->images[index]);
    lv_obj_center(obj);
    return obj;
}

static void receiver_parts(const rx_parts_t *p, rx_state_t *s)
{
    const theme_rx_spec_t *r = &active->receiver;
    if (s->first) {
        if (r->dotted_rim) kit_dotted_rim(p->arc, receiver_ink(r->rim_track));
        if (r->no_rim) lv_obj_set_style_arc_opa(p->arc, LV_OPA_TRANSP, LV_PART_MAIN);
        if (r->edged_frame) {
            if (active->controls.framed_card)
                theme_engine_style_widget(p->frame, KIT_CARD, KIT_FILL_NEUTRAL);
            if (active->controls.rule_card && !r->frame_width)
                theme_engine_style_widget(p->frame, KIT_CARD, KIT_FILL_NEUTRAL);
            else {
                lv_obj_set_style_border_width(p->frame, r->frame_width, 0);
                lv_obj_set_style_border_color(p->frame, receiver_ink(r->frame_edge), 0);
                lv_obj_set_style_border_opa(p->frame, LV_OPA_COVER, 0);
            }
            kit_keep(p->frame);
            lv_obj_set_style_radius(p->frame, r->frame_radius, 0);
        }
        if (r->segment_times) {
            receiver_text(p->elapsed, (theme_rx_text_t){r->times_font, r->times_role, 0});
            receiver_text(p->remain, (theme_rx_text_t){r->times_font, r->times_role, 0});
            lv_obj_set_style_text_align(p->elapsed, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_align(p->remain, LV_TEXT_ALIGN_LEFT, 0);
            lv_label_set_long_mode(p->elapsed, LV_LABEL_LONG_CLIP);
            lv_label_set_long_mode(p->remain, LV_LABEL_LONG_CLIP);
        }
        if (r->crop_marks || r->dashed_slot) receiver_marks_create(p, r);
        if (r->times_below)
            rx_times_style(p, theme_engine_font(r->times_font), receiver_ink(r->times_role));
        if (r->ringed) {
            ringed_key(p->key[1], p->label[1], receiver_ink(THEME_CLR_CANVAS), receiver_ink(r->key_role));
            if (active->controls.outline_button)
                theme_engine_style_widget(p->key[1], KIT_ICON_BUTTON, KIT_FILL_NEUTRAL);
        }
        if (r->ring) {
            lv_obj_set_size(p->arc, r->diameter, r->diameter);
            lv_obj_set_style_arc_width(p->arc, r->rim_width, LV_PART_MAIN);
            lv_obj_set_style_arc_rounded(p->arc, r->rim_rounded, LV_PART_MAIN);
            lv_obj_set_style_arc_color(p->arc, receiver_ink(r->rim_track), LV_PART_MAIN);
            lv_obj_set_style_arc_width(p->arc, r->rim_width, LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(p->arc, r->rim_rounded, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(p->arc, receiver_ink(r->rim_fill), LV_PART_INDICATOR);
        }
        if (r->glyph && !r->dotted_rim) lv_obj_move_foreground(p->icon);
        if (r->text_styles)
            for (int i = 0; i < 5; ++i) receiver_text(p->text[i], r->text[i]);
        if (r->plain_tag || r->bracketed) receiver_text(p->text[0], r->tag);
        if (r->chip) {
            lv_obj_set_width(p->text[0], r->tag_width);
            receiver_text(p->text[0], r->tag);
            lv_obj_set_style_bg_color(p->text[0], receiver_ink(THEME_CLR_SURFACE), 0);
            lv_obj_set_style_bg_opa(p->text[0], LV_OPA_COVER, 0);
            lv_obj_set_style_radius(p->text[0], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_pad_hor(p->text[0], 12, 0);
            lv_obj_set_style_pad_ver(p->text[0], 1, 0);
        }
        if (r->plate) {
            kit_keep(p->key[1]);
            lv_obj_set_style_radius(p->key[1], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(p->key[1], receiver_ink(THEME_CLR_SURFACE_RAISED), 0);
            lv_obj_set_style_border_width(p->key[1], 1, 0);
            lv_obj_set_style_border_color(p->key[1], receiver_ink(THEME_CLR_BORDER_STRONG), 0);
            lv_obj_set_style_bg_opa(p->key[1], LV_OPA_COVER, 0);
        }
        if (r->pill) {
            kit_keep(p->key[1]);
            lv_obj_set_style_bg_color(p->key[1], receiver_ink(THEME_CLR_ACCENT_PRIMARY), 0);
            pill(p->key[1], &receiver_edge, 2);
            lv_obj_set_style_text_color(p->label[1], receiver_ink(THEME_CLR_ON_ACCENT), 0);
        }
        if (r->disc) {
            kit_keep(p->key[1]);
            kit_disc_face(p->key[1], p->label[1], receiver_ink(THEME_CLR_ACCENT_PRIMARY), receiver_ink(THEME_CLR_ON_ACCENT));
        }
        if (r->side_role != THEME_ENGINE_SCREEN)
            for (int i = 0; i < 3; i += 2)
                lv_obj_set_style_text_color(p->label[i], receiver_ink(r->side_role), 0);
        return;
    }
    bool wait = s->mode == RX_WAITING, own = s->mode != RX_OTHER;
    int picture = r->waiting_image[theme_variant()];
    if (picture >= 0) {
        lv_obj_t *image = asset_widget(p->icon, picture);
        if (image)
            for (uint32_t i = 0; i < lv_obj_get_child_count(p->icon); ++i) {
                lv_obj_t *part = lv_obj_get_child(p->icon, i);
                rx_show(part, (part == image) == wait);
            }
    }
    kit_parts_t *marks = kit_component_state(p->arc, kit_parts_destroy);
    if (marks) {
        for (int i = 0; i < 4; ++i)
            if (marks->obj[i]) rx_show(marks->obj[i], own && !wait);
        if (marks->obj[4]) rx_show(marks->obj[4], wait);
    }
    if (r->times_below) {
        rx_show(p->bar, false);
        rx_times(p, s, r->times_box[0], r->times_box[1], r->times_box[2]);
    }
    if (r->chip) rx_show(p->text[0], own && !wait);
    if (!r->no_rim && !r->dotted_rim) rx_ring(p, s);
    if (r->segment_times) {
        bool show = s->show && s->mode == RX_RECEIVING;
        rx_show(p->bar, false);
        rx_show(p->elapsed, show);
        rx_show(p->remain, show);
        if (show) {
            rx_place(p->elapsed, LV_ALIGN_TOP_LEFT, 50, 318, 120, NULL);
            rx_place(p->remain, LV_ALIGN_TOP_LEFT, 190, 318, 120, NULL);
        }
    }
    if (!r->ring && !r->no_rim && !r->dotted_rim && s->show && !s->fraction && (s->mode == RX_RECEIVING || s->mode == RX_PAUSED))
        lv_obj_set_style_arc_opa(p->arc, s->mode == RX_PAUSED ? LV_OPA_50 : LV_OPA_COVER, LV_PART_INDICATOR);
    if (!own) {
        for (int i = 1; i < 5; ++i) {
            int width = i == 3 ? 230 : 280;
            if (lv_obj_get_style_width(p->text[i], 0) != width)
                lv_obj_set_width(p->text[i], width);
        }
        return;
    }
    if (wait && r->waiting_upper)
        theme_upper(s->text[1], sizeof s->text[1], s->text[1]);
    if (r->paused_upper && s->mode == RX_PAUSED)
        theme_upper(s->text[4], sizeof s->text[4], s->text[4]);
    if (!r->segment_times && !r->times_below && s->show && s->mode == RX_RECEIVING)
        lv_snprintf(s->text[4], sizeof s->text[4], "%s / %s", s->elapsed, s->remain);
    if (r->round_frame) {
        s->frame |= wait;
        rx_bg(p->frame, receiver_ink(wait ? r->waiting_fill : r->frame_fill));
        if (lv_obj_get_style_radius(p->frame, 0) != r->frame_radius)
            lv_obj_set_style_radius(p->frame, r->frame_radius, 0);
    }
    if (r->bracketed) {
        char tag[sizeof s->text[0]];
        lv_snprintf(tag, sizeof tag, "|-- %s --|", wait ? "AIRPLAY" : s->text[0]);
        lv_snprintf(s->text[0], sizeof s->text[0], "%s", tag);
    }
    rx_place(p->text[0], LV_ALIGN_TOP_MID, 0, r->chip || r->plain_tag || r->bracketed ? r->tag_y : 26,
             r->plain_tag || r->bracketed ? r->tag_width : 0, NULL);
    const lv_font_t *fonts[3] = {ui_font_cjk(20), ui_font_cjk(18), ui_font_cjk(22)};
    if (r->explicit_fonts)
        for (int i = 0; i < 3; ++i) fonts[i] = theme_engine_font(r->fonts[i]);
    if (r->explicit_rows) rx_rows(p, s, r->rows, fonts);
    else {
        const int *y = wait ? (const int[]){164, 204, 238, 330} :
            (const int[]){s->has_title ? 202 : 214, 230, 251, s->show && s->mode == RX_RECEIVING ? 326 : 330};
        rx_place(p->text[1], LV_ALIGN_TOP_MID, 0, y[0], 0, wait ? fonts[2] : s->has_title ? fonts[0] : fonts[1]);
        rx_wrap(p->text[1], !wait && !s->has_title && !s->text[2][0] && !s->text[3][0]);
        for (int i = 2; i < 5; ++i) {
            int width = i == 3 ? (wait && r->hint_width ? r->hint_width : 230) : 0;
            rx_place(p->text[i], LV_ALIGN_TOP_MID, 0, y[i-1], width, NULL);
        }
        rx_wrap(p->text[3], wait);
        rx_place(p->icon, LV_ALIGN_TOP_MID, 0, 96, 0, NULL);
    }
    if (r->explicit_rows && wait && r->hint_width)
        rx_place(p->text[3], LV_ALIGN_TOP_MID, 0, r->rows[7], r->hint_width, NULL);
    int y = r->transport[0] ? r->transport[0] : s->has_title ? 282 : 270;
    int h = r->transport[0] ? r->transport[1] : 44;
    rx_transport(p, y, h, r->transport[0] ? r->transport[2] : 80);
    if (r->pill) rx_box(p->key[1], 0, y, 64, h);
}

static void scrap_tile(lv_obj_t *c, lv_obj_t *g, lv_obj_t *cap, int on, int toggle){
    (void)toggle;
    paper_scrap(c, on ? TC(DECOR_1) : ink(THEME_ENGINE_PAPER));
    if(g) lv_obj_set_style_text_color(g, on ? TC(DECOR_2) : ink(THEME_ENGINE_INK), 0);
    if(cap){ char low[100]; lv_label_set_text(cap, theme_lower(low, sizeof low, lv_label_get_text(cap)));
             /* on: the word gets a stroke of highlighter, like the date - readable on dark and on paper */
             lv_obj_set_style_text_color(cap, on ? TC(DECOR_2) : TC(TEXT_SECONDARY), 0);
             lv_obj_set_style_bg_color(cap, TC(DECOR_1), 0);
             lv_obj_set_style_bg_opa(cap, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
             lv_obj_set_style_pad_hor(cap, 3, 0); }
}

static void qs_tile(lv_obj_t *tile, lv_obj_t *glyph, lv_obj_t *caption, int on, int toggle)
{
    if (active->shape_tile) {
        kit_shape_tile(tile, glyph, caption, on, toggle, active->tile_frame_width);
        return;
    }
    if (active->double_circle_tile) {
        lv_color_t color = ink(on ? active->tile_lit : active->tile_line);
        lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(tile, 1, 0);
        lv_obj_set_style_border_color(tile, color, 0);
        lv_obj_set_style_border_opa(tile, LV_OPA_COVER, 0);
        lv_obj_set_style_outline_width(tile, on ? 1 : 0, 0);
        lv_obj_set_style_outline_pad(tile, 3, 0);
        lv_obj_set_style_outline_color(tile, ink(active->tile_lit), 0);
        lv_obj_set_style_outline_opa(tile, LV_OPA_COVER, 0);
        if (glyph) lv_obj_set_style_text_color(glyph, color, 0);
        if (caption) {
            char up[100];
            lv_label_set_text(caption, theme_upper(up, sizeof up, lv_label_get_text(caption)));
            lv_obj_set_style_text_font(caption, TF(UI_12), 0);
            lv_obj_set_style_text_color(caption, on ? color : TC(TEXT_SECONDARY), 0);
        }
        return;
    }
    if (active->ring_tile) {
        kit_ring_tile(tile, glyph, caption, on, ink(active->qs_ring));
        return;
    }
    if (active->faceplate_tile) {
        kit_faceplate_tile(tile, glyph, caption, on, active->qs_tracking);
        return;
    }
    lv_obj_set_size(tile, 70, 50);
    component_pill(tile, on ? TC(ACCENT_PRIMARY) : TC(SURFACE));
    if (glyph) lv_obj_set_style_text_color(glyph, on ? TC(ON_ACCENT) : TC(TEXT_PRIMARY), 0);
    if (caption) lv_obj_set_style_text_color(caption, TC(TEXT_SECONDARY), 0);
}

typedef struct { lv_obj_t *pebble, *track, *artist; } pebble_song_t;

static void song_destroy(lv_event_t *e)
{
    pebble_song_t *song = lv_event_get_user_data(e);
    if (lv_obj_is_valid(song->pebble)) lv_obj_delete(song->pebble);
    free(song);
}

static void song_draw(lv_event_t *e)
{
    pebble_song_t *song = lv_event_get_user_data(e);
    if (lv_obj_has_flag(song->track, LV_OBJ_FLAG_HIDDEN) ||
        lv_obj_has_flag(song->artist, LV_OBJ_FLAG_HIDDEN)) return;
    lv_area_t box;
    lv_obj_get_coords(song->pebble, &box);
    kit_draw_blob(lv_event_get_layer(e), &box, ink(active->song_fill), LV_OPA_COVER);
}

static void song_layout(const saver_parts_t *p)
{
    if (!p->track || !p->artist) return;
    int y = saver_song_y(p->weather, saver_song_y(p->date, p->style == 1 ? 278 : 270));
    lv_obj_align(p->track, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_update_layout(p->track);
    lv_obj_align(p->artist, LV_ALIGN_TOP_MID, 0, y + lv_obj_get_height(p->track) + 2);
    int width = saver_song_width(p->artist, 218);
    int bottom = lv_obj_get_y(p->artist) + lv_obj_get_height(p->artist);
    width = LV_MAX(120, LV_MIN(width, ui_round_width(bottom + 7, 10)));
    lv_obj_set_width(p->track, width - 24);
    lv_obj_set_width(p->artist, width - 24);
    lv_obj_set_style_text_color(p->track, ink(active->song_ink), 0);
    lv_obj_set_style_text_color(p->artist, ink(active->song_ink), 0);
    pebble_song_t *song = kit_component_state(p->track, song_destroy);
    if (!song) {
        song = malloc(sizeof *song);
        if (!song) return;
        if (!lv_obj_add_event_cb(p->track, song_destroy, LV_EVENT_DELETE, song)) {
            free(song);
            return;
        }
        *song = (pebble_song_t){lv_obj_create(p->root), p->track, p->artist};
        lv_obj_remove_style_all(song->pebble);
        lv_obj_clear_flag(song->pebble, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(song->pebble, song_draw, LV_EVENT_DRAW_MAIN_BEGIN, song);
        lv_obj_move_to_index(song->pebble, lv_obj_get_index(p->track));
    }
    lv_obj_set_size(song->pebble, width, lv_obj_get_y(p->artist) + lv_obj_get_height(p->artist) - y + 14);
    lv_obj_align(song->pebble, LV_ALIGN_TOP_MID, 0, y - 7);
}

static void scale_song(const saver_parts_t *p)
{
    kit_parts_t *scale = kit_component_state(p->clock, kit_parts_destroy);
    lv_color_t color = ink(active->scale_role);
    if (!scale) {
        scale = kit_parts_attach(p->clock, 9);
        if (!scale) return;
        for (int i = 0; i < 8; ++i)
            scale->obj[i] = kit_rule(p->root, 0, 0, 16, 8, i % 2 ? TC(CANVAS) : color);
        scale->obj[8] = kit_rule(p->root, 0, 0, 128, 1, color);
    }
    int bottom = 0;
    lv_obj_t *above[] = {p->date, p->weather};
    for (int i = 0; i < 2; ++i) if (above[i] && !lv_obj_has_flag(above[i], LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_update_layout(above[i]);
        bottom = LV_MAX(bottom, lv_obj_get_y(above[i]) + lv_obj_get_height(above[i]));
    }
    int y = LV_MAX(bottom + 8, p->style == 1 ? 282 : 252);
    if (p->track && p->artist) {
        lv_obj_set_style_text_align(p->track, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_style_text_align(p->artist, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_width(p->track, 160);
        lv_obj_set_width(p->artist, 160);
        lv_obj_align(p->track, LV_ALIGN_TOP_LEFT, 100, y);
        int ay = y + lv_font_get_line_height(TF(UI_14)) + 3;
        lv_obj_align(p->artist, LV_ALIGN_TOP_LEFT, 100, ay);
        y = ay + lv_font_get_line_height(TF(UI_12)) + 9;
    }
    for (int i = 0; i < 8; ++i) lv_obj_set_pos(scale->obj[i], 116 + 16 * i, y);
    lv_obj_set_pos(scale->obj[8], 116, y + 8);
}

static void tape_song(const saver_parts_t *p){
    if(!p->track || !p->artist) return;
    int y = saver_song_y(p->date, p->style == 1 ? 278 : 270);
    if(p->weather && !lv_obj_has_flag(p->weather, LV_OBJ_FLAG_HIDDEN)){
        lv_obj_update_layout(p->weather);
        int below = lv_obj_get_y(p->weather) + lv_obj_get_height(p->weather) + 8;
        if(below > y) y = below;
    }
    y += 2; /* the tape starts two pixels above the song's text */
    /* one line each, so a long title ends in "..." on the tape instead of wrapping past it */
    int track_h = lv_font_get_line_height(lv_obj_get_style_text_font(p->track, 0));
    int artist_h = lv_font_get_line_height(lv_obj_get_style_text_font(p->artist, 0));
    lv_obj_set_height(p->track, track_h);
    lv_obj_set_height(p->artist, artist_h);
    int bottom = y + track_h + 2 + artist_h + 8;
    int dy = bottom - 180;
    int width = dy < 170 ? 2 * (int)sqrtf((float)(170*170 - dy*dy)) - 2 : 0;
    if(width > 204) width = 204;
    if(width < 70) width = 70;
    lv_obj_set_width(p->track, width - 20);
    lv_obj_set_width(p->artist, width - 20);
    lv_obj_align(p->track, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_align(p->artist, LV_ALIGN_TOP_MID, 0, y + track_h + 2);
    lv_obj_set_style_text_color(p->track, ink(active->song_track_role), 0);
    lv_obj_set_style_text_color(p->artist, ink(active->song_track_role), 0);
    kit_parts_t *parts = kit_component_state(p->track, kit_parts_destroy);
    if (!parts) {
        parts = kit_parts_attach(p->track, 1);
        if (!parts) return;
        parts->obj[0] = lv_obj_create(p->root);
        lv_obj_remove_style_all(parts->obj[0]);
        lv_obj_clear_flag(parts->obj[0], LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(parts->obj[0], ink(active->song_fill), 0);
        lv_obj_set_style_bg_opa(parts->obj[0], LV_OPA_COVER, 0);
        kit_keep(parts->obj[0]);
        lv_obj_move_to_index(parts->obj[0], lv_obj_get_index(p->track));
    }
    rx_show(parts->obj[0], !lv_obj_has_flag(p->track, LV_OBJ_FLAG_HIDDEN));
    lv_obj_set_size(parts->obj[0], width, bottom - y + 1);
    lv_obj_align(parts->obj[0], LV_ALIGN_TOP_MID, 0, y - 2);
}

void theme_engine_song_visibility(lv_obj_t *track, bool shown)
{
    if (!track) return;
    kit_parts_t *parts = kit_component_state(track, kit_parts_destroy);
    if (parts) rx_show(parts->obj[0], shown);
}

static void saver_parts(const saver_parts_t *p)
{
    if (active->saver_clock.matrix) {
        bool shown = p->style != 1 && p->style != 4;
        int y = p->style == 2 ? 120 : 92;
        kit_matrix_clock_t *m = kit_component_state(p->clock, matrix_destroy);
        if (!m && shown) m = matrix_create(p->clock, &active->saver_clock, 0);
        if (m) {
            kit_matrix_clock_place(m, y, shown);
            if (shown) {
                lv_obj_add_flag(p->clock, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(p->date, LV_ALIGN_TOP_MID, 0, y + 75);
                lv_obj_update_layout(p->date);
                lv_obj_align(p->weather, LV_ALIGN_TOP_MID, 0, lv_obj_get_y(p->date) + 28);
            }
        }
    }
    if (active->saver_clock.stepped) {
        bool shown = p->style != 1 && p->style != 4;
        int y = p->style == 2 ? 112 : 78;
        stepped_clock_t *c = kit_component_state(p->clock, clock_destroy);
        if (!c && shown) c = clock_create(p->clock, &active->saver_clock, TF(SAVER_CLOCK), y);
        if (c) {
            lv_obj_t *hours = lv_obj_get_parent(c->hours), *minutes = lv_obj_get_parent(c->minutes);
            rx_show(hours, shown);
            rx_show(minutes, shown);
            rx_show(c->meridiem, shown);
            if (shown) {
                lv_obj_set_y(hours, y);
                lv_obj_set_y(minutes, y + 28);
                lv_obj_align_to(c->meridiem, minutes, LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -6);
                lv_obj_add_flag(p->clock, LV_OBJ_FLAG_HIDDEN);
                lv_obj_align(p->date, LV_ALIGN_TOP_MID, 0, y + 114);
                lv_obj_update_layout(p->date);
                lv_obj_align(p->weather, LV_ALIGN_TOP_MID, 0, lv_obj_get_y(p->date) + 26);
            }
        }
    }
    if (active->highlighter_date && p->date) {
        lv_obj_set_style_bg_color(p->date, ink(active->date_fill), 0);
        lv_obj_set_style_bg_opa(p->date, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(p->date, ink(active->date_ink), 0);
        lv_obj_set_style_pad_hor(p->date, 12, 0);
        lv_obj_set_width(p->date, LV_SIZE_CONTENT);
    }
    if (active->tape_song) tape_song(p);
    if (active->scale_song) scale_song(p);
    if (active->pebble_song) song_layout(p);
    if (active->panel_song)
        kit_song_panel(p, TF(USER_16), TF(USER_14),
                       ink(active->song_fill), ink(active->song_cap), ink(active->song_dot), ink(active->song_track_role));
    if (active->well_song)
        kit_song_well(p, ink(active->song_fill), ink(active->song_edge),
                      theme_engine_font(active->song_track), theme_engine_font(active->song_artist),
                      ink(active->song_track_role), ink(active->song_artist_role));
}

static void dashed_rect(lv_layer_t *layer, const lv_area_t *a, lv_color_t color)
{
    kit_draw_rule(layer, a->x1, a->y1, a->x2, a->y1, 1, color);
    kit_draw_rule(layer, a->x2, a->y1, a->x2, a->y2, 1, color);
    kit_draw_rule(layer, a->x2, a->y2, a->x1, a->y2, 1, color);
    kit_draw_rule(layer, a->x1, a->y2, a->x1, a->y1, 1, color);
}

static void drafting_draw(lv_event_t *e)
{
    lv_obj_t *cover = lv_event_get_target(e);
    if (!lv_obj_has_flag(cover, LV_OBJ_FLAG_USER_3)) return;
    lv_area_t a;
    lv_obj_get_coords(cover, &a);
    a.x1 += 4; a.y1 += 4; a.x2 -= 4; a.y2 -= 4;
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_color_t color = ink(active->drafting_role);
    dashed_rect(layer, &a, color);
    kit_draw_rule(layer, a.x1 + 10, a.y1 + 10, a.x2 - 10, a.y2 - 10, 0, color);
    kit_draw_rule(layer, a.x2 - 10, a.y1 + 10, a.x1 + 10, a.y2 - 10, 0, color);
}

static void empty_draw(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_REFR_EXT_DRAW_SIZE) {
        lv_event_set_ext_draw_size(e, active->dashed_empty ? 142 : 26);
        return;
    }
    lv_obj_t *label = lv_event_get_target(e);
    const char *saved = lv_event_get_user_data(e);
    if (!saved || strcmp(saved, lv_label_get_text(label))) return;
    if (active->block_empty) {
        lv_area_t a; lv_obj_get_coords(label, &a);
        kit_paper_rect(lv_event_get_layer(e), a.x1, a.y1, a.x2, a.y2, ink(active->empty_fill));
        return;
    }
    if (active->paper_empty) {
        lv_area_t a; lv_obj_get_coords(label, &a);
        lv_layer_t *layer = lv_event_get_layer(e);
        kit_paper_rect(layer, a.x1 + 4, a.y1 + 5, a.x2, a.y2, ink(active->empty_edge));
        kit_paper_rect(layer, a.x1 + 2, a.y1 + 2, a.x2 - 5, a.y2 - 5, ink(active->empty_fill));
        kit_paper_rect(layer, a.x1 + 7, a.y1, a.x2 - 9, a.y2 - 3, ink(active->empty_fill));
        kit_paper_rect(layer, a.x1, a.y1 + 8, a.x2 - 4, a.y2 - 9, ink(active->empty_fill));
        return;
    }
    if (active->dashed_empty) {
        lv_area_t a;
        lv_obj_get_coords(label, &a);
        lv_point_t size;
        lv_text_get_size(&size, saved, lv_obj_get_style_text_font(label, 0), 0, 2, 256, LV_TEXT_FLAG_NONE);
        int w = LV_CLAMP(100, size.x + 24, 280);
        a.x1 = (a.x1 + a.x2 - w) / 2;
        a.x2 = a.x1 + w;
        if (!lv_obj_has_flag(label, LV_OBJ_FLAG_USER_2)) { a.y1 -= 12; a.y2 += 12; }
        dashed_rect(lv_event_get_layer(e), &a, ink(active->empty_role));
        return;
    }
    lv_point_t size;
    lv_text_get_size(&size, saved, lv_obj_get_style_text_font(label, 0), 0, 2, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int w = LV_CLAMP(112, size.x + 32, 282);
    int h = LV_MAX(46, lv_obj_get_height(label) + 28);
    lv_area_t box;
    lv_obj_get_coords(label, &box);
    int x = (box.x1 + box.x2) / 2, y = (box.y1 + box.y2) / 2;
    box = (lv_area_t){x - w/2, y - h/2, x + (w-1)/2, y + (h-1)/2};
    kit_draw_blob(lv_event_get_layer(e), &box, ink(active->empty_fill), LV_OPA_COVER);
}

static void empty_destroy(lv_event_t *e) { free(lv_event_get_user_data(e)); }

static void empty_decor(lv_obj_t *label)
{
    char *saved = kit_component_state(label, empty_destroy);
    lv_obj_remove_event_cb_with_user_data(label, empty_draw, saved);
    lv_obj_remove_event_cb_with_user_data(label, empty_draw, NULL);
    lv_obj_remove_event_cb(label, empty_destroy);
    free(saved);
    saved = strdup(lv_label_get_text(label));
    if (!saved) return;
    if (!lv_obj_add_event_cb(label, empty_destroy, LV_EVENT_DELETE, saved)) {
        free(saved);
        return;
    }
    lv_obj_add_event_cb(label, empty_draw, LV_EVENT_DRAW_MAIN_BEGIN, saved);
    if (!active->paper_empty && !active->block_empty) {
        lv_obj_remove_event_cb_with_user_data(label, empty_draw, NULL);
        lv_obj_add_event_cb(label, empty_draw, LV_EVENT_REFR_EXT_DRAW_SIZE, NULL);
        lv_obj_refresh_ext_draw_size(label);
    }
}

void theme_engine_empty_scan(lv_obj_t *message, lv_obj_t *button)
{
    if (active->scrap_scan) apply_scrap(button, &active->scan_scrap);
    int center = kit_empty_center(message);
    int height = LV_MAX(46, lv_obj_get_height(message) + (active->pebble_empty ? 28 : 0));
    int button_h = lv_obj_get_height(button);
    int top = center - (height + 20 + button_h) / 2;
    kit_empty_at(message, top + height / 2);
    kit_empty_at(button, top + height + 20 + button_h / 2);
    if (active->scrap_scan)
        lv_obj_set_style_translate_y(button, lv_obj_get_style_translate_y(button, 0) + active->scan_scrap.dy, LV_STATE_PRESSED);
}

static void empty_state(kit_empty_kind_t kind, lv_obj_t *label)
{
    if (!label) return;
    if (active->empty_prompt) {
        kit_empty_prompt(label, theme_engine_font(active->empty_font), ink(active->prompt_role));
        return;
    }
    lv_obj_set_style_text_font(label, theme_engine_font(active->empty_font), 0);
    lv_obj_set_style_text_color(label, theme_engine_ink(active->empty_role, TC(ACCENT_PRIMARY)), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    if (active->paper_empty || active->block_empty) {
        bool block = active->block_empty;
        int pad_x = block ? 14 : 20;
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
        lv_point_t sz;
        lv_text_get_size(&sz, lv_label_get_text(label), theme_engine_font(active->empty_font), 0, 0, block ? 240 : 246, LV_TEXT_FLAG_NONE);
        int w = LV_CLAMP(block ? 80 : 114, sz.x + 2 * pad_x, block ? 270 : 286);
        lv_obj_set_width(label, w);
        lv_obj_set_height(label, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_hor(label, pad_x, 0);
        lv_obj_set_style_pad_ver(label, block ? 12 : 13, 0);
        lv_obj_set_style_translate_x(label, 0, 0);
        lv_obj_set_style_translate_y(label, 0, 0);
        lv_obj_update_layout(label);
        lv_area_t a; lv_obj_get_coords(label, &a);
        lv_obj_set_style_translate_x(label, 180 - (a.x1 + a.x2)/2, 0);
        if (block)
            lv_obj_set_style_translate_y(label, (kind == KIT_EMPTY_LIBRARY ? active->empty_library_y : 180) -
                                         (a.y1 + a.y2) / 2, 0);
        else kit_empty_at(label, kind == KIT_EMPTY_LYRICS ? 180 : kit_empty_center(label));
        empty_decor(label);
        return;
    }
    if (active->pebble_empty) {
        lv_obj_update_layout(label);
        if (kind == KIT_EMPTY_LYRICS) lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
        else kit_empty_at(label, kit_empty_center(label));
        empty_decor(label);
        return;
    }
    if (active->dashed_empty) {
        if (kind == KIT_EMPTY_LYRICS) {
            lv_obj_remove_flag(label, LV_OBJ_FLAG_USER_2);
            lv_obj_set_style_pad_ver(label, 0, 0);
        } else {
            lv_obj_add_flag(label, LV_OBJ_FLAG_USER_2);
            lv_obj_set_style_pad_ver(label, 12, 0);
            if (kind == KIT_EMPTY_UPNEXT) {
                lv_obj_add_flag(label, LV_OBJ_FLAG_IGNORE_LAYOUT);
                lv_obj_set_style_translate_y(label, 0, 0);
                lv_obj_align(label, LV_ALIGN_CENTER, 0, 0);
            }
            empty_decor(label);
            return;
        }
        empty_decor(label);
    }
    if (active->empty_measure_zero) lv_obj_set_style_translate_y(label, 0, 0);
    lv_obj_update_layout(label);
    lv_area_t a;
    lv_obj_get_coords(label, &a);
    lv_obj_set_style_translate_y(label, 180 - (a.y1 + a.y2) / 2, 0);
}

static void paper_cover_draw(lv_event_t *e){
    lv_obj_t *cover = lv_event_get_target(e);
    lv_obj_t *note = lv_event_get_user_data(e);
    if(!note || lv_obj_has_flag(note, LV_OBJ_FLAG_HIDDEN)) return;
    lv_area_t a; lv_obj_get_coords(cover, &a);
    lv_layer_t *layer = lv_event_get_layer(e);
    kit_paper_rect(layer, a.x1 + 3, a.y1 + 1, a.x2 - 4, a.y2 - 2, ink(active->placeholder_paper));
    kit_paper_rect(layer, a.x1, a.y1 + 7, a.x2 - 2, a.y2 - 8, ink(active->placeholder_paper));
    kit_paper_rect(layer, a.x1 + 8, a.y1, a.x2 - 10, a.y2, ink(active->placeholder_paper));
    kit_paper_rect(layer, a.x1 + 5, a.y1 + 3, a.x2 - 7, a.y2 - 5, ink(active->placeholder_paper));
}

static void cover_note(lv_obj_t *cover, lv_obj_t *note, int show, int loading)
{
    if (active->np_key_value) {
        if (note) lv_obj_add_flag(note, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (!cover || !note) return;
    int picture = active->cover_image[theme_variant()];
    if (picture >= 0) {
        lv_obj_t *image = asset_widget(cover, picture);
        bool display = image && show && !loading;
        if (image) rx_show(image, display);
        rx_show(note, show && !display);
        lv_label_set_text(note, loading ? LV_SYMBOL_REFRESH : LV_SYMBOL_AUDIO);
        lv_obj_set_style_text_color(note, TC(TEXT_PRIMARY), 0);
        return;
    }
    if (active->np_split_art) {
        rx_show(note, show);
        if (show) {
            int role = loading ? active->note_loading : active->note_missing;
            lv_label_set_text(note, loading ? LV_SYMBOL_REFRESH : LV_SYMBOL_AUDIO);
            lv_obj_set_style_text_font(note, TF(UI_32), 0);
            lv_obj_set_style_text_color(note, theme_engine_ink(role, TC(ACCENT_PRIMARY)), 0);
            lv_obj_center(note);
        }
        return;
    }
    if (active->drafting_placeholder) {
        lv_obj_set_style_bg_opa(cover, LV_OPA_TRANSP, 0);
        lv_obj_remove_event_cb(cover, drafting_draw);
        lv_obj_add_event_cb(cover, drafting_draw, LV_EVENT_DRAW_MAIN_END, NULL);
        if (show && !loading) {
            lv_obj_add_flag(cover, LV_OBJ_FLAG_USER_3);
            lv_obj_add_flag(note, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(cover, LV_OBJ_FLAG_USER_3);
            if (show) lv_obj_remove_flag(note, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_invalidate(cover);
        return;
    }
    if (active->matrix_placeholder) {
        kit_matrix_cover(cover, note, show, loading, ink(active->matrix_dot), ink(active->matrix_note));
        return;
    }
    if (active->paper_placeholder) {
        lv_obj_set_style_bg_opa(cover, LV_OPA_TRANSP, 0);
        lv_obj_remove_event_cb(cover, paper_cover_draw);
        lv_obj_add_event_cb(cover, paper_cover_draw, LV_EVENT_DRAW_MAIN_BEGIN, note);
    } else if (active->pebble_placeholder) {
        lv_obj_set_style_bg_opa(cover, LV_OPA_TRANSP, 0);
        /* The transparent cover is also the button that opens Song Info. */
        if (active->controls.pill_button)
            lv_obj_set_style_radius(cover, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    } else {
        lv_obj_set_style_bg_color(cover, active->well_placeholder ? ink(active->pebble_fill) : TC(ART_PLACEHOLDER), 0);
        lv_obj_set_style_radius(cover, active->note_radius, 0);
    }
    if (active->well_placeholder && !show) return;
    lv_label_set_text(note, loading ? LV_SYMBOL_REFRESH : LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_font(note, active->pebble_placeholder ? TF(UI_20) : TF(UI_32), 0);
    int role = loading ? active->note_loading : active->note_missing;
    lv_obj_set_style_text_color(note, theme_engine_ink(role, TC(ACCENT_PRIMARY)), 0);
    if (show) lv_obj_center(note);
}

static void home_progress(lv_obj_t *pill, int progress, int have_track, lv_color_t accent)
{
    if (active->home_perimeter) theme_capsule_perimeter(pill, progress, have_track, accent);
}

const theme_kit_t *theme_engine_kit(void)
{
    static theme_kit_t live_kit, preview_kit;
    theme_kit_t *kit = render_engine ? &preview_kit : &live_kit;
    *kit = (theme_kit_t){
        .id = "catalogue",
        .cap_header = active->cap_title,
        .sharp_art = active->np_split_art,
        .square_vinyl = active->np_split_art,
        .panel_song = active->panel_song,
        .header = active->edge_header ? kit_edge_header : theme_corner_header,
        .empty_state = empty_state,
        .np_cover_state = active->triangle_placeholder ? kit_split_cover : cover_note,
        .home_progress = home_progress,
        .paints_button_bg = paints_button_bg,
        .title = active->path_title ? kit_path_title : active->figure_title ? figure_title :
                 active->tape_title ? tape_title : active->cap_title ? cap_title : NULL,
        .path_title = active->path_title,
        .title_placed = active->block_cursor ? kit_title_cursor_place : NULL,
        .back_text = active->back_text[0] ? active->back_text : NULL,
        .row_value = active->duration_column ? duration_column : NULL,
        .home_clock_for = active->home_clock.text_block ? kit_text_block_update :
                          active->home_clock.digit_tile ? digit_tile_update :
                          active->home_clock.stacked_numeral ? kit_poster_clock : NULL,
        .np_state = active->np_key_value ? kit_readout_state : NULL,
        .row_decor = active->registration || active->figure_numbers || active->underline || active->shape_rows ? row_decor : NULL,
        .pass_end = active->figure_numbers ? figure_pass_end : NULL,
        .home = active->home_poster || active->home_cutout || active->home_stepped || active->home_clock.stepped || active->home_faceplate ||
                active->thumb_indicator || active->home_matrix || active->waveform_thumb ||
                active->home_clock.matrix || active->home_drafting || active->glyph_thumb || active->home_command ? home : NULL,
        .nowplaying = active->np_split_art ? split_art : active->np_taped ? taped_np : active->np_key_value ? np_readout :
                      active->segmented_progress || active->pebble_placeholder || active->pill_play ||
                      active->plate_play || active->split_times || active->disc_play || active->ringed_play ||
                      active->crop_marks || active->dimension_rules ?
            local_parts : NULL,
        .receiver = active->receiver.split_art ? split_receiver : active->receiver.taped ? taped_receiver : active->receiver.key_value ? receiver_readout : active->receiver.custom ? receiver_parts : NULL,
        .quicksettings = active->qs_checklist ? kit_qs_checklist : NULL,
        .qs_tile = active->scrap_tile ? scrap_tile : active->qs_checklist ? kit_qs_checkbox : active->blob_tile || active->faceplate_tile || active->ring_tile || active->double_circle_tile || active->shape_tile ? qs_tile : NULL,
        .saver = active->panel_song || active->highlighter_date || active->tape_song || active->saver_clock.stepped || active->pebble_song || active->well_song ||
                 active->saver_clock.matrix || active->scale_song ? saver_parts : NULL,
    };
    return kit;
}
