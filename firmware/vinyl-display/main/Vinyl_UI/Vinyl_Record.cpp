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
 */

#include "Vinyl_Record.h"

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

/* Destination sprite: one full disc, composited then blitted to the panel in a
 * single bulk write. Drawing direct-to-panel per pixel would put the RGB DMA
 * and our writes in contention; one sequential push per frame does not. */
lgfx::LGFX_Sprite *dst_sprite = nullptr;

bool ready = false;
float current_angle = 0.0f;

}  // namespace

extern "C" bool Vinyl_Record_Init(void)
{
    /* 16-bit sprites to match the panel's RGB565 framebuffer — anything else
     * would cost a conversion on every push. */
    src_sprite = new lgfx::LGFX_Sprite();
    src_sprite->setPsram(true);
    src_sprite->setColorDepth(16);
    if (!src_sprite->createSprite(VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D)) {
        ESP_LOGE(REC_TAG, "source sprite alloc failed (%d px square)",
                 VINYL_RECORD_SRC_D);
        return false;
    }

    dst_sprite = new lgfx::LGFX_Sprite();
    dst_sprite->setPsram(true);
    dst_sprite->setColorDepth(16);
    if (!dst_sprite->createSprite(VINYL_RECORD_D, VINYL_RECORD_D)) {
        ESP_LOGE(REC_TAG, "dest sprite alloc failed (%d px square)",
                 VINYL_RECORD_D);
        return false;
    }

    /* Pivot at the sprite centre so rotation is about the spindle. */
    src_sprite->setPivot(VINYL_RECORD_SRC_D / 2.0f, VINYL_RECORD_SRC_D / 2.0f);
    dst_sprite->fillScreen(TFT_BLACK);

    ready = true;
    ESP_LOGI(REC_TAG, "LovyanGFX record ready: %dpx source -> %dpx disc",
             VINYL_RECORD_SRC_D, VINYL_RECORD_D);
    return true;
}

extern "C" void Vinyl_Record_SetArt(const uint16_t *rgb565)
{
    if (!ready || rgb565 == nullptr) return;
    /* The incoming buffer is already the source sprite's exact geometry and
     * format (RGB565 LE), so this is a straight copy. */
    src_sprite->pushImage(0, 0, VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D,
                          rgb565);
}

extern "C" void Vinyl_Record_Draw(float angle_deg)
{
    if (!ready) return;
    current_angle = angle_deg;

    /* Clear only the disc bounding box, not the panel. */
    dst_sprite->fillScreen(TFT_BLACK);

    /* Composite the rotated record. The zoom factor scales the source sprite up
     * to the disc; AA smooths the edges that made the old rotation look jagged.
     * Pivot on the destination is its own centre. */
    dst_sprite->setPivot(VINYL_RECORD_D / 2.0f, VINYL_RECORD_D / 2.0f);
    const float zoom = (float)VINYL_RECORD_D / (float)VINYL_RECORD_SRC_D;
    src_sprite->pushRotateZoomWithAA(dst_sprite,
                                     VINYL_RECORD_D / 2.0f,
                                     VINYL_RECORD_D / 2.0f,
                                     angle_deg, zoom, zoom,
                                     TFT_BLACK);

    /* One bulk sequential write to the panel — the access pattern PSRAM and the
     * RGB DMA both tolerate well. */
    const int off = (VINYL_DISPLAY_D - VINYL_RECORD_D) / 2;
    esp_lcd_panel_draw_bitmap(panel_handle,
                              off, off,
                              off + VINYL_RECORD_D, off + VINYL_RECORD_D,
                              dst_sprite->getBuffer());
}

extern "C" float Vinyl_Record_GetAngle(void)
{
    return current_angle;
}

extern "C" bool Vinyl_Record_Ready(void)
{
    return ready;
}
