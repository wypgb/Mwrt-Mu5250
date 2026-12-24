/*
 * gfx.c - Pure Native 2D Anti-Aliased RGB565 Vector, Frosted-Glass & FreeType Engine (320x480)
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "gfx.h"
#include "ccc_cert_icon.h"
#include "devui_config.h"
#include "json.h"
#include "qrcodegen.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#define st_mtim st_mtimespec
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define BUILTIN_THEME_CNT  4
#define MAX_CUSTOM_THEMES  12
#define THEMES_DIR_PATH    "/data/openwrt-custom/state/themes"
#define THEMES_INDEX_PATH  "/data/openwrt-custom/state/themes/index.json"

typedef struct {
    char        id[32];
    char        name_buf[40];
    char        short_buf[20];
    int         wp_style;    /* 0=planet, 1=aurora, 2=mesh, 3=gradient, 4=image */
    gfx_col_t   wp_col1;
    gfx_col_t   wp_col2;
    int         star_pct;    /* 0..100 */
    int         wp_dim;      /* 0..75 */
    int         blur_radius; /* 0..18 */
    gfx_theme_t th;
} custom_theme_slot_t;

static custom_theme_slot_t g_custom_themes[MAX_CUSTOM_THEMES];
static int                 g_custom_theme_n = 0;

static const gfx_theme_t THEMES[] = {
    {   /* 0: 地球 · 深空 (Earth Horizon - Default Reference Look) */
        .bg_top = RGB(4, 6, 12), .bg_bot = RGB(5, 8, 15),
        .card_bg = RGB(13, 17, 26), .card_alpha = 184,
        .card_border = RGB(255, 255, 255), .border_alpha = 38,
        .txt_main = RGB(255, 255, 255), .txt_sub = RGB(210, 220, 236), .txt_muted = RGB(162, 176, 198),
        .accent = RGB(59, 130, 246), .accent2 = RGB(96, 165, 250),
        .ok = RGB(52, 211, 153), .warn = RGB(245, 184, 65), .bad = RGB(248, 113, 113),
        .is_light = 0, .name = "地球 · 深空", .short_name = "地球"
    },
    {   /* 1: 极光 · 星云 (Aurora Nebula) */
        .bg_top = RGB(8, 10, 24), .bg_bot = RGB(6, 10, 20),
        .card_bg = RGB(16, 20, 38), .card_alpha = 182,
        .card_border = RGB(200, 215, 255), .border_alpha = 38,
        .txt_main = RGB(255, 255, 255), .txt_sub = RGB(212, 222, 244), .txt_muted = RGB(164, 178, 208),
        .accent = RGB(99, 102, 241), .accent2 = RGB(45, 212, 191),
        .ok = RGB(52, 211, 153), .warn = RGB(251, 191, 36), .bad = RGB(248, 113, 113),
        .is_light = 0, .name = "极光 · 星云", .short_name = "极光"
    },
    {   /* 2: 曜石 · 纯黑 (OLED Pure Dark) */
        .bg_top = RGB(4, 5, 9), .bg_bot = RGB(3, 4, 7),
        .card_bg = RGB(18, 22, 31), .card_alpha = 208,
        .card_border = RGB(255, 255, 255), .border_alpha = 32,
        .txt_main = RGB(255, 255, 255), .txt_sub = RGB(206, 216, 232), .txt_muted = RGB(158, 172, 192),
        .accent = RGB(59, 130, 246), .accent2 = RGB(56, 189, 248),
        .ok = RGB(52, 211, 153), .warn = RGB(245, 184, 65), .bad = RGB(248, 113, 113),
        .is_light = 0, .name = "曜石 · 纯黑", .short_name = "曜石"
    },
    {   /* 3: 凝霜 · 浅色 (Daylight Frost) */
        .bg_top = RGB(226, 236, 250), .bg_bot = RGB(208, 224, 246),
        .card_bg = RGB(255, 255, 255), .card_alpha = 196,
        .card_border = RGB(255, 255, 255), .border_alpha = 165,
        .txt_main = RGB(15, 23, 42), .txt_sub = RGB(71, 85, 105), .txt_muted = RGB(108, 122, 144),
        .accent = RGB(37, 99, 235), .accent2 = RGB(14, 165, 233),
        .ok = RGB(16, 185, 129), .warn = RGB(217, 119, 6), .bad = RGB(220, 38, 38),
        .is_light = 1, .name = "凝霜 · 浅色", .short_name = "凝霜"
    }
};

const gfx_theme_t *gfx_get_theme(int idx)
{
    if (idx >= 0 && idx < BUILTIN_THEME_CNT)
        return &THEMES[idx];
    int ci = idx - BUILTIN_THEME_CNT;
    if (ci >= 0 && ci < g_custom_theme_n)
        return &g_custom_themes[ci].th;
    return &THEMES[0];
}

int gfx_theme_count(void)
{
    return BUILTIN_THEME_CNT + g_custom_theme_n;
}

/* ---- RGB565 Conversion with Ordered 2x2 Dither (Zero Gradient Banding) ---- */
static inline int clamp255(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static inline uint16_t col_to_565(gfx_col_t c)
{
    uint32_t r = ((c >> 16) & 0xff);
    uint32_t g = ((c >> 8) & 0xff);
    uint32_t b = (c & 0xff);
    uint32_t r5 = (r * 31u + 127u) / 255u;
    uint32_t g6 = (g * 63u + 127u) / 255u;
    uint32_t b5 = (b * 31u + 127u) / 255u;
    return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

static inline uint16_t rgb_dither_565(int r, int g, int b, int x, int y)
{
    static const int bayer2[4] = { 0, 2, 3, 1 };
    int d = bayer2[((y & 1) << 1) | (x & 1)];
    r = clamp255(r + d * 2 - 2);
    g = clamp255(g + d - 1);
    b = clamp255(b + d * 2 - 2);
    return col_to_565(RGB(r, g, b));
}

static uint8_t g_lin_sqrt[65536];
static int     g_lin_ready = 0;

static void init_linear_lut(void)
{
    if (g_lin_ready) return;
    for (int i = 0; i < 65536; i++) {
        int v = (int)(sqrtf((float)i) + 0.5f);
        g_lin_sqrt[i] = (uint8_t)(v > 255 ? 255 : v);
    }
    g_lin_ready = 1;
}

static inline void blend_px(gfx_ctx_t *g, int x, int y, gfx_col_t col, int a)
{
    if (a <= 0) return;
    if (x < g->clip_x0 || x >= g->clip_x1 || y < g->clip_y0 || y >= g->clip_y1) return;
    uint16_t *dst = &g->buf[y * GFX_W + x];
    if (a >= 254) {
        *dst = col_to_565(col);
        return;
    }
    uint16_t bg = *dst;
    int br = ((bg >> 11) & 0x1f) * 255 / 31;
    int bgc = ((bg >> 5) & 0x3f) * 255 / 63;
    int bb = (bg & 0x1f) * 255 / 31;

    int sr = (col >> 16) & 0xff;
    int sg = (col >> 8) & 0xff;
    int sb = col & 0xff;

    int inv = 255 - a;
    int r  = (sr * a + br * inv + 127) / 255;
    int gc = (sg * a + bgc * inv + 127) / 255;
    int b  = (sb * a + bb * inv + 127) / 255;
    *dst = col_to_565(RGB(r, gc, b));
}

/* True Gamma-2.0 linear-light glyph pixel blender tuned for Sitronix ST77926 RGB565 */
static inline void blend_glyph_px(gfx_ctx_t *g, int x, int y, gfx_col_t col, int a)
{
    if (a <= 0) return;
    if (x < g->clip_x0 || x >= g->clip_x1 || y < g->clip_y0 || y >= g->clip_y1) return;
    uint16_t *dst = &g->buf[y * GFX_W + x];
    if (a >= 252) {
        *dst = col_to_565(col);
        return;
    }
    uint16_t bg = *dst;
    int br  = ((bg >> 11) & 0x1f) * 255 / 31;
    int bgc = ((bg >> 5) & 0x3f) * 255 / 63;
    int bb  = (bg & 0x1f) * 255 / 31;

    int sr = (col >> 16) & 0xff;
    int sg = (col >> 8) & 0xff;
    int sb = col & 0xff;

    int inv = 255 - a;
    int lr = (sr * sr * a + br * br * inv + 127) / 255;
    int lg = (sg * sg * a + bgc * bgc * inv + 127) / 255;
    int lb = (sb * sb * a + bb * bb * inv + 127) / 255;
    if (lr > 65535) lr = 65535;
    if (lg > 65535) lg = 65535;
    if (lb > 65535) lb = 65535;

    *dst = col_to_565(RGB(g_lin_sqrt[lr], g_lin_sqrt[lg], g_lin_sqrt[lb]));
}

/* ---- Pre-rendered Procedural Wallpaper & Frosted Blur Cache ---- */
static uint32_t g_wp_sharp[GFX_W * GFX_H];
static uint32_t g_wp_blur[GFX_W * GFX_H];
static int      g_wp_built_theme = -1;

static uint32_t hash_u32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static void add_star(uint32_t *buf, float sx, float sy, float rad, int sr, int sg, int sb, int alpha)
{
    int x0 = (int)floorf(sx - rad - 1.0f), x1 = (int)ceilf(sx + rad + 1.0f);
    int y0 = (int)floorf(sy - rad - 1.0f), y1 = (int)ceilf(sy + rad + 1.0f);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > GFX_W) x1 = GFX_W;
    if (y1 > GFX_H) y1 = GFX_H;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float d = hypotf((float)x - sx, (float)y - sy);
            if (d > rad + 0.8f) continue;
            float fall = expf(-(d * d) / (rad * rad * 0.65f + 0.12f));
            int a = (int)((float)alpha * fall);
            if (a <= 1) continue;
            uint32_t c = buf[y * GFX_W + x];
            int r = clamp255(((c >> 16) & 0xff) + (sr * a) / 255);
            int g = clamp255(((c >> 8) & 0xff) + (sg * a) / 255);
            int b = clamp255((c & 0xff) + (sb * a) / 255);
            buf[y * GFX_W + x] = RGB(r, g, b);
        }
    }
}

static void box_blur_pass(const uint32_t *src, uint32_t *tmp, uint32_t *dst, int rad)
{
    int div = 2 * rad + 1;
    /* Horizontal */
    for (int y = 0; y < GFX_H; y++) {
        int sr = 0, sg = 0, sb = 0;
        const uint32_t *row = &src[y * GFX_W];
        for (int i = -rad; i <= rad; i++) {
            int ix = i < 0 ? 0 : (i >= GFX_W ? GFX_W - 1 : i);
            uint32_t c = row[ix];
            sr += (c >> 16) & 0xff; sg += (c >> 8) & 0xff; sb += c & 0xff;
        }
        for (int x = 0; x < GFX_W; x++) {
            tmp[y * GFX_W + x] = RGB(sr / div, sg / div, sb / div);
            int i_out = x - rad; if (i_out < 0) i_out = 0;
            int i_in  = x + rad + 1; if (i_in >= GFX_W) i_in = GFX_W - 1;
            uint32_t co = row[i_out], ci = row[i_in];
            sr += (int)((ci >> 16) & 0xff) - (int)((co >> 16) & 0xff);
            sg += (int)((ci >> 8) & 0xff)  - (int)((co >> 8) & 0xff);
            sb += (int)(ci & 0xff)         - (int)(co & 0xff);
        }
    }
    /* Vertical */
    for (int x = 0; x < GFX_W; x++) {
        int sr = 0, sg = 0, sb = 0;
        for (int i = -rad; i <= rad; i++) {
            int iy = i < 0 ? 0 : (i >= GFX_H ? GFX_H - 1 : i);
            uint32_t c = tmp[iy * GFX_W + x];
            sr += (c >> 16) & 0xff; sg += (c >> 8) & 0xff; sb += c & 0xff;
        }
        for (int y = 0; y < GFX_H; y++) {
            dst[y * GFX_W + x] = RGB(sr / div, sg / div, sb / div);
            int i_out = y - rad; if (i_out < 0) i_out = 0;
            int i_in  = y + rad + 1; if (i_in >= GFX_H) i_in = GFX_H - 1;
            uint32_t co = tmp[i_out * GFX_W + x], ci = tmp[i_in * GFX_W + x];
            sr += (int)((ci >> 16) & 0xff) - (int)((co >> 16) & 0xff);
            sg += (int)((ci >> 8) & 0xff)  - (int)((co >> 8) & 0xff);
            sb += (int)(ci & 0xff)         - (int)(co & 0xff);
        }
    }
}

static gfx_col_t parse_hex_col(const char *s, gfx_col_t def)
{
    if (!s || !*s) return def;
    if (*s == '#') s++;
    if (strlen(s) < 6) return def;
    char hex[7];
    for (int i = 0; i < 6; i++) {
        if (!isxdigit((unsigned char)s[i])) return def;
        hex[i] = s[i];
    }
    hex[6] = '\0';
    unsigned long v = strtoul(hex, NULL, 16);
    return (gfx_col_t)(v & 0xFFFFFFu);
}

static const char *ct_find_obj_end(const char *p)
{
    int depth = 0, in_str = 0;
    for (; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = 0;
        } else {
            if (*p == '"') in_str = 1;
            else if (*p == '{') depth++;
            else if (*p == '}') {
                if (--depth == 0) return p;
            }
        }
    }
    return NULL;
}

static const char *ct_next_obj(const char *p, const char *limit)
{
    int in_str = 0;
    for (; *p && (!limit || p < limit); p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = 0;
        } else {
            if (*p == '"') in_str = 1;
            else if (*p == '{') return p;
        }
    }
    return NULL;
}

static void copy_short_prefix(char *dst, size_t cap, const char *src, int max_chars)
{
    if (!cap) return;
    dst[0] = '\0';
    if (!src || !*src) return;
    size_t i = 0;
    int chars = 0;
    while (src[i] && chars < max_chars) {
        unsigned char c = (unsigned char)src[i];
        size_t cl = (c < 0x80) ? 1 : (((c & 0xE0) == 0xC0) ? 2 : (((c & 0xF0) == 0xE0) ? 3 : 4));
        if (i + cl >= cap) break;
        for (size_t k = 0; k < cl; k++) {
            if (!src[i + k]) { cl = k; break; }
        }
        if (cl == 0) break;
        memcpy(dst + i, src + i, cl);
        i += cl;
        chars++;
    }
    dst[i] = '\0';
}

int gfx_sync_custom_themes(void)
{
    static time_t g_ct_sec = 0;
    static long   g_ct_nsec = -1;
    static off_t  g_ct_size = -1;

    struct stat st;
    if (stat(THEMES_INDEX_PATH, &st) != 0) {
        if (g_ct_nsec != -2) {
            g_ct_sec = 0;
            g_ct_nsec = -2;
            g_ct_size = -2;
            if (g_custom_theme_n > 0) {
                g_custom_theme_n = 0;
                g_wp_built_theme = -1;
                return 1;
            }
        }
        return 0;
    }

    if (st.st_mtim.tv_sec == g_ct_sec && st.st_mtim.tv_nsec == g_ct_nsec && st.st_size == g_ct_size)
        return 0;

    g_ct_sec  = st.st_mtim.tv_sec;
    g_ct_nsec = st.st_mtim.tv_nsec;
    g_ct_size = st.st_size;

    size_t cap = (st.st_size > 0 && st.st_size < 524288) ? ((size_t)st.st_size + 16) : 524288;
    char *buf = (char *)calloc(1, cap);
    if (!buf) return 0;

    FILE *fp = fopen(THEMES_INDEX_PATH, "r");
    if (!fp) { free(buf); return 0; }
    size_t nr = fread(buf, 1, cap - 1, fp);
    fclose(fp);
    buf[nr] = '\0';

    char *arr = (char *)calloc(1, cap);
    if (!arr) { free(buf); return 0; }

    const char *scan_base = buf;
    const char *scan_lim  = buf + nr;
    if (json_get(buf, "themes", arr, cap)) {
        scan_base = arr;
        scan_lim  = arr + strlen(arr);
    }

    int count = 0;
    const char *p = scan_base;
    while (count < MAX_CUSTOM_THEMES && (p = ct_next_obj(p, scan_lim)) != NULL) {
        const char *e = ct_find_obj_end(p);
        if (!e) break;
        size_t ilen = (size_t)(e - p + 1);
        char *item = (char *)malloc(ilen + 1);
        if (!item) break;
        memcpy(item, p, ilen);
        item[ilen] = '\0';

        custom_theme_slot_t *slot = &g_custom_themes[count];
        memset(slot, 0, sizeof(*slot));

        char v[48];
        json_get(item, "id", slot->id, sizeof(slot->id));
        json_get(item, "name", slot->name_buf, sizeof(slot->name_buf));
        json_get(item, "short_name", slot->short_buf, sizeof(slot->short_buf));

        int is_light = 0;
        if (json_get(item, "is_light", v, sizeof(v)))
            is_light = (!strcmp(v, "true") || !strcmp(v, "1"));

        const gfx_theme_t *base = is_light ? &THEMES[3] : &THEMES[0];
        slot->th = *base;
        slot->th.is_light = is_light;

        if (!slot->name_buf[0])
            snprintf(slot->name_buf, sizeof(slot->name_buf), "自定义 %d", count + 1);
        if (!slot->short_buf[0])
            copy_short_prefix(slot->short_buf, sizeof(slot->short_buf), slot->name_buf, 3);
        slot->th.name = slot->name_buf;
        slot->th.short_name = slot->short_buf;

        slot->wp_style = 0;
        if (json_get(item, "wp_style", v, sizeof(v))) {
            if (!strcmp(v, "aurora") || !strcmp(v, "1")) slot->wp_style = 1;
            else if (!strcmp(v, "mesh") || !strcmp(v, "2")) slot->wp_style = 2;
            else if (!strcmp(v, "gradient") || !strcmp(v, "3")) slot->wp_style = 3;
            else if (!strcmp(v, "image") || !strcmp(v, "4")) slot->wp_style = 4;
            else slot->wp_style = 0;
        }

        if (json_get(item, "bg_top", v, sizeof(v)))      slot->th.bg_top      = parse_hex_col(v, base->bg_top);
        if (json_get(item, "bg_bot", v, sizeof(v)))      slot->th.bg_bot      = parse_hex_col(v, base->bg_bot);
        if (json_get(item, "card_bg", v, sizeof(v)))     slot->th.card_bg     = parse_hex_col(v, base->card_bg);
        if (json_get(item, "card_border", v, sizeof(v))) slot->th.card_border = parse_hex_col(v, base->card_border);
        if (json_get(item, "txt_main", v, sizeof(v)))    slot->th.txt_main    = parse_hex_col(v, base->txt_main);
        if (json_get(item, "txt_sub", v, sizeof(v)))     slot->th.txt_sub     = parse_hex_col(v, base->txt_sub);
        if (json_get(item, "txt_muted", v, sizeof(v)))   slot->th.txt_muted   = parse_hex_col(v, base->txt_muted);
        if (json_get(item, "accent", v, sizeof(v)))      slot->th.accent      = parse_hex_col(v, base->accent);
        if (json_get(item, "accent2", v, sizeof(v)))     slot->th.accent2     = parse_hex_col(v, base->accent2);
        if (json_get(item, "ok", v, sizeof(v)))          slot->th.ok          = parse_hex_col(v, base->ok);
        if (json_get(item, "warn", v, sizeof(v)))        slot->th.warn        = parse_hex_col(v, base->warn);
        if (json_get(item, "bad", v, sizeof(v)))         slot->th.bad         = parse_hex_col(v, base->bad);

        slot->wp_col1 = slot->th.accent;
        slot->wp_col2 = slot->th.accent2;
        if (json_get(item, "wp_col1", v, sizeof(v))) slot->wp_col1 = parse_hex_col(v, slot->th.accent);
        if (json_get(item, "wp_col2", v, sizeof(v))) slot->wp_col2 = parse_hex_col(v, slot->th.accent2);

        int ca = (int)json_get_int(item, "card_alpha", base->card_alpha);
        if (ca < 40) ca = 40;
        if (ca > 245) ca = 245;
        slot->th.card_alpha = (uint8_t)ca;

        int ba = (int)json_get_int(item, "border_alpha", base->border_alpha);
        if (ba < 0) ba = 0;
        if (ba > 240) ba = 240;
        slot->th.border_alpha = (uint8_t)ba;

        int br = (int)json_get_int(item, "blur_radius", 10);
        if (br < 0) br = 0;
        if (br > 18) br = 18;
        slot->blur_radius = br;

        int sp = (int)json_get_int(item, "star_pct", is_light ? 0 : 75);
        if (sp < 0) sp = 0;
        if (sp > 100) sp = 100;
        slot->star_pct = sp;

        int wd = (int)json_get_int(item, "wp_dim", 0);
        if (wd < 0) wd = 0;
        if (wd > 75) wd = 75;
        slot->wp_dim = wd;

        free(item);
        if (slot->id[0] || slot->name_buf[0])
            count++;
        p = e + 1;
    }

    free(arr);
    free(buf);
    g_custom_theme_n = count;
    g_wp_built_theme = -1; /* Force wallpaper & frosted-glass blur rebuild */
    return 1;
}

static int load_ppm_wallpaper(const char *id, uint32_t *dst_sharp)
{
    if (!id || !*id) return 0;
    for (const char *p = id; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-')
            return 0;
    }
    char path[160];
    snprintf(path, sizeof(path), "%s/%s.ppm", THEMES_DIR_PATH, id);
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;

    char magic[4] = {0};
    if (fscanf(fp, "%2s", magic) != 1 || strcmp(magic, "P6") != 0) {
        fclose(fp);
        return 0;
    }
    int tok_vals[3] = {0, 0, 0};
    int ti = 0;
    while (ti < 3) {
        int ch = fgetc(fp);
        if (ch == EOF) break;
        if (isspace(ch)) continue;
        if (ch == '#') {
            while ((ch = fgetc(fp)) != EOF && ch != '\n') {}
            continue;
        }
        ungetc(ch, fp);
        if (fscanf(fp, "%d", &tok_vals[ti]) != 1) break;
        ti++;
    }
    int ws = fgetc(fp); /* single whitespace byte after maxval */
    if (ti != 3 || ws == EOF || tok_vals[0] != GFX_W || tok_vals[1] != GFX_H || tok_vals[2] != 255) {
        fclose(fp);
        return 0;
    }

    size_t raw_sz = (size_t)(GFX_W * GFX_H * 3);
    uint8_t *raw = (uint8_t *)malloc(raw_sz);
    if (!raw) { fclose(fp); return 0; }
    size_t nr = fread(raw, 1, raw_sz, fp);
    fclose(fp);
    if (nr != raw_sz) { free(raw); return 0; }

    for (int i = 0; i < GFX_W * GFX_H; i++) {
        dst_sharp[i] = RGB(raw[i * 3], raw[i * 3 + 1], raw[i * 3 + 2]);
    }
    free(raw);
    return 1;
}

static void render_custom_wallpaper(const custom_theme_slot_t *ct)
{
    int style = ct->wp_style;
    if (style == 4) {
        if (!load_ppm_wallpaper(ct->id, g_wp_sharp))
            style = 2; /* Fallback to fluid mesh if .ppm is missing */
    }

    float tr = (float)((ct->th.bg_top >> 16) & 0xff);
    float tg = (float)((ct->th.bg_top >> 8) & 0xff);
    float tb = (float)(ct->th.bg_top & 0xff);

    float br = (float)((ct->th.bg_bot >> 16) & 0xff);
    float bg = (float)((ct->th.bg_bot >> 8) & 0xff);
    float bb = (float)(ct->th.bg_bot & 0xff);

    float c1r = (float)((ct->wp_col1 >> 16) & 0xff);
    float c1g = (float)((ct->wp_col1 >> 8) & 0xff);
    float c1b = (float)(ct->wp_col1 & 0xff);

    float c2r = (float)((ct->wp_col2 >> 16) & 0xff);
    float c2g = (float)((ct->wp_col2 >> 8) & 0xff);
    float c2b = (float)(ct->wp_col2 & 0xff);

    float ar = (float)((ct->th.accent >> 16) & 0xff);
    float ag = (float)((ct->th.accent >> 8) & 0xff);
    float ab = (float)(ct->th.accent & 0xff);

    if (style == 0) {
        /* Custom Planet Horizon */
        const float cx = 266.0f, cy = 886.0f, R = 600.0f;
        for (int y = 0; y < GFX_H; y++) {
            for (int x = 0; x < GFX_W; x++) {
                float d = hypotf((float)x - cx, (float)y - cy) - R;
                float u = ((float)x - 188.0f) / 124.0f;
                if (u < 0.0f) u = 0.0f;
                if (u > 1.0f) u = 1.0f;
                u = u * u * (3.0f - 2.0f * u);

                float r = (d < 0.0f) ? br : tr;
                float g = (d < 0.0f) ? bg : tg;
                float b = (d < 0.0f) ? bb : tb;
                float ad = fabsf(d);
                float haze = expf(-ad / (d < 0.0f ? 34.0f : 26.0f));
                float mid  = expf(-ad / (d < 0.0f ? 11.0f : 8.5f));
                float rim  = expf(-ad / 2.5f);

                float gr = (1.0f - u) * c1r + u * c2r;
                float gg = (1.0f - u) * c1g + u * c2g;
                float gb = (1.0f - u) * c1b + u * c2b;

                float rr = gr * 0.45f + (ct->th.is_light ? 255.0f : 240.0f) * 0.55f;
                float rg = gg * 0.45f + (ct->th.is_light ? 255.0f : 244.0f) * 0.55f;
                float rb = gb * 0.45f + 255.0f * 0.55f;

                r += gr * haze * 0.68f + gr * mid * 0.42f + rr * rim * 0.78f;
                g += gg * haze * 0.68f + gg * mid * 0.42f + rg * rim * 0.78f;
                b += gb * haze * 0.68f + gb * mid * 0.42f + rb * rim * 0.78f;
                g_wp_sharp[y * GFX_W + x] = RGB(clamp255((int)r), clamp255((int)g), clamp255((int)b));
            }
        }
    } else if (style == 1) {
        /* Custom Dual-Ribbon Aurora */
        for (int y = 0; y < GFX_H; y++) {
            float fy = (float)y / (float)(GFX_H - 1);
            float base_r = tr * (1.0f - fy) + br * fy;
            float base_g = tg * (1.0f - fy) + bg * fy;
            float base_b = tb * (1.0f - fy) + bb * fy;
            for (int x = 0; x < GFX_W; x++) {
                float wave = 268.0f + 38.0f * sinf((float)x * 0.017f) - (float)x * 0.11f;
                float g1 = expf(-fabsf((float)y - wave) / 44.0f);
                float g2 = expf(-fabsf((float)y - (wave + 52.0f)) / 58.0f);
                float r = base_r + c1r * g1 * 0.68f + c2r * g2 * 0.52f;
                float g = base_g + c1g * g1 * 0.68f + c2g * g2 * 0.52f;
                float b = base_b + c1b * g1 * 0.68f + c2b * g2 * 0.52f;
                g_wp_sharp[y * GFX_W + x] = RGB(clamp255((int)r), clamp255((int)g), clamp255((int)b));
            }
        }
    } else if (style == 2) {
        /* Custom Fluid Mesh Gradient */
        for (int y = 0; y < GFX_H; y++) {
            float fy = (float)y / (float)(GFX_H - 1);
            for (int x = 0; x < GFX_W; x++) {
                float fx = (float)x / (float)(GFX_W - 1);
                float tmix = 0.6f * fy + 0.4f * fx;
                float r = tr * (1.0f - tmix) + br * tmix;
                float g = tg * (1.0f - tmix) + bg * tmix;
                float b = tb * (1.0f - tmix) + bb * tmix;

                float d1 = ((float)x - 68.0f) * ((float)x - 68.0f) + ((float)y - 132.0f) * ((float)y - 132.0f);
                float d2 = ((float)x - 254.0f) * ((float)x - 254.0f) + ((float)y - 344.0f) * ((float)y - 344.0f);
                float d3 = ((float)x - 228.0f) * ((float)x - 228.0f) + ((float)y - 88.0f) * ((float)y - 88.0f);
                float w1 = expf(-d1 / 24000.0f) * 0.62f;
                float w2 = expf(-d2 / 28000.0f) * 0.58f;
                float w3 = expf(-d3 / 19000.0f) * 0.36f;

                r = r * (1.0f - w1 * 0.55f) + c1r * w1;
                g = g * (1.0f - w1 * 0.55f) + c1g * w1;
                b = b * (1.0f - w1 * 0.55f) + c1b * w1;

                r = r * (1.0f - w2 * 0.55f) + c2r * w2;
                g = g * (1.0f - w2 * 0.55f) + c2g * w2;
                b = b * (1.0f - w2 * 0.55f) + c2b * w2;

                r += ar * w3 * 0.45f;
                g += ag * w3 * 0.45f;
                b += ab * w3 * 0.45f;
                g_wp_sharp[y * GFX_W + x] = RGB(clamp255((int)r), clamp255((int)g), clamp255((int)b));
            }
        }
    } else if (style == 3) {
        /* Custom Smooth Diagonal 3-Stop Gradient */
        for (int y = 0; y < GFX_H; y++) {
            float fy = (float)y / (float)(GFX_H - 1);
            for (int x = 0; x < GFX_W; x++) {
                float fx = (float)x / (float)(GFX_W - 1);
                float t = 0.72f * fy + 0.28f * fx;
                float r, g, b;
                if (t < 0.5f) {
                    float u = t * 2.0f;
                    r = tr * (1.0f - u) + c1r * u;
                    g = tg * (1.0f - u) + c1g * u;
                    b = tb * (1.0f - u) + c1b * u;
                } else {
                    float u = (t - 0.5f) * 2.0f;
                    r = c1r * (1.0f - u) + br * u;
                    g = c1g * (1.0f - u) + bg * u;
                    b = c1b * (1.0f - u) + bb * u;
                }
                g_wp_sharp[y * GFX_W + x] = RGB(clamp255((int)r), clamp255((int)g), clamp255((int)b));
            }
        }
    }

    /* Optional Starfield for procedural styles */
    if (style != 4 && ct->star_pct > 0) {
        uint32_t scnt = (uint32_t)((220 * ct->star_pct) / 100);
        for (uint32_t i = 0; i < scnt; i++) {
            uint32_t h1 = hash_u32(i * 23u + 11u);
            uint32_t h2 = hash_u32(i * 43u + 97u);
            float sx = (float)(h1 % 3180) * 0.1f + 1.0f;
            float sy = (float)(h2 % 4740) * 0.1f + 2.0f;
            int al = 48 + (int)((h2 >> 16) % 128);
            float rad = ((h1 >> 24) % 10 == 0) ? 1.12f : 0.65f;
            add_star(g_wp_sharp, sx, sy, rad, 240, 246, 255, al);
        }
    }

    /* Optional contrast dim/veil overlay (darkens for dark themes, softens toward white for light themes) */
    if (ct->wp_dim > 0) {
        int target = ct->th.is_light ? 250 : 4;
        int keep = 100 - ct->wp_dim;
        int dim  = ct->wp_dim;
        for (int i = 0; i < GFX_W * GFX_H; i++) {
            uint32_t c = g_wp_sharp[i];
            int r = (((c >> 16) & 0xff) * keep + target * dim) / 100;
            int g = (((c >> 8) & 0xff)  * keep + target * dim) / 100;
            int b = ((c & 0xff)         * keep + target * dim) / 100;
            g_wp_sharp[i] = RGB(clamp255(r), clamp255(g), clamp255(b));
        }
    }
}

static void ensure_wallpaper(int theme_idx)
{
    int n = gfx_theme_count();
    if (theme_idx < 0 || theme_idx >= n) theme_idx = 0;
    if (g_wp_built_theme == theme_idx) return;
    g_wp_built_theme = theme_idx;

    int blur_r = 10;
    if (theme_idx >= BUILTIN_THEME_CNT) {
        const custom_theme_slot_t *ct = &g_custom_themes[theme_idx - BUILTIN_THEME_CNT];
        render_custom_wallpaper(ct);
        blur_r = ct->blur_radius;
    } else if (theme_idx == 0) {
        /* Exact Starry Cosmos + Curved Sapphire/Sunrise Earth Horizon */
        const float cx = 266.0f, cy = 886.0f, R = 600.0f;
        for (int y = 0; y < GFX_H; y++) {
            for (int x = 0; x < GFX_W; x++) {
                float d = hypotf((float)x - cx, (float)y - cy) - R;
                /* Smooth longitudinal transition: blue atmosphere left/center -> warm sunrise right */
                float u = ((float)x - 196.0f) / 118.0f;
                if (u < 0.0f) u = 0.0f;
                if (u > 1.0f) u = 1.0f;
                u = u * u * (3.0f - 2.0f * u);

                float r = 4.0f, g = 6.0f, b = 12.0f;
                if (d < 0.0f) {
                    /* Planet night surface + inner atmospheric scatter */
                    r = 5.0f; g = 8.0f; b = 15.0f;
                    float id = -d;
                    float haze = expf(-id / 34.0f);
                    float mid  = expf(-id / 11.0f);
                    float rim  = expf(-id / 2.6f);

                    float hr = (1.0f - u) * 20.0f  + u * 165.0f;
                    float hg = (1.0f - u) * 92.0f  + u * 108.0f;
                    float hb = (1.0f - u) * 228.0f + u * 78.0f;

                    float mr = (1.0f - u) * 58.0f  + u * 225.0f;
                    float mg = (1.0f - u) * 148.0f + u * 168.0f;
                    float mb = (1.0f - u) * 255.0f + u * 128.0f;

                    float rr = (1.0f - u) * 185.0f + u * 255.0f;
                    float rg = (1.0f - u) * 232.0f + u * 228.0f;
                    float rb = (1.0f - u) * 255.0f + u * 195.0f;

                    r += hr * haze * 0.72f + mr * mid * 0.45f + rr * rim * 0.82f;
                    g += hg * haze * 0.72f + mg * mid * 0.45f + rg * rim * 0.82f;
                    b += hb * haze * 0.72f + mb * mid * 0.45f + rb * rim * 0.82f;
                } else {
                    /* Outer space + Rayleigh atmospheric glow */
                    float halo = expf(-d / 25.0f);
                    float mid  = expf(-d / 8.5f);
                    float rim  = expf(-d / 2.4f);

                    float hr = (1.0f - u) * 18.0f  + u * 175.0f;
                    float hg = (1.0f - u) * 86.0f  + u * 112.0f;
                    float hb = (1.0f - u) * 225.0f + u * 82.0f;

                    float mr = (1.0f - u) * 62.0f  + u * 235.0f;
                    float mg = (1.0f - u) * 154.0f + u * 176.0f;
                    float mb = (1.0f - u) * 255.0f + u * 136.0f;

                    float rr = (1.0f - u) * 190.0f + u * 255.0f;
                    float rg = (1.0f - u) * 235.0f + u * 230.0f;
                    float rb = (1.0f - u) * 255.0f + u * 198.0f;

                    r += hr * halo * 0.65f + mr * mid * 0.42f + rr * rim * 0.82f;
                    g += hg * halo * 0.65f + mg * mid * 0.42f + rg * rim * 0.82f;
                    b += hb * halo * 0.65f + mb * mid * 0.42f + rb * rim * 0.82f;
                }
                g_wp_sharp[y * GFX_W + x] = RGB(clamp255((int)r), clamp255((int)g), clamp255((int)b));
            }
        }
        /* Crisp cosmos stars */
        for (uint32_t i = 0; i < 210; i++) {
            uint32_t h1 = hash_u32(i * 19u + 7u);
            uint32_t h2 = hash_u32(i * 37u + 101u);
            float sx = (float)(h1 % 3180) * 0.1f + 1.0f;
            float sy = (float)(h2 % 2900) * 0.1f + 2.0f;
            int warm = (h1 >> 20) & 3;
            int sr = warm == 0 ? 255 : (warm == 1 ? 215 : 242);
            int sg = warm == 0 ? 226 : (warm == 1 ? 232 : 244);
            int sb = warm == 0 ? 185 : 255;
            int al = 55 + (int)((h2 >> 16) % 135);
            float rad = ((h1 >> 24) % 9 == 0) ? 1.15f : 0.65f;
            add_star(g_wp_sharp, sx, sy, rad, sr, sg, sb, al);
        }
        /* Warm golden city-lights / star-dust cluster on lower-right night Earth */
        for (uint32_t i = 0; i < 135; i++) {
            uint32_t h1 = hash_u32(i * 53u + 9001u);
            uint32_t h2 = hash_u32(i * 71u + 4211u);
            float sx = 155.0f + (float)(h1 % 1620) * 0.1f;
            float sy = 375.0f + (float)(h2 % 1020) * 0.1f;
            int al = 45 + (int)((h1 >> 16) % 125);
            add_star(g_wp_sharp, sx, sy, 0.72f, 255, 212, 148, al);
        }
    } else if (theme_idx == 1) {
        /* Aurora Nebula */
        for (int y = 0; y < GFX_H; y++) {
            for (int x = 0; x < GFX_W; x++) {
                float wave = 275.0f + 38.0f * sinf((float)x * 0.016f) - (float)x * 0.12f;
                float d = fabsf((float)y - wave);
                float g1 = expf(-d / 42.0f);
                float g2 = expf(-fabsf((float)y - (wave + 48.0f)) / 55.0f);
                int r = clamp255((int)(7.0f + 78.0f * g2 + 24.0f * g1));
                int g = clamp255((int)(10.0f + 165.0f * g1 + 42.0f * g2));
                int b = clamp255((int)(22.0f + 178.0f * g1 + 145.0f * g2));
                g_wp_sharp[y * GFX_W + x] = RGB(r, g, b);
            }
        }
        for (uint32_t i = 0; i < 160; i++) {
            uint32_t h1 = hash_u32(i * 29u + 3u);
            add_star(g_wp_sharp, (float)(h1 % 318), (float)((h1 >> 10) % 476), 0.7f, 235, 245, 255, 95);
        }
    } else if (theme_idx == 2) {
        /* Pure Obsidian Dark */
        for (int y = 0; y < GFX_H; y++) {
            int v = 4 + (y * 5) / GFX_H;
            for (int x = 0; x < GFX_W; x++) g_wp_sharp[y * GFX_W + x] = RGB(v, v + 1, v + 5);
        }
        for (uint32_t i = 0; i < 90; i++) {
            uint32_t h1 = hash_u32(i * 41u + 17u);
            add_star(g_wp_sharp, (float)(h1 % 318), (float)((h1 >> 10) % 476), 0.65f, 210, 225, 255, 65);
        }
    } else {
        /* Daylight Frost Light */
        const float cx = 250.0f, cy = 875.0f, R = 600.0f;
        for (int y = 0; y < GFX_H; y++) {
            for (int x = 0; x < GFX_W; x++) {
                float d = hypotf((float)x - cx, (float)y - cy) - R;
                float glow = expf(-fabsf(d) / 36.0f);
                int r = clamp255((int)(222.0f - (float)y * 0.04f + 32.0f * glow));
                int g = clamp255((int)(234.0f - (float)y * 0.03f + 20.0f * glow));
                int b = clamp255((int)(250.0f - (float)y * 0.01f + 5.0f * glow));
                g_wp_sharp[y * GFX_W + x] = RGB(r, g, b);
            }
        }
    }

    /* 3-pass separable box blur (equivalent to smooth Gaussian blur) */
    if (blur_r <= 0) {
        memcpy(g_wp_blur, g_wp_sharp, sizeof(g_wp_blur));
    } else {
        uint32_t *wp_tmp = (uint32_t *)malloc((size_t)(GFX_W * GFX_H) * sizeof(uint32_t));
        if (wp_tmp) {
            int r1 = (blur_r >= 2) ? (blur_r - 1) : 1;
            int r2 = (blur_r >= 4) ? (blur_r - 3) : 1;
            box_blur_pass(g_wp_sharp, wp_tmp, g_wp_blur, r1);
            box_blur_pass(g_wp_blur,  wp_tmp, g_wp_blur, r1);
            box_blur_pass(g_wp_blur,  wp_tmp, g_wp_blur, r2);
            free(wp_tmp);
        } else {
            memcpy(g_wp_blur, g_wp_sharp, sizeof(g_wp_blur));
        }
    }
}

void gfx_draw_wallpaper(gfx_ctx_t *g, int theme_idx)
{
    ensure_wallpaper(theme_idx);
    g->active_theme = g_wp_built_theme;
    for (int y = 0; y < GFX_H; y++) {
        const uint32_t *src = &g_wp_sharp[y * GFX_W];
        uint16_t *dst = &g->buf[y * GFX_W];
        for (int x = 0; x < GFX_W; x++) {
            uint32_t c = src[x];
            dst[x] = rgb_dither_565((c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff, x, y);
        }
    }
}

void gfx_draw_mini_wallpaper(gfx_ctx_t *g, int x, int y, int w, int h, int rad, int theme_idx)
{
    ensure_wallpaper(theme_idx);
    int ox = x + g->ox, oy = y + g->oy;
    /* Fast path for full-width sliding cover sheet interior scanlines */
    if (ox == 0 && w == GFX_W && h == GFX_H) {
        int y_start = oy < g->clip_y0 ? g->clip_y0 : oy;
        int y_end   = (oy + h) > g->clip_y1 ? g->clip_y1 : (oy + h);
        int flat_top = oy + rad + 1;
        int flat_bot = oy + h - rad - 1;
        float cx_l = (float)rad - 0.5f, cx_r = (float)(GFX_W - rad) - 0.5f;
        float cy_t = (float)(oy + rad) - 0.5f, cy_b = (float)(oy + h - rad) - 0.5f;
        for (int py = y_start; py < y_end; py++) {
            int sy = py - oy;
            const uint32_t *src = &g_wp_sharp[sy * GFX_W];
            if (py >= flat_top && py <= flat_bot && g->clip_x0 <= 0 && g->clip_x1 >= GFX_W) {
                uint16_t *dst = &g->buf[py * GFX_W];
                for (int px = 0; px < GFX_W; px++) {
                    uint32_t c = src[px];
                    dst[px] = rgb_dither_565((c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff, px, py);
                }
                continue;
            }
            for (int px = g->clip_x0; px < g->clip_x1; px++) {
                float dx = 0.0f, dy = 0.0f;
                if ((float)px < cx_l) dx = cx_l - (float)px;
                else if ((float)px > cx_r) dx = (float)px - cx_r;
                if ((float)py < cy_t) dy = cy_t - (float)py;
                else if ((float)py > cy_b) dy = (float)py - cy_b;
                float dist = (dx > 0.0f || dy > 0.0f) ? (hypotf(dx, dy) - (float)rad) : -2.0f;
                if (dist >= 0.6f) continue;
                float cov = dist < -0.5f ? 1.0f : (0.5f - dist);
                if (cov > 1.0f) cov = 1.0f;
                blend_px(g, px, py, src[px], (int)(255.0f * cov));
                if (dist >= -1.2f) {
                    float bcov = 1.0f - fabsf(dist + 0.35f);
                    if (bcov > 0.0f) blend_px(g, px, py, RGB(255, 255, 255), (int)(55.0f * bcov));
                }
            }
        }
        return;
    }

    float cx_l = (float)(ox + rad) - 0.5f, cx_r = (float)(ox + w - rad) - 0.5f;
    float cy_t = (float)(oy + rad) - 0.5f, cy_b = (float)(oy + h - rad) - 0.5f;
    for (int py = oy; py < oy + h; py++) {
        if (py < g->clip_y0 || py >= g->clip_y1) continue;
        int sy = ((py - oy) * GFX_H) / (h > 0 ? h : 1);
        if (sy < 0) sy = 0;
        if (sy >= GFX_H) sy = GFX_H - 1;
        for (int px = ox; px < ox + w; px++) {
            if (px < g->clip_x0 || px >= g->clip_x1) continue;
            float dx = 0.0f, dy = 0.0f;
            if ((float)px < cx_l) dx = cx_l - (float)px;
            else if ((float)px > cx_r) dx = (float)px - cx_r;
            if ((float)py < cy_t) dy = cy_t - (float)py;
            else if ((float)py > cy_b) dy = (float)py - cy_b;
            float dist = (dx > 0.0f || dy > 0.0f) ? (hypotf(dx, dy) - (float)rad) : -2.0f;
            if (dist >= 0.6f) continue;
            float cov = dist < -0.5f ? 1.0f : (0.5f - dist);
            if (cov > 1.0f) cov = 1.0f;
            int sx = ((px - ox) * GFX_W) / (w > 0 ? w : 1);
            if (sx < 0) sx = 0;
            if (sx >= GFX_W) sx = GFX_W - 1;
            blend_px(g, px, py, g_wp_sharp[sy * GFX_W + sx], (int)(255.0f * cov));
            if (dist >= -1.2f) {
                float bcov = 1.0f - fabsf(dist + 0.35f);
                if (bcov > 0.0f) blend_px(g, px, py, RGB(255, 255, 255), (int)(55.0f * bcov));
            }
        }
    }
}

/* ---- FreeType + 512-entry Glyph Bitmap Cache (Zero Synthetic Smear) ---- */
#define GLYPH_CACHE_SZ 512

typedef struct {
    uint32_t  key_cp;
    uint8_t   font_id;
    uint8_t   size_px;
    int16_t   left;
    int16_t   top;
    int16_t   advance;
    uint16_t  w, h;
    uint64_t  used_seq;
    uint8_t  *alpha;
} glyph_entry_t;

static FT_Library    g_ft = NULL;
static FT_Face       g_face_ui = NULL;
static FT_Face       g_face_latin = NULL;
static FT_Face       g_face_num = NULL;
static glyph_entry_t g_cache[GLYPH_CACHE_SZ];
static uint64_t      g_cache_seq = 1;
static uint8_t       g_acutance_lut[256];

static const char *find_first_file(const char *const *paths)
{
    for (int i = 0; paths[i]; i++) {
        if (access(paths[i], R_OK) == 0) return paths[i];
    }
    return NULL;
}

int gfx_fonts_init(void)
{
    init_linear_lut();
    if (g_ft) return 0;
    if (FT_Init_FreeType(&g_ft) != 0) return -1;

    /* Smooth non-clipping contrast LUT paired with Gamma-2.0 linear-light RGB565 blending */
    for (int i = 0; i < 256; i++) {
        if (i <= 8) {
            g_acutance_lut[i] = 0;
        } else if (i >= 224) {
            g_acutance_lut[i] = 255;
        } else {
            float t = (float)(i - 8) / 216.0f;
            float s = powf(t, 0.86f);
            g_acutance_lut[i] = (uint8_t)clamp255((int)(s * 255.0f + 0.5f));
        }
    }

    static const char *const ui_paths[] = {
        "/proc/1/root/usr/ui/fonts/ZTEZhengYuan.ttf",
        "/usr/ui/fonts/ZTEZhengYuan.ttf",
        "/stage/lower/usr/ui/fonts/ZTEZhengYuan.ttf",
        "/tmp/preview-fonts/ui.ttf",
        "/proc/1/root/usr/ui/fonts/Roboto.ttf",
        "/stage/lower/usr/ui/fonts/Roboto.ttf",
        NULL
    };
    static const char *const latin_paths[] = {
        "/proc/1/root/usr/ui/fonts/Roboto.ttf",
        "/usr/ui/fonts/Roboto.ttf",
        "/stage/lower/usr/ui/fonts/Roboto.ttf",
        "/tmp/preview-fonts/latin.ttf",
        NULL
    };
    static const char *const num_paths[] = {
        "/proc/1/root/usr/ui/fonts/Oswald-Regular.ttf",
        "/usr/ui/fonts/Oswald-Regular.ttf",
        "/stage/lower/usr/ui/fonts/Oswald-Regular.ttf",
        "/tmp/preview-fonts/num.ttf",
        "/proc/1/root/usr/ui/fonts/Roboto.ttf",
        "/stage/lower/usr/ui/fonts/Roboto.ttf",
        NULL
    };

    const char *up = find_first_file(ui_paths);
    if (!up || FT_New_Face(g_ft, up, 0, &g_face_ui) != 0) {
        FT_Done_FreeType(g_ft);
        g_ft = NULL;
        return -1;
    }
    const char *lp = find_first_file(latin_paths);
    if (!lp || FT_New_Face(g_ft, lp, 0, &g_face_latin) != 0) {
        g_face_latin = g_face_ui;
    }
    const char *np = find_first_file(num_paths);
    if (!np || FT_New_Face(g_ft, np, 0, &g_face_num) != 0) {
        g_face_num = g_face_latin ? g_face_latin : g_face_ui;
    }
    /* Prevent FreeType's internal .ttf file descriptors from leaking across system() forks */
    for (int fd = 3; fd < 64; fd++) {
        int fl = fcntl(fd, F_GETFD);
        if (fl >= 0 && !(fl & FD_CLOEXEC))
            fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    }
    memset(g_cache, 0, sizeof(g_cache));
    return 0;
}

void gfx_fonts_close(void)
{
    for (int i = 0; i < GLYPH_CACHE_SZ; i++) {
        free(g_cache[i].alpha);
        g_cache[i].alpha = NULL;
    }
    if (g_face_num && g_face_num != g_face_ui && g_face_num != g_face_latin) FT_Done_Face(g_face_num);
    if (g_face_latin && g_face_latin != g_face_ui) FT_Done_Face(g_face_latin);
    if (g_face_ui) FT_Done_Face(g_face_ui);
    if (g_ft) FT_Done_FreeType(g_ft);
    g_face_num = g_face_latin = g_face_ui = NULL;
    g_ft = NULL;
}

static const glyph_entry_t *get_glyph(int font_id, int size_px, uint32_t cp)
{
    if (!g_face_ui) return NULL;
    if (size_px < 8) size_px = 8;
    if (size_px > 96) size_px = 96;

    int eff_font = (font_id == FONT_NUM) ? FONT_NUM : FONT_UI;

    uint32_t hash = ((cp * 2654435761u) ^ ((uint32_t)size_px << 8) ^ (uint32_t)eff_font);
    int base = (int)(hash & (GLYPH_CACHE_SZ - 1));
    int oldest_idx = base;
    uint64_t oldest_seq = UINT64_MAX;

    for (int w = 0; w < 4; w++) {
        int idx = (base + w) & (GLYPH_CACHE_SZ - 1);
        glyph_entry_t *e = &g_cache[idx];
        if (e->used_seq && e->key_cp == cp && e->font_id == (uint8_t)eff_font && e->size_px == (uint8_t)size_px) {
            e->used_seq = ++g_cache_seq;
            return e;
        }
        if (e->used_seq < oldest_seq) {
            oldest_seq = e->used_seq;
            oldest_idx = idx;
        }
    }

    int is_cjk = (cp >= 0x0250);
    FT_Face face;
    if (eff_font == FONT_NUM && g_face_num) {
        face = g_face_num;
    } else if (!is_cjk && g_face_latin) {
        face = g_face_latin;
    } else {
        face = g_face_ui;
    }

    FT_UInt gidx = FT_Get_Char_Index(face, cp);
    if (gidx == 0 && face != g_face_ui) {
        face = g_face_ui;
        gidx = FT_Get_Char_Index(face, cp);
        is_cjk = 1;
    }
    if (gidx == 0) {
        /* Never render FreeType .notdef tofu box (gidx 0) for unmapped emojis/symbols */
        return NULL;
    }

    FT_Set_Pixel_Sizes(face, 0, (FT_UInt)size_px);

    /*
     * Critical for 3.5" 320x480 (165 PPI) IPS LCD:
     * - CJK fonts lack TrueType bytecode instructions: MUST pass FT_LOAD_FORCE_AUTOHINT | FT_LOAD_TARGET_NORMAL
     *   so FreeType's af_cjk snaps BOTH horizontal & vertical stems onto exact integer pixel boundaries!
     * - Bytecode-hinted Latin (Roboto / Oswald): FT_LOAD_TARGET_NORMAL executes native TrueType grid instructions.
     */
    FT_Int32 load_flags = is_cjk ? (FT_LOAD_FORCE_AUTOHINT | FT_LOAD_TARGET_NORMAL) : FT_LOAD_TARGET_NORMAL;
    if (FT_Load_Glyph(face, gidx, load_flags) != 0) {
        if (FT_Load_Glyph(face, gidx, FT_LOAD_DEFAULT) != 0)
            return NULL;
    }
    FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL);

    FT_GlyphSlot slot = face->glyph;
    FT_Bitmap *bm = &slot->bitmap;

    glyph_entry_t *e = &g_cache[oldest_idx];
    free(e->alpha);
    e->alpha = NULL;
    e->key_cp = cp;
    e->font_id = (uint8_t)eff_font;
    e->size_px = (uint8_t)size_px;
    e->left = (int16_t)slot->bitmap_left;
    e->top = (int16_t)slot->bitmap_top;
    e->advance = (int16_t)((slot->advance.x + 32) >> 6);
    if (cp == 0x00B7 && e->advance > (size_px + 1) / 2) {
        int target_adv = (size_px + 1) / 2;
        e->left = (int16_t)((target_adv - (int)bm->width) / 2);
        e->advance = (int16_t)target_adv;
    } else if (cp == 0x00B0 && e->advance > (size_px * 45) / 100) {
        e->advance = (int16_t)((size_px * 42) / 100);
    }
    e->w = (uint16_t)bm->width;
    e->h = (uint16_t)bm->rows;
    e->used_seq = ++g_cache_seq;

    if (bm->width > 0 && bm->rows > 0 && bm->buffer) {
        int W = (int)bm->width, H = (int)bm->rows, P = abs(bm->pitch);
        e->alpha = malloc((size_t)W * (size_t)H);
        if (e->alpha) {
            for (int r = 0; r < H; r++) {
                const uint8_t *srow = bm->buffer + r * P;
                uint8_t *drow = e->alpha + r * W;
                for (int c = 0; c < W; c++) {
                    drow[c] = g_acutance_lut[srow[c]];
                }
            }
        }
    }
    return e;
}

static uint32_t next_utf8(const char **p)
{
    const unsigned char *s = (const unsigned char *)*p;
    if (!*s) return 0;
    uint32_t cp;
    if (s[0] < 0x80) {
        cp = s[0]; *p += 1;
    } else if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F); *p += 2;
    } else if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F); *p += 3;
    } else if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
             ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        *p += 4;
    } else {
        cp = '?'; *p += 1;
    }
    return cp;
}

static int is_ignorable_cp(uint32_t cp)
{
    if (cp == 0x200D || cp == 0x200B || cp == 0x200C || cp == 0x20E3 || cp == 0xFEFF)
        return 1;
    if (cp >= 0xFE00 && cp <= 0xFE0F) return 1;
    if (cp >= 0x1F3FB && cp <= 0x1F3FF) return 1; /* Emoji skin-tone modifiers */
    if (cp >= 0xE0020 && cp <= 0xE007F) return 1; /* Tag sequence chars */
    return 0;
}

static int peek_flag_pair(uint32_t cp1, const char **p, char *c1, char *c2)
{
    if (cp1 < 0x1F1E6 || cp1 > 0x1F1FF) return 0;
    const char *save = *p;
    uint32_t cp2 = next_utf8(&save);
    if (cp2 < 0x1F1E6 || cp2 > 0x1F1FF) return 0;
    *p = save;
    *c1 = (char)('A' + (cp1 - 0x1F1E6));
    *c2 = (char)('A' + (cp2 - 0x1F1E6));
    return 1;
}

static inline int flag_box_w(int size_px)
{
    int fw = (size_px * 120 + 50) / 100;
    if (fw < 14) fw = 14;
    if (fw > 24) fw = 24;
    return fw;
}

static inline int flag_box_h(int fw)
{
    int fh = (fw * 70 + 50) / 100;
    if (fh < 10) fh = 10;
    return fh;
}

/* Crisp screen-space inline mini vector flag renderer for Regional Indicator pairs */
static void draw_inline_flag(gfx_ctx_t *g, int x0, int y0, int fw, int fh, char c1, char c2, int alpha)
{
    int code = ((int)(unsigned char)c1 << 8) | (int)(unsigned char)c2;
    #define ISO2(a, b) (((int)(a) << 8) | (int)(b))

    for (int ry = 0; ry < fh; ry++) {
        int py = y0 + ry;
        if (py < g->clip_y0 || py >= g->clip_y1) continue;
        for (int rx = 0; rx < fw; rx++) {
            int px = x0 + rx;
            if (px < g->clip_x0 || px >= g->clip_x1) continue;

            /* Subtle 2px rounded corner mask */
            if ((rx == 0 || rx == fw - 1) && (ry == 0 || ry == fh - 1))
                continue;

            gfx_col_t fc = RGB(45, 78, 138);
            float fx = (float)rx / (float)(fw > 1 ? fw - 1 : 1);
            float fy = (float)ry / (float)(fh > 1 ? fh - 1 : 1);
            float dx_c = (float)rx - (float)(fw - 1) * 0.5f;
            float dy_c = (float)ry - (float)(fh - 1) * 0.5f;
            float r2_c = dx_c * dx_c + dy_c * dy_c;

            switch (code) {
            case ISO2('C','N'): /* China */
                fc = RGB(222, 41, 16);
                if ((rx >= 2 && rx <= 4 && ry >= 2 && ry <= 4) &&
                    !((rx == 2 || rx == 4) && (ry == 2 || ry == 4) && fw < 16))
                    fc = RGB(255, 222, 0);
                else if ((rx == 6 && (ry == 1 || ry == 5)) || (rx == 7 && (ry == 2 || ry == 4)))
                    fc = RGB(255, 222, 0);
                break;
            case ISO2('H','K'): /* Hong Kong */
                fc = RGB(222, 41, 16);
                if (r2_c <= (float)(fh * fh) * 0.085f && ((rx + ry) & 1) == 0)
                    fc = RGB(250, 250, 252);
                else if (fabsf(dx_c) <= 1.1f && fabsf(dy_c) <= 1.1f)
                    fc = RGB(250, 250, 252);
                break;
            case ISO2('M','O'): /* Macao */
                fc = RGB(0, 122, 94);
                if (r2_c <= (float)(fh * fh) * 0.08f && dy_c >= -1.0f)
                    fc = RGB(250, 250, 252);
                else if (ry == 2 && rx >= fw / 2 - 2 && rx <= fw / 2 + 2 && (rx & 1))
                    fc = RGB(255, 215, 0);
                break;
            case ISO2('T','W'): /* Taiwan */
                fc = RGB(232, 28, 37);
                if (rx < fw / 2 && ry < (fh + 1) / 2) {
                    fc = RGB(0, 0, 149);
                    float sx = (float)rx - (float)(fw / 4);
                    float sy = (float)ry - (float)(fh / 4);
                    if (sx * sx + sy * sy <= 2.3f) fc = RGB(255, 255, 255);
                }
                break;
            case ISO2('J','P'): /* Japan */
                fc = RGB(246, 248, 252);
                if (r2_c <= (float)(fh * fh) * 0.105f)
                    fc = RGB(188, 0, 45);
                break;
            case ISO2('U','S'): /* United States */
                fc = (((ry * 7) / fh) & 1) ? RGB(246, 248, 252) : RGB(196, 30, 58);
                if (rx < (fw * 46) / 100 && ry < (fh * 56) / 100) {
                    fc = RGB(16, 49, 107);
                    if ((rx & 1) == 1 && (ry & 1) == 1 && rx > 0 && ry > 0)
                        fc = RGB(245, 248, 255);
                }
                break;
            case ISO2('S','G'): /* Singapore */
                fc = (ry < fh / 2) ? RGB(239, 51, 64) : RGB(246, 248, 252);
                if (ry >= 1 && ry < fh / 2 - 1 && rx >= 2 && rx <= 5) {
                    if (rx == 2 || (rx == 3 && (ry == 1 || ry == fh / 2 - 2)) || (rx == 5 && (ry & 1)))
                        fc = RGB(255, 255, 255);
                }
                break;
            case ISO2('K','R'): /* South Korea */
                fc = RGB(246, 248, 252);
                if (r2_c <= (float)(fh * fh) * 0.105f)
                    fc = (dy_c < 0.0f) ? RGB(205, 46, 58) : RGB(0, 71, 160);
                else if ((rx == 2 || rx == fw - 3) && (ry == 2 || ry == fh - 3))
                    fc = RGB(30, 35, 45);
                break;
            case ISO2('G','B'):
            case ISO2('U','K'): /* United Kingdom */
                fc = RGB(1, 33, 105);
                if (fabsf(dx_c) <= 2.1f || fabsf(dy_c) <= 2.0f ||
                    fabsf(fx - fy) < 0.13f || fabsf(fx - (1.0f - fy)) < 0.13f)
                    fc = RGB(246, 248, 252);
                if (fabsf(dx_c) <= 1.1f || fabsf(dy_c) <= 1.0f)
                    fc = RGB(200, 16, 46);
                break;
            case ISO2('D','E'): /* Germany */
                fc = (ry < fh / 3) ? RGB(24, 26, 32) : ((ry < (fh * 2) / 3) ? RGB(221, 0, 0) : RGB(255, 206, 0));
                break;
            case ISO2('R','U'): /* Russia */
                fc = (ry < fh / 3) ? RGB(246, 248, 252) : ((ry < (fh * 2) / 3) ? RGB(0, 57, 166) : RGB(213, 43, 30));
                break;
            case ISO2('N','L'): /* Netherlands */
                fc = (ry < fh / 3) ? RGB(174, 28, 40) : ((ry < (fh * 2) / 3) ? RGB(246, 248, 252) : RGB(33, 70, 139));
                break;
            case ISO2('U','A'): /* Ukraine */
                fc = (ry < fh / 2) ? RGB(0, 87, 183) : RGB(255, 215, 0);
                break;
            case ISO2('F','R'): /* France */
                fc = (rx < fw / 3) ? RGB(0, 85, 164) : ((rx < (fw * 2) / 3) ? RGB(246, 248, 252) : RGB(239, 65, 53));
                break;
            case ISO2('I','T'): /* Italy */
                fc = (rx < fw / 3) ? RGB(0, 146, 70) : ((rx < (fw * 2) / 3) ? RGB(246, 248, 252) : RGB(206, 43, 55));
                break;
            case ISO2('C','A'): /* Canada */
                fc = (rx < fw / 4 || rx >= fw - fw / 4) ? RGB(216, 6, 33) : RGB(246, 248, 252);
                if (fabsf(dx_c) <= 1.6f && fabsf(dy_c) <= 2.0f) fc = RGB(216, 6, 33);
                break;
            case ISO2('A','U'):
            case ISO2('N','Z'): /* Australia / NZ */
                fc = RGB(1, 33, 105);
                if (rx < fw / 2 && ry < fh / 2 && (rx == fw / 4 || ry == fh / 4))
                    fc = RGB(216, 30, 52);
                else if ((rx == (fw * 3) / 4 && (ry == 2 || ry == fh - 3)) || (rx == fw - 3 && ry == fh / 2))
                    fc = RGB(255, 255, 255);
                break;
            case ISO2('I','N'): /* India */
                fc = (ry < fh / 3) ? RGB(255, 153, 51) : ((ry < (fh * 2) / 3) ? RGB(246, 248, 252) : RGB(19, 136, 8));
                if (r2_c <= 2.2f) fc = RGB(0, 0, 128);
                break;
            case ISO2('T','H'): /* Thailand */
                fc = (ry < 2 || ry >= fh - 2) ? RGB(237, 28, 36) :
                     ((ry < 4 || ry >= fh - 4) ? RGB(246, 248, 252) : RGB(36, 29, 79));
                break;
            case ISO2('V','N'): /* Vietnam */
                fc = RGB(218, 37, 29);
                if (r2_c <= 3.2f) fc = RGB(255, 255, 0);
                break;
            case ISO2('T','R'): /* Turkey */
                fc = RGB(227, 10, 23);
                if (r2_c >= 1.8f && r2_c <= 5.5f && dx_c < 1.2f) fc = RGB(255, 255, 255);
                break;
            case ISO2('M','Y'): /* Malaysia */
                fc = ((ry & 1) == 0) ? RGB(204, 0, 1) : RGB(246, 248, 252);
                if (rx < fw / 2 && ry < (fh + 1) / 2) {
                    fc = RGB(1, 0, 102);
                    if (rx >= 2 && rx <= 4 && ry >= 2 && ry <= 3) fc = RGB(255, 204, 0);
                }
                break;
            case ISO2('B','R'): /* Brazil */
                fc = RGB(0, 156, 59);
                if (fabsf(dx_c) * 0.7f + fabsf(dy_c) <= (float)fh * 0.34f)
                    fc = (r2_c <= 2.5f) ? RGB(0, 39, 118) : RGB(255, 223, 0);
                break;
            default:
                fc = RGB(42, 72, 122);
                break;
            }

            blend_px(g, px, py, fc, alpha);
            if (rx == 0 || rx == fw - 1 || ry == 0 || ry == fh - 1)
                blend_px(g, px, py, RGB(255, 255, 255), (42 * alpha) / 255);
        }
    }

    /* For uncommon ISO codes not in custom art switch, overlay crisp 2-letter code */
    if (code != ISO2('C','N') && code != ISO2('H','K') && code != ISO2('M','O') &&
        code != ISO2('T','W') && code != ISO2('J','P') && code != ISO2('U','S') &&
        code != ISO2('S','G') && code != ISO2('K','R') && code != ISO2('G','B') &&
        code != ISO2('U','K') && code != ISO2('D','E') && code != ISO2('R','U') &&
        code != ISO2('N','L') && code != ISO2('U','A') && code != ISO2('F','R') &&
        code != ISO2('I','T') && code != ISO2('C','A') && code != ISO2('A','U') &&
        code != ISO2('N','Z') && code != ISO2('I','N') && code != ISO2('T','H') &&
        code != ISO2('V','N') && code != ISO2('T','R') && code != ISO2('M','Y') &&
        code != ISO2('B','R')) {
        const glyph_entry_t *g1 = get_glyph(FONT_NUM, 9, (uint32_t)(unsigned char)c1);
        const glyph_entry_t *g2 = get_glyph(FONT_NUM, 9, (uint32_t)(unsigned char)c2);
        int tw2 = (g1 ? g1->advance : 4) + (g2 ? g2->advance : 4);
        int lx = x0 + (fw - tw2) / 2;
        int by = y0 + fh - 2;
        const glyph_entry_t *gs[2] = { g1, g2 };
        for (int k = 0; k < 2; k++) {
            const glyph_entry_t *gl = gs[k];
            if (!gl || !gl->alpha) continue;
            for (int r = 0; r < gl->h; r++) {
                int py = by - gl->top + r;
                if (py < g->clip_y0 || py >= g->clip_y1) continue;
                for (int c = 0; c < gl->w; c++) {
                    int a = (gl->alpha[r * gl->w + c] * alpha + 127) / 255;
                    if (a > 4) blend_glyph_px(g, lx + gl->left + c, py, RGB(255, 255, 255), a);
                }
            }
            lx += gl->advance;
        }
    }
    #undef ISO2
}

int gfx_text_width(int font, int size_px, const char *utf8)
{
    if (!utf8 || !*utf8) return 0;
    int w = 0;
    const char *p = utf8;
    uint32_t cp;
    while ((cp = next_utf8(&p)) != 0) {
        if (is_ignorable_cp(cp)) continue;
        char c1, c2;
        if (peek_flag_pair(cp, &p, &c1, &c2)) {
            w += flag_box_w(size_px) + 2;
            continue;
        }
        const glyph_entry_t *g = get_glyph(font, size_px, cp);
        if (g) w += g->advance;
    }
    return w;
}

int gfx_text_base(gfx_ctx_t *g, int font, int size_px, int x, int base_y,
                  const char *utf8, gfx_col_t col, int alpha, int align)
{
    if (!utf8 || !*utf8 || alpha <= 0) return 0;
    int tw = gfx_text_width(font, size_px, utf8);
    int cx = x + g->ox;
    int baseline = base_y + g->oy;
    if (align == ALIGN_CENTER) cx -= tw / 2;
    else if (align == ALIGN_RIGHT) cx -= tw;

    const char *p = utf8;
    uint32_t cp;
    while ((cp = next_utf8(&p)) != 0) {
        if (is_ignorable_cp(cp)) continue;
        char c1, c2;
        if (peek_flag_pair(cp, &p, &c1, &c2)) {
            int fw = flag_box_w(size_px);
            int fh = flag_box_h(fw);
            int fy = baseline - fh + 1;
            draw_inline_flag(g, cx, fy, fw, fh, c1, c2, alpha);
            cx += fw + 2;
            continue;
        }
        const glyph_entry_t *gl = get_glyph(font, size_px, cp);
        if (!gl) continue;
        if (gl->alpha && gl->w > 0 && gl->h > 0) {
            int gx0 = cx + gl->left;
            int gy0 = baseline - gl->top;
            /* Vertically center colon ':' between tall digits */
            if (cp == ':' && size_px >= 16) {
                gy0 -= size_px / 11;
            }
            for (int r = 0; r < gl->h; r++) {
                int py = gy0 + r;
                if (py < g->clip_y0 || py >= g->clip_y1) continue;
                const uint8_t *row = gl->alpha + r * gl->w;
                for (int c = 0; c < gl->w; c++) {
                    int a = (row[c] * alpha + 127) / 255;
                    if (a > 2) blend_glyph_px(g, gx0 + c, py, col, a);
                }
            }
        }
        cx += gl->advance;
    }
    return tw;
}

int gfx_text_vcenter(gfx_ctx_t *g, int font, int size_px, int x, int cy,
                     const char *utf8, gfx_col_t col, int alpha, int align)
{
    if (!utf8 || !*utf8 || alpha <= 0) return 0;
    int max_top = -999, min_bot = 999, any = 0;
    const char *p = utf8;
    uint32_t cp;
    while ((cp = next_utf8(&p)) != 0) {
        if (is_ignorable_cp(cp)) continue;
        char c1, c2;
        if (peek_flag_pair(cp, &p, &c1, &c2)) {
            int fh = flag_box_h(flag_box_w(size_px));
            if (fh - 1 > max_top) max_top = fh - 1;
            if (-1 < min_bot) min_bot = -1;
            any = 1;
            continue;
        }
        if (cp == ' ' || cp == ':' || cp == '-' || cp == 0xB7 /* · */) continue;
        const glyph_entry_t *gl = get_glyph(font, size_px, cp);
        if (gl && gl->h > 0) {
            int t = gl->top;
            int b = gl->top - (int)gl->h;
            if (t > max_top) max_top = t;
            if (b < min_bot) min_bot = b;
            any = 1;
        }
    }
    int base_y = any ? (cy + (max_top + min_bot + 1) / 2) : (cy + (size_px * 36) / 100);
    return gfx_text_base(g, font, size_px, x, base_y, utf8, col, alpha, align);
}

int gfx_draw_text(gfx_ctx_t *g, int font, int size_px, int x, int y,
                  const char *utf8, gfx_col_t col, int alpha, int align)
{
    /* Optical box center at y + size_px / 2 + 1 */
    return gfx_text_vcenter(g, font, size_px, x, y + (size_px + 1) / 2, utf8, col, alpha, align);
}

int gfx_val_unit(gfx_ctx_t *g, int x, int base_y,
                 const char *val_s, int val_px, gfx_col_t val_col,
                 int gap,
                 const char *unit_s, int unit_px, gfx_col_t unit_col,
                 int align)
{
    int w1 = gfx_text_width(FONT_NUM, val_px, val_s);
    int w2 = (unit_s && *unit_s) ? gfx_text_width(FONT_UI, unit_px, unit_s) : 0;
    int tot = w1 + (w2 > 0 ? gap + w2 : 0);
    int sx = x;
    if (align == ALIGN_CENTER) sx -= tot / 2;
    else if (align == ALIGN_RIGHT) sx -= tot;

    gfx_text_base(g, FONT_NUM, val_px, sx, base_y, val_s, val_col, 255, ALIGN_LEFT);
    if (w2 > 0) {
        gfx_text_base(g, FONT_UI, unit_px, sx + w1 + gap, base_y, unit_s, unit_col, 255, ALIGN_LEFT);
    }
    return tot;
}

/* ---- Canvas Context & Frosted Glass Geometry ---- */
void gfx_begin(gfx_ctx_t *g)
{
    g->ox = 0;
    g->oy = 0;
    gfx_reset_clip(g);
    gfx_hit_clear(g);
}

void gfx_reset_clip(gfx_ctx_t *g)
{
    g->clip_x0 = 0;
    g->clip_y0 = 0;
    g->clip_x1 = GFX_W;
    g->clip_y1 = GFX_H;
}

void gfx_set_clip(gfx_ctx_t *g, int x, int y, int w, int h)
{
    g->clip_x0 = x < 0 ? 0 : x;
    g->clip_y0 = y < 0 ? 0 : y;
    g->clip_x1 = (x + w) > GFX_W ? GFX_W : (x + w);
    g->clip_y1 = (y + h) > GFX_H ? GFX_H : (y + h);
}

void gfx_set_offset(gfx_ctx_t *g, int ox, int oy)
{
    g->ox = ox;
    g->oy = oy;
}

void gfx_clear_gradient(gfx_ctx_t *g, gfx_col_t top_c, gfx_col_t bot_c)
{
    int tr = (top_c >> 16) & 0xff, tg = (top_c >> 8) & 0xff, tb = top_c & 0xff;
    int br = (bot_c >> 16) & 0xff, bg = (bot_c >> 8) & 0xff, bb = bot_c & 0xff;
    for (int y = 0; y < GFX_H; y++) {
        int r = tr + ((br - tr) * y) / (GFX_H - 1);
        int gc = tg + ((bg - tg) * y) / (GFX_H - 1);
        int b = tb + ((bb - tb) * y) / (GFX_H - 1);
        uint16_t *row = &g->buf[y * GFX_W];
        for (int x = 0; x < GFX_W; x++) row[x] = rgb_dither_565(r, gc, b, x, y);
    }
}

void gfx_fill_rect(gfx_ctx_t *g, int x, int y, int w, int h, gfx_col_t col, int alpha)
{
    int x0 = x + g->ox, y0 = y + g->oy;
    int x1 = x0 + w, y1 = y0 + h;
    if (x0 < g->clip_x0) x0 = g->clip_x0;
    if (y0 < g->clip_y0) y0 = g->clip_y0;
    if (x1 > g->clip_x1) x1 = g->clip_x1;
    if (y1 > g->clip_y1) y1 = g->clip_y1;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            blend_px(g, px, py, col, alpha);
        }
    }
}

void gfx_round_rect(gfx_ctx_t *g, int x, int y, int w, int h, int rad,
                    gfx_col_t fill_col, int fill_a, gfx_col_t brd_col, int brd_a)
{
    if (w <= 0 || h <= 0) return;
    int ox = x + g->ox, oy = y + g->oy;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    if (rad < 0) rad = 0;

    int x0 = ox < g->clip_x0 ? g->clip_x0 : ox;
    int y0 = oy < g->clip_y0 ? g->clip_y0 : oy;
    int x1 = (ox + w) > g->clip_x1 ? g->clip_x1 : (ox + w);
    int y1 = (oy + h) > g->clip_y1 ? g->clip_y1 : (oy + h);

    float cx_l = (float)(ox + rad) - 0.5f;
    float cx_r = (float)(ox + w - rad) - 0.5f;
    float cy_t = (float)(oy + rad) - 0.5f;
    float cy_b = (float)(oy + h - rad) - 0.5f;
    float fr = (float)rad;

    for (int py = y0; py < y1; py++) {
        float dy = 0.0f;
        if ((float)py < cy_t) dy = cy_t - (float)py;
        else if ((float)py > cy_b) dy = (float)py - cy_b;

        for (int px = x0; px < x1; px++) {
            float dx = 0.0f;
            if ((float)px < cx_l) dx = cx_l - (float)px;
            else if ((float)px > cx_r) dx = (float)px - cx_r;

            if (dx == 0.0f && dy == 0.0f) {
                if (brd_a > 0 && (px == ox || px == ox + w - 1 || py == oy || py == oy + h - 1)) {
                    if (fill_a > 0) blend_px(g, px, py, fill_col, fill_a);
                    blend_px(g, px, py, brd_col, brd_a);
                } else if (fill_a > 0) {
                    blend_px(g, px, py, fill_col, fill_a);
                }
                continue;
            }

            float dist = sqrtf(dx * dx + dy * dy) - fr;
            if (dist >= 0.6f) continue;

            float cov = 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            if (cov < 0.0f) cov = 0.0f;

            if (fill_a > 0) {
                blend_px(g, px, py, fill_col, (int)(fill_a * cov));
            }
            if (brd_a > 0 && dist >= -1.35f) {
                float bcov = 1.0f - fabsf(dist + 0.35f);
                if (bcov > 0.0f) {
                    if (bcov > 1.0f) bcov = 1.0f;
                    blend_px(g, px, py, brd_col, (int)(brd_a * bcov));
                }
            }
        }
    }
}

void gfx_glass_card(gfx_ctx_t *g, int x, int y, int w, int h, int rad, int active_blue)
{
    if (w <= 0 || h <= 0) return;
    ensure_wallpaper(g->active_theme);
    const gfx_theme_t *th = gfx_get_theme(g->active_theme);

    int ox = x + g->ox, oy = y + g->oy;
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;

    int x0 = ox < g->clip_x0 ? g->clip_x0 : ox;
    int y0 = oy < g->clip_y0 ? g->clip_y0 : oy;
    int x1 = (ox + w) > g->clip_x1 ? g->clip_x1 : (ox + w);
    int y1 = (oy + h) > g->clip_y1 ? g->clip_y1 : (oy + h);

    float cx_l = (float)(ox + rad) - 0.5f;
    float cx_r = (float)(ox + w - rad) - 0.5f;
    float cy_t = (float)(oy + rad) - 0.5f;
    float cy_b = (float)(oy + h - rad) - 0.5f;
    float fr = (float)rad;

    int tr = (th->card_bg >> 16) & 0xff;
    int tg = (th->card_bg >> 8) & 0xff;
    int tb = th->card_bg & 0xff;
    int ta = th->card_alpha;

    if (active_blue) {
        if (g->active_theme < BUILTIN_THEME_CNT && !th->is_light) {
            tr = 20; tg = 36; tb = 70;
            ta = 172;
        } else {
            int ar = (th->accent >> 16) & 0xff;
            int ag = (th->accent >> 8) & 0xff;
            int ab = th->accent & 0xff;
            if (!th->is_light) {
                tr = (tr * 3 + ar) / 4;
                tg = (tg * 3 + ag) / 4;
                tb = (tb * 3 + ab) / 4;
                ta = 176;
            } else {
                tr = (tr * 6 + ar) / 7;
                tg = (tg * 6 + ag) / 7;
                tb = (tb * 6 + ab) / 7;
            }
        }
    }

    gfx_col_t brd_c = active_blue
                    ? ((g->active_theme < BUILTIN_THEME_CNT) ? RGB(76, 142, 255) : th->accent2)
                    : th->card_border;
    int brd_base_a  = active_blue ? 132 : th->border_alpha;

    for (int py = y0; py < y1; py++) {
        float dy = 0.0f;
        if ((float)py < cy_t) dy = cy_t - (float)py;
        else if ((float)py > cy_b) dy = (float)py - cy_b;

        /* Subtle top-to-bottom specular sheen on border */
        int v_sheen = ((oy + h - py) * 14) / (h > 1 ? h : 1);
        int brd_a = brd_base_a + (active_blue ? 0 : (v_sheen - 6));
        if (brd_a < 12) brd_a = 12;
        if (brd_a > 240) brd_a = 240;

        for (int px = x0; px < x1; px++) {
            float dx = 0.0f;
            if ((float)px < cx_l) dx = cx_l - (float)px;
            else if ((float)px > cx_r) dx = (float)px - cx_r;

            /* Sample pre-blurred wallpaper underneath for genuine frosted glass */
            uint32_t blur_c = g_wp_blur[py * GFX_W + px];
            int br = (blur_c >> 16) & 0xff;
            int bgc = (blur_c >> 8) & 0xff;
            int bb = blur_c & 0xff;

            int inv = 255 - ta;
            int gr = (tr * ta + br * inv) >> 8;
            int gg = (tg * ta + bgc * inv) >> 8;
            int gb = (tb * ta + bb * inv) >> 8;

            if (dx == 0.0f && dy == 0.0f) {
                g->buf[py * GFX_W + px] = rgb_dither_565(gr, gg, gb, px, py);
                if (px == ox || px == ox + w - 1 || py == oy || py == oy + h - 1) {
                    blend_px(g, px, py, brd_c, brd_a);
                }
                continue;
            }

            float dist = sqrtf(dx * dx + dy * dy) - fr;
            if (dist >= 0.6f) continue;

            float cov = 0.5f - dist;
            if (cov > 1.0f) cov = 1.0f;
            if (cov > 0.0f) {
                blend_px(g, px, py, RGB(gr, gg, gb), (int)(255.0f * cov));
            }
            if (dist >= -1.35f) {
                float bcov = 1.0f - fabsf(dist + 0.35f);
                if (bcov > 0.0f) {
                    if (bcov > 1.0f) bcov = 1.0f;
                    blend_px(g, px, py, brd_c, (int)((float)brd_a * bcov));
                }
            }
        }
    }
}

void gfx_card(gfx_ctx_t *g, int x, int y, int w, int h, int rad, const gfx_theme_t *th)
{
    (void)th;
    gfx_glass_card(g, x, y, w, h, rad, 0);
}

void gfx_disc(gfx_ctx_t *g, float cx, float cy, float r, gfx_col_t col, int alpha)
{
    cx += (float)g->ox;
    cy += (float)g->oy;
    int x0 = (int)floorf(cx - r - 1.0f);
    int y0 = (int)floorf(cy - r - 1.0f);
    int x1 = (int)ceilf(cx + r + 1.0f);
    int y1 = (int)ceilf(cy + r + 1.0f);
    if (x0 < g->clip_x0) x0 = g->clip_x0;
    if (y0 < g->clip_y0) y0 = g->clip_y0;
    if (x1 > g->clip_x1) x1 = g->clip_x1;
    if (y1 > g->clip_y1) y1 = g->clip_y1;

    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float d = hypotf((float)px - cx, (float)py - cy) - r;
            if (d >= 0.6f) continue;
            float cov = 0.5f - d;
            if (cov > 1.0f) cov = 1.0f;
            if (cov > 0.0f) blend_px(g, px, py, col, (int)(alpha * cov));
        }
    }
}

void gfx_ring_arc(gfx_ctx_t *g, float cx, float cy, float r_outer, float thickness,
                  float deg_start, float deg_sweep, gfx_col_t col, int alpha)
{
    if (deg_sweep <= 0.1f || alpha <= 0) return;
    if (deg_sweep > 360.0f) deg_sweep = 360.0f;
    float r_inner = r_outer - thickness;
    float scx = cx + (float)g->ox;
    float scy = cy + (float)g->oy;

    int x0 = (int)floorf(scx - r_outer - 1.5f);
    int y0 = (int)floorf(scy - r_outer - 1.5f);
    int x1 = (int)ceilf(scx + r_outer + 1.5f);
    int y1 = (int)ceilf(scy + r_outer + 1.5f);
    if (x0 < g->clip_x0) x0 = g->clip_x0;
    if (y0 < g->clip_y0) y0 = g->clip_y0;
    if (x1 > g->clip_x1) x1 = g->clip_x1;
    if (y1 > g->clip_y1) y1 = g->clip_y1;

    int full_circle = (deg_sweep >= 359.5f);

    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float dx = (float)px - scx;
            float dy = (float)py - scy;
            float r = sqrtf(dx * dx + dy * dy);
            if (r > r_outer + 0.7f || r < r_inner - 0.7f) continue;

            float cov_out = 0.5f - (r - r_outer);
            float cov_in  = 0.5f - (r_inner - r);
            if (cov_out > 1.0f) cov_out = 1.0f;
            if (cov_in  > 1.0f) cov_in  = 1.0f;
            float cov = cov_out < cov_in ? cov_out : cov_in;
            if (cov <= 0.0f) continue;

            if (!full_circle) {
                float ang = atan2f(dx, -dy) * (180.0f / (float)M_PI);
                if (ang < 0.0f) ang += 360.0f;
                float rel = ang - deg_start;
                while (rel < 0.0f) rel += 360.0f;
                while (rel >= 360.0f) rel -= 360.0f;
                if (rel > deg_sweep) continue;
            }
            blend_px(g, px, py, col, (int)(alpha * cov));
        }
    }
}

void gfx_glow_ring(gfx_ctx_t *g, float cx, float cy, float r_outer, float thickness,
                   int pct, gfx_col_t col)
{
    if (pct < 4) pct = 4;
    if (pct > 100) pct = 100;
    float sweep = (float)pct * 3.6f;
    float r_mid = r_outer - thickness * 0.5f;

    /* Translucent dark ring track */
    gfx_ring_arc(g, cx, cy, r_outer, thickness, 0.0f, 360.0f, RGB(255, 255, 255), 32);
    /* Active colored arc + rounded start cap */
    gfx_ring_arc(g, cx, cy, r_outer, thickness, 0.0f, sweep, col, 245);
    gfx_disc(g, cx, cy - r_mid, thickness * 0.5f, col, 245);

    /* Glowing white-core orb at endpoint */
    float rad_end = sweep * ((float)M_PI / 180.0f);
    float tx = cx + sinf(rad_end) * r_mid;
    float ty = cy - cosf(rad_end) * r_mid;
    gfx_disc(g, tx, ty, 7.2f, col, 42);
    gfx_disc(g, tx, ty, 4.4f, col, 128);
    gfx_disc(g, tx, ty, 2.2f, RGB(255, 255, 255), 255);
}

void gfx_line_aa(gfx_ctx_t *g, float x0, float y0, float x1, float y1, float width, gfx_col_t col, int alpha)
{
    x0 += (float)g->ox; y0 += (float)g->oy;
    x1 += (float)g->ox; y1 += (float)g->oy;
    float hr = width * 0.5f;
    int bx0 = (int)floorf((x0 < x1 ? x0 : x1) - hr - 1.5f);
    int by0 = (int)floorf((y0 < y1 ? y0 : y1) - hr - 1.5f);
    int bx1 = (int)ceilf((x0 > x1 ? x0 : x1) + hr + 1.5f);
    int by1 = (int)ceilf((y0 > y1 ? y0 : y1) + hr + 1.5f);
    if (bx0 < g->clip_x0) bx0 = g->clip_x0;
    if (by0 < g->clip_y0) by0 = g->clip_y0;
    if (bx1 > g->clip_x1) bx1 = g->clip_x1;
    if (by1 > g->clip_y1) by1 = g->clip_y1;

    float vx = x1 - x0, vy = y1 - y0;
    float len2 = vx * vx + vy * vy;

    for (int py = by0; py < by1; py++) {
        for (int px = bx0; px < bx1; px++) {
            float wx = (float)px - x0, wy = (float)py - y0;
            float t = (len2 > 0.001f) ? ((wx * vx + wy * vy) / len2) : 0.0f;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
            float d = hypotf(wx - t * vx, wy - t * vy) - hr;
            if (d >= 0.6f) continue;
            float cov = 0.5f - d;
            if (cov > 1.0f) cov = 1.0f;
            if (cov > 0.0f) blend_px(g, px, py, col, (int)(alpha * cov));
        }
    }
}

void gfx_sparkline(gfx_ctx_t *g, int x, int y, int w, int h,
                   const int *vals, int n, int vmax, gfx_col_t col, int fill_alpha, int glow_tip)
{
    if (n < 2 || w <= 2 || h <= 2) return;
    if (vmax < 1) {
        for (int i = 0; i < n; i++) if (vals[i] > vmax) vmax = vals[i];
        if (vmax < 1) vmax = 1;
    }

    if (fill_alpha > 0) {
        for (int dx = 0; dx < w; dx++) {
            float fidx = ((float)dx * (float)(n - 1)) / (float)(w - 1);
            int i0 = (int)fidx;
            int i1 = (i0 + 1 < n) ? (i0 + 1) : i0;
            float frac = fidx - (float)i0;
            float v = (float)vals[i0] * (1.0f - frac) + (float)vals[i1] * frac;
            if (v < 0.0f) v = 0.0f;
            if (v > (float)vmax) v = (float)vmax;
            int top_y = y + h - 3 - (int)((v * (float)(h - 6)) / (float)vmax);
            for (int py = top_y; py < y + h - 1; py++) {
                int a = (fill_alpha * (y + h - 1 - py)) / h;
                blend_px(g, x + dx + g->ox, py + g->oy, col, a);
            }
        }
    }

    float last_x = (float)(x + w - 1);
    float last_y = (float)(y + h - 3);
    for (int i = 0; i < n - 1; i++) {
        float x0 = (float)x + ((float)i * (float)(w - 1)) / (float)(n - 1);
        float x1 = (float)x + ((float)(i + 1) * (float)(w - 1)) / (float)(n - 1);
        float v0 = vals[i] > vmax ? (float)vmax : (vals[i] < 0 ? 0.0f : (float)vals[i]);
        float v1 = vals[i + 1] > vmax ? (float)vmax : (vals[i + 1] < 0 ? 0.0f : (float)vals[i + 1]);
        float y0 = (float)(y + h - 3) - (v0 * (float)(h - 6)) / (float)vmax;
        float y1 = (float)(y + h - 3) - (v1 * (float)(h - 6)) / (float)vmax;
        gfx_line_aa(g, x0, y0, x1, y1, 1.6f, col, 245);
        last_x = x1;
        last_y = y1;
    }

    if (glow_tip) {
        gfx_disc(g, last_x, last_y, 6.2f, col, 48);
        gfx_disc(g, last_x, last_y, 3.8f, col, 135);
        gfx_disc(g, last_x, last_y, 2.0f, RGB(255, 255, 255), 255);
    }
}

int gfx_pill(gfx_ctx_t *g, int x, int y, const char *text, gfx_col_t fg, gfx_col_t bg, int bg_a)
{
    int tw = gfx_text_width(FONT_UI, 11, text);
    int pw = tw + 16;
    int ph = 20;
    gfx_round_rect(g, x, y, pw, ph, 10, bg, bg_a, fg, 48);
    gfx_text_vcenter(g, FONT_UI, 11, x + pw / 2, y + ph / 2, text, fg, 255, ALIGN_CENTER);
    return pw;
}

void gfx_spinner(gfx_ctx_t *g, float cx, float cy, float r_outer, float thickness,
                 uint32_t now_ms, gfx_col_t col)
{
    if (r_outer < 2.5f) r_outer = 2.5f;
    if (thickness < 1.2f) thickness = 1.2f;
    float deg = (float)(now_ms % 800u) * 0.45f; /* Smooth 360 deg rotation every 800ms */
    gfx_ring_arc(g, cx, cy, r_outer, thickness, 0.0f, 360.0f, col, 45);
    gfx_ring_arc(g, cx, cy, r_outer, thickness, deg, 245.0f, col, 245);
}

void gfx_ios_switch(gfx_ctx_t *g, int x, int y, int w, int h, int on)
{
    gfx_ios_switch_busy(g, x, y, w, h, on, 0, 0);
}

void gfx_ios_switch_busy(gfx_ctx_t *g, int x, int y, int w, int h, int on, int busy, uint32_t now_ms)
{
    const gfx_theme_t *th = gfx_get_theme(g->active_theme);
    int rad = h / 2;
    gfx_col_t on_col = (g->active_theme < BUILTIN_THEME_CNT) ? RGB(59, 130, 246) : th->accent;
    gfx_col_t bg = on ? on_col : RGB(120, 132, 152);
    int ba = busy ? (on ? 195 : 110) : (on ? 248 : 88);
    gfx_round_rect(g, x, y, w, h, rad, bg, ba, RGB(255, 255, 255), on ? 28 : 22);
    float kr = (float)(h - 4) * 0.5f;
    float kx = on ? (float)(x + w) - kr - 2.0f : (float)x + kr + 2.0f;
    float ky = (float)y + (float)h * 0.5f;
    gfx_disc(g, kx, ky + 0.6f, kr, RGB(0, 0, 0), 45);
    gfx_disc(g, kx, ky, kr, RGB(255, 255, 255), 255);
    if (busy) {
        float sr = kr - 2.4f;
        if (sr < 3.6f) sr = 3.6f;
        gfx_col_t sc = on ? on_col : RGB(71, 85, 105);
        gfx_spinner(g, kx, ky, sr, 1.65f, now_ms, sc);
    }
}

void gfx_switch(gfx_ctx_t *g, int x, int y, int on, gfx_col_t on_col)
{
    (void)on_col;
    gfx_ios_switch(g, x, y, 40, 22, on);
}

void gfx_bar(gfx_ctx_t *g, int x, int y, int w, int h, int pct, gfx_col_t fg, gfx_col_t track_c, int track_a)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int r = h / 2;
    gfx_round_rect(g, x, y, w, h, r, track_c, track_a, 0, 0);
    int fw = (w * pct) / 100;
    if (fw > 0) {
        if (fw < h) fw = h;
        if (fw > w) fw = w;
        gfx_round_rect(g, x, y, fw, h, r, fg, 245, 0, 0);
    }
}

void gfx_qr(gfx_ctx_t *g, int x, int y, int box_px, const char *payload)
{
    uint8_t qrcode[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    uint8_t temp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    if (!qrcodegen_encodeText(payload ? payload : "WIFI:S:Mwrt_U60Pro;;",
                              temp, qrcode, qrcodegen_Ecc_MEDIUM,
                              1, 10, qrcodegen_Mask_AUTO, true)) {
        return;
    }
    int sz = qrcodegen_getSize(qrcode);
    int quiet = 2;
    int scale = box_px / (sz + quiet * 2);
    if (scale < 1) scale = 1;
    int total = (sz + quiet * 2) * scale;
    int ox = x + (box_px - total) / 2;
    int oy = y + (box_px - total) / 2;

    gfx_round_rect(g, x, y, box_px, box_px, 8, RGB(244, 246, 250), 252, RGB(255, 255, 255), 120);
    for (int qy = 0; qy < sz; qy++) {
        for (int qx = 0; qx < sz; qx++) {
            if (qrcodegen_getModule(qrcode, qx, qy)) {
                gfx_fill_rect(g, ox + (qx + quiet) * scale, oy + (qy + quiet) * scale,
                              scale, scale, RGB(12, 18, 30), 255);
            }
        }
    }
}

/* ---- Crisp Vector Icons ---- */
void gfx_status_signal(gfx_ctx_t *g, int x, int cy, int bars, gfx_col_t col)
{
    int bot = cy + 6;
    for (int i = 0; i < 4; i++) {
        int bh = 3 + i * 3; /* 3, 6, 9, 12 */
        int on = (i < bars);
        gfx_round_rect(g, x + i * 4, bot - bh, 3, bh, 1,
                       col, on ? 255 : 65, 0, 0);
    }
}

void gfx_status_data_arrows(gfx_ctx_t *g, int x, int cy, int wan_up, int ul_active, int dl_active, gfx_col_t col)
{
    /* Two vertically stacked crisp miniature triangles (7px wide, 10px tall, 2px gap):
     *   Top    ▲ (Upload)   : y = cy - 5 .. cy - 2
     *   Gap                 : y = cy - 1 .. cy
     *   Bottom ▼ (Download) : y = cy + 1 .. cy + 4 */
    int ua = !wan_up ? 58 : (ul_active ? 255 : 132);
    int da = !wan_up ? 58 : (dl_active ? 255 : 132);
    int cx = x + 3;

    /* Top ▲ (Upload) */
    for (int r = 0; r < 4; r++) {
        int ry = cy - 5 + r;
        gfx_fill_rect(g, cx - r, ry, r * 2 + 1, 1, col, ua);
        if (r < 3) {
            gfx_fill_rect(g, cx - r - 1, ry, 1, 1, col, (ua * 95) / 255);
            gfx_fill_rect(g, cx + r + 1, ry, 1, 1, col, (ua * 95) / 255);
        }
    }

    /* Bottom ▼ (Download) */
    for (int r = 0; r < 4; r++) {
        int span = 3 - r;
        int ry = cy + 1 + r;
        gfx_fill_rect(g, cx - span, ry, span * 2 + 1, 1, col, da);
        if (span < 3) {
            gfx_fill_rect(g, cx - span - 1, ry, 1, 1, col, (da * 95) / 255);
            gfx_fill_rect(g, cx + span + 1, ry, 1, 1, col, (da * 95) / 255);
        }
    }
}

void gfx_status_repeater(gfx_ctx_t *g, int x, int cy, int ok, gfx_col_t col, int is_light)
{
    float cx = (float)x + 7.5f;
    float fy = (float)cy;

    if (ok) {
        /* Enabled & Connected: crisp Wi-Fi radio arcs + emerald STA<->AP relay bridge */
        float ay = fy + 2.6f;
        gfx_col_t br_col = is_light ? RGB(5, 150, 105) : RGB(52, 211, 153);
        gfx_ring_arc(g, cx, ay, 8.2f, 1.45f, 314.0f, 92.0f, col, 250);
        gfx_ring_arc(g, cx, ay, 5.1f, 1.45f, 314.0f, 92.0f, col, 250);

        float by = fy + 3.8f;
        gfx_line_aa(g, cx - 3.4f, by, cx + 3.4f, by, 1.45f, br_col, 252);
        gfx_disc(g, cx - 3.6f, by, 1.45f, br_col, 255);
        gfx_disc(g, cx + 3.6f, by, 1.45f, br_col, 255);
    } else {
        /* Enabled & Connection Abnormal: amber Wi-Fi waves + unlinked node + crisp '!' badge */
        float wcx = (float)(x + 6);
        float ay  = fy + 2.6f;
        float by  = fy + 3.8f;
        float ex  = (float)(x + 13);
        gfx_col_t warn_arc = is_light ? RGB(217, 119, 6) : RGB(251, 191, 36);
        gfx_col_t halo     = is_light ? RGB(255, 255, 255) : RGB(15, 23, 42);
        gfx_col_t bang     = is_light ? RGB(220, 38, 38) : RGB(255, 107, 107);

        gfx_ring_arc(g, wcx, ay, 8.0f, 1.45f, 314.0f, 78.0f, warn_arc, 230);
        gfx_ring_arc(g, wcx, ay, 5.0f, 1.45f, 314.0f, 76.0f, warn_arc, 230);
        gfx_disc(g, wcx - 3.0f, by, 1.35f, warn_arc, 230);
        gfx_line_aa(g, wcx - 2.8f, by, wcx + 0.5f, by, 1.35f, warn_arc, 200);

        gfx_line_aa(g, ex, fy - 2.2f, ex, fy + 2.0f, 3.4f, halo, 195);
        gfx_disc(g, ex, fy + 4.5f, 2.0f, halo, 195);
        gfx_line_aa(g, ex, fy - 2.2f, ex, fy + 1.8f, 1.8f, bang, 255);
        gfx_disc(g, ex, fy + 4.5f, 1.15f, bang, 255);
    }
}

void gfx_status_hst(gfx_ctx_t *g, int x, int cy, gfx_col_t col, int is_light)
{
    /* Streamlined 15x10 high-speed bullet train silhouette (4x4 supersampled AA)
     * with pixel-aligned windows, Fuxing sky-blue waist stripe & crisp 1px rail track */
    gfx_col_t acc = is_light ? RGB(2, 132, 199) : RGB(56, 189, 248);
    for (int iy = -5; iy <= 5; iy++) {
        for (int ix = 0; ix < 16; ix++) {
            int body_cov = 0, acc_cov = 0, rail_cov = 0;
            for (int sy = 0; sy < 4; sy++) {
                float v = (float)iy + ((float)sy + 0.5f) * 0.25f;
                for (int sx = 0; sx < 4; sx++) {
                    float u = (float)ix + ((float)sx + 0.5f) * 0.25f;
                    int in_body = 0;
                    if (u >= 1.0f && u <= 15.2f && v >= -4.0f && v <= 3.0f) {
                        float vt;
                        if (u <= 7.0f) {
                            vt = -4.0f;
                        } else {
                            float t = (u - 7.0f) / 8.2f;
                            vt = -4.0f + 5.7f * (t * sqrtf(t));
                        }
                        float vb;
                        if (u <= 13.6f) {
                            vb = 3.0f;
                        } else {
                            float t = (u - 13.6f) / 1.6f;
                            vb = 3.0f - 1.3f * (t * t);
                        }
                        if (u < 2.2f && v < -2.8f) {
                            float du = u - 2.2f, dv = v + 2.8f;
                            in_body = (du * du + dv * dv <= 1.44f);
                        } else if (u < 2.2f && v > 1.8f) {
                            float du = u - 2.2f, dv = v - 1.8f;
                            in_body = (du * du + dv * dv <= 1.44f);
                        } else {
                            in_body = (v >= vt && v <= vb);
                        }
                    }
                    if (in_body) {
                        int in_win1 = (u >= 2.0f && u <= 7.0f && v >= -3.0f && v <= -1.0f);
                        float tw = (u > 7.0f) ? ((u - 7.0f) / 8.2f) : 0.0f;
                        float vtw = -4.0f + 5.7f * (tw * sqrtf(tw));
                        int in_win2 = (u >= 8.0f && u <= 12.2f && v >= (vtw + 1.0f) && v <= -0.8f);
                        if (!in_win1 && !in_win2) {
                            if (u >= 1.0f && u <= 14.4f && v >= 1.0f && v <= 2.0f)
                                acc_cov++;
                            else
                                body_cov++;
                        }
                    }
                    if (u >= 1.0f && u <= 15.0f && v >= 4.0f && v <= 5.0f)
                        rail_cov++;
                }
            }
            if (body_cov)
                blend_px(g, x + ix, cy + iy, col, (body_cov * 255) / 16);
            if (acc_cov)
                blend_px(g, x + ix, cy + iy, acc, (acc_cov * 255) / 16);
            if (rail_cov)
                blend_px(g, x + ix, cy + iy, acc, (rail_cov * 225) / 16);
        }
    }
}

void gfx_status_airplane(gfx_ctx_t *g, float cx, float cy, gfx_col_t col)
{
    gfx_line_aa(g, cx, cy - 5.6f, cx, cy + 5.2f, 2.0f, col, 250);
    gfx_line_aa(g, cx, cy - 2.0f, cx - 5.8f, cy + 1.1f, 1.8f, col, 248);
    gfx_line_aa(g, cx, cy - 2.0f, cx + 5.8f, cy + 1.1f, 1.8f, col, 248);
    gfx_line_aa(g, cx, cy - 0.8f, cx - 3.8f, cy + 1.0f, 1.4f, col, 240);
    gfx_line_aa(g, cx, cy - 0.8f, cx + 3.8f, cy + 1.0f, 1.4f, col, 240);
    gfx_line_aa(g, cx, cy + 3.4f, cx - 2.8f, cy + 5.3f, 1.5f, col, 245);
    gfx_line_aa(g, cx, cy + 3.4f, cx + 2.8f, cy + 5.3f, 1.5f, col, 245);
}

void gfx_sim_dots(gfx_ctx_t *g, int x, int cy, gfx_col_t col)
{
    /* Sleek 3x2 SIM/matrix dots like reference status bar */
    for (int r = 0; r < 2; r++) {
        for (int c = 0; c < 3; c++) {
            int dim = (r == 1 && c == 2);
            gfx_disc(g, (float)(x + c * 3.5f), (float)(cy - 2.0f + r * 4.0f),
                     1.05f, col, dim ? 85 : 235);
        }
    }
}

void gfx_status_battery(gfx_ctx_t *g, int x, int cy, int pct, int plugged, int charging, int is_light)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int bw = 23, bh = 12;
    int bx = x, by = cy - bh / 2;
    gfx_col_t brd = is_light ? RGB(30, 41, 59) : RGB(215, 224, 238);

    gfx_round_rect(g, bx, by, bw, bh, 3, RGB(0, 0, 0), 40, brd, 155);
    gfx_round_rect(g, bx + bw, cy - 2, 2, 4, 1, brd, 155, 0, 0);

    gfx_col_t fc = plugged ? RGB(72, 218, 226) : (pct <= 20 ? RGB(248, 113, 113) : (is_light ? RGB(16, 185, 129) : RGB(240, 246, 255)));
    int fw = ((bw - 4) * pct) / 100;
    if (fw < 2 && pct > 0) fw = 2;
    if (fw > 0) {
        gfx_round_rect(g, bx + 2, by + 2, fw, bh - 4, 2, fc, 245, 0, 0);
    }

    if (plugged) {
        /* Crisp miniature power-plug icon inside battery (matching reference!) */
        gfx_col_t ic = RGB(15, 32, 42);
        gfx_fill_rect(g, bx + 9, cy - 2, 4, 5, ic, 240);
        gfx_fill_rect(g, bx + 7, cy - 1, 2, 3, ic, 240);
        gfx_fill_rect(g, bx + 13, cy - 2, 3, 1, ic, 240);
        gfx_fill_rect(g, bx + 13, cy + 1, 3, 1, ic, 240);
    } else if (charging) {
        gfx_line_aa(g, (float)(bx + 12), (float)(cy - 3), (float)(bx + 9), (float)cy, 1.3f, RGB(15, 23, 42), 245);
        gfx_line_aa(g, (float)(bx + 9), (float)cy, (float)(bx + 13), (float)cy, 1.3f, RGB(15, 23, 42), 245);
        gfx_line_aa(g, (float)(bx + 13), (float)cy, (float)(bx + 10), (float)(cy + 3), 1.3f, RGB(15, 23, 42), 245);
    }
}

void gfx_chevron_right(gfx_ctx_t *g, float cx, float cy, float sz, gfx_col_t col, int alpha)
{
    gfx_line_aa(g, cx - sz * 0.45f, cy - sz, cx + sz * 0.55f, cy, 1.5f, col, alpha);
    gfx_line_aa(g, cx + sz * 0.55f, cy, cx - sz * 0.45f, cy + sz, 1.5f, col, alpha);
}

void gfx_chevron_up(gfx_ctx_t *g, float cx, float cy, float sz, gfx_col_t col, int alpha)
{
    gfx_line_aa(g, cx - sz, cy + sz * 0.4f, cx, cy - sz * 0.55f, 1.6f, col, alpha);
    gfx_line_aa(g, cx, cy - sz * 0.55f, cx + sz, cy + sz * 0.4f, 1.6f, col, alpha);
}

void gfx_icon_phone(gfx_ctx_t *g, int cx, int cy, gfx_col_t col)
{
    gfx_round_rect(g, cx - 5, cy - 8, 10, 16, 2, 0, 0, col, 235);
    gfx_line_aa(g, (float)(cx - 2), (float)(cy + 5), (float)(cx + 2), (float)(cy + 5), 1.3f, col, 220);
}

void gfx_icon_eye(gfx_ctx_t *g, int cx, int cy, int open, gfx_col_t col)
{
    gfx_ring_arc(g, (float)cx, (float)(cy + 4), 9.0f, 1.4f, 308.0f, 104.0f, col, 220);
    gfx_ring_arc(g, (float)cx, (float)(cy - 4), 9.0f, 1.4f, 128.0f, 104.0f, col, 220);
    gfx_disc(g, (float)cx, (float)cy, 2.2f, col, 230);
    if (!open) {
        gfx_line_aa(g, (float)(cx - 6), (float)(cy + 5), (float)(cx + 6), (float)(cy - 5), 1.5f, col, 235);
    }
}

void gfx_icon_backspace(gfx_ctx_t *g, float cx, float cy, gfx_col_t col, int alpha)
{
    /* Crisp iOS-style Backspace tag pentagon + centered 'x' cross */
    float x_tip = cx - 11.0f;
    float x_shl = cx - 4.6f;
    float x_r0  = cx + 9.0f;
    float x_r1  = cx + 10.6f;
    float y_top = cy - 7.2f;
    float y_bot = cy + 7.2f;
    float sw    = 1.75f;

    gfx_line_aa(g, x_tip, cy, x_shl, y_top, sw, col, alpha);
    gfx_line_aa(g, x_shl, y_top, x_r0, y_top, sw, col, alpha);
    gfx_line_aa(g, x_r0, y_top, x_r1, y_top + 1.6f, sw, col, alpha);
    gfx_line_aa(g, x_r1, y_top + 1.6f, x_r1, y_bot - 1.6f, sw, col, alpha);
    gfx_line_aa(g, x_r1, y_bot - 1.6f, x_r0, y_bot, sw, col, alpha);
    gfx_line_aa(g, x_r0, y_bot, x_shl, y_bot, sw, col, alpha);
    gfx_line_aa(g, x_shl, y_bot, x_tip, cy, sw, col, alpha);

    /* Seamless corner joins */
    gfx_disc(g, x_tip, cy, 0.85f, col, alpha);
    gfx_disc(g, x_shl, y_top, 0.85f, col, alpha);
    gfx_disc(g, x_shl, y_bot, 0.85f, col, alpha);

    /* Centered 'x' inside right body */
    float xc = cx + 2.8f;
    float d  = 3.0f;
    gfx_line_aa(g, xc - d, cy - d, xc + d, cy + d, 1.7f, col, alpha);
    gfx_line_aa(g, xc + d, cy - d, xc - d, cy + d, 1.7f, col, alpha);
}

void gfx_icon_badge(gfx_ctx_t *g, int x, int y, int sz, gfx_col_t bg, int icon_type)
{
    gfx_round_rect(g, x, y, sz, sz, 8, bg, 245, RGB(255, 255, 255), 35);
    float cx = (float)x + (float)sz * 0.5f;
    float cy = (float)y + (float)sz * 0.5f;
    gfx_col_t w = RGB(255, 255, 255);

    switch (icon_type) {
    case ICON_SUN:
        gfx_ring_arc(g, cx, cy, 4.4f, 1.6f, 0.0f, 360.0f, w, 250);
        for (int i = 0; i < 8; i++) {
            float a = (float)i * ((float)M_PI / 4.0f);
            gfx_line_aa(g, cx + cosf(a) * 6.0f, cy + sinf(a) * 6.0f,
                        cx + cosf(a) * 8.0f, cy + sinf(a) * 8.0f, 1.4f, w, 245);
        }
        break;
    case ICON_LEAF:
        gfx_disc(g, cx, cy, 5.2f, w, 240);
        gfx_line_aa(g, cx - 4.0f, cy + 4.0f, cx + 3.5f, cy - 3.5f, 1.6f, bg, 255);
        break;
    case ICON_BELL:
        gfx_disc(g, cx, cy - 1.5f, 4.8f, w, 245);
        gfx_fill_rect(g, (int)(cx - 5.0f), (int)(cy - 1.0f), 10, 5, w, 245);
        gfx_line_aa(g, cx - 6.2f, cy + 4.0f, cx + 6.2f, cy + 4.0f, 1.6f, w, 245);
        gfx_disc(g, cx, cy + 6.0f, 1.6f, w, 245);
        break;
    case ICON_CLOCK:
        gfx_ring_arc(g, cx, cy, 7.2f, 1.6f, 0.0f, 360.0f, w, 245);
        gfx_line_aa(g, cx, cy, cx, cy - 4.0f, 1.5f, w, 250);
        gfx_line_aa(g, cx, cy, cx + 3.2f, cy + 1.8f, 1.5f, w, 250);
        break;
    case ICON_CHIP:
        gfx_round_rect(g, (int)(cx - 5.0f), (int)(cy - 5.0f), 10, 10, 2, 0, 0, w, 240);
        for (int i = -3; i <= 3; i += 3) {
            gfx_line_aa(g, cx + (float)i, cy - 7.5f, cx + (float)i, cy - 5.2f, 1.3f, w, 235);
            gfx_line_aa(g, cx + (float)i, cy + 5.2f, cx + (float)i, cy + 7.5f, 1.3f, w, 235);
            gfx_line_aa(g, cx - 7.5f, cy + (float)i, cx - 5.2f, cy + (float)i, 1.3f, w, 235);
            gfx_line_aa(g, cx + 5.2f, cy + (float)i, cx + 7.5f, cy + (float)i, 1.3f, w, 235);
        }
        break;
    case ICON_TRASH: {
        int bx = (int)floorf(cx - 5.0f);
        int by = (int)floorf(cy - 3.0f);
        float bcx = (float)bx + 4.5f; /* Exact pixel-center of 10px-wide body [bx .. bx+9] */
        gfx_line_aa(g, bcx - 5.6f, (float)by - 1.6f, bcx + 5.6f, (float)by - 1.6f, 1.5f, w, 248);
        gfx_line_aa(g, bcx - 2.1f, (float)by - 3.3f, bcx + 2.1f, (float)by - 3.3f, 1.5f, w, 248);
        gfx_round_rect(g, bx, by, 10, 9, 2, 0, 0, w, 238);
        gfx_line_aa(g, bcx - 1.7f, (float)by + 2.2f, bcx - 1.7f, (float)by + 6.3f, 1.2f, w, 228);
        gfx_line_aa(g, bcx + 1.7f, (float)by + 2.2f, bcx + 1.7f, (float)by + 6.3f, 1.2f, w, 228);
        break;
    }
    case ICON_DATA:
        /* Left UP arrow + Right DOWN arrow (Cellular Data ⇅) */
        gfx_line_aa(g, cx - 3.2f, cy + 5.6f, cx - 3.2f, cy - 5.6f, 1.7f, w, 250);
        gfx_line_aa(g, cx - 6.0f, cy - 2.4f, cx - 3.2f, cy - 5.6f, 1.7f, w, 250);
        gfx_line_aa(g, cx - 0.4f, cy - 2.4f, cx - 3.2f, cy - 5.6f, 1.7f, w, 250);
        gfx_line_aa(g, cx + 3.2f, cy - 5.6f, cx + 3.2f, cy + 5.6f, 1.7f, w, 250);
        gfx_line_aa(g, cx + 0.4f, cy + 2.4f, cx + 3.2f, cy + 5.6f, 1.7f, w, 250);
        gfx_line_aa(g, cx + 6.0f, cy + 2.4f, cx + 3.2f, cy + 5.6f, 1.7f, w, 250);
        break;
    case ICON_TOOLS: {
        /* Crisp 2x2 Bento / Toolkit icon */
        int gx = (int)floorf(cx - 6.0f);
        int gy = (int)floorf(cy - 6.0f);
        gfx_round_rect(g, gx,     gy,     5, 5, 1, w, 245, 0, 0);
        gfx_round_rect(g, gx + 7, gy,     5, 5, 1, w, 245, 0, 0);
        gfx_round_rect(g, gx,     gy + 7, 5, 5, 1, w, 245, 0, 0);
        gfx_disc(g, (float)(gx + 9) + 0.5f, (float)(gy + 9) + 0.5f, 2.7f, w, 245);
        break;
    }
    case ICON_GEAR:
        gfx_ring_arc(g, cx, cy, 5.4f, 2.0f, 0.0f, 360.0f, w, 250);
        for (int i = 0; i < 6; i++) {
            float a = (float)i * ((float)M_PI / 3.0f);
            gfx_line_aa(g, cx + cosf(a) * 4.8f, cy + sinf(a) * 4.8f,
                        cx + cosf(a) * 7.5f, cy + sinf(a) * 7.5f, 2.2f, w, 248);
        }
        break;
    case ICON_AIRPLANE:
        /* Crisp symmetric upright jet silhouette */
        gfx_line_aa(g, cx, cy - 7.0f, cx, cy + 6.4f, 2.5f, w, 252);
        gfx_disc(g, cx, cy - 7.1f, 1.2f, w, 252);
        gfx_line_aa(g, cx, cy - 2.6f, cx - 7.5f, cy + 1.4f, 2.2f, w, 250);
        gfx_line_aa(g, cx, cy - 2.6f, cx + 7.5f, cy + 1.4f, 2.2f, w, 250);
        gfx_line_aa(g, cx, cy - 1.0f, cx - 5.0f, cy + 1.2f, 1.8f, w, 245);
        gfx_line_aa(g, cx, cy - 1.0f, cx + 5.0f, cy + 1.2f, 1.8f, w, 245);
        gfx_line_aa(g, cx, cy + 4.4f, cx - 3.6f, cy + 6.7f, 1.8f, w, 248);
        gfx_line_aa(g, cx, cy + 4.4f, cx + 3.6f, cy + 6.7f, 1.8f, w, 248);
        break;
    case ICON_REV_CHG: {
        /* Crisp upright battery + outward right power arrow (Reverse Charging / PowerBank) */
        int bx = (int)floorf(cx - 6.8f);
        int by = (int)floorf(cy - 5.0f);
        gfx_fill_rect(g, bx + 3, by - 2, 4, 2, w, 240);
        gfx_round_rect(g, bx, by, 10, 12, 2, 0, 0, w, 248);
        gfx_fill_rect(g, bx + 2, by + 3, 4, 6, w, 232);
        gfx_line_aa(g, cx + 1.0f, cy + 1.0f, cx + 7.2f, cy + 1.0f, 1.8f, w, 252);
        gfx_line_aa(g, cx + 4.3f, cy - 2.2f, cx + 7.2f, cy + 1.0f, 1.8f, w, 252);
        gfx_line_aa(g, cx + 4.3f, cy + 4.2f, cx + 7.2f, cy + 1.0f, 1.8f, w, 252);
        break;
    }
    case ICON_VOICEMAIL:
        /* Classic dual-reel voicemail tape icon (SF Symbol recordingtape) */
        gfx_ring_arc(g, cx - 4.7f, cy - 0.6f, 4.1f, 1.65f, 0.0f, 360.0f, w, 252);
        gfx_ring_arc(g, cx + 4.7f, cy - 0.6f, 4.1f, 1.65f, 0.0f, 360.0f, w, 252);
        gfx_line_aa(g, cx - 4.7f, cy + 2.7f, cx + 4.7f, cy + 2.7f, 1.65f, w, 252);
        break;
    case ICON_MISSED_CALL:
        /* Incoming V-bounce missed-call arrow + handset receiver cradle below */
        gfx_line_aa(g, cx + 5.6f, cy - 5.2f, cx - 0.2f, cy + 0.4f, 1.7f, w, 252);
        gfx_line_aa(g, cx - 0.2f, cy + 0.4f, cx - 5.6f, cy - 5.0f, 1.7f, w, 252);
        gfx_line_aa(g, cx - 5.6f, cy - 5.0f, cx - 1.9f, cy - 5.0f, 1.65f, w, 252);
        gfx_line_aa(g, cx - 5.6f, cy - 5.0f, cx - 5.6f, cy - 1.3f, 1.65f, w, 252);
        gfx_ring_arc(g, cx, cy + 12.2f, 9.0f, 2.0f, 318.0f, 84.0f, w, 248);
        gfx_disc(g, cx - 5.4f, cy + 6.3f, 1.7f, w, 248);
        gfx_disc(g, cx + 5.4f, cy + 6.3f, 1.7f, w, 248);
        break;
    case ICON_REPEATER:
        /* Crisp Wi-Fi waves + STA<->AP relay bridge nodes */
        gfx_ring_arc(g, cx, cy + 3.0f, 9.6f, 1.75f, 312.0f, 96.0f, w, 252);
        gfx_ring_arc(g, cx, cy + 3.0f, 6.0f, 1.75f, 312.0f, 96.0f, w, 252);
        gfx_line_aa(g, cx - 4.4f, cy + 4.4f, cx + 4.4f, cy + 4.4f, 1.75f, w, 252);
        gfx_disc(g, cx - 4.6f, cy + 4.4f, 1.85f, w, 255);
        gfx_disc(g, cx + 4.6f, cy + 4.4f, 1.85f, w, 255);
        break;
    }
}

void gfx_draw_ccc_cert(gfx_ctx_t *g, int x, int y, gfx_col_t col, int alpha)
{
    if (!g || alpha <= 0) return;
    if (alpha > 255) alpha = 255;
    int bx = x + g->ox;
    int by = y + g->oy;
    for (int ry = 0; ry < CCC_CERT_ICON_H; ry++) {
        int dy = by + ry;
        if (dy < g->clip_y0 || dy >= g->clip_y1) continue;
        const uint8_t *src = &k_ccc_cert_alpha[ry * CCC_CERT_ICON_W];
        for (int rx = 0; rx < CCC_CERT_ICON_W; rx++) {
            int sa = src[rx];
            if (!sa) continue;
            int dx = bx + rx;
            if (dx < g->clip_x0 || dx >= g->clip_x1) continue;
            blend_px(g, dx, dy, col, (sa * alpha + 127) / 255);
        }
    }
}

/* ---- Hit-box Registry ---- */
void gfx_hit_clear(gfx_ctx_t *g)
{
    g->hit_count = 0;
}

void gfx_hit_add(gfx_ctx_t *g, int x, int y, int w, int h, int action_id, int param)
{
    if (g->hit_count >= GFX_MAX_HITS) return;
    int sx = x + g->ox;
    int sy = y + g->oy;
    int x0 = sx < g->clip_x0 ? g->clip_x0 : sx;
    int y0 = sy < g->clip_y0 ? g->clip_y0 : sy;
    int x1 = (sx + w) > g->clip_x1 ? g->clip_x1 : (sx + w);
    int y1 = (sy + h) > g->clip_y1 ? g->clip_y1 : (sy + h);
    if (x1 <= x0 || y1 <= y0) return;

    gfx_hit_t *ht = &g->hits[g->hit_count++];
    ht->x = x0;
    ht->y = y0;
    ht->w = x1 - x0;
    ht->h = y1 - y0;
    ht->action_id = action_id;
    ht->param = param;
}

int gfx_hit_test(const gfx_ctx_t *g, int tx, int ty, int *out_param)
{
    for (int i = g->hit_count - 1; i >= 0; i--) {
        const gfx_hit_t *ht = &g->hits[i];
        if (tx >= ht->x && tx < ht->x + ht->w && ty >= ht->y && ty < ht->y + ht->h) {
            if (out_param) *out_param = ht->param;
            return ht->action_id;
        }
    }
    return 0;
}

/* ---- DRM Scanout Presentation & BMP Screenshot ---- */
void gfx_stage_fb(const gfx_ctx_t *g, drm_disp_t *disp)
{
    if (!g || !disp || !disp->fb) return;
    int W = disp->width < GFX_W ? disp->width : GFX_W;
    int H = disp->height < GFX_H ? disp->height : GFX_H;

#if DEVUI_ROTATE_180
    for (int y = 0; y < H; y++) {
        uint16_t *dst_row = disp->fb + (disp->height - 1 - y) * disp->pitch_px;
        const uint16_t *src_row = &g->buf[y * GFX_W];
        for (int x = 0; x < W; x++) {
            dst_row[disp->width - 1 - x] = src_row[x];
        }
    }
#else
    for (int y = 0; y < H; y++) {
        memcpy(disp->fb + y * disp->pitch_px, &g->buf[y * GFX_W], (size_t)W * 2);
    }
#endif
}

void gfx_present(const gfx_ctx_t *g, drm_disp_t *disp)
{
    static uint16_t s_prev_buf[GFX_W * GFX_H];
    static uint32_t s_prev_epoch = 0;
    static int      s_prev_w = 0, s_prev_h = 0;

    if (!g || !disp || !disp->fb) return;
    int W = disp->width < GFX_W ? disp->width : GFX_W;
    int H = disp->height < GFX_H ? disp->height : GFX_H;

    int same_surface = (disp->fb_epoch != 0 &&
                        disp->fb_epoch == s_prev_epoch &&
                        W == s_prev_w && H == s_prev_h);

    int dy0 = 0, dy1 = H - 1;
    if (same_surface) {
        int first = -1, last = -1;
        for (int y = 0; y < H; y++) {
            if (memcmp(&s_prev_buf[y * GFX_W], &g->buf[y * GFX_W], (size_t)W * 2) != 0) {
                if (first < 0) first = y;
                last = y;
            }
        }
        /* Dirty-frame comparison in cached RAM: skip uncached CMA memcpy + QPIC SPS BAM DMA
         * + icc_set_bw bus vote when frame is identical! */
        if (first < 0)
            return;
        dy0 = first;
        dy1 = last;
    }

    for (int y = dy0; y <= dy1; y++) {
        memcpy(&s_prev_buf[y * GFX_W], &g->buf[y * GFX_W], (size_t)W * 2);
    }
    s_prev_epoch = disp->fb_epoch ? disp->fb_epoch : 1u;
    s_prev_w = W;
    s_prev_h = H;

#if DEVUI_ROTATE_180
    for (int y = dy0; y <= dy1; y++) {
        uint16_t *dst_row = disp->fb + (disp->height - 1 - y) * disp->pitch_px;
        const uint16_t *src_row = &g->buf[y * GFX_W];
        for (int x = 0; x < W; x++) {
            dst_row[disp->width - 1 - x] = src_row[x];
        }
    }
    int fy0 = disp->height - 1 - dy1;
    int fy1 = disp->height - 1 - dy0;
#else
    for (int y = dy0; y <= dy1; y++) {
        memcpy(disp->fb + y * disp->pitch_px, &g->buf[y * GFX_W], (size_t)W * 2);
    }
    int fy0 = dy0;
    int fy1 = dy1;
#endif
    fy0 &= ~1;
    fy1 |= 1;
    if (fy0 < 0) fy0 = 0;
    if (fy1 >= disp->height) fy1 = disp->height - 1;
    drm_disp_dirty(disp, 0, fy0, disp->width - 1, fy1);
}

int gfx_dump_bmp(const gfx_ctx_t *g, const char *path)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    uint32_t row_bytes = GFX_W * 3;
    uint32_t img_sz = row_bytes * GFX_H;
    uint32_t file_sz = 54 + img_sz;
    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = file_sz & 0xff; hdr[3] = (file_sz >> 8) & 0xff; hdr[4] = (file_sz >> 16) & 0xff; hdr[5] = (file_sz >> 24) & 0xff;
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = GFX_W & 0xff; hdr[19] = (GFX_W >> 8) & 0xff;
    hdr[22] = GFX_H & 0xff; hdr[23] = (GFX_H >> 8) & 0xff;
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, fp);

    uint8_t row[GFX_W * 3];
    for (int y = GFX_H - 1; y >= 0; y--) {
        for (int x = 0; x < GFX_W; x++) {
            uint16_t px = g->buf[y * GFX_W + x];
            row[x * 3 + 2] = (uint8_t)(((px >> 11) & 0x1f) * 255 / 31);
            row[x * 3 + 1] = (uint8_t)(((px >> 5) & 0x3f) * 255 / 63);
            row[x * 3 + 0] = (uint8_t)((px & 0x1f) * 255 / 31);
        }
        fwrite(row, 1, sizeof(row), fp);
    }
    fclose(fp);
    return 0;
}
