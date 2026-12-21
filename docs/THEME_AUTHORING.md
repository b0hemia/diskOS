
# Make a diskOS theme

This guide covers diskOS 1.3.0. A `.disktheme` is a plain-text JSON file. It can set colours, select built-in fonts and layouts, and carry its own images. diskOS handles playback, navigation and the library.

## Make your first theme

1. Copy `Starter.disktheme` from `Themes` at the top of your SD card. If it is missing, use the [Starter file](../ui/themes/Starter.disktheme). diskOS tries to create the folder and Starter on a mounted, writable card with free space. It leaves an existing Starter in place.
2. Open the copy in a text editor. Save it as `Harbour.disktheme`. Set `id` to `"example.harbour"` and `name` to `"Harbour"`. Set `author`, `license` and, if you want one, `description`. Keep the filename and `id` stable when you revise a theme.
3. For a fixed blue accent, replace the whole `accent` object with `{"policy": "fixed"}`. In `palettes.dark`, set `accent_primary` to `"76B8FF"`. In `palettes.light`, set it to `"005EAD"`. Keep the other palette keys. This gives you a complete theme with the default layouts.
4. Put the file directly in `Themes` on the SD card. Open **Settings > Display > Theme** and tap **Harbour** under **On the SD card**.
5. Tap **Preview**. Swipe left inside the circle to move from Home to Now Playing to Songs. Swipe right inside the circle to go back a page. Tap **Back** to return to the details. Preview uses sample content and leaves the running theme in use.
6. Set **Appearance** to Dark or Light and reopen Preview to check each palette. Tap **Apply** when ready. diskOS saves your choice and reloads the interface to the Theme list. Local playback can continue during the reload.

See [Themes in the diskOS tour](TOUR.md#eight-themes). The [eight bundled theme files](../ui/themes/builtin/) show combinations you can adapt. Give a copied theme a new `id` outside `diskos.*` before adding it to the card.

## What the picker shows

The eight built-in themes come first. The picker accepts up to 64 regular theme files directly in `Themes`, including files with errors. It sorts the chosen files by display name without regard to case, then by filename. When more files qualify, the picker shows **Only 64 themes from the SD card are listed.** A present saved file gets a place within the limit. Use `Themes` as the folder name when creating it. diskOS also reuses an existing spelling that differs only in case.

A theme's details show its name, author, optional description and three swatches for the current appearance. The swatches are `canvas`, `surface_raised` and `accent_primary`. The details show a count of any contrast notes and whether they affect Dark, Light or both. You can apply a theme with contrast notes.

An invalid entry is dimmed and shows **Can't use - CODE**. Tap it for the code, location, explanation and filename. If a file with an error gives no usable display name, look for its filename. If a file does not appear at all, first check its location, filename and the 64-file limit.

**In use** means the theme is both saved and running. If you edit the card file while its details are open, reopen **Preview** to load the new version. If Apply detects a change, it says **The theme file changed - preview it again**. If saving or reloading fails, diskOS keeps the previous choice or tries to restore it. If Preview itself says **Couldn't render theme preview**, try reducing the images or simplifying the theme.

Card themes need a mounted card for Preview and Apply. If the file disappears while Preview is open, moving to another preview page closes it and shows **Theme not found**. A theme already running can stay in use after card removal.

At startup, a missing or invalid saved card theme, or a file with a different `id`, makes diskOS use Halo while retaining the saved choice. A missing saved file appears as **Not found** in the picker. Put a valid file with the original filename and `id` back in `Themes` for the next startup. You can also select another theme in the picker.

## File rules

- Save as UTF-8 without a byte-order mark. Use printable ASCII in JSON keys and strings. Use ordinary spaces or line breaks between fields.
- Use a regular file with an 11 to 64 byte name, including the exact lowercase `.disktheme` suffix. Use ASCII letters, digits, dots, underscores and hyphens. Start with a character other than a dot.
- Use a JSON object at the top. Put keys and strings in double quotes. Leave out comments, trailing commas, duplicate keys and unknown keys.
- Use whole numbers within each field's bounds. Leave out leading zeros, decimal points and exponents. All ranges in this guide include both ends.
- Choose an entry by name, such as `"progress.dotted@1"`. To pass parameters, use an object such as `{"use": "progress.arc@1", "width": 2}`. Use the same forms for nested entries. Keep the `@1` suffix.
- An explicit entry uses that entry's parameter defaults. Some slots have an omitted choice with its own preset parameters. When you choose the entry explicitly, supply any of those parameters you want to keep.

### Top-level keys

| Key | Value |
|---|---|
| `format` | Required. `"diskos.theme"` |
| `format_version` | Required. Integer `1` |
| `catalogue` | Required. Integer `1` |
| `id` | Required. 3 to 64 bytes. Use lowercase letters, digits, dots and hyphens. Include a dot. Consecutive dots and leading or trailing dots or hyphens are invalid. `diskos.*` is reserved. |
| `name` | Required. Picker name, 1 to 24 bytes. |
| `revision` | Required. Your revision number, 1 to 1000000000. |
| `author` | Required. Credit shown in the details, 1 to 48 bytes. |
| `license` | Required. 1 to 64 bytes. Use the SPDX identifier for the licence you choose, such as `GPL-3.0-or-later`. |
| `description` | Optional. Detail text, up to 160 bytes. Defaults to an empty string. |
| `palettes` | Required. Complete `dark` and `light` palettes. |
| `accent`, `aliases` | Optional. Accent policy and colour aliases. |
| `fonts` | Optional. Built-in font assignments. |
| `text` | Optional. Set `case` to `"keep"` (default), `"upper"` or `"lower"`. This affects text such as dates, captions and titles where the screen uses theme case. |
| `background`, `controls`, `header`, `lists`, `screens` | Optional. Layout and style choices. |
| `assets` | Optional. Array of embedded PNGs. |

## Colours, appearance and accent

Write palette values as six hex digits in a string, such as `"2C2C2E"`. Leave out the `#`. Include all 69 keys below in each palette.

| Use | Palette keys |
|---|---|
| Backgrounds and surfaces | `canvas`, `scrim`, `image_tint`, `surface`, `surface_raised`, `surface_strong`, `surface_selected`, `art_placeholder`, `list_pressed`, `surface_pressed`, `raised_pressed`, `border`, `border_strong`, `outline_bright`, `connected_surface` |
| Controls and ornaments | `control_track`, `control_track_strong`, `control_fill`, `control_knob`, `control_fill_muted`, `on_control`, `control_off`, `grabber`, `page_dot_active`, `page_dot_inactive`, `page_dot_dim`, `key_surface`, `key_selected`, `key_text`, `key_pressed`, `switch_off`, `switch_on`, `switch_knob`, `input_cursor`, `input_placeholder`, `action_surface`, `on_action`, `action_shadow`, `widget_primary`, `widget_track`, `signal_active`, `signal_inactive`, `art_wall_front`, `art_wall_side`, `dot_grid`, `decor_1`, `decor_2` |
| Text and icons | `text_primary`, `text_secondary`, `text_muted`, `text_disabled`, `text_footnote`, `text_lyrics`, `text_separator`, `text_hint`, `on_accent` |
| Accents and statuses | `accent_primary`, `accent_emphasis`, `accent_idle`, `status_info`, `status_success`, `status_danger`, `status_danger_strong`, `status_warning`, `folder_icon`, `danger_surface`, `danger_surface_pressed`, `danger_button_surface`, `danger_panel_surface` |

**Appearance** selects the palette. Auto follows the device clock when it is set. Outdoor Mode forces Light. QR codes and other fixed identity colours stay under diskOS control. The boot glow and shutdown trail use `accent_primary`.

A colour parameter takes a role name such as `"text_secondary"`. It can also take `"paper"` or `"ink"`. Set `aliases.paper` and `aliases.ink` to objects with `dark` and `light` keys. Each value names a palette role. Missing paper entries use `surface`. Missing ink entries use `text_primary`. Use `"accent"` for the live accent only where listed.

- `accent.policy` defaults to `"fixed"`. The live accent uses the palette's `accent_primary`.
- `"album"` follows the accent derived from album art or the user's chosen accent. With an automatic accent and no track, diskOS uses `accent_idle`.
- With `"album"`, `album_fit` defaults to `"both"`. diskOS moves the accent toward white in Dark or black in Light. It aims for 4.5:1 against `canvas` and `surface` and 3:1 for `on_accent` on the accent. `"light_only"` fits Light and keeps the source colour in Dark. Starter uses `"album"` with `"light_only"`. Supply `album_fit` only with `"album"`.

## Fonts

A font slot takes a role such as `"role:ui_16"` or a built-in face such as `"face:inter-semibold-16"`. In `fonts.roles`, assign a `face:` reference to each role you want to change. A text slot needs a text face. The `clock` and `saver_clock` roles and numeric time slots also accept clock faces. Font files stay outside the format.

| Role | Default face |
|---|---|
| `ui_10`, `ui_12`, `ui_14`, `ui_16`, `ui_18`, `ui_20`, `ui_22`, `ui_24`, `ui_28`, `ui_32`, `ui_36`, `ui_40` | `base-N` at the matching size |
| `user_14`, `user_16`, `user_18`, `user_20` | `user-N` at the matching size |
| `header` | `user-18` |
| `clock` | `base-28` |
| `saver_clock` | `base-40` |
| `date` | `base-14` |

Set `fonts.substitute_base_faces` to `true` to replace base text faces at 12, 14, 16, 18, 20, 22 and 24 px during shared styling. The 22 px substitution uses `ui_24`. The default is `false`. Set `fonts.large_text` to `"ui_24"` to replace base text faces at 28, 32, 36 and 40 px in the same pass. This setting works on its own and defaults to `"own"`. Glyph-only labels keep their faces. The user's Font Size setting remaps some body roles.

Join the prefix and size with a hyphen to get a face ID.

| Prefix | Sizes | Class |
|---|---|---|
| `base` | 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40 | Text |
| `user` | 14, 16, 18, 20 | Text with language fallback |
| `plexmono-bold` | 12 | Text, ASCII |
| `plexmono-semibold` | 14, 16, 18, 20, 24 | Text |
| `doto-bold` | 18, 28 | Text, ASCII and Latin-1 |
| `inter-semibold` | 12, 14, 16, 18, 20, 24 | Text |
| `dseg7-bold` | 20, 64 | Clock |
| `jbmono-medium` | 12, 14, 16, 18, 20, 24 | Text |
| `jbmono-extrabold` | 72 | Clock |
| `grotesk-medium` | 12, 14, 16, 18, 20, 24 | Text |
| `grotesk-bold` | 22, 32 | Text |
| `grotesk-bold` | 96, 140 | Clock |
| `plexsans-medium` | 14, 16, 18, 20 | Text |
| `plexmono-regular` | 56 | Clock |
| `nunito-bold` | 12, 14, 16, 18, 20, 24 | Text |
| `nunito-extrabold` | 64 | Clock |
| `courier-regular` | 12, 14, 16, 18, 20, 24 | Text |
| `courier-bold` | 16, 20 | Text |
| `glitch-regular` | 26 | Text, ASCII, Latin-1 and Cyrillic U+0400 through U+045F |
| `courier-bold` | 50 | Clock |

Most of the custom text faces cover printable ASCII, Latin-1 U+00A0 through U+00FF, typographic quotes, an ellipsis and a bullet. Clock faces cover digits, colon, hyphen, space, A, M and P.

In the applied theme, missing glyphs in standard sizes can fall back through the Montserrat, international, stock and built-in CJK faces. Special sizes try the stock face and then the 16 px fallback chain. The 26 px face also tries a 24 px Polish face before that chain. Preview uses a shorter fallback path. Check titles from your own library after applying the theme.

## Embedded images and limits

Each `assets` item has two required keys. `id` is a unique string of 1 to 24 bytes made of lowercase letters, digits and hyphens. `png` is the PNG in standard base64. Use canonical padding and paste the base64 as one line, without whitespace, JSON escapes or a `data:` prefix.

Export a still, non-interlaced, 8-bit RGB or RGBA PNG with valid chunk CRCs. Each side can be 1 to 360 px. Each image slot takes a pair such as `{"dark": "paper-dark", "light": "paper-light"}`. You can use the same ID twice.

| Slot | Where to put the pair |
|---|---|
| Screen background | `background.image`. Use `texture.none@1` or omit `texture`. |
| Local cover placeholder | `image` in `placeholder.image@1`. Use `np.centred-cover@1`, `np.split-art@1` or `np.taped-cover@1`. |
| Receiver waiting image | `image` in `waiting.image@1`, selected under `rx.centred@1`. |

The budgets include unused assets. To reduce decoded memory, shrink the images or reuse an asset across appearances.

| What | Maximum |
|---|---:|
| Whole file | 2 MiB (2,097,152 bytes) |
| Structural JSON, excluding the bytes inside each `png` value's quotes | 128 KiB |
| JSON tokens | 8,192 |
| JSON nesting, with the root counted | 12 levels |
| Decoded key or string outside `png` | 160 bytes |
| Images | 8 |
| One PNG before base64 | 512 KiB |
| All PNGs before base64 | 1 MiB |
| All decoded images, at 4 bytes per pixel | 2 MiB |
| Resolved theme data | 64 KiB |
| Temporary PNG decoder workspace per image | 1 MiB |
| Shared theme allocation budget during load and preview | 8 MiB |

## Catalogue

The tables show parameters and defaults. For example, `width` 1-12 (6) means a default of 6 and an allowed range of 1 through 12. A colour or font next to `=` is the default reference. Positions, sizes and tracking are in pixels. Opacity uses integer percentages. Use JSON booleans `true` and `false`. Use quoted strings for names and references.

Where offered, `"none"` leaves out a part, `"base"` uses the default placement or style, `"screen"` uses the screen's own style, and `"keep"` keeps the existing property.

Glyph text takes 1 to 4 printable ASCII characters unless noted. Named icons are `icon:arrow-left`, `icon:chevron-left`, `icon:chevron-right`, `icon:audio`, `icon:refresh`, `icon:search`, `icon:play`, `icon:pause` and `icon:folder`. Header back marks use the choices listed under Header.

### Background

| Key | Values |
|---|---|
| `texture` | `texture.none@1` (default), `texture.dots@1`, `texture.grid@1`, `texture.scanlines@1`, `texture.paper@1`, `texture.bezel@1`. These give a plain canvas, dots, grid, scanlines, paper speckle or rim ticks. |
| `image` | An asset pair, or `null` (default). |
| `plain` | Array of distinct values from `"home"`, `"library"` and `"now_playing"`. Defaults to `[]`. These screens omit the theme texture or background image. `"now_playing"` also covers the themed receiver background. |
| `album_backdrop` | Object with booleans `home` and `now_playing`, both `true` by default. They control the blurred cover backdrop. The key/value Now Playing layout omits that backdrop. |

### Controls

Put the selections below in `controls` under the given keys. Shared styling applies where a screen uses that control. Settings uses its own round switch.

| Key | Default | Other entries and parameters |
|---|---|---|
| `row` | `row.default@1` | See Rows. |
| `row_drill` | `drill.chevron@1` | See Drill marks. |
| `button` | `button.default@1` | See Buttons. |
| `card` | `card.default@1` | See Cards. |
| `popup` | `popup.default@1` | See Popups. |
| `switch` | `switch.default@1` | See Switches and sliders. |
| `slider` | `slider.default@1` | See Switches and sliders. |
| `entry` | `entry.default@1` | See Inputs and confirmation. |
| `confirm_mark` | `mark.tick@1` | `mark.star@1`, with `font` = `role:ui_20`. |
| `positive_role` | `"status_success"` | Colour reference. |
| `info_text_role` | `"status_info"` | Colour reference. |
| `search_query_role` | `"text_primary"` | Colour reference or `{"dark": "...", "light": "..."}` with a colour reference for each appearance. |
| `search_hint_role` | `"text_muted"` | Same form as `search_query_role`. |

#### Rows

| Entry | Parameters |
|---|---|
| `row.default@1` | App styling. |
| `row.hairline-pill@1` | `rule_width` 0-2 (1), `rule_role` = `border`, `pressed_border_width` 1-4 (2), `pressed_border_role` and `chevron_role` = `accent_primary`. |
| `row.hairline-fill@1` | `radius` 0-12 (6), `rule_width` 0-2 (1), `rule_role` = `border`, `pressed_fill_role` = `surface_raised`, `text_tracking` 0-3 (1). |
| `row.cursor-bar@1` | `bar_width` 2-6 (4), `bar_role` = `accent_primary`, `pressed_fill_role` = `surface_selected`. |
| `row.outline@1` | `pressed_border_width` 1-2 (1), `pressed_border_role` = `decor_1`. |
| `row.blob@1` | `fill_role` = `surface`, `pressed_fill_role` = `surface_raised`, `edge_role` = `dot_grid`, `edge_drop` 0-4 (3), `press_dy` 0-3 (2). |
| `row.block@1` | `fill_role` = `surface`, `pressed_fill_role` = `accent_primary`. |
| `row.highlighter@1` | `pressed_fill_role` = `decor_1`, `text_role` = `text_primary`, `pressed_text_role` = `decor_2`. |

#### Drill marks

| Entry | Parameters |
|---|---|
| `drill.chevron@1` | `role` = `screen`, or a colour. |
| `drill.glyph@1` | `text` is required and takes glyph text or a named icon. `font` = `role:ui_16`, `role` = `text_muted`. |
| `drill.matrix-arrow@1` | `role` = `accent_primary`. |
| `drill.led@1` | `size` 4-8 (6), `off_role` = `border_strong`, `on_role` = `accent_primary`, `right_inset` 4-12 (8). |

#### Buttons

| Entry | Parameters |
|---|---|
| `button.default@1` | App styling. |
| `button.plate@1` | `radius` 0-12 (6), `edge_role` = `border_strong`, `label_tracking` 0-3 (1). |
| `button.bracket@1` | `border_role` = `text_secondary`, `pressed_fill_role` = `surface_selected`. |
| `button.outline@1` | `outline_role` = `accent_primary`, `pressed_fill_role` = `surface_raised`. |
| `button.pill@1` | `edge_role` = `dot_grid`, `edge_drop` 0-4 (3), `press_dy` 0-3 (2). |
| `button.block@1` | `round_below` 0-120 (70). |
| `button.scrap@1` | `fill_role` = `paper`, `pressed_fill_role` = `keep` or a colour, `edge_role` = `decor_2`, `edge_width` 1-3 (2), `press_dx` and `press_dy` 0-3 (2). |
| `button.hairline-pill@1` | `fill_role` = `surface`, `border_role` = `border_strong`, `pressed_border_role` = `accent_primary`. |

#### Cards

| Entry | Parameters |
|---|---|
| `card.default@1`, `card.flat@1`, `card.square@1` | None. |
| `card.plate@1` | `radius` 0-12 (6), `edge_role` = `border_strong`. |
| `card.framed@1` | `fill_role` = `surface`, `border_role` = `accent_primary`. |
| `card.rounded@1` | `radius` 0-32 (22). |
| `card.rule@1` | `rule_role` = `border_strong`. |

#### Popups

| Entry | Parameters |
|---|---|
| `popup.default@1` | App styling. |
| `popup.plate@1` | `radius` 0-16 (8), `edge_role` = `border_strong`. |
| `popup.window@1` | `fill_role` = `canvas`, `frame_role` = `accent_primary`. |
| `popup.framed@1` | `fill_role` = `surface`, `frame_role` = `accent_primary`. |
| `popup.pebble@1` | `radius` 0-32 (26), `edge_role` = `dot_grid`, `edge_drop` 0-5 (4). |
| `popup.poster@1` | `frame_width` 0-4 (3), `frame_role` = `text_primary`. |
| `popup.scrap@1` | No parameters. Paper treatment for filled popups under 340 px wide. |
| `popup.hairline@1` | `radius` 0-32 (24), `border_role` = `border_strong`. Applies to filled popups under 340 px wide. |

#### Switches and sliders

| Entry | Parameters |
|---|---|
| `switch.default@1`, `switch.square@1` | None. |
| `switch.rounded@1` | `radius_track` and `radius_indicator` 0-12 (4), `radius_knob` 0-12 (3). |
| `switch.bracket-text@1` | `font` = `role:ui_16`, `on_role` = `accent_primary`, `off_role` = `text_secondary`. |
| `slider.default@1`, `slider.square@1`, `slider.round@1` | None. |
| `slider.rounded@1` | `radius_track` and `radius_indicator` 0-8 (2), `radius_knob` 0-8 (3). |
| `slider.outline-wash@1` | `wash_min_height` 12-40 (20), `outline_role` = `accent_primary`, `wash_opa` 10-100 (40). |
| `slider.square-knob@1` | `knob_radius` 0-64 or `"circle"` (default), `knob_role` = `decor_2`, `knob_border_width` 0-3 (0), `knob_border_role` = `decor_1`. |

#### Inputs and confirmation

| Entry | Parameters |
|---|---|
| `entry.default@1`, `entry.square@1`, `mark.tick@1` | None. |
| `entry.rounded@1` | `radius` 0-24 (6), `selected_radius` 0-24 or `"keep"` (default). |
| `entry.outlined@1` | `border_role` = `border_strong`. |
| `entry.paper@1` | `selected_role` = `decor_1`, `selected_text_role` = `decor_2`. |
| `mark.star@1` | `font` = `role:ui_20`. |

### Header

Set `header` to `header.corner@1` (default) for a top-left Back button and title, or `header.edge@1` for Back at the left rim. Both support a `back_mark` of `drill.matrix-arrow@1`. Corner also supports `"icon:chevron-left"` (its default). Edge also supports `"icon:arrow-left"` (its default), `"<"` and `"<<"`.

| Key | Values |
|---|---|
| `form` | `title.plain@1` (default), `title.path@1`, `title.figure@1`, `title.cap@1` or `title.tape@1`. |
| `title_role`, `other_title_role` | Colour. Defaults are `text_primary` and `"screen"` respectively. `other_title_role` also accepts `"screen"`. |
| `title_tracking` | 0-4 (0). |
| `other_title_tracking` | 0-4. Defaults to `title_tracking`. |
| `title_pad_x` | 0-12 (0). |
| `rule`, `rule_role` | `"none"` (default) or `"underline"`. Rule colour defaults to `accent_primary`. |
| `headroom` | 0-8 (0). |
| `cursor` | `"none"` (default) or `cursor.block@1`. The block follows the title and blinks. It takes `width` 4-12 (8), `height` 8-20 (16) and `role` = `accent_primary`. |

`title.plain@1`, `title.path@1` and `title.figure@1` take no parameters. Path uses underscores for spaces. Figure uses a figure number. `title.tape@1` uses `role` = `decor_1`. Use `title.cap@1` with `header.edge@1`. Its `pairs` array has three fill and ink pairs. The default is `[["decor_2", "dot_grid"], ["decor_1", "on_accent"], ["accent_primary", "on_accent"]]`.

### Lists

| Key | Values |
|---|---|
| `numbering` | `"none"` (default) or `numbering.figure@1`. |
| `ornament` | `"none"` (default), `ornament.registration@1`, `ornament.shapes@1` or `ornament.underline@1`. |
| `row_value` | `"none"` (default) or `value.duration-column@1`. |
| `category_font` | Font for Settings categories, or `"screen"` (default). |
| `choice_rows` | `"filled"` (default) or `"selected_only"`. Use the latter for transparent unselected choice rows. |

| Entry | Parameters |
|---|---|
| `numbering.figure@1` | Two-digit numbering for lists without two-line rows. `min_rows` 2-5 (3), `font` = `role:ui_12`, `role` = `text_muted`, `x` 4-12 (8), `shift` 20-32 (26). |
| `ornament.registration@1` | `role` = `accent_primary`. |
| `ornament.shapes@1` | `sequence` is three colours for circle, square and triangle. Default `["accent_primary", "decor_2", "decor_1"]`. `pressed_role` = `dot_grid`. |
| `ornament.underline@1` | `max_length` 60-160 (116), `role` = `accent_primary`. |
| `value.duration-column@1` | `font` = `role:ui_14`, `role` = `text_secondary`, `title_width` 160-190 (178). |

### Screens

Put these keys in `screens`. The sections below list layouts and the parts each one supports.

| Key | Default |
|---|---|
| `home` | `home.centred@1` |
| `now_playing` | `np.centred-cover@1` |
| `receiver` | `rx.centred@1` |
| `quick_settings` | `qs.grid@1` |
| `saver` | `saver.standard@1` |
| `empty` | `empty.centred@1` |

#### Home

All Home layouts accept `date_tracking` 0-6 (0) and `controls_style` = `"layout"`. They accept `"accent"` for `play_role`. `home.centred@1` also takes `progress`, with `progress.capsule-perimeter@1` as the default or `"none"` to hide it.

For `thumb`, use `thumb.art@1`, `thumb.waveform@1`, `thumb.indicator@1` or `thumb.glyph@1` with the six layouts marked **Any visible**. Command requires a glyph. Poster requires `thumb.none@1`. The first clock listed for each layout is its default.

| Layout | Clock choices | Thumbnail and default | Default `date_role` / `status_role` / `play_role` |
|---|---|---|---|
| `home.centred@1` | `clock.text@1` | Any visible. `thumb.art@1`. | `text_muted` / `text_secondary` / `text_primary` |
| `home.matrix@1` | `clock.matrix@1`, `clock.text@1` | Any visible. `thumb.waveform@1`. | `text_secondary` / `text_secondary` / `accent_primary` |
| `home.faceplate@1` | `clock.ghost-segment@1`, `clock.text@1` | Any visible. `thumb.indicator@1`. | `text_secondary` / `text_muted` / `accent_primary` |
| `home.command@1` | `clock.text-block@1`, `clock.text@1` | `thumb.glyph@1`, with `text` = `>` and `font_large` = `role:ui_14` when omitted. | `text_primary` / `text_muted` / `text_primary` |
| `home.drafting@1` | `clock.framed-text@1`, `clock.text@1` | Any visible. Glyph with `text` = `>` and `role` = `decor_1`. | `accent_primary` / `text_muted` / `accent_primary` |
| `home.stepped@1` | `clock.stepped-pill@1`, `clock.text@1` | Any visible. `thumb.art@1`. | `text_secondary` / `text_secondary` / `on_accent` |
| `home.poster@1` | `clock.stacked-numeral@1` | `thumb.none@1`. | `text_muted` / `text_secondary` / `on_accent` |
| `home.cutout@1` | `clock.digit-tile@1`, `clock.text@1` | Any visible. Glyph with `text` = `>>` and `font` = `role:ui_14`. | `decor_2` / `text_secondary` / `accent_primary` |

| Thumbnail | Parameters |
|---|---|
| `thumb.art@1`, `thumb.indicator@1`, `thumb.none@1` | None. These show cover art with a fallback glyph, a square indicator, or a hidden thumbnail. |
| `thumb.waveform@1` | `ring_role` = `accent_primary`, `bar_role` = `text_primary`. |
| `thumb.glyph@1` | `text` is required. Use glyph text or a named icon. `font` = `role:ui_16`, `font_large` defaults to `font`, `role` = `accent_primary`. |

#### Clocks

| Entry | Parameters |
|---|---|
| `clock.text@1` | `role` = `text_primary`. `meridiem` = `"in_face"` on Home. Saver also accepts `"apart_small"` for `ui_14` or `"apart_date"` for the `date` role. |
| `clock.matrix@1` | `ink_role` = `text_primary`, `colon_role` = `accent_primary`. |
| `clock.ghost-segment@1` | `well_role` = `surface`, `well_radius` 0-16 (10), `ghost_role` = `decor_1`, `digit_role` = `accent_primary`, `meridiem_font` = `role:ui_12`. |
| `clock.text-block@1` | `block_width` 4-16 (12), `block_height` 24-60 (52), `block_role` = `accent_primary`, `gap` 6-20 (14), `meridiem_font` = `role:ui_16`, `meridiem_role` = `text_secondary`. |
| `clock.framed-text@1` | `block_role` = `canvas`, `caption_role` and `meridiem_role` = `decor_1`. |
| `clock.stepped-pill@1` | `hours_fill` = `surface_raised`, `hours_ink` = `text_primary`, `minutes_fill` = `accent_primary`, `minutes_ink` = `on_accent`, `meridiem_role` = `text_secondary`. |
| `clock.stacked-numeral@1` | `hours_role` = `text_primary`, `minutes_role` and `meridiem_role` = `accent_primary`. |
| `clock.digit-tile@1` | `tiles` is four fill and ink pairs. Default `[["paper", "ink"], ["accent_primary", "on_accent"], ["decor_1", "decor_2"], ["paper", "ink"]]`. `colon_role` = `text_primary`, `meridiem_ink` = `decor_2`, `meridiem_fill` = `accent_primary`. |

#### Local Now Playing

`np.centred-cover@1` uses a seek ring. The other three layouts use a straight seek bar.

| Key in `np.centred-cover@1` | Values |
|---|---|
| `progress` | `progress.arc@1` (default), `progress.dotted@1`, `progress.bezel-ticks@1`, `progress.segmented-tail@1`. |
| `placeholder` | `placeholder.note@1` (default), `placeholder.matrix@1`, `placeholder.well@1`, `placeholder.drafting@1`, `placeholder.pebble@1`, `placeholder.image@1`. |
| `cover_radius`, `cover_border_width`, `cover_border_role` | Radius 0-26 (14), width 0-2 (0), role = `border_strong`. Placeholders can change the effective radius. |
| `title_font`, `title_tracking` | `role:user_20`, tracking 0-3 (0). |
| `rows_y` | Title, artist, album. Bounds are 186-204, 214-232, 234-252, with gaps of at least 16. Default `[198, 226, 246]`. |
| `play_key` | `key.glyph@1` (default), `key.disc@1`, `key.plate@1`, `key.ringed@1`, `key.pill@1`. |
| `transport` | Object. `dx` is the side-key offset from the centre, 56-72 (60). `y` is the key top, 270-288 (284). The combination must leave enough touch area inside the circle. |
| `transport_role` | `text_muted`. |
| `times` | `times.pair@1` (default) or `times.split@1`. |
| `crop_marks`, `dimension_rules` | Both default to `"none"`. Choose `marks.crop@1` or `marks.dimension@1` respectively. |

| Other layout | Parameters |
|---|---|
| `np.key-value@1` | Text readout. `progress` = `progress.bar@1`, `placeholder` = `placeholder.none@1`, `key_role` = `text_muted`, `play_role` = `accent_primary`, `transport_border_role` = `text_secondary`. |
| `np.split-art@1` | Art beside metadata. `art_field_role` = `decor_1`, `rule_width` 0-8 (5), `rule_role` = `accent_primary`, `play_role` = `accent_primary`. `placeholder` accepts `placeholder.triangle@1` (default), `placeholder.note@1` and `placeholder.image@1`. The omitted `progress` uses `progress.bar@1` with `track_role` = `surface_strong`, `border_width` = 0 and `pad` = 0. |
| `np.taped-cover@1` | Taped cover. `tape_role` = `decor_1`, `tape_opa` 50-100 (90), `title_font` = `role:header`, `title_role` = `accent_primary`. `placeholder` accepts `placeholder.paper@1` (default), `placeholder.note@1` and `placeholder.image@1`. The omitted `progress` uses `progress.bar@1` with `track_role` = `border_strong`, `border_width` = 0 and `pad` = 0. `play_fill` = `accent_primary` sets the initial play-key fill. Accent updates repaint it with the live accent. |

| Progress entry | Parameters |
|---|---|
| `progress.arc@1` | `diameter` 320-352 (332), `width` 1-12 (6), `rounded` = `true`, `track_role` = `control_track`, `fill_role` = `accent` (live accent allowed), `knob_pad` 0-6 (5). |
| `progress.dotted@1` | `diameter` 320-352 (352), `unlit_role` = `control_track`. |
| `progress.bezel-ticks@1` | `unlit_role` = `dot_grid`, `lit_role` = `accent_primary`. |
| `progress.segmented-tail@1` | `track_role` = `surface_raised`, `fill_role` = `accent_primary`, `knob_pad` 0-6 (2). |
| `progress.bar@1` | `track_role` = `surface_selected`, `fill_role` = `accent_primary`, `border_width` 0-2 (1), `border_role` = `text_secondary`, `pad` 0-3 (2). |
| `progress.capsule-perimeter@1` | No parameters. For centred Home. |

| Cover entry | Parameters |
|---|---|
| `placeholder.note@1` | `radius` 0-26 (16), `loading_role` = `text_primary`, `missing_role` = `accent_primary`. |
| `placeholder.matrix@1` | `dot_role` = `border`, `note_role` = `accent_primary`. |
| `placeholder.well@1` | `fill_role` = `surface`, `glyph_role` = `accent_primary`. |
| `placeholder.drafting@1`, `placeholder.triangle@1` | `role` = `accent_primary`. |
| `placeholder.pebble@1` | `fill_role` = `art_placeholder`, `glyph_role` = `text_primary`. |
| `placeholder.paper@1` | `paper_role` = `paper`, `glyph_role` = `accent_primary`. |
| `placeholder.image@1` | `image` is a required asset pair. |
| `placeholder.none@1` | No parameters. |

| Play key or cover mark | Parameters |
|---|---|
| `key.glyph@1` | `font` = `role:ui_32`, `role` = `accent` (live accent allowed). |
| `key.disc@1`, `key.plate@1`, `key.ringed@1` | `size` 44-56, default 52, 50 or 48 respectively. `key.ringed@1` also has `ring_role` = `decor_1`. |
| `key.pill@1` | No parameters. |
| `marks.crop@1` | `role` = `decor_1`. |
| `marks.dimension@1` | `role` = `accent_primary`. |

#### Times

| Entry | Use and parameters |
|---|---|
| `times.pair@1` | Local Now Playing. Elapsed and remaining time with a slash. No parameters. |
| `times.split@1` | Local Now Playing. Separate elapsed and remaining times. `font` = `face:dseg7-bold-20`, `role` = `accent_primary`. |
| `times.below@1` | Centred receiver. Supply all five parameters. `x` 0-360, `y` 280-340, `width` 60-240, `font` and `role`. |
| `times.segment@1` | Centred receiver. Two fixed time boxes. `font` = `face:dseg7-bold-20`, `role` = `accent_primary`. |
| `times.inline@1` | Centred receiver. Times use the line that shows Paused when playback is paused. No parameters. |

#### Receiver

Use `rx.centred@1`, `rx.key-value@1`, `rx.split-art@1` or `rx.taped@1`. Receiver progress is display-only and depends on usable timing from the sender. All four entries accept `palette` = `"own"` (default) or `"base"` for Halo colours. They also accept `hub_heading_role` as a colour or `"base:accent_primary"` (default).

Only `rx.centred@1` takes the parts below. Each defaults to `"base"`.

| Key | Other supported values |
|---|---|
| `rows` | Eight integers, each 10-340, in this order. Title, artist, album, paused, glyph, waiting heading, Disc name, hint. |
| `fonts` | Three font references in this order. Title, untitled, waiting heading. |
| `tag` | `tag.plain@1`, `tag.bracketed@1`, `tag.chip@1`. |
| `rim` | `rim.ring@1`, `rim.dots@1`, `"none"`. The base ring is 344 px wide across and has an 8 px stroke. |
| `times` | `times.below@1`, `times.segment@1`, `times.inline@1`. |
| `frame` | Object with `radius` 0-64 or `"circle"`. With a numeric radius, use `border_width` 0-2 (0). Supply `border_role` for a visible border and omit the two fill keys. With `"circle"`, keep `border_width` at 0 and supply both `fill_role` and `waiting_fill_role`. |
| `marks` | `marks.crop@1` at the top cover corners, or `"none"`. |
| `waiting` | `waiting.glyph@1`, `waiting.dashed-slot@1`, `waiting.image@1`. |
| `transport` | Three integers in this order. Play top 250-282, play height 44-64, side offset 56-80. Side keys stay 44 px. A pill is 64 px wide. |
| `play_key` | `key.disc@1`, `key.plate@1`, `key.ringed@1`, `key.pill@1`. Receiver sizing comes from `transport`. |
| `side_role` | Colour for the side transport glyphs. |
| `text_styles` | Five objects in this order. Tag, title, artist, album, status. Each needs `font` and `role` and can set `tracking` 0-3 (0). A selected tag supplies its own style. The title uses its state-specific face from `fonts` or the base face. |
| `waiting_heading_case` | `"upper"`. |
| `hint_width` | 200-300. |

| Receiver part | Parameters |
|---|---|
| `tag.plain@1`, `tag.bracketed@1` | Supply `font`, `role`, `y` 0-60 and `width` 60-240. `tracking` is 0-3 (0). Plain also takes `paused_case` = `"keep"` (default) or `"upper"`. |
| `tag.chip@1` | Supply `font`, `role` and `y` 0-60. `tracking` is 0-3 (0). `width` is 60-240 or `"content"` (default). |
| `rim.ring@1` | `diameter` 320-352 (344), `width` 1-12 (8), `rounded` = `true`, `track_role` = `control_track`, `fill_role` = `accent_primary`. |
| `rim.dots@1` | `role` = `control_track`. |
| `waiting.glyph@1`, `waiting.dashed-slot@1` | No parameters. |
| `waiting.image@1` | `image` is a required asset pair. |

#### Quick Settings

Use `qs.grid@1` for up to three tiles per row or `qs.checklist@1` for one tile per row. The user chooses the tiles and their order. Both layouts accept `brightness` = `bright.standard@1` (default) or `bright.thin@1`. Neither brightness entry needs parameters.

| `tile` entry | Parameters |
|---|---|
| `qs-tile.fill@1` | Grid default. `off_role` = `control_off`. |
| `qs-tile.ring@1` | `ring_role` = `accent_primary`. |
| `qs-tile.faceplate@1` | `caption_tracking` 0-3 (1). |
| `qs-tile.double-circle@1` | `lit_role` = `decor_1`, `line_role` = `accent_primary`. |
| `qs-tile.blob@1`, `qs-tile.scrap@1` | No parameters. |
| `qs-tile.shape@1` | `frame_width` 1-4 (3). |
| `qs-tile.checkbox@1` | The only checklist tile. No parameters. |

#### Saver

Use `saver.standard@1`. The theme styles the built-in Cover, Analog, Minimal, Digital and Vinyl savers. The user chooses the style. The Custom saver has its own layout.

| Key | Values |
|---|---|
| `clock` | `clock.text@1` (default), `clock.matrix@1` or `clock.stepped-pill@1`. |
| `stack_dy` | 0-40 (0). Moves the Digital stack down. |
| `date_role`, `date_tracking` | `text_secondary`, tracking 0-6 (0). |
| `date_mark` | `"none"` (default) or `mark.highlighter@1`, with `fill_role` = `decor_1` and `ink_role` = `decor_2`. |
| `analog` | Object with `centre_y` 120-180 (138), `hands` with three values each 40-90 (default `[70, 80, 83]` for hour, minute and second), and `tick_radius` 90-110 (105). |
| `song_fonts` | Track and artist fonts. Default `["role:ui_18", "role:ui_16"]`. |
| `song` | One of the entries below. Defaults to `song.pair@1`. |

For `song.pair@1`, the five-item arrays follow this style order. Cover, Analog, Minimal, Digital, Vinyl. A hidden or missing anchor adds no offset.

| `song.pair@1` parameter | Values |
|---|---|
| `base` | Five values each 240-290. Default `[254, 278, 254, 254, 254]`. |
| `anchor` | Five values from `"none"`, `"date"` and `"weather"`. Default `["weather", "date", "none", "weather", "none"]`. |
| `anchor_gap` | Five values each 0-24. Default `[12, 8, 0, 12, 0]`. |
| `width` | Five values each 180-240. Default `[230, 200, 230, 230, 230]`. |
| `artist_gap`, `fit` | `artist_gap` 18-30 (24). `fit` is `"analog_only"` (default) or `"always"`. |
| `track_font`, `artist_font` | Default to the corresponding `song_fonts` entries. |
| `track_role`, `artist_role` | `text_primary` and `text_muted`. |

| Other song entry | Parameters |
|---|---|
| `song.well@1` | `well_role` = `surface`, `edge_role` = `border_strong`, `track_role` = `accent_primary`. |
| `song.scale@1` | `role` = `accent_primary`. Uses `ui_14` and `ui_12`. |
| `song.pebble@1` | `fill_role` = `accent_primary`, `ink_role` = `on_accent`. |
| `song.panel@1` | `panel_role` = `decor_2`, `cap_role` = `decor_1`, `dot_role` = `accent_primary`, `ink_role` = `dot_grid`. Uses `user_16` and `user_14`. |
| `song.tape@1` | `tape_role` = `decor_1`, `ink_role` = `decor_2`. |

#### Empty states

These entries style empty messages in Library, Search, Lyrics and Up Next. Set `scan` to place the Scan Library button. `"flow"` uses the list's placement. `fixed@1` uses `y` 180-240 (216) for the button's vertical centre. `stacked@1` centres the message and button together with a 20 px gap. In `stacked@1`, omit `button` for normal styling or choose `button.scrap@1`.

| Entry | Parameters |
|---|---|
| `empty.centred@1` | `font` = `role:ui_14`, `role` = `text_muted`, `measure_from` = `"current"` (default) or `"zero"`. |
| `empty.prompt@1` | `font` = `role:ui_16`, `prompt_role` = `accent_primary`. |
| `empty.dashed-frame@1` | `role` = `accent_primary`. |
| `empty.pebble@1` | `fill_role` = `surface_raised`. |
| `empty.block@1` | Set `scan` explicitly to `"flow"` or `stacked@1`. `fill_role` = `decor_2`, `ink_role` = `dot_grid`, `library_y` 180-220 (205). |
| `empty.paper@1` | `paper_role` = `paper`, `edge_role` = `accent_primary`. |

For the other empty entries, omitting `scan` uses `fixed@1` at 216.

## Fix a theme the picker rejects

Tap the dimmed entry and read the error. Fix the reported field, copy the updated file to the card, and reopen the Theme list. When the picker can open the details, use Preview again.

| Code | What to check |
|---|---|
| `E-FILE` | Check that the file is readable and within 2 MiB. |
| `E-TEXT` | Save as UTF-8 without a byte-order mark or NUL bytes. Use printable ASCII in keys and strings. |
| `E-JSON` | Check quotes, braces, brackets and commas around the reported byte. Use an object at the top. |
| `E-LIMIT` | Check string length, structural size, token count, nesting and the size of the resolved theme. |
| `E-FORMAT` | Use `"diskos.theme"` and integer `1` for `format` and `format_version`. |
| `E-NEWER` | The file declares a later format or catalogue. For 1.3.0, use the fields and entries in this guide and declare version `1` for each. |
| `E-ID` | Check the ID rules. If this is the saved filename, restore its original ID or give the new theme its own filename. |
| `E-KEY-UNKNOWN`, `E-KEY-DUP`, `E-KEY-MISSING` | Check spelling, remove duplicate keys, or supply the required field. |
| `E-TYPE` | Check the JSON type. Palette values must be six-digit hex strings. |
| `E-RANGE` | Check the bounds for the field, including array lengths and spacing between rows. |
| `E-ENUM` | Use a listed value or entry, with its version suffix. |
| `E-REF` | Check the role, font, icon or asset reference. |
| `E-FONT` | Use a text face for words. Keep clock faces for slots that support them. |
| `E-COMPAT` | Check that the part belongs to the selected layout. If the location is `$`, check the layout's required parameters and combinations in the tables. |
| `E-ASSET` | Check the asset ID, count, sizes, PNG export and base64. |
| `E-GEOMETRY` | The centred Now Playing side keys are too close to the rim. Move `transport.dx` and `transport.y` toward their defaults. |
| `E-RESOURCE` | The theme ran out of memory while loading or decoding. Remove unused images or use smaller images. |

Use Preview to inspect contrast in Dark and Light. Look at text over images as well as text on flat colours. After applying, check any screens you changed that Preview does not show, such as Quick Settings, the saver or the receiver.

