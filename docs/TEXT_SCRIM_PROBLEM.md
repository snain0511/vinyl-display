# SOLVED (2026-08-15): the metadata text + scrim on a two-renderer panel

> **THIS IS HISTORY. The problem described here is fixed.**
>
> The answer was **candidate (a) in §7**: the record composites the text itself,
> so there is exactly one writer for every pixel on the panel. LVGL no longer
> draws anything — it rasterises glyphs into an alpha mask once per track and
> the compositor blends it. See `handoff.md` §10.1.
>
> Two things in this document are now known to be WRONG:
>
> - The **"purple halo"** in §4 and §5.8 was not a chroma-key leak. It was
>   **LVGL's own FPS overlay** — `CONFIG_LV_USE_PERF_MONITOR` was set in
>   `sdkconfig.defaults`, aligned bottom-right, painting at (409,438)-(479,479)
>   about three times a second, directly on the disc rim. The chroma key was
>   retired entirely along with the last LVGL widget.
> - §7's third option, **double-buffering**, would not have helped. It fixes
>   tearing, not write ordering between two producers.
>
> Keep reading only for *why* the architecture is what it is. The measured
> constraints in §6 are still accurate and still worth respecting.

This document states the goal, the hardware and software constraints, everything
that was tried and why each failed, and the question that was eventually
answered. It is written so someone with no prior context (human or another
model) can reason about it.

---

## 1. The hardware

| | |
|---|---|
| Board | Waveshare ESP32-S3-Touch-LCD-2.8C |
| MCU | ESP32-S3R8, dual core, 240 MHz |
| Panel | 2.8" **round**, 480×480, ST7701S, **RGB parallel** (not SPI) |
| Colour | **RGB565, 16 bpp** |
| PSRAM | 8 MB octal @ 80 MHz |
| Internal SRAM | ~223 KB free at UI init — **this is the scarce resource** |
| Framebuffer | **ONE** framebuffer in PSRAM (`EXAMPLE_LCD_NUM_FB == 1`) |
| Graphics | LVGL **8.2** + LovyanGFX (M5GFX distribution) |

Two facts that drive everything below:

- **There is a single framebuffer, and it is write-only from software's point
  of view.** Nothing reads back what is currently on the panel.
- `esp_lcd_panel_draw_bitmap(x0,y0,x1,y1,buf)` is the only way to put pixels
  on screen. It is a blocking memcpy into the framebuffer.

---

## 2. What we want (the approved design)

There is a signed-off HTML mockup (a "digital twin") that is the spec. The
relevant parts, verbatim from its source:

```css
/* The dark gradient behind the text */
.meta .scrim {
  position: absolute; left: 0; right: 0; bottom: 0; height: 190px;
  background: linear-gradient(to top,
    rgba(0,0,0,1) 0%, rgba(0,0,0,.78) 18%, rgba(0,0,0,.44) 45%,
    rgba(0,0,0,.16) 72%, rgba(0,0,0,0) 100%);
}

/* The whole metadata block: scrim + both labels, animated AS ONE */
.meta {
  position: absolute; inset: 0; border-radius: 50%;
  opacity: 0; transform: translateY(18px);
  transition: opacity .38s cubic-bezier(0,0,.2,1),
              transform .38s cubic-bezier(0,0,.2,1);
}
.meta.show { opacity: 1; transform: translateY(0); }

.t-title  { top: 372px; width: 330px; color: #f0ece4; font-size: 21px; }
.t-artist { top: 404px; width: 330px; color: #b8b2a8; font-size: 15px; }
```

**Behaviour:** on tap or track change, the scrim *and* the text fade in
together (opacity 0→1) while rising 18 px, over 380 ms. They hold for 4 s.
Then they fade and sink back out over 450 ms. The album art keeps rotating
underneath the whole time.

The disc also has a **radial vignette**, separate from the scrim:

```js
// d = distance from centre, 0..240
let v = 46;                        // centre is dimmed to 82% brightness
if (d > 150) {
  const t = Math.min(1, (d - 150) / 90);
  const s = t*t*(3 - 2*t);         // smoothstep
  v = 46 + s * (235 - 46);         // rim ends at 8% brightness
}
const f = 1 - v/255;               // multiply RGB by f
```

The vignette part is **believed correct now** — verified numerically on
hardware (keep % at r=0/150/195/240 reads 81/81/44/7 vs the mockup's
82/82/~47/8). The problem is the **scrim + text**.

---

## 3. The architecture that creates the problem

Rotation had to move off LVGL. LVGL 8.2's `lv_img_set_angle` on a 480×480
bitmap was PSRAM-bandwidth bound and visibly jagged; a pre-rendered frame
cache was smooth but quantised to 5° steps and could not do the 1° rotation
that was asked for. So:

```
core 1                                    core 0
┌──────────────────────────┐              ┌────────────────────────────┐
│ Vinyl_Record_Draw()      │              │ lv_timer_handler()         │
│  - LovyanGFX rotate      │              │  - draws ring + 2 labels   │
│  - vignette (baked)      │              │  - flush_cb                │
│  - scrim (per frame)     │              │                            │
│  - draw_bitmap ~34 Hz    │              │  - draw_bitmap on change   │
└───────────┬──────────────┘              └────────────┬───────────────┘
            │                                          │
            └──────────► ONE framebuffer ◄─────────────┘
                    (serialised by a mutex)
```

- The **record** owns the disc. It repaints and pushes **all 480 rows at
  ~34 FPS**, whether anything changed or not.
- **LVGL** owns the progress ring and the two text labels. It repaints
  **only on invalidation** — measured flush areas are 7×7 and ~70×42.

**The conflict:** the text lives in rows the record also paints. The record
erases the glyphs ~34 times a second; LVGL only redraws them when something
invalidates them. Net effect: the text is drawn and destroyed repeatedly.

---

## 4. What the user actually sees (from photographs)

Photos of the panel, in sequence, showed successively:

1. **Black boxes sweeping down the panel** from top toward the text during the
   reveal animation.
2. A **hard black horizontal bar** across the disc, with a **rectangular slab
   of album art below it at a different rotation angle** than the art above.
3. The scrim rendering as a **solid black box** rather than a gradient.
4. A **bright band** at the bottom of the disc where the scrim should darken.
5. A **purple/magenta halo** around the disc circumference.
6. A **green wash**.
7. Text that is **glitched / half-present / flickering**.

Most recent report: *"purple light from around the circumference and the text
is even glitched"* — i.e. items 5 and 7 are the current state.

---

## 5. Everything tried, and why each failed

### 5.1 Bottom-row "reserve" — record stops short, LVGL owns the strip
Record skipped the bottom 134 rows while the overlay was up; LVGL drew the
scrim there as a `TRUE_COLOR_ALPHA` canvas.

**Failed:** produced symptom 2. The alpha canvas needs artwork *in LVGL's own
draw buffer* to blend against, but the record draws straight to the panel and
LVGL knows nothing about it — so the alpha composited over an empty buffer.
Result was a solid black box (symptom 3).

### 5.2 Reserve + `Vinyl_Record_GetStrip()` — feed the art back to LVGL
Added an API so the record renders the bottom rows into a buffer, LVGL paints
that into a canvas *under* the scrim, refreshed on a 33 ms timer.

**Failed:** the two renderers sample the rotation angle at different moments,
so the strip's artwork never matched the disc around it. Photos showed the
hard seam and misaligned slab (symptom 2). **This is structural — two
renderers cannot agree on an angle.**

### 5.3 `lv_style bg_grad` instead of an alpha canvas
**Failed at compile/design time:** LVGL 8.2's `bg_grad` interpolates *colour*,
not opacity. Black→black is a no-op, and there is no `bg_grad_opa` property.
Verified against `lv_style_gen.h`.

### 5.4 `LV_COLOR_SCREEN_TRANSP`
**Failed:** `lv_color.h` has `#error "LV_COLOR_SCREEN_TRANSP requires
LV_COLOR_DEPTH == 32"`. This build is 16 bpp. Not available.

### 5.5 A stack of ~29 thin opaque bands at stepped opacity
Hand-built gradient out of solid `lv_obj`s, 4 px each, increasing `bg_opa`.

**Abandoned before flashing** in favour of 5.6 when the user pointed out the
record was the natural place to do this.

### 5.6 Record draws the scrim (current architecture)
Deleted the reserve, the strip API, both canvases, and the repaint timer. The
record now applies the scrim as a per-pixel multiply in the same band loop
that applies the vignette, using a `scrim_keep[190]` LUT and 8×8 Bayer
dithering at the single RGB565 quantisation.

**This is believed correct** and the curve was verified numerically:
`scrim keep % at 0/18/45/72/100%` reads `0 21 55 83 100` against the mockup's
`0 22 56 84 100`.

**But it did not fix the visible problem**, because of 5.7 and 5.8.

### 5.7 Animating `opa`/`translate_y` on the 480×480 `meta_layer`
**Failed:** setting opacity or transform on a *parent* that size makes LVGL
8.2 composite the whole object through an intermediate buffer each animation
step, invalidating a full-screen-wide band. Combined with 5.8 below, this
produced symptom 1 (black boxes sweeping down). Fixed by animating the two
label children individually instead of the parent.

### 5.8 The screen background — root cause of most black-box symptoms
`lv_scr_act()` had `bg_opa = LV_OPA_COVER`, colour black. The flush callback
pushed **every rectangle LVGL handed back in full**, including all the pixels
LVGL had not painted. So any LVGL redraw over the disc stamped opaque black
across the record's artwork before drawing the widget on top.

**Fix attempted:** a **chroma key**. Fill the screen with a sentinel colour,
and have `flush_cb` skip runs of that colour so only real widget pixels reach
the panel.

**This introduced two new bugs:**

- **Green wash (symptom 6):** the key was set with
  `lv_color_hex(0xF81F)`. `lv_color_hex` takes **RGB888**, but `0xF81F` is the
  **RGB565** bit pattern. LVGL read it as RGB888 `0x00F81F` = dark green,
  which then never matched the key in the flush, so those pixels were pushed
  as green. Fixed by using `lv_color_hex(0xFF00FF)` (verified: RGB888
  `FF00FF` → RGB565 `0xF81F` exactly).

- **Purple halo (symptom 5, CURRENT):** the record only pushes rows *inside*
  the inscribed circle. The corner pixels between the circle and the square
  panel edge are painted **once** at init — but `Vinyl_Record_Init()` runs
  **before** `LVGL_Init()`, so LVGL's first full-screen paint fills them with
  the magenta key afterwards, the flush skips them, and they stay magenta
  forever.

**Last uncommitted change (UNVERIFIED — not seen on hardware):** switch the
key from magenta to **black (`0x0000`)**, on the reasoning that a key which
leaks is harmless if the leaked colour is also the correct colour. Cost: LVGL
can then never paint true black over the disc.

### 5.9 Text rows excluded from the record's push (UNVERIFIED)
Also uncommitted: `Vinyl_Record_SetTextRows(352, 422)` makes the record
composite those rows into its band but **not push them**, so LVGL's glyphs
survive. Released on hide.

**Not yet verified on hardware.** This is the intended fix for symptom 7.

---

## 6. Non-obvious constraints discovered by measurement

Anyone proposing a fix should know these — each was established on hardware:

| Constraint | Evidence |
|---|---|
| `pushRotateZoomWithAA` is unusable | 162–189 ms/frame (5.4 FPS). Re-tested with a small internal-SRAM source; the argb8888 blend is structural, not a memory effect. |
| Task priority cannot fix bus contention | Raising the render task 2→5 changed nothing while the source was in PSRAM. Only moving the buffer off that bus did. |
| Internal SRAM is the binding constraint | `esp_wifi_init` needs ~110 KB internal and **aborts on boot** below that (seen twice, at 49 KB and 53 KB). This caps the art source at 240 px. |
| Per-span `draw_bitmap` is cheap | 42 spans in 341 µs. Span-splitting in the flush is *not* a performance problem. |
| LVGL only redraws 7×7 / 70×42 | Measured. It never redraws the disc, so it cannot "repair" what the record overwrites. |
| Watch the worst frame, not the average | Every perf bug here showed as flat averages with 120–160 ms outliers. |

Current performance: **~34 FPS**, worst frame ~78 ms, source 240 px in PSRAM.

---

## 7. The actual open question

> **How do you composite LVGL-rendered text over a region that a second,
> free-running renderer repaints at 34 FPS, into a single write-only
> framebuffer, on a 16 bpp build where LVGL cannot do alpha-to-transparent?**

The two clean answers, neither yet implemented:

**(a) The record composites the text too.** One writer, zero conflict, text can
never flicker. Requires getting glyph bitmaps to the record — either a small
embedded font, or having LVGL render the text once into an off-screen buffer
the record then blends per frame. More work, but structurally correct.

**(b) Pause the spin while the overlay is visible.** The record stops pushing
for those 4 seconds and LVGL owns the panel outright. A few lines, cannot
fail. Cost: the disc holds still — which for a 4-second name reveal may read
as intentional.

A third possibility not yet explored: **double-buffer the panel**
(`CONFIG_EXAMPLE_DOUBLE_FB`), so LVGL and the record compose into a back
buffer that is swapped atomically. The Kconfig currently makes double-FB and
the bounce buffer mutually exclusive (`depends on !EXAMPLE_DOUBLE_FB`), and
the bounce buffer is required to stop RGB-panel tearing — so this needs a
Kconfig change and is not obviously viable. **Worth someone checking.**

---

## 8. Files that matter

| File | Role |
|---|---|
| `main/Vinyl_UI/Vinyl_Record.cpp` | LovyanGFX renderer: rotate, vignette, scrim, push. `Vinyl_Record_Draw()` is the hot loop. |
| `main/Vinyl_UI/Vinyl_Record.h` | `VINYL_SCRIM_H`, vignette constants, the record's public API. |
| `main/Vinyl_UI/Vinyl_UI.c` | LVGL side: `build_meta()`, `meta_set_shown()`, the fade animations. |
| `main/LVGL_Driver/LVGL_Driver.c` | `example_lvgl_flush_cb` — the chroma-key skip logic. |
| `main/LCD_Driver/Vinyl_Panel.c/.h` | The framebuffer mutex and `VINYL_CHROMA_KEY`. |

`Vinyl_Record_DumpFrame()` prints an ASCII luminance map of the composed disc
plus both curves to the console. It is uncalled; wire it to a timer when
something looks wrong. **It is the only reliable way to see what is actually
being rendered** — several wrong diagnoses came from reasoning about the
pipeline instead of measuring it.

Restore point before the LovyanGFX rework: `git checkout lvgl-final`.

---

## 9. Honest summary of where this went wrong

The scrim curve, the vignette curve, and the fade timing are all now verified
correct against the mockup. **The rendering architecture is the problem, and
it has been the problem the whole time.** Roughly eight fixes were applied to
symptoms — invalidation regions, layer sizes, reserve heights, blend maths,
chroma keys — when the real issue is that two renderers share one write-only
framebuffer with no arbitration over the rows where they overlap.

Several of those attempts also made things worse:
- The residual-division "fix" for double-darkening was inverted and made the
  scrim *brighten* the disc.
- The magenta chroma key traded a black-box artifact for a purple halo.
- The test pattern's own hard white band (since removed) sat exactly where the
  scrim falls and made a working scrim look broken for several rounds.

Anyone picking this up: **start from section 7, not from the symptom.**
