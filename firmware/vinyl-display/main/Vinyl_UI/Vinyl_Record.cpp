/* Live anti-aliased record rotation via LovyanGFX (M5GFX distribution).
 *
 * Replaces both LVGL's canvas rotation and the pre-rendered frame cache:
 *
 *   - LVGL's lv_img_set_angle resamples the full 480 px bitmap through the
 *     widget/invalidation pipeline every frame. PSRAM-bandwidth bound, and the
 *     spin arrived in visible jumps at any tuning.
 *   - The frame cache fixed the stutter but quantised rotation to whatever
 *     fits in PSRAM (72 frames = 5 degree steps), and 360 frames does not fit
 *     by an order of magnitude.
 *
 * LGFX_Sprite::pushRotateZoomWithAA rotates at arbitrary angle in one pass with
 * anti-aliasing, writing straight into the panel's framebuffer with no widget
 * layer in between. That is what makes true 1-degree (and finer) rotation
 * affordable here.
 *
 * The panel itself is NOT initialised by LovyanGFX: this board's ST7701 reset
 * and CS lines hang off a TCA9554 I2C expander, which Bus_RGB cannot drive.
 * Waveshare's proven SPI init sequence still runs (see ST7701S.c), and this
 * file attaches to the already-configured esp_lcd panel handle for drawing.
 *
 * ── Why this file owns the disc pixels ──────────────────────────────────────
 * The record is opaque and covers the whole disc, so it would erase any LVGL
 * widget drawn underneath it 60 times a second. Rather than fight over z-order,
 * everything that sits ON the disc (the spindle) is composited into the sprite
 * here, and LVGL is left owning only the pixels this file never touches: the
 * progress ring at the rim and the metadata overlay. See Vinyl_Panel_Lock.
 */

#include "Vinyl_Record.h"
#include "Vinyl_Panel.h"

#include <cstring>
#include <cmath>
#include <M5GFX.h>
#include <lgfx/v1/LGFX_Sprite.hpp>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_lcd_panel_ops.h"

static const char *REC_TAG = "VinylRecord";

extern "C" esp_lcd_panel_handle_t panel_handle;   /* from ST7701S.c */

namespace {

/* Source sprite: the treated album art, square, kept in PSRAM. Rotation reads
 * from here every frame — LovyanGFX's inner loop handles the sampling. */
lgfx::LGFX_Sprite *src_sprite = nullptr;

/* Destination band: a horizontal slice of the disc, in INTERNAL SRAM.
 *
 * The obvious design is one full 480x480 destination sprite, but at RGB565
 * that is 450 KB and only PSRAM can hold it — and then every frame walks it
 * three times (clear, rotate, push) across the slow bus. Measured on hardware
 * that came to 12 ms + 20 ms + 20 ms, i.e. ~15 FPS, with all three stages
 * bus-bound rather than CPU-bound.
 *
 * Rendering a band at a time moves the destination into internal SRAM, where
 * the clear and the rotate's read-modify-write cost almost nothing. The only
 * PSRAM traffic left is reading the source art. The band is pushed to the
 * panel as soon as it is composited, so the DMA overlaps the next band's
 * rotation instead of waiting for a whole frame. */
lgfx::LGFX_Sprite *band_sprite = nullptr;

bool  ready = false;
bool  has_art = false;
float current_angle = 0.0f;

/* Rows at the bottom of the panel the record must not touch — see
 * Vinyl_Record_SetBottomReserve. Written from the LVGL thread, read from the
 * render task; a plain int is fine, since a torn read cannot happen on a
 * 32-bit aligned word and a frame late either way is invisible. */
volatile int bottom_reserve = 0;

/* ── Vignette ───────────────────────────────────────────────────────────────
 *
 * A per-radius KEEP factor, applied to every pixel as it is written. The disc
 * is centred and the vignette is radially symmetric, which means it does not
 * rotate with the artwork — so it does NOT belong in the source bitmap. Baking
 * it into the art (the old approach) meant it had to survive the resample down
 * to the source sprite, and it silently did not.
 *
 * Applied here instead, in the rotation's own write loop: it costs one table
 * lookup and three multiplies per pixel on data already in registers, and it
 * is exact regardless of source resolution.
 *
 * 5 bits of index per unit radius (r << 5) so the ramp is finer than the eye
 * or the 565 quantiser can resolve — an integer-radius table produced visible
 * concentric steps, which is the artifact this whole pipeline exists to avoid.
 */
/* One entry per r2/VIG_R2_STEP, as a POWER OF TWO so the index is a shift.
 *
 * A divide here was measured at ~34 ms/frame for the vignette pass alone —
 * more than the rotation it decorates. r2 grows fastest at the rim where the
 * ramp lives, so even a coarse step in r2 is fine radial resolution out there,
 * which is the only place the curve is not flat. */
constexpr int VIG_R2_SHIFT = 3;                  /* step of 8 */
constexpr int VIG_LEN =
    (((VINYL_RECORD_D / 2) * (VINYL_RECORD_D / 2)) >> VIG_R2_SHIFT) + 2;
/* 0..4096, a 12-bit keep factor. 6 bits was not enough: the factor itself
 * became the coarsest step in the chain and re-quantised the ramp before the
 * dither could hide anything. The factor must be finer than the LSB it is
 * eventually rounded to.
 *
 * Indexed by r SQUARED, not by r. Indexing by radius needs a sqrt per pixel,
 * and at ~180k pixels a frame that alone cost ~100 ms — measured, 7 FPS. r2 is
 * already computed for the disc bounds test, so this makes the vignette free
 * beyond the load itself. The table is correspondingly non-linear in r, which
 * costs nothing: it is built once from the same smootherstep curve. */
uint16_t *vig_keep = nullptr;
constexpr uint32_t VIG_ONE = 4096;

/* r2 below which the vignette is exactly 1.0 — the flat centre. Computed at
 * init from the same curve, so the two can never disagree. Rows skip this
 * span wholesale instead of looking up a table entry that means "do nothing"
 * for what is most of the disc. */
int32_t vig_flat_r2 = 0;

/* Where the falloff starts, as a fraction of the disc radius, and how dark the
 * rim gets. Tuned to leave the album art untouched across the middle and put
 * the whole ramp in the outer third — a vignette that starts too early reads
 * as a grey wash over the artwork rather than as a lit object. */
constexpr float VIG_START_FRAC = 0.62f;
constexpr float VIG_RIM_KEEP   = 0.06f;   /* 6% brightness at the very rim */

/* 8x8 Bayer, scaled to the fractional bits the blend carries.
 *
 * Not optional. A smooth RGB565 ramp quantises into visible concentric rings —
 * this project already fought that battle in the LVGL bake, and the same
 * physics apply here. The keep factor is carried with 8 fractional bits and
 * the threshold participates in the single quantisation back to 5/6 bits, so
 * each channel is dithered at its own LSB. */
const uint8_t bayer8[8][8] = {
    {  0, 32,  8, 40,  2, 34, 10, 42 },
    { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44,  4, 36, 14, 46,  6, 38 },
    { 60, 28, 52, 20, 62, 30, 54, 22 },
    {  3, 35, 11, 43,  1, 33,  9, 41 },
    { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47,  7, 39, 13, 45,  5, 37 },
    { 63, 31, 55, 23, 61, 29, 53, 21 },
};

void build_vignette()
{
    if (vig_keep != nullptr) return;
    vig_keep = (uint16_t *)heap_caps_malloc(VIG_LEN * sizeof(uint16_t),
                                            MALLOC_CAP_INTERNAL);
    if (vig_keep == nullptr) return;

    const float r_max  = (float)(VINYL_RECORD_D / 2);
    const float r_stop = r_max * VIG_START_FRAC;

    for (int i = 0; i < VIG_LEN; i++) {
        /* Index is r2>>shift, so recover r once here rather than per pixel. */
        const float r = sqrtf((float)(i << VIG_R2_SHIFT));
        float keep = 1.0f;
        if (r > r_stop) {
            float t = (r - r_stop) / (r_max - r_stop);
            if (t > 1.0f) t = 1.0f;
            /* Smootherstep: zero slope at both ends, so neither the onset nor
             * the rim shows a crease. */
            const float s = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
            keep = 1.0f - s * (1.0f - VIG_RIM_KEEP);
        }
        int k = (int)(keep * (float)VIG_ONE + 0.5f);
        if (k < 0) k = 0; else if (k > (int)VIG_ONE) k = (int)VIG_ONE;
        vig_keep[i] = (uint16_t)k;
    }

    /* Largest r2 whose entry is still fully bright, taken from the table
     * itself so the fast-path skip and the curve cannot drift apart. */
    vig_flat_r2 = 0;
    for (int i = 0; i < VIG_LEN; i++) {
        if (vig_keep[i] < VIG_ONE) break;
        vig_flat_r2 = i << VIG_R2_SHIFT;
    }
}

/* Per-row horizontal span of the inscribed circle, precomputed at init.
 *
 * The disc is a circle inside a square, so ~21% of the destination sprite is
 * corner that is always black. Clearing and pushing those pixels costs real
 * PSRAM bandwidth for no visible result, and bandwidth is the entire reason
 * the earlier attempts stuttered. These spans let every per-frame loop touch
 * only pixels inside the disc. */
int16_t row_x0[VINYL_RECORD_D];
int16_t row_x1[VINYL_RECORD_D];   /* inclusive */

/* Rotation only ever changes pixels inside the art's circle. The spindle is a
 * fixed disc at the centre that is redrawn identically every frame, so it is
 * composited once per frame but never needs its own push region. */
constexpr int SPINDLE_R = VINYL_SPINDLE_HOLE_D / 2;

void build_spans()
{
    const float r = VINYL_RECORD_D / 2.0f;
    for (int y = 0; y < VINYL_RECORD_D; y++) {
        const float dy = (y + 0.5f) - r;
        const float t  = r * r - dy * dy;
        if (t <= 0.0f) {                 /* row lies outside the circle */
            row_x0[y] = 0;
            row_x1[y] = -1;
            continue;
        }
        const float half = sqrtf(t);
        int x0 = (int)floorf(r - half);
        int x1 = (int)ceilf(r + half) - 1;
        if (x0 < 0) x0 = 0;
        if (x1 > VINYL_RECORD_D - 1) x1 = VINYL_RECORD_D - 1;
        row_x0[y] = (int16_t)x0;
        row_x1[y] = (int16_t)x1;
    }
}

}  // namespace

extern "C" bool Vinyl_Record_Init(void)
{
    if (ready) return true;

    /* 16-bit sprites to match the panel's RGB565 framebuffer — anything else
     * would cost a conversion on every push.
     *
     * The source goes in INTERNAL SRAM if it will fit. The rotation reads this
     * buffer in a scattered, angle-dependent pattern — nothing like the linear
     * walk the cache handles well — so leaving it in PSRAM made the rotate
     * stage ~16 ms of almost pure stall. At 240 px square it is 115 KB, which
     * internal RAM can just afford alongside LVGL's draw buffers and the band.
     * Falls back to PSRAM rather than failing: slower, but it still runs. */
    src_sprite = new lgfx::LGFX_Sprite();
    src_sprite->setColorDepth(16);
    src_sprite->setPsram(false);
    bool src_internal = true;
    /* Leave headroom for the band, which must also come out of internal RAM
     * and is the one allocation this renderer cannot do without. Asking for
     * the source first and unconditionally would take the space the band needs
     * and fail the whole init — measured exactly that on hardware at a 40-row
     * band. Init runs before LVGL_Init precisely so this check sees an
     * unfragmented heap. */
    const size_t src_bytes  = (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2;
    const size_t band_bytes = (size_t)VINYL_RECORD_D * VINYL_BAND_H * 2;
    const size_t internal_free =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    /* Internal RAM the rest of the system must still have after we are done.
     * WiFi is the demanding one: esp_wifi_init allocates its RX buffers from
     * internal RAM only, and with the source sprite taking 115 KB it was left
     * with 53 KB / 31 KB largest block and failed outright ("Expected to init
     * 10 rx buffer, actual is 8"), boot-looping the board. WiFi is the entire
     * data path, so it wins — the source sprite goes to PSRAM unless taking it
     * internal would still leave this much behind. */
    const size_t INTERNAL_RESERVE = 96 * 1024;

    if (internal_free < src_bytes + band_bytes + INTERNAL_RESERVE) {
        src_internal = false;
        src_sprite->setPsram(true);
    }
    if (!src_sprite->createSprite(VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D)) {
        if (src_internal) {                 /* internal attempt failed — retry PSRAM */
            src_internal = false;
            src_sprite->setPsram(true);
        }
        if (!src_sprite->createSprite(VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D)) {
            ESP_LOGE(REC_TAG, "source sprite alloc failed (%d px square)",
                     VINYL_RECORD_SRC_D);
            delete src_sprite;
            src_sprite = nullptr;
            return false;
        }
    }
    ESP_LOGI(REC_TAG, "source sprite: %u B in %s (largest internal block %u B)",
             (unsigned)src_bytes,
             src_internal ? "internal SRAM" : "PSRAM (fallback)",
             (unsigned)internal_free);

    /* Band buffer in internal SRAM — setPsram(false) is the whole point.
     * Falls back to PSRAM rather than giving up: a slower spin is still a
     * spinning record, and with the disc no longer drawn by LVGL a failure
     * here would leave the screen with no record at all. */
    band_sprite = new lgfx::LGFX_Sprite();
    band_sprite->setColorDepth(16);
    band_sprite->setPsram(false);
    bool band_internal = true;
    if (!band_sprite->createSprite(VINYL_RECORD_D, VINYL_BAND_H)) {
        band_internal = false;
        band_sprite->setPsram(true);
        if (!band_sprite->createSprite(VINYL_RECORD_D, VINYL_BAND_H)) {
            ESP_LOGE(REC_TAG, "band sprite alloc failed (%d x %d, %u B)",
                     VINYL_RECORD_D, VINYL_BAND_H,
                     (unsigned)(VINYL_RECORD_D * VINYL_BAND_H * 2));
            delete band_sprite;
            band_sprite = nullptr;
            src_sprite->deleteSprite();
            delete src_sprite;
            src_sprite = nullptr;
            return false;
        }
    }
    ESP_LOGI(REC_TAG, "band sprite: %u B in %s",
             (unsigned)(VINYL_RECORD_D * VINYL_BAND_H * 2),
             band_internal ? "internal SRAM" : "PSRAM (fallback)");

    /* Pivot at the sprite centre so rotation is about the spindle. */
    src_sprite->setPivot(VINYL_RECORD_SRC_D / 2.0f, VINYL_RECORD_SRC_D / 2.0f);
    src_sprite->fillScreen(TFT_BLACK);

    build_spans();
    build_vignette();
    if (vig_keep == nullptr) {
        ESP_LOGE(REC_TAG, "vignette LUT alloc failed (%d B)", VIG_LEN);
        band_sprite->deleteSprite();  delete band_sprite;  band_sprite = nullptr;
        src_sprite->deleteSprite();   delete src_sprite;   src_sprite  = nullptr;
        return false;
    }

    /* Paint the whole panel black once. Per-frame pushes only cover the disc's
     * rows, so the corners outside the circle are written here and never
     * again — they are black for the life of the program. */
    {
        const size_t row_bytes = (size_t)VINYL_DISPLAY_D * 2;
        uint16_t *blank = (uint16_t *)heap_caps_malloc(row_bytes,
                                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (blank != nullptr) {
            memset(blank, 0, row_bytes);
            if (Vinyl_Panel_Lock(pdMS_TO_TICKS(500))) {
                for (int y = 0; y < VINYL_DISPLAY_D; y++) {
                    esp_lcd_panel_draw_bitmap(panel_handle, 0, y,
                                              VINYL_DISPLAY_D, y + 1, blank);
                }
                Vinyl_Panel_Unlock();
            }
            heap_caps_free(blank);
        }
    }

    ready = true;
    ESP_LOGI(REC_TAG, "record ready: %dpx source -> %dpx disc, %d-row bands (%u B internal)",
             VINYL_RECORD_SRC_D, VINYL_RECORD_D, VINYL_BAND_H,
             (unsigned)(VINYL_RECORD_D * VINYL_BAND_H * 2));
    return true;
}

extern "C" void Vinyl_Record_SetArt(const uint16_t *rgb565)
{
    if (!ready || rgb565 == nullptr) return;
    /* The incoming buffer is already the source sprite's exact geometry and
     * format (RGB565 LE), so this is a straight copy. */
    src_sprite->pushImage(0, 0, VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D,
                          rgb565);
    has_art = true;
}

/* Stage timings, us, averaged by the caller's report. Kept so the cost of the
 * clear, the rotate and the panel push can be told apart — the first hardware
 * measurement of this path was 228 ms/frame and guessing which stage owned it
 * would have been wasted effort. */
extern "C" uint32_t vinyl_rec_us_clear;
extern "C" uint32_t vinyl_rec_us_rot;
extern "C" uint32_t vinyl_rec_us_push;
uint32_t vinyl_rec_us_clear, vinyl_rec_us_rot, vinyl_rec_us_push;

extern "C" void Vinyl_Record_Draw(float angle_deg)
{
    if (!ready) return;
    current_angle = angle_deg;

    const int off = (VINYL_DISPLAY_D - VINYL_RECORD_D) / 2;
    uint16_t *const band = (uint16_t *)band_sprite->getBuffer();
    const uint16_t *const src = (const uint16_t *)src_sprite->getBuffer();
    if (band == nullptr || src == nullptr || vig_keep == nullptr) return;

    uint32_t us_rot = 0, us_vig = 0, us_push = 0;

    /* LGFX does the rotation, not hand-written C.
     *
     * A scalar inverse-affine loop was written and measured here: 13 FPS
     * against LGFX's 19-26 for the same geometry, because LGFX's inner loops
     * are hand-tuned per colour depth and this cannot be matched in portable
     * C. What was worth keeping from that attempt is the vignette, which runs
     * as a separate pass below.
     *
     * The AA variant is still avoided — it blends every pixel through
     * argb8888 and measured 189 ms/frame, 8x slower, for a difference nobody
     * can see on a disc that is turning. */
    const float zoom = (float)VINYL_RECORD_D / (float)VINYL_RECORD_SRC_D;
    const int   c    = VINYL_RECORD_D / 2;
    const int32_t spindle_r2 = SPINDLE_R * SPINDLE_R;

    /* While the metadata overlay is up, LVGL owns the bottom strip. Stopping
     * short of it is what keeps the two renderers off each other's pixels. */
    const int y_limit = VINYL_RECORD_D - bottom_reserve;

    for (int by = 0; by < y_limit; by += VINYL_BAND_H) {
        const int band_h = (by + VINYL_BAND_H <= y_limit)
                         ? VINYL_BAND_H : (y_limit - by);

        /* Skip bands entirely outside the inscribed circle — the top and bottom
         * caps of the bounding box are always black and were painted once at
         * init. */
        int first = -1, last = -1;
        for (int y = by; y < by + band_h; y++) {
            if (row_x1[y] >= row_x0[y]) { if (first < 0) first = y; last = y; }
        }
        if (first < 0) continue;

        const int64_t t0 = esp_timer_get_time();

        /* Clear only the rows this band will show, then rotate into it. The
         * pivot is shifted up by the band origin, which is what selects this
         * slice of the full 480 px disc. */
        for (int y = first; y <= last; y++) {
            const int x0 = row_x0[y], x1 = row_x1[y];
            band_sprite->fillRect(x0, y - by, x1 - x0 + 1, 1, TFT_BLACK);
        }

        src_sprite->pushRotateZoom(band_sprite,
                                   VINYL_RECORD_D / 2.0f,
                                   VINYL_RECORD_D / 2.0f - (float)by,
                                   angle_deg, zoom, zoom,
                                   TFT_BLACK);

        const int64_t t_rot = esp_timer_get_time();

        /* Vignette + spindle, as one pass over the band the rotation just
         * produced.
         *
         * This is the part worth keeping from the hand-written rotator. The
         * vignette is radially symmetric, so it does NOT rotate with the
         * artwork — which means it must not be baked into the source. Baking
         * it there also meant it had to survive the resample down to the
         * source sprite, and it silently did not: the vignette vanished
         * entirely once LVGL stopped drawing the disc.
         *
         * Applied here it is exact at any source resolution, independent of
         * the rotation, and costs one pass over pixels already hot in cache
         * (the band is internal SRAM and was just written). */
        for (int y = first; y <= last; y++) {
            const int x0 = row_x0[y], x1 = row_x1[y];
            uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D + x0;

            const int dy  = y - c;
            const int dy2 = dy * dy;

            /* The row crosses the flat centre disc (k == VIG_ONE) in one
             * contiguous run, because r2 is a parabola in dx. Solving for its
             * bounds once per row lets the whole middle of the row be skipped
             * without touching a pixel or a table — on a 480 px disc that is
             * most of the row, and it is where the vignette does nothing. */
            int flat_lo = x1 + 1, flat_hi = x0 - 1;
            if (dy2 < vig_flat_r2) {
                const int half = (int)sqrtf((float)(vig_flat_r2 - dy2));
                flat_lo = c - half;
                flat_hi = c + half;
                if (flat_lo < x0) flat_lo = x0;
                if (flat_hi > x1) flat_hi = x1;
            }

            const uint8_t *bayer_row = bayer8[y & 7];

            /* Three segments: darken left of the flat zone, skip the flat
             * zone, darken right of it. Written as an explicit lambda over a
             * range rather than one loop with a skip, because carrying the
             * running r2 across a jump is easy to get subtly wrong.
             *
             * r2 for consecutive dx differs by (2*dx + 1), so within a segment
             * it is carried incrementally and the loop has no multiply. */
            auto shade = [&](int xa, int xb) {
                if (xa > xb) return;
                int dx = xa - c;
                int32_t r2 = dx * dx + dy2;
                uint16_t *p_dst = dst + (xa - x0);

                for (int x = xa; x <= xb; x++, r2 += (dx << 1) + 1, dx++) {
                    /* Spindle hole: a real 45 has one, and it also covers the
                     * centre pixels where rotation has no meaningful sample. */
                    if (r2 <= spindle_r2) { *p_dst++ = 0; continue; }

                    const uint32_t k = vig_keep[r2 >> VIG_R2_SHIFT];
                    const uint16_t p = *p_dst;

                    /* Scale each channel by k, then quantise ONCE with the
                     * Bayer threshold participating in the bit-drop. Staying in
                     * 565 avoids the argb8888 round-trip, and the dither is
                     * what stops the ramp banding into concentric rings — the
                     * exact artifact this pipeline was built to defeat.
                     *
                     * 12 bits of keep minus 6 of Bayer leaves 6 fractional
                     * bits, so the threshold enters at the channel's own LSB. */
                    const uint32_t th = bayer_row[x & 7];

                    uint32_t r = (((p >> 11) & 0x1F) * k + (th << 6)) >> 12;
                    uint32_t g = (((p >>  5) & 0x3F) * k + (th << 6)) >> 12;
                    uint32_t b = (( p        & 0x1F) * k + (th << 6)) >> 12;
                    if (r > 31) r = 31;
                    if (g > 63) g = 63;
                    if (b > 31) b = 31;
                    *p_dst++ = (uint16_t)((r << 11) | (g << 5) | b);
                }
            };

            shade(x0, flat_lo - 1);
            shade(flat_hi + 1, x1);

            /* The spindle lives inside the flat zone, which shade() skips, so
             * punch it separately. Only the few rows that actually cross it. */
            if (dy2 < spindle_r2) {
                const int half = (int)sqrtf((float)(spindle_r2 - dy2));
                int sa = c - half, sb = c + half;
                if (sa < x0) sa = x0;
                if (sb > x1) sb = x1;
                for (int x = sa; x <= sb; x++) dst[x - x0] = 0;
            }
        }

        const int64_t t1 = esp_timer_get_time();

        /* Push straight away rather than accumulating a whole frame: the panel
         * DMA for this band overlaps the CPU rotating the next one.
         *
         * Serialised against LVGL's flush — both write the same single
         * framebuffer from different cores, and interleaved writes tear. */
        if (Vinyl_Panel_Lock(pdMS_TO_TICKS(100))) {
            esp_lcd_panel_draw_bitmap(panel_handle,
                                      off, off + first,
                                      off + VINYL_RECORD_D, off + last + 1,
                                      band + (size_t)(first - by) * VINYL_RECORD_D);
            Vinyl_Panel_Unlock();
        }
        const int64_t t2 = esp_timer_get_time();

        us_rot  += (uint32_t)(t_rot - t0);
        us_vig  += (uint32_t)(t1 - t_rot);
        us_push += (uint32_t)(t2 - t1);
    }

    vinyl_rec_us_clear = us_vig;   /* reported as the vignette stage */
    vinyl_rec_us_rot   = us_rot;
    vinyl_rec_us_push  = us_push;
}

extern "C" float Vinyl_Record_GetAngle(void)
{
    return current_angle;
}

extern "C" bool Vinyl_Record_Ready(void)
{
    return ready;
}

extern "C" bool Vinyl_Record_HasArt(void)
{
    return has_art;
}

extern "C" void Vinyl_Record_SetBottomReserve(int rows)
{
    if (rows < 0) rows = 0;
    if (rows > VINYL_RECORD_D) rows = VINYL_RECORD_D;
    bottom_reserve = rows;
}
