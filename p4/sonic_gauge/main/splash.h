#pragma once

#include <stdint.h>

#include "esp_lcd_panel_ops.h"

/* Open the splash partition, decode the still into fb0, and show it.
   0 if the pack or the JPEG decoder is missing; the gauge still boots. */
int splash_open(esp_lcd_panel_handle_t panel, uint16_t *fb0, uint16_t *fb1);

/* Animate on the 33333 us clock: still 2 s, one 24 fps cycle, still 5 s, repeat.
   Nearest unique frame only; a repeated 30 fps slot is not decoded again.
   A new JPEG is copied into the idle framebuffer only after a refresh has
   started on the buffer now showing, so the scan is not torn. */
void splash_play(void);

/* Stop the player and copy the frame now on screen into dst (720x720 RGB565). */
void splash_stop(uint16_t *dst);

int splash_ok(void);

/* dst = src * mul / 256. mul 0 is black, 256 is a copy. */
void splash_dim(uint16_t *dst, const uint16_t *src, unsigned mul);
