#include "Vinyl_Boot.h"
#include "Vinyl_UI.h"
#include "Vinyl_Record.h"
#include "Vinyl_Lottie.h"

#include <math.h>
#include <string.h>
#include "esp_timer.h"
#include "esp_log.h"

/* ── The startup animation ──────────────────────────────────────────────────
 *
 * The artwork is the supplied Lottie file ("29 - Music"): a vinyl record with
 * label rings and a spindle hole, and a pair of sound-wave arcs that turn a
 * full revolution once a second.
 *
 * HOW IT GETS HERE. Lottie is JSON - bezier paths, keyframes, transforms -
 * and none of that is parsed on the device. tools/lottie_to_c.py rasterises
 * the two layers offline into 8-bit coverage masks and emits them as SPARSE
 * POINT LISTS: only lit pixels, packed as (y << 20) | (x << 8) | alpha. The
 * dense form was 57,600 bytes per mask of which ~96% were zeros; the sparse
 * form is ~1,500 points for the note and ~1,900 for the record, and the draw
 * loop iterates exactly the pixels it will paint.
 *
 * The rotation is NOT baked. The source loops over 48 frames, but storing 48
 * rotated copies would cost 48x the memory and quantise the motion to the
 * source's frame rate. Instead the note's mask is exported with its rotation
 * anchor at the mask centre, and this file spins it with the same integer
 * sin/cos table the rest of the renderer uses - so the motion is continuous at
 * whatever rate the panel achieves, and costs two multiplies per point.
 *
 * Composited into the record's band buffer, like the text and the ring: the
 * record is the only writer of panel pixels, and a second writer is the bug
 * this architecture exists to prevent. No framebuffer of its own, and no
 * allocation after init.
 *
 * COLOUR: exactly as authored. Every fill in the source is pure white or pure
 * black (verified: 8 white, 1 black), which is why only coverage is stored -
 * the mask IS the image. Coverage is therefore painted WHITE over the black
 * field, and the black centre disc is simply the field showing through where
 * the mask has no coverage.
 *
 * An earlier revision tinted this amber, on the theory that a warm VU-meter
 * colour would make the intro feel like part of this UI rather than a stock
 * asset. On the panel it read as a muddy yellow: RGB565 green has 6 bits to
 * red and blue's 5, so an amber that looks right as three floats lands green-
 * heavy once quantised, and it was being applied to the record's rings as well
 * as the note. The asset was designed white-on-black; render it that way. */

static const char *BOOT_TAG = "VinylBoot";

/* ── The intro is WHITE-GROUND, dark-artwork ────────────────────────────────
 *
 * The Lottie's own composition has no background layer: it is white shapes on
 * transparency, with one black fill for the label face. Rendered straight onto
 * the panel that gives white artwork on black, because black is what the band
 * loop memsets the frame to.
 *
 * The requested look is the other way round - a WHITE field with a BLACK record
 * in the middle - which is also how the asset reads in any Lottie previewer,
 * since those composite onto white paper by default. So the ground is filled
 * white here and the artwork's coverage is painted in ink.
 *
 * This is a straight inversion, not a re-authoring: the exported masks are pure
 * COVERAGE (see tools/lottie_to_c.py - it stores alpha only, precisely because
 * every fill in the source is pure white or pure black), so which colour the
 * coverage is painted in is a decision made here and nowhere else.
 *
 * Note the label centre comes out correct for free. The exporter skips the
 * black backdrop group and the rings are drawn with an even-odd hole, so the
 * centre of the disc simply has no coverage - and with a white ground it stays
 * white, exactly as the source shows it. */

/* The ground: white. */
#define BOOT_BG_565     0xFFFF

/* The ink: the same near-black the disc uses (0x101012), so the handoff into
 * the record has nothing to step across at the moment the two swap over. */
#define BOOT_FG_R       2
#define BOOT_FG_G       4
#define BOOT_FG_B       2

static vinyl_boot_state_t state = VINYL_BOOT_INTRO;
static int64_t  state_since_us;
/* volatile: these are written by core 0 and read by the render task on core 1.
 *
 * The concern is NOT tearing - both are single naturally-aligned bools, so
 * loads and stores are already atomic on the LX7. It is that nothing in THIS
 * translation unit writes them, so at -O2 the compiler is entitled to hoist
 * the reads out of the render loop and cache them in a register forever. The
 * state machine would then sit in CONNECT permanently with a perfectly good
 * helper attached, and it would look exactly like a logic bug.
 *
 * volatile is sufficient here and an atomic is not needed: each flag is
 * independent, there is no compound state to keep consistent, and a one-frame
 * delay in observing either is invisible. */
static volatile bool helper_connected;
static volatile bool art_ready;
static uint32_t record_opa;          /* 0..256 */

/* ── Per-frame state, built by Vinyl_Boot_Tick, read by every band ──────────
 *
 * The band callback runs ~30 times per frame, so ANYTHING that depends only
 * on the frame belongs here rather than in the band. Two separate versions of
 * this file got that wrong and both showed up the same way in the telemetry -
 * a `scrim` stage of 15-20 ms instead of a fraction of a millisecond:
 *
 *   - walking the whole 1,468-point note list per band (~44k iterations/frame)
 *   - re-deriving the rotation from esp_timer inside the band, so the "has the
 *     angle changed" cache never hit AND different bands of one frame could
 *     see different angles, which shears the glyph where bands meet.
 *
 * Now the tick rotates the note once, buckets the result by destination row,
 * and the band does a bounded lookup. Every band of a frame necessarily sees
 * one consistent image. */
/* Per-row extent of the inscribed disc, so the white ground stops at the
 * circle rather than filling the square panel. Built once in Vinyl_Boot_Init.
 * 1920 bytes of internal SRAM; see the note at the fill site for why this is
 * not shared with the record's identical table. */
static int16_t  ground_x0[VINYL_DISPLAY_D];
static int16_t  ground_x1[VINYL_DISPLAY_D];

static int32_t  frame_layer;             /* 0..256 global fade */
static int32_t  frame_zoom;              /* 8.8 record scale */
static uint32_t note_scat[VINYL_LOTTIE_NOTE_N];   /* (y<<20)|(x<<8)|alpha */
static uint16_t note_rows[VINYL_DISPLAY_D + 1];   /* row -> first index */
static bool     frame_ready;

/* No per-row geometry tables here.
 *
 * Earlier revisions drew the intro procedurally - a sweeping rim annulus and
 * expanding groove arcs - and needed per-row half-widths, disc spans and an
 * integer sqrt to do that without a sqrt per pixel. All of it is gone: the
 * visuals come from the Lottie artwork as sparse point lists, so the draw loop
 * walks lit pixels directly and never asks how wide a row is. */

static inline uint16_t pack565(uint32_t r, uint32_t g, uint32_t b)
{
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* Blend `a` (0..256) of the foreground colour over an existing pixel.
 *
 * Per-channel, never on the packed word. The packed lerp
 * ((s - d) * a >> 8) + d underflows across channel boundaries when a channel
 * of src is darker than dst - that bug rendered near-white text magenta once
 * already (see blend565 in Vinyl_Record.cpp). Not repeating it here. */
static inline uint16_t blend_fg(uint16_t dst, uint32_t a)
{
    if (a == 0) return dst;
    if (a >= 256) return pack565(BOOT_FG_R, BOOT_FG_G, BOOT_FG_B);
    const uint32_t inv = 256 - a;
    const uint32_t r = (((dst >> 11) & 0x1F) * inv + BOOT_FG_R * a) >> 8;
    const uint32_t g = (((dst >>  5) & 0x3F) * inv + BOOT_FG_G * a) >> 8;
    const uint32_t b = (( dst        & 0x1F) * inv + BOOT_FG_B * a) >> 8;
    return pack565(r, g, b);
}

/* Smoothstep, 0..256 in and out. Eases both ends so nothing starts or stops
 * abruptly - the same curve the art crossfade uses. */
static inline int32_t smoothstep256(int32_t t)
{
    if (t <= 0) return 0;
    if (t >= 256) return 256;
    return (t * t * (3 * 256 - 2 * t)) >> 16;
}

/* Sine table, 256 entries over a full turn, 1.8 fixed point (-256..256).
 *
 * Built once at init with libm; the per-frame path is integer only. 256
 * entries is 1.4 degrees of resolution. At the 240 px radius the artwork
 * reaches that is ~5.9 px of arc per step, which is finer than the eye
 * resolves on a glyph turning once a second. */
#define SIN_TAB_N   256
static int16_t sin_tab[SIN_TAB_N];

/* Angle in 0..4095 -> sine, 1.8 fixed point. */
static inline int32_t sin4096(int32_t a4096)
{
    return sin_tab[((a4096 * SIN_TAB_N) >> 12) & (SIN_TAB_N - 1)];
}

void Vinyl_Boot_Init(void)
{
    for (int i = 0; i < SIN_TAB_N; i++) {
        sin_tab[i] = (int16_t)lrintf(256.0f * sinf(
            2.0f * (float)M_PI * (float)i / (float)SIN_TAB_N));
    }

    /* Disc extent per row, matching the record's inscribed circle. */
    {
        const float r = VINYL_DISPLAY_D / 2.0f;
        for (int y = 0; y < VINYL_DISPLAY_D; y++) {
            const float dy = (y + 0.5f) - r;
            const float t  = r * r - dy * dy;
            if (t <= 0.0f) { ground_x0[y] = 0; ground_x1[y] = -1; continue; }
            const float half = sqrtf(t);
            int x0 = (int)(r - half);
            int x1 = (int)(r + half) - 1;
            if (x0 < 0) x0 = 0;
            if (x1 > VINYL_DISPLAY_D - 1) x1 = VINYL_DISPLAY_D - 1;
            ground_x0[y] = (int16_t)x0;
            ground_x1[y] = (int16_t)x1;
        }
    }

    state = VINYL_BOOT_INTRO;
    state_since_us = esp_timer_get_time();
    record_opa = 0;
    ESP_LOGI(BOOT_TAG, "boot animation armed");
}

void Vinyl_Boot_SetHelperConnected(bool connected)
{
    if (helper_connected == connected) return;
    helper_connected = connected;
    ESP_LOGI(BOOT_TAG, "helper %s", connected ? "connected" : "gone");

    /* A (re)connection restarts the art-wait window.
     *
     * VINYL_BOOT_ARTWAIT_MS is measured from state_since_us, so without this a
     * helper that connects, drops and reconnects could satisfy the 4 s timeout
     * using time that elapsed while nothing was attached - dissolving to an
     * empty record earlier than intended. Re-arming on the edge means the
     * window always measures time during which artwork could actually have
     * arrived.
     *
     * Only meaningful in CONNECT; once past HANDOFF there is deliberately no
     * way back, so the write is confined to that state. Writing state_since_us
     * from core 0 is safe for the same reason the flags above are: it is an
     * aligned 64-bit slot written while the render task is only ever comparing
     * it, and a frame either side of the change is indistinguishable. */
    if (connected && state == VINYL_BOOT_CONNECT) {
        state_since_us = esp_timer_get_time();
    }
}

void Vinyl_Boot_SetArtReady(bool ready)
{
    if (art_ready != ready) {
        art_ready = ready;
        ESP_LOGI(BOOT_TAG, "art %s", ready ? "ready" : "cleared");
    }
}

vinyl_boot_state_t Vinyl_Boot_State(void)  { return state; }
bool     Vinyl_Boot_Active(void)           { return state != VINYL_BOOT_LIVE; }
uint32_t Vinyl_Boot_RecordOpacity(void)    { return record_opa; }

void Vinyl_Boot_Tick(void)
{
    if (state == VINYL_BOOT_LIVE) return;

    const int64_t now = esp_timer_get_time();
    const int64_t in_state_ms = (now - state_since_us) / 1000;

    switch (state) {
    case VINYL_BOOT_INTRO:
        /* The intro runs for its own length regardless of readiness, because
         * cutting a flourish short looks like a glitch rather than like
         * speed. It is deliberately shorter than a realistic connect, so in
         * practice it is never the thing being waited on. */
        if (in_state_ms >= VINYL_BOOT_INTRO_MS) {
            state = VINYL_BOOT_CONNECT;
            state_since_us = now;
        }
        break;

    case VINYL_BOOT_CONNECT:
        /* THE transition that must not be timed. Both conditions, in either
         * order: a helper that connects instantly still waits for artwork,
         * and artwork that is somehow already decoded still waits for the
         * socket. */
        if (helper_connected && art_ready) {
            state = VINYL_BOOT_HANDOFF;
            state_since_us = now;
            ESP_LOGI(BOOT_TAG, "helper + art ready -> handoff");
            break;
        }

        /* SAFETY NET, and the one place a timeout is correct.
         *
         * A connected helper playing a track that genuinely has no artwork -
         * a local file, an obscure remix that misses the iTunes lookup, a
         * failed decode - would otherwise hold the connecting animation up
         * forever while perfectly good metadata sat behind it. After the
         * helper is known to be there, give artwork a bounded window and then
         * proceed regardless.
         *
         * Deliberately NOT a substitute for the real condition: it only starts
         * counting once the helper is connected, so it can never mask a slow
         * network by dissolving into an empty record. The record simply shows
         * its placeholder disc, which is the correct end state for a track
         * with no cover.
         *
         * The other direction - a helper that never connects at all - has no
         * timeout on purpose. There is nothing to show, so the connecting
         * animation IS the right screen, indefinitely. */
        if (helper_connected &&
            (now - state_since_us) > (int64_t)VINYL_BOOT_ARTWAIT_MS * 1000) {
            state = VINYL_BOOT_HANDOFF;
            state_since_us = now;
            ESP_LOGW(BOOT_TAG, "helper up but no art after %d ms -> handoff",
                     VINYL_BOOT_ARTWAIT_MS);
        }
        break;

    case VINYL_BOOT_HANDOFF: {
        const int32_t t = (int32_t)((in_state_ms * 256) / VINYL_BOOT_HANDOFF_MS);
        record_opa = (uint32_t)smoothstep256(t);
        if (t >= 256) {
            record_opa = 256;
            state = VINYL_BOOT_LIVE;
            state_since_us = now;
            ESP_LOGI(BOOT_TAG, "live");
        }
        break;
    }

    case VINYL_BOOT_LIVE:
    default:
        break;
    }

    if (state == VINYL_BOOT_LIVE) { frame_ready = false; return; }

    /* ── Everything below is per-FRAME work the bands consume ─────────────── */

    /* Global fade: up over the first 260 ms so power-on is not a hard cut,
     * down across the handoff so the record emerges from underneath. */
    frame_layer = 256;
    if (state == VINYL_BOOT_INTRO && in_state_ms < 260) {
        /* Floor of 1, not 0.
         *
         * smoothstep cubes its input and shifts down by 16, so for the first
         * 11 ms it returns exactly 0 - which trips the `frame_layer <= 0`
         * early return below and drops those frames entirely. Harmless but
         * silent, and it made the ramp start later than the comment claims. */
        frame_layer = smoothstep256((int32_t)((in_state_ms * 256) / 260));
        if (frame_layer < 1) frame_layer = 1;
    } else if (state == VINYL_BOOT_HANDOFF) {
        frame_layer = 256 - (int32_t)record_opa;
    }
    if (frame_layer <= 0) { frame_ready = false; return; }

    /* Breathing scale for the record, 8.8, centred on 2.0x. A completely
     * static image during a wait reads as a hung device. */
    const int32_t breath = sin4096((int32_t)((now / 1000 * 4096) / 2600) & 4095);
    frame_zoom = 512 + ((breath * 16) >> 8);          /* ~1.94..2.06x */

    /* Rotate the note once and bucket it by destination row. */
    const int64_t period_us = 1000000;               /* one turn per second */
    const int32_t ang = (int32_t)(((now % period_us) * 4096) / period_us);
    const int32_t sn = sin4096(ang);
    const int32_t cs = sin4096((ang + 1024) & 4095);
    const int c = VINYL_DISPLAY_D / 2;

    /* Counting sort straight from the source list into note_scat.
     *
     * Two passes over the 1,468 points and no scratch copies. An earlier
     * version staged the rotated points in tmp[]/tmp_y[] and then permuted
     * them with a cursor[] array - three extra static buffers totalling ~15 KB
     * of INTERNAL SRAM, which is the scarcest resource on this board. It
     * showed up immediately: free internal RAM fell from 221 KB to 204 KB and
     * pushed the art source out of internal SRAM into PSRAM.
     *
     * Recomputing the rotation in the second pass costs two multiplies per
     * point and buys all of that back. */
    static uint16_t count[VINYL_DISPLAY_D];
    memset(count, 0, sizeof(count));

    for (uint32_t i = 0; i < vinyl_lottie_note_len; i++) {
        const uint32_t e = vinyl_lottie_note[i];
        const int32_t mx = (int32_t)((e >> 8) & 0xFFF) - VINYL_LOTTIE_D / 2;
        const int32_t my = (int32_t)(e >> 20)          - VINYL_LOTTIE_D / 2;
        const int y = c + (int)(((mx * sn + my * cs) >> 8) * 2);
        const int x = c + (int)(((mx * cs - my * sn) >> 8) * 2);
        if (y < 0 || y >= VINYL_DISPLAY_D || x < 0 || x >= VINYL_RECORD_D) continue;
        count[y]++;
    }

    uint32_t acc = 0;
    for (int y = 0; y < VINYL_DISPLAY_D; y++) {
        note_rows[y] = (uint16_t)acc;
        acc += count[y];
        count[y] = note_rows[y];        /* reuse as the write cursor */
    }
    note_rows[VINYL_DISPLAY_D] = (uint16_t)acc;

    for (uint32_t i = 0; i < vinyl_lottie_note_len; i++) {
        const uint32_t e = vinyl_lottie_note[i];
        const int32_t mx = (int32_t)((e >> 8) & 0xFFF) - VINYL_LOTTIE_D / 2;
        const int32_t my = (int32_t)(e >> 20)          - VINYL_LOTTIE_D / 2;
        const int y = c + (int)(((mx * sn + my * cs) >> 8) * 2);
        const int x = c + (int)(((mx * cs - my * sn) >> 8) * 2);
        if (y < 0 || y >= VINYL_DISPLAY_D || x < 0 || x >= VINYL_RECORD_D) continue;
        note_scat[count[y]++] = ((uint32_t)y << 20) | ((uint32_t)x << 8) | (e & 0xFF);
    }

    frame_ready = true;
}

void Vinyl_Boot_DrawBand(uint16_t *band, int by, int rows)
{
    /* Pure consumer. Every value used here was computed once, this frame, by
     * Vinyl_Boot_Tick - see the frame-state comment at the top of the file for
     * why that split is load-bearing rather than stylistic. */
    if (!frame_ready) return;

    const int c = VINYL_DISPLAY_D / 2;
    const int32_t layer = frame_layer;

    /* ── The white ground ──────────────────────────────────────────────────
     *
     * This fill is what was missing, and its absence is why the intro showed
     * white artwork on black instead of the intended black-on-white: the band
     * loop memsets the frame to black before rotating the record into it, and
     * nothing here ever painted over that. Only lit mask pixels were drawn, so
     * the "background" was simply whatever the record left behind.
     *
     * Filled at `layer` opacity rather than unconditionally, so the ground
     * fades up from black at power-on and fades back down across the handoff -
     * the record then emerges from underneath the white rather than having it
     * cut away. At layer == 256 this is a plain memset-equivalent run.
     *
     * Bounded by the DISC, not the panel: outside the inscribed circle the
     * panel is black in every other state of this UI, and a white square with
     * a disc-shaped hole in it would be the one screen that disagrees. */
    {
        const uint32_t a = (uint32_t)layer;
        for (int r = 0; r < rows; r++) {
            const int y = by + r;
            if (y < 0 || y >= VINYL_DISPLAY_D) continue;
            /* Own span table, not the record's.
             *
             * Vinyl_Record.cpp keeps row_x0/row_x1 in an anonymous namespace,
             * and exporting them to share 960 bytes would couple two modules
             * that currently only meet at one function call. This table is
             * built once at init from the same radius, so it is the same
             * geometry without the dependency. */
            const int x0 = ground_x0[y], x1 = ground_x1[y];
            if (x1 < x0) continue;
            uint16_t *row = band + (size_t)r * VINYL_RECORD_D;
            if (a >= 256) {
                for (int x = x0; x <= x1; x++) row[x] = BOOT_BG_565;
            } else {
                /* Fading: mix the ground toward what the record already put
                 * in the band, so the two cross over smoothly. */
                for (int x = x0; x <= x1; x++) {
                    const uint16_t d = row[x];
                    const uint32_t inv = 256 - a;
                    const uint32_t rr = (((d >> 11) & 0x1F) * inv + 31 * a) >> 8;
                    const uint32_t gg = (((d >>  5) & 0x3F) * inv + 63 * a) >> 8;
                    const uint32_t bb = (( d        & 0x1F) * inv + 31 * a) >> 8;
                    row[x] = (uint16_t)((rr << 11) | (gg << 5) | bb);
                }
            }
        }
    }

    /* ── The record: static artwork, scaled ────────────────────────────────
     *
     * The mask's points are sorted by row, so the row index bounds the search
     * instead of scanning all 1,897. Scaling moves points between rows, so the
     * index cannot be addressed by destination row directly - it is inverted
     * to find which SOURCE rows can reach this band, which at ~2x is a window
     * of about rows/2 entries. */
    {
        const int32_t zoom = frame_zoom;
        int sy0 = (int)((((int64_t)(by - c)) << 8) / zoom) + VINYL_LOTTIE_D / 2 - 1;
        int sy1 = (int)((((int64_t)(by + rows - c)) << 8) / zoom) + VINYL_LOTTIE_D / 2 + 1;
        if (sy0 < 0) sy0 = 0;
        if (sy1 > VINYL_LOTTIE_D) sy1 = VINYL_LOTTIE_D;

        if (sy0 < sy1) {
            const uint32_t i1 = vinyl_lottie_record_rows[sy1];
            for (uint32_t i = vinyl_lottie_record_rows[sy0]; i < i1; i++) {
                const uint32_t e = vinyl_lottie_record[i];
                const int32_t  mx = (int32_t)((e >> 8) & 0xFFF);
                const int32_t  my = (int32_t)(e >> 20);

                const int x = c + (int)(((mx - VINYL_LOTTIE_D / 2) * zoom) >> 8);
                const int y = c + (int)(((my - VINYL_LOTTIE_D / 2) * zoom) >> 8);
                const int r = y - by;
                if (r < 0 || r >= rows || x < 0 || x >= VINYL_RECORD_D) continue;

                const uint32_t a = ((e & 0xFF) * (uint32_t)layer) >> 8;
                if (a == 0) continue;
                uint16_t *px = band + (size_t)r * VINYL_RECORD_D + x;
                *px = blend_fg(*px, a);
            }
        }
    }

    /* ── The note: already rotated and bucketed by row ─────────────────────
     *
     * Coordinates in note_scat are final panel coordinates, so this is a
     * direct slice: the points on rows [by, by+rows) and nothing else. */
    {
        int y0 = by, y1 = by + rows;
        if (y0 < 0) y0 = 0;
        if (y1 > VINYL_DISPLAY_D) y1 = VINYL_DISPLAY_D;
        if (y0 >= y1) return;

        const uint32_t i1 = note_rows[y1];
        for (uint32_t i = note_rows[y0]; i < i1; i++) {
            const uint32_t e = note_scat[i];
            const int y = (int)(e >> 20);
            const int x = (int)((e >> 8) & 0xFFF);
            const int r = y - by;
            if (r < 0 || r >= rows) continue;

            const uint32_t a = ((e & 0xFF) * (uint32_t)layer) >> 8;
            if (a == 0) continue;
            uint16_t *px = band + (size_t)r * VINYL_RECORD_D + x;
            *px = blend_fg(*px, a);
        }
    }
}
