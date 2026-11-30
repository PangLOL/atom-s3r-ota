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
#define SWEEP_BUCKETS 271

static uint8_t *s_raw;
static const uint8_t *s_opaque;
static int s_opaque_rows;
static const uint8_t *s_blend;
static int s_blend_rows;
static const uint8_t *s_sweep;
static unsigned s_sweep_n;
static unsigned s_boff[SWEEP_BUCKETS + 1];
static const uint8_t *s_digits[10];
static unsigned s_digit_n[10];
static int s_ready;
static int64_t s_last_us;
static int64_t s_shade_us;
static uint8_t s_vig[360 * 360 + 1];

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

static uint16_t darken565(uint16_t c, unsigned ia)
{
    unsigned r = ((c >> 11) * ia) >> 8;
    unsigned g = (((c >> 5) & 63u) * ia) >> 8;
    unsigned b = ((c & 31u) * ia) >> 8;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static uint16_t over565(uint16_t dst, unsigned pr, unsigned pg, unsigned pb, unsigned a)
{
    unsigned ia = 255u - a;
    unsigned dr = (dst >> 11) << 3;
    unsigned dg = ((dst >> 5) & 63u) << 2;
    unsigned db = (dst & 31u) << 3;
    unsigned r = pr + ((dr * ia) >> 8);
    unsigned g = pg + ((dg * ia) >> 8);
    unsigned b = pb + ((db * ia) >> 8);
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

/* Same stops as the SVG radial gradient, r = 360 * offset. */
static unsigned vig_at(int r)
{
    static const int kr[] = {0, 194, 230, 259, 288, 317, 338, 360};
    static const int ka[] = {0, 0, 26, 71, 128, 173, 204, 230};
    int i;
    if (r <= 0) {
        return 0;
    }
    if (r >= 360) {
        return 230;
    }
    for (i = 0; i < 7; i++) {
        if (r <= kr[i + 1]) {
            int span = kr[i + 1] - kr[i];
            int da = ka[i + 1] - ka[i];
            return (unsigned)(ka[i] + (r - kr[i]) * da / span);
        }
    }
    return 0;
}

static void build_vig(void)
{
    int r;
    memset(s_vig, 0, sizeof(s_vig));
    for (r = 0; r <= 360; r++) {
        unsigned a = vig_at(r);
        int begin = r * r;
        int end = (r + 1) * (r + 1);
        int k;
        if (end > 360 * 360 + 1) {
            end = 360 * 360 + 1;
        }
        for (k = begin; k < end; k++) {
            s_vig[k] = (uint8_t)a;
        }
    }
}

void face_shade(uint16_t *src, int w, int h)
{
    int64_t t0;
    int y;
    if (!s_ready || src == 0 || w != 144 || h != 144) {
        return;
    }
    t0 = esp_timer_get_time();
    for (y = 0; y < h; y++) {
        int dy = y * 5 + 2 - 360;
        uint16_t *row = src + (size_t)y * (size_t)w;
        int x;
        for (x = 0; x < w; x++) {
            int dx = x * 5 + 2 - 360;
            int r2 = dx * dx + dy * dy;
            unsigned a;
            unsigned ia;
            uint16_t c;
            if ((unsigned)r2 > 360u * 360u) {
                continue;
            }
            a = s_vig[r2];
            if (a == 0) {
                continue;
            }
            ia = 255u - a;
            c = row[x];
            row[x] = darken565(c, ia);
        }
    }
    s_shade_us = esp_timer_get_time() - t0;
}

static int parse(const uint8_t *raw, unsigned long len)
{
    const uint8_t *p;
    const uint8_t *end;
    int rows;
    int i;
    unsigned n;
    unsigned b;
    if (len < 16 || rd32(raw) != 0x45434146u || rd16(raw + 4) != 2 || rd16(raw + 6) != FACE_W) {
        return 0;
    }
    p = raw + 8;
    end = raw + len;
    if (p + 2 > end) {
        return 0;
    }
    rows = (int)rd16(p);
    p += 2;
    s_opaque = p;
    s_opaque_rows = rows;
    for (i = 0; i < rows; i++) {
        if (p + 4 > end) {
            return 0;
        }
        n = rd16(p + 2);
        p += 4u + n * 6u;
        if (p > end) {
            return 0;
        }
    }
    if (p + 2 > end) {
        return 0;
    }
    rows = (int)rd16(p);
    p += 2;
    s_blend = p;
    s_blend_rows = rows;
    for (i = 0; i < rows; i++) {
        if (p + 4 > end) {
            return 0;
        }
        n = rd16(p + 2);
        p += 4u + n * 6u;
        if (p > end) {
            return 0;
        }
    }
    if (p + 2 > end) {
        return 0;
    }
    if (rd16(p) != SWEEP_BUCKETS) {
        return 0;
    }
    p += 2;
    if (p + SWEEP_BUCKETS * 4u + 4u > end) {
        return 0;
    }
    for (b = 0; b < SWEEP_BUCKETS; b++) {
        s_boff[b] = rd32(p + b * 4u);
    }
    p += SWEEP_BUCKETS * 4u;
    s_sweep_n = rd32(p);
    p += 4;
    s_boff[SWEEP_BUCKETS] = s_sweep_n;
    if (s_sweep_n > 200000u || p + (unsigned long)s_sweep_n * 8u > end) {
        return 0;
    }
    for (b = 0; b < SWEEP_BUCKETS; b++) {
        if (s_boff[b] > s_boff[b + 1] || s_boff[b + 1] > s_sweep_n) {
            return 0;
        }
    }
    s_sweep = p;
    p += (unsigned long)s_sweep_n * 8u;
    if (p + 2 > end || rd16(p) != 10) {
        return 0;
    }
    p += 2;
    for (i = 0; i < 10; i++) {
        if (p + 2 > end) {
            return 0;
        }
        n = rd16(p);
        p += 2;
        if (n > 20000u || p + n * 8u > end) {
            return 0;
        }
        s_digit_n[i] = n;
        s_digits[i] = p;
        p += n * 8u;
    }
    return p <= end;
}

int face_prepare(void)
{
    unsigned long raw_len;
    unsigned long slen;
    unsigned long dlen;
    const uint8_t *src;
    if (face_bin_end < face_bin_start + 4) {
        return 0;
    }
    raw_len = rd32(face_bin_start);
    if (raw_len < 64 || raw_len > 6u * 1024u * 1024u) {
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
    if (puff(s_raw, &dlen, src, &slen) != 0 || dlen != raw_len || !parse(s_raw, dlen)) {
        ESP_LOGE(TAG, "tach inflate failed");
        return 0;
    }
    build_vig();
    s_ready = 1;
    ESP_LOGI(TAG, "tach opaque %d blend %d sweep %u", s_opaque_rows, s_blend_rows, s_sweep_n);
    return 1;
}

static void draw_opaque(uint16_t *fb)
{
    const uint8_t *p = s_opaque;
    int i;
    for (i = 0; i < s_opaque_rows; i++) {
        unsigned y = rd16(p);
        unsigned n = rd16(p + 2);
        unsigned k;
        p += 4;
        if (y < FACE_W) {
            uint16_t *row = fb + (size_t)y * FACE_W;
            for (k = 0; k < n; k++) {
                unsigned x = rd16(p);
                unsigned len = rd16(p + 2);
                uint16_t col = (uint16_t)rd16(p + 4);
                unsigned t;
                p += 6;
                if (x >= FACE_W) {
                    continue;
                }
                if (x + len > FACE_W) {
                    len = FACE_W - x;
                }
                for (t = 0; t < len; t++) {
                    row[x + t] = col;
                }
            }
        } else {
            p += n * 6u;
        }
    }
}

static void draw_blend(uint16_t *fb)
{
    const uint8_t *p = s_blend;
    int i;
    for (i = 0; i < s_blend_rows; i++) {
        unsigned y = rd16(p);
        unsigned n = rd16(p + 2);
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
    int span_c;
    int max_b;
    int b;
    if (rpm <= 0) {
        return;
    }
    if (rpm > 10000) {
        rpm = 10000;
    }
    span_c = (rpm * 27) / 10;
    if (span_c <= 0) {
        return;
    }
    /* Cover the tick at the moving end, same 0.73 degree halo pad. */
    max_b = (span_c + 73) / 100;
    if (max_b > SWEEP_BUCKETS - 1) {
        max_b = SWEEP_BUCKETS - 1;
    }
    for (b = 0; b <= max_b; b++) {
        unsigned i;
        unsigned begin = s_boff[b];
        unsigned end = s_boff[b + 1];
        const uint8_t *p = s_sweep + (unsigned long)begin * 8u;
        for (i = begin; i < end; i++) {
            unsigned x = rd16(p);
            unsigned y = rd16(p + 2);
            unsigned a = p[4];
            if (a != 0 && x < FACE_W && y < FACE_W) {
                uint16_t *d = fb + (size_t)y * FACE_W + x;
                *d = over565(*d, p[5], p[6], p[7], a);
            }
            p += 8;
        }
    }
}

static void draw_digit(uint16_t *fb, int place, int dig)
{
    const uint8_t *p;
    unsigned n;
    unsigned i;
    int ox;
    if ((unsigned)dig > 9u || (unsigned)place > 2u) {
        return;
    }
    p = s_digits[dig];
    n = s_digit_n[dig];
    ox = place * 65;
    for (i = 0; i < n; i++) {
        int x = (int)rd16(p) + ox;
        int y = (int)rd16(p + 2);
        unsigned a = p[4];
        if (a != 0 && (unsigned)x < FACE_W && (unsigned)y < FACE_W) {
            uint16_t *d = fb + (size_t)y * FACE_W + (size_t)x;
            *d = over565(*d, p[5], p[6], p[7], a);
        }
        p += 8;
    }
}

void face_draw(uint16_t *fb, int rpm, float spd_kmh)
{
    int64_t t0;
    int kmh;
    if (!s_ready || fb == 0) {
        s_last_us = s_shade_us;
        return;
    }
    t0 = esp_timer_get_time();
    draw_opaque(fb);
    draw_blend(fb);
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
    s_last_us = s_shade_us + (esp_timer_get_time() - t0);
}
