/*
 * drm_disp.h - DRM/KMS dumb-buffer display backend.
 *
 * Opens the DRM device, enumerates the connected panel + crtc at runtime,
 * allocates a single dumb framebuffer mapped into userspace, and pushes
 * updates to command-mode panels via DIRTYFB.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U60PRO_DRM_DISP_H
#define U60PRO_DRM_DISP_H

#include <stdint.h>
#include "drm_uapi.h"

typedef struct {
    int       fd;             /* /dev/dri/cardN */
    uint16_t *fb;             /* mmap'd RGB565 scanout buffer */
    int       width;          /* visible width  (px) */
    int       height;         /* visible height (px) */
    int       pitch;          /* bytes per row */
    int       pitch_px;       /* uint16_t per row (pitch / 2) */
    uint32_t  fb_id;
    uint32_t  crtc_id;
    uint32_t  connector_id;
    uint64_t  map_size;
    struct drm_mode_modeinfo mode;
    int       crtc_active;
    int       was_active;   /* 1 if CRTC was already powered on prior to our SETCRTC */
    uint32_t  fb_epoch;
} drm_disp_t;

/* Two-phase zero-flicker init: open + allocate dumb buffer first, stage initial UI into d->fb, then activate CRTC. */
int  drm_disp_open_alloc(drm_disp_t *d);
int  drm_disp_activate(drm_disp_t *d);
void drm_disp_drop_master(drm_disp_t *d);
void drm_disp_finish_handoff(void);

/* Returns 0 on success, negative errno-style code on failure. */
int  drm_disp_init(drm_disp_t *d);

/* Push the given rectangle (inclusive coords, framebuffer space) to the panel. */
void drm_disp_dirty(drm_disp_t *d, int x1, int y1, int x2, int y2);

/* Clear scanout framebuffer to pure black (0x0000) and flush to panel GRAM. */
void drm_disp_blank(drm_disp_t *d);

/* Power down QPIC CRTC + LCD panel (Sleep In, qpic_clk=0, vdd_cx/vdd_mx released). */
void drm_disp_suspend(drm_disp_t *d);

/* Re-enable QPIC CRTC + LCD panel (Sleep Out) prior to frame presentation. */
void drm_disp_resume(drm_disp_t *d);

void drm_disp_close(drm_disp_t *d);

#endif /* U60PRO_DRM_DISP_H */
