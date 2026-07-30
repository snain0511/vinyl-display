#pragma once

#include <stdint.h>
#include <stdbool.h>

/* GT911 capacitive touch on the 2.8C round panel. Polled — no INT wiring
 * needed; LVGL's indev read callback calls Touch_Read() every ~30 ms, which is
 * ample for tap and swipe. The vendor config in the controller already matches
 * the 480x480 panel, so coordinates map 1:1. */
#define GT911_MAX_X     479
#define GT911_MAX_Y     479

/* Probe the controller on the shared I2C bus. Call once, after I2C_Init().
 * Safe if the chip is absent — gestures are simply inert. */
void Touch_Init(void);

/* Poll for the first touch point. Returns true while a finger is down and
 * fills x/y; false when released, absent, or on bus error. */
bool Touch_Read(uint16_t *x, uint16_t *y);
