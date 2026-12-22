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
#include "Vinyl_Boot.h"
#include "Vinyl_Net.h"
#include "GT911.h"
#include "BAT_Driver.h"
#include "Vinyl_Panel.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/temperature_sensor.h"

static const char *MAIN_TAG = "Vinyl";

/* Render telemetry, written by the render task on core 1 and printed by an
 * lv_timer on core 0. The split exists because ESP_LOGx blocks on USB-CDC and
 * must never be called from the render task - see Vinyl_Render_Task. */
uint32_t vinyl_fps_x10, vinyl_frame_us, vinyl_worst_us, vinyl_stats_seq;
/* Worst full loop iteration, and what the draw and the sleep were on that same
 * iteration. iter - draw - slept = time the task was NOT SCHEDULED. */
uint32_t vinyl_iter_max, vinyl_iter_draw, vinyl_iter_slept;
/* Frame PERIOD spread over the report window, in us.
 *
 * Distinct from vinyl_frame_us, which is DRAW time. Smooth rotation depends on
 * the period being constant, not on the draw being fast: the angle advances off
 * the wall clock, so an uneven period means an uneven angular step even at a
 * perfectly good average frame rate. min/max is what shows that directly - a
 * healthy paced loop has them within a millisecond or two of each other. */
uint32_t vinyl_period_min, vinyl_period_max;
static uint32_t draw_us_prev, slept_us_prev;

/* On-die temperature sensor. NULL if it could not be installed, in which case
 * the reading is simply omitted rather than the report being lost. */
static temperature_sensor_handle_t temp_handle;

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
    /* Core 0, priority 1 - NOT core 1.
     *
     * This is the stutter fix. This task polls three I2C devices (IMU, RTC,
     * battery) every 100 ms, and it was pinned to core 1 alongside the render
     * task. I2C transactions block for milliseconds at a time, and the render
     * task cannot pre-empt what it is waiting on, so every poll stole a slice of
     * a frame on the one core that has to hit a 30 ms budget.
     *
     * Measured with a total-vs-stages probe: on a spiking interval the draw
     * itself took 28.6 ms while the FRAME took 99.2 ms - i.e. ~70 ms of a frame
     * during which the render task simply was not running. The period of the
     * spikes matched this task's 100 ms poll. Three previous attempts to fix the
     * stutter inside the renderer (bigger bands, memset clear, lock-free LVGL
     * flush) changed nothing, because the time was never being spent there.
     *
     * The original comment argued for core 1 to keep both CPUs off the PSRAM
     * cache at once. That reasoning applied when this task shared a core with
     * LVGL's compositing; now the render task owns core 1 and is the thing that
     * must not be interrupted, while core 0 runs LVGL, WiFi and the WebSocket -
     * all of which already tolerate being descheduled.
     *
     * Priority 1 as well as core 0: nothing here is time-critical. Sensor
     * readings feed a UI that does not display them. */
    xTaskCreatePinnedToCore(
        Driver_Loop,
        "Other Driver task",
        4096,
        NULL,
        1,
        NULL,
        0);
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
__attribute__((unused))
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

/* Floor on the frame PERIOD, used when the draw overruns the budget.
 *
 * This is the rotation-stutter fix, and the reasoning is worth keeping because
 * the symptom does not point at the cause.
 *
 * Measured on hardware with the helper disconnected: the draw costs 27-31 ms
 * against a 20 ms budget, so (FRAME_BUDGET_US - frame_us) is negative on every
 * single frame and the sleep clamps to the 4 ms minimum. The frame PERIOD is
 * therefore draw + 4 ms, and it inherits every millisecond of variance the draw
 * has - `push` alone swung 7.2-9.9 ms between report windows.
 *
 * The angle comes off the wall clock, so a variable period does not change the
 * spin RATE - but it does change how far the disc moves between two frames.
 * Consecutive steps of 27, 31, 28, 31 ms are a 15% swing in angular step, and
 * on a slowly-turning high-contrast edge that reads exactly as judder. This is
 * why "the rotation stutters" survived every fix aimed at the average frame
 * time: the average was never the problem.
 *
 * Pacing to an absolute deadline that is a MULTIPLE of the tick makes the
 * period constant instead. 32 ms (31.25 FPS) is the smallest multiple of the
 * 1 ms tick that clears the measured worst frame with margin, so the deadline
 * is met every time and the step between frames is identical.
 *
 * Cost is ~1 FPS at the current draw time and nothing at all once the draw is
 * faster. That is the right trade: a steady 31 FPS looks materially smoother
 * than a 28-31 FPS sawtooth, because smooth motion is about the CONSISTENCY of
 * the step, not its size. */
/* 44 ms. Raised from 32 after measuring WHY the stutter survived the pacing
 * fix, which is a different reason than the one that motivated it.
 *
 * The draw cost is ANGLE-DEPENDENT once real artwork is loaded, by about 1.6x
 * between the best and worst rotation angle. That is not new - the handoff
 * measured it at 1.6x and set it aside as second-order - but it is exactly
 * what this floor has to be sized against, and 32 ms was below the worst case:
 *
 *     blank disc      rotate 16.2-16.4 ms   (uniform source: every angle same)
 *     384 px artwork  rotate 18.7-31.4 ms   (ratio 1.68)
 *     320 px artwork  rotate 16.8-24.5 ms   (ratio 1.46)
 *
 * With a 32 ms floor the cheap angles were paced and the expensive ones
 * overran, so the deadline re-anchored and the period became draw + 4 ms. The
 * period therefore ALTERNATED between 32 ms and ~41 ms in step with the
 * rotation - measured as "period 37000-40002" where it should have read a flat
 * 32000. A period that swings with the angle is precisely the judder the
 * pacing exists to remove; the floor was simply in the wrong place.
 *
 * 44 ms clears the worst angle (rotate 31.4 + push 9.9 + scrim 2.5 = 43.8) with
 * the whole range underneath it, so every frame hits the same deadline and the
 * angular step is constant. It costs frame rate on the cheap angles - a flat
 * 22.7 FPS rather than a 25-32 FPS sawtooth - and that is the right trade for
 * the same reason as before: smooth motion is about the CONSISTENCY of the
 * step, not its size. A steady 22.7 reads better than a variable 28.
 *
 * The source size was tested as an alternative and does NOT fix this. 320 px
 * lowers the peak but keeps the 1.46x swing, and nothing that fits in internal
 * SRAM (~218 px at this reserve) is worth the sharpness. The angle-dependence
 * is a property of walking a large PSRAM buffer at a rotated stride, so the
 * only real cures are a smaller source or a tile/Morton swizzle of it - and the
 * handoff already priced the swizzle at 10-20%% for a rewrite.
 *
 * If the draw ever gets genuinely faster, LOWER THIS to match. It is a floor
 * sized to a measurement, not a constant. */
#define FRAME_PERIOD_MIN_US  44000

/* Prints render telemetry from core 0.
 *
 * The render task publishes numbers into globals and bumps a sequence counter;
 * this picks them up and logs them. Logging cannot happen on the render task
 * because ESP_LOGx blocks on USB-CDC - that was the source of a periodic ~70 ms
 * frame stall that looked like a rendering fault for a long time.
 *
 * Only prints when a frame actually missed budget, so a healthy board is quiet. */
static void Vinyl_StatsReport(lv_timer_t *t)
{
    LV_UNUSED(t);
    static uint32_t last_seq;
    const bool fresh = (vinyl_stats_seq != last_seq);
    if (fresh) last_seq = vinyl_stats_seq;
    bool wf_fired = false;

    extern uint32_t vinyl_rec_us_clear, vinyl_rec_us_rot, vinyl_rec_us_push;
    extern uint32_t vinyl_rec_us_total, vinyl_rec_us_pre, vinyl_rec_us_gapmax;


    /* Rate-limited to one line per report window AND only when a frame missed
     * budget. Even so this is USB-CDC and it blocks; it runs on core 0 so it
     * cannot stall the renderer directly, but a burst of console output can
     * still delay LVGL enough to matter. */
    /* Period spread is reported unconditionally at a low rate, because it is
     * the number that says whether the rotation is SMOOTH - and a loop can be
     * perfectly smooth while still tripping the "missed budget" test below.
     *
     * Counted per CALL (1 s), not per fresh window: this body only runs when
     * the render task has published a new 6 s window, so counting inside that
     * gate printed once every 36 s and left five windows in six unobserved -
     * exactly the windows a sporadic fault lives in. */
    static uint32_t spread_seq;
    if (++spread_seq >= 6) {
        spread_seq = 0;
        /* Heap on the same line as the period.
         *
         * Both buffers this renderer allocates lazily (pending_art,
         * xfade_from) are cached rather than freed, so a track change should
         * move these numbers exactly once and then never again. Printing them
         * on a slow timer makes a leak show up as a trend across a soak
         * instead of needing a deliberate hunt - and costs one line every
         * ~6 s, on core 0, where logging is safe. */
        /* The iteration probe, RE-ENABLED. See §11.4 in the handoff: this is
         * the tool that tells a slow DRAW apart from a scheduling stall, and
         * the two need completely different fixes.
         *
         * iter is the worst full loop iteration in the window; draw and slept
         * are what those were on that same iteration. The residual -
         * iter - draw - slept - is time the render task was READY BUT NOT
         * RUNNING, i.e. pre-empted by something on its own core. If that
         * number is large the problem is scheduling and no amount of
         * optimising the renderer will touch it. */
        /* Die temperature.
     *
     * Added because the board was reported as running hot to the touch, and
     * "hot" is not a number. The S3's internal sensor reads the die, not the
     * case, so it runs above whatever a finger feels - but it is the figure
     * that matters for throttling and for lifetime, and it is the only one
     * available without instrumenting the hardware.
     *
     * Reference points for this chip: ~50-60 C is unremarkable for a board
     * driving an RGB panel continuously at 240 MHz with the radio awake;
     * sustained operation above ~80 C is worth acting on. */
    float die_c = 0.0f;
    if (temp_handle != NULL) {
        temperature_sensor_get_celsius(temp_handle, &die_c);
    }

    const uint32_t resid = (vinyl_iter_max > vinyl_iter_draw + vinyl_iter_slept)
                             ? vinyl_iter_max - vinyl_iter_draw - vinyl_iter_slept
                             : 0;
        ESP_LOGI(MAIN_TAG,
                 "period %u-%u (spread %u)  iter %u = draw %u + slept %u + STALL %u"
                 "  heap: int %u / psram %u  die %.1f C",
                 (unsigned)vinyl_period_min, (unsigned)vinyl_period_max,
                 (unsigned)(vinyl_period_max - vinyl_period_min),
                 (unsigned)vinyl_iter_max, (unsigned)vinyl_iter_draw,
                 (unsigned)vinyl_iter_slept, (unsigned)resid,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), die_c);
    }

    /* The fade window, reported on its own.
     *
     * §18's fault was invisible to every other number here because a ~1 s run
     * of slow frames inside a 6 s average barely moves the mean, and the
     * min/max period measures adjacent-frame jitter, which is a different
     * quantity. This fires once per completed crossfade and says what the fade
     * actually cost: how long it ran in wall clock against the VINYL_ART_XFADE_MS
     * it was asked for, how many frames fitted in that time, and the worst and
     * mean cost of the mix itself.
     *
     * READ IT AS: `ms` far above VINYL_ART_XFADE_MS, or `frames` far below
     * ms/period, means the fade is still stealing the frame rate. With the
     * annulus mix the two should agree. */
    {
        extern uint32_t vinyl_xfade_frames, vinyl_xfade_us, vinyl_xfade_worst_us;
        extern uint32_t vinyl_xfade_mix_us, vinyl_xfade_seq;
        static uint32_t last_xf_seq;
        if (vinyl_xfade_seq != last_xf_seq) {
            last_xf_seq = vinyl_xfade_seq;
            const unsigned f = vinyl_xfade_frames ? vinyl_xfade_frames : 1;
            ESP_LOGW(MAIN_TAG,
                     "xfade: %u ms over %u frames (%u ms/frame), "
                     "mix worst %u us, mean %u us",
                     (unsigned)(vinyl_xfade_us / 1000),
                     (unsigned)vinyl_xfade_frames,
                     (unsigned)(vinyl_xfade_us / 1000 / f),
                     (unsigned)vinyl_xfade_worst_us,
                     (unsigned)(vinyl_xfade_mix_us / f));
        }
    }

    /* Worst single frame since the last report, with its stage breakdown.
     *
     * The averages above cannot see a 100 ms frame among ~130 normal ones; the
     * eye can. This names WHICH stage owned the slow frame:
     *   rot   - rotation reads stalled (PSRAM contention)
     *   scrim - overlay work (crossfade / metadata reveal)
     *   push  - framebuffer write lost arbitration
     *   pre   - once-per-frame prologue
     *   gap   - time BETWEEN bands: the task was not running at all
     *           (pre-empted, or the cache was disabled by a flash op) */
    {
        extern uint32_t vinyl_wf_total, vinyl_wf_rot, vinyl_wf_scrim;
        extern uint32_t vinyl_wf_push, vinyl_wf_pre, vinyl_wf_gap;
        extern uint32_t vinyl_wf_bandmax;
        extern int64_t  vinyl_wf_at_us;
        extern uint32_t vinyl_wf_seq;
        static uint32_t last_wf_seq;
        if (vinyl_wf_seq != last_wf_seq) {
            last_wf_seq = vinyl_wf_seq;
            /* bandmax is the discriminator: one band carrying nearly all of
             * rot means the task STALLED mid-band (a floating task on core
             * 1, or the flash cache disabled under us); every band a few ms
             * means the PSRAM bus was merely SHARED. Normal band time is
             * well under 1 ms. */
            ESP_LOGW(MAIN_TAG,
                     "worst frame @%lldms: tot %u = rot %u + scrim %u + push %u"
                     " + pre %u + gap %u | bandmax %u",
                     (long long)(vinyl_wf_at_us / 1000),
                     (unsigned)vinyl_wf_total, (unsigned)vinyl_wf_rot,
                     (unsigned)vinyl_wf_scrim, (unsigned)vinyl_wf_push,
                     (unsigned)vinyl_wf_pre, (unsigned)vinyl_wf_gap,
                     (unsigned)vinyl_wf_bandmax);
            vinyl_wf_total = 0;      /* re-arm for the next window */
            wf_fired = true;
        }
    }

    /* Per-task CPU accounting around a contention event.
     *
     * bandmax proved the 20-second events are bus CONTENTION - every band
     * uniformly slower - so the question is who else is touching PSRAM.
     * Snapshots of vTaskGetRunTimeStats are taken every second regardless;
     * when a worst frame fires, the next four snapshots are printed so the
     * culprit shows up as a delta between consecutive captures. A contender
     * that burns CPU names itself here; an empty diff means the master is
     * pure DMA (WiFi RX most likely) and no task will ever show it. */
    {
        static char rts_buf[2048];
        static uint32_t rts_pending = 0;
        vTaskGetRunTimeStats(rts_buf);
        if (wf_fired) {
            rts_pending = 4;
        } else if (rts_pending > 0) {
            rts_pending--;
        }
        if (wf_fired || rts_pending > 0) {
            printf("== rts @%lldms ==\n%s",
                   (long long)(esp_timer_get_time() / 1000), rts_buf);
        }
    }

    if (vinyl_fps_x10 < 350 || vinyl_worst_us > 40000) {
        ESP_LOGW(MAIN_TAG,
                 "record: %.1f FPS, %u us/frame (scrim %u, rotate %u, push %u"
                 " pre %u tot %u gap %u) worst %u",
                 vinyl_fps_x10 / 10.0f, (unsigned)vinyl_frame_us,
                 (unsigned)vinyl_rec_us_clear, (unsigned)vinyl_rec_us_rot,
                 (unsigned)vinyl_rec_us_push, (unsigned)vinyl_rec_us_pre,
                 (unsigned)vinyl_rec_us_total, (unsigned)vinyl_rec_us_gapmax,
                 (unsigned)vinyl_worst_us);
    }
}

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
        /* Wall-clock accounting for the WHOLE loop iteration.
         *
         * draw_us covers Vinyl_Record_Draw. This covers everything else: the
         * vTaskDelay at the bottom, and any time the scheduler simply does not
         * run this task. If (iter - draw - slept) is large, the task was
         * pre-empted, and by something that does not show up in any of the
         * render timers. */
        static int64_t prev_iter_us;
        if (prev_iter_us) {
            const uint32_t iter_us = (uint32_t)(now_us - prev_iter_us);
            if (iter_us > vinyl_iter_max) {
                vinyl_iter_max   = iter_us;
                vinyl_iter_draw  = draw_us_prev;
                vinyl_iter_slept = slept_us_prev;
            }
            if (iter_us > vinyl_period_max) vinyl_period_max = iter_us;
            if (iter_us < vinyl_period_min || vinyl_period_min == 0)
                vinyl_period_min = iter_us;
        }
        prev_iter_us = now_us;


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
        draw_us_prev = draw_us;
        frames++;
        if (draw_us > worst_us) worst_us = draw_us;

        /* Telemetry is PUBLISHED here and LOGGED elsewhere.
         *
         * Nothing in this task may call ESP_LOGx. The console goes out over
         * USB-CDC, which blocks until the host drains it - tens of milliseconds
         * - and a log from core 1 stalls the frame it is reporting on. That was
         * the stutter: a 6-second profiler log turned single frames from 30 ms
         * into 98 ms. Storing the numbers and letting a core-0 timer print them
         * keeps the measurement without the cost. */
        if (now_us - report_us >= 6000000) {
            vinyl_fps_x10   = (uint32_t)(frames * 10000000.0f / (float)(now_us - report_us));
            vinyl_frame_us  = draw_us_total / (frames ? frames : 1);
            vinyl_worst_us  = worst_us;
            vinyl_stats_seq++;          /* consumed by the reporter on core 0 */
            frames = 0;
            draw_us_total = 0;
            worst_us = 0;
            vinyl_iter_max = 0;   /* same window as worst_us, so they compare */
            vinyl_period_min = 0;
            vinyl_period_max = 0;
            report_us = now_us;
        }

        /* The angle-bucket profiler that used to live here has been REMOVED.
         *
         * It logged a 12-bucket histogram every 6 seconds, and that log call was
         * the stutter. ESP_LOGW goes out over USB-CDC, which blocks until the
         * host drains its buffer - tens of milliseconds - and it was being made
         * from the render task on core 1, so the whole frame stalled behind it.
         *
         * The evidence, once the timers were fine-grained enough to see it: on a
         * spiking interval the draw was fully accounted for (tot 29988 us, and
         * the gap between bands was 2 us) while the FRAME took 97767 us. All of
         * the missing ~68 ms was outside the draw, in the render loop itself,
         * and it recurred on the profiler's 6 second period.
         *
         * Its question was answered anyway: draw time was flat across angle
         * buckets, so the renderer is bandwidth-bound and a tile/Morton swizzle
         * of the source would not help.
         *
         * LESSON: do not log from the render task. The per-frame telemetry below
         * is rate-limited to once every 6 seconds AND only fires when a frame
         * misses budget, which is rare enough not to matter - but anything more
         * frequent will show up as exactly this kind of periodic hitch.
         */

        /* Sleep only for the time the frame did NOT use.
         *
         * A flat vTaskDelay(16) here was a hard ~25 FPS ceiling: it was added
         * *after* a draw that already took ~23 ms, so every frame cost draw +
         * 16 ms whatever the render loop achieved. Measuring from the top of
         * the frame makes the delay take up the slack instead of adding to it,
         * and a fast frame now actually shows up as a higher rate.
         *
         * MINIMUM YIELD 4 ms, not 1 — this is the album-art transfer fix.
         *
         * A frame now costs ~30 ms against a 20 ms budget, so the computed
         * sleep was negative on almost every frame and clamped to 1 ms. This
         * task is priority 5, pinned to core 1, and so is the HTTP server's:
         * yielding 1 ms in 30 left the receive path essentially starved, and
         * the effect on a 200 KB art frame was dramatic and BIMODAL - measured
         * on hardware at 0 ms when the link was idle against 4.1 s and 11.9 s
         * (17 KB/s) while the disc was drawing. It is not a bandwidth limit;
         * it is the network task not being scheduled.
         *
         * Note this is why raising CONFIG_LWIP_TCP_WND_DEFAULT did not help:
         * a bigger window cannot be drained by a task that never runs.
         *
         * 4 ms of every ~34 ms is ~12% of core 1 handed to the network, which
         * costs about 1 FPS and buys back an art transfer measured in
         * milliseconds instead of seconds. The spin is time-based (the angle
         * comes off esp_timer), so a slightly lower frame rate does not slow
         * the record down - it only makes the motion very slightly coarser. */
        /* Absolute-deadline pacing. See FRAME_PERIOD_MIN_US.
         *
         * `deadline` advances by a FIXED period rather than being recomputed
         * from "now" each frame, so a frame that runs long is absorbed by the
         * next one instead of shifting every subsequent frame - which is what
         * makes the angular step between frames constant.
         *
         * The 4 ms minimum yield is preserved exactly as before: it is the
         * album-art transfer fix (the HTTP server task shares this core and
         * this priority, and starving it turned a 40 KB cover into a
         * multi-second transfer). Pacing must never reduce the yield below it,
         * so the deadline is pushed out if honouring it would. */
        static int64_t deadline;
        const int64_t frame_end = esp_timer_get_time();
        const int64_t frame_us = frame_end - now_us;

        /* Suspend the floor while the metadata reveal is in motion.
         *
         * The floor exists to keep the ANGULAR STEP constant, because the
         * rotation angle advances off the wall clock and an uneven period is
         * what reads as judder. That argument depends on there being sustained
         * motion to judge - and during a reveal there is not: the disc turns
         * 9 deg/s, so the 380 ms rise covers 3.4 degrees and the 450 ms fade
         * covers 4.0. Judder across four degrees is not perceptible.
         *
         * The text, meanwhile, is the thing being watched, and at a 44 ms
         * period the whole rise is 8.6 frames - the block jumps 2.1 px at a
         * time and the opacity moves 30 levels a step. That is the coarseness
         * being complained about, and it is a frame-count problem, not an
         * easing one.
         *
         * So for the ~0.8 s the overlay is moving, run as fast as the draw
         * allows and let the period vary. The trade is deliberately the
         * reverse of the steady state: there, constant period beats frame
         * rate; here, frame rate beats constant period, because what the eye
         * is tracking has changed.
         *
         * HOLD is excluded - nothing moves during the 4 s dwell, so extra
         * frames there would be pure waste. */
        const bool meta_moving = Vinyl_Record_MetaAnimating();

        int64_t target = (frame_us < FRAME_BUDGET_US)
                       ? now_us + FRAME_BUDGET_US
                       : now_us + (meta_moving ? (int64_t)FRAME_BUDGET_US
                                               : (int64_t)FRAME_PERIOD_MIN_US);

        /* Re-anchor if we have fallen more than a whole period behind (a track
         * change's decode, or a long pre-emption). Without this the loop would
         * chase an unreachable deadline and free-run at zero sleep until it
         * caught up, which is the jitter this exists to remove. */
        const int64_t period = meta_moving ? (int64_t)FRAME_BUDGET_US
                                           : (int64_t)FRAME_PERIOD_MIN_US;
        if (deadline < frame_end || deadline > target + period) {
            deadline = target;
        } else {
            deadline += period;
        }

        int32_t sleep_ms = (int32_t)((deadline - frame_end) / 1000);
        if (sleep_ms < 4) sleep_ms = 4;      /* network yield floor, unchanged */
        slept_us_prev = (uint32_t)sleep_ms * 1000u;
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    }
}

/* One-shot internal-heap report, 2 s after boot.
 *
 * WiFi allocates internal RAM as traffic arrives rather than all at init, so
 * the number that matters for sizing the art source is the one after the radio
 * has settled - not the one at the end of Vinyl_Net_Init. This is that
 * measurement, moved off the boot path onto a timer so it costs no startup
 * time. See the art-source comment in Vinyl_Record.h for what it feeds. */
static void Vinyl_HeapReport(lv_timer_t *t)
{
    LV_UNUSED(t);
    ESP_LOGW(MAIN_TAG, "internal free AFTER lvgl/net: %u B (largest block %u B)",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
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

    /* SD_Init() is NOT called. Nothing in this firmware reads the card.
     *
     * The only consumer was LVGL_Example.c's info page, which has not been
     * built since the vinyl UI replaced the demo. Meanwhile the call cost
     * ~40 ms of every boot failing to find a card that is normally absent:
     *
     *     I (937) SD: Initializing SD card
     *     E (975) sdmmc_common: sdmmc_init_ocr: send_op_cond (1) returned 0x107
     *     E (976) SD: Failed to initialize the card (ESP_ERR_TIMEOUT)
     *
     * It was also configured with format_if_mount_failed = true, which would
     * PARTITION AND FORMAT any card whose filesystem it could not mount. For a
     * feature nothing uses, that is a real hazard for no benefit.
     *
     * The driver is still compiled and SD_Init() still works if a future
     * feature wants it - the SD cover cache in docs/handoff.md 10.9 is the
     * likely candidate. Turn the auto-format off before using it. */

    /* Before LVGL_Init, deliberately. Both compete for internal SRAM, and the
     * record's 115 KB source sprite needs one contiguous block — allocate it
     * after LVGL's draw buffers have fragmented the heap and it silently falls
     * back to PSRAM, which costs ~16 ms per frame in the rotation. LVGL's
     * buffers are the flexible ones: they fall back gracefully and only carry
     * the ring and the text. */
    /* Before the record, so the intro is armed and its geometry built before
     * the render task can draw a single frame. It allocates nothing. */
    Vinyl_Boot_Init();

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

    /* The other half of the measurement started above, WITHOUT blocking boot.
     *
     * This used to be a flat vTaskDelay(2000) followed by the log, sitting
     * between Vinyl_Net_Init and the creation of the render task - so the disc
     * did not start spinning until two seconds after the network was up, for
     * the sake of a diagnostic print. The measurement is still worth having
     * (it is what sizes the art source against WiFi's runtime allocations),
     * but it belongs on a timer, not on the critical path.
     *
     * Deferred to an lv_timer that fires once at the same 2 s mark and then
     * deletes itself. Same number, none of the delay. */
    lv_timer_t *heap_report = lv_timer_create(Vinyl_HeapReport, 2000, NULL);
    if (heap_report) lv_timer_set_repeat_count(heap_report, 1);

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
        /* Priority 4, dropped from 5.
         *
         * esp_http_server's task also runs at 5, so at equal priority the two
         * only interleaved when this task chose to yield - and with frames
         * overrunning the budget it yielded the bare minimum. A 200 KB art
         * frame took 4-12 seconds as a result.
         *
         * At 4 the network task pre-empts rendering whenever data arrives,
         * which is the correct precedence: a dropped frame is invisible, a
         * stalled transfer is a cover that takes ten seconds to appear. Still
         * above app_main's LVGL loop (1) and the driver poll (3), so the
         * original reason for raising it - an art bake on core 0 stretching
         * frames to 160 ms - is unaffected. WiFi's own tasks sit at 23. */
        xTaskCreatePinnedToCore(
            Vinyl_Render_Task,
            "vinyl_render",
            4096,
            NULL,
            5,
            NULL,
            1);
    }

    /* Vinyl_SelfTest is NOT started any more.
     *
     * It existed to drive the UI with fake tracks before there was a PC helper,
     * and it is now actively harmful: every synthetic track change allocated
     * 460 KB of PSRAM, filled 147k pixels, pushed it through SetAlbumArt (which
     * runs a full crossfade) and freed it - all on core 0, saturating the PSRAM
     * bus that the record renderer reads its source from.
     *
     * That was the residual stutter. With the helper disconnected the spikes
     * still appeared (worst 99-106 ms against a ~30 ms draw), and they tracked
     * this timer rather than anything on the network. Its own comment had
     * already recorded causing "worst-case frames of ~120 ms" for the same
     * reason; the 250 ms period made it a permanent background load.
     *
     * The real helper has covered this since M4. To bring the fake tracks back
     * for bring-up on a board with no PC, re-enable this line. */
    /* lv_timer_create(Vinyl_SelfTest, 250, NULL); */
    /* Core 0 telemetry printer - see Vinyl_StatsReport. */
    /* Die temperature sensor. -10..80 C is the range that covers everything
     * this board should ever see indoors; the driver picks the matching
     * calibration point. Non-fatal if it fails - the telemetry just omits it. */
    {
        temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
        if (temperature_sensor_install(&tcfg, &temp_handle) != ESP_OK ||
            temperature_sensor_enable(temp_handle) != ESP_OK) {
            ESP_LOGW(MAIN_TAG, "die temperature sensor unavailable");
            temp_handle = NULL;
        }
    }
    lv_timer_create(Vinyl_StatsReport, 1000, NULL);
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
