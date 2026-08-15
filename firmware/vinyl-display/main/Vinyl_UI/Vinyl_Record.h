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
 * The treated art is box-filtered down to this size in Vinyl_UI.c.
 *
 * 224, in INTERNAL SRAM, and the ceiling here is WiFi rather than the heap.
 *
 * 221,471 B free at init, minus the 15,360 B band, minus the 96 KB reserve,
 * leaves 107,807 B. 224 px needs 100,352 and fits; 232 px needs 107,648 and
 * would fit by 159 bytes, which is not a margin.
 *
 * 240 px was tried and is the instructive failure: it allocated fine, booted
 * fine, and then WiFi could not stay associated, dropping into a permanent
 * "auth -> init / reconnecting" loop. esp_wifi allocates from internal RAM at
 * runtime as traffic arrives, so a source that merely fits at boot can still
 * starve the radio minutes later. Do not raise this on the strength of a clean
 * boot alone - watch for reconnects.
 *
 * When it does not fit, the fallback to PSRAM is silent and shows up only as a
 * frame time; Vinyl_Record_Init logs the arithmetic explicitly when that
 * happens.
 *
 * It used to fall back to PSRAM because the reserve check demanded 120 KB be
 * left over, and 221 KB free minus the 115 KB source minus the 15 KB band
 * leaves exactly 120: it missed by a byte, silently, every boot. The reserve is
 * 112 KB now (WiFi's own init measured ~100 KB, and the observed failures were
 * at 53 KB and 19 KB), and the text masks were moved to PSRAM so they stop
 * competing for the same space.
 *
 * That matters because more source pixels is the only lever left on rotation
 * aliasing. A bilinear sampler was written and measured to fix it directly and
 * was abandoned — see the comment at the pushRotateZoom call site — so the
 * remaining fix is to give nearest-neighbour more to work with. */
#define VINYL_RECORD_SRC_D  224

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

/* Text scrim: a dark ramp over the bottom of the disc, drawn BY THE RECORD.
 *
 * This has to live here, not in LVGL. Splitting the disc between two renderers
 * — record above a reserved strip, LVGL below — put a hard horizontal seam
 * across the artwork and left the strip's copy of the art a frame or more out
 * of step with the rotation around it. Photographs of the panel showed exactly
 * that: a rectangular slab of stale, misaligned artwork with a black bar along
 * its top edge.
 *
 * The record owns every disc pixel again. The scrim is one extra per-pixel
 * darkening in the same loop that already applies the vignette, so it costs
 * almost nothing and can never disagree with the frame it is drawn on.
 *
 * VINYL_SCRIM_H is the ramp's full height in panel rows from the bottom edge;
 * VINYL_SCRIM_MAX is how dark it gets there (0..255, not fully opaque so the
 * record stays faintly visible through it). */
/* 190 px, matching the signed-off mockup's `.meta .scrim { height: 190px }`.
 * The firmware had drifted to 116, which is why the shadow read as a band
 * under the text rather than a soft rise from the panel edge. */
#define VINYL_SCRIM_H     190

/* Reveal timing, driven by the render task off esp_timer.
 *
 * These match what the LVGL animations were configured with, so the motion is
 * unchanged — only the code that runs it has moved. The mockup's `.meta`
 * transition is .38s in; the dwell and fade-out come from Vinyl_UI.h's
 * VINYL_META_DWELL_MS / VINYL_META_FADE_MS and are repeated here so the render
 * task does not have to include the UI header. Static asserts in
 * Vinyl_Record.cpp keep the two in step. */
#define VINYL_META_IN_MS    380
#define VINYL_META_HOLD_MS  4000
#define VINYL_META_OUT_MS   450

/* How far the block rises as it appears, in panel rows. */
#define VINYL_META_RISE_PX  18

/* ── The metadata overlay: scrim + text, composited HERE ────────────────────
 *
 * The record is the sole writer of every panel pixel. That is the fix for the
 * long-standing broken text, and it is worth stating why nothing smaller works.
 *
 * LVGL's model is dirty-rectangle: what it draws stays drawn until something
 * invalidates it. The record's model is that it owns every pixel and repaints
 * them all ~34 times a second. Those two assumptions cannot share a surface.
 * With LVGL drawing the labels, the record erased them ~34 times a second and
 * LVGL only put them back on invalidation — measured at 7x7 and 70x42 regions,
 * so essentially never. A mutex serialises the writes but does not make the
 * resulting image coherent; reserving rows splits the disc between two
 * renderers that cannot agree on a rotation angle, which put a visible seam
 * across the artwork. Both were tried on hardware and both failed.
 *
 * So LVGL no longer draws the overlay at all. It rasterises the glyphs once per
 * track into an alpha mask (see Vinyl_Text.h) and the record blends that mask,
 * the scrim ramp and the artwork into one image before it is pushed. One
 * writer, one clock, nothing to arbitrate.
 *
 * The reveal animation lives here too, for the same reason: the scrim and the
 * text must fade and rise as ONE block (the approved mockup animates `.meta`,
 * their common parent), and they can only be guaranteed to share an opacity if
 * the same code applies it to both in the same pass. */

/* Start or dismiss the reveal. Safe to call from the LVGL thread; the render
 * task picks the state change up on its next frame and runs the timing itself
 * off the wall clock, so the animation cannot stutter under LVGL load. */
void Vinyl_Record_ShowMeta(bool shown);

/* True while any part of the reveal is on screen — fading in, holding, or
 * fading out. The UI uses this to decide whether a tap dismisses or reveals. */
bool Vinyl_Record_MetaVisible(void);

/* Progress ring, drawn by the record for the same single-ownership reason as
 * the text. As an LVGL arc it had the identical race and only looked correct
 * because it sat where the record's push did not reach.
 *
 * Takes the raw position rather than a permille, so the record can INTERPOLATE
 * between updates. SMTC position arrives about once a second, and stepping the
 * ring on each arrival makes it visibly tick rather than sweep. The record
 * advances the position off esp_timer while playing and re-syncs whenever a
 * real update lands, so the motion is continuous at the frame rate and still
 * anchored to what the PC actually reports.
 *
 * `duration_ms == 0` (nothing playing / unknown length) hides the ring. */
void Vinyl_Record_SetPosition(uint32_t position_ms, uint32_t duration_ms);

/* On-panel diagnostics for the progress ring.
 *
 * The ring bug cannot be caught from the serial log: by the time a wrong
 * position is visible, the log line that would explain it has scrolled past,
 * and the interesting quantity — what the ring is showing versus what the PC
 * last said — exists only as the difference between two numbers that are never
 * printed together. This draws them on the disc instead, where they can be read
 * at the moment the arc looks wrong.
 *
 * Shows, small, at the top of the disc:
 *   pos  the interpolated position the ring is drawing, m:ss
 *   rep  the last position the helper actually reported, m:ss
 *   dur  the track length, m:ss
 *   age  seconds since that report landed
 *
 * "pos" running away from "rep" means the interpolation is wrong; the two
 * agreeing while the arc looks wrong means the helper is sending bad data. That
 * distinction is the whole reason this exists. */
void Vinyl_Record_SetRingDebug(bool on);
bool Vinyl_Record_GetRingDebug(void);

/* Force the ring back to the reported position, discarding any interpolation.
 *
 * Called on a track change. The normal setter deliberately absorbs small
 * disagreements so a heartbeat cannot make the ring jump, but a new track is
 * not a disagreement — it is a discontinuity, and the ring must land on the new
 * position immediately even if the old one happened to be nearby. */
void Vinyl_Record_ResetPosition(uint32_t position_ms, uint32_t duration_ms);

/* Whether the position should keep advancing between updates. The ring freezes
 * when paused rather than drifting past where the track actually is. */
void Vinyl_Record_SetPlaying(bool playing);

/* Print a coarse ASCII luminance map of the composed disc, plus the scrim
 * curve, to the console. Not called by anything — wire it to a timer or a
 * gesture when something looks wrong.
 *
 * Worth keeping: several wrong diagnoses came from reasoning about how this
 * pipeline *should* look instead of measuring it. This is what finally
 * separated "the scrim is broken" from "the test pattern has a white stripe
 * exactly where the scrim is". */
void Vinyl_Record_DumpFrame(void);

/* Composite the record at `angle_deg` and push it to the panel. Call from the
 * render loop; cost is independent of the angle value. */
void Vinyl_Record_Draw(float angle_deg);

/* ── Scanline mode (no_fb) ──────────────────────────────────────────────────
 *
 * Fill `dst` with rows [y0, y0+rows) of the finished frame: rotated art,
 * vignette, scrim, text and progress ring, already composited.
 *
 * This is the on_bounce_empty path. In that mode the RGB driver allocates no
 * frame buffer at all — it calls back for each band as the panel scans it out,
 * and whatever this writes is clocked straight to the glass.
 *
 * Why it is worth the trouble: the framebuffer path writes every pixel to PSRAM
 * and the bounce ISR immediately reads it back, so each frame crosses the
 * external bus twice, continuously, whether or not anything changed. That
 * traffic is the reason the art source had to be squeezed into internal SRAM
 * and why 480 px sources ran at 14 FPS. Compositing directly into the bounce
 * buffer removes the write, the read-back and the 450 KB buffer.
 *
 * HARD REAL-TIME. The panel does not wait. If this cannot fill a band before
 * the scan reaches it, the DMA desynchronises from the output and the image is
 * PERMANENTLY shifted, not merely late — recovery needs
 * CONFIG_LCD_RGB_RESTART_IN_VSYNC or an explicit esp_lcd_rgb_panel_restart().
 * Everything in here is therefore bounded work with no locks, no allocation and
 * no PSRAM reads on the hot path.
 *
 * Runs in ISR context. */
void Vinyl_Record_FillBand(uint16_t *dst, int y0, int rows);

/* Latch the angle and overlay state for the frame about to be scanned.
 *
 * Called once per VSYNC, not per band: every band of a frame must composite
 * against the same angle, or the disc shears horizontally where two bands meet.
 * This is the scanline equivalent of the once-per-frame work Vinyl_Record_Draw
 * does at the top of its band loop. */
void Vinyl_Record_BeginFrame(float angle_deg);

float Vinyl_Record_GetAngle(void);
bool  Vinyl_Record_Ready(void);

/* True once real artwork has been handed over. Until then the record is a
 * plain black disc and the UI keeps its own placeholder visible. */
bool  Vinyl_Record_HasArt(void);

#ifdef __cplusplus
}
#endif
