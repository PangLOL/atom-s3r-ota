/*
 * Boot splash. One JPEG at a time from the splash partition, decoded with
 * the P4 hardware JPEG decoder into RGB565. The pack is not kept in RAM.
 *
 * Layout (little-endian), flashed at 0x320000:
 *   char magic[4] = "SPLH"
 *   u16 version = 1
 *   u16 count = 73          // 0 = still, 1..72 = f0000..f0071
 *   u32 max_jpeg
 *   u32 hold0_us = 2000000
 *   u32 play_us = 3000000
 *   u32 hold_us = 5000000
 *   u16 fps = 24
 *   u16 nframes = 72
 *   {u32 offset, u32 size} count
 *   JPEG bytes
 *
 * First COM8 flash after this partition exists, in addition to the app:
 *   esptool.py --chip esp32p4 -p COM8 -b 460800 write_flash --flash_size 32MB \
 *     0x10000 build/partition_table/partition-table.bin \
 *     0x20000 build/sonic_gauge.bin \
 *     0x320000 p4/sonic_gauge/splash.bin
 * Later app-only writes at 0x20000 keep this pack. Do not open COM6.
 */

#include "splash.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/jpeg_decode.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"

static const char *TAG = "splash";

#define SPLASH_W 720
#define PIXELS ((size_t)SPLASH_W * (size_t)SPLASH_W)

static const esp_partition_t *s_part;
static jpeg_decoder_handle_t s_dec;
static uint8_t *s_jpeg;
static uint8_t *s_rgb;
static size_t s_rgb_cap;
static uint32_t s_max_jpeg;
static uint16_t s_count;
static uint32_t s_hold0;
static uint32_t s_play;
static uint32_t s_hold;
static uint16_t s_fps;
static uint16_t s_nframes;
static uint32_t *s_off;
static uint32_t *s_len;
static esp_lcd_panel_handle_t s_panel;
static uint16_t *s_fb[2];
static int s_which;
static int s_have;
static volatile int s_stop;
static SemaphoreHandle_t s_done;
static TaskHandle_t s_task;
static int s_last = -2;
static int s_hooked;
/* DPI restarts the scan of cur_fb_index when a refresh finishes. Copying the
   next JPEG into a buffer before that restart has left it is a torn frame. */
static uint32_t s_vsync_gen;
static uint32_t s_flip_gen;

/* Short sleeps so splash_stop is noticed during the hold, not a frame later. */
static void wait_until(int64_t deadline)
{
    while (!s_stop && esp_timer_get_time() + 2000 < deadline) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    while (!s_stop && esp_timer_get_time() < deadline) {
    }
}

static int64_t frame_period_us(void)
{
    if (s_fps < 1) {
        return 41667;
    }
    return 1000000 / (int64_t)s_fps;
}

static int read_hdr(void)
{
    uint8_t hdr[32];
    uint32_t table;
    uint16_t i;
    if (esp_partition_read(s_part, 0, hdr, sizeof(hdr)) != ESP_OK) {
        return 0;
    }
    if (memcmp(hdr, "SPLH", 4) != 0) {
        ESP_LOGE(TAG, "bad magic");
        return 0;
    }
    s_count = (uint16_t)hdr[6] | ((uint16_t)hdr[7] << 8);
    memcpy(&s_max_jpeg, hdr + 8, 4);
    memcpy(&s_hold0, hdr + 12, 4);
    memcpy(&s_play, hdr + 16, 4);
    memcpy(&s_hold, hdr + 20, 4);
    s_fps = (uint16_t)hdr[24] | ((uint16_t)hdr[25] << 8);
    s_nframes = (uint16_t)hdr[26] | ((uint16_t)hdr[27] << 8);
    if (s_count < 2 || s_count > 80 || s_fps == 0 || s_nframes + 1u != s_count) {
        ESP_LOGE(TAG, "bad header count %u", (unsigned)s_count);
        return 0;
    }
    if (s_max_jpeg < 1024 || s_max_jpeg > 256 * 1024) {
        return 0;
    }
    s_off = heap_caps_malloc((size_t)s_count * sizeof(uint32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_len = heap_caps_malloc((size_t)s_count * sizeof(uint32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_off == 0 || s_len == 0) {
        return 0;
    }
    table = 28;
    for (i = 0; i < s_count; i++) {
        uint8_t ent[8];
        if (esp_partition_read(s_part, table, ent, 8) != ESP_OK) {
            return 0;
        }
        memcpy(&s_off[i], ent, 4);
        memcpy(&s_len[i], ent + 4, 4);
        if (s_len[i] == 0 || s_len[i] > s_max_jpeg) {
            return 0;
        }
        if ((uint64_t)s_off[i] + s_len[i] > s_part->size) {
            return 0;
        }
        table += 8;
    }
    return 1;
}

/* Decode one JPEG into the offscreen RGB565 buffer. The panel buffers are
   not written here. slot -1 is the still. */
static int decode_jpeg(int slot)
{
    jpeg_decode_cfg_t cfg;
    uint32_t got = 0;
    unsigned slot_u;
    if (slot < 0) {
        slot_u = 0;
    } else {
        slot_u = (unsigned)slot + 1u;
    }
    if (slot_u >= s_count || s_dec == 0 || s_rgb == 0) {
        return 0;
    }
    if (esp_partition_read(s_part, s_off[slot_u], s_jpeg, s_len[slot_u]) != ESP_OK) {
        return 0;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
    cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
    cfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
    if (jpeg_decoder_process(s_dec, &cfg, s_jpeg, s_len[slot_u], s_rgb,
                             (uint32_t)s_rgb_cap, &got) != ESP_OK) {
        ESP_LOGE(TAG, "jpeg slot %d", slot);
        return 0;
    }
    return got >= PIXELS * sizeof(uint16_t);
}

static void present(uint16_t *fb)
{
    if (s_panel == 0 || fb == 0) {
        return;
    }
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, SPLASH_W, SPLASH_W, fb);
}

static bool IRAM_ATTR splash_on_refresh(esp_lcd_panel_handle_t panel,
                                        esp_lcd_dpi_panel_event_data_t *edata, void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    __atomic_fetch_add(&s_vsync_gen, 1, __ATOMIC_RELEASE);
    return false;
}

static uint32_t vsync_now(void)
{
    return __atomic_load_n(&s_vsync_gen, __ATOMIC_ACQUIRE);
}

static void hook_vsync(int on)
{
    esp_lcd_dpi_panel_event_callbacks_t cbs;
    if (s_panel == 0) {
        return;
    }
    memset(&cbs, 0, sizeof(cbs));
    if (on) {
        cbs.on_refresh_done = splash_on_refresh;
    }
    if (esp_lcd_dpi_panel_register_event_callbacks(s_panel, &cbs, NULL) == ESP_OK && on) {
        s_hooked = 1;
        ESP_LOGI(TAG, "refresh hook");
    } else if (on) {
        s_hooked = 0;
        ESP_LOGW(TAG, "refresh hook missing");
    } else {
        s_hooked = 0;
    }
}

/* Block until a refresh has started since the last flip. That refresh is
   scanning the buffer on screen, so the other one is idle. */
static void wait_scan_settled(void)
{
    uint32_t seen = s_flip_gen;
    int64_t deadline = esp_timer_get_time() + (s_hooked ? 20000 : 17000);
    if (!s_hooked) {
        wait_until(deadline);
        return;
    }
    while (!s_stop && vsync_now() == seen) {
        if (esp_timer_get_time() >= deadline) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

/* Copy the decoded frame into the idle buffer. Does not flip. */
static int stage_back(void)
{
    int back;
    if (s_rgb == 0) {
        return -1;
    }
    back = s_which ^ 1;
    if (s_fb[back] == 0) {
        back = s_which;
        if (s_fb[back] == 0) {
            return -1;
        }
    } else {
        wait_scan_settled();
        if (s_stop) {
            return -1;
        }
    }
    memcpy(s_fb[back], s_rgb, PIXELS * sizeof(uint16_t));
    return back;
}

static void flip_to(int back)
{
    if (back < 0 || s_fb[back] == 0) {
        return;
    }
    present(s_fb[back]);
    s_which = back;
    s_flip_gen = vsync_now();
}

/* Stage now, flip at due. drop_late skips a frame whose whole slot has
   already passed, so a late decode cannot strobe two JPEGs back to back. */
static int publish_at(int64_t due, int drop_late)
{
    int back;
    int64_t period = frame_period_us();
    back = stage_back();
    if (back < 0) {
        return 0;
    }
    if (esp_timer_get_time() < due) {
        wait_until(due);
    }
    if (s_stop) {
        return 0;
    }
    if (drop_late && esp_timer_get_time() >= due + period) {
        return 0;
    }
    flip_to(back);
    return 1;
}

static void splash_task(void *arg)
{
    int64_t period = frame_period_us();
    (void)arg;
    while (!s_stop) {
        int64_t play_at;
        int i;
        /* Frame 0 is staged before the clock starts, so the later frames
           each get a full period to decode instead of skipping on a 30 fps poll. */
        if (!decode_jpeg(0)) {
            break;
        }
        if (!publish_at(esp_timer_get_time(), 0)) {
            break;
        }
        s_last = 0;
        play_at = esp_timer_get_time();
        for (i = 1; i < (int)s_nframes && !s_stop; i++) {
            int64_t due = play_at + (int64_t)i * period;
            if (!decode_jpeg(i)) {
                continue;
            }
            if (publish_at(due, 1)) {
                s_last = i;
            }
        }
        if (!s_stop && decode_jpeg(-1)) {
            int64_t hold_at = play_at + (int64_t)s_nframes * period;
            if (publish_at(hold_at, 0)) {
                s_last = -1;
            }
        }
        if (!s_stop) {
            int64_t end = play_at + (int64_t)s_play + (int64_t)s_hold;
            if (s_nframes > 0) {
                int64_t played = play_at + (int64_t)s_nframes * period + (int64_t)s_hold;
                if (played > end) {
                    end = played;
                }
            }
            wait_until(end);
        }
    }
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

int splash_ok(void)
{
    return s_have;
}

int splash_open(esp_lcd_panel_handle_t panel, uint16_t *fb0, uint16_t *fb1)
{
    jpeg_decode_engine_cfg_t eng;
    jpeg_decode_memory_alloc_cfg_t mem;
    size_t got = 0;
    s_have = 0;
    s_panel = panel;
    s_fb[0] = fb0;
    s_fb[1] = fb1;
    s_which = 0;
    s_last = -2;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "splash");
    if (s_part == 0) {
        ESP_LOGW(TAG, "no splash partition");
        return 0;
    }
    if (!read_hdr()) {
        ESP_LOGE(TAG, "splash header");
        return 0;
    }
    memset(&eng, 0, sizeof(eng));
    eng.timeout_ms = 100;
    if (jpeg_new_decoder_engine(&eng, &s_dec) != ESP_OK) {
        ESP_LOGE(TAG, "jpeg engine");
        s_dec = 0;
        return 0;
    }
    memset(&mem, 0, sizeof(mem));
    mem.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER;
    s_jpeg = jpeg_alloc_decoder_mem(s_max_jpeg, &mem, &got);
    if (s_jpeg == 0) {
        s_jpeg = heap_caps_aligned_alloc(16, s_max_jpeg, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    mem.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER;
    s_rgb_cap = PIXELS * sizeof(uint16_t);
    s_rgb = jpeg_alloc_decoder_mem(s_rgb_cap, &mem, &got);
    if (s_rgb != 0) {
        s_rgb_cap = got;
    } else {
        s_rgb = heap_caps_aligned_alloc(64, PIXELS * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_rgb_cap = PIXELS * sizeof(uint16_t);
    }
    if (s_jpeg == 0 || s_rgb == 0 || fb0 == 0) {
        ESP_LOGE(TAG, "splash buffers");
        return 0;
    }
    hook_vsync(1);
    if (!decode_jpeg(-1)) {
        hook_vsync(0);
        return 0;
    }
    /* Leave the panel black. The caller fades this still up, then plays. */
    s_last = -1;
    s_have = 1;
    ESP_LOGI(TAG, "still decoded jpeg %u frames %u hold0 %u",
             (unsigned)s_max_jpeg, (unsigned)s_nframes, (unsigned)s_hold0);
    return 1;
}

void splash_note_shown(uint16_t *fb)
{
    if (fb != 0 && fb == s_fb[1]) {
        s_which = 1;
    } else {
        s_which = 0;
    }
    s_flip_gen = vsync_now();
}

void splash_dim_still(uint16_t *dst, unsigned mul)
{
    if (s_rgb == 0 || dst == 0) {
        return;
    }
    splash_dim(dst, (const uint16_t *)s_rgb, mul);
}

void splash_play(void)
{
    if (!s_have || s_task != 0) {
        return;
    }
    s_stop = 0;
    s_done = xSemaphoreCreateBinary();
    if (s_done == 0) {
        return;
    }
    if (xTaskCreatePinnedToCore(splash_task, "splash", 12288, 0, 4, &s_task, 1) != pdPASS) {
        ESP_LOGE(TAG, "task");
        s_task = 0;
    }
}

uint16_t *splash_shown(void)
{
    if (s_which == 1 && s_fb[1] != 0) {
        return s_fb[1];
    }
    return s_fb[0];
}

void splash_stop(uint16_t *dst)
{
    if (s_task != 0 && s_done != 0) {
        s_stop = 1;
        xSemaphoreTake(s_done, pdMS_TO_TICKS(500));
        s_task = 0;
    }
    hook_vsync(0);
    if (dst != 0 && s_fb[s_which] != 0) {
        memcpy(dst, s_fb[s_which], PIXELS * sizeof(uint16_t));
    }
}

void splash_dim(uint16_t *dst, const uint16_t *src, unsigned mul)
{
    size_t i;
    if (mul > 256u) {
        mul = 256u;
    }
    for (i = 0; i < PIXELS; i++) {
        uint16_t c = src[i];
        unsigned r = ((unsigned)(c >> 11) * mul) >> 8;
        unsigned g = (((unsigned)(c >> 5) & 63u) * mul) >> 8;
        unsigned b = ((unsigned)(c & 31u) * mul) >> 8;
        dst[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}
