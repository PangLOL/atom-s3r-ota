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

/* Repaint the scene already on screen with a newer arc. 0 if the tach
   is not in live pad mode or there is no finished zoom to reuse.
   The caller presents fb. This does not draw a new scene. */
int face_arc_refresh(uint16_t *fb, int rpm, float spd_kmh);

/* Microseconds spent in the last face_compose (zoom, plates, sweep, digits). */
int64_t face_last_us(void);

/* Last frame split: nearest zoom, sweep/cap update, full-plate blend, digits. */
void face_split(int64_t *zoom, int64_t *sweep, int64_t *plate, int64_t *digits);

/* Cap-table pixels, whether the speed sprite is in internal RAM, and
   whether digits rebuild from row runs. */
void face_mem(unsigned *baked_px, int *sprite_iram, int *row_runs);

/* Degrees of sweep applied in one present. 0 is the live pad (a 16 ms
   time constant, not a one-degree walk). 1..8 is the opening cap. */
void face_set_catchup(int max_degrees);

/* 1 when the drawn arc has reached the rpm last passed to the blend. */
int face_caught_up(void);

/* -2,-2,-2 follows the live speed. -1 hides that reel. 0..9 forces it. */
void face_set_readout(int hundreds, int tens, int ones);

/* Hide every RPM mark, then let the sweep fade each one in. */
void face_marks_begin(void);
void face_marks_end(void);
