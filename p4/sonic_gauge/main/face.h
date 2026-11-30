#pragma once

#include <stdint.h>

/* Build the prerendered tach. 0 on failure; the scene still runs. */
int face_prepare(void);

/* Darken the 144x144 scene by the round vignette before it is zoomed.
   The feather is one alpha per source pixel, so it stays on the 5x grid. */
void face_shade(uint16_t *src, int w, int h);

/* Horseshoe, ticks, numerals, KM/H, the RPM sweep, and the km/h digits
   over a 720x720 RGB565 frame. The vignette is already in src. */
void face_draw(uint16_t *fb, int rpm, float spd_kmh);

/* Microseconds spent in the last face_shade plus face_draw. */
int64_t face_last_us(void);
