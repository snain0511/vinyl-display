#pragma once
#include <stdint.h>

/* Masks are FINAL PANEL SIZE - the firmware blits them 1:1. */
#define VINYL_LOTTIE_D 480
#define VINYL_LOTTIE_SPIN_STEPS 36

#ifdef __cplusplus
extern "C" {
#endif
extern const uint32_t vinyl_lottie_record[];
extern const uint32_t vinyl_lottie_record_len;
extern const uint16_t vinyl_lottie_record_rows[];

/* One baked mask per rotation step; index with the frame number. */
extern const uint32_t *const vinyl_lottie_spin[VINYL_LOTTIE_SPIN_STEPS];
extern const uint16_t *const vinyl_lottie_spin_rows[VINYL_LOTTIE_SPIN_STEPS];
extern const uint32_t vinyl_lottie_spin_len[VINYL_LOTTIE_SPIN_STEPS];
#ifdef __cplusplus
}
#endif
