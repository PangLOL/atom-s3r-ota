#pragma once

#include <stdint.h>

#include "esp_lcd_panel_ops.h"

/* Open the splash partition and decode the still. Does not present it.
   The caller fades that still up from a black panel, then calls splash_play.
   0 if the pack or the JPEG decoder is missing; the gauge still boots. */
int splash_open(esp_lcd_panel_handle_t panel, uint16_t *fb0, uint16_t *fb1);

/* Which framebuffer is on screen after the fade-in. The player only writes
   the other one. */
void splash_note_shown(uint16_t *fb);

/* dst = decoded still * mul / 256. The still stays decoded until play starts. */
void splash_dim_still(uint16_t *dst, unsigned mul);

/* Play the 72-frame logo on its own 24 fps clock, then hold the still.
   Each JPEG is decoded while the previous one is showing and flipped on
   that frame's deadline, so a 30 fps poll cannot hold one frame twice
   and skip the next. A new JPEG is copied into the idle framebuffer only
   after a refresh has started on the buffer now showing. */
void splash_play(void);

/* Stop the player and copy the frame now on screen into dst (720x720 RGB565). */
void splash_stop(uint16_t *dst);

/* Framebuffer the player last flipped to. */
uint16_t *splash_shown(void);

int splash_ok(void);

/* dst = src * mul / 256. mul 0 is black, 256 is a copy. */
void splash_dim(uint16_t *dst, const uint16_t *src, unsigned mul);
