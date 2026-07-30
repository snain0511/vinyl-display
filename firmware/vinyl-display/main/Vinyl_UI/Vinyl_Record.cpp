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

    /* 1.0 now that the source is full-size — the rotation is a pure rotate with
     * no resampling scale, which is both faster and sharper. */
    const float zoom = (float)VINYL_RECORD_D / (float)VINYL_RECORD_SRC_D;
    const int   off  = (VINYL_DISPLAY_D - VINYL_RECORD_D) / 2;
    const uint16_t *buf = (const uint16_t *)band_sprite->getBuffer();

    uint32_t us_clear = 0, us_rot = 0, us_push = 0;

    /* One band at a time: clear it, rotate the disc into it, push it. The
     * rotation is given a pivot shifted up by the band's origin, so each pass
     * renders the slice of the full 480 px disc that belongs to this band —
     * geometry is identical to compositing the whole disc, but the working set
     * is a few tens of KB of internal SRAM instead of 450 KB of PSRAM. */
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

        int64_t t0 = esp_timer_get_time();
        /* Clear only the rows this band will actually show. */
        for (int y = by; y < by + band_h; y++) {
            const int x0 = row_x0[y], x1 = row_x1[y];
            if (x1 < x0) continue;
            band_sprite->fillRect(x0, y - by, x1 - x0 + 1, 1, TFT_BLACK);
        }
        int64_t t1 = esp_timer_get_time();

        /* Pivot shifted by -by: the destination y of the disc centre moves up
         * as we walk down the disc, which is what selects this slice. */
        src_sprite->pushRotateZoom(band_sprite,
                                   VINYL_RECORD_D / 2.0f,
                                   VINYL_RECORD_D / 2.0f - (float)by,
                                   angle_deg, zoom, zoom,
                                   TFT_BLACK);

        /* Spindle hole. Drawn per band with the same shifted centre, so the
         * band holding the middle of the disc gets its share of the circle. */
        band_sprite->fillCircle(VINYL_RECORD_D / 2,
                                VINYL_RECORD_D / 2 - by,
                                SPINDLE_R, TFT_BLACK);
        int64_t t2 = esp_timer_get_time();

        /* Push straight away rather than accumulating a whole frame: the panel
         * DMA for this band overlaps the CPU rotating the next one.
         *
         * Serialised against LVGL's flush — both write the same single
         * framebuffer from different cores, and interleaved writes tear. */
        if (Vinyl_Panel_Lock(pdMS_TO_TICKS(100))) {
            esp_lcd_panel_draw_bitmap(panel_handle,
                                      off, off + first,
                                      off + VINYL_RECORD_D, off + last + 1,
                                      buf + (size_t)(first - by) * VINYL_RECORD_D);
            Vinyl_Panel_Unlock();
        }
        int64_t t3 = esp_timer_get_time();

        us_clear += (uint32_t)(t1 - t0);
        us_rot   += (uint32_t)(t2 - t1);
        us_push  += (uint32_t)(t3 - t2);
    }

    vinyl_rec_us_clear = us_clear;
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
