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
 * â”€â”€ Why this file owns the disc pixels â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
 * The record is opaque and covers the whole disc, so it would erase any LVGL
 * widget drawn underneath it 60 times a second. Rather than fight over z-order,
 * everything that sits ON the disc (the spindle) is composited into the sprite
 * here, and LVGL is left owning only the pixels this file never touches: the
 * progress ring at the rim and the metadata overlay. See Vinyl_Panel_Lock.
 */

#include "Vinyl_Record.h"
#include "Vinyl_Panel.h"
#include "Vinyl_Text.h"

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
 * from here every frame â€” LovyanGFX's inner loop handles the sampling. */
lgfx::LGFX_Sprite *src_sprite = nullptr;

/* Destination band: a horizontal slice of the disc, in INTERNAL SRAM.
 *
 * The obvious design is one full 480x480 destination sprite, but at RGB565
 * that is 450 KB and only PSRAM can hold it â€” and then every frame walks it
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

/* Track-change crossfade.
 *
 * The treated art is baked into `pending` and then mixed into the live source
 * over VINYL_ART_XFADE_MS. Two reasons it cannot just overwrite the source:
 * the render task reads that buffer every frame from the other core, so a bulk
 * write mid-frame tears the disc in half; and a hard cut between two covers on
 * a spinning record reads as a glitch rather than a transition.
 *
 * The mix runs one band per frame from the render task itself, so it is
 * naturally serialised with the reads and costs a few hundred microseconds on
 * top of a frame that is already inside budget. */
uint16_t *pending_art = nullptr;      /* freshly baked, waiting to mix in */
bool      xfade_active = false;
int64_t   xfade_start_us = 0;

/* â”€â”€ Metadata overlay state â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
 *
 * The reveal is a state machine clocked by the render task off esp_timer, not
 * an lv_anim. Two reasons, both structural:
 *
 *   - The scrim and the text must carry the SAME opacity at every instant, or
 *     the block does not read as one object. Driving them from one variable in
 *     one pass makes that true by construction; two animators on two renderers
 *     can only approximate it.
 *   - lv_anim advances inside lv_timer_handler, which competes with the art
 *     bake and the WebSocket for core 0. Running the ramp off the wall clock
 *     here means the fade holds its timing regardless of LVGL's load â€” the same
 *     reasoning that already puts the rotation angle on esp_timer. */
enum MetaPhase { META_OFF, META_IN, META_HOLD, META_OUT };

volatile int      meta_want_shown = 0;   /* set from the LVGL thread */
MetaPhase         meta_phase = META_OFF; /* owned by the render task */
int64_t           meta_phase_us = 0;     /* when the current phase began */
int               meta_opa = 0;          /* 0..256, published for the dump */
int               meta_rise = VINYL_META_RISE_PX;

/* â”€â”€ Progress ring position â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
 *
 * Held as the last reported position plus the wall-clock time it was reported,
 * rather than as a permille, so the ring can be interpolated forward between
 * updates. SMTC reports about once a second; drawing only what it reports made
 * the ring tick in ~1/240th-of-a-turn jumps instead of sweeping.
 *
 * Written from the LVGL thread, read from the render task. The two int32s and
 * the int64 are read in one place and used together, so a torn read across an
 * update would at worst show one frame at the previous position â€” invisible,
 * and self-correcting on the next frame. */
volatile uint32_t pos_base_ms = 0;      /* last reported position */
volatile uint32_t pos_dur_ms  = 0;      /* 0 = hide the ring */
volatile int64_t  pos_at_us   = 0;      /* when it was reported */
volatile int      pos_playing = 0;      /* advance only while playing */

/* Per-row keep factor for the scrim, indexed from the panel's BOTTOM edge up.
 * Built once at init from the same smootherstep+gamma curve the design was
 * approved with. */
uint16_t scrim_keep[VINYL_SCRIM_H];

/* â”€â”€ Vignette â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
 *
 * A per-radius KEEP factor baked into the source artwork once per track (see
 * Vinyl_Record_SetArt). That is valid only because the vignette is radially
 * symmetric about the same centre the record turns about: a source pixel keeps
 * its radius under rotation, so the baked falloff lands on the same screen
 * radius at every angle.
 *
 * It was applied per frame at first, which was correct but cost ~16 ms over
 * ~180k pixels â€” most of the budget between 16 FPS and 40. Baking moves that
 * cost to a track change, where it hides behind the art crossfade.
 *
 * Indexed by r SQUARED, not by r. Indexing by radius needs a sqrt per pixel;
 * that alone measured ~100 ms/frame (7 FPS) when this ran per frame, and it is
 * still the right call in the bake. r2 is already computed for the disc bounds
 * test, so the lookup is free beyond the load. The table is correspondingly
 * non-linear in r, which costs nothing: it is built once from the smootherstep
 * curve below.
 *
 * The step is a POWER OF TWO so the index is a shift â€” a divide here measured
 * ~34 ms/frame on its own. r2 grows fastest at the rim, which is exactly where
 * the ramp lives and the only place the curve is not flat, so even a coarse
 * step in r2 is fine radial resolution where it matters. */
constexpr int VIG_R2_SHIFT = 3;                  /* step of 8 */
constexpr int VIG_LEN =
    (((VINYL_RECORD_D / 2) * (VINYL_RECORD_D / 2)) >> VIG_R2_SHIFT) + 2;

/* 0..4096, a 12-bit keep factor. 6 bits was not enough: the factor itself
 * became the coarsest step in the chain and re-quantised the ramp before the
 * dither could hide anything. The factor must be finer than the LSB it is
 * eventually rounded to. */
uint16_t *vig_keep = nullptr;
constexpr uint32_t VIG_ONE = 4096;

/* The approved curve, taken verbatim from the signed-off mockup.
 *
 * Expressed the way the mockup expresses it â€” as a DARKENING amount v out of
 * 255, subtracted from full brightness â€” rather than as a keep fraction, so
 * the two can be compared line by line:
 *
 *     v = 46                              for d <= 150
 *     t = min(1, (d - 150) / 90)
 *     s = t*t*(3 - 2*t)                   smoothstep
 *     v = 46 + s * (235 - 46)             for d > 150
 *     keep = 1 - v/255
 *
 * Three things here differ from what the firmware had drifted to, and each
 * one is visible:
 *
 *   - The centre is NOT untouched. v = 46 means the flat middle sits at 82%
 *     brightness. The firmware had it at 100%, which made the disc read flat
 *     and lit rather than like a physical object.
 *   - The flat zone ends at r = 150, not 0.58 * 240 = 139.
 *   - It is smoothSTEP (3t^2 - 2t^3), not smootherstep, and there is no gamma
 *     shaping. The perceptual-space easing was my addition and it moved the
 *     whole falloff inward.
 *
 * The rim lands at v = 235, i.e. 8% keep â€” not the 4% the firmware had. */
constexpr float VIG_FLAT_R    = 150.0f;   /* dead flat inside this radius */
constexpr float VIG_RAMP_LEN  =  90.0f;   /* 150 -> 240, the panel edge */
constexpr float VIG_V_CENTRE  =  46.0f;   /* darkening at the centre, /255 */
constexpr float VIG_V_RIM     = 235.0f;   /* darkening at the rim,    /255 */

/* No gamma shaping. Easing in perceptual space was my own addition and it
 * moved the whole falloff inward from where the mockup puts it. */

/* 8x8 Bayer, scaled to the fractional bits the blend carries.
 *
 * Not optional. A smooth RGB565 ramp quantises into visible concentric rings â€”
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

/* Fills scrim_keep. Below the vignette constants because it shares VIG_ONE. */
void build_scrim()
{
    /* The signed-off mockup's gradient, verbatim:
     *
     *   linear-gradient(to top,
     *     rgba(0,0,0,1)   0%,
     *     rgba(0,0,0,.78) 18%,
     *     rgba(0,0,0,.44) 45%,
     *     rgba(0,0,0,.16) 72%,
     *     rgba(0,0,0,0)   100%)
     *
     * Five explicit stops with linear interpolation between them â€” NOT a
     * smootherstep, and no gamma shaping. Those were my substitutions and they
     * are what made the shadow sit wrong: the hand-tuned stops fall away much
     * faster near the bottom and hold a long, very faint tail toward the top,
     * which is what makes it read as a shadow rather than a band.
     *
     * `alpha` here is the CSS alpha of the black overlay, so the keep factor
     * is (1 - alpha). i counts up from the panel's bottom edge, matching
     * "to top". */
    static const float stop_pos[5]   = { 0.00f, 0.18f, 0.45f, 0.72f, 1.00f };
    static const float stop_alpha[5] = { 1.00f, 0.78f, 0.44f, 0.16f, 0.00f };

    for (int i = 0; i < VINYL_SCRIM_H; i++) {
        const float t = (float)i / (float)(VINYL_SCRIM_H - 1);

        /* Find the segment t falls in and lerp within it. */
        float alpha = 0.0f;
        for (int s = 0; s < 4; s++) {
            if (t <= stop_pos[s + 1] || s == 3) {
                const float span = stop_pos[s + 1] - stop_pos[s];
                const float u = span > 0.0f ? (t - stop_pos[s]) / span : 0.0f;
                alpha = stop_alpha[s] + u * (stop_alpha[s + 1] - stop_alpha[s]);
                break;
            }
        }
        if (alpha < 0.0f) alpha = 0.0f;
        if (alpha > 1.0f) alpha = 1.0f;

        int k = (int)((1.0f - alpha) * (float)VIG_ONE + 0.5f);
        if (k < 0) k = 0; else if (k > (int)VIG_ONE) k = (int)VIG_ONE;
        scrim_keep[i] = (uint16_t)k;
    }
}

void build_vignette()
{
    if (vig_keep != nullptr) return;
    vig_keep = (uint16_t *)heap_caps_malloc(VIG_LEN * sizeof(uint16_t),
                                            MALLOC_CAP_INTERNAL);
    if (vig_keep == nullptr) return;

    for (int i = 0; i < VIG_LEN; i++) {
        /* Index is r2>>shift, so recover r once here rather than per pixel. */
        const float r = sqrtf((float)(i << VIG_R2_SHIFT));
        /* The mockup's curve, verbatim â€” see the constants above. Darkening is
         * carried as v/255 exactly as the mockup writes it, so this reads the
         * same as the reference implementation. */
        float v = VIG_V_CENTRE;
        if (r > VIG_FLAT_R) {
            float t = (r - VIG_FLAT_R) / VIG_RAMP_LEN;
            if (t > 1.0f) t = 1.0f;
            const float s = t * t * (3.0f - 2.0f * t);   /* smoothstep */
            v = VIG_V_CENTRE + s * (VIG_V_RIM - VIG_V_CENTRE);
        }
        if (v > 255.0f) v = 255.0f;
        const float keep = 1.0f - v / 255.0f;
        int k = (int)(keep * (float)VIG_ONE + 0.5f);
        if (k < 0) k = 0; else if (k > (int)VIG_ONE) k = (int)VIG_ONE;
        vig_keep[i] = (uint16_t)k;
    }

}

/* â”€â”€ Bilinear rotation sampler â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
 *
 * Replaces LGFX's pushRotateZoom for the disc itself. That call is
 * nearest-neighbour: at rest, angle 0 maps source pixels onto the destination
 * on an exact 2x grid so every output pixel is a real source pixel, but the
 * moment the disc turns, sample points land at fractional positions and get
 * snapped to whichever source pixel is closest. Edges break up and fine detail
 * crawls â€” the artwork looks sharp when still and noticeably coarser when
 * spinning, which is exactly the reported symptom.
 *
 * LGFX's own AA variant fixes that but costs 162 ms/frame: it blends every
 * destination pixel through argb8888, converting in and out of a 32-bit format
 * the panel never uses. That cost is structural, not a memory effect (measured
 * twice, once with the source in internal SRAM to rule that out).
 *
 * This does the interpolation directly in RGB565 instead, so there is no format
 * conversion at all. Per destination pixel: four source loads, three lerps on
 * packed channels, one store. The source coordinate is stepped incrementally in
 * 16.16 fixed point â€” one add per axis per pixel â€” rather than recomputed from
 * sin/cos, so the per-pixel arithmetic is adds, shifts and a handful of
 * multiplies.
 *
 * Only pixels inside the disc are touched, which is ~78% of the square and is
 * already known per row from the span table. */
inline uint16_t lerp565(uint16_t a, uint16_t b, uint32_t f)
{
    /* f is 0..16. Small enough that the packed form cannot overflow between
     * the two channel groups, and this runs four times per pixel so the packed
     * version is worth it here in a way it is not in blend565. */
    const uint32_t ax = (a | ((uint32_t)a << 16)) & 0x07E0F81FU;
    const uint32_t bx = (b | ((uint32_t)b << 16)) & 0x07E0F81FU;
    const uint32_t ox = ((ax * (16 - f) + bx * f) >> 4) & 0x07E0F81FU;
    return (uint16_t)((ox >> 16) | ox);
}

/* Blend `src` over `dst` at coverage `a` (0..256), both RGB565.
 *
 * Per channel, unpacked. The obvious optimisation here is the packed
 * (dst | dst << 16) & 0x07E0F81F trick that lerps all three channels in one
 * multiply â€” DO NOT reintroduce it in the form `((s - d) * a >> 8) + d`. That
 * expression underflows: when a channel of `src` is darker than the same
 * channel of `dst`, the subtraction borrows across the channel boundaries
 * inside the packed word and corrupts its neighbours. On hardware it rendered
 * near-white text as magenta, because the red field borrowed into blue.
 *
 * A packed version has to be written with the two products added rather than
 * subtracted (s*a + d*(256-a)), which needs the halves kept clear of each
 * other's overflow and is worth doing only if this shows up in a profile. It
 * does not: the text covers a few thousand pixels and the ring a thin annulus.
 *
 * No dithering here, deliberately. The scrim ramp IS dithered (it is a smooth
 * gradient over a large area, exactly where RGB565 bands into visible
 * contours), but glyph edges are a few pixels of steep coverage change where
 * dither reads as fringing rather than as smoothness. */
inline uint16_t blend565(uint16_t dst, uint16_t src, uint32_t a)
{
    if (a == 0) return dst;
    if (a >= 256) return src;
    const uint32_t ia = 256 - a;

    const uint32_t r = ((((src >> 11) & 0x1F) * a) + (((dst >> 11) & 0x1F) * ia)) >> 8;
    const uint32_t g = ((((src >>  5) & 0x3F) * a) + (((dst >>  5) & 0x3F) * ia)) >> 8;
    const uint32_t b = ((( src        & 0x1F) * a) + (( dst        & 0x1F) * ia)) >> 8;

    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* Text colours, from the approved mockup: #f0ece4 title, #b8b2a8 artist. */
constexpr uint16_t TEXT_COL_TITLE  = ((0xF0 >> 3) << 11) | ((0xEC >> 2) << 5) | (0xE4 >> 3);
constexpr uint16_t TEXT_COL_ARTIST = ((0xB8 >> 3) << 11) | ((0xB2 >> 2) << 5) | (0xA8 >> 3);

/* Mask row where the artist line starts, so the two colours can be told apart
 * without a second mask. In MASK coordinates, not panel coordinates â€” see the
 * colour selection in the text pass. */
constexpr int TEXT_ARTIST_MASK_ROW = VINYL_TEXT_ARTIST_Y - VINYL_TEXT_Y0;

/* Advance the reveal state machine. Called once per frame from the render task,
 * which is the only thread that touches meta_phase. */
void meta_tick()
{
    const int64_t now = esp_timer_get_time();

    /* Consume the request as an EDGE, not a level.
     *
     * This is a request inbox, not a state the UI holds: Vinyl_Record_ShowMeta
     * posts +1 to reveal or -1 to dismiss, and the tick takes it and clears it.
     * Reading it as a level meant a reveal (which nothing ever cleared, because
     * the dwell now lives here rather than in an lv_timer) restarted the hold
     * on EVERY frame, so the overlay held forever and never faded out. */
    const int req = meta_want_shown;
    if (req != 0) meta_want_shown = 0;

    if (req > 0) {
        if (meta_phase == META_HOLD) {
            meta_phase_us = now;              /* re-reveal: restart the dwell */
        } else {
            meta_phase = META_IN;
            /* Continue from the current opacity if a fade was in flight, so an
             * interrupted animation does not jump back to transparent. */
            meta_phase_us = now - (int64_t)meta_opa * VINYL_META_IN_MS * 1000 / 256;
        }
    } else if (req < 0 && (meta_phase == META_IN || meta_phase == META_HOLD)) {
        meta_phase = META_OUT;
        meta_phase_us = now - (int64_t)(256 - meta_opa) * VINYL_META_OUT_MS * 1000 / 256;
    }

    const int64_t dt_ms = (now - meta_phase_us) / 1000;

    switch (meta_phase) {
    case META_OFF:
        meta_opa = 0;
        meta_rise = VINYL_META_RISE_PX;
        break;

    case META_IN: {
        int t = (int)((dt_ms * 256) / VINYL_META_IN_MS);
        if (t >= 256) { t = 256; meta_phase = META_HOLD; meta_phase_us = now; }
        /* ease-out cubic, matching lv_anim_path_ease_out closely enough that
         * the motion is indistinguishable from what it replaces. */
        const int inv = 256 - t;
        const int e = 256 - ((inv * inv * inv) >> 16);
        meta_opa = e;
        meta_rise = (VINYL_META_RISE_PX * (256 - e)) >> 8;
        break;
    }

    case META_HOLD:
        meta_opa = 256;
        meta_rise = 0;
        if (dt_ms >= VINYL_META_HOLD_MS) {
            meta_phase = META_OUT;
            meta_phase_us = now;
        }
        break;

    case META_OUT: {
        int t = (int)((dt_ms * 256) / VINYL_META_OUT_MS);
        if (t >= 256) { t = 256; meta_phase = META_OFF; }
        const int e = (t * t) >> 8;              /* ease-in quadratic */
        meta_opa = 256 - e;
        meta_rise = (VINYL_META_RISE_PX * e) >> 8;
        break;
    }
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

/* â”€â”€ Progress ring â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
 *
 * Geometry matches what the LVGL arc drew: 6 px wide, flush to the panel edge,
 * starting at 12 o'clock and sweeping clockwise. Two arcs in one pass â€” a faint
 * full circle for the track's total length and a brighter one for the elapsed
 * part, plus a dark hairline underneath so white stays legible on pale covers.
 *
 * Drawn analytically per row. The alternative â€” an A8 mask like the text â€” would
 * need regenerating on every position update and cost 230 KB to store; the ring
 * is a pure function of radius and angle, so computing it is cheaper than
 * remembering it. */
/* Inset from the panel edge, NOT flush to it.
 *
 * The LVGL arc was flush at r=240 and that was fine, because LVGL antialiased
 * its own edge. Here the ring is a hard radius test against the same span table
 * the disc uses, and those spans are built with floorf/ceilf â€” they deliberately
 * include the partial pixels straddling the circle boundary so the artwork
 * reaches the glass. Painting the ring over those partial pixels at full
 * opacity put a hard discoloured fringe right around the circumference: a
 * pixel that is only ~20% covered by the disc got 100% of the ring's white.
 *
 * Two rows in, the ring sits entirely on pixels that are fully inside the disc,
 * so every pixel it touches is one it legitimately owns. The stroke is still
 * flush to the eye â€” two rows at this diameter is well under a millimetre. */
constexpr int RING_INSET   = 2;
constexpr int RING_W       = 6;
constexpr int RING_R_OUT   = VINYL_RECORD_D / 2 - RING_INSET;   /* 238 */
constexpr int RING_R_IN    = RING_R_OUT - RING_W;               /* 232 */
constexpr uint32_t RING_OPA_ACT    = 140;   /* elapsed, ~55% */
constexpr uint32_t RING_OPA_BG     = 23;    /* remaining, ~9% */
constexpr uint32_t RING_OPA_SHADOW = 97;    /* hairline under both, ~38% */

/* Elapsed fraction of the track, 0..4096, interpolated to this instant.
 *
 * Computed once per frame rather than per band so every band of a frame draws
 * the same sweep â€” a per-band value would put a visible step in the arc where
 * two bands meet. */
int32_t ring_sweep_now()
{
    const uint32_t dur = pos_dur_ms;
    if (dur == 0) return -1;                    /* nothing playing: hide */

    uint64_t pos = pos_base_ms;
    if (pos_playing) {
        int64_t adv = (esp_timer_get_time() - pos_at_us) / 1000;

        /* Stop extrapolating after a few seconds of silence.
         *
         * The helper can stall — a slow lookup, a WiFi reconnect, the session
         * being replaced — and while it does, this is the only thing moving the
         * ring. Measured on hardware: a 14 second gap let the estimate run
         * 50 SECONDS past the truth, so the correction when the next update
         * finally landed was an enormous visible jump.
         *
         * Past the cap the ring simply holds where it is. A stationary arc for
         * a moment is a far smaller lie than one that has invented a minute of
         * playback, and it self-corrects the instant real data arrives. */
        constexpr int64_t MAX_EXTRAPOLATE_MS = 5000;
        if (adv > MAX_EXTRAPOLATE_MS) adv = MAX_EXTRAPOLATE_MS;
        if (adv > 0) pos += (uint64_t)adv;
    }
    if (pos > dur) pos = dur;                   /* clamp at the end of the track */

    return (int32_t)((pos * 4096) / dur);
}

void draw_ring_band(uint16_t *band, int by, int first, int last, int32_t sweep)
{
    if (sweep < 0) return;

    /* The sweep boundary as a direction vector, computed once per band instead
     * of an atan2f per pixel. Scaled to keep the cross/dot products in integers
     * without overflowing: dx and dy are under 256, so 4096 leaves plenty of
     * headroom in int32. */
    /* No sweep vector any more: each pixel derives its own angle and compares
     * it to `sweep` directly. See the note at the comparison. */

    const int c = VINYL_RECORD_D / 2;

    /* Bounds carry one pixel of slack on each side, because the edges are
     * antialiased below and a feathered pixel sits just outside the geometric
     * radius. Culling on the exact radius would clip the very pixels the
     * feathering exists to draw, putting the hard edge straight back. */
    const int32_t r2_out_f2 = (RING_R_OUT + 1) * (RING_R_OUT + 1);
    const int32_t r2_sh_f2  = (RING_R_IN - 2) * (RING_R_IN - 2);

    /* Inside these, a pixel is fully covered by the stroke and needs no sqrt. */
    const int32_t r2_core_out = (RING_R_OUT - 1) * (RING_R_OUT - 1);
    const int32_t r2_core_in  = (RING_R_IN + 1) * (RING_R_IN + 1);

    for (int y = first; y <= last; y++) {
        const int dy = y - c;
        const int32_t dy2 = dy * dy;
        /* Cull against the OUTER radius, not the inner one.
         *
         * Testing dy2 against the inner radius dropped every row between the
         * two circles â€” which is precisely the band that carries the ring at 12
         * and 6 o'clock, where the arc runs horizontally. The result on the
         * panel was a ring with its top and bottom shaved flat. */
        if (dy2 > r2_out_f2) continue;

        uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;

        /* Walk only the annulus, not the whole row.
         *
         * A row crosses the ring in at most two runs â€” left and right of centre
         * â€” bounded by the outer and inner circles. Solving for those bounds is
         * two sqrts per row against 480 per-pixel radius tests, and it is what
         * keeps this pass off the frame budget: the first version scanned every
         * pixel in the row and cost ~34 ms/frame.
         *
         * Rows nearer the poles than the inner radius cross the ring in ONE
         * run spanning the full chord, since there is no hole to skip over â€”
         * that is the half_sh < 0 case below. */
        const int half_out = (int)sqrtf((float)(r2_out_f2 - dy2)) + 1;
        const int half_sh  = (dy2 < r2_sh_f2)
                           ? (int)sqrtf((float)(r2_sh_f2 - dy2)) - 1 : -1;

        for (int side = 0; side < 2; side++) {
            int xa, xb;
            if (half_sh < 0) {                 /* row passes above/below the hole */
                if (side == 1) break;
                xa = c - half_out; xb = c + half_out;
            } else if (side == 0) {
                xa = c - half_out; xb = c - half_sh;
            } else {
                xa = c + half_sh;  xb = c + half_out;
            }
            if (xa < row_x0[y]) xa = row_x0[y];
            if (xb > row_x1[y]) xb = row_x1[y];

            for (int x = xa; x <= xb; x++) {
                const int dx = x - c;
                const int32_t r2 = dx * dx + dy2;
                if (r2 > r2_out_f2 || r2 < r2_sh_f2) continue;

                /* Antialias radially, on COVERAGE rather than a binary test.
                 *
                 * A pixel is either in or out of the annulus if the edge is a
                 * radius comparison, so the boundary can only land on whole
                 * pixels. On a 6 px stroke that quantisation is coarse enough
                 * to read as flat facets â€” the ring looked like it was built
                 * out of rectangles, worst on the inner edge where the
                 * curvature is highest.
                 *
                 * Feathering each edge over one pixel of radius fixes it. The
                 * radius is needed here rather than r2, but only for pixels
                 * actually near an edge: the interior short-circuits at full
                 * coverage, so the sqrt runs on roughly the two boundary pixels
                 * per row per edge rather than on the whole stroke.
                 *
                 * The squared-radius bounds below are what keep that promise:
                 * the sqrt runs only for pixels that fall in the one-pixel
                 * feather zones, which the interior test short-circuits past. */
                int cov;
                if (r2 <= r2_core_out && r2 >= r2_core_in) {
                    cov = 256;                       /* interior: no sqrt at all */
                } else {
                    const float r = sqrtf((float)r2);
                    cov = 256;
                    if (r > RING_R_OUT - 1.0f)      cov = (int)((RING_R_OUT - r) * 256.0f);
                    else if (r < RING_R_IN + 1.0f)  cov = (int)((r - RING_R_IN) * 256.0f);
                    if (cov > 256) cov = 256;
                }

                if (cov <= 0) {
                    /* Inside the inner edge: the dark hairline, feathered the
                     * same way so it does not reintroduce a hard step of its
                     * own just under the stroke.
                     *
                     * Only reachable from the feather branch above, which means
                     * this is already a boundary pixel â€” the sqrt here runs on
                     * the same handful of pixels, not on the whole annulus. */
                    int scov = (int)((sqrtf((float)r2) - (RING_R_IN - 1.0f)) * 256.0f);
                    if (scov > 256) scov = 256;
                    if (scov > 0) {
                        dst[x] = blend565(dst[x], 0x0000,
                                          (RING_OPA_SHADOW * (uint32_t)scov) >> 8);
                    }
                    continue;
                }

                /* Which side of the sweep line this pixel falls on.
                 *
                 * This was atan2f per pixel, which is far too expensive to run
                 * over the whole annulus every frame â€” the ring was a large part
                 * of a stage that measured 22 ms. It is not needed: the sweep
                 * boundary is a single ray from the centre, so the question
                 * "is this pixel before or after it" is a 2D cross product
                 * against that ray's direction, which is two multiplies.
                 *
                 * The ray direction is computed once per frame (see sweep_dx /
                 * sweep_dy). Points before the boundary lie on one side of it;
                 * the half-turn ambiguity a cross product alone would have is
                 * resolved by also testing the dot product, so the comparison
                 * stays correct through a full 360 degree sweep. */
                /* CORRECTION to the note above: the cross/dot pair was wrong.
                 *
                 * Testing the pixel against the sweep's END ray and
                 * disambiguating the half-turn with a dot product quietly
                 * included the entire half-plane behind 12 o'clock whenever the
                 * sweep was small — so early in a track the top-left of the
                 * ring lit up as elapsed. It only looked correct near the
                 * middle of a track, which is where it happened to be tested.
                 *
                 * The pixel's own angle is recovered instead, in the same
                 * 0..4096 units as the sweep, and compared directly. Still no
                 * atan2f: an octant approximation is accurate to ~0.3 degrees,
                 * which is well under one pixel of arc at this radius. */
                const int32_t pxq = dx, pyq = -dy;   /* y up, 0 = 12 o'clock */
                int32_t turn;
                {
                    const int32_t ax = pxq < 0 ? -pxq : pxq;
                    const int32_t ay = pyq < 0 ? -pyq : pyq;
                    int32_t t;
                    if (ax + ay == 0)      t = 0;
                    else if (ax <= ay)     t = (ax * 512) / (ay + 1);
                    else                   t = 1024 - (ay * 512) / (ax + 1);

                    if (pxq >= 0 && pyq >= 0)  turn = t;            /* NE */
                    else if (pxq >= 0)         turn = 2048 - t;     /* SE */
                    else if (pyq < 0)          turn = 2048 + t;     /* SW */
                    else                       turn = 4096 - t;     /* NW */
                }
                const bool elapsed = turn <= sweep;

                const uint32_t opa = elapsed ? RING_OPA_ACT : RING_OPA_BG;
                dst[x] = blend565(dst[x], 0xFFFF, (opa * (uint32_t)cov) >> 8);
            }
        }
    }
}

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

/* â”€â”€ Ring diagnostics â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
 *
 * A 3x5 digit font, drawn by the compositor into the band like everything else.
 * Deliberately not LVGL: the whole point is to observe the render path without
 * involving the renderer that was removed from the panel, and a debug overlay
 * that reintroduces a second writer would be its own bug.
 *
 * Bit 0 of each row byte is the LEFTMOST pixel. Glyphs for 0-9, ':' and 'm'-ish
 * separators are all that is needed to print m:ss triples. */
bool ring_debug = false;

const uint8_t digit3x5[13][5] = {
    {0x7,0x5,0x5,0x5,0x7}, /* 0 */
    {0x2,0x6,0x2,0x2,0x7}, /* 1 */
    {0x7,0x4,0x7,0x1,0x7}, /* 2 */
    {0x7,0x4,0x7,0x4,0x7}, /* 3 */
    {0x5,0x5,0x7,0x4,0x4}, /* 4 */
    {0x7,0x1,0x7,0x4,0x7}, /* 5 */
    {0x7,0x1,0x7,0x5,0x7}, /* 6 */
    {0x7,0x4,0x4,0x4,0x4}, /* 7 */
    {0x7,0x5,0x7,0x5,0x7}, /* 8 */
    {0x7,0x5,0x7,0x4,0x7}, /* 9 */
    {0x0,0x2,0x0,0x2,0x0}, /* : (10) */
    {0x0,0x0,0x0,0x0,0x0}, /* space (11) */
    {0x5,0x7,0x7,0x5,0x5}, /* m (12) */
};

/* Draw one 3x5 glyph, scaled 2x, into a band row range. Returns the x advance. */
void dbg_glyph(uint16_t *band, int by, int first, int last,
               int gx, int gy, int idx, uint16_t col)
{
    if (idx < 0 || idx > 12) return;
    for (int r = 0; r < 5; r++) {
        for (int sy = 0; sy < 2; sy++) {
            const int y = gy + r * 2 + sy;
            if (y < first || y > last) continue;
            uint16_t *row = band + (size_t)(y - by) * VINYL_RECORD_D;
            for (int cbit = 0; cbit < 3; cbit++) {
                if (!(digit3x5[idx][r] & (1 << cbit))) continue;
                for (int sx = 0; sx < 2; sx++) {
                    const int x = gx + cbit * 2 + sx;
                    if (x >= 0 && x < VINYL_RECORD_D) row[x] = col;
                }
            }
        }
    }
}

/* Print "m:ss" at (gx, gy). Returns the x after the last glyph. */
int dbg_time(uint16_t *band, int by, int first, int last,
             int gx, int gy, uint32_t ms, uint16_t col)
{
    const uint32_t total_s = ms / 1000;
    const uint32_t mins = total_s / 60;
    const uint32_t secs = total_s % 60;

    dbg_glyph(band, by, first, last, gx, gy, (int)(mins % 10), col); gx += 8;
    dbg_glyph(band, by, first, last, gx, gy, 10, col);               gx += 6;
    dbg_glyph(band, by, first, last, gx, gy, (int)(secs / 10), col); gx += 8;
    dbg_glyph(band, by, first, last, gx, gy, (int)(secs % 10), col); gx += 8;
    return gx;
}

/* Overlay the ring's internal state. See Vinyl_Record_SetRingDebug. */
void draw_ring_debug(uint16_t *band, int by, int first, int last)
{
    if (!ring_debug) return;

    const int64_t now = esp_timer_get_time();
    uint32_t shown = pos_base_ms;
    if (pos_playing) {
        const int64_t adv = (now - pos_at_us) / 1000;
        if (adv > 0) shown += (uint32_t)adv;
    }
    if (pos_dur_ms && shown > pos_dur_ms) shown = pos_dur_ms;

    const uint32_t age_s = (uint32_t)((now - pos_at_us) / 1000000);

    /* White for what the ring is drawing, amber for what the PC last said, so
     * a divergence between the two lines is visible at a glance. */
    const uint16_t white = 0xFFFF;
    const uint16_t amber = 0xFD20;
    const uint16_t grey  = 0x8410;

    int x = 150;
    x = dbg_time(band, by, first, last, x, 92,  shown, white);
    dbg_glyph(band, by, first, last, x + 4, 92, 11, white);

    x = 150;
    x = dbg_time(band, by, first, last, x, 108, pos_base_ms, amber);
    dbg_glyph(band, by, first, last, x + 4, 108, 11, amber);

    x = 150;
    x = dbg_time(band, by, first, last, x, 124, pos_dur_ms, grey);

    /* Age in seconds since the last report, as two digits. */
    x += 10;
    dbg_glyph(band, by, first, last, x, 124, (int)((age_s / 10) % 10), grey);
    dbg_glyph(band, by, first, last, x + 8, 124, (int)(age_s % 10), grey);
}

/* Rotate one band of the disc from `src` into `dst`, bilinearly.
 *
 * `dst` is the band buffer, `by` its first panel row. The inverse transform
 * maps each destination pixel back into source space; stepping it incrementally
 * along a row costs two adds, which is what makes this affordable at all.
 *
 * Pixels whose source coordinate falls outside the artwork are left as the
 * caller cleared them (black), so the disc edge stays clean without a per-pixel
 * branch on the common path. */
void rotate_band_bilinear(uint16_t *dst, const uint16_t *src,
                          int by, int first, int last, float angle_deg)
{
    const float rad = angle_deg * 3.14159265358979f / 180.0f;
    /* Inverse rotation, and the 1/zoom that maps disc pixels back to source
     * pixels. Both folded into the step so the inner loop has neither. */
    const float inv_zoom = (float)VINYL_RECORD_SRC_D / (float)VINYL_RECORD_D;
    const int32_t xs = (int32_t)(cosf(rad) * inv_zoom * 65536.0f);
    const int32_t ys = (int32_t)(sinf(rad) * inv_zoom * 65536.0f);

    const int c = VINYL_RECORD_D / 2;
    const int32_t half_src = (VINYL_RECORD_SRC_D << 16) / 2;
    /* Last texel that still has a right/bottom neighbour to interpolate with. */
    const int32_t max_uv = (VINYL_RECORD_SRC_D - 2) << 16;

    for (int y = first; y <= last; y++) {
        const int x0 = row_x0[y], x1 = row_x1[y];
        if (x1 < x0) continue;

        const int dy = y - c;
        const int dx0 = x0 - c;

        /* Source coordinate of the row's first pixel, then step by (xs, -ys)
         * across the row. */
        int32_t u = half_src + dx0 * xs + dy * ys;
        int32_t v = half_src - dx0 * ys + dy * xs;

        uint16_t *out = dst + (size_t)(y - by) * VINYL_RECORD_D;

        for (int x = x0; x <= x1; x++, u += xs, v -= ys) {
            /* One unsigned compare catches both negative and past-the-end:
             * a negative value wraps to a huge unsigned and fails the test.
             *
             * Writes black rather than skipping. Skipping leaves whatever the
             * band buffer held â€” the band is reused every frame, so those rows
             * still carry the PREVIOUS frame's pixels at a different rotation
             * angle, which showed on the panel as a ragged smear around the
             * disc edge that read like the vignette had come back. The caller
             * clears only the span it is about to draw, so anything this loop
             * declines to write is this loop's responsibility. */
            if ((uint32_t)u > (uint32_t)max_uv ||
                (uint32_t)v > (uint32_t)max_uv) {
                out[x] = 0;
                continue;
            }

            const uint32_t su = (uint32_t)u >> 16;
            const uint32_t sv = (uint32_t)v >> 16;
            const uint32_t fu = ((uint32_t)u >> 12) & 0x0F;
            const uint32_t fv = ((uint32_t)v >> 12) & 0x0F;

            const uint16_t *p = src + sv * VINYL_RECORD_SRC_D + su;

            /* Interpolate only where it shows.
             *
             * Full bilinear over the whole disc measured 68-78 ms/frame against
             * ~18 for nearest, and moving the source into internal SRAM barely
             * dented it (76 -> 68) â€” so the cost is the arithmetic, roughly
             * 180k pixels x (4 loads + 3 lerps), not the memory. That rules out
             * interpolating everything.
             *
             * But the artefact does not need everything. Nearest-neighbour is
             * exact wherever a sample lands near a texel centre; it only errs
             * where the sample falls between texels, and that is what makes
             * edges crawl as the disc turns. Testing the sub-pixel position
             * costs two compares and skips the expensive path for roughly half
             * the pixels, which buys most of the visual fix at a fraction of the
             * price. */
            if ((fu >= 4 && fu <= 12) || (fv >= 4 && fv <= 12)) {
                const uint16_t top = lerp565(p[0], p[1], fu);
                const uint16_t bot = lerp565(p[VINYL_RECORD_SRC_D],
                                             p[VINYL_RECORD_SRC_D + 1], fu);
                out[x] = lerp565(top, bot, fv);
            } else {
                /* Near a texel centre: nearest is already correct. */
                out[x] = p[(fv > 8 ? VINYL_RECORD_SRC_D : 0) + (fu > 8 ? 1 : 0)];
            }
        }
    }
}

}  // namespace

extern "C" bool Vinyl_Record_Init(void)
{
    if (ready) return true;

    /* 16-bit sprites to match the panel's RGB565 framebuffer â€” anything else
     * would cost a conversion on every push.
     *
     * The source goes in INTERNAL SRAM if it will fit. The rotation reads this
     * buffer in a scattered, angle-dependent pattern â€” nothing like the linear
     * walk the cache handles well â€” so leaving it in PSRAM made the rotate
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
     * and fail the whole init â€” measured exactly that on hardware at a 40-row
     * band. Init runs before LVGL_Init precisely so this check sees an
     * unfragmented heap. */
    const size_t src_bytes  = (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2;
    const size_t band_bytes = (size_t)VINYL_RECORD_D * VINYL_BAND_H * 2;
    const size_t internal_free =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    /* Internal RAM the rest of the system must still have after we are done.
     *
     * Everything that initialises AFTER this point comes out of this budget,
     * and it is a lot: LVGL's two draw buffers (~29 KB), the WebSocket server,
     * and above all WiFi, whose esp_wifi_init allocates RX buffers from
     * internal RAM only. Twice now an over-eager source sprite has starved it
     * and boot-looped the board â€” at 53 KB left it failed with "Expected to
     * init 10 rx buffer, actual is 8", and at 19 KB it aborted outright.
     *
     * 112 KB: WiFi's own init measured ~100 KB, and LVGL's draw buffers no
     * longer come out of internal RAM at all (they were moved to PSRAM
     * precisely so the source sprite could have this space â€” see
     * LVGL_Driver.c). WiFi is the entire data path, so it wins every time: the
     * source sprite goes to PSRAM unless taking it internal still leaves this
     * much behind.
     *
     * Getting the source OUT of PSRAM is the whole point. Sharing that bus
     * with a track change's art bake stretched single frames to ~160 ms. */
    /* 112 KB, not 120.
     *
     * WiFi's own init measured ~100 KB and the failures were seen at 53 KB and
     * 19 KB left, so 112 still carries a real margin. The 8 KB matters because
     * the budget lands exactly on the boundary: 221 KB free, 86 KB source,
     * 15 KB band leaves precisely 120 â€” so a 120 KB reserve rejected the source
     * by a single byte and silently sent it to PSRAM, where the bilinear
     * sampler's four reads per pixel cost 78 ms/frame instead of ~20. */
    /* 84 KB, and this one is measured rather than inferred.
     *
     * Every previous value here was a guess dressed up as a budget, and each
     * guess cost the source its place in internal SRAM by a few KB: 120 KB
     * missed 240 px by ~1 KB, 112 KB missed 224 px by 729 bytes, 104 KB fit
     * 216 px with room left over.
     *
     * main.c now prints free internal RAM immediately before LVGL_Init and
     * again after Vinyl_Net_Init has settled. On this build that is
     * 96,175 -> 27,939 B, so everything after the record - LVGL's driver, the
     * HTTP/WebSocket server, mDNS and esp_wifi_init together - costs 68 KB, not
     * the ~110 KB this comment used to claim. The old figure came from reading
     * two boot failures as "WiFi needs 110 KB" when what they actually showed
     * was WiFi failing with 53 KB and 19 KB left.
     *
     * 96 KB, not 84. The measured 68 KB is what boot-time initialisation
     * ALLOCATES; it is not the whole requirement. At an 84 KB reserve a 240 px
     * source fit and the board booted cleanly, then WiFi could not stay
     * associated - repeated "auth -> init" and "WiFi lost, reconnecting" -
     * because esp_wifi's RX path allocates from internal RAM at RUNTIME as
     * traffic arrives, and there was nothing left for it.
     *
     * So the floor is not a single number to be measured once at boot: it is
     * boot allocation plus runtime headroom, and only the first half is
     * observable from a heap print. 96 KB is the measured 68 plus ~28 KB, which
     * is what the board was actually running with before this experiment and is
     * known stable over hours.
     *
     * Re-run the two log lines in main.c after any change to what initialises
     * here, but treat the result as a lower bound rather than a target. */
    const size_t INTERNAL_RESERVE = 96 * 1024;

    /* Compare against TOTAL free internal, not the largest block: the largest
     * block is what the source needs to fit in, but what WiFi needs afterwards
     * can come from anywhere. Testing the sum against the largest block
     * conflated the two and kept sending the source to PSRAM even when there
     * was plenty of room. */
    const size_t internal_total =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    /* The band is allocated AFTER this, out of the same pool, so it must be
     * subtracted â€” but it is also counted inside INTERNAL_RESERVE's headroom
     * below, and double-counting it is what kept pushing the source to PSRAM by
     * a few KB at a time. Subtract it once. */
    if (internal_free < src_bytes ||
        internal_total < src_bytes + band_bytes + INTERNAL_RESERVE) {
        ESP_LOGW(REC_TAG,
                 "source -> PSRAM: need %u (src) + %u (band) + %u (reserve) = %u, have %u",
                 (unsigned)src_bytes, (unsigned)band_bytes,
                 (unsigned)INTERNAL_RESERVE,
                 (unsigned)(src_bytes + band_bytes + INTERNAL_RESERVE),
                 (unsigned)internal_total);
        src_internal = false;
        src_sprite->setPsram(true);
    }
    if (!src_sprite->createSprite(VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D)) {
        if (src_internal) {                 /* internal attempt failed â€” retry PSRAM */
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
    ESP_LOGI(REC_TAG, "source sprite: %u B in %s (internal: %u B free, %u B largest)",
             (unsigned)src_bytes,
             src_internal ? "internal SRAM" : "PSRAM (fallback)",
             (unsigned)internal_total, (unsigned)internal_free);

    /* Band buffer in internal SRAM â€” setPsram(false) is the whole point.
     *
     * The band is the one buffer that MUST stay internal. It is written
     * scattered (the rotation lands wherever the inverse transform points) and
     * then read linearly by the DMA, and it is small; the source is read
     * scattered too but is far larger, so internal RAM is spent on the band
     * first and whatever is left decides the source resolution.
     *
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
    build_scrim();
    build_vignette();
    if (vig_keep == nullptr) {
        ESP_LOGE(REC_TAG, "vignette LUT alloc failed (%d B)", VIG_LEN);
        band_sprite->deleteSprite();  delete band_sprite;  band_sprite = nullptr;
        src_sprite->deleteSprite();   delete src_sprite;   src_sprite  = nullptr;
        return false;
    }

    /* Paint the whole panel black once. Per-frame pushes only cover the disc's
     * rows, so the corners outside the circle are written here and never
     * again â€” they are black for the life of the program. */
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

    /* Bake the vignette into the source, once per track.
     *
     * This is correct only because the vignette is radially symmetric about
     * the same centre the record rotates about: a given source pixel keeps its
     * radius under rotation, so a radial function baked here lands at exactly
     * the same radius on screen at every angle. It is NOT a shortcut that
     * would work for any other overlay.
     *
     * Doing it here rather than per frame removes an entire ~16 ms pass over
     * ~180k pixels from the render loop â€” the difference between ~16 FPS and
     * clearing 40. The cost moves to a track change, where a few ms is
     * invisible behind the art crossfade.
     *
     * Radii are expressed in SOURCE pixels, scaled from the disc's geometry,
     * so this stays correct if the source resolution changes.
     *
     * Baked into `pending_art`, NOT the live source: the render task is reading
     * that buffer from the other core right now, and writing it here would tear
     * the disc mid-frame. The render loop mixes it in over the next few frames. */
    if (pending_art == nullptr) {
        pending_art = (uint16_t *)heap_caps_malloc(
            (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2,
            MALLOC_CAP_SPIRAM);
        if (pending_art == nullptr) {
            /* No staging: fall back to a cut. Visibly worse, still correct. */
            src_sprite->pushImage(0, 0, VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D,
                                  rgb565);
            has_art = true;
            return;
        }
    }
    /* Straight copy. The vignette is baked by the PC helper now.
     *
     * This used to supersample the falloff curve 4x4 per pixel over the whole
     * source and dither the result - ~46k pixels x 16 float evaluations, on
     * the same 240 MHz core that is already the render bottleneck, every track
     * change. Worse than the cost: the art arriving here is ALREADY RGB565 and
     * already dithered by the helper, so re-quantising it a second time threw
     * away detail the helper had been careful to preserve.
     *
     * The helper does it in 64-bit float on full-precision RGB before its own
     * single dither, where it is exact and free. See VignetteKeep in
     * Program.cs; the curve and the 4x4 supersampling are identical, so the
     * result on the panel is the same treatment computed better.
     *
     * Copied into pending_art rather than the live source because the render
     * task is reading that buffer from the other core right now, and writing
     * it here would tear the disc mid-frame. */
    memcpy(pending_art, rgb565,
           (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2);

    /* Hand it to the render loop. If the very first art is arriving there is
     * nothing to fade from, so take it immediately â€” fading up from a black
     * disc looks like a fault, not a transition. */
    if (!has_art) {
        memcpy(src_sprite->getBuffer(), pending_art,
               (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2);
        has_art = true;
        return;
    }
    xfade_start_us = esp_timer_get_time();
    xfade_active = true;
}

/* Advance the track-change crossfade by one frame.
 *
 * Called from the render loop, so it is naturally serialised with the reads of
 * the source buffer â€” no lock needed, and no tearing, which a bulk overwrite
 * from the LVGL thread would have caused every track change.
 *
 * Mixes the whole source each call: at 192 px that is 36k pixels of two loads,
 * a lerp and a store, which measured well inside the frame budget. */
static void xfade_step()
{
    if (!xfade_active || pending_art == nullptr) return;

    const int64_t elapsed = esp_timer_get_time() - xfade_start_us;
    int32_t t = (int32_t)((elapsed * 256) / (VINYL_ART_XFADE_MS * 1000));
    if (t >= 256) t = 256;

    uint16_t *src = (uint16_t *)src_sprite->getBuffer();
    const uint16_t *nw = pending_art;
    const size_t n = (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D;

    if (t >= 256) {
        memcpy(src, nw, n * 2);
        xfade_active = false;
        return;
    }

    /* Per-channel lerp in 565. Smoothstep on t so the dissolve eases at both
     * ends rather than starting and stopping abruptly. */
    const int32_t ts = (t * t * (3 * 256 - 2 * t)) >> 16;   /* 0..256 */
    const int32_t inv = 256 - ts;

    for (size_t i = 0; i < n; i++) {
        const uint16_t a = src[i], b = nw[i];
        const uint32_t r = (((a >> 11) & 0x1F) * inv + ((b >> 11) & 0x1F) * ts) >> 8;
        const uint32_t g = (((a >>  5) & 0x3F) * inv + ((b >>  5) & 0x3F) * ts) >> 8;
        const uint32_t bl = ((a & 0x1F) * inv + (b & 0x1F) * ts) >> 8;
        src[i] = (uint16_t)((r << 11) | (g << 5) | bl);
    }
}

/* Stage timings, us, averaged by the caller's report. Kept so the cost of the
 * clear, the rotate and the panel push can be told apart â€” the first hardware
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

    /* Advance any track-change dissolve before drawing, so this frame shows the
     * mixed result. Runs here rather than from the LVGL thread so it cannot
     * race the reads below. */
    xfade_step();

    /* Advance the reveal once per frame, before any band is composited, so
     * every band in this frame uses the SAME opacity and rise. Ticking per band
     * would shear the overlay: the top of the text would carry a different
     * opacity from the bottom. */
    meta_tick();

    /* Same reasoning for the ring: sample the interpolated position once, so
     * every band draws one consistent sweep and the arc has no step in it. */
    const int32_t ring_sweep = ring_sweep_now();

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
     * The AA variant is still avoided â€” it blends every pixel through
     * argb8888 and measured 189 ms/frame, 8x slower, for a difference nobody
     * can see on a disc that is turning. */
    /* The zoom factor lives in rotate_band_bilinear now, folded into the
     * fixed-point step so the inner loop never divides. */
    const int   c    = VINYL_RECORD_D / 2;
    const int32_t spindle_r2 = SPINDLE_R * SPINDLE_R;

    /* The record draws every disc pixel, always. Reserving rows for LVGL split
     * the artwork between two renderers and put a visible seam across the disc
     * with stale, misaligned art below it. */
    const int y_limit = VINYL_RECORD_D;

    for (int by = 0; by < y_limit; by += VINYL_BAND_H) {
        const int band_h = (by + VINYL_BAND_H <= y_limit)
                         ? VINYL_BAND_H : (y_limit - by);

        /* Skip bands entirely outside the inscribed circle â€” the top and bottom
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

        /* Nearest-neighbour, via LGFX.
         *
         * A hand-written bilinear sampler was built and measured here to fix
         * the rotation aliasing (edges crawling as the disc turns). It does not
         * pay: 68-78 ms/frame against ~18 for this call.
         *
         * The interesting part is WHY, because two plausible explanations were
         * ruled out by measurement:
         *   - Not PSRAM bandwidth. Moving the source into internal SRAM took it
         *     from 76 to 68.7 ms â€” almost nothing.
         *   - Not the interpolation arithmetic. Skipping the lerps for samples
         *     that land near a texel centre (about half of them) changed
         *     nothing at all.
         * What is left is the loop itself: LGFX's inner loops are hand-tuned
         * per colour depth and a portable-C rewrite does not come close. The
         * same conclusion was reached once before in this project with a scalar
         * nearest sampler (13 FPS against LGFX's 19-26).
         *
         * So the aliasing stands, and the honest fix is more source pixels
         * rather than a better sampler. rotate_band_bilinear is kept below,
         * unused, because the measurements above are worth more than the code
         * and someone will otherwise try this again. */
        src_sprite->pushRotateZoom(band_sprite,
                                   VINYL_RECORD_D / 2.0f,
                                   VINYL_RECORD_D / 2.0f - (float)by,
                                   angle_deg,
                                   (float)VINYL_RECORD_D / VINYL_RECORD_SRC_D,
                                   (float)VINYL_RECORD_D / VINYL_RECORD_SRC_D,
                                   TFT_BLACK);

        const int64_t t_rot = esp_timer_get_time();

        /* Spindle hole. The vignette is already baked into the source by
         * Vinyl_Record_SetArt â€” that works because it is radially symmetric
         * about the same centre the record turns about, so a source pixel keeps
         * its radius under rotation. Applying it per frame instead measured
         * ~16 ms over ~180k pixels, most of the budget between 16 and 40 FPS.
         *
         * Only the rows that actually cross the spindle are touched. */
        for (int y = first; y <= last; y++) {
            const int dy = y - c;
            const int dy2 = dy * dy;
            if (dy2 >= spindle_r2) continue;

            const int x0 = row_x0[y], x1 = row_x1[y];
            uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;

            const int half = (int)sqrtf((float)(spindle_r2 - dy2));
            int sa = c - half, sb = c + half;
            if (sa < x0) sa = x0;
            if (sb > x1) sb = x1;
            for (int x = sa; x <= sb; x++) dst[x] = 0;
        }

        /* â”€â”€ The overlay: scrim, then text, in that order â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€
         *
         * Both are composited into the band BEFORE it is pushed, so what
         * reaches the panel is already the finished image. This is the whole
         * architectural fix: there is exactly one writer for these pixels, so
         * the text cannot be erased by the disc underneath it and needs no
         * arbitration with LVGL at all.
         *
         * Scrim first because the text sits ON it â€” the shadow is what makes
         * the words legible over bright artwork, so it has to be applied to the
         * artwork before the glyphs are laid over the result.
         *
         * `opa` fades both together, which is what the mockup's `.meta` does to
         * its children. `rise` shifts only the text: the scrim is anchored to
         * the panel edge in the mockup (`bottom: 0`) and does not travel. */
        const int opa = meta_opa;
        if (opa > 0) {
            /* Scrim: a per-row darkening ramp, dithered.
             *
             * Dithering is not optional on a gradient this large â€” a smooth
             * RGB565 ramp quantises into visible concentric bands, which this
             * project has already fought twice (the vignette bake and LVGL's
             * own lv_color_mix). The Bayer threshold participates in the single
             * quantisation back to 5/6 bits so each channel dithers at its own
             * LSB. */
            for (int y = first; y <= last; y++) {
                const int from_bottom = VINYL_RECORD_D - 1 - y;
                if (from_bottom >= VINYL_SCRIM_H) continue;

                /* The strip is always its full height; `opa` is an OPACITY, not
                 * an extent. The mockup fades `.meta` in as one block â€” the
                 * scrim never grows or slides, it appears with the text. */
                const uint32_t base = scrim_keep[from_bottom];
                const uint32_t k_row =
                    VIG_ONE - (((VIG_ONE - base) * (uint32_t)opa) >> 8);
                if (k_row >= VIG_ONE) continue;

                const int x0 = row_x0[y], x1 = row_x1[y];
                uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;
                const uint8_t *bayer_row = bayer8[y & 7];

                /* Straight multiply by the row's keep factor.
                 *
                 * An earlier version tried to "avoid double-darkening" by
                 * dividing the row factor by the vignette's. That was wrong in
                 * the worst way: where the vignette had already darkened a
                 * pixel, k_vig is small, so k_row/k_vig came out GREATER than
                 * 1 and the scrim BRIGHTENED the bottom of the disc. The frame
                 * dump showed it plainly â€” the scrim band was the lightest
                 * part of the picture.
                 *
                 * Compounding is fine here and is what the approved design did:
                 * the vignette is a property of the artwork and the scrim is a
                 * shadow laid over the finished disc. Two multiplies is what a
                 * shadow over a vignetted image physically looks like. */
                for (int x = x0; x <= x1; x++) {
                    const uint32_t k = k_row;
                    const uint16_t p = dst[x];
                    const uint32_t th = bayer_row[x & 7];
                    uint32_t r = (((p >> 11) & 0x1F) * k + (th << 6)) >> 12;
                    uint32_t g = (((p >>  5) & 0x3F) * k + (th << 6)) >> 12;
                    uint32_t b = (( p        & 0x1F) * k + (th << 6)) >> 12;
                    if (r > 31) r = 31;
                    if (g > 63) g = 63;
                    if (b > 31) b = 31;
                    dst[x] = (uint16_t)((r << 11) | (g << 5) | b);
                }
            }

            /* Text: blend the alpha mask LVGL rasterised at the last track
             * change. Reading `live` once here (rather than per row) means a
             * track change landing mid-band composites one mask or the other,
             * never half of each.
             *
             * `rise` offsets which mask row lands on which panel row. The
             * mockup starts the block 18 px BELOW its resting place and moves
             * it up as it fades in (translateY(18px) -> 0), so the glyphs must
             * start low and rise.
             *
             * Getting this sign right is not obvious, because the offset is
             * applied to the mask index rather than to the glyph position: to
             * draw a glyph LOWER on the panel, a given panel row has to sample
             * a HIGHER row of the mask, so the offset is subtracted. The first
             * version added it and the text visibly dropped into place instead
             * of rising. */
            const vinyl_text_mask_t *tm = Vinyl_Text_Get();
            if (tm != nullptr && tm->ready && tm->alpha != nullptr) {
                for (int y = first; y <= last; y++) {
                    const int my = y - VINYL_TEXT_Y0 - meta_rise;
                    if (my < 0 || my >= VINYL_TEXT_H) continue;

                    const int mx0 = tm->row_x0[my];
                    const int mx1 = tm->row_x1[my];
                    if (mx1 < mx0) continue;             /* empty row */

                    /* Clip to the disc: the mask is full panel width but the
                     * glass is round, and a glyph outside the circle would be
                     * written into a band region that is never pushed. */
                    int x0 = mx0 > row_x0[y] ? mx0 : row_x0[y];
                    int x1 = mx1 < row_x1[y] ? mx1 : row_x1[y];
                    if (x1 < x0) continue;

                    /* Which line this row belongs to is a property of the MASK,
                     * not of the panel: during the rise the glyphs are
                     * displaced, so testing the panel row would move the colour
                     * boundary across the text as it animates. */
                    const uint16_t col = (my >= TEXT_ARTIST_MASK_ROW)
                                       ? TEXT_COL_ARTIST : TEXT_COL_TITLE;
                    const uint8_t *mrow = tm->alpha + (size_t)my * VINYL_TEXT_W;
                    uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;

                    for (int x = x0; x <= x1; x++) {
                        const uint32_t a = mrow[x];
                        if (a == 0) continue;
                        /* Glyph coverage times the block's opacity: one
                         * multiply, and it is what makes the text fade in step
                         * with the scrim rather than merely at the same time. */
                        dst[x] = blend565(dst[x], col, (a * (uint32_t)opa) >> 8);
                    }
                }
            }
        }

        /* Progress ring, drawn last so it sits above the scrim at the rim.
         *
         * Analytic rather than masked: it is an annulus, so the test is a
         * radius band per pixel, and the arc's extent is one angle comparison.
         * That costs less than storing and reading a 480x480 mask would, and it
         * updates for free when the value changes. */
        if (ring_sweep >= 0) {
            draw_ring_band(band, by, first, last, ring_sweep);
        }

        /* Diagnostics last, so they sit over everything and stay legible. */
        draw_ring_debug(band, by, first, last);


        const int64_t t1 = esp_timer_get_time();

        /* Push straight away rather than accumulating a whole frame: the panel
         * DMA for this band overlaps the CPU rotating the next one.
         *
         * Serialised against LVGL's flush â€” both write the same single
         * framebuffer from different cores, and interleaved writes tear.
         *
         * The lock is taken per band, not per frame, deliberately: holding it
         * across the whole disc would block LVGL's flush for ~20 ms and make
         * the metadata fades stutter. Thirty short holds cost less than one
         * long one costs the UI. */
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

/* ── Scanline compositor (no_fb mode) ───────────────────────────────────────
 *
 * The frame state is latched once per VSYNC and read by every band, so a frame
 * cannot shear between bands drawn at different angles. Plain globals rather
 * than a struct with a lock: the writer is the VSYNC callback and the readers
 * are bounce-empty callbacks on the same core, never concurrent, and a lock in
 * an ISR that must not miss a deadline is exactly what this mode cannot afford.
 */
namespace {

/* Integer square root, because this side of the code runs in an ISR.
 *
 * The Xtensa FPU's registers are not saved on interrupt entry, so a single
 * float operation inside the bounce-empty callback raises a coprocessor
 * exception and panics the core. That is not a subtle failure - the board boot
 * loops - but it is easy to walk into, because the same expressions are
 * perfectly fine in the task-context version of this renderer.
 *
 * Newton's method, seeded by bit-width. Converges in 4-5 iterations for the
 * radii used here and costs a few tens of cycles. */
inline uint32_t isqrt32(uint32_t v)
{
    if (v == 0) return 0;
    uint32_t x = v, y = (x + 1) >> 1;
    while (y < x) { x = y; y = (x + v / x) >> 1; }
    return x;
}

int32_t  frame_xs = 65536, frame_ys = 0;   /* 16.16 rotation step */
int      frame_opa = 0;                    /* overlay opacity, 0..256 */
int      frame_rise = 0;                   /* text rise, panel rows */
int32_t  frame_sweep = -1;                 /* ring sweep, 0..4096 */
int32_t  frame_sweep_dx = 0, frame_sweep_dy = 4096;

}  // namespace

extern "C" void Vinyl_Record_BeginFrame(float angle_deg)
{
    if (!ready) return;
    current_angle = angle_deg;

    /* Everything the bands need, computed once here so the per-band callback
     * is pure arithmetic on values it cannot recompute differently. */
    xfade_step();
    meta_tick();

    const float rad = angle_deg * 3.14159265358979f / 180.0f;
    const float inv_zoom = (float)VINYL_RECORD_SRC_D / (float)VINYL_RECORD_D;
    frame_xs = (int32_t)(cosf(rad) * inv_zoom * 65536.0f);
    frame_ys = (int32_t)(sinf(rad) * inv_zoom * 65536.0f);

    frame_opa  = meta_opa;
    frame_rise = meta_rise;

    frame_sweep = ring_sweep_now();
    if (frame_sweep >= 0) {
        const float sr = (float)frame_sweep * (6.28318531f / 4096.0f);
        frame_sweep_dx = (int32_t)(sinf(sr) * 4096.0f);
        frame_sweep_dy = (int32_t)(cosf(sr) * 4096.0f);
    }
}

extern "C" IRAM_ATTR void Vinyl_Record_FillBand(uint16_t *dst, int y0, int rows)
{
    if (!ready) return;

    const uint16_t *const src = (const uint16_t *)src_sprite->getBuffer();
    if (src == nullptr) return;

    const int c = VINYL_RECORD_D / 2;
    const int32_t half_src = (VINYL_RECORD_SRC_D << 16) / 2;
    const int32_t max_uv = (VINYL_RECORD_SRC_D - 1) << 16;
    const int32_t spindle_r2 = SPINDLE_R * SPINDLE_R;

    for (int r = 0; r < rows; r++) {
        const int y = y0 + r;
        uint16_t *out = dst + (size_t)r * VINYL_DISPLAY_D;

        /* Outside the disc entirely: black the row and move on. The panel is
         * round, so these pixels are behind the bezel, but they still have to
         * be written — nothing else is going to. */
        if (y < 0 || y >= VINYL_RECORD_D || row_x1[y] < row_x0[y]) {
            memset(out, 0, (size_t)VINYL_DISPLAY_D * 2);
            continue;
        }

        const int x0 = row_x0[y], x1 = row_x1[y];

        /* Corners left of and right of the disc on this row. */
        if (x0 > 0) memset(out, 0, (size_t)x0 * 2);
        if (x1 < VINYL_DISPLAY_D - 1)
            memset(out + x1 + 1, 0, (size_t)(VINYL_DISPLAY_D - 1 - x1) * 2);

        const int dy = y - c;
        int32_t u = half_src + (x0 - c) * frame_xs + dy * frame_ys;
        int32_t v = half_src - (x0 - c) * frame_ys + dy * frame_xs;

        /* Rotated art, nearest — the same sampler the framebuffer path uses,
         * for the same reason (a hand-written bilinear measured 4x slower). */
        for (int x = x0; x <= x1; x++, u += frame_xs, v -= frame_ys) {
            if ((uint32_t)u > (uint32_t)max_uv ||
                (uint32_t)v > (uint32_t)max_uv) {
                out[x] = 0;
                continue;
            }
            out[x] = src[((uint32_t)v >> 16) * VINYL_RECORD_SRC_D +
                         ((uint32_t)u >> 16)];
        }

        /* Spindle hole.
         *
         * isqrt, not sqrtf: this runs in the bounce-empty ISR, and the Xtensa
         * FPU is not saved across interrupt entry. Any float operation here
         * raises a coprocessor exception and panics the core - which it did,
         * on the first flash of this path. Everything in this function is
         * integer for that reason; the per-frame float work (sin/cos of the
         * angle, the sweep vector) is done once in Vinyl_Record_BeginFrame,
         * which runs in the VSYNC callback... also an ISR, so that had to move
         * too. See the note there. */
        const int dy2 = dy * dy;
        if (dy2 < spindle_r2) {
            const int half = isqrt32((uint32_t)(spindle_r2 - dy2));
            int sa = c - half, sb = c + half;
            if (sa < x0) sa = x0;
            if (sb > x1) sb = x1;
            for (int x = sa; x <= sb; x++) out[x] = 0;
        }

        /* Scrim, then text — same order and same maths as the band path. */
        if (frame_opa > 0) {
            const int from_bottom = VINYL_RECORD_D - 1 - y;
            if (from_bottom < VINYL_SCRIM_H) {
                const uint32_t base = scrim_keep[from_bottom];
                const uint32_t k_row =
                    VIG_ONE - (((VIG_ONE - base) * (uint32_t)frame_opa) >> 8);
                if (k_row < VIG_ONE) {
                    const uint8_t *bayer_row = bayer8[y & 7];
                    for (int x = x0; x <= x1; x++) {
                        const uint16_t p = out[x];
                        const uint32_t th = bayer_row[x & 7];
                        uint32_t rr = (((p >> 11) & 0x1F) * k_row + (th << 6)) >> 12;
                        uint32_t gg = (((p >>  5) & 0x3F) * k_row + (th << 6)) >> 12;
                        uint32_t bb = (( p        & 0x1F) * k_row + (th << 6)) >> 12;
                        if (rr > 31) rr = 31;
                        if (gg > 63) gg = 63;
                        if (bb > 31) bb = 31;
                        out[x] = (uint16_t)((rr << 11) | (gg << 5) | bb);
                    }
                }
            }

            const vinyl_text_mask_t *tm = Vinyl_Text_Get();
            if (tm != nullptr && tm->ready && tm->alpha != nullptr) {
                const int my = y - VINYL_TEXT_Y0 - frame_rise;
                if (my >= 0 && my < VINYL_TEXT_H) {
                    int mx0 = tm->row_x0[my], mx1 = tm->row_x1[my];
                    if (mx1 >= mx0) {
                        if (mx0 < x0) mx0 = x0;
                        if (mx1 > x1) mx1 = x1;
                        const uint16_t col = (my >= TEXT_ARTIST_MASK_ROW)
                                           ? TEXT_COL_ARTIST : TEXT_COL_TITLE;
                        const uint8_t *mrow = tm->alpha + (size_t)my * VINYL_TEXT_W;
                        for (int x = mx0; x <= mx1; x++) {
                            const uint32_t a = mrow[x];
                            if (a == 0) continue;
                            out[x] = blend565(out[x], col,
                                              (a * (uint32_t)frame_opa) >> 8);
                        }
                    }
                }
            }
        }

        /* Progress ring. */
        if (frame_sweep >= 0) {
            const int32_t r2_out_f2 = (RING_R_OUT + 1) * (RING_R_OUT + 1);
            const int32_t r2_sh_f2  = (RING_R_IN - 2) * (RING_R_IN - 2);
            const int32_t r2_core_out = (RING_R_OUT - 1) * (RING_R_OUT - 1);
            const int32_t r2_core_in  = (RING_R_IN + 1) * (RING_R_IN + 1);
            const int32_t r2_in = RING_R_IN * RING_R_IN;

            if (dy2 <= r2_out_f2) {
                const int half_out = (int)isqrt32((uint32_t)(r2_out_f2 - dy2)) + 1;
                const int half_sh  = (dy2 < r2_sh_f2)
                                   ? (int)isqrt32((uint32_t)(r2_sh_f2 - dy2)) - 1 : -1;
                for (int side = 0; side < 2; side++) {
                    int xa, xb;
                    if (half_sh < 0) {
                        if (side == 1) break;
                        xa = c - half_out; xb = c + half_out;
                    } else if (side == 0) {
                        xa = c - half_out; xb = c - half_sh;
                    } else {
                        xa = c + half_sh;  xb = c + half_out;
                    }
                    if (xa < x0) xa = x0;
                    if (xb > x1) xb = x1;

                    for (int x = xa; x <= xb; x++) {
                        const int dx = x - c;
                        const int32_t r2 = dx * dx + dy2;
                        if (r2 > r2_out_f2 || r2 < r2_sh_f2) continue;

                        /* Coverage in 8.8 fixed point. The radius is carried at
                         * 256x so the one-pixel feather has 256 steps across
                         * it, which is the same resolution the float version
                         * had and well beyond what RGB565 can show. */
                        int cov;
                        if (r2 <= r2_core_out && r2 >= r2_core_in) {
                            cov = 256;
                        } else {
                            const int32_t r256 = (int32_t)isqrt32((uint32_t)r2 << 16);
                            cov = 256;
                            if (r256 > (RING_R_OUT - 1) * 256)
                                cov = RING_R_OUT * 256 - r256;
                            else if (r256 < (RING_R_IN + 1) * 256)
                                cov = r256 - RING_R_IN * 256;
                            if (cov > 256) cov = 256;
                        }

                        if (cov <= 0) {
                            const int32_t r256 = (int32_t)isqrt32((uint32_t)r2 << 16);
                            int scov = r256 - (RING_R_IN - 1) * 256;
                            if (scov > 256) scov = 256;
                            if (scov > 0) {
                                out[x] = blend565(out[x], 0x0000,
                                    (RING_OPA_SHADOW * (uint32_t)scov) >> 8);
                            }
                            continue;
                        }
                        if (r2 < r2_in) {
                            out[x] = blend565(out[x], 0x0000, RING_OPA_SHADOW);
                            continue;
                        }

                        const int32_t cross =
                            (int32_t)dx * frame_sweep_dy - (int32_t)(-dy) * frame_sweep_dx;
                        const int32_t dot =
                            (int32_t)dx * frame_sweep_dx + (int32_t)(-dy) * frame_sweep_dy;
                        const bool elapsed = (frame_sweep <= 2048)
                                           ? (cross <= 0 && dot >= 0)
                                           : (cross <= 0 || dot >= 0);
                        const uint32_t opa = elapsed ? RING_OPA_ACT : RING_OPA_BG;
                        out[x] = blend565(out[x], 0xFFFF, (opa * (uint32_t)cov) >> 8);
                    }
                }
            }
        }
    }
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

extern "C" void Vinyl_Record_ShowMeta(bool shown)
{
    /* Post a request; the render task consumes it and clears it.
     *
     * +1/-1 rather than a boolean flag, because the render task owns the phase
     * and the dwell. A level would have to be cleared by whoever set it, and
     * nothing does â€” the hold expires inside the state machine, not in the UI â€”
     * so a stuck 1 pinned the overlay open permanently. */
    meta_want_shown = shown ? 1 : -1;
}

extern "C" bool Vinyl_Record_MetaVisible(void)
{
    return meta_phase != META_OFF;
}

/* Every position update, with enough context to reconstruct what happened.
 *
 * The panel overlay says WHAT the ring is showing; this says WHY. Each line
 * carries the incoming values, what the ring had already interpolated to, and
 * the decision taken â€” so a jump can be traced to either a bad input or a wrong
 * re-anchor without reproducing it. Rate-limited to one line per update, and
 * updates are ~1 Hz, so it does not flood the console.
 *
 * Printed unconditionally while this bug is open. */
extern "C" void Vinyl_Record_SetPosition(uint32_t position_ms, uint32_t duration_ms)
{
    const int64_t now = esp_timer_get_time();

    /* Re-anchor only when the update actually disagrees with where the ring has
     * already interpolated to.
     *
     * The helper heartbeats about once a second whether or not the position
     * moved. Re-anchoring on every one of those snapped the ring back to the
     * reported value each time â€” and since the helper may itself be
     * extrapolating a frozen SMTC position, the two estimates drift apart
     * between beats and the correction is visible as a jump.
     *
     * Small disagreements are absorbed by leaving the interpolation running;
     * anything past the threshold is a real event (a seek, a track change, a
     * session that started reporting properly) and is worth the snap. Half a
     * second is under a pixel of arc on a 480 px ring. */
    /* A changed duration means a different track, so take the position as
     * given. This is NOT sufficient on its own to catch a track change â€”
     * two songs of the same length leave the duration identical and the ring
     * then kept interpolating from the previous track's anchor, which is why
     * it could sit wildly ahead or behind after a skip. Vinyl_UI calls
     * Vinyl_Record_ResetPosition on the actual title/artist change. */
    if (duration_ms != pos_dur_ms) {
        ESP_LOGW(REC_TAG, "pos: DUR %lu->%lu, base=%lu play=%d  [re-anchor]",
                 (unsigned long)pos_dur_ms, (unsigned long)duration_ms,
                 (unsigned long)position_ms, pos_playing);
        pos_base_ms = position_ms;
        pos_dur_ms  = duration_ms;
        pos_at_us   = now;
        return;
    }

    uint32_t projected = pos_base_ms;
    if (pos_playing) {
        const int64_t adv = (now - pos_at_us) / 1000;
        if (adv > 0) projected += (uint32_t)adv;
    }

    /* Asymmetric, and much wider than it looks like it should be.
     *
     * SMTC does not deliver a clean 1 Hz ramp. Measured on hardware during a
     * track change it repeats a stale position for two or three updates while
     * real time advances, then jumps forward to catch up â€” so a symmetric
     * +/-500 ms window snapped on nearly every update, and each snap is a
     * visible discontinuity in the arc. That was the "randomly jumping" ring.
     *
     * Backwards (the report is behind the estimate) is the stutter case and is
     * absorbed generously: the estimate is almost certainly closer to the truth
     * than a value SMTC has already repeated twice. Forwards is treated more
     * tightly, because a report ahead of the estimate is what a real seek looks
     * like and that genuinely should move the ring.
     *
     * A seek backwards past 3 s still snaps, which is what the user would
     * expect from dragging the scrubber. */
    const int32_t delta = (int32_t)position_ms - (int32_t)projected;
    const bool snap = (delta > 2000 || delta < -3000);

    ESP_LOGW(REC_TAG, "pos: in=%lu proj=%lu d=%ld age=%lums play=%d %s",
             (unsigned long)position_ms, (unsigned long)projected,
             (long)delta, (unsigned long)((now - pos_at_us) / 1000),
             pos_playing, snap ? "SNAP" : "keep");

    if (snap) {
        pos_base_ms = position_ms;
        pos_at_us   = now;
    } else if (delta != 0) {
        /* Glide the residual instead of ignoring it.
         *
         * Absorbing a disagreement entirely means the estimate never converges
         * on the truth, so the ring would sit a fixed distance from it for the
         * whole track. Feeding a quarter of the error back each update pulls it
         * into agreement over a few updates, slowly enough that the motion
         * stays continuous.
         *
         * The anchor time has to move with the base, or the correction is
         * immediately undone: pos_base_ms is the position AT pos_at_us, so
         * adjusting one without the other just re-derives the same projection.
         * Getting that wrong made the estimate advance ~340 ms per 250 ms tick
         * and re-snap in a sawtooth every fourth update. */
        /* Converge proportionally to how long the gap was, not by a fixed
         * fraction.
         *
         * Updates do not arrive on a tidy 1 Hz cadence — measured gaps run from
         * 50 ms to 3.7 s on a browser session — and a flat quarter-of-the-error
         * step means the correction applied after a 3.7 s gap is the same size
         * as after a 50 ms one. The error accumulated over that gap is much
         * larger, so the estimate never catches up and the ring sits visibly
         * off. Correct nearly all of a stale update's error, and only a little
         * of a fresh one's, which keeps the arc smooth while it is being fed
         * steadily and still snaps it back into line after a lull. */
        const int32_t gap_ms = (int32_t)((now - pos_at_us) / 1000);
        int32_t num = gap_ms > 2000 ? 7 : (gap_ms > 700 ? 4 : 1);
        pos_base_ms = (uint32_t)((int32_t)projected + (delta * num) / 8);
        pos_at_us   = now;
    }
}

extern "C" void Vinyl_Record_SetRingDebug(bool on)
{
    ring_debug = on;
}

extern "C" bool Vinyl_Record_GetRingDebug(void)
{
    return ring_debug;
}

extern "C" void Vinyl_Record_ResetPosition(uint32_t position_ms, uint32_t duration_ms)
{
    /* Unconditional. A track change is a discontinuity, not a correction, so
     * none of SetPosition's drift-absorbing logic applies. */
    ESP_LOGW(REC_TAG, "pos: RESET to %lu / %lu (was %lu / %lu)",
             (unsigned long)position_ms, (unsigned long)duration_ms,
             (unsigned long)pos_base_ms, (unsigned long)pos_dur_ms);
    pos_base_ms = position_ms;
    pos_dur_ms  = duration_ms;
    pos_at_us   = esp_timer_get_time();
}

extern "C" void Vinyl_Record_SetPlaying(bool playing)
{
    /* Re-anchor on the transition too, otherwise the time spent paused is
     * counted as elapsed the moment playback resumes. */
    if ((pos_playing != 0) != playing) {
        const int64_t now = esp_timer_get_time();
        if (pos_playing) {                 /* pausing: bank what has elapsed */
            const int64_t adv = (now - pos_at_us) / 1000;
            pos_base_ms = (uint32_t)(pos_base_ms + (adv > 0 ? adv : 0));
        }
        pos_at_us = now;
        ESP_LOGW(REC_TAG, "pos: play=%d, base now %lu",
                 playing, (unsigned long)pos_base_ms);
    }
    pos_playing = playing ? 1 : 0;
}

/* Dump a coarse ASCII rendering of the disc to the console.
 *
 * Debugging this by photograph has cost several wrong diagnoses â€” the panel is
 * the only source of truth and it was not visible from here. This samples the
 * composed band as it is drawn and prints a luminance map, which is enough to
 * see a seam, a black slab, or a scrim that is crushing the rim, without
 * needing a camera. */
extern "C" void Vinyl_Record_DumpFrame(void)
{
    if (!ready) return;

    const int STEP = 16;                       /* 30x30 cells over 480 px */
    const uint16_t *src = (const uint16_t *)src_sprite->getBuffer();
    if (src == nullptr) return;

    const float rad = current_angle * 3.14159265358979f / 180.0f;
    const float scale = (float)VINYL_RECORD_SRC_D / (float)VINYL_RECORD_D;
    const int32_t cos_fp = (int32_t)(cosf(rad) * scale * 65536.0f);
    const int32_t sin_fp = (int32_t)(sinf(rad) * scale * 65536.0f);
    const int32_t half_src = (VINYL_RECORD_SRC_D << 16) / 2;
    const int c = VINYL_RECORD_D / 2;
    printf("--- frame: angle=%.1f meta_opa=%d rise=%d phase=%d ---\n",
           (double)current_angle, meta_opa, meta_rise, (int)meta_phase);
    /* Print the scrim curve itself so its effect can be read directly rather
     * than inferred from artwork that has its own bright and dark regions. */
    /* Scrim: print at the mockup's own stop positions so the two can be
     * compared directly. Expected alpha 1.00 .78 .44 .16 0 -> keep 0 22 56 84 100. */
    printf("scrim keep %% at 0/18/45/72/100%%: ");
    {
        const int at[5] = { 0, 34, 85, 136, VINYL_SCRIM_H - 1 };
        for (int j = 0; j < 5; j++)
            printf("%lu ", (unsigned long)(scrim_keep[at[j]] * 100 / VIG_ONE));
    }
    printf("\n");
    /* Vignette: keep %% at r = 0, 150 (flat edge), 195 (mid ramp), 240 (rim).
     * Expected 82 82 ~47 8. */
    printf("vig keep %% at r=0/150/195/240: ");
    {
        const int rr[4] = { 0, 150, 195, 239 };
        for (int j = 0; j < 4; j++) {
            int idx = (rr[j] * rr[j]) >> VIG_R2_SHIFT;
            if (idx >= VIG_LEN) idx = VIG_LEN - 1;
            printf("%lu ", (unsigned long)(vig_keep[idx] * 100 / VIG_ONE));
        }
    }
    printf("\n");

    for (int y = 0; y < VINYL_RECORD_D; y += STEP) {
        char line[VINYL_RECORD_D / 16 + 2];
        int n = 0;
        for (int x = 0; x < VINYL_RECORD_D; x += STEP) {
            const int dx = x - c, dy = y - c;
            const int32_t r2 = dx * dx + dy * dy;
            if (r2 > (VINYL_RECORD_D / 2) * (VINYL_RECORD_D / 2)) {
                line[n++] = ' ';                       /* outside the disc */
                continue;
            }
            /* Sample the rotated source, then apply vignette and scrim exactly
             * as the draw loop does. */
            int32_t sx = half_src + dx * cos_fp + dy * sin_fp;
            int32_t sy = half_src - dx * sin_fp + dy * cos_fp;
            const uint32_t ux = (uint32_t)sx >> 16, uy = (uint32_t)sy >> 16;
            uint32_t lum = 0;
            if (ux < (uint32_t)VINYL_RECORD_SRC_D &&
                uy < (uint32_t)VINYL_RECORD_SRC_D) {
                const uint16_t p = src[uy * VINYL_RECORD_SRC_D + ux];
                lum = (((p >> 11) & 0x1F) * 2 + ((p >> 5) & 0x3F) + (p & 0x1F) * 2) / 4;
            }
            /* The source already carries the vignette, so only the scrim is
             * applied here â€” same straight multiply as the draw loop, scaled by
             * the block's current opacity. */
            const int from_bottom = VINYL_RECORD_D - 1 - y;
            if (from_bottom < VINYL_SCRIM_H && meta_opa > 0) {
                const uint32_t base = scrim_keep[from_bottom];
                const uint32_t k =
                    VIG_ONE - (((VIG_ONE - base) * (uint32_t)meta_opa) >> 8);
                lum = lum * k / VIG_ONE;
            }
            line[n++] = " .:-=+*#%@"[lum > 63 ? 9 : (lum * 10) / 64];
        }
        line[n] = '\0';
        printf("%s\n", line);
    }
    printf("--- end ---\n");
}
