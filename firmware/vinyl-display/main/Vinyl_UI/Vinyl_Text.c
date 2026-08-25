/* Metadata text rasterised to an 8-bit alpha mask. See Vinyl_Text.h for why.
 *
 * This talks to LVGL's font engine directly rather than going through a label
 * or a canvas. Two reasons:
 *
 *   - A canvas would need a temporary RGB565 buffer (480x54 = 51 KB) allocated
 *     at every track change, then luminance re-derived per pixel to recover the
 *     coverage the font engine already had. Round trip through colour for no
 *     gain.
 *   - lv_font_get_glyph_bitmap returns exactly what is wanted: per-pixel
 *     coverage. For a 4 bpp font that is a nibble per pixel, for 8 bpp a byte.
 *     Both are alpha; neither needs interpretation.
 *
 * What is given up is LVGL's bidi and text-shaping. This UI renders track
 * titles in Montserrat, which is the same thing lv_label was doing — the layout
 * here (measure, centre, advance) is the same arithmetic lv_label performs for
 * a single-line centred label. */

#include "Vinyl_Text.h"
#include "Vinyl_UI.h"

#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "Vinyl_Record.h"
#include <math.h>

static const char *TEXT_TAG = "VinylText";

/* Double-buffered, so a track change never shows a half-rasterised mask.
 *
 * The render task reads this from core 1 while the LVGL thread rewrites it on
 * core 0. Rasterising in place would let a frame land mid-write and composite
 * half of the old title with half of the new. Instead the idle buffer is filled
 * and then published by a single pointer store, which is atomic on this
 * architecture for an aligned word — the reader sees one complete mask or the
 * other, never a mix. */
static vinyl_text_mask_t masks[2];
static uint8_t          *mask_px[2];
static int               write_idx;

/* Published mask. volatile because the render task polls it from another core
 * and must not have the read hoisted out of its frame loop. */
static vinyl_text_mask_t *volatile live;

/* Empty mask handed out before anything has been rasterised, so the compositor
 * never has to null-check. */
static vinyl_text_mask_t empty_mask;

bool Vinyl_Text_Init(void)
{
    const size_t bytes = (size_t)VINYL_TEXT_W * VINYL_TEXT_H;

    /* Internal SRAM if it fits, but NOT at the expense of the art source.
     *
     * This is read on every composited frame while the overlay is up, so
     * internal is worth having — PSRAM reads here contend with the record's
     * source reads on the same bus, which is the contention that cost ~11 FPS
     * when the art source itself moved out of internal RAM.
     *
     * But the budget is tight and the priorities are known: esp_wifi_init needs
     * ~110 KB internal and aborts below it (measured twice), and the 115 KB art
     * source is the single biggest win in the whole render path. Two mask
     * buffers are ~84 KB, which does not fit alongside both. So the masks ask
     * for internal only while a healthy reserve remains and fall back to PSRAM
     * otherwise — a mask in PSRAM costs a few hundred microseconds a frame; a
     * source in PSRAM costs ~16 ms, and WiFi not starting costs everything.
     *
     * Init order matters: this runs after Vinyl_Record_Init (which has already
     * taken the source) and before LVGL_Init and WiFi, so what is free here is
     * genuinely spare. */
    /* PSRAM, deliberately — the masks lose the contest for internal SRAM.
     *
     * Two masks are ~84 KB, which is most of what is left after WiFi, and
     * taking it would push the rotation source back onto the external bus.
     * That trade is badly one-sided: the source is read four times per
     * destination pixel by the bilinear sampler (~180k pixels every frame, and
     * it measured 78 ms/frame from PSRAM against ~20 from internal), while the
     * masks are read only over the two text bands and only while the overlay is
     * actually up — a few thousand pixels, a few seconds at a time.
     *
     * Internal is still taken if it is genuinely spare, but only well clear of
     * what the source and WiFi need. */
    const size_t INTERNAL_RESERVE = 200 * 1024;

    for (int i = 0; i < 2; i++) {
        const size_t internal_total =
            heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

        mask_px[i] = NULL;
        if (internal_total > bytes + INTERNAL_RESERVE) {
            mask_px[i] = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (mask_px[i] == NULL) {
            mask_px[i] = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
            if (mask_px[i] == NULL) {
                ESP_LOGE(TEXT_TAG, "text mask alloc failed (%u B)", (unsigned)bytes);
                for (int j = 0; j < i; j++) {
                    heap_caps_free(mask_px[j]);
                    mask_px[j] = NULL;
                }
                return false;
            }
            ESP_LOGW(TEXT_TAG, "text mask %d in PSRAM (%u B internal free)",
                     i, (unsigned)internal_total);
        }
        memset(mask_px[i], 0, bytes);
        masks[i].alpha = mask_px[i];
        masks[i].ready = false;
        for (int y = 0; y < VINYL_TEXT_H; y++) {
            masks[i].row_x0[y] = 0;
            masks[i].row_x1[y] = -1;      /* empty */
        }
    }

    empty_mask.alpha = NULL;
    empty_mask.ready = false;
    for (int y = 0; y < VINYL_TEXT_H; y++) {
        empty_mask.row_x0[y] = 0;
        empty_mask.row_x1[y] = -1;
    }
    live = &empty_mask;

    ESP_LOGI(TEXT_TAG, "text masks: 2 x %u B (%dx%d, rows %d..%d)",
             (unsigned)bytes, VINYL_TEXT_W, VINYL_TEXT_H,
             VINYL_TEXT_Y0, VINYL_TEXT_Y0 + VINYL_TEXT_H - 1);
    return true;
}

/* Width of a UTF-8 string in the given font, in pixels.
 *
 * Mirrors what lv_txt_get_width does for a single line with no letter spacing:
 * sum of advance widths, which the font stores in 1/16 px (hence the >> 4). */
static int32_t text_width(const char *s, const lv_font_t *font)
{
    int32_t w = 0;
    uint32_t i = 0;
    while (s[i] != '\0') {
        uint32_t letter = _lv_txt_encoded_next(s, &i);
        uint32_t next_i = i;
        uint32_t next = _lv_txt_encoded_next(s, &next_i);
        w += lv_font_get_glyph_width(font, letter, next);
    }
    return w;
}

/* Blit one glyph into the mask at (pen_x, band_y).
 *
 * The font bitmap is coverage, but its packing depends on bpp: 1 bpp is a bit
 * per pixel, 4 bpp a nibble, 8 bpp a byte. Only 4 and 8 are reachable with the
 * Montserrat fonts this build enables, but 1 and 2 are handled so a font swap
 * cannot silently render garbage.
 *
 * Writes take the MAXIMUM of what is there and what is being drawn rather than
 * overwriting. Adjacent glyphs in a proportional font can overlap by a pixel at
 * their antialiased edges, and a plain store would let the second glyph's
 * transparent edge punch a hole in the first one's stem. */
/* Rotation about the panel centre, applied as each glyph pixel is written.
 *
 * See VINYL_ORIENT_DEG in Vinyl_Record.h. The text is laid out exactly as it
 * always was - centred, at the mockup's rows - and then the whole block is
 * turned about the disc centre on its way into the mask. Laying out first and
 * rotating second keeps kerning, centring and the clip width in the coordinate
 * system they were designed in; only the final placement changes.
 *
 * FORWARD MAPPING, and it needs the spread. Rotating a source pixel to a
 * destination leaves gaps - neighbouring sources can land on the same
 * destination and leave a hole beside it - so each source pixel is written to
 * the 2x2 destination block its rotated position falls in, weighted by the
 * fractional part. That is a scatter with bilinear weights, which fills the
 * gaps and antialiases the diagonal edges at the same time.
 *
 * The alternative - inverse mapping, walking destination pixels and sampling
 * the source - is the usual advice and is wrong here, because the destination
 * is the whole 480x480 disc and the source is a handful of small glyph boxes.
 * Inverse mapping would walk 230 K pixels to place a few thousand. Forward
 * mapping walks only the glyphs.
 *
 * At orientation 0 the rotation is the identity and the 2x2 spread collapses
 * to a single full-weight write, so the unrotated case is bit-identical to
 * what it was before. */
/* Which line raster_line is currently drawing, stamped into row_line by
 * mask_put. Set by raster_line around each call; see the row_line comment in
 * Vinyl_Text.h for why the compositor cannot work this out geometrically. */
static int8_t cur_line;

static float  orient_sin, orient_cos;
static bool   orient_ready;

static void orient_init(void)
{
    if (orient_ready) return;
    const float r = (float)VINYL_ORIENT_DEG * 3.14159265f / 180.0f;
    orient_sin = sinf(r);
    orient_cos = cosf(r);
    orient_ready = true;
}

/* Write one weighted alpha sample into the mask, taking the maximum and
 * extending the row span. Split out because the 2x2 spread calls it four
 * times and the span bookkeeping must happen for every one of them. */
static inline void mask_put(vinyl_text_mask_t *m, int x, int y, uint32_t a)
{
    if (a == 0) return;
    if (x < 0 || x >= VINYL_TEXT_W || y < 0 || y >= VINYL_TEXT_H) return;
    if (a > 255) a = 255;

    uint8_t *row = mask_px[write_idx] + (size_t)y * VINYL_TEXT_W;
    if ((uint8_t)a > row[x]) row[x] = (uint8_t)a;

    if (m->row_line[y] < 0) m->row_line[y] = cur_line;

    if (m->row_x1[y] < m->row_x0[y]) {            /* first pixel in this row */
        m->row_x0[y] = (int16_t)x;
        m->row_x1[y] = (int16_t)x;
    } else {
        if (x < m->row_x0[y]) m->row_x0[y] = (int16_t)x;
        if (x > m->row_x1[y]) m->row_x1[y] = (int16_t)x;
    }
}

static void blit_glyph(vinyl_text_mask_t *m, const lv_font_t *font,
                       uint32_t letter, uint32_t next, int pen_x, int base_y)
{
    lv_font_glyph_dsc_t dsc;
    if (!lv_font_get_glyph_dsc(font, &dsc, letter, next)) return;
    if (dsc.box_w == 0 || dsc.box_h == 0) return;

    const uint8_t *bmp = lv_font_get_glyph_bitmap(font, letter);
    if (bmp == NULL) return;

    orient_init();

    const int bpp = dsc.bpp;

    /* Glyph origin: box_h/ofs_y are relative to the baseline, y grows down. */
    const int gx0 = pen_x + dsc.ofs_x;
    const int gy0 = base_y - dsc.ofs_y - dsc.box_h;

    /* Rotate about the panel centre. The layout coordinates are panel
     * coordinates already (the mask is the full disc and VINYL_TEXT_Y0 is 0),
     * so the centre is simply the middle of the mask. */
    const float cx = (float)VINYL_TEXT_W * 0.5f;
    const float cy = (float)VINYL_TEXT_H * 0.5f;

    for (int gy = 0; gy < dsc.box_h; gy++) {
        for (int gx = 0; gx < dsc.box_w; gx++) {
            const uint32_t idx = (uint32_t)gy * dsc.box_w + gx;
            uint32_t a;
            switch (bpp) {
                case 8:
                    a = bmp[idx];
                    break;
                case 4:
                    a = (idx & 1) ? (bmp[idx >> 1] & 0x0F)
                                  : (bmp[idx >> 1] >> 4);
                    a = a * 17;                       /* 0..15 -> 0..255 */
                    break;
                case 2:
                    a = (bmp[idx >> 2] >> (6 - 2 * (idx & 3))) & 0x03;
                    a = a * 85;
                    break;
                default:  /* 1 bpp */
                    a = ((bmp[idx >> 3] >> (7 - (idx & 7))) & 1) ? 255 : 0;
                    break;
            }
            if (a == 0) continue;

            /* Unrotated panel position of this glyph pixel. */
            const float ux = (float)(gx0 + gx) - cx;
            const float uy = (float)(gy0 + gy) - cy;

            /* Clockwise by the orientation, so a positive angle carries the
             * bottom of the panel round towards the right - which is the
             * direction the block was observed to have moved. */
            const float rx = ux * orient_cos - uy * orient_sin + cx;
            const float ry = ux * orient_sin + uy * orient_cos + cy;

            const int   ix = (int)floorf(rx);
            const int   iy = (int)floorf(ry);
            const float fx = rx - (float)ix;
            const float fy = ry - (float)iy;

            /* Bilinear scatter into the 2x2 block. */
            const float w00 = (1.0f - fx) * (1.0f - fy);
            const float w10 =         fx  * (1.0f - fy);
            const float w01 = (1.0f - fx) *         fy;
            const float w11 =         fx  *         fy;

            mask_put(m, ix,     iy,     (uint32_t)((float)a * w00 + 0.5f));
            mask_put(m, ix + 1, iy,     (uint32_t)((float)a * w10 + 0.5f));
            mask_put(m, ix,     iy + 1, (uint32_t)((float)a * w01 + 0.5f));
            mask_put(m, ix + 1, iy + 1, (uint32_t)((float)a * w11 + 0.5f));
        }
    }
}

/* Rasterise one centred line. `top_y` is a PANEL row; the mask is offset from
 * VINYL_TEXT_Y0. Overlong strings are clipped at the width the labels used
 * (330 px) rather than scrolled — the scroll was an lv_label behaviour that
 * cannot survive the move to a static mask, and a clipped title reads better
 * than one that jitters under a 4-second dwell. */
static void raster_line(vinyl_text_mask_t *m, const char *s,
                        const lv_font_t *font, int top_y)
{
    if (s == NULL || s[0] == '\0') return;

    const int32_t w = text_width(s, font);
    const int32_t max_w = 330;

    int32_t pen = (VINYL_TEXT_W - (w < max_w ? w : max_w)) / 2;
    const int32_t x_limit = pen + max_w;

    /* Baseline: LVGL positions a label by its top edge, and the font's ascent
     * (line_height - base_line) is the distance from there to the baseline. */
    const int base_y = (top_y - VINYL_TEXT_Y0)
                     + (lv_font_get_line_height(font) - font->base_line);

    uint32_t i = 0;
    while (s[i] != '\0') {
        uint32_t letter = _lv_txt_encoded_next(s, &i);
        uint32_t next_i = i;
        uint32_t next = _lv_txt_encoded_next(s, &next_i);

        if (pen >= x_limit) break;
        blit_glyph(m, font, letter, next, (int)pen, base_y);
        pen += lv_font_get_glyph_width(font, letter, next);
    }
}

void Vinyl_Text_Set(const char *title, const char *artist)
{
    if (mask_px[0] == NULL) return;

    vinyl_text_mask_t *m = &masks[write_idx];

    memset(mask_px[write_idx], 0, (size_t)VINYL_TEXT_W * VINYL_TEXT_H);
    for (int y = 0; y < VINYL_TEXT_H; y++) {
        m->row_x0[y] = 0;
        m->row_x1[y] = -1;
        m->row_line[y] = -1;
    }

    /* Same fonts and positions the labels used, so the reveal is pixel-identical
     * to the approved treatment — only the writer has changed. */
    cur_line = 0;
    raster_line(m, title,  &lv_font_montserrat_16, VINYL_TEXT_TITLE_Y);
    cur_line = 1;
    raster_line(m, artist, &lv_font_montserrat_14, VINYL_TEXT_ARTIST_Y);

    m->ready = true;

    /* Publish. Single aligned pointer store: the render task sees either the
     * previous mask or this one, never a partially rasterised buffer. */
    live = m;
    write_idx ^= 1;
}

const vinyl_text_mask_t *Vinyl_Text_Get(void)
{
    return live;
}
