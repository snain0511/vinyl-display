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
static void blit_glyph(vinyl_text_mask_t *m, const lv_font_t *font,
                       uint32_t letter, uint32_t next, int pen_x, int base_y)
{
    lv_font_glyph_dsc_t dsc;
    if (!lv_font_get_glyph_dsc(font, &dsc, letter, next)) return;
    if (dsc.box_w == 0 || dsc.box_h == 0) return;

    const uint8_t *bmp = lv_font_get_glyph_bitmap(font, letter);
    if (bmp == NULL) return;

    const int bpp = dsc.bpp;

    /* Glyph origin: box_h/ofs_y are relative to the baseline, y grows down. */
    const int gx0 = pen_x + dsc.ofs_x;
    const int gy0 = base_y - dsc.ofs_y - dsc.box_h;

    for (int gy = 0; gy < dsc.box_h; gy++) {
        const int y = gy0 + gy;
        if (y < 0 || y >= VINYL_TEXT_H) continue;

        uint8_t *row = mask_px[write_idx] + (size_t)y * VINYL_TEXT_W;

        for (int gx = 0; gx < dsc.box_w; gx++) {
            const int x = gx0 + gx;
            if (x < 0 || x >= VINYL_TEXT_W) continue;

            const uint32_t idx = (uint32_t)gy * dsc.box_w + gx;
            uint8_t a;
            switch (bpp) {
                case 8:
                    a = bmp[idx];
                    break;
                case 4:
                    a = (idx & 1) ? (bmp[idx >> 1] & 0x0F)
                                  : (bmp[idx >> 1] >> 4);
                    a = (uint8_t)(a * 17);            /* 0..15 -> 0..255 */
                    break;
                case 2:
                    a = (bmp[idx >> 2] >> (6 - 2 * (idx & 3))) & 0x03;
                    a = (uint8_t)(a * 85);
                    break;
                default:  /* 1 bpp */
                    a = ((bmp[idx >> 3] >> (7 - (idx & 7))) & 1) ? 255 : 0;
                    break;
            }
            if (a == 0) continue;
            if (a > row[x]) row[x] = a;

            if (m->row_x1[y] < m->row_x0[y]) {        /* first pixel in this row */
                m->row_x0[y] = (int16_t)x;
                m->row_x1[y] = (int16_t)x;
            } else {
                if (x < m->row_x0[y]) m->row_x0[y] = (int16_t)x;
                if (x > m->row_x1[y]) m->row_x1[y] = (int16_t)x;
            }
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
    }

    /* Same fonts and positions the labels used, so the reveal is pixel-identical
     * to the approved treatment — only the writer has changed. */
    raster_line(m, title,  &lv_font_montserrat_16, VINYL_TEXT_TITLE_Y);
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
