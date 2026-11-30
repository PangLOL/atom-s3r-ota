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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"

static const char *TAG = "splash";

#define SPLASH_W 720
#define FRAME_US 33333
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
static int64_t s_t0;
static volatile int s_stop;
static SemaphoreHandle_t s_done;
static TaskHandle_t s_task;
static int s_last = -2;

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

/* -1 = hold the still. 0..nframes-1 = cycle frame. */
static int pick(int64_t elapsed)
{
    int64_t t;
    int64_t period;
    int64_t m;
    int idx;
    if (s_hold0 == 0 || s_play == 0) {
        return -1;
    }
    if (elapsed < (int64_t)s_hold0) {
        return -1;
    }
    t = elapsed - (int64_t)s_hold0;
    period = (int64_t)s_play + (int64_t)s_hold;
    if (period <= 0) {
        return -1;
    }
    m = t % period;
    if (m >= (int64_t)s_play) {
        return -1;
    }
    idx = (int)((m * (int64_t)s_fps + 500000) / 1000000);
    if (idx < 0) {
        idx = 0;
    }
    if (idx >= (int)s_nframes) {
        idx = (int)s_nframes - 1;
    }
    return idx;
}

static int decode_to(int slot, uint16_t *dest)
{
    jpeg_decode_cfg_t cfg;
    uint32_t got = 0;
    unsigned slot_u;
    if (slot < 0) {
        slot_u = 0;
    } else {
        slot_u = (unsigned)slot + 1u;
    }
    if (slot_u >= s_count || dest == 0 || s_dec == 0) {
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
    if (got < PIXELS * sizeof(uint16_t)) {
        return 0;
    }
    memcpy(dest, s_rgb, PIXELS * sizeof(uint16_t));
    return 1;
}

static void present(uint16_t *fb)
{
    if (s_panel == 0 || fb == 0) {
        return;
    }
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, SPLASH_W, SPLASH_W, fb);
}

static void splash_task(void *arg)
{
    int64_t next;
    (void)arg;
    next = esp_timer_get_time();
    while (!s_stop) {
        int64_t now = esp_timer_get_time();
        int idx = pick(now - s_t0);
        int shown = s_which;
        int back = shown ^ 1;
        if (idx != s_last && s_fb[back] != 0 && decode_to(idx, s_fb[back])) {
            present(s_fb[back]);
            s_which = back;
            s_last = idx;
        }
        next += FRAME_US;
        if (next < now) {
            next = now + FRAME_US;
        }
        wait_until(next);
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
    if (!decode_to(-1, fb0)) {
        return 0;
    }
    present(fb0);
    s_which = 0;
    s_last = -1;
    s_t0 = esp_timer_get_time();
    s_have = 1;
    ESP_LOGI(TAG, "still up jpeg %u frames %u", (unsigned)s_max_jpeg, (unsigned)s_nframes);
    return 1;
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

void splash_stop(uint16_t *dst)
{
    if (s_task != 0 && s_done != 0) {
        s_stop = 1;
        xSemaphoreTake(s_done, pdMS_TO_TICKS(500));
        s_task = 0;
    }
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
