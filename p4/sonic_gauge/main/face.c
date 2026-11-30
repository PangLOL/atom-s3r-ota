#include "face.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "puff.h"
#include "scene.h"

static const char *TAG = "face";

extern const uint8_t face_bin_start[] asm("_binary_face_bin_start");
extern const uint8_t face_bin_end[] asm("_binary_face_bin_end");

#define FACE_W 720
#define BUCKETS 271
#define REDLINE_RPM 6920
#define START_DEG 225.728f
#define TIP_BACK 16.f
#define TIP_HALF 120

/* Cross-section of the rendered saber, 0 at the centerline. The moving
   tip is this profile swept around the cap, so the end stays round. */
static const uint8_t PROF_W[48] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 214, 165, 149, 134, 119,
    107, 95, 84, 76, 68, 63, 56, 52, 48, 44, 39, 37, 34, 29, 27, 25,
    23, 20, 18, 16, 15, 13, 12, 11, 9, 8, 8, 7, 6, 5, 5, 4
};
static const uint8_t PROF_R[48][4] = {
    {255, 255, 246, 244}, {255, 255, 246, 244}, {255, 255, 246, 244}, {255, 255, 246, 244},
    {255, 255, 246, 244}, {255, 255, 246, 244}, {255, 255, 246, 244}, {255, 255, 246, 244},
    {255, 255, 246, 244}, {255, 255, 246, 244}, {255, 255, 246, 244}, {214, 217, 28, 28},
    {165, 217, 27, 27}, {149, 216, 34, 34}, {134, 215, 22, 22}, {119, 215, 22, 22},
    {107, 215, 22, 22}, {95, 216, 0, 0}, {84, 218, 0, 0}, {76, 214, 0, 0},
    {68, 220, 0, 0}, {63, 214, 0, 0}, {56, 219, 0, 0}, {52, 216, 0, 0},
    {48, 213, 0, 0}, {44, 219, 0, 0}, {39, 222, 0, 0}, {37, 214, 0, 0},
    {34, 210, 0, 0}, {29, 220, 0, 0}, {27, 226, 0, 0}, {25, 224, 0, 0},
    {23, 222, 0, 0}, {20, 217, 0, 0}, {18, 213, 0, 0}, {16, 223, 0, 0},
    {15, 221, 0, 0}, {13, 216, 0, 0}, {12, 234, 0, 0}, {11, 232, 0, 0},
    {9, 227, 0, 0}, {8, 223, 0, 0}, {8, 191, 0, 0}, {7, 219, 0, 0},
    {6, 213, 0, 0}, {5, 255, 0, 0}, {5, 255, 0, 0}, {4, 255, 0, 0}
};
#define PIXELS ((size_t)FACE_W * (size_t)FACE_W)
#define RGB_BYTES (PIXELS * sizeof(uint16_t))
#define ARGB_BYTES (PIXELS * 4u)

/* face.bin, after the u32 inflated-size prefix and a raw deflate:
   magic 'FACE', version 3, width 720,
   under plate (vignette then red rim) and over plate (tick shadow,
   ticks, numerals) as straight B,G,R,A,
   white sweep and red sweep in 271 one-degree buckets,
   KM/H, then ten speed digits in slot-0 coordinates. */

static uint8_t *s_raw;
static uint8_t *s_under;
static uint8_t *s_over;
static uint8_t *s_argb_w;
static uint8_t *s_argb_r;
static uint16_t *s_a;
static uint16_t *s_b;
static const uint8_t *s_white;
static const uint8_t *s_red;
static const uint8_t *s_kmh;
static const uint8_t *s_digits[10];
static unsigned s_white_n;
static unsigned s_red_n;
static unsigned s_kmh_n;
static unsigned s_digit_n[10];
static unsigned s_woff[BUCKETS + 1];
static unsigned s_roff[BUCKETS + 1];
static ppa_client_handle_t s_blend;
static int s_ready;
static int s_blend_warned;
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

static uint16_t pack565(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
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
    return pack565(r, g, b);
}

static void *psram(size_t bytes)
{
    void *p = heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == 0) {
        p = heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_8BIT);
    }
    return p;
}

static int parse_sweep(const uint8_t **pp, const uint8_t *end, unsigned *off, const uint8_t **pix, unsigned *n)
{
    const uint8_t *p = *pp;
    unsigned b;
    unsigned long bytes;
    if (p + 2 > end || rd16(p) != BUCKETS) {
        return 0;
    }
    p += 2;
    if (p + (BUCKETS + 1) * 4u > end) {
        return 0;
    }
    for (b = 0; b < BUCKETS + 1; b++) {
        off[b] = rd32(p + b * 4u);
    }
    p += (BUCKETS + 1) * 4u;
    if (off[0] != 0 || off[BUCKETS] > 400000u) {
        return 0;
    }
    for (b = 0; b < BUCKETS; b++) {
        if (off[b] > off[b + 1]) {
            return 0;
        }
    }
    bytes = (unsigned long)off[BUCKETS] * 8ul;
    if (p + bytes > end) {
        return 0;
    }
    *pix = p;
    *n = off[BUCKETS];
    *pp = p + bytes;
    return 1;
}

static int parse(const uint8_t *raw, unsigned long len)
{
    const uint8_t *p;
    const uint8_t *end;
    unsigned long need;
    unsigned n;
    int i;
    if (len < 16 || rd32(raw) != 0x45434146u || rd16(raw + 4) != 3 || rd16(raw + 6) != FACE_W) {
        return 0;
    }
    p = raw + 8;
    end = raw + len;
    if (p + 4 > end) {
        return 0;
    }
    need = rd32(p);
    p += 4;
    if (need != ARGB_BYTES || p + need > end) {
        return 0;
    }
    memcpy(s_under, p, need);
    p += need;
    if (p + 4 > end) {
        return 0;
    }
    need = rd32(p);
    p += 4;
    if (need != ARGB_BYTES || p + need > end) {
        return 0;
    }
    memcpy(s_over, p, need);
    p += need;
    if (!parse_sweep(&p, end, s_woff, &s_white, &s_white_n)) {
        return 0;
    }
    if (!parse_sweep(&p, end, s_roff, &s_red, &s_red_n)) {
        return 0;
    }
    if (p + 2 > end) {
        return 0;
    }
    n = rd16(p);
    p += 2;
    if (n > 20000u || p + (unsigned long)n * 8u > end) {
        return 0;
    }
    s_kmh_n = n;
    s_kmh = p;
    p += (unsigned long)n * 8u;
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
        if (n > 40000u || p + (unsigned long)n * 8u > end) {
            return 0;
        }
        s_digit_n[i] = n;
        s_digits[i] = p;
        p += (unsigned long)n * 8u;
    }
    return p <= end;
}

static void stamp_argb(uint8_t *dst, const uint8_t *pix, unsigned n)
{
    unsigned i;
    memset(dst, 0, ARGB_BYTES);
    for (i = 0; i < n; i++) {
        unsigned x = rd16(pix);
        unsigned y = rd16(pix + 2);
        size_t o;
        if (x < FACE_W && y < FACE_W) {
            o = ((size_t)y * FACE_W + x) * 4u;
            dst[o] = pix[7];
            dst[o + 1] = pix[6];
            dst[o + 2] = pix[5];
            dst[o + 3] = pix[4];
        }
        pix += 8;
    }
    esp_cache_msync(dst, ARGB_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

static int open_ppa(void)
{
    ppa_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.oper_type = PPA_OPERATION_BLEND;
    cfg.max_pending_trans_num = 1;
    cfg.data_burst_length = PPA_DATA_BURST_LENGTH_128;
    if (ppa_register_client(&cfg, &s_blend) != ESP_OK) {
        s_blend = 0;
        return 0;
    }
    return 1;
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
    if (raw_len < 64 || raw_len > 12ul * 1024ul * 1024ul) {
        ESP_LOGE(TAG, "tach size %lu", raw_len);
        return 0;
    }
    s_raw = heap_caps_malloc(raw_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_under = psram(ARGB_BYTES);
    s_over = psram(ARGB_BYTES);
    s_a = psram(RGB_BYTES);
    s_b = psram(RGB_BYTES);
    if (s_raw == 0 || s_under == 0 || s_over == 0 || s_a == 0 || s_b == 0) {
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
    s_argb_w = psram(ARGB_BYTES);
    s_argb_r = psram(ARGB_BYTES);
    if (s_argb_w != 0 && s_argb_r != 0) {
        stamp_argb(s_argb_w, s_white, s_white_n);
        stamp_argb(s_argb_r, s_red, s_red_n);
    } else {
        free(s_argb_w);
        free(s_argb_r);
        s_argb_w = 0;
        s_argb_r = 0;
        ESP_LOGW(TAG, "sweep stays on the cpu");
    }
    open_ppa();
    s_ready = 1;
    ESP_LOGI(TAG, "saber white %u red %u ppa %s sweep-hw %s",
             s_white_n, s_red_n, s_blend ? "yes" : "no", s_argb_w ? "yes" : "no");
    return 1;
}

static void zoom_nearest(const uint8_t *src, uint16_t *dst)
{
    static uint16_t line[FACE_W];
    int sy;
    for (sy = 0; sy < SCENE_H; sy++) {
        const uint8_t *row = src + (size_t)sy * SCENE_W * 2u;
        uint16_t *p = line;
        int x;
        int k;
        for (x = 0; x < SCENE_W; x++) {
            uint16_t c = (uint16_t)row[x * 2] | ((uint16_t)row[x * 2 + 1] << 8);
            p[0] = c;
            p[1] = c;
            p[2] = c;
            p[3] = c;
            p[4] = c;
            p += 5;
        }
        for (k = 0; k < 5; k++) {
            memcpy(dst + ((size_t)sy * 5u + (size_t)k) * FACE_W, line, RGB_BYTES / FACE_W);
        }
    }
}

static void cpu_plate(const uint16_t *bg, const uint8_t *fg, uint16_t *out)
{
    size_t i;
    if (bg != out) {
        memcpy(out, bg, RGB_BYTES);
    }
    for (i = 0; i < PIXELS; i++) {
        const uint8_t *p = fg + i * 4u;
        unsigned a = p[3];
        if (a == 0) {
            continue;
        }
        if (a >= 250u) {
            out[i] = pack565(p[2], p[1], p[0]);
        } else {
            out[i] = over565(out[i], p[2], p[1], p[0], a);
        }
    }
}

static int ppa_blend(const uint16_t *bg, const uint8_t *fg, uint16_t *out)
{
    ppa_blend_oper_config_t cfg;
    esp_err_t err;
    if (s_blend == 0 || fg == 0 || out == 0) {
        return 0;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.in_bg.buffer = bg;
    cfg.in_bg.pic_w = FACE_W;
    cfg.in_bg.pic_h = FACE_W;
    cfg.in_bg.block_w = FACE_W;
    cfg.in_bg.block_h = FACE_W;
    cfg.in_bg.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;
    cfg.in_fg.buffer = fg;
    cfg.in_fg.pic_w = FACE_W;
    cfg.in_fg.pic_h = FACE_W;
    cfg.in_fg.block_w = FACE_W;
    cfg.in_fg.block_h = FACE_W;
    cfg.in_fg.blend_cm = PPA_BLEND_COLOR_MODE_ARGB8888;
    cfg.out.buffer = out;
    cfg.out.buffer_size = RGB_BYTES;
    cfg.out.pic_w = FACE_W;
    cfg.out.pic_h = FACE_W;
    cfg.out.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;
    cfg.bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE;
    cfg.bg_alpha_fix_val = 255;
    cfg.fg_alpha_update_mode = PPA_ALPHA_NO_CHANGE;
    cfg.mode = PPA_TRANS_MODE_BLOCKING;
    err = ppa_do_blend(s_blend, &cfg);
    if (err != ESP_OK) {
        if (!s_blend_warned) {
            ESP_LOGE(TAG, "ppa blend %s", esp_err_to_name(err));
            s_blend_warned = 1;
        }
        return 0;
    }
    esp_cache_msync(out, RGB_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    return 1;
}

static void blend_list(uint16_t *fb, const uint8_t *pix, unsigned begin, unsigned end, int ox)
{
    unsigned i;
    pix += (unsigned long)begin * 8u;
    for (i = begin; i < end; i++) {
        int x = (int)rd16(pix) + ox;
        unsigned y = rd16(pix + 2);
        unsigned a = pix[4];
        if (a != 0 && (unsigned)x < FACE_W && y < FACE_W) {
            uint16_t *d = fb + (size_t)y * FACE_W + (size_t)x;
            if (a >= 250u) {
                *d = pack565(pix[5], pix[6], pix[7]);
            } else {
                *d = over565(*d, pix[5], pix[6], pix[7], a);
            }
        }
        pix += 8;
    }
}

static void restore_list(uint16_t *dst, const uint16_t *src, const uint8_t *pix, unsigned begin, unsigned end)
{
    unsigned i;
    pix += (unsigned long)begin * 8u;
    for (i = begin; i < end; i++) {
        unsigned x = rd16(pix);
        unsigned y = rd16(pix + 2);
        if (x < FACE_W && y < FACE_W) {
            dst[(size_t)y * FACE_W + x] = src[(size_t)y * FACE_W + x];
        }
        pix += 8;
    }
}

static float sweep_travel(int x, int y)
{
    float dx = (x + 0.5f) - 360.f;
    float dy = 360.f - (y + 0.5f);
    float ang = atan2f(dy, dx) * (180.f / 3.14159265f);
    float tr;
    if (ang < 0.f) {
        ang += 360.f;
    }
    tr = START_DEG - ang;
    if (tr < 0.f) {
        tr += 360.f;
    }
    if (tr > 300.f) {
        tr = 0.f;
    }
    return tr;
}

/* The stored arc is one continuous stroke, so a degree cutoff is a flat
   cut. Rebuild the moving end from the cross-section: along the arc the
   distance is radial, and past the end it is the distance to the cap. */
static void paint_tip(uint16_t *dst, const uint16_t *base, float tx, float ty, float end_tr, float min_tr, int red)
{
    int x0 = (int)tx - TIP_HALF;
    int y0 = (int)ty - TIP_HALF;
    int x1 = (int)tx + TIP_HALF;
    int y1 = (int)ty + TIP_HALF;
    int x;
    int y;
    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > FACE_W - 1) {
        x1 = FACE_W - 1;
    }
    if (y1 > FACE_W - 1) {
        y1 = FACE_W - 1;
    }
    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            float tr = sweep_travel(x, y);
            float dist;
            int di;
            unsigned a;
            unsigned r;
            unsigned g;
            unsigned b;
            uint16_t *d;
            if (tr <= min_tr) {
                continue;
            }
            if (tr <= end_tr) {
                float dx = (x + 0.5f) - 360.f;
                float dy = 360.f - (y + 0.5f);
                dist = fabsf(sqrtf(dx * dx + dy * dy) - 299.f);
            } else {
                float px = (x + 0.5f) - tx;
                float py = (y + 0.5f) - ty;
                dist = sqrtf(px * px + py * py);
            }
            di = (int)(dist + 0.5f);
            if (di < 0 || di >= 48) {
                continue;
            }
            if (red) {
                a = PROF_R[di][0];
                r = PROF_R[di][1];
                g = PROF_R[di][2];
                b = PROF_R[di][3];
            } else {
                a = PROF_W[di];
                r = 255;
                g = 255;
                b = 255;
            }
            if (a < 6u) {
                continue;
            }
            d = dst + (size_t)y * FACE_W + (size_t)x;
            if (a >= 250u) {
                *d = pack565(r, g, b);
            } else {
                *d = over565(base[(size_t)y * FACE_W + (size_t)x], r, g, b, a);
            }
        }
    }
}

/* 0–8 dial: 33.75° per 1000 rpm, tick 0 at 225°. Nothing at 0 rpm.
   Below 6920 rpm the whole sweep is the white saber. At and above it,
   the whole sweep is the red saber. A long arc is one PPA blend of the
   pre-stamped plate; the moving end is repainted round. */
static uint16_t *draw_sweep(uint16_t *base, int rpm)
{
    const uint8_t *pix;
    const unsigned *off;
    const uint8_t *argb;
    unsigned n;
    unsigned max_b;
    unsigned body_b;
    unsigned swept;
    float end_tr;
    float ang;
    float tx;
    float ty;
    int red;
    uint16_t *out;
    if (rpm <= 0) {
        return base;
    }
    if (rpm > 8000) {
        rpm = 8000;
    }
    end_tr = (float)rpm * 33.75f / 1000.f + 0.728f;
    red = rpm >= REDLINE_RPM;
    if (red) {
        pix = s_red;
        off = s_roff;
        argb = s_argb_r;
        n = s_red_n;
    } else {
        pix = s_white;
        off = s_woff;
        argb = s_argb_w;
        n = s_white_n;
    }
    ang = (START_DEG - end_tr) * (3.14159265f / 180.f);
    tx = 360.f + 299.f * cosf(ang);
    ty = 360.f - 299.f * sinf(ang);
    if (end_tr >= 270.4f) {
        if (argb != 0) {
            out = (base == s_b) ? s_a : s_b;
            if (ppa_blend(base, argb, out)) {
                return out;
            }
        }
        blend_list(base, pix, 0, n, 0);
        return base;
    }
    max_b = (unsigned)end_tr;
    if (max_b > BUCKETS - 1) {
        max_b = BUCKETS - 1;
    }
    body_b = (end_tr > TIP_BACK) ? (unsigned)(end_tr - TIP_BACK) : 0;
    if (body_b > BUCKETS - 1) {
        body_b = BUCKETS - 1;
    }
    swept = off[max_b + 1];
    if (argb != 0 && (n - swept) * 2u < swept) {
        out = (base == s_b) ? s_a : s_b;
        if (ppa_blend(base, argb, out)) {
            if (swept < n) {
                restore_list(out, base, pix, swept, n);
            }
            paint_tip(out, base, tx, ty, end_tr, end_tr - TIP_BACK, red);
            return out;
        }
    }
    if (end_tr < TIP_BACK + 8.f) {
        /* Short arc: keep the real start cap and only round the front. */
        blend_list(base, pix, 0, off[max_b + 1], 0);
        paint_tip(base, base, tx, ty, end_tr, end_tr, red);
        return base;
    }
    blend_list(base, pix, 0, off[body_b], 0);
    paint_tip(base, base, tx, ty, end_tr, end_tr - TIP_BACK, red);
    return base;
}

static void draw_speed(uint16_t *fb, float spd_kmh)
{
    int kmh;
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
    blend_list(fb, s_digits[kmh / 100], 0, s_digit_n[kmh / 100], 0);
    blend_list(fb, s_digits[(kmh / 10) % 10], 0, s_digit_n[(kmh / 10) % 10], 65);
    blend_list(fb, s_digits[kmh % 10], 0, s_digit_n[kmh % 10], 130);
    blend_list(fb, s_kmh, 0, s_kmh_n, 0);
}

static void blend_plate(const uint16_t *bg, const uint8_t *fg, uint16_t *out)
{
    if (!ppa_blend(bg, fg, out)) {
        cpu_plate(bg, fg, out);
    }
}

int face_compose(const uint8_t *play, uint16_t *fb, int rpm, float spd_kmh)
{
    int64_t t0;
    uint16_t *color;
    uint16_t *dest;
    int direct;
    if (!s_ready || play == 0 || fb == 0) {
        s_last_us = 0;
        return 0;
    }
    t0 = esp_timer_get_time();
    zoom_nearest(play, s_a);
    blend_plate(s_a, s_under, s_b);
    color = draw_sweep(s_b, rpm);
    direct = ((uintptr_t)fb & 63u) == 0;
    dest = direct ? fb : ((color == s_b) ? s_a : s_b);
    if (dest == color) {
        dest = (color == s_b) ? s_a : s_b;
    }
    blend_plate(color, s_over, dest);
    if (dest != fb) {
        memcpy(fb, dest, RGB_BYTES);
    }
    draw_speed(fb, spd_kmh);
    s_last_us = esp_timer_get_time() - t0;
    return 1;
}
