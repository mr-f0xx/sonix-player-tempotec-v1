# Now-playing layout previews

Mock-ups for review. **The LCD layout is now in the player** — `PLAYER_LAYOUT_LCD`,
pill "LCD" in Music → Display options on the V1 — built from this grid; the
delta between the mock and the firmware is recorded at the foot. The other
images remain the design record.

The concept sheet — 960 x 510 landscape, mono/LCD: status bar, sleeve with three
names beside it, 7-segment clocks, dot bar, rule, `NEXT` foot — re-composed for
the V1's own panel, **240 x 320 portrait**.

## Decisions

- **Face** — LCD / mono, shipped as one bundled font (FreeType already loads
  `default.otf` and the script faces the same way). The deck numerals are drawn
  as segments, not type.
- **Transport** — none on the page: the physical keys are the transport, as in
  Album Art Max.
- **Palette** — the active theme's. Ground `screen_bg`, type `text_primary`,
  unlit segments a 17% mix of the ink into the ground, played dots `accent`,
  hairlines a 45% mix.
- **The type does not give way to the sleeve.** The sleeve is 88 px and the title
  19 px; the three names are evenly pitched across the sleeve's full height, so
  the block and the picture read as one row rather than as a big picture with
  small type beside it.
- **The clocks are not squeezed.** Cell width 0.50 h (narrower than the concept's
  0.57), stroke 0.10 h, cell gap 0.08 h, and the minus drawn at 0.6 of a cell:
  that fits a **50 px** segment row in the 224 px between the margins, up from 38.

## The grid

- `x = 8` — sleeve, elapsed clock, dot bar, rule, `NEXT`
- `x = 106` — the three names (one 10 px gutter off the sleeve)
- `x = 232` — `-remaining` clock, dot bar, rule, bitrate
- `y = 24` — the status bar's hairline; every band below it is separated by
  **24 px**, with the same 23 px left over at the foot
- The dot bar's 25 dots are spread on a fractional pitch and snapped, so the
  first starts on 8 and the last ends on 232 rather than running short
- `NEXT` sits in a fixed 46 px column, so every next-track name starts on the
  same x however long it is

| File | What it is |
| --- | --- |
| `now-playing-portrait-lcd.png` | The page, 3x, LCD face |
| `now-playing-portrait-grid.png` | The same with the margins, the column and every band edge drawn on |
| `now-playing-portrait-themes.png` | Light, Dark, Tokyo Night, Amber, OLED |
| `now-playing-portrait-compare.png` | The concept beside both faces |
| `now-playing-portrait-lcd-1x.png` | 240 x 320, one pixel per pixel |
| `now-playing-portrait-misans.png` | The firmware's own face, for reference |
| `now-playing-portrait-misans-1x.png` | The same at one pixel per pixel |

The 3x files are nearest-neighbour zooms of the 1x render, so they show the
pixel grid the panel really has.

## Bands (240 x 320, pixels)

```
  0..23    status bar (the shell's, 24 px) and its hairline
 48..135   sleeve 88 x 88 at x=8; hairline inset inside its own box
 52..119   cap tops of the title / artist / album at x=106, pitched 34 px
160..209   the two 7-segment clocks, 50 px tall, flush to 8 and 232
234..240   the dot bar, 7 px dots, 25 of them, flush between the margins
265        the dotted rule
290..296   NEXT + the next track (x=54) and 99 kbps vbr (right edge on 232)
```

Every band gap is 24 px (the foot's is 23). Everything on the page is data the
player already has: the queue position and volume in the topbar, both clocks, the
progress, `player_queue_position()`, the next track, and the existing
`"%d kbps %s"` format line. The third name is the album, falling back to the
format when the file has no album tag.

## Still open

- **Pill name** — `PLAYER_LAYOUT_LCD`? The pill and its note need keys in all 13
  language files, as Album Art Max did with `musicsettings_layout_aam`.
- **Long names** — the title column is 126 px, so a 19 px mono title holds eleven
  characters; longer ones scroll as everywhere else. The next-track name has
  178 px before the bitrate.

## Mock → firmware

Both questions above resolved at build time, plus the rest of the delta:

- **The pill is `LCD`** (`musicsettings_layout_lcd`, all 13 language files),
  offered only on the V1 like AAM's.
- **Long names scroll** — `scrolltext`, as everywhere else on the page. A track
  with no album leaves the third line out rather than repeating the format
  line, which now stands at the foot.
- **The bar is the shell's**, not the mock's private row: it is already the
  mock's own 24 px band and already shows the clock, the volume, the battery
  and the play/pause mark — the one thing a page without transport needs. Its
  ground is the theme's `screen_bg`, so it reads as part of the page. The
  mock's queue `1 / 3` and speaker `-12` go; the page stacks below the bar,
  bands unchanged.
- **Type** is the firmware's: `font_ui_20 / 16 / 14` (nearest real sizes to the
  mock's 19/16/10 — no 12 or 10 exists), drawn in whatever face is active, the
  names standing on cap tops measured from the face in force so a change of
  face or text size re-places them.
- **The bands re-stack from the real foot cap**, so the rows drift a few
  pixels from this table; the equal-air rhythm is the same, and the clock row
  still solves to 50 px on the 240 × 296 page.
- **The deck is drawn, not built out of rectangles** — one `lv_obj` per clock,
  the dot bar and the rule, each painting its own `LV_EVENT_DRAW_MAIN` pass
  (the tape-deck screensaver's idiom) — and the dot bar is the seek bar: the
  real slider stands over it, transparent, so scrubbing works and the A-B
  markers ride it.
- A double tap on the sleeve toggles **play/pause** (AAM's page keeps its
  prev/next thirds). The dot bar's touch target is the band plus a thumb's
  room on each side, so scrubbing does not need to land on 7 px.
- **Colours are a choice**: Music → Display options gains an "LCD colours"
  row while LCD is the chosen arrangement — Theme (default), **Paper** (the
  concept's grey `#cbcbcb` / near-black, this page as drawn above) and
  **Dark** (`#141414` / `#ebebeb`, the same contrast inverted). The status
  bar takes the palette's ground and ink with it. Quality badges stay off on
  this page.
