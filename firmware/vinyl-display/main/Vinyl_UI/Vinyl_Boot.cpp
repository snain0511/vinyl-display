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
 * The artwork is the supplied player SVG: a BLACK VINYL DISC with a white label
 * ring and a black centre dot, orbited by six white arcs that turn a full
 * revolution roughly once a second.
 *
 * HOW IT GETS HERE. tools/svg_to_c.py parses the SVG offline - flattening the
 * bezier paths, applying the nested transforms - and rasterises it into SPARSE
 * POINT LISTS: only lit pixels, packed as
 *
 *     (ink << 31) | (y << 20) | (x << 8) | alpha
 *
 * The dense form would be 57,600 bytes per mask of which most is empty; the
 * sparse form is ~14,500 points for the record (it is a filled disc, so it is
 * mostly body) and ~730 for the arcs, and the draw loop iterates exactly the
 * pixels it will paint. A per-row index means each band walks only its own
 * slice rather than the whole list - getting that wrong cost 15 ms/frame once.
 *
 * THE INK BIT IS THE DIFFERENCE from the previous asset. That one was a single
 * colour, so its mask needed coverage only. This artwork has two fills that
 * both carry meaning - the black disc body and the white rings drawn on it - so
 * every point records which it belongs to. Painting both from one colour turns
 * the record into a featureless blob.
 *
 * The rotation is NOT baked. Storing N rotated copies would cost N times the
 * memory and quantise the motion to whatever N is. Instead the arcs are
 * exported about their own centre and spun here with an integer sin/cos table,
 * so the motion is continuous at whatever rate the panel achieves and costs two
 * multiplies per point.
 *
 * Composited into the record's band buffer, like the text and the ring: the
 * record is the only writer of panel pixels, and a second writer is the bug
 * this architecture exists to prevent. No framebuffer of its own, and no
 * allocation after init.
 *
 * COLOUR: a WHITE ground with the artwork's own two fills over it. The SVG is
 * drawn on white paper, and the disc is black because the artwork says so - not
 * because the panel happens to be black underneath.
 *
 * An earlier revision tinted everything amber, on the theory that a warm
 * VU-meter colour would tie the intro to this UI. On the panel it read as a
 * muddy yellow: RGB565 gives green 6 bits against red and blue's 5, so an amber
 * that looks right as three floats lands green-heavy once quantised. Render the
 * asset as authored. */

static const char *BOOT_TAG = "VinylBoot";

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

/* Handoff iris: the radius, in panel pixels, inside which the boot layer has
 * been cut away and the record shows through. -1 outside the handoff.
 *
 * Feathered over IRIS_FEATHER px so the boundary is a soft ring rather than a
 * hard circle - the same reasoning as the track-change iris, and the same
 * width, because the two are meant to read as one effect. */
#define IRIS_FEATHER 26
static int32_t  frame_iris_r = -1;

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

/* Integer sqrt for the handoff iris' feather band. Only called for pixels
 * actually inside the ring - a few thousand per frame during the handoff and
 * none at all outside it. */
static inline uint32_t isqrt_b(uint32_t v)
{
    if (v == 0) return 0;
    uint32_t x = v, y = (x + 1) >> 1;
    while (y < x) { x = y; y = (x + v / x) >> 1; }
    return x;
}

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
static inline uint16_t blend_to(uint16_t dst, uint32_t a,
                               uint32_t sr, uint32_t sg, uint32_t sb)
{
    if (a == 0) return dst;
    if (a >= 256) return pack565(sr, sg, sb);
    const uint32_t inv = 256 - a;
    const uint32_t r = (((dst >> 11) & 0x1F) * inv + sr * a) >> 8;
    const uint32_t g = (((dst >>  5) & 0x3F) * inv + sg * a) >> 8;
    const uint32_t b = (( dst        & 0x1F) * inv + sb * a) >> 8;
    return pack565(r, g, b);
}

/* The two fills the artwork actually uses.
 *
 * The previous asset was a single colour and its mask carried coverage only.
 * This one has a black disc BODY with white rings and a spindle drawn on top,
 * so each mask point records which of the two it belongs to (bit 31; see
 * tools/svg_to_c.py). Painting both from one colour is exactly what would
 * turn the record into a featureless blob.
 *
 * The bit lives in the y field, so every read of y must mask it off. */
/* Bit 31, NOT 19. The x field is (e >> 8) & 0xFFF - twelve bits spanning
 * 8..19 - so a flag at 19 sits inside the coordinate and corrupts it. That was
 * a real bug: every ink pixel decoded with x offset by 2048, the whole black
 * disc body landed off-mask and vanished, and the panel showed a green field
 * with a stray arc. y needs 11 bits (20..30), so bit 31 is genuinely free. */
#define PT_IS_INK(e)   (((e) >> 31) & 1u)
#define PT_Y(e)        (((e) >> 20) & 0x7FFu)

static inline uint16_t blend_ink(uint16_t dst, uint32_t a)
{
    return blend_to(dst, a, BOOT_FG_R, BOOT_FG_G, BOOT_FG_B);
}
static inline uint16_t blend_paper(uint16_t dst, uint32_t a)
{
    return blend_to(dst, a, 31, 63, 31);      /* white */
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
        /* The boot layer does NOT fade out globally any more.
         *
         * It is cut away by an expanding iris instead (see frame_iris_r and
         * the ground fill), matching the track-change reveal so the display
         * has one motion for "new artwork arriving" rather than two. A global
         * fade here would have the logo ghosting over the album art through
         * the whole transition; the iris removes it cleanly, from the centre
         * out, and the artwork underneath is never veiled. */
        frame_layer = 256;
    }
    if (frame_layer <= 0) { frame_ready = false; return; }

    /* Iris radius for the handoff, in whole pixels.
     *
     * Negative outside the handoff, which the draw path reads as "no iris" -
     * the boot layer covers everything, as it does through INTRO and CONNECT.
     *
     * Reaches past the panel corner (340 = 480/2 * sqrt2, rounded up) so the
     * last frame genuinely clears every pixel; stopping at the disc radius
     * would leave the corners showing boot ground until the state flips. */
    if (state == VINYL_BOOT_HANDOFF) {
        const int32_t t = (int32_t)((in_state_ms * 256) / VINYL_BOOT_HANDOFF_MS);
        frame_iris_r = (340 + IRIS_FEATHER) * smoothstep256(t) / 256;
    } else {
        frame_iris_r = -1;
    }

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
        const int32_t my = (int32_t)PT_Y(e)            - VINYL_LOTTIE_D / 2;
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
        const int32_t my = (int32_t)PT_Y(e)            - VINYL_LOTTIE_D / 2;
        const int y = c + (int)(((mx * sn + my * cs) >> 8) * 2);
        const int x = c + (int)(((mx * cs - my * sn) >> 8) * 2);
        if (y < 0 || y >= VINYL_DISPLAY_D || x < 0 || x >= VINYL_RECORD_D) continue;
        note_scat[count[y]++] = ((uint32_t)y << 20) | (e & (1u << 31))
                              | ((uint32_t)x << 8) | (e & 0xFF);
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

    /* ── The handoff iris ──────────────────────────────────────────────────
     *
     * During the handoff the boot layer is cut away from the centre outward,
     * revealing the record underneath. `iris_in2`/`iris_out2` are the squared
     * radii of the feather band, so the per-row test below is integer and
     * needs no sqrt on the common path - a row is usually entirely inside or
     * entirely outside the ring.
     *
     * Matched to the track-change iris in both shape and feather width, on
     * purpose: one motion for "new artwork is arriving", learned once. */
    const int32_t ir  = frame_iris_r;
    const bool    iris_on = (ir >= 0);
    const int32_t iris_in  = iris_on ? (ir - IRIS_FEATHER) : 0;
    const int32_t iris_in2 = (iris_in > 0) ? iris_in * iris_in : 0;
    const int32_t iris_out2 = iris_on ? ir * ir : 0;

    /* How much of the boot layer survives at squared radius d2, 0..256. */
    #define IRIS_KEEP(d2)                                                     \
        (!iris_on ? 256                                                       \
         : ((d2) <= iris_in2 ? 0                                              \
            : ((d2) >= iris_out2 ? 256                                        \
               : (((int32_t)isqrt_b((uint32_t)(d2)) - iris_in) * 256          \
                  / (IRIS_FEATHER ? IRIS_FEATHER : 1)))))

    /* ── The white ground ──────────────────────────────────────────────────
     *
     * This fill is what was missing, and its absence is why the intro showed
     * white artwork on black instead of the intended black-on-white: the band
     * loop memsets the frame to black before rotating the record into it, and
     * nothing here ever painted over that. Only lit mask pixels were drawn, so
     * the "background" was simply whatever the record left behind.
     *
     * Filled at `layer` opacity rather than unconditionally, so the ground
     * fades up from black at power-on. Across the handoff it is not faded at
     * all - the iris removes it instead, which is what keeps the album art
     * unveiled rather than showing through a translucent white sheet.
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
            const int32_t dy = y - c, dy2 = dy * dy;

            if (a >= 256 && !iris_on) {
                for (int x = x0; x <= x1; x++) row[x] = BOOT_BG_565;
            } else {
                /* Per-pixel opacity: the power-on ramp (`a`) times whatever the
                 * iris has not yet cut away. Both are 0..256, so one multiply
                 * and a shift combines them. */
                for (int x = x0; x <= x1; x++) {
                    const int32_t dx = x - c;
                    const int32_t k = IRIS_KEEP(dx * dx + dy2);
                    if (k <= 0) continue;             /* fully revealed */
                    const uint32_t o = ((uint32_t)k * a) >> 8;
                    if (o == 0) continue;
                    if (o >= 256) { row[x] = BOOT_BG_565; continue; }
                    const uint16_t d = row[x];
                    const uint32_t inv = 256 - o;
                    const uint32_t rr = (((d >> 11) & 0x1F) * inv + 31 * o) >> 8;
                    const uint32_t gg = (((d >>  5) & 0x3F) * inv + 63 * o) >> 8;
                    const uint32_t bb = (( d        & 0x1F) * inv + 31 * o) >> 8;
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

                /* ── Span record ───────────────────────────────────────────
                 *
                 * alpha == 0 marks a run of fully-opaque ink, with the run's
                 * last source column in the FOLLOWING word. This artwork is a
                 * filled disc, so 96% of its ink is a solid interior run - as
                 * individual points that was ~13,000 blend calls per frame and
                 * measured 15.4 ms, half the frame budget, for what is
                 * ultimately a fill.
                 *
                 * The rim stays as points: its coverage genuinely varies per
                 * pixel and that is what keeps the disc edge smooth. */
                if ((e & 0xFF) == 0) {
                    const int32_t mx0 = (int32_t)((e >> 8) & 0xFFF);
                    const int32_t my  = (int32_t)PT_Y(e);
                    const int32_t mx1 = (i + 1 < i1)
                                      ? (int32_t)(vinyl_lottie_record[i + 1] & 0xFFF)
                                      : mx0;
                    i++;                       /* consume the end word */

                    /* A source row covers `zoom/256` DESTINATION rows.
                     *
                     * Writing only the row `my` maps to leaves the rows
                     * between it and the next source row untouched, and at the
                     * 2x zoom this animation uses that is every other line -
                     * the disc rendered as horizontal stripes with the white
                     * ground showing through, which on the panel read as a
                     * green field with an odd diagonal. The point path does not
                     * have this problem only because its gaps are one pixel in
                     * both axes and the eye fuses them; a solid fill makes it
                     * obvious.
                     *
                     * So the span is filled from this source row's top edge to
                     * the next one's, which tiles the disc with no seams at any
                     * zoom. Both edges are derived the same way - map (my) and
                     * map (my+1) - so adjacent spans meet exactly. */
                    const int y0 = c + (int)(((my - VINYL_LOTTIE_D / 2) * zoom) >> 8);
                    const int y1 = c + (int)((((my + 1) - VINYL_LOTTIE_D / 2) * zoom) >> 8) - 1;

                    int xa = c + (int)(((mx0 - VINYL_LOTTIE_D / 2) * zoom) >> 8);
                    /* +1 so the run covers the whole magnified last texel;
                     * without it a 1 px seam appears between adjacent spans at
                     * 2x zoom, which reads as a faint radial crack. */
                    int xb = c + (int)((((mx1 + 1) - VINYL_LOTTIE_D / 2) * zoom) >> 8) - 1;
                    if (xa < 0) xa = 0;
                    if (xb > VINYL_RECORD_D - 1) xb = VINYL_RECORD_D - 1;
                    if (xb < xa) continue;

                    const uint32_t a = (uint32_t)layer;
                    const uint16_t ink = pack565(BOOT_FG_R, BOOT_FG_G, BOOT_FG_B);

                    for (int yy = y0; yy <= y1; yy++) {
                        const int r = yy - by;
                        if (r < 0 || r >= rows) continue;
                        uint16_t *rp = band + (size_t)r * VINYL_RECORD_D;

                        /* Fully opaque and no iris: a straight fill. */
                        if (a >= 256 && !iris_on) {
                            for (int x = xa; x <= xb; x++) rp[x] = ink;
                            continue;
                        }
                        for (int x = xa; x <= xb; x++) {
                            uint32_t aa = a;
                            if (iris_on) {
                                const int32_t ddx = x - c, ddy = yy - c;
                                const int32_t k = IRIS_KEEP(ddx * ddx + ddy * ddy);
                                if (k <= 0) continue;
                                aa = (aa * (uint32_t)k) >> 8;
                            }
                            if (aa == 0) continue;
                            rp[x] = blend_ink(rp[x], aa);
                        }
                    }
                    continue;
                }

                const int32_t  mx = (int32_t)((e >> 8) & 0xFFF);
                const int32_t  my = (int32_t)PT_Y(e);

                /* One source TEXEL, not one destination pixel.
                 *
                 * Same reasoning as the span above: at 2x zoom a source pixel
                 * covers a 2x2 destination block, and writing only its top-left
                 * corner leaves a lattice of untouched pixels. On the ring and
                 * the rim that shows as a dotted, moth-eaten edge.
                 *
                 * Mapping both (mx, my) and (mx+1, my+1) and filling between
                 * them tiles exactly, with no overlap and no gap, at any zoom -
                 * including the breathing scale, which is not an integer. */
                const int x0 = c + (int)(((mx - VINYL_LOTTIE_D / 2) * zoom) >> 8);
                const int x1 = c + (int)((((mx + 1) - VINYL_LOTTIE_D / 2) * zoom) >> 8) - 1;
                const int y0 = c + (int)(((my - VINYL_LOTTIE_D / 2) * zoom) >> 8);
                const int y1 = c + (int)((((my + 1) - VINYL_LOTTIE_D / 2) * zoom) >> 8) - 1;

                const uint32_t base = ((e & 0xFF) * (uint32_t)layer) >> 8;
                if (base == 0) continue;
                const bool is_ink = PT_IS_INK(e);

                for (int yy = y0; yy <= y1; yy++) {
                    const int r = yy - by;
                    if (r < 0 || r >= rows) continue;
                    uint16_t *rp = band + (size_t)r * VINYL_RECORD_D;
                    for (int xx = (x0 < 0 ? 0 : x0);
                         xx <= x1 && xx < VINYL_RECORD_D; xx++) {
                        uint32_t a = base;
                        /* Cut away by the handoff iris, exactly like the
                         * ground. */
                        if (iris_on) {
                            const int32_t ddx = xx - c, ddy = yy - c;
                            const int32_t k = IRIS_KEEP(ddx * ddx + ddy * ddy);
                            if (k <= 0) continue;
                            a = (a * (uint32_t)k) >> 8;
                            if (a == 0) continue;
                        }
                        rp[xx] = is_ink ? blend_ink(rp[xx], a)
                                        : blend_paper(rp[xx], a);
                    }
                }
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
            const int y = (int)PT_Y(e);
            const int x = (int)((e >> 8) & 0xFFF);

            const uint32_t base = ((e & 0xFF) * (uint32_t)layer) >> 8;
            if (base == 0) continue;
            const bool is_ink = PT_IS_INK(e);

            /* 2x2 block per point, because the scatter magnifies by 2.
             *
             * The rotated coordinates are multiplied by 2 in Vinyl_Boot_Tick,
             * so consecutive source pixels land two apart and a single-pixel
             * write leaves every other row and column of the arcs blank. The
             * arcs are thin strokes, so that is not a subtle artifact - it
             * halves them into a dotted line.
             *
             * Filled here rather than by scattering four points because
             * note_scat is sized to the source list and lives in internal
             * SRAM; four times the entries would cost 8 KB of the scarcest
             * memory on the board for information that is trivially derived. */
            for (int dy = 0; dy < 2; dy++) {
                const int yy = y + dy;
                const int r = yy - by;
                if (r < 0 || r >= rows || yy >= VINYL_DISPLAY_D) continue;
                uint16_t *rp = band + (size_t)r * VINYL_RECORD_D;
                for (int dx = 0; dx < 2; dx++) {
                    const int xx = x + dx;
                    if (xx < 0 || xx >= VINYL_RECORD_D) continue;
                    uint32_t a = base;
                    if (iris_on) {
                        const int32_t ddx = xx - c, ddy = yy - c;
                        const int32_t k = IRIS_KEEP(ddx * ddx + ddy * ddy);
                        if (k <= 0) continue;
                        a = (a * (uint32_t)k) >> 8;
                        if (a == 0) continue;
                    }
                    /* The arcs are white in the source, and they read against
                     * the black disc body they orbit, not against the ground. */
                    rp[xx] = is_ink ? blend_ink(rp[xx], a)
                                    : blend_paper(rp[xx], a);
                }
            }
        }
    }
}
