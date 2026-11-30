#pragma once

#include <stdint.h>

/* Build the prerendered tach. 0 on failure; the scene still runs. */
int face_prepare(void);

/* Composite the tach over a 720x720 RGB565 frame. rpm is the live
   engine speed, spd_kmh is shown as three km/h digits. */
void face_draw(uint16_t *fb, int rpm, float spd_kmh);

/* Microseconds spent in the last face_draw. */
int64_t face_last_us(void);
