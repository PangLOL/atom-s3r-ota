#include "scene.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "gh_blit.h"
#include "pix6.h"

static const char *TAG = "scene";

#define TILE_W 256
/* The old 128-row playfield, plus 8 floor rows so the bottom brim is
   another checker cycle instead of a smeared edge pixel. */
#define TILE_PLAY_H 128
#define VIEW_PAD 8
#define TILE_H (TILE_PLAY_H + VIEW_PAD)
#define HORIZON 53
#define GRASS_Y 88
#define BLADE_ROWS 16
/* The 144 source is the old 128 frame with 8 pixels of world on every
   side. Feet (72, 99) land on the same panel pixels as feet (64, 91)
   did inside the 40 px rim: 72*5 = 360, 99*5 = 495. */
#define FEET_X (64 + VIEW_PAD)
#define FEET_Y (91 + VIEW_PAD)
/* Screen tips from the Atom camera at feet (35, 91), shifted with him. */
#define AURA_X (FEET_X + (66 - 35))
#define AURA_Y (72 + VIEW_PAD)
/* Shockwave plays once, at the aura tip, nudged forward. Sonic faces
   right. The old shoe-line Y was 18 source px lower. */
#define BOOT_X (AURA_X + 4)
#define BOOT_Y AURA_Y
/* Both sprites place their origin on the rightmost opaque pixel at
   mid-height, so the same point puts the barrier tip on the aura tip. */
#define BAR_X AURA_X
#define BAR_Y AURA_Y
#define SPARK_X (FEET_X + (22 - 35))
#define SPARK_Y (88 + VIEW_PAD)
#define RING_Y (78 + VIEW_PAD)
#define RING_PERIOD 1536
/* hud_gauge is 60x23. Two extra source rows is 10 panel pixels lower.
   Opaque bottom stays inside the round bezel and the 144 frame. */
#define HUD_X (34 + VIEW_PAD)
#define HUD_Y (101 + VIEW_PAD + 2)
/* Atom HUD_BAR_POS is (+10, +4) from HUD_GAUGE_POS. gh_draw_hud_digits
   then adds (+22, +4) itself. */
#define HUD_BAR_DX 10
#define HUD_BAR_DY 4

#define FX_FRAME_MS 66
/* One fidget after this many finished idle loops, never mid-loop. */
#define IDLE_TRIGGER_CYCLES 10
#define BOOST_END_MS 2000
#define VTEC_ON_RPM 5400
#define VTEC_OFF_RPM 5100
#define SPEED_SLOW 40.0f
#define SPEED_FAST 80.0f
/* Full-speed streaks only. Chao still leaves at SPEED_FAST. */
#define SPARK_KMH 90.0f
/* Atom feet (35, 91) sit at FEET_X/FEET_Y. Chao anchors move with him.
   He can join from 0 through just under 80 km/h, parked included.
   At 80 and above he leaves off the left, still facing right. */
#define CHAO_DX (FEET_X - 35)
#define CHAO_DY (FEET_Y - 91)
#define CHAO_LEFT_X (18 + CHAO_DX)
#define CHAO_RIGHT_X (63 + CHAO_DX)
#define CHAO_HEAD_Y (63 + CHAO_DY)
#define CHAO_OFF_LEFT (-20)
#define CHAO_OFF_RIGHT (SCENE_W + 20)
#define CHAO_TYPES 5
#define CHAO_FRAME_MS 500
#define CHAO_JOIN_MS 2600
#define CHAO_LEAVE_MS 1600
#define CHAO_SIDE_HOLD_MS 4500
#define CHAO_SIDE_MS 1400
#define CHAO_DWELL_MS (5 * 60 * 1000)
/* Empty stretch between companions. Atom joins the next one immediately;
   this pause is never zero. Uniform over the closed range, in ms. */
#define CHAO_GAP_MIN_MS 6000
#define CHAO_GAP_MAX_MS 15000
#define CHAO_DRASTIC_KMH 30.0f
#define CHAO_DRASTIC_MS 500
#define CHAO_BOB_JOIN 3
#define CHAO_BOB_HOVER 8
#define CHAO_BOB_PERIOD_MS 2400
#define SPIN_RPM 1200
/* A one-frame dip under 1 km/h must not snap a run into idle or spindash. */
#define POSE_HOLD_MS 200
#define SONIC_FRONT_DX 19
#define RING_FRONT (FEET_X + SONIC_FRONT_DX)
#define RING_FPS_MS 33
#define SPARKLE_N 8
#define FIELD_RINGS 8

enum {
    TAG_IDLE = 0,
    TAG_TRIGGER,
    TAG_SPIN,
    TAG_SLOW,
    TAG_MED,
    TAG_FAST
};

enum {
    PH_IDLE = 0,
    PH_RUN,
    PH_BAR
};

static uint8_t *s_tile;
static float s_scroll;

static int s_n_idle;
static int s_n_trigger;
static int s_n_spin;
static int s_n_slow;
static int s_n_med;
static int s_n_fast;
static int s_n_rings;
static int s_n_sparkle;
static int s_n_aura;
static int s_n_boot;
static int s_n_bar;
static int s_n_spark;

static const char *const k_chao_name[CHAO_TYPES] = {
    "normal_chao",
    "amy_chao",
    "knuckles_chao",
    "sonic_chao",
    "tails_chao",
};
static int s_n_chao[CHAO_TYPES];

enum {
    CHAO_OFF = 0,
    CHAO_JOIN,
    CHAO_FOLLOW,
    CHAO_LEAVE
};

enum {
    CHAO_HOLD = 0,
    CHAO_MOVE
};

static int s_chao_phase;
static int s_chao_type;
static int s_chao_joined;
static int s_chao_i;
static int s_chao_accum;
static float s_chao_x;
static float s_chao_x0;
static float s_chao_y = CHAO_HEAD_Y;
static int s_chao_travel;
static int s_chao_face = 1;
static int s_chao_bob_p;
static int s_chao_dwell;
static int s_chao_side;
static int s_chao_side_phase;
static int s_chao_side_t;
static int s_chao_side_from;
static int s_chao_side_to = 1;
static float s_chao_spd;
static int s_chao_spd_ok;
static int s_chao_spd_age;
static int s_chao_exit = 1;
/* Under 1 km/h stays off until the live face, so boot does not gain a Chao. */
static int s_chao_live;
/* Milliseconds still to wait before the next join. 0 means a join is allowed. */
static int s_chao_wait;
static uint32_t s_chao_rng;

static int s_tag = TAG_IDLE;
static int s_anim_i;
static int s_anim_accum;
static int s_idle_cycles;
static int s_triggering;
static int s_run_pending = -1;
static int s_below_ms;

static int s_ring_seen;
static int s_ring_got;
static int s_ring_total;

static struct {
    int x;
    int y;
    int frame;
    int acc;
    int live;
} s_sparkle[SPARKLE_N];

static int s_fx_phase = PH_IDLE;
static int s_fx_initiated;
static int s_fx_accum;
static int s_fx_below;
static int s_aura_i = -1;
static int s_sw_i = -1;
static int s_bar_i = -1;
static int s_spark_i = -1;
static int s_spark_on;
static int s_start_sw_done;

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

static const pix_frame_t *named(const char *prefix, int index)
{
    /* idle_trigger_31 is the longest name count_prefix can ask for.
       The formatter still sees a full int, which needs 24 bytes with
       that prefix, so the buffer is larger than the old 20. */
    char buf[32];
    int wrote;
    if (index < 0 || index > 31) {
        return 0;
    }
    wrote = snprintf(buf, sizeof(buf), "%s_%d", prefix, index);
    if (wrote < 0 || wrote >= (int)sizeof(buf)) {
        return 0;
    }
    return pix_find(buf);
}

static int count_prefix(const char *prefix)
{
    int n = 0;
    while (n < 32 && named(prefix, n) != 0) {
        n++;
    }
    return n;
}

static void paint_floor_row(const pix_frame_t *floor, int sy, int dy)
{
    for (int x = 0; x < TILE_W; x++) {
        int sx = x % floor->w;
        int idx = floor->idx[(size_t)sy * (size_t)floor->w + (size_t)sx];
        if (idx <= 0 || idx >= floor->colors) {
            continue;
        }
        const uint8_t *p = (const uint8_t *)floor->pal + (size_t)idx * 2;
        uint8_t *out = s_tile + ((size_t)dy * TILE_W + (size_t)x) * 2;
        out[0] = p[0];
        out[1] = p[1];
    }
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
        for (int y = 0; y < blades && GRASS_Y + y < TILE_PLAY_H; y++) {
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
    for (int y = 0; y < floor->h && GRASS_Y + BLADE_ROWS + y < TILE_PLAY_H; y++) {
        paint_floor_row(floor, y, GRASS_Y + BLADE_ROWS + y);
    }
    /* Floor rows 8..23 are one checker cycle. The next rows continue
       that cycle so the bottom 8 source pixels are floor, not a copy
       of the last scanline. */
    if (floor->h >= 16) {
        for (int y = 0; y < VIEW_PAD; y++) {
            paint_floor_row(floor, 8 + (y % 8), TILE_PLAY_H + y);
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
    s_n_idle = count_prefix("idle");
    s_n_trigger = count_prefix("idle_trigger");
    s_n_spin = count_prefix("spindash");
    s_n_slow = count_prefix("run_slow");
    s_n_med = count_prefix("run_medium");
    s_n_fast = count_prefix("run_fast");
    s_n_rings = count_prefix("rings");
    s_n_sparkle = count_prefix("rings_sparkle");
    s_n_aura = count_prefix("fx_aura");
    s_n_boot = count_prefix("fx_boot");
    s_n_bar = count_prefix("fx_bar");
    s_n_spark = count_prefix("fx_spark");
    ESP_LOGI(TAG, "tile ready far %s mid %s", far ? "yes" : "no", mid ? "yes" : "no");
    ESP_LOGI(TAG, "cycles idle %d trigger %d spin %d run %d/%d/%d rings %d sparkle %d",
             s_n_idle, s_n_trigger, s_n_spin, s_n_slow, s_n_med, s_n_fast,
             s_n_rings, s_n_sparkle);
    ESP_LOGI(TAG, "fx aura %d boot %d bar %d spark %d",
             s_n_aura, s_n_boot, s_n_bar, s_n_spark);
    for (int i = 0; i < CHAO_TYPES; i++) {
        s_n_chao[i] = count_prefix(k_chao_name[i]);
    }
    ESP_LOGI(TAG, "chao %d/%d/%d/%d/%d",
             s_n_chao[0], s_n_chao[1], s_n_chao[2], s_n_chao[3], s_n_chao[4]);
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

static int tag_count(int tag)
{
    switch (tag) {
    case TAG_IDLE:
        return s_n_idle;
    case TAG_TRIGGER:
        return s_n_trigger;
    case TAG_SPIN:
        return s_n_spin;
    case TAG_SLOW:
        return s_n_slow;
    case TAG_MED:
        return s_n_med;
    case TAG_FAST:
        return s_n_fast;
    default:
        return 0;
    }
}

static const char *tag_prefix(int tag)
{
    switch (tag) {
    case TAG_TRIGGER:
        return "idle_trigger";
    case TAG_SPIN:
        return "spindash";
    case TAG_SLOW:
        return "run_slow";
    case TAG_MED:
        return "run_medium";
    case TAG_FAST:
        return "run_fast";
    default:
        return "idle";
    }
}

static int tag_is_run(int tag)
{
    return tag == TAG_SLOW || tag == TAG_MED || tag == TAG_FAST;
}

static void anim_tick(float speed, int rpm, int dt_ms)
{
    int tag;
    int hold_run;
    if (speed < 1.0f) {
        s_below_ms += dt_ms;
    } else {
        s_below_ms = 0;
    }
    /* Keep the run cycle through a short dip. Spindash still needs a real stop. */
    hold_run = tag_is_run(s_tag) && speed < 1.0f && s_below_ms < POSE_HOLD_MS;
    if (hold_run) {
        tag = s_tag;
    } else if (speed < 1.0f && rpm > SPIN_RPM && s_n_spin > 0) {
        s_idle_cycles = 0;
        s_triggering = 0;
        tag = TAG_SPIN;
    } else if (speed < 1.0f) {
        if (s_triggering && s_n_trigger > 0) {
            tag = TAG_TRIGGER;
        } else {
            tag = TAG_IDLE;
        }
    } else {
        s_idle_cycles = 0;
        s_triggering = 0;
        if (speed < SPEED_SLOW) {
            tag = TAG_SLOW;
        } else if (speed < SPEED_FAST) {
            tag = TAG_MED;
        } else {
            tag = TAG_FAST;
        }
    }
    if (tag_count(tag) < 1) {
        return;
    }
    /* A run-to-run speed change waits until this cycle wraps. */
    if (tag_is_run(tag) && tag_is_run(s_tag)) {
        if (tag != s_tag) {
            s_run_pending = tag;
        }
        tag = s_tag;
        if (tag_count(tag) < 1) {
            return;
        }
    } else {
        s_run_pending = -1;
    }
    if (tag != s_tag) {
        s_tag = tag;
        s_anim_i = 0;
        s_anim_accum = 0;
        return;
    }
    s_anim_accum += dt_ms;
    if (s_anim_accum < FX_FRAME_MS) {
        return;
    }
    s_anim_accum -= FX_FRAME_MS;
    if (s_anim_accum > FX_FRAME_MS) {
        s_anim_accum = FX_FRAME_MS;
    }
    s_anim_i++;
    if (s_anim_i < tag_count(s_tag)) {
        return;
    }
    s_anim_i = 0;
    if (s_tag == TAG_TRIGGER) {
        s_triggering = 0;
        s_tag = TAG_IDLE;
        s_idle_cycles = 0;
    } else if (s_tag == TAG_IDLE && tag_count(TAG_TRIGGER) > 0) {
        /* Count only a loop that played through to its last frame. */
        s_idle_cycles++;
        if (s_idle_cycles >= IDLE_TRIGGER_CYCLES) {
            s_idle_cycles = 0;
            s_triggering = 1;
            s_tag = TAG_TRIGGER;
        }
    }
    if (tag_is_run(s_run_pending) && s_run_pending != s_tag && tag_count(s_run_pending) > 0) {
        s_tag = s_run_pending;
        s_run_pending = -1;
    }
}

static void fx_reset(void)
{
    s_fx_initiated = 0;
    s_fx_phase = PH_IDLE;
    s_fx_accum = 0;
    s_fx_below = 0;
    s_aura_i = -1;
    s_sw_i = -1;
    s_bar_i = -1;
    s_start_sw_done = 0;
}

static int fx_vtec(int rpm)
{
    if (rpm >= VTEC_ON_RPM) {
        return 1;
    }
    if (s_fx_phase == PH_RUN && rpm >= VTEC_OFF_RPM) {
        return 1;
    }
    return 0;
}

static void fx_sync_spark(float speed)
{
    if (speed >= SPARK_KMH && s_n_spark > 0) {
        if (s_spark_i < 0) {
            s_spark_i = 0;
        }
        s_spark_on = 1;
    } else {
        s_spark_i = -1;
        s_spark_on = 0;
    }
}

static void fx_step_frame(void)
{
    if (s_spark_on && s_spark_i >= 0 && s_n_spark > 0) {
        s_spark_i = (s_spark_i + 1) % s_n_spark;
    }
    if (s_fx_phase == PH_RUN) {
        if (s_n_aura > 0 && s_aura_i >= 0) {
            s_aura_i = (s_aura_i + 1) % s_n_aura;
        }
        if (!s_start_sw_done) {
            if (s_n_boot > 0 && s_sw_i >= 0 && s_sw_i < s_n_boot - 1) {
                s_sw_i++;
            } else {
                s_sw_i = -1;
                s_start_sw_done = 1;
            }
        }
    } else if (s_fx_phase == PH_BAR) {
        if (s_n_bar > 0 && s_bar_i >= 0 && s_bar_i < s_n_bar - 1) {
            s_bar_i++;
        } else {
            fx_reset();
        }
    }
}

static void fx_tick(float speed, int rpm, int dt_ms)
{
    fx_sync_spark(speed);
    if (fx_vtec(rpm)) {
        s_fx_below = 0;
        if (!s_fx_initiated || s_fx_phase != PH_RUN) {
            s_fx_initiated = 1;
            s_fx_phase = PH_RUN;
            s_fx_accum = 0;
            s_aura_i = (s_n_aura > 0) ? 0 : -1;
            s_sw_i = (s_n_boot > 0) ? 0 : -1;
            s_bar_i = -1;
            s_start_sw_done = 0;
            return;
        }
    } else if (s_fx_initiated && s_fx_phase == PH_RUN) {
        s_fx_below += dt_ms;
        if (s_fx_below >= BOOST_END_MS) {
            /* One shockwave at the start. The end goes straight to the barrier. */
            s_fx_phase = PH_BAR;
            s_fx_accum = 0;
            s_aura_i = -1;
            s_sw_i = -1;
            s_bar_i = (s_n_bar > 0) ? 0 : -1;
        }
    } else if (s_fx_phase == PH_IDLE) {
        s_fx_below = 0;
    }
    if (s_fx_phase == PH_IDLE && s_spark_i < 0) {
        return;
    }
    s_fx_accum += dt_ms;
    int steps = 0;
    while (s_fx_accum >= FX_FRAME_MS && steps < 3) {
        s_fx_accum -= FX_FRAME_MS;
        fx_step_frame();
        steps++;
    }
    if (s_fx_accum > FX_FRAME_MS * 3) {
        s_fx_accum = FX_FRAME_MS * 2;
    }
}

static void blit_add_fx(uint8_t *frame, const char *prefix, int index, int x, int y)
{
    if (index < 0) {
        return;
    }
    pix_blit_add(frame, SCENE_W, SCENE_H, named(prefix, index), x, y, 1, SCENE_H);
}

static void copy_scrolled(uint8_t *frame, int src_y0, int src_y1, int off, int dst_y)
{
    gh_copy_rows(s_tile, TILE_W, src_y0, src_y1, off - VIEW_PAD, frame, SCENE_W, dst_y);
}

static int ring_x(int world, int scroll)
{
    return mod_pos(world - scroll + VIEW_PAD, RING_PERIOD);
}

static void spawn_sparkle(int x, int y)
{
    int slot = -1;
    int i;
    if (s_n_sparkle < 1) {
        return;
    }
    for (i = 0; i < SPARKLE_N; i++) {
        if (!s_sparkle[i].live) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = 0;
    }
    s_sparkle[slot].x = x;
    s_sparkle[slot].y = y;
    s_sparkle[slot].frame = 0;
    s_sparkle[slot].acc = 0;
    s_sparkle[slot].live = 1;
}

static void step_sparkles(int dt_ms)
{
    int i;
    for (i = 0; i < SPARKLE_N; i++) {
        if (!s_sparkle[i].live) {
            continue;
        }
        s_sparkle[i].acc += dt_ms;
        while (s_sparkle[i].acc >= RING_FPS_MS) {
            s_sparkle[i].acc -= RING_FPS_MS;
            s_sparkle[i].frame++;
        }
        if (s_n_sparkle < 1 || s_sparkle[i].frame >= s_n_sparkle) {
            s_sparkle[i].live = 0;
        }
    }
}

/* A ring counts when its scrolled centre crosses Sonic's front.
   _ring_seen clears once the centre wraps past the front, so a later
   lap increments again. _ring_got stays set, so the sprite stays hidden. */
static void collect_rings(int scroll)
{
    int mask = 0;
    int i;
    int gained;
    int n;
    for (i = 0; i < FIELD_RINGS; i++) {
        if (ring_x(k_rings[i], scroll) <= RING_FRONT) {
            mask |= 1 << i;
        }
    }
    gained = mask & ~s_ring_seen;
    n = 0;
    for (i = 0; i < FIELD_RINGS; i++) {
        if ((gained >> i) & 1) {
            n++;
            spawn_sparkle(ring_x(k_rings[i], scroll), RING_Y);
        }
    }
    if (n > 0) {
        s_ring_total = (s_ring_total + n) % 1000;
    }
    s_ring_seen = mask;
    s_ring_got |= gained;
}

static uint32_t chao_rnd(void)
{
    uint32_t x = s_chao_rng;
    if (x == 0) {
        x = (uint32_t)esp_timer_get_time() | 1u;
    }
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (x == 0) {
        x = 0xA5A5A5A5u;
    }
    s_chao_rng = x;
    return x;
}

static void chao_arm_gap(void)
{
    uint32_t span = (uint32_t)(CHAO_GAP_MAX_MS - CHAO_GAP_MIN_MS + 1);
    s_chao_wait = CHAO_GAP_MIN_MS + (int)(chao_rnd() % span);
}

/* Uniform among types that have all four frames, skipping the one that
   just left. The first visit may be any of the five. */
static int chao_pick_type(void)
{
    int avail[CHAO_TYPES];
    int n = 0;
    int i;
    for (i = 0; i < CHAO_TYPES; i++) {
        if (s_n_chao[i] < 4) {
            continue;
        }
        if (s_chao_joined && i == s_chao_type) {
            continue;
        }
        avail[n++] = i;
    }
    if (n < 1) {
        return s_chao_type;
    }
    return avail[chao_rnd() % (uint32_t)n];
}

void scene_chao_live(void)
{
    s_chao_live = 1;
    if (s_chao_phase == CHAO_OFF && s_chao_wait <= 0) {
        chao_arm_gap();
    }
}

static float chao_ease(float t)
{
    if (t <= 0.0f) {
        return 0.0f;
    }
    if (t >= 1.0f) {
        return 1.0f;
    }
    return t * t * (3.0f - 2.0f * t);
}

static void chao_start(int phase)
{
    s_chao_phase = phase;
    s_chao_x0 = (float)(int)s_chao_x;
    s_chao_travel = 0;
    s_chao_i = 0;
    s_chao_accum = 0;
}

static void chao_begin_leave(float speed)
{
    /* Above 80 km/h the Chao falls behind off the left, still facing right. */
    if (speed >= SPEED_FAST) {
        s_chao_exit = -1;
    } else {
        s_chao_exit = 1;
    }
    s_chao_face = 1;
    chao_start(CHAO_LEAVE);
}

static void chao_step_frame(int dt_ms)
{
    s_chao_accum += dt_ms;
    if (s_chao_accum < CHAO_FRAME_MS) {
        return;
    }
    s_chao_accum -= CHAO_FRAME_MS;
    if (s_chao_accum > CHAO_FRAME_MS) {
        s_chao_accum = CHAO_FRAME_MS;
    }
    s_chao_i = (s_chao_i + 1) & 1;
}

static void chao_bob(int dt_ms)
{
    int amp = CHAO_BOB_JOIN;
    int period = CHAO_BOB_PERIOD_MS;
    float ang;
    float ang2;
    float dy;
    if (s_chao_phase == CHAO_FOLLOW && s_chao_side_phase == CHAO_HOLD) {
        amp = CHAO_BOB_HOVER;
    }
    s_chao_bob_p += dt_ms;
    if (period < 1) {
        period = 1;
    }
    if (s_chao_bob_p >= period * 4) {
        s_chao_bob_p -= period * 4;
    }
    ang = (float)(s_chao_bob_p % period) * 6.28318530718f / (float)period;
    ang2 = (float)((s_chao_bob_p / 2) % period) * 6.28318530718f / (float)period;
    dy = sinf(ang) * (float)amp + sinf(ang2 + 1.3f) * ((float)amp * 0.35f);
    if (dy > (float)amp) {
        dy = (float)amp;
    } else if (dy < (float)-amp) {
        dy = (float)-amp;
    }
    s_chao_y = (float)CHAO_HEAD_Y + dy;
}

static int chao_drastic(float speed, int dt_ms)
{
    float delta;
    if (!s_chao_spd_ok) {
        s_chao_spd = speed;
        s_chao_spd_age = 0;
        s_chao_spd_ok = 1;
        return 0;
    }
    s_chao_spd_age += dt_ms;
    delta = speed - s_chao_spd;
    if (delta < 0.0f) {
        delta = -delta;
    }
    if (delta >= CHAO_DRASTIC_KMH && s_chao_spd_age <= CHAO_DRASTIC_MS) {
        s_chao_spd = speed;
        s_chao_spd_age = 0;
        return 1;
    }
    if (s_chao_spd_age >= CHAO_DRASTIC_MS) {
        s_chao_spd = speed;
        s_chao_spd_age = 0;
    }
    return 0;
}

static void chao_follow(int dt_ms)
{
    int limit;
    float t;
    float x_from;
    float x_to;
    s_chao_side_t += dt_ms;
    if (s_chao_side_phase == CHAO_HOLD) {
        s_chao_x = s_chao_side == 0 ? (float)CHAO_LEFT_X : (float)CHAO_RIGHT_X;
        if (s_chao_side_t >= CHAO_SIDE_HOLD_MS) {
            s_chao_side_from = s_chao_side;
            s_chao_side_to = s_chao_side ? 0 : 1;
            s_chao_side_phase = CHAO_MOVE;
            s_chao_side_t = 0;
            s_chao_x0 = (float)(int)s_chao_x;
        }
        return;
    }
    limit = CHAO_SIDE_MS;
    if (limit < 1) {
        limit = 1;
    }
    t = chao_ease((float)s_chao_side_t / (float)limit);
    x_from = s_chao_side_from == 0 ? (float)CHAO_LEFT_X : (float)CHAO_RIGHT_X;
    x_to = s_chao_side_to == 0 ? (float)CHAO_LEFT_X : (float)CHAO_RIGHT_X;
    s_chao_x = x_from + (x_to - x_from) * t;
    s_chao_face = x_to >= x_from ? 1 : 0;
    if (s_chao_side_t >= limit) {
        s_chao_side = s_chao_side_to;
        s_chao_side_phase = CHAO_HOLD;
        s_chao_side_t = 0;
        s_chao_x = x_to;
    }
}

static void chao_step(float speed, int dt_ms)
{
    int cruise;
    int leave;
    int limit;
    float t;
    float dest;
    if (s_n_chao[0] < 1) {
        return;
    }
    /* 0–80 km/h, parked included. Below 1 km/h waits until the live face. */
    cruise = speed < SPEED_FAST;
    if (!s_chao_live && speed < 1.0f) {
        cruise = 0;
    }
    if (s_chao_phase == CHAO_OFF) {
        if (s_chao_wait > 0) {
            s_chao_wait -= dt_ms;
            if (s_chao_wait < 0) {
                s_chao_wait = 0;
            }
        }
        if (s_chao_wait > 0 || !cruise) {
            chao_drastic(speed, dt_ms);
            return;
        }
        s_chao_type = chao_pick_type();
        s_chao_joined = 1;
        s_chao_x = (float)CHAO_OFF_LEFT;
        s_chao_dwell = 0;
        s_chao_side = 0;
        s_chao_side_phase = CHAO_HOLD;
        s_chao_side_t = 0;
        s_chao_face = 1;
        chao_start(CHAO_JOIN);
    }
    if (s_chao_phase == CHAO_OFF) {
        return;
    }
    leave = speed >= SPEED_FAST || chao_drastic(speed, dt_ms);
    if (s_chao_phase == CHAO_FOLLOW) {
        s_chao_dwell += dt_ms;
        if (leave || s_chao_dwell >= CHAO_DWELL_MS) {
            chao_begin_leave(speed);
            chao_bob(dt_ms);
            return;
        }
        chao_follow(dt_ms);
        chao_step_frame(dt_ms);
        chao_bob(dt_ms);
        return;
    }
    if (s_chao_phase == CHAO_JOIN && leave) {
        chao_begin_leave(speed);
        chao_bob(dt_ms);
        return;
    }
    limit = s_chao_phase == CHAO_JOIN ? CHAO_JOIN_MS : CHAO_LEAVE_MS;
    s_chao_travel += dt_ms;
    if (s_chao_travel > limit) {
        s_chao_travel = limit;
    }
    t = chao_ease((float)s_chao_travel / (float)(limit > 0 ? limit : 1));
    if (s_chao_phase == CHAO_JOIN) {
        dest = (float)CHAO_LEFT_X;
        s_chao_face = 1;
    } else if (s_chao_exit < 0) {
        dest = (float)CHAO_OFF_LEFT;
        s_chao_face = 1;
    } else {
        dest = (float)CHAO_OFF_RIGHT;
        s_chao_face = 1;
    }
    s_chao_x = s_chao_x0 + (dest - s_chao_x0) * t;
    if (t >= 1.0f) {
        if (s_chao_phase == CHAO_JOIN) {
            s_chao_phase = CHAO_FOLLOW;
            s_chao_x = (float)CHAO_LEFT_X;
            s_chao_side = 0;
            s_chao_side_phase = CHAO_HOLD;
            s_chao_side_t = 0;
            s_chao_dwell = 0;
            s_chao_i = 0;
            s_chao_accum = 0;
            s_chao_face = 1;
        } else {
            s_chao_phase = CHAO_OFF;
            chao_arm_gap();
        }
        chao_bob(dt_ms);
        return;
    }
    chao_step_frame(dt_ms);
    chao_bob(dt_ms);
}

static void chao_draw(uint8_t *frame)
{
    const pix_frame_t *fr;
    int idx;
    int x;
    int y;
    if (s_chao_phase == CHAO_OFF || s_chao_type < 0 || s_chao_type >= CHAO_TYPES) {
        return;
    }
    if (s_n_chao[s_chao_type] < 1) {
        return;
    }
    /* Amy, Knuckles, Sonic, and Tails pack chase in 0–1 and hover in
       2–3. Normal is packed the other way: 0–1 hover, 2–3 chase.
       Mirror the chase pose only on the leftward side change. The
       exit off the left keeps face = 1. Hover is never mirrored. */
    {
        int hover = s_chao_phase == CHAO_FOLLOW && s_chao_side_phase == CHAO_HOLD;
        int normal = s_chao_type == 0;
        if (hover == normal) {
            idx = s_chao_i & 1;
        } else {
            idx = 2 + (s_chao_i & 1);
        }
        if (idx >= s_n_chao[s_chao_type]) {
            return;
        }
        fr = named(k_chao_name[s_chao_type], idx);
        x = (int)s_chao_x;
        y = (int)s_chao_y;
        if (hover || s_chao_face) {
            pix_blit(frame, SCENE_W, SCENE_H, fr, x, y, 1, SCENE_H, 1);
        } else {
            pix_blit_mirror(frame, SCENE_W, SCENE_H, fr, x, y, 1, SCENE_H, 1);
        }
    }
}

void scene_draw(uint8_t *frame, int rpm, float spd_kmh, int tps, int clt,
                int boost, uint32_t step, float dt_s)
{
    (void)tps;
    (void)clt;
    (void)boost;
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
    int dt_ms = (int)(dt_s * 1000.0f + 0.5f);
    chao_step(spd_kmh, dt_ms);
    /* Atom rate is 0.08 source px per 66 ms, times 5 so the world matches
       the zoom. The 0.05 s cap and the 0.25 / 0.60 / 1.0 parallax stay. */
    s_scroll += spd_kmh * (0.08f * (1000.0f / 66.0f) * 5.0f) * dt_s;
    anim_tick(spd_kmh, rpm, dt_ms);
    fx_tick(spd_kmh, rpm, dt_ms);

    int scroll = (int)s_scroll;
    collect_rings(scroll);
    step_sparkles(dt_ms);
    int off_c = mod_pos((int)(s_scroll * 0.25f), TILE_W);
    int off_w = mod_pos((int)(s_scroll * 0.60f), TILE_W);
    int off_g = mod_pos(scroll, TILE_W);
    memset(frame, 0, (size_t)SCENE_W * SCENE_H * 2);
    /* Top brim continues the sky dither, on the cloud scroll. The top of
       far_bg alternates one dither row and one flat row. */
    for (int i = 0; i < VIEW_PAD; i++) {
        int src = ((VIEW_PAD - i) & 1) ? 1 : 0;
        copy_scrolled(frame, src, src + 1, off_c, i);
    }
    copy_scrolled(frame, 0, HORIZON, off_c, VIEW_PAD);
    copy_scrolled(frame, HORIZON, GRASS_Y, off_w, HORIZON + VIEW_PAD);
    copy_scrolled(frame, GRASS_Y, TILE_H, off_g, GRASS_Y + VIEW_PAD);

    for (int i = 0; i < 6; i++) {
        blit_anchor(frame, pix_find(k_props[i]), k_prop_x[i] - off_g + VIEW_PAD, FEET_Y);
    }

    if (s_n_rings > 0) {
        int ring_i = (int)(step % (uint32_t)s_n_rings);
        const pix_frame_t *ring = named("rings", ring_i);
        for (int i = 0; i < FIELD_RINGS; i++) {
            int x;
            if ((s_ring_got >> i) & 1) {
                continue;
            }
            x = ring_x(k_rings[i], scroll);
            if (x > SCENE_W + 40) {
                x -= RING_PERIOD;
            }
            if (x > -40 && x < SCENE_W + 40) {
                pix_blit(frame, SCENE_W, SCENE_H, ring, x, RING_Y, 1, SCENE_H, 1);
            }
        }
    }
    if (s_n_sparkle > 0) {
        for (int i = 0; i < SPARKLE_N; i++) {
            const pix_frame_t *sp;
            if (!s_sparkle[i].live) {
                continue;
            }
            sp = named("rings_sparkle", s_sparkle[i].frame);
            pix_blit(frame, SCENE_W, SCENE_H, sp, s_sparkle[i].x, s_sparkle[i].y,
                     1, SCENE_H, 1);
        }
    }

    if (s_anim_i < 0) {
        s_anim_i = 0;
    }
    if (s_anim_i >= tag_count(s_tag) && tag_count(s_tag) > 0) {
        s_anim_i = tag_count(s_tag) - 1;
    }
    pix_blit(frame, SCENE_W, SCENE_H, named(tag_prefix(s_tag), s_anim_i),
             FEET_X, FEET_Y, 1, SCENE_H, 1);
    chao_draw(frame);

    blit_add_fx(frame, "fx_aura", s_aura_i, AURA_X, AURA_Y);
    blit_add_fx(frame, "fx_boot", s_sw_i, BOOT_X, BOOT_Y);
    blit_add_fx(frame, "fx_bar", s_bar_i, BAR_X, BAR_Y);
    blit_add_fx(frame, "fx_spark", s_spark_i, SPARK_X, SPARK_Y);

    /* s_ring_total stays in RAM for the session. The 720 tach face paints
       km/h in this opening, so the old ring HUD is not drawn on top of it. */
    (void)s_ring_total;
}
