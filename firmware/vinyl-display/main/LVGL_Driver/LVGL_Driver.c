#include "LVGL_Driver.h"
#include "GT911.h"
#include "Vinyl_Panel.h"

static const char *LVGL_TAG = "LVGL";   
lv_disp_draw_buf_t disp_buf; // contains internal graphic buffer(s) called draw buffer(s)
lv_disp_drv_t disp_drv;      // contains callback functions

lv_indev_drv_t indev_drv;
esp_timer_handle_t lvgl_tick_timer = NULL;


static void *buf1 = NULL;
static void *buf2 = NULL;             


void example_lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map)
{
    esp_lcd_panel_handle_t panel_handle = (esp_lcd_panel_handle_t) drv->user_data;
    int offsetx1 = area->x1;
    int offsetx2 = area->x2;
    int offsety1 = area->y1;
    int offsety2 = area->y2;
#if CONFIG_EXAMPLE_AVOID_TEAR_EFFECT_WITH_SEM
    xSemaphoreGive(sem_gui_ready);
    xSemaphoreTake(sem_vsync_end, portMAX_DELAY);
#endif
    /* Push only the pixels LVGL actually painted.
     *
     * LVGL always hands back a full rectangle, including every pixel it left
     * untouched — and with a transparent screen those are whatever the draw
     * buffer happened to hold. Pushing the whole rectangle therefore stamps
     * either opaque black (screen COVER) or stale garbage (screen TRANSP) over
     * the record's artwork. That single behaviour produced every "black box"
     * symptom this UI has had.
     *
     * NOTE: as of the compositor rework this path is effectively dead. LVGL has
     * no visible objects left — the record composites the disc, scrim, text and
     * ring and pushes them as one finished image, so nothing invalidates and
     * this callback is not expected to run. The key-skip is kept as a guard
     * rather than deleted: it costs nothing when there is nothing to flush, and
     * if a widget is ever added back it is the difference between that widget
     * appearing and it stamping a black rectangle over the artwork.
     *
     * Serialised against the record render task on core 1: both copy into the
     * same framebuffer, and interleaved writes tear. */
#if VINYL_SCANLINE_MODE
    /* There is no frame buffer to draw into.
     *
     * In scanline mode the record composites every pixel directly into the
     * bounce buffer the panel is clocking out, so esp_lcd_panel_draw_bitmap has
     * nowhere to put anything — the call would be discarded at best. LVGL has
     * no visible objects in this UI anyway (text, ring and scrim are all
     * composited by the record), so this path is only reached if a widget is
     * added back, and it must not silently appear to work. */
    lv_disp_flush_ready(drv);
    return;
#else
    /* Scan FIRST, take the lock only if there is something to draw.
     *
     * This is the stutter fix. LVGL owns no visible objects in this UI - the
     * text, ring and scrim are all composited by the record - so in practice
     * every pixel here is VINYL_CHROMA_KEY and this callback draws nothing at
     * all. But it used to take the panel lock with portMAX_DELAY *before*
     * discovering that, and hold it across the whole scan.
     *
     * The render task pushes each band under the same lock, so an LVGL refresh
     * landing mid-frame stalled it for the duration. Measured on hardware: the
     * render stages summed to ~35 ms while the worst frame was 99-107 ms, i.e.
     * ~65 ms of a frame spent waiting on a lock held by a callback that had
     * nothing to draw. That is what read as stuttering.
     *
     * Now the scan runs lock-free (it only reads LVGL's own draw buffer, which
     * the render task never touches) and the lock is taken per run of real
     * pixels. In the common case - nothing to draw - the lock is never taken. */
    const int w = offsetx2 - offsetx1 + 1;
    for (int y = offsety1; y <= offsety2; y++) {
        lv_color_t *row = color_map + (size_t)(y - offsety1) * w;
        int x = 0;
        while (x < w) {
            /* Skip a run of untouched pixels. */
            while (x < w && row[x].full == VINYL_CHROMA_KEY) x++;
            if (x >= w) break;
            const int start = x;
            while (x < w && row[x].full != VINYL_CHROMA_KEY) x++;

            /* Real pixels: serialise this run against the record's push.
             * Bounded wait - if the record is mid-frame, dropping an LVGL run
             * is far better than stalling the spin. */
            if (Vinyl_Panel_Lock(pdMS_TO_TICKS(20))) {
                esp_lcd_panel_draw_bitmap(panel_handle,
                                          offsetx1 + start, y,
                                          offsetx1 + x, y + 1,
                                          row + start);
                Vinyl_Panel_Unlock();
            }
        }
    }
#endif
    lv_disp_flush_ready(drv);
}

void example_increase_lvgl_tick(void *arg)
{
    /* Tell LVGL how many milliseconds has elapsed */
    lv_tick_inc(EXAMPLE_LVGL_TICK_PERIOD_MS);
}

/*Read the touchpad*/
void example_touchpad_read( lv_indev_drv_t * drv, lv_indev_data_t * data )
{
  /* Real touchscreen first. The stock Waveshare demo had no GT911 driver at
   * all — this callback only ever saw fake points injected by the button. */
  static uint16_t last_x, last_y;
  /* Starts at the debounce limit so the FIRST poll after boot reports REL.
   *
   * At 0 the debounce treats power-on as "a touch that just missed a sample"
   * and synthesises a press at (0,0) followed by a release - which reaches the
   * gesture handler as a real event and logged `gesture: dx=0 dy=0` on every
   * boot. Harmless as a tap, but it would dismiss the metadata overlay the
   * instant it appeared, and it is exactly the kind of phantom input that is
   * miserable to diagnose later. */
  static uint8_t  miss = 2;      /* consecutive not-pressed reads */

  uint16_t tx, ty;
  if (Touch_Read(&tx, &ty)) {
    last_x = tx;
    last_y = ty;
    miss = 0;
    data->point.x = tx;
    data->point.y = ty;
    data->state = LV_INDEV_STATE_PR;
    return;
  }

  /* ── Release debounce ──────────────────────────────────────────────────
   *
   * This is the swipe fix, and the failure it addresses is not obvious from
   * the gesture code - which is correct - but from what feeds it.
   *
   * Touch_Read returns false for THREE different situations: the finger is
   * genuinely up, the GT911 has no new coordinates ready yet (its status bit
   * clears between conversions), and the I2C transaction failed. Only the
   * first is a release. Reporting REL for the other two breaks a swipe in the
   * worst possible way: LVGL delivers RELEASED mid-gesture, the handler
   * measures dx from press to that instant - a few pixels - and discards it as
   * a tap, then the finger's continued travel becomes a NEW press. A real
   * 200 px swipe was being chopped into several sub-threshold fragments, so
   * VINYL_SWIPE_MIN_PX was never met and no command was ever sent.
   *
   * The panel is polled every 30 ms (CONFIG_LV_INDEV_DEF_READ_PERIOD) and the
   * GT911 samples faster than that, so a single miss during a real touch is
   * common while three in a row is not. Requiring two consecutive misses
   * costs 30 ms of latency on a genuine release - imperceptible, and well
   * inside the gap before any next gesture - and makes a dropped sample
   * invisible instead of gesture-breaking.
   *
   * The coordinate is HELD during the miss rather than zeroed. LVGL computes
   * its own gesture state from the point it is given, and handing it (0,0)
   * for one poll would register as a huge jump to the corner. */
  if (miss < 2) {
    miss++;
    data->point.x = last_x;
    data->point.y = last_y;
    data->state = LV_INDEV_STATE_PR;
    return;
  }

  /* Genuinely up. Keep reporting the last position: LVGL reads the point on
   * the RELEASED event too, and that is exactly what the swipe handler
   * measures its delta against. */
  data->point.x = last_x;
  data->point.y = last_y;
  data->state = LV_INDEV_STATE_REL;
}
void LVGL_Init(void)
{
    ESP_LOGI(LVGL_TAG, "Initialize LVGL library");
    lv_init();
#if CONFIG_EXAMPLE_DOUBLE_FB
    ESP_LOGI(LVGL_TAG, "Use frame buffers as LVGL draw buffers");
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_get_frame_buffer(panel_handle, 2, &buf1, &buf2));
    // initialize LVGL draw buffers
    lv_disp_draw_buf_init(&disp_buf, buf1, buf2, EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES);
#else
    /* Draw buffers live in internal SRAM, not PSRAM. LVGL renders into these and
     * the flush then copies to the PSRAM frame buffer; putting them in PSRAM
     * means every blend is a PSRAM read-modify-write competing with the LCD's
     * own DMA reads for the same bus — the exact contention that makes the
     * record's rotation stutter.
     *
     * 1/32 screen (15 rows), not the usual 1/4. LVGL no longer draws the disc:
     * the record is pushed straight to the panel by Vinyl_Record.cpp, leaving
     * LVGL only the 6 px progress ring at the rim and the metadata strip at the
     * bottom. Both are thin horizontal bands, so a tall buffer buys nothing —
     * and at 1/4 screen the pair needed 225 KB against ~235 KB of internal RAM,
     * which failed once WiFi and the bounce buffer took their share and silently
     * fell back to PSRAM.
     *
     * Sized down again from 1/16 to leave the record's 115 KB source sprite a
     * contiguous internal block: with 28 KB buffers the largest free block was
     * 118 KB, just short of source + band, and the source fell back to PSRAM
     * costing ~16 ms/frame in the rotation. Internal RAM is the scarce
     * resource on this board, and the rotation needs it more than LVGL does.
     *
     * The original code allocated H_RES * V_RES *bytes* but declared that many
     * *pixels* to lv_disp_draw_buf_init, a 2x under-allocation at RGB565 that
     * let LVGL write past the end of both buffers. */
    /* PSRAM, deliberately — the opposite of the usual advice, and correct here.
     *
     * Internal SRAM is the contended resource on this board, and the record's
     * source sprite needs 131 KB of it: with the source in PSRAM, a track
     * change's art bake and the record's per-frame source reads fight for the
     * same bus, which measured as single frames stretching to ~160 ms against
     * a 20 ms budget. Task priority cannot fix that — it is bus contention,
     * not scheduling.
     *
     * LVGL gives the memory up more cheaply than the record does. It no longer
     * draws the disc at all: only the 6 px progress ring and the metadata
     * strip, both thin, both redrawn rarely. Its blends going to PSRAM costs
     * far less than the record's rotation stalling on every frame. */
    ESP_LOGI(LVGL_TAG, "Allocate LVGL draw buffers from PSRAM");
    const size_t draw_buf_px = EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES / 32;
    const size_t draw_buf_bytes = draw_buf_px * sizeof(lv_color_t);

    buf1 = heap_caps_malloc(draw_buf_bytes, MALLOC_CAP_SPIRAM);
    buf2 = heap_caps_malloc(draw_buf_bytes, MALLOC_CAP_SPIRAM);
    if (buf1 == NULL || buf2 == NULL) {
        ESP_LOGW(LVGL_TAG, "PSRAM draw buffers unavailable, using internal SRAM");
        free(buf1);
        free(buf2);
        buf1 = heap_caps_malloc(draw_buf_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        buf2 = heap_caps_malloc(draw_buf_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    assert(buf1);
    assert(buf2);
    ESP_LOGI(LVGL_TAG, "draw buffers: 2 x %u B (%u px)",
             (unsigned)draw_buf_bytes, (unsigned)draw_buf_px);

    lv_disp_draw_buf_init(&disp_buf, buf1, buf2, draw_buf_px);
#endif // CONFIG_EXAMPLE_DOUBLE_FB

    ESP_LOGI(LVGL_TAG, "Register display driver to LVGL");
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = EXAMPLE_LCD_H_RES;
    disp_drv.ver_res = EXAMPLE_LCD_V_RES;
    disp_drv.flush_cb = example_lvgl_flush_cb;
    disp_drv.draw_buf = &disp_buf;
    disp_drv.user_data = panel_handle;
#if CONFIG_EXAMPLE_DOUBLE_FB
    disp_drv.full_refresh = true; // the full_refresh mode can maintain the synchronization between the two frame buffers
#endif
    lv_disp_t *disp = lv_disp_drv_register(&disp_drv);

    ESP_LOGI(LVGL_TAG, "Install LVGL tick timer");
    // Tick interface for LVGL (using esp_timer to generate 2ms periodic event)
    const esp_timer_create_args_t lvgl_tick_timer_args = {
        .callback = &example_increase_lvgl_tick,
        .name = "lvgl_tick"
    };

    /********************* LVGL *********************/
    ESP_LOGI(LVGL_TAG,"Register display indev to LVGL");
    lv_indev_drv_init ( &indev_drv );
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.disp = disp;
    indev_drv.read_cb = example_touchpad_read;
    lv_indev_drv_register( &indev_drv );

    ESP_ERROR_CHECK(esp_timer_create(&lvgl_tick_timer_args, &lvgl_tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(lvgl_tick_timer, EXAMPLE_LVGL_TICK_PERIOD_MS * 1000));

}
