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
import csv, re, sys

UI = Path(__file__).resolve().parents[1]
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

# theme -> its UI face per size (theme_defs.c); Default is Montserrat. 'something' shares the mono faces.
THEMES = {'default': 'lvgl/src/font/lv_font_montserrat_{}.c', 'something': 'font_mono_{}.c', 'hi-fi': 'font_hifi_ui_{}.c',
          'terminal': 'font_term_ui_{}.c', 'bauhaus': 'font_bauh_ui_{}.c', 'blueprint': 'font_blue_sans_{}.c',
          'stone': 'font_stone_ui_{}.c', 'zine': 'font_zine_ui_{}.c'}
LARGE = {12: 12, 14: 14, 16: 18, 18: 20, 20: 20}   # theme.c sized_role(): Large moves UI_16 and UI_18 up one size

FACE_OVERRIDE = {('something', 12): 'font_mono_bold_12.c', ('blueprint', 12): 'font_mono_bold_12.c',
                 ('blueprint', 24): 'font_mono_24.c'}   # theme_defs.c: these sizes borrow another face

def face(theme, px):
    p = UI / FACE_OVERRIDE.get((theme, px), THEMES[theme].format(px))
    if not p.exists(): raise SystemExit(f'FAIL no {p.name} for theme {theme} at {px}px')
    return p

def sized(size, px): return LARGE[px] if size == 'Large' else px   # sized_role(): Large only grows 16 and 18

def line_height(theme, px): return load(face(theme, px))[2]

@functools.lru_cache(maxsize=None)
def width(text, theme, px):
    """the theme face, then ui_font_cjk(px)'s chain (Montserrat, the compiled international face, Source Han = 1 em)"""
    chain = [face(theme, px), UI / f'lvgl/src/font/lv_font_montserrat_{px}.c', UI / f'font_intl_{px}.c']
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

LANGS = ['en', 'zh', 'tw', 'ja', 'ko', 'es', 'pt', 'it', 'de', 'fr', 'ru']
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
    ('Wi-Fi Details row name (value box starts at x 110)', 'wifi.c info_row', 14, 94,
     ["Network", "IP Address", "Router", "Signal", "Security", "Frequency", "BSSID"]),
    ('Quick Settings setup row (switch on the right)', 'quicksettings.c qscfg_row', 16, 186, ["Playback controls"] + QS_CAPS),
    ('Overlays row (switch on the right)', 'settings.c cc_label', 16, 184, ["Time", "Date", "Battery", "Now Playing", "Weather"]),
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
LIBRARY_ROOM = {'default': (18, 200 - 76 - 14), 'hi-fi': (18, 184 - 58), 'blueprint': (18, 156 - 58), 'stone': (18, 186 - 58),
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
            for name, sub in MODE_ROWS:
                t = tr(name, lang)
                if not any(width(t, theme, q) <= 204 for q in STEPS if q <= p):
                    fail(f'Source row name [modes.c]: {lang} {t!r} is {width(t, theme, 12):.0f}px even at 12px, room 204px ({theme}, {size})')
                if sub:
                    u = tr(sub, lang); n = wrapped_lines(u, theme, 12, 204)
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
               re.search(r'lv_obj_set_height\(\s*' + v + r'\s*,', body) or \
               re.search(r'lv_obj_set_size\(\s*' + v + r'\s*,[^;]*,\s*(?!LV_SIZE_CONTENT)[^;]+\)\s*;', body): continue
            line = fs + body[:m.start()].count('\n') + 1
            fail(f'{f.name}:{line}: {m.group(1)} cuts with "..." but has no fixed height, so long text wraps onto the '
                 f'line below: use theme_label_one_line({m.group(1)})')

# ---- report: places that cut with "..." by design ----------------------------------------------------------------------
# Quick Settings grid captions (quicksettings.c caption_fit): 14 px, or 12 px upper-case in the ring theme (something) and
# blueprint's own tile style; a caption too wide for its 80 px column steps down to 12 px, then is cut with "..."
CAP_UPPER12 = {'something', 'blueprint'}
cut_caps = []
for lang in LANGS:
    for theme in THEMES:
        if theme == 'terminal': continue                  # a checklist there: each caption has its own row
        for en in QS_CAPS:
            t = tr(en, lang)
            if theme in CAP_UPPER12: t, px = t.upper(), 12
            else: px = 14 if width(t, theme, 14) <= 80 else 12
            if width(t, theme, px) > 80: cut_caps.append((lang, theme, t, width(t, theme, px)))
if VERBOSE:
    for lang, theme, t, w in cut_caps:
        print(f'  note: Quick Settings caption shortened with "...": {lang} {t!r} {w:.0f}px > 80 ({theme})')

if fails:
    print(f'{len(fails)} layout overflow(s):')
    for f in fails: print('  FAIL', f)
    raise SystemExit(1)
print(f'{len(LANGS)} languages x {len(THEMES)} themes x 2 text sizes: every checked place fits')
print('COMPLETE layout_fit_test.py')   # last line: the runner requires it, so an early clean exit cannot pass
