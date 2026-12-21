#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Every translation fits its place on screen, in every theme, at Medium and Large text size.

Widths come from the real glyph advances in the LVGL font sources (font_*.c, lvgl's Montserrat), so a longer translation
in i18n/strings.tsv, a new theme face or a narrower layout fails here instead of overlapping on the device. CJK glyphs
(the runtime Source Han face) count as one em. Kerning is ignored: it only narrows text, so a pass here is safe.

Checked: places with no overflow handling must fit outright; the duplicate-song dialog must wrap to two lines above its
buttons; the Library word and the Source row names must fit without "..." in each theme; a settings card's two lines must
fit its 50 px; and every label that cuts with "..." has a fixed height (else LVGL wraps it onto the line below). Places
that cut with "..." by design (Quick Settings captions, choice lists) are listed with -v."""
from pathlib import Path
import functools
import csv
import json
import os
import re
import subprocess
import sys
import tempfile

UI = Path(__file__).resolve().parents[1]
LVGL = UI.parent / 'lvgl'
ROOT = UI.parents[1]
VERBOSE = '-v' in sys.argv
FONTS = {}

def load(path):
    if path in FONTS: return FONTS[path]
    s = path.read_text(errors='replace')
    adv = [int(x) for x in re.findall(r'\.adv_w = (\d+)', s.split('glyph_dsc[] = {', 1)[1].split('};', 1)[0])]
    arrays = {n: [int(v, 0) for v in re.findall(r'0x[0-9a-fA-F]+|\d+', b)]
              for n, b in re.findall(r'static const uint(?:8|16)_t (\w+)\[\] = \{([^}]*)\}', s)}
    cmap = {}
    for blk in re.findall(r'\{\s*\.range_start = .*?\.type = \w+\s*\}', s.split('cmaps[] =', 1)[1], re.S):
        g = lambda k: re.search(r'\.%s = (\w+)' % k, blk).group(1)
        rs, rl, gs, ty = int(g('range_start')), int(g('range_length')), int(g('glyph_id_start')), g('type')
        ul, ol = arrays.get(g('unicode_list')), arrays.get(g('glyph_id_ofs_list'))
        if ty.endswith('FORMAT0_TINY'):   cmap.update({rs + i: gs + i for i in range(rl)})
        elif ty.endswith('FORMAT0_FULL'): cmap.update({rs + i: gs + ol[i] for i in range(rl)})
        elif ty.endswith('SPARSE_TINY'):  cmap.update({rs + o: gs + i for i, o in enumerate(ul)})
        elif ty.endswith('SPARSE_FULL'):  cmap.update({rs + o: gs + ol[i] for i, o in enumerate(ul)})
        else: raise SystemExit(f'FAIL {path.name}: unknown cmap type {ty}')
    lh = int(re.search(r'\.line_height = (\d+)', s).group(1))
    FONTS[path] = (adv, cmap, lh)
    return FONTS[path]

# Resolve the shipped theme files through the same public face catalogue as the UI.
THEMES = {p.stem: json.loads(p.read_text()) for p in sorted((ROOT / 'themes/builtin').glob('*.disktheme'))}
catalogue = (UI / 'theme.c').read_text()
faces = {name: (stem, int(px)) for name, stem, px in
         re.findall(r'FACE\("([^"]+)", (\w+), (\d+)\)', catalogue)}
for family, stem in re.findall(r'SIZES\("([^"]+)", (\w+)\)', catalogue):
    for px in (12, 14, 16, 18, 20, 24):
        faces[f'{family}-{px}'] = (f'{stem}_{px}', px)
LARGE = {12: 12, 14: 14, 16: 18, 18: 20, 20: 20}


def base_face(px):
    return LVGL / 'src/font' / f'lv_font_montserrat_{px}.c'


@functools.lru_cache(maxsize=None)
def face(theme, px):
    spec = THEMES[theme].get('fonts', {}).get('roles', {}).get(f'ui_{px}')
    if spec is None:
        return base_face(px), px
    kind, name = spec.split(':')
    if kind in ('base', 'chain'):
        px = int(name)
        return base_face(px), px
    stem, px = faces[name]
    return UI / f'font_{stem}.c', px

def sized(size, px): return LARGE[px] if size == 'Large' else px   # sized_role(): Large only grows 16 and 18

def line_height(theme, px): return load(face(theme, px)[0])[2]

@functools.lru_cache(maxsize=None)
def width(text, theme, px):
    """the theme face, then ui_font_cjk(px)'s chain (Montserrat, the compiled international face, Source Han = 1 em)"""
    primary, px = face(theme, px)
    chain = [primary, base_face(px), UI / f'font_intl_{px}.c', UI / f'font_pl_{px}.c']
    fonts = [load(p) for p in chain if p.exists()]
    # sizes with no compiled international face (12, 24...) reach the runtime TTF: estimate its Latin/Cyrillic from the
    # nearest compiled international face, scaled; CJK stays one em
    near = min((14, 16, 18, 20), key=lambda n: abs(n - px))
    est = load(UI / f'font_intl_{near}.c')
    w = 0.0
    for ch in text:
        for adv, cmap, _ in fonts:
            if ord(ch) in cmap: w += adv[cmap[ord(ch)]] / 16; break
        else:
            w += est[0][est[1][ord(ch)]] / 16 * px / near if ord(ch) < 0x2E80 and ord(ch) in est[1] else px
    return w

LANGS = ['en', 'zh', 'tw', 'ja', 'ko', 'es', 'pt', 'it', 'de', 'fr', 'ru', 'pl']
ROWS = {r[0]: r for r in csv.reader((l for l in open(UI / 'i18n/strings.tsv', encoding='utf-8') if not l.startswith('#')),
                                    delimiter='\t') if r and r[0]}

def tr(en, lang):
    r = ROWS.get(en)
    if r is None: return en                    # untranslated: tr() shows the English text
    i = LANGS.index(lang)
    return r[i] if len(r) > i and r[i] else en

def cases():
    for lang in LANGS:
        for size in ('Medium', 'Large'):
            for theme in THEMES:
                yield lang, size, theme

fails = []
def fail(msg): fails.append(msg)

# ---- 1. no overflow handling: must fit outright ----------------------------------------------------------------------
QS_CAPS = ["Wi-Fi", "Bluetooth", "EQ", "Search", "Rescan", "Source", "Screen off", "Shuffle", "Favourite", "Lyrics", "Timer",
           "Gapless", "High Gain", "DRE", "ReplayGain", "Outdoor", "Theme", "Beam"]
MUST_FIT = [  # (place, source, px, room, strings)
    ('Now Playing stepper value (between the arrows)', 'npmenus.c cyc_row', 20, 228,
     ["Sequential", "Shuffle", "Repeat One", "Repeat All", "Single", "Off", "Jazz", "Rock", "R&B", "Hip-Hop", "Pop", "Dance",
      "Classical", "Retro", "Sibilance 1", "Sibilance 2"]),
]
for place, src, px, room, strs in MUST_FIT:
    for lang, size, theme in cases():
        p = sized(size, px)
        for en in strs:
            t = tr(en, lang); w = width(t, theme, p)
            if w > room: fail(f'{place} [{src}]: {lang} {t!r} is {w:.0f}px, room {room}px ({theme}, {size})')

# ---- 2. duplicate-song dialog: wraps in 220 px to at most two lines above the first button (y 70) ---------------------
def wrapped_lines(text, theme, px, room):
    words = text.split(' ') if ' ' in text else list(text)   # LVGL breaks CJK anywhere, Latin at spaces
    sep = ' ' if ' ' in text else ''
    lines, cur = 1, ''
    for wd in words:
        cand = cur + sep + wd if cur else wd
        if width(cand, theme, px) <= room: cur = cand
        else: lines += 1; cur = wd
    return lines
for lang, size, theme in cases():
    px = sized(size, 16)
    t = tr("Already in this playlist", lang)
    n = wrapped_lines(t, theme, px, 220); h = n * line_height(theme, px)
    if n > 2 or h > 70 - 2 * 6:
        fail(f'duplicate dialog [npmenus.c show_dup]: {lang} {t!r} needs {n} lines / {h}px above the buttons ({theme}, {size})')

# ---- 3. Library word: fits each theme's pill in a face no smaller than 12 px, never cut (theme_label_fit) --------------
# room: home.c make_pill (word at x 76, 14 px to the end) and theme_kits.c home_library_fit (word at x 46, 12 px to the
# end) in each theme's pill; bauhaus centres it 14 px below the middle of an 84 px circle, where the chord at the foot
# of the caption (14 + 7 px down) is 2 * sqrt(42^2 - 21^2) = 72 px
LIBRARY_ROOM = {'halo': (18, 200 - 76 - 14), 'hifi': (18, 184 - 58), 'blueprint': (18, 156 - 58), 'stone': (18, 186 - 58),
                'zine': (18, 150 - 58), 'bauhaus': (14, 72)}
STEPS = [20, 18, 16, 14, 12]                   # theme_label_fit walks the UI faces down to UI_12
for lang in LANGS:
    for size in ('Medium', 'Large'):
        for theme, (px, room) in LIBRARY_ROOM.items():
            p = sized(size, px)
            t = tr("Library", lang)
            if theme == 'bauhaus': t = t.upper()
            if any(width(t, theme, q) <= room for q in STEPS if q <= p): continue
            fail(f'Library pill [{theme}]: {lang} {t!r} is {width(t, theme, 12):.0f}px even at 12px, room {room}px ({size})')

# ---- 3b. Source rows (modes.c): the name on one line (a smaller face rather than "..."), the hint in two lines ----------
MODE_ROWS = [("Local Playback", None), ("Bluetooth Receiving", None),
             ("AirPlay Receiving", "Play audio sent from an iPhone or Mac"), ("USB DAC", "Be a USB sound card for a PC"),
             ("USB Storage", "Open the card on a computer")]
for lang in LANGS:
    for size in ('Medium', 'Large'):
        for theme in THEMES:
            p = sized(size, 16)
            room = 196 if theme == 'bauhaus' else 204
            for name, sub in MODE_ROWS:
                t = tr(name, lang)
                if not any(width(t, theme, q) <= room for q in STEPS if q <= p):
                    fail(f'Source row name [modes.c]: {lang} {t!r} is {width(t, theme, 12):.0f}px even at 12px, room {room}px ({theme}, {size})')
                if sub:
                    u = tr(sub, lang); n = wrapped_lines(u, theme, 12, room)
                    if n > 2: fail(f'Source row hint [modes.c]: {lang} {u!r} needs {n} lines, room 2 ({theme}, {size})')

# ---- 4. settings card: the name and value lines fit the 50 px card (settings.c row_two_lines) --------------------------
for theme in THEMES:
    for size in ('Medium', 'Large'):
        h = line_height(theme, sized(size, 16)) + line_height(theme, 14)
        if h > 46: fail(f'settings card [settings.c row_two_lines]: {theme} {size} needs {h}px of the 50px card')

# ---- 5. "..." labels have a fixed height: with LV_SIZE_CONTENT height LVGL wraps instead of cutting, and the second line
#         lands on whatever sits below (Source rows, screensaver title over artist, Now Playing artist over album) -------
VAR = r'([A-Za-z_]\w*(?:\[\w+\])?(?:(?:->|\.)\w+(?:\[\w+\])?)*)'
for f in sorted(UI.glob('*.c')):
    if re.match(r'^(font_|sqlite3|i18n_tables|lv_)', f.name): continue
    L = f.read_text(errors='replace').splitlines()
    starts = [i for i, l in enumerate(L) if re.match(r'^[A-Za-z].*\)\s*\{\s*$', l)] + [len(L)]
    for fs, fe in zip(starts, starts[1:]):
        body = '\n'.join(L[fs:fe])
        for m in re.finditer(r'lv_label_set_long_mode\(\s*' + VAR + r'\s*,\s*LV_LABEL_LONG_DOT\s*\)', body):
            v = re.escape(m.group(1))
            if re.search(r'theme_label_one_line\(\s*' + v + r'\s*\)', body) or \
               re.search(r'lv_obj_set_(?:style_max_)?height\(\s*' + v + r'\s*,', body) or \
               re.search(r'lv_obj_set_size\(\s*' + v + r'\s*,[^;]*,\s*(?!LV_SIZE_CONTENT)[^;]+\)\s*;', body): continue
            line = fs + body[:m.start()].count('\n') + 1
            fail(f'{f.name}:{line}: {m.group(1)} cuts with "..." but has no fixed height, so long text wraps onto the '
                 f'line below: use theme_label_one_line({m.group(1)})')

# ---- report: places that cut with "..." by design ----------------------------------------------------------------------
# Quick Settings grid captions (quicksettings.c caption_fit): 14 px, or 12 px upper-case in the ring theme (something) and
# blueprint's own tile style; a caption too wide for its 80 px column steps down to 12 px, then is cut with "..."
CAP_UPPER12 = {'qs-tile.ring@1', 'qs-tile.double-circle@1'}
for lang, size, theme in cases():
    qs = THEMES[theme].get('screens', {}).get('quick_settings', {})
    tile = qs.get('tile')
    checklist = qs.get('use') == 'qs.checklist@1'
    room = 146 if checklist else 74 if tile == 'qs-tile.scrap@1' else 80
    for en in QS_CAPS:
        t = tr(en, lang)
        if checklist:
            t, px = t.lower(), sized(size, 16)
        elif tile in CAP_UPPER12:
            t, px = t.upper(), 12
        else:
            if tile == 'qs-tile.scrap@1':
                t = t.lower()
            px = 14 if width(t, theme, 14) <= room else 12
        if width(t, theme, px) > room and VERBOSE:
            print(f'  Quick Settings shortens {lang} {t!r} to {room}px ({theme}, {size})')


def regressions():
    theme = (UI / 'theme.c').read_text()
    quick = (UI / 'quicksettings.c').read_text()
    cut = re.search(r'^void theme_label_cut\(.*?^}', theme, re.M | re.S).group()
    room = re.search(r'^static int caption_room\(.*?^}', quick, re.M | re.S).group()
    cache = quick[quick.index('#define QS_CAP_W'):quick.index('static lv_obj_t *dim_tile')]
    harness = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int advance; } lv_font_t;
typedef struct obj {
    struct obj *parent;
    int width, style_width;
    char text[256];
} lv_obj_t;
static const lv_font_t font = {1};
static const lv_font_t *lv_obj_get_style_text_font(lv_obj_t *l, int part){
    (void)l; (void)part; return &font;
}
static int lv_obj_get_style_text_letter_space(lv_obj_t *l, int part){
    (void)l; (void)part; return 0;
}
static const char *lv_label_get_text(lv_obj_t *l){ return l->text; }
static void lv_label_set_text(lv_obj_t *l, const char *text){
    snprintf(l->text, sizeof l->text, "%s", text);
}
static int text_w(const char *text, const lv_font_t *f, int space){
    int width = 0;
    for(const unsigned char *p = (const unsigned char *)text; *p; p++)
        if((*p & 0xC0) != 0x80) width += f->advance + space;
    return width;
}
#define QT_COUNT 1
static lv_obj_t *g_qs_root, *g_tile_lbl[QT_COUNT];
static lv_obj_t *lv_obj_get_parent(lv_obj_t *o){ return o->parent; }
static void lv_obj_update_layout(lv_obj_t *o){ o->width = o->style_width; }
static int lv_obj_get_width(lv_obj_t *o){ return o->width; }
'''
    cases = r'''
static int failed;
static void check(int pass, const char *message){
    if(!pass){ puts(message); failed = 1; }
}
int main(void){
    lv_obj_t label = {0}, screen = {0}, checklist = {.style_width = 210};
    char text[190], expected[132];
    memset(text, 'i', 126);
    strcpy(text + 126, "\xC3\xA9" "additional text that needs truncation");
    memcpy(expected, text, 128);
    strcpy(expected + 128, "...");
    theme_label_cut(&label, text, 130);
    check(!strcmp(lv_label_get_text(&label), expected), "cut must keep the complete UTF-8 character crossing byte 127");
    theme_label_cut(&label, "abcd", 2);
    check(!strcmp(label.text, ""), "cut must fit when the dots are too wide");
    theme_label_cut(&label, "abcd", 3);
    check(!strcmp(label.text, "..."), "dots alone fit at their exact width");

    g_qs_root = &screen;
    g_tile_lbl[0] = &label;
    label.parent = &screen;
    check(caption_room(0) == 80, "grid caption gets one column");
    label.parent = &checklist;
    check(caption_room(0) == 146, "reparented Terminal caption gets the measured checklist width");
    return failed;
}
'''
    with tempfile.TemporaryDirectory(prefix='diskos-layout-fit-') as temp:
        source, binary = Path(temp) / 'test.c', Path(temp) / 'test'
        source.write_text('\n'.join((harness, cache, cut, room, cases)))
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        str(source), '-o', str(binary)], check=True)
        return subprocess.run([str(binary)], timeout=10).returncode

if regressions():
    fail('UTF-8 label cut or Terminal caption room regression')

if fails:
    print(f'{len(fails)} layout overflow(s):')
    for f in fails: print('  FAIL', f)
    raise SystemExit(1)
print(f'{len(LANGS)} languages x {len(THEMES)} themes x 2 text sizes: every checked place fits')
print('COMPLETE layout_fit_test.py')   # last line: the runner requires it, so an early clean exit cannot pass
