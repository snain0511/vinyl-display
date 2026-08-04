#pragma once

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Serialises writes to the single RGB framebuffer.
 *
 * Two independent writers hit esp_lcd_panel_draw_bitmap on this panel:
 *
 *   - LVGL's flush callback, from the UI loop on core 0 (ring + metadata)
 *   - the record render task, from core 1 (the spinning disc)
 *
 * There is one framebuffer (EXAMPLE_LCD_NUM_FB == 1 unless double-FB is
 * enabled), and esp_lcd_panel_draw_bitmap on an RGB panel is a memcpy into it
 * that is not internally serialised. Interleaving two of them tears: the
 * flush's rows land in the middle of the record's, and the disc shows a torn
 * seam that no amount of rotation tuning would fix.
 *
 * Held only for the duration of the copy, never across a rotation or a bake. */
/* RGB565 value meaning "LVGL did not draw here".
 *
 * The record writes the disc straight to the panel and LVGL knows nothing
 * about it, so LVGL must not push pixels it never painted — doing so stamped
 * black (or stale buffer contents) over the artwork, which is where every
 * "black box" artifact in this UI came from.
 *
 * Magenta: it is not in the palette this UI uses anywhere, and if a run of it
 * ever does reach the panel the mistake is unmistakable rather than subtle.
 * The screen and the metadata layer are filled with it; the flush skips it. */
#define VINYL_CHROMA_KEY  0xF81F

void Vinyl_Panel_LockInit(void);

/* Returns false if the lock could not be taken within `ticks` — the caller
 * should skip that frame rather than block the render loop indefinitely. */
bool Vinyl_Panel_Lock(TickType_t ticks);
void Vinyl_Panel_Unlock(void);

#ifdef __cplusplus
}
#endif
