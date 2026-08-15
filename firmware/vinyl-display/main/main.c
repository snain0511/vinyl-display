#include <stdio.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "TCA9554PWR.h"
#include "PCF85063.h"
#include "QMI8658.h"
#include "ST7701S.h"
#include "SD_MMC.h"
#include "LVGL_Driver.h"
#include "Button_Driver.h"
#include "Vinyl_UI.h"
#include "Vinyl_Record.h"
#include "Vinyl_Text.h"
#include "Vinyl_Net.h"
#include "GT911.h"
#include "BAT_Driver.h"
#include "Vinyl_Panel.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *MAIN_TAG = "Vinyl";

void Driver_Loop(void *parameter)
{
    while(1)
    {
        QMI8658_Loop();
        RTC_Loop();
        BAT_Get_Volts();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDelete(NULL);
}
void Driver_Init(void)
{
    Flash_Searching();
    BAT_Init();
    I2C_Init();
    PCF85063_Init();
    QMI8658_Init();
    EXIO_Init();                    // Example Initialize EXIO
    /* Pinned to core 1, away from LVGL and the RGB panel's bounce-buffer ISR on
     * core 0. Espressif call out both CPUs hitting PSRAM through cache at once
     * as a cause of screen shift and flicker, and this task polls I2C sensors
     * every 100 ms for a UI that no longer displays them. */
    xTaskCreatePinnedToCore(
        Driver_Loop,
        "Other Driver task",
        4096,
        NULL,
        3,
        NULL,
        1);
}
/* Swipe handler: send the command up the WebSocket. The PC helper calls SMTC
 * TrySkipNext/TrySkipPrevious and reports the new track back — the display
 * never changes track on its own. */
static void on_vinyl_cmd(vinyl_cmd_t cmd)
{
    printf("vinyl: cmd %s\n", cmd == VINYL_CMD_NEXT ? "next" : "prev");
    Vinyl_Net_SendCmd(cmd);
}

/* Drives the UI with fake metadata so M1 can be verified on the panel before
 * any connectivity exists. Delete once M3 feeds real data in.
 *
 * This is an lv_timer, not a FreeRTOS task: LVGL 8.2 is not thread-safe, and
 * lv_timer callbacks run on the same thread as lv_timer_handler below. */
static void Vinyl_SelfTest(lv_timer_t *t)
{
    /* Real data has taken over — the fake tracks retire permanently. */
    if (Vinyl_Net_TrackReceived()) {
        lv_timer_del(t);
        return;
    }

    static const char *titles[]  = { "Midnight City", "Nightcall", "Teardrop" };
    static const char *artists[] = { "M83", "Kavinsky", "Massive Attack" };
    static const uint32_t DURATION_MS = 214000;
    static uint32_t pos = 0;
    static int i = 0;

    vinyl_track_t track = {0};
    snprintf(track.title,  sizeof(track.title),  "%s", titles[i]);
    snprintf(track.artist, sizeof(track.artist), "%s", artists[i]);
    track.duration_ms = DURATION_MS;
    track.position_ms = pos;
    track.playing = true;

    /* On a new track, synthesise a cover so the disc shows real album art
     * instead of the bare placeholder. Stands in for the PC helper until M4.
     * Built one row at a time straight into the UI's buffer to avoid a second
     * 450 KB allocation. */
    if (pos == 0) {
        static const lv_color_t tint[] = {
            LV_COLOR_MAKE(0x2b, 0x4f, 0x6b),
            LV_COLOR_MAKE(0xc2, 0x5a, 0x2b),
            LV_COLOR_MAKE(0x3d, 0x6b, 0x45),
        };
        uint8_t *art = heap_caps_malloc(VINYL_ART_BYTES, MALLOC_CAP_SPIRAM);
        if (art) {
            lv_color_t *px = (lv_color_t *)art;
            const lv_color_t c = tint[i];
            for (int y = 0; y < VINYL_ART_D; y++) {
                for (int x = 0; x < VINYL_ART_D; x++) {
                    /* Four solid quadrants plus a bright wedge. Deliberately
                     * blocky and saturated: a smooth wash made it impossible to
                     * tell washed-out rendering from a washed-out test image. */
                    lv_color_t v = c;
                    if ((x < VINYL_ART_D / 2) != (y < VINYL_ART_D / 2)) {
                        v = lv_color_mix(c, lv_color_black(), 160);
                    }
                    /* The hard white band is GONE.
                     *
                     * It sat across the bottom quarter of the cover — exactly
                     * where the text scrim falls — and being pure white it
                     * stayed the brightest thing on the panel even at the
                     * scrim's 9%. That made the shadow look broken and cost
                     * several wrong diagnoses: the scrim was working the whole
                     * time, it was just being judged against a stripe designed
                     * to be maximally bright. The quadrants alone are enough to
                     * show rotation and washed-out rendering. */
                    px[y * VINYL_ART_D + x] = v;
                }
            }
            Vinyl_UI_SetAlbumArt(art, VINYL_ART_BYTES);
            free(art);
        }
    }

    Vinyl_UI_SetTrack(&track);

    /* Sweep the ring across the track, then move to the next one.
     *
     * 1000 ms per 250 ms tick, not 4000. At the old rate a fake "track" lasted
     * ~13 s, so the synthetic-cover path below (460 KB PSRAM alloc, 230k pixel
     * fill, a 460 KB copy into the UI, crossfade and bake) ran continuously on
     * core 0 and saturated the PSRAM bus the record renders from. That showed
     * up as worst-case frames of ~120 ms against a 22 ms budget and dragged
     * the average from 46 FPS to 26.
     *
     * A real track runs minutes, so the steady state this measures now is the
     * one the product actually has. */
    pos += 1000;
    if (pos >= DURATION_MS) {
        pos = 0;
        i = (i + 1) % 3;
    }
}

/* Continuous record rotation, pinned to core 1.
 *
 * Its own task rather than an lv_timer: LVGL's handler runs on core 0 and its
 * cadence is set by widget invalidation, which is the wrong pacing for smooth
 * motion. Here the angle advances off the wall clock, so the spin rate is
 * independent of how busy the UI thread is — and the doc's core split (render
 * on one, everything else on the other) falls out naturally. */
/* Target frame period. 20 ms is 50 Hz — above the 40 FPS goal with margin, and
 * there is no point aiming higher: the panel is driven at ~70 Hz and the eye
 * cannot see past it on a slowly turning disc. */
#define FRAME_BUDGET_US   20000

static void Vinyl_Render_Task(void *arg)
{
    const float deg_per_s = (float)VINYL_SPIN_DEG_PER_S;
    int64_t last_us = esp_timer_get_time();
    float angle = 0.0f;

    /* Frame accounting. Smoothness is a bandwidth question, and every previous
     * attempt was judged by eye — log the real rate so "still jagged" can be
     * separated from "drawing at 12 FPS". */
    int64_t report_us = last_us;
    uint32_t frames = 0, draw_us_total = 0, worst_us = 0;

    while (1) {
        const int64_t now_us = esp_timer_get_time();
        const float dt = (float)(now_us - last_us) / 1000000.0f;
        last_us = now_us;

        if (Vinyl_UI_IsPlaying()) {
            angle += deg_per_s * dt;
            if (angle >= 360.0f) angle -= 360.0f;
        }

        /* Draw even while paused: the panel still needs the record present, and
         * a static redraw is the same cost as a moving one. */
        const int64_t t0 = esp_timer_get_time();
#if VINYL_SCANLINE_MODE
        /* Nothing to draw here. The panel pulls each band as it scans it, so
         * this task's only job is to advance the angle the scan will use — the
         * compositing happens in the bounce-empty callback.
         *
         * The loop still runs at the same cadence because the angle must
         * advance smoothly off the wall clock; it simply costs almost nothing
         * now. */
        extern volatile float vinyl_scanline_angle;
        vinyl_scanline_angle = angle;
#else
        Vinyl_Record_Draw(angle);
#endif
        const uint32_t draw_us = (uint32_t)(esp_timer_get_time() - t0);
        draw_us_total += draw_us;
        frames++;

        /* TEMPORARY: draw time bucketed by rotation angle.
         *
         * This is the measurement that decides whether a tiled/swizzled source
         * layout is worth building. The hypothesis is that rotated sampling
         * walks a line at angle -theta through a row-major source, so
         * near-vertical angles touch a fresh cache line per pixel and cost more
         * than near-horizontal ones.
         *
         * If draw time varies strongly with angle, that hypothesis is live and a
         * tile swizzle should flatten it. If it is flat across all buckets, the
         * renderer is purely bandwidth-bound, no layout change can help, and the
         * swizzler can be crossed off without writing it.
         *
         * 12 buckets of 30 degrees. Rotation is symmetric under 180 degrees for
         * cache purposes, but the full circle is kept so an asymmetry would show
         * up rather than being folded away. */
        {
            static uint32_t ang_us[12], ang_n[12];
            const int b = ((int)angle / 30) % 12;
            ang_us[b] += draw_us;
            ang_n[b]++;

            static int64_t ang_report_us;
            if (now_us - ang_report_us >= 6000000) {
                ang_report_us = now_us;
                char line[160];
                int n = 0;
                for (int i = 0; i < 12; i++) {
                    n += snprintf(line + n, sizeof(line) - n, "%lu ",
                                  (unsigned long)(ang_n[i] ? ang_us[i] / ang_n[i] : 0));
                    ang_us[i] = 0;
                    ang_n[i] = 0;
                }
                ESP_LOGW(MAIN_TAG, "draw us by angle (0,30,..330): %s", line);
            }
        }

        /* Worst single frame in the window, and how much of it was the sleep.
         * Averages hid the problem: stage times stayed flat at ~22 ms while
         * the frame rate halved, so the loss was never inside the stages. */
        const uint32_t this_frame_us = (uint32_t)(esp_timer_get_time() - now_us);
        if (this_frame_us > worst_us) worst_us = this_frame_us;

        /* Report every 30 s, and only if the rate has actually dropped.
         *
         * The console is the debugging channel for the WebSocket and the touch
         * driver too, and a healthy render loop has nothing to say. The
         * threshold is what makes this useful: every performance problem in
         * this project was found by the WORST frame, not the average — stage
         * times stayed flat at ~22 ms while single frames hit 160 ms. If that
         * ever comes back, this prints; otherwise it stays quiet. */
        /* 6 s, and unconditional while the renderer is being tuned.
         *
         * The 30 s threshold-gated version is right for a shipped build — a
         * healthy render loop should say nothing — but it makes measuring
         * painful: every parameter change costs a rebuild, a flash and a
         * 30-40 s wait for one number, and if the change happens to land above
         * the threshold it prints nothing at all and the run is wasted. */
        if (now_us - report_us >= 6000000) {
            const float fps = frames * 1000000.0f / (float)(now_us - report_us);
            {
                extern uint32_t vinyl_rec_us_clear, vinyl_rec_us_rot, vinyl_rec_us_push;
                ESP_LOGW(MAIN_TAG,
                         "record slow: %.1f FPS, %u us/frame (scrim %u, rotate %u, push %u) worst %u",
                         fps, (unsigned)(draw_us_total / (frames ? frames : 1)),
                         (unsigned)vinyl_rec_us_clear, (unsigned)vinyl_rec_us_rot,
                         (unsigned)vinyl_rec_us_push, (unsigned)worst_us);
            }
            frames = 0;
            draw_us_total = 0;
            worst_us = 0;
            report_us = now_us;
        }

        /* Sleep only for the time the frame did NOT use.
         *
         * A flat vTaskDelay(16) here was a hard ~25 FPS ceiling: it was added
         * *after* a draw that already took ~23 ms, so every frame cost draw +
         * 16 ms whatever the render loop achieved. Measuring from the top of
         * the frame makes the delay take up the slack instead of adding to it,
         * and a fast frame now actually shows up as a higher rate.
         *
         * Always yields at least one tick — the task must never starve core 1,
         * and at 1000 Hz FreeRTOS that costs at most 1 ms. */
        const int64_t frame_us = esp_timer_get_time() - now_us;
        int32_t sleep_ms = (int32_t)((FRAME_BUDGET_US - frame_us) / 1000);
        if (sleep_ms < 1) sleep_ms = 1;
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    }
}

void app_main(void)
{
    button_Init();
    /* Wireless_Init() removed: it starts a BLE scan the vinyl UI never uses,
     * and Bluetooth costs DRAM plus bus cycles. M3 brings its own WiFi +
     * WebSocket module. */
    Driver_Init();
    /* Before anything can draw: both LVGL's flush and the record task copy into
     * the one framebuffer, and the mutex is what keeps them from interleaving. */
    Vinyl_Panel_LockInit();
    LCD_Init();
    Touch_Init();     /* after I2C (Driver_Init) and panel reset (LCD_Init) */
    SD_Init();

    /* Before LVGL_Init, deliberately. Both compete for internal SRAM, and the
     * record's 115 KB source sprite needs one contiguous block — allocate it
     * after LVGL's draw buffers have fragmented the heap and it silently falls
     * back to PSRAM, which costs ~16 ms per frame in the rotation. LVGL's
     * buffers are the flexible ones: they fall back gracefully and only carry
     * the ring and the text. */
    const bool record_ok = Vinyl_Record_Init();
    if (!record_ok) {
        ESP_LOGE(MAIN_TAG, "record renderer unavailable — disc will not spin");
    }

    /* Also before LVGL_Init, and for the same reason: the text masks want
     * internal SRAM (the compositor reads them every frame while the overlay is
     * up) and an unfragmented heap is the only place to get 52 KB of it. They
     * fall back to PSRAM rather than failing. */
    if (!Vinyl_Text_Init()) {
        ESP_LOGE(MAIN_TAG, "text mask unavailable — metadata will not render");
    }

    /* How much internal SRAM does the rest of boot actually consume?
     *
     * The art source is capped by whatever must be left behind for WiFi, and
     * that figure has only ever been an estimate (~110 KB, inferred from two
     * boot failures). It decides the source diameter, so it is worth measuring
     * rather than guessing: this prints free internal RAM here and again after
     * everything is up, and the difference is the real budget. */
    ESP_LOGW(MAIN_TAG, "internal free BEFORE lvgl/net: %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    LVGL_Init();
/********************* Vinyl UI *********************/
    Vinyl_UI_Init();
    Vinyl_UI_SetCommandHandler(on_vinyl_cmd);
    Vinyl_Net_Init();

    /* The other half of the measurement started above. Whatever is free here is
     * headroom the source sprite could have taken; the difference between the
     * two numbers is what LVGL, the WebSocket server and above all WiFi cost. */
    vTaskDelay(pdMS_TO_TICKS(2000));   /* let WiFi finish its allocations */
    ESP_LOGW(MAIN_TAG, "internal free AFTER lvgl/net: %u B (largest block %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    /* Core 1, away from LVGL and the RGB panel's bounce-buffer ISR on core 0.
     *
     * Priority 5, above app_main's LVGL loop (priority 1) and the driver poll
     * (3). It was 2, below both, and the symptom was unmissable once the worst
     * frame was logged rather than the average: a track change's art bake runs
     * as an lv_timer on core 0 and would hold the PSRAM bus long enough to
     * stretch single frames to ~160 ms against a 20 ms budget.
     *
     * Raising it is safe because this task sleeps for the rest of every frame
     * — it takes what it needs and yields, so nothing below it is starved.
     * WiFi's own tasks sit at 23 and are untouched by this. */
    if (record_ok) {
        xTaskCreatePinnedToCore(
            Vinyl_Render_Task,
            "vinyl_render",
            4096,
            NULL,
            5,
            NULL,
            1);
    }

    lv_timer_create(Vinyl_SelfTest, 250, NULL);
    /* Let LVGL set the pace. The stock loop slept a fixed 10 ms before every
     * handler call, which capped the whole UI at ~100 Hz before rendering time
     * was even counted — metadata fades got only a handful of steps and looked
     * laggy. lv_timer_handler() returns when it next needs servicing; sleeping
     * exactly that long keeps animations at full rate and still yields the CPU
     * when there is genuinely nothing to draw. */
    while (1) {
        uint32_t next_ms = lv_timer_handler();
        if (next_ms == LV_NO_TIMER_READY) next_ms = 10;
        if (next_ms < 1) next_ms = 1;     /* always yield to lower-prio tasks */
        if (next_ms > 20) next_ms = 20;   /* stay responsive to touch */
        vTaskDelay(pdMS_TO_TICKS(next_ms));
    }
}
