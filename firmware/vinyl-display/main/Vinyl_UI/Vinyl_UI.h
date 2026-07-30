#pragma once

#include "lvgl.h"
#include "ST7701S.h"

/* Disc geometry. The panel is round: 480x480 with the usable circle inscribed.
 * Album art fills the whole disc and rotates with it — there is no separate
 * label. See docs/decisions.md #5 (revised 2026-07-29): the 200 px label and its
 * 78 KB payload are superseded by full-bleed art at 450 KB per track. */
#define VINYL_DISC_D        480
#define VINYL_CENTER        (VINYL_DISC_D / 2)

/* Art is the disc: same diameter, RGB565, sent pre-resized by the PC helper. */
#define VINYL_ART_D         VINYL_DISC_D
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
#define VINYL_SPIN_DEG_PER_S    14

/* Pre-rotated frame cache in INTERNAL SRAM (the M2 approach, handoff §4.5).
 *
 * Rotating a 480x480 canvas per frame is PSRAM-bandwidth bound: the CPU stalls
 * waiting on the external RAM chip, so the frame rate collapses and the spin
 * arrives in visible jumps no matter how the sampling is tuned. Espressif and
 * the LVGL forum both point the same way — the fix is to keep the hot pixels
 * out of PSRAM entirely.
 *
 * So the art is rendered once per track into N evenly-spaced rotations held in
 * internal SRAM, and playback just points the image at the next buffer: a
 * pointer swap, zero resampling, zero PSRAM traffic. The frames are small and
 * the image widget scales them up to the disc; on a spinning record the
 * upscale is invisible, whereas the stutter was not.
 *
 * Budget: 16 frames * 100x100 * 2 B = 320 KB, against ~166 KB free DIRAM at
 * last measurement — so the cache is allocated best-effort and the code falls
 * back to live rotation if it does not fit. Kept deliberately small for that
 * reason; quality here is bounded by SRAM, not by taste. */
#define VINYL_SPIN_FRAMES       16
#define VINYL_CACHE_D           100
#define VINYL_CACHE_PX          ((size_t)VINYL_CACHE_D * VINYL_CACHE_D)
#define VINYL_CACHE_BYTES       (VINYL_CACHE_PX * sizeof(lv_color_t))

/* Baked-in disc treatment: a radial vignette composited into the art bitmap
 * once per track change, so spinning costs no more than plain art. Grooves
 * were tried and removed — at every strength they read as concentric ring
 * artifacts on the panel, not as vinyl texture. */

/* Metadata is hidden while playing and revealed on track change or tap, then
 * clears itself so the record stays uncluttered. */
#define VINYL_META_DWELL_MS     4000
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
