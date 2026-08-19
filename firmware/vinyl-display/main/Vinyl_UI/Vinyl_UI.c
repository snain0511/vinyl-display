#include "Vinyl_UI.h"
#include "Vinyl_Record.h"
#include "Vinyl_Text.h"
#include "Vinyl_Boot.h"

#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *VINYL_TAG = "Vinyl";

/* Palette. Only the two the art bake still uses — the text and ring colours
 * moved into Vinyl_Record.cpp with the code that draws them (TEXT_COL_TITLE,
 * TEXT_COL_ARTIST, RING_OPA_*), so there is one definition per colour rather
 * than an LVGL style and a compositor constant that can drift apart. */
#define COL_BG          lv_color_black()
#define COL_VINYL       lv_color_hex(0x101012)   /* not pure black: reads as a disc, not a hole */

/* Treatment strengths, as 0-255 alphas applied when baking.
 *
 * Tuned against hardware: the first pass on the panel had grooves at ~24% which
 * read as the dominant element rather than surface texture. On a real record
 * the grooves are barely visible except where light catches them. */
/* Vignette constants moved to Vinyl_Record.cpp (VIG_START_FRAC, VIG_RIM_KEEP)
 * along with the code that applies them. */

/**********************
 *  STATIC VARIABLES
 **********************/
static lv_obj_t *scr;
static lv_obj_t *disc;            /* transparent: parent for the art source */
static lv_obj_t *art_canvas;      /* off-screen source the record is baked from */
static lv_obj_t *sheen;           /* fixed highlight, must NOT rotate */

/* No meta_layer, labels, or arc. Everything that puts pixels on the panel is
 * composited by the record — see the overlay comment further down. LVGL keeps
 * only the hidden art canvas it bakes the disc source from. */

static bool          spin_running;
static vinyl_cmd_cb_t cmd_cb;

/* PSRAM-backed canvas for the disc art. Allocated once at init and reused for
 * every track, so a track change never hits the allocator. */
static lv_color_t *art_buf;
static bool        have_art;


/* Incremental round-mask pass: which row the band walker has reached. */
static lv_timer_t *bake_timer;
static int         bake_y;

/* The scrim's alpha buffer is gone: the record draws that ramp now, in the same
 * pass as the disc, so there is no second renderer to seam against. */

/* The rotated artwork beneath that gradient, refreshed from the record while
 * the overlay is up so the scrim's alpha has something real to blend against. */

/* The Bayer matrix lives in Vinyl_Record.cpp now, with the two gradients that
 * use it — the vignette and the text scrim are both composited by the record. */

/* Last-applied state, so setters can diff and avoid needless invalidation. */
static vinyl_track_t last_track;

/* Gesture tracking. LVGL gives us press/release points on the screen object. */
static lv_point_t press_point;

/**********************
 *  STATIC PROTOTYPES
 **********************/
static void screen_event_cb(lv_event_t *e);
static void build_disc(void);
static void bake_band(int y_start, int y_end);
static void bake_start(void);
static void fill_placeholder(void);
static void meta_set_shown(bool shown);

/**********************
 *   STATIC FUNCTIONS
 **********************/

/* Rotation is no longer driven from here at all.
 *
 * Every LVGL-side approach was ruled out on hardware: lv_img_set_angle
 * resamples the full 480 px bitmap through the widget pipeline each frame
 * (PSRAM-bandwidth bound, visibly jagged), and the pre-rendered frame cache was
 * smooth but quantised to whatever fits in RAM — 72 frames is 5-degree steps,
 * and 360 frames does not fit by an order of magnitude.
 *
 * Vinyl_Record.cpp now rotates at an arbitrary float angle via LovyanGFX and
 * pushes straight to the panel from its own task. This file keeps only the
 * play/pause state that task reads (Vinyl_UI_IsPlaying). */

/* Per-radius KEEP factor (16-bit, 65535 = untouched), computed once at init.
 * Indexed at QUARTER-pixel radius resolution: an integer-radius table
 * quantised the gradient into whole-pixel rings before dithering could help.
 * 16 bits because an 8-bit factor re-quantised the ramp to 256 levels before
 * the dither ran — the factor must be finer than anything the dither hides. */
/* The vignette curve and its LUT now live in Vinyl_Record.cpp, next to the
 * pixels they act on. No grooves anywhere: every strength tried on hardware
 * read as concentric ring artifacts over the art rather than as vinyl
 * texture — the vignette and the spin carry the record identity on their own. */

/* Mask one horizontal band of the art buffer to the disc circle.
 *
 * This used to bake the vignette here too, per pixel, with an 8-iteration
 * Newton sqrt for the radius. The vignette has moved into the record (see
 * Vinyl_Record_SetArt): it is radially symmetric, so it does not rotate with
 * the artwork, and applying it there keeps it exact at any source resolution.
 * Baking it into this buffer also meant it had to survive the resample down to
 * the record's source sprite, and it silently did not — the vignette vanished
 * entirely once LVGL stopped drawing the disc.
 *
 * What is left is the round mask: blacking the corners so the square buffer
 * reads as a disc. That needs r2 only, never r, so the sqrt is gone and each
 * row is two span fills instead of 480 per-pixel tests.
 *
 * Still split into bands by the caller's lv_timer: the buffer is 460 KB in
 * PSRAM, and doing it in one go at a track change is a visible stall exactly
 * when the UI should look smoothest. */
static void bake_band(int y_start, int y_end)
{
    if (art_buf == NULL) return;

    const int c = VINYL_ART_D / 2;
    const int r2_outer = c * c;

    if (y_end > VINYL_ART_D) y_end = VINYL_ART_D;

    for (int y = y_start; y < y_end; y++) {
        const int dy = y - c;
        const int dy2 = dy * dy;
        lv_color_t *row = &art_buf[(size_t)y * VINYL_ART_D];

        /* Half-width of the disc on this row; everything outside is corner. */
        int half = 0;
        if (dy2 < r2_outer) half = (int)sqrtf((float)(r2_outer - dy2));

        const int lo = c - half;          /* first pixel inside the disc */
        const int hi = c + half;          /* last pixel inside the disc */

        for (int x = 0; x < lo && x < VINYL_ART_D; x++) row[x] = COL_BG;
        for (int x = hi + 1; x < VINYL_ART_D; x++)      row[x] = COL_BG;
    }
}

/* Incremental bake driver. Walks the disc in bands from an lv_timer so the
 * treatment never blocks a frame; the canvas is invalidated once at the end.
 *
 * 16 rows at a 5 ms period, not 40 rows every cycle: a period-0 timer runs on
 * every single lv_timer_handler pass, so the bake was consuming the cycles the
 * metadata fade needed and the animation visibly stuttered. Smaller slices with
 * a real gap leave the animator room. Total bake time is similar; it just no
 * longer monopolises the loop. */
/* 48 rows per slice: the mask is now two span fills per row rather than a
 * per-pixel test with a Newton sqrt, so a slice is cheap and 10 of them finish
 * the disc. The period stays well clear of the render task's 20 ms frame
 * budget — the bake shares core 0 with LVGL, and both compete with the record
 * for the PSRAM bus. */
#define BAKE_BAND_H     48
#define BAKE_PERIOD_MS  8

static void bake_timer_cb(lv_timer_t *t)
{
    LV_UNUSED(t);
    bake_band(bake_y, bake_y + BAKE_BAND_H);
    bake_y += BAKE_BAND_H;

    if (bake_y >= VINYL_ART_D) {
        lv_timer_del(bake_timer);
        bake_timer = NULL;
        /* No lv_obj_invalidate here. The canvas is a SOURCE buffer that is
         * never shown — the record draws the disc — and invalidating it still
         * made LVGL repaint that screen region and flush it, measured at
         * 42 spans / ~370 us every time the art changed. With no visible
         * widgets left, the only thing those flushes could do is stamp pixels
         * over the record's artwork. */
        /* Treated art is final — hand it to the LovyanGFX record, which does
         * the rotation live.
         *
         * Resampled from the treated 480 px buffer down to the record's source
         * size. This runs AFTER the vignette bake, so the treatment is carried
         * into the record rather than lost — the earlier version sampled art
         * that had not been treated yet, which is why the vignette vanished
         * once LVGL stopped drawing the disc.
         *
         * Box filter over the source rectangle each destination pixel covers.
         * 480/360 is 4:3, so the footprint is 1 or 2 samples per axis and the
         * bounds have to be computed rather than assumed — the previous 2x
         * version hard-coded a 2x2 block and only worked at exactly 240. */
        if (Vinyl_Record_Ready()) {
            static uint16_t *small;
            if (small == NULL) {
                small = heap_caps_malloc(
                    (size_t)VINYL_RECORD_SRC_D * VINYL_RECORD_SRC_D * 2,
                    MALLOC_CAP_SPIRAM);
            }
            if (small != NULL) {
                for (int y = 0; y < VINYL_RECORD_SRC_D; y++) {
                    const int sy0 = (y * VINYL_ART_D) / VINYL_RECORD_SRC_D;
                    int sy1 = ((y + 1) * VINYL_ART_D + VINYL_RECORD_SRC_D - 1)
                              / VINYL_RECORD_SRC_D;
                    if (sy1 > VINYL_ART_D) sy1 = VINYL_ART_D;

                    for (int x = 0; x < VINYL_RECORD_SRC_D; x++) {
                        const int sx0 = (x * VINYL_ART_D) / VINYL_RECORD_SRC_D;
                        int sx1 = ((x + 1) * VINYL_ART_D + VINYL_RECORD_SRC_D - 1)
                                  / VINYL_RECORD_SRC_D;
                        if (sx1 > VINYL_ART_D) sx1 = VINYL_ART_D;

                        uint32_t rr = 0, gg = 0, bb = 0, n = 0;
                        for (int sy = sy0; sy < sy1; sy++) {
                            const lv_color_t *row = &art_buf[(size_t)sy * VINYL_ART_D];
                            for (int sx = sx0; sx < sx1; sx++) {
                                const uint16_t c = row[sx].full;
                                rr += (c >> 11) & 0x1F;
                                gg += (c >> 5)  & 0x3F;
                                bb +=  c        & 0x1F;
                                n++;
                            }
                        }
                        if (n == 0) n = 1;
                        small[y * VINYL_RECORD_SRC_D + x] =
                            (uint16_t)(((rr / n) << 11) | ((gg / n) << 5) | (bb / n));
                    }
                }
                Vinyl_Record_SetArt(small);
            }
        }
        /* Fade the finished disc back up — the art swap is hidden behind this,
         * so a track change reads as a dissolve rather than a cut. */
    }
}

static void bake_start(void)
{
    if (art_buf == NULL) return;
    /* Cancel any bake still in flight. Without this a fast track change leaves
     * the previous walker running and the two passes compound their darkening
     * over the same pixels. */
    if (bake_timer) {
        lv_timer_del(bake_timer);
        bake_timer = NULL;
    }
    bake_y = 0;
    bake_timer = lv_timer_create(bake_timer_cb, BAKE_PERIOD_MS, NULL);
}

/* The art crossfade (art_fade_to / art_begin_transition / art_staged_ready_cb)
 * and the art_staging buffer are gone.
 *
 * They animated art_canvas's opacity, and art_canvas has been LV_OBJ_FLAG_HIDDEN
 * ever since the record took over drawing the disc — so the whole sequence
 * cost LVGL an animation and a 460 KB copy per track change while changing
 * nothing on screen, and gated the metadata reveal behind 260+320 ms of it.
 *
 * The disc's own crossfade now lives in Vinyl_Record_SetArt, which is the code
 * that actually puts pixels on the panel. */

static void fill_placeholder(void)
{
    if (art_buf == NULL) return;
    /* Fill the buffer directly rather than via lv_canvas_fill_bg: the bake
     * writes this buffer directly too, and mixing the two paths meant the fill
     * did not reliably land underneath the treatment. */
    for (size_t i = 0; i < VINYL_ART_PX; i++) {
        art_buf[i] = COL_VINYL;
    }
    bake_start();
    have_art = false;
}

static void build_disc(void)
{
    disc = lv_obj_create(scr);
    lv_obj_remove_style_all(disc);
    lv_obj_set_size(disc, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(disc);
    lv_obj_clear_flag(disc, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(disc, COL_VINYL, 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);

    /* LVGL 8.2 rotates about the object's own centre and has no pivot property,
     * which is exactly what a centred disc wants — nothing to set. */

    art_buf = heap_caps_malloc(VINYL_ART_BYTES, MALLOC_CAP_SPIRAM);
    if (art_buf == NULL) {
        /* Without the canvas there is no disc to build. Everything downstream
         * assumes art_canvas exists — the spin animation, the bake, the fades —
         * so bail out completely rather than leaving half a UI to dereference
         * null later. The panel keeps the plain background and the log says why. */
        ESP_LOGE(VINYL_TAG, "no PSRAM for %u B disc canvas — disc disabled",
                 (unsigned)VINYL_ART_BYTES);
        return;
    }
    ESP_LOGI(VINYL_TAG, "disc canvas: %u B in PSRAM", (unsigned)VINYL_ART_BYTES);

    /* No staging buffer: the crossfade that needed it animated a hidden object.
     * The record does the visible one now, and saves 460 KB of PSRAM. */

    art_canvas = lv_canvas_create(disc);
    lv_canvas_set_buffer(art_canvas, art_buf, VINYL_ART_D, VINYL_ART_D,
                         LV_IMG_CF_TRUE_COLOR);
    lv_obj_center(art_canvas);
    lv_img_set_pivot(art_canvas, VINYL_ART_D / 2, VINYL_ART_D / 2);

    /* The canvas is now only the SOURCE the record is rendered from — it is
     * never shown. What the user sees is drawn by Vinyl_Record.cpp, straight to
     * the panel, at a continuous float angle. */
    lv_obj_add_flag(art_canvas, LV_OBJ_FLAG_HIDDEN);

    /* The disc container itself no longer paints anything either. The record
     * sprite is opaque across the full 480 px circle and is pushed 60 times a
     * second, so any LVGL fill here would be invisible at best and a source of
     * flicker at worst — LVGL would keep re-flushing pixels the render task
     * immediately overwrites. Ring and metadata are the only widgets left with
     * pixels of their own. */
    lv_obj_set_style_bg_opa(disc, LV_OPA_TRANSP, 0);

    fill_placeholder();

    /* Fixed diagonal highlight. Sits on the screen, above the disc but below the
     * spindle, so the art turns underneath it and the disc reads as a physical
     * object catching light. One object, not a per-frame cost. */
    sheen = lv_obj_create(scr);
    lv_obj_remove_style_all(sheen);
    lv_obj_set_size(sheen, VINYL_DISC_D, VINYL_DISC_D);
    lv_obj_center(sheen);
    lv_obj_clear_flag(sheen, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(sheen, LV_RADIUS_CIRCLE, 0);
    /* Disabled. The mockup's sheen was a directional gradient fading to
     * transparent, which LVGL 8.2 cannot express — flattened to a uniform white
     * fill it just hazed the whole disc and washed the album art out on
     * hardware. Better none than a bad approximation; revisit if the project
     * ever moves to LVGL 9, where gradients carry per-stop alpha. */
    lv_obj_set_style_bg_opa(sheen, LV_OPA_TRANSP, 0);

    /* Spindle is composited into the record sprite (Vinyl_Record_Draw), not
     * drawn here. As an LVGL object it sat over the disc and was overwritten by
     * the record push on every frame, so it would have flickered at the render
     * task's rate. Geometry lives in VINYL_SPINDLE_HOLE_D. */
}

/* The progress ring is drawn by the record now — see Vinyl_Record_SetProgress.
 *
 * As an LVGL arc it had exactly the same race as the text: the record repaints
 * every disc row ~34 times a second and LVGL repainted the arc only when its
 * value changed. It looked correct only because it sat at the rim, where the
 * push happened not to reach — which stopped being true once the disc was drawn
 * full-bleed. Rather than wait for that to resurface as a third symptom, the
 * ring moved to the compositor with the rest of the overlay.
 *
 * lv_arc_set_value also invalidated the full 480x480 bounding box on every
 * position update, forcing a redraw and a flush that contended with the record
 * through the panel mutex — measured as frame times swinging 21 -> 43 ms while
 * the render stages themselves stayed flat. That cost is gone with the widget. */

/* The metadata overlay has no LVGL objects at all.
 *
 * Scrim, both text lines and the progress ring are composited by the record —
 * see the block comment on Vinyl_Record_ShowMeta. LVGL's remaining job is to
 * rasterise glyphs into an alpha mask on a track change (Vinyl_Text_Set), which
 * is layout and font work, not drawing.
 *
 * Why the widgets could not stay: LVGL's model is that what it draws persists
 * until invalidated; the record's is that it owns every pixel every frame. On
 * one write-only framebuffer those cannot both hold. Reserving the text rows
 * for LVGL was tried and split the disc between two renderers that disagreed on
 * the rotation angle, leaving a hard seam with misaligned artwork below it.
 * Hiding LVGL's untouched pixels behind a chroma key was tried and traded the
 * black boxes for a purple halo. Both are patches over the same root cause, and
 * single ownership is the only thing that removes it.
 *
 * What is lost with lv_label: LV_LABEL_LONG_SCROLL_CIRCULAR. Long titles clip
 * at 330 px rather than scrolling. The mockup sets a fixed width and lets the
 * text sit, so this matches the approved design — but it is a real behaviour
 * change from what was on the panel, and a scrolling title would now have to be
 * an x-offset driven by the compositor. */

/* The reveal is no longer an lv_anim.
 *
 * There were three animations here — opacity on the labels, translate_y on the
 * labels, and the scrim's opacity poked through to the record — and keeping
 * them in step was structural guesswork: LVGL advanced two of them inside
 * lv_timer_handler on core 0 while the record sampled the third whenever its
 * frame happened to land. The mockup animates `.meta`, ONE parent carrying both
 * the scrim and the words, so they are guaranteed to share an opacity at every
 * instant. Three separate ramps can only approximate that.
 *
 * Vinyl_Record.cpp now runs the whole thing as a state machine clocked off
 * esp_timer, applying one opacity and one rise to both layers in the same pass.
 * That makes "they fade as one block" true by construction rather than by
 * tuning, and it keeps the timing steady under LVGL load — the same reason the
 * rotation angle already came off the wall clock.
 *
 * The dwell also moved: the record holds for VINYL_META_HOLD_MS and fades
 * itself out, so there is no lv_timer to cancel and no ready-callback to race
 * a new reveal. */

static void meta_set_shown(bool shown)
{
    Vinyl_Record_ShowMeta(shown);
}

/* Tap reveals the track name; horizontal swipe asks the PC to change track.
 * The display never changes track itself — it sends the command and waits to be
 * told what is playing, so the panel can never disagree with the PC. */
static void screen_event_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) return;

    if (code == LV_EVENT_PRESSED) {
        lv_indev_get_point(indev, &press_point);
        return;
    }
    if (code != LV_EVENT_RELEASED) return;

    lv_point_t up;
    lv_indev_get_point(indev, &up);
    const lv_coord_t dx = up.x - press_point.x;
    const lv_coord_t dy = up.y - press_point.y;
    const lv_coord_t adx = LV_ABS(dx);
    const lv_coord_t ady = LV_ABS(dy);

    /* Horizontal intent only: ignore drags that are mostly vertical.
     *
     * DIRECTION: swipe RIGHT (dx > 0) = NEXT, swipe LEFT = PREVIOUS.
     *
     * This is a deliberate reversal of what was here. The old mapping sent
     * PREV on a rightward swipe, on the "carousel" model where dragging right
     * pulls the previous item into view. The requested behaviour - and the
     * more common one on music players, where a swipe is a fling in the
     * direction of travel rather than a drag of a filmstrip - is the opposite.
     *
     * Also requires the gesture to be reasonably horizontal (adx > 2x ady, not
     * merely adx > ady), so a diagonal drag toward the rim of a ROUND display
     * does not register as a skip. On a circular panel there is no edge to
     * brace a finger against, and shallow diagonals were the common accidental
     * trigger. */
    /* Gesture telemetry. Cheap, on core 0, and only on a release - this is the
     * only way to tell "the gesture never reached the handler" (a touch/indev
     * problem) from "it arrived but missed the threshold" (a tuning problem),
     * and those need completely different fixes. */
    ESP_LOGI(VINYL_TAG, "gesture: dx=%d dy=%d (min %d)",
             (int)dx, (int)dy, VINYL_SWIPE_MIN_PX);

    if (adx > VINYL_SWIPE_MIN_PX && adx > ady * 2) {
        if (cmd_cb) cmd_cb(dx > 0 ? VINYL_CMD_NEXT : VINYL_CMD_PREV);
        return;
    }

    /* Vertical swipe toggles the ring diagnostics.
     *
     * On the panel rather than in the serial log because that is where the bug
     * is: the interesting quantity is what the ring is DRAWING versus what the
     * PC last reported, and those two numbers are only meaningful side by side
     * at the moment the arc looks wrong. A gesture keeps it reachable without a
     * rebuild when the fault shows up. */
    if (ady > VINYL_SWIPE_MIN_PX && ady > adx * 2) {
        Vinyl_Record_SetRingDebug(!Vinyl_Record_GetRingDebug());
        return;
    }
    if (adx < VINYL_TAP_MAX_PX && ady < VINYL_TAP_MAX_PX) {
        /* Tapping while the name is up dismisses it, so metadata is never stuck
         * waiting out its dwell. The record owns the phase, so it is also the
         * thing that knows whether anything is currently visible. */
        if (Vinyl_Record_MetaVisible()) {
            meta_set_shown(false);
        } else {
            Vinyl_UI_RevealMetadata();
        }
    }
}

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

void Vinyl_UI_Init(void)
{
    scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* LVGL has nothing left to draw on this panel.
     *
     * Every visible element — disc, vignette, scrim, both text lines, progress
     * ring — is composited by the record and pushed as one finished image. The
     * only LVGL object still alive is the hidden canvas that the album art is
     * baked into, which is a source buffer, not something that is shown.
     *
     * That retires the chroma key. It existed because LVGL's flush hands back
     * whole rectangles including pixels it never painted, so a redraw over the
     * disc stamped the screen's background across the record's artwork; the key
     * marked "not drawn" so the flush could skip those runs. It half-worked and
     * cost two distinct bugs — a green wash from lv_color_hex being handed an
     * RGB565 pattern where it wanted RGB888, then a purple halo in the corners
     * between the disc circle and the square panel edge, which the record never
     * writes and the flush therefore never corrected. With no widgets over the
     * disc there is nothing to skip and no key to get wrong.
     *
     * The screen stays transparent so LVGL's flush is never invoked for it. */
    lv_obj_set_style_bg_opa(scr, LV_OPA_TRANSP, 0);

    build_disc();

    /* The whole panel is the touch target. */
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, screen_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, screen_event_cb, LV_EVENT_RELEASED, NULL);

    /* build_disc() returns early if PSRAM could not supply the canvas; without
     * it there is no art source to bake into, and every path below would deref
     * null. The ring and metadata are already built and stay usable. */
    if (art_canvas == NULL) {
        ESP_LOGE(VINYL_TAG, "disc unavailable — UI running without artwork");
        return;
    }

    /* Paused by default — nothing is playing yet. The render task owns the
     * angle; this flag is the only thing gating it. */
    spin_running = false;

    memset(&last_track, 0, sizeof(last_track));

    ESP_LOGI(VINYL_TAG, "UI built: %dpx full-bleed disc, ring flush at r=%d",
             VINYL_DISC_D, VINYL_RING_R);
}

void Vinyl_UI_SetCommandHandler(vinyl_cmd_cb_t cb)
{
    cmd_cb = cb;
}

void Vinyl_UI_RevealMetadata(void)
{
    /* No dwell timer here any more. The record holds the overlay for
     * VINYL_META_HOLD_MS and fades it out itself, which removes the lv_timer
     * that a second reveal used to have to cancel — and with it a race where a
     * track change arriving mid-fade inherited the previous track's remaining
     * dwell instead of getting a full one. */
    meta_set_shown(true);
}

void Vinyl_UI_SetPlaying(bool playing)
{
    last_track.playing = playing;

    /* Just a flag now. The render task polls Vinyl_UI_IsPlaying() and advances
     * its own angle off the wall clock, so pausing simply stops the angle
     * advancing — the record halts exactly where it is, and resuming continues
     * from there with no snap back to zero. */
    spin_running = playing;

    /* The ring interpolates its position between updates, so it needs the same
     * flag: without it a pause would keep sweeping the arc forward off the wall
     * clock while the track sat still. */
    Vinyl_Record_SetPlaying(playing);
}

bool Vinyl_UI_IsPlaying(void)
{
    return spin_running;
}

void Vinyl_UI_SetPosition(uint32_t position_ms, uint32_t duration_ms)
{
    last_track.position_ms = position_ms;
    last_track.duration_ms = duration_ms;

    /* Straight to the record, un-reduced.
     *
     * Handing over the raw position rather than a permille is what lets the
     * record interpolate: SMTC reports about once a second, and a ring redrawn
     * only on those reports ticks in visible steps instead of sweeping. The
     * record advances it off esp_timer between updates and re-anchors here.
     *
     * No change-detection either. This is three stores the compositor reads
     * once per frame, not a widget invalidation — the old lv_arc_set_value
     * forced a full 480x480 redraw and a flush that contended with the record
     * through the panel mutex, which is why the value had to be diffed first. */
    Vinyl_Record_SetPosition(position_ms, duration_ms);
}

void Vinyl_UI_SetTrack(const vinyl_track_t *track)
{
    if (track == NULL) return;

    bool changed = false;
    bool title_changed = false;

    if (strncmp(track->title, last_track.title, sizeof(last_track.title)) != 0) {
        title_changed = true;
        strncpy(last_track.title, track->title, sizeof(last_track.title) - 1);
        last_track.title[sizeof(last_track.title) - 1] = '\0';
        changed = true;
    }

    if (strncmp(track->artist, last_track.artist, sizeof(last_track.artist)) != 0) {
        strncpy(last_track.artist, track->artist, sizeof(last_track.artist) - 1);
        last_track.artist[sizeof(last_track.artist) - 1] = '\0';
        changed = true;
    }

    /* Rasterise both lines together, once, only when something actually
     * changed. This is the whole of LVGL's remaining involvement in the
     * overlay: it lays out and renders glyphs into an alpha mask, and the
     * record blends that mask every frame. Doing it here — on the LVGL thread,
     * at a track change — keeps the font engine off the render path entirely. */
    if (changed) {
        Vinyl_Text_Set(last_track.title, last_track.artist);
    }

    /* A new title or artist means the ring must jump, not drift.
     *
     * SetPosition deliberately absorbs small disagreements so the ~1 Hz
     * heartbeat cannot make the arc twitch, and it only re-anchors hard when
     * the duration changes. Two tracks of the same length therefore left the
     * ring interpolating from the PREVIOUS track's anchor, stranding it far
     * ahead of or behind the new song. */
    /* Only a TITLE change, not any metadata change.
     *
     * Keying this off `changed` meant an artist string arriving slightly
     * differently — which happens on heartbeat frames and when SMTC swaps
     * between Artist and AlbumArtist — was treated as a new track and slammed
     * the ring back to whatever position that frame carried. That is a second,
     * independent source of the ring jumping mid-song. */
    if (title_changed) {
        Vinyl_Record_ResetPosition(track->position_ms, track->duration_ms);
    }

    Vinyl_UI_SetPosition(track->position_ms, track->duration_ms);
    Vinyl_UI_SetPlaying(track->playing);

    /* A new title or artist is a track change: show the name, then clear.
     *
     * Revealed immediately, not deferred behind the art bake. The deferral
     * existed because the bake used to be an expensive per-pixel pass with a
     * Newton sqrt that starved the animator; it is now two span fills per row,
     * and waiting for it meant the track name appeared a beat after the track
     * changed — the metadata is the one thing that should feel instant. */
    if (changed) {
        Vinyl_UI_RevealMetadata();
    }
}

void Vinyl_UI_SetAlbumArt(const uint8_t *rgb565, size_t len)
{
    if (art_buf == NULL || rgb565 == NULL) return;

    /* JPEG or raw RGB565?
     *
     * The helper sends JPEG now because the raw frame is 200 KB and the link
     * measured ~26 KB/s, i.e. 7-19 s per cover; the same image as JPEG is
     * 15-30 KB. Detected by the SOI marker rather than by a header field so an
     * older helper sending raw bytes keeps working unchanged. */
    if (len >= 2 && rgb565[0] == 0xFF && rgb565[1] == 0xD8) {
        if (Vinyl_Record_Ready()) {
            if (Vinyl_Record_SetArtJpeg(rgb565, len)) {
                have_art = true;
                /* The JPEG branch is the live path - the helper has sent JPEG
                 * since the transport rework - so this is where the boot
                 * state machine normally learns that artwork exists. A failed
                 * decode deliberately does NOT signal: the previous cover is
                 * still on screen and the connecting state should persist. */
                Vinyl_Boot_SetArtReady(true);
            }
        }
        return;
    }

    if (len != VINYL_ART_BYTES) {
        ESP_LOGW(VINYL_TAG, "art size %u B, expected %u B — ignoring",
                 (unsigned)len, (unsigned)VINYL_ART_BYTES);
        return;
    }

    /* Straight to the record. No canvas, no round mask, no downsample.
     *
     * The helper now sends art at exactly VINYL_RECORD_SRC_D, the size the
     * rotation actually reads, so there is nothing left to resample here. That
     * removes the worst quality loss in the whole path: the art used to arrive
     * at 480 px already dithered to RGB565, and this function box-filtered it
     * down to the source size — averaging a Bayer dither pattern, which turns
     * carefully placed noise into mud — after which the vignette bake dithered
     * it a second time.
     *
     * The round mask went with it. It existed to black the corners of a square
     * canvas that was displayed as a disc; the record clips to the inscribed
     * circle per row from its own span table, so the corners are never read. */
    if (Vinyl_Record_Ready()) {
        Vinyl_Record_SetArt((const uint16_t *)rgb565);
        have_art = true;
        /* Real artwork, off the wire - not the placeholder disc. This is the
         * signal the boot state machine waits on, and it is reported here
         * rather than inside the record precisely because the record cannot
         * tell the two apart. */
        Vinyl_Boot_SetArtReady(true);
    }
    return;

    /* The PC sends exactly the canvas format (RGB565 LE, LV_COLOR_DEPTH 16), so
     * this is a straight copy — no per-pixel conversion, per decision #3.
     *
     * Straight into art_buf and straight into the bake. The staging buffer and
     * its crossfade are gone: they animated art_canvas, which has been HIDDEN
     * since the record took over drawing the disc, so the fades cost LVGL work
     * every track change and changed nothing on screen — while delaying the
     * metadata reveal behind 320 ms of fade plus the whole bake.
     *
     * The visible crossfade now belongs to the record (Vinyl_Record_SetArt),
     * which is what actually draws the disc. */
    memcpy(art_buf, rgb565, VINYL_ART_BYTES);
    have_art = true;
    bake_start();
}

void Vinyl_UI_ClearAlbumArt(void)
{
    if (art_buf == NULL || !have_art) return;
    fill_placeholder();          /* plain black record, then the round mask */
}
