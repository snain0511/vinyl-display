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
#include "Vinyl_Boot.h"

#include <cstring>
#include <cmath>
#include <M5GFX.h>
#include <lgfx/v1/LGFX_Sprite.hpp>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "esp_lcd_panel_ops.h"

static const char *REC_TAG = "VinylRecord";

/* Profiling switch: skip the progress ring to attribute the "scrim" stage time.
 * That stage brackets everything between the rotation and the push, so a number
 * there does not say WHICH of spindle/scrim/text/ring owns it. Temporary. */
#ifndef VINYL_PROFILE_NO_RING
#define VINYL_PROFILE_NO_RING 0
#endif

extern "C" esp_lcd_panel_handle_t panel_handle;   /* from ST7701S.c */

namespace {

/* Source sprite: the treated album art, square, kept in PSRAM. Rotation reads
 * from here every frame â€” LovyanGFX's inner loop handles the sampling. */
lgfx::LGFX_Sprite *src_sprite = nullptr;

/* ── Source padding, and why it makes the bounds check removable ─────────────
 *
 * SPNFY's "remove bounds checks" step (32 ms -> 30 in their table) works by
 * sizing the source buffer with a margin so the sampler physically cannot read
 * outside it. Porting that safely means proving the margin is big enough for
 * OUR geometry rather than copying their number, so:
 *
 * The rotation maps a destination pixel at radius R (from the disc centre) to a
 * source point at radius R * SRC_D/RECORD_D, whatever the angle — rotation
 * preserves radius, which is the same property the baked vignette relies on.
 * The largest R the sampler is ever asked for is set by the span table, which
 * bounds every row to the inscribed circle: R <= RECORD_D/2 = 240. So the
 * furthest source radius is
 *
 *     240 * 224/480 = 112 = SRC_D/2 exactly.
 *
 * That is the source's own half-width, so an extreme sample lands exactly on
 * the last texel (index 223) and bilinear then needs texel 224 — one past the
 * end. Hence a margin is required, and it is required on the right/bottom for
 * the +1 tap and on the left/top because the fixed-point centre can round the
 * start of a row a fraction of a texel negative.
 *
 * 2 px on every side: 1 for the +1 neighbour, 1 for fixed-point rounding at
 * either extreme. The padding is filled black and never written by SetArt, so a
 * sample that does stray into it reads black — the same value the old
 * out-of-range branch wrote, so the disc edge looks identical.
 *
 * Cost is (224+4)^2 - 224^2 = 1808 px = 3.6 KB of internal SRAM. That is real
 * money in this project (see INTERNAL_RESERVE) but it is well inside the
 * 107,807 B budget the 224 px source was chosen against: 228^2 * 2 = 103,968 B
 * still fits with ~3.8 KB to spare. */
/* NOTE (2026-08-22 audit): the margin exists ONLY so a bilinear sampler can
 * read its second tap without a bounds check, and every bilinear sampler in
 * this file is now dead — the live path is pushRotateZoom (nearest) and the
 * scanline compositor is compiled out. So this 3.6 KB of internal SRAM is
 * currently buying nothing.
 *
 * Left in place deliberately. Removing it shrinks src_sprite, which moves the
 * pivot and the art placement, and internal SRAM is not the binding constraint
 * today (75 KB free, measured). Reclaim it only alongside a measured need, and
 * re-verify the disc edge and centring on hardware when you do. */
constexpr int SRC_MARGIN = 2;
constexpr int SRC_STRIDE = VINYL_RECORD_SRC_D + 2 * SRC_MARGIN;

/* Internal RAM that must remain free for everything initialising after the
 * record - LVGL's driver, the HTTP/WebSocket server, mDNS, and above all WiFi.
 *
 * 96 KB, and the number is measured rather than inferred. main.c prints free
 * internal RAM before LVGL_Init and again after Vinyl_Net_Init settles; boot
 * allocation costs 68 KB. But that is what boot ALLOCATES, not the requirement:
 * at an 84 KB reserve the board booted cleanly and then WiFi could not stay
 * associated, because esp_wifi allocates from internal RAM at RUNTIME as
 * traffic arrives. 96 KB is the measured 68 plus the ~28 KB the board was
 * already running with, and is known stable over hours.
 *
 * Treat any measurement here as a lower bound, and never judge a change to it
 * on a clean boot alone - watch for reconnects. */
/* 96 KB. DO NOT LOWER THIS. Three attempts have now failed:
 *
 *   84 KB - board booted clean, then WiFi could not stay associated.
 *   88 KB - TRIED AND FAILED, 2026-08-16, exactly the same way: the 240 px
 *           source fit internally, the board booted, and then the log filled
 *           with "WiFi lost, reconnecting" every ~3 seconds, indefinitely.
 *   96 KB - stable over hours.
 *
 * The trap is that the free-heap print AFTER boot shows ~70 KB apparently
 * spare, which makes 88 look like it has 20 KB of margin over the 68 KB that
 * boot allocates. It does not. esp_wifi allocates internal RAM at RUNTIME as
 * traffic arrives, so the "spare" 70 KB is not spare - it is WiFi's working
 * set, claimed and released continuously. A heap print cannot see it.
 *
 * The lesson, which this project keeps relearning: a clean boot proves nothing
 * about this number. Only a soak with real traffic does. */
constexpr size_t INTERNAL_RESERVE = 96 * 1024;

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

/* Mark artwork present.
 *
 * Deliberately does NOT notify the boot state machine. It was wired that way
 * first and the hardware said no: "art ready" fired at 1672 ms, a full second
 * before the display even had an IP address, because Vinyl_UI's PLACEHOLDER
 * disc is pushed through Vinyl_Record_SetArt exactly like real artwork. The
 * connecting animation would have dissolved into a blank record.
 *
 * Readiness is reported by Vinyl_UI_SetAlbumArt instead, which is only ever
 * reached with a real cover off the wire. See Vinyl_Boot_SetArtReady. */
static inline void set_has_art(void)
{
    has_art = true;
}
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

/* Snapshot of the art the fade is coming FROM, unpadded, PSRAM.
 *
 * Needed because the mix has to read the ORIGINAL old pixel every frame. Mixing
 * out of the live source instead makes each frame lerp an already-lerped value,
 * which is an exponential decay whose speed depends on the frame rate rather
 * than a fade with a fixed duration. See xfade_step. */
uint16_t *xfade_from = nullptr;
int       xfade_row = 0;              /* retired; see xfade_step's ANNULUS note */

/* Inner radius of the band this fade still has to write, in source pixels.
 *
 * The iris only ever GROWS, so once a radius is fully inside the reveal its
 * pixels are final and no later frame needs to touch them. This remembers where
 * the previous frame's feather started, and the next frame updates only the
 * annulus from there out to its own edge. See the ANNULUS note in xfade_step -
 * it is what took the fade off the critical path. */
int32_t   xfade_done_r = 0;

/* ── Fade-window telemetry ─────────────────────────────────────────────────
 *
 * §18 exists because the 6 second telemetry line AVERAGED THE FAULT AWAY. The
 * stutter is a ~1 s run of slow frames inside a 6 s window, so mean FPS barely
 * moved and min/max frame period - which measures adjacent-frame jitter, a
 * different thing entirely - stayed flat. Three sessions were misled by that.
 *
 * These count the fade window SPECIFICALLY: how many frames it spanned, how
 * long the whole fade actually took in wall clock, and the worst single frame
 * inside it. A fade that costs nothing shows frames ~= duration/period and a
 * worst frame no higher than the steady state; the old code showed the same
 * frame count stretched over a longer wall clock, which is the degradation.
 *
 * Published, never logged from here - printing from the render task is itself
 * a stutter (see main.c). The core-0 reporter picks them up on the sequence
 * counter and only when a fade has actually happened. */
extern "C" uint32_t vinyl_xfade_frames;    /* frames the last fade spanned */
extern "C" uint32_t vinyl_xfade_us;        /* wall clock the last fade took */
extern "C" uint32_t vinyl_xfade_worst_us;  /* worst mix cost in one frame */
extern "C" uint32_t vinyl_xfade_mix_us;    /* total mix cost over the fade */
extern "C" uint32_t vinyl_xfade_seq;       /* bumped when a fade completes */
uint32_t vinyl_xfade_frames, vinyl_xfade_us, vinyl_xfade_worst_us;
uint32_t vinyl_xfade_mix_us, vinyl_xfade_seq;

/* Accumulators for the fade in progress. */
static uint32_t xfade_acc_frames, xfade_acc_worst, xfade_acc_mix;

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
/* MUST MATCH the helper's VigFlatR / VigRampLen / VigVCentre / VigVRim in
 * Program.cs - the helper bakes the vignette into the art it sends, and this
 * copy is what the scanline path and Vinyl_Record_DumpFrame use. If the two
 * drift, the dump stops describing what is actually on the panel. */
constexpr float VIG_FLAT_R    = 186.0f;   /* dead flat inside this radius */
constexpr float VIG_RAMP_LEN  =  54.0f;   /* 186 -> 240, the panel edge */
/* 0 - the centre is UNTOUCHED. It was 46, i.e. the middle of the disc kept only
 * 82% brightness, so no cover was ever displayed at full intensity and every
 * one of them looked dull. Combined with a ramp that used to start at r=132,
 * more than half the disc's area was being actively darkened. */
constexpr float VIG_V_CENTRE  =   0.0f;   /* darkening at the centre, /255 */
/* 255, not the mockup's 235: at 235 the rim keeps 8% brightness and reads as a
 * grey halo around the disc. True black at the circumference also gives the
 * white progress ring a dark ground to sit on. */
constexpr float VIG_V_RIM     = 255.0f;   /* darkening at the rim,    /255 */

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


/* ── Shadow gamma, applied to the artwork at decode ─────────────────────────
 *
 * THE DITHER DID NOT FIX THIS, AND WAS NEVER GOING TO. Reported after the
 * dither landed: "the dark tracks require much darker black". That is a
 * different complaint from the one the dither addresses, and the distinction
 * is worth stating because the two look similar in a description:
 *
 *   - DITHERING fixes BANDING - visible steps in a gradient. It preserves the
 *     mean by construction (that is what makes it correct), so it cannot and
 *     will not make anything darker.
 *   - This fixes LEVEL - blacks that are not black enough.
 *
 * Nothing in the pipeline was lifting them. Checked, in order: the firmware's
 * vignette only ever darkens (keep <= 1); the helper's vignette likewise, with
 * VigVCentre = 0 so the middle is untouched; UnsharpMask and Prefilter, which
 * WOULD lift darks around edges, are both disabled (amount 0.0, sigma 0.0);
 * and the decoded values themselves log correctly - a dark quadrant came
 * through at r=4 g=10 b=5 in 5/6/5, which is genuinely near-black data.
 *
 * So the data is right and the PANEL's rendering of it is not. An IPS panel
 * with a lifted low end is a gamma-curve property, and the ST7701S carries its
 * own gamma tables in the init sequence (registers 0xB0/0xB1).
 *
 * THIS IS NOT DONE THERE, DELIBERATELY. Those tables are a long fragile
 * register dump that the project's own rules say not to hand-edit, a wrong
 * value can leave the panel unreadable, and the effect of any single byte is
 * not locally obvious. A lookup applied to the artwork instead is exact,
 * costs nothing per frame - it runs once per track change, inside the decode
 * that already exists - and is reverted by setting one constant to 1.0.
 *
 * WHAT IT DOES. An exponent above 1 pulls values down, and pulls them down
 * hardest in the low end where the curve is steepest, which is exactly the
 * region being complained about:
 *
 *     out = 255 * (in/255) ^ SHADOW_GAMMA
 *
 *   in=8   -> 4     (a near-black stays near-black, but deepens)
 *   in=32  -> 20
 *   in=64  -> 45
 *   in=128 -> 107
 *   in=255 -> 255   (white is FIXED - the endpoint is exact at any exponent)
 *
 * White being fixed is the property that makes this safe to tune: it deepens
 * the shadows without dimming the picture, so a cover does not lose its
 * highlights the way lowering the backlight would.
 *
 * TUNING. 1.0 is off. 1.35 is a moderate deepening and the starting value.
 * Raise toward 1.6 for more; past about 1.8 mid-tones start to look muddy and
 * the artwork loses its midrange rather than just its blacks. Change this one
 * number - do not touch the ST7701S tables.
 *
 * ORDER MATTERS: the gamma is applied to the 8-bit value BEFORE the dithered
 * quantisation to 5/6 bits, so the dither still does its job on the curve's
 * output. Doing it after would quantise twice and reintroduce the banding the
 * dither exists to remove. */
constexpr float SHADOW_GAMMA = 1.35f;

/* 8-bit in, 8-bit out. 256 bytes, built once at init.
 *
 * A table rather than a powf per pixel: the decode touches 384*384 = 147 K
 * pixels three times over, and powf is far too expensive to run half a million
 * times per track change on this part. */
uint8_t shadow_lut[256];
bool    shadow_lut_ready = false;

void build_shadow_lut()
{
    if (shadow_lut_ready) return;
    for (int i = 0; i < 256; i++) {
        if (SHADOW_GAMMA == 1.0f) {
            shadow_lut[i] = (uint8_t)i;                 /* exact identity */
        } else {
            const float v = powf((float)i / 255.0f, SHADOW_GAMMA);
            int o = (int)(v * 255.0f + 0.5f);
            if (o < 0) o = 0; else if (o > 255) o = 255;
            shadow_lut[i] = (uint8_t)o;
        }
    }
    shadow_lut_ready = true;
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

/* Integer square root, Newton. Declared here because the iris in xfade_step
 * needs it and the scanline compositor's own isqrt32 is defined much further
 * down the file (it lives with the ISR-context code, where float is forbidden).
 * Same algorithm; kept separate rather than hoisted so the scanline section
 * stays self-contained and can be read without reference to this one. */
inline uint32_t isqrt_xf(uint32_t v)
{
    if (v == 0) return 0;
    uint32_t x = v, y = (x + 1) >> 1;
    while (y < x) { x = y; y = (x + v / x) >> 1; }
    return x;
}

/* ── Coordinate hash, for gradients the Bayer tile cannot break ─────────────
 *
 * THE SCRIM BANDS BECAUSE THE TILE REPEATS, not because the ramp is coarse.
 *
 * `scrim_keep` is built at VIG_ONE = 4096 over 190 rows, so the ramp itself is
 * smooth. The banding appears at the END of the pipeline: after the multiply
 * and the >> 12 back to 5/6 bits, many ADJACENT rows quantise to the same
 * output level - simulation of the signed-off gradient found 66 of the 190
 * rows sitting in a fully flat run, the longest holding one value for 41 rows.
 *
 * An 8x8 Bayer tile cannot help there. Its threshold depends on (y & 7), so
 * across a 41-row flat run it cycles the same eight patterns five times over,
 * and a repeating pattern on a flat field is exactly what the eye integrates
 * into a visible band. The dither is working; it simply has a period far
 * shorter than the artifact.
 *
 * A hash of the coordinates has no period at all. Every pixel gets an
 * uncorrelated threshold, so a flat run turns into even noise rather than a
 * repeating texture. Simulated against the same gradient, the fully-flat row
 * count falls from 66 to 2 with the mean preserved (11.423 -> 11.427), so it
 * removes the banding without shifting the shadow's weight.
 *
 * WHY NOT EVERYWHERE. Bayer is the better dither when the gradient moves fast
 * enough for its tile to break the step, because ordered noise is less visible
 * than random noise at equal amplitude - and it is cheaper. This is for the
 * scrim specifically, where the runs are long enough that the tile's period
 * becomes the artifact. The other three dithered sites (vignette bake, text
 * blend, JPEG decode) do not have runs of that length and keep Bayer.
 *
 * The constants are the usual odd 32-bit mixers; the point is only that they
 * decorrelate x and y, and that the result is cheap - two multiplies, an xor
 * and a shift, no table and no memory traffic. */
inline uint32_t hash_dither(uint32_t x, uint32_t y)
{
    uint32_t h = x * 0x8DA6B343u ^ y * 0xD8163841u;
    h ^= h >> 15;
    h *= 0x2545F491u;
    h ^= h >> 13;
    return h >> 26;                 /* 0..63, same range as the Bayer cell */
}

/* ── Bilinear from a 32-bit paired read ──────────────────────────────────────
 *
 * Taken from SPNFY's docs/ROTATION_RENDERING.md, which measured the same naive
 * bilinear at 51 ms/frame (we measured 68-78) and optimised it to 29. Two of
 * their four techniques apply here and this is both of them:
 *
 *   - 32-bit reads. The four taps of a bilinear are two horizontally-adjacent
 *     PAIRS, so each row is one aligned-ish 32-bit load instead of two 16-bit
 *     loads. Halves the load count in the inner loop.
 *   - No bounds checking. The caller guarantees the sample is in range by
 *     construction (see SRC_MARGIN), so there is no per-tap clamp.
 *
 * Their other two do not transfer. "Nearest-neighbour for the vinyl" was their
 * single biggest win, but it works because their disc is album art inside a
 * separate vinyl-texture ring — they demote the ring. Our disc is artwork edge
 * to edge with no ring texture at all, so there is no region to demote. And
 * 4-bit fractional precision this file already had.
 *
 * The unaligned 32-bit load is deliberate. The ESP32-S3 traps unaligned loads
 * and fixes them up in an exception handler, which would be far slower than two
 * halfword loads — so this reads via memcpy, which the compiler lowers to the
 * l32i/l8ui sequence it knows is safe rather than to a trapping load. On a
 * source row of 16-bit pixels every other pixel is 4-byte aligned, so half the
 * taps are a single instruction either way. */
inline uint32_t load_pair(const uint16_t *p)
{
    uint32_t pair;
    memcpy(&pair, p, sizeof pair);
    return pair;
}

/* Bilinear filter one texel neighbourhood, given the 32-bit pair from each of
 * the two source rows. fu/fv are 0..16 (4-bit precision, as SPNFY settled on).
 *
 * The pairs are little-endian, so the low halfword is the left texel. */
inline uint16_t bilinear_pairs(uint32_t row0, uint32_t row1,
                               uint32_t fu, uint32_t fv)
{
    const uint16_t top = lerp565((uint16_t)row0, (uint16_t)(row0 >> 16), fu);
    const uint16_t bot = lerp565((uint16_t)row1, (uint16_t)(row1 >> 16), fu);
    return lerp565(top, bot, fv);
}

/* ── sin/cos lookup ──────────────────────────────────────────────────────────
 *
 * SPNFY tabulates at 0.1 degree intervals. Ours is a straight port of that idea,
 * with the zoom folded in so the caller gets the 16.16 step directly and the
 * rotation path has no float in it at all.
 *
 * This matters more here than it does for them. Our scanline (no_fb) mode is
 * blocked precisely because Vinyl_Record_BeginFrame calls sinf/cosf from the
 * VSYNC callback, and the Xtensa FPU registers are not saved across interrupt
 * entry — the float is what panics the core (see Vinyl_Record.h). A table lookup
 * is integer, so this removes the last float from the per-frame path and takes
 * that blocker off the critical path for scanline mode.
 *
 * 3600 entries x 2 tables x 4 B = 28.8 KB, in INTERNAL SRAM.
 *
 * Internal is not about speed here - the tables are read twice per frame, not
 * per pixel. It is about scanline mode: Vinyl_Record_BeginFrame reads them from
 * the VSYNC ISR, and an ISR must not touch PSRAM, because the cache can be
 * disabled underneath it (a flash write, or any CONFIG_..._IRAM_SAFE path) and
 * the access would then fault. Anything on the scanline hot path has to be in
 * internal RAM for the same reason. */
constexpr int TRIG_STEPS = 3600;              /* 0.1 degree resolution */
int32_t *trig_sin = nullptr;                  /* both pre-scaled: see below */
int32_t *trig_cos = nullptr;

/* Pre-multiplied by inv_zoom * 65536 so a frame's step is a plain table read.
 * Folding the zoom in here is safe because it is a compile-time constant ratio
 * of two #defines; if the source diameter ever becomes dynamic, this has to
 * move back out into the caller. */
bool build_trig()
{
    if (trig_sin != nullptr) return true;

    trig_sin = (int32_t *)heap_caps_malloc(TRIG_STEPS * sizeof(int32_t),
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    trig_cos = (int32_t *)heap_caps_malloc(TRIG_STEPS * sizeof(int32_t),
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (trig_sin == nullptr || trig_cos == nullptr) {
        if (trig_sin) { heap_caps_free(trig_sin); trig_sin = nullptr; }
        if (trig_cos) { heap_caps_free(trig_cos); trig_cos = nullptr; }
        return false;
    }

    const float inv_zoom = (float)VINYL_RECORD_SRC_D / (float)VINYL_RECORD_D;
    for (int i = 0; i < TRIG_STEPS; i++) {
        const float rad = (float)i * 0.1f * 3.14159265358979f / 180.0f;
        trig_sin[i] = (int32_t)(sinf(rad) * inv_zoom * 65536.0f);
        trig_cos[i] = (int32_t)(cosf(rad) * inv_zoom * 65536.0f);
    }
    return true;
}

/* Table index for an angle in degrees. Handles negatives and any number of
 * whole turns, so callers need not normalise. */
inline int trig_index(float angle_deg)
{
    int idx = (int)(angle_deg * 10.0f + 0.5f);
    idx %= TRIG_STEPS;
    if (idx < 0) idx += TRIG_STEPS;
    return idx;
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

/* Blend with the final quantisation DITHERED. `th` is an 8x8 Bayer threshold,
 * 0..63.
 *
 * This exists because the metadata fade was visibly blocky and the cause is
 * the colour depth, not the easing. blend565 above drops straight to RGB565's
 * 5/6-bit channels, so sweeping a white glyph over the dark scrim across a
 * whole fade produces only about THIRTY distinct red values - and each step
 * lands at once across every pixel of a large text block, which is exactly
 * what reads as banding or "blockiness".
 *
 * The fix is the one this file already uses for the vignette and the scrim:
 * carry the blend at full precision and let the Bayer threshold decide which
 * side of the LSB each pixel falls on. Neighbouring pixels then straddle two
 * adjacent levels and the 8x8 pattern averages to the value in between, so the
 * fade reads as continuous at the same bit depth.
 *
 * The threshold is scaled per channel because they are not the same width:
 * red and blue have 5 bits and green has 6, so green's LSB is half the size
 * and needs half the offset. Getting that wrong tints the dither.
 *
 * No early-out at a >= 256: a fully opaque pixel still wants dithering,
 * because `src` itself is not necessarily representable. */
inline uint16_t blend565_dith(uint16_t dst, uint16_t src, uint32_t a, uint32_t th)
{
    if (a == 0) return dst;
    if (a > 256) a = 256;
    const uint32_t ia = 256 - a;

    uint32_t r = ((((src >> 11) & 0x1F) * a) + (((dst >> 11) & 0x1F) * ia) + th * 4) >> 8;
    uint32_t g = ((((src >>  5) & 0x3F) * a) + (((dst >>  5) & 0x3F) * ia) + th * 2) >> 8;
    uint32_t b = ((( src        & 0x1F) * a) + (( dst        & 0x1F) * ia) + th * 4) >> 8;
    if (r > 31) r = 31;
    if (g > 63) g = 63;
    if (b > 31) b = 31;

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

        /* Opacity and travel are eased SEPARATELY, and deliberately not with
         * the same curve.
         *
         * They were both driven off `e`, which ties the fade exactly to the
         * motion. That reads as one rigid object sliding in. Letting the
         * opacity run slightly ahead of the travel - the block is essentially
         * fully opaque while it is still settling the last few pixels - is
         * what makes the entrance feel like it eases rather than arrives.
         *
         * The opacity curve is the cubic sharpened toward the start; the
         * travel keeps the plain cubic. Both still reach 256/0 exactly at
         * t == 256, so the phase change is not a discontinuity. */
        const int e_opa = 256 - (((inv * inv) >> 8) * inv >> 8);
        meta_opa  = (e_opa > 256) ? 256 : e_opa;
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

        /* Smootherstep rather than ease-in quadratic.
         *
         * The quadratic starts at zero SLOPE, so the first ~80 ms of the fade
         * is imperceptible and then the text drops away quickly - which reads
         * as the overlay hesitating and then being cut, rather than receding.
         * Smootherstep (6t^5 - 15t^4 + 10t^3) is flat at BOTH ends, so the
         * departure begins gently, does most of its work in the middle, and
         * settles into transparency instead of hitting it.
         *
         * Computed in 8.8 fixed point. The intermediate is kept in 32 bits: t
         * is 0..256, so t^3 alone is 2^24 and the polynomial would overflow a
         * 16-bit accumulator well before the last term. */
        const int32_t t1 = t;
        const int32_t t2 = (t1 * t1) >> 8;
        const int32_t t3 = (t2 * t1) >> 8;
        const int32_t t4 = (t3 * t1) >> 8;
        const int32_t t5 = (t4 * t1) >> 8;
        int32_t e = (6 * t5) - (15 * t4) + (10 * t3);
        if (e < 0) e = 0;
        if (e > 256) e = 256;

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

/* Coverage of the first and last pixel of each row, 0..255. See build_spans.
 *
 * Internal SRAM, and deliberately uint8_t: 960 bytes total against a budget
 * where the art source already lost its place to a 7 KB shortfall. A uint16_t
 * pair would double that for precision the RGB565 blend cannot represent. */
uint8_t row_cov0[VINYL_RECORD_D];
uint8_t row_cov1[VINYL_RECORD_D];

/* Rotation only ever changes pixels inside the art's circle. The spindle is a
 * fixed disc at the centre that is redrawn identically every frame, so it is
 * composited once per frame but never needs its own push region. */
constexpr int SPINDLE_R = VINYL_SPINDLE_HOLE_D / 2;

/* ── Spindle edge, antialiased ───────────────────────────────────────────────
 *
 * The spindle used to be filled with a hard span per row: solve for the chord
 * half-width, blacken [c-half, c+half], done. That puts the boundary on whole
 * pixels only, and at a 17 px radius the steps are large relative to the circle
 * - the hole read as a small polygon rather than a circle, worst at the four
 * points where the edge runs nearly parallel to an axis and one row's span
 * jumps two pixels against its neighbour's.
 *
 * Fixed the same way the progress ring's edges are: coverage, not a binary
 * test. Each row gets an inner span that is fully black, plus a per-pixel
 * coverage value for the handful of pixels the boundary actually crosses, and
 * those are BLENDED toward black rather than set to it.
 *
 * Precomputed at init because it is fixed geometry - the spindle never moves or
 * changes size, so computing it per frame would be pure waste (this is the same
 * reasoning that took the ring from 9.6 ms to 2.3). Storage is trivial: two
 * spans and up to four edge pixels per row, over ~34 rows.
 *
 * Coverage comes from 4x supersampling in y as well as x. Sampling only at the
 * row centre makes the top and bottom caps - where the circle is nearly
 * horizontal and a single row covers a wide range of coverages - come out
 * wrong, which is exactly where the stepping was most visible. */
/* 0 = no centre hole (current: the disc is unbroken album art).
 *
 * Set to 1 to bring the spindle back; everything below stays compiled and
 * correct, it is simply not called. Kept rather than deleted because the
 * antialiased edge took a couple of attempts to get right - a hard radius test
 * made a 17 px circle read as a polygon, and the fix (4x4 supersampled coverage
 * blended toward black, precomputed once) is worth not re-deriving. */
#define VINYL_SPINDLE_ENABLED 0

#if VINYL_SPINDLE_ENABLED
struct SpindleRow {
    int16_t  fill_x0, fill_x1;   /* fully-black span, inclusive; x1 < x0 = none */
    int16_t  edge_x[6];          /* partially covered pixels */
    uint8_t  edge_cov[6];        /* 0..255 coverage for each */
    uint8_t  edge_n;
};
SpindleRow *spindle_rows = nullptr;   /* indexed by panel row, only near centre */
int spindle_y0 = 0, spindle_y1 = -1;  /* rows the spindle touches */

bool build_spindle()
{
    if (spindle_rows != nullptr) return true;

    const int c = VINYL_RECORD_D / 2;
    spindle_y0 = c - SPINDLE_R - 1;
    spindle_y1 = c + SPINDLE_R + 1;
    if (spindle_y0 < 0) spindle_y0 = 0;
    if (spindle_y1 > VINYL_RECORD_D - 1) spindle_y1 = VINYL_RECORD_D - 1;

    const int n = spindle_y1 - spindle_y0 + 1;
    spindle_rows = (SpindleRow *)heap_caps_calloc(
        n, sizeof(SpindleRow), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (spindle_rows == nullptr) return false;

    const float r = (float)SPINDLE_R;
    for (int i = 0; i < n; i++) {
        const int y = spindle_y0 + i;
        SpindleRow &sr = spindle_rows[i];
        sr.fill_x0 = 0; sr.fill_x1 = -1; sr.edge_n = 0;

        /* Widest and narrowest this row's chord gets across its own height,
         * which bounds the pixels worth testing. */
        const int xlo = c - SPINDLE_R - 1;
        const int xhi = c + SPINDLE_R + 1;

        int run_start = -1;
        for (int x = xlo; x <= xhi; x++) {
            if (x < 0 || x >= VINYL_RECORD_D) continue;

            /* 4x4 supersample of this pixel against the circle. */
            int inside = 0;
            for (int sy = 0; sy < 4; sy++) {
                const float py = (float)y + (sy + 0.5f) / 4.0f - (float)c;
                for (int sx = 0; sx < 4; sx++) {
                    const float px = (float)x + (sx + 0.5f) / 4.0f - (float)c;
                    if (px * px + py * py <= r * r) inside++;
                }
            }

            if (inside == 16) {
                if (run_start < 0) run_start = x;
                sr.fill_x1 = (int16_t)x;
                if (sr.fill_x0 > sr.fill_x1) sr.fill_x0 = (int16_t)run_start;
            } else if (inside > 0) {
                if (sr.edge_n < 6) {
                    sr.edge_x[sr.edge_n] = (int16_t)x;
                    sr.edge_cov[sr.edge_n] = (uint8_t)(inside * 255 / 16);
                    sr.edge_n++;
                }
            }
        }
        if (run_start >= 0) sr.fill_x0 = (int16_t)run_start;
    }
    return true;
}

/* Composite the spindle into one band row. Shared by both render paths so the
 * hole cannot look different between them. */
inline void draw_spindle_row(uint16_t *dst, int y, int x0, int x1)
{
    if (spindle_rows == nullptr || y < spindle_y0 || y > spindle_y1) return;
    const SpindleRow &sr = spindle_rows[y - spindle_y0];

    if (sr.fill_x1 >= sr.fill_x0) {
        int a = sr.fill_x0, b = sr.fill_x1;
        if (a < x0) a = x0;
        if (b > x1) b = x1;
        for (int x = a; x <= b; x++) dst[x] = 0;
    }
    for (int i = 0; i < sr.edge_n; i++) {
        const int x = sr.edge_x[i];
        if (x < x0 || x > x1) continue;
        /* Blend toward black by the pixel's coverage - this is the whole point:
         * a partially covered pixel becomes a partial darkening, not a black
         * one, so the boundary lands between pixels instead of on them. */
        dst[x] = blend565(dst[x], 0x0000, sr.edge_cov[i] + 1);
    }
}
#endif  /* VINYL_SPINDLE_ENABLED */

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
/* 0 - the ring reaches the glass.
 *
 * It was 2, which held the stroke two rows inside the disc's own edge and read
 * as a visible gap between the ring and the circumference.
 *
 * The original reason for the inset is real and worth keeping in mind: the span
 * table (build_spans) uses floorf/ceilf, so it deliberately INCLUDES pixels that
 * the circle only partly covers, and painting those at full opacity put a hard
 * discoloured fringe around the rim - a pixel 20% covered by the disc got 100%
 * of the ring's white.
 *
 * That is no longer a problem, because the ring is antialiased now: every pixel
 * is blended at its own radial coverage (see the cov calculation in
 * build_ring_geom), so a partly-covered pixel at the very edge receives a
 * correspondingly partial amount of white. The feathering does the job the inset
 * was standing in for. */
constexpr int RING_INSET   = 0;
constexpr int RING_W       = 6;
constexpr int RING_R_OUT   = VINYL_RECORD_D / 2 - RING_INSET;   /* 240 - the rim */
constexpr int RING_R_IN    = RING_R_OUT - RING_W;               /* 234 */
/* The orientation offset in the ring's own angular units.
 *
 * `turn` runs 0..4096 for a full revolution (12 bits, not degrees), so the
 * conversion is deg * 4096 / 360. Rounded to nearest rather than truncated:
 * at this radius one unit of turn is about 0.37 px of arc, so truncation would
 * be invisible, but rounding costs nothing and keeps the ring's zero and the
 * text's baseline derived from the same number without drift.
 *
 * ── IT IS SUBTRACTED, NOT ADDED, AND THAT IS THE WHOLE SUBTLETY ────────────
 *
 * The same constant moves the text and the ring in OPPOSITE directions,
 * because the two rotate different things:
 *
 *   - The text rotates its CONTENT. Glyph coordinates are pushed round by
 *     +135, so the block itself lands 135 further clockwise.
 *
 *   - The ring rotates the MEASUREMENT. Each pixel reports its own angle and
 *     is compared against the sweep, so adding 135 to a pixel's angle makes
 *     every pixel claim to be further round than it is - which drags the
 *     drawn dial 135 the OTHER way.
 *
 * Adding it to both looked symmetric and was wrong by 270 degrees: the dial
 * ended up at east while the metadata was correct, which is the signature of
 * this exact mistake - one element right, the other off by twice the angle.
 *
 * A rotation applied to a coordinate and the same rotation applied to a
 * measurement of that coordinate are inverses. Whenever a new element is
 * oriented, ask which of the two it is doing before choosing the sign.
 *
 * The metadata sits at the oriented BOTTOM and the ring's zero at the oriented
 * TOP. With the sign right, the half turn between them holds at any angle,
 * because `turn` is measured from 12 o'clock while the scrim ramp is measured
 * from the bottom edge - the two references are already half a turn apart and
 * both move together. */
constexpr int32_t RING_ORIENT_TURN =
    (int32_t)((VINYL_ORIENT_DEG * 4096 + 180) / 360);

/* ── Precomputed ring geometry ───────────────────────────────────────────────
 *
 * The ring was the single most expensive thing in the frame: measured at 9.6 ms
 * of a ~40 ms budget, against 71 us with it skipped entirely. That is ~24% of
 * the frame spent redrawing an annulus that is geometrically IDENTICAL every
 * time - only which pixels count as "elapsed" changes, and that is one compare.
 *
 * Everything the per-pixel loop used to derive is a pure function of (x, y):
 *   - whether the pixel is in the annulus at all (two radius tests)
 *   - its antialiasing coverage (a sqrt in the feather zones)
 *   - its angle around the dial (an octant approximation)
 *   - the dark hairline's own feathered coverage
 * None of it depends on the track position. So it is computed once at init and
 * stored as a flat list of spans, and the frame loop becomes: walk the pixels
 * for these rows, compare each one's stored angle against the sweep, blend.
 *
 * Storage: ~9k ring pixels x 4 B = ~37 KB, in internal SRAM.
 *
 * PACKED TO 4 BYTES DELIBERATELY, and the packing is what makes it affordable:
 * at the obvious 6-byte layout this cost ~55 KB, and every one of those bytes
 * competes with the art source for the same internal RAM. Trimming the struct
 * freed ~18 KB, which is most of what the source needed to stay internal - so
 * the packing is not micro-optimisation, it is what lets BOTH live in fast
 * memory at once.
 *
 * Fields are sized from their actual ranges rather than convenience:
 *   x     0..479          - 9 bits needed, uint16_t
 *   turn  0..4095         - 12 bits, so it shares a word with the 1-bit flag
 *   cov   0..255          - 8 bits
 *   shadow                - 1 bit: ring pixel, or the dark hairline under it
 *
 * `shadow` distinguishes the two things this list holds: ring pixels proper
 * (blended white at the elapsed/remaining opacity) and the dark hairline just
 * inside them. Keeping both in one ordered list means one pass, not two. */
struct RingPix {
    uint16_t x;      /* panel column, 0..479 */
    uint16_t packed; /* turn (low 12 bits) | cov>>4 (bits 12-14) is NOT enough -
                      * see the accessors: cov keeps 8 bits by living in `x`'s
                      * spare high bits instead. */
};
/* Exactly 4 bytes per pixel, and every entry naturally 4-aligned - which is
 * what the inner loop wants on the S3, where an unaligned load traps.
 *
 * The bit budget, spelled out because it is tight:
 *   x       9 bits (0..479)   -> low 9 bits of `x`
 *   cov     7 bits (0..127)   -> high 7 bits of `x`, coverage halved
 *   turn   12 bits (0..4095)  -> low 12 bits of `packed`
 *   shadow  1 bit             -> bit 15 of `packed`
 *
 * Coverage is stored at 7-bit precision (0..127) rather than 8. It is only ever
 * used as `(opa * cov) >> 8`, an alpha for a blend that lands in RGB565 - 5 and
 * 6 bit channels - so the discarded LSB cannot change the result. */
static_assert(sizeof(RingPix) == 4, "RingPix must be 4 bytes - see the comment");

constexpr uint16_t RING_SHADOW_BIT = 0x8000;

inline int      rp_x(const RingPix &p)      { return p.x & 0x01FF; }
inline uint32_t rp_cov(const RingPix &p)    { return (uint32_t)(p.x >> 9) << 1; }
inline int32_t  rp_turn(const RingPix &p)   { return p.packed & 0x0FFF; }

/* Fractional bits carried by ring_sweep_now() below the 1/4096 turn.
 *
 * 4 bits = sixteenths. That is finer than the eye resolves on a 240 px radius
 * arc (one whole step is already ~0.37 px of arc there) and it is what turns
 * the leading edge from a hard on/off test into a coverage ramp. */
constexpr int RING_SUB_BITS = 4;
constexpr int RING_SUB_ONE  = 1 << RING_SUB_BITS;
inline bool     rp_shadow(const RingPix &p) { return (p.packed & RING_SHADOW_BIT) != 0; }

inline RingPix rp_make(int x, uint32_t cov, int32_t turn, bool shadow)
{
    RingPix p;
    if (cov > 255) cov = 255;
    p.x = (uint16_t)((x & 0x01FF) | ((cov >> 1) << 9));
    p.packed = (uint16_t)((turn & 0x0FFF) | (shadow ? RING_SHADOW_BIT : 0));
    return p;
}

RingPix *ring_pix = nullptr;          /* all ring pixels, ordered by row */
int32_t *ring_row_start = nullptr;    /* index of the first pixel of each row */
int32_t *ring_row_count = nullptr;
bool     ring_geom_ready = false;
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

    /* 16x SUB-STEP PRECISION, not whole 1/4096 turns.
     *
     * The ring is drawn by comparing each pixel's own turn value against this
     * sweep, and at whole-step resolution that comparison is binary: a pixel is
     * lit or it is not. On a 3 minute track one 1/4096 step is ~45 ms, which at
     * the ~44 ms frame period means the sweep advances almost exactly ONE step
     * per frame - and being near a 1:1 beat, it drifts in and out of phase, so
     * some frames move the edge and some do not. That is the ring appearing to
     * stop for a moment and then resume.
     *
     * Returning sixteenths lets draw_ring_band feather the leading edge across
     * the fraction, so the arc grows continuously instead of snapping a pixel
     * at a time. The value is still 0..4096 in whole turns; callers that want
     * whole units shift down by RING_SUB_BITS. */
    return (int32_t)((pos * (4096 << RING_SUB_BITS)) / dur);
}

/* Build the ring pixel list. Runs once, at init.
 *
 * Deliberately a transcription of the per-frame loop that used to live in
 * draw_ring_band, evaluated over every row rather than per band - same radius
 * tests, same feathering, same octant angle. Keeping it line-for-line means the
 * ring looks identical; the only change is WHEN the work happens. */
bool build_ring_geom()
{
    if (ring_geom_ready) return true;

    const int c = VINYL_RECORD_D / 2;
    const int32_t r2_out_f2 = (RING_R_OUT + 1) * (RING_R_OUT + 1);
    const int32_t r2_sh_f2  = (RING_R_IN - 2) * (RING_R_IN - 2);
    const int32_t r2_core_out = (RING_R_OUT - 1) * (RING_R_OUT - 1);
    const int32_t r2_core_in  = (RING_R_IN + 1) * (RING_R_IN + 1);

    /* Row index arrays: 2 x 480 x 4 B = 3.8 KB, small enough to always keep
     * internal. They are indexed once per row per frame, so a PSRAM stall here
     * would be paid 480 times a frame for the sake of a few KB. */
    ring_row_start = (int32_t *)heap_caps_malloc(
        VINYL_RECORD_D * sizeof(int32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ring_row_count = (int32_t *)heap_caps_malloc(
        VINYL_RECORD_D * sizeof(int32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ring_row_start == nullptr || ring_row_count == nullptr) return false;

    /* Two passes: count, allocate exactly, then fill. The count is not obvious
     * enough to hardcode, and over-allocating a guess in PSRAM to avoid one
     * cheap pass would be the wrong trade. */
    for (int pass = 0; pass < 2; pass++) {
        int n = 0;
        for (int y = 0; y < VINYL_RECORD_D; y++) {
            if (pass == 1) ring_row_start[y] = n;
            const int rowN0 = n;

            const int dy = y - c;
            const int32_t dy2 = dy * dy;
            if (dy2 > r2_out_f2 || row_x1[y] < row_x0[y]) {
                if (pass == 1) ring_row_count[y] = 0;
                continue;
            }

            const int half_out = (int)sqrtf((float)(r2_out_f2 - dy2)) + 1;
            const int half_sh  = (dy2 < r2_sh_f2)
                               ? (int)sqrtf((float)(r2_sh_f2 - dy2)) - 1 : -1;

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
                if (xa < row_x0[y]) xa = row_x0[y];
                if (xb > row_x1[y]) xb = row_x1[y];

                for (int x = xa; x <= xb; x++) {
                    const int dx = x - c;
                    const int32_t r2 = dx * dx + dy2;
                    if (r2 > r2_out_f2 || r2 < r2_sh_f2) continue;

                    int cov;
                    if (r2 <= r2_core_out && r2 >= r2_core_in) {
                        cov = 256;
                    } else {
                        const float r = sqrtf((float)r2);
                        cov = 256;
                        if (r > RING_R_OUT - 1.0f)      cov = (int)((RING_R_OUT - r) * 256.0f);
                        else if (r < RING_R_IN + 1.0f)  cov = (int)((r - RING_R_IN) * 256.0f);
                        if (cov > 256) cov = 256;
                    }

                    if (cov <= 0) {
                        /* The dark hairline under the stroke. */
                        int scov = (int)((sqrtf((float)r2) - (RING_R_IN - 1.0f)) * 256.0f);
                        if (scov > 256) scov = 256;
                        if (scov <= 0) continue;
                        if (pass == 1)
                            ring_pix[n] = rp_make(x, (uint32_t)scov, 0, true);
                        n++;
                        continue;
                    }

                    /* The pixel's own angle, same octant approximation as
                     * before (accurate to ~0.3 degrees, well under a pixel of
                     * arc at this radius). */
                    const int32_t pxq = dx, pyq = -dy;
                    int32_t turn;
                    {
                        const int32_t ax = pxq < 0 ? -pxq : pxq;
                        const int32_t ay = pyq < 0 ? -pyq : pyq;
                        int32_t t;
                        if (ax + ay == 0)      t = 0;
                        else if (ax <= ay)     t = (ax * 512) / (ay + 1);
                        else                   t = 1024 - (ay * 512) / (ax + 1);

                        if (pxq >= 0 && pyq >= 0)  turn = t;
                        else if (pxq >= 0)         turn = 2048 - t;
                        else if (pyq < 0)          turn = 2048 + t;
                        else                       turn = 4096 - t;
                    }

                    /* ROTATE THE DIAL WITH THE PANEL. See VINYL_ORIENT_DEG.
                     *
                     * The ring's zero was hardcoded to 12 o'clock in PANEL
                     * coordinates, which is only where the eye sees it when the
                     * unit hangs at 0 degrees. It is also the one part of the
                     * UI whose orientation is directly observable without
                     * reference to anything else - the metadata can be read
                     * upside down and still be found, but the ring's start is
                     * a bare position - which is what made it the reference
                     * that established the panel's actual rotation.
                     *
                     * The progress ring must start diametrically opposite the
                     * metadata: the text sits at the oriented bottom, so the
                     * dial starts at the oriented TOP and sweeps clockwise from
                     * there. Adding the same offset the text and scrim use
                     * keeps that relationship exact at any angle, because both
                     * are expressed against the same "down".
                     *
                     * Applied at INIT, so it costs nothing per frame - the
                     * stored angle is already in oriented coordinates and the
                     * per-pixel compare against `sweep` is unchanged.
                     *
                     * Wrapped into 0..4095 because the compare against the
                     * sweep assumes that range. */
                    turn -= RING_ORIENT_TURN;
                    if (turn >= 4096) turn -= 4096;
                    if (turn < 0)     turn += 4096;

                    if (pass == 1)
                        ring_pix[n] = rp_make(x, (uint32_t)cov, turn, false);
                    n++;
                }
            }
            if (pass == 1) ring_row_count[y] = n - rowN0;
        }

        if (pass == 0) {
            /* Internal SRAM if it will fit, PSRAM otherwise.
             *
             * This list is read every frame, so where it lives is worth caring
             * about: in PSRAM the lookup stage measured 3.1 ms, against 9.6 for
             * computing the ring from scratch. Internal removes the remaining
             * bus traffic.
             *
             * It is only affordable at all because the 320 px art source moved
             * OUT of internal SRAM and into PSRAM - that freed ~100 KB, and
             * this is a much better use of a few tens of KB than the source
             * was, because the access pattern here is a linear walk rather than
             * the source's scattered rotation reads.
             *
             * Still leaves INTERNAL_RESERVE alone: WiFi's runtime allocations
             * come out of the same pool and starving them is the failure this
             * project keeps rediscovering. */
            /* PSRAM by preference now, not internal SRAM.
             *
             * This list is walked LINEARLY in row order, which is the one access
             * pattern PSRAM handles well - the cache prefetches straight through
             * it. It measured 2.2 ms/frame in internal and ~3.1 ms in PSRAM, so
             * the move costs ~0.9 ms.
             *
             * That is a good trade at a 480 px source, because the 43 KB it frees
             * lets the render band grow from 8 rows to 40. Rotate is the frame's
             * dominant cost (22-47 ms, all of it PSRAM reads for the art source),
             * and a taller band improves its locality by far more than 0.9 ms.
             *
             * If the source ever goes back to a size that fits internally, this
             * should go back to preferring internal too - at that point the band
             * no longer needs the space. */
            const size_t want = (size_t)n * sizeof(RingPix);
            bool internal = false;
            ring_pix = (RingPix *)heap_caps_malloc(want, MALLOC_CAP_SPIRAM);
            if (ring_pix == nullptr) {
                /* No PSRAM: fall back to internal, respecting the WiFi reserve. */
                const size_t have =
                    heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (have > want + INTERNAL_RESERVE) {
                    ring_pix = (RingPix *)heap_caps_malloc(
                        want, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                    internal = (ring_pix != nullptr);
                }
            }
            if (ring_pix == nullptr) return false;
            ESP_LOGI(REC_TAG, "ring geometry: %d px, %u B in %s",
                     n, (unsigned)want,
                     internal ? "internal SRAM" : "PSRAM");
        }
    }

    ring_geom_ready = true;
    return true;
}

void draw_ring_band(uint16_t *band, int by, int first, int last, int32_t sweep)
{
    if (sweep < 0) return;

    /* Fast path: walk the precomputed pixels for these rows.
     *
     * Everything geometric was resolved at init (see build_ring_geom). What is
     * left per pixel is one compare against the sweep, one multiply and the
     * blend - which took this stage from 9.6 ms to well under 1.
     *
     * Falls through to the original analytic path if the tables could not be
     * allocated, so a PSRAM shortage costs frame rate rather than the ring. */
    if (ring_geom_ready) {
        for (int y = first; y <= last; y++) {
            const int32_t n = ring_row_count[y];
            if (n == 0) continue;

            const RingPix *rp = ring_pix + ring_row_start[y];
            uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;

            for (int32_t i = 0; i < n; i++) {
                const int x = rp_x(rp[i]);
                const uint32_t cov = rp_cov(rp[i]);

                if (rp_shadow(rp[i])) {
                    dst[x] = blend565(dst[x], 0x0000,
                                      (RING_OPA_SHADOW * cov) >> 8);
                    continue;
                }

                /* Feather the LEADING EDGE across the sweep's fractional
                 * part, instead of switching hard from elapsed to unplayed.
                 *
                 * `sweep` now carries RING_SUB_BITS of sub-step precision, so
                 * the pixel exactly at the head of the arc can be drawn part
                 * way between the two opacities. Without this the edge moves
                 * one whole 1/4096 step at a time - about 45 ms per step on a
                 * 3 minute track, which at a ~44 ms frame is a near 1:1 beat
                 * and reads as the ring stalling and catching up.
                 *
                 * Only the single step at the head is blended; everything
                 * behind it is fully elapsed and everything ahead fully
                 * unplayed, so this costs one compare and one lerp on a
                 * handful of pixels per frame. */
                const int32_t turn_sub = rp_turn(rp[i]) << RING_SUB_BITS;
                const int32_t behind = sweep - turn_sub;

                uint32_t opa;
                if (behind >= RING_SUB_ONE)      opa = RING_OPA_ACT;
                else if (behind < 0)             opa = RING_OPA_BG;
                else {
                    /* Partially swept: lerp between the two opacities by how
                     * far into this step the head has travelled. */
                    opa = (uint32_t)(((int32_t)RING_OPA_BG * (RING_SUB_ONE - behind)
                                    + (int32_t)RING_OPA_ACT * behind) >> RING_SUB_BITS);
                }
                dst[x] = blend565(dst[x], 0xFFFF, (opa * cov) >> 8);
            }
        }
        return;
    }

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
                /* Same oriented offset the precomputed path applies at init.
                 * Kept here too so the fallback draws the identical dial rather
                 * than silently reverting to 12 o'clock. */
                turn -= RING_ORIENT_TURN;
                if (turn >= 4096) turn -= 4096;
                if (turn < 0)     turn += 4096;

                /* Fallback path: whole-step compare is fine here.
                 *
                 * This only runs when the precomputed geometry could not be
                 * allocated, which costs frame rate anyway - the feathering
                 * above is not worth duplicating for a path that should never
                 * be taken. Shift the sweep back to whole turns to compare. */
                const bool elapsed = turn <= (sweep >> RING_SUB_BITS);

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
            row_cov0[y] = 0;
            row_cov1[y] = 0;
            continue;
        }
        const float half = sqrtf(t);
        int x0 = (int)floorf(r - half);
        int x1 = (int)ceilf(r + half) - 1;
        if (x0 < 0) x0 = 0;
        if (x1 > VINYL_RECORD_D - 1) x1 = VINYL_RECORD_D - 1;
        row_x0[y] = (int16_t)x0;
        row_x1[y] = (int16_t)x1;

        /* ── Edge coverage for the two boundary pixels of this row ──────────
         *
         * This is the disc-rim antialiasing, and it addresses a real defect:
         * the span above is an integer cutoff, so the outermost pixel of every
         * row was drawn at FULL opacity regardless of how little of it the
         * circle actually covers. On a 480 px circle that leaves a visibly
         * ragged staircase around the circumference, and it is worst near 3
         * and 9 o'clock where consecutive rows have the same x1 and the edge
         * runs almost vertically.
         *
         * It reads as a rotation artifact even though it is completely static,
         * which is why it survived so long: the eye attributes the jaggedness
         * to the spinning artwork underneath rather than to the mask over it.
         *
         * Coverage is the fractional part of the exact circle intersection -
         * how much of that boundary pixel lies inside the disc. Computed once
         * here rather than per frame, because the disc does not change shape;
         * this is the same trick the ring and the spindle already use.
         *
         * 16x vertical supersampling, matching draw_spindle_row's approach: a
         * single sample at the row centre is exact only where the edge is
         * vertical, and near the top and bottom of the disc - where the edge
         * is nearly horizontal - it is badly wrong. Sampling the pixel's full
         * height and averaging gets both regimes right for the cost of a loop
         * that runs once at init. */
        const float ytop = (float)y;
        int cov0 = 0, cov1 = 0;
        for (int s = 0; s < 16; s++) {
            const float sy = ytop + (s + 0.5f) / 16.0f;
            const float sdy = sy - r;
            const float st = r * r - sdy * sdy;
            if (st <= 0.0f) continue;
            const float sh = sqrtf(st);
            const float left  = r - sh;      /* exact left edge on this line  */
            const float right = r + sh;      /* exact right edge              */

            /* Fraction of the boundary PIXEL covered on this sub-line. The
             * pixel spans [x0, x0+1); the disc starts at `left`, so coverage
             * is how much of that pixel is to the right of `left`. */
            float c0 = (float)(x0 + 1) - left;
            if (c0 > 1.0f) c0 = 1.0f;
            if (c0 < 0.0f) c0 = 0.0f;
            float c1 = right - (float)x1;
            if (c1 > 1.0f) c1 = 1.0f;
            if (c1 < 0.0f) c1 = 0.0f;
            cov0 += (int)(c0 * 255.0f + 0.5f);
            cov1 += (int)(c1 * 255.0f + 0.5f);
        }
        row_cov0[y] = (uint8_t)(cov0 / 16);
        row_cov1[y] = (uint8_t)(cov1 / 16);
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
/* Unused by design: this is the disabled half of the A/B at the pushRotateZoom
 * call site, kept with its measurements because bilinear has now been tested
 * four times and the numbers are the reason not to try a fifth. The attribute
 * silences -Wunused-function without deleting the evidence. */
__attribute__((unused))
void rotate_band_bilinear(uint16_t *dst, const uint16_t *src,
                          int by, int first, int last, float angle_deg)
{
    /* Step from the trig table, not sinf/cosf. See build_trig. */
    const int ti = trig_index(angle_deg);
    const int32_t xs = trig_cos[ti];
    const int32_t ys = trig_sin[ti];

    const int c = VINYL_RECORD_D / 2;
    /* Centre of the PADDED source, so u/v index the padded buffer directly. */
    const int32_t half_src = (VINYL_RECORD_SRC_D << 16) / 2 + (SRC_MARGIN << 16);

    /* The disc's own radius, in destination pixels, squared.
     *
     * This replaces the per-pixel bounds test the previous version needed. The
     * span table already limits x to the inscribed circle, and the source is
     * padded, so a sample can only leave the artwork by falling in the corner
     * region between the circle and the source square — which the span table
     * has already excluded. See SRC_MARGIN for why this is airtight. */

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

        /* No bounds check in this loop, and no early-out branch either.
         *
         * Both were in the previous version and both are gone, which is most of
         * the win. The bounds test cost two compares per pixel over ~180k
         * pixels; SRC_MARGIN makes it unnecessary by construction. The
         * "interpolate only where it shows" branch was measured (by us, on
         * hardware) to change nothing at all, which in hindsight is what a
         * mispredicting branch on essentially random sub-pixel positions would
         * do — it paid the branch cost on every pixel to skip work on half of
         * them. SPNFY's numbers say the straight-line bilinear is the faster
         * shape, so it is unconditional now. */
        for (int x = x0; x <= x1; x++, u += xs, v -= ys) {
            const uint32_t su = (uint32_t)u >> 16;
            const uint32_t sv = (uint32_t)v >> 16;
            /* 4-bit fractional precision — 16 levels, which SPNFY measured as
             * visually sufficient for RGB565 and which this file already used. */
            const uint32_t fu = ((uint32_t)u >> 12) & 0x0F;
            const uint32_t fv = ((uint32_t)v >> 12) & 0x0F;

            const uint16_t *p = src + sv * SRC_STRIDE + su;

            /* Plain 16-bit loads, NOT the 32-bit paired read.
             *
             * The paired read is SPNFY's optimisation and it measured as a
             * catastrophe here: 130 ms/frame against LGFX's 12.5. The reason is
             * the bus, not the arithmetic. Their buffers are in PSRAM where a
             * fetch is a cache-line fill and grabbing two pixels per line fill
             * genuinely halves the traffic. Ours is in INTERNAL SRAM, where a
             * 16-bit load is already single-cycle — so there is no traffic to
             * halve, and an unaligned 32-bit read costs strictly more than the
             * two aligned halfword loads it replaces. Half of these addresses
             * are odd by construction (the source stride is even and su varies
             * per pixel), so half of them took the slow path.
             *
             * Their optimisation is correct for their memory layout. It is
             * wrong for ours, and this project's own history says why: every
             * performance result here has turned on WHICH BUFFER SITS WHERE. */
            const uint16_t p00 = p[0], p01 = p[1];
            const uint16_t p10 = p[SRC_STRIDE], p11 = p[SRC_STRIDE + 1];

            const uint16_t top = lerp565(p00, p01, fu);
            const uint16_t bot = lerp565(p10, p11, fu);
            out[x] = lerp565(top, bot, fv);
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
    /* Padded — the sampler's bounds check is removed on the strength of this
     * margin existing, so it must be part of the size the budget is checked
     * against. See SRC_MARGIN. */
    const size_t src_bytes  = (size_t)SRC_STRIDE * SRC_STRIDE * 2;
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
    /* Defined at namespace scope now (see the top of the file) so the ring
     * geometry allocation can respect the same budget. */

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
    if (!src_sprite->createSprite(SRC_STRIDE, SRC_STRIDE)) {
        if (src_internal) {                 /* internal attempt failed â€” retry PSRAM */
            src_internal = false;
            src_sprite->setPsram(true);
        }
        if (!src_sprite->createSprite(SRC_STRIDE, SRC_STRIDE)) {
            ESP_LOGE(REC_TAG, "source sprite alloc failed (%d px square)",
                     VINYL_RECORD_SRC_D);
            delete src_sprite;
            src_sprite = nullptr;
            return false;
        }
    }
    /* Warning level, not info: the build filters info out, and where this
     * buffer lands is the single most consequential thing in the renderer -
     * internal vs PSRAM is ~5 ms/frame. A silent fallback here has cost this
     * project days more than once. */
    ESP_LOGW(REC_TAG, "source sprite: %u B in %s (internal: %u B free, %u B largest)",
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

    /* Pivot at the sprite centre so rotation is about the spindle. The sprite
     * is padded, so its centre is the artwork's centre plus the margin. */
    src_sprite->setPivot(SRC_STRIDE / 2.0f, SRC_STRIDE / 2.0f);
    src_sprite->fillScreen(TFT_BLACK);

    build_spans();
    build_scrim();
    build_vignette();
    build_shadow_lut();   /* before any art can be decoded; see SHADOW_GAMMA */
    if (vig_keep == nullptr) {
        ESP_LOGE(REC_TAG, "vignette LUT alloc failed (%d B)", VIG_LEN);
        band_sprite->deleteSprite();  delete band_sprite;  band_sprite = nullptr;
        src_sprite->deleteSprite();   delete src_sprite;   src_sprite  = nullptr;
        return false;
    }

#if VINYL_SPINDLE_ENABLED
    /* Spindle edge coverage. Fixed geometry, so it is built once here rather
     * than solved per row per frame. Not fatal if it fails - draw_spindle_row
     * simply does nothing and the hole is absent, which is cosmetic. */
    if (!build_spindle()) {
        ESP_LOGW(REC_TAG, "spindle table alloc failed - no centre hole");
    }
#endif

    /* Ring geometry. Depends on build_spans() above for the disc bounds.
     *
     * Not fatal: draw_ring_band keeps its original analytic path and falls back
     * to it if this could not allocate. That costs ~9.6 ms/frame, which is a
     * bad frame rate rather than a broken display. */
    if (!build_ring_geom()) {
        ESP_LOGW(REC_TAG, "ring geometry alloc failed - using the slow path");
    }

    /* The rotation step comes from here — without it the sampler has no angle
     * to work from, so this is fatal rather than a degraded mode. */
    if (!build_trig()) {
        ESP_LOGE(REC_TAG, "trig LUT alloc failed (%u B)",
                 (unsigned)(TRIG_STEPS * sizeof(int32_t) * 2));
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
            /* No staging: fall back to a cut. Visibly worse, still correct.
             * Offset by the margin — the sprite is padded, the wire format is
             * not. See SRC_MARGIN. */
            src_sprite->pushImage(SRC_MARGIN, SRC_MARGIN,
                                  VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D,
                                  rgb565);
            set_has_art();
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
        /* Row by row into the padded interior. A flat memcpy would be wrong
         * now that the sprite is wider than the artwork — it would walk the
         * image diagonally across the padding. See SRC_MARGIN. */
        uint16_t *dst = (uint16_t *)src_sprite->getBuffer();
        for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
            memcpy(dst + (size_t)(y + SRC_MARGIN) * SRC_STRIDE + SRC_MARGIN,
                   pending_art + (size_t)y * VINYL_RECORD_SRC_D,
                   (size_t)VINYL_RECORD_SRC_D * 2);
        }
        set_has_art();
        return;
    }
    /* Snapshot what is on screen now, so the fade can mix from the ORIGINAL old
     * pixels rather than from its own partly-faded output. Allocated once and
     * reused; if it cannot be had, xfade_step falls back to a hard cut, which is
     * better than a fade whose duration depends on the frame rate. */
    if (xfade_from == nullptr) {
        xfade_from = (uint16_t *)heap_caps_malloc(
            (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2, MALLOC_CAP_SPIRAM);
    }
    if (xfade_from != nullptr) {
        const uint16_t *live = (const uint16_t *)src_sprite->getBuffer();
        for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
            memcpy(xfade_from + (size_t)y * VINYL_RECORD_SRC_D,
                   live + (size_t)(y + SRC_MARGIN) * SRC_STRIDE + SRC_MARGIN,
                   (size_t)VINYL_RECORD_SRC_D * 2);
        }
    }

    xfade_row = 0;
    xfade_done_r = 0;
    xfade_acc_frames = xfade_acc_mix = xfade_acc_worst = 0;
    xfade_start_us = esp_timer_get_time();
    xfade_active = true;
}

extern "C" bool Vinyl_Record_SetArtJpeg(const uint8_t *jpeg, size_t len)
{
    if (!ready || jpeg == nullptr || len < 4) return false;

    /* Decode into pending_art via a temporary sprite.
     *
     * LGFX's drawJpg writes into whatever surface it is called on, so a sprite
     * the size of the art source is the natural target - it gives the decoder a
     * plain RGB565 canvas and lands the pixels in exactly the layout the
     * crossfade expects.
     *
     * The sprite is created and destroyed per track change rather than kept
     * around. It is 200 KB, only needed for the tens of milliseconds the decode
     * takes, and PSRAM is not under pressure; holding it permanently would be
     * 200 KB standing idle between songs. */
    if (pending_art == nullptr) {
        pending_art = (uint16_t *)heap_caps_malloc(
            (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2,
            MALLOC_CAP_SPIRAM);
        if (pending_art == nullptr) return false;
    }

    const int64_t t0 = esp_timer_get_time();

    /* Decode at 24 bpp, then pack to 565 by hand.
     *
     * Decoding straight into a 16-bit sprite produced visibly WRONG COLOUR. The
     * centre pixel of a known cover measured, encoder against decoder:
     *
     *     helper encoded   r=20  g=44  b=23
     *     sprite decoded   r=18  g=53  b=13
     *
     * Red survives (the small difference is 8->5 bit rounding) but green comes
     * out inflated and blue nearly halved - the signature of the 565 fields
     * being packed against a different bit layout than this project's, not of a
     * red/blue swap. LGFX builds its own converter for the decode
     * (pixelcopy_t(nullptr, getColorDepth(), bgr888_t::depth, ...)) and it does
     * not agree with the byte order the rest of this pipeline uses; setSwapBytes
     * does not affect it, because that flag only applies to pixels pushed IN by
     * the caller.
     *
     * Decoding to 24 bpp sidesteps the disagreement entirely: RGB888 has no
     * packing ambiguity, and the 565 conversion then happens in the same three
     * shifts used everywhere else in this file. Costs 3 bytes per pixel for the
     * temporary (288 KB at 320 px, PSRAM, freed immediately) and one extra pass
     * over the image, which is a few milliseconds against a 113 ms decode. */
    lgfx::LGFX_Sprite tmp;
    tmp.setColorDepth(24);
    tmp.setPsram(true);
    if (!tmp.createSprite(VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D)) {
        ESP_LOGW(REC_TAG, "jpeg: no PSRAM for %d px decode sprite",
                 VINYL_RECORD_SRC_D);
        return false;
    }
    tmp.fillScreen(TFT_BLACK);

    /* Scale to fit, so a cover that is not exactly the source size still lands
     * correctly rather than being cropped. */
    const bool ok = tmp.drawJpg(jpeg, len, 0, 0,
                                VINYL_RECORD_SRC_D, VINYL_RECORD_SRC_D);
    if (!ok) {
        ESP_LOGW(REC_TAG, "jpeg decode failed (%u B) - keeping previous art",
                 (unsigned)len);
        tmp.deleteSprite();
        return false;
    }

    /* Pack 888 -> 565, the same three shifts the rest of this file uses.
     *
     * BYTE ORDER IS R,G,B - not the B,G,R that the bgr888_t type name suggests.
     *
     * This cost a round trip to get right. LGFX's decoder describes its output
     * as bgr888_t, so byte 0 was read as blue; on the panel that showed as red
     * and blue interchanged. The centre-pixel diagnostic could not catch it
     * because the test cover happened to have r=20 and b=23 there - close enough
     * that a swap looked like ordinary JPEG rounding. Only looking at the actual
     * disc revealed it.
     *
     * Worth remembering as a method note: a single-pixel probe cannot detect a
     * channel swap unless that pixel is strongly coloured. Pick a saturated
     * pixel, or compare two channels that differ a lot, before trusting one. */
    {
        const uint8_t *s = (const uint8_t *)tmp.getBuffer();
        for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
            const uint8_t *srow = s + (size_t)y * VINYL_RECORD_SRC_D * 3;
            uint16_t *drow = pending_art + (size_t)y * VINYL_RECORD_SRC_D;
            /* DITHERED, and the darks are why.
             *
             * A plain truncation collapses 8-bit 0..7 to 0, 8..15 to 1, and so
             * on, so a smooth dark gradient - a shadow, a fade to black, a flat
             * black background - steps every 8 levels with nothing to mask it.
             * Bright regions hide the same error behind their own detail, which
             * is why only the blacks looked wrong.
             *
             * This is the FOURTH place in this project needing the same fix
             * (vignette bake, scrim ramp, text blend, now the decode). The rule
             * from §15.5 stands: any large smooth gradient on this panel needs
             * its final quantisation dithered. This one was missed because it
             * is in the DECODE rather than the compositor.
             *
             * The SAME threshold serves all three channels, and that is not an
             * oversight. The division is by 255 for every channel, so one
             * output LSB is worth 255 numerator units regardless of whether the
             * channel keeps 5 bits or 6. `th * 255 / 64` spans 0..251 - just
             * under one LSB - in all three, so the dither carries exactly the
             * fraction each channel drops and none of them is tinted. Each
             * channel is clamped because the addition can carry past full
             * scale. */
            const uint8_t *brow = bayer8[y & 7];
            for (int x = 0; x < VINYL_RECORD_SRC_D; x++) {
                const uint32_t th = brow[x & 7];          /* 0..63 */

                /* SCALE, don't mask. `v & 0xF8` is a truncating quantiser: it
                 * throws away the low bits rather than rounding, so 8-bit 0..7
                 * all become 0, 8..15 all become 1, and a dark ramp holds one
                 * value for eight input levels before stepping.
                 *
                 * (v * MAX + dither) / 255 maps the full 0..255 range onto the
                 * output range with the dither carrying the fraction, so each
                 * 8x8 tile averages to the true value instead of the floor.
                 * Measured against the ideal v*31/255, worst error 0.01 at
                 * every level, and 0 and 255 stay exact. The mean over the
                 * whole range is unchanged (15.4922 vs 15.5000), so nothing
                 * shifts in brightness.
                 *
                 * `th * MAX_SCALE / 64` spreads the threshold across exactly
                 * one output LSB; per channel because red/blue keep 5 bits and
                 * green keeps 6. */
                /* Shadow gamma FIRST, on the 8-bit value, then the dithered
                 * quantisation below. See SHADOW_GAMMA: the dither has to act
                 * on the curve's output or the darks would be quantised twice
                 * and the banding it removes would come straight back. */
                const uint32_t r8 = shadow_lut[srow[x * 3 + 0]];
                const uint32_t g8 = shadow_lut[srow[x * 3 + 1]];
                const uint32_t b8 = shadow_lut[srow[x * 3 + 2]];

                uint32_t r5 = (r8 * 31 + (th * 255 / 64)) / 255;
                uint32_t g6 = (g8 * 63 + (th * 255 / 64)) / 255;
                uint32_t b5 = (b8 * 31 + (th * 255 / 64)) / 255;
                if (r5 > 31) r5 = 31;
                if (g6 > 63) g6 = 63;
                if (b5 > 31) b5 = 31;

                drow[x] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
            }
        }
    }

    /* Quadrant probe: prints the four quadrant centres.
     *
     * Point this at scratchpad/probe.jpg (pure red / green / blue / white
     * quadrants) and the expected output is exactly
     *
     *     Q0 r=31 g=0  b=0     Q1 r=0  g=63 b=0
     *     Q2 r=0  g=0  b=31    Q3 r=31 g=63 b=31
     *
     * Anything else names the fault directly: red reading as blue is a channel
     * swap, red reading as a wrong shade of red is a bit-field error. This
     * exists because two rounds of single-pixel probes on real album art were
     * inconclusive - r and b were too close to distinguish a swap from JPEG
     * rounding. */
    {
        const int q = VINYL_RECORD_SRC_D / 4;
        const int cs[4][2] = { {q, q}, {3*q, q}, {q, 3*q}, {3*q, 3*q} };
        for (int i = 0; i < 4; i++) {
            const uint16_t p = pending_art[(size_t)cs[i][1] * VINYL_RECORD_SRC_D + cs[i][0]];
            ESP_LOGW(REC_TAG, "  quad %d: r=%u g=%u b=%u", i,
                     (unsigned)((p >> 11) & 0x1F),
                     (unsigned)((p >> 5) & 0x3F), (unsigned)(p & 0x1F));
        }
    }

    /* Diagnostic: report the MOST STRONGLY COLOURED pixel, not the centre.
     *
     * A centre-pixel probe was the original version and it was actively
     * misleading: on the test cover that pixel was r=20 b=23, so red and blue
     * being interchanged looked identical to JPEG rounding, and the swap shipped.
     * Searching for the pixel with the largest |r-b| means a swap shows up as an
     * unmistakable reversal instead of noise.
     *
     * Sampled on a coarse grid - this runs once per track change and does not
     * need to examine every pixel. */
    {
        int best_dx = -1, bi = 0;
        for (int y = 8; y < VINYL_RECORD_SRC_D - 8; y += 8) {
            for (int x = 8; x < VINYL_RECORD_SRC_D - 8; x += 8) {
                const uint16_t p = pending_art[(size_t)y * VINYL_RECORD_SRC_D + x];
                const int r = (p >> 11) & 0x1F;
                const int b = p & 0x1F;
                const int d = r > b ? r - b : b - r;
                if (d > best_dx) { best_dx = d; bi = y * VINYL_RECORD_SRC_D + x; }
            }
        }
        const uint16_t p = pending_art[bi];
        ESP_LOGW(REC_TAG,
                 "jpeg most-coloured px: 0x%04X r=%u g=%u b=%u (|r-b|=%d)",
                 p, (unsigned)((p >> 11) & 0x1F),
                 (unsigned)((p >> 5) & 0x3F), (unsigned)(p & 0x1F), best_dx);
    }

    tmp.deleteSprite();

    ESP_LOGI(REC_TAG, "jpeg: %u B decoded in %lld ms",
             (unsigned)len, (esp_timer_get_time() - t0) / 1000);

    /* From here the path is identical to the raw one - first art is taken
     * immediately, anything later crossfades. */
    if (!has_art) {
        uint16_t *dst = (uint16_t *)src_sprite->getBuffer();
        for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
            memcpy(dst + (size_t)(y + SRC_MARGIN) * SRC_STRIDE + SRC_MARGIN,
                   pending_art + (size_t)y * VINYL_RECORD_SRC_D,
                   (size_t)VINYL_RECORD_SRC_D * 2);
        }
        set_has_art();
        return true;
    }

    if (xfade_from == nullptr) {
        xfade_from = (uint16_t *)heap_caps_malloc(
            (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2, MALLOC_CAP_SPIRAM);
    }
    if (xfade_from != nullptr) {
        const uint16_t *live = (const uint16_t *)src_sprite->getBuffer();
        for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
            memcpy(xfade_from + (size_t)y * VINYL_RECORD_SRC_D,
                   live + (size_t)(y + SRC_MARGIN) * SRC_STRIDE + SRC_MARGIN,
                   (size_t)VINYL_RECORD_SRC_D * 2);
        }
    }

    xfade_row = 0;
    xfade_done_r = 0;
    xfade_acc_frames = xfade_acc_mix = xfade_acc_worst = 0;
    xfade_start_us = esp_timer_get_time();
    xfade_active = true;
    return true;
}

/* Advance the track-change crossfade by one frame.
 *
 * Called from the render loop, so it is naturally serialised with the reads of
 * the source buffer â€” no lock needed, and no tearing, which a bulk overwrite
 * from the LVGL thread would have caused every track change.
 *
 * COST, and why it is capped below. This mixes the WHOLE source on every frame
 * of the fade. The comment here used to say "at 192 px that is 36k pixels ...
 * well inside the frame budget", which was true when it was written and is not
 * true now: the source is 320 px (102k pixels) and lives in PSRAM, so each step
 * is a read-modify-write of 200 KB across the external bus, on top of a frame
 * that already spends ~20 ms rotating out of that same PSRAM.
 *
 * That is why the second, refined cover appeared to take a very long time. The
 * transfer is not the problem - the helper measures fetch+resize 175 ms and
 * wire 4 ms - it is that the 420 ms fade then runs ~12 full-source mixes,
 * each fighting the rotation for bandwidth, so the whole disc slows down while
 * the new art eases in and the fade itself stretches out.
 *
 * Fixed by doing the mix in SLICES: each step advances only a horizontal band
 * of the source, so the per-frame cost is bounded and the total work over the
 * fade is the same as before. */
static void xfade_step_inner();

/* Timing shell around the mix. See the fade-window telemetry note at the top of
 * this file for why the fade needs its own numbers rather than being judged by
 * the 6 second average. Kept as a wrapper because xfade_step_inner has several
 * early returns and each one is a legitimate end of the fade. */
static void xfade_step()
{
    if (!xfade_active || pending_art == nullptr) return;

    const int64_t t0 = esp_timer_get_time();
    xfade_step_inner();
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);

    xfade_acc_frames++;
    xfade_acc_mix += us;
    if (us > xfade_acc_worst) xfade_acc_worst = us;

    /* xfade_step_inner clears the flag on the frame that finishes the fade, so
     * this is the moment the window closes - publish and reset for the next. */
    if (!xfade_active) {
        vinyl_xfade_frames    = xfade_acc_frames;
        vinyl_xfade_mix_us    = xfade_acc_mix;
        vinyl_xfade_worst_us  = xfade_acc_worst;
        vinyl_xfade_us        = (uint32_t)(esp_timer_get_time() - xfade_start_us);
        vinyl_xfade_seq++;
        xfade_acc_frames = xfade_acc_mix = xfade_acc_worst = 0;
    }
}

static void xfade_step_inner()
{

    const int64_t elapsed = esp_timer_get_time() - xfade_start_us;
    int32_t t = (int32_t)((elapsed * 256) / (VINYL_ART_XFADE_MS * 1000));
    if (t >= 256) t = 256;

    uint16_t *src = (uint16_t *)src_sprite->getBuffer();
    const uint16_t *nw = pending_art;

    /* Both loops below walk the artwork ROW BY ROW, because the sprite carries
     * SRC_MARGIN of padding on every side and the staging buffer does not. A
     * flat walk over VINYL_RECORD_SRC_D^2 pixels would drift one stride per row
     * and shear the cover diagonally across the disc. */
    if (t >= 256) {
        /* SETTLE ONLY WHAT THE IRIS DID NOT ALREADY REACH.
         *
         * This used to be an unconditional 288 KB copy of the whole cover, and
         * it landed on the single frame that ends the fade - a 300 KB PSRAM
         * write dropped on top of a frame that is already at its budget. With
         * the annulus (see below) every radius inside `xfade_done_r` has
         * already been written with its final value, so the copy is only needed
         * for the rows the reveal never got to.
         *
         * In practice that is NONE of them: IRIS_MAX_R + FEATHER is 314 px
         * against a corner distance of 192*sqrt(2) = 271.5, so the reveal
         * covers the square with room to spare and this loop exits on its first
         * comparison. It is kept because that margin is a consequence of two
         * constants that could be retuned, and a fade that silently left a
         * stale corner would be a very confusing bug to find. Cheap insurance:
         * one compare per row when the geometry is right. */
        for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
            const int32_t dy = y - VINYL_RECORD_SRC_D / 2;
            /* Furthest pixel in this row is at a corner of the row. */
            const int32_t half = VINYL_RECORD_SRC_D / 2;
            const int32_t far2 = dy * dy + half * half;
            if (far2 <= xfade_done_r * xfade_done_r) continue;   /* already final */
            memcpy(src + (size_t)(y + SRC_MARGIN) * SRC_STRIDE + SRC_MARGIN,
                   nw + (size_t)y * VINYL_RECORD_SRC_D,
                   (size_t)VINYL_RECORD_SRC_D * 2);
        }
        xfade_active = false;
        return;
    }

    /* Per-channel lerp in 565. Smoothstep on t so the dissolve eases at both
     * ends rather than starting and stopping abruptly. */
    const int32_t ts = (t * t * (3 * 256 - 2 * t)) >> 16;   /* 0..256 */
    const int32_t inv = 256 - ts;

    /* Mix from the PRESERVED OLD ART, not from the live source.
     *
     * The old version read srow[x] - the already partly-faded pixel - and mixed
     * it toward the target again on every frame. That is not a linear fade at
     * all: it is a repeated lerp, so each pixel decays exponentially toward the
     * new value at a rate that depends on how many frames happen to elapse. On a
     * fast frame the fade finished early, on a slow one it never quite arrived,
     * and the visible result was a dissolve that started strong and then dragged
     * - which is exactly the "refined art takes extremely long" complaint.
     *
     * With the old art kept in xfade_from, every frame computes
     * old*(1-t) + new*t from the ORIGINALS, so the fade is a true function of
     * elapsed time and lands exactly when VINYL_ART_XFADE_MS says. */
    const uint16_t *od = xfade_from;
    if (od == nullptr) {
        /* No snapshot (allocation failed): take the new art immediately rather
         * than run the frame-rate-dependent version. A cut is honest; a fade
         * that mutates its own input is not. */
        for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
            memcpy(src + (size_t)(y + SRC_MARGIN) * SRC_STRIDE + SRC_MARGIN,
                   nw + (size_t)y * VINYL_RECORD_SRC_D,
                   (size_t)VINYL_RECORD_SRC_D * 2);
        }
        xfade_active = false;
        return;
    }

    /* ── ANNULUS, not slices ───────────────────────────────────────────────
     *
     * THIS IS THE FIX FOR THE ~1 SECOND FPS DROP AFTER A TRACK CHANGE (§18).
     *
     * The slice scheme this replaces walked 128 whole rows per frame and wrote
     * every one of their 384 pixels: a memcpy for the revealed core, the
     * feather blend, then two more memcpys restoring the old art outside. That
     * is ~98 KB written and ~200 KB read per frame, into and out of PSRAM,
     * while the rotation is already saturating that same bus reading the
     * source. The per-frame cost was bounded - which is what §11 set out to do
     * and did - but bounding the cost did not remove the CONTENTION, so the
     * whole disc slowed for the full length of the fade. Raising the fade from
     * 420 ms to 900 ms then doubled the length of the degradation, which is why
     * making the dissolve prettier made the stutter worse.
     *
     * Nearly all of that traffic was redundant, and the geometry says so: THE
     * IRIS ONLY GROWS. A pixel inside the feather's inner radius is fully new
     * and will never change again. A pixel outside the feather's outer radius
     * is still fully old, which is what the source already holds. Only the ring
     * BETWEEN the previous frame's inner radius and this frame's outer radius
     * contains a pixel whose correct value has changed.
     *
     * So each frame updates exactly that annulus. `xfade_done_r` carries the
     * previous frame's inner radius; everything within it is final. The work
     * per frame becomes proportional to the annulus AREA rather than to a
     * fixed 128-row band, and over the whole fade every pixel is written
     * exactly once instead of ~4 times.
     *
     * Measured shape of the win: the old scheme wrote 384*384 px per pass and
     * ran ~4 passes over the fade (~1.2 MB); the annulus writes each of the
     * ~147 K source pixels once (~295 KB). The per-frame peak also falls,
     * because the widest annulus - the one at maximum iris speed - is far
     * narrower than 128 full rows.
     *
     * The rows still have to be walked (SRC_MARGIN padding means the sprite
     * stride differs from the staging buffer's), but a row the annulus does not
     * reach costs two comparisons and no memory traffic at all.
     *
     * WHY THE OLD BANDING ARGUMENT NO LONGER APPLIES. The slice comment below
     * this one used to explain that 64 rows showed as six horizontal bands
     * stepping across the cover, and that 128 fixed it. That artifact came from
     * different rows being updated on different passes, so neighbouring rows
     * showed the iris at different radii. The annulus updates ALL rows the ring
     * crosses on every frame, so the iris is at one radius across the whole
     * image at all times and the banding cannot occur by construction. */
    const int32_t prev_done_r = xfade_done_r;

    /* ── The iris reveal ───────────────────────────────────────────────────
     *
     * The new cover grows outward from the label instead of the whole image
     * dissolving at once. Motivated by the object: a record meets the platter
     * at its centre, so a centre-out reveal is the motion the thing itself
     * makes.
     *
     * WHY NOT THE RADIAL WIPE, which was the first choice. It is the more
     * characterful effect - a stylus sweeping round - but it cannot be smooth
     * at this frame rate, and smoothness was the stated condition. The
     * arithmetic, at the 900 ms fade and the paced 32 ms period:
     *
     *     28 frames -> 12.8 degrees per frame
     *     at the rim (r=237) that is a 52.9 px jump per frame
     *
     * A feathered edge does not save it: an edge that teleports 53 px still
     * reads as a stepping sweep hand rather than a reveal, and to hide a step
     * that large the feather would have to span ~13 degrees - most of a
     * quadrant, at which point it is an angular gradient, not a wipe.
     *
     * The iris moves 237/28 = 8.4 px of RADIUS per frame, and with a feather
     * of comparable width the edge overlaps itself from one frame to the next.
     * That is the difference between continuous and stepping, and it is a
     * property of the geometry rather than of the blending.
     *
     * ROTATION-SAFE BY CONSTRUCTION. This runs on the SOURCE, before rotation,
     * and the reveal is radial about the source centre - which is the same
     * point the disc turns about. A source pixel keeps its radius under
     * rotation, so the iris cannot smear or wobble as the record spins. This
     * is the identical argument that lets the vignette be baked once per track
     * (see Vinyl_Record_SetArt); anything directional here would NOT be safe.
     *
     * EDGE, in 8.8 fixed point. `edge` is the radius the reveal has reached and
     * `feather` the width over which it ramps, both scaled by 256 so the
     * per-pixel work stays integer. A pixel inside the edge is fully new,
     * outside is fully old, and between the two it lerps - so the boundary is
     * a soft ring rather than a hard circle.
     *
     * The radius is eased by the same smoothstep the crossfade used, so the
     * iris starts and ends gently instead of snapping open. */
    const int cx = VINYL_RECORD_SRC_D / 2;

    /* Reach past the corner, or the corners of the square source never fill.
     * The disc only reads the inscribed circle, but the source is square and
     * the rotation samples from it at every angle. */
    constexpr int32_t IRIS_MAX_R = (int32_t)(VINYL_RECORD_SRC_D * 0.75f);
    constexpr int32_t FEATHER    = 26;      /* px; ~3 frames of travel */

    /* ── EQUAL AREA PER FRAME, not equal radius ────────────────────────────
     *
     * THIS IS THE SECOND HALF OF THE §18 FIX, and the telemetry is what found
     * it. With the annulus in place the mix averaged 6.5 ms a frame - fine -
     * but `mix worst` was 25 ms on a single frame, and the fade window still
     * ran at 52 ms/frame against a 44 ms floor. The mean was healthy and the
     * PEAK was not, which is exactly the shape that a 6 second average hides
     * and the eye reports as a stutter.
     *
     * The cause is geometry. The old line drove the radius straight off the
     * smoothstep: `edge_r = (IRIS_MAX_R + FEATHER) * ts / 256`. The area inside
     * a radius goes as r SQUARED, so a constant radial step reveals a ring
     * whose area grows linearly with r - the last ring of the reveal is many
     * times the area of the first. The smoothstep then makes it worse at the
     * middle, where it is deliberately fastest. Peak frame cost was therefore
     * several times the mean, by construction.
     *
     * Easing the AREA instead and taking the square root for the radius makes
     * every frame reveal the same number of pixels. Peak cost collapses to the
     * mean, which is the only thing the frame budget actually cares about.
     *
     * IT ALSO LOOKS BETTER, and for the same reason. A constant-radius iris
     * appears to accelerate as it opens, because the eye tracks the area being
     * uncovered rather than the position of the edge. Constant area reads as
     * one steady reveal. This is the standard result that makes circular
     * progress indicators use sqrt scaling, and it applies here unchanged.
     *
     * The smoothstep is kept - it is what stops the reveal from starting and
     * stopping abruptly - but it now shapes the area, so `ts` is squared into
     * the radius rather than applied to it directly.
     *
     * ROUNDING UP, deliberately. The sqrt truncates, and a radius that lands
     * one pixel short every frame would leave a one-pixel ring unwritten that
     * the next frame's `band_lo` then declares finished - a faint stale ring in
     * the cover. Adding one before the shift costs a pixel of overlap, which is
     * harmless because a re-written pixel gets the same value. */
    const int32_t R_MAX = IRIS_MAX_R + FEATHER;

    /* `ts` (0..256) is now the eased fraction of AREA revealed, so the radius
     * is R_MAX * sqrt(ts/256). Written as isqrt(ts*256)/256 to stay in integers
     * and to keep the argument inside 32 bits: ts <= 256 gives ts*256 <= 65536,
     * whose root is at most 256, so nothing can overflow. */
    const int32_t edge_r =
        (int32_t)(((uint32_t)R_MAX * (isqrt_xf((uint32_t)ts * 256u) + 1u)) >> 8);

    /* The annulus this frame owns: from the radius the last frame finished at,
     * out to this frame's outer feather edge. Anything inside prev_done_r is
     * already final; anything beyond edge_r is still untouched old art.
     *
     * Recorded for the NEXT frame before the loop, because the loop clamps its
     * spans per row and must not feed those clamps back into the radius. */
    const int32_t band_lo = (prev_done_r > 0) ? prev_done_r : 0;
    const int32_t band_hi = edge_r;
    xfade_done_r = edge_r - FEATHER;
    if (xfade_done_r < 0) xfade_done_r = 0;

    /* Nothing new is exposed this frame (the eased radius can stall for a frame
     * at either end of the smoothstep). Skip the walk entirely rather than
     * re-writing pixels that already hold their final value. */
    if (band_hi <= band_lo) return;

    /* Rows the annulus cannot reach are skipped without touching memory. The
     * ring spans y in [cx - band_hi, cx + band_hi]; outside that, |dy| alone
     * already exceeds the outer radius. */
    int ry0 = cx - band_hi;  if (ry0 < 0) ry0 = 0;
    int ry1 = cx + band_hi;  if (ry1 > VINYL_RECORD_SRC_D - 1) ry1 = VINYL_RECORD_SRC_D - 1;

    for (int y = ry0; y <= ry1; y++) {
        uint16_t *srow = src + (size_t)(y + SRC_MARGIN) * SRC_STRIDE + SRC_MARGIN;
        const uint16_t *orow = od + (size_t)y * VINYL_RECORD_SRC_D;
        const uint16_t *nrow = nw + (size_t)y * VINYL_RECORD_SRC_D;

        const int32_t dy  = y - cx;
        const int32_t dy2 = dy * dy;

        /* Solve for the two x where the ring boundary crosses this row, so the
         * fully-old and fully-new spans are memcpy-fast and only the feathered
         * band pays per-pixel arithmetic.
         *
         * inner: radius edge_r - FEATHER (everything inside is fully new)
         * outer: radius edge_r           (everything outside is fully old)
         *
         * A row that the ring does not reach at all is handled by the spans
         * collapsing, which falls out of the clamping below without a branch. */
        const int32_t ri = edge_r - FEATHER;
        const int32_t ro = edge_r;

        int xi0 = cx, xi1 = cx - 1;          /* fully-new span, inclusive */
        if (ri > 0 && dy2 < ri * ri) {
            const int32_t h = (int32_t)isqrt_xf((uint32_t)(ri * ri - dy2));
            xi0 = cx - h; xi1 = cx + h;
            if (xi0 < 0) xi0 = 0;
            if (xi1 > VINYL_RECORD_SRC_D - 1) xi1 = VINYL_RECORD_SRC_D - 1;
        }

        int xo0 = cx, xo1 = cx - 1;          /* outer extent of the feather */
        if (ro > 0 && dy2 < ro * ro) {
            const int32_t h = (int32_t)isqrt_xf((uint32_t)(ro * ro - dy2));
            xo0 = cx - h; xo1 = cx + h;
            if (xo0 < 0) xo0 = 0;
            if (xo1 > VINYL_RECORD_SRC_D - 1) xo1 = VINYL_RECORD_SRC_D - 1;
        }

        /* Fully new: straight copy, no blend.
         *
         * Clipped to the part of the core that was NOT already final last
         * frame. The span inside `prev_done_r` was written as fully-new then
         * and cannot have changed since, so copying it again is pure PSRAM
         * traffic on the bus the rotation needs. `bi0..bi1` is that already
         * finished run; the copy runs on whatever of the core lies outside it. */
        if (xi1 >= xi0) {
            int bi0 = cx, bi1 = cx - 1;              /* finished span, inclusive */
            if (band_lo > 0 && dy2 < band_lo * band_lo) {
                const int32_t h = (int32_t)isqrt_xf((uint32_t)(band_lo * band_lo - dy2));
                bi0 = cx - h; bi1 = cx + h;
                if (bi0 < xi0) bi0 = xi0;
                if (bi1 > xi1) bi1 = xi1;
            }

            if (bi1 < bi0) {
                /* Nothing finished on this row: the whole core is new work. */
                memcpy(srow + xi0, nrow + xi0,
                       (size_t)(xi1 - xi0 + 1) * sizeof(uint16_t));
            } else {
                /* Two arcs of newly-revealed core, either side of the finished
                 * middle. Either can be empty, which the length checks catch. */
                if (bi0 > xi0) {
                    memcpy(srow + xi0, nrow + xi0,
                           (size_t)(bi0 - xi0) * sizeof(uint16_t));
                }
                if (bi1 < xi1) {
                    memcpy(srow + bi1 + 1, nrow + bi1 + 1,
                           (size_t)(xi1 - bi1) * sizeof(uint16_t));
                }
            }
        }

        /* The two feathered arcs, left and right of the new core. Everything
         * outside [xo0, xo1] keeps the old art, which is already in `srow`
         * from the snapshot - so those pixels need no work at all. */
        for (int pass = 0; pass < 2; pass++) {
            int fx0, fx1;
            if (pass == 0) { fx0 = xo0;      fx1 = xi0 - 1; }
            else           { fx0 = xi1 + 1;  fx1 = xo1;     }
            if (fx1 < fx0) continue;

            for (int x = fx0; x <= fx1; x++) {
                const int32_t dx = x - cx;
                const int32_t d2 = dx * dx + dy2;
                const int32_t d  = (int32_t)isqrt_xf((uint32_t)d2);

                /* 0 at the outer edge, 256 at the inner: how much of the NEW
                 * art shows at this radius. */
                int32_t k = ((ro - d) * 256) / (FEATHER ? FEATHER : 1);
                if (k < 0)   k = 0;
                if (k > 256) k = 256;

                const uint16_t a = orow[x], b = nrow[x];
                const uint32_t ik = 256 - (uint32_t)k;
                const uint32_t r = (((a >> 11) & 0x1F) * ik + ((b >> 11) & 0x1F) * k) >> 8;
                const uint32_t g = (((a >>  5) & 0x3F) * ik + ((b >>  5) & 0x3F) * k) >> 8;
                const uint32_t bl = ((a & 0x1F) * ik + (b & 0x1F) * k) >> 8;
                srow[x] = (uint16_t)((r << 11) | (g << 5) | bl);
            }
        }

        /* NO "restore the old art outside the iris" PASS. It used to be here,
         * two memcpys spanning everything from the row's start to xo0 and from
         * xo1 to the row's end, and DELETING IT IS MOST OF THE §18 FIX - on a
         * row the ring barely clips, those two runs were nearly the entire 384
         * pixels, written every frame to put back values that were already
         * there.
         *
         * It was needed only because the slice scheme revisited a row on a
         * later pass with the iris grown, so a pixel written as a blend on one
         * pass had to be walked back to old art before being re-blended. The
         * annulus never revisits: each frame writes only radii not yet final,
         * every pixel is written once, and a pixel outside the current feather
         * still holds the old art the snapshot left there. There is nothing to
         * restore.
         *
         * `orow` is consequently read only inside the feather now, which also
         * removes the second full-width PSRAM read stream per row. */
    }

    (void)inv;   /* the uniform blend is gone; ts drives the radius instead */
}

/* Stage timings, us, averaged by the caller's report. Kept so the cost of the
 * clear, the rotate and the panel push can be told apart â€” the first hardware
 * measurement of this path was 228 ms/frame and guessing which stage owned it
 * would have been wasted effort. */
extern "C" uint32_t vinyl_rec_us_clear;
extern "C" uint32_t vinyl_rec_us_rot;
extern "C" uint32_t vinyl_rec_us_push;
uint32_t vinyl_rec_us_clear, vinyl_rec_us_rot, vinyl_rec_us_push;
/* Total time inside Vinyl_Record_Draw, and the part spent before the band loop
 * (xfade_step + meta_tick + ring_sweep_now). The three stage timers are
 * contiguous within the loop, so if pre + stages != total the difference is
 * time the render task spent NOT RUNNING - i.e. pre-empted. That distinction is
 * what this measures: a slow stage and a scheduling stall look identical in the
 * frame time but need completely different fixes. */
extern "C" uint32_t vinyl_rec_us_total;
extern "C" uint32_t vinyl_rec_us_pre;
uint32_t vinyl_rec_us_total, vinyl_rec_us_pre;
/* Worst and total gap BETWEEN bands within one frame. The stage timers are
 * contiguous inside a band but say nothing about the space between them, which
 * is where a pre-emption lands. */
extern "C" uint32_t vinyl_rec_us_gapmax;
uint32_t vinyl_rec_us_gapmax;

/* ── Worst-frame attribution ────────────────────────────────────────────────
 *
 * The periodic report gives stage AVERAGES over a 6 s window, so a single
 * ~100 ms frame hiding among ~130 normal ones moves the mean by well under a
 * millisecond and is invisible. Yet those frames are exactly the jitter being
 * chased: one frame at 2.3x the period is a visible step in the disc's motion.
 *
 * These snapshot the STAGE BREAKDOWN of the worst single frame since the last
 * report, so a slow frame names its own cause: rot means the rotation read
 * stalled (PSRAM contention), scrim means overlay work (crossfade/reveal),
 * push means the framebuffer write lost arbitration, pre means the once-per-
 * frame prologue, and gap means time BETWEEN bands - i.e. the task was not
 * running at all (pre-empted or cache disabled by a flash op).
 *
 * Written by the render task on core 1; printed and reset by the reporter on
 * core 0. The reset races a new worst frame by one window at worst - this is
 * diagnostics, not accounting. */
extern "C" uint32_t vinyl_wf_total, vinyl_wf_rot, vinyl_wf_scrim,
                     vinyl_wf_push, vinyl_wf_pre, vinyl_wf_gap;
extern "C" uint32_t vinyl_wf_seq;
uint32_t vinyl_wf_total, vinyl_wf_rot, vinyl_wf_scrim,
         vinyl_wf_push, vinyl_wf_pre, vinyl_wf_gap;
/* Wall-clock esp_timer time of the worst frame, and the SLOWEST SINGLE BAND
 * inside it. The pair discriminates two mechanisms that look identical in the
 * stage totals:
 *
 *   one band ~= (rot - normal)  -> a STALL: the task did not run for that
 *                                  stretch. A floating task landed on core 1
 *                                  above priority 5, or an ISR storm, or the
 *                                  flash cache was disabled under us.
 *   every band ~2-3x slower    -> CONTENTION: we ran the whole time but the
 *                                  PSRAM bus was shared with someone else
 *                                  (WiFi DMA, another core's burst).
 *
 * Normal band time is rot/30, i.e. well under 1 ms; anything over ~5 ms in ONE
 * band is a stall by this definition. */
extern "C" uint32_t vinyl_wf_bandmax;
extern "C" int64_t  vinyl_wf_at_us;
uint32_t vinyl_wf_bandmax;
int64_t  vinyl_wf_at_us;
uint32_t vinyl_wf_seq;

extern "C" void Vinyl_Record_Draw(float angle_deg)
{
    if (!ready) return;
    const int64_t draw_t0 = esp_timer_get_time();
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

    /* Advance the boot/connection state machine once per frame, for the same
     * consistency reason: every band of this frame must composite against one
     * state and one opacity, or the intro shears where two bands meet. */
    Vinyl_Boot_Tick();
    vinyl_rec_us_pre = (uint32_t)(esp_timer_get_time() - draw_t0);

    const int off = (VINYL_DISPLAY_D - VINYL_RECORD_D) / 2;
    uint16_t *const band = (uint16_t *)band_sprite->getBuffer();
    const uint16_t *const src = (const uint16_t *)src_sprite->getBuffer();
    if (band == nullptr || src == nullptr || vig_keep == nullptr) return;

    uint32_t us_rot = 0, us_vig = 0, us_push = 0;
    uint32_t us_gap_max = 0, us_gap_total = 0;
    uint32_t us_band_max = 0;            /* slowest single band this frame */
    int64_t  prev_t2 = 0;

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
         * slice of the full 480 px disc.
         *
         * memset, NOT band_sprite->fillRect. fillRect was one LGFX call PER ROW
         * - 480 of them per frame - and each one re-enters the library, checks
         * clipping, resolves the colour and dispatches through the panel
         * abstraction, for what is ultimately a run of zero bytes in a buffer
         * this file already holds a pointer to.
         *
         * That cost sat OUTSIDE the scrim/rotate/push timers, which is why the
         * frame accounting did not add up: stages summing to ~35 ms against a
         * worst frame of ~100 ms. Black is 0x0000 in RGB565, so a plain memset
         * is correct as well as far cheaper. */
        for (int y = first; y <= last; y++) {
            const int x0 = row_x0[y], x1 = row_x1[y];
            if (x1 < x0) continue;
            memset(band + (size_t)(y - by) * VINYL_RECORD_D + x0, 0,
                   (size_t)(x1 - x0 + 1) * sizeof(uint16_t));
        }

        /* Bilinear, hand-written — this replaced LGFX's pushRotateZoom.
         *
         * Read the history before changing it back. A bilinear sampler was
         * written here once before and measured 68-78 ms/frame against ~18 for
         * LGFX's nearest call, and the conclusion recorded at the time was that
         * "LGFX's inner loops are hand-tuned per colour depth and portable C
         * cannot come close". That conclusion was WRONG, and the evidence is
         * SPNFY's docs/ROTATION_RENDERING.md: they measured the same naive
         * bilinear at 51 ms and optimised it to 29 by removing work the loop
         * did not need, not by writing better assembly.
         *
         * What that earlier attempt was missing, and this has:
         *   - No per-pixel bounds check (SRC_MARGIN makes it unnecessary).
         *   - 32-bit paired loads: two loads for four taps, not four.
         *   - No sub-pixel early-out branch. That was our own idea for saving
         *     work and it measured as changing nothing — a branch mispredicting
         *     on essentially random input, paid on every pixel to skip work on
         *     half.
         *   - sin/cos from a table rather than per frame.
         *
         * The reason to want it at all: pushRotateZoom is nearest-neighbour, so
         * as the disc turns each output pixel snaps to whichever source texel is
         * closest and fine detail crawls. It is the sharpness complaint, and
         * more source pixels cannot fix it — internal SRAM is already full. */
#if 0   /* A/B: 0 = LGFX nearest (baseline), 1 = our bilinear */
        rotate_band_bilinear(band, (const uint16_t *)src_sprite->getBuffer(),
                             by, first, last, angle_deg);
#else
        src_sprite->pushRotateZoom(band_sprite,
                                   VINYL_RECORD_D / 2.0f,
                                   VINYL_RECORD_D / 2.0f - (float)by,
                                   angle_deg,
                                   (float)VINYL_RECORD_D / VINYL_RECORD_SRC_D,
                                   (float)VINYL_RECORD_D / VINYL_RECORD_SRC_D,
                                   TFT_BLACK);
#endif

        /* ── Rim antialiasing ──────────────────────────────────────────────
         *
         * Feather the two boundary pixels of each row by their precomputed
         * coverage. See build_spans for why they need it: the span table is an
         * integer cutoff, so without this every row's outermost pixel is fully
         * opaque however little of it the circle covers, and the circumference
         * is a visible staircase.
         *
         * Done HERE, immediately after the rotation and before the scrim, text
         * and ring: those all draw inside the disc and must not have their own
         * edges eaten by a second pass of this. The ring in particular already
         * antialiases itself by coverage at the rim, and blending it twice
         * would thin it.
         *
         * Blend toward black rather than modulating an alpha channel - the
         * band is opaque RGB565 and black is what surrounds the disc, so this
         * is exactly the composite that a real alpha edge would produce.
         *
         * Two pixels per row, ~480 rows: under a thousand blends per frame
         * against the ~230,000 the rotation already does. It measured inside
         * the noise floor of the rotate stage. */
        for (int y = first; y <= last; y++) {
            const int x0 = row_x0[y], x1 = row_x1[y];
            if (x1 < x0) continue;
            uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;

            const uint32_t c0 = row_cov0[y];
            if (c0 < 255) dst[x0] = blend565(dst[x0], 0x0000, 255 - c0);
            /* Guard x1 == x0: a single-pixel row would otherwise be blended
             * twice and come out darker than either neighbour, which shows as
             * a dark speck at the very top and bottom of the disc. */
            if (x1 != x0) {
                const uint32_t c1 = row_cov1[y];
                if (c1 < 255) dst[x1] = blend565(dst[x1], 0x0000, 255 - c1);
            }
        }

        const int64_t t_rot = esp_timer_get_time();

        /* Spindle hole. The vignette is already baked into the source by
         * Vinyl_Record_SetArt â€” that works because it is radially symmetric
         * about the same centre the record turns about, so a source pixel keeps
         * its radius under rotation. Applying it per frame instead measured
         * ~16 ms over ~180k pixels, most of the budget between 16 and 40 FPS.
         *
         * Only the rows that actually cross the spindle are touched. */
        /* No spindle hole. Removed on request - the disc is now unbroken album
         * art from the centre out. The antialiased spindle table and
         * draw_spindle_row are kept (see build_spindle) because getting the
         * edge coverage right took a few attempts and the geometry is reusable;
         * call draw_spindle_row here to bring it back. */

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
            /* Scrim: a darkening ramp along the ORIENTED "down" axis, dithered.
             *
             * Dithering is not optional on a gradient this large - a smooth
             * RGB565 ramp quantises into visible concentric bands, which this
             * project has already fought twice (the vignette bake and LVGL's
             * own lv_color_mix). See hash_dither for why this particular
             * gradient needs a hash rather than the Bayer tile.
             *
             * ORIENTED, not row-indexed. See VINYL_ORIENT_DEG.
             *
             * The ramp used to be indexed by panel row: `from_bottom` counted
             * up from the panel's bottom edge and picked a keep factor. That
             * hard-codes "down" as the bottom edge, which is only true when the
             * unit hangs at 0 degrees - and on a ROUND panel there is no reason
             * it should, because nothing about a circle indicates which way is
             * up.
             *
             * Generalised, the ramp is indexed by the projection of the pixel
             * onto the down direction. `from_bottom` becomes
             *
             *     R - (dx*sin(o) + dy*cos(o))
             *
             * measured from the disc centre, where o is the orientation and R
             * the disc radius. At o = 0 that collapses to exactly the old
             * expression - sin 0 = 0 and cos 0 = 1 leave R - dy, which is the
             * distance up from the bottom of the disc - so the unrotated case
             * is unchanged rather than merely equivalent.
             *
             * The projection is per PIXEL rather than per row now, because at
             * an arbitrary angle a panel row is no longer a line of constant
             * depth. That is one multiply-add and a table index in the inner
             * loop; the cost is real but small against the multiply and dither
             * already there, and it only runs while the metadata is visible.
             *
             * Fixed point: sin and cos are scaled by 4096 once per frame, so
             * the inner loop stays integer. */
            /* NEGATED, for the same reason the ring's offset is subtracted.
             *
             * The text rotates its CONTENT: glyph coordinates are pushed round
             * by +VINYL_ORIENT_DEG, so the block lands that much further
             * clockwise. The scrim rotates a MEASUREMENT: it projects each
             * pixel onto the down axis to find its depth in the ramp, and
             * rotating the axis you measure against moves the resulting
             * gradient the OTHER way.
             *
             * Using the same sign for both put the shadow to the SIDE of the
             * text instead of under it - the two were rotated in opposite
             * directions by the identical constant. A rotation applied to a
             * coordinate and the same rotation applied to a measurement of
             * that coordinate are inverses; the sign has to account for which
             * one is happening. */
            constexpr float ORIENT_RAD = -(float)VINYL_ORIENT_DEG * 3.14159265f / 180.0f;
            const int32_t o_sin = (int32_t)(sinf(ORIENT_RAD) * 4096.0f);
            const int32_t o_cos = (int32_t)(cosf(ORIENT_RAD) * 4096.0f);
            constexpr int32_t DISC_R = VINYL_RECORD_D / 2;

            for (int y = first; y <= last; y++) {
                const int x0 = row_x0[y], x1 = row_x1[y];
                if (x1 < x0) continue;
                uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;
                const int32_t dy = y - DISC_R;

                /* Depth changes along the row once the ramp is rotated, so the
                 * row's start value and its per-pixel step are computed here
                 * and the inner loop only adds. At orientation 0 the step is
                 * zero and this is exactly the old constant-per-row form. */
                /* The -1 matches the original `VINYL_RECORD_D - 1 - y`: the
                 * bottom-most row of the disc is depth 0, not depth 1. */
                int32_t depth_q = ((DISC_R - 1) << 12)
                    - ((int32_t)(x0 - DISC_R) * o_sin + dy * o_cos);
                const int32_t depth_step = -o_sin;   /* d(depth)/dx, scaled */

                for (int x = x0; x <= x1; x++, depth_q += depth_step) {
                    const int32_t from_bottom = depth_q >> 12;
                    if (from_bottom < 0 || from_bottom >= VINYL_SCRIM_H) continue;

                    /* The strip is always its full extent; `opa` is an
                     * OPACITY, not a reach. The mockup fades `.meta` in as one
                     * block - the scrim never grows or slides, it appears with
                     * the text. */
                    const uint32_t base = scrim_keep[from_bottom];
                    const uint32_t k =
                        VIG_ONE - (((VIG_ONE - base) * (uint32_t)opa) >> 8);
                    if (k >= VIG_ONE) continue;

                    /* Straight multiply by the keep factor.
                     *
                     * An earlier version tried to "avoid double-darkening" by
                     * dividing this by the vignette's factor. That was wrong in
                     * the worst way: where the vignette had already darkened a
                     * pixel, k_vig is small, so k/k_vig came out GREATER than 1
                     * and the scrim BRIGHTENED the bottom of the disc. The
                     * frame dump showed it plainly - the scrim band was the
                     * lightest part of the picture.
                     *
                     * Compounding is fine here and is what the approved design
                     * did: the vignette is a property of the artwork and the
                     * scrim is a shadow laid over the finished disc. Two
                     * multiplies is what a shadow over a vignetted image
                     * physically looks like. */
                    const uint16_t p = dst[x];
                    const uint32_t th = hash_dither((uint32_t)x, (uint32_t)y);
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
                /* THE RISE TRAVELS ALONG THE ORIENTED AXIS, not straight up,
                 * and the angle is NEGATED for the usual reason.
                 *
                 * The mockup slides the block 18 px against "up" as it fades in
                 * (translateY(18px) -> 0). With the panel rotated, "up" is no
                 * longer the negative y axis, so a purely vertical offset would
                 * make the text slide sideways relative to its own baseline
                 * instead of rising under it.
                 *
                 * These offsets are applied to the MASK INDEX - they say which
                 * mask pixel a given panel pixel samples - so they are a
                 * measurement, not a placement, and carry the opposite sign to
                 * the rotation the glyphs themselves were written with. Same
                 * inverse relationship as the scrim's projection and the ring's
                 * turn offset; getting it wrong here slides the reveal off to
                 * one side rather than lifting it.
                 *
                 * At orientation 0 rise_x is zero and rise_y is meta_rise,
                 * which is exactly the previous behaviour. */
                constexpr float RISE_RAD =
                    -(float)VINYL_ORIENT_DEG * 3.14159265f / 180.0f;
                const int rise_y = (int)lroundf((float)meta_rise * cosf(RISE_RAD));
                const int rise_x = (int)lroundf((float)meta_rise * sinf(RISE_RAD));

                for (int y = first; y <= last; y++) {
                    const int my = y - VINYL_TEXT_Y0 - rise_y;
                    if (my < 0 || my >= VINYL_TEXT_H) continue;

                    const int mx0 = tm->row_x0[my];
                    const int mx1 = tm->row_x1[my];
                    if (mx1 < mx0) continue;             /* empty row */

                    /* Clip to the disc: the mask is full panel width but the
                     * glass is round, and a glyph outside the circle would be
                     * written into a band region that is never pushed.
                     *
                     * The mask spans are in MASK x, so the rise's x component
                     * shifts them into panel x before they are clipped. */
                    int x0 = (mx0 + rise_x) > row_x0[y] ? (mx0 + rise_x) : row_x0[y];
                    int x1 = (mx1 + rise_x) < row_x1[y] ? (mx1 + rise_x) : row_x1[y];
                    if (x1 < x0) continue;

                    /* Which line this row belongs to comes from the MASK, not
                     * from a row comparison. The rasteriser stamped it because
                     * it is the only place that actually knows; a geometric
                     * test cuts across both lines once the block is rotated.
                     * See row_line in Vinyl_Text.h. */
                    const uint16_t col = (tm->row_line[my] == 1)
                                       ? TEXT_COL_ARTIST : TEXT_COL_TITLE;
                    const uint8_t *mrow = tm->alpha + (size_t)my * VINYL_TEXT_W;
                    uint16_t *dst = band + (size_t)(y - by) * VINYL_RECORD_D;
                    /* Same Bayer row the scrim uses, so the two layers dither
                     * in phase and the text does not shimmer against its own
                     * shadow. Indexed by PANEL row: the pattern belongs to the
                     * screen, not to the glyph, or it would crawl as the block
                     * rises. */
                    const uint8_t *tb = bayer8[y & 7];
                    for (int x = x0; x <= x1; x++) {
                        /* Panel x back to MASK x. `x0`/`x1` were shifted into
                         * panel space by the rise, so the sample has to shift
                         * back or the glyphs would be read from the wrong
                         * column while the block is travelling. */
                        const int mx = x - rise_x;
                        if (mx < 0 || mx >= VINYL_TEXT_W) continue;
                        const uint32_t a = mrow[mx];
                        if (a == 0) continue;
                        /* Glyph coverage times the block's opacity: one
                         * multiply, and it is what makes the text fade in step
                         * with the scrim rather than merely at the same time.
                         *
                         * DITHERED, which is the fix for the fade looking
                         * blocky. At RGB565 the undithered blend gives only
                         * ~30 distinct levels across the whole fade, and each
                         * step lands simultaneously across the entire text
                         * block. See blend565_dith. */
                        dst[x] = blend565_dith(dst[x], col,
                                               (a * (uint32_t)opa) >> 8,
                                               tb[x & 7]);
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
#if !VINYL_PROFILE_NO_RING
            draw_ring_band(band, by, first, last, ring_sweep);
#endif
        }

        /* Diagnostics last, so they sit over everything and stay legible. */
        draw_ring_debug(band, by, first, last);

        /* Boot / connection visuals, over the finished band.
         *
         * Composited HERE rather than drawn by LVGL for the same reason as the
         * text and the ring: the record is the only writer of panel pixels,
         * and a second writer is the bug this architecture exists to prevent.
         *
         * Costs one predictable branch per band once the state machine reaches
         * LIVE, which is the steady state - Vinyl_Boot_DrawBand returns
         * immediately and nothing else here changes. */
        if (Vinyl_Boot_Active()) {
            /* DIM THE RECORD FIRST, then draw the boot layer over it.
             *
             * Without this the cross-dissolve is one-sided and does not
             * actually work. Everything above has already composited the disc,
             * artwork, scrim, text and ring at full opacity, and the boot
             * visuals are thin strokes whose alpha runs 12..255 - so the
             * finished record showed straight through the intro, and the
             * "handoff" was only the intro fading off a record that had been
             * fully visible the whole time.
             *
             * Vinyl_Boot_RecordOpacity() is 0 during INTRO and CONNECT and
             * ramps to 256 across HANDOFF, so scaling by it gives the intended
             * behaviour in both phases: a black field to animate against, and
             * then the record genuinely emerging.
             *
             * Scaled rather than skipped because the same code has to serve
             * the partial opacities in the middle of the dissolve. Only the
             * rows this band actually shows are touched, and only while the
             * boot layer is up - once LIVE this whole block is one branch. */
            const uint32_t ropa = Vinyl_Boot_RecordOpacity();
            if (ropa < 256) {
                for (int y = first; y <= last; y++) {
                    const int x0 = row_x0[y], x1 = row_x1[y];
                    if (x1 < x0) continue;
                    uint16_t *row = band + (size_t)(y - by) * VINYL_RECORD_D;
                    if (ropa == 0) {
                        memset(row + x0, 0,
                               (size_t)(x1 - x0 + 1) * sizeof(uint16_t));
                        continue;
                    }
                    for (int x = x0; x <= x1; x++) {
                        const uint16_t c = row[x];
                        /* Per channel. The packed form underflows across
                         * channel boundaries - see blend565. */
                        const uint32_t r = (((c >> 11) & 0x1F) * ropa) >> 8;
                        const uint32_t g = (((c >>  5) & 0x3F) * ropa) >> 8;
                        const uint32_t b = (( c        & 0x1F) * ropa) >> 8;
                        row[x] = (uint16_t)((r << 11) | (g << 5) | b);
                    }
                }
            }

            Vinyl_Boot_DrawBand(band + (size_t)(first - by) * VINYL_RECORD_D,
                                first, last - first + 1);
        }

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
        /* FULL WIDTH, deliberately - do not "optimise" this to the disc span.
         *
         * It looks like free money: the band is 480 wide, the disc is a circle
         * inside it, and ~19% of what is pushed is corner black that cannot
         * have changed. Every other loop in this file already works in
         * [row_x0, row_x1] for exactly that reason.
         *
         * But esp_lcd_panel_draw_bitmap assumes the SOURCE IS PACKED to the
         * transfer width, not to our band stride - see rgb_panel_draw_bitmap,
         * which computes `copy_bytes_per_line = (x_end - x_start) * bpp` and
         * walks the source with it. Handing it a sub-rectangle of a 480-wide
         * buffer makes every row read from the wrong offset and shears the
         * image diagonally.
         *
         * Narrowing this would mean compacting each band into a packed
         * temporary first, which is a memcpy of the same pixels it is trying
         * to avoid sending. Not worth it; the DMA is not the bottleneck
         * anyway (push ~8.8 ms against rotate's 16-30 ms). */
        if (Vinyl_Panel_Lock(pdMS_TO_TICKS(100))) {
            esp_lcd_panel_draw_bitmap(panel_handle,
                                      off, off + first,
                                      off + VINYL_RECORD_D, off + last + 1,
                                      band + (size_t)(first - by) * VINYL_RECORD_D);
            Vinyl_Panel_Unlock();
        }
        const int64_t t2 = esp_timer_get_time();

        /* Gap between bands: time after this band's push and before the
         * next band's clear. The three stage timers are contiguous WITHIN a
         * band, so a stall here is invisible to all of them - which is
         * exactly the blind spot that hid this stutter. */
        if (prev_t2 != 0) {
            const uint32_t gap = (uint32_t)(t0 - prev_t2);
            if (gap > us_gap_max) us_gap_max = gap;
            us_gap_total += gap;
        }
        prev_t2 = t2;

        const uint32_t band_us = (uint32_t)(t2 - t0);
        if (band_us > us_band_max) us_band_max = band_us;

        us_rot  += (uint32_t)(t_rot - t0);
        us_vig  += (uint32_t)(t1 - t_rot);
        us_push += (uint32_t)(t2 - t1);
    }

    const uint32_t total_us = (uint32_t)(esp_timer_get_time() - draw_t0);
    vinyl_rec_us_total = total_us;
    vinyl_rec_us_gapmax = us_gap_max;
    (void)us_gap_total;
    vinyl_rec_us_clear = us_vig;   /* reported as the vignette stage */
    vinyl_rec_us_rot   = us_rot;
    vinyl_rec_us_push  = us_push;

    /* Snapshot this frame if it is the worst since the last report. Threshold
     * keeps the common case to one compare. See the block comment above the
     * vinyl_wf_* definitions for why per-frame attribution exists. */
    if (total_us > 60000 && total_us > vinyl_wf_total) {
        vinyl_wf_total   = total_us;
        vinyl_wf_rot     = us_rot;
        vinyl_wf_scrim   = us_vig;
        vinyl_wf_push    = us_push;
        vinyl_wf_pre     = vinyl_rec_us_pre;
        vinyl_wf_gap     = us_gap_max;
        vinyl_wf_bandmax = us_band_max;
        vinyl_wf_at_us   = draw_t0;
        vinyl_wf_seq++;
    }
}

/* ── Scanline compositor (no_fb mode) ───────────────────────────────────────
 *
 * NOT COMPILED INTO THE SHIPPING BUILD. VINYL_SCANLINE_MODE is 0 (ST7701S.h),
 * so nothing below runs: Vinyl_Record_PrepareFrame, Vinyl_Record_BeginFrame and
 * Vinyl_Record_FillBand have no callers, and the live renderer is
 * Vinyl_Record_Draw. `git checkout pre-nofb` is the last state where this was
 * the active path.
 *
 * Read this before borrowing anything from it. The sampler here is BILINEAR,
 * and bilinear rotation has been measured and rejected four times — the source
 * cannot fit in internal SRAM at a useful size. The confident comments in this
 * block arguing that an earlier rejection "was WRONG" are arguing about the
 * scanline experiment, not about the shipping renderer, and they predate the
 * fourth measurement. Do not read them as a recommendation.
 *
 * Kept rather than deleted because the ISR constraints it documents were
 * expensive to learn and are still true of anything that composites from an
 * interrupt (see the isqrt32 note below on the FPU).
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

/* ── Per-frame state for the scanline path ──────────────────────────────────
 *
 * Split in two, and the split is the whole point:
 *
 *   Vinyl_Record_PrepareFrame  runs in the RENDER TASK. Does everything that
 *                              needs floats, allocation or unbounded time.
 *   Vinyl_Record_BeginFrame    runs in the VSYNC ISR. Publishes what Prepare
 *                              computed. Integer loads and stores only.
 *
 * This is what unblocks VINYL_SCANLINE_MODE. The previous version did all of
 * it in the ISR and boot-looped the board: the Xtensa FPU registers are not
 * saved across interrupt entry, so a single float operation in ISR context
 * raises a coprocessor exception and panics the core. sinf/cosf were the
 * obvious offenders, but trig_index's float multiply and ring_sweep_now's
 * int64 division were equally fatal.
 *
 * The angle crosses the boundary as a TABLE INDEX, already resolved by the
 * render task, so the ISR never sees a float at all. */
int32_t pending_ti     = 0;    /* trig table index, written by the task */
int32_t pending_sweep  = -1;
int32_t pending_opa    = 0;
int32_t pending_rise   = 0;

extern "C" void Vinyl_Record_PrepareFrame(float angle_deg)
{
    if (!ready) return;
    current_angle = angle_deg;

    /* All the float and unbounded work, in task context where it is safe. */
    xfade_step();
    meta_tick();

    pending_ti    = trig_index(angle_deg);
    pending_sweep = ring_sweep_now();
    pending_opa   = meta_opa;
    pending_rise  = meta_rise;
}

/* ISR-SAFE. No floats, no division, no calls that could block or allocate.
 *
 * Every band composited between this VSYNC and the next must see the same
 * values, which is why they are latched here rather than sampled per band -
 * a mid-frame change shears the disc where two bands meet. */
extern "C" IRAM_ATTR void Vinyl_Record_BeginFrame(float angle_deg)
{
    (void)angle_deg;              /* the angle arrives via pending_ti now */
    if (!ready) return;

    frame_xs    = trig_cos[pending_ti];
    frame_ys    = trig_sin[pending_ti];
    frame_opa   = pending_opa;
    frame_rise  = pending_rise;
    frame_sweep = pending_sweep;

    /* frame_sweep_dx/dy are gone. They held the sweep boundary as a direction
     * vector, which needed sinf/cosf here; the ring's pixels now carry their
     * own precomputed angle (see build_ring_geom) and compare against
     * frame_sweep directly, so the vector is not needed at all. */
}

extern "C" IRAM_ATTR void Vinyl_Record_FillBand(uint16_t *dst, int y0, int rows)
{
    if (!ready) return;

    const uint16_t *const src = (const uint16_t *)src_sprite->getBuffer();
    if (src == nullptr) return;

    const int c = VINYL_RECORD_D / 2;
    /* Padded source: centre and stride both include the margin. */
    const int32_t half_src = (VINYL_RECORD_SRC_D << 16) / 2 + (SRC_MARGIN << 16);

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

        /* Rotated art, bilinear — the same sampler the framebuffer path uses.
         * Bounds-check-free for the same reason (SRC_MARGIN), which matters
         * doubly here: this is the hard-real-time path and a per-pixel branch
         * is work it cannot afford. */
        for (int x = x0; x <= x1; x++, u += frame_xs, v -= frame_ys) {
            const uint16_t *p = src + ((uint32_t)v >> 16) * SRC_STRIDE +
                                      ((uint32_t)u >> 16);
            out[x] = bilinear_pairs(load_pair(p), load_pair(p + SRC_STRIDE),
                                    ((uint32_t)u >> 12) & 0x0F,
                                    ((uint32_t)v >> 12) & 0x0F);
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
        /* No spindle hole here either - the two paths must agree. */

        /* Needed by the ring block further down. */
        const int32_t dy2 = dy * dy;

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
                        /* Whole turns: frame_sweep carries RING_SUB_BITS of
                         * fraction now (see ring_sweep_now), and this half-turn
                         * test is against the 0..4096 scale. */
                        const bool elapsed = ((frame_sweep >> RING_SUB_BITS) <= 2048)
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

extern "C" bool Vinyl_Record_MetaAnimating(void)
{
    /* IN and OUT only - HOLD is a static 4 second dwell during which nothing
     * moves, so pacing it faster would burn frames for no visible benefit.
     *
     * The render loop uses this to drop its frame-period floor while the
     * overlay is actually in motion. See FRAME_PERIOD_MIN_US in main.c for why
     * that floor exists and why suspending it here is safe. */
    return meta_phase == META_IN || meta_phase == META_OUT;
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

    /* DEBUG level: this fires on every position update (~4 Hz) and the console
     * is USB-CDC, which blocks. It runs on core 0 so it does not stall the
     * render task, but it is still noise and still costs bandwidth. Raise the
     * log level to see it when diagnosing the ring. */
    ESP_LOGD(REC_TAG, "pos: in=%lu proj=%lu d=%ld age=%lums play=%d %s",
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
    const int32_t half_src = (VINYL_RECORD_SRC_D << 16) / 2 + (SRC_MARGIN << 16);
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
            if (ux < (uint32_t)SRC_STRIDE && uy < (uint32_t)SRC_STRIDE) {
                const uint16_t p = src[uy * SRC_STRIDE + ux];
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
