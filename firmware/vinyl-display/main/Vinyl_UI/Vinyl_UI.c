#include "Vinyl_UI.h"
#include "Vinyl_Record.h"

#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *VINYL_TAG = "Vinyl";

/* Palette. Presentation-only — nothing outside this file picks vinyl colours. */
#define COL_BG          lv_color_black()
#define COL_VINYL       lv_color_hex(0x101012)   /* not pure black: reads as a disc, not a hole */
#define COL_TEXT        lv_color_hex(0xf0ece4)
#define COL_TEXT_MUTED  lv_color_hex(0xb8b2a8)

/* Ring is white at low opacity rather than a colour pulled from the art: it
 * never clashes with a cover and needs no fallback for greyscale or near-black
 * artwork. Accent extraction is an M4 addition — one JSON field, one setter. */
#define RING_ACT_OPA    140   /* ~55% */
#define RING_BG_OPA     23    /* ~9%  */
#define RING_SHADOW_OPA 97    /* ~38%, keeps white legible on pale covers */

/* Treatment strengths, as 0-255 alphas applied when baking.
 *
 * Tuned against hardware: the first pass on the panel had grooves at ~24% which
 * read as the dominant element rather than surface texture. On a real record
 * the grooves are barely visible except where light catches them. */
/* Vignette constants moved to Vinyl_Record.cpp (VIG_START_FRAC, VIG_RIM_KEEP)
 * along with the code that applies them. */

/**********************
 *  STATIC VARIABLES
 **********************/
static lv_obj_t *scr;
static lv_obj_t *disc;            /* transparent: parent for the art source */
static lv_obj_t *art_canvas;      /* off-screen source the record is baked from */
static lv_obj_t *sheen;           /* fixed highlight, must NOT rotate */
static lv_obj_t *ring_shadow;
static lv_obj_t *progress_ring;
static lv_obj_t *meta_layer;      /* scrim + text, fades in and out */
static lv_obj_t *title_label;
static lv_obj_t *artist_label;

static lv_timer_t   *meta_timer;
static bool          spin_running;
static vinyl_cmd_cb_t cmd_cb;

/* PSRAM-backed canvas for the disc art. Allocated once at init and reused for
 * every track, so a track change never hits the allocator. */
static lv_color_t *art_buf;
static bool        have_art;


/* Incremental round-mask pass: which row the band walker has reached. */
static lv_timer_t *bake_timer;
static int         bake_y;

/* Per-pixel-alpha gradient strip behind the track text (PSRAM, built once). */
static uint8_t    *scrim_buf;

/* The rotated artwork beneath that gradient, refreshed from the record while
 * the overlay is up so the scrim's alpha has something real to blend against. */
static lv_color_t *strip_buf;
static lv_obj_t   *strip_canvas;
static lv_timer_t *strip_timer;
static lv_obj_t   *scrim_canvas;   /* faded individually — see meta_opa_exec_cb */

/* 8x8 Bayer threshold matrix, shared by every gradient in this file. LVGL's
 * RGB565 blend paths quantise both colour (5/6 bits) and mix amounts (5 bits);
 * ordered dithering at the point of quantisation is what keeps ramps smooth. */
static const uint8_t bayer8[8][8] = {
    {  0, 32,  8, 40,  2, 34, 10, 42 },
    { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44,  4, 36, 14, 46,  6, 38 },
    { 60, 28, 52, 20, 62, 30, 54, 22 },
    {  3, 35, 11, 43,  1, 33,  9, 41 },
    { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47,  7, 39, 13, 45,  5, 37 },
    { 63, 31, 55, 23, 61, 29, 53, 21 },
};

/* Last-applied state, so setters can diff and avoid needless invalidation. */
static vinyl_track_t last_track;

/* Gesture tracking. LVGL gives us press/release points on the screen object. */
static lv_point_t press_point;

/**********************
 *  STATIC PROTOTYPES
 **********************/
static void meta_hide_timer_cb(lv_timer_t *t);
static void meta_opa_exec_cb(void *obj, int32_t opa);
static void meta_reveal_exec_cb(void *obj, int32_t shown_h);
static void screen_event_cb(lv_event_t *e);
static void build_disc(void);
static void build_ring(void);
static void build_meta(void);
static void bake_band(int y_start, int y_end);
static void bake_start(void);
static void fill_placeholder(void);
static void meta_set_shown(bool shown);

/**********************
 *   STATIC FUNCTIONS
 **********************/

/* Rotation is no longer driven from here at all.
 *
 * Every LVGL-side approach was ruled out on hardware: lv_img_set_angle
 * resamples the full 480 px bitmap through the widget pipeline each frame
 * (PSRAM-bandwidth bound, visibly jagged), and the pre-rendered frame cache was
 * smooth but quantised to whatever fits in RAM — 72 frames is 5-degree steps,
 * and 360 frames does not fit by an order of magnitude.
 *
 * Vinyl_Record.cpp now rotates at an arbitrary float angle via LovyanGFX and
 * pushes straight to the panel from its own task. This file keeps only the
 * play/pause state that task reads (Vinyl_UI_IsPlaying). */

/* Per-radius KEEP factor (16-bit, 65535 = untouched), computed once at init.
 * Indexed at QUARTER-pixel radius resolution: an integer-radius table
 * quantised the gradient into whole-pixel rings before dithering could help.
 * 16 bits because an 8-bit factor re-quantised the ramp to 256 levels before
 * the dither ran — the factor must be finer than anything the dither hides. */
/* The vignette curve and its LUT now live in Vinyl_Record.cpp, next to the
 * pixels they act on. No grooves anywhere: every strength tried on hardware
 * read as concentric ring artifacts over the art rather than as vinyl
 * texture — the vignette and the spin carry the record identity on their own. */

/* Mask one horizontal band of the art buffer to the disc circle.
 *
 * This used to bake the vignette here too, per pixel, with an 8-iteration
 * Newton sqrt for the radius. The vignette has moved into the record (see
 * Vinyl_Record_SetArt): it is radially symmetric, so it does not rotate with
 * the artwork, and applying it there keeps it exact at any source resolution.
 * Baking it into this buffer also meant it had to survive the resample down to
 * the record's source sprite, and it silently did not — the vignette vanished
 * entirely once LVGL stopped drawing the disc.
 *
 * What is left is the round mask: blacking the corners so the square buffer
 * reads as a disc. That needs r2 only, never r, so the sqrt is gone and each
 * row is two span fills instead of 480 per-pixel tests.
 *
 * Still split into bands by the caller's lv_timer: the buffer is 460 KB in
 * PSRAM, and doing it in one go at a track change is a visible stall exactly
 * when the UI should look smoothest. */
static void bake_band(int y_start, int y_end)
{
    if (art_buf == NULL) return;

    const int c = VINYL_ART_D / 2;
    const int r2_outer = c * c;

    if (y_end > VINYL_ART_D) y_end = VINYL_ART_D;

    for (int y = y_start; y < y_end; y++) {
        const int dy = y - c;
        const int dy2 = dy * dy;
        lv_color_t *row = &art_buf[(size_t)y * VINYL_ART_D];

        /* Half-width of the disc on this row; everything outside is corner. */
        int half = 0;
        if (dy2 < r2_outer) half = (int)sqrtf((float)(r2_outer - dy2));

        const int lo = c - half;          /* first pixel inside the disc */
        const int hi = c + half;          /* last pixel inside the disc */

        for (int x = 0; x < lo && x < VINYL_ART_D; x++) row[x] = COL_BG;
        for (int x = hi + 1; x < VINYL_ART_D; x++)      row[x] = COL_BG;
    }
}

/* Incremental bake driver. Walks the disc in bands from an lv_timer so the
 * treatment never blocks a frame; the canvas is invalidated once at the end.
 *
 * 16 rows at a 5 ms period, not 40 rows every cycle: a period-0 timer runs on
 * every single lv_timer_handler pass, so the bake was consuming the cycles the
 * metadata fade needed and the animation visibly stuttered. Smaller slices with
 * a real gap leave the animator room. Total bake time is similar; it just no
 * longer monopolises the loop. */
/* 48 rows per slice: the mask is now two span fills per row rather than a
 * per-pixel test with a Newton sqrt, so a slice is cheap and 10 of them finish
 * the disc. The period stays well clear of the render task's 20 ms frame
 * budget — the bake shares core 0 with LVGL, and both compete with the record
 * for the PSRAM bus. */
#define BAKE_BAND_H     48
#define BAKE_PERIOD_MS  8

static void bake_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    bake_band(bake_y, bake_y + BAKE_BAND_H);
    bake_y += BAKE_BAND_H;

    if (bake_y >= VINYL_ART_D) {
        lv_timer_del(bake_timer);
        bake_timer = NULL;
        lv_obj_invalidate(art_canvas);
        /* Treated art is final — hand it to the LovyanGFX record, which does
         * the rotation live.
         *
         * Resampled from the treated 480 px buffer down to the record's source
         * size. This runs AFTER the vignette bake, so the treatment is carried
         * into the record rather than lost — the earlier version sampled art
         * that had not been treated yet, which is why the vignette vanished
         * once LVGL stopped drawing the disc.
         *
         * Box filter over the source rectangle each destination pixel covers.
         * 480/360 is 4:3, so the footprint is 1 or 2 samples per axis and the
         * bounds have to be computed rather than assumed — the previous 2x
         * version hard-coded a 2x2 block and only worked at exactly 240. */
        if (Vinyl_Record_Ready()) {
            static uint16_t *small;
            if (small == NULL) {
                small = heap_caps_malloc(
                    (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2,
                    MALLOC_CAP_SPIRAM);
            }
            if (small != NULL) {
                for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
                    const int sy0 = (y * VINYL_ART_D) / VINYL_RECORD_SRC_D;
                    int sy1 = ((y + 1) * VINYL_ART_D + VINYL_RECORD_SRC_D - 1)
                              / VINYL_RECORD_SRC_D;
                    if (sy1 > VINYL_ART_D) sy1 = VINYL_ART_D;

                    for (int x = 0; x < VINYL_RECORD_SRC_D; x++) {
                        const int sx0 = (x * VINYL_ART_D) / VINYL_RECORD_SRC_D;
                        int sx1 = ((x + 1) * VINYL_ART_D + VINYL_RECORD_SRC_D - 1)
                                  / VINYL_RECORD_SRC_D;
                        if (sx1 > VINYL_ART_D) sx1 = VINYL_ART_D;

                        uint32_t rr = 0, gg = 0, bb = 0, n = 0;
                        for (int sy = sy0; sy < sy1; sy++) {
                            const lv_color_t *row = &art_buf[(size_t)sy * VINYL_ART_D];
                            for (int sx = sx0; sx < sx1; sx++) {
                                const uint16_t c = row[sx].full;
                                rr += (c >> 11) & 0x1F;
                                gg += (c >> 5)  & 0x3F;
                                bb +=  c        & 0x1F;
                                n++;
                            }
                        }
                        if (n == 0) n = 1;
                        small[y * VINYL_RECORD_SRC_D + x] =
                            (uint16_t)(((rr / n) << 11) | ((gg / n) << 5) | (bb / n));
                    }
                }
                Vinyl_Record_SetArt(small);
            }
        }
        /* Fade the finished disc back up — the art swap is hidden behind this,
         * so a track change reads as a dissolve rather than a cut. */
    }
}

static void bake_start(void)
{
    if (art_buf == NULL) return;
    /* Cancel any bake still in flight. Without this a fast track change leaves
     * the previous walker running and the two passes compound their darkening
     * over the same pixels. */
    if (bake_timer) {
        lv_timer_del(bake_timer);
        bake_timer = NULL;
    }
    bake_y = 0;
    bake_timer = lv_timer_create(bake_timer_cb, BAKE_PERIOD_MS, NULL);
}

/* The art crossfade (art_fade_to / art_begin_transition / art_staged_ready_cb)
 * and the art_staging buffer are gone.
 *
 * They animated art_canvas's opacity, and art_canvas has been LV_OBJ_FLAG_HIDDEN
 * ever since the record took over drawing the disc — so the whole sequence
 * cost LVGL an animation and a 460 KB copy per track change while changing
 * nothing on screen, and gated the metadata reveal behind 260+320 ms of it.
 *
 * The disc's own crossfade now lives in Vinyl_Record_SetArt, which is the code
 * that actually puts pixels on the panel. */

static void fill_placeholder(void)
{
    if (art_buf == NULL) return;
    /* Fill the buffer directly rather than via lv_canvas_fill_bg: the bake
     * writes this buffer directly too, and mixing the two paths meant the fill
     * did not reliably land underneath the treatment. */
    for (size_t i = 0; i < VINYL_ART_PX; i++) {
        art_buf[i] = COL_VINYL;
    }
    bake_start();
    have_art = false;
}

static void build_disc(void)
{
    disc = lv_obj_create(scr);
    lv_obj_remove_style_all(disc);
    lv_obj_set_size(disc, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(disc);
    lv_obj_clear_flag(disc, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(disc, COL_VINYL, 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);

    /* LVGL 8.2 rotates about the object's own centre and has no pivot property,
     * which is exactly what a centred disc wants — nothing to set. */

    art_buf = heap_caps_malloc(VINYL_ART_BYTES, MALLOC_CAP_SPIRAM);
    if (art_buf == NULL) {
        /* Without the canvas there is no disc to build. Everything downstream
         * assumes art_canvas exists — the spin animation, the bake, the fades —
         * so bail out completely rather than leaving half a UI to dereference
         * null later. The panel keeps the plain background and the log says why. */
        ESP_LOGE(VINYL_TAG, "no PSRAM for %u B disc canvas — disc disabled",
                 (unsigned)VINYL_ART_BYTES);
        return;
    }
    ESP_LOGI(VINYL_TAG, "disc canvas: %u B in PSRAM", (unsigned)VINYL_ART_BYTES);

    /* No staging buffer: the crossfade that needed it animated a hidden object.
     * The record does the visible one now, and saves 460 KB of PSRAM. */

    art_canvas = lv_canvas_create(disc);
    lv_canvas_set_buffer(art_canvas, art_buf, VINYL_ART_D, VINYL_ART_D,
                         LV_IMG_CF_TRUE_COLOR);
    lv_obj_center(art_canvas);
    lv_img_set_pivot(art_canvas, VINYL_ART_D / 2, VINYL_ART_D / 2);

    /* The canvas is now only the SOURCE the record is rendered from — it is
     * never shown. What the user sees is drawn by Vinyl_Record.cpp, straight to
     * the panel, at a continuous float angle. */
    lv_obj_add_flag(art_canvas, LV_OBJ_FLAG_HIDDEN);

    /* The disc container itself no longer paints anything either. The record
     * sprite is opaque across the full 480 px circle and is pushed 60 times a
     * second, so any LVGL fill here would be invisible at best and a source of
     * flicker at worst — LVGL would keep re-flushing pixels the render task
     * immediately overwrites. Ring and metadata are the only widgets left with
     * pixels of their own. */
    lv_obj_set_style_bg_opa(disc, LV_OPA_TRANSP, 0);

    fill_placeholder();

    /* Fixed diagonal highlight. Sits on the screen, above the disc but below the
     * spindle, so the art turns underneath it and the disc reads as a physical
     * object catching light. One object, not a per-frame cost. */
    sheen = lv_obj_create(scr);
    lv_obj_remove_style_all(sheen);
    lv_obj_set_size(sheen, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(sheen);
    lv_obj_clear_flag(sheen, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(sheen, LV_RADIUS_CIRCLE, 0);
    /* Disabled. The mockup's sheen was a directional gradient fading to
     * transparent, which LVGL 8.2 cannot express — flattened to a uniform white
     * fill it just hazed the whole disc and washed the album art out on
     * hardware. Better none than a bad approximation; revisit if the project
     * ever moves to LVGL 9, where gradients carry per-stop alpha. */
    lv_obj_set_style_bg_opa(sheen, LV_OPA_TRANSP, 0);

    /* Spindle is composited into the record sprite (Vinyl_Record_Draw), not
     * drawn here. As an LVGL object it sat over the disc and was overwritten by
     * the record push on every frame, so it would have flickered at the render
     * task's rate. Geometry lives in VINYL_SPINDLE_HOLE_D. */
}

static void build_ring(void)
{
    /* A dark hairline under the ring so white still separates from a pale cover.
     * Drawn as a slightly wider arc beneath the real one. */
    ring_shadow = lv_arc_create(scr);
    lv_obj_set_size(ring_shadow, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(ring_shadow);
    lv_obj_remove_style(ring_shadow, NULL, LV_PART_KNOB);
    lv_obj_remove_style(ring_shadow, NULL, LV_PART_INDICATOR);
    lv_obj_clear_flag(ring_shadow, LV_OBJ_FLAG_CLICKABLE);
    lv_arc_set_bg_angles(ring_shadow, 0, 360);
    lv_obj_set_style_arc_width(ring_shadow, VINYL_RING_W + 2, LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring_shadow, COL_BG, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(ring_shadow, RING_SHADOW_OPA, LV_PART_MAIN);

    progress_ring = lv_arc_create(scr);
    lv_obj_set_size(progress_ring, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(progress_ring);
    lv_obj_remove_style(progress_ring, NULL, LV_PART_KNOB);   /* no drag handle */
    lv_obj_clear_flag(progress_ring, LV_OBJ_FLAG_CLICKABLE);

    /* 12 o'clock start, full sweep. */
    lv_arc_set_bg_angles(progress_ring, 270, 270 + 360);
    lv_arc_set_rotation(progress_ring, 0);
    lv_arc_set_range(progress_ring, 0, 1000);                 /* permille */
    lv_arc_set_value(progress_ring, 0);

    lv_obj_set_style_arc_width(progress_ring, VINYL_RING_W, LV_PART_MAIN);
    lv_obj_set_style_arc_color(progress_ring, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(progress_ring, RING_BG_OPA, LV_PART_MAIN);
    lv_obj_set_style_arc_width(progress_ring, VINYL_RING_W, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(progress_ring, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(progress_ring, RING_ACT_OPA, LV_PART_INDICATOR);
}

/* How far the text block rises as it appears. Enough to register as motion,
 * small enough that the scrim's own travel stays below the panel edge. */
#define META_RISE_PX    18

/* Scrim height, and the layer that carries it plus the rise it travels
 * through. One definition, so the layer, the label offsets and the record's
 * reserve can never drift apart — they did, and text at the top of the strip
 * fell outside the reserved rows. */
/* Scrim height. Single source of truth is Vinyl_Record.h, which the record
 * uses to size the strip it hands back. */
#define META_SCRIM_H    VINYL_SCRIM_H

/* Panel rows the record must leave to LVGL while the overlay is up: the scrim
 * plus the rise the block travels through. */
#define META_RESERVE_ROWS   (META_SCRIM_H + META_RISE_PX)

static void build_meta(void)
{
    /* Overlay holding the scrim and both labels, faded as a unit.
     *
     * Full screen, as in the approved version. The scrim canvas is positioned
     * relative to this, and the alpha blend depends on the layer covering the
     * artwork it blends against — shrinking it to the strip moved the labels
     * and broke the composite. */
    meta_layer = lv_obj_create(scr);
    lv_obj_remove_style_all(meta_layer);
    lv_obj_set_size(meta_layer, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(meta_layer);
    lv_obj_clear_flag(meta_layer, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    /* Children are clipped to this layer by default (no OVERFLOW_VISIBLE),
     * which is what lets the reveal slide the scrim down past the panel edge
     * without the overhang drawing anywhere. */

    /* The scrim from the approved mockup: black fading up from the bottom edge
     * to transparent, with the text sitting on it. LVGL 8.2 objects cannot
     * fade to transparent, but a canvas in TRUE_COLOR_ALPHA format carries
     * per-pixel alpha — so the gradient is computed once here, pixel by pixel.
     * The panel is physically round, so a full-width strip needs no clipping:
     * its corners fall outside the glass.
     *
     * (No shadow styles anywhere: in LVGL 8 `shadow_*` on a label draws a BOX
     * shadow around the label's rectangle, which showed on the panel as a
     * rectangular outline. There is no text shadow in 8.2.) */
    /* 116 tall: the strip top sits at y=364, eight rows ABOVE the title's top —
     * the black rises from the bottom edge, reaches the text, and stops. The
     * taller strips all read as a faint grey box floating above the title. */
    /* The scrim from the approved mockup: black fading up from the bottom edge
     * to transparent, with the text sitting on it. LVGL 8.2 objects cannot
     * fade to transparent, but a canvas in TRUE_COLOR_ALPHA format carries
     * per-pixel alpha — so the gradient is computed once here, pixel by pixel.
     * The panel is physically round, so a full-width strip needs no clipping:
     * its corners fall outside the glass.
     *
     * (No shadow styles anywhere: in LVGL 8 `shadow_*` on a label draws a BOX
     * shadow around the label's rectangle, which showed on the panel as a
     * rectangular outline. There is no text shadow in 8.2.)
     *
     * This canvas only composites correctly if LVGL has the album art in its
     * own draw buffer to blend against — which means the record must leave
     * these rows alone while the overlay is up. That is what the bottom
     * reserve is for; without it the alpha blends against an empty buffer and
     * the strip reads as a solid black box.
     *
     * 116 tall: the strip top sits at y=364, eight rows ABOVE the title's top —
     * the black rises from the bottom edge, reaches the text, and stops. The
     * taller strips all read as a faint grey box floating above the title. */
    const int scrim_w = VINYL_DISC_D;
    const int scrim_h = META_SCRIM_H;

    /* The artwork UNDER the scrim, refreshed from the record every frame the
     * overlay is visible (see meta_strip_timer_cb).
     *
     * This is the piece that was missing. At lvgl-final LVGL drew the whole
     * disc, so the scrim's alpha had artwork to blend against for free. The
     * record draws the disc straight to the panel now, which left LVGL's draw
     * buffer empty under the strip — the alpha composited over nothing and the
     * scrim read as a solid black box. Painting the rotated strip back into an
     * LVGL canvas restores exactly the situation the design was tuned for. */
    strip_buf = heap_caps_malloc((size_t)scrim_w * scrim_h * sizeof(lv_color_t),
                                 MALLOC_CAP_SPIRAM);
    if (strip_buf != NULL) {
        memset(strip_buf, 0, (size_t)scrim_w * scrim_h * sizeof(lv_color_t));
        strip_canvas = lv_canvas_create(meta_layer);
        lv_canvas_set_buffer(strip_canvas, strip_buf, scrim_w, scrim_h,
                             LV_IMG_CF_TRUE_COLOR);
        lv_obj_align(strip_canvas, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_clear_flag(strip_canvas, LV_OBJ_FLAG_CLICKABLE);
    }

    scrim_buf = heap_caps_malloc((size_t)scrim_w * scrim_h * 3, MALLOC_CAP_SPIRAM);
    if (scrim_buf != NULL) {
        uint8_t *p = scrim_buf;
        for (int y = 0; y < scrim_h; y++) {
            /* 0 at the top of the strip -> opaque at the bottom edge.
             * Smootherstep for a zero-slope onset, then gamma 1.7 to keep the
             * whisper zone SHORT: rows hovering at alpha 1..7 are the ones the
             * blend crush and dither turn into a visible speckle veil with a
             * straight top edge. Init-time float is fine — 116 rows, once. */
            const float t = (float)y / (float)(scrim_h - 1);
            const float s = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
            uint32_t a32 = (uint32_t)(255.0f * powf(s, 1.7f) + 0.5f);
            if (a32 > 255) a32 = 255;
            for (int x = 0; x < scrim_w; x++) {
                /* Dither the alpha per pixel — LVGL's blend crushes mix
                 * amounts to 5 bits, and undithered that reads as bands that
                 * crawl during the fade. Rows at exactly zero stay untouched
                 * (dithering them painted a speckle veil with a hard top
                 * edge), but every nonzero row IS dithered: exempting the
                 * whisper zone just moved the hard line down to where the
                 * dither switched on. With the gamma-steepened curve the
                 * nonzero whisper rows are few, so the onset reads as a short
                 * organic noise transition rather than a line. */
                int a = (int)a32;
                if (a32 >= 1) {
                    a += ((int)bayer8[y & 7][x & 7] >> 3) - 4;
                    if (a < 0) a = 0; else if (a > 255) a = 255;
                }
                *p++ = 0x00;         /* black, RGB565 low byte */
                *p++ = 0x00;         /* black, RGB565 high byte */
                *p++ = (uint8_t)a;   /* per-pixel alpha */
            }
        }
        scrim_canvas = lv_canvas_create(meta_layer);
        lv_canvas_set_buffer(scrim_canvas, scrim_buf, scrim_w, scrim_h,
                             LV_IMG_CF_TRUE_COLOR_ALPHA);
        lv_obj_align(scrim_canvas, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_clear_flag(scrim_canvas, LV_OBJ_FLAG_CLICKABLE);
    }

    title_label = lv_label_create(meta_layer);
    lv_obj_set_width(title_label, 330);
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(title_label, COL_TEXT, 0);
    lv_obj_set_style_text_font(title_label, &lv_font_montserrat_16, 0);
    lv_label_set_text(title_label, "Nothing playing");
    lv_obj_align(title_label, LV_ALIGN_TOP_MID, 0, 372);

    artist_label = lv_label_create(meta_layer);
    lv_obj_set_width(artist_label, 330);
    lv_label_set_long_mode(artist_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(artist_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(artist_label, COL_TEXT_MUTED, 0);
    lv_obj_set_style_text_font(artist_label, &lv_font_montserrat_14, 0);
    lv_label_set_text(artist_label, "");
    lv_obj_align(artist_label, LV_ALIGN_TOP_MID, 0, 404);

    /* Start hidden and collapsed: the record is clean until something changes,
     * and the first reveal grows the shadow up from the bottom edge rather than
     * cutting it in at full height. Opacity is set on the children, matching
     * how the fade animates them. */
    meta_opa_exec_cb(NULL, LV_OPA_TRANSP);
    meta_reveal_exec_cb(NULL, 0);
    lv_obj_add_flag(meta_layer, LV_OBJ_FLAG_HIDDEN);
}

/* Wrappers with the exec-callback signature. Casting the 3-arg style setters
 * directly would be a mismatched function-pointer call. */
/* Fade the CHILDREN, never the layer.
 *
 * Same reason as the rise: setting opa on a 480x480 parent makes LVGL
 * composite the whole object every step, invalidating far beyond the strip and
 * repainting rows the record no longer covers. Fading the three children
 * individually keeps every redraw inside the reserved region.
 *
 * The scrim keeps its own object pointer so it can fade with the rest — its
 * per-pixel alpha is multiplied by this. */
static void meta_opa_exec_cb(void *obj, int32_t opa)
{
    LV_UNUSED(obj);
    const lv_opa_t o = (lv_opa_t)opa;
    if (scrim_canvas) lv_obj_set_style_opa(scrim_canvas, o, 0);
    if (strip_canvas) lv_obj_set_style_opa(strip_canvas, o, 0);
    if (title_label)  lv_obj_set_style_opa(title_label,  o, 0);
    if (artist_label) lv_obj_set_style_opa(artist_label, o, 0);
}

/* Grow the scrim upward from the bottom edge.
 *
 * The dark band is a reveal, not a static strip: as the text fades in the
 * shadow extends up from the panel edge, reaches a little past where the title
 * sits, and holds there until the fade-out pulls it back down.
 *
 * `shown_h` is how many rows of the gradient should be visible. The canvas is
 * SLID DOWN by the remainder rather than resized: a canvas is an lv_img and
 * draws from its top-left, so shrinking its height would clip the dark bottom
 * of the buffer and keep the transparent top — the opposite of the wanted
 * effect. Sliding it down past the panel edge hides the dark end and leaves
 * the soft top edge sitting wherever the reveal has reached.
 *
 * meta_layer clips its children, so the part pushed below the edge costs
 * nothing and every invalidation stays inside the reserved rows. */
static void meta_reveal_exec_cb(void *obj, int32_t shown_h)
{
    LV_UNUSED(obj);
    if (shown_h < 0) shown_h = 0;
    if (shown_h > META_SCRIM_H) shown_h = META_SCRIM_H;
    const lv_coord_t off = (lv_coord_t)(META_SCRIM_H - shown_h);
    if (scrim_canvas) lv_obj_set_style_translate_y(scrim_canvas, off, 0);
    if (strip_canvas) lv_obj_set_style_translate_y(strip_canvas, off, 0);
}

/* Rise the LABELS, never the layer.
 *
 * translate_y on meta_layer moved a 480x480 object, so LVGL invalidated a
 * full-screen-wide band every animation step and repainted it with the layer's
 * background. The record had stopped pushing the reserved rows by then, so
 * those repaints appeared as black rectangles sweeping down the disc toward
 * the text — the exact artifact this animation was supposed to be a subtle
 * flourish for.
 *
 * Translating just the two labels confines the invalidation to the text lines
 * themselves, which sit inside the reserved strip where LVGL is already the
 * only writer. */
static void meta_ty_exec_cb(void *obj, int32_t ty)
{
    LV_UNUSED(obj);
    if (title_label)  lv_obj_set_style_translate_y(title_label,  (lv_coord_t)ty, 0);
    if (artist_label) lv_obj_set_style_translate_y(artist_label, (lv_coord_t)ty, 0);
}

/* Repaint the artwork under the scrim so it keeps turning with the record.
 *
 * Runs only while the overlay is visible. 33 ms is deliberately slower than the
 * record's own ~45 FPS: this strip is behind a heavy dark gradient and mostly
 * text, so the eye cannot follow it closely, and every tick costs an LVGL
 * redraw of the strip. Fast enough that the art is not visibly frozen, slow
 * enough that it does not fight the render loop. */
static void meta_strip_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    if (strip_buf == NULL || strip_canvas == NULL) return;
    if (Vinyl_Record_GetStrip((uint16_t *)strip_buf, META_SCRIM_H)) {
        /* Only the strip's own area. Invalidating meta_layer would mark the
         * full 480x480 dirty and repaint rows the record no longer covers —
         * which is exactly the black-box artifact this is meant to avoid.
         * LVGL redraws the scrim and labels above it automatically, because
         * they overlap the invalidated area. */
        lv_obj_invalidate(strip_canvas);
    }
}

static void meta_hidden_cb(lv_anim_t *a)
{
    LV_UNUSED(a);
    lv_obj_add_flag(meta_layer, LV_OBJ_FLAG_HIDDEN);
    if (strip_timer) {
        lv_timer_del(strip_timer);
        strip_timer = NULL;
    }
    /* Only now is the strip really free — releasing it when the fade STARTS
     * would let the record paint over text that is still visible. */
    Vinyl_Record_SetBottomReserve(0);
}

static void meta_set_shown(bool shown)
{
    if (shown) {
        lv_obj_clear_flag(meta_layer, LV_OBJ_FLAG_HIDDEN);
        /* Claim the strip and paint the first frame of artwork into it BEFORE
         * the fade starts, so the scrim never blends against an empty buffer
         * even for one frame. */
        Vinyl_Record_SetBottomReserve(META_RESERVE_ROWS);
        meta_strip_timer_cb(NULL);
        if (strip_timer == NULL) {
            strip_timer = lv_timer_create(meta_strip_timer_cb, 33, NULL);
        }
    }
    /* Kill any anims in flight first — a reveal landing mid-hide otherwise
     * starts from a half-faded value and the motion stutters. */
    lv_anim_del(meta_layer, meta_opa_exec_cb);
    lv_anim_del(meta_layer, meta_ty_exec_cb);
    lv_anim_del(meta_layer, meta_reveal_exec_cb);

    /* A bare opacity ramp reads as cheap however it is eased. The refinement
     * is fade + rise: the block drifts up ~18 px while fading in and settles,
     * then sinks away on the fade out. If the block is fully hidden, start the
     * rise from the bottom; mid-fade interrupts continue from where they are. */
    /* Read the state off a child, since that is what the animations drive. */
    lv_coord_t ty_now = title_label
                      ? lv_obj_get_style_translate_y(title_label, 0) : 0;
    const lv_opa_t opa_now = title_label
                           ? lv_obj_get_style_opa(title_label, 0) : LV_OPA_TRANSP;
    if (shown && opa_now == LV_OPA_TRANSP) {
        ty_now = META_RISE_PX;
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, meta_layer);
    lv_anim_set_exec_cb(&a, meta_opa_exec_cb);
    lv_anim_set_values(&a, opa_now, shown ? LV_OPA_COVER : LV_OPA_TRANSP);
    lv_anim_set_time(&a, shown ? 380 : VINYL_META_FADE_MS);
    lv_anim_set_path_cb(&a, shown ? lv_anim_path_ease_out : lv_anim_path_ease_in);
    if (!shown) {
        /* Hand the strip back to the record once the text has actually gone. */
        lv_anim_set_ready_cb(&a, meta_hidden_cb);
    }
    lv_anim_start(&a);

    lv_anim_t m;
    lv_anim_init(&m);
    lv_anim_set_var(&m, meta_layer);
    lv_anim_set_exec_cb(&m, meta_ty_exec_cb);
    lv_anim_set_values(&m, ty_now, shown ? 0 : META_RISE_PX);
    lv_anim_set_time(&m, shown ? 380 : VINYL_META_FADE_MS);
    lv_anim_set_path_cb(&m, shown ? lv_anim_path_ease_out : lv_anim_path_ease_in);
    lv_anim_start(&m);

    /* The shadow extends up from the bottom edge as the text arrives, and
     * retracts as it leaves. Slightly slower than the fade on the way in so the
     * darkening trails the text rather than racing ahead of it — the band
     * should feel like it is following the words up. */
    const lv_coord_t h_now = scrim_canvas
        ? (lv_coord_t)(META_SCRIM_H - lv_obj_get_style_translate_y(scrim_canvas, 0))
        : 0;
    lv_anim_t g;
    lv_anim_init(&g);
    lv_anim_set_var(&g, meta_layer);
    lv_anim_set_exec_cb(&g, meta_reveal_exec_cb);
    lv_anim_set_values(&g, h_now, shown ? META_SCRIM_H : 0);
    lv_anim_set_time(&g, shown ? 460 : VINYL_META_FADE_MS);
    lv_anim_set_path_cb(&g, shown ? lv_anim_path_ease_out : lv_anim_path_ease_in);
    lv_anim_start(&g);
}

static void meta_hide_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    meta_set_shown(false);
    meta_timer = NULL;
}

/* Tap reveals the track name; horizontal swipe asks the PC to change track.
 * The display never changes track itself — it sends the command and waits to be
 * told what is playing, so the panel can never disagree with the PC. */
static void screen_event_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) return;

    if (code == LV_EVENT_PRESSED) {
        lv_indev_get_point(indev, &press_point);
        return;
    }
    if (code != LV_EVENT_RELEASED) return;

    lv_point_t up;
    lv_indev_get_point(indev, &up);
    const lv_coord_t dx = up.x - press_point.x;
    const lv_coord_t dy = up.y - press_point.y;
    const lv_coord_t adx = LV_ABS(dx);
    const lv_coord_t ady = LV_ABS(dy);

    /* Horizontal intent only: ignore drags that are mostly vertical. */
    if (adx > VINYL_SWIPE_MIN_PX && adx > ady) {
        if (cmd_cb) cmd_cb(dx > 0 ? VINYL_CMD_PREV : VINYL_CMD_NEXT);
        return;
    }
    if (adx < VINYL_TAP_MAX_PX && ady < VINYL_TAP_MAX_PX) {
        /* Tapping while the name is up dismisses it, so metadata is never stuck
         * waiting out a timer. */
        if (meta_timer) {
            lv_timer_del(meta_timer);
            meta_timer = NULL;
            meta_set_shown(false);
        } else {
            Vinyl_UI_RevealMetadata();
        }
    }
}

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

void Vinyl_UI_Init(void)
{
    scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    build_disc();
    build_ring();
    build_meta();

    /* The whole panel is the touch target. */
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, screen_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, screen_event_cb, LV_EVENT_RELEASED, NULL);

    /* build_disc() returns early if PSRAM could not supply the canvas; without
     * it there is no art source to bake into, and every path below would deref
     * null. The ring and metadata are already built and stay usable. */
    if (art_canvas == NULL) {
        ESP_LOGE(VINYL_TAG, "disc unavailable — UI running without artwork");
        return;
    }

    /* Paused by default — nothing is playing yet. The render task owns the
     * angle; this flag is the only thing gating it. */
    spin_running = false;

    memset(&last_track, 0, sizeof(last_track));

    ESP_LOGI(VINYL_TAG, "UI built: %dpx full-bleed disc, ring flush at r=%d",
             VINYL_DISC_D, VINYL_RING_R);
}

void Vinyl_UI_SetCommandHandler(vinyl_cmd_cb_t cb)
{
    cmd_cb = cb;
}

void Vinyl_UI_RevealMetadata(void)
{
    meta_set_shown(true);
    if (meta_timer) lv_timer_del(meta_timer);
    meta_timer = lv_timer_create(meta_hide_timer_cb, VINYL_META_DWELL_MS, NULL);
    lv_timer_set_repeat_count(meta_timer, 1);
}

void Vinyl_UI_SetPlaying(bool playing)
{
    last_track.playing = playing;

    /* Just a flag now. The render task polls Vinyl_UI_IsPlaying() and advances
     * its own angle off the wall clock, so pausing simply stops the angle
     * advancing — the record halts exactly where it is, and resuming continues
     * from there with no snap back to zero. */
    spin_running = playing;
}

bool Vinyl_UI_IsPlaying(void)
{
    return spin_running;
}

void Vinyl_UI_SetPosition(uint32_t position_ms, uint32_t duration_ms)
{
    last_track.position_ms = position_ms;
    last_track.duration_ms = duration_ms;

    if (duration_ms == 0) {
        lv_arc_set_value(progress_ring, 0);
        return;
    }
    if (position_ms > duration_ms) position_ms = duration_ms;

    /* 64-bit intermediate: position_ms * 1000 overflows uint32 past ~72 minutes. */
    const uint32_t permille = (uint32_t)(((uint64_t)position_ms * 1000) / duration_ms);

    /* Only touch the widget when the drawn value actually changes.
     *
     * Position arrives several times a second (the helper heartbeats at 1 Hz,
     * the self-test at 4 Hz), and lv_arc_set_value invalidates the full
     * 480x480 arc bounding box every call. That forces LVGL into a redraw and
     * a flush, which then contends with the record's own panel writes through
     * the mutex — measured as frame times swinging from 21 ms to 43 ms while
     * the render stages themselves stayed flat. At 1000 permille over a
     * typical track a real change is a few times a second at most. */
    if ((int32_t)permille == lv_arc_get_value(progress_ring)) return;
    lv_arc_set_value(progress_ring, (int16_t)permille);
}

void Vinyl_UI_SetTrack(const vinyl_track_t *track)
{
    if (track == NULL) return;

    bool changed = false;

    if (strncmp(track->title, last_track.title, sizeof(last_track.title)) != 0) {
        lv_label_set_text(title_label, track->title);
        strncpy(last_track.title, track->title, sizeof(last_track.title) - 1);
        last_track.title[sizeof(last_track.title) - 1] = '\0';
        changed = true;
    }

    if (strncmp(track->artist, last_track.artist, sizeof(last_track.artist)) != 0) {
        lv_label_set_text(artist_label, track->artist);
        strncpy(last_track.artist, track->artist, sizeof(last_track.artist) - 1);
        last_track.artist[sizeof(last_track.artist) - 1] = '\0';
        changed = true;
    }

    Vinyl_UI_SetPosition(track->position_ms, track->duration_ms);
    Vinyl_UI_SetPlaying(track->playing);

    /* A new title or artist is a track change: show the name, then clear.
     *
     * Revealed immediately, not deferred behind the art bake. The deferral
     * existed because the bake used to be an expensive per-pixel pass with a
     * Newton sqrt that starved the animator; it is now two span fills per row,
     * and waiting for it meant the track name appeared a beat after the track
     * changed — the metadata is the one thing that should feel instant. */
    if (changed) {
        Vinyl_UI_RevealMetadata();
    }
}

void Vinyl_UI_SetAlbumArt(const uint8_t *rgb565, size_t len)
{
    if (art_buf == NULL || rgb565 == NULL) return;

    if (len != VINYL_ART_BYTES) {
        ESP_LOGW(VINYL_TAG, "art size %u B, expected %u B — ignoring",
                 (unsigned)len, (unsigned)VINYL_ART_BYTES);
        return;
    }

    /* The PC sends exactly the canvas format (RGB565 LE, LV_COLOR_DEPTH 16), so
     * this is a straight copy — no per-pixel conversion, per decision #3.
     *
     * Straight into art_buf and straight into the bake. The staging buffer and
     * its crossfade are gone: they animated art_canvas, which has been HIDDEN
     * since the record took over drawing the disc, so the fades cost LVGL work
     * every track change and changed nothing on screen — while delaying the
     * metadata reveal behind 320 ms of fade plus the whole bake.
     *
     * The visible crossfade now belongs to the record (Vinyl_Record_SetArt),
     * which is what actually draws the disc. */
    memcpy(art_buf, rgb565, VINYL_ART_BYTES);
    have_art = true;
    bake_start();
}

void Vinyl_UI_ClearAlbumArt(void)
{
    if (art_buf == NULL || !have_art) return;
    fill_placeholder();          /* plain black record, then the round mask */
}
