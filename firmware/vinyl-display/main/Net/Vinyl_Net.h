#pragma once

#include <stdbool.h>
#include "Vinyl_UI.h"

/* M3 connectivity, per docs/decisions.md #2: the ESP32 is the WebSocket
 * SERVER; the PC helper dials in. No broker, reconnect logic lives on the PC.
 *
 * Protocol on ws://<ip>/ws:
 *   PC -> display, text frame (JSON):
 *     { "title": "...", "artist": "...", "position_ms": 0,
 *       "duration_ms": 0, "playing": true }
 *     All fields optional; only present fields are applied.
 *   PC -> display, binary frame:
 *     raw RGB565 little-endian, exactly VINYL_ART_BYTES (480*480*2), the
 *     full-disc album art (decisions #3 and #5 revised).
 *   display -> PC, text frame (JSON):
 *     { "cmd": "next" } | { "cmd": "prev" }   -- swipe gestures. The display
 *     never changes track on its own; it asks and waits to be told.
 *
 * WiFi credentials come from menuconfig (VINYL_WIFI_SSID / _PASSWORD). With an
 * empty SSID the module stays idle and reports "WiFi not set" on screen. */

/* Bring up NVS, WiFi station, and the WS server. Call after Vinyl_UI_Init()
 * (the bridge applies incoming data on the LVGL thread via an lv_timer). */
void Vinyl_Net_Init(void);

/* Send a swipe command upstream. Safe from the LVGL task; no-op when no PC is
 * connected. Wire this as the Vinyl_UI command handler. */
void Vinyl_Net_SendCmd(vinyl_cmd_t cmd);

/* True once any track metadata has arrived from the PC — used by the self-test
 * in main.c to retire itself when real data takes over. */
bool Vinyl_Net_TrackReceived(void);
