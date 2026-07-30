#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "lvgl.h"

/* Pre-rendered rotation frames.
 *
 * Rotating a 480x480 image per frame is PSRAM-bandwidth bound: the CPU stalls
 * waiting on the external RAM chip, so the frame rate collapses and the spin
 * arrives in visible jumps. Confirmed on hardware — neither -O2, bigger caches,
 * PSRAM XIP, nor putting LVGL's transform loops in IRAM fixed it.
 *
 * The cure is to stop rotating at display time. The record is rendered once per
 * track into N rotated sprites held in PSRAM; playback then just points the
 * image at the next sprite. A ready sprite is a bulk sequential blit, which
 * PSRAM handles well — unlike the scattered per-pixel sampling that rotation
 * generates.
 *
 * Memory: the sprite is the record's bounding box, not the full panel.
 *   240x240 RGB565 = 115 KB/frame; 36 frames = 4.1 MB of the 8 MB budget.
 * Two sets are allocated so a track change can build into the idle set while
 * the live set keeps spinning — the swap is one pointer, never a stall. */

/* Sizing, measured on hardware rather than assumed:
 *
 *   PSRAM pool after XIP maps instructions + rodata ....... 7.2 MB (not 8)
 *   already committed: art canvas + staging + framebuffers . 1.8 MB
 *   left for frames ....................................... ~5.3 MB
 *
 * 36 x 240px x 2 sets = 8.3 MB blew that budget and the allocator failed
 * mid-build, which then left the disc canvas with nothing and panicked.
 * 180 px keeps a full double-buffered set at 36 frames inside ~4.7 MB, and the
 * sprite still upscales cleanly to the 480 px disc on a spinning record. */
/* 72 frames at 128 px = 4.5 MB for both sets — same footprint as 36x180, but
 * 5-degree steps instead of 10. On a spinning disc the extra angular
 * resolution is worth far more than sprite detail: motion artifacts read as
 * broken, softness does not. */
#define VINYL_FRAME_D       128                       /* sprite bounding box */
#define VINYL_FRAME_COUNT   72                        /* 5 degree steps */
#define VINYL_FRAME_PX      ((size_t)VINYL_FRAME_D * VINYL_FRAME_D)
#define VINYL_FRAME_BYTES   (VINYL_FRAME_PX * sizeof(lv_color_t))

/* Allocate both frame sets. Returns false if PSRAM cannot satisfy them, in
 * which case the caller should fall back to live rotation. */
bool Vinyl_Frames_Init(void);

/* Begin rendering `src` (VINYL_ART_D square, RGB565, already treated) into the
 * idle frame set. Work is sliced across lv_timer ticks so the spin never
 * stalls; when the last frame lands the sets swap automatically.
 *
 * Calling this again supersedes any build in flight — the generation counter
 * makes the older build abandon itself, so rapid track skipping collapses to
 * the final track without queueing work or leaking memory. */
void Vinyl_Frames_Build(const lv_color_t *src);

/* True while a build is running (used to defer the metadata reveal). */
bool Vinyl_Frames_Building(void);

/* The live sprite for a given rotation step, or NULL before the first build
 * completes. `step` is taken modulo VINYL_FRAME_COUNT. */
const lv_img_dsc_t *Vinyl_Frames_Get(uint32_t step);
