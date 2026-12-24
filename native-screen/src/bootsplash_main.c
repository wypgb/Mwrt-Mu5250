/*
 * bootsplash_main.c - Early-Boot 60 FPS Native DRM Vector Splash & Off-Mode Charger UI
 *
 * Modes:
 *   1. Default (`u60-bootsplash`):
 *      Launched at S03 (~3.5s) when booting OpenWrt. Smoothly fades in from black,
 *      renders the luminous OpenWrt vector emblem, live stage status ("初始化基带" ->
 *      "加载 WIFI 驱动" -> "启动服务") with progress bar, and 6 wave chaser dots until
 *      u60-screen-ui takes over /dev/dri/card0 seamlessly.
 *
 *   2. Off-Mode Battery Charger (`u60-bootsplash --charger`):
 *      Launched at S03 (~3.5s) when VBUS wakes the SoC from power-off (or when
 *      powering off with USB plugged in). Immediately replaces ABL's empty battery
 *      icon with an animated electric-blue charging battery, live battery %, and
 *      charging status without starting Stock OS, Wi-Fi, or OpenWrt procd:
 *        - Auto-sleeps backlight after 15s (0% CPU poll); short-press Power or
 *          screen tap wakes the charging animation for 15s.
 *        - Unplugging USB cleanly powers off the PMIC within ~1.5s.
 *        - Holding Power (>= 1.2s) seamlessly transitions into the OpenWrt boot
 *          splash and signals launch-custom.sh to complete OpenWrt boot in ~8s!
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "gfx.h"
#include "drm_disp.h"
#include "backlight.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_handoff = 0;

static void on_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_handoff_sig(int sig)
{
    (void)sig;
    g_handoff = 1;
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static gfx_col_t lerp_rgb(gfx_col_t a, gfx_col_t b, float t)
{
    if (t <= 0.0f) return a;
    if (t >= 1.0f) return b;
    int ar = (int)((a >> 16) & 0xff), ag = (int)((a >> 8) & 0xff), ab = (int)(a & 0xff);
    int br = (int)((b >> 16) & 0xff), bg = (int)((b >> 8) & 0xff), bb = (int)(b & 0xff);
    int r = ar + (int)((float)(br - ar) * t + 0.5f);
    int g = ag + (int)((float)(bg - ag) * t + 0.5f);
    int bl = ab + (int)((float)(bb - ab) * t + 0.5f);
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (bl < 0) bl = 0; else if (bl > 255) bl = 255;
    return RGB(r, g, bl);
}

/* --- Small sysfs / file helpers --- */

static int dir_exists(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
}

static int read_first_line(const char *path, char *buf, size_t sz)
{
    if (!buf || sz == 0) return -1;
    buf[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\r' || buf[i] == '\n') {
            buf[i] = '\0';
            break;
        }
    }
    return 0;
}

static long read_sys_long(const char *path, long def_val)
{
    char buf[64];
    if (read_first_line(path, buf, sizeof(buf)) < 0)
        return def_val;
    char *p = buf;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return def_val;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    return (end != p) ? v : def_val;
}

static void write_str_file(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    size_t len = strlen(s);
    ssize_t wr = write(fd, s, len);
    (void)wr;
    close(fd);
}

static int read_saved_brightness_pct(void)
{
    int saved_pct = 60;
    FILE *scf = fopen("/data/openwrt-custom/state/screen.conf", "r");
    if (scf) {
        char sln[96];
        while (fgets(sln, sizeof(sln), scf)) {
            int v = 0;
            if (sscanf(sln, "brightness=%d", &v) == 1 && v >= 5 && v <= 100) {
                saved_pct = v;
                break;
            }
        }
        fclose(scf);
    }
    return saved_pct;
}

/* --- Evdev Power-Key & Touchscreen Wake/Hold Reader for Off-Mode Charger --- */

struct raw_kev {
    unsigned long sec;
    unsigned long usec;
    uint16_t type;
    uint16_t code;
    int32_t  value;
};

#define EV_KEY_      0x01
#define EV_ABS_      0x03
#define KEY_POWER_   116
#define BTN_TOUCH_   0x14a
#define ABS_MT_POS_X 0x35
#define EVIOCGBIT_B(ev, len) _IOC(_IOC_READ, 'E', 0x20 + (ev), len)

static int bit_is_set(const unsigned long *arr, int bit)
{
    return (int)((arr[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long)))) & 1UL);
}

static void scan_input_devices(int *io_kfd, int *io_tfd)
{
    if (*io_kfd >= 0 && *io_tfd >= 0)
        return;
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;
    struct dirent *de;
    char path[288];
    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0)
            continue;
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;

        unsigned long ev_bits[(EV_ABS_ / (8 * sizeof(long))) + 1];
        memset(ev_bits, 0, sizeof(ev_bits));
        if (ioctl(fd, EVIOCGBIT_B(0, sizeof(ev_bits)), ev_bits) < 0) {
            close(fd);
            continue;
        }

        if (bit_is_set(ev_bits, EV_ABS_)) {
            unsigned long abs_bits[(ABS_MT_POS_X / (8 * sizeof(long))) + 2];
            memset(abs_bits, 0, sizeof(abs_bits));
            if (*io_tfd < 0 &&
                ioctl(fd, EVIOCGBIT_B(EV_ABS_, sizeof(abs_bits)), abs_bits) >= 0 &&
                bit_is_set(abs_bits, ABS_MT_POS_X)) {
                *io_tfd = fd;
                continue;
            }
        } else {
            unsigned long key_bits[(KEY_POWER_ / (8 * sizeof(long))) + 2];
            memset(key_bits, 0, sizeof(key_bits));
            if (*io_kfd < 0 &&
                ioctl(fd, EVIOCGBIT_B(EV_KEY_, sizeof(key_bits)), key_bits) >= 0 &&
                bit_is_set(key_bits, KEY_POWER_)) {
                *io_kfd = fd;
                continue;
            }
        }
        close(fd);
    }
    closedir(dir);
}

/* --- Boot Splash Renderer --- */

static const char *stage_default_label(int st)
{
    switch (st) {
    case 0:  return "初始化系统环境";
    case 1:  return "初始化基带";
    case 2:  return "加载 Wi-Fi 7 驱动";
    case 3:  return "启动核心网络服务";
    default: return "正在进入桌面";
    }
}

static void read_boot_stage(int *out_stage, char *out_label, size_t label_sz)
{
    static const char *const paths[] = {
        "/proc/1/root/tmp/.u60-boot-stage",
        "/tmp/.u60-boot-stage",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        char buf[128];
        if (read_first_line(paths[i], buf, sizeof(buf)) < 0)
            continue;
        int st = atoi(buf);
        if (st < 0) st = 0;
        if (st > 4) st = 4;
        *out_stage = st;
        char *bar = strchr(buf, '|');
        if (bar && bar[1] != '\0')
            snprintf(out_label, label_sz, "%s", bar + 1);
        else
            snprintf(out_label, label_sz, "%s", stage_default_label(st));
        return;
    }
}

static void render_bootsplash_frame(gfx_ctx_t *g,
                                    uint32_t elapsed_ms,
                                    float progress_pct,
                                    const char *stage_label,
                                    float label_fade)
{
    static uint16_t s_steady_bg[GFX_W * GFX_H];
    static int      s_steady_bg_ready = 0;

    gfx_begin(g);

    float fade = (elapsed_ms >= 380U) ? 1.0f : ((float)elapsed_ms / 380.0f);
    fade = fade * fade * (3.0f - 2.0f * fade);

    float t_sec = (float)elapsed_ms * 0.001f;
    float breath = 0.5f + 0.5f * sinf(t_sec * 2.3f);

    if (fade >= 0.999f) {
        if (!s_steady_bg_ready) {
            gfx_clear_gradient(g, RGB(3, 8, 20), RGB(6, 15, 34));
            gfx_text_vcenter(g, FONT_UI_BOLD, 26, 160, 218,
                             "Mwrt", RGB(248, 250, 252), 252, ALIGN_CENTER);
            gfx_text_vcenter(g, FONT_UI, 12, 160, 246,
                             "U60 Pro  ·  5G VoNR  ·  Wi-Fi 7",
                             RGB(100, 116, 139), 228, ALIGN_CENTER);
            memcpy(s_steady_bg, g->buf, sizeof(s_steady_bg));
            s_steady_bg_ready = 1;
        } else {
            memcpy(g->buf, s_steady_bg, sizeof(s_steady_bg));
        }
    } else {
        gfx_col_t top_c = lerp_rgb(RGB(0, 0, 0), RGB(3, 8, 20), fade);
        gfx_col_t bot_c = lerp_rgb(RGB(0, 0, 0), RGB(6, 15, 34), fade);
        gfx_clear_gradient(g, top_c, bot_c);
        gfx_text_vcenter(g, FONT_UI_BOLD, 26, 160, 218,
                         "Mwrt", RGB(248, 250, 252), (int)(252.0f * fade), ALIGN_CENTER);
        gfx_text_vcenter(g, FONT_UI, 12, 160, 246,
                         "U60 Pro  ·  5G VoNR  ·  Wi-Fi 7",
                         RGB(100, 116, 139), (int)(228.0f * fade), ALIGN_CENTER);
    }

    const float cx = 160.0f;
    const float cy = 146.0f;

    int aura_a1 = (int)((14.0f + 10.0f * breath) * fade);
    int aura_a2 = (int)((22.0f + 14.0f * breath) * fade);
    gfx_disc(g, cx, cy, 66.0f + 3.0f * breath, RGB(14, 165, 233), aura_a1);
    gfx_disc(g, cx, cy, 50.0f + 2.0f * breath, RGB(56, 189, 248), aura_a2);

    gfx_disc(g, cx, cy, 38.0f, RGB(8, 18, 38), (int)(235.0f * fade));
    gfx_ring_arc(g, cx, cy, 39.5f, 2.2f, 0.0f, 360.0f, RGB(30, 58, 95), (int)(110.0f * fade));

    float orbit_deg = fmodf(t_sec * 116.0f, 360.0f);
    gfx_ring_arc(g, cx, cy, 39.8f, 2.6f, orbit_deg, 105.0f,
                 RGB(56, 189, 248), (int)(235.0f * fade));
    gfx_ring_arc(g, cx, cy, 39.8f, 2.2f, fmodf(orbit_deg + 180.0f, 360.0f), 72.0f,
                 RGB(129, 140, 248), (int)(165.0f * fade));

    gfx_ring_arc(g, cx, cy + 3.0f, 15.5f, 2.6f, 44.0f, 272.0f,
                 RGB(224, 242, 254), (int)(245.0f * fade));
    int wave_a1 = (int)((185.0f + 70.0f * sinf(t_sec * 3.6f)) * fade);
    int wave_a2 = (int)((185.0f + 70.0f * sinf(t_sec * 3.6f - 0.9f)) * fade);
    gfx_ring_arc(g, cx, cy + 4.0f, 11.2f, 2.2f, 322.0f, 76.0f,
                 RGB(56, 189, 248), wave_a1);
    gfx_ring_arc(g, cx, cy + 4.0f, 18.8f, 2.2f, 326.0f, 68.0f,
                 RGB(125, 211, 252), wave_a2);
    gfx_disc(g, cx, cy + 4.5f, 2.8f, RGB(240, 249, 255), (int)(250.0f * fade));

    int lbl_alpha = (int)(230.0f * fade * label_fade);
    if (lbl_alpha > 0 && stage_label && stage_label[0]) {
        gfx_text_vcenter(g, FONT_UI, 14, 160, 354,
                         stage_label, RGB(203, 213, 225), lbl_alpha, ALIGN_CENTER);
    }

    const int bar_x = 68, bar_y = 376, bar_w = 184, bar_h = 4;
    gfx_round_rect(g, bar_x, bar_y, bar_w, bar_h, 2,
                   RGB(19, 34, 58), (int)(210.0f * fade), 0, 0);

    if (progress_pct < 2.0f) progress_pct = 2.0f;
    if (progress_pct > 100.0f) progress_pct = 100.0f;
    int fill_w = (int)((float)bar_w * (progress_pct / 100.0f) + 0.5f);
    if (fill_w < 6) fill_w = 6;
    if (fill_w > bar_w) fill_w = bar_w;

    gfx_round_rect(g, bar_x, bar_y, fill_w, bar_h, 2,
                   RGB(56, 189, 248), (int)(240.0f * fade), 0, 0);
    float tip_x = (float)(bar_x + fill_w - 2);
    float tip_y = (float)bar_y + 2.0f;
    gfx_disc(g, tip_x, tip_y, 5.5f, RGB(56, 189, 248), (int)(65.0f * fade));
    gfx_disc(g, tip_x, tip_y, 2.0f, RGB(240, 249, 255), (int)(220.0f * fade));

    const float dot_y = 434.0f;
    const float dot_gap = 13.0f;
    float cycle = fmodf(t_sec / 1.28f, 1.0f);
    float head = -0.8f + cycle * 7.6f;

    for (int i = 0; i < 6; i++) {
        float dx = 160.0f + ((float)i - 2.5f) * dot_gap;
        float dist = head - (float)i;
        float intensity = 0.0f;

        if (dist >= -0.85f && dist < 0.0f) {
            float u = 1.0f + (dist / 0.85f);
            intensity = u * u;
        } else if (dist >= 0.0f && dist <= 2.35f) {
            float u = 1.0f - (dist / 2.35f);
            intensity = u * u;
        }

        float base_pulse = 0.5f + 0.5f * sinf(t_sec * 3.0f - (float)i * 0.55f);
        float radius = 2.15f + 1.45f * intensity;

        if (intensity > 0.15f) {
            gfx_disc(g, dx, dot_y, radius + 2.8f, RGB(56, 189, 248),
                     (int)(46.0f * intensity * fade));
        }

        gfx_col_t rest_col = lerp_rgb(RGB(38, 54, 78), RGB(56, 78, 110), base_pulse);
        gfx_col_t peak_col = (intensity > 0.72f)
            ? lerp_rgb(RGB(56, 189, 248), RGB(240, 249, 255), (intensity - 0.72f) / 0.28f)
            : lerp_rgb(rest_col, RGB(56, 189, 248), intensity / 0.72f);

        int dot_alpha = (int)((115.0f + 140.0f * intensity) * fade);
        if (dot_alpha > 255) dot_alpha = 255;
        gfx_disc(g, dx, dot_y, radius, peak_col, dot_alpha);
    }
}

/* --- Off-Mode Battery Charging Telemetry & Blue Battery Animator --- */

typedef struct {
    int   pct;
    int   is_full;
    int   fast_charge;
    int   fg_ready;
    int   vbus_present;
    float power_w;
} charger_hw_t;

static int read_cached_battery_pct(void)
{
    long saved = read_sys_long("/data/openwrt-custom/state/last_battery_pct", -1);
    if (saved >= 1 && saved <= 100)
        return (int)saved;

    static const char *const cpaths[] = {
        "/cache/battery_percent",
        "/proc/1/root/cache/battery_percent",
        NULL
    };
    for (int i = 0; cpaths[i]; i++) {
        char buf[64];
        if (read_first_line(cpaths[i], buf, sizeof(buf)) == 0) {
            int v = atoi(buf);
            if (v >= 1 && v <= 100)
                return v;
        }
    }
    return 80;
}

static void poll_charger_hw(charger_hw_t *hw, int fallback_pct)
{
    int chg_dir = dir_exists("/sys/class/power/zte_power/charger_zte");
    long raw_cap = read_sys_long("/sys/class/power_supply/battery/capacity", -1);
    if (raw_cap < 0)
        raw_cap = read_sys_long("/sys/class/power/zte_power/capacity", -1);

    if (raw_cap > 0 && raw_cap <= 100) {
        hw->pct = (int)raw_cap;
        hw->fg_ready = 1;
    } else if (chg_dir && raw_cap == 0) {
        long vbat_mv = read_sys_long("/sys/class/power/zte_power/battery_zte/voltage_now_mbb", 0);
        if (vbat_mv >= 3650 && fallback_pct > 0)
            hw->pct = fallback_pct;
        else
            hw->pct = 0;
        hw->fg_ready = chg_dir;
    } else {
        hw->pct = fallback_pct;
        hw->fg_ready = 0;
    }

    char st_buf[32];
    int status_full = 0;
    if (read_first_line("/sys/class/power_supply/battery/status", st_buf, sizeof(st_buf)) == 0) {
        if (strstr(st_buf, "Full") != NULL)
            status_full = 1;
    }
    long zte_st = read_sys_long("/sys/class/power/zte_power/event_charge_status", 0);
    if (zte_st == 4 && hw->pct >= 100)
        status_full = 1;
    hw->is_full = (hw->pct >= 100 && status_full) ? 1 : 0;

    long vnow_uv = read_sys_long("/sys/class/power_supply/usb/voltage_now", 0);
    long inow_ua = read_sys_long("/sys/class/power_supply/usb/current_now", 0);
    if (inow_ua < 0) inow_ua = -inow_ua;
    hw->power_w = ((float)(vnow_uv / 1000L) * (float)(inow_ua / 1000L)) * 0.000001f;
    long chg_type = read_sys_long("/sys/class/power/zte_power/event_charger_type", 0);
    hw->fast_charge = (vnow_uv >= 6500000L || hw->power_w >= 9.5f || chg_type == 9) ? 1 : 0;

    if (!chg_dir) {
        hw->vbus_present = 1;
    } else {
        long cc = read_sys_long("/sys/class/power/zte_power/event_charger_connected", 0);
        long pm = read_sys_long("/sys/class/power/zte_power/charger_zte/present_mbb", 0);
        long uo = read_sys_long("/sys/class/power_supply/usb/online", 0);
        hw->vbus_present = (cc > 0 || pm > 0 || uo > 0 || vnow_uv >= 4000000L) ? 1 : 0;
    }
}

/* Scanline-filled crisp lightning bolt centered at (cx, cy) */
static void draw_lightning_bolt(gfx_ctx_t *g, float cx, float cy, float scale,
                                gfx_col_t col, int alpha)
{
    /* Upper triangle: top-right (cx+4, cy-22) -> mid-left (cx-13, cy+2) -> inner-right (cx+2, cy+2)
     * Lower triangle: inner-left (cx-2, cy-2) -> mid-right (cx+13, cy-2) -> bot-left (cx-4, cy+22) */
    int y_top = (int)floorf(cy - 22.0f * scale);
    int y_mid = (int)roundf(cy + 1.0f * scale);
    int y_bot = (int)ceilf(cy + 22.0f * scale);

    for (int y = y_top; y <= y_mid; y++) {
        float t = (float)(y - y_top) / (float)((y_mid - y_top) > 0 ? (y_mid - y_top) : 1);
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        float xl = (cx + 4.5f * scale) + t * (-17.5f * scale);
        float xr = (cx + 4.5f * scale) + t * (-2.0f * scale);
        int ix0 = (int)roundf(xl);
        int iw = (int)roundf(xr) - ix0 + 1;
        if (iw > 0)
            gfx_fill_rect(g, ix0, y, iw, 1, col, alpha);
    }

    int y_m2 = (int)roundf(cy - 2.0f * scale);
    for (int y = y_m2; y <= y_bot; y++) {
        float t = (float)(y - y_m2) / (float)((y_bot - y_m2) > 0 ? (y_bot - y_m2) : 1);
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        float xl = (cx - 2.5f * scale) + t * (-2.0f * scale);
        float xr = (cx + 13.0f * scale) + t * (-17.5f * scale);
        int ix0 = (int)roundf(xl);
        int iw = (int)roundf(xr) - ix0 + 1;
        if (iw > 0)
            gfx_fill_rect(g, ix0, y, iw, 1, col, alpha);
    }
}

static void render_charger_frame(gfx_ctx_t *g,
                                 uint32_t elapsed_ms,
                                 const charger_hw_t *hw,
                                 float hold_ratio)
{
    gfx_begin(g);

    float fade = (elapsed_ms >= 320U) ? 1.0f : ((float)elapsed_ms / 320.0f);
    fade = fade * fade * (3.0f - 2.0f * fade);
    float t_sec = (float)elapsed_ms * 0.001f;
    float breath = 0.5f + 0.5f * sinf(t_sec * 2.4f);

    /* Pure black backdrop matching bootloader & bezel */
    gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(0, 0, 0), 255);

    int pct = hw->pct;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    /* Ambient electric-blue aura behind battery */
    const float bcx = 160.0f;
    const float bcy = 172.0f;
    gfx_disc(g, bcx, bcy, 92.0f + 4.0f * breath, RGB(14, 116, 214), (int)((18.0f + 10.0f * breath) * fade));
    gfx_disc(g, bcx, bcy, 68.0f + 3.0f * breath, RGB(56, 189, 248), (int)((24.0f + 12.0f * breath) * fade));

    /* Battery geometry (upright centered rounded capsule battery) */
    const int bx = 106, by = 82, bw = 108, bh = 180, brad = 22;
    /* Top positive terminal cap */
    gfx_round_rect(g, 140, 70, 40, 9, 4,
                   RGB(56, 189, 248), (int)(215.0f * fade), 0, 0);

    /* Outer blue battery shell */
    gfx_round_rect(g, bx, by, bw, bh, brad,
                   RGB(5, 14, 30), (int)(245.0f * fade),
                   RGB(56, 189, 248), (int)(225.0f * fade));
    /* Crisp inner rim highlight */
    gfx_round_rect(g, bx + 2, by + 2, bw - 4, bh - 4, brad - 2,
                   RGB(5, 14, 30), (int)(250.0f * fade),
                   RGB(29, 78, 216), (int)(120.0f * fade));

    /* Inner liquid charge chamber */
    const int ix = bx + 6, iy = by + 6, iw = bw - 12, ih = bh - 12;
    int base_fill_h = (ih * pct + 50) / 100;
    if (pct > 0 && base_fill_h < 12)
        base_fill_h = 12;

    /* Animated charge pulse adds a subtle upward tide when actively charging */
    float anim_cycle = fmodf(t_sec * 0.62f, 1.0f);
    int fill_top = iy + ih - base_fill_h;

    gfx_set_clip(g, ix, iy, iw, ih);

    if (base_fill_h > 0) {
        /* Smooth vertical blue gradient fill from deep cobalt to bright cyan-blue */
        for (int row = fill_top; row < iy + ih; row++) {
            float v = (float)(row - fill_top) / (float)(base_fill_h > 1 ? (base_fill_h - 1) : 1);
            gfx_col_t rc = lerp_rgb(RGB(56, 189, 248), RGB(29, 78, 216), v);
            /* Subtle wave modulation along the liquid surface */
            int draw_row = 1;
            if (!hw->is_full && (row - fill_top) < 7) {
                /* Render column-by-column sine wave only across the top 7px crest */
                for (int x = ix; x < ix + iw; x++) {
                    float wx = (float)(x - ix) * 0.085f;
                    float w1 = 2.6f * sinf(wx + t_sec * 4.4f);
                    float w2 = 1.4f * cosf(wx * 1.6f - t_sec * 3.1f);
                    float surf_y = (float)fill_top + 3.0f + w1 + w2;
                    if ((float)row >= surf_y) {
                        gfx_col_t wc = ((float)row - surf_y < 2.2f) ? RGB(125, 211, 252) : rc;
                        gfx_fill_rect(g, x, row, 1, 1, wc, (int)(242.0f * fade));
                    }
                }
                draw_row = 0;
            }
            if (draw_row) {
                gfx_fill_rect(g, ix, row, iw, 1, rc, (int)(238.0f * fade));
            }
        }
    }

    /* Animated rising blue energy sweep & micro-bubbles while charging */
    if (!hw->is_full) {
        float sweep_y = (float)(iy + ih) - anim_cycle * (float)(ih + 28) + 14.0f;
        for (int dy = -12; dy <= 12; dy++) {
            int sy = (int)roundf(sweep_y) + dy;
            if (sy < iy || sy >= iy + ih) continue;
            float u = 1.0f - fabsf((float)dy) / 13.0f;
            int sa = (int)(58.0f * u * u * fade);
            if (sa > 0)
                gfx_fill_rect(g, ix, sy, iw, 1, RGB(125, 211, 252), sa);
        }

        /* 5 rising luminous charge bubbles */
        static const float bx_off[5] = { -26.0f, -11.0f, 3.0f, 16.0f, 28.0f };
        static const float b_spd[5]  = {  0.52f,  0.68f, 0.46f, 0.61f, 0.55f };
        static const float b_phs[5]  = {  0.10f,  0.47f, 0.78f, 0.25f, 0.63f };
        static const float b_rad[5]  = {  2.6f,   3.4f,  2.2f,  3.1f,  2.5f  };
        for (int b = 0; b < 5; b++) {
            float prog = fmodf(t_sec * b_spd[b] + b_phs[b], 1.0f);
            float py = (float)(iy + ih - 4) - prog * (float)(ih - 12);
            float px = bcx + bx_off[b] + 3.5f * sinf(prog * 6.28f + (float)b);
            float env = sinf(prog * 3.14159f);
            int ba = (int)(165.0f * env * fade);
            if (ba > 8)
                gfx_disc(g, px, py, b_rad[b], RGB(186, 230, 253), ba);
        }
    }

    /* Inner rounded corner mask cleanup so top/bottom corners stay crisp */
    gfx_reset_clip(g);
    gfx_round_rect(g, bx, by, bw, bh, brad, 0, 0, RGB(56, 189, 248), (int)(230.0f * fade));

    /* Central glowing lightning bolt inside battery */
    float bolt_pulse = 0.75f + 0.25f * sinf(t_sec * 3.8f);
    gfx_disc(g, bcx, bcy, 24.0f, RGB(8, 24, 52), (int)(135.0f * fade));
    gfx_disc(g, bcx, bcy, 19.0f, RGB(56, 189, 248), (int)(38.0f * bolt_pulse * fade));
    draw_lightning_bolt(g, bcx, bcy, 0.92f, RGB(240, 249, 255), (int)(248.0f * fade));

    /* Large crisp battery percentage readout */
    char pct_s[16];
    snprintf(pct_s, sizeof(pct_s), "%d", pct);
    gfx_val_unit(g, 160, 326,
                 pct_s, 44, RGB(248, 250, 252),
                 3,
                 "%", 20, RGB(148, 163, 184),
                 ALIGN_CENTER);

    /* Animated charging status subtitle */
    int dots = ((int)(t_sec * 2.2f)) % 4;
    const char *dots_s = (dots == 0) ? "" : ((dots == 1) ? "." : ((dots == 2) ? ".." : "..."));
    char st_line[64];
    gfx_col_t st_col = RGB(56, 189, 248);
    if (hw->is_full) {
        snprintf(st_line, sizeof(st_line), "已充满");
        st_col = RGB(52, 211, 153);
    } else if (hw->fast_charge) {
        snprintf(st_line, sizeof(st_line), "快速充电中%s", dots_s);
    } else {
        snprintf(st_line, sizeof(st_line), "正在充电%s", dots_s);
    }
    gfx_text_vcenter(g, FONT_UI_BOLD, 15, 160, 366,
                     st_line, st_col, (int)(240.0f * fade), ALIGN_CENTER);

    /* Bottom power-key hold progress OR subtle power-on hint */
    if (hold_ratio > 0.02f) {
        if (hold_ratio > 1.0f) hold_ratio = 1.0f;
        gfx_text_vcenter(g, FONT_UI, 12, 160, 408,
                         "继续按住开机...", RGB(186, 230, 253), 240, ALIGN_CENTER);
        const int hx = 84, hy = 426, hw_px = 152, hh = 5;
        gfx_round_rect(g, hx, hy, hw_px, hh, 2, RGB(19, 34, 58), 220, 0, 0);
        int hfill = (int)((float)hw_px * hold_ratio + 0.5f);
        if (hfill < 6) hfill = 6;
        gfx_round_rect(g, hx, hy, hfill, hh, 2, RGB(56, 189, 248), 245, 0, 0);
    } else {
        gfx_text_vcenter(g, FONT_UI, 12, 160, 416,
                         "长按电源键开机", RGB(100, 116, 139), (int)(200.0f * fade), ALIGN_CENTER);
    }
}

static void trigger_clean_charger_poweroff(drm_disp_t *disp)
{
    write_str_file("/tmp/.u60-charger-poweroff", "1\n");
    backlight_set(0);
    if (disp)
        drm_disp_blank(disp);
    write_str_file("/sys/class/power/zte_power/battery_zte/scene_record", "1");
    write_str_file("/sys/class/power/zte_power/battery_zte/lcm_record", "1");
    sync();
    if (access("/proc/zte_poweroff", F_OK) == 0) {
        write_str_file("/proc/zte_poweroff", "1");
        usleep(2600000);
    }
    sync();
    reboot(RB_POWER_OFF);
    _exit(0);
}

/* Returns 1 if user held Power button to boot OpenWrt, 0 on stop/poweroff */
static int run_offmode_charger_loop(gfx_ctx_t *g, drm_disp_t *disp, int saved_br_pct)
{
    int kfd = -1, tfd = -1;
    scan_input_devices(&kfd, &tfd);

    int fallback_pct = read_cached_battery_pct();
    charger_hw_t hw;
    memset(&hw, 0, sizeof(hw));
    poll_charger_hw(&hw, fallback_pct);

    uint64_t t_start = monotonic_ms();
    uint64_t last_wake_ms = t_start;
    uint64_t last_hw_poll_ms = 0;
    uint64_t last_dev_scan_ms = t_start;
    uint64_t unplug_since_ms = 0;

    int screen_awake = 1;
    int pwr_down = 0;
    uint64_t pwr_down_ms = 0;

    const uint64_t AUTO_SLEEP_MS = 15000ULL;
    const uint64_t HOLD_BOOT_MS  = 1200ULL;
    const uint64_t UNPLUG_OFF_MS = 1500ULL;

    backlight_set(saved_br_pct);

    while (!g_stop) {
        uint64_t now = monotonic_ms();

        /* Re-scan input devices briefly so sitronix-ts.ko loaded at ~10s is picked up */
        if ((kfd < 0 || tfd < 0) && (now - last_dev_scan_ms) >= 1500ULL) {
            last_dev_scan_ms = now;
            scan_input_devices(&kfd, &tfd);
        }

        /* Poll input events (25ms frame pacing when awake, 250ms 0%-CPU sleep when dark) */
        struct pollfd pfds[2];
        int nfds = 0;
        int k_idx = -1, t_idx = -1;
        if (kfd >= 0) { k_idx = nfds; pfds[nfds].fd = kfd; pfds[nfds].events = POLLIN; nfds++; }
        if (tfd >= 0) { t_idx = nfds; pfds[nfds].fd = tfd; pfds[nfds].events = POLLIN; nfds++; }

        int wait_ms = screen_awake ? 25 : 250;
        if (nfds > 0) {
            (void)poll(pfds, (nfds_t)nfds, wait_ms);
        } else {
            usleep((useconds_t)(wait_ms * 1000));
        }

        now = monotonic_ms();
        int short_toggle = 0;
        int touch_wake = 0;

        if (k_idx >= 0 && (pfds[k_idx].revents & POLLIN)) {
            struct raw_kev ev;
            while (read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY_ && ev.code == KEY_POWER_) {
                    if (ev.value == 1) {
                        pwr_down = 1;
                        pwr_down_ms = now;
                        if (!screen_awake) {
                            screen_awake = 1;
                            last_wake_ms = now;
                            render_charger_frame(g, (uint32_t)(now - t_start), &hw, 0.0f);
                            gfx_present(g, disp);
                            backlight_set(saved_br_pct);
                        } else {
                            last_wake_ms = now;
                        }
                    } else if (ev.value == 0) {
                        if (pwr_down && (now - pwr_down_ms) < HOLD_BOOT_MS) {
                            /* Only treat as toggle-off if screen had already been awake > 600ms */
                            if (screen_awake && (now - last_wake_ms) > 600ULL)
                                short_toggle = 1;
                        }
                        pwr_down = 0;
                    }
                }
            }
        }

        if (t_idx >= 0 && (pfds[t_idx].revents & POLLIN)) {
            struct raw_kev ev;
            while (read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY_ && ev.code == BTN_TOUCH_ && ev.value == 1)
                    touch_wake = 1;
                else if (ev.type == EV_ABS_ && ev.code == ABS_MT_POS_X)
                    touch_wake = 1;
            }
        }

        /* Long-press Power key (>= 1.2s) -> Seamless Power-On into OpenWrt! */
        if (pwr_down && (now - pwr_down_ms) >= HOLD_BOOT_MS) {
            if (!screen_awake) {
                screen_awake = 1;
                backlight_set(saved_br_pct);
            }
            write_str_file("/tmp/.u60-boot-stage", "0|初始化基带\n");
            write_str_file("/tmp/.u60-charger-poweron", "1\n");
            unlink("/tmp/.u60-offmode-charger");
            if (kfd >= 0) close(kfd);
            if (tfd >= 0) close(tfd);
            return 1;
        }

        if (touch_wake) {
            last_wake_ms = now;
            if (!screen_awake) {
                screen_awake = 1;
                render_charger_frame(g, (uint32_t)(now - t_start), &hw, 0.0f);
                gfx_present(g, disp);
                backlight_fade_on();
            }
        } else if (short_toggle && !pwr_down) {
            screen_awake = 0;
            backlight_fade_off();
            drm_disp_blank(disp);
        }

        /* Refresh battery & VBUS telemetry every 250ms */
        if ((now - last_hw_poll_ms) >= 250ULL) {
            last_hw_poll_ms = now;
            poll_charger_hw(&hw, fallback_pct);
            if (hw.fg_ready && hw.pct > 0)
                fallback_pct = hw.pct;

            /* Once ADSP qti_battery_charger is up (uptime >= 11s), power off cleanly on USB unplug */
            long up_s = read_sys_long("/proc/uptime", 0);
            if (dir_exists("/sys/class/power/zte_power/charger_zte") && up_s >= 11) {
                if (!hw.vbus_present && !pwr_down) {
                    if (unplug_since_ms == 0)
                        unplug_since_ms = now;
                    else if ((now - unplug_since_ms) >= UNPLUG_OFF_MS)
                        trigger_clean_charger_poweroff(disp);
                } else {
                    unplug_since_ms = 0;
                }
            }
        }

        /* Auto-sleep display after 15s of charging animation */
        if (screen_awake && !pwr_down && (now - last_wake_ms) >= AUTO_SLEEP_MS) {
            screen_awake = 0;
            backlight_fade_off();
            drm_disp_blank(disp);
        }

        if (screen_awake) {
            float hold_r = pwr_down ? ((float)(now - pwr_down_ms) / (float)HOLD_BOOT_MS) : 0.0f;
            render_charger_frame(g, (uint32_t)(now - t_start), &hw, hold_r);
            gfx_present(g, disp);
        }
    }

    if (kfd >= 0) close(kfd);
    if (tfd >= 0) close(tfd);
    return 0;
}

int main(int argc, char **argv)
{
    /* Offline preview modes:
     *   u60-bootsplash --preview /tmp/out.bmp [stage] [ms]
     *   u60-bootsplash --preview-charger /tmp/out.bmp [pct] [ms] */
    if (argc >= 3 && (strcmp(argv[1], "--preview") == 0 || strcmp(argv[1], "--preview-charger") == 0)) {
        if (gfx_fonts_init() != 0) {
            fprintf(stderr, "bootsplash: gfx_fonts_init failed\n");
            return 1;
        }
        gfx_ctx_t *g = calloc(1, sizeof(*g));
        if (!g) return 1;
        int rc = 0;
        if (strcmp(argv[1], "--preview-charger") == 0) {
            charger_hw_t hw;
            memset(&hw, 0, sizeof(hw));
            hw.pct = (argc >= 4) ? atoi(argv[3]) : 76;
            hw.is_full = (hw.pct >= 100) ? 1 : 0;
            hw.fast_charge = 1;
            hw.fg_ready = 1;
            hw.vbus_present = 1;
            uint32_t ms = (argc >= 5) ? (uint32_t)strtoul(argv[4], NULL, 10) : 1800U;
            render_charger_frame(g, ms, &hw, 0.0f);
            rc = gfx_dump_bmp(g, argv[2]);
        } else {
            int st = (argc >= 4) ? atoi(argv[3]) : 1;
            uint32_t ms = (argc >= 5) ? (uint32_t)strtoul(argv[4], NULL, 10) : 1650U;
            float pct = (st == 0) ? 24.0f : ((st == 1) ? 58.0f : 88.0f);
            render_bootsplash_frame(g, ms, pct, stage_default_label(st), 1.0f);
            rc = gfx_dump_bmp(g, argv[2]);
        }
        free(g);
        gfx_fonts_close();
        return rc == 0 ? 0 : 1;
    }

    int charger_mode = (argc >= 2 && strcmp(argv[1], "--charger") == 0) ? 1 : 0;

    signal(SIGTERM, on_sig);
    signal(SIGINT,  on_sig);
    signal(SIGHUP,  on_sig);
    signal(SIGUSR1, on_handoff_sig);

    /* Elevate scheduling priority so boot fork storms (remoteproc, ath12k, procd, fw4)
     * never starve the 60 FPS boot animation frames! */
    (void)setpriority(PRIO_PROCESS, 0, -16);
    {
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = 12;
        (void)sched_setscheduler(0, SCHED_RR, &sp);
    }

    if (gfx_fonts_init() != 0)
        return 1;

    gfx_ctx_t *g = calloc(1, sizeof(*g));
    if (!g) {
        gfx_fonts_close();
        return 1;
    }

    int saved_pct = read_saved_brightness_pct();
    backlight_init();

    /* Wait briefly if /dev/dri/card0 is still registering at early S03 */
    drm_disp_t disp;
    int drm_ok = -1;
    for (int retry = 0; retry < 25 && !g_stop; retry++) {
        if (drm_disp_open_alloc(&disp) == 0) {
            drm_ok = 0;
            break;
        }
        usleep(100000);
    }
    if (drm_ok != 0) {
        free(g);
        gfx_fonts_close();
        return 1;
    }

    /* Pre-render initial frame at full brightness (no black fade flash!) into disp.fb
     * BEFORE SETCRTC so panel GRAM transitions directly from bootloader logo -> Mwrt! */
    if (charger_mode) {
        charger_hw_t init_hw;
        memset(&init_hw, 0, sizeof(init_hw));
        poll_charger_hw(&init_hw, read_cached_battery_pct());
        render_charger_frame(g, 0, &init_hw, 0.0f);
    } else {
        render_bootsplash_frame(g, 400U, 4.0f, stage_default_label(0), 1.0f);
    }
    gfx_stage_fb(g, &disp);

    if (drm_disp_activate(&disp) != 0) {
        free(g);
        gfx_fonts_close();
        drm_disp_close(&disp);
        return 1;
    }
    if (!disp.was_active) {
        drm_disp_dirty(&disp, 0, 0, disp.width - 1, disp.height - 1);
    }
    backlight_set(saved_pct);

    if (charger_mode) {
        int want_boot = run_offmode_charger_loop(g, &disp, saved_pct);
        if (!want_boot) {
            free(g);
            gfx_fonts_close();
            drm_disp_close(&disp);
            return 0;
        }
        /* User held Power button (>= 1.2s): seamlessly continue into OpenWrt Boot Splash! */
        backlight_set(saved_pct);
    }

    uint64_t t0 = monotonic_ms();
    uint64_t prev_ms = t0;
    int cur_stage = 0;
    int shown_stage = 0;
    char cur_label[64];
    snprintf(cur_label, sizeof(cur_label), "%s", stage_default_label(0));
    uint64_t stage_change_ms = t0;
    uint64_t last_poll_ms = 0;
    float progress = 4.0f;

    /* Render at silky 60 FPS (~16.67ms monotonic pacing) with a 90s safety auto-exit ceiling */
    struct timespec next_tick;
    clock_gettime(CLOCK_MONOTONIC, &next_tick);
    const long FRAME_NS = 16666667L;

    while (!g_stop) {
        uint64_t now = monotonic_ms();
        uint64_t elapsed = now - t0;
        if (elapsed > 90000ULL)
            break;

        float dt = (float)(now - prev_ms) * 0.001f;
        if (dt < 0.001f) dt = 0.001f;
        if (dt > 0.060f) dt = 0.060f;
        prev_ms = now;

        if (now - last_poll_ms >= 100ULL) {
            last_poll_ms = now;
            int new_st = cur_stage;
            char new_lbl[64];
            new_lbl[0] = '\0';
            read_boot_stage(&new_st, new_lbl, sizeof(new_lbl));
            if (new_st != cur_stage || (new_lbl[0] && strcmp(new_lbl, cur_label) != 0)) {
                cur_stage = new_st;
                if (new_lbl[0])
                    snprintf(cur_label, sizeof(cur_label), "%s", new_lbl);
                if (cur_stage != shown_stage) {
                    shown_stage = cur_stage;
                    stage_change_ms = now;
                }
            }
        }

        float stage_floor = 6.0f, stage_ceil = 24.0f, creep_rate = 2.6f;
        if (cur_stage == 1) {
            stage_floor = 28.0f; stage_ceil = 52.0f; creep_rate = 2.8f;
        } else if (cur_stage == 2) {
            stage_floor = 56.0f; stage_ceil = 76.0f; creep_rate = 2.8f;
        } else if (cur_stage == 3) {
            stage_floor = 79.0f; stage_ceil = 93.0f; creep_rate = 2.5f;
        } else if (cur_stage >= 4) {
            stage_floor = 95.0f; stage_ceil = 99.0f; creep_rate = 4.0f;
        }

        if (progress < stage_floor) {
            progress += (stage_floor - progress) * fminf(1.0f, dt * 6.5f);
        } else if (progress < stage_ceil) {
            float rem = stage_ceil - progress;
            progress += rem * fminf(1.0f, dt * 0.22f * creep_rate);
        }

        float lbl_fade = 1.0f;
        if (now > stage_change_ms && (now - stage_change_ms) < 200ULL) {
            lbl_fade = 0.25f + 0.75f * ((float)(now - stage_change_ms) / 200.0f);
        }

        render_bootsplash_frame(g, (uint32_t)elapsed + 400U, progress, cur_label, lbl_fade);
        gfx_present(g, &disp);

        if (g_handoff) {
            /* Zero-snow / zero-black handoff to u60-screen-ui:
             * 1. Present crisp 100% completion frame without resetting orbit phase
             * 2. Call DRM_IOCTL_DROP_MASTER while keeping disp.fd OPEN so drm_fb_release()
             *    does NOT disable QPIC CRTC or cut vdd_vreg/avdd_vreg power to panel GRAM!
             * 3. Wait until u60-screen-ui flips the active CRTC onto its own framebuffer
             *    (up to 8.0s), then exit & free our old buffer invisibly! */
            render_bootsplash_frame(g, (uint32_t)elapsed + 400U, 100.0f, cur_label, 1.0f);
            gfx_present(g, &disp);
            drm_disp_drop_master(&disp);
            FILE *dfp = fopen("/dev/.u60-bootsplash.dropped", "w");
            if (dfp) {
                fputs("1\n", dfp);
                fclose(dfp);
            }
            for (int w = 0; w < 320 && !g_stop; w++) {
                if (access("/dev/.u60-screen-ready", F_OK) == 0 ||
                    access("/proc/1/root/tmp/.u60-screen-ready", F_OK) == 0 ||
                    access("/tmp/.u60-screen-ready", F_OK) == 0)
                    break;
                usleep(25000);
            }
            break;
        }

        next_tick.tv_nsec += FRAME_NS;
        while (next_tick.tv_nsec >= 1000000000L) {
            next_tick.tv_sec += 1;
            next_tick.tv_nsec -= 1000000000L;
        }
        struct timespec cur_ts;
        clock_gettime(CLOCK_MONOTONIC, &cur_ts);
        if (cur_ts.tv_sec > next_tick.tv_sec ||
            (cur_ts.tv_sec == next_tick.tv_sec && cur_ts.tv_nsec > next_tick.tv_nsec)) {
            next_tick = cur_ts;
        } else if (!g_stop) {
            (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_tick, NULL);
        }
    }

    /* IMPORTANT: Do NOT blank the panel on normal exit so u60-screen-ui takes over with zero flicker! */
    free(g);
    gfx_fonts_close();
    drm_disp_close(&disp);
    return 0;
}
