/*
 * stock_hook.c - LD_PRELOAD overlay for Stock OS zte_topsw_devui (320x480 RGB565 DRM).
 *
 * Non-destructively adds a "切换至 Mwrt 系统" capsule button to Stock OS's
 * power-key long-press menu (TUFormShutDownPopup) without modifying any Stock
 * binary or /zteoverlay file on flash.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "stock_hook_assets.h"

#define SH_W 320
#define SH_H 480

/* Capsule button geometry in logical upright coordinates (320x480) */
#define BTN_X 48
#define BTN_Y 352
#define BTN_W 224
#define BTN_H 48

/* Minimal DRM & evdev ioctl definitions */
#define DRM_IOCTL_MODE_CREATE_DUMB 0xc02064b2UL
#define DRM_IOCTL_MODE_MAP_DUMB    0xc01064b3UL
#define DRM_IOCTL_MODE_DIRTYFB     0xc01864b1UL

struct sh_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};

struct sh_map_dumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};

struct sh_clip_rect {
    uint16_t x1, y1, x2, y2;
};

struct sh_dirty_cmd {
    uint32_t fb_id;
    uint32_t flags;
    uint32_t color;
    uint32_t num_clips;
    uint64_t clips_ptr;
};

struct sh_input_event {
    unsigned long sec;
    unsigned long usec;
    uint16_t type;
    uint16_t code;
    int32_t  value;
};

struct sh_absinfo {
    int32_t value;
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;
    int32_t flat;
    int32_t resolution;
};

#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_ABS 0x03
#define SYN_REPORT 0x00
#define KEY_POWER  116
#define BTN_TOUCH  0x14a
#define ABS_X              0x00
#define ABS_Y              0x01
#define ABS_MT_SLOT        0x2f
#define ABS_MT_POSITION_X  0x35
#define ABS_MT_POSITION_Y  0x36
#define ABS_MT_TRACKING_ID 0x39

#define EVIOCGBIT_(ev, len) _IOC(_IOC_READ, 'E', 0x20 + (ev), len)
#define EVIOCGABS_(abs)     _IOC(_IOC_READ, 'E', 0x40 + (abs), sizeof(struct sh_absinfo))

typedef struct {
    int       used;
    int       drm_fd;
    uint32_t  handle;
    uint32_t  fb_id;
    uint32_t  width;
    uint32_t  height;
    uint32_t  pitch;
    uint64_t  map_offset;
    uint64_t  size;
    uint16_t *vaddr;
} sh_fb_t;

#define MAX_FBS 8

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static sh_fb_t         g_fbs[MAX_FBS];
static uint32_t        g_pending_fb_id = 0;
static sh_fb_t        *g_last_fb = NULL;
static int             g_drm_fd = -1;

static volatile int    g_popup_visible = 0;
static volatile int    g_popup_on_screen = 0;
static volatile int    g_btn_down = 0;
static volatile int    g_rebooting_owrt = 0;
static uint64_t        g_popup_arm_ms = 0;
static pthread_once_t  g_init_once = PTHREAD_ONCE_INIT;

/* Real symbol pointers */
static int   (*real_drmIoctl)(int, unsigned long, void *) = NULL;
static void *(*real_mmap)(void *, size_t, int, int, int, off_t) = NULL;
static int   (*real_drmModeAddFB2)(int, uint32_t, uint32_t, uint32_t,
                                   const uint32_t[4], const uint32_t[4],
                                   const uint32_t[4], uint32_t *, uint32_t) = NULL;
static int   (*real_drmModeAtomicAddProperty)(void *, uint32_t, uint32_t, uint64_t) = NULL;
static int   (*real_drmModeAtomicCommit)(int, void *, uint32_t, void *) = NULL;
static int   (*real_ZTD_OutputUIlog)(const char *) = NULL;
static int   (*real_ZTD_OutputUIEmergLog)(const char *) = NULL;
static int   (*real_ZTD_SetLcdOpenOrClose)(int) = NULL;
static int   (*real_ZTD_SetLcdOpenOrCloseByFile)(int) = NULL;
static int   (*real_ZTD_SetLcdOpenOrCloseForDeviceUI)(int) = NULL;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* --- 180-degree rotated RGB565 pixel helpers matching Stock LVGL & U60 Pro panel --- */

static inline uint16_t pack_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)((((uint16_t)r & 0xF8u) << 8) |
                      (((uint16_t)g & 0xFCu) << 3) |
                      (((uint16_t)b) >> 3));
}

static inline uint16_t *fb_px_ptr(sh_fb_t *fb, int x, int y)
{
    int pitch_px = (int)(fb->pitch / 2);
    int py = (int)fb->height - 1 - y;
    int px = (int)fb->width - 1 - x;
    return fb->vaddr + py * pitch_px + px;
}

static inline void blend_px(sh_fb_t *fb, int x, int y, uint8_t r, uint8_t g, uint8_t b, int a)
{
    if (x < 0 || x >= (int)fb->width || y < 0 || y >= (int)fb->height || a <= 0)
        return;
    uint16_t *p = fb_px_ptr(fb, x, y);
    if (a >= 255) {
        *p = pack_rgb565(r, g, b);
        return;
    }
    uint16_t cur = *p;
    int cr = ((cur >> 11) & 0x1F) * 255 / 31;
    int cg = ((cur >> 5)  & 0x3F) * 255 / 63;
    int cb = (cur         & 0x1F) * 255 / 31;
    int inv = 255 - a;
    uint8_t nr = (uint8_t)((cr * inv + (int)r * a) / 255);
    uint8_t ng = (uint8_t)((cg * inv + (int)g * a) / 255);
    uint8_t nb = (uint8_t)((cb * inv + (int)b * a) / 255);
    *p = pack_rgb565(nr, ng, nb);
}

static void blit_alpha_mask(sh_fb_t *fb, const uint8_t *mask, int mw, int mh,
                            int ox, int oy, uint8_t r, uint8_t g, uint8_t b)
{
    for (int y = 0; y < mh; y++) {
        const uint8_t *row = mask + y * mw;
        for (int x = 0; x < mw; x++) {
            uint8_t a = row[x];
            if (a)
                blend_px(fb, ox + x, oy + y, r, g, b, (int)a);
        }
    }
}

static void draw_capsule_aa(sh_fb_t *fb, int bx, int by, int bw, int bh, float rad,
                            uint8_t fr, uint8_t fg, uint8_t fb_c,
                            uint8_t br, uint8_t bg, uint8_t bb)
{
    float x0 = (float)bx + rad;
    float x1 = (float)(bx + bw) - rad;
    float y0 = (float)by + rad;
    float y1 = (float)(by + bh) - rad;

    for (int y = by - 1; y <= by + bh; y++) {
        for (int x = bx - 1; x <= bx + bw; x++) {
            float px = (float)x + 0.5f;
            float py = (float)y + 0.5f;
            float cx = px < x0 ? x0 : (px > x1 ? x1 : px);
            float cy = py < y0 ? y0 : (py > y1 ? y1 : py);
            float dist = hypotf(px - cx, py - cy) - rad;
            if (dist < 0.7f) {
                float outer = 0.5f - dist;
                if (outer < 0.0f) outer = 0.0f;
                if (outer > 1.0f) outer = 1.0f;
                float inner = 0.5f - (dist + 1.6f);
                if (inner < 0.0f) inner = 0.0f;
                if (inner > 1.0f) inner = 1.0f;
                float bcov = outer - inner;
                if (bcov < 0.0f) bcov = 0.0f;
                if (inner > 0.0f)
                    blend_px(fb, x, y, fr, fg, fb_c, (int)(inner * 255.0f));
                if (bcov > 0.0f)
                    blend_px(fb, x, y, br, bg, bb, (int)(bcov * 255.0f));
            }
        }
    }
}

/* Verify framebuffer pixel layout matches Stock TUFormShutDownPopup */
static int fb_matches_shutdown_popup(sh_fb_t *fb)
{
    if (!fb || !fb->vaddr || fb->width != SH_W || fb->height != SH_H)
        return 0;

    /* 1. Upper backdrop & center gap & bottom margin must be pure black (0x0000) */
    static const int blk_pts[][2] = {
        { 60,  50}, {160,  50}, {260,  50},
        { 60, 110}, {160, 110}, {260, 110},
        { 60, 160}, {160, 160}, {260, 160},
        {160, 225}, {160, 241}, {160, 257},
        { 80, 435}, {160, 435}, {240, 435},
    };
    for (size_t i = 0; i < sizeof(blk_pts) / sizeof(blk_pts[0]); i++) {
        if (*fb_px_ptr(fb, blk_pts[i][0], blk_pts[i][1]) != 0x0000)
            return 0;
    }

    /* 2. Shutdown icon (center ~90, 241) and Restart icon (center ~230, 241) must have non-black pixels */
    int left_nonblack = 0, right_nonblack = 0;
    for (int y = 225; y <= 257; y += 4) {
        for (int x = 74; x <= 106; x += 4) {
            if (*fb_px_ptr(fb, x, y) != 0x0000)
                left_nonblack++;
        }
        for (int x = 214; x <= 246; x += 4) {
            if (*fb_px_ptr(fb, x, y) != 0x0000)
                right_nonblack++;
        }
    }
    return (left_nonblack >= 4 && right_nonblack >= 4);
}

static void render_owrt_button(sh_fb_t *fb, int pressed)
{
    if (!fb || !fb->vaddr || fb->width != SH_W || fb->height != SH_H)
        return;

    /* Clear button region to pure black first so re-renders never double-blend edges */
    for (int y = BTN_Y - 2; y <= BTN_Y + BTN_H + 2; y++) {
        for (int x = BTN_X - 2; x <= BTN_X + BTN_W + 2; x++) {
            if (x >= 0 && x < SH_W && y >= 0 && y < SH_H)
                *fb_px_ptr(fb, x, y) = 0x0000;
        }
    }

    uint8_t fr = pressed ? 26 : 14;
    uint8_t fg = pressed ? 59 : 34;
    uint8_t fb_c = pressed ? 102 : 61;
    uint8_t br = pressed ? 102 : 43;
    uint8_t bg = pressed ? 178 : 140;
    uint8_t bb = 255;

    draw_capsule_aa(fb, BTN_X, BTN_Y, BTN_W, BTN_H, BTN_H * 0.5f,
                    fr, fg, fb_c, br, bg, bb);

    int gap = 8;
    int tot_w = SH_ICO_W + gap + SH_BTN_TXT_W;
    int sx = BTN_X + (BTN_W - tot_w) / 2;
    blit_alpha_mask(fb, SH_ICO_ALPHA, SH_ICO_W, SH_ICO_H,
                    sx, BTN_Y + (BTN_H - SH_ICO_H) / 2, 77, 163, 255);
    blit_alpha_mask(fb, SH_BTN_TXT_ALPHA, SH_BTN_TXT_W, SH_BTN_TXT_H,
                    sx + SH_ICO_W + gap, BTN_Y + (BTN_H - SH_BTN_TXT_H) / 2, 242, 247, 255);
}

static void render_reboot_splash(sh_fb_t *fb)
{
    if (!fb || !fb->vaddr || fb->width != SH_W || fb->height != SH_H)
        return;

    memset(fb->vaddr, 0, (size_t)fb->size);

    /* Centered rounded card (256 x 136 at x=32, y=172) */
    draw_capsule_aa(fb, 32, 172, 256, 136, 22.0f,
                    12, 26, 46, 43, 140, 255);

    /* Switch icon at top of card */
    blit_alpha_mask(fb, SH_ICO_ALPHA, SH_ICO_W, SH_ICO_H,
                    (SH_W - SH_ICO_W) / 2, 194, 77, 163, 255);
    blit_alpha_mask(fb, SH_TITLE_ALPHA, SH_TITLE_W, SH_TITLE_H,
                    (SH_W - SH_TITLE_W) / 2, 226, 242, 247, 255);
    blit_alpha_mask(fb, SH_SUB_ALPHA, SH_SUB_W, SH_SUB_H,
                    (SH_W - SH_SUB_W) / 2, 260, 152, 176, 206);
}

static void flush_dirty_fb(sh_fb_t *fb, int x1, int y1, int x2, int y2)
{
    if (!fb || fb->drm_fd < 0 || !fb->fb_id)
        return;
    struct sh_clip_rect clip;
    clip.x1 = (uint16_t)(x1 < 0 ? 0 : x1);
    clip.y1 = (uint16_t)(y1 < 0 ? 0 : y1);
    clip.x2 = (uint16_t)(x2 >= (int)fb->width ? fb->width : (uint32_t)(x2 + 1));
    clip.y2 = (uint16_t)(y2 >= (int)fb->height ? fb->height : (uint32_t)(y2 + 1));

    struct sh_dirty_cmd dirty;
    memset(&dirty, 0, sizeof(dirty));
    dirty.fb_id = fb->fb_id;
    dirty.num_clips = 1;
    dirty.clips_ptr = (uint64_t)(uintptr_t)&clip;
    (void)ioctl(fb->drm_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

static void trigger_reboot_to_openwrt(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            dup2(null_fd, 0);
            dup2(null_fd, 1);
            dup2(null_fd, 2);
            if (null_fd > 2)
                close(null_fd);
        }
        execl("/bin/sh", "sh", "-c",
              "/data/openwrt-custom/bin/u60-bootctl mwrt -q >/dev/null 2>&1 || "
              "/data/openwrt-custom/bin/u60-bootctl mwrt >/dev/null 2>&1; "
              "sync; usleep 250000 2>/dev/null || sleep 1; /sbin/reboot; sleep 5; /sbin/reboot -f",
              (char *)NULL);
        _exit(0);
    }
}

/* --- Non-exclusive background touch & power-key observer thread --- */

static int test_bit_ul(const unsigned long *arr, int bit)
{
    return (int)((arr[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long)))) & 1UL);
}

static int open_touch_and_pwr(int *out_tfd, int *out_use_mt,
                              int *min_x, int *max_x, int *min_y, int *max_y,
                              int *out_kfd)
{
    *out_tfd = -1;
    *out_kfd = -1;
    *out_use_mt = 1;
    *min_x = 0; *max_x = SH_W - 1;
    *min_y = 0; *max_y = SH_H - 1;

    DIR *dir = opendir("/dev/input");
    if (!dir)
        return -1;

    struct dirent *de;
    char path[280];
    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0)
            continue;
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;

        unsigned long abs_bits[(ABS_MT_TRACKING_ID / (8 * sizeof(long))) + 1];
        memset(abs_bits, 0, sizeof(abs_bits));
        if (*out_tfd < 0 && ioctl(fd, EVIOCGBIT_(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
            if (test_bit_ul(abs_bits, ABS_MT_POSITION_X) && test_bit_ul(abs_bits, ABS_MT_POSITION_Y)) {
                *out_tfd = fd;
                *out_use_mt = 1;
                struct sh_absinfo ax, ay;
                if (ioctl(fd, EVIOCGABS_(ABS_MT_POSITION_X), &ax) == 0 && ax.maximum > ax.minimum) {
                    *min_x = ax.minimum; *max_x = ax.maximum;
                }
                if (ioctl(fd, EVIOCGABS_(ABS_MT_POSITION_Y), &ay) == 0 && ay.maximum > ay.minimum) {
                    *min_y = ay.minimum; *max_y = ay.maximum;
                }
                continue;
            }
        }

        unsigned long key_bits[(KEY_POWER / (8 * sizeof(long))) + 2];
        memset(key_bits, 0, sizeof(key_bits));
        if (*out_kfd < 0 && ioctl(fd, EVIOCGBIT_(EV_KEY, sizeof(key_bits)), key_bits) >= 0) {
            if (test_bit_ul(key_bits, KEY_POWER)) {
                *out_kfd = fd;
                continue;
            }
        }
        close(fd);
    }
    closedir(dir);
    return (*out_tfd >= 0) ? 0 : -1;
}

static int scale_coord(int v, int lo, int hi, int out_max)
{
    if (hi <= lo) return 0;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (int)((long)(v - lo) * out_max / (hi - lo));
}

static void *sh_input_thread(void *arg)
{
    (void)arg;
    int tfd = -1, kfd = -1, use_mt = 1;
    int min_x = 0, max_x = SH_W - 1, min_y = 0, max_y = SH_H - 1;

    for (int retry = 0; retry < 15 && tfd < 0; retry++) {
        if (open_touch_and_pwr(&tfd, &use_mt, &min_x, &max_x, &min_y, &max_y, &kfd) == 0)
            break;
        sleep(1);
    }
    if (tfd < 0)
        return NULL;

    int cur_slot = 0, raw_x = 0, raw_y = 0, pressed = 0, prev_pressed = 0;
    int down_x = 0, down_y = 0;
    int pwr_held = 0;
    uint64_t pwr_down_ms = 0;

    for (;;) {
        struct pollfd pfds[2];
        int nfds = 0;
        pfds[nfds].fd = tfd;
        pfds[nfds].events = POLLIN;
        nfds++;
        if (kfd >= 0) {
            pfds[nfds].fd = kfd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }

        int wait_ms = pwr_held ? 100 : -1;
        int pr = poll(pfds, (nfds_t)nfds, wait_ms);

        if (kfd >= 0 && pr > 0 && (pfds[1].revents & POLLIN)) {
            struct sh_input_event kev;
            while (read(kfd, &kev, sizeof(kev)) == (ssize_t)sizeof(kev)) {
                if (kev.type == EV_KEY && kev.code == KEY_POWER) {
                    if (kev.value == 1) {
                        pwr_held = 1;
                        pwr_down_ms = mono_ms();
                    } else if (kev.value == 0) {
                        pwr_held = 0;
                    }
                }
            }
        }
        if (pwr_held && (mono_ms() - pwr_down_ms) >= 1400ULL && !g_rebooting_owrt) {
            pthread_mutex_lock(&g_lock);
            g_popup_visible = 1;
            g_popup_arm_ms = mono_ms();
            pthread_mutex_unlock(&g_lock);
            pwr_held = 0;
        }

        if (pr <= 0 || !(pfds[0].revents & POLLIN))
            continue;

        struct sh_input_event ev;
        while (read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (use_mt) {
                    if (ev.code == ABS_MT_SLOT)
                        cur_slot = ev.value;
                    else if (cur_slot == 0) {
                        if (ev.code == ABS_MT_TRACKING_ID)
                            pressed = (ev.value >= 0) ? 1 : 0;
                        else if (ev.code == ABS_MT_POSITION_X)
                            raw_x = ev.value;
                        else if (ev.code == ABS_MT_POSITION_Y)
                            raw_y = ev.value;
                    }
                } else {
                    if (ev.code == ABS_X) raw_x = ev.value;
                    else if (ev.code == ABS_Y) raw_y = ev.value;
                }
            } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                pressed = ev.value ? 1 : 0;
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                /* Apply 180-degree panel transform matching U60 Pro touchscreen */
                int tx = (SH_W - 1) - scale_coord(raw_x, min_x, max_x, SH_W - 1);
                int ty = (SH_H - 1) - scale_coord(raw_y, min_y, max_y, SH_H - 1);

                pthread_mutex_lock(&g_lock);
                if (g_popup_on_screen && !g_rebooting_owrt) {
                    if (pressed && !prev_pressed) {
                        if (tx >= BTN_X - 8 && tx <= BTN_X + BTN_W + 8 &&
                            ty >= BTN_Y - 8 && ty <= BTN_Y + BTN_H + 8) {
                            g_btn_down = 1;
                            down_x = tx;
                            down_y = ty;
                            if (g_last_fb) {
                                render_owrt_button(g_last_fb, 1);
                                flush_dirty_fb(g_last_fb, 0, 0, SH_W - 1, SH_H - 1);
                            }
                        }
                    } else if (pressed && g_btn_down) {
                        if (abs(tx - down_x) > 36 || abs(ty - down_y) > 36 ||
                            tx < BTN_X - 18 || tx > BTN_X + BTN_W + 18 ||
                            ty < BTN_Y - 18 || ty > BTN_Y + BTN_H + 18) {
                            g_btn_down = 0;
                            if (g_last_fb) {
                                render_owrt_button(g_last_fb, 0);
                                flush_dirty_fb(g_last_fb, 0, 0, SH_W - 1, SH_H - 1);
                            }
                        }
                    } else if (!pressed && prev_pressed && g_btn_down) {
                        g_btn_down = 0;
                        if (tx >= BTN_X - 14 && tx <= BTN_X + BTN_W + 14 &&
                            ty >= BTN_Y - 14 && ty <= BTN_Y + BTN_H + 14) {
                            g_rebooting_owrt = 1;
                            g_popup_visible = 0;
                            g_popup_on_screen = 0;
                            for (int i = 0; i < MAX_FBS; i++) {
                                if (g_fbs[i].used && g_fbs[i].vaddr) {
                                    render_reboot_splash(&g_fbs[i]);
                                    flush_dirty_fb(&g_fbs[i], 0, 0, SH_W - 1, SH_H - 1);
                                }
                            }
                            trigger_reboot_to_openwrt();
                        }
                    }
                } else {
                    g_btn_down = 0;
                }
                pthread_mutex_unlock(&g_lock);
                prev_pressed = pressed;
            }
        }
    }
    return NULL;
}

static void resolve_symbols_once(void)
{
    real_drmIoctl = dlsym(RTLD_NEXT, "drmIoctl");
    real_mmap = dlsym(RTLD_NEXT, "mmap");
    real_drmModeAddFB2 = dlsym(RTLD_NEXT, "drmModeAddFB2");
    real_drmModeAtomicAddProperty = dlsym(RTLD_NEXT, "drmModeAtomicAddProperty");
    real_drmModeAtomicCommit = dlsym(RTLD_NEXT, "drmModeAtomicCommit");
    real_ZTD_OutputUIlog = dlsym(RTLD_NEXT, "ZTD_OutputUIlog");
    real_ZTD_OutputUIEmergLog = dlsym(RTLD_NEXT, "ZTD_OutputUIEmergLog");
    real_ZTD_SetLcdOpenOrClose = dlsym(RTLD_NEXT, "ZTD_SetLcdOpenOrClose");
    real_ZTD_SetLcdOpenOrCloseByFile = dlsym(RTLD_NEXT, "ZTD_SetLcdOpenOrCloseByFile");
    real_ZTD_SetLcdOpenOrCloseForDeviceUI = dlsym(RTLD_NEXT, "ZTD_SetLcdOpenOrCloseForDeviceUI");

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&tid, &attr, sh_input_thread, NULL);
    pthread_attr_destroy(&attr);
}

static inline void ensure_init(void)
{
    pthread_once(&g_init_once, resolve_symbols_once);
}

__attribute__((constructor))
static void sh_ctor(void)
{
    /* Strip LD_PRELOAD immediately so child processes spawned by zte_topsw_devui
     * or by trigger_reboot_to_openwrt() never inherit this hook library. */
    unsetenv("LD_PRELOAD");
    ensure_init();
}

/* --- Exported LD_PRELOAD interposers --- */

int drmIoctl(int fd, unsigned long request, void *arg)
{
    ensure_init();
    if (!real_drmIoctl)
        return ioctl(fd, (int)request, arg);

    int rc = real_drmIoctl(fd, request, arg);
    if (rc == 0 && arg) {
        if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
            struct sh_create_dumb *c = (struct sh_create_dumb *)arg;
            pthread_mutex_lock(&g_lock);
            g_drm_fd = fd;
            for (int i = 0; i < MAX_FBS; i++) {
                if (!g_fbs[i].used || g_fbs[i].handle == c->handle) {
                    memset(&g_fbs[i], 0, sizeof(g_fbs[i]));
                    g_fbs[i].used = 1;
                    g_fbs[i].drm_fd = fd;
                    g_fbs[i].handle = c->handle;
                    g_fbs[i].width = c->width;
                    g_fbs[i].height = c->height;
                    g_fbs[i].pitch = c->pitch;
                    g_fbs[i].size = c->size;
                    break;
                }
            }
            pthread_mutex_unlock(&g_lock);
        } else if (request == DRM_IOCTL_MODE_MAP_DUMB) {
            struct sh_map_dumb *m = (struct sh_map_dumb *)arg;
            pthread_mutex_lock(&g_lock);
            for (int i = 0; i < MAX_FBS; i++) {
                if (g_fbs[i].used && g_fbs[i].handle == m->handle) {
                    g_fbs[i].map_offset = m->offset;
                    break;
                }
            }
            pthread_mutex_unlock(&g_lock);
        }
    }
    return rc;
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    ensure_init();
    if (!real_mmap)
        return MAP_FAILED;

    void *ret = real_mmap(addr, length, prot, flags, fd, offset);
    if (ret != MAP_FAILED && fd >= 0 && offset != 0) {
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_FBS; i++) {
            if (g_fbs[i].used && g_fbs[i].map_offset == (uint64_t)offset) {
                g_fbs[i].vaddr = (uint16_t *)ret;
                if (!g_fbs[i].size)
                    g_fbs[i].size = length;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }
    return ret;
}

int drmModeAddFB2(int fd, uint32_t width, uint32_t height, uint32_t pixel_format,
                  const uint32_t bo_handles[4], const uint32_t pitches[4],
                  const uint32_t offsets[4], uint32_t *buf_id, uint32_t flags)
{
    ensure_init();
    if (!real_drmModeAddFB2)
        return -1;

    int rc = real_drmModeAddFB2(fd, width, height, pixel_format,
                                bo_handles, pitches, offsets, buf_id, flags);
    if (rc == 0 && buf_id && bo_handles) {
        pthread_mutex_lock(&g_lock);
        g_drm_fd = fd;
        for (int i = 0; i < MAX_FBS; i++) {
            if (g_fbs[i].used && g_fbs[i].handle == bo_handles[0]) {
                g_fbs[i].fb_id = *buf_id;
                g_fbs[i].drm_fd = fd;
                g_fbs[i].width = width;
                g_fbs[i].height = height;
                if (pitches && pitches[0])
                    g_fbs[i].pitch = pitches[0];
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }
    return rc;
}

int drmModeAtomicAddProperty(void *req, uint32_t object_id, uint32_t property_id, uint64_t value)
{
    ensure_init();
    if (!real_drmModeAtomicAddProperty)
        return -1;

    if (value > 0 && value <= 0xffffffffULL) {
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_FBS; i++) {
            if (g_fbs[i].used && g_fbs[i].fb_id == (uint32_t)value) {
                g_pending_fb_id = (uint32_t)value;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }
    return real_drmModeAtomicAddProperty(req, object_id, property_id, value);
}

int drmModeAtomicCommit(int fd, void *req, uint32_t flags, void *user_data)
{
    ensure_init();
    if (!real_drmModeAtomicCommit)
        return -1;

    pthread_mutex_lock(&g_lock);
    g_drm_fd = fd;
    sh_fb_t *fb = NULL;
    for (int i = 0; i < MAX_FBS; i++) {
        if (g_fbs[i].used && g_fbs[i].fb_id == g_pending_fb_id) {
            fb = &g_fbs[i];
            break;
        }
    }
    if (!fb)
        fb = g_last_fb;
    if (fb)
        g_last_fb = fb;

    if (fb && fb->vaddr) {
        if (g_rebooting_owrt) {
            render_reboot_splash(fb);
        } else if (g_popup_visible) {
            if (fb_matches_shutdown_popup(fb)) {
                g_popup_on_screen = 1;
                render_owrt_button(fb, g_btn_down);
            } else if (g_popup_on_screen || (mono_ms() - g_popup_arm_ms) > 1200ULL) {
                g_popup_visible = 0;
                g_popup_on_screen = 0;
                g_btn_down = 0;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    return real_drmModeAtomicCommit(fd, req, flags, user_data);
}

static void inspect_ui_log(const char *msg)
{
    if (!msg)
        return;
    if (strstr(msg, "processKeyPower:long")) {
        pthread_mutex_lock(&g_lock);
        if (!g_rebooting_owrt) {
            g_popup_visible = 1;
            g_popup_arm_ms = mono_ms();
        }
        pthread_mutex_unlock(&g_lock);
    } else if (strstr(msg, "TUFormShutDownPopup::btn") ||
               strstr(msg, "TUFormShutDownUI::")) {
        pthread_mutex_lock(&g_lock);
        g_popup_visible = 0;
        g_popup_on_screen = 0;
        g_btn_down = 0;
        pthread_mutex_unlock(&g_lock);
    }
}

int ZTD_OutputUIlog(const char *msg)
{
    ensure_init();
    inspect_ui_log(msg);
    return real_ZTD_OutputUIlog ? real_ZTD_OutputUIlog(msg) : 0;
}

int ZTD_OutputUIEmergLog(const char *msg)
{
    ensure_init();
    inspect_ui_log(msg);
    return real_ZTD_OutputUIEmergLog ? real_ZTD_OutputUIEmergLog(msg) : 0;
}

static void on_lcd_state(int open_state)
{
    if (!open_state && !g_rebooting_owrt) {
        pthread_mutex_lock(&g_lock);
        g_popup_visible = 0;
        g_popup_on_screen = 0;
        g_btn_down = 0;
        pthread_mutex_unlock(&g_lock);
    }
}

int ZTD_SetLcdOpenOrClose(int open_state)
{
    ensure_init();
    on_lcd_state(open_state);
    return real_ZTD_SetLcdOpenOrClose ? real_ZTD_SetLcdOpenOrClose(open_state) : 0;
}

int ZTD_SetLcdOpenOrCloseByFile(int open_state)
{
    ensure_init();
    on_lcd_state(open_state);
    return real_ZTD_SetLcdOpenOrCloseByFile ? real_ZTD_SetLcdOpenOrCloseByFile(open_state) : 0;
}

int ZTD_SetLcdOpenOrCloseForDeviceUI(int open_state)
{
    ensure_init();
    on_lcd_state(open_state);
    return real_ZTD_SetLcdOpenOrCloseForDeviceUI ? real_ZTD_SetLcdOpenOrCloseForDeviceUI(open_state) : 0;
}
