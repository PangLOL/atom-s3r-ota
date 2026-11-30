#pragma once

#include <stdint.h>

/* Inflate the saber tach. 0 on failure; the scene still runs. */
int face_prepare(void);

/* Nearest-neighbor 5x zoom, then the tach. The static plates go through
   the PPA blend engine. The sweep and the speed digits stay on the CPU.
   Returns 0 when the tach is not loaded; the caller zooms the scene. */
int face_compose(const uint8_t *play, uint16_t *fb, int rpm, float spd_kmh);

/* Microseconds spent in the last face_compose (zoom, plates, sweep, digits). */
int64_t face_last_us(void);
