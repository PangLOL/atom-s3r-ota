#pragma once

#include <stdint.h>

/* Inflate the saber tach. 0 on failure; the scene still runs. */
int face_prepare(void);

/* Copy the 144 scene into the next nearest-neighbor zoom buffer. */
void face_zoom(const uint8_t *play);

/* Start the plate blend of the zoom already finished. spd_kmh is the
   speed drawn on top of that plate; its blend can start while the
   caller zooms the next scene. Returns 0 if the tach is not loaded. */
int face_blend_begin(uint16_t *fb, int rpm, float spd_kmh);

/* Wait for that blend, then composite the speed digits. */
void face_blend_end(uint16_t *fb, float spd_kmh);

/* Microseconds spent in the last face_compose (zoom, plates, sweep, digits). */
int64_t face_last_us(void);

/* Last frame split: nearest zoom, sweep/cap update, full-plate blend, digits. */
void face_split(int64_t *zoom, int64_t *sweep, int64_t *plate, int64_t *digits);

/* Cap-table pixels, whether the speed sprite is in internal RAM, and
   whether digits rebuild from row runs. */
void face_mem(unsigned *baked_px, int *sprite_iram, int *row_runs);
