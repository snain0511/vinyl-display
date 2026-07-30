#include "Vinyl_UI.h"
#include "Vinyl_Frames.h"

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
#define VIGNETTE_FLOOR  0     /* centre untouched — on hardware, any floor dim
                                 read as a grey wash over the art, not vinyl */
#define VIGNETTE_MAX    252   /* effectively black AT the rim — 235 left an 8%
                                 step where the disc met the bezel */
#define VIGNETTE_START  160   /* dead flat inside this radius — the whole ramp
                                 lives in the outer third of the disc */

/**********************
 *  STATIC VARIABLES
 **********************/
static lv_obj_t *scr;
static lv_obj_t *disc;            /* rotating: holds the art canvas */
static lv_obj_t *art_canvas;
/* Displays the pre-rendered rotation frames, scaled up to the disc. Sits over
 * the canvas, which becomes the off-screen source the frames are built from. */
static lv_obj_t *spin_img;
static const lv_img_dsc_t *last_frame;
static lv_obj_t *sheen;           /* fixed highlight, must NOT rotate */
static lv_obj_t *spindle;
static lv_obj_t *ring_shadow;
static lv_obj_t *progress_ring;
static lv_obj_t *meta_layer;      /* scrim + text, fades in and out */
static lv_obj_t *title_label;
static lv_obj_t *artist_label;

static lv_anim_t     spin_anim;
static lv_timer_t   *meta_timer;
static bool          spin_running;
static vinyl_cmd_cb_t cmd_cb;

/* PSRAM-backed canvas for the disc art. Allocated once at init and reused for
 * every track, so a track change never hits the allocator. */
static lv_color_t *art_buf;
static bool        have_art;

/* Incoming art parks here while the old art fades out — the swap happens only
 * once the canvas is invisible, so a track change is a true crossfade:
 * old art eases to black, new art dissolves in. */
static lv_color_t *art_staging;
static bool        staged_clear;   /* pending transition is to the placeholder */

/* Incremental treatment bake: which row the band walker has reached. */
static lv_timer_t *bake_timer;
static int         bake_y;
static bool        meta_reveal_deferred;

/* Per-pixel-alpha gradient strip behind the track text (PSRAM, built once). */
static uint8_t    *scrim_buf;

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
static void spin_exec_cb(void *obj, int32_t angle);
static void meta_hide_timer_cb(lv_timer_t *t);
static void screen_event_cb(lv_event_t *e);
static void build_disc(void);
static void build_ring(void);
static void build_meta(void);
static void build_darken_lut(void);
static void bake_band(int y_start, int y_end);
static void bake_start(void);
static void art_fade_to(lv_opa_t target);
static void fill_placeholder(void);
static void meta_set_shown(bool shown);

/**********************
 *   STATIC FUNCTIONS
 **********************/

/* LVGL transform angles are in 0.1 degree units. */
/* Advance the spin by swapping to a pre-rendered frame.
 *
 * No rotation happens here — lv_img_set_angle re-samples the whole 480 px
 * bitmap on every call, which is PSRAM-bandwidth bound and was the entire
 * cause of the jagged spin. Pointing the image at an already-rotated sprite is
 * a bulk sequential blit instead, so cost is O(1) in the artwork.
 *
 * Falls back to live rotation only if the frame cache could not be allocated. */
static void spin_exec_cb(void *obj, int32_t angle)
{
    const uint32_t step = ((uint32_t)(angle % 3600) * VINYL_FRAME_COUNT) / 3600;
    const lv_img_dsc_t *frame = Vinyl_Frames_Get(step);

    if (frame != NULL) {
        if (frame != last_frame) {
            lv_img_set_src(spin_img, frame);
            last_frame = frame;
        }
        return;
    }
    lv_img_set_angle((lv_obj_t *)obj, (int16_t)(angle % 3600));
}

/* Per-radius KEEP factor (16-bit, 65535 = untouched), computed once at init.
 * Indexed at QUARTER-pixel radius resolution: an integer-radius table
 * quantised the gradient into whole-pixel rings before dithering could help.
 * 16 bits because an 8-bit factor re-quantised the ramp to 256 levels before
 * the dither ran — the factor must be finer than anything the dither hides. */
static uint16_t keep_lut[VINYL_CENTER * 4 + 8];

static void build_darken_lut(void)
{
    const int r_outer = VINYL_ART_D / 2;

    /* Flat centre, smoothstep ramp to the rim. Two hardware lessons baked in:
     * ramping across the whole radius turned RGB565's coarse quantisation into
     * visible concentric rings near the centre (where the eye lingers), and a
     * cubed ramp had an abrupt perceptual onset. Inside VIGNETTE_START the
     * darkening is a single constant — zero steps, zero rings. Outside it,
     * smoothstep (3t² − 2t³) eases in and out of the ramp so neither end has a
     * visible seam. The remaining quantisation steps are hidden by ordered
     * dithering in bake_band(). */
    /* Full float at init — 968 entries, once. Smootherstep (6t^5-15t^4+10t^3)
     * has zero first and second derivative at both ends, so neither the onset
     * nor the rim landing has a perceptible knee. The result is stored as a
     * 16-bit keep factor so the curve carries ~7 bits more precision than the
     * panel — the bake's dither, not this table, decides the final bits. */
    const int start4 = VIGNETTE_START * 4;
    const int outer4 = r_outer * 4;
    for (int d4 = 0; d4 <= outer4 + 4; d4++) {
        float v = (float)VIGNETTE_FLOOR;
        if (d4 > start4) {
            float t = (float)(d4 - start4) / (float)(outer4 - start4);
            if (t > 1.0f) t = 1.0f;
            const float s = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
            v = (float)VIGNETTE_FLOOR +
                s * (float)(VIGNETTE_MAX - VIGNETTE_FLOOR);
        }
        if (v > 255.0f) v = 255.0f;
        keep_lut[d4] = (uint16_t)((1.0f - v / 255.0f) * 65535.0f + 0.5f);
    }

    /* No grooves. Every strength tried on hardware read as concentric ring
     * artifacts over the art rather than as vinyl texture — the vignette and
     * the spin carry the record identity on their own. */
}

/* Bake one horizontal band of the treatment into the art buffer.
 *
 * Split into bands so a track change never blocks the LVGL thread: ~230k pixel
 * ops in one go is a visible stall right when the art swaps, which is exactly
 * when the UI should look smoothest. The caller walks the disc a band at a time
 * from an lv_timer, so rendering keeps running in between.
 *
 * LVGL's canvas API has no blend-a-pixel call, so this writes the buffer
 * directly. */
static void bake_band(int y_start, int y_end)
{
    if (art_buf == NULL) return;

    const int cx = VINYL_ART_D / 2;
    const int cy = VINYL_ART_D / 2;
    const int r_outer = VINYL_ART_D / 2;
    const int r2_outer = r_outer * r_outer;

    if (y_end > VINYL_ART_D) y_end = VINYL_ART_D;

    /* Straightforward per-pixel pass. An earlier version tracked the radius
     * incrementally and mirrored across the centre column to save work; it
     * drifted and double-darkened the mirrored half, which showed on hardware as
     * concentric banding and an inverted vignette. Correctness first — this is
     * still only a few ms per band. */
    for (int y = y_start; y < y_end; y++) {
        const int dy = y - cy;
        const int dy2 = dy * dy;
        lv_color_t *row = &art_buf[(size_t)y * VINYL_ART_D];

        for (int x = 0; x < VINYL_ART_D; x++) {
            const int dx = x - cx;
            const int d2 = dx * dx + dy2;

            /* Outside the disc: hard black, so the square buffer reads round. */
            if (d2 > r2_outer) {
                row[x] = COL_BG;
                continue;
            }

            /* Integer sqrt at quarter-pixel precision: sqrt(d2 * 16) gives the
             * radius in 0.25 px units, matching the finer LUT. Newton, no float. */
            int d4 = 0;
            const int d2_16 = d2 * 16;
            if (d2_16 > 0) {
                d4 = r_outer * 4;
                for (int k = 0; k < 8; k++) d4 = (d4 + d2_16 / d4) / 2;
                while (d4 * d4 > d2_16) d4--;
                while ((d4 + 1) * (d4 + 1) <= d2_16) d4++;
            }

            /* Full-precision darken, dithered at the repack — the browser-
             * mockup pipeline, ported. lv_color_mix's fast RGB565 path crushes
             * the mix amount itself to 5 bits, which quantised the ramp into
             * rings no matter how fine the LUT was. Instead: expand 565 to
             * 8-bit per channel, scale by the continuous vignette factor, then
             * apply the Bayer threshold exactly where the low bits are dropped
             * going back to 565. Each channel is dithered at its own LSB. */
            /* Every disc pixel takes the identical path — even where darkening
             * is zero. Skipping the flat zone once traced a half-LSB bias
             * circle at the flat/ramp boundary; uniform bias is invisible bias.
             *
             * Precision discipline, end to end: expand 565 -> 8 bit, multiply
             * by the 16-bit keep factor, and carry the product at 8 fractional
             * bits all the way to the ONE quantisation, where the full 6-bit
             * Bayer threshold participates in the bit-drop. Nothing upstream
             * of that drop is coarser than the panel's own LSB. */
            const uint32_t k = keep_lut[d4];               /* 0..65535 */
            const uint16_t raw = row[x].full;

            uint32_t r8 = ((raw >> 11) & 0x1F) << 3;  r8 |= r8 >> 5;
            uint32_t g8 = ((raw >> 5)  & 0x3F) << 2;  g8 |= g8 >> 6;
            uint32_t b8 = ( raw        & 0x1F) << 3;  b8 |= b8 >> 5;

            const uint32_t th4 = (uint32_t)bayer8[y & 7][x & 7] << 2; /* 0..252 */

            const uint32_t rv = (r8 * k) >> 8;             /* value * 256 */
            const uint32_t gv = (g8 * k) >> 8;
            const uint32_t bv = (b8 * k) >> 8;

            uint32_t r5 = ((rv * 31) / 255 + th4) >> 8;    /* one dithered drop */
            uint32_t g6 = ((gv * 63) / 255 + th4) >> 8;
            uint32_t b5 = ((bv * 31) / 255 + th4) >> 8;
            if (r5 > 31) r5 = 31;
            if (g6 > 63) g6 = 63;
            if (b5 > 31) b5 = 31;

            row[x].full = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
        }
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
#define BAKE_BAND_H     16
#define BAKE_PERIOD_MS  5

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
         * the rotation live. Box-filter down to the source sprite size: the
         * rotation upscales it back, and sampling a smaller source is what
         * keeps the per-frame cost inside the panel's bandwidth. */
        if (Vinyl_Record_Ready()) {
            static uint16_t *small;
            if (small == NULL) {
                small = heap_caps_malloc(
                    (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2,
                    MALLOC_CAP_SPIRAM);
            }
            if (small != NULL) {
                const int ratio = VINYL_ART_D / VINYL_RECORD_SRC_D;   /* 2 */
                for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
                    const lv_color_t *r0 = &art_buf[(size_t)(y * ratio) * VINYL_ART_D];
                    const lv_color_t *r1 = &art_buf[(size_t)(y * ratio + 1) * VINYL_ART_D];
                    for (int x = 0; x < VINYL_RECORD_SRC_D; x++) {
                        const int sx = x * ratio;
                        /* Average the 2x2 block in 565 space, per channel. */
                        const uint16_t a = r0[sx].full,     b = r0[sx + 1].full;
                        const uint16_t c = r1[sx].full,     d = r1[sx + 1].full;
                        const uint16_t rr = (((a >> 11) & 0x1F) + ((b >> 11) & 0x1F)
                                           + ((c >> 11) & 0x1F) + ((d >> 11) & 0x1F)) >> 2;
                        const uint16_t gg = (((a >> 5) & 0x3F) + ((b >> 5) & 0x3F)
                                           + ((c >> 5) & 0x3F) + ((d >> 5) & 0x3F)) >> 2;
                        const uint16_t bb = ((a & 0x1F) + (b & 0x1F)
                                           + (c & 0x1F) + (d & 0x1F)) >> 2;
                        small[y * VINYL_RECORD_SRC_D + x] =
                            (uint16_t)((rr << 11) | (gg << 5) | bb);
                    }
                }
                Vinyl_Record_SetArt(small);
            }
        }
        /* Fade the finished disc back up — the art swap is hidden behind this,
         * so a track change reads as a dissolve rather than a cut. */
        art_fade_to(LV_OPA_COVER);
        /* Any metadata reveal deferred at track change runs now, with the bake
         * finished and the whole loop free for the animation. */
        if (meta_reveal_deferred) {
            meta_reveal_deferred = false;
            Vinyl_UI_RevealMetadata();
        }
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

static void art_fade_exec_cb(void *obj, int32_t opa)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)opa, 0);
}

static void art_fade_to(lv_opa_t target)
{
    lv_anim_del(art_canvas, art_fade_exec_cb);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, art_canvas);
    lv_anim_set_exec_cb(&a, art_fade_exec_cb);
    lv_anim_set_values(&a, lv_obj_get_style_opa(art_canvas, 0), target);
    lv_anim_set_time(&a, VINYL_ART_FADE_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

/* Fade-out has landed: the canvas is invisible, so swap the buffer and bake.
 * The bake's completion fades the finished disc back in. */
static void art_staged_ready_cb(lv_anim_t *a)
{
    LV_UNUSED(a);
    if (staged_clear) {
        for (size_t i = 0; i < VINYL_ART_PX; i++) art_buf[i] = COL_VINYL;
        have_art = false;
    } else {
        memcpy(art_buf, art_staging, VINYL_ART_BYTES);
        have_art = true;
    }
    bake_start();
}

/* Begin a crossfade to whatever is staged. The old art eases down to black
 * first — an instant cut to transparent was the one hard edge left in the
 * track transition. If the canvas is already invisible, apply immediately. */
static void art_begin_transition(void)
{
    lv_anim_del(art_canvas, art_fade_exec_cb);

    if (lv_obj_get_style_opa(art_canvas, 0) == LV_OPA_TRANSP) {
        art_staged_ready_cb(NULL);
        return;
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, art_canvas);
    lv_anim_set_exec_cb(&a, art_fade_exec_cb);
    lv_anim_set_values(&a, lv_obj_get_style_opa(art_canvas, 0), LV_OPA_TRANSP);
    lv_anim_set_time(&a, 260);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_ready_cb(&a, art_staged_ready_cb);
    lv_anim_start(&a);
}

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

    /* Staging for incoming art, so a track change can fade the old art out
     * before the buffer swap instead of cutting. */
    art_staging = heap_caps_malloc(VINYL_ART_BYTES, MALLOC_CAP_SPIRAM);
    if (art_staging == NULL) {
        ESP_LOGW(VINYL_TAG, "no PSRAM for staging — track changes will cut");
    }

    art_canvas = lv_canvas_create(disc);
    lv_canvas_set_buffer(art_canvas, art_buf, VINYL_ART_D, VINYL_ART_D,
                         LV_IMG_CF_TRUE_COLOR);
    lv_obj_center(art_canvas);
    lv_img_set_pivot(art_canvas, VINYL_ART_D / 2, VINYL_ART_D / 2);

    /* The canvas is now only the SOURCE the rotation frames are rendered from —
     * it is never shown. What the user sees is spin_img below. */
    lv_obj_add_flag(art_canvas, LV_OBJ_FLAG_HIDDEN);

    /* Displays pre-rendered frames, zoomed from the 240 px sprite up to the
     * 480 px disc. lv_img zoom is a cheap scaled blit, not a resample of
     * arbitrary geometry, so it stays within the panel's bandwidth. */
    spin_img = lv_img_create(disc);
    lv_obj_center(spin_img);
    lv_img_set_zoom(spin_img, (256 * VINYL_DISC_D) / VINYL_FRAME_D);
    lv_img_set_antialias(spin_img, false);
    lv_obj_clear_flag(spin_img, LV_OBJ_FLAG_CLICKABLE);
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

    spindle = lv_obj_create(scr);
    lv_obj_remove_style_all(spindle);
    lv_obj_set_size(spindle, VINYL_SPINDLE_D, VINYL_SPINDLE_D);
    lv_obj_center(spindle);
    lv_obj_clear_flag(spindle, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(spindle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(spindle, COL_BG, 0);
    lv_obj_set_style_bg_opa(spindle, LV_OPA_COVER, 0);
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

static void build_meta(void)
{
    /* Overlay holding the scrim and both labels, faded as a unit. */
    meta_layer = lv_obj_create(scr);
    lv_obj_remove_style_all(meta_layer);
    lv_obj_set_size(meta_layer, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(meta_layer);
    lv_obj_clear_flag(meta_layer, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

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
    const int scrim_w = VINYL_DISC_D;
    const int scrim_h = 116;
    scrim_buf = heap_caps_malloc((size_t)scrim_w * scrim_h * 3, MALLOC_CAP_SPIRAM);
    if (scrim_buf != NULL) {
        uint8_t *p = scrim_buf;
        for (int y = 0; y < scrim_h; y++) {
            /* 0 at the top of the strip -> opaque at the bottom edge.
             * Smootherstep for a zero-slope onset, then gamma 1.7 to keep the
             * whisper zone SHORT: rows hovering at alpha 1..7 are the ones the
             * blend crush and dither turn into a visible speckle veil with a
             * straight top edge. Init-time float is fine — 160 rows, once. */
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
        lv_obj_t *scrim = lv_canvas_create(meta_layer);
        lv_canvas_set_buffer(scrim, scrim_buf, scrim_w, scrim_h,
                             LV_IMG_CF_TRUE_COLOR_ALPHA);
        lv_obj_align(scrim, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_clear_flag(scrim, LV_OBJ_FLAG_CLICKABLE);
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

    /* Start hidden: the record is clean until something changes. */
    lv_obj_set_style_opa(meta_layer, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(meta_layer, LV_OBJ_FLAG_HIDDEN);
}

/* Wrappers with the exec-callback signature. Casting the 3-arg style setters
 * directly would be a mismatched function-pointer call. */
static void meta_opa_exec_cb(void *obj, int32_t opa)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)opa, 0);
}

static void meta_ty_exec_cb(void *obj, int32_t ty)
{
    lv_obj_set_style_translate_y((lv_obj_t *)obj, (lv_coord_t)ty, 0);
}

/* How far the text block rises as it appears. Enough to register as motion,
 * small enough that the scrim's own travel stays below the panel edge. */
#define META_RISE_PX    18

static void meta_set_shown(bool shown)
{
    if (shown) {
        lv_obj_clear_flag(meta_layer, LV_OBJ_FLAG_HIDDEN);
    }
    /* Kill any anims in flight first — a reveal landing mid-hide otherwise
     * starts from a half-faded value and the motion stutters. */
    lv_anim_del(meta_layer, meta_opa_exec_cb);
    lv_anim_del(meta_layer, meta_ty_exec_cb);

    /* A bare opacity ramp reads as cheap however it is eased. The refinement
     * is fade + rise: the block drifts up ~18 px while fading in and settles,
     * then sinks away on the fade out. If the block is fully hidden, start the
     * rise from the bottom; mid-fade interrupts continue from where they are. */
    lv_coord_t ty_now = lv_obj_get_style_translate_y(meta_layer, 0);
    if (shown && lv_obj_get_style_opa(meta_layer, 0) == LV_OPA_TRANSP) {
        ty_now = META_RISE_PX;
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, meta_layer);
    lv_anim_set_exec_cb(&a, meta_opa_exec_cb);
    lv_anim_set_values(&a, lv_obj_get_style_opa(meta_layer, 0),
                       shown ? LV_OPA_COVER : LV_OPA_TRANSP);
    lv_anim_set_time(&a, shown ? 380 : VINYL_META_FADE_MS);
    lv_anim_set_path_cb(&a, shown ? lv_anim_path_ease_out : lv_anim_path_ease_in);
    lv_anim_start(&a);

    lv_anim_t m;
    lv_anim_init(&m);
    lv_anim_set_var(&m, meta_layer);
    lv_anim_set_exec_cb(&m, meta_ty_exec_cb);
    lv_anim_set_values(&m, ty_now, shown ? 0 : META_RISE_PX);
    lv_anim_set_time(&m, shown ? 380 : VINYL_META_FADE_MS);
    lv_anim_set_path_cb(&m, shown ? lv_anim_path_ease_out : lv_anim_path_ease_in);
    lv_anim_start(&m);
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

    build_darken_lut();   /* before build_disc: the placeholder bake reads it */
    if (!Vinyl_Frames_Init()) {
        ESP_LOGW(VINYL_TAG, "frame cache unavailable — live rotation fallback");
    }
    build_disc();
    build_ring();
    build_meta();

    /* The whole panel is the touch target. */
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, screen_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, screen_event_cb, LV_EVENT_RELEASED, NULL);

    /* One continuous rotation, looped. Driving the angle from an animation
     * rather than per-frame code keeps the spin independent of how often
     * metadata arrives. Paused by default — nothing is playing yet. */
    /* build_disc() returns early if PSRAM could not supply the canvas; without
     * it there is nothing to animate and every path below would deref null. */
    if (art_canvas == NULL) {
        ESP_LOGE(VINYL_TAG, "disc unavailable — UI running without artwork");
        return;
    }

    lv_anim_init(&spin_anim);
    lv_anim_set_var(&spin_anim, art_canvas);   /* the image, not its container */
    lv_anim_set_exec_cb(&spin_anim, spin_exec_cb);
    lv_anim_set_values(&spin_anim, 0, 3600);                       /* 0.1 deg units */
    lv_anim_set_time(&spin_anim, 360000 / VINYL_SPIN_DEG_PER_S);   /* ms per revolution */
    lv_anim_set_repeat_count(&spin_anim, LV_ANIM_REPEAT_INFINITE);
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

    if (playing) {
        /* Re-arm unconditionally rather than early-returning when the flag says
         * we are already spinning. The flag and reality can diverge: any
         * lv_anim_del touching this object, or an animation that finished
         * without repeating, leaves spin_running true with nothing animating —
         * and the disc then sits still forever. Starting from the CURRENT angle
         * keeps the re-arm invisible.
         *
         * lv_anim_start replaces an existing animation on the same var/cb pair,
         * so this cannot stack. */
        const int32_t angle = lv_img_get_angle(art_canvas);
        lv_anim_set_values(&spin_anim, angle, angle + 3600);
        lv_anim_start(&spin_anim);
    } else if (spin_running) {
        /* Stop leaves the current angle in place — the record halts where it is
         * rather than snapping back to zero. */
        lv_anim_del(art_canvas, spin_exec_cb);
    }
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
     * If art for the same change is still baking, defer the reveal until it
     * lands — starting a fade while the bake owns the loop is what made the
     * animation stutter. */
    if (changed) {
        if (bake_timer != NULL) meta_reveal_deferred = true;
        else Vinyl_UI_RevealMetadata();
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
     * Park it in staging and crossfade: the old art eases out, the swap and
     * bake happen while the canvas is invisible, the new art dissolves in.
     * The disc keeps spinning throughout. */
    if (art_staging == NULL) {
        /* No staging memory: fall back to the old cut-then-dissolve. */
        lv_obj_set_style_opa(art_canvas, LV_OPA_TRANSP, 0);
        memcpy(art_buf, rgb565, VINYL_ART_BYTES);
        have_art = true;
        bake_start();
        return;
    }
    memcpy(art_staging, rgb565, VINYL_ART_BYTES);
    staged_clear = false;
    art_begin_transition();
}

void Vinyl_UI_ClearAlbumArt(void)
{
    if (art_buf == NULL || !have_art) return;
    staged_clear = true;
    art_begin_transition();
}
