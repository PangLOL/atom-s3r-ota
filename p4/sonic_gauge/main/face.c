#include "face.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/ppa.h"
#include "esp_attr.h"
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
/* Bucket of REDLINE_RPM: (int)(6920 * 33.75/1000 + 0.728) == 234.
   Steady rpm still uses the rpm test, so 6912..6919 stays white. */
#define REDLINE_BKT 234
#define START_DEG 225.728f
#define CAP_R 40

/* Cross-section of the rendered saber, 0 at the centerline. The moving
   tip is this profile swept around the cap, so the end stays round. */
static const uint8_t PROF_W[48] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 214, 165, 149, 134, 119,
    107, 95, 84, 76, 68, 63, 56, 52, 48, 44, 39, 37, 34, 29, 27, 25,
    23, 20, 18, 16, 15, 13, 12, 11, 9, 8, 8, 7, 6, 5, 5, 4
};
static const uint8_t PROF_R[48][4] = {
    {255, 255, 200, 190}, {255, 255, 200, 190}, {255, 255, 200, 190}, {255, 255, 200, 190},
    {255, 255, 200, 190}, {255, 255, 200, 190}, {255, 255, 200, 190}, {255, 255, 200, 190},
    {255, 255, 200, 190}, {255, 255, 200, 190}, {255, 255, 200, 190}, {214, 217, 28, 28},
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
static uint8_t *s_live_w;
static uint8_t *s_live_r;
static uint32_t *s_w_on;
static uint32_t *s_w_off;
static uint32_t *s_r_on;
static uint32_t *s_r_off;
static int s_tip_x;
static int s_tip_y;
static float s_tip_fx;
static float s_tip_fy;
static int s_tip_on;
static uint8_t *s_sprite;
static uint8_t *s_glow;
static uint16_t *s_dig_out;
static int s_sp_x;
static int s_sp_y;
static int s_sp_w;
static int s_sp_h;
static int s_shown_kmh;
static int s_sprite_internal;
static int s_place_d[3];

typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t n;
    uint16_t off;
} glyph_run_t;

static glyph_run_t *s_drun[10];
static uint32_t *s_dcol[10];
static unsigned s_drun_n[10];
static glyph_run_t *s_krun;
static uint32_t *s_kcol;
static unsigned s_krun_n;
static int s_runs_ready;
static uint16_t *s_zoom[2];
static int s_zoom_show;
static int s_zoom_next;
static SemaphoreHandle_t s_ppa_sem;
static int s_ppa_wait;
static int64_t s_ppa_kick;
static int64_t s_us_zoom;
static int64_t s_us_sweep;
static int64_t s_us_plate;
static int64_t s_us_digit;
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
static uint8_t *s_cap_w;
static uint8_t *s_cap_r;
static uint32_t *s_cap_save_w;
static uint32_t *s_cap_save_r;
static unsigned s_cap_n;
static uint16_t *s_bx;
static uint16_t *s_by;
static uint32_t *s_bcw;
static uint32_t *s_bcr;
static unsigned s_boff[BUCKETS + 1];
static uint32_t *s_bsave_w;
static uint32_t *s_bsave_r;
static int s_cap_bucket = -1;
static int s_cap_baked;
static int s_heavy_sw;
static int s_digits_synced;
static int s_plate_red;
static int s_tgt = -1;
static int s_step_limit = 1;
/* Live arc position. A 16 ms time constant hides a single 30 fps step
   without the old multi-frame catch-up. The opening still uses s_step_limit. */
static float s_arc = -1.f;
static int64_t s_arc_us;
static unsigned s_span_lo;
static unsigned s_span_hi;
static int s_force_reels;
static int s_fr[3];
static int s_marks_on;
static uint8_t s_mark_a[9];
static int s_mark_at[9];

typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t bkt;
    uint32_t sw;
} mark_px_t;

static mark_px_t *s_mark[9];
static unsigned s_mark_n[9];
static int s_w_cap = -1;
static int s_r_cap = -1;
static uint16_t *s_out_fb;
static int s_out_kmh;
static int s_digit_phase;
static int64_t s_zoom_pause;
static ppa_client_handle_t s_blend;
static int s_ready;
static int s_blend_warned;
static int64_t s_last_us;
static int s_bkt = -1;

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

/* Straight-alpha source-over. pr/pg/pb are the real color, not premultiplied.
   Adding the raw color and clamping turned every faint white feather solid. */
static uint16_t over565(uint16_t dst, unsigned pr, unsigned pg, unsigned pb, unsigned a)
{
    unsigned ia = 255u - a;
    unsigned dr = (dst >> 11) << 3;
    unsigned dg = ((dst >> 5) & 63u) << 2;
    unsigned db = (dst & 31u) << 3;
    unsigned r = ((pr * a + dr * ia) * 257u) >> 16;
    unsigned g = ((pg * a + dg * ia) * 257u) >> 16;
    unsigned b = ((pb * a + db * ia) * 257u) >> 16;
    return pack565(r, g, b);
}

static void *psram(size_t bytes)
{
    size_t n = (bytes + 63u) & ~(size_t)63u;
    void *p = heap_caps_aligned_alloc(64, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == 0) {
        p = heap_caps_aligned_alloc(64, n, MALLOC_CAP_8BIT);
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

static int bake_live(void);
static void build_sprite(void);
static void rebuild_sprite(int kmh);
static void build_marks(void);
static void apply_marks(void);
static uint32_t over_bgra(uint32_t dst, uint32_t src);
static void bake_cap_buckets(void);
static void build_caps(void);

static bool IRAM_ATTR ppa_done_cb(ppa_client_handle_t client, ppa_event_data_t *data, void *user)
{
    BaseType_t woken = pdFALSE;
    (void)client;
    (void)data;
    if (user) {
        xSemaphoreGiveFromISR((SemaphoreHandle_t)user, &woken);
    }
    return woken == pdTRUE;
}

static int open_ppa(void)
{
    ppa_client_config_t cfg;
    ppa_event_callbacks_t cbs;
    memset(&cfg, 0, sizeof(cfg));
    cfg.oper_type = PPA_OPERATION_BLEND;
    cfg.max_pending_trans_num = 1;
    cfg.data_burst_length = PPA_DATA_BURST_LENGTH_128;
    if (ppa_register_client(&cfg, &s_blend) != ESP_OK) {
        s_blend = 0;
        return 0;
    }
    s_ppa_sem = xSemaphoreCreateBinary();
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_trans_done = ppa_done_cb;
    if (ppa_client_register_event_callbacks(s_blend, &cbs) != ESP_OK) {
        s_ppa_sem = 0;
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
    s_zoom[0] = psram(RGB_BYTES);
    s_zoom[1] = psram(RGB_BYTES);
    if (s_raw == 0 || s_under == 0 || s_over == 0 || s_zoom[0] == 0 || s_zoom[1] == 0) {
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
    if (!bake_live()) {
        ESP_LOGE(TAG, "live plate alloc failed");
        return 0;
    }
    build_sprite();
    build_caps();
    build_marks();
    open_ppa();
    s_ready = 1;
    ESP_LOGI(TAG, "saber white %u red %u baked %u sprite %dx%d %s runs %s ppa %s",
             s_white_n, s_red_n, s_cap_baked ? s_boff[BUCKETS] : 0,
             s_sp_w, s_sp_h, s_sprite_internal ? "iram" : "psram",
             s_runs_ready ? "yes" : "no", s_blend ? "yes" : "no");
    return 1;
}

static void start_digits(void);

static void zoom_nearest(const uint8_t *src, uint16_t *dst)
{
    static uint16_t line[FACE_W];
    int sy;
    s_zoom_pause = 0;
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
        /* Plate DMA is done before the zoom is. Blend the digits in the
           rest of the copy so that work does not sit on the end of the frame. */
        if (s_digit_phase == 1 && s_ppa_sem && xSemaphoreTake(s_ppa_sem, 0) == pdTRUE) {
            int64_t hook = esp_timer_get_time();
            s_ppa_wait = 0;
            s_digit_phase = 0;
            start_digits();
            s_zoom_pause += esp_timer_get_time() - hook;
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

static int ppa_blend_rect(const void *bg, uint32_t bg_w, uint32_t bg_h,
                          uint32_t bx, uint32_t by, uint32_t bw, uint32_t bh,
                          const void *fg, uint32_t fg_w, uint32_t fg_h,
                          void *out, uint32_t out_w, uint32_t out_h, uint32_t out_bytes,
                          uint32_t ox, uint32_t oy, int async_kick)
{
    ppa_blend_oper_config_t cfg;
    esp_err_t err;
    if (s_blend == 0 || bg == 0 || fg == 0 || out == 0 || bw == 0 || bh == 0) {
        return 0;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.in_bg.buffer = bg;
    cfg.in_bg.pic_w = bg_w;
    cfg.in_bg.pic_h = bg_h;
    cfg.in_bg.block_w = bw;
    cfg.in_bg.block_h = bh;
    cfg.in_bg.block_offset_x = bx;
    cfg.in_bg.block_offset_y = by;
    cfg.in_bg.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;
    cfg.in_fg.buffer = fg;
    cfg.in_fg.pic_w = fg_w;
    cfg.in_fg.pic_h = fg_h;
    cfg.in_fg.block_w = bw;
    cfg.in_fg.block_h = bh;
    cfg.in_fg.blend_cm = PPA_BLEND_COLOR_MODE_ARGB8888;
    cfg.out.buffer = out;
    cfg.out.buffer_size = out_bytes;
    cfg.out.pic_w = out_w;
    cfg.out.pic_h = out_h;
    cfg.out.block_offset_x = ox;
    cfg.out.block_offset_y = oy;
    cfg.out.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;
    cfg.bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE;
    cfg.bg_alpha_fix_val = 255;
    cfg.fg_alpha_update_mode = PPA_ALPHA_NO_CHANGE;
    cfg.mode = (async_kick && s_ppa_sem) ? PPA_TRANS_MODE_NON_BLOCKING : PPA_TRANS_MODE_BLOCKING;
    cfg.user_data = s_ppa_sem;
    if (cfg.mode == PPA_TRANS_MODE_NON_BLOCKING) {
        xSemaphoreTake(s_ppa_sem, 0);
    }
    err = ppa_do_blend(s_blend, &cfg);
    if (err == ESP_OK && cfg.mode == PPA_TRANS_MODE_NON_BLOCKING) {
        s_ppa_wait = 1;
    }
    if (err != ESP_OK) {
        if (!s_blend_warned) {
            ESP_LOGE(TAG, "ppa blend %s", esp_err_to_name(err));
            s_blend_warned = 1;
        }
        return 0;
    }
    return 1;
}

/* The skirt is white that belongs to the digits. It is placed on top of
   the solid and the shadow. It is not added into the playfield, so a
   scrolling tile does not tint the halo. */
static int pix_is_glow(const uint8_t *p)
{
    unsigned a = p[4];
    return a > 0u && a < 255u && p[5] > 250u && p[6] > 250u && p[7] > 250u;
}

static void stamp_glow(const uint8_t *pix, unsigned n, int ox)
{
    unsigned i;
    if (s_glow == 0 || pix == 0) {
        return;
    }
    for (i = 0; i < n; i++) {
        int x;
        int y;
        unsigned sum;
        size_t o;
        if (!pix_is_glow(pix)) {
            pix += 8;
            continue;
        }
        x = (int)rd16(pix) + ox - s_sp_x;
        y = (int)rd16(pix + 2) - s_sp_y;
        pix += 8;
        if ((unsigned)x >= (unsigned)s_sp_w || (unsigned)y >= (unsigned)s_sp_h) {
            continue;
        }
        o = (size_t)y * (size_t)s_sp_w + (size_t)x;
        sum = (unsigned)s_glow[o] + (unsigned)pix[-4];
        s_glow[o] = (uint8_t)(sum > 255u ? 255u : sum);
    }
}

static void place_glow(uint16_t *fb)
{
    int y;
    if (s_glow == 0 || fb == 0 || s_sp_w <= 0) {
        return;
    }
    for (y = 0; y < s_sp_h; y++) {
        int x;
        const uint8_t *row = s_glow + (size_t)y * (size_t)s_sp_w;
        uint16_t *dst = fb + (size_t)(s_sp_y + y) * FACE_W + (size_t)s_sp_x;
        for (x = 0; x < s_sp_w; x++) {
            unsigned a = row[x];
            if (a == 0u) {
                continue;
            }
            dst[x] = over565(dst[x], 255u, 255u, 255u, a);
        }
    }
}

static uint32_t over_bgra(uint32_t dst, uint32_t src)
{
    unsigned sa = src >> 24;
    unsigned sr;
    unsigned sg;
    unsigned sb;
    unsigned da;
    unsigned inv;
    unsigned da_inv;
    unsigned oa;
    unsigned dr;
    unsigned dg;
    unsigned db;
    unsigned r;
    unsigned g;
    unsigned b;
    if (sa == 0u) {
        return dst;
    }
    if (sa == 255u) {
        return src;
    }
    sr = (src >> 16) & 255u;
    sg = (src >> 8) & 255u;
    sb = src & 255u;
    da = dst >> 24;
    dr = (dst >> 16) & 255u;
    dg = (dst >> 8) & 255u;
    db = dst & 255u;
    inv = 255u - sa;
    da_inv = da * inv;
    oa = sa + da_inv / 255u;
    if (oa == 0u) {
        return 0;
    }
    r = (sr * sa + dr * da_inv / 255u) / oa;
    g = (sg * sa + dg * da_inv / 255u) / oa;
    b = (sb * sa + db * da_inv / 255u) / oa;
    return b | (g << 8) | (r << 16) | (oa << 24);
}

static uint32_t px_bgra(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t *live_px(uint8_t *live, unsigned x, unsigned y)
{
    return (uint32_t *)(live + ((size_t)y * FACE_W + x) * 4u);
}

/* One ARGB of vignette, rim, the current sweep, and the ticks. A frame
   rewrites only the buckets the needle entered or left, then one PPA
   blend paints the whole dial. Digits stay a small second blend. */
static int bake_live(void)
{
    size_t i;
    unsigned n;
    const uint8_t *pix;
    s_live_w = psram(ARGB_BYTES);
    s_live_r = psram(ARGB_BYTES);
    s_w_on = psram((size_t)s_white_n * 4u);
    s_w_off = psram((size_t)s_white_n * 4u);
    s_r_on = psram((size_t)s_red_n * 4u);
    s_r_off = psram((size_t)s_red_n * 4u);
    if (s_live_w == 0 || s_live_r == 0 || s_w_on == 0 || s_w_off == 0 || s_r_on == 0 || s_r_off == 0) {
        return 0;
    }
    for (i = 0; i < PIXELS; i++) {
        uint32_t c = over_bgra(px_bgra(s_under + i * 4u), px_bgra(s_over + i * 4u));
        ((uint32_t *)s_live_w)[i] = c;
        ((uint32_t *)s_live_r)[i] = c;
    }
    pix = s_white;
    for (n = 0; n < s_white_n; n++) {
        unsigned x = rd16(pix);
        unsigned y = rd16(pix + 2);
        uint32_t sw = (uint32_t)pix[7] | ((uint32_t)pix[6] << 8) | ((uint32_t)pix[5] << 16) | ((uint32_t)pix[4] << 24);
        uint32_t bg = px_bgra(s_under + ((size_t)y * FACE_W + x) * 4u);
        uint32_t top = px_bgra(s_over + ((size_t)y * FACE_W + x) * 4u);
        s_w_off[n] = over_bgra(bg, top);
        s_w_on[n] = over_bgra(over_bgra(bg, sw), top);
        pix += 8;
    }
    pix = s_red;
    for (n = 0; n < s_red_n; n++) {
        unsigned x = rd16(pix);
        unsigned y = rd16(pix + 2);
        uint32_t sw = (uint32_t)pix[7] | ((uint32_t)pix[6] << 8) | ((uint32_t)pix[5] << 16) | ((uint32_t)pix[4] << 24);
        uint32_t bg = px_bgra(s_under + ((size_t)y * FACE_W + x) * 4u);
        uint32_t top = px_bgra(s_over + ((size_t)y * FACE_W + x) * 4u);
        s_r_off[n] = over_bgra(bg, top);
        s_r_on[n] = over_bgra(over_bgra(bg, sw), top);
        pix += 8;
    }
    return 1;
}

static const uint8_t *s_sort_pix;

static int cmp_pix_idx(const void *a, const void *b)
{
    unsigned ia = *(const unsigned *)a;
    unsigned ib = *(const unsigned *)b;
    unsigned ya = rd16(s_sort_pix + ia * 8u + 2u);
    unsigned yb = rd16(s_sort_pix + ib * 8u + 2u);
    unsigned xa;
    unsigned xb;
    if (ya != yb) {
        return (ya < yb) ? -1 : 1;
    }
    xa = rd16(s_sort_pix + ia * 8u);
    xb = rd16(s_sort_pix + ib * 8u);
    return (xa > xb) - (xa < xb);
}

/* One horizontal run per ink row. Rebuilding a number is then a few
   sequential copies instead of a scatter through the raw lists. */
static int bake_runs(const uint8_t *pix, unsigned n, glyph_run_t **out_runs, uint32_t **out_cols, unsigned *out_nr)
{
    unsigned *idx;
    unsigned i;
    unsigned runs_n = 0;
    unsigned cols_n = 0;
    unsigned prev_x = 0;
    unsigned prev_y = 0xFFFFFFFFu;
    glyph_run_t *runs;
    uint32_t *cols;
    unsigned ri = 0;
    unsigned ci = 0;
    if (n == 0 || pix == 0) {
        return 0;
    }
    idx = malloc((size_t)n * sizeof(unsigned));
    if (idx == 0) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        idx[i] = i;
    }
    s_sort_pix = pix;
    qsort(idx, n, sizeof(unsigned), cmp_pix_idx);
    for (i = 0; i < n; i++) {
        const uint8_t *p = pix + idx[i] * 8u;
        unsigned x;
        unsigned y;
        if (pix_is_glow(p)) {
            continue;
        }
        x = rd16(p);
        y = rd16(p + 2);
        if (y == prev_y && x == prev_x) {
            /* Duplicate sample. Composite it into the pixel already counted. */
        } else if (y != prev_y || x != prev_x + 1u) {
            runs_n++;
            cols_n++;
        } else {
            cols_n++;
        }
        prev_x = x;
        prev_y = y;
    }
    if (runs_n == 0 || cols_n == 0) {
        free(idx);
        *out_runs = 0;
        *out_cols = 0;
        *out_nr = 0;
        return 1;
    }
    runs = heap_caps_malloc((size_t)runs_n * sizeof(glyph_run_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (runs == 0) {
        runs = psram((size_t)runs_n * sizeof(glyph_run_t));
    }
    cols = psram((size_t)cols_n * sizeof(uint32_t));
    if (runs == 0 || cols == 0) {
        free(idx);
        free(runs);
        free(cols);
        return 0;
    }
    memset(cols, 0, (size_t)cols_n * sizeof(uint32_t));
    prev_y = 0xFFFFFFFFu;
    for (i = 0; i < n; i++) {
        const uint8_t *p = pix + idx[i] * 8u;
        unsigned x;
        unsigned y;
        uint32_t src;
        if (pix_is_glow(p)) {
            continue;
        }
        x = rd16(p);
        y = rd16(p + 2);
        src = (uint32_t)p[7] | ((uint32_t)p[6] << 8) | ((uint32_t)p[5] << 16) | ((uint32_t)p[4] << 24);
        if (ri == 0 || y != prev_y || x > prev_x + 1u) {
            if (ri >= runs_n || ci >= cols_n) {
                free(idx);
                free(runs);
                free(cols);
                return 0;
            }
            runs[ri].x = (uint16_t)x;
            runs[ri].y = (uint16_t)y;
            runs[ri].n = 0;
            runs[ri].off = (uint16_t)ci;
            ri++;
        }
        if (runs[ri - 1].n > 0 && x == prev_x && y == prev_y) {
            uint32_t *dst = cols + runs[ri - 1].off + runs[ri - 1].n - 1u;
            if (*dst == 0u || (src >> 24) == 255u) {
                *dst = src;
            } else {
                *dst = over_bgra(*dst, src);
            }
        } else {
            if (ci >= cols_n) {
                free(idx);
                free(runs);
                free(cols);
                return 0;
            }
            cols[ci++] = src;
            runs[ri - 1].n++;
        }
        prev_x = x;
        prev_y = y;
    }
    free(idx);
    *out_runs = runs;
    *out_cols = cols;
    *out_nr = ri;
    return 1;
}

static void blit_runs(const glyph_run_t *runs, unsigned nr, const uint32_t *cols, int ox)
{
    unsigned r;
    if (runs == 0 || cols == 0 || s_sprite == 0) {
        return;
    }
    for (r = 0; r < nr; r++) {
        int x = (int)runs[r].x + ox - s_sp_x;
        int y = (int)runs[r].y - s_sp_y;
        unsigned n = runs[r].n;
        const uint32_t *src;
        uint32_t *dst;
        unsigned i;
        if ((unsigned)y >= (unsigned)s_sp_h || n == 0) {
            continue;
        }
        if (x < 0) {
            unsigned skip = (unsigned)(-x);
            if (skip >= n) {
                continue;
            }
            x = 0;
            n -= skip;
            src = cols + runs[r].off + skip;
        } else {
            src = cols + runs[r].off;
        }
        if ((unsigned)x >= (unsigned)s_sp_w) {
            continue;
        }
        if (x + (int)n > s_sp_w) {
            n = (unsigned)(s_sp_w - x);
        }
        dst = (uint32_t *)(s_sprite + ((size_t)y * (size_t)s_sp_w + (size_t)x) * 4u);
        for (i = 0; i < n; i++) {
            uint32_t s = src[i];
            uint32_t d = dst[i];
            if (d == 0u || (s >> 24) == 255u) {
                dst[i] = s;
            } else if ((s >> 24) != 0u) {
                dst[i] = over_bgra(d, s);
            }
        }
    }
}

static void consider_xy(int x, int y, int *x0, int *y0, int *x1, int *y1)
{
    if (x < *x0) {
        *x0 = x;
    }
    if (y < *y0) {
        *y0 = y;
    }
    if (x > *x1) {
        *x1 = x;
    }
    if (y > *y1) {
        *y1 = y;
    }
}

static void bounds_list(const uint8_t *pix, unsigned n, int ox, int *x0, int *y0, int *x1, int *y1)
{
    unsigned i;
    for (i = 0; i < n; i++) {
        consider_xy((int)rd16(pix) + ox, (int)rd16(pix + 2), x0, y0, x1, y1);
        pix += 8;
    }
}

static void build_sprite(void)
{
    int x0 = FACE_W;
    int y0 = FACE_W;
    int x1 = 0;
    int y1 = 0;
    int d;
    size_t bytes;
    for (d = 0; d < 10; d++) {
        bounds_list(s_digits[d], s_digit_n[d], 0, &x0, &y0, &x1, &y1);
        bounds_list(s_digits[d], s_digit_n[d], 65, &x0, &y0, &x1, &y1);
        bounds_list(s_digits[d], s_digit_n[d], 130, &x0, &y0, &x1, &y1);
    }
    bounds_list(s_kmh, s_kmh_n, 0, &x0, &y0, &x1, &y1);
    if (x1 < x0) {
        s_sp_w = 0;
        s_sp_h = 0;
        return;
    }
    x0 = (x0 - 2) & ~7;
    if (x0 < 0) {
        x0 = 0;
    }
    y0 -= 2;
    if (y0 < 0) {
        y0 = 0;
    }
    x1 += 2;
    y1 += 2;
    s_sp_w = (x1 - x0 + 8) & ~7;
    s_sp_h = (y1 - y0 + 2) & ~1;
    if (x0 + s_sp_w > FACE_W) {
        s_sp_w = FACE_W - x0;
        s_sp_w &= ~7;
    }
    if (y0 + s_sp_h > FACE_W) {
        s_sp_h = FACE_W - y0;
    }
    s_sp_x = x0;
    s_sp_y = y0;
    bytes = (size_t)s_sp_w * (size_t)s_sp_h;
    s_sprite = heap_caps_aligned_alloc(64, (bytes * 4u + 63u) & ~(size_t)63u,
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_sprite_internal = s_sprite != 0;
    if (s_sprite == 0) {
        s_sprite = psram(bytes * 4u);
    }
    s_dig_out = psram((bytes * 2u + 63u) & ~(size_t)63u);
    s_glow = psram(bytes);
    if (s_sprite == 0 || s_dig_out == 0) {
        s_sp_w = 0;
        s_sp_h = 0;
        s_shown_kmh = -1;
        return;
    }
    s_place_d[0] = -1;
    s_place_d[1] = -1;
    s_place_d[2] = -1;
    s_shown_kmh = -1;
    s_runs_ready = 1;
    for (d = 0; d < 10; d++) {
        if (!bake_runs(s_digits[d], s_digit_n[d], &s_drun[d], &s_dcol[d], &s_drun_n[d])) {
            s_runs_ready = 0;
        }
    }
    if (!bake_runs(s_kmh, s_kmh_n, &s_krun, &s_kcol, &s_krun_n)) {
        s_runs_ready = 0;
    }
    /* Draw 000 now so the first sweep frame is not also a digit rebuild. */
    rebuild_sprite(0);
}

static void plot_sprite(const uint8_t *pix, unsigned n, int ox)
{
    unsigned i;
    for (i = 0; i < n; i++) {
        int x = (int)rd16(pix) + ox - s_sp_x;
        int y = (int)rd16(pix + 2) - s_sp_y;
        uint32_t src;
        uint32_t *dst;
        if ((unsigned)x < (unsigned)s_sp_w && (unsigned)y < (unsigned)s_sp_h) {
            if (pix_is_glow(pix)) {
                unsigned sum;
                size_t o = (size_t)y * (size_t)s_sp_w + (size_t)x;
                if (s_glow) {
                    sum = (unsigned)s_glow[o] + (unsigned)pix[4];
                    s_glow[o] = (uint8_t)(sum > 255u ? 255u : sum);
                }
            } else {
                dst = (uint32_t *)(s_sprite + ((size_t)y * (size_t)s_sp_w + (size_t)x) * 4u);
                src = (uint32_t)pix[7] | ((uint32_t)pix[6] << 8) | ((uint32_t)pix[5] << 16) | ((uint32_t)pix[4] << 24);
                if (*dst == 0u || (src >> 24) == 255u) {
                    *dst = src;
                } else {
                    *dst = over_bgra(*dst, src);
                }
            }
        }
        pix += 8;
    }
}

static void write_digit(int place, int dig, int clear)
{
    const uint8_t *pix;
    unsigned n;
    unsigned i;
    if ((unsigned)dig > 9u || s_sprite == 0) {
        return;
    }
    pix = s_digits[dig];
    n = s_digit_n[dig];
    for (i = 0; i < n; i++) {
        int x = (int)rd16(pix) + place * 65 - s_sp_x;
        int y = (int)rd16(pix + 2) - s_sp_y;
        uint32_t *dst;
        uint32_t src;
        if ((unsigned)x >= (unsigned)s_sp_w || (unsigned)y >= (unsigned)s_sp_h) {
            pix += 8;
            continue;
        }
        dst = (uint32_t *)(s_sprite + ((size_t)y * (size_t)s_sp_w + (size_t)x) * 4u);
        if (clear) {
            *dst = 0;
            if (s_glow) {
                s_glow[(size_t)y * (size_t)s_sp_w + (size_t)x] = 0;
            }
        } else if (pix_is_glow(pix)) {
            unsigned sum;
            size_t o = (size_t)y * (size_t)s_sp_w + (size_t)x;
            if (s_glow) {
                sum = (unsigned)s_glow[o] + (unsigned)pix[4];
                s_glow[o] = (uint8_t)(sum > 255u ? 255u : sum);
            }
        } else {
            src = (uint32_t)pix[7] | ((uint32_t)pix[6] << 8) | ((uint32_t)pix[5] << 16) | ((uint32_t)pix[4] << 24);
            if (*dst == 0u || (src >> 24) == 255u) {
                *dst = src;
            } else {
                *dst = over_bgra(*dst, src);
            }
        }
        pix += 8;
    }
}

static void rebuild_reels(int d0, int d1, int d2)
{
    int next[3];
    int i;
    if (s_sprite == 0) {
        return;
    }
    next[0] = d0;
    next[1] = d1;
    next[2] = d2;
    if (s_place_d[0] == next[0] && s_place_d[1] == next[1] && s_place_d[2] == next[2]) {
        return;
    }
    /* Digits overlap each other and KM/H, so clear the readout and draw
       it once, back to front. */
    memset(s_sprite, 0, (size_t)s_sp_w * (size_t)s_sp_h * 4u);
    if (s_glow) {
        memset(s_glow, 0, (size_t)s_sp_w * (size_t)s_sp_h);
    }
    if (s_runs_ready) {
        for (i = 0; i < 3; i++) {
            if (next[i] >= 0 && next[i] <= 9) {
                blit_runs(s_drun[next[i]], s_drun_n[next[i]], s_dcol[next[i]], i * 65);
            }
        }
        blit_runs(s_krun, s_krun_n, s_kcol, 0);
        for (i = 0; i < 3; i++) {
            if (next[i] >= 0 && next[i] <= 9) {
                stamp_glow(s_digits[next[i]], s_digit_n[next[i]], i * 65);
            }
        }
        stamp_glow(s_kmh, s_kmh_n, 0);
    } else {
        for (i = 0; i < 3; i++) {
            if (next[i] >= 0 && next[i] <= 9) {
                write_digit(i, next[i], 0);
            }
        }
        plot_sprite(s_kmh, s_kmh_n, 0);
    }
    for (i = 0; i < 3; i++) {
        s_place_d[i] = next[i];
    }
    if (d0 >= 0 && d1 >= 0 && d2 >= 0) {
        s_shown_kmh = d0 * 100 + d1 * 10 + d2;
    }
}

static void rebuild_sprite(int kmh)
{
    if (kmh < 0) {
        kmh = 0;
    }
    if (kmh > 999) {
        kmh = 999;
    }
    rebuild_reels(kmh / 100, (kmh / 10) % 10, kmh % 10);
}

/* A degree step already fills the spare under 33 ms. Keep the old speed
   number until a present that does not move the needle. */
static void digits_sync(int kmh)
{
    s_digits_synced = 1;
    if (s_force_reels) {
        rebuild_reels(s_fr[0], s_fr[1], s_fr[2]);
        return;
    }
    if (s_shown_kmh == kmh) {
        return;
    }
    if (s_shown_kmh >= 0 && s_heavy_sw) {
        return;
    }
    rebuild_sprite(kmh);
}

static void apply_span(uint8_t *live, const uint8_t *pix, const uint32_t *on, const uint32_t *off,
                       unsigned begin, unsigned end, int show)
{
    unsigned i;
    pix += (unsigned long)begin * 8u;
    for (i = begin; i < end; i++) {
        unsigned x = rd16(pix);
        unsigned y = rd16(pix + 2);
        if (x < FACE_W && y < FACE_W) {
            *live_px(live, x, y) = show ? on[i] : off[i];
        }
        pix += 8;
    }
}

static void cap_pixel(uint8_t *live, int x, int y, uint32_t cap, int overlap)
{
    size_t o;
    uint32_t c;
    if ((unsigned)x >= FACE_W || (unsigned)y >= FACE_W) {
        return;
    }
    o = ((size_t)y * FACE_W + (size_t)x) * 4u;
    if (overlap) {
        c = over_bgra(px_bgra(live + o), cap);
    } else {
        c = over_bgra(px_bgra(s_under + o), cap);
    }
    c = over_bgra(c, px_bgra(s_over + o));
    *live_px(live, (unsigned)x, (unsigned)y) = c;
}

static void restore_cap_at(int cx, int cy, float fx, float fy)
{
    const uint8_t *spr = s_cap_w;
    unsigned i;
    for (i = 0; i < s_cap_n; i++) {
        int dx = (int)(int8_t)spr[0];
        int dy = (int)(int8_t)spr[1];
        int x = cx + dx;
        int y = cy + dy;
        if ((float)dx * fx + (float)dy * fy > 0.f && (unsigned)x < FACE_W && (unsigned)y < FACE_W) {
            *live_px(s_live_w, (unsigned)x, (unsigned)y) = s_cap_save_w[i];
            *live_px(s_live_r, (unsigned)x, (unsigned)y) = s_cap_save_r[i];
        }
        spr += 6;
    }
}

static void stamp_cap_at(int cx, int cy, float fx, float fy)
{
    unsigned i;
    const uint8_t *w = s_cap_w;
    const uint8_t *r = s_cap_r;
    for (i = 0; i < s_cap_n; i++) {
        int dx = (int)(int8_t)w[0];
        int dy = (int)(int8_t)w[1];
        int x = cx + dx;
        int y = cy + dy;
        if ((float)dx * fx + (float)dy * fy > 0.f && (unsigned)x < FACE_W && (unsigned)y < FACE_W) {
            uint32_t cw = (uint32_t)w[5] | ((uint32_t)w[4] << 8) | ((uint32_t)w[3] << 16) | ((uint32_t)w[2] << 24);
            uint32_t cr = (uint32_t)r[5] | ((uint32_t)r[4] << 8) | ((uint32_t)r[3] << 16) | ((uint32_t)r[2] << 24);
            s_cap_save_w[i] = *live_px(s_live_w, (unsigned)x, (unsigned)y);
            s_cap_save_r[i] = *live_px(s_live_r, (unsigned)x, (unsigned)y);
            cap_pixel(s_live_w, x, y, cw, 0);
            cap_pixel(s_live_r, x, y, cr, 0);
        }
        w += 6;
        r += 6;
    }
}

static void restore_baked_cap(int bucket, int red)
{
    unsigned i;
    unsigned begin;
    unsigned end;
    uint8_t *live;
    uint32_t *save;
    if (bucket < 0 || s_bsave_w == 0) {
        return;
    }
    live = red ? s_live_r : s_live_w;
    save = red ? s_bsave_r : s_bsave_w;
    begin = s_boff[bucket];
    end = s_boff[bucket + 1];
    for (i = begin; i < end; i++) {
        *live_px(live, s_bx[i], s_by[i]) = save[i - begin];
    }
}

static void stamp_baked_cap(int bucket, int red)
{
    unsigned i;
    unsigned begin;
    unsigned end;
    uint8_t *live;
    const uint32_t *color;
    uint32_t *save;
    if (bucket < 0 || s_bsave_w == 0) {
        return;
    }
    live = red ? s_live_r : s_live_w;
    color = red ? s_bcr : s_bcw;
    save = red ? s_bsave_r : s_bsave_w;
    begin = s_boff[bucket];
    end = s_boff[bucket + 1];
    for (i = begin; i < end; i++) {
        unsigned k = i - begin;
        unsigned x = s_bx[i];
        unsigned y = s_by[i];
        save[k] = *live_px(live, x, y);
        *live_px(live, x, y) = color[i];
    }
}

static void mark_sw(int bkt0, int w0, int r0, int tip0, int x0, int y0)
{
    s_heavy_sw = (s_bkt != bkt0 || s_w_cap != w0 || s_r_cap != r0 || s_tip_on != tip0
                  || s_tip_x != x0 || s_tip_y != y0);
}

static uint32_t list_bgra(const uint8_t *pix)
{
    return (uint32_t)pix[7] | ((uint32_t)pix[6] << 8) | ((uint32_t)pix[5] << 16) | ((uint32_t)pix[4] << 24);
}

static int bkt_of_index(unsigned idx)
{
    int lo = 0;
    int hi = (int)BUCKETS - 1;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (idx < s_woff[mid + 1]) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return lo;
}

typedef struct {
    uint32_t key;
    uint32_t idx;
} sw_key_t;

static int cmp_sw_key(const void *a, const void *b)
{
    uint32_t ka = ((const sw_key_t *)a)->key;
    uint32_t kb = ((const sw_key_t *)b)->key;
    if (ka < kb) {
        return -1;
    }
    if (ka > kb) {
        return 1;
    }
    return 0;
}

static int nearest_mark(float travel)
{
    float v = travel / 33.75f;
    float wrap = 360.0f / 33.75f;
    int best = 0;
    float bestd = 99.0f;
    int k;
    for (k = 0; k < 9; k++) {
        float d = v - (float)k;
        if (d < 0.0f) {
            d = -d;
        }
        if (k == 0) {
            float w = v - wrap;
            if (w < 0.0f) {
                w = -w;
            }
            if (w < d) {
                d = w;
            }
        }
        if (d < bestd) {
            bestd = d;
            best = k;
        }
    }
    if (bestd > 0.85f) {
        return -1;
    }
    return best;
}

/* Group tick and numeral pixels by the 0–8 mark they belong to, so the
   opening can fade each one in as the arc arrives. */
static void build_marks(void)
{
    sw_key_t *keys;
    unsigned nkeys = s_white_n;
    unsigned i;
    unsigned counts[9];
    int y;
    int m;
    if (s_over == 0 || s_white == 0 || s_white_n == 0) {
        return;
    }
    keys = malloc((size_t)nkeys * sizeof(sw_key_t));
    if (keys == 0) {
        return;
    }
    for (i = 0; i < nkeys; i++) {
        unsigned x = rd16(s_white + i * 8u);
        unsigned yy = rd16(s_white + i * 8u + 2u);
        keys[i].key = (yy << 16) | x;
        keys[i].idx = i;
    }
    qsort(keys, nkeys, sizeof(sw_key_t), cmp_sw_key);
    memset(counts, 0, sizeof(counts));
    for (y = 0; y < FACE_W; y++) {
        int x;
        for (x = 0; x < FACE_W; x++) {
            uint32_t top = px_bgra(s_over + ((size_t)y * FACE_W + (size_t)x) * 4u);
            float ang;
            float travel;
            int mark;
            if ((top >> 24) < 16u) {
                continue;
            }
            ang = atan2f(360.0f - ((float)y + 0.5f), ((float)x + 0.5f) - 360.0f) * (180.0f / 3.14159265f);
            if (ang < 0.0f) {
                ang += 360.0f;
            }
            travel = fmodf(225.728f - ang, 360.0f);
            if (travel < 0.0f) {
                travel += 360.0f;
            }
            mark = nearest_mark(travel);
            if (mark >= 0) {
                counts[mark]++;
            }
        }
    }
    for (m = 0; m < 9; m++) {
        if (counts[m] == 0) {
            continue;
        }
        s_mark[m] = psram((size_t)counts[m] * sizeof(mark_px_t));
        if (s_mark[m] == 0) {
            free(keys);
            return;
        }
        counts[m] = 0;
    }
    for (y = 0; y < FACE_W; y++) {
        int x;
        for (x = 0; x < FACE_W; x++) {
            uint32_t top = px_bgra(s_over + ((size_t)y * FACE_W + (size_t)x) * 4u);
            float ang;
            float travel;
            int mark;
            mark_px_t *px;
            sw_key_t probe;
            sw_key_t *found;
            if ((top >> 24) < 16u) {
                continue;
            }
            ang = atan2f(360.0f - ((float)y + 0.5f), ((float)x + 0.5f) - 360.0f) * (180.0f / 3.14159265f);
            if (ang < 0.0f) {
                ang += 360.0f;
            }
            travel = fmodf(225.728f - ang, 360.0f);
            if (travel < 0.0f) {
                travel += 360.0f;
            }
            mark = nearest_mark(travel);
            if (mark < 0 || s_mark[mark] == 0) {
                continue;
            }
            px = &s_mark[mark][counts[mark]++];
            px->x = (uint16_t)x;
            px->y = (uint16_t)y;
            px->bkt = 0xFFFF;
            px->sw = 0;
            probe.key = ((uint32_t)y << 16) | (uint32_t)x;
            probe.idx = 0;
            found = bsearch(&probe, keys, nkeys, sizeof(sw_key_t), cmp_sw_key);
            if (found) {
                px->sw = found->idx;
                px->bkt = (uint16_t)bkt_of_index(found->idx);
            }
        }
    }
    free(keys);
    for (m = 0; m < 9; m++) {
        s_mark_n[m] = counts[m];
        s_mark_at[m] = (int)((float)m * 33.75f + 0.728f);
        if (s_mark_at[m] > (int)BUCKETS - 1) {
            s_mark_at[m] = (int)BUCKETS - 1;
        }
    }
    ESP_LOGI(TAG, "marks %u %u %u %u %u %u %u %u %u",
             s_mark_n[0], s_mark_n[1], s_mark_n[2], s_mark_n[3], s_mark_n[4],
             s_mark_n[5], s_mark_n[6], s_mark_n[7], s_mark_n[8]);
}

static void write_mark_px(const mark_px_t *px, unsigned fade)
{
    size_t o = ((size_t)px->y * FACE_W + (size_t)px->x) * 4u;
    uint32_t under = px_bgra(s_under + o);
    uint32_t top = px_bgra(s_over + o);
    int lit = px->bkt != 0xFFFF && s_bkt >= 0 && (int)px->bkt <= s_bkt;
    uint32_t base_w = under;
    uint32_t base_r = under;
    unsigned oa;
    if (lit) {
        base_w = over_bgra(under, list_bgra(s_white + px->sw * 8u));
        base_r = over_bgra(under, list_bgra(s_red + px->sw * 8u));
    }
    if (fade >= 255u) {
        if (px->bkt == 0xFFFF) {
            uint32_t c = over_bgra(under, top);
            *live_px(s_live_w, px->x, px->y) = c;
            *live_px(s_live_r, px->x, px->y) = c;
        } else if (lit) {
            *live_px(s_live_w, px->x, px->y) = s_w_on[px->sw];
            *live_px(s_live_r, px->x, px->y) = s_r_on[px->sw];
        } else {
            *live_px(s_live_w, px->x, px->y) = s_w_off[px->sw];
            *live_px(s_live_r, px->x, px->y) = s_r_off[px->sw];
        }
        return;
    }
    oa = (unsigned)(top >> 24) * fade / 255u;
    top = (top & 0x00ffffffu) | (oa << 24);
    *live_px(s_live_w, px->x, px->y) = (oa == 0u) ? base_w : over_bgra(base_w, top);
    *live_px(s_live_r, px->x, px->y) = (oa == 0u) ? base_r : over_bgra(base_r, top);
}

static int mark_in_span(int m)
{
    unsigned i;
    if (s_span_hi <= s_span_lo) {
        return 0;
    }
    for (i = 0; i < s_mark_n[m]; i++) {
        uint32_t sw = s_mark[m][i].sw;
        if (s_mark[m][i].bkt != 0xFFFF && sw >= s_span_lo && sw < s_span_hi) {
            return 1;
        }
    }
    return 0;
}

static void paint_mark(int m, unsigned fade)
{
    unsigned i;
    for (i = 0; i < s_mark_n[m]; i++) {
        write_mark_px(&s_mark[m][i], fade);
    }
}

static void apply_marks(void)
{
    int m;
    if (!s_marks_on) {
        return;
    }
    for (m = 0; m < 9; m++) {
        int paint = 0;
        if (s_mark_n[m] == 0) {
            continue;
        }
        if (s_mark_a[m] > 0 && s_mark_a[m] < 255) {
            if (s_mark_a[m] < 170) {
                s_mark_a[m] = (uint8_t)(s_mark_a[m] + 85);
            } else {
                s_mark_a[m] = 255;
            }
            paint = 1;
        } else if (s_bkt >= s_mark_at[m] && s_mark_a[m] == 0) {
            s_mark_a[m] = 85;
            paint = 1;
        } else if (s_mark_a[m] == 0 && mark_in_span(m)) {
            paint = 1;
        }
        if (paint) {
            paint_mark(m, s_mark_a[m]);
        }
    }
}

/* One present is 33 ms. This closes most of a jump inside that present
   and the rest on the next, which is shorter than a 30–60 ms ease and
   is not a one-degree walk. The opening does not use it. */
#define ARC_TAU_S 0.016f

static int live_pad(int want)
{
    int64_t now = esp_timer_get_time();
    float dt = ARC_TAU_S;
    float target;
    float k;
    int step;
    if (s_arc_us != 0) {
        dt = (float)(now - s_arc_us) * (1.0f / 1000000.0f);
    }
    s_arc_us = now;
    if (dt < 0.0f) {
        dt = 0.0f;
    }
    if (dt > 0.05f) {
        dt = 0.05f;
    }
    /* First live sample, or a return from rest: sit on the new rpm.
       The opening has already caught the boot sweep up. */
    if (s_arc < 0.0f) {
        if (want < 0) {
            return -1;
        }
        s_arc = (float)want;
        return want;
    }
    target = (want < 0) ? -1.0f : (float)want;
    k = 1.0f - expf(-dt / ARC_TAU_S);
    s_arc += (target - s_arc) * k;
    if (s_arc > target) {
        if (s_arc - target < 0.35f) {
            s_arc = target;
        }
    } else if (target - s_arc < 0.35f) {
        s_arc = target;
    }
    if (s_arc < 0.0f) {
        s_arc = -1.0f;
        return -1;
    }
    step = (int)(s_arc + 0.5f);
    if (step < 0) {
        step = 0;
    }
    if (step > (int)BUCKETS - 1) {
        step = (int)BUCKETS - 1;
    }
    return step;
}

/* s_step_limit 0 is the live pad above. The opening keeps a small cap so
   the boot sweep stays a walk. */
static int approach_bkt(int have, int want)
{
    int lim = s_step_limit;
    int d;
    if (lim <= 0) {
        return live_pad(want);
    }
    if (want > have) {
        d = want - have;
        if (d > lim) {
            d = lim;
        }
        return have + d;
    }
    if (want < have) {
        d = have - want;
        if (d > lim) {
            d = lim;
        }
        return have - d;
    }
    return have;
}

static void sync_live(int rpm)
{
    float end_tr = 0.f;
    float ang;
    float fx = 0.f;
    float fy = 0.f;
    int to;
    int step;
    int tx = s_tip_x;
    int ty = s_tip_y;
    int move_cap;
    int show_red;
    int bkt0 = s_bkt;
    int w0 = s_w_cap;
    int r0 = s_r_cap;
    int tip0 = s_tip_on;
    int x0 = s_tip_x;
    int y0 = s_tip_y;
    if (rpm <= 0) {
        to = -1;
    } else {
        if (rpm > 8000) {
            rpm = 8000;
        }
        end_tr = (float)rpm * 33.75f / 1000.f + 0.728f;
        to = (int)end_tr;
        if (to > (int)BUCKETS - 1) {
            to = (int)BUCKETS - 1;
        }
    }
    s_tgt = to;
    s_span_lo = 0;
    s_span_hi = 0;
    step = approach_bkt(s_bkt, to);
    /* Caught up: same plate choice as before. While chasing, follow the
       degree that is actually on the plates. */
    if (step == to) {
        show_red = rpm >= REDLINE_RPM;
    } else {
        show_red = step >= REDLINE_BKT;
    }
    s_plate_red = show_red;
    if (s_cap_baked) {
        /* The tube already steps once per degree. The round cap stays on
           that step, and only the plate about to be shown is restamped. */
        if (s_cap_bucket != step) {
            if (s_w_cap >= 0) {
                restore_baked_cap(s_w_cap, 0);
                s_w_cap = -1;
            }
            if (s_r_cap >= 0) {
                restore_baked_cap(s_r_cap, 1);
                s_r_cap = -1;
            }
        }
        if (step != s_bkt) {
            if (step > s_bkt) {
                s_span_lo = s_woff[s_bkt + 1];
                s_span_hi = s_woff[step + 1];
                apply_span(s_live_w, s_white, s_w_on, s_w_off, s_span_lo, s_span_hi, 1);
                apply_span(s_live_r, s_red, s_r_on, s_r_off, s_roff[s_bkt + 1], s_roff[step + 1], 1);
            } else {
                s_span_lo = s_woff[step + 1];
                s_span_hi = s_woff[s_bkt + 1];
                apply_span(s_live_w, s_white, s_w_on, s_w_off, s_span_lo, s_span_hi, 0);
                apply_span(s_live_r, s_red, s_r_on, s_r_off, s_roff[step + 1], s_roff[s_bkt + 1], 0);
            }
            s_bkt = step;
        }
        if (step >= 0 && show_red && s_r_cap != step) {
            stamp_baked_cap(step, 1);
            s_r_cap = step;
        } else if (step >= 0 && !show_red && s_w_cap != step) {
            stamp_baked_cap(step, 0);
            s_w_cap = step;
        }
        s_cap_bucket = step;
        mark_sw(bkt0, w0, r0, tip0, x0, y0);
        apply_marks();
        return;
    }
    if (step >= 0) {
        float shown = (step == to) ? end_tr : ((float)step + 0.5f);
        ang = (START_DEG - shown) * (3.14159265f / 180.f);
        fx = sinf(ang);
        fy = cosf(ang);
        tx = (int)(360.f + 299.f * cosf(ang) + 0.5f);
        ty = (int)(360.f - 299.f * sinf(ang) + 0.5f);
    }
    move_cap = (step < 0) || !s_tip_on || tx != s_tip_x || ty != s_tip_y;
    if (s_tip_on && move_cap) {
        restore_cap_at(s_tip_x, s_tip_y, s_tip_fx, s_tip_fy);
        s_tip_on = 0;
    }
    if (step != s_bkt) {
        if (step > s_bkt) {
            s_span_lo = s_woff[s_bkt + 1];
            s_span_hi = s_woff[step + 1];
            apply_span(s_live_w, s_white, s_w_on, s_w_off, s_span_lo, s_span_hi, 1);
            apply_span(s_live_r, s_red, s_r_on, s_r_off, s_roff[s_bkt + 1], s_roff[step + 1], 1);
        } else {
            s_span_lo = s_woff[step + 1];
            s_span_hi = s_woff[s_bkt + 1];
            apply_span(s_live_w, s_white, s_w_on, s_w_off, s_span_lo, s_span_hi, 0);
            apply_span(s_live_r, s_red, s_r_on, s_r_off, s_roff[step + 1], s_roff[s_bkt + 1], 0);
        }
        s_bkt = step;
    }
    if (step >= 0 && s_cap_n != 0 && !s_tip_on) {
        stamp_cap_at(tx, ty, fx, fy);
        s_tip_x = tx;
        s_tip_y = ty;
        s_tip_fx = fx;
        s_tip_fy = fy;
        s_tip_on = 1;
    }
    mark_sw(bkt0, w0, r0, tip0, x0, y0);
    apply_marks();
}

/* One round cap, built once from the cross-section. Only the forward half
   is stamped, ahead of the tube, so the moving end stays round. */
static unsigned fill_cap(uint8_t *dst, int red)
{
    unsigned n = 0;
    int y;
    int x;
    for (y = -CAP_R; y <= CAP_R; y++) {
        for (x = -CAP_R; x <= CAP_R; x++) {
            int d2 = x * x + y * y;
            int d = 0;
            unsigned a;
            unsigned r;
            unsigned g;
            unsigned b;
            while ((d + 1) * (d + 1) <= d2 && d < 47) {
                d++;
            }
            if (d >= 48) {
                continue;
            }
            if (red) {
                a = PROF_R[d][0];
                r = PROF_R[d][1];
                g = PROF_R[d][2];
                b = PROF_R[d][3];
            } else {
                a = PROF_W[d];
                r = 255;
                g = 255;
                b = 255;
            }
            if (a < 16u) {
                continue;
            }
            dst[0] = (uint8_t)x;
            dst[1] = (uint8_t)y;
            dst[2] = (uint8_t)a;
            dst[3] = (uint8_t)r;
            dst[4] = (uint8_t)g;
            dst[5] = (uint8_t)b;
            dst += 6;
            n++;
        }
    }
    return n;
}

static void build_caps(void)
{
    unsigned bytes = (unsigned)(CAP_R * 2 + 1) * (unsigned)(CAP_R * 2 + 1) * 6u;
    s_cap_w = malloc(bytes);
    s_cap_r = malloc(bytes);
    if (s_cap_w == 0 || s_cap_r == 0) {
        free(s_cap_w);
        free(s_cap_r);
        s_cap_w = 0;
        s_cap_r = 0;
        s_cap_n = 0;
        return;
    }
    s_cap_n = fill_cap(s_cap_w, 0);
    if (fill_cap(s_cap_r, 1) != s_cap_n) {
        s_cap_n = 0;
        return;
    }
    s_cap_save_w = calloc(s_cap_n, sizeof(uint32_t));
    s_cap_save_r = calloc(s_cap_n, sizeof(uint32_t));
    if (s_cap_save_w == 0 || s_cap_save_r == 0) {
        s_cap_n = 0;
        return;
    }
    bake_cap_buckets();
}

/* Final cap color at every 1° step. Runtime then stores those words
   instead of blending the under plate and the ticks again. */
static void bake_cap_buckets(void)
{
    unsigned total = 0;
    unsigned maxn = 0;
    unsigned n = 0;
    int b;
    if (s_under == 0 || s_over == 0 || s_cap_n == 0) {
        return;
    }
    for (b = 0; b < (int)BUCKETS; b++) {
        float end_tr = (float)b + 0.5f;
        float ang = (START_DEG - end_tr) * (3.14159265f / 180.f);
        float fx = sinf(ang);
        float fy = cosf(ang);
        unsigned c = 0;
        unsigned i;
        const uint8_t *w = s_cap_w;
        for (i = 0; i < s_cap_n; i++) {
            int dx = (int)(int8_t)w[0];
            int dy = (int)(int8_t)w[1];
            if ((float)dx * fx + (float)dy * fy > 0.f) {
                c++;
            }
            w += 6;
        }
        total += c;
        if (c > maxn) {
            maxn = c;
        }
    }
    if (total == 0 || total > 700000u) {
        return;
    }
    s_bx = psram((size_t)total * sizeof(uint16_t));
    s_by = psram((size_t)total * sizeof(uint16_t));
    s_bcw = psram((size_t)total * sizeof(uint32_t));
    s_bcr = psram((size_t)total * sizeof(uint32_t));
    s_bsave_w = calloc(maxn, sizeof(uint32_t));
    s_bsave_r = calloc(maxn, sizeof(uint32_t));
    if (s_bx == 0 || s_by == 0 || s_bcw == 0 || s_bcr == 0 || s_bsave_w == 0 || s_bsave_r == 0) {
        return;
    }
    for (b = 0; b < (int)BUCKETS; b++) {
        float end_tr = (float)b + 0.5f;
        float ang = (START_DEG - end_tr) * (3.14159265f / 180.f);
        float fx = sinf(ang);
        float fy = cosf(ang);
        int tx = (int)(360.f + 299.f * cosf(ang) + 0.5f);
        int ty = (int)(360.f - 299.f * sinf(ang) + 0.5f);
        unsigned i;
        const uint8_t *w = s_cap_w;
        const uint8_t *r = s_cap_r;
        s_boff[b] = n;
        for (i = 0; i < s_cap_n; i++) {
            int dx = (int)(int8_t)w[0];
            int dy = (int)(int8_t)w[1];
            int x = tx + dx;
            int y = ty + dy;
            if ((float)dx * fx + (float)dy * fy > 0.f && (unsigned)x < FACE_W && (unsigned)y < FACE_W) {
                size_t o;
                if (n >= total) {
                    return;
                }
                o = ((size_t)y * FACE_W + (size_t)x) * 4u;
                uint32_t cw = (uint32_t)w[5] | ((uint32_t)w[4] << 8) | ((uint32_t)w[3] << 16) | ((uint32_t)w[2] << 24);
                uint32_t cr = (uint32_t)r[5] | ((uint32_t)r[4] << 8) | ((uint32_t)r[3] << 16) | ((uint32_t)r[2] << 24);
                uint32_t top = px_bgra(s_over + o);
                uint32_t bg = px_bgra(s_under + o);
                s_bx[n] = (uint16_t)x;
                s_by[n] = (uint16_t)y;
                s_bcw[n] = over_bgra(over_bgra(bg, cw), top);
                s_bcr[n] = over_bgra(over_bgra(bg, cr), top);
                n++;
            }
            w += 6;
            r += 6;
        }
    }
    s_boff[BUCKETS] = n;
    s_cap_baked = 1;
    /* The per-degree tables replace the cap sprite. Free it before the
       digit sprite asks for internal RAM. */
    free(s_cap_w);
    free(s_cap_r);
    free(s_cap_save_w);
    free(s_cap_save_r);
    s_cap_w = 0;
    s_cap_r = 0;
    s_cap_save_w = 0;
    s_cap_save_r = 0;
    s_cap_n = 0;
}

static void blit_sprite(uint16_t *fb)
{
    int y;
    if (s_sprite == 0 || s_sp_w <= 0) {
        return;
    }
    for (y = 0; y < s_sp_h; y++) {
        int x;
        const uint8_t *row = s_sprite + (size_t)y * (size_t)s_sp_w * 4u;
        uint16_t *dst = fb + (size_t)(s_sp_y + y) * FACE_W + (size_t)s_sp_x;
        for (x = 0; x < s_sp_w; x++) {
            unsigned a = row[x * 4 + 3];
            if (a != 0u) {
                dst[x] = over565(dst[x], row[x * 4 + 2], row[x * 4 + 1], row[x * 4], a);
            }
        }
    }
}

static void paint_digits(uint16_t *fb, int kmh)
{
    uint32_t scratch_bytes;
    if (!s_digits_synced) {
        digits_sync(kmh);
    }
    if (s_sprite == 0 || s_dig_out == 0 || s_blend == 0) {
        blit_sprite(fb);
        place_glow(fb);
        return;
    }
    scratch_bytes = ((uint32_t)s_sp_w * (uint32_t)s_sp_h * 2u + 63u) & ~63u;
    if (!ppa_blend_rect(fb, FACE_W, FACE_W, (uint32_t)s_sp_x, (uint32_t)s_sp_y,
                        (uint32_t)s_sp_w, (uint32_t)s_sp_h,
                        s_sprite, (uint32_t)s_sp_w, (uint32_t)s_sp_h,
                        s_dig_out, (uint32_t)s_sp_w, (uint32_t)s_sp_h, scratch_bytes,
                        0, 0, 0)) {
        blit_sprite(fb);
        place_glow(fb);
        return;
    }
    {
        int y;
        for (y = 0; y < s_sp_h; y++) {
            memcpy(fb + ((size_t)s_sp_y + (size_t)y) * FACE_W + (size_t)s_sp_x,
                   s_dig_out + (size_t)y * (size_t)s_sp_w,
                   (size_t)s_sp_w * sizeof(uint16_t));
        }
    }
    place_glow(fb);
}

static int face_kmh(float spd_kmh)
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
    return kmh;
}

void face_set_catchup(int max_degrees)
{
    /* 0 is the live pad: a short time constant, not a one-degree walk. */
    if (max_degrees <= 0) {
        s_step_limit = 0;
        return;
    }
    if (max_degrees > 8) {
        max_degrees = 8;
    }
    s_step_limit = max_degrees;
}

int face_caught_up(void)
{
    return s_bkt == s_tgt;
}

void face_set_readout(int hundreds, int tens, int ones)
{
    if (hundreds == -2) {
        s_force_reels = 0;
        return;
    }
    s_force_reels = 1;
    s_fr[0] = hundreds;
    s_fr[1] = tens;
    s_fr[2] = ones;
}

void face_marks_begin(void)
{
    int m;
    memset(s_mark_a, 0, sizeof(s_mark_a));
    s_marks_on = 1;
    for (m = 0; m < 9; m++) {
        paint_mark(m, 0);
    }
}

void face_marks_end(void)
{
    int m;
    for (m = 0; m < 9; m++) {
        s_mark_a[m] = 255;
        paint_mark(m, 255);
    }
    s_marks_on = 0;
}

void face_mem(unsigned *baked_px, int *sprite_iram, int *row_runs)
{
    if (baked_px) {
        *baked_px = s_cap_baked ? s_boff[BUCKETS] : 0;
    }
    if (sprite_iram) {
        *sprite_iram = s_sprite_internal;
    }
    if (row_runs) {
        *row_runs = s_runs_ready;
    }
}

void face_split(int64_t *zoom, int64_t *sweep, int64_t *plate, int64_t *digits)
{
    if (zoom) {
        *zoom = s_us_zoom;
    }
    if (sweep) {
        *sweep = s_us_sweep;
    }
    if (plate) {
        *plate = s_us_plate;
    }
    if (digits) {
        *digits = s_us_digit;
    }
}

static void ppa_wait(void)
{
    if (!s_ppa_wait) {
        return;
    }
    if (s_ppa_sem) {
        xSemaphoreTake(s_ppa_sem, pdMS_TO_TICKS(200));
    }
    s_ppa_wait = 0;
}

void face_zoom(const uint8_t *play)
{
    int64_t t0;
    if (!s_ready || play == 0 || s_zoom[0] == 0) {
        return;
    }
    t0 = esp_timer_get_time();
    zoom_nearest(play, s_zoom[s_zoom_next]);
    s_zoom_show = s_zoom_next;
    s_zoom_next ^= 1;
    s_us_zoom = esp_timer_get_time() - t0 - s_zoom_pause;
}

int face_blend_begin(uint16_t *fb, int rpm, float spd_kmh)
{
    int64_t t0;
    uint8_t *live;
    if (!s_ready || fb == 0 || s_live_w == 0 || s_zoom[0] == 0) {
        return 0;
    }
    t0 = esp_timer_get_time();
    sync_live(rpm);
    s_us_sweep = esp_timer_get_time() - t0;
    s_out_fb = fb;
    s_out_kmh = face_kmh(spd_kmh);
    s_digits_synced = 0;
    s_digit_phase = 0;
    s_us_plate = 0;
    s_us_digit = 0;
    live = s_plate_red ? s_live_r : s_live_w;
    s_ppa_kick = esp_timer_get_time();
    if (!ppa_blend_rect(s_zoom[s_zoom_show], FACE_W, FACE_W, 0, 0, FACE_W, FACE_W,
                        live, FACE_W, FACE_W,
                        fb, FACE_W, FACE_W, (uint32_t)RGB_BYTES, 0, 0,
                        s_ppa_sem != 0)) {
        cpu_plate(s_zoom[s_zoom_show], live, fb);
        s_us_plate = esp_timer_get_time() - s_ppa_kick;
        s_digit_phase = 3;
        return 1;
    }
    s_digit_phase = 1;
    return 1;
}

static void copy_digits(uint16_t *fb)
{
    int y;
    if (s_dig_out == 0 || s_sp_h <= 0) {
        return;
    }
    for (y = 0; y < s_sp_h; y++) {
        memcpy(fb + ((size_t)s_sp_y + (size_t)y) * FACE_W + (size_t)s_sp_x,
               s_dig_out + (size_t)y * (size_t)s_sp_w,
               (size_t)s_sp_w * sizeof(uint16_t));
    }
}

static void start_digits(void)
{
    int64_t t0;
    uint32_t scratch_bytes;
    if (s_out_fb == 0 || s_digit_phase == 2) {
        return;
    }
    t0 = esp_timer_get_time();
    digits_sync(s_out_kmh);
    if (s_sprite == 0 || s_dig_out == 0 || s_blend == 0 || s_sp_w <= 0) {
        s_us_digit = esp_timer_get_time() - t0;
        s_digit_phase = 3;
        return;
    }
    scratch_bytes = ((uint32_t)s_sp_w * (uint32_t)s_sp_h * 2u + 63u) & ~63u;
    if (!ppa_blend_rect(s_out_fb, FACE_W, FACE_W, (uint32_t)s_sp_x, (uint32_t)s_sp_y,
                        (uint32_t)s_sp_w, (uint32_t)s_sp_h,
                        s_sprite, (uint32_t)s_sp_w, (uint32_t)s_sp_h,
                        s_dig_out, (uint32_t)s_sp_w, (uint32_t)s_sp_h, scratch_bytes,
                        0, 0, s_ppa_sem != 0)) {
        s_us_digit = esp_timer_get_time() - t0;
        s_digit_phase = 3;
        return;
    }
    s_us_digit = esp_timer_get_time() - t0;
    s_digit_phase = 2;
}

void face_blend_end(uint16_t *fb, float spd_kmh)
{
    int64_t t1;
    if (!s_ready || fb == 0) {
        return;
    }
    s_out_fb = fb;
    s_out_kmh = face_kmh(spd_kmh);
    if (s_digit_phase == 1) {
        t1 = esp_timer_get_time();
        ppa_wait();
        s_us_plate = esp_timer_get_time() - t1;
        s_digit_phase = 0;
        start_digits();
    }
    t1 = esp_timer_get_time();
    if (s_digit_phase == 2) {
        ppa_wait();
        copy_digits(fb);
        place_glow(fb);
    } else {
        paint_digits(fb, s_out_kmh);
    }
    s_us_digit += esp_timer_get_time() - t1;
    s_digit_phase = 0;
    s_last_us = s_us_sweep + s_us_zoom + s_us_plate + s_us_digit;
}

int face_arc_refresh(uint16_t *fb, int rpm, float spd_kmh)
{
    int shown;
    int ok;
    /* The zoom face_zoom will overwrite next is the scene already
       composited. Repaint that scene with a newer arc. Do not swap. */
    if (!s_ready || fb == 0 || s_step_limit > 0 || s_zoom[0] == 0 || s_zoom[1] == 0) {
        return 0;
    }
    if (s_zoom_show == s_zoom_next) {
        return 0;
    }
    shown = s_zoom_show;
    s_zoom_show = s_zoom_next;
    ok = face_blend_begin(fb, rpm, spd_kmh);
    if (ok) {
        face_blend_end(fb, spd_kmh);
    }
    s_zoom_show = shown;
    return ok;
}
