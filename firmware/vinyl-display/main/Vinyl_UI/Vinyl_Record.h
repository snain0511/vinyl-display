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
 * Sized to fit in INTERNAL SRAM, which matters more than raw resolution. With
 * the source in PSRAM the rotation shares that bus with the art bake at every
 * track change, and single frames stretched to ~160 ms against a 20 ms budget
 * — task priority cannot fix bus contention, only moving off the bus can.
 *
 * The internal budget is hard: ~225 KB free at record init, of which WiFi's
 * esp_wifi_init needs ~110 KB (it aborts outright below that, measured twice)
 * and the band buffer takes 15 KB. That leaves ~74 KB, which is 192 px square
 * at RGB565.
 *
 * Measured alternatives, all with the source in PSRAM:
 *   256 px (131 KB)  ~22-47 FPS, wild swings on every bake
 *   360 px (259 KB)  ~19-26 FPS
 *   480 px (450 KB)  ~14.6 FPS steady, sharpest
 *
 * 192 px is softer than 256 at rest, but it is the only size that renders at a
 * steady rate, and a spinning disc hides softness far better than it hides
 * stutter. The treated art is box-filtered down to this size in Vinyl_UI.c. */
#define VINYL_RECORD_SRC_D  192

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

/* Rows [0, y) that the record must leave alone, counted from the bottom of the
 * panel. While the metadata overlay is up, LVGL owns that strip: without this
 * the record blits over the text every frame and LVGL repaints it right after,
 * so the two fight for the same pixels through the panel mutex — which showed
 * as the text tearing and the whole UI lagging while the overlay was visible.
 * Zero re-enables the full disc. */
void Vinyl_Record_SetBottomReserve(int rows);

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
