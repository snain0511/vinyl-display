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
    if (Vinyl_Panel_Lock(portMAX_DELAY)) {
        const int64_t t0 = esp_timer_get_time();
        int spans = 0;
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
                esp_lcd_panel_draw_bitmap(panel_handle,
                                          offsetx1 + start, y,
                                          offsetx1 + x, y + 1,
                                          row + start);
                spans++;
            }
        }
        Vinyl_Panel_Unlock();

        /* How expensive did the span-splitting actually get? One call per
         * horizontal run per row could be hundreds of DMA setups per flush. */
        const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
        static uint32_t worst_us, worst_spans;
        static int64_t report_at;
        if (us > worst_us) { worst_us = us; worst_spans = spans; }
        const int64_t now = esp_timer_get_time();
        if (now - report_at > 3000000) {
            report_at = now;
            ESP_LOGW(LVGL_TAG, "flush: %ux%u area, %d spans, %u us (worst %u us / %u spans)",
                     (unsigned)w, (unsigned)(offsety2 - offsety1 + 1),
                     spans, (unsigned)us, (unsigned)worst_us, (unsigned)worst_spans);
            worst_us = 0; worst_spans = 0;
        }
    }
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
  uint16_t tx, ty;
  if (Touch_Read(&tx, &ty)) {
    data->point.x = tx;
    data->point.y = ty;
    data->state = LV_INDEV_STATE_PR;
    return;
  }

  /* No touch. The demo's button-injected fake-touch path is gone along with
   * Simulated_Gesture.c — the GT911 driver above is the real input now. */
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