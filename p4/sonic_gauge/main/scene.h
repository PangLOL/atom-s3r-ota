#pragma once

#include <stdint.h>

/* 720 / 5. Integer scale fills the panel, so the blit has no repeated rim. */
#define SCENE_W 144
#define SCENE_H 144

int scene_prepare(void);
void scene_draw(uint8_t *frame, int rpm, float spd_kmh, int tps, int clt,
                int boost, uint32_t step, float dt_s);

/* A parked Chao waits for the live face. The opening is unchanged. */
void scene_chao_live(void);
