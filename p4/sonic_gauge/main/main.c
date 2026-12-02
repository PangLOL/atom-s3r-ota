/*
 * Sonic gauge for the Waveshare ESP32-P4 720x720 panel.
 *
 * pixidx.bin is the Atom pack, unchanged. The scene is 144x144 source
 * pixels and each one is copied into a 5x5 square, so the picture fills
 * the 720 panel with no repeated-edge rim. Presented on a 33333 us slot
 * so the target is a locked 30 fps. Sprite frames stay on the 15 fps
 * clock. Boost sequences the packed aura, shockwave, barrier, and sparks,
 * and every one of those layers is a saturating add. Index 0 stays empty.
 * The tach is the saber-glow dial. The scene is still nearest-neighbor
 * zoomed: the PPA scaler is bilinear and would blur these pixels. The
 * PPA blends the static plates. The sweep and the speed digits stay on
 * the CPU. Samples are the 16-byte gauge-link packet.
 *
 * Boot shows the clay splash from the splash partition, fades it to black,
 * fades the empty dial up, then plays the opening before live operation.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"

#include "face.h"
#include "gh_blit.h"
#include "pix6.h"
#include "radio.h"
#include "scene.h"
#include "splash.h"

static const char *TAG = "sonic";

static int s_hold_ok;
static int s_hold_rpm;
static float s_hold_spd;
/* Packet count already painted. -1 so the first live packet is new. */
static int s_arc_pkts = -1;

#define DST 720
#define SCALE 5
#define ORIGIN ((DST - SCENE_W * SCALE) / 2)
#define FRAME_US 33333
#define ANIM_US 66667
#define FADE_FRAMES 12
#define INTRO_STEP 5
#define SPIN_FRAMES 39
#define FLASH_FRAMES 8
#define SETTLE_FRAMES 45

extern const uint8_t pixidx_bin_start[] asm("_binary_pixidx_bin_start");
extern const uint8_t pixidx_bin_end[] asm("_binary_pixidx_bin_end");

static esp_lcd_panel_handle_t s_panel;
static uint8_t *s_play;
static void *s_fb[2];
static int s_which;
static int s_primed;
static int s_tach_ok;
static int s_radio_ok;

static void expand_row(const uint8_t *src, uint16_t *line)
{
    uint16_t left = (uint16_t)src[0] | ((uint16_t)src[1] << 8);
    uint16_t right = (uint16_t)src[(SCENE_W - 1) * 2] | ((uint16_t)src[(SCENE_W - 1) * 2 + 1] << 8);
    for (int i = 0; i < ORIGIN; i++) {
        line[i] = left;
    }
    uint16_t *p = line + ORIGIN;
    for (int x = 0; x < SCENE_W; x++) {
        uint16_t c = (uint16_t)src[x * 2] | ((uint16_t)src[x * 2 + 1] << 8);
        p[0] = c;
        p[1] = c;
        p[2] = c;
        p[3] = c;
        p[4] = c;
        p += SCALE;
    }
    for (int i = 0; i < ORIGIN; i++) {
        line[ORIGIN + SCENE_W * SCALE + i] = right;
    }
}

static void zoom_frame(const uint8_t *src, uint16_t *dst)
{
    static uint16_t line[DST];
    expand_row(src, line);
    for (int y = 0; y < ORIGIN; y++) {
        memcpy(dst + y * DST, line, DST * sizeof(uint16_t));
    }
    for (int sy = 0; sy < SCENE_H; sy++) {
        expand_row(src + (size_t)sy * SCENE_W * 2, line);
        uint16_t *row = dst + (ORIGIN + sy * SCALE) * DST;
        for (int k = 0; k < SCALE; k++) {
            memcpy(row + k * DST, line, DST * sizeof(uint16_t));
        }
    }
    for (int y = ORIGIN + SCENE_H * SCALE; y < DST; y++) {
        memcpy(dst + y * DST, line, DST * sizeof(uint16_t));
    }
}

static void wait_until(int64_t deadline)
{
    int64_t now = esp_timer_get_time();
    if (now >= deadline) {
        return;
    }
    int64_t remain = deadline - now;
    if (remain > 2000) {
        vTaskDelay(pdMS_TO_TICKS((int)((remain - 1000) / 1000)));
    }
    while (esp_timer_get_time() < deadline) {
    }
}

static void present_fb(uint16_t *fb)
{
    esp_err_t err;
    if (s_panel == 0 || fb == 0) {
        return;
    }
    err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, DST, DST, fb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw failed %s", esp_err_to_name(err));
    } else {
        s_which ^= 1;
    }
}

/* tach_* drives the dial. scene_* drives Sonic. They differ during the opening. */
static void render_gauge(uint16_t *dest, int tach_rpm, float tach_spd,
                         int scene_rpm, float scene_spd, int tps, int clt,
                         uint32_t anim, float dt, int fresh, int seen)
{
    if (s_panel && s_tach_ok && !s_primed) {
        scene_draw(s_play, scene_rpm, scene_spd, tps, clt, 0, anim, dt);
        if (!fresh && seen) {
            gh_fill_rect(s_play, SCENE_W, SCENE_H, 1, 1, 5, 5, pix_rgb(0xFF1744));
        }
        face_zoom(s_play);
        s_primed = 1;
    }
    if (s_panel && s_tach_ok && s_primed) {
        if (!face_blend_begin(dest, tach_rpm, tach_spd)) {
            scene_draw(s_play, scene_rpm, scene_spd, tps, clt, 0, anim, dt);
            zoom_frame(s_play, dest);
        } else {
            scene_draw(s_play, scene_rpm, scene_spd, tps, clt, 0, anim, dt);
            if (!fresh && seen) {
                gh_fill_rect(s_play, SCENE_W, SCENE_H, 1, 1, 5, 5, pix_rgb(0xFF1744));
            }
            face_zoom(s_play);
            face_blend_end(dest, tach_spd);
        }
    } else if (s_panel) {
        scene_draw(s_play, scene_rpm, scene_spd, tps, clt, 0, anim, dt);
        if (!fresh && seen) {
            gh_fill_rect(s_play, SCENE_W, SCENE_H, 1, 1, 5, 5, pix_rgb(0xFF1744));
        }
        zoom_frame(s_play, dest);
    }
}

static int reel_digit(int frame, int land, int step)
{
    if (frame >= land) {
        return 7;
    }
    if (step < 1) {
        step = 1;
    }
    return (frame * step + 3) % 10;
}

static float smooth(float u)
{
    if (u < 0.0f) {
        u = 0.0f;
    }
    if (u > 1.0f) {
        u = 1.0f;
    }
    return u * u * (3.0f - 2.0f * u);
}

static void apply_hold(const radio_sample_t *sample, int *fresh, int *rpm, float *spd,
                       int *tps, int *clt)
{
    *fresh = sample->seen && sample->age_ms <= 500;
    if (*fresh) {
        s_hold_rpm = sample->rpm;
        s_hold_spd = sample->spd_kmh;
        s_hold_ok = 1;
    }
    *rpm = s_hold_ok ? s_hold_rpm : 0;
    *spd = s_hold_ok ? s_hold_spd : 0.0f;
    *tps = *fresh ? sample->tps : 0;
    *clt = *fresh ? sample->clt : 0;
}

static void sample_live(int *rpm, float *spd, int *tps, int *clt, int *fresh, int *seen)
{
    radio_sample_t sample;
    radio_sample(&sample);
    *seen = sample.seen;
    apply_hold(&sample, fresh, rpm, spd, tps, clt);
}

/* A new gauge packet during the idle gap starts the paint. The present
   itself stays on the 33333 us grid. */
static int packet_waiting(const radio_sample_t *sample)
{
    return sample->seen && sample->age_ms <= 500 && sample->packets != s_arc_pkts;
}

static void wait_paint(int64_t deadline, radio_sample_t *sample, int *early)
{
    *early = 0;
    while (esp_timer_get_time() + 500 < deadline) {
        radio_sample(sample);
        if (packet_waiting(sample)) {
            *early = 1;
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

static void pace(int64_t *next, int64_t t0, int64_t *draw_max, int *presents, int *overruns)
{
    int64_t draw_us = esp_timer_get_time() - t0;
    if (draw_us > *draw_max) {
        *draw_max = draw_us;
    }
    (*presents)++;
    *next += FRAME_US;
    if (esp_timer_get_time() > *next) {
        int64_t late = esp_timer_get_time() - *next;
        int skipped = (int)(late / FRAME_US) + 1;
        *overruns += skipped;
        *next += (int64_t)skipped * FRAME_US;
    } else {
        wait_until(*next);
    }
}

void app_main(void)
{
    esp_lcd_panel_io_handle_t io = 0;
    esp_err_t err;
    int direct = 0;
    int64_t next_present = 0;
    int64_t prev_us = 0;
    int64_t last_log = 0;
    int last_packets = 0;
    uint32_t last_age = 0;
    int presents = 0;
    int overruns = 0;
    int64_t draw_max = 0;
    uint16_t *scratch = 0;
    int splash = 0;

    ESP_LOGI(TAG, "sonic-gauge boot");

    err = bsp_display_new(NULL, &s_panel, &io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw failed init %s", esp_err_to_name(err));
        s_panel = 0;
    } else {
        /* new() can light the panel while both DPI buffers are still
           the white fill. Hold the lamp off until a real frame is in. */
        bsp_display_backlight_off();
        ESP_LOGI(TAG, "panel up");
    }
    if (s_panel && esp_lcd_dpi_panel_get_frame_buffer(s_panel, 2, &s_fb[0], &s_fb[1]) == ESP_OK) {
        direct = 1;
    } else {
        s_fb[0] = heap_caps_aligned_alloc(64, (size_t)DST * DST * sizeof(uint16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_fb[1] = heap_caps_aligned_alloc(64, (size_t)DST * DST * sizeof(uint16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_which = direct ? 1 : 0;
    if (s_fb[0]) {
        memset(s_fb[0], 0, (size_t)DST * DST * sizeof(uint16_t));
    }
    if (s_fb[1]) {
        memset(s_fb[1], 0, (size_t)DST * DST * sizeof(uint16_t));
    }
    if (s_panel && s_fb[0]) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, DST, DST, s_fb[0]);
    }
    /* fb[0] is the black frame on screen. The next present writes the other. */
    if (s_fb[1]) {
        s_which = 1;
    }
    if (s_panel && s_fb[0] && s_fb[1] && splash_open(s_panel, s_fb[0], s_fb[1])) {
        uint16_t *shown = s_fb[0];
        splash = 1;
        /* Lamp comes up on black, then the still fades in. The full still
           is not what the lamp first shows. */
        bsp_display_backlight_on();
        next_present = esp_timer_get_time();
        for (int i = 1; i <= FADE_FRAMES; i++) {
            int64_t t0 = esp_timer_get_time();
            unsigned mul = (unsigned)(i * 256 / FADE_FRAMES);
            uint16_t *dest = s_fb[s_which];
            splash_dim_still(dest, mul);
            present_fb(dest);
            shown = dest;
            pace(&next_present, t0, &draw_max, &presents, &overruns);
        }
        /* The idle buffer still holds an earlier fade step. The first
           animation flip would strobe it if it is left dim. */
        splash_dim_still(s_fb[s_which], 256);
        splash_note_shown(shown);
        splash_play();
    } else if (s_panel) {
        bsp_display_backlight_on();
    }

    {
        size_t pack_len = (size_t)(pixidx_bin_end - pixidx_bin_start);
        if (!pix_load(pixidx_bin_start, pack_len)) {
            ESP_LOGE(TAG, "pack reject %u", (unsigned)pack_len);
            return;
        }
        ESP_LOGI(TAG, "pack frames %d", pix_count());
    }
    if (!scene_prepare()) {
        return;
    }
    s_tach_ok = face_prepare();
    if (!s_tach_ok) {
        ESP_LOGW(TAG, "tach overlay unavailable");
    }
    s_radio_ok = radio_start();
    if (!s_radio_ok) {
        ESP_LOGE(TAG, "radio failed");
    }

    s_play = heap_caps_malloc((size_t)SCENE_W * SCENE_H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    scratch = heap_caps_aligned_alloc(64, (size_t)DST * DST * sizeof(uint16_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_play == 0 || s_fb[0] == 0 || s_fb[1] == 0) {
        ESP_LOGE(TAG, "framebuffer alloc failed");
        return;
    }
    ESP_LOGI(TAG, "present slot %d us anim %d us %s", FRAME_US, ANIM_US, direct ? "direct" : "copy");

    if (!splash && s_panel && s_fb[0]) {
        memset(s_fb[0], 0, (size_t)DST * DST * sizeof(uint16_t));
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, DST, DST, s_fb[0]);
    }
    if (s_tach_ok && scratch) {
        int stable = 0;
        int frames = 0;
        int64_t warm_max = 0;
        face_set_catchup(1);
        while (frames < 90) {
            int rpm, tps, clt, fresh, seen;
            float spd;
            int64_t t0 = esp_timer_get_time();
            float dt = FRAME_US / 1000000.0f;
            uint32_t anim = (uint32_t)(t0 / ANIM_US);
            sample_live(&rpm, &spd, &tps, &clt, &fresh, &seen);
            render_gauge(scratch, rpm, spd, rpm, spd, tps, clt, anim, dt, fresh, seen);
            frames++;
            if (esp_timer_get_time() - t0 > warm_max) {
                warm_max = esp_timer_get_time() - t0;
            }
            if (face_caught_up() && esp_timer_get_time() - t0 <= FRAME_US) {
                stable++;
            } else {
                stable = 0;
            }
            if (face_caught_up() && frames >= 30 && stable >= 8) {
                break;
            }
        }
        ESP_LOGI(TAG, "warmup frames %d max %lld", frames, (long long)warm_max);
        face_marks_begin();
        face_set_catchup(INTRO_STEP);
        face_set_readout(-1, -1, -1);
        {
            int guard = 0;
            int rpm, tps, clt, fresh, seen;
            float spd;
            int64_t t0 = esp_timer_get_time();
            sample_live(&rpm, &spd, &tps, &clt, &fresh, &seen);
            render_gauge(scratch, 0, 0.0f, rpm, spd, tps, clt,
                         (uint32_t)(t0 / ANIM_US), FRAME_US / 1000000.0f, fresh, seen);
            while (!face_caught_up() && guard < 80) {
                t0 = esp_timer_get_time();
                sample_live(&rpm, &spd, &tps, &clt, &fresh, &seen);
                render_gauge(scratch, 0, 0.0f, rpm, spd, tps, clt,
                             (uint32_t)(t0 / ANIM_US), FRAME_US / 1000000.0f, fresh, seen);
                guard++;
            }
        }
        if (splash) {
            uint16_t *on;
            splash_stop(scratch);
            /* The player flipped on its own clock. The next fade has to
               write the idle buffer, not the one still being scanned. */
            on = splash_shown();
            if (on == s_fb[0] && s_fb[1] != 0) {
                s_which = 1;
            } else {
                s_which = 0;
            }
        } else {
            memset(scratch, 0, (size_t)DST * DST * sizeof(uint16_t));
        }
        next_present = esp_timer_get_time();
        if (splash) {
        for (int i = FADE_FRAMES - 1; i >= 0; i--) {
            int64_t t0 = esp_timer_get_time();
            unsigned mul = (unsigned)(i * 256 / FADE_FRAMES);
            uint16_t *dest = s_fb[s_which];
            splash_dim(dest, scratch, mul);
            present_fb(dest);
            pace(&next_present, t0, &draw_max, &presents, &overruns);
        }
        }
        for (int i = 1; i <= FADE_FRAMES; i++) {
            int rpm, tps, clt, fresh, seen;
            float spd;
            int64_t t0 = esp_timer_get_time();
            float dt = prev_us ? (float)(t0 - prev_us) / 1000000.0f : (FRAME_US / 1000000.0f);
            uint32_t anim = (uint32_t)(t0 / ANIM_US);
            unsigned mul = (unsigned)(i * 256 / FADE_FRAMES);
            uint16_t *dest = s_fb[s_which];
            prev_us = t0;
            sample_live(&rpm, &spd, &tps, &clt, &fresh, &seen);
            render_gauge(scratch, 0, spd, rpm, spd, tps, clt, anim, dt, fresh, seen);
            splash_dim(dest, scratch, mul);
            present_fb(dest);
            pace(&next_present, t0, &draw_max, &presents, &overruns);
        }
        {
            int mode = 0;
            int spin_f = 0;
            int flash_f = 0;
            int settle_f = 0;
            int settle_rpm = 0;
            int settle_spd = 0;
            int tach = 0;
            ESP_LOGI(TAG, "intro");
            while (1) {
                int rpm, tps, clt, fresh, seen;
                float spd;
                int done = 0;
                int64_t t0 = esp_timer_get_time();
                float dt = prev_us ? (float)(t0 - prev_us) / 1000000.0f : (FRAME_US / 1000000.0f);
                uint32_t anim = (uint32_t)(t0 / ANIM_US);
                uint16_t *dest = s_fb[s_which];
                prev_us = t0;
                sample_live(&rpm, &spd, &tps, &clt, &fresh, &seen);
                if (mode == 0) {
                    int h;
                    int tens;
                    int o;
                    face_set_catchup(spin_f < 2 ? 1 : INTRO_STEP);
                    h = reel_digit(spin_f, 22, 1);
                    tens = reel_digit(spin_f, 30, 2);
                    o = reel_digit(spin_f, 38, 3);
                    face_set_readout(h, tens, o);
                    tach = 8000;
                    spin_f++;
                    if (spin_f > SPIN_FRAMES) {
                        mode = 1;
                        flash_f = 0;
                    }
                } else if (mode == 1) {
                    if ((flash_f & 1) == 0) {
                        face_set_readout(7, 7, 7);
                    } else {
                        face_set_readout(-1, -1, -1);
                    }
                    tach = 8000;
                    flash_f++;
                    if (flash_f >= FLASH_FRAMES && face_caught_up()) {
                        mode = 2;
                        settle_f = 0;
                        settle_rpm = rpm;
                        settle_spd = (int)(spd + 0.5f);
                        if (settle_spd < 0) {
                            settle_spd = 0;
                        }
                        if (settle_spd > 777) {
                            settle_spd = 777;
                        }
                    } else if (flash_f >= FLASH_FRAMES) {
                        face_set_readout(7, 7, 7);
                    }
                } else {
                    float u = smooth((float)(settle_f + 1) / (float)SETTLE_FRAMES);
                    int show = settle_spd + (int)((777 - settle_spd) * (1.0f - u) + 0.5f);
                    int want = settle_rpm + (int)((8000 - settle_rpm) * (1.0f - u) + 0.5f);
                    face_set_readout(show / 100, (show / 10) % 10, show % 10);
                    tach = want;
                    settle_f++;
                    if (settle_f >= SETTLE_FRAMES) {
                        done = 1;
                    }
                }
                render_gauge(dest, tach, spd, rpm, spd, tps, clt, anim, dt, fresh, seen);
                present_fb(dest);
                pace(&next_present, t0, &draw_max, &presents, &overruns);
                if (done && face_caught_up()) {
                    break;
                }
            }
        }
        face_marks_end();
        face_set_readout(-2, -2, -2);
        face_set_catchup(0);
        presents = 0;
        overruns = 0;
        draw_max = 0;
        last_log = 0;
        prev_us = 0;
        ESP_LOGI(TAG, "live");
    } else if (splash) {
        splash_stop(0);
    }
    scene_chao_live();

    while (1) {
        radio_sample_t sample;
        int early = 0;
        int fresh = 0;
        int rpm = 0;
        int tps = 0;
        int clt = 0;
        float spd = 0.0f;
        int64_t t0;
        int64_t paint_end;
        int64_t pre_present;
        int64_t draw_us;
        float dt;
        uint32_t anim;
        uint16_t *dest;
        memset(&sample, 0, sizeof(sample));
        if (next_present == 0) {
            next_present = esp_timer_get_time();
        }
        /* Paint when the packet lands. Flip the panel on the grid. */
        wait_paint(next_present, &sample, &early);
        if (!early) {
            wait_until(next_present);
            radio_sample(&sample);
        }
        t0 = esp_timer_get_time();
        /* A stale gap used to force rpm and speed to 0, so a sweep hitch
           froze Sonic and the scroll. Keep the last live pair for the scene.
           The log still prints the sample's real age. */
        apply_hold(&sample, &fresh, &rpm, &spd, &tps, &clt);
        if (fresh) {
            s_arc_pkts = sample.packets;
        }
        dt = prev_us ? (float)(t0 - prev_us) / 1000000.0f : (FRAME_US / 1000000.0f);
        prev_us = t0;
        anim = (uint32_t)(t0 / ANIM_US);
        dest = s_fb[s_which];
        render_gauge(dest, rpm, spd, rpm, spd, tps, clt, anim, dt, fresh, sample.seen);
        /* The scene stays on this slot. When the draw finished with
           time before the flip, show it now and repaint the same scene
           with a newer arc for the deadline. A second full scene does
           not fit in 33333 us. */
        {
            int held = 0;
            if (s_panel && s_tach_ok && next_present - esp_timer_get_time() > 16000) {
                present_fb(dest);
                presents++;
                held = 1;
                radio_sample(&sample);
                apply_hold(&sample, &fresh, &rpm, &spd, &tps, &clt);
                if (fresh) {
                    s_arc_pkts = sample.packets;
                }
                if (face_arc_refresh(s_fb[s_which], rpm, spd) &&
                    esp_timer_get_time() < next_present) {
                    dest = s_fb[s_which];
                    held = 0;
                }
            }
            paint_end = esp_timer_get_time();
            if (esp_timer_get_time() < next_present) {
                wait_until(next_present);
            }
            pre_present = esp_timer_get_time();
            if (s_panel && !held) {
                present_fb(dest);
                presents++;
            }
        }
        draw_us = (paint_end - t0) + (esp_timer_get_time() - pre_present);
        if (draw_us > draw_max) {
            draw_max = draw_us;
        }
        next_present += FRAME_US;
        if (esp_timer_get_time() > next_present) {
            int64_t late = esp_timer_get_time() - next_present;
            int skipped = (int)(late / FRAME_US) + 1;
            overruns += skipped;
            next_present += (int64_t)skipped * FRAME_US;
        }
        int64_t wall = esp_timer_get_time();
        if (last_log == 0) {
            last_log = wall;
        }
        if (wall - last_log >= 1000000) {
            int pkts = sample.packets - last_packets;
            last_packets = sample.packets;
            int64_t zm = 0;
            int64_t sw = 0;
            int64_t pp = 0;
            int64_t dg = 0;
            face_split(&zm, &sw, &pp, &dg);
            unsigned baked = 0;
            int iram = 0;
            int runs = 0;
            face_mem(&baked, &iram, &runs);
            ESP_LOGI(TAG,
                     "hz rpm=%d spd=%.1f tps=%d clt=%d flags=0x%02x seq=%d age=%u pkts=%d bad=%d/%d/%d draw=%lld max=%lld face=%lld fps=%d over=%d radio=%d zm=%lld sw=%lld pp=%lld dg=%lld bk=%u ram=%s run=%d",
                     rpm, spd, tps, clt, sample.flags, sample.seq, (unsigned)sample.age_ms, pkts,
                     sample.bad_magic, sample.bad_len, sample.bad_crc,
                     (long long)draw_us, (long long)draw_max, (long long)face_last_us(),
                     presents, overruns, s_radio_ok,
                     (long long)zm, (long long)sw, (long long)pp, (long long)dg,
                     baked, iram ? "iram" : "psram", runs);
            if (sample.seen && sample.age_ms > 1000 && last_age <= 1000) {
                ESP_LOGW(TAG, "now gap %u", (unsigned)sample.age_ms);
            }
            last_age = sample.age_ms;
            presents = 0;
            overruns = 0;
            draw_max = 0;
            last_log = wall;
        }
    }
}
