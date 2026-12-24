/*
 * drm_disp.c - Runtime-enumerated DRM/KMS dumb-buffer display backend.
 *
 * Clean-room implementation built only on the standard Linux DRM UAPI. No
 * vendor library, no libdrm. Hardware ids (connector/crtc/mode) are discovered
 * by walking DRM resources; hard-coded fallbacks are used only if that fails.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "drm_disp.h"
#include "drm_uapi.h"
#include "devui_config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do {
        r = ioctl(fd, (int)req, arg);
    } while (r < 0 && errno == EINTR);
    return r;
}

/*
 * Fill `mode` with the preferred mode of the first connected connector, and
 * report its id. Also resolves a usable crtc id for that connector.
 * Returns 0 on success.
 */
static int pick_connector_crtc(int fd,
                               uint32_t *out_connector,
                               uint32_t *out_crtc,
                               struct drm_mode_modeinfo *out_mode)
{
    struct drm_mode_card_res res;
    memset(&res, 0, sizeof(res));
    if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
        return -1;

    uint32_t *crtcs      = NULL;
    uint32_t *connectors = NULL;
    uint32_t *encoders   = NULL;
    if (res.count_crtcs)      crtcs      = calloc(res.count_crtcs, sizeof(uint32_t));
    if (res.count_connectors) connectors = calloc(res.count_connectors, sizeof(uint32_t));
    if (res.count_encoders)   encoders   = calloc(res.count_encoders, sizeof(uint32_t));

    res.crtc_id_ptr      = (uint64_t)(uintptr_t)crtcs;
    res.connector_id_ptr = (uint64_t)(uintptr_t)connectors;
    res.encoder_id_ptr   = (uint64_t)(uintptr_t)encoders;
    res.fb_id_ptr        = 0;

    int rc = -1;
    if (xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
        goto out;

    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector conn;
        memset(&conn, 0, sizeof(conn));
        conn.connector_id = connectors[i];

        /* First pass: learn how many modes/encoders this connector has. */
        if (xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0)
            continue;
        if (conn.connection != DRM_MODE_CONNECTED || conn.count_modes == 0)
            continue;

        struct drm_mode_modeinfo *modes =
            calloc(conn.count_modes, sizeof(struct drm_mode_modeinfo));
        uint32_t *conn_encoders = conn.count_encoders
            ? calloc(conn.count_encoders, sizeof(uint32_t)) : NULL;
        conn.modes_ptr    = (uint64_t)(uintptr_t)modes;
        conn.encoders_ptr = (uint64_t)(uintptr_t)conn_encoders;
        conn.props_ptr = 0;
        conn.prop_values_ptr = 0;
        conn.count_props = 0;

        /* Second pass: actually fetch the mode list. */
        if (xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0 || conn.count_modes == 0) {
            free(modes);
            free(conn_encoders);
            continue;
        }

        /* Resolve a crtc: prefer the active encoder's crtc, else the first
         * crtc permitted by any of the connector's encoders. */
        uint32_t crtc_id = 0;
        struct drm_mode_get_encoder enc;
        if (conn.encoder_id) {
            memset(&enc, 0, sizeof(enc));
            enc.encoder_id = conn.encoder_id;
            if (xioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0 && enc.crtc_id)
                crtc_id = enc.crtc_id;
        }
        if (!crtc_id && conn_encoders) {
            for (uint32_t e = 0; e < conn.count_encoders && !crtc_id; e++) {
                memset(&enc, 0, sizeof(enc));
                enc.encoder_id = conn_encoders[e];
                if (xioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) < 0)
                    continue;
                for (uint32_t c = 0; c < res.count_crtcs; c++) {
                    if (enc.possible_crtcs & (1u << c)) {
                        crtc_id = crtcs[c];
                        break;
                    }
                }
            }
        }
        if (!crtc_id && res.count_crtcs)
            crtc_id = crtcs[0];

        if (crtc_id) {
            *out_connector = conn.connector_id;
            *out_crtc      = crtc_id;
            *out_mode      = modes[0];   /* preferred mode is listed first */
            rc = 0;
        }
        free(modes);
        free(conn_encoders);
        if (rc == 0)
            break;
    }

out:
    free(crtcs);
    free(connectors);
    free(encoders);
    return rc;
}

static void fill_fallback_mode(struct drm_mode_modeinfo *m, int w, int h)
{
    memset(m, 0, sizeof(*m));
    m->clock        = 1;
    m->hdisplay     = (uint16_t)w;
    m->hsync_start  = (uint16_t)w;
    m->hsync_end    = (uint16_t)w;
    m->htotal       = (uint16_t)w;
    m->vdisplay     = (uint16_t)h;
    m->vsync_start  = (uint16_t)h;
    m->vsync_end    = (uint16_t)h;
    m->vtotal       = (uint16_t)h;
    m->vrefresh     = 1;
    m->type         = 0x48;
    snprintf(m->name, sizeof(m->name), "%dx%d", w, h);
}

int drm_disp_open_alloc(drm_disp_t *d)
{
    memset(d, 0, sizeof(*d));

    d->fd = open(DEVUI_DRM_CARD, O_RDWR | O_CLOEXEC);
    if (d->fd < 0) {
        fprintf(stderr, "drm: open %s failed: %s\n", DEVUI_DRM_CARD, strerror(errno));
        return -1;
    }

    struct drm_mode_modeinfo mode;
    uint32_t connector_id = 0, crtc_id = 0;

    if (pick_connector_crtc(d->fd, &connector_id, &crtc_id, &mode) == 0) {
        fprintf(stderr, "drm: enumerated connector=%u crtc=%u mode=%s (%ux%u)\n",
                connector_id, crtc_id, mode.name, mode.hdisplay, mode.vdisplay);
    } else {
        connector_id = DEVUI_FALLBACK_CONNECTOR_ID;
        crtc_id      = DEVUI_FALLBACK_CRTC_ID;
        fill_fallback_mode(&mode, DEVUI_FALLBACK_WIDTH, DEVUI_FALLBACK_HEIGHT);
        fprintf(stderr, "drm: enumeration failed, using fallback connector=%u crtc=%u %ux%u\n",
                connector_id, crtc_id, mode.hdisplay, mode.vdisplay);
    }

    struct drm_mode_crtc cur_crtc;
    memset(&cur_crtc, 0, sizeof(cur_crtc));
    cur_crtc.crtc_id = crtc_id;
    if (xioctl(d->fd, DRM_IOCTL_MODE_GETCRTC, &cur_crtc) == 0 &&
        cur_crtc.mode_valid && cur_crtc.fb_id != 0) {
        d->was_active = 1;
    }

    d->connector_id = connector_id;
    d->crtc_id      = crtc_id;
    d->width        = mode.hdisplay;
    d->height       = mode.vdisplay;
    d->mode         = mode;
    d->crtc_active  = 0;
    d->fb_epoch     = 1;

    /* Allocate a 16bpp (RGB565) dumb buffer. */
    struct drm_mode_create_dumb dumb;
    memset(&dumb, 0, sizeof(dumb));
    dumb.width  = d->width;
    dumb.height = d->height;
    dumb.bpp    = 16;
    if (xioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0) {
        fprintf(stderr, "drm: CREATE_DUMB failed: %s\n", strerror(errno));
        goto fail;
    }
    d->pitch    = dumb.pitch;
    d->pitch_px = dumb.pitch / 2;
    d->map_size = dumb.size;

    struct drm_mode_fb_cmd fb;
    memset(&fb, 0, sizeof(fb));
    fb.width  = d->width;
    fb.height = d->height;
    fb.pitch  = dumb.pitch;
    fb.bpp    = 16;
    fb.depth  = 16;
    fb.handle = dumb.handle;
    if (xioctl(d->fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) {
        fprintf(stderr, "drm: ADDFB failed: %s\n", strerror(errno));
        goto fail;
    }
    d->fb_id = fb.fb_id;

    struct drm_mode_map_dumb map;
    memset(&map, 0, sizeof(map));
    map.handle = dumb.handle;
    if (xioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
        fprintf(stderr, "drm: MAP_DUMB failed: %s\n", strerror(errno));
        goto fail;
    }

    void *addr = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED,
                      d->fd, (off_t)map.offset);
    if (addr == MAP_FAILED) {
        fprintf(stderr, "drm: mmap failed: %s\n", strerror(errno));
        goto fail;
    }
    d->fb = (uint16_t *)addr;
    memset(d->fb, 0, dumb.size);
    return 0;

fail:
    drm_disp_close(d);
    return -1;
}

static void signal_bootsplash_handoff(int sig)
{
    char self_comm[32] = "";
    int sfd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (sfd >= 0) {
        ssize_t sn = read(sfd, self_comm, sizeof(self_comm) - 1);
        close(sfd);
        if (sn > 0)
            self_comm[sn] = '\0';
    }
    if (strncmp(self_comm, "u60-bootsplash", 14) == 0)
        return;

    DIR *dp = opendir("/proc");
    if (!dp)
        return;
    pid_t self = getpid();
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        char *end = NULL;
        long pid = strtol(de->d_name, &end, 10);
        if (pid <= 1 || !end || *end != '\0' || (pid_t)pid == self)
            continue;
        char cpath[64], comm[32];
        snprintf(cpath, sizeof(cpath), "/proc/%ld/comm", pid);
        int fd = open(cpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n <= 0)
            continue;
        comm[n] = '\0';
        if (strncmp(comm, "u60-bootsplash", 14) == 0)
            (void)kill((pid_t)pid, sig);
    }
    closedir(dp);
}

int drm_disp_activate(drm_disp_t *d)
{
    if (!d || d->fd < 0 || !d->fb)
        return -1;

    struct drm_mode_crtc set;
    uint32_t conn = d->connector_id;
    int rc = -1;

    /* Coordinate DRM master handoff from u60-bootsplash up to 4.0s (160 * 25ms) */
    for (int tries = 0; tries < 160; tries++) {
        (void)xioctl(d->fd, DRM_IOCTL_SET_MASTER, NULL);
        memset(&set, 0, sizeof(set));
        set.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
        set.count_connectors   = 1;
        set.crtc_id            = d->crtc_id;
        set.fb_id              = d->fb_id;
        set.mode_valid         = 1;
        set.mode               = d->mode;
        if (xioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &set) == 0) {
            rc = 0;
            break;
        }
        if (errno != EACCES && errno != EBUSY)
            break;
        if (tries == 0 || tries == 20)
            signal_bootsplash_handoff(SIGUSR1);
        else if (tries == 60)
            signal_bootsplash_handoff(SIGTERM);
        else if (tries == 100)
            signal_bootsplash_handoff(SIGKILL);
        usleep(25000);
    }
    if (rc < 0) {
        fprintf(stderr, "drm: SETCRTC failed: %s\n", strerror(errno));
        return -1;
    }

    d->crtc_active = 1;
    d->fb_epoch++;
    if (d->fb_epoch == 0) d->fb_epoch = 1;
    drm_disp_dirty(d, 0, 0, d->width - 1, d->height - 1);
    return 0;
}

void drm_disp_drop_master(drm_disp_t *d)
{
    if (d && d->fd >= 0)
        (void)xioctl(d->fd, DRM_IOCTL_DROP_MASTER, NULL);
}

void drm_disp_finish_handoff(void)
{
    static const char *const ready_paths[] = {
        "/dev/.u60-screen-ready",
        "/proc/1/root/tmp/.u60-screen-ready",
        "/tmp/.u60-screen-ready",
        NULL
    };
    for (int i = 0; ready_paths[i]; i++) {
        int fd = open(ready_paths[i], O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            (void)write(fd, "1\n", 2);
            close(fd);
        }
    }
    signal_bootsplash_handoff(SIGTERM);
}

int drm_disp_init(drm_disp_t *d)
{
    if (drm_disp_open_alloc(d) != 0)
        return -1;
    if (drm_disp_activate(d) != 0) {
        drm_disp_close(d);
        return -1;
    }
    return 0;
}

void drm_disp_dirty(drm_disp_t *d, int x1, int y1, int x2, int y2)
{
    if (!d || d->fd < 0 || !d->crtc_active)
        return;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= d->width)  x2 = d->width - 1;
    if (y2 >= d->height) y2 = d->height - 1;
    if (x2 < x1 || y2 < y1)
        return;

    struct drm_clip_rect clip;
    clip.x1 = (uint16_t)x1;
    clip.y1 = (uint16_t)y1;
    clip.x2 = (uint16_t)(x2 + 1);   /* exclusive */
    clip.y2 = (uint16_t)(y2 + 1);

    struct drm_mode_fb_dirty_cmd dirty;
    memset(&dirty, 0, sizeof(dirty));
    dirty.fb_id     = d->fb_id;
    dirty.num_clips = 1;
    dirty.clips_ptr = (uint64_t)(uintptr_t)&clip;
    /* Some KMS drivers don't implement DIRTYFB; ignore -EINVAL/-ENOSYS. */
    (void)xioctl(d->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

void drm_disp_blank(drm_disp_t *d)
{
    if (!d || !d->fb || !d->map_size)
        return;
    memset(d->fb, 0, (size_t)d->map_size);
    d->fb_epoch++;
    if (d->fb_epoch == 0) d->fb_epoch = 1;
    drm_disp_dirty(d, 0, 0, d->width - 1, d->height - 1);
}

void drm_disp_suspend(drm_disp_t *d)
{
    if (!d || d->fd < 0)
        return;
    if (d->fb && d->map_size) {
        memset(d->fb, 0, (size_t)d->map_size);
        if (d->crtc_active)
            drm_disp_dirty(d, 0, 0, d->width - 1, d->height - 1);
    }
    d->fb_epoch++;
    if (d->fb_epoch == 0) d->fb_epoch = 1;
    if (d->crtc_active) {
        struct drm_mode_crtc off;
        memset(&off, 0, sizeof(off));
        off.crtc_id = d->crtc_id;
        if (xioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &off) == 0)
            d->crtc_active = 0;
    }
}

void drm_disp_resume(drm_disp_t *d)
{
    if (!d || d->fd < 0 || d->crtc_active)
        return;
    struct drm_mode_crtc set;
    memset(&set, 0, sizeof(set));
    uint32_t conn = d->connector_id;
    set.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
    set.count_connectors   = 1;
    set.crtc_id            = d->crtc_id;
    set.fb_id              = d->fb_id;
    set.mode_valid         = 1;
    set.mode               = d->mode;
    if (xioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &set) == 0) {
        d->crtc_active = 1;
        d->fb_epoch++;
        if (d->fb_epoch == 0) d->fb_epoch = 1;
        drm_disp_dirty(d, 0, 0, d->width - 1, d->height - 1);
    }
}

void drm_disp_close(drm_disp_t *d)
{
    if (d->fb && d->fb != MAP_FAILED && d->map_size)
        munmap(d->fb, d->map_size);
    if (d->fd >= 0)
        close(d->fd);
    d->fb = NULL;
    d->fd = -1;
}
