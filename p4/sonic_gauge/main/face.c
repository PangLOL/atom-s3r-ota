#include "face.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "puff.h"

static const char *TAG = "face";

extern const uint8_t face_bin_start[] asm("_binary_face_bin_start");
extern const uint8_t face_bin_end[] asm("_binary_face_bin_end");

#define FACE_W 720

static uint8_t *s_raw;
static unsigned long s_raw_len;
static const uint8_t *s_rows;
static int s_nrows;
static const uint8_t *s_sweep;
static unsigned s_sweep_n;
static const uint8_t *s_digits;
static int s_dw;
static int s_dh;
static int s_dx;
static int s_dy;
static int s_pitch;
static int s_ready;
static int64_t s_last_us;

int64_t face_last_us(void)
{
    return s_last_us;
}

static unsigned rd16(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static unsigned rd32(const uint8_t *p)
{
    return rd16(p) | (rd16(p + 2) << 16);
}

static uint16_t over565(uint16_t dst, unsigned pr, unsigned pg, unsigned pb, unsigned a)
{
    unsigned ia = 255u - a;
    unsigned dr;
    unsigned dg;
    unsigned db;
    unsigned r;
    unsigned g;
    unsigned b;
    if ((pr | pg | pb) == 0) {
        dr = ((dst >> 11) * ia) >> 8;
        dg = (((dst >> 5) & 63u) * ia) >> 8;
        db = ((dst & 31u) * ia) >> 8;
        return (uint16_t)((dr << 11) | (dg << 5) | db);
    }
    dr = (dst >> 11) << 3;
    dg = ((dst >> 5) & 63u) << 2;
    db = (dst & 31u) << 3;
    r = pr + ((dr * ia) >> 8);
    g = pg + ((dg * ia) >> 8);
    b = pb + ((db * ia) >> 8);
    if (r > 255u) {
        r = 255u;
    }
    if (g > 255u) {
        g = 255u;
    }
    if (b > 255u) {
        b = 255u;
    }
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static int sweep_covers(unsigned ang, int rpm)
{
    int span_c;
    int a_hi;
    int a_lo;
    int lo;
    if (rpm <= 0) {
        return 0;
    }
    if (rpm > 10000) {
        rpm = 10000;
    }
    /* centidegrees along the 270 degree horseshoe. */
    span_c = (rpm * 27) / 10;
    if (span_c <= 0) {
        return 0;
    }
    if (span_c > 27000) {
        span_c = 27000;
    }
    a_hi = 22573;
    a_lo = 22500 - span_c - 73;
    lo = a_lo % 36000;
    if (lo < 0) {
        lo += 36000;
    }
    if (a_hi >= lo) {
        return (int)ang <= a_hi && (int)ang >= lo;
    }
    return (int)ang <= a_hi || (int)ang >= lo;
}

int face_prepare(void)
{
    const uint8_t *src;
    unsigned long slen;
    unsigned long dlen;
    unsigned long got;
    const uint8_t *p;
    const uint8_t *end;
    int i;
    unsigned long raw_len;

    s_ready = 0;
    if (face_bin_end <= face_bin_start + 4) {
        return 0;
    }
    raw_len = rd32(face_bin_start);
    if (raw_len < 64 || raw_len > 8u * 1024u * 1024u) {
        ESP_LOGE(TAG, "tach size %lu", raw_len);
        return 0;
    }
    s_raw = heap_caps_malloc(raw_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_raw == 0) {
        s_raw = malloc(raw_len);
    }
    if (s_raw == 0) {
        ESP_LOGE(TAG, "tach alloc failed");
        return 0;
    }
    src = face_bin_start + 4;
    slen = (unsigned long)(face_bin_end - src);
    dlen = raw_len;
    if (puff(s_raw, &dlen, src, &slen) != 0 || dlen != raw_len) {
        ESP_LOGE(TAG, "tach inflate failed");
        return 0;
    }
    s_raw_len = dlen;
    if (rd32(s_raw) != 0x45434146u || rd16(s_raw + 6) != FACE_W || rd16(s_raw + 8) != FACE_W) {
        ESP_LOGE(TAG, "tach magic");
        return 0;
    }
    s_nrows = (int)rd16(s_raw + 10);
    s_dw = (int)rd16(s_raw + 12);
    s_dh = (int)rd16(s_raw + 14);
    s_dx = (int)rd16(s_raw + 16);
    s_dy = (int)rd16(s_raw + 18);
    s_pitch = (int)rd16(s_raw + 20);
    if (s_nrows < 1 || s_nrows > FACE_W || s_dw < 1 || s_dh < 1 || s_dw > 200 || s_dh > 200) {
        return 0;
    }
    p = s_raw + 22;
    end = s_raw + s_raw_len;
    for (i = 0; i < s_nrows; i++) {
        unsigned n;
        if (p + 4 > end) {
            return 0;
        }
        n = rd16(p + 2);
        p += 4u + n * 6u;
        if (p > end) {
            return 0;
        }
    }
    s_rows = s_raw + 22;
    if (p + 4 > end) {
        return 0;
    }
    s_sweep_n = rd32(p);
    p += 4;
    s_sweep = p;
    got = (unsigned long)s_sweep_n * 10u;
    if (p + got > end) {
        return 0;
    }
    p += got;
    s_digits = p;
    got = (unsigned long)s_dw * (unsigned long)s_dh * 4u * 10u;
    if (p + got > end) {
        return 0;
    }
    s_ready = 1;
    ESP_LOGI(TAG, "tach rows %d sweep %u digits %dx%d", s_nrows, s_sweep_n, s_dw, s_dh);
    return 1;
}

static void blit_px(uint16_t *fb, int x, int y, unsigned a, unsigned r, unsigned g, unsigned b)
{
    uint16_t *d;
    if (a == 0 || (unsigned)x >= FACE_W || (unsigned)y >= FACE_W) {
        return;
    }
    d = fb + (size_t)y * FACE_W + (size_t)x;
    *d = over565(*d, r, g, b, a);
}

static void draw_static(uint16_t *fb)
{
    const uint8_t *p = s_rows;
    int i;
    for (i = 0; i < s_nrows; i++) {
        unsigned n = rd16(p + 2);
        unsigned y = rd16(p);
        unsigned k;
        p += 4;
        if (y < FACE_W) {
            uint16_t *row = fb + (size_t)y * FACE_W;
            for (k = 0; k < n; k++) {
                unsigned x = rd16(p);
                unsigned a = p[2];
                if (a != 0 && x < FACE_W) {
                    row[x] = over565(row[x], p[3], p[4], p[5], a);
                }
                p += 6;
            }
        } else {
            p += n * 6u;
        }
    }
}

static void draw_sweep(uint16_t *fb, int rpm)
{
    const uint8_t *p = s_sweep;
    unsigned i;
    if (rpm <= 0) {
        return;
    }
    for (i = 0; i < s_sweep_n; i++) {
        unsigned x = rd16(p);
        unsigned y = rd16(p + 2);
        unsigned ang = rd16(p + 4);
        if (sweep_covers(ang, rpm)) {
            blit_px(fb, (int)x, (int)y, p[6], p[7], p[8], p[9]);
        }
        p += 10;
    }
}

static void draw_digit(uint16_t *fb, int place, int dig)
{
    const uint8_t *cell;
    int ox;
    int oy;
    int y;
    if (dig < 0 || dig > 9 || place < 0 || place > 2) {
        return;
    }
    cell = s_digits + ((size_t)dig * (size_t)s_dw * (size_t)s_dh * 4u);
    ox = s_dx + place * s_pitch;
    oy = s_dy;
    for (y = 0; y < s_dh; y++) {
        int x;
        const uint8_t *row = cell + (size_t)y * (size_t)s_dw * 4u;
        for (x = 0; x < s_dw; x++) {
            unsigned a = row[x * 4];
            if (a == 0) {
                continue;
            }
            blit_px(fb, ox + x, oy + y, a, row[x * 4 + 1], row[x * 4 + 2], row[x * 4 + 3]);
        }
    }
}

void face_draw(uint16_t *fb, int rpm, float spd_kmh)
{
    int64_t t0;
    int kmh;
    if (!s_ready || fb == 0) {
        s_last_us = 0;
        return;
    }
    t0 = esp_timer_get_time();
    draw_static(fb);
    if (rpm < 0) {
        rpm = 0;
    }
    draw_sweep(fb, rpm);
    if (spd_kmh < 0.0f) {
        spd_kmh = 0.0f;
    }
    kmh = (int)(spd_kmh + 0.5f);
    if (kmh < 0) {
        kmh = 0;
    }
    if (kmh > 999) {
        kmh = 999;
    }
    draw_digit(fb, 0, kmh / 100);
    draw_digit(fb, 1, (kmh / 10) % 10);
    draw_digit(fb, 2, kmh % 10);
    s_last_us = esp_timer_get_time() - t0;
}
