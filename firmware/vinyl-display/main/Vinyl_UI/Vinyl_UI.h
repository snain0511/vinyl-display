#pragma once

#include "lvgl.h"
#include "ST7701S.h"
#include "Vinyl_Record.h"   /* VINYL_RECORD_SRC_D sizes the art payload */

/* Disc geometry. The panel is round: 480x480 with the usable circle inscribed.
 * Album art fills the whole disc and rotates with it — there is no separate
 * label. See docs/decisions.md #5 (revised 2026-07-29): the 200 px label and its
 * 78 KB payload are superseded by full-bleed art at 450 KB per track. */
#define VINYL_DISC_D        480
#define VINYL_CENTER        (VINYL_DISC_D / 2)

/* Art arrives at the ROTATION SOURCE size, not the disc diameter.
 *
 * The helper resamples once, from the original straight to this, and dithers
 * once at this resolution. It used to send 480 px and the firmware box-filtered
 * it down — averaging the host's dither into mud, then re-dithering — which was
 * the single biggest quality loss in the pipeline and also sent 5x the bytes.
 *
 * Defined in terms of VINYL_RECORD_SRC_D so the two cannot drift apart; the
 * helper's ArtSize has to be changed to match by hand. */
#define VINYL_ART_D         VINYL_RECORD_SRC_D
#define VINYL_ART_PX        ((size_t)VINYL_ART_D * VINYL_ART_D)
#define VINYL_ART_BYTES     (VINYL_ART_PX * sizeof(lv_color_t))

/* Progress ring sits flush against the panel border — no inset. The arc is
 * drawn centred on its radius, so the outer edge of the stroke lands exactly on
 * the 480 px boundary at r = 240 - width/2. */
#define VINYL_RING_W        6
#define VINYL_RING_R        (VINYL_CENTER - VINYL_RING_W / 2)

/* Spindle hole in the middle of the disc, like a real 45. */
#define VINYL_SPINDLE_D     34

/* Visual spin rate, degrees per second.
 *
 * The old value of 8 was not a look — it was damage control. With a frame cache
 * the disc could only show 5-degree steps, and 8 deg/s held each step long
 * enough that the eye read a slow deliberate turn instead of a stutter.
 *
 * The LovyanGFX record rotates at an arbitrary float angle, so there are no
 * steps left to hide and the rate is a free aesthetic choice. 14 deg/s is ~26 s
 * per revolution: clearly turning but calm, which is what a desk ornament in
 * peripheral vision wants. A real LP is 33 1/3 RPM, which at this diameter
 * reads as frantic — this is deliberately not literal. */
/* 9 deg/s, slowed from 14 (~40 s per revolution).
 *
 * Partly aesthetic and partly a shimmer fix. Temporal aliasing scales with how
 * far the artwork moves between frames: nearest-neighbour re-snaps each output
 * pixel to a different source texel, and the more the disc turns per frame, the
 * more pixels flip at once. Slowing the spin cuts the per-frame displacement
 * proportionally, so fine detail in the artwork sparkles noticeably less.
 *
 * It costs nothing - no extra work per frame, unlike every other lever on
 * aliasing, which trades away sharpness or frame rate. */
#define VINYL_SPIN_DEG_PER_S    9

/* The pre-rotated frame cache (VINYL_SPIN_FRAMES / VINYL_CACHE_*) is gone.
 * It worked — smooth, but quantised to whatever fit in RAM, and 1-degree
 * rotation needs 360 frames which does not fit by an order of magnitude.
 * Vinyl_Record.cpp rotates at an arbitrary float angle instead, with no
 * per-step storage at all. See docs/handoff.md §8b. */

/* Baked-in disc treatment: a radial vignette composited into the art bitmap
 * once per track change, so spinning costs no more than plain art. Grooves
 * were tried and removed — at every strength they read as concentric ring
 * artifacts on the panel, not as vinyl texture. */

/* Metadata is hidden while playing and revealed on track change or tap, then
 * clears itself so the record stays uncluttered. */
#define VINYL_META_DWELL_MS     4000
/* VESTIGIAL - nothing reads this.
 *
 * The reveal moved into the render task (see Vinyl_Record.h), which owns its
 * own VINYL_META_IN_MS / _OUT_MS. This was left behind at 450 while those were
 * retuned to 650/750, so it is now actively misleading. Kept only because
 * removing a public constant is a wider change than it looks; do not use it. */
#define VINYL_META_FADE_MS      450

/* Album art dissolves in when a track changes rather than cutting, and the
 * groove/vignette bake is spread across frames behind that fade. */
#define VINYL_ART_FADE_MS       320

/* Gesture thresholds, in pixels of travel on the GT911. */
#define VINYL_SWIPE_MIN_PX      60
#define VINYL_TAP_MAX_PX        12

/* Commands the display sends back to the PC helper. The helper owns playback:
 * the UI never changes track on its own, it asks and waits to be told. */
typedef enum {
    VINYL_CMD_NEXT,
    VINYL_CMD_PREV,
} vinyl_cmd_t;

/* Invoked when the user swipes. Wire this to the WebSocket send path at M3/M4;
 * leave it NULL and gestures are simply inert. */
typedef void (*vinyl_cmd_cb_t)(vinyl_cmd_t cmd);

/* Metadata pushed from the PC-side SMTC helper. Mirrors the WS JSON payload. */
typedef struct {
    char     title[128];
    char     artist[128];
    uint32_t position_ms;
    uint32_t duration_ms;
    bool     playing;
} vinyl_track_t;

/* Build the UI on the active screen. Call once, after LVGL_Init(). */
void Vinyl_UI_Init(void);

/* Register the swipe handler. Safe to call before or after Init. */
void Vinyl_UI_SetCommandHandler(vinyl_cmd_cb_t cb);

/* Apply new metadata. Safe to call with unchanged fields — the UI diffs
 * internally and only touches widgets whose content actually changed. A changed
 * title or artist counts as a track change and reveals the overlay. */
void Vinyl_UI_SetTrack(const vinyl_track_t *track);

/* Play/pause the spin without disturbing other state. */
void Vinyl_UI_SetPlaying(bool playing);

/* Current playback state, read by the LovyanGFX render task to decide whether
 * to advance the rotation angle. */
bool Vinyl_UI_IsPlaying(void);

/* Update just the elapsed position (progress ring). */
void Vinyl_UI_SetPosition(uint32_t position_ms, uint32_t duration_ms);

/* Replace the disc art. Expects raw RGB565 little-endian, VINYL_ART_D squared
 * pixels, as sent by the PC helper. The buffer is copied into a PSRAM-backed
 * canvas and the groove/vignette treatment is baked on top, so the caller may
 * free it immediately. */
void Vinyl_UI_SetAlbumArt(const uint8_t *rgb565, size_t len);

/* Drop back to the plain black record (no art / nothing playing). */
void Vinyl_UI_ClearAlbumArt(void);

/* Show the title/artist overlay and start the dwell timer. Called internally on
 * track change and on tap; exposed so other input paths can reuse it. */
void Vinyl_UI_RevealMetadata(void);
