#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Boot / connection state, and the animation that expresses it ───────────
 *
 * The display has a real startup sequence now, driven by application state
 * rather than by fixed delays:
 *
 *     BOOT      the intro flourish, from power-on
 *     CONNECT   waiting for the helper and/or the first artwork
 *     HANDOFF   both are ready; the intro dissolves into the record
 *     LIVE      the now-playing UI owns the panel
 *
 * The transitions out of CONNECT are conditioned on the two things that
 * actually have to be true - a connected helper and decoded artwork - so a
 * fast helper with slow art waits for the art, and art that somehow arrives
 * before the socket settles waits for the socket. Neither is timed.
 *
 * WHY THIS LIVES WITH THE RECORD RATHER THAN IN LVGL
 *
 * The record is the sole writer of every panel pixel (see the overlay comment
 * in Vinyl_Record.h - two renderers sharing one framebuffer is the bug this
 * project spent the longest fixing). A startup animation drawn by LVGL would
 * be a second writer and would flicker exactly like the metadata text used to.
 * So the boot visuals are composited by the same band loop as everything else;
 * this module owns only the STATE and the geometry, and Vinyl_Record.cpp asks
 * it what to draw for each band.
 *
 * Cost: no framebuffer of its own, no allocation after init. The intro is
 * drawn analytically per row - the same technique the progress ring uses. */

typedef enum {
    VINYL_BOOT_INTRO = 0,   /* the flourish, immediately after power-on */
    VINYL_BOOT_CONNECT,     /* waiting on helper and/or first artwork */
    VINYL_BOOT_HANDOFF,     /* dissolving into the record */
    VINYL_BOOT_LIVE,        /* normal now-playing UI */
} vinyl_boot_state_t;

/* Intro flourish length. Long enough to read as deliberate, short enough that
 * it is over before a warm helper could have connected - the intro should
 * never be the reason the user waits. */
#define VINYL_BOOT_INTRO_MS     1100

/* Cross-dissolve from the boot visuals into the record. */
/* 760 ms, raised from 520.
 *
 * The handoff is an IRIS now, not a cross-dissolve, and it is matched to the
 * track-change iris deliberately: the same motion means "new artwork is
 * arriving" whether it is the first cover after boot or the fifth song of the
 * evening, so the UI has one visual language instead of two unrelated
 * transitions. A viewer learns it once.
 *
 * Longer than the 520 ms dissolve because an iris has further to travel - it
 * opens from the centre to past the rim, where a dissolve happens everywhere
 * at once - and because this is the moment the display first shows real
 * content, which is worth a beat. At the paced 32 ms period it is ~24 frames,
 * comfortably above the ~15 where the reveal starts to read as stepping. */
#define VINYL_BOOT_HANDOFF_MS   760

/* How long to wait for artwork AFTER the helper is connected before giving up
 * and showing the record anyway. Only ever reached by a track that genuinely
 * has no cover; see the comment at the CONNECT case in Vinyl_Boot.cpp for why
 * this is the one timeout in the state machine. */
#define VINYL_BOOT_ARTWAIT_MS   4000

/* How long to keep the connecting animation up when NO helper has appeared.
 *
 * The display used to wait forever, on the theory that with nothing to show
 * the connecting screen is the right one. That is wrong past a point: a
 * display left on with the PC asleep becomes a permanent loading spinner, and
 * it burns ~5 ms of every frame drawing it.
 *
 * 20 s is far longer than any real connect - the helper dials in within 50 ms
 * of the socket coming up - so reaching this genuinely means nothing is
 * there. A helper that connects afterwards is handled by the running UI -
 * metadata and artwork just start arriving - so nothing is lost by leaving. */
#define VINYL_BOOT_NOHELPER_MS  20000

/* Call once at init, before the render task starts. */
void Vinyl_Boot_Init(void);

/* Advance the state machine. Called once per frame from the render task, off
 * the wall clock, so it cannot stutter under LVGL load. */
void Vinyl_Boot_Tick(void);

/* Report readiness. Both are edge-tolerant: calling them repeatedly with the
 * same value is free, and they may arrive in either order. */
void Vinyl_Boot_SetHelperConnected(bool connected);
void Vinyl_Boot_SetArtReady(bool ready);

vinyl_boot_state_t Vinyl_Boot_State(void);

/* True while the boot visuals should be composited at all. False once LIVE,
 * which is the common case - the whole module costs one branch per band after
 * startup. */
bool Vinyl_Boot_Active(void);

/* How strongly the record shows through, 0..256. 256 = record fully visible.
 * During INTRO and CONNECT this is 0; it ramps up across HANDOFF. */
uint32_t Vinyl_Boot_RecordOpacity(void);

/* Composite the boot visuals over one band of the frame.
 *
 * `band` is VINYL_RECORD_D pixels wide and covers panel rows [by, by+rows).
 * Called from the record's band loop with the same buffer everything else is
 * drawn into, so ordering is explicit and there is no second surface. */
void Vinyl_Boot_DrawBand(uint16_t *band, int by, int rows);

#ifdef __cplusplus
}
#endif
