#include "scene.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "gh_blit.h"
#include "pix6.h"

static const char *TAG = "scene";

#define TILE_W 256
#define TILE_H 128
#define HORIZON 53
#define GRASS_Y 88
#define BLADE_ROWS 16
/* Source x 64 is display x 360 (panel origin 40 + 64 * 5). The sprite
   origin is the horizontal center, so this puts him in the middle of
   the circle. Feet y stays 91, planted in the grass. The head sits near
   source y 63, which is already the circle's vertical center, so lifting
   him would only pull his feet off the ground. */
#define FEET_X 64
#define FEET_Y 91
/* Screen tips from the Atom camera at feet (35, 91), shifted with him. */
#define AURA_X (FEET_X + (66 - 35))
#define AURA_Y 72
#define BOOT_X (FEET_X + (76 - 35))
#define BOOT_Y 90
#define BAR_X (FEET_X + (68 - 35))
#define BAR_Y 72
#define SPARK_X (FEET_X + (22 - 35))
#define SPARK_Y 88
#define RING_Y 78
#define RING_PERIOD 1536
/* hud_gauge is 60x23. Top-left 34 centers the box on source x 64.
   Opaque pixels end near source y 122 (display y 655). That corner is
   about 36 px inside the r=360 bezel, and it leaves the outer source
   row as scenery so the rim does not smear the gauge. */
#define HUD_X 34
#define HUD_Y 101

static uint8_t *s_tile;
static float s_scroll;

static const int k_rings[] = {66, 82, 97, 866, 882, 898, 914, 930};
static const char *k_props[] = {
    "prop_palm", "prop_sun", "prop_fl_0", "prop_fl_1", "prop_fl_2", "prop_fl_3",
};
static const int k_prop_x[] = {36, 120, 168, 200, 232, 270};

static int mod_pos(int v, int m)
{
    if (m <= 0) {
        return 0;
    }
    int r = v % m;
    if (r < 0) {
        r += m;
    }
    return r;
}

static void paint_ground(void)
{
    const pix_frame_t *grass = pix_find("gnd_grass");
    const pix_frame_t *floor = pix_find("gnd_floor");
    int period = 96;
    if (floor && floor->w > 0) {
        period = floor->w;
    } else if (grass && grass->w > 0) {
        period = grass->w;
    }
    if (grass && grass->w > 0 && grass->h > 0) {
        int blades = BLADE_ROWS;
        if (blades > grass->h) {
            blades = grass->h;
        }
        for (int y = 0; y < blades && GRASS_Y + y < TILE_H; y++) {
            for (int x = 0; x < TILE_W; x++) {
                int sx = x % period;
                if (sx >= grass->w) {
                    sx -= 8;
                }
                if (sx < 0 || sx >= grass->w) {
                    continue;
                }
                int idx = grass->idx[(size_t)y * (size_t)grass->w + (size_t)sx];
                if (idx <= 0 || idx >= grass->colors) {
                    continue;
                }
                const uint8_t *p = (const uint8_t *)grass->pal + (size_t)idx * 2;
                uint8_t *out = s_tile + ((size_t)(GRASS_Y + y) * TILE_W + (size_t)x) * 2;
                out[0] = p[0];
                out[1] = p[1];
            }
        }
    }
    if (floor == 0 || floor->w < 1 || floor->h < 1) {
        return;
    }
    for (int y = 0; y < floor->h && GRASS_Y + BLADE_ROWS + y < TILE_H; y++) {
        for (int x = 0; x < TILE_W; x++) {
            int sx = x % floor->w;
            int idx = floor->idx[(size_t)y * (size_t)floor->w + (size_t)sx];
            if (idx <= 0 || idx >= floor->colors) {
                continue;
            }
            const uint8_t *p = (const uint8_t *)floor->pal + (size_t)idx * 2;
            uint8_t *out = s_tile + ((size_t)(GRASS_Y + BLADE_ROWS + y) * TILE_W + (size_t)x) * 2;
            out[0] = p[0];
            out[1] = p[1];
        }
    }
}

int scene_prepare(void)
{
    s_tile = heap_caps_malloc((size_t)TILE_W * TILE_H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_tile == 0) {
        s_tile = malloc((size_t)TILE_W * TILE_H * 2);
    }
    if (s_tile == 0) {
        ESP_LOGE(TAG, "tile alloc failed");
        return 0;
    }
    uint16_t sky = pix_sky();
    for (int i = 0; i < TILE_W * TILE_H; i++) {
        s_tile[i * 2] = (uint8_t)(sky & 0xFF);
        s_tile[i * 2 + 1] = (uint8_t)(sky >> 8);
    }
    const pix_frame_t *far = pix_find("far_bg");
    const pix_frame_t *mid = pix_find("mid_bg");
    if (far) {
        pix_blit(s_tile, TILE_W, TILE_H, far, 0, 0, 0, TILE_H, 0);
    }
    if (mid) {
        int y = far ? far->h : HORIZON;
        pix_blit(s_tile, TILE_W, TILE_H, mid, 0, y, 0, TILE_H, 0);
    }
    paint_ground();
    ESP_LOGI(TAG, "tile ready far %s mid %s", far ? "yes" : "no", mid ? "yes" : "no");
    ESP_LOGI(TAG, "aura blit %s", pix_find("fx_aura_0") ? "ready" : "missing");
    return 1;
}

static void blit_anchor(uint8_t *frame, const pix_frame_t *fr, int x, int y)
{
    if (fr == 0) {
        return;
    }
    pix_blit(frame, SCENE_W, SCENE_H, fr, x, y, 1, SCENE_H, 1);
    pix_blit(frame, SCENE_W, SCENE_H, fr, x - TILE_W, y, 1, SCENE_H, 1);
    pix_blit(frame, SCENE_W, SCENE_H, fr, x + TILE_W, y, 1, SCENE_H, 1);
}

static const pix_frame_t *named(const char *prefix, int index)
{
    char buf[20];
    snprintf(buf, sizeof(buf), "%s_%d", prefix, index);
    return pix_find(buf);
}

void scene_draw(uint8_t *frame, int rpm, float spd_kmh, int tps, int clt,
                int boost, uint32_t step, float dt_s)
{
    (void)rpm;
    (void)tps;
    (void)clt;
    if (s_tile == 0 || frame == 0) {
        return;
    }
    if (spd_kmh < 0) {
        spd_kmh = 0;
    }
    if (dt_s < 0.0f) {
        dt_s = 0.0f;
    }
    if (dt_s > 0.05f) {
        dt_s = 0.05f;
    }
    /* Atom rate is 0.08 source px per 66 ms, times 5 so the world matches
       the zoom. The 0.05 s cap and the 0.25 / 0.60 / 1.0 parallax stay. */
    s_scroll += spd_kmh * (0.08f * (1000.0f / 66.0f) * 5.0f) * dt_s;
    int scroll = (int)s_scroll;
    int off_c = mod_pos((int)(s_scroll * 0.25f), TILE_W);
    int off_w = mod_pos((int)(s_scroll * 0.60f), TILE_W);
    int off_g = mod_pos(scroll, TILE_W);
    memset(frame, 0, (size_t)SCENE_W * SCENE_H * 2);
    gh_copy_rows(s_tile, TILE_W, 0, HORIZON, off_c, frame, SCENE_W, 0);
    gh_copy_rows(s_tile, TILE_W, HORIZON, GRASS_Y, off_w, frame, SCENE_W, HORIZON);
    gh_copy_rows(s_tile, TILE_W, GRASS_Y, TILE_H, off_g, frame, SCENE_W, GRASS_Y);

    for (int i = 0; i < 6; i++) {
        blit_anchor(frame, pix_find(k_props[i]), k_prop_x[i] - off_g, FEET_Y);
    }

    const pix_frame_t *ring = named("rings", (int)(step % 8));
    for (int i = 0; i < 8; i++) {
        int x = k_rings[i] - scroll;
        x = mod_pos(x, RING_PERIOD);
        if (x > SCENE_W + 40) {
            x -= RING_PERIOD;
        }
        if (x > -40 && x < SCENE_W + 40) {
            pix_blit(frame, SCENE_W, SCENE_H, ring, x, RING_Y, 1, SCENE_H, 1);
        }
    }

    const char *tag = "idle";
    if (spd_kmh >= 80.0f) {
        tag = "run_fast";
    } else if (spd_kmh >= 40.0f) {
        tag = "run_medium";
    } else if (spd_kmh >= 1.0f) {
        tag = "run_slow";
    }
    int anim = (tag[0] == 'i') ? 0 : (int)(step % 8);
    pix_blit(frame, SCENE_W, SCENE_H, named(tag, anim), FEET_X, FEET_Y, 1, SCENE_H, 1);

    if (boost) {
        /* Aura, barrier, and sparks are glows. The boot frames are a solid
           spray (about half to two thirds filled), so a normal blit keeps
           that shape instead of washing the center out to white. */
        pix_blit_add(frame, SCENE_W, SCENE_H, named("fx_aura", (int)(step % 4)),
                     AURA_X, AURA_Y, 1, SCENE_H);
        pix_blit(frame, SCENE_W, SCENE_H, named("fx_boot", (int)(step % 6)),
                 BOOT_X, BOOT_Y, 1, SCENE_H, 1);
        pix_blit_add(frame, SCENE_W, SCENE_H, named("fx_bar", (int)(step % 4)),
                     BAR_X, BAR_Y, 1, SCENE_H);
        pix_blit_add(frame, SCENE_W, SCENE_H, named("fx_spark", (int)(step % 5)),
                     SPARK_X, SPARK_Y, 1, SCENE_H);
    }

    const pix_frame_t *hud = pix_find("hud_gauge");
    if (hud) {
        pix_blit(frame, SCENE_W, SCENE_H, hud, HUD_X, HUD_Y, 0, SCENE_H, 1);
    }
}
