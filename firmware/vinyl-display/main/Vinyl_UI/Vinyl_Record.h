#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* LovyanGFX record renderer — live anti-aliased rotation at arbitrary angle.
 *
 * Replaces LVGL rotation (PSRAM-bound, jagged) and the pre-rendered frame cache
 * (smooth but quantised to whatever fits in memory). Rotation here is
 * continuous: the angle is a float, so 1-degree steps or finer cost the same as
 * 10-degree ones — no per-step storage at all. */

#define VINYL_DISPLAY_D     480     /* panel */
#define VINYL_RECORD_D      480     /* disc drawn full-bleed */

/* Art source diameter. Rotation upscales this to the 480 px disc.
 *
 * This is a hard trade between sharpness and frame rate, and the deciding
 * constraint is internal SRAM. ~223 KB is free when the record initialises, of
 * which esp_wifi_init needs ~110 KB (it aborts outright below that, measured
 * twice) and the band buffer takes 15 KB. Only a source under ~95 KB can be
 * internal, and being internal is worth a lot: in PSRAM the rotation shares
 * that bus with the art bake at every track change.
 *
 * Measured on hardware:
 *   192 px ( 74 KB, internal)  45-50 FPS steady, but visibly soft — 2.5x upscale
 *   240 px (115 KB, PSRAM)     ~34 FPS, clearly sharper
 *   360 px (259 KB, PSRAM)     ~19-26 FPS
 *   480 px (450 KB, PSRAM)     ~14.6 FPS, sharpest
 *
 * 240 chosen: 192 was picked when smoothness was the open complaint, and it
 * fixed that, but it upscales 2.5x and reads as blurry on real album art. At
 * 34 FPS the spin is still well clear of where stutter becomes visible, and
 * the 2x upscale is a noticeable step up in detail. If the rotation ever needs
 * to be faster again, dropping back to 192 is a one-line change — but it will
 * look softer, and that is the whole trade.
 *
 * pushRotateZoomWithAA was re-tested here as a way to have both: it would
 * interpolate the upscale instead of replicating pixels. It costs 162 ms per
 * frame (5.4 FPS) even with a small internal source — the argb8888 blend is
 * structural, not a memory effect. Not viable.
 *
 * The treated art is box-filtered down to this size in Vinyl_UI.c. */
#define VINYL_RECORD_SRC_D  240

/* Track-change dissolve, ms. The old cover mixes into the new one over this
 * long, one step per rendered frame. Long enough to read as a transition,
 * short enough that the new track's art is fully there before the metadata
 * overlay has finished its 4 s dwell. */
#define VINYL_ART_XFADE_MS  420

/* Rows per render band. The disc is composited and pushed a band at a time so
 * the destination lives in internal SRAM instead of PSRAM — see the comment on
 * band_sprite in Vinyl_Record.cpp for the measurements behind this.
 *
 * 16 rows = 480 x 16 x 2 B = 15 KB. Internal RAM is the scarce resource here:
 * the 115 KB source sprite and LVGL's two 28 KB draw buffers are already in
 * it, and at 40 rows the band allocation failed outright. The source matters
 * far more than the band — moving it internal saved ~16 ms/frame against the
 * band's ~1 ms — so the band is the one that gives way.
 *
 * Smaller bands mean more esp_lcd calls, but each is a linear DMA of a few
 * thousand pixels and the per-call overhead is not measurable at this size. */
#define VINYL_BAND_H        16

/* Spindle hole, composited into the record sprite rather than drawn by LVGL.
 * The sprite is opaque across the whole disc, so an LVGL spindle underneath
 * would be overwritten on every frame. Matches the old VINYL_SPINDLE_D. */
#define VINYL_SPINDLE_HOLE_D 34

/* Allocate the sprites. Call after LCD_Init(). False if PSRAM cannot supply
 * them, in which case the caller should keep the LVGL path. */
bool Vinyl_Record_Init(void);

/* Replace the artwork. Expects VINYL_RECORD_SRC_D squared RGB565 pixels,
 * already carrying the vignette treatment. Copied immediately. */
void Vinyl_Record_SetArt(const uint16_t *rgb565);

/* Height of the text scrim, in panel rows from the bottom edge. LVGL draws the
 * scrim itself (a TRUE_COLOR_ALPHA canvas, exactly as in the approved design);
 * this constant only tells the record how many rows to stay off. */
#define VINYL_SCRIM_H     116

/* Rows at the bottom of the panel the record must leave to LVGL, counted from
 * the bottom edge. Zero re-enables the full disc.
 *
 * The scrim is a per-pixel-alpha canvas, so it can only composite against
 * whatever LVGL has in its own draw buffer. While the overlay is up the record
 * must therefore stop short of those rows AND LVGL must be drawing the disc
 * there — see Vinyl_Record_GetStrip, which hands the rotated pixels back for
 * exactly that. Without both halves the alpha blends against an empty buffer
 * and the strip paints as a solid black box. */
void Vinyl_Record_SetBottomReserve(int rows);

/* Copy `rows` rows of the current rotated disc, ending at the panel's bottom
 * edge, into `dst` (VINYL_RECORD_D pixels per row, RGB565).
 *
 * This is what lets LVGL's scrim blend against real artwork: the record renders
 * the strip on request, LVGL paints it into its canvas, and the alpha gradient
 * then has something underneath it. Returns false if the record is not ready. */
bool Vinyl_Record_GetStrip(uint16_t *dst, int rows);

/* Composite the record at `angle_deg` and push it to the panel. Call from the
 * render loop; cost is independent of the angle value. */
void Vinyl_Record_Draw(float angle_deg);

float Vinyl_Record_GetAngle(void);
bool  Vinyl_Record_Ready(void);

/* True once real artwork has been handed over. Until then the record is a
 * plain black disc and the UI keeps its own placeholder visible. */
bool  Vinyl_Record_HasArt(void);

#ifdef __cplusplus
}
#endif
