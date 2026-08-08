#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "lvgl.h"
#include "Vinyl_Record.h"       /* VINYL_META_RISE_PX sizes the mask window */

#ifdef __cplusplus
extern "C" {
#endif

/* Metadata text as an 8-bit ALPHA MASK, rasterised once per track.
 *
 * ── Why this exists ─────────────────────────────────────────────────────────
 * The record repaints and pushes every disc row ~34 times a second; LVGL
 * repaints a label only when something invalidates it (measured: 7x7 and
 * 70x42 regions). Two renderers therefore shared the rows where the text sits,
 * with no arbitration, and the record erased the glyphs ~34 times a second
 * while LVGL rarely put them back. That is the whole "glitched / half-present
 * text" symptom, and it is not fixable by tuning invalidation, mutexes, or
 * chroma keys: a mutex makes the writes safe, not the image coherent.
 *
 * The fix is single ownership. The record composites the text itself, so there
 * is exactly one writer for every pixel on the panel. What LVGL is still good
 * for is laying out and rasterising glyphs, which it does here into an alpha
 * mask that the record then blends. LVGL never touches the panel for the
 * overlay at all.
 *
 * ── Why alpha, not pixels ───────────────────────────────────────────────────
 * Single-colour text needs coverage, not colour. An A8 mask is half the size of
 * RGB565, lets the colour be chosen at composite time (so a shadow pass is free)
 * and — most importantly — is what alpha blending actually wants. Storing
 * RGB565 would mean re-deriving coverage from luminance at every frame.
 *
 * ── Why internal SRAM ───────────────────────────────────────────────────────
 * This buffer is read on every composited frame. Internal SRAM is the scarce
 * resource on this board (esp_wifi_init aborts below ~110 KB free), so the mask
 * is sized to fit rather than sized for convenience: two bands covering only the
 * rows the glyphs occupy, not the full 190 px scrim. See VINYL_TEXT_* below.
 * It falls back to PSRAM rather than failing — slower, still correct. */

/* Mask width: the full disc, so glyph x-coordinates are panel coordinates and
 * no offset arithmetic is needed in the hot loop. */
#define VINYL_TEXT_W        480

/* The two text bands, as panel rows.
 *
 * These match the label positions the approved mockup specifies (title top 372
 * at 16 px, artist top 404 at 14 px) with room for the font's own line height
 * and descenders. Kept as explicit constants rather than derived from the
 * labels, because the record needs them before LVGL has laid anything out. */
#define VINYL_TEXT_TITLE_Y  368
#define VINYL_TEXT_TITLE_H   26
#define VINYL_TEXT_ARTIST_Y 400
#define VINYL_TEXT_ARTIST_H  22

/* One contiguous mask spanning both bands, so the composite is a single
 * row-indexed lookup.
 *
 * The window extends VINYL_META_RISE_PX past the glyph rows at each end. The
 * reveal animates by offsetting the mask index (see the text pass in
 * Vinyl_Record_Draw), so at full rise a panel row samples up to 18 rows away —
 * without the margin the top of the title would be clipped for the first
 * ~380 ms of every reveal, which reads as the text growing rather than moving.
 *
 * 350..439 = 90 rows. 480 x 90 = ~42 KB per buffer, 84 KB for the pair. */
#define VINYL_TEXT_Y0       (VINYL_TEXT_TITLE_Y - VINYL_META_RISE_PX)
#define VINYL_TEXT_H        ((VINYL_TEXT_ARTIST_Y + VINYL_TEXT_ARTIST_H \
                              + VINYL_META_RISE_PX) - VINYL_TEXT_Y0)

/* Per-row horizontal extent of non-zero mask pixels.
 *
 * Text is sparse: a centred title covers maybe a third of the width. Recording
 * the real bounding span per row at rasterisation time keeps the per-frame
 * blend to the pixels that actually carry glyphs instead of walking all 480.
 * x1 < x0 means the row is empty and is skipped entirely. */
typedef struct {
    const uint8_t *alpha;             /* VINYL_TEXT_W * VINYL_TEXT_H, 0..255 */
    int16_t        row_x0[VINYL_TEXT_H];
    int16_t        row_x1[VINYL_TEXT_H];   /* inclusive */
    bool           ready;
} vinyl_text_mask_t;

/* Allocate the mask. Call once, BEFORE LVGL_Init, so the internal heap is
 * unfragmented — same reason Vinyl_Record_Init runs early. */
bool Vinyl_Text_Init(void);

/* Rasterise title + artist into the mask. Safe to call from the LVGL thread;
 * it is not called from the render loop. Publishes the result atomically, so a
 * frame composited concurrently sees either the old text or the new, never a
 * half-drawn mix. Passing NULL or "" for both clears the mask. */
void Vinyl_Text_Set(const char *title, const char *artist);

/* The live mask, for the compositor. Never NULL once Init has succeeded;
 * check `ready` before reading `alpha`. */
const vinyl_text_mask_t *Vinyl_Text_Get(void);

#ifdef __cplusplus
}
#endif
