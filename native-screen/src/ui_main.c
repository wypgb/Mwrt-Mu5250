/*
 * ui_main.c - 60 FPS Pure Native Frosted-Glass Touchscreen UI for U60 Pro (OpenWrt 25.12.7)
 *             FreeType Vector Typography + Starry Earth Horizon + 5 Main Pages + 11 Subpages
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "gfx.h"
#include "state.h"
#include "drm_disp.h"
#include "touch_input.h"
#include "key_input.h"
#include "backlight.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/netlink.h>
#include <linux/qrtr.h>
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
#endif

#ifdef __APPLE__
#define st_mtim st_mtimespec
#endif

#define NUM_PAGES 3
#define MAX_NOTIFS 24
#define MAX_DISMISSED_NOTIFS 192
#define MAX_READ_SMS 256
#define NOTIF_KEY_CAP 64
#define NET_TRAF_MAX_SCROLL 148
#define DISMISSED_NOTIFS_PATH "/data/openwrt-custom/state/dismissed_notifs.dat"
#define SMS_READ_PATH         "/data/openwrt-custom/state/sms_read.dat"
#define NOTIF_SEEN_PATH       "/tmp/u60-notif-seen.dat"

/* Pure Mwrt 7.3.9 hardware-offload edition (proxy-free) */

enum {
    SUB_NONE       = 0,
    SUB_CLIENTS    = 1,
    SUB_WIFI_CFG   = 2,
    SUB_NBR        = 3,
    SUB_BANDLOCK   = 4,
    SUB_CARRIERS   = 5,
    SUB_BATTERY    = 6,
    SUB_SPEEDTEST  = 8,
    SUB_SMS        = 9,
    SUB_CHARTS     = 10,
    SUB_SCREEN     = 11,
    SUB_TRAFFIC    = 12,
    SUB_IPCHECK    = 13,
    SUB_BARK       = 14,
    SUB_TOOLS      = 15,
    SUB_SETTINGS   = 16,
    SUB_SMS_DETAIL = 17,
    SUB_VOICE_LOG  = 18,
    SUB_NETMODE    = 19,
    SUB_NETCTL     = 20,
    SUB_WIFI_CHAN  = 21,
    SUB_LATENCY    = 22,
};

enum {
    ACT_NONE = 0,
    ACT_GOTO_PAGE,
    ACT_OPEN_SUB,
    ACT_BACK_MAIN,
    ACT_EXIT_COVER,
    ACT_COVER_NOTIF_TAP,
    ACT_DATA_TOGGLE,
    ACT_AIRPLANE_TOGGLE,
    ACT_REV_CHG_CYCLE,
    ACT_REV_CHG_SET,
    ACT_SHADE_OPEN_TOOLS,
    ACT_SHADE_OPEN_SETTINGS,
    ACT_SHADE_BRIGHT,
    ACT_NOTIF_CLEAR_ALL,
    ACT_SHADE_NOTIF_TAP,
    ACT_CLOSE_SHADE,
    ACT_QR_MODAL,
    ACT_CLOSE_MODAL,
    ACT_REVEAL_KEY,
    ACT_WIFI_TAB_PREV,
    ACT_WIFI_TAB_NEXT,
    ACT_WIFI_MASTER,
    ACT_WIFI_BAND,
    ACT_NFC_TOGGLE,
    ACT_WIFI_TXP,
    ACT_WIFI_CC,
    ACT_REFRESH_AMBR,
    ACT_NBR_LOCK,
    ACT_NBR_SWEEP,
    ACT_NBR_FILTER,
    ACT_CELL_UNLOCK,
    ACT_MODEM_MODE,
    ACT_BAND_TOGGLE_NR,
    ACT_BAND_TOGGLE_LTE,
    ACT_BAND_ALL_NR,
    ACT_BAND_ALL_LTE,
    ACT_BAND_APPLY,
    ACT_BAND_RESET,
    ACT_OC_TOGGLE,
    ACT_OC_MODE,
    ACT_OC_NODE,
    ACT_OC_TEST,
    ACT_SPEEDTEST_TOGGLE,
    ACT_SPEEDTEST_SELECT,
    ACT_SPEEDTEST_MODE,
    ACT_SPEEDTEST_DUR,
    ACT_TRAF_QUOTA_STEP,
    ACT_TRAF_QUOTA_PRESET,
    ACT_TRAF_DAY_STEP,
    ACT_TRAF_WARN_STEP,
    ACT_TRAF_RESET_USED,
    ACT_IPCHK_REFRESH,
    ACT_LATENCY_REFRESH,
    ACT_BARK_TEST,
    ACT_BARK_TOGGLE_SMS_READ,
    ACT_BARK_TOGGLE_MC_READ,
    ACT_SMS_SELECT,
    ACT_SMS_OPEN,
    ACT_SMS_READ_ALL,
    ACT_SMS_TOGGLE_READ,
    ACT_CHG_SUSPEND,
    ACT_CHG_POLICY_SET,
    ACT_MOB_RECONNECT,
    ACT_SIM_SET,
    ACT_LOCK_TOGGLE,
    ACT_UNIT_TOGGLE,
    ACT_COVER_TOGGLE,
    ACT_DT2W_TOGGLE,
    ACT_BATPCT_TOGGLE,
    ACT_CLEAN_MEM,
    ACT_THEME_SET,
    ACT_THEME_CYCLE,
    ACT_BRIGHT_STEP,
    ACT_BRIGHT_BAR,
    ACT_TIMEOUT_SET,
    ACT_POWER_MENU,
    ACT_PWR_SLEEP,
    ACT_PWR_REBOOT,
    ACT_PWR_STOCK,
    ACT_PWR_OFF,
    ACT_PIN_DIGIT,
    ACT_PIN_DEL,
    ACT_PIN_EDIT,
    ACT_PIN_CANCEL,
    ACT_VOICE_TOGGLE,
    ACT_VOICE_ANSWER,
    ACT_VOICE_DIVERT_VM,
    ACT_VOICE_HANGUP,
    ACT_VOICE_MUTE,
    ACT_VOICE_VM_READ,
    ACT_VOICE_CLEAR_BADGES,
    ACT_PLMN_AUTO,
    ACT_PLMN_SCAN,
    ACT_PLMN_SELECT,
    ACT_APN_PRESET,
    ACT_APN_PDP,
    ACT_APN_OPEN_KB,
    ACT_APN_KB_CHAR,
    ACT_APN_KB_QUICK,
    ACT_APN_KB_CASE,
    ACT_APN_KB_DEL,
    ACT_APN_KB_CLR,
    ACT_APN_KB_SAVE,
    ACT_APN_KB_CANCEL,
    ACT_CHPROBE_SCAN,
    ACT_CHPROBE_TAB,
    ACT_CHPROBE_APPLY_BEST,
    ACT_CHPROBE_SELECT_CH,
};

static const int NR_BAND_LIST[]  = { 1, 3, 5, 8, 20, 28, 38, 40, 41, 77, 78, 79 };
static const int LTE_BAND_LIST[] = { 1, 3, 5, 7, 8, 20, 28, 34, 38, 39, 40, 41 };
#define NR_BAND_CNT  ((int)(sizeof(NR_BAND_LIST) / sizeof(NR_BAND_LIST[0])))
#define LTE_BAND_CNT ((int)(sizeof(LTE_BAND_LIST) / sizeof(LTE_BAND_LIST[0])))

static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_wake_sig = 0;
static volatile sig_atomic_t g_deepsleep_sig = 0;
static int g_in_deep_sleep = 0;
static int g_wake_pipe[2] = { -1, -1 };
static uint32_t g_screen_wake_ms = 0;

static void wake_pipe_notify(void)
{
    if (g_wake_pipe[1] >= 0) {
        const char b = 'w';
        ssize_t r = write(g_wake_pipe[1], &b, 1);
        (void)r;
    }
}

static void on_sig(int sig) { (void)sig; g_quit = 1; wake_pipe_notify(); }
static void on_wake_sig(int sig) { (void)sig; g_wake_sig = 1; wake_pipe_notify(); }
static void on_deepsleep_sig(int sig) { (void)sig; g_deepsleep_sig = 1; wake_pipe_notify(); }

static void sysfs_write_fast(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t r = write(fd, val, strlen(val));
        (void)r;
        close(fd);
    }
}

#define SITRONIX_TS_DIR "/sys/devices/platform/soc/9c0000.qcom,qupv3_0_geni_se/994000.i2c/i2c-1/1-0055/sitronix_ts_i2c.0"
#define SITRONIX_STMT   "/sys/sitronix_ts_attrs/stmt"

static void set_touch_hw_suspend(int suspend, int dt2w)
{
    if (suspend) {
        /* Must run BEFORE drm_disp_suspend() cuts gpio89 (tp-pwr-gpio):
         * 1. Pause 5s Sitronix ESD monitor kthread (stmt=0) so 994000.i2c stays
         *    runtime-suspended (0 DDR ICC vote & 0 false ESD resets).
         * 2. Set gesture=0 + ts_suspend=1 while tp-pwr is still high so
         *    ts_suspend_store cleanly calls disable_irq_nosync(irq 187) & powerdown
         *    with zero I2C errors before qpic_display_off pulls tp-pwr low. */
        sysfs_write_fast(SITRONIX_STMT, "0\n");
        sysfs_write_fast(SITRONIX_TS_DIR "/gesture", "0\n");
        sysfs_write_fast(SITRONIX_TS_DIR "/ts_suspend", "1\n");
    } else {
        sysfs_write_fast(SITRONIX_TS_DIR "/ts_suspend", "0\n");
        sysfs_write_fast(SITRONIX_TS_DIR "/gesture", dt2w ? "1\n" : "0\n");
        sysfs_write_fast(SITRONIX_STMT, "1\n");
    }
}

static char g_woken_sms_ts[40] = "";

static void set_screen_power_vote(int on)
{
    g_in_deep_sleep = 0;
    if (on) {
        unlink("/tmp/u60-screen.deep");
        sysfs_write_fast("/sys/power/wake_lock", "u60_screen_on\n");
        sysfs_write_fast("/sys/power/autosleep", "off\n");
        FILE *fp = fopen("/tmp/u60-screen.awake", "w");
        if (fp) { fputs("1\n", fp); fclose(fp); }
    } else {
        unlink("/tmp/u60-screen.awake");
        unlink("/tmp/u60-screen.deep");
        sysfs_write_fast("/sys/power/wake_unlock", "u60_screen_on\n");
    }
}

static void enter_deep_sleep_hw(drm_disp_t *disp, int dt2w)
{
    (void)disp;
    (void)dt2w;
    /* Keep QPIC DRM CRTC on its blanked black frame rather than calling SETCRTC(0)
     * from userspace: stock kernel qpic_display_suspend() & sitronix pm_suspend()
     * power down QPIC clocks & touch hardware natively inside dpm_suspend() during s2idle
     * without double-unpreparing clocks (clk_core_unprepare WARN_ON). Setting g_in_deep_sleep=1
     * also guarantees DT2W stays strictly ignored even across brief background IPA/QMI wakeups. */
    g_in_deep_sleep = 1;
    sysfs_write_fast(SITRONIX_STMT, "0\n");
    sysfs_write_fast(SITRONIX_TS_DIR "/gesture", "0\n");
    FILE *fp = fopen("/tmp/u60-screen.deep", "w");
    if (fp) { fputs("1\n", fp); fclose(fp); }
}

#ifdef __linux__
static int wms_qrtr_open(void)
{
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_qrtr sq;
    socklen_t slen = sizeof(sq);
    if (getsockname(fd, (struct sockaddr *)&sq, &slen) < 0) {
        close(fd);
        return -1;
    }
    struct qrtr_ctrl_pkt pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    pkt.server.service = 5; /* QMI_SERVICE_WMS */
    struct sockaddr_qrtr ctrl = {
        .sq_family = AF_QIPCRTR,
        .sq_node   = sq.sq_node,
        .sq_port   = QRTR_PORT_CTRL
    };
    if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void wms_qrtr_arm(int fd, uint32_t node, uint32_t port, uint16_t *txn_io)
{
    if (fd < 0 || port == 0) return;
    struct sockaddr_qrtr dst = { .sq_family = AF_QIPCRTR, .sq_node = node, .sq_port = port };
    uint16_t t1 = (*txn_io)++;
    if (t1 == 0) t1 = (*txn_io)++;
    /* QMI_WMS_SET_ROUTES (0x0032): Classes 0,1,3,4 -> NV STORE_AND_NOTIFY; Class 2 -> UIM STORE_AND_NOTIFY */
    uint8_t route_req[] = {
        0x00, (uint8_t)(t1 & 0xff), (uint8_t)(t1 >> 8), 0x32, 0x00, 29, 0x00,
        0x01, 22, 0x00, 0x05, 0x00,
        0x00, 0x00, 0x01, 0x01,
        0x00, 0x01, 0x01, 0x01,
        0x00, 0x02, 0x00, 0x01,
        0x00, 0x03, 0x01, 0x01,
        0x00, 0x04, 0x01, 0x01,
        0x10, 0x01, 0x00, 0x01
    };
    (void)sendto(fd, route_req, sizeof(route_req), MSG_DONTWAIT, (struct sockaddr *)&dst, sizeof(dst));

    uint16_t t2 = (*txn_io)++;
    if (t2 == 0) t2 = (*txn_io)++;
    /* QMI_WMS_SET_EVENT_REPORT (0x0001): TLV 0x10 report_mt_message=1 (wakes APSS from s2idle via GLINK IRQ!) */
    uint8_t evt_req[] = {
        0x00, (uint8_t)(t2 & 0xff), (uint8_t)(t2 >> 8), 0x01, 0x00, 0x04, 0x00,
        0x10, 0x01, 0x00, 0x01
    };
    (void)sendto(fd, evt_req, sizeof(evt_req), MSG_DONTWAIT, (struct sockaddr *)&dst, sizeof(dst));
}

static void wms_qrtr_on_readable(int fd, uint32_t *srv_node, uint32_t *srv_port, uint16_t *txn_io)
{
    uint8_t rbuf[2048];
    int saw_sms_ind = 0;
    for (;;) {
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, rbuf, sizeof(rbuf), MSG_DONTWAIT, (struct sockaddr *)&from, &flen);
        if (n < 0) break;
        if (from.sq_port == QRTR_PORT_CTRL) {
            if (n >= (ssize_t)sizeof(struct qrtr_ctrl_pkt)) {
                struct qrtr_ctrl_pkt cpkt;
                memcpy(&cpkt, rbuf, sizeof(cpkt));
                if (cpkt.cmd == QRTR_TYPE_NEW_SERVER && cpkt.server.service == 5 && cpkt.server.port != 0) {
                    *srv_node = cpkt.server.node;
                    *srv_port = cpkt.server.port;
                    wms_qrtr_arm(fd, *srv_node, *srv_port, txn_io);
                } else if (cpkt.cmd == QRTR_TYPE_DEL_SERVER && cpkt.server.service == 5) {
                    *srv_port = 0;
                }
            }
            continue;
        }
        if (n >= 7) {
            uint8_t flags = rbuf[0];
            uint16_t msg_id = (uint16_t)rbuf[3] | ((uint16_t)rbuf[4] << 8);
            if ((flags & 0x04) && msg_id == 0x0001 /* QMI_WMS_EVENT_REPORT_IND */)
                saw_sms_ind = 1;
        }
    }
    if (saw_sms_ind) {
        sysfs_write_fast("/sys/power/wake_lock", "u60_sms_rx\n");
        sysfs_write_fast("/sys/power/autosleep", "off\n");
        if (system("(/usr/sbin/u60-modemd --sms-now >/dev/null 2>&1; "
                   "[ -f /data/openwrt-custom/state/bark.json ] && flock -n /tmp/u60-bark.lock /usr/sbin/u60-bark check >/dev/null 2>&1; "
                   "sleep 3; echo u60_sms_rx > /sys/power/wake_unlock 2>/dev/null || :) </dev/null >/dev/null 2>&1 &") < 0) {}
    }
}

static int probe_usb_hw_attached(void)
{
    char uev[768];
    int fd = open("/sys/class/power_supply/usb/uevent", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, uev, sizeof(uev) - 1);
        close(fd);
        if (n > 0) {
            uev[n] = '\0';
            if (strstr(uev, "POWER_SUPPLY_ONLINE=1") != NULL)
                return 1;
            if (strstr(uev, "USB_OTG_MBB=1") != NULL)
                return 1;
            const char *cc = strstr(uev, "TYPEC_CC_ORIENTATION_MBB=");
            if (cc) {
                cc += strlen("TYPEC_CC_ORIENTATION_MBB=");
                if (*cc >= '1' && *cc <= '9')
                    return 1;
            }
        }
    }
    if (access("/sys/class/typec/port0/port0-partner", F_OK) == 0)
        return 1;
    fd = open("/sys/class/power/zte_power/powerbank_zte/attached", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char ab[64];
        ssize_t n = read(fd, ab, sizeof(ab) - 1);
        close(fd);
        if (n > 0) {
            ab[n] = '\0';
            if (strncasecmp(ab, "unattached", 10) != 0 && ab[0] != '0' && ab[0] != '\n' && ab[0] != '\r')
                return 1;
        }
    }
    return 0;
}

static int uevent_open(void)
{
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) return -1;
    int rcv = 256 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
    struct sockaddr_nl nl;
    memset(&nl, 0, sizeof(nl));
    nl.nl_family = AF_NETLINK;
    nl.nl_pid    = 0;
    nl.nl_groups = 1;
    if (bind(fd, (struct sockaddr *)&nl, sizeof(nl)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Returns: 1 = rising edge (USB cable just plugged in!), -1 = falling edge (unplugged), 0 = unchanged */
static int uevent_on_readable(int fd, int *prev_usb_attached)
{
    char buf[4096];
    int check_usb = 0;
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\0') buf[i] = '\n';
        }
        buf[n] = '\0';
        if (strstr(buf, "power_supply") != NULL ||
            strstr(buf, "typec") != NULL ||
            strstr(buf, "zte_power") != NULL ||
            strstr(buf, "udc") != NULL ||
            strstr(buf, "ssusb") != NULL) {
            check_usb = 1;
        }
    }
    if (!check_usb) return 0;
    int cur = probe_usb_hw_attached();
    int prev = *prev_usb_attached;
    *prev_usb_attached = cur;
    if (!prev && cur) return 1;
    if (prev && !cur) return -1;
    return 0;
}

#ifndef NETLINK_GENERIC
#define NETLINK_GENERIC 16
#endif
#ifndef SOL_NETLINK
#define SOL_NETLINK 270
#endif
#ifndef NETLINK_ADD_MEMBERSHIP
#define NETLINK_ADD_MEMBERSHIP 1
#endif

/* Subscribe read-only to stock kernel `zte_power_genl` -> `event` multicast group so
 * `zte_power_genl_send_event()` sees an active listener (`ret == 0` instead of `-ESRCH`)
 * and never spams `<3> zte_power_genl_send_event ... no client was listening...` into dmesg. */
static int zte_pm_genl_open(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    if (fd < 0) return -1;
    int rcv = 256 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));

    struct sockaddr_nl nl;
    memset(&nl, 0, sizeof(nl));
    nl.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&nl, sizeof(nl)) < 0) {
        close(fd);
        return -1;
    }

    /* GENL_ID_CTRL (16) CTRL_CMD_GETFAMILY (3) for CTRL_ATTR_FAMILY_NAME (2) = "zte_power_genl" */
    struct {
        struct nlmsghdr nlh;
        uint8_t cmd;
        uint8_t version;
        uint16_t reserved;
        uint16_t nla_len;
        uint16_t nla_type;
        char fam[16]; /* "zte_power_genl\0" (15) + 1 pad byte = 16 */
    } req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len   = sizeof(req);
    req.nlh.nlmsg_type  = 16; /* GENL_ID_CTRL */
    req.nlh.nlmsg_flags = NLM_F_REQUEST;
    req.nlh.nlmsg_seq   = 1;
    req.cmd             = 3;  /* CTRL_CMD_GETFAMILY */
    req.version         = 1;
    req.nla_len         = 4 + 15;
    req.nla_type        = 2;  /* CTRL_ATTR_FAMILY_NAME */
    memcpy(req.fam, "zte_power_genl", 15);

    if (send(fd, &req, sizeof(req), 0) != (ssize_t)sizeof(req)) {
        close(fd);
        return -1;
    }

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    if (poll(&pfd, 1, 200) <= 0) {
        close(fd);
        return -1;
    }

    uint8_t resp[1024];
    ssize_t rn = recv(fd, resp, sizeof(resp), 0);
    if (rn < 24) {
        close(fd);
        return -1;
    }
    struct nlmsghdr rnh;
    memcpy(&rnh, resp, sizeof(rnh));
    if (rnh.nlmsg_type == NLMSG_ERROR || rnh.nlmsg_len > (uint32_t)rn) {
        close(fd);
        return -1;
    }

    uint32_t grp_id = 0;
    size_t pos = 20, end = rnh.nlmsg_len;
    while (pos + 4 <= end && grp_id == 0) {
        uint16_t alen = 0, atype = 0;
        memcpy(&alen, resp + pos, 2);
        memcpy(&atype, resp + pos + 2, 2);
        if (alen < 4 || pos + alen > end) break;
        if ((atype & 0x3fff) == 7 /* CTRL_ATTR_MCAST_GROUPS */) {
            size_t gpos = pos + 4, gend = pos + alen;
            while (gpos + 4 <= gend && grp_id == 0) {
                uint16_t glen = 0;
                memcpy(&glen, resp + gpos, 2);
                if (glen < 4 || gpos + glen > gend) break;
                int is_ev = 0;
                uint32_t cid = 0;
                size_t ipos = gpos + 4, iend = gpos + glen;
                while (ipos + 4 <= iend) {
                    uint16_t ilen = 0, itype = 0;
                    memcpy(&ilen, resp + ipos, 2);
                    memcpy(&itype, resp + ipos + 2, 2);
                    if (ilen < 4 || ipos + ilen > iend) break;
                    uint16_t t = itype & 0x3fff;
                    if (t == 1 /* CTRL_ATTR_MCAST_GRP_NAME */ && ilen >= 10 &&
                        memcmp(resp + ipos + 4, "event\0", 6) == 0) {
                        is_ev = 1;
                    } else if (t == 2 /* CTRL_ATTR_MCAST_GRP_ID */ && ilen >= 8) {
                        memcpy(&cid, resp + ipos + 4, 4);
                    }
                    ipos += ((size_t)ilen + 3u) & ~3u;
                }
                if (is_ev && cid > 0)
                    grp_id = cid;
                gpos += ((size_t)glen + 3u) & ~3u;
            }
        }
        pos += ((size_t)alen + 3u) & ~3u;
    }

    if (grp_id == 0 ||
        setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &grp_id, sizeof(grp_id)) < 0) {
        close(fd);
        return -1;
    }

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    return fd;
}

static void zte_pm_genl_drain(int fd)
{
    if (fd < 0) return;
    char buf[1024];
    while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
}
#endif

typedef struct {
    int      page;
    int      subpage;
    int      parent_sub;
    int      scroll_y;
    int      max_scroll_y;
    int      in_cover;
    float    cover_y;
    int      cover_anim; /* 0=none, 1=slide-out unlock, -1=spring-back */
    int      has_cover_target;
    int      cover_unlock_target;
    char     cover_tapped_key[NOTIF_KEY_CAP];
    int      cover_tapped_sms_idx;
    int      cover_notif_idx;
    int      cover_notif_cnt;
    char     dismissed_notifs[MAX_DISMISSED_NOTIFS][NOTIF_KEY_CAP];
    int      dismissed_n;
    char     read_sms_keys[MAX_READ_SMS][NOTIF_KEY_CAP];
    int      read_sms_n;
    int      in_shade;
    float    shade_y;    /* -GFX_H = closed, 0 = fully open */
    int      shade_anim; /* 0=none, 1=open-down, -1=close-up */
    int      shade_scroll_y;
    int      shade_max_scroll;
    int      shade_swipe_idx;
    int      shade_notif_dx;
    int      locked;
    int      pin_edit;
    char     pin_buf[8];
    int      pin_err;
    int      qr_modal;
    int      wifi_band_tab; /* 0=2.4G, 1=5G, 2=6G */
    int      chprobe_band_tab; /* 0=2.4G, 1=5G, 2=6G */
    int      pwr_sheet;
    int      sleep_req;
    int      pwr_arm_act;
    uint32_t pwr_arm_until;
    int      pwr_exec_act;
    uint32_t pwr_exec_since;
    int      reveal_key;
    int      nbr_arm_nr;
    int      nbr_arm_pci;
    long     nbr_arm_arfcn;
    uint32_t nbr_arm_until;
    int      nbr_filter; /* 0=all, 1=inter+scc, 2=intra */
    int      sms_sel_idx;
    int      sms_list_scroll_y;
    int      sms_return_parent;
    int      net_traf_scroll_x;
    uint32_t nr_mask;
    uint32_t lte_mask;
    int      bands_seeded;
    int      plmn_manual_tab;
    int      plmn_arm_idx;
    uint32_t plmn_arm_until;
    int      apn_kb_open;
    int      apn_kb_upper;
    char     apn_edit_buf[64];
    char     toast[96];
    uint32_t toast_until;
} ui_nav_t;

static uint32_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static uint64_t mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}

static void show_toast(ui_nav_t *nv, const char *msg, uint32_t now_ms)
{
    snprintf(nv->toast, sizeof(nv->toast), "%s", msg);
    nv->toast_until = ms_deadline(now_ms, 2200);
}

static size_t utf8_safe_clen(const char *s)
{
    unsigned char c = (unsigned char)s[0];
    if (c == 0) return 0;
    if (c < 0x80) return 1;
    size_t want = ((c & 0xE0) == 0xC0) ? 2 : (((c & 0xF0) == 0xE0) ? 3 : (((c & 0xF8) == 0xF0) ? 4 : 1));
    for (size_t k = 1; k < want; k++) {
        if (((unsigned char)s[k] & 0xC0) != 0x80)
            return 1;
    }
    if (want == 4 && c == 0xF0 && (unsigned char)s[1] == 0x9F && (unsigned char)s[2] == 0x87 &&
        (unsigned char)s[4] == 0xF0 && (unsigned char)s[5] == 0x9F && (unsigned char)s[6] == 0x87 &&
        ((unsigned char)s[7] & 0xC0) == 0x80) {
        return 8; /* Keep valid 2-codepoint Regional Indicator flag pair atomic */
    }
    return want;
}

/* UTF-8 character-boundary safe pixel-width truncation */
static void utf8_fit_px(char *dst, size_t cap, const char *src, int font, int size_px, int max_px)
{
    char alias_tmp[256];
    if (!src || !*src || cap == 0) { if (cap) dst[0] = 0; return; }
    if (dst == src) {
        size_t sl = strlen(src);
        if (sl >= sizeof(alias_tmp)) sl = sizeof(alias_tmp) - 1;
        memcpy(alias_tmp, src, sl);
        alias_tmp[sl] = 0;
        src = alias_tmp;
    }
    if (gfx_text_width(font, size_px, src) <= max_px) {
        snprintf(dst, cap, "%s", src);
        return;
    }
    if (cap < 4) { dst[0] = 0; return; }
    size_t i = 0, last_good = 0;
    while (src[i]) {
        size_t clen = utf8_safe_clen(src + i);
        if (clen == 0 || i + clen >= cap - 3) break;
        memcpy(dst, src, i + clen);
        strcpy(dst + i + clen, "...");
        if (gfx_text_width(font, size_px, dst) > max_px) break;
        last_good = i + clen;
        i += clen;
    }
    memcpy(dst, src, last_good);
    strcpy(dst + last_good, "...");
}

/* UTF-8 character-boundary & ASCII-word-friendly multi-line pixel wrapper */
static int utf8_wrap_lines(const char *src, int font, int size_px, int max_px,
                           char lines[][128], int max_lines)
{
    if (!src || !*src || max_lines <= 0) return 0;
    int n = 0;
    const char *p = src;
    while (*p && n < max_lines) {
        while (*p == ' ' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        if (n == max_lines - 1) {
            utf8_fit_px(lines[n], 128, p, font, size_px, max_px);
            n++;
            break;
        }
        size_t i = 0, last_good = 0, last_break = 0;
        while (p[i] && p[i] != '\n') {
            size_t clen = utf8_safe_clen(p + i);
            if (clen == 0 || i + clen >= 124) break;
            memcpy(lines[n], p, i + clen);
            lines[n][i + clen] = '\0';
            if (gfx_text_width(font, size_px, lines[n]) > max_px && last_good > 0)
                break;
            last_good = i + clen;
            unsigned char ch = (unsigned char)p[i];
            unsigned char nxt = (unsigned char)p[i + clen];
            if (clen > 1 || ch == ' ' || ch == '-' || ch == '/' || ch == ':' ||
                ch == ',' || ch == ';' || nxt >= 0x80 || nxt == '\0' || nxt == '\n') {
                last_break = last_good;
            }
            i += clen;
        }
        size_t take = last_good;
        if (p[take] && p[take] != '\n' && last_break > 0 && (last_good - last_break) <= 14)
            take = last_break;
        if (take == 0) break;
        memcpy(lines[n], p, take);
        lines[n][take] = '\0';
        p += take;
        n++;
    }
    return n;
}

/* Authentic 3GPP Operator Name Display (UE-Logo / NITZ / SPN / EONS) without synthetic translations */
static const char *short_carrier(const u60_state_t *s)
{
    if (s->operator_short[0]) return s->operator_short;
    if (s->operator_zh[0]) return s->operator_zh;
    if (s->spn[0]) return s->spn;
    if (s->plmn_name[0]) return s->plmn_name;
    return "5G";
}

static const char *clean_carrier(const u60_state_t *s)
{
    if (s->operator_zh[0]) return s->operator_zh;
    if (s->spn[0]) return s->spn;
    if (s->plmn_name[0]) return s->plmn_name;
    return "未知运营商";
}

/* Crisp compact 'R' badge for cellular roaming (high contrast on both dark & light themes) */
static int draw_roam_r(gfx_ctx_t *g, int x_left, int cy)
{
    gfx_round_rect(g, x_left, cy - 7, 14, 14, 4, RGB(217, 119, 6), 225, RGB(251, 191, 36), 120);
    gfx_text_vcenter(g, FONT_NUM, 11, x_left + 7, cy, "R", RGB(255, 255, 255), 255, ALIGN_CENTER);
    return 14;
}

/* 0=battery, 1=charging, 2=direct bypass/chg_suspend, 3=OTG reverse power */
static int power_mode_kind(const u60_state_t *s)
{
    if (s->otg_out || !strcmp(s->power_mode, "otg")) return 3;
    if (!strcmp(s->power_mode, "direct") || (s->plugged && (s->chg_suspend || !s->charging))) return 2;
    if (s->charging || !strcmp(s->power_mode, "charging")) return 1;
    return 0;
}

static int traffic_used_pct(const u60_state_t *s)
{
    if (s->quota_gb <= 0) return 0;
    double q_bytes = (double)s->quota_gb * 1073741824.0;
    int pct = (int)(((double)s->month_bytes * 100.0) / q_bytes);
    if (pct < 0) pct = 0;
    if (pct > 999) pct = 999;
    return pct;
}

static int is_traffic_warn(const u60_state_t *s)
{
    if (s->quota_gb <= 0) return 0;
    int wp = (s->warn_pct >= 10 && s->warn_pct <= 100) ? s->warn_pct : 80;
    return traffic_used_pct(s) >= wp;
}

static void count_rat_carriers(const u60_state_t *s, int *out_nr, int *out_lte)
{
    int nr = 0, lte = 0;
    for (int i = 0; i < s->carrier_n; i++) {
        const char *r = s->carriers[i].rat;
        const char *b = s->carriers[i].band;
        if (strstr(r, "5g") || strstr(r, "NR") || b[0] == 'n')
            nr++;
        else if (strstr(r, "lte") || strstr(r, "LTE") || b[0] == 'B')
            lte++;
    }
    if (out_nr)  *out_nr  = nr;
    if (out_lte) *out_lte = lte;
}

/*
 * Canonical Cellular RAT label for the 320x480 screen:
 *   - "4G"     : 4G LTE
 *   - "5G NSA" : 5G Non-Standalone (EN-DC: LTE anchor + single NR carrier)
 *   - "5G"     : 5G SA Single Carrier (1CC)
 *   - "5G+"    : 5G Dual-Carrier Aggregation (2CC)
 *   - "5GA"    : 5G Three-Carrier (or more) Aggregation (3CC+)
 *   - "无网"   : Unregistered / No service
 */
static const char *norm_rat_label(const u60_state_t *s)
{
    if (!s->registered && (!s->rat[0] || strstr(s->rat, "无") || strstr(s->rat, "搜")))
        return "无网";

    int nr_cc = 0, lte_cc = 0;
    count_rat_carriers(s, &nr_cc, &lte_cc);

    int has_5g  = (nr_cc > 0) || (strstr(s->rat, "5G") != NULL);
    int has_nsa = (strstr(s->rat, "NSA") != NULL) || (nr_cc > 0 && lte_cc > 0);
    int has_lte = (lte_cc > 0) || (strstr(s->rat, "4G") != NULL) || (strstr(s->rat, "LTE") != NULL);

    if (has_5g) {
        if (nr_cc >= 3 || strstr(s->rat, "5GA") || strstr(s->rat, "5G-A"))
            return "5GA";
        if (nr_cc == 2 || strstr(s->rat, "5G+"))
            return "5G+";
        if (has_nsa)
            return "5G NSA";
        return "5G";
    }
    if (has_lte)
        return "4G";
    return s->registered ? "4G" : "无网";
}

/* Estimate single-carrier 3GPP channel width (MHz) when live QMI bandwidth TLV is 0 */
static int est_band_bw_mhz(const char *band, int mcc)
{
    if (!band || !*band) return 0;
    char pfx = (char)toupper((unsigned char)band[0]);
    int num = atoi(band + ((isalpha((unsigned char)band[0])) ? 1 : 0));
    if (pfx == 'N') {
        if (num == 41 || num == 77 || num == 78 || num == 79 || num == 48)
            return (mcc == 454 || mcc == 450) ? 80 : 100;
        if (num == 38 || num == 40) return 50;
        if (num == 28) return 30;
        if (num == 1 || num == 3 || num == 7 || num == 25 || num == 66 || num == 75) return 20;
        if (num == 5 || num == 8 || num == 12 || num == 20 || num == 26 || num == 71) return 15;
        return 40;
    }
    if (pfx == 'B') {
        if (num == 1 || num == 3 || num == 4 || num == 7 ||
            (num >= 38 && num <= 43) || num == 48 || num == 66) return 20;
        return 10;
    }
    return 10;
}

/*
 * 3GPP Rel-15..18 + Operator-Spectrum-Calibrated Carrier Bandwidth Progress (0..100%):
 *   - Supports 4G / 4G+ / 5G / 5G NSA / 5G+ / 5GA on Qualcomm SDX75 (up to 300 MHz Sub-6GHz FR1)
 *   - Serving-PLMN aware (roaming-accurate):
 *       * CMCC / CBN (460-00/02/04/07/08/13/15/20): 200 MHz macro ceiling (N41 160M + N28 30M = 190M -> 96%),
 *         auto-expanding to 260/300 MHz when 4.9GHz N79 (100M) or 4CC is aggregated.
 *       * CU / CT (460-01/03/05/06/09/11/12): 240 MHz 3CC ceiling (N78 200M + N1 40/50M -> 100%),
 *         auto-expanding to 300 MHz on 3x N78 (3.3G+3.5G).
 *       * US / CA / JP (310..316, 302, 440, 441): 240..300 MHz multi-band ceiling.
 *       * HK / MO / TW / KR / SG / EU / UK / AU & Global (454, 455, 466, 450, 525, 2xx, etc.): 200..300 MHz.
 *   - Smooth 2-segment monotonic curve:
 *       * 0..40 MHz (4G / 4G+ 2CC / FDD 5G): 8%..28% so narrowband 4G (5/10/20M) is crisp & proportional.
 *       * 40..ref_max MHz (5G 1CC / 5G NSA / 5G+ 2CC / 5GA 3CC+): 28%..100%.
 */
static int calc_carrier_bw_pct(const u60_state_t *s)
{
    if (!s->registered) return 0;

    int mcc = s->mcc[0] ? atoi(s->mcc) : 0;
    int mnc = s->mnc[0] ? atoi(s->mnc) : -1;
    if (mcc == 0 && strlen(s->imsi) >= 5 &&
        isdigit((unsigned char)s->imsi[0]) && isdigit((unsigned char)s->imsi[1]) && isdigit((unsigned char)s->imsi[2])) {
        char mb[4] = { s->imsi[0], s->imsi[1], s->imsi[2], 0 };
        char nb[3] = { s->imsi[3], s->imsi[4], 0 };
        mcc = atoi(mb);
        if (isdigit((unsigned char)nb[0]) && isdigit((unsigned char)nb[1]))
            mnc = atoi(nb);
    }

    int has_n79 = 0;
    int est_bw = 0;
    if (s->carrier_n > 0) {
        for (int i = 0; i < s->carrier_n; i++) {
            const char *cb = s->carriers[i].band;
            if ((cb[0] == 'n' || cb[0] == 'N') && atoi(cb + 1) == 79)
                has_n79 = 1;
            est_bw += (s->carriers[i].bw_mhz > 0) ? s->carriers[i].bw_mhz : est_band_bw_mhz(cb, mcc);
        }
    } else if (s->band[0] && strcmp(s->band, "--") != 0) {
        const char *p = s->band;
        while (*p) {
            while (*p == '+' || *p == ' ') p++;
            if (!*p) break;
            char tok[16];
            size_t ti = 0;
            while (*p && *p != '+' && *p != ' ' && ti + 1 < sizeof(tok))
                tok[ti++] = *p++;
            tok[ti] = 0;
            while (*p && *p != '+') p++;
            if ((tok[0] == 'n' || tok[0] == 'N') && atoi(tok + 1) == 79)
                has_n79 = 1;
            est_bw += est_band_bw_mhz(tok, mcc);
        }
    }

    int bw = (s->bw_mhz > 0) ? s->bw_mhz : est_bw;
    if (bw <= 0)
        bw = (strstr(s->rat, "5G") != NULL) ? 80 : 20;

    int is_cmcc_cbn = 0, is_cu_ct = 0;
    if (mcc == 460) {
        if (mnc == 0 || mnc == 2 || mnc == 4 || mnc == 7 || mnc == 8 || mnc == 13 || mnc == 15 || mnc == 20)
            is_cmcc_cbn = 1;
        else if (mnc == 1 || mnc == 3 || mnc == 5 || mnc == 6 || mnc == 9 || mnc == 11 || mnc == 12)
            is_cu_ct = 1;
    }
    if (!is_cmcc_cbn && !is_cu_ct && (mcc == 460 || mcc == 0)) {
        if (strstr(s->operator_zh, "移动") || strstr(s->operator_zh, "广电") || strstr(s->spn, "CMCC"))
            is_cmcc_cbn = 1;
        else if (strstr(s->operator_zh, "联通") || strstr(s->operator_zh, "电信"))
            is_cu_ct = 1;
    }

    int ref_max = 200;
    if (is_cmcc_cbn) {
        if (has_n79 || bw > 200)
            ref_max = (bw > 260) ? 300 : 260;
        else
            ref_max = 200;
    } else if (is_cu_ct) {
        ref_max = (bw > 250) ? 300 : 240;
    } else if ((mcc >= 310 && mcc <= 316) || mcc == 302 || mcc == 440 || mcc == 441) {
        ref_max = (bw > 240) ? 300 : 240;
    } else {
        ref_max = (bw > 200) ? ((bw > 250) ? 300 : 250) : 200;
    }

    int pct;
    if (bw <= 40) {
        pct = 6 + (bw * 22 + 20) / 40;
    } else if (bw >= ref_max) {
        pct = 100;
    } else {
        pct = 28 + ((bw - 40) * 72 + (ref_max - 40) / 2) / (ref_max - 40);
    }
    if (pct < 8) pct = 8;
    if (pct > 100) pct = 100;
    return pct;
}

/* Format uppercase band aggregation string for Lockscreen Ring 2, e.g. "N41 + N41 + N28" */
static void fmt_cover_band_label(const u60_state_t *s, int spaced, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!s->registered) {
        snprintf(out, cap, "%s", (!strcmp(s->sim_state, "absent") || !s->iccid[0]) ? "无 SIM 卡" : "无信号");
        return;
    }

    const char *sep = spaced ? " + " : "+";
    size_t pos = 0;
    int added = 0;

    if (s->carrier_n > 0) {
        for (int i = 0; i < s->carrier_n; i++) {
            const char *cb = s->carriers[i].band;
            if (!cb || !*cb || !strcmp(cb, "--")) continue;
            char up[16];
            size_t j = 0;
            while (cb[j] && j + 1 < sizeof(up)) {
                up[j] = (char)toupper((unsigned char)cb[j]);
                j++;
            }
            up[j] = 0;
            int n = snprintf(out + pos, cap - pos, "%s%s", added ? sep : "", up);
            if (n < 0 || (size_t)n >= cap - pos) break;
            pos += (size_t)n;
            added++;
        }
    }

    if (!added && s->band[0] && strcmp(s->band, "--") != 0) {
        const char *p = s->band;
        while (*p) {
            while (*p == '+' || *p == ' ') p++;
            if (!*p) break;
            char up[16];
            size_t j = 0;
            while (*p && *p != '+' && *p != ' ' && j + 1 < sizeof(up))
                up[j++] = (char)toupper((unsigned char)*p++);
            up[j] = 0;
            while (*p && *p != '+') p++;
            if (j == 0) continue;
            int n = snprintf(out + pos, cap - pos, "%s%s", added ? sep : "", up);
            if (n < 0 || (size_t)n >= cap - pos) break;
            pos += (size_t)n;
            added++;
        }
    }

    if (!added)
        snprintf(out, cap, "%s", norm_rat_label(s));
}

static void fmt_clock(char *hm, size_t hm_cap, char *date_s, size_t d_cap)
{
    static const char *const wdays[] = { "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六" };
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (hm) snprintf(hm, hm_cap, "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    if (date_s) snprintf(date_s, d_cap, "%d月%d日  %s",
                         tmv.tm_mon + 1, tmv.tm_mday, wdays[tmv.tm_wday % 7]);
}

static void fmt_speed_parts(long bps, int mb_s, char *val_out, size_t vcap, char *unit_out, size_t ucap)
{
    if (mb_s) {
        double Bps = (double)bps / 8.0;
        if (Bps >= 1048576.0) {
            snprintf(val_out, vcap, "%.1f", Bps / 1048576.0);
            snprintf(unit_out, ucap, "MB/s");
        } else if (Bps >= 1024.0) {
            snprintf(val_out, vcap, "%.1f", Bps / 1024.0);
            snprintf(unit_out, ucap, "KB/s");
        } else {
            snprintf(val_out, vcap, "%.0f", Bps);
            snprintf(unit_out, ucap, "B/s");
        }
    } else {
        double f = (double)bps;
        if (f >= 1e9) {
            snprintf(val_out, vcap, "%.2f", f / 1e9);
            snprintf(unit_out, ucap, "Gbps");
        } else if (f >= 1e6) {
            snprintf(val_out, vcap, "%.1f", f / 1e6);
            snprintf(unit_out, ucap, "Mbps");
        } else if (f >= 1e3) {
            snprintf(val_out, vcap, "%.1f", f / 1e3);
            snprintf(unit_out, ucap, "Kbps");
        } else {
            snprintf(val_out, vcap, "%.1f", f / 1000.0);
            snprintf(unit_out, ucap, "Kbps");
        }
    }
}

static void fmt_bytes_parts(uint64_t b, char *val_out, size_t vcap, char *unit_out, size_t ucap)
{
    double gb = (double)b / (1024.0 * 1024.0 * 1024.0);
    double mb = (double)b / (1024.0 * 1024.0);
    if (gb >= 100.0) {
        snprintf(val_out, vcap, "%.0f", gb);
        snprintf(unit_out, ucap, "GB");
    } else if (gb >= 1.0) {
        snprintf(val_out, vcap, "%.1f", gb);
        snprintf(unit_out, ucap, "GB");
    } else if (mb >= 10.0) {
        snprintf(val_out, vcap, "%.0f", mb);
        snprintf(unit_out, ucap, "MB");
    } else {
        snprintf(val_out, vcap, "%.1f", mb);
        snprintf(unit_out, ucap, "MB");
    }
}

static void fmt_bytes_str(uint64_t b, char *out, size_t cap)
{
    double gb = (double)b / (1024.0 * 1024.0 * 1024.0);
    double mb = (double)b / (1024.0 * 1024.0);
    if (gb >= 1.0) snprintf(out, cap, "%.2f GB", gb);
    else snprintf(out, cap, "%.0f MB", mb);
}

static double calc_est_radio_w(const u60_state_t *s)
{
    double radio_w = 0.65;
    if (!s->airplane_mode && s->registered) {
        radio_w += s->data_enabled ? 0.65 : 0.30;
        if (s->data_enabled && s->carrier_n >= 2) radio_w += 0.15;
        if ((s->rx_bps + s->tx_bps) > 5000000L) radio_w += 0.35;
    }
    if (!s->wifi_idle_sleeping) {
        if (s->wf_up[0] || s->wf_en[0]) radio_w += 0.35;
        if (s->wf_up[1] || s->wf_en[1]) radio_w += 0.55;
        if (s->wf_up[2] || s->wf_en[2]) radio_w += 0.65;
    } else if (s->rep_enabled) {
        radio_w += 0.45;
    }
    return radio_w;
}

static void fmt_est_battery_time(const u60_state_t *s, int pkind, char *out, size_t cap, double *out_dis_w)
{
    static double   g_ema_dis_w    = 0.0;
    static double   g_ema_chg_w    = 0.0;
    static double   g_ema_otg_w    = 0.0;
    static double   g_ema_dir_w    = 0.0;
    static uint32_t g_last_ema_ms  = 0;
    static uint32_t g_seen_wake_ms = 0;
    static int      g_last_pkind   = -1;
    static int      g_disp_rem_min = 0;
    static int      g_disp_bat_pct = -1;

    uint32_t now_ms = mono_ms();
    int tick_ema = (g_last_ema_ms == 0 || (now_ms - g_last_ema_ms) >= 1500u || pkind != g_last_pkind);
    if (tick_ema)
        g_last_ema_ms = now_ms;
    if (pkind != g_last_pkind) {
        g_disp_rem_min = 0;
        g_last_pkind = pkind;
    }

    double full_mah = (s->bat_cap_mah >= 5000) ? (double)s->bat_cap_mah : 10000.0;
    double full_wh  = (full_mah / 1000.0) * 3.85;
    double radio_w  = calc_est_radio_w(s);
    if (out_dis_w) *out_dis_w = radio_w;

    /* Mode 2: 直供电时 -> 当前设备功耗约 xx W */
    if (pkind == 2) {
        double raw_w = (s->usb_power_w >= 0.25) ? s->usb_power_w :
                       ((s->power_w >= 0.25) ? s->power_w : radio_w);
        if (raw_w < 0.50) raw_w = 0.50;
        if (raw_w > 24.0) raw_w = 24.0;
        if (g_ema_dir_w <= 0.1 || fabs(raw_w - g_ema_dir_w) > 2.5)
            g_ema_dir_w = raw_w;
        else if (tick_ema)
            g_ema_dir_w = g_ema_dir_w * 0.82 + raw_w * 0.18;
        snprintf(out, cap, "当前设备功耗约 %.1f W", g_ema_dir_w);
        return;
    }

    /* Mode 1: 充电时 -> 预计 xx 时 xx 分充满 */
    if (pkind == 1) {
        if (s->bat_pct >= 100) {
            snprintf(out, cap, "即将充满");
            return;
        }
        double chg_w;
        if (s->bat_power_w >= 0.80) {
            chg_w = s->bat_power_w;
        } else if (s->usb_power_w > radio_w + 0.80) {
            chg_w = (s->usb_power_w * 0.88) - radio_w;
        } else if (s->power_w >= 1.50) {
            chg_w = s->power_w * 0.85 - radio_w;
            if (chg_w < 1.0) chg_w = 1.0;
        } else {
            chg_w = 7.5;
        }
        if (chg_w < 0.80) chg_w = 0.80;
        if (chg_w > 32.0) chg_w = 32.0;
        if (g_ema_chg_w <= 0.1 || fabs(chg_w - g_ema_chg_w) > 3.5)
            g_ema_chg_w = chg_w;
        else if (tick_ema)
            g_ema_chg_w = g_ema_chg_w * 0.84 + chg_w * 0.16;

        double need_wh   = full_wh * ((100.0 - (double)s->bat_pct) / 100.0);
        double cv_factor = (s->bat_pct >= 85) ? 1.32 : 1.12;
        int ttf_min = (int)((need_wh / g_ema_chg_w) * 60.0 * cv_factor + 0.5);
        if (ttf_min < 1) ttf_min = 1;
        if (ttf_min > 24 * 60) ttf_min = 24 * 60;
        if (ttf_min >= 60)
            snprintf(out, cap, "预计 %d 时 %d 分充满", ttf_min / 60, ttf_min % 60);
        else
            snprintf(out, cap, "预计 %d 分充满", ttf_min);
        return;
    }

    if (s->bat_pct <= 0) {
        snprintf(out, cap, (pkind == 3) ? "电量过低已停止供电" : "电量即将耗尽");
        return;
    }

    double rem_wh = full_wh * ((double)s->bat_pct / 100.0);

    /* Mode 3: 对外部放电时 -> 预计可供电 xx 时 xx 分 */
    if (pkind == 3) {
        double otg_w = (s->bat_power_w >= 0.65) ? s->bat_power_w :
                       ((s->power_w >= 0.65) ? s->power_w :
                        (radio_w + ((s->rev_chg_mode == 2) ? 12.0 : 3.5)));
        if (otg_w < 0.80) otg_w = 0.80;
        if (otg_w > 26.0) otg_w = 26.0;
        if (g_ema_otg_w <= 0.1 || fabs(otg_w - g_ema_otg_w) > 3.0)
            g_ema_otg_w = otg_w;
        else if (tick_ema)
            g_ema_otg_w = g_ema_otg_w * 0.84 + otg_w * 0.16;

        int rem_min = (int)((rem_wh / g_ema_otg_w) * 60.0 + 0.5);
        if (rem_min < 1) rem_min = 1;
        if (rem_min > 72 * 60) rem_min = 72 * 60;
        if (rem_min >= 60)
            snprintf(out, cap, "预计可供电 %d 时 %d 分", rem_min / 60, rem_min % 60);
        else
            snprintf(out, cap, "预计可供电 %d 分", rem_min);
        return;
    }

    /* Mode 0: 本机放电时 -> 预计可用 xx 时 xx 分
     * Guard against PMIC fuel-gauge Coulomb-counter RC lag (~25s) right after waking from
     * deep sleep / Wi-Fi idle-sleep so pre-wake sleep draw (0.02..0.9W) never causes a high
     * initial hour estimate that visibly counts down after waking the screen! */
    if (g_screen_wake_ms != 0 && g_screen_wake_ms != g_seen_wake_ms) {
        g_seen_wake_ms = g_screen_wake_ms;
        if (g_ema_dis_w < radio_w * 0.90) {
            g_ema_dis_w = (s->bat_power_w > radio_w) ? s->bat_power_w : radio_w;
            g_disp_rem_min = 0;
        }
    }
    int in_warmup = (g_screen_wake_ms != 0 && (now_ms - g_screen_wake_ms) < 28000u) ||
                    (s->wf_cmd_ms != 0 && (now_ms - s->wf_cmd_ms) < 25000u);
    double meas_w = (s->bat_power_w >= 0.45) ? s->bat_power_w :
                    ((s->power_w >= 0.45) ? s->power_w : radio_w);
    double min_floor = in_warmup ? (radio_w * 0.95) : (radio_w * 0.68);
    double dis_w = (meas_w < min_floor) ? (in_warmup ? radio_w : min_floor) : meas_w;
    if (dis_w < 0.65) dis_w = 0.65;
    if (dis_w > 22.0) dis_w = 22.0;
    if (g_ema_dis_w <= 0.1 || fabs(dis_w - g_ema_dis_w) > 3.5)
        g_ema_dis_w = dis_w;
    else if (tick_ema)
        g_ema_dis_w = g_ema_dis_w * 0.85 + dis_w * 0.15;
    if (out_dis_w) *out_dis_w = g_ema_dis_w;

    int raw_min = (int)((rem_wh / g_ema_dis_w) * 60.0 + 0.5);
    if (raw_min < 1) raw_min = 1;
    if (raw_min > 72 * 60) raw_min = 72 * 60;
    int hyst = (raw_min >= 180) ? 4 : ((raw_min >= 60) ? 2 : 1);
    if (g_disp_rem_min <= 0 || s->bat_pct != g_disp_bat_pct || abs(raw_min - g_disp_rem_min) >= hyst) {
        g_disp_rem_min = raw_min;
        g_disp_bat_pct = s->bat_pct;
    }
    int rem_min = g_disp_rem_min;
    if (rem_min >= 60)
        snprintf(out, cap, "预计可用 %d 时 %d 分", rem_min / 60, rem_min % 60);
    else
        snprintf(out, cap, "预计可用 %d 分", rem_min);
}

static int csv_has_num(const char *csv, int target)
{
    if (!csv || !*csv) return 0;
    const char *p = csv;
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        const char *tok_end = p;
        while (*tok_end && *tok_end != ',') tok_end++;
        const char *num_p = tok_end;
        while (num_p > p && isspace((unsigned char)num_p[-1])) num_p--;
        const char *num_e = num_p;
        while (num_p > p && isdigit((unsigned char)num_p[-1])) num_p--;
        if (num_p < num_e) {
            long v = strtol(num_p, NULL, 10);
            if ((int)v == target) return 1;
        }
        p = (*tok_end == ',') ? (tok_end + 1) : tok_end;
    }
    return 0;
}

static void seed_band_masks(ui_nav_t *nv, const u60_state_t *s)
{
    nv->nr_mask = 0;
    nv->lte_mask = 0;
    for (int i = 0; i < NR_BAND_CNT; i++)
        if (!s->nr_sa_bands[0] || csv_has_num(s->nr_sa_bands, NR_BAND_LIST[i])) nv->nr_mask |= (1u << i);
    for (int i = 0; i < LTE_BAND_CNT; i++)
        if (!s->lte_bands[0] || csv_has_num(s->lte_bands, LTE_BAND_LIST[i])) nv->lte_mask |= (1u << i);
    nv->bands_seeded = 1;
}

static int is_bands_custom_locked(const u60_state_t *s)
{
    if (s->nr_sa_bands[0]) {
        int on = 0;
        for (int i = 0; i < NR_BAND_CNT; i++)
            if (csv_has_num(s->nr_sa_bands, NR_BAND_LIST[i])) on++;
        if (on > 0 && on < NR_BAND_CNT) return 1;
    }
    if (s->lte_bands[0]) {
        int on = 0;
        for (int i = 0; i < LTE_BAND_CNT; i++)
            if (csv_has_num(s->lte_bands, LTE_BAND_LIST[i])) on++;
        if (on > 0 && on < LTE_BAND_CNT) return 1;
    }
    return 0;
}

/* ---- Top Status Bar & Bottom Page Dots ---- */
static int draw_main_statusbar(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char hm[16];
    fmt_clock(hm, sizeof(hm), NULL, 0);
    int cy = 14;
    int pkind = power_mode_kind(s);

    /* Left: Crisp Oswald Clock */
    gfx_text_vcenter(g, FONT_NUM, 16, 12, cy, hm, th->txt_main, 255, ALIGN_LEFT);

    /* Right-to-left layout: Battery -> optional % -> Data Triangles + Signal Bars -> [R] -> RAT -> optional Repeater */
    int rx = 308;
    int bat_x = rx - 25;
    gfx_status_battery(g, bat_x, cy, s->bat_pct, pkind != 0, pkind == 1, th->is_light);
    rx = bat_x - 5;

    if (s->show_bat_pct) {
        char bp[16];
        if (pkind == 3) snprintf(bp, sizeof(bp), "OTG %d%%", s->bat_pct);
        else snprintf(bp, sizeof(bp), "%d%%", s->bat_pct);
        int pw = gfx_text_vcenter(g, (pkind == 3) ? FONT_UI : FONT_NUM,
                                  (pkind == 3) ? 11 : 14, rx, cy, bp, th->txt_main, 255, ALIGN_RIGHT);
        rx -= pw + 5;
    }

    if (s->airplane_mode) {
        gfx_status_airplane(g, (float)(rx - 7), (float)cy, RGB(245, 158, 11));
        rx -= 19;
        if (s->rep_state > 0) {
            int rep_x = rx - 15;
            gfx_status_repeater(g, rep_x, cy, s->rep_state == 1, th->txt_main, th->is_light);
            rx = rep_x - 4;
        }
        return rx;
    }

    if (s->data_enabled && s->registered) {
        int data_x = rx - 7;
        gfx_status_data_arrows(g, data_x, cy, s->wan_up,
                               s->tx_bps >= 512, s->rx_bps >= 512, th->txt_main);
        rx = data_x - 3;
    }

    int sig_x = rx - 15;
    gfx_status_signal(g, sig_x, cy, s->registered ? s->bars : 0, th->txt_main);
    rx = sig_x - 5;

    if (s->registered && s->roaming) {
        draw_roam_r(g, rx - 14, cy);
        rx -= 18;
    }

    const char *rat_s = norm_rat_label(s);
    int rat_font = (!strcmp(rat_s, "无网")) ? FONT_UI : FONT_NUM;
    int rat_sz   = (!strcmp(rat_s, "无网")) ? 12 : ((strlen(rat_s) >= 6) ? 13 : 14);
    int rat_w    = gfx_text_vcenter(g, rat_font, rat_sz, rx, cy, rat_s, th->txt_main, 255, ALIGN_RIGHT);
    rx -= rat_w + 5;

    if (s->registered && s->hst_mode && rx > 80) {
        int hst_x = rx - 15;
        gfx_status_hst(g, hst_x, cy, th->txt_main, th->is_light);
        rx = hst_x - 4;
    }

    if (s->rep_state > 0) {
        int rep_x = rx - 15;
        gfx_status_repeater(g, rep_x, cy, s->rep_state == 1, th->txt_main, th->is_light);
        rx = rep_x - 4;
    }
    return rx;
}

static void draw_page_dots(gfx_ctx_t *g, int active_page, const gfx_theme_t *th)
{
    int dot_w = 4, act_w = 14, gap = 6;
    int total_w = act_w + (NUM_PAGES - 1) * dot_w + (NUM_PAGES - 1) * gap;
    int x = (GFX_W - total_w) / 2;
    int y = 468;

    for (int i = 0; i < NUM_PAGES; i++) {
        int w = (i == active_page) ? act_w : dot_w;
        gfx_col_t c = (i == active_page) ? th->txt_main : th->txt_muted;
        int a = (i == active_page) ? 245 : 95;
        gfx_round_rect(g, x, y, w, 4, 2, c, a, 0, 0);
        gfx_hit_add(g, x - 4, y - 10, w + 8, 20, ACT_GOTO_PAGE, i);
        x += w + gap;
    }
}

typedef struct {
    int       icon_kind; /* -1 = glass phone icon, else ICON_BELL / ICON_CHIP / ICON_CLOCK / ICON_LEAF */
    gfx_col_t badge_col;
    long      sort_ts;   /* Chronological timestamp for newest-to-oldest ordering */
    char      key[NOTIF_KEY_CAP];
    char      title[64];
    char      rtag[24];
    char      line1[96];
    char      line2[96];
    int       target_sub;
    int       target_page;
    int       sms_idx;   /* >= 0 for SMS items, -1 for non-SMS notifications */
} cover_notif_t;

typedef struct {
    char     key[NOTIF_KEY_CAP];
    uint64_t mono_s;
    time_t   wall_ts;
} notif_seen_t;

static notif_seen_t g_notif_seen[32];
static int          g_notif_seen_n = 0;
static int          g_persist_dismissed = 0;

static void save_seen_notifs(void)
{
    if (!g_persist_dismissed) return;
    FILE *fp = fopen(NOTIF_SEEN_PATH ".tmp", "w");
    if (!fp) return;
    for (int i = 0; i < g_notif_seen_n; i++) {
        if (g_notif_seen[i].key[0]) {
            fprintf(fp, "%s\t%llu\t%ld\n",
                    g_notif_seen[i].key,
                    (unsigned long long)g_notif_seen[i].mono_s,
                    (long)g_notif_seen[i].wall_ts);
        }
    }
    fclose(fp);
    rename(NOTIF_SEEN_PATH ".tmp", NOTIF_SEEN_PATH);
}

static void load_seen_notifs(void)
{
    FILE *fp = fopen(NOTIF_SEEN_PATH, "r");
    if (!fp) return;
    uint64_t now_mono_s = mono_sec();
    char line[128];
    while (fgets(line, sizeof(line), fp) && g_notif_seen_n < 32) {
        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1++ = '\0';
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = '\0';
        unsigned long long ms = strtoull(t1, NULL, 10);
        long wt = strtol(t2, NULL, 10);
        if (!line[0] || ms > now_mono_s + 5ULL) continue;
        notif_seen_t *e = &g_notif_seen[g_notif_seen_n++];
        snprintf(e->key, sizeof(e->key), "%.*s", (int)(sizeof(e->key) - 1), line);
        e->mono_s = (uint64_t)ms;
        e->wall_ts = (time_t)wt;
    }
    fclose(fp);
}

static int local_day_diff(time_t now_ep, time_t evt_ep, struct tm *ntm_out, struct tm *etm_out)
{
    struct tm ntm, etm;
    localtime_r(&now_ep, &ntm);
    localtime_r(&evt_ep, &etm);
    if (ntm_out) *ntm_out = ntm;
    if (etm_out) *etm_out = etm;

    struct tm n_noon = ntm, e_noon = etm;
    n_noon.tm_hour = 12; n_noon.tm_min = 0; n_noon.tm_sec = 0; n_noon.tm_isdst = -1;
    e_noon.tm_hour = 12; e_noon.tm_min = 0; e_noon.tm_sec = 0; e_noon.tm_isdst = -1;
    time_t tn = mktime(&n_noon);
    time_t te = mktime(&e_noon);
    if (tn <= 0 || te <= 0 || tn < te) return 0;
    return (int)((tn - te + 43200) / 86400);
}

/* iPhone (iOS zh-CN) Notification Timestamp Ladder:
 *   < 1m          -> "现在"
 *   1m .. 59m     -> "x分钟前" (floor)
 *   1h .. today   -> "x小时前" (floor; also < 4h across midnight)
 *   yesterday     -> "昨天 HH:MM"
 *   2d .. 6d      -> "星期X HH:MM"
 *   >= 7d (year)  -> "M月D日 HH:MM"
 *   previous year -> "YYYY/M/D"
 */
static void fmt_rel_age(char *out, size_t cap, long diff_s, time_t evt_wall,
                        const char *raw_ts, const char *fallback_hm)
{
    static const char *const WDAYS[7] = { "日", "一", "二", "三", "四", "五", "六" };
    if (!out || cap == 0) return;
    if (diff_s < 0) diff_s = 0;

    if (diff_s < 60) {
        snprintf(out, cap, "现在");
        return;
    }
    if (diff_s < 3600) {
        snprintf(out, cap, "%ld分钟前", diff_s / 60);
        return;
    }

    time_t now_wall = time(NULL);
    if (evt_wall > 1700000000 && now_wall > 1700000000) {
        struct tm ntm, etm;
        int ddiff = local_day_diff(now_wall, evt_wall, &ntm, &etm);
        if (ddiff == 0 || (ddiff == 1 && diff_s < 4 * 3600)) {
            snprintf(out, cap, "%ld小时前", diff_s / 3600);
        } else if (ddiff == 1) {
            snprintf(out, cap, "昨天 %02d:%02d", etm.tm_hour, etm.tm_min);
        } else if (ddiff >= 2 && ddiff <= 6) {
            int wd = (etm.tm_wday >= 0 && etm.tm_wday < 7) ? etm.tm_wday : 0;
            snprintf(out, cap, "星期%s %02d:%02d", WDAYS[wd], etm.tm_hour, etm.tm_min);
        } else if (ntm.tm_year == etm.tm_year) {
            snprintf(out, cap, "%d月%d日 %02d:%02d",
                     etm.tm_mon + 1, etm.tm_mday, etm.tm_hour, etm.tm_min);
        } else {
            snprintf(out, cap, "%d/%d/%d",
                     etm.tm_year + 1900, etm.tm_mon + 1, etm.tm_mday);
        }
        return;
    }

    if (diff_s < 86400) {
        snprintf(out, cap, "%ld小时前", diff_s / 3600);
    } else if (raw_ts && strlen(raw_ts) >= 16) {
        snprintf(out, cap, "%.11s", raw_ts + 5);
    } else if (fallback_hm && *fallback_hm) {
        snprintf(out, cap, "%s", fallback_hm);
    } else {
        snprintf(out, cap, "%ld天前", diff_s / 86400);
    }
}

static time_t parse_sms_epoch(const char *raw_ts)
{
    if (!raw_ts || strlen(raw_ts) < 16) return 0;
    int yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(raw_ts, "%d-%d-%d %d:%d:%d", &yr, &mo, &dy, &hh, &mm, &ss) >= 5 && yr >= 2020) {
        struct tm tmv;
        memset(&tmv, 0, sizeof(tmv));
        tmv.tm_year = yr - 1900;
        tmv.tm_mon  = mo - 1;
        tmv.tm_mday = dy;
        tmv.tm_hour = hh;
        tmv.tm_min  = mm;
        tmv.tm_sec  = ss;
        tmv.tm_isdst = -1;
        time_t t = mktime(&tmv);
        if (t > 0) return t;
    }
    return 0;
}

static long track_notif_seen(const char *key, const char *fallback_hm, char *rtag_out, size_t rtag_cap)
{
    uint64_t now_mono_s = mono_sec();
    time_t now_wall = time(NULL);

    for (int i = 0; i < g_notif_seen_n; i++) {
        if (!strcmp(g_notif_seen[i].key, key)) {
            long diff_s = (now_mono_s >= g_notif_seen[i].mono_s)
                        ? (long)(now_mono_s - g_notif_seen[i].mono_s) : 0;
            if (g_notif_seen[i].wall_ts <= 1700000000 && now_wall > 1700000000) {
                g_notif_seen[i].wall_ts = now_wall - (time_t)diff_s;
                save_seen_notifs();
            }
            if (rtag_out)
                fmt_rel_age(rtag_out, rtag_cap, diff_s, g_notif_seen[i].wall_ts, NULL, fallback_hm);
            return (now_wall > 1700000000) ? (long)(now_wall - diff_s) : (long)g_notif_seen[i].mono_s;
        }
    }

    int slot = g_notif_seen_n;
    if (slot < 32) {
        g_notif_seen_n++;
    } else {
        memmove(&g_notif_seen[0], &g_notif_seen[1], 31 * sizeof(notif_seen_t));
        slot = 31;
    }
    snprintf(g_notif_seen[slot].key, sizeof(g_notif_seen[slot].key), "%s", key);
    g_notif_seen[slot].mono_s  = now_mono_s;
    g_notif_seen[slot].wall_ts = now_wall;
    save_seen_notifs();

    if (rtag_out)
        fmt_rel_age(rtag_out, rtag_cap, 0, now_wall, NULL, fallback_hm);
    return (now_wall > 1700000000) ? (long)now_wall : (long)now_mono_s;
}

static time_t g_dism_sec = 0;
static long   g_dism_nsec = -1;
static off_t  g_dism_size = -1;
static time_t g_read_sms_sec = 0;
static long   g_read_sms_nsec = -1;
static off_t  g_read_sms_size = -1;

static void record_file_sig(const char *path, time_t *sec, long *nsec, off_t *sz)
{
    struct stat st;
    if (stat(path, &st) == 0) {
        *sec  = st.st_mtim.tv_sec;
        *nsec = st.st_mtim.tv_nsec;
        *sz   = st.st_size;
    } else {
        *sec  = 0;
        *nsec = -2;
        *sz   = -2;
    }
}

static void save_dismissed_notifs(const ui_nav_t *nv)
{
    if (!g_persist_dismissed || !nv) return;
    mkdir("/data/openwrt-custom/state", 0755);
    FILE *fp = fopen(DISMISSED_NOTIFS_PATH ".tmp", "w");
    if (!fp) return;
    for (int i = 0; i < nv->dismissed_n; i++) {
        if (nv->dismissed_notifs[i][0])
            fprintf(fp, "%s\n", nv->dismissed_notifs[i]);
    }
    fclose(fp);
    rename(DISMISSED_NOTIFS_PATH ".tmp", DISMISSED_NOTIFS_PATH);
    record_file_sig(DISMISSED_NOTIFS_PATH, &g_dism_sec, &g_dism_nsec, &g_dism_size);
}

static void load_dismissed_notifs(ui_nav_t *nv)
{
    if (!nv) return;
    nv->dismissed_n = 0;
    FILE *fp = fopen(DISMISSED_NOTIFS_PATH, "r");
    if (fp) {
        char line[128];
        while (fgets(line, sizeof(line), fp) && nv->dismissed_n < MAX_DISMISSED_NOTIFS) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            if (len == 0) continue;
            snprintf(nv->dismissed_notifs[nv->dismissed_n++], NOTIF_KEY_CAP, "%s", line);
        }
        fclose(fp);
    }
    record_file_sig(DISMISSED_NOTIFS_PATH, &g_dism_sec, &g_dism_nsec, &g_dism_size);
}

static int is_notif_dismissed(const ui_nav_t *nv, const char *key)
{
    if (!key || !*key) return 0;
    for (int i = 0; i < nv->dismissed_n; i++) {
        if (!strcmp(nv->dismissed_notifs[i], key)) return 1;
    }
    return 0;
}

static int is_sms_ts_dismissed(const ui_nav_t *nv, const char *sms_ts)
{
    if (!nv || !sms_ts || !*sms_ts) return 0;
    char lat_key[NOTIF_KEY_CAP];
    snprintf(lat_key, sizeof(lat_key), "sms_lat:%s", sms_ts);
    if (is_notif_dismissed(nv, lat_key)) return 1;

    size_t tlen = strlen(sms_ts);
    for (int i = 0; i < nv->dismissed_n; i++) {
        const char *k = nv->dismissed_notifs[i];
        if (strncmp(k, "sms:", 4) != 0) continue;
        size_t klen = strlen(k);
        if (klen > tlen + 4 && k[klen - tlen - 1] == ':' && !strcmp(k + klen - tlen, sms_ts))
            return 1;
    }
    return 0;
}

static void dismiss_notif(ui_nav_t *nv, const char *key)
{
    if (!key || !*key || is_notif_dismissed(nv, key)) return;
    if (nv->dismissed_n < MAX_DISMISSED_NOTIFS) {
        snprintf(nv->dismissed_notifs[nv->dismissed_n++], NOTIF_KEY_CAP, "%s", key);
    } else {
        memmove(nv->dismissed_notifs[0], nv->dismissed_notifs[1], (MAX_DISMISSED_NOTIFS - 1) * NOTIF_KEY_CAP);
        snprintf(nv->dismissed_notifs[MAX_DISMISSED_NOTIFS - 1], NOTIF_KEY_CAP, "%s", key);
    }
    save_dismissed_notifs(nv);
}

static void make_sms_key(const u60_sms_t *m, char *out, size_t cap)
{
    const char *idp = (m && m->id[0]) ? m->id : "0";
    if (m && m->time[0])
        snprintf(out, cap, "sms:%s:%s", idp, m->time);
    else
        snprintf(out, cap, "sms:%s", idp);
}

static void save_read_sms(const ui_nav_t *nv)
{
    if (!g_persist_dismissed || !nv) return;
    mkdir("/data/openwrt-custom/state", 0755);
    FILE *fp = fopen(SMS_READ_PATH ".tmp", "w");
    if (!fp) return;
    for (int i = 0; i < nv->read_sms_n; i++) {
        if (nv->read_sms_keys[i][0])
            fprintf(fp, "%s\n", nv->read_sms_keys[i]);
    }
    fclose(fp);
    rename(SMS_READ_PATH ".tmp", SMS_READ_PATH);
    record_file_sig(SMS_READ_PATH, &g_read_sms_sec, &g_read_sms_nsec, &g_read_sms_size);
}

static int is_sms_key_read(const ui_nav_t *nv, const char *key)
{
    if (!nv || !key || !*key) return 0;
    for (int i = 0; i < nv->read_sms_n; i++) {
        if (!strcmp(nv->read_sms_keys[i], key)) return 1;
    }
    return 0;
}

static void mark_sms_key_read(ui_nav_t *nv, const char *key)
{
    if (!nv || !key || !*key || is_sms_key_read(nv, key)) return;
    if (nv->read_sms_n < MAX_READ_SMS) {
        snprintf(nv->read_sms_keys[nv->read_sms_n++], NOTIF_KEY_CAP, "%s", key);
    } else {
        memmove(nv->read_sms_keys[0], nv->read_sms_keys[1], (MAX_READ_SMS - 1) * NOTIF_KEY_CAP);
        snprintf(nv->read_sms_keys[MAX_READ_SMS - 1], NOTIF_KEY_CAP, "%s", key);
    }
    save_read_sms(nv);
}

static int remove_sms_key_from_list(char arr[][NOTIF_KEY_CAP], int *cnt, const char *key)
{
    if (!arr || !cnt || !key || !*key) return 0;
    int w = 0, removed = 0;
    for (int i = 0; i < *cnt; i++) {
        if (!strcmp(arr[i], key)) {
            removed = 1;
            continue;
        }
        if (w != i)
            snprintf(arr[w], NOTIF_KEY_CAP, "%s", arr[i]);
        w++;
    }
    *cnt = w;
    return removed;
}

static void load_read_sms_ex(ui_nav_t *nv, int first_init)
{
    if (!nv) return;
    nv->read_sms_n = 0;
    FILE *fp = fopen(SMS_READ_PATH, "r");
    if (!fp) {
        if (first_init) {
            /* First-time migration: seed read SMS from previously dismissed SMS notifications
             * so old messages already cleared before this upgrade do not appear unread. */
            for (int i = 0; i < nv->dismissed_n && nv->read_sms_n < MAX_READ_SMS; i++) {
                const char *k = nv->dismissed_notifs[i];
                if (!strncmp(k, "sms:", 4) || !strncmp(k, "sms_lat:", 8))
                    snprintf(nv->read_sms_keys[nv->read_sms_n++], NOTIF_KEY_CAP, "%s", k);
            }
            if (g_persist_dismissed)
                save_read_sms(nv);
        } else {
            record_file_sig(SMS_READ_PATH, &g_read_sms_sec, &g_read_sms_nsec, &g_read_sms_size);
        }
        return;
    }
    char line[128];
    while (fgets(line, sizeof(line), fp) && nv->read_sms_n < MAX_READ_SMS) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (len == 0) continue;
        snprintf(nv->read_sms_keys[nv->read_sms_n++], NOTIF_KEY_CAP, "%s", line);
    }
    fclose(fp);
    record_file_sig(SMS_READ_PATH, &g_read_sms_sec, &g_read_sms_nsec, &g_read_sms_size);
}

static void load_read_sms(ui_nav_t *nv)
{
    load_read_sms_ex(nv, 1);
}

static int sync_external_sms_state(ui_nav_t *nv)
{
    if (!g_persist_dismissed || !nv) return 0;
    int changed = 0;
    time_t s_sec = 0;
    long   s_nsec = -2;
    off_t  s_sz = -2;
    struct stat sst;
    if (stat(SMS_READ_PATH, &sst) == 0) {
        s_sec  = sst.st_mtim.tv_sec;
        s_nsec = sst.st_mtim.tv_nsec;
        s_sz   = sst.st_size;
    }
    if (s_sec != g_read_sms_sec || s_nsec != g_read_sms_nsec || s_sz != g_read_sms_size) {
        load_read_sms_ex(nv, 0);
        changed = 1;
    }

    time_t d_sec = 0;
    long   d_nsec = -2;
    off_t  d_sz = -2;
    struct stat dst;
    if (stat(DISMISSED_NOTIFS_PATH, &dst) == 0) {
        d_sec  = dst.st_mtim.tv_sec;
        d_nsec = dst.st_mtim.tv_nsec;
        d_sz   = dst.st_size;
    }
    if (d_sec != g_dism_sec || d_nsec != g_dism_nsec || d_sz != g_dism_size) {
        load_dismissed_notifs(nv);
        changed = 1;
    }
    return changed;
}

static int is_sms_read(const ui_nav_t *nv, const u60_sms_t *m)
{
    if (!nv || !m) return 0;
    const char *idp = m->id[0] ? m->id : "0";
    char kbuf[NOTIF_KEY_CAP], leg[NOTIF_KEY_CAP];
    make_sms_key(m, kbuf, sizeof(kbuf));
    if (is_sms_key_read(nv, kbuf)) return 1;
    if (strcmp(idp, "0") != 0) {
        snprintf(leg, sizeof(leg), "sms:%s", idp);
        if (is_sms_key_read(nv, leg)) return 1;
    }
    if (m->time[0]) {
        char lat[NOTIF_KEY_CAP];
        snprintf(lat, sizeof(lat), "sms_lat:%s", m->time);
        if (is_sms_key_read(nv, lat)) return 1;
        if (!strcmp(idp, "0")) {
            size_t tlen = strlen(m->time);
            for (int i = 0; i < nv->read_sms_n; i++) {
                const char *k = nv->read_sms_keys[i];
                if (strncmp(k, "sms:", 4) != 0) continue;
                size_t klen = strlen(k);
                if (klen > tlen + 4 && k[klen - tlen - 1] == ':' && !strcmp(k + klen - tlen, m->time))
                    return 1;
            }
        }
    }
    return 0;
}

static void mark_sms_read(ui_nav_t *nv, const u60_sms_t *m)
{
    if (!nv || !m) return;
    const char *idp = m->id[0] ? m->id : "0";
    char kbuf[NOTIF_KEY_CAP];
    make_sms_key(m, kbuf, sizeof(kbuf));
    mark_sms_key_read(nv, kbuf);
    dismiss_notif(nv, kbuf);
    if (!strcmp(idp, "0") && m->time[0]) {
        char lat[NOTIF_KEY_CAP];
        snprintf(lat, sizeof(lat), "sms_lat:%s", m->time);
        mark_sms_key_read(nv, lat);
        dismiss_notif(nv, lat);
    }
}

static void mark_sms_unread(ui_nav_t *nv, const u60_sms_t *m)
{
    if (!nv || !m) return;
    const char *idp = m->id[0] ? m->id : "0";
    char kbuf[NOTIF_KEY_CAP], leg[NOTIF_KEY_CAP], lat[NOTIF_KEY_CAP];
    make_sms_key(m, kbuf, sizeof(kbuf));
    snprintf(leg, sizeof(leg), "sms:%s", idp);
    int r_mod = 0, d_mod = 0;
    r_mod |= remove_sms_key_from_list(nv->read_sms_keys, &nv->read_sms_n, kbuf);
    r_mod |= remove_sms_key_from_list(nv->read_sms_keys, &nv->read_sms_n, leg);
    d_mod |= remove_sms_key_from_list(nv->dismissed_notifs, &nv->dismissed_n, kbuf);
    d_mod |= remove_sms_key_from_list(nv->dismissed_notifs, &nv->dismissed_n, leg);
    if (m->time[0]) {
        snprintf(lat, sizeof(lat), "sms_lat:%s", m->time);
        r_mod |= remove_sms_key_from_list(nv->read_sms_keys, &nv->read_sms_n, lat);
        d_mod |= remove_sms_key_from_list(nv->dismissed_notifs, &nv->dismissed_n, lat);
    }
    if (r_mod) save_read_sms(nv);
    if (d_mod) save_dismissed_notifs(nv);
}

static void mark_all_sms_read(ui_nav_t *nv, const u60_state_t *s)
{
    if (!nv || !s) return;
    for (int i = 0; i < s->sms_n; i++)
        mark_sms_read(nv, &s->sms[i]);
    if (s->sms_latest_time[0]) {
        u60_sms_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        snprintf(tmp.id, sizeof(tmp.id), "0");
        snprintf(tmp.time, sizeof(tmp.time), "%s", s->sms_latest_time);
        mark_sms_read(nv, &tmp);
    }
}

static int count_unread_sms(const u60_state_t *s, const ui_nav_t *nv)
{
    if (!s || !nv) return 0;
    if (s->sms_n > 0) {
        int cnt = 0;
        for (int i = 0; i < s->sms_n; i++) {
            if (!is_sms_read(nv, &s->sms[i]))
                cnt++;
        }
        return cnt;
    }
    if (s->sms_total > 0 && s->sms_latest_text[0]) {
        u60_sms_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        snprintf(tmp.id, sizeof(tmp.id), "0");
        snprintf(tmp.time, sizeof(tmp.time), "%s", s->sms_latest_time);
        return is_sms_read(nv, &tmp) ? 0 : 1;
    }
    return 0;
}

/* iOS-style #FF3B30 red unread count badge (circle for 1-9, capsule for 10..99+) */
static void draw_ios_red_badge(gfx_ctx_t *g, int cx, int cy, int count)
{
    if (count <= 0) return;
    char txt[12];
    if (count > 99) snprintf(txt, sizeof(txt), "99+");
    else snprintf(txt, sizeof(txt), "%d", count);

    int h = 18;
    int w = (count < 10) ? 18 : (gfx_text_width(FONT_NUM, 11, txt) + 10);
    if (w < 18) w = 18;
    int x = cx - w / 2;
    int y = cy - h / 2;

    if (count < 10) {
        gfx_disc(g, (float)cx, (float)cy + 0.6f, 10.2f, RGB(10, 14, 24), 165);
        gfx_disc(g, (float)cx, (float)cy, 9.0f, RGB(255, 59, 48), 255);
    } else {
        gfx_round_rect(g, x - 1, y - 1, w + 2, h + 2, 10, RGB(10, 14, 24), 165, 0, 0);
        gfx_round_rect(g, x, y, w, h, 9, RGB(255, 59, 48), 255, RGB(255, 255, 255), 35);
    }
    gfx_text_vcenter(g, FONT_NUM, (count < 10) ? 12 : 11, cx, cy, txt, RGB(255, 255, 255), 255, ALIGN_CENTER);
}

static void prune_notif_prefix(ui_nav_t *nv, const char *prefix, const char *keep_key)
{
    size_t plen = strlen(prefix);
    int old_n = nv->dismissed_n;
    int w = 0;
    for (int i = 0; i < nv->dismissed_n; i++) {
        const char *k = nv->dismissed_notifs[i];
        if (!strncmp(k, prefix, plen) && (!keep_key || strcmp(k, keep_key) != 0))
            continue;
        if (w != i)
            snprintf(nv->dismissed_notifs[w], NOTIF_KEY_CAP, "%s", k);
        w++;
    }
    nv->dismissed_n = w;
    if (w != old_n)
        save_dismissed_notifs(nv);

    int old_sw = g_notif_seen_n;
    int sw = 0;
    for (int i = 0; i < g_notif_seen_n; i++) {
        const char *k = g_notif_seen[i].key;
        if (!strncmp(k, prefix, plen) && (!keep_key || strcmp(k, keep_key) != 0))
            continue;
        if (sw != i)
            g_notif_seen[sw] = g_notif_seen[i];
        sw++;
    }
    g_notif_seen_n = sw;
    if (sw != old_sw)
        save_seen_notifs();
}

static void fmt_notif_time(char *out, size_t cap, const char *raw_ts, const char *fallback_hm)
{
    time_t sms_ep = parse_sms_epoch(raw_ts);
    time_t now_ep = time(NULL);
    if (sms_ep > 1700000000 && now_ep > 1700000000 && (now_ep - sms_ep) >= -180) {
        long diff_s = (now_ep > sms_ep) ? (long)(now_ep - sms_ep) : 0;
        fmt_rel_age(out, cap, diff_s, sms_ep, raw_ts, fallback_hm);
        return;
    }
    if (raw_ts && strlen(raw_ts) >= 16) {
        /* "YYYY-MM-DD HH:MM:SS" -> "MM-DD HH:MM" */
        snprintf(out, cap, "%.11s", raw_ts + 5);
    } else if (raw_ts && strlen(raw_ts) >= 5) {
        snprintf(out, cap, "%.11s", raw_ts);
    } else {
        snprintf(out, cap, "%s", (fallback_hm && *fallback_hm) ? fallback_hm : "--:--");
    }
}

static void make_vm_key(const u60_voicemail_t *vm, char *out, size_t cap)
{
    snprintf(out, cap, "vm:%s", (vm && vm->id[0]) ? vm->id : "0");
}

static void make_mcall_key(const u60_call_hist_t *ch, char *out, size_t cap)
{
    snprintf(out, cap, "mc:%s:%s",
             (ch && ch->time[0]) ? ch->time : "0",
             (ch && ch->number[0]) ? ch->number : "0");
}

static int is_mc_bark_inflight(const u60_state_t *s)
{
    if (!s || !s->bark_enabled || !s->bark_configured || !s->bark_auto_read_mc)
        return 0;
    struct stat ist;
    if (stat("/tmp/.u60-bark-mc-inflight", &ist) != 0)
        return 0;
    time_t now_ep = time(NULL);
    if (now_ep > ist.st_mtim.tv_sec && (now_ep - ist.st_mtim.tv_sec) >= 12)
        return 0;
    return 1;
}

static int count_active_missed_calls(const u60_state_t *s, const ui_nav_t *nv)
{
    if (!s || !nv) return 0;
    int cnt = 0;
    int mc_inflight = is_mc_bark_inflight(s);
    char kbuf[NOTIF_KEY_CAP];
    for (int i = 0; i < s->call_hist_n; i++) {
        const u60_call_hist_t *ch = &s->call_hist[i];
        if (!ch->missed || ch->voicemail) continue;
        if (i == 0 && mc_inflight) continue;
        make_mcall_key(ch, kbuf, sizeof(kbuf));
        if (!is_notif_dismissed(nv, kbuf))
            cnt++;
    }
    return cnt;
}

static void prune_stale_voice_notifs(ui_nav_t *nv, const u60_state_t *s)
{
    if (!nv || !s || !s->voice_hist_ready) return;
    int old_n = nv->dismissed_n;
    int w = 0;
    char kbuf[NOTIF_KEY_CAP];

    for (int i = 0; i < nv->dismissed_n; i++) {
        const char *k = nv->dismissed_notifs[i];
        if (!strncmp(k, "vm:", 3)) {
            int keep = 0;
            for (int j = 0; j < s->vm_n; j++) {
                if (s->vms[j].read) continue;
                make_vm_key(&s->vms[j], kbuf, sizeof(kbuf));
                if (!strcmp(k, kbuf)) { keep = 1; break; }
            }
            if (!keep) continue;
        } else if (!strncmp(k, "mc:", 3)) {
            int keep = 0;
            for (int j = 0; j < s->call_hist_n; j++) {
                if (!s->call_hist[j].missed || s->call_hist[j].voicemail) continue;
                make_mcall_key(&s->call_hist[j], kbuf, sizeof(kbuf));
                if (!strcmp(k, kbuf)) { keep = 1; break; }
            }
            if (!keep) continue;
        }
        if (w != i)
            snprintf(nv->dismissed_notifs[w], NOTIF_KEY_CAP, "%s", k);
        w++;
    }
    nv->dismissed_n = w;
    if (w != old_n)
        save_dismissed_notifs(nv);
}

static int build_cover_notifs(const u60_state_t *s, ui_nav_t *nv,
                              const char *now_hm, cover_notif_t *out, int max_n)
{
    int n = 0;
    char kbuf[NOTIF_KEY_CAP];
    char legacy_key[NOTIF_KEY_CAP];
    int unread_sms_n = count_unread_sms(s, nv);

    /* 1. Real Incoming Unread (or newly-woken auto-read) SMS Notifications */
    if (s->sms_n > 0) {
        for (int i = 0; i < s->sms_n && n < max_n; i++) {
            const u60_sms_t *m = &s->sms[i];
            int is_woken_cur = (g_woken_sms_ts[0] && m->time[0] && strcmp(m->time, g_woken_sms_ts) == 0);
            if (is_sms_read(nv, m) && !is_woken_cur)
                continue;
            const char *id_part = m->id[0] ? m->id : "0";
            make_sms_key(m, kbuf, sizeof(kbuf));
            snprintf(legacy_key, sizeof(legacy_key), "sms:%s", id_part);
            if (is_notif_dismissed(nv, kbuf) || is_notif_dismissed(nv, legacy_key) ||
                (m->time[0] && is_sms_ts_dismissed(nv, m->time)))
                continue;
            cover_notif_t *it = &out[n++];
            memset(it, 0, sizeof(*it));
            snprintf(it->key, sizeof(it->key), "%s", kbuf);
            it->icon_kind  = ICON_BELL;
            it->badge_col  = RGB(139, 92, 246);
            it->sms_idx    = i;
            snprintf(it->title, sizeof(it->title), "短信 · %s", m->sender[0] ? m->sender : "未知号码");
            fmt_notif_time(it->rtag, sizeof(it->rtag), m->time, now_hm);
            time_t sms_ep = parse_sms_epoch(m->time);
            it->sort_ts = (sms_ep > 0) ? (long)sms_ep : (track_notif_seen(kbuf, now_hm, NULL, 0) - i);
            {
                char flat[220];
                const char *raw = m->text[0] ? m->text : "(无内容)";
                size_t fi = 0;
                for (size_t k = 0; raw[k] && fi + 1 < sizeof(flat); k++) {
                    char ch = raw[k];
                    if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
                    if (ch == ' ' && fi > 0 && flat[fi - 1] == ' ') continue;
                    flat[fi++] = ch;
                }
                flat[fi] = '\0';
                utf8_fit_px(it->line1, sizeof(it->line1), flat, FONT_UI, 12, 236);
            }
            int show_unr = (unread_sms_n > 0) ? unread_sms_n : 1;
            if (m->code[0])
                snprintf(it->line2, sizeof(it->line2), "验证码 %s · %d 条未读 · 点击查看全文", m->code, show_unr);
            else
                snprintf(it->line2, sizeof(it->line2), "%d 条未读短信 · 点击查看完整内容", show_unr);
            it->target_sub = SUB_SMS_DETAIL;
        }
    } else if ((unread_sms_n > 0 || (g_woken_sms_ts[0] && s->sms_latest_time[0] &&
                strcmp(s->sms_latest_time, g_woken_sms_ts) == 0)) &&
               s->sms_total > 0 && s->sms_latest_text[0] && n < max_n) {
        if (s->sms_latest_time[0])
            snprintf(kbuf, sizeof(kbuf), "sms_lat:%s", s->sms_latest_time);
        else
            snprintf(kbuf, sizeof(kbuf), "sms_lat:%d", s->sms_total);
        snprintf(legacy_key, sizeof(legacy_key), "sms_lat:%d", s->sms_total);
        if (!is_notif_dismissed(nv, kbuf) && !is_notif_dismissed(nv, legacy_key) &&
            !(s->sms_latest_time[0] && is_sms_ts_dismissed(nv, s->sms_latest_time))) {
            cover_notif_t *it = &out[n++];
            memset(it, 0, sizeof(*it));
            snprintf(it->key, sizeof(it->key), "%s", kbuf);
            it->icon_kind  = ICON_BELL;
            it->badge_col  = RGB(139, 92, 246);
            it->sms_idx    = 0;
            snprintf(it->title, sizeof(it->title), "短信 · %s",
                     s->sms_latest_sender[0] ? s->sms_latest_sender : "收件箱");
            fmt_notif_time(it->rtag, sizeof(it->rtag), s->sms_latest_time, now_hm);
            time_t sms_ep = parse_sms_epoch(s->sms_latest_time);
            it->sort_ts = (sms_ep > 0) ? (long)sms_ep : track_notif_seen(kbuf, now_hm, NULL, 0);
            utf8_fit_px(it->line1, sizeof(it->line1), s->sms_latest_text, FONT_UI, 12, 236);
            snprintf(it->line2, sizeof(it->line2), "%d 条未读短信 · 点击查看完整内容", unread_sms_n);
            it->target_sub = SUB_SMS_DETAIL;
        }
    }

    /* 1b. New / Unread Voicemail Notifications (synced with Web UI voicemail/index.json) */
    if (s->vm_n > 0) {
        int unread_vm_n = s->voice_vm_unread > 0 ? s->voice_vm_unread : 1;
        for (int i = 0; i < s->vm_n && n < max_n; i++) {
            const u60_voicemail_t *vm = &s->vms[i];
            if (vm->read)
                continue;
            make_vm_key(vm, kbuf, sizeof(kbuf));
            if (is_notif_dismissed(nv, kbuf))
                continue;
            cover_notif_t *it = &out[n++];
            memset(it, 0, sizeof(*it));
            snprintf(it->key, sizeof(it->key), "%s", kbuf);
            it->icon_kind  = ICON_VOICEMAIL;
            it->badge_col  = RGB(124, 58, 237);
            it->sms_idx    = -1;
            snprintf(it->title, sizeof(it->title), "语音留言 · %s",
                     vm->number[0] ? vm->number : "未知号码");
            fmt_notif_time(it->rtag, sizeof(it->rtag), vm->time, now_hm);
            time_t vm_ep = parse_sms_epoch(vm->time);
            it->sort_ts = (vm_ep > 0) ? (long)vm_ep : (track_notif_seen(kbuf, now_hm, NULL, 0) - i);
            int dur = vm->duration_sec > 0 ? vm->duration_sec : 1;
            if (dur >= 60)
                snprintf(it->line1, sizeof(it->line1), "新语音留言 · 时长 %02d:%02d", dur / 60, dur % 60);
            else
                snprintf(it->line1, sizeof(it->line1), "新语音留言 · 时长 %d 秒", dur);
            if (unread_vm_n > 1)
                snprintf(it->line2, sizeof(it->line2), "%d 条未读留言 · 请前往网页后台收听", unread_vm_n);
            else
                snprintf(it->line2, sizeof(it->line2), "未读留言 · 请前往网页后台收听");
            it->target_sub = SUB_VOICE_LOG;
        }
    }

    /* 1c. Missed Call Notifications (synced with Web UI voice-history.json) */
    if (s->call_hist_n > 0) {
        int active_mc_n = count_active_missed_calls(s, nv);
        int mc_inflight = is_mc_bark_inflight(s);
        for (int i = 0; i < s->call_hist_n && n < max_n; i++) {
            const u60_call_hist_t *ch = &s->call_hist[i];
            if (!ch->missed || ch->voicemail)
                continue;
            if (i == 0 && mc_inflight)
                continue;
            make_mcall_key(ch, kbuf, sizeof(kbuf));
            if (is_notif_dismissed(nv, kbuf))
                continue;
            cover_notif_t *it = &out[n++];
            memset(it, 0, sizeof(*it));
            snprintf(it->key, sizeof(it->key), "%s", kbuf);
            it->icon_kind  = ICON_MISSED_CALL;
            it->badge_col  = RGB(239, 68, 68);
            it->sms_idx    = -1;
            snprintf(it->title, sizeof(it->title), "未接来电 · %s",
                     ch->number[0] ? ch->number : "未知号码");
            fmt_notif_time(it->rtag, sizeof(it->rtag), ch->time, now_hm);
            time_t mc_ep = parse_sms_epoch(ch->time);
            it->sort_ts = (mc_ep > 0) ? (long)mc_ep : (track_notif_seen(kbuf, now_hm, NULL, 0) - i);
            snprintf(it->line1, sizeof(it->line1), "%s 呼入未接听",
                     ch->rat[0] ? ch->rat : "语音");
            if (active_mc_n > 1)
                snprintf(it->line2, sizeof(it->line2), "%d 通未接来电 · 点击查看通话记录", active_mc_n);
            else
                snprintf(it->line2, sizeof(it->line2), "点击查看记录 · 左滑可清除通知");
            it->target_sub = SUB_VOICE_LOG;
        }
    }

    int event_notif_cnt = n;

    uint64_t boot_s = mono_sec();
    int settled = s->state_ready && (boot_s >= 50ULL || !g_persist_dismissed);
    if (settled)
        prune_stale_voice_notifs(nv, s);

    /* 2. Real Wireless Repeater (WISP) Upstream Signal & Negotiated Rate Notification */
    snprintf(kbuf, sizeof(kbuf), "repeater:%d", s->rep_state);
    if (settled)
        prune_notif_prefix(nv, "repeater:", (s->rep_state > 0) ? kbuf : NULL);
    if (s->rep_state > 0 && n < max_n && !is_notif_dismissed(nv, kbuf)) {
        cover_notif_t *it = &out[n++];
        memset(it, 0, sizeof(*it));
        snprintf(it->key, sizeof(it->key), "%s", kbuf);
        it->icon_kind  = ICON_REPEATER;
        it->badge_col  = (s->rep_state == 1) ? RGB(16, 185, 129) : RGB(245, 158, 11);
        it->sms_idx    = -1;
        it->sort_ts    = track_notif_seen(kbuf, now_hm, it->rtag, sizeof(it->rtag));
        it->target_page = 2; /* Page 2 = Wi-Fi */

        const char *rssid = s->rep_ssid[0] ? s->rep_ssid : "上游热点";
        if (s->rep_state == 1) {
            int sig = s->rep_has_sig ? s->rep_sig_dbm : -60;
            const char *q_zh = (sig >= -55) ? "极佳" : ((sig >= -67) ? "良好" : ((sig >= -77) ? "一般" : "较弱"));
            snprintf(it->title, sizeof(it->title), "无线中继 · %.24s", rssid);
            if (s->rep_band[0] && s->rep_channel > 0)
                snprintf(it->line1, sizeof(it->line1), "%s Ch%d · 信号 %d dBm (%s)",
                         s->rep_band, s->rep_channel, sig, q_zh);
            else if (s->rep_band[0])
                snprintf(it->line1, sizeof(it->line1), "%s 频段 · 信号 %d dBm (%s)",
                         s->rep_band, sig, q_zh);
            else
                snprintf(it->line1, sizeof(it->line1), "上游信号 %d dBm (%s)", sig, q_zh);

            if (s->rep_rx_mbps > 0 || s->rep_tx_mbps > 0) {
                int rxm = (s->rep_rx_mbps > 0) ? s->rep_rx_mbps : s->rep_tx_mbps;
                int txm = (s->rep_tx_mbps > 0) ? s->rep_tx_mbps : s->rep_rx_mbps;
                snprintf(it->line2, sizeof(it->line2), "协商速率 ↓%d / ↑%d Mbps", rxm, txm);
            } else if (s->rep_ipv4[0]) {
                snprintf(it->line2, sizeof(it->line2), "已连接 · 上游 IP %s", s->rep_ipv4);
            } else {
                snprintf(it->line2, sizeof(it->line2), "中继网络已就绪 · 点击管理");
            }
        } else {
            snprintf(it->title, sizeof(it->title), "中继异常 · %.24s", rssid);
            if (s->rep_subnet_conflict) {
                snprintf(it->line1, sizeof(it->line1), "上游网段与 LAN 冲突 · 请调整网段");
            } else if (s->rep_connected && !s->rep_internet_ready) {
                if (s->rep_has_sig)
                    snprintf(it->line1, sizeof(it->line1), "信号 %d dBm · 正在获取 DHCP 地址", s->rep_sig_dbm);
                else
                    snprintf(it->line1, sizeof(it->line1), "已关联上游热点 · 正在获取 IP 地址");
            } else if (!strcmp(s->rep_wpa_state, "4WAY_HANDSHAKE") || !strcmp(s->rep_wpa_state, "AUTHENTICATING")) {
                snprintf(it->line1, sizeof(it->line1), "无线密码验证 / 握手中...");
            } else {
                snprintf(it->line1, sizeof(it->line1), "上游热点未连接 · 正在自动重连");
            }
            if (s->rep_connected && (s->rep_rx_mbps > 0 || s->rep_tx_mbps > 0)) {
                int rxm = (s->rep_rx_mbps > 0) ? s->rep_rx_mbps : s->rep_tx_mbps;
                int txm = (s->rep_tx_mbps > 0) ? s->rep_tx_mbps : s->rep_rx_mbps;
                snprintf(it->line2, sizeof(it->line2), "协商速率 ↓%d / ↑%d Mbps", rxm, txm);
            } else {
                snprintf(it->line2, sizeof(it->line2), "点击前往 Wi-Fi 页面检查中继设置");
            }
        }
    }

    /* 2b. Real Wi-Fi 7 & Wired USB Connected Terminal Notification */
    snprintf(kbuf, sizeof(kbuf), "clients:%d", s->client_n);
    if (settled)
        prune_notif_prefix(nv, "clients:", kbuf);
    if (n < max_n && !is_notif_dismissed(nv, kbuf)) {
        cover_notif_t *it = &out[n++];
        memset(it, 0, sizeof(*it));
        snprintf(it->key, sizeof(it->key), "%s", kbuf);
        it->icon_kind = -1;
        it->sms_idx   = -1;
        it->sort_ts = track_notif_seen(kbuf, now_hm, it->rtag, sizeof(it->rtag));
        if (s->client_n > 0) {
            const u60_client_t *cl = &s->clients[0];
            int dl_mbps = (cl->tx_mbps > 0) ? cl->tx_mbps : cl->rate_mbps;
            snprintf(it->title, sizeof(it->title), "%s",
                     cl->hostname[0] ? cl->hostname : (cl->wired ? "有线终端" : "无线终端"));
            if (cl->wired) {
                const char *ub = (cl->band[0] && strcmp(cl->band, "有线") != 0) ? cl->band : "USB-CDC-NCM";
                snprintf(it->line1, sizeof(it->line1), "%s · 在线终端 %d 台", ub, s->client_n);
                if (dl_mbps >= 1000) {
                    if (dl_mbps % 1000 == 0)
                        snprintf(it->line2, sizeof(it->line2), "IP %s · ↓ %dGbps", cl->ip, dl_mbps / 1000);
                    else
                        snprintf(it->line2, sizeof(it->line2), "IP %s · ↓ %.1fGbps", cl->ip, dl_mbps / 1000.0);
                } else if (dl_mbps > 0) {
                    snprintf(it->line2, sizeof(it->line2), "IP %s · ↓ %dMbps", cl->ip, dl_mbps);
                } else {
                    snprintf(it->line2, sizeof(it->line2), "IP %s · USB 以太网已连接", cl->ip);
                }
            } else {
                snprintf(it->line1, sizeof(it->line1), "%s 无线接入 · 在线终端 %d 台",
                         cl->band[0] ? cl->band : "5G", s->client_n);
                snprintf(it->line2, sizeof(it->line2), "IP %s · 信号 %d dBm", cl->ip, cl->signal_dbm);
            }
            it->target_sub = SUB_CLIENTS;
        } else {
            snprintf(it->title, sizeof(it->title), "%s", s->primary_ssid[0] ? s->primary_ssid : "Mwrt_WiFi7");
            snprintf(it->line1, sizeof(it->line1), "Wi-Fi 热点就绪 · 暂无接入终端");
            snprintf(it->line2, sizeof(it->line2), "查看无线二维码与网络设置");
            it->target_page = 2; /* Page 2 = Wi-Fi */
        }
    }

    /* 3. Mwrt Clean Status (no third-party proxy notifications) */

    /* 4. Real Cellular Baseband / Airplane Mode Notification */
    if (s->airplane_mode) {
        if (settled)
            prune_notif_prefix(nv, "cellular:", "cellular:air");
        if (n < max_n && !is_notif_dismissed(nv, "cellular:air")) {
            cover_notif_t *it = &out[n++];
            memset(it, 0, sizeof(*it));
            snprintf(it->key, sizeof(it->key), "cellular:air");
            it->icon_kind = ICON_AIRPLANE;
            it->badge_col = RGB(245, 158, 11);
            it->sms_idx   = -1;
            snprintf(it->title, sizeof(it->title), "飞行模式已开启");
            it->sort_ts = track_notif_seen("cellular:air", now_hm, it->rtag, sizeof(it->rtag));
            snprintf(it->line1, sizeof(it->line1), "蜂窝射频已关闭");
            snprintf(it->line2, sizeof(it->line2), "Wi-Fi 热点与无线中继保持可用");
            it->target_page = 0; /* Page 0 = Network */
        }
    } else {
        snprintf(kbuf, sizeof(kbuf), "cellular:%d", s->data_enabled ? 1 : 0);
        if (settled)
            prune_notif_prefix(nv, "cellular:", kbuf);
        if (s->registered && n < max_n && !is_notif_dismissed(nv, kbuf)) {
            cover_notif_t *it = &out[n++];
            memset(it, 0, sizeof(*it));
            snprintf(it->key, sizeof(it->key), "%s", kbuf);
            it->icon_kind = ICON_CHIP;
            it->badge_col = s->data_enabled ? RGB(20, 148, 136) : RGB(100, 116, 139);
            it->sms_idx   = -1;
            snprintf(it->title, sizeof(it->title), s->roaming ? "%.36s R · %s" : "%.40s · %s",
                     clean_carrier(s), s->data_enabled ? norm_rat_label(s) : "数据已关闭");
            it->sort_ts = track_notif_seen(kbuf, now_hm, it->rtag, sizeof(it->rtag));
            if (s->bw_mhz > 0)
                snprintf(it->line1, sizeof(it->line1), "频段 %s · 聚合带宽 %d MHz",
                         s->band[0] ? s->band : "--", s->bw_mhz);
            else
                snprintf(it->line1, sizeof(it->line1), "频段 %s · PCI %d",
                         s->band[0] ? s->band : "--", s->pci);
            snprintf(it->line2, sizeof(it->line2), "RSRP %d dBm · SINR %.1f dB", s->rsrp, s->sinr);
            it->target_page = 0; /* Page 0 = Network */
        }
    }

    /* 5. Real Multi-Mode Power / Battery Notification */
    int pkind = power_mode_kind(s);
    snprintf(kbuf, sizeof(kbuf), "power:%d", pkind);
    if (settled)
        prune_notif_prefix(nv, "power:", (pkind != 0 || s->bat_pct <= 25) ? kbuf : NULL);
    if ((pkind != 0 || s->bat_pct <= 25) && n < max_n && !is_notif_dismissed(nv, kbuf)) {
        cover_notif_t *it = &out[n++];
        memset(it, 0, sizeof(*it));
        snprintf(it->key, sizeof(it->key), "%s", kbuf);
        it->icon_kind = ICON_LEAF;
        it->badge_col = (s->bat_pct <= 25) ? RGB(217, 119, 6) :
                        ((pkind == 3) ? RGB(59, 130, 246) : RGB(38, 156, 101));
        it->sms_idx   = -1;
        const char *pt = (pkind == 3) ? ((s->rev_chg_mode == 2) ? "18W 快速反向供电" : "反向供电模式") :
                         ((pkind == 2) ? "旁路直供模式" :
                         (s->bat_pct <= 25 ? "低电量提示" : "外部电源充电中"));
        snprintf(it->title, sizeof(it->title), "%s", pt);
        it->sort_ts = track_notif_seen(kbuf, now_hm, it->rtag, sizeof(it->rtag));
        snprintf(it->line1, sizeof(it->line1), "电量 %d%% · 电压 %.2f V · %d °C",
                 s->bat_pct, s->voltage_mv / 1000.0, s->temp_bat);
        snprintf(it->line2, sizeof(it->line2), "%s",
                 (pkind == 3) ? "正在向外部连接设备供电" :
                 ((pkind == 2) ? "外接电源直接供电，减缓电池损耗" : "查看电池健康与供电管理"));
        it->target_sub = SUB_BATTERY;
    }

    /* Stable sort: User event notifications (Unread SMS + Unread Voicemails + Missed Calls)
     * stay on top (newest-to-oldest), followed by ambient system status cards (newest-to-oldest). */
    for (int i = 1; i < event_notif_cnt; i++) {
        cover_notif_t cur = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].sort_ts < cur.sort_ts) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = cur;
    }
    for (int i = event_notif_cnt + 1; i < n; i++) {
        cover_notif_t cur = out[i];
        int j = i - 1;
        while (j >= event_notif_cnt && out[j].sort_ts < cur.sort_ts) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = cur;
    }

    return n;
}

/* ============================================================================
 * LOCK / COVER SCREEN (Swipe Left=Delete, Right=Switch, Silky Slide-Up Unlock)
 * ============================================================================ */
static void draw_cover_screen(gfx_ctx_t *g, ui_nav_t *nv, const u60_state_t *s, int card_dx, const gfx_theme_t *th)
{
    char hm[16], date_s[40], buf[96];
    fmt_clock(hm, sizeof(hm), date_s, sizeof(date_s));
    int base_oy = g->oy;
    int pkind = power_mode_kind(s);

    /* Top Status Bar: Signal + Data Arrows + Operator + optional [R] + RAT on left, optional Repeater + % + Battery on right */
    const char *rat_s = norm_rat_label(s);
    if (160 + base_oy > 0) {
        int cy = 14;
        gfx_status_battery(g, 283, cy, s->bat_pct, pkind != 0, pkind == 1, th->is_light);
        snprintf(buf, sizeof(buf), "%d%%", s->bat_pct);
        int pct_w = gfx_text_vcenter(g, FONT_NUM, 14, 278, cy, buf, th->txt_main, 245, ALIGN_RIGHT);
        int cov_rx = 278 - pct_w - 5;

        if (s->airplane_mode) {
            int alx = 12;
            if (s->rep_state > 0) {
                gfx_status_repeater(g, alx, cy, s->rep_state == 1, th->txt_main, th->is_light);
                alx += 19;
            }
            gfx_status_airplane(g, (float)(alx + 6), (float)cy, RGB(245, 158, 11));
            gfx_text_vcenter(g, FONT_UI, 13, alx + 17, cy, "飞行模式", th->txt_sub, 245, ALIGN_LEFT);
        } else {
            gfx_status_signal(g, 12, cy, s->registered ? s->bars : 0, th->txt_main);
            int lx = 32;
            if (s->data_enabled && s->registered) {
                gfx_status_data_arrows(g, 29, cy, s->wan_up,
                                       s->tx_bps >= 512, s->rx_bps >= 512, th->txt_main);
                lx = 39;
            }
            int rat_f  = (!strcmp(rat_s, "无网")) ? FONT_UI : FONT_NUM;
            int rat_w  = gfx_text_width(rat_f, 13, rat_s);
            int roam_w = (s->registered && s->roaming) ? 19 : 0;
            int rep_w  = (s->rep_state > 0) ? 19 : 0;
            int cov_op_max = cov_rx - lx - rat_w - roam_w - rep_w - 10;
            if (cov_op_max < 48) cov_op_max = 48;
            if (cov_op_max > 168) cov_op_max = 168;
            int cov_op_sz = (gfx_text_width(FONT_UI, 13, clean_carrier(s)) > cov_op_max - 6) ? 12 : 13;
            utf8_fit_px(buf, sizeof(buf), clean_carrier(s), FONT_UI, cov_op_sz, cov_op_max);
            lx += gfx_text_vcenter(g, FONT_UI, cov_op_sz, lx, cy, buf, th->txt_main, 245, ALIGN_LEFT) + 5;
            if (s->registered && s->roaming) {
                lx += draw_roam_r(g, lx, cy) + 5;
            }
            if (s->rep_state > 0) {
                gfx_status_repeater(g, lx, cy, s->rep_state == 1, th->txt_main, th->is_light);
                lx += 19;
            }
            gfx_text_vcenter(g, rat_f, 13, lx, cy, rat_s, th->txt_sub, 240, ALIGN_LEFT);
        }

        /* Centered Date + Giant Oswald Clock */
        gfx_text_vcenter(g, FONT_UI, 13, 160, 52, date_s, th->txt_sub, 235, ALIGN_CENTER);
        gfx_text_base(g, FONT_NUM, 82, 160, 146, hm, th->txt_main, 255, ALIGN_CENTER);
    }

    /* Three Glowing Progress Rings (skip heavy trig math once scrolled above top edge during slide-up!) */
    if (278 + base_oy > 0) {
        int cpu_pct = s->cpu_pct;
        if (cpu_pct < 0) cpu_pct = 0;
        if (cpu_pct > 100) cpu_pct = 100;
        int bw_pct = calc_carrier_bw_pct(s);

        double m_gb = (double)s->month_bytes / (1024.0 * 1024.0 * 1024.0);
        int traf_pct = (s->quota_gb > 0) ? traffic_used_pct(s) : (int)(m_gb * 100.0 / 200.0);
        if (traf_pct < 14) traf_pct = 14;
        if (traf_pct > 100) traf_pct = 100;
        int traf_warn = is_traffic_warn(s);

        float rcy = 220.0f;
        /* Ring 1: CPU Usage Fill */
        gfx_col_t cpu_rcol = (cpu_pct >= 85) ? th->bad : ((cpu_pct >= 60) ? th->warn : RGB(155, 123, 255));
        gfx_glow_ring(g, 64.0f, rcy, 30.0f, 4.5f, cpu_pct, cpu_rcol);
        snprintf(buf, sizeof(buf), "%d%%", cpu_pct);
        gfx_text_vcenter(g, FONT_NUM, (cpu_pct >= 100) ? 15 : 17, 64, (int)rcy, buf, th->txt_main, 255, ALIGN_CENTER);
        gfx_text_vcenter(g, FONT_UI, 12, 64, 266, "CPU", th->txt_muted, 255, ALIGN_CENTER);

        /* Ring 2: Cellular RAT, Carrier-Bandwidth Progress Ring & Uppercase Band Combination */
        if (s->airplane_mode) {
            gfx_glow_ring(g, 160.0f, rcy, 30.0f, 4.5f, 100, RGB(245, 158, 11));
            gfx_text_vcenter(g, FONT_UI, 15, 160, (int)rcy, "飞行", RGB(245, 158, 11), 250, ALIGN_CENTER);
            gfx_text_vcenter(g, FONT_UI, 12, 160, 266, "射频已关", th->txt_muted, 255, ALIGN_CENTER);
        } else {
            if (bw_pct > 0 && strcmp(rat_s, "无网") != 0)
                gfx_glow_ring(g, 160.0f, rcy, 30.0f, 4.5f, bw_pct, RGB(45, 212, 191));
            else
                gfx_ring_arc(g, 160.0f, rcy, 30.0f, 4.5f, 0.0f, 360.0f, RGB(255, 255, 255), 32);

            if (!strcmp(rat_s, "5G NSA")) {
                gfx_text_vcenter(g, FONT_NUM, 16, 160, (int)rcy - 6, "5G", th->txt_main, 255, ALIGN_CENTER);
                gfx_text_vcenter(g, FONT_NUM, 11, 160, (int)rcy + 10, "NSA", th->txt_sub, 245, ALIGN_CENTER);
            } else if (!strcmp(rat_s, "无网")) {
                gfx_text_vcenter(g, FONT_UI, 13, 160, (int)rcy, "无网", th->txt_muted, 240, ALIGN_CENTER);
            } else {
                gfx_text_vcenter(g, FONT_NUM, (strlen(rat_s) >= 3) ? 17 : 18, 160, (int)rcy,
                                 rat_s, th->txt_main, 255, ALIGN_CENTER);
            }

            char ring_band[96];
            fmt_cover_band_label(s, 1, ring_band, sizeof(ring_band));
            int b_sz = 12;
            if (gfx_text_width(FONT_UI, 12, ring_band) > 146) {
                b_sz = 11;
                if (gfx_text_width(FONT_UI, 11, ring_band) > 148)
                    fmt_cover_band_label(s, 0, ring_band, sizeof(ring_band));
            }
            utf8_fit_px(buf, sizeof(buf), ring_band, FONT_UI, b_sz, 148);
            gfx_text_vcenter(g, FONT_UI, b_sz, 160, 266, buf, th->txt_muted, 255, ALIGN_CENTER);
        }

        /* Ring 3: Monthly Traffic (Turns RED at warn_pct!) */
        char tv[16], tu[8];
        fmt_bytes_parts(s->month_bytes, tv, sizeof(tv), tu, sizeof(tu));
        gfx_glow_ring(g, 256.0f, rcy, 30.0f, 4.5f, traf_pct, traf_warn ? th->bad : RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_NUM, 16, 256, (int)rcy - 5, tv,
                         traf_warn ? th->bad : th->txt_main, 255, ALIGN_CENTER);
        gfx_text_vcenter(g, FONT_UI, 11, 256, (int)rcy + 10, tu,
                         traf_warn ? th->bad : th->txt_sub, 255, ALIGN_CENTER);
        gfx_text_vcenter(g, FONT_UI, 12, 256, 266, "流量",
                         traf_warn ? th->bad : th->txt_muted, 255, ALIGN_CENTER);
    }

    /* Real Swipeable Stacked Glass Notification Cards (100% synced with Pull-Down Notification Center) */
    cover_notif_t notifs[MAX_NOTIFS];
    int notif_n = build_cover_notifs(s, nv, hm, notifs, MAX_NOTIFS);
    nv->cover_notif_cnt = notif_n;
    if (notif_n > 0) {
        if (nv->cover_notif_idx < 0 || nv->cover_notif_idx >= notif_n)
            nv->cover_notif_idx = 0;

        if (notif_n >= 3)
            gfx_round_rect(g, 26, 314, 268, 76, 15, RGB(18, 24, 36), 145, RGB(255, 255, 255), 20);
        if (notif_n >= 2)
            gfx_round_rect(g, 18, 306, 284, 78, 16, RGB(16, 21, 32), 165, RGB(255, 255, 255), 25);

        /* Interactive swipe-left (delete) / swipe-right (switch) visual cue */
        if (card_dx < -22) {
            gfx_round_rect(g, 232, 316, 74, 42, 12, th->bad, 215, RGB(255, 255, 255), 40);
            gfx_text_vcenter(g, FONT_UI, 11, 269, 337, "松手删除", RGB(255, 255, 255), 255, ALIGN_CENTER);
        } else if (card_dx > 22 && notif_n > 1) {
            gfx_round_rect(g, 14, 316, 74, 42, 12, RGB(59, 130, 246), 215, RGB(255, 255, 255), 40);
            gfx_text_vcenter(g, FONT_UI, 11, 51, 337, "切换下条", RGB(255, 255, 255), 255, ALIGN_CENTER);
        }

        const cover_notif_t *cn = &notifs[nv->cover_notif_idx];
        int ox = (card_dx * 2) / 3;
        if (ox < -105) ox = -105;
        if (ox > 105)  ox = 105;

        gfx_set_offset(g, ox, base_oy);
        gfx_glass_card(g, 10, 296, 300, 82, 18, 0);

        if (cn->icon_kind < 0) {
            gfx_round_rect(g, 22, 310, 34, 34, 9, RGB(255, 255, 255), 24, RGB(255, 255, 255), 28);
            gfx_icon_phone(g, 39, 327, th->txt_main);
        } else {
            gfx_icon_badge(g, 22, 310, 34, cn->badge_col, cn->icon_kind);
        }

        /* Top-right relative notification time + title */
        int tw_time = gfx_text_vcenter(g, FONT_UI, 11, 296, 314, cn->rtag, th->txt_muted, 245, ALIGN_RIGHT);
        utf8_fit_px(buf, sizeof(buf), cn->title, FONT_UI, 14, 222 - tw_time);
        gfx_text_vcenter(g, FONT_UI, 14, 66, 314, buf, th->txt_main, 255, ALIGN_LEFT);

        utf8_fit_px(buf, sizeof(buf), cn->line1, FONT_UI, 12, 228);
        gfx_text_vcenter(g, FONT_UI, 12, 66, 337, buf, th->txt_sub, 250, ALIGN_LEFT);

        if (notif_n > 1) {
            char idx_s[24];
            snprintf(idx_s, sizeof(idx_s), "%d/%d ›", nv->cover_notif_idx + 1, notif_n);
            int iw = gfx_text_vcenter(g, FONT_NUM, 11, 296, 359, idx_s, RGB(96, 165, 250), 245, ALIGN_RIGHT);
            utf8_fit_px(buf, sizeof(buf), cn->line2, FONT_UI, 11, 222 - iw);
            gfx_text_vcenter(g, FONT_UI, 11, 66, 359, buf, th->txt_muted, 235, ALIGN_LEFT);
        } else {
            utf8_fit_px(buf, sizeof(buf), cn->line2, FONT_UI, 11, 228);
            gfx_text_vcenter(g, FONT_UI, 11, 66, 359, buf, th->txt_muted, 235, ALIGN_LEFT);
        }
        gfx_set_offset(g, 0, base_oy);

        gfx_hit_add(g, 10, 294, 300, 88, ACT_COVER_NOTIF_TAP, nv->cover_notif_idx);
    }

    /* Bottom Enter Pill */
    gfx_glass_card(g, 106, 438, 108, 26, 13, 0);
    gfx_chevron_up(g, 124.0f, 451.0f, 4.2f, th->txt_main, 255);
    gfx_text_vcenter(g, FONT_UI, 12, 166, 451, "上滑解锁", th->txt_sub, 255, ALIGN_CENTER);
    gfx_hit_add(g, 60, 420, 200, 56, ACT_EXIT_COVER, 0);
}

/* ============================================================================
 * PULL-DOWN STATUS BAR & NOTIFICATION CENTER (Disabled on Lockscreen)
 * ============================================================================ */
static void draw_pull_shade(gfx_ctx_t *g, ui_nav_t *nv, const u60_state_t *s,
                            uint32_t now_ms, const gfx_theme_t *th)
{
    char hm[16], date_s[40], buf[96];
    fmt_clock(hm, sizeof(hm), date_s, sizeof(date_s));
    int base_oy = g->oy;
    int vis_h = GFX_H + base_oy;
    if (vis_h <= 2) return;

    /* 0. Top Status Header inside Shade */
    int sb_lx = draw_main_statusbar(g, s, th);
    int clock_w = gfx_text_width(FONT_NUM, 16, hm);
    int date_x = 18 + clock_w;
    int date_max_w = sb_lx - date_x - 6;
    if (date_max_w >= 28) {
        utf8_fit_px(buf, sizeof(buf), date_s, FONT_UI, 11, date_max_w);
        gfx_text_vcenter(g, FONT_UI, 11, date_x, 14, buf, th->txt_muted, 225, ALIGN_LEFT);
    }

    /* 1. Top 5 Quick Action Buttons with Concise Titles: [数据] [飞行] [反充] [应用] [设置] (y=32, h=58) */
    int data_on   = (s->data_enabled && !s->airplane_mode);
    int data_busy = ms_before(now_ms, s->data_pend_until);
    gfx_glass_card(g, 10, 32, 56, 58, 14, data_on);
    if (data_busy) {
        gfx_round_rect(g, 24, 38, 28, 28, 8, RGB(37, 99, 235), 220, RGB(255, 255, 255), 35);
        gfx_spinner(g, 38.0f, 52.0f, 7.0f, 1.8f, now_ms, RGB(255, 255, 255));
    } else {
        gfx_icon_badge(g, 24, 38, 28, data_on ? RGB(37, 99, 235) : RGB(71, 85, 105), ICON_DATA);
    }
    gfx_text_vcenter(g, FONT_UI, 11, 38, 78, "数据", data_on ? th->txt_main : th->txt_sub, 250, ALIGN_CENTER);
    gfx_hit_add(g, 10, 32, 56, 58, ACT_DATA_TOGGLE, 0);

    int air_busy = ms_before(now_ms, s->air_pend_until);
    gfx_glass_card(g, 71, 32, 56, 58, 14, s->airplane_mode);
    if (air_busy) {
        gfx_round_rect(g, 85, 38, 28, 28, 8, RGB(245, 158, 11), 225, RGB(255, 255, 255), 35);
        gfx_spinner(g, 99.0f, 52.0f, 7.0f, 1.8f, now_ms, RGB(255, 255, 255));
    } else {
        gfx_icon_badge(g, 85, 38, 28, s->airplane_mode ? RGB(245, 158, 11) : RGB(71, 85, 105), ICON_AIRPLANE);
    }
    gfx_text_vcenter(g, FONT_UI, 11, 99, 78, "飞行", s->airplane_mode ? th->txt_main : th->txt_sub, 250, ALIGN_CENTER);
    gfx_hit_add(g, 71, 32, 56, 58, ACT_AIRPLANE_TOGGLE, 0);

    int rc_mode = (s->rev_chg_mode >= 0 && s->rev_chg_mode <= 2) ? s->rev_chg_mode : 0;
    int rc_busy = ms_before(now_ms, s->rev_chg_pend_until);
    gfx_col_t rc_col = (rc_mode == 2) ? RGB(245, 158, 11) :
                       ((rc_mode == 1) ? RGB(16, 185, 129) : RGB(71, 85, 105));
    gfx_glass_card(g, 132, 32, 56, 58, 14, rc_mode > 0);
    if (rc_busy) {
        gfx_round_rect(g, 146, 38, 28, 28, 8, rc_col, 225, RGB(255, 255, 255), 35);
        gfx_spinner(g, 160.0f, 52.0f, 7.0f, 1.8f, now_ms, RGB(255, 255, 255));
    } else {
        gfx_icon_badge(g, 146, 38, 28, rc_col, ICON_REV_CHG);
        if (rc_mode > 0)
            gfx_disc(g, 181.0f, 39.0f, 2.5f, (rc_mode == 2) ? RGB(251, 191, 36) : RGB(52, 211, 153), 250);
    }
    gfx_text_vcenter(g, FONT_UI, 11, 160, 78, "反充", (rc_mode > 0) ? th->txt_main : th->txt_sub, 250, ALIGN_CENTER);
    gfx_hit_add(g, 132, 32, 56, 58, ACT_REV_CHG_CYCLE, 0);

    int app_unread = count_unread_sms(s, nv) + s->voice_vm_unread + count_active_missed_calls(s, nv);
    gfx_glass_card(g, 193, 32, 56, 58, 14, nv->subpage == SUB_TOOLS);
    gfx_icon_badge(g, 207, 38, 28, RGB(14, 165, 233), ICON_TOOLS);
    if (app_unread > 0) {
        gfx_disc(g, 234.5f, 39.0f, 5.5f, th->is_light ? RGB(238, 243, 250) : RGB(10, 15, 26), 230);
        gfx_disc(g, 234.5f, 39.0f, 4.2f, RGB(255, 59, 48), 255);
    }
    gfx_text_vcenter(g, FONT_UI, 11, 221, 78, "应用", th->txt_main, 250, ALIGN_CENTER);
    gfx_hit_add(g, 193, 32, 56, 58, ACT_SHADE_OPEN_TOOLS, 0);

    gfx_glass_card(g, 254, 32, 56, 58, 14, nv->subpage == SUB_SETTINGS);
    gfx_icon_badge(g, 268, 38, 28, RGB(99, 102, 241), ICON_GEAR);
    gfx_text_vcenter(g, FONT_UI, 11, 282, 78, "设置", th->txt_main, 250, ALIGN_CENTER);
    gfx_hit_add(g, 254, 32, 56, 58, ACT_SHADE_OPEN_SETTINGS, 0);

    /* 2. Draggable Brightness Slider Card (y=98, h=46) */
    gfx_glass_card(g, 10, 98, 300, 46, 15, 0);
    /* Crisp Sun Icon on Left */
    gfx_ring_arc(g, 28.0f, 121.0f, 4.2f, 1.5f, 0.0f, 360.0f, RGB(251, 191, 36), 250);
    for (int i = 0; i < 8; i++) {
        float a = (float)i * ((float)M_PI / 4.0f);
        gfx_line_aa(g, 28.0f + cosf(a) * 5.8f, 121.0f + sinf(a) * 5.8f,
                    28.0f + cosf(a) * 7.8f, 121.0f + sinf(a) * 7.8f, 1.35f, RGB(251, 191, 36), 245);
    }
    int br = s->brightness;
    if (br < 5) br = 5;
    if (br > 100) br = 100;
    int sl_x = 46, sl_w = 210, sl_y = 115, sl_h = 12;
    gfx_round_rect(g, sl_x, sl_y, sl_w, sl_h, 6, RGB(255, 255, 255), 38, 0, 0);
    int fw = ((br - 5) * sl_w) / 95;
    if (fw < 12) fw = 12;
    if (fw > sl_w) fw = sl_w;
    gfx_round_rect(g, sl_x, sl_y, fw, sl_h, 6, RGB(96, 165, 250), 245, 0, 0);
    float kx = (float)sl_x + ((float)(br - 5) * (float)sl_w) / 95.0f;
    gfx_disc(g, kx, 121.8f, 9.0f, RGB(0, 0, 0), 55);
    gfx_disc(g, kx, 121.0f, 8.2f, RGB(255, 255, 255), 255);
    snprintf(buf, sizeof(buf), "%d%%", br);
    gfx_text_vcenter(g, FONT_NUM, 13, 298, 121, buf, th->txt_main, 250, ALIGN_RIGHT);
    gfx_hit_add(g, 10, 96, 300, 50, ACT_SHADE_BRIGHT, 0);

    /* 3. Notification Center Header & One-Tap Clear All (y=152..178) */
    cover_notif_t notifs[MAX_NOTIFS];
    int notif_n = build_cover_notifs(s, nv, hm, notifs, MAX_NOTIFS);
    nv->cover_notif_cnt = notif_n;

    int hw = gfx_text_vcenter(g, FONT_UI, 14, 14, 165, "通知中心", th->txt_main, 255, ALIGN_LEFT);
    if (notif_n > 0) {
        snprintf(buf, sizeof(buf), "%d", notif_n);
        int cw = gfx_text_width(FONT_NUM, 11, buf) + 14;
        if (cw < 20) cw = 20;
        gfx_round_rect(g, 20 + hw, 156, cw, 18, 9, RGB(59, 130, 246), 215, 0, 0);
        gfx_text_vcenter(g, FONT_NUM, 11, 20 + hw + cw / 2, 165, buf, RGB(255, 255, 255), 255, ALIGN_CENTER);

        gfx_round_rect(g, 236, 153, 74, 24, 12, RGB(255, 255, 255), 24, RGB(255, 255, 255), 38);
        gfx_text_vcenter(g, FONT_UI, 11, 273, 165, "一键清除", th->txt_sub, 250, ALIGN_CENTER);
        gfx_hit_add(g, 228, 148, 86, 34, ACT_NOTIF_CLEAR_ALL, 0);
    }

    /* 4. Scrollable Newest-to-Oldest Notification List (y=182..450) */
    int clip_top = 182 + base_oy;
    int clip_bot = 450 + base_oy;
    if (clip_top < 0) clip_top = 0;
    if (clip_bot > vis_h) clip_bot = vis_h;

    if (notif_n == 0) {
        nv->shade_max_scroll = 0;
        nv->shade_scroll_y = 0;
        if (clip_bot > clip_top) {
            gfx_set_clip(g, 0, clip_top, GFX_W, clip_bot - clip_top);
            gfx_glass_card(g, 10, 188, 300, 68, 16, 0);
            gfx_text_vcenter(g, FONT_UI, 13, 160, 222, "当前暂无通知", th->txt_sub, 245, ALIGN_CENTER);
        }
    } else {
        int total_h = notif_n * 82 - 6;
        int max_sc = total_h - 264;
        if (max_sc < 0) max_sc = 0;
        nv->shade_max_scroll = max_sc;
        if (nv->shade_scroll_y > max_sc) nv->shade_scroll_y = max_sc;
        if (nv->shade_scroll_y < 0) nv->shade_scroll_y = 0;

        if (clip_bot > clip_top) {
            gfx_set_clip(g, 0, clip_top, GFX_W, clip_bot - clip_top);
            for (int i = 0; i < notif_n; i++) {
                int ry = 184 + i * 82 - nv->shade_scroll_y;
                if (ry + 76 < 180 || ry > 452) continue;

                const cover_notif_t *cn = &notifs[i];
                int row_ox = 0;
                if (nv->shade_swipe_idx == i && nv->shade_notif_dx < 0) {
                    /* Left-swipe ONLY to delete; right-swipe is strictly a no-op */
                    row_ox = (nv->shade_notif_dx * 2) / 3;
                    if (row_ox < -108) row_ox = -108;
                    if (nv->shade_notif_dx < -20) {
                        gfx_round_rect(g, 234, ry + 16, 74, 44, 12, th->bad, 225, RGB(255, 255, 255), 40);
                        gfx_text_vcenter(g, FONT_UI, 11, 271, ry + 38, "松手删除", RGB(255, 255, 255), 255, ALIGN_CENTER);
                    }
                }

                gfx_set_offset(g, row_ox, base_oy);
                gfx_glass_card(g, 10, ry, 300, 76, 16, 0);
                if (cn->icon_kind < 0) {
                    gfx_round_rect(g, 20, ry + 12, 32, 32, 9, RGB(255, 255, 255), 24, RGB(255, 255, 255), 28);
                    gfx_icon_phone(g, 36, ry + 28, th->txt_main);
                } else {
                    gfx_icon_badge(g, 20, ry + 12, 32, cn->badge_col, cn->icon_kind);
                }

                int tw_t = gfx_text_vcenter(g, FONT_UI, 11, 298, ry + 19, cn->rtag, th->txt_muted, 240, ALIGN_RIGHT);
                utf8_fit_px(buf, sizeof(buf), cn->title, FONT_UI, 13, 228 - tw_t);
                gfx_text_vcenter(g, FONT_UI, 13, 60, ry + 19, buf, th->txt_main, 255, ALIGN_LEFT);

                utf8_fit_px(buf, sizeof(buf), cn->line1, FONT_UI, 12, 236);
                gfx_text_vcenter(g, FONT_UI, 12, 60, ry + 41, buf, th->txt_sub, 248, ALIGN_LEFT);

                utf8_fit_px(buf, sizeof(buf), cn->line2, FONT_UI, 11, 236);
                gfx_text_vcenter(g, FONT_UI, 11, 60, ry + 60, buf, th->txt_muted, 232, ALIGN_LEFT);
                gfx_set_offset(g, 0, base_oy);

                gfx_hit_add(g, 10, ry, 300, 76, ACT_SHADE_NOTIF_TAP, i);
            }
        }
    }

    /* 5. Bottom Close Grabber Handle (y=456..478) */
    gfx_set_clip(g, 0, 0, GFX_W, vis_h);
    gfx_round_rect(g, 132, 466, 56, 5, 2, th->txt_sub, 175, 0, 0);
    gfx_hit_add(g, 80, 452, 160, 28, ACT_CLOSE_SHADE, 0);
}

/* ============================================================================
 * PAGE 0: HOME DASHBOARD
 * ============================================================================ */
static void draw_page_home(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char buf[96], v1[24], u1[12], v2[24], u2[12];
    int pkind = power_mode_kind(s);
    int traf_warn = is_traffic_warn(s);

    /* 1. Cellular Hero Card (y=34, h=90): opens Page 0 (网络) */
    gfx_glass_card(g, 10, 34, 300, 90, 16, 0);
    gfx_hit_add(g, 10, 34, 300, 90, ACT_GOTO_PAGE, 0);

    const char *rat_s = norm_rat_label(s);

    int rat_end_x = 26;
    if (s->airplane_mode) {
        gfx_text_base(g, FONT_UI, 28, 26, 82, "飞行模式", RGB(245, 158, 11), 245, ALIGN_LEFT);
    } else if (!strcmp(rat_s, "无网")) {
        gfx_text_base(g, FONT_UI, 28, 26, 82, "无信号", th->txt_muted, 240, ALIGN_LEFT);
    } else if (!strcmp(rat_s, "5G NSA")) {
        int rw = gfx_text_base(g, FONT_NUM, 42, 26, 84, "5G", th->txt_main, 255, ALIGN_LEFT);
        int nw = gfx_text_base(g, FONT_NUM, 20, 26 + rw + 6, 84, "NSA", th->txt_sub, 245, ALIGN_LEFT);
        rat_end_x = 26 + rw + 6 + nw;
    } else {
        int rw = gfx_text_base(g, FONT_NUM, 42, 26, 84, rat_s, th->txt_main, 255, ALIGN_LEFT);
        rat_end_x = 26 + rw;
    }
    if (!s->airplane_mode && s->registered && s->hst_mode && (rat_end_x + 8 + 52) < 218) {
        int bx = rat_end_x + 8;
        gfx_col_t hst_fg = th->is_light ? RGB(2, 132, 199) : RGB(56, 189, 248);
        gfx_round_rect(g, bx, 60, 52, 18, 9, RGB(14, 165, 233), th->is_light ? 40 : 55, hst_fg, 165);
        gfx_text_vcenter(g, FONT_UI, 10, bx + 26, 69, "高铁模式", hst_fg, 255, ALIGN_CENTER);
    }

    if (s->airplane_mode) {
        int slw = gfx_text_vcenter(g, FONT_UI, 12, 294, 68, "射频已关闭", RGB(245, 158, 11), 245, ALIGN_RIGHT);
        gfx_disc(g, (float)(294 - slw - 7), 68.0f, 2.8f, RGB(245, 158, 11), 245);
        gfx_text_base(g, FONT_UI, 12, 24, 111, "蜂窝射频已关闭", th->txt_sub, 240, ALIGN_LEFT);
        gfx_text_base(g, FONT_UI, 12, 294, 111, "Wi-Fi 保持可用", th->txt_muted, 235, ALIGN_RIGHT);
    } else if (!s->registered) {
        int slw = gfx_text_vcenter(g, FONT_UI, 12, 294, 68, "无信号", th->txt_muted, 235, ALIGN_RIGHT);
        gfx_disc(g, (float)(294 - slw - 7), 68.0f, 2.8f, th->txt_muted, 220);
        gfx_text_base(g, FONT_UI, 12, 24, 111,
                      (!strcmp(s->sim_state, "absent") || !s->iccid[0]) ? "未检测到 SIM 卡" : "正在搜索网络...",
                      th->txt_sub, 240, ALIGN_LEFT);
        gfx_text_base(g, FONT_UI, 12, 294, 111, "-- dBm · SINR --", th->txt_muted, 225, ALIGN_RIGHT);
    } else {
        const char *sig_lbl = (s->rsrp >= -85) ? "信号极佳" :
                              ((s->rsrp >= -95) ? "信号良好" :
                              ((s->rsrp >= -105) ? "信号一般" : "信号较弱"));
        gfx_col_t sig_col   = (s->rsrp >= -95) ? th->ok : ((s->rsrp >= -105) ? th->warn : th->bad);
        const char *home_op = clean_carrier(s);
        int long_uelogo = (gfx_text_width(FONT_UI, 12, home_op) > 84);
        int sig_cy = long_uelogo ? 58 : 68;
        int slw = gfx_text_vcenter(g, FONT_UI, 12, 294, sig_cy, sig_lbl, sig_col, 245, ALIGN_RIGHT);
        gfx_disc(g, (float)(294 - slw - 7), (float)sig_cy, 2.8f, sig_col, 245);
        if (long_uelogo) {
            if (s->bw_mhz > 0) snprintf(buf, sizeof(buf), "%s · %d MHz", s->band[0] ? s->band : "--", s->bw_mhz);
            else snprintf(buf, sizeof(buf), "%s", s->band[0] ? s->band : "--");
            gfx_text_vcenter(g, FONT_UI, 11, 294, 77, buf, th->txt_muted, 235, ALIGN_RIGHT);
        }

        int hx = 24;
        if (long_uelogo) {
            int hop_max = (s->registered && s->roaming) ? 126 : 146;
            utf8_fit_px(buf, sizeof(buf), home_op, FONT_UI, 12, hop_max);
            hx += gfx_text_base(g, FONT_UI, 12, hx, 111, buf, th->txt_sub, 245, ALIGN_LEFT);
            if (s->registered && s->roaming)
                draw_roam_r(g, hx + 4, 106);
        } else {
            utf8_fit_px(buf, sizeof(buf), home_op, FONT_UI, 12, 86);
            hx += gfx_text_base(g, FONT_UI, 12, hx, 111, buf, th->txt_sub, 240, ALIGN_LEFT);
            if (s->registered && s->roaming) {
                hx += 4 + draw_roam_r(g, hx + 4, 106);
            }
            snprintf(buf, sizeof(buf), " · %s", s->band[0] ? s->band : "--");
            gfx_text_base(g, FONT_UI, 12, hx, 111, buf, th->txt_sub, 240, ALIGN_LEFT);
        }

        /* Baseline-aligned right RF summary: -86 dBm · SINR 16.5 */
        char sinr_s[16], rsrp_s[16];
        snprintf(sinr_s, sizeof(sinr_s), "%.1f", s->sinr);
        snprintf(rsrp_s, sizeof(rsrp_s), "%d", s->rsrp);
        int rx = 294;
        rx -= gfx_text_base(g, FONT_NUM, 15, rx, 111, sinr_s, th->txt_main, 255, ALIGN_RIGHT);
        rx -= gfx_text_base(g, FONT_UI, 11, rx - 3, 111, " · SINR", th->txt_muted, 235, ALIGN_RIGHT) + 3;
        rx -= gfx_text_base(g, FONT_UI, 11, rx - 3, 111, "dBm", th->txt_muted, 235, ALIGN_RIGHT) + 3;
        gfx_text_base(g, FONT_NUM, 15, rx - 3, 111, rsrp_s, th->txt_main, 255, ALIGN_RIGHT);
    }

    /* 2. Dual Speed & Live Waveform Card (y=132, h=118) */
    gfx_glass_card(g, 10, 132, 300, 118, 16, 0);
    gfx_hit_add(g, 10, 132, 300, 118, ACT_OPEN_SUB, SUB_SPEEDTEST);

    /* Left: ↓ 下行, Right: ↑ 上行 */
    gfx_line_aa(g, 28.0f, 145.0f, 28.0f, 154.0f, 1.4f, RGB(96, 165, 250), 245);
    gfx_line_aa(g, 25.0f, 151.0f, 28.0f, 154.5f, 1.4f, RGB(96, 165, 250), 245);
    gfx_line_aa(g, 31.0f, 151.0f, 28.0f, 154.5f, 1.4f, RGB(96, 165, 250), 245);
    gfx_text_vcenter(g, FONT_UI, 12, 36, 150, "下行", th->txt_muted, 240, ALIGN_LEFT);

    int uw = gfx_text_vcenter(g, FONT_UI, 12, 294, 150, "上行", th->txt_muted, 240, ALIGN_RIGHT);
    float uax = (float)(294 - uw - 8);
    gfx_line_aa(g, uax, 154.0f, uax, 145.0f, 1.4f, RGB(235, 154, 90), 245);
    gfx_line_aa(g, uax - 3.0f, 148.5f, uax, 145.0f, 1.4f, RGB(235, 154, 90), 245);
    gfx_line_aa(g, uax + 3.0f, 148.5f, uax, 145.0f, 1.4f, RGB(235, 154, 90), 245);

    fmt_speed_parts(s->rx_bps, s->unit_mb_s, v1, sizeof(v1), u1, sizeof(u1));
    fmt_speed_parts(s->tx_bps, s->unit_mb_s, v2, sizeof(v2), u2, sizeof(u2));
    gfx_val_unit(g, 24, 190, v1, 32, th->txt_main, 5, u1, 12, th->txt_muted, ALIGN_LEFT);
    gfx_val_unit(g, 294, 190, v2, 32, th->txt_main, 5, u2, 12, th->txt_muted, ALIGN_RIGHT);

    int vmax = 100;
    for (int i = 0; i < HIST_LEN; i++) {
        if (s->rx_hist[i] > vmax) vmax = s->rx_hist[i];
        if (s->tx_hist[i] > vmax) vmax = s->tx_hist[i];
    }
    gfx_sparkline(g, 24, 200, 270, 40, s->tx_hist, HIST_LEN, vmax, RGB(232, 152, 90), 0, 0);
    gfx_sparkline(g, 24, 200, 270, 40, s->rx_hist, HIST_LEN, vmax, RGB(82, 156, 255), 68, 1);

    /* 3. Two Bento Cards: 今日流量 & 已连接 (y=258, h=80) */
    gfx_glass_card(g, 10, 258, 146, 80, 16, 0);
    gfx_hit_add(g, 10, 258, 146, 80, ACT_OPEN_SUB, SUB_TRAFFIC);
    gfx_text_vcenter(g, FONT_UI, 12, 22, 274, "今日流量 ›", th->txt_muted, 255, ALIGN_LEFT);
    fmt_bytes_parts(s->today_bytes, v1, sizeof(v1), u1, sizeof(u1));
    gfx_val_unit(g, 22, 309, v1, 26, th->txt_main, 4, u1, 12, th->txt_muted, ALIGN_LEFT);
    fmt_bytes_str(s->month_bytes, v2, sizeof(v2));
    if (s->quota_gb > 0)
        snprintf(buf, sizeof(buf), "本月 %s (%d%%)", v2, traffic_used_pct(s));
    else
        snprintf(buf, sizeof(buf), "本月 %s", v2);
    char tfit[48];
    utf8_fit_px(tfit, sizeof(tfit), buf, FONT_UI, 11, 124);
    gfx_text_vcenter(g, FONT_UI, 11, 22, 326, tfit,
                     traf_warn ? th->bad : th->txt_muted, 255, ALIGN_LEFT);

    gfx_glass_card(g, 164, 258, 146, 80, 16, 0);
    gfx_hit_add(g, 164, 258, 146, 80, ACT_OPEN_SUB, SUB_CLIENTS);
    gfx_text_vcenter(g, FONT_UI, 12, 176, 274, "接入终端 ›", th->txt_muted, 255, ALIGN_LEFT);
    snprintf(v1, sizeof(v1), "%d", s->client_n);
    gfx_val_unit(g, 176, 309, v1, 26, th->txt_main, 4, "台", 12, th->txt_muted, ALIGN_LEFT);
    if (s->client_n > 0) {
        int wired_n = 0, wl_n = 0;
        const char *wired_proto = "USB-CDC-NCM";
        for (int i = 0; i < s->client_n; i++) {
            if (s->clients[i].wired) {
                if (wired_n == 0 && s->clients[i].band[0] && strcmp(s->clients[i].band, "有线") != 0)
                    wired_proto = s->clients[i].band;
                wired_n++;
            } else {
                wl_n++;
            }
        }
        if (wired_n > 0 && wl_n > 0)
            snprintf(buf, sizeof(buf), "无线 %d · USB %d", wl_n, wired_n);
        else if (wired_n > 0)
            snprintf(buf, sizeof(buf), "%s", wired_proto);
        else
            snprintf(buf, sizeof(buf), "无线 %s 在线", s->clients[0].band[0] ? s->clients[0].band : "5G");
    } else if (s->wan_up) {
        snprintf(buf, sizeof(buf), "mwrt.me 就绪");
    } else {
        snprintf(buf, sizeof(buf), "%s%s 就绪",
                 s->wf_en[0] ? "2.4G " : "", s->wf_en[1] ? "5G" : (s->nfc_enabled ? "NFC" : ""));
    }
    gfx_text_vcenter(g, FONT_UI, 12, 176, 326, buf, th->txt_muted, 255, ALIGN_LEFT);

    /* 4. Battery & Multi-Mode Power Segmented Card (y=346, h=108) */
    gfx_glass_card(g, 10, 346, 300, 108, 16, 0);
    gfx_hit_add(g, 10, 346, 300, 108, ACT_OPEN_SUB, SUB_BATTERY);

    const char *r_hint = "电池管理 ›";
    if (pkind == 3) {
        snprintf(buf, sizeof(buf), "反向供电 · 电量 %d%%", s->bat_pct);
        r_hint = (s->rev_chg_mode == 2) ? "18W 快充" : "供电与供网";
    } else if (pkind == 2) {
        snprintf(buf, sizeof(buf), "旁路直供 · 电量 %d%%", s->bat_pct);
        r_hint = (s->rev_chg_mode > 0) ? "反向供电待命" : "供电管理 ›";
    } else if (pkind == 1) {
        snprintf(buf, sizeof(buf), "正在充电 · 电量 %d%%", s->bat_pct);
        r_hint = "充电管理 ›";
    } else {
        snprintf(buf, sizeof(buf), "电池供电 · 健康度 %d%%", s->bat_health_pct);
        r_hint = (s->rev_chg_mode == 2) ? "18W 快充待命" :
                 ((s->rev_chg_mode == 1) ? "反向供电待命" : "电池管理 ›");
    }
    gfx_text_vcenter(g, FONT_UI, 12, 22, 366, buf, th->txt_sub, 245, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 12, 296, 366, r_hint, RGB(92, 168, 255), 245, ALIGN_RIGHT);

    snprintf(v1, sizeof(v1), "%d", s->bat_pct);
    gfx_val_unit(g, 22, 412, v1, 30, th->txt_main, 3, "%", 13, th->txt_muted, ALIGN_LEFT);

    /* 24 crisp rounded battery segments */
    int seg_n = 24;
    int act_seg = (s->bat_pct * seg_n + 50) / 100;
    for (int i = 0; i < seg_n; i++) {
        int sx = 86 + i * 8 + (i / 2); /* 24 * 8.5 = 204px -> ends at 290 */
        gfx_col_t sc = (i < act_seg) ? (s->bat_pct <= 20 ? th->bad :
                        (pkind == 3 ? RGB(96, 165, 250) : RGB(52, 211, 153))) : RGB(255, 255, 255);
        int sa = (i < act_seg) ? 245 : 32;
        gfx_round_rect(g, sx, 395, 5, 13, 2, sc, sa, 0, 0);
    }

    char est_s[64];
    double est_dis_w = 0.0;
    fmt_est_battery_time(s, pkind, est_s, sizeof(est_s), &est_dis_w);
    gfx_text_vcenter(g, FONT_UI, 12, 22, 435, est_s, th->txt_muted, 240, ALIGN_LEFT);
    if (pkind == 2) {
        if (s->usb_voltage_mv >= 4000)
            snprintf(buf, sizeof(buf), "%.1f V · %d °C", s->usb_voltage_mv / 1000.0, s->temp_bat);
        else
            snprintf(buf, sizeof(buf), "温度 %d °C", s->temp_bat);
    } else if (pkind == 3) {
        double pw = (s->otg_power_w > 0.01) ? s->otg_power_w : s->power_w;
        if (pw > 0.05) snprintf(buf, sizeof(buf), "输出 %.1f W", pw);
        else snprintf(buf, sizeof(buf), "温度 %d °C", s->temp_bat);
    } else if (pkind == 1) {
        double pw = (s->usb_power_w > 0.05) ? s->usb_power_w : s->power_w;
        if (pw > 0.05) snprintf(buf, sizeof(buf), "输入 %.1f W", pw);
        else snprintf(buf, sizeof(buf), "温度 %d °C", s->temp_bat);
    } else {
        double pw = (est_dis_w > 0.1) ? est_dis_w : calc_est_radio_w(s);
        snprintf(buf, sizeof(buf), "功耗 %.1f W", pw);
    }
    gfx_text_vcenter(g, FONT_UI, 12, 296, 435, buf, th->txt_muted, 235, ALIGN_RIGHT);
}

/* ============================================================================
 * PAGE 2: WIFI 7 & NFC ONE-TAP SCREEN
 * ============================================================================ */
static int get_enabled_wifi_bands(const u60_state_t *s, int out_bands[3], int *tab_io)
{
    int n = 0;
    for (int i = 0; i < 3; i++) {
        if (s->wf_en[i]) out_bands[n++] = i;
    }
    int cur = (tab_io && *tab_io >= 0 && *tab_io <= 2) ? *tab_io : 1;
    if (n > 0) {
        int found = 0;
        for (int i = 0; i < n; i++) {
            if (out_bands[i] == cur) { found = 1; break; }
        }
        if (!found) cur = out_bands[0];
    }
    if (tab_io) *tab_io = cur;
    return n;
}

static void draw_page_wifi(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv,
                           uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[96], qr_str[160];
    int any_on = (s->wf_en[0] || s->wf_en[1] || s->wf_en[2]);
    int wf_any_busy = ms_before(now_ms, s->wf_pend_until[0]) ||
                      ms_before(now_ms, s->wf_pend_until[1]) ||
                      ms_before(now_ms, s->wf_pend_until[2]);
    int btab = nv->wifi_band_tab;
    int en_bands[3];
    int en_cnt = get_enabled_wifi_bands(s, en_bands, &btab);

    /* Header: Wi-Fi + Clean Non-Interactive Status Pill */
    gfx_text_vcenter(g, FONT_UI, 20, 14, 47, "Wi-Fi", th->txt_main, 255, ALIGN_LEFT);
    const char *hdr_st;
    gfx_col_t hdr_dot;
    if (wf_any_busy) {
        hdr_st = "配置中...";
        hdr_dot = RGB(96, 165, 250);
    } else if (s->wifi_idle_sleeping) {
        hdr_st = "空闲休眠";
        hdr_dot = th->warn;
    } else if (any_on) {
        if (s->rep_enabled) hdr_st = "无线中继 + 热点";
        else if (s->wf_en[0] && s->wf_en[1]) hdr_st = "2.4G + 5G · 运行中";
        else if (s->wf_en[0] && s->wf_en[2]) hdr_st = "2.4G + 6G · 运行中";
        else if (s->wf_en[1] && s->wf_en[2]) hdr_st = "5G + 6G · 运行中";
        else if (s->wf_en[1]) hdr_st = "5G · 运行中";
        else if (s->wf_en[0]) hdr_st = "2.4G · 运行中";
        else hdr_st = "6G · 运行中";
        hdr_dot = th->ok;
    } else {
        hdr_st = "已关闭";
        hdr_dot = th->txt_muted;
    }
    int hpw = gfx_text_width(FONT_UI, 11, hdr_st) + 26;
    int hpx = 310 - hpw;
    gfx_glass_card(g, hpx, 35, hpw, 24, 12, 0);
    gfx_disc(g, (float)(hpx + 11), 47.0f, 3.0f, hdr_dot, 245);
    gfx_text_vcenter(g, FONT_UI, 11, hpx + 19, 47, hdr_st, th->txt_main, 245, ALIGN_LEFT);

    /* Card 1: QR & Band Carousel Card (y=66, h=148) */
    gfx_glass_card(g, 10, 66, 300, 148, 16, 0);

    static const char *const bnames[3] = { "2.4G", "5G", "6G" };
    gfx_round_rect(g, 22, 76, 44, 20, 10, RGB(59, 130, 246), 58, RGB(96, 165, 250), 90);
    gfx_text_vcenter(g, FONT_UI, 11, 44, 86, bnames[btab], RGB(118, 182, 255), 255, ALIGN_CENTER);
    gfx_text_vcenter(g, FONT_UI, 12, 74, 86, "扫码连接", th->txt_muted, 240, ALIGN_LEFT);

    /* Band Carousel ('<' + Dots + '>') ONLY shown when multiple Wi-Fi signals are enabled */
    if (en_cnt > 1) {
        gfx_round_rect(g, 212, 76, 22, 20, 10, RGB(255, 255, 255), 20, RGB(255, 255, 255), 34);
        gfx_line_aa(g, 225.0f, 82.0f, 220.5f, 86.0f, 1.5f, th->txt_sub, 245);
        gfx_line_aa(g, 220.5f, 86.0f, 225.0f, 90.0f, 1.5f, th->txt_sub, 245);
        gfx_hit_add(g, 198, 68, 42, 32, ACT_WIFI_TAB_PREV, 0);

        int dots_w = 12 + (en_cnt - 1) * (4 + 5);
        int dx = 257 - dots_w / 2;
        for (int i = 0; i < en_cnt; i++) {
            int sel = (en_bands[i] == btab);
            int dw = sel ? 12 : 4;
            gfx_round_rect(g, dx, 84, dw, 4, 2,
                           sel ? RGB(96, 165, 250) : th->txt_muted,
                           sel ? 245 : 90, 0, 0);
            dx += dw + 5;
        }
        gfx_hit_add(g, 240, 68, 36, 32, ACT_WIFI_TAB_NEXT, 0);

        gfx_round_rect(g, 280, 76, 22, 20, 10, RGB(255, 255, 255), 20, RGB(255, 255, 255), 34);
        gfx_line_aa(g, 289.0f, 82.0f, 293.5f, 86.0f, 1.5f, th->txt_sub, 245);
        gfx_line_aa(g, 293.5f, 86.0f, 289.0f, 90.0f, 1.5f, th->txt_sub, 245);
        gfx_hit_add(g, 276, 68, 34, 32, ACT_WIFI_TAB_NEXT, 0);
    }

    state_wifi_band_qr(s, btab, qr_str, sizeof(qr_str));
    gfx_qr(g, 20, 102, 102, qr_str);
    gfx_hit_add(g, 18, 100, 106, 106, ACT_QR_MODAL, 0);

    const char *ssid = s->wf_ssid[btab][0] ? s->wf_ssid[btab] : s->primary_ssid;
    const char *key  = s->wf_key[btab][0]  ? s->wf_key[btab]  : s->primary_key;
    utf8_fit_px(buf, sizeof(buf), ssid, FONT_UI, 16, 166);
    gfx_text_vcenter(g, FONT_UI, 16, 136, 118, buf, th->txt_main, 255, ALIGN_LEFT);

    if (nv->reveal_key) {
        char kbuf[128];
        utf8_fit_px(kbuf, sizeof(kbuf), key[0] ? key : "无密码", FONT_UI, 13, 144);
        int kw = gfx_text_vcenter(g, FONT_UI, 13, 136, 144, kbuf, th->txt_sub, 245, ALIGN_LEFT);
        gfx_icon_eye(g, 136 + kw + 16, 144, 1, th->txt_sub);
    } else {
        int kw = gfx_text_vcenter(g, FONT_UI, 13, 136, 144, "••••••••", th->txt_sub, 245, ALIGN_LEFT);
        gfx_icon_eye(g, 136 + kw + 16, 144, 0, th->txt_sub);
    }
    gfx_hit_add(g, 132, 130, 168, 28, ACT_REVEAL_KEY, 0);

    int band_cli = 0;
    for (int i = 0; i < s->client_n; i++) {
        if (!s->clients[i].wired &&
            ((btab == 0 && strstr(s->clients[i].band, "2.4")) ||
             (btab == 1 && strstr(s->clients[i].band, "5G")) ||
             (btab == 2 && strstr(s->clients[i].band, "6G")))) band_cli++;
    }
    snprintf(buf, sizeof(buf), "信道 %d", s->wf_ch[btab]);
    gfx_text_vcenter(g, FONT_UI, 12, 136, 174, buf, th->txt_muted, 255, ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "频宽 %d MHz", s->wf_bw[btab]);
    gfx_text_vcenter(g, FONT_UI, 12, 220, 174, buf, th->txt_muted, 255, ALIGN_LEFT);

    const char *enc_s = strstr(s->wf_enc[btab], "sae-mixed") ? "WPA2/3" :
                        (strstr(s->wf_enc[btab], "sae") ? "WPA3" :
                        (!strcmp(s->wf_enc[btab], "none") ? "无加密" : "WPA2"));
    snprintf(buf, sizeof(buf), "加密 %s", enc_s);
    gfx_text_vcenter(g, FONT_UI, 12, 136, 194, buf, th->txt_muted, 255, ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "终端 %d 台", band_cli);
    gfx_text_vcenter(g, FONT_UI, 12, 220, 194, buf, th->txt_muted, 255, ALIGN_LEFT);

    /* Row 2: 2.4G | 5G | NFC Toggle Cards (y=222, h=48) */
    for (int b = 0; b < 3; b++) {
        int cx = 10 + b * 102 + (b == 2 ? 1 : 0);
        int cw = (b == 1) ? 96 : 95;
        if (b < 2) {
            int on = s->wf_en[b];
            int busy = ms_before(now_ms, s->wf_pend_until[b]);
            char bsub[20];
            if (busy) snprintf(bsub, sizeof(bsub), "配置中");
            else if (!on) snprintf(bsub, sizeof(bsub), "已关闭");
            else if (b == 1 && s->wf_bw[1] > 0) snprintf(bsub, sizeof(bsub), "%dM", s->wf_bw[1]);
            else snprintf(bsub, sizeof(bsub), "已启用");

            gfx_glass_card(g, cx, 222, cw, 48, 14, on);
            gfx_text_vcenter(g, FONT_UI, 14, cx + 10, 236, bnames[b], th->txt_main, 255, ALIGN_LEFT);
            gfx_text_vcenter(g, FONT_UI, 11, cx + 10, 255, bsub,
                             busy ? RGB(118, 182, 255) : th->txt_muted, 255, ALIGN_LEFT);
            gfx_ios_switch_busy(g, cx + cw - 44, 235, 36, 20, on, busy, now_ms);
            gfx_hit_add(g, cx, 222, cw, 48, ACT_WIFI_BAND, b);
        } else {
            int on = s->nfc_enabled;
            int busy = ms_before(now_ms, s->nfc_pend_until);
            const char *nsub = busy ? "配置中" : (on ? "已启用" : "已关闭");
            gfx_glass_card(g, cx, 222, cw, 48, 14, on);
            gfx_text_vcenter(g, FONT_UI, 14, cx + 10, 236, "NFC", th->txt_main, 255, ALIGN_LEFT);
            gfx_text_vcenter(g, FONT_UI, 11, cx + 10, 255, nsub,
                             busy ? RGB(118, 182, 255) : th->txt_muted, 255, ALIGN_LEFT);
            gfx_ios_switch_busy(g, cx + cw - 44, 235, 36, 20, on, busy, now_ms);
            gfx_hit_add(g, cx, 222, cw, 48, ACT_NFC_TOGGLE, 0);
        }
    }

    /* Card 3: Connected Devices Card (Wired + Wireless, y=278, h=86) */
    gfx_glass_card(g, 10, 278, 300, 86, 16, 0);
    gfx_hit_add(g, 10, 278, 300, 86, ACT_OPEN_SUB, SUB_CLIENTS);

    snprintf(buf, sizeof(buf), "接入终端 %d 台", s->client_n);
    gfx_text_vcenter(g, FONT_UI, 12, 22, 296, buf, th->txt_sub, 240, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 286, 296, "终端列表", th->txt_muted, 235, ALIGN_RIGHT);
    gfx_chevron_right(g, 293.0f, 296.0f, 3.5f, th->txt_muted, 215);

    gfx_round_rect(g, 22, 316, 32, 32, 9, RGB(59, 130, 246), 45, RGB(96, 165, 250), 65);
    gfx_icon_phone(g, 38, 332, RGB(147, 197, 253));

    if (s->client_n > 0) {
        const u60_client_t *cl = &s->clients[0];
        char hfit[48];
        utf8_fit_px(hfit, sizeof(hfit), cl->hostname[0] ? cl->hostname : (cl->wired ? "USB 有线终端" : "无线终端"),
                    FONT_UI, 14, 132);
        gfx_text_vcenter(g, FONT_UI, 14, 64, 323, hfit, th->txt_main, 255, ALIGN_LEFT);
        if (cl->wired) {
            const char *ub = (cl->band[0] && strcmp(cl->band, "有线") != 0) ? cl->band : "USB-CDC-NCM";
            snprintf(buf, sizeof(buf), "%s · %s", ub, cl->ip);
        } else {
            snprintf(buf, sizeof(buf), "%s %d dBm · %s",
                     cl->band[0] ? cl->band : "5G", cl->signal_dbm, cl->ip);
        }
        gfx_text_vcenter(g, FONT_UI, 11, 64, 342, buf, th->txt_muted, 235, ALIGN_LEFT);

        char sv[20], su[10];
        fmt_speed_parts(s->rx_bps, s->unit_mb_s, sv, sizeof(sv), su, sizeof(su));
        int tw = gfx_val_unit(g, 296, 338, sv, 18, th->txt_main, 3, su, 11, th->txt_muted, ALIGN_RIGHT);
        gfx_text_base(g, FONT_UI, 11, 296 - tw - 4, 338, "↓", th->txt_muted, 230, ALIGN_RIGHT);
    } else {
        gfx_text_vcenter(g, FONT_UI, 13, 64, 324, "暂无接入终端", th->txt_sub, 240, ALIGN_LEFT);
        gfx_text_vcenter(g, FONT_UI, 11, 64, 342, "USB 有线网络与 Wi-Fi 热点已就绪", th->txt_muted, 220, ALIGN_LEFT);
    }

    /* Row 4: 3 Bottom Action Tiles (y=372, h=68) */
    int txp = s->wf_txp[btab] > 0 ? s->wf_txp[btab] : (s->wf_txp[1] > 0 ? s->wf_txp[1] : 30);
    int chprobe_busy = s->chprobe_scanning || ms_before(now_ms, s->chprobe_pend_until);
    const char *p_mode = (txp >= 29) ? "高功率" :
                         ((txp >= 26) ? "强劲" :
                         ((txp >= 23) ? "增强" :
                         ((txp >= 20) ? "均衡" :
                         ((txp >= 17) ? "标准" : "节能"))));
    const char *t_titles[3] = { "发射功率", "国家地区", "信道探测" };
    char s0[24], s1[24], s2[24];
    snprintf(s0, sizeof(s0), "%s %ddB", p_mode, txp);
    snprintf(s1, sizeof(s1), "%s", s->wifi_country[0] ? s->wifi_country : "CN");
    if (chprobe_busy)
        snprintf(s2, sizeof(s2), "探测中...");
    else if (any_on && s->wf_ch[btab] > 0)
        snprintf(s2, sizeof(s2), "%s · CH%d", bnames[btab], s->wf_ch[btab]);
    else
        snprintf(s2, sizeof(s2), "频谱与干扰");
    const char *t_subs[3] = { s0, s1, s2 };
    int t_sub_ids[3] = { SUB_WIFI_CFG, SUB_WIFI_CFG, SUB_WIFI_CHAN };

    for (int i = 0; i < 3; i++) {
        int cx = 10 + i * 102 + (i == 2 ? 1 : 0);
        int cw = (i == 1) ? 96 : 95;
        int tile_busy = (i < 2) ? ms_before(now_ms, s->wf_cfg_pend_until)
                                : (chprobe_busy || ms_before(now_ms, s->wf_cfg_pend_until));
        gfx_glass_card(g, cx, 372, cw, 66, 14, 0);
        gfx_text_vcenter(g, FONT_UI, 14, cx + 11, 393, t_titles[i], th->txt_main, 255, ALIGN_LEFT);
        if (tile_busy) {
            gfx_spinner(g, (float)(cx + cw - 12), 393.0f, 4.6f, 1.5f, now_ms, RGB(96, 165, 250));
        } else {
            gfx_chevron_right(g, (float)(cx + cw - 11), 393.0f, 3.4f, th->txt_muted, 235);
        }
        gfx_text_vcenter(g, FONT_UI, 12, cx + 11, 417, t_subs[i], th->txt_muted, 255, ALIGN_LEFT);
        gfx_hit_add(g, cx, 372, cw, 66, ACT_OPEN_SUB, t_sub_ids[i]);
    }
}

/* ============================================================================
 * PAGE 1: NETWORK & BASEBAND SCREEN
 * ============================================================================ */
static void draw_five_bars(gfx_ctx_t *g, int x_right, int y_bot, int level, gfx_col_t col)
{
    int x0 = x_right - (5 * 4 + 4 * 3);
    for (int i = 0; i < 5; i++) {
        int bh = 5 + i * 4; /* 5, 9, 13, 17, 21 */
        int on = (i < level);
        gfx_round_rect(g, x0 + i * 7, y_bot - bh, 4, bh, 2, col, on ? 245 : 34, 0, 0);
    }
}

static void draw_page_network(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv,
                              uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[96], v1[24];

    /* Header: 网络 + Dark Status Pill */
    const char *rat_s = norm_rat_label(s);
    gfx_text_vcenter(g, FONT_UI, 20, 14, 47, "网络", th->txt_main, 255, ALIGN_LEFT);

    if (s->airplane_mode)
        snprintf(buf, sizeof(buf), "飞行模式 · 射频已关");
    else if (!s->data_enabled)
        snprintf(buf, sizeof(buf), "%s · 数据关闭", rat_s);
    else
        snprintf(buf, sizeof(buf), s->registered
            ? (s->hst_mode ? (s->roaming ? "%s · R · 高铁" : "%s · 高铁 · 已连接")
                           : (s->roaming ? "%s · R · 已连接" : "%s · 已连接"))
            : "%s · 搜索中", rat_s);
    int pw = gfx_text_width(FONT_UI, 11, buf) + 26;
    int px = 310 - pw;
    gfx_glass_card(g, px, 35, pw, 24, 12, 0);
    gfx_col_t st_c = s->airplane_mode ? RGB(245, 158, 11) :
                     (!s->data_enabled ? th->txt_muted : (s->registered ? ((s->rsrp >= -95) ? th->ok : th->warn) : th->bad));
    gfx_disc(g, (float)(px + 11), 47.0f, 3.0f, st_c, 245);
    gfx_text_vcenter(g, FONT_UI, 11, px + 19, 47, buf, th->txt_main, 245, ALIGN_LEFT);

    /* Row 1: RSRP & SINR Signal Cards (y=66, h=76) */
    int has_rf = (!s->airplane_mode && s->registered);
    gfx_glass_card(g, 10, 66, 146, 76, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 12, 22, 83, "信号强度", th->txt_muted, 240, ALIGN_LEFT);
    if (!has_rf) {
        const char *off_lbl = s->airplane_mode ? "已关闭" : "无信号";
        gfx_col_t   off_col = s->airplane_mode ? RGB(245, 158, 11) : th->txt_muted;
        gfx_round_rect(g, 102, 74, 42, 18, 9, off_col, 38, off_col, 62);
        gfx_text_vcenter(g, FONT_UI, 10, 123, 83, off_lbl, off_col, 255, ALIGN_CENTER);
        gfx_val_unit(g, 22, 127, "--", 28, th->txt_muted, 4, "dBm", 11, th->txt_muted, ALIGN_LEFT);
        draw_five_bars(g, 144, 127, 0, th->txt_muted);
    } else {
        const char *rq_txt = (s->rsrp >= -85) ? "极佳" : ((s->rsrp >= -95) ? "良好" : ((s->rsrp >= -105) ? "一般" : "较弱"));
        gfx_col_t   rq_col = (s->rsrp >= -95) ? th->ok : ((s->rsrp >= -105) ? th->warn : th->bad);
        int         rq_bars = (s->rsrp >= -82) ? 5 : ((s->rsrp >= -90) ? 4 : ((s->rsrp >= -98) ? 3 : ((s->rsrp >= -108) ? 2 : 1)));
        gfx_round_rect(g, 108, 74, 36, 18, 9, rq_col, 42, rq_col, 65);
        gfx_text_vcenter(g, FONT_UI, 10, 126, 83, rq_txt, rq_col, 255, ALIGN_CENTER);
        snprintf(v1, sizeof(v1), "%d", s->rsrp);
        gfx_val_unit(g, 22, 127, v1, 28, rq_col, 3, "dBm", 11, th->txt_muted, ALIGN_LEFT);
        draw_five_bars(g, 144, 127, rq_bars, rq_col);
    }

    gfx_glass_card(g, 164, 66, 146, 76, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 12, 176, 83, "信噪比", th->txt_muted, 240, ALIGN_LEFT);
    if (!has_rf) {
        const char *off_lbl = s->airplane_mode ? "已关闭" : "无信号";
        gfx_col_t   off_col = s->airplane_mode ? RGB(245, 158, 11) : th->txt_muted;
        gfx_round_rect(g, 256, 74, 42, 18, 9, off_col, 38, off_col, 62);
        gfx_text_vcenter(g, FONT_UI, 10, 277, 83, off_lbl, off_col, 255, ALIGN_CENTER);
        gfx_val_unit(g, 176, 127, "--", 28, th->txt_muted, 4, "dB", 11, th->txt_muted, ALIGN_LEFT);
        draw_five_bars(g, 298, 127, 0, th->txt_muted);
    } else {
        const char *sq_txt = (s->sinr >= 15.0) ? "极佳" : ((s->sinr >= 8.0) ? "良好" : ((s->sinr >= 3.0) ? "一般" : "较弱"));
        gfx_col_t   sq_col = (s->sinr >= 10.0) ? th->ok : ((s->sinr >= 3.0) ? th->warn : th->bad);
        int         sq_bars = (s->sinr >= 18.0) ? 5 : ((s->sinr >= 12.0) ? 4 : ((s->sinr >= 6.0) ? 3 : ((s->sinr >= 1.0) ? 2 : 1)));
        gfx_round_rect(g, 262, 74, 36, 18, 9, sq_col, 42, sq_col, 65);
        gfx_text_vcenter(g, FONT_UI, 10, 280, 83, sq_txt, sq_col, 255, ALIGN_CENTER);
        snprintf(v1, sizeof(v1), "%.1f", s->sinr);
        gfx_val_unit(g, 176, 127, v1, 28, sq_col, 3, "dB", 11, th->txt_muted, ALIGN_LEFT);
        draw_five_bars(g, 298, 127, sq_bars, sq_col);
    }

    /* Row 2: 3 Quick Action Cards (邻区监测 | 频段锁定 | 网络控制, y=150, h=58) */
    int locked_any = (s->nr_locked || s->lte_locked || is_bands_custom_locked(s));
    int band_busy  = ms_before(now_ms, s->band_pend_until);
    int sim_busy   = ms_before(now_ms, s->sim_pend_until);
    int rec_busy   = ms_before(now_ms, s->reconn_pend_until);
    int ctl_busy   = sim_busy || rec_busy || ms_before(now_ms, s->data_pend_until) || ms_before(now_ms, s->air_pend_until);
    const char *ctl_sub;
    if (sim_busy) {
        ctl_sub = "切卡中...";
    } else if (rec_busy) {
        ctl_sub = "重拨中...";
    } else if (s->airplane_mode) {
        ctl_sub = "飞行模式";
    } else if (!s->data_enabled) {
        ctl_sub = "数据已关";
    } else if (s->has_internal_sim) {
        if (!strcmp(s->current_sim, "internal"))
            ctl_sub = s->registered ? "内置卡在线" : "内置卡待机";
        else if (!strcmp(s->current_sim, "external"))
            ctl_sub = s->registered ? "外插卡在线" : "外插卡待机";
        else
            ctl_sub = "数据卡未知";
    } else {
        ctl_sub = s->registered ? "数据在线" : "搜索网络";
    }
    const char *a_t[3] = { "邻区监测", "频段锁定", "网络控制" };
    const char *a_s[3] = {
        "周边小区",
        band_busy ? "配置中..." : (locked_any ? "已锁频段" : "默认全频"),
        ctl_sub
    };
    int a_act[3] = { ACT_OPEN_SUB, ACT_OPEN_SUB, ACT_OPEN_SUB };
    int a_prm[3] = { SUB_NBR, SUB_BANDLOCK, SUB_NETCTL };

    for (int i = 0; i < 3; i++) {
        int cx = 10 + i * 102 + (i == 2 ? 1 : 0);
        int cw = (i == 1) ? 96 : 95;
        int busy = (i == 1 && band_busy) || (i == 2 && ctl_busy);
        gfx_glass_card(g, cx, 150, cw, 58, 14, (i == 1 && locked_any) || busy);
        gfx_text_vcenter(g, FONT_UI, 14, cx + 11, 169, a_t[i], th->txt_main, 255, ALIGN_LEFT);
        if (busy) {
            gfx_spinner(g, (float)(cx + cw - 12), 169.0f, 4.8f, 1.55f, now_ms, RGB(96, 165, 250));
        } else {
            gfx_chevron_right(g, (float)(cx + cw - 11), 169.0f, 3.4f, th->txt_muted, 235);
        }
        gfx_text_vcenter(g, FONT_UI, 12, cx + 11, 191, a_s[i],
                         busy ? RGB(118, 182, 255) : th->txt_muted, 255, ALIGN_LEFT);
        gfx_hit_add(g, cx, 150, cw, 58, a_act[i], a_prm[i]);
    }

    /* Row 3: 6-Cell Modem Telemetry Matrix Card (y=216, h=140) */
    gfx_glass_card(g, 10, 216, 300, 140, 16, 0);

    /* Cell (0,0): 注册状态 & Real Operator Name / UE-Logo + compact [R] (non-clickable) */
    gfx_text_vcenter(g, FONT_UI, 12, 22, 233, "注册状态", th->txt_muted, 255, ALIGN_LEFT);
    char reg_raw[80];
    gfx_col_t reg_col = th->txt_main;
    int max_c00 = (s->registered && s->roaming) ? 116 : 136;
    if (s->airplane_mode) {
        snprintf(reg_raw, sizeof(reg_raw), "飞行模式");
        reg_col = RGB(245, 158, 11);
    } else if (!s->registered && (!strcmp(s->sim_state, "absent") || !s->iccid[0])) {
        snprintf(reg_raw, sizeof(reg_raw), "未检测到卡");
        reg_col = th->bad;
    } else if (!s->registered) {
        snprintf(reg_raw, sizeof(reg_raw), "搜索网络中");
        reg_col = th->warn;
    } else {
        snprintf(reg_raw, sizeof(reg_raw), "%s", clean_carrier(s));
    }
    int c00_sz = (gfx_text_width(FONT_UI, 14, reg_raw) > max_c00) ? 12 : 14;
    utf8_fit_px(buf, sizeof(buf), reg_raw, FONT_UI, c00_sz, max_c00);
    int rw00 = gfx_text_vcenter(g, FONT_UI, c00_sz, 22, 253, buf, reg_col, 255, ALIGN_LEFT);
    if (!s->airplane_mode && s->registered && s->roaming) {
        draw_roam_r(g, 22 + rw00 + 5, 253);
    }

    /* Cell (0,1): Band / Bandwidth */
    gfx_text_vcenter(g, FONT_UI, 12, 164, 233, "频段与带宽 ›", th->txt_muted, 255, ALIGN_LEFT);
    char bw_raw[64];
    if (!has_rf) snprintf(bw_raw, sizeof(bw_raw), "--");
    else if (s->bw_mhz > 0) snprintf(bw_raw, sizeof(bw_raw), "%s · %d MHz", s->band[0] ? s->band : "--", s->bw_mhz);
    else snprintf(bw_raw, sizeof(bw_raw), "%s", s->band[0] ? s->band : "--");
    int c01_sz = (gfx_text_width(FONT_UI, 14, bw_raw) > 138) ? 12 : 14;
    utf8_fit_px(buf, sizeof(buf), bw_raw, FONT_UI, c01_sz, 138);
    gfx_text_vcenter(g, FONT_UI, c01_sz, 164, 253, buf, has_rf ? th->txt_main : th->txt_muted, 255, ALIGN_LEFT);
    gfx_hit_add(g, 158, 222, 148, 42, ACT_OPEN_SUB, SUB_CARRIERS);

    /* Cell (1,0): ARFCN / PCI */
    gfx_text_vcenter(g, FONT_UI, 12, 22, 277, "ARFCN / PCI", th->txt_muted, 255, ALIGN_LEFT);
    if (!has_rf) snprintf(buf, sizeof(buf), "-- / --");
    else snprintf(buf, sizeof(buf), "%ld / %d", s->arfcn, s->pci);
    gfx_text_vcenter(g, FONT_NUM, 15, 22, 297, buf, has_rf ? th->txt_main : th->txt_muted, 255, ALIGN_LEFT);

    /* Cell (1,1): RSRQ */
    gfx_text_vcenter(g, FONT_UI, 12, 164, 277, "RSRQ", th->txt_muted, 255, ALIGN_LEFT);
    if (!has_rf) snprintf(buf, sizeof(buf), "--");
    else snprintf(buf, sizeof(buf), "%d dB", s->rsrq);
    gfx_text_vcenter(g, FONT_NUM, 15, 164, 297, buf, has_rf ? th->txt_main : th->txt_muted, 255, ALIGN_LEFT);

    /* Cell (2,0): QCI / AMBR + 刷新 (Non-blocking, never stuck on syncing) */
    int ambr_busy = !s->airplane_mode && (ms_before(now_ms, s->ambr_pend_until) || s->ambr_syncing);
    int qw = 0;
    if (!s->airplane_mode && s->qci > 0) {
        char qnum[12];
        snprintf(qnum, sizeof(qnum), "%d", s->qci);
        gfx_col_t qcol = (s->qci <= 6)
                         ? th->ok
                         : (th->is_light ? RGB(217, 119, 6) : RGB(251, 191, 36));
        qw = gfx_text_base(g, FONT_UI, 12, 22, 324, "QCI ", th->txt_muted, 245, ALIGN_LEFT);
        int nx = 22 + qw + 1;
        int nw = gfx_text_base(g, FONT_NUM, 17, nx, 325, qnum, qcol, 255, ALIGN_LEFT);
        gfx_text_base(g, FONT_NUM, 17, nx + 1, 325, qnum, qcol, 140, ALIGN_LEFT);
        qw += nw + 2;
        qw += gfx_text_base(g, FONT_UI, 12, 22 + qw, 324, " · AMBR ", th->txt_muted, 245, ALIGN_LEFT);
    } else {
        qw = gfx_text_base(g, FONT_UI, 12, 22, 324, "QCI / AMBR ", th->txt_muted, 255, ALIGN_LEFT);
    }
    if (ambr_busy) {
        gfx_spinner(g, 28.0f + qw, 319.0f, 5.2f, 1.8f, now_ms, RGB(92, 168, 255));
    } else if (!s->airplane_mode) {
        gfx_text_base(g, FONT_UI, 12, 22 + qw, 324, "刷新", RGB(92, 168, 255), 255, ALIGN_LEFT);
    }
    if (!s->airplane_mode && s->ambr_dl > 0) {
        char rate_s[32];
        snprintf(rate_s, sizeof(rate_s), "%d / %d", s->ambr_dl, s->ambr_ul);
        int uw = gfx_text_width(FONT_UI, 11, "Mbps");
        int r_sz = (gfx_text_width(FONT_UI, 14, rate_s) + 4 + uw > 134) ? 13 : 14;
        int rw = gfx_text_base(g, FONT_UI, r_sz, 22, 345, rate_s, th->txt_main, 255, ALIGN_LEFT);
        gfx_text_base(g, FONT_UI, 11, 22 + rw + 4, 345, "Mbps", th->txt_sub, 245, ALIGN_LEFT);
    } else {
        if (s->airplane_mode) {
            snprintf(buf, sizeof(buf), "射频已关闭");
        } else if (!s->registered && !s->iccid[0]) {
            snprintf(buf, sizeof(buf), "未检测到卡");
        } else if (ambr_busy) {
            snprintf(buf, sizeof(buf), "同步签约速率...");
        } else if (s->qci > 0) {
            snprintf(buf, sizeof(buf), "已激活 · 点击刷新");
        } else {
            snprintf(buf, sizeof(buf), s->registered ? "默认承载 · 点击刷新" : "等待网络注册");
        }
        int q_sz = (gfx_text_width(FONT_UI, 14, buf) > 134) ? 12 : 14;
        gfx_text_vcenter(g, FONT_UI, q_sz, 22, 340, buf, s->airplane_mode ? th->txt_muted : th->txt_main, 255, ALIGN_LEFT);
    }
    if (!s->airplane_mode)
        gfx_hit_add(g, 14, 310, 144, 42, ACT_REFRESH_AMBR, 0);

    /* Cell (2,1): Network Settings (Mode, PLMN Registration & APN Subpage) */
    int net_busy = ms_before(now_ms, s->mdm_pend_until) ||
                   ms_before(now_ms, s->plmn_reg_pend_until) ||
                   ms_before(now_ms, s->apn_pend_until) ||
                   s->plmn_scanning || ms_before(now_ms, s->plmn_scan_pend_until);
    gfx_text_vcenter(g, FONT_UI, 12, 164, 320, "网络设置 ›", th->txt_muted, 255, ALIGN_LEFT);
    if (net_busy)
        gfx_spinner(g, 232.0f, 320.0f, 4.6f, 1.5f, now_ms, RGB(96, 165, 250));
    {
        int is_nr_only  = (!strcmp(s->mode_pref, "nr_only") || !strcmp(s->mode_pref, "5g_sa"));
        int is_lte_only = (!strcmp(s->mode_pref, "lte_only") || !strcmp(s->mode_pref, "4g_only"));
        const char *m_part = is_nr_only ? "仅 5G SA" :
                             (is_lte_only ? "仅 4G LTE" :
                             (!strcmp(s->net_sel_mode, "manual") ? "手动" : "自动"));
        int has_dnn = (!s->airplane_mode && s->dnn[0] && strcmp(s->dnn, "null") != 0 && strcmp(s->dnn, "--") != 0);
        int is_man_apn = (!strcmp(s->apn_mode, "manual") && s->cfg_apn[0]);
        const char *apn_part;
        if (ms_before(now_ms, s->apn_pend_until))
            apn_part = is_man_apn ? s->cfg_apn : (has_dnn ? s->dnn : "APN");
        else if (has_dnn)
            apn_part = s->dnn;
        else if (is_man_apn)
            apn_part = s->cfg_apn;
        else
            apn_part = "APN";

        char set_raw[80];
        snprintf(set_raw, sizeof(set_raw), "%s · %s", m_part, apn_part);
        if (gfx_text_width(FONT_UI, 14, set_raw) > 138 && (is_nr_only || is_lte_only)) {
            snprintf(set_raw, sizeof(set_raw), "%s · %s", is_nr_only ? "仅 5G" : "仅 4G", apn_part);
        }
        int c21_sz = (gfx_text_width(FONT_UI, 14, set_raw) > 138) ? 12 : 14;
        utf8_fit_px(buf, sizeof(buf), set_raw, FONT_UI, c21_sz, 138);
        gfx_text_vcenter(g, FONT_UI, c21_sz, 164, 340, buf, th->txt_main, 255, ALIGN_LEFT);
    }
    gfx_hit_add(g, 158, 310, 148, 42, ACT_OPEN_SUB, SUB_NETMODE);

    /* Row 4: Monthly Traffic & Scrollable 8-Day (今天 + 倒数7天) Bar Chart Card (y=364, h=92) */
    int traf_warn = is_traffic_warn(s);
    gfx_glass_card(g, 10, 364, 300, 92, 16, 0);
    gfx_hit_add(g, 10, 364, 300, 92, ACT_OPEN_SUB, SUB_TRAFFIC);
    int mw = gfx_text_base(g, FONT_UI, 12, 22, 383, "本月已用 ",
                           traf_warn ? th->bad : th->txt_sub, 240, ALIGN_LEFT);
    char mv[20], mu[10];
    fmt_bytes_parts(s->month_bytes, mv, sizeof(mv), mu, sizeof(mu));
    int vw = gfx_text_base(g, FONT_NUM, 20, 22 + mw, 386, mv,
                           traf_warn ? th->bad : th->txt_main, 255, ALIGN_LEFT);
    gfx_text_base(g, FONT_UI, 11, 22 + mw + vw + 3, 383, mu,
                  traf_warn ? th->bad : th->txt_muted, 255, ALIGN_LEFT);

    int rday = (s->reset_day >= 1 && s->reset_day <= 31) ? s->reset_day : 1;
    if (s->quota_gb > 0)
        snprintf(buf, sizeof(buf), "%dG · %d日刷新", s->quota_gb, rday);
    else
        snprintf(buf, sizeof(buf), "不限量 · %d日刷新", rday);
    gfx_text_vcenter(g, FONT_UI, 11, 296, 378, buf,
                     traf_warn ? th->bad : th->txt_muted, 235, ALIGN_RIGHT);

    int sc_x = nv ? nv->net_traf_scroll_x : NET_TRAF_MAX_SCROLL;
    if (sc_x < 0) sc_x = 0;
    if (sc_x > NET_TRAF_MAX_SCROLL) sc_x = NET_TRAF_MAX_SCROLL;

    uint64_t dmax = 500ULL * 1024ULL * 1024ULL;
    for (int i = 0; i < RECENT_DAYS_CNT; i++) {
        if (s->recent_day_bytes[i] > dmax) dmax = s->recent_day_bytes[i];
    }

    int old_cx0 = g->clip_x0, old_cy0 = g->clip_y0, old_cx1 = g->clip_x1, old_cy1 = g->clip_y1;
    int old_ox = g->ox, old_oy = g->oy;
    int vx0 = 18 + old_ox, vy0 = 388 + old_oy, vx1 = 302 + old_ox, vy1 = 450 + old_oy;
    if (vx0 < old_cx0) vx0 = old_cx0;
    if (vy0 < old_cy0) vy0 = old_cy0;
    if (vx1 > old_cx1) vx1 = old_cx1;
    if (vy1 > old_cy1) vy1 = old_cy1;

    if (vx1 > vx0 && vy1 > vy0) {
        g->clip_x0 = vx0; g->clip_y0 = vy0; g->clip_x1 = vx1; g->clip_y1 = vy1;
        g->ox = old_ox - sc_x;

        for (int i = 0; i < RECENT_DAYS_CNT; i++) {
            int col_cx = 45 + i * 54; /* 8 columns (0=7d ago .. 6=昨天, 7=今天); at sc_x=148, 今天 is at x=275 */
            int screen_cx = col_cx - sc_x;
            if (screen_cx < -16 || screen_cx > 336) continue;

            uint64_t bval = s->recent_day_bytes[i];
            int is_td = (i == RECENT_DAYS_CNT - 1);
            int is_yd = (i == RECENT_DAYS_CNT - 2);
            int bx = col_cx - 11;

            gfx_round_rect(g, bx, 405, 22, 23, 6, RGB(255, 255, 255), 18, 0, 0);
            if (bval > 0) {
                int bh = (int)((bval * 23ULL) / dmax);
                if (bh < 6) bh = 6;
                if (bh > 23) bh = 23;
                gfx_round_rect(g, bx, 428 - bh, 22, bh, 6,
                               is_td ? (traf_warn ? th->bad : RGB(92, 156, 255)) : RGB(125, 168, 232),
                               is_td ? 248 : 160, 0, 0);

                double dgb = (double)bval / (1024.0 * 1024.0 * 1024.0);
                double dmb = (double)bval / (1024.0 * 1024.0);
                if (dgb >= 100.0) snprintf(buf, sizeof(buf), "%.0fG", dgb);
                else if (dgb >= 1.0) snprintf(buf, sizeof(buf), "%.1fG", dgb);
                else if (dmb >= 1.0) snprintf(buf, sizeof(buf), "%.0fM", dmb);
                else snprintf(buf, sizeof(buf), "<1M");
                gfx_text_vcenter(g, FONT_NUM, 10, col_cx, 396, buf,
                                 is_td ? (traf_warn ? th->bad : th->txt_main) : th->txt_sub,
                                 is_td ? 248 : 215, ALIGN_CENTER);
            } else {
                gfx_text_vcenter(g, FONT_NUM, 10, col_cx, 396, "0M",
                                 th->txt_muted, 118, ALIGN_CENTER);
            }

            const char *dlbl = s->recent_day_labels[i][0] ? s->recent_day_labels[i] : (is_td ? "今天" : "");
            gfx_text_vcenter(g, (is_td || is_yd) ? FONT_UI : FONT_NUM, 10, col_cx, 439,
                             dlbl,
                             is_td ? th->txt_main : (is_yd ? th->txt_sub : th->txt_muted),
                             is_td ? 250 : 225, ALIGN_CENTER);
        }

        g->ox = old_ox; g->oy = old_oy;
        g->clip_x0 = old_cx0; g->clip_y0 = old_cy0; g->clip_x1 = old_cx1; g->clip_y1 = old_cy1;
    }

    /* Subtle horizontal scroll position track & thumb (y=451) */
    gfx_round_rect(g, 124, 451, 72, 2, 1, RGB(255, 255, 255), 26, 0, 0);
    int thumb_x = 124 + (sc_x * 40) / NET_TRAF_MAX_SCROLL;
    gfx_round_rect(g, thumb_x, 451, 32, 2, 1, RGB(148, 184, 255), 175, 0, 0);
}

/* ============================================================================
 * STANDALONE SUBPAGE: IP CHECK, SPEEDTEST & SMS INBOX (SUB_TOOLS)
 * ============================================================================ */
static int draw_sub_tools(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv, uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[96];

    /* Card 1: Mwrt Web Console & IPAv5.5 Hardware Offload Summary (y=70, h=104) */
    gfx_glass_card(g, 10, 70, 300, 104, 16, s->wan_up);
    gfx_hit_add(g, 10, 70, 300, 104, ACT_OPEN_SUB, SUB_CHARTS);

    gfx_round_rect(g, 22, 83, 62, 20, 10, RGB(59, 130, 246), 55, RGB(96, 165, 250), 85);
    gfx_text_vcenter(g, FONT_UI, 11, 53, 93, "Mwrt", RGB(125, 188, 255), 255, ALIGN_CENTER);
    gfx_text_vcenter(g, FONT_UI, 12, 92, 93, "IPAv5.5 + WDI3 硬件加速", th->txt_muted, 240, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 286, 93, "状态监控", RGB(92, 168, 255), 245, ALIGN_RIGHT);
    gfx_chevron_right(g, 293.0f, 93.0f, 3.4f, RGB(92, 168, 255), 235);

    gfx_text_vcenter(g, FONT_UI, 16, 22, 125, "http://mwrt.me", th->txt_main, 255, ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "本机管理地址 192.168.0.1 · 内核 %s",
             s->kernel[0] ? s->kernel : "7.3.9-u60pro");
    utf8_fit_px(buf, sizeof(buf), buf, FONT_UI, 11, 274);
    gfx_text_vcenter(g, FONT_UI, 11, 22, 153, buf, th->txt_muted, 235, ALIGN_LEFT);

    /* Row 2: 3 Quick Tool Tiles (网速测速 | 出口查询 | 延迟检测, y=184, h=62) */
    const char *tt[3] = { "网速测速", "出口查询", "延迟检测" };
    char ts0[32], ts2[32];
    static const char *const st_src_names[4] = { "全球网测", "自动择优", "Ookla", "多源 CDN" };
    int sel_st = (s->st_src >= 0 && s->st_src < 4) ? s->st_src : 0;
    if (s->st_running)
        snprintf(ts0, sizeof(ts0), "正在测速...");
    else
        utf8_fit_px(ts0, sizeof(ts0), st_src_names[sel_st], FONT_UI, 11, 76);
    int lat_busy_tile = s->lat_loading && ms_before(now_ms, s->lat_pend_until);
    {
        int done_c = 0, ok_c = 0, sum_ms = 0;
        for (int k = 0; k < LATENCY_ITEM_CNT; k++) {
            if (s->lat_done[k]) {
                done_c++;
                if (s->lat_ms[k] > 0) {
                    ok_c++;
                    sum_ms += s->lat_ms[k];
                }
            }
        }
        if (lat_busy_tile)
            snprintf(ts2, sizeof(ts2), "正在检测...");
        else if (ok_c > 0)
            snprintf(ts2, sizeof(ts2), "均值 %d ms", (sum_ms + ok_c / 2) / ok_c);
        else if (done_c > 0)
            snprintf(ts2, sizeof(ts2), "连接超时");
        else
            snprintf(ts2, sizeof(ts2), "应用与游戏");
    }
    const char *ts[3] = { ts0, "公网 IPv4/v6", ts2 };
    int t_ids[3] = { SUB_SPEEDTEST, SUB_IPCHECK, SUB_LATENCY };

    for (int i = 0; i < 3; i++) {
        int cx = 10 + i * 102 + (i == 2 ? 1 : 0);
        int cw = (i == 1) ? 96 : 95;
        int t_busy = (i == 0 && s->st_running) || (i == 2 && lat_busy_tile);
        gfx_glass_card(g, cx, 184, cw, 62, 14, t_busy);
        gfx_text_vcenter(g, FONT_UI, 13, cx + 11, 205, tt[i], th->txt_main, 255, ALIGN_LEFT);
        if (t_busy) {
            gfx_spinner(g, (float)(cx + cw - 12), 205.0f, 4.6f, 1.5f, now_ms, RGB(96, 165, 250));
        } else {
            gfx_chevron_right(g, (float)(cx + cw - 12), 205.0f, 3.4f, th->txt_muted, 200);
        }
        gfx_text_vcenter(g, FONT_UI, 11, cx + 11, 227, ts[i],
                         t_busy ? RGB(118, 182, 255) : th->txt_muted, 235, ALIGN_LEFT);
        gfx_hit_add(g, cx, 184, cw, 62, ACT_OPEN_SUB, t_ids[i]);
    }

    /* Card 3: SMS Inbox Preview Card with iOS-style Red Unread Badge (y=256, h=108) */
    int unread_sms_n = count_unread_sms(s, nv);
    gfx_glass_card(g, 10, 256, 300, 108, 16, unread_sms_n > 0);
    gfx_hit_add(g, 10, 256, 300, 108, ACT_OPEN_SUB, SUB_SMS);

    gfx_icon_badge(g, 22, 270, 32, RGB(139, 92, 246), ICON_BELL);
    if (unread_sms_n > 0)
        draw_ios_red_badge(g, 51, 272, unread_sms_n);

    gfx_text_vcenter(g, FONT_UI, 14, 64, 286, "短信收件箱", th->txt_main, 255, ALIGN_LEFT);
    if (unread_sms_n > 0)
        snprintf(buf, sizeof(buf), "未读 %d · 共 %d 条", unread_sms_n, s->sms_total);
    else
        snprintf(buf, sizeof(buf), "共 %d 条", s->sms_total);
    gfx_text_vcenter(g, FONT_UI, 11, 286, 286, buf, th->txt_muted, 235, ALIGN_RIGHT);
    gfx_chevron_right(g, 293.0f, 286.0f, 3.4f, th->txt_muted, 200);

    char snip[128], raw_sms[256];
    if (s->sms_latest_text[0]) {
        char flat_txt[180];
        size_t fi = 0;
        for (size_t k = 0; s->sms_latest_text[k] && fi + 1 < sizeof(flat_txt); k++) {
            char ch = s->sms_latest_text[k];
            if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
            flat_txt[fi++] = ch;
        }
        flat_txt[fi] = '\0';
        if (s->sms_latest_sender[0])
            snprintf(raw_sms, sizeof(raw_sms), "%s: %s", s->sms_latest_sender, flat_txt);
        else
            snprintf(raw_sms, sizeof(raw_sms), "%s", flat_txt);
        utf8_fit_px(snip, sizeof(snip), raw_sms, FONT_UI, 12, 274);
    } else {
        snprintf(snip, sizeof(snip), "支持中文长短信拼接与验证码自动识别");
    }
    gfx_text_vcenter(g, FONT_UI, 12, 22, 332, snip,
                     unread_sms_n > 0 ? th->txt_main : th->txt_sub, 240, ALIGN_LEFT);

    /* Card 4: 5G VoNR / VoLTE Voice Call, Voicemail & Call History Card (y=374, h=86) */
    int vc_busy = ms_before(now_ms, s->voice_pend_until);
    int active_mc_n = count_active_missed_calls(s, nv);
    int voice_badge_n = s->voice_vm_unread + active_mc_n;
    gfx_glass_card(g, 10, 374, 300, 86, 16, (s->voice_enabled && s->voice_ims) || voice_badge_n > 0);
    gfx_round_rect(g, 22, 392, 32, 32, 8,
                   s->voice_enabled ? RGB(16, 185, 129) : RGB(100, 116, 139), 225, RGB(255, 255, 255), 35);
    gfx_icon_phone(g, 38, 408, RGB(255, 255, 255));
    if (voice_badge_n > 0)
        draw_ios_red_badge(g, 51, 394, voice_badge_n);
    gfx_text_vcenter(g, FONT_UI, 14, 64, 406, "语音通话与留言", th->txt_main, 255, ALIGN_LEFT);
    if (s->voice_vm_unread > 0 && active_mc_n > 0) {
        snprintf(buf, sizeof(buf), "未读留言 %d · 未接来电 %d · 点击查看 ›", s->voice_vm_unread, active_mc_n);
    } else if (s->voice_vm_unread > 0) {
        snprintf(buf, sizeof(buf), "%d 条未读语音留言 · 点击查看记录 ›", s->voice_vm_unread);
    } else if (active_mc_n > 0) {
        snprintf(buf, sizeof(buf), "%d 通未接来电 · 点击查看通话记录 ›", active_mc_n);
    } else if (!s->voice_enabled) {
        snprintf(buf, sizeof(buf), "已关闭 · 纯流量物联卡兼容模式 ›");
    } else if (s->voice_ims) {
        snprintf(buf, sizeof(buf), "VoNR/VoLTE 就绪%s ›", s->voice_sip_reg ? " · SIP 话机在线" : " · 查看通话与留言");
    } else {
        snprintf(buf, sizeof(buf), "语音已开启%s ›", s->voice_sip_reg ? " · SIP 话机在线" : " · 等待 IMS 注册");
    }
    gfx_text_vcenter(g, FONT_UI, 12, 22, 439, buf,
                     voice_badge_n > 0 ? RGB(147, 197, 253) : th->txt_sub, 240, ALIGN_LEFT);
    gfx_ios_switch_busy(g, 258, 395, 38, 22, s->voice_enabled, vc_busy, now_ms);
    gfx_hit_add(g, 10, 374, 236, 86, ACT_OPEN_SUB, SUB_VOICE_LOG);
    gfx_hit_add(g, 246, 374, 64, 86, ACT_VOICE_TOGGLE, 0);
    return 468;
}

/* ============================================================================
 * STANDALONE SUBPAGE: SYSTEM SETTINGS (SUB_SETTINGS)
 * ============================================================================ */
static int draw_sub_settings(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char buf[96], hm[16];
    fmt_clock(hm, sizeof(hm), NULL, 0);

    /* Row 1: Appearance Card with Dual Mini Phone Previews (y=70, h=82) */
    gfx_glass_card(g, 10, 70, 300, 82, 16, 0);
    gfx_hit_add(g, 10, 70, 300, 82, ACT_THEME_CYCLE, 0);

    /* Mini Preview 1: Home Bento */
    gfx_draw_mini_wallpaper(g, 22, 81, 36, 60, 6, s->theme_idx);
    gfx_round_rect(g, 25, 87, 30, 11, 3, RGB(18, 24, 36), 175, RGB(255, 255, 255), 30);
    gfx_round_rect(g, 25, 101, 30, 14, 3, RGB(18, 24, 36), 175, RGB(255, 255, 255), 30);
    gfx_round_rect(g, 25, 118, 14, 12, 3, RGB(18, 24, 36), 175, RGB(255, 255, 255), 30);
    gfx_round_rect(g, 41, 118, 14, 12, 3, RGB(18, 24, 36), 175, RGB(255, 255, 255), 30);

    /* Mini Preview 2: Cover Clock */
    gfx_draw_mini_wallpaper(g, 64, 81, 36, 60, 6, s->theme_idx);
    gfx_text_vcenter(g, FONT_NUM, 11, 82, 98, hm, RGB(255, 255, 255), 250, ALIGN_CENTER);
    gfx_round_rect(g, 68, 122, 28, 11, 3, RGB(18, 24, 36), 170, RGB(255, 255, 255), 28);

    gfx_text_vcenter(g, FONT_UI, 15, 114, 91, "主题外观", th->txt_main, 255, ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "当前主题：%s · 锁屏同步", th->short_name);
    gfx_text_vcenter(g, FONT_UI, 12, 114, 113, buf, th->txt_muted, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 12, 114, 132, "点击切换系统主题与壁纸配色", th->txt_muted, 255, ALIGN_LEFT);
    gfx_chevron_right(g, 294.0f, 111.0f, 4.5f, th->txt_sub, 245);

    /* Row 2: 屏幕与外观 & 电池与供电 (y=158, h=50) */
    gfx_glass_card(g, 10, 158, 146, 50, 14, 0);
    gfx_icon_badge(g, 20, 169, 28, RGB(217, 138, 43), ICON_SUN);
    gfx_text_vcenter(g, FONT_UI, 14, 56, 174, "屏幕与外观", th->txt_main, 255, ALIGN_LEFT);
    if (s->timeout_sec == 0) snprintf(buf, sizeof(buf), "保持常亮");
    else if (s->timeout_sec >= 60) snprintf(buf, sizeof(buf), "%d 分钟息屏", s->timeout_sec / 60);
    else snprintf(buf, sizeof(buf), "%d 秒息屏", s->timeout_sec);
    gfx_text_vcenter(g, FONT_UI, 12, 56, 193, buf, th->txt_muted, 255, ALIGN_LEFT);
    gfx_hit_add(g, 10, 158, 146, 50, ACT_OPEN_SUB, SUB_SCREEN);

    gfx_glass_card(g, 164, 158, 146, 50, 14, 0);
    gfx_icon_badge(g, 174, 169, 28, RGB(38, 156, 101), ICON_LEAF);
    gfx_text_vcenter(g, FONT_UI, 14, 210, 174, "电池与供电", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 12, 210, 193,
                     (s->rev_chg_mode > 0) ? "反向供电已开" :
                     ((s->chg_policy == 2) ? "旁路直供已开" :
                     ((s->chg_policy == 1) ? "80% 充电保护" : "100% 标准满充")),
                     th->txt_muted, 255, ALIGN_LEFT);
    gfx_hit_add(g, 164, 158, 146, 50, ACT_OPEN_SUB, SUB_BATTERY);

    /* Row 3: 速率单位 & 电源管理 (y=214, h=44) */
    gfx_glass_card(g, 10, 214, 146, 44, 14, 0);
    gfx_text_vcenter(g, FONT_UI, 14, 20, 236, "速率单位", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 13, 144, 236, s->unit_mb_s ? "MB/s" : "Mbps",
                     RGB(96, 165, 250), 255, ALIGN_RIGHT);
    gfx_hit_add(g, 10, 214, 146, 44, ACT_UNIT_TOGGLE, 0);

    gfx_glass_card(g, 164, 214, 146, 44, 14, 0);
    gfx_text_vcenter(g, FONT_UI, 14, 174, 236, "电源管理", th->txt_main, 255, ALIGN_LEFT);
    gfx_chevron_right(g, 294.0f, 236.0f, 4.2f, th->txt_sub, 245);
    gfx_hit_add(g, 164, 214, 146, 44, ACT_POWER_MENU, 0);

    /* Row 4: 消息推送 & 内存释放 (y=264, h=50) */
    gfx_glass_card(g, 10, 264, 146, 50, 14, s->bark_enabled);
    gfx_icon_badge(g, 20, 275, 28, RGB(139, 92, 246), ICON_BELL);
    gfx_text_vcenter(g, FONT_UI, 14, 56, 280, "消息推送", th->txt_main, 255, ALIGN_LEFT);
    {
        char psub[48], pfit[48];
        if (s->bark_enabled && s->bark_configured) {
            const char *ch = s->bark_channels[0] ? s->bark_channels : "已启用";
            if (!strcmp(ch, "已启用"))
                snprintf(psub, sizeof(psub), "已启用");
            else
                snprintf(psub, sizeof(psub), "%s 已启用", ch);
        } else if (s->bark_configured) {
            snprintf(psub, sizeof(psub), "未启用");
        } else {
            snprintf(psub, sizeof(psub), "未配置通道");
        }
        utf8_fit_px(pfit, sizeof(pfit), psub, FONT_UI, 11, 92);
        gfx_text_vcenter(g, FONT_UI, 11, 56, 299, pfit, th->txt_muted, 255, ALIGN_LEFT);
    }
    gfx_hit_add(g, 10, 264, 146, 50, ACT_OPEN_SUB, SUB_BARK);

    int mem_pct = 22;
    if (s->mem_total_mb > 0) mem_pct = ((s->mem_total_mb - s->mem_avail_mb) * 100) / s->mem_total_mb;
    if (mem_pct < 0) mem_pct = 0;
    if (mem_pct > 100) mem_pct = 100;
    gfx_col_t mem_col = (mem_pct >= 80) ? th->bad : ((mem_pct >= 60) ? th->warn : th->ok);
    gfx_glass_card(g, 164, 264, 146, 50, 14, 0);
    gfx_icon_badge(g, 174, 275, 28, RGB(13, 148, 136), ICON_TRASH);
    snprintf(buf, sizeof(buf), "内存 %d%%", mem_pct);
    gfx_text_vcenter(g, FONT_UI, 14, 210, 280, buf, th->txt_main, 255, ALIGN_LEFT);
    gfx_bar(g, 210, 297, 88, 5, mem_pct, mem_col, RGB(255, 255, 255), 35);
    gfx_hit_add(g, 164, 264, 146, 50, ACT_CLEAN_MEM, 0);

    /* Row 5: 系统状态 & 运行时长 (y=320, h=48) */
    gfx_glass_card(g, 10, 320, 146, 48, 14, 0);
    gfx_icon_badge(g, 20, 330, 28, RGB(71, 85, 105), ICON_CHIP);
    gfx_text_vcenter(g, FONT_UI, 14, 56, 335, "系统状态", th->txt_main, 255, ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "CPU %d%% · %d°C", s->cpu_pct, s->temp_cpu);
    gfx_text_vcenter(g, FONT_UI, 12, 56, 353, buf, th->txt_muted, 255, ALIGN_LEFT);
    gfx_hit_add(g, 10, 320, 146, 48, ACT_OPEN_SUB, SUB_CHARTS);

    gfx_glass_card(g, 164, 320, 146, 48, 14, 0);
    gfx_icon_badge(g, 174, 330, 28, RGB(37, 99, 235), ICON_CLOCK);
    gfx_text_vcenter(g, FONT_UI, 14, 210, 335, "运行时长", th->txt_main, 255, ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "已运行 %ldh %ldm", s->uptime_sec / 3600, (s->uptime_sec % 3600) / 60);
    gfx_text_vcenter(g, FONT_UI, 12, 210, 353, buf, th->txt_muted, 255, ALIGN_LEFT);

    /* Row 6: 3C Certification Footer Card (icon & CMIIT ID extracted from stock devui) */
    gfx_glass_card(g, 10, 374, 300, 92, 16, 0);
    gfx_draw_ccc_cert(g, 160 - 77 / 2, 381, th->txt_main, 242);
    gfx_text_vcenter(g, FONT_UI, 11, 160, 452, "产品认证 · CMIIT ID: 24C4401A9361",
                     th->txt_muted, 235, ALIGN_CENTER);
    return 472;
}

static void draw_main_page(gfx_ctx_t *g, int page, const u60_state_t *s, const ui_nav_t *nv,
                           uint32_t now_ms, const gfx_theme_t *th)
{
    /* Main Carousel Order (NUM_PAGES = 3): 0=网络, 1=首页 (Default Center), 2=WiFi */
    switch (page) {
    case 0: draw_page_network(g, s, nv, now_ms, th); break;
    case 1: draw_page_home(g, s, th); break;
    default: draw_page_wifi(g, s, nv, now_ms, th); break;
    }
}

/* ============================================================================
 * NATIVE SCROLLABLE SUBPAGES (With Frosted Glass Cards & Back Navigation)
 * ============================================================================ */
static void draw_sub_header(gfx_ctx_t *g, const char *title, const char *right_tag,
                            int right_act, const gfx_theme_t *th)
{
    gfx_round_rect(g, 10, 32, 66, 28, 14, RGB(255, 255, 255), 24, RGB(255, 255, 255), 36);
    gfx_line_aa(g, 25.0f, 41.0f, 20.0f, 46.0f, 1.6f, th->txt_main, 245);
    gfx_line_aa(g, 20.0f, 46.0f, 25.0f, 51.0f, 1.6f, th->txt_main, 245);
    gfx_text_vcenter(g, FONT_UI, 12, 46, 46, "返回", th->txt_main, 250, ALIGN_CENTER);
    gfx_hit_add(g, 4, 28, 80, 36, ACT_BACK_MAIN, 0);

    gfx_text_vcenter(g, FONT_UI, 16, 160, 46, title, th->txt_main, 255, ALIGN_CENTER);

    if (right_tag && *right_tag) {
        int tw = gfx_text_width(FONT_UI, 11, right_tag) + 20;
        gfx_round_rect(g, 310 - tw, 34, tw, 24, 12, RGB(59, 130, 246), 75, RGB(96, 165, 250), 110);
        gfx_text_vcenter(g, FONT_UI, 11, 310 - tw / 2, 46, right_tag, RGB(147, 197, 253), 255, ALIGN_CENTER);
        if (right_act) gfx_hit_add(g, 306 - tw, 28, tw + 8, 36, right_act, 0);
    }
}

static int draw_sub_screen(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char buf[64];
    int y = 70;

    /* 1. Auto-off Timeout Card (Brightness adjusted via Pull-Down Status Bar) */
    gfx_glass_card(g, 10, y, 300, 80, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 21, "自动息屏时间", th->txt_main, 255, ALIGN_LEFT);
    static const int t_vals[5] = { 15, 30, 60, 120, 0 };
    static const char *const t_lbls[5] = { "15秒", "30秒", "1分钟", "2分钟", "常亮" };
    for (int i = 0; i < 5; i++) {
        int bx = 20 + i * 57;
        int on = (s->timeout_sec == t_vals[i]);
        gfx_round_rect(g, bx, y + 39, 52, 28, 10,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255), on ? 235 : 22,
                       RGB(255, 255, 255), on ? 45 : 28);
        gfx_text_vcenter(g, FONT_UI, 11, bx + 26, y + 53, t_lbls[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, y + 37, 52, 32, ACT_TIMEOUT_SET, t_vals[i]);
    }
    y += 86;

    /* 2. Bento Row: 锁屏界面 & 双击唤醒 (w=146 each, h=44) */
    gfx_glass_card(g, 10, y, 146, 44, 14, s->cover_enabled);
    gfx_text_vcenter(g, FONT_UI, 14, 20, y + 22, "锁屏界面", th->txt_main, 255, ALIGN_LEFT);
    gfx_ios_switch(g, 108, y + 11, 38, 22, s->cover_enabled);
    gfx_hit_add(g, 10, y, 146, 44, ACT_COVER_TOGGLE, 0);

    gfx_glass_card(g, 164, y, 146, 44, 14, s->dt2w);
    gfx_text_vcenter(g, FONT_UI, 14, 174, y + 22, "双击唤醒", th->txt_main, 255, ALIGN_LEFT);
    gfx_ios_switch(g, 262, y + 11, 38, 22, s->dt2w);
    gfx_hit_add(g, 164, y, 146, 44, ACT_DT2W_TOGGLE, 0);
    y += 50;

    /* 3. Bento Row: 锁屏密码 & 修改密码 (w=146 each, h=44) */
    gfx_glass_card(g, 10, y, 146, 44, 14, s->lock_enabled);
    gfx_text_vcenter(g, FONT_UI, 14, 20, y + 22, "锁屏密码", th->txt_main, 255, ALIGN_LEFT);
    gfx_ios_switch(g, 108, y + 11, 38, 22, s->lock_enabled);
    gfx_hit_add(g, 10, y, 146, 44, ACT_LOCK_TOGGLE, 0);

    gfx_glass_card(g, 164, y, 146, 44, 14, 0);
    gfx_text_vcenter(g, FONT_UI, 14, 174, y + 22, "修改密码", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 12, 286, y + 22, "••••", th->txt_muted, 235, ALIGN_RIGHT);
    gfx_chevron_right(g, 296.0f, (float)(y + 22), 4.2f, th->txt_sub, 245);
    gfx_hit_add(g, 164, y, 146, 44, ACT_PIN_EDIT, 0);
    y += 50;

    /* 4. Theme Picker Card (Built-in + Custom Themes synced from LuCI Theme Studio) */
    int t_cnt = gfx_theme_count();
    int t_rows = (t_cnt + 1) / 2;
    int t_card_h = 48 + t_rows * 34;
    gfx_glass_card(g, 10, y, 300, t_card_h, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 22, "系统主题", th->txt_main, 255, ALIGN_LEFT);
    if (t_cnt > 4) {
        snprintf(buf, sizeof(buf), "含 %d 款自制", t_cnt - 4);
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 22, buf, th->txt_muted, 230, ALIGN_RIGHT);
    }
    for (int i = 0; i < t_cnt; i++) {
        int col = i % 2, row = i / 2;
        int bx = 20 + col * 144, by = y + 40 + row * 34;
        int on = (s->theme_idx == i);
        const gfx_theme_t *ti = gfx_get_theme(i);
        char tfit[40];
        utf8_fit_px(tfit, sizeof(tfit), ti->name, FONT_UI, 12, 122);
        gfx_round_rect(g, bx, by, 136, 28, 10,
                       on ? th->accent : RGB(255, 255, 255), on ? 230 : 22,
                       RGB(255, 255, 255), on ? 55 : 28);
        gfx_text_vcenter(g, FONT_UI, 12, bx + 68, by + 14, tfit,
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, by, 136, 28, ACT_THEME_SET, i);
    }
    return y + t_card_h + 10;
}

static int draw_sub_nbr(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv,
                        uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[128];
    int y = 72;
    int sweeping = (s->nbr_sweeping || ms_before(now_ms, s->nbr_sweep_pend_until));

    gfx_glass_card(g, 10, y, 300, 58, 14, sweeping || s->nbr_streaming);
    if (sweeping) {
        gfx_spinner(g, 24.0f, (float)(y + 19), 5.2f, 1.6f, now_ms, th->warn);
        gfx_text_vcenter(g, FONT_UI, 12, 35, y + 19, "全频段扫描进行中", th->warn, 250, ALIGN_LEFT);
    } else {
        gfx_disc(g, 24.0f, (float)(y + 19), 3.5f, s->nbr_streaming ? th->ok : th->warn, 245);
        gfx_text_vcenter(g, FONT_UI, 12, 35, y + 19, "实时邻区测量", th->txt_main, 250, ALIGN_LEFT);
    }

    gfx_round_rect(g, 224, y + 7, 76, 24, 12,
                   sweeping ? RGB(245, 158, 11) : RGB(59, 130, 246),
                   sweeping ? 85 : 220, RGB(255, 255, 255), 35);
    gfx_text_vcenter(g, FONT_UI, 11, 262, y + 19,
                     sweeping ? "扫描中..." : "全频扫描",
                     RGB(255, 255, 255), 255, ALIGN_CENTER);
    if (!sweeping)
        gfx_hit_add(g, 220, y + 4, 84, 30, ACT_NBR_SWEEP, 0);

    if (sweeping && s->nbr_sweep_step[0]) {
        gfx_text_vcenter(g, FONT_UI, 11, 20, y + 42, s->nbr_sweep_step, th->txt_sub, 245, ALIGN_LEFT);
    } else {
        snprintf(buf, sizeof(buf), "异频段 %d · 异频点 %d · 辅载波 %d · 同频 %d",
                 s->nbr_inter_n, s->nbr_intra_band_n, s->nbr_scc_n, s->nbr_intra_n);
        gfx_text_vcenter(g, FONT_UI, 11, 20, y + 42, buf, th->txt_muted, 235, ALIGN_LEFT);
    }
    y += 64;

    /* Filter pills: 0=All, 1=Inter-Band, 2=Same-Band (intra + intra_band + scc) */
    for (int f = 0; f < 3; f++) {
        int fx = 10 + f * 102;
        int on = (nv->nbr_filter == f);
        if (f == 0) snprintf(buf, sizeof(buf), "全部 (%d)", s->nbr_n);
        else if (f == 1) snprintf(buf, sizeof(buf), "异频段 (%d)", s->nbr_inter_n);
        else snprintf(buf, sizeof(buf), "同频段 (%d)", s->nbr_intra_n + s->nbr_intra_band_n + s->nbr_scc_n);
        gfx_round_rect(g, fx, y, 96, 26, 13,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255),
                       on ? 225 : 20, RGB(255, 255, 255), 30);
        gfx_text_vcenter(g, FONT_UI, 11, fx + 48, y + 13, buf,
                         on ? RGB(255, 255, 255) : th->txt_sub, 250, ALIGN_CENTER);
        gfx_hit_add(g, fx, y - 2, 96, 30, ACT_NBR_FILTER, f);
    }
    y += 34;

    if (s->nr_locked || s->lte_locked) {
        gfx_glass_card(g, 10, y, 300, 44, 14, 1);
        snprintf(buf, sizeof(buf), "已锁定小区：%s PCI %d / %ld",
                 s->nr_locked ? "NR" : "LTE",
                 s->nr_locked ? s->nr_lock_pci : s->lte_lock_pci,
                 s->nr_locked ? s->nr_lock_arfcn : s->lte_lock_arfcn);
        gfx_text_vcenter(g, FONT_UI, 12, 22, y + 22, buf, th->txt_main, 250, ALIGN_LEFT);
        gfx_round_rect(g, 242, y + 10, 56, 24, 12, th->bad, 220, 0, 0);
        gfx_text_vcenter(g, FONT_UI, 11, 270, y + 22, "解锁", RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 236, y + 6, 68, 32, ACT_CELL_UNLOCK, 0);
        y += 52;
    }

    int shown = 0;
    for (int i = 0; i < s->nbr_n; i++) {
        const u60_nbr_t *c = &s->nbrs[i];
        if (nv->nbr_filter == 1 && c->scope != 0 && c->scope != 2) continue;
        if (nv->nbr_filter == 2 && c->scope == 2) continue;
        shown++;

        int armed = (ms_before(now_ms, nv->nbr_arm_until) &&
                     nv->nbr_arm_nr == c->nr &&
                     nv->nbr_arm_pci == c->pci &&
                     nv->nbr_arm_arfcn == c->arfcn);
        gfx_glass_card(g, 10, y, 300, 60, 14, c->serving || armed);

        gfx_col_t badge_col = RGB(100, 116, 139);
        uint8_t badge_a = 80;
        const char *badge_txt = "同频";
        if (c->scope == 0 || c->serving) {
            badge_col = th->ok; badge_a = 215; badge_txt = "主服务";
        } else if (c->scope == 1) {
            badge_col = RGB(139, 92, 246); badge_a = 215; badge_txt = "辅载波";
        } else if (c->scope == 2) {
            badge_col = RGB(245, 158, 11); badge_a = 215; badge_txt = "异频段";
        } else if (c->scope == 4) {
            badge_col = RGB(14, 165, 233); badge_a = 205; badge_txt = "异频点";
        }
        gfx_round_rect(g, 20, y + 9, 46, 20, 6, badge_col, badge_a, 0, 0);
        gfx_text_vcenter(g, FONT_UI, 10, 43, y + 19, badge_txt, RGB(255, 255, 255), 255, ALIGN_CENTER);

        if (c->band > 0)
            snprintf(buf, sizeof(buf), "%s %s%d · PCI %d", c->nr ? "5G" : "4G", c->nr ? "n" : "B", c->band, c->pci);
        else
            snprintf(buf, sizeof(buf), "%s · PCI %d", c->nr ? "5G" : "4G", c->pci);
        gfx_text_vcenter(g, FONT_UI, 13, 72, y + 19, buf, th->txt_main, 255, ALIGN_LEFT);

        if (c->has_rsrq)
            snprintf(buf, sizeof(buf), "频点 %ld · RSRQ %.1f dB", c->arfcn, c->rsrq);
        else
            snprintf(buf, sizeof(buf), "频点 %ld", c->arfcn);
        gfx_text_vcenter(g, FONT_UI, 11, 20, y + 42, buf, c->serving ? th->ok : th->txt_muted, 235, ALIGN_LEFT);

        if (c->has_rsrp) {
            gfx_col_t rc = (c->rsrp >= -92.0) ? th->ok : ((c->rsrp >= -105.0) ? th->warn : th->bad);
            snprintf(buf, sizeof(buf), "%.0f dBm", c->rsrp);
            gfx_text_vcenter(g, FONT_NUM, 13, 228, y + 20, buf, rc, 255, ALIGN_RIGHT);
        } else {
            gfx_text_vcenter(g, FONT_UI, 11, 228, y + 20, "聚合中", th->txt_sub, 220, ALIGN_RIGHT);
        }

        gfx_round_rect(g, 236, y + 17, 62, 26, 13,
                       armed ? th->warn : RGB(59, 130, 246), armed ? 235 : 75,
                       RGB(255, 255, 255), 35);
        gfx_text_vcenter(g, FONT_UI, 11, 267, y + 30, armed ? "确认锁定" : "锁定",
                         RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 232, y + 10, 70, 40, ACT_NBR_LOCK, i);
        y += 68;
    }

    if (shown == 0) {
        gfx_glass_card(g, 10, y, 300, 74, 16, 0);
        gfx_text_vcenter(g, FONT_UI, 12, 160, y + 37,
                         (nv->nbr_filter == 1 && !sweeping)
                             ? "当前无异频测量数据，可点击「全频扫描」探测"
                             : "正在采集周边 4G / 5G 小区信号...",
                         th->txt_sub, 240, ALIGN_CENTER);
        return y + 84;
    }
    return y + 12;
}

static int draw_sub_bandlock(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv,
                             uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[64], raw[64];
    int y = 68;
    int band_busy = ms_before(now_ms, s->band_pend_until);
    int nr_sel = 0, lte_sel = 0;
    for (int i = 0; i < NR_BAND_CNT; i++)
        if (nv->nr_mask & (1u << i)) nr_sel++;
    for (int i = 0; i < LTE_BAND_CNT; i++)
        if (nv->lte_mask & (1u << i)) lte_sel++;

    /* 1. 5G NR Bands Card (y=68..226, h=158) */
    gfx_glass_card(g, 10, y, 300, 158, 16, band_busy);
    gfx_text_vcenter(g, FONT_UI, 14, 22, y + 20, "5G NR 频段", th->txt_main, 255, ALIGN_LEFT);
    if (band_busy) {
        gfx_spinner(g, 118.0f, (float)(y + 20), 4.8f, 1.5f, now_ms, RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_UI, 11, 128, y + 20, "正在写入...", RGB(118, 182, 255), 245, ALIGN_LEFT);
    } else {
        if (s->band[0] && strcmp(s->band, "--") != 0 &&
            (s->band[0] == 'n' || s->band[0] == 'N' || strstr(s->band, "+n") || strstr(s->band, " n")))
            snprintf(raw, sizeof(raw), "已选 %d/%d · 当前 %s", nr_sel, NR_BAND_CNT, s->band);
        else
            snprintf(raw, sizeof(raw), "已选 %d/%d", nr_sel, NR_BAND_CNT);
        utf8_fit_px(buf, sizeof(buf), raw, FONT_UI, 11, 128);
        gfx_text_vcenter(g, FONT_UI, 11, 108, y + 20, buf,
                         (nr_sel < NR_BAND_CNT) ? RGB(96, 165, 250) : th->txt_muted, 240, ALIGN_LEFT);
    }
    gfx_round_rect(g, 246, y + 9, 52, 22, 7, RGB(255, 255, 255), 26, RGB(255, 255, 255), 34);
    gfx_text_vcenter(g, FONT_UI, 11, 272, y + 20,
                     (nr_sel == NR_BAND_CNT) ? "清空" : "全选", th->txt_main, 245, ALIGN_CENTER);
    gfx_hit_add(g, 242, y + 5, 60, 30, ACT_BAND_ALL_NR, 0);

    for (int i = 0; i < NR_BAND_CNT; i++) {
        int col = i % 4, row = i / 4;
        int bx = 20 + col * 71, by = y + 38 + row * 38;
        int on = (nv->nr_mask & (1u << i)) != 0;
        char bname[12];
        snprintf(bname, sizeof(bname), "n%d", NR_BAND_LIST[i]);
        gfx_round_rect(g, bx, by, 65, 32, 10,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255), on ? 228 : 20,
                       RGB(255, 255, 255), on ? 42 : 28);
        gfx_text_vcenter(g, FONT_NUM, 13, bx + 32, by + 16, bname,
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, by - 2, 65, 36, ACT_BAND_TOGGLE_NR, i);
    }
    y += 168;

    /* 2. 4G LTE Bands Card (y=236..394, h=158) */
    gfx_glass_card(g, 10, y, 300, 158, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 14, 22, y + 20, "4G LTE 频段", th->txt_main, 255, ALIGN_LEFT);
    if (s->band[0] && (s->band[0] == 'B' || s->band[0] == 'b'))
        snprintf(raw, sizeof(raw), "已选 %d/%d · 当前 %s", lte_sel, LTE_BAND_CNT, s->band);
    else
        snprintf(raw, sizeof(raw), "已选 %d/%d", lte_sel, LTE_BAND_CNT);
    utf8_fit_px(buf, sizeof(buf), raw, FONT_UI, 11, 126);
    gfx_text_vcenter(g, FONT_UI, 11, 112, y + 20, buf,
                     (lte_sel < LTE_BAND_CNT) ? RGB(45, 212, 191) : th->txt_muted, 240, ALIGN_LEFT);
    gfx_round_rect(g, 246, y + 9, 52, 22, 7, RGB(255, 255, 255), 26, RGB(255, 255, 255), 34);
    gfx_text_vcenter(g, FONT_UI, 11, 272, y + 20,
                     (lte_sel == LTE_BAND_CNT) ? "清空" : "全选", th->txt_main, 245, ALIGN_CENTER);
    gfx_hit_add(g, 242, y + 5, 60, 30, ACT_BAND_ALL_LTE, 0);

    for (int i = 0; i < LTE_BAND_CNT; i++) {
        int col = i % 4, row = i / 4;
        int bx = 20 + col * 71, by = y + 38 + row * 38;
        int on = (nv->lte_mask & (1u << i)) != 0;
        char bname[12];
        snprintf(bname, sizeof(bname), "B%d", LTE_BAND_LIST[i]);
        gfx_round_rect(g, bx, by, 65, 32, 10,
                       on ? RGB(45, 212, 191) : RGB(255, 255, 255), on ? 198 : 20,
                       RGB(255, 255, 255), on ? 42 : 28);
        gfx_text_vcenter(g, FONT_NUM, 13, bx + 32, by + 16, bname,
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, by - 2, 65, 36, ACT_BAND_TOGGLE_LTE, i);
    }
    y += 170;

    /* 3. Bottom Action Row (y=406..448, h=42) + Footer Caption (y=463) */
    gfx_round_rect(g, 10, y, 145, 42, 13, RGB(59, 130, 246), 235, RGB(255, 255, 255), 42);
    gfx_text_vcenter(g, FONT_UI, 13, 82, y + 21, "应用频段配置", RGB(255, 255, 255), 255, ALIGN_CENTER);
    gfx_hit_add(g, 10, y, 145, 42, ACT_BAND_APPLY, 0);

    gfx_round_rect(g, 165, y, 145, 42, 13, RGB(255, 255, 255), 32, RGB(255, 255, 255), 40);
    gfx_text_vcenter(g, FONT_UI, 13, 237, y + 21, "恢复默认全频段", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 165, y, 145, 42, ACT_BAND_RESET, 0);

    const char *cap_txt = "默认只显示国内常见频段，点击恢复默认可恢复原厂所有频段";
    int cap_sz = (gfx_text_width(FONT_UI, 10, cap_txt) > 302) ? 9 : 10;
    gfx_text_vcenter(g, FONT_UI, cap_sz, 160, y + 57, cap_txt, th->txt_muted, 235, ALIGN_CENTER);
    return y + 70;
}

static int draw_sub_netmode(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv,
                            uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[96];
    int y = 70;
    int mdm_busy    = ms_before(now_ms, s->mdm_pend_until);
    int reg_busy    = ms_before(now_ms, s->plmn_reg_pend_until);
    int scanning    = s->plmn_scanning || ms_before(now_ms, s->plmn_scan_pend_until);
    int apn_busy    = ms_before(now_ms, s->apn_pend_until);
    int is_manual   = (!strcmp(s->net_sel_mode, "manual"));
    int manual_view = nv->plmn_manual_tab || is_manual || scanning;
    int auto_sel    = !manual_view;

    /* 1. Network RAT Mode Selection Card (h=74) */
    gfx_glass_card(g, 10, y, 300, 74, 16, mdm_busy);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 20, "首选网络制式", th->txt_main, 255, ALIGN_LEFT);
    if (mdm_busy) {
        gfx_spinner(g, 290.0f, (float)(y + 20), 5.2f, 1.6f, now_ms, RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_UI, 11, 278, y + 20, "切换中", RGB(118, 182, 255), 245, ALIGN_RIGHT);
    } else {
        snprintf(buf, sizeof(buf), "当前：%s", norm_rat_label(s));
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 20, buf, th->txt_muted, 235, ALIGN_RIGHT);
    }

    static const char *const m_names[3] = { "5G/4G 自动", "仅 5G SA", "仅 4G LTE" };
    int cur_m = (!strcmp(s->mode_pref, "nr_only") || !strcmp(s->mode_pref, "5g_sa")) ? 1 :
                ((!strcmp(s->mode_pref, "lte_only") || !strcmp(s->mode_pref, "4g_only")) ? 2 : 0);
    for (int i = 0; i < 3; i++) {
        int bx = 20 + i * 95;
        int on = (cur_m == i);
        gfx_round_rect(g, bx, y + 36, 88, 28, 9,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255), on ? 235 : 22,
                       RGB(255, 255, 255), on ? 45 : 30);
        gfx_text_vcenter(g, FONT_UI, 11, bx + 44, y + 50, m_names[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, y + 34, 88, 32, ACT_MODEM_MODE, i);
    }
    y += 82;

    /* 2. Auto / Manual PLMN Registration & Live Network Search Card */
    int show_plmns  = (!scanning && manual_view && s->plmn_n > 0);
    int plmn_body_h = scanning ? 44 : (show_plmns ? (s->plmn_n * 48 + 4) : 26);
    int card2_h = 72 + plmn_body_h;
    gfx_glass_card(g, 10, y, 300, card2_h, 16, reg_busy || scanning);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 20, "驻网方式与搜网", th->txt_main, 255, ALIGN_LEFT);
    if (reg_busy) {
        gfx_spinner(g, 290.0f, (float)(y + 20), 5.2f, 1.6f, now_ms, RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_UI, 11, 278, y + 20, "正在驻网...", RGB(118, 182, 255), 245, ALIGN_RIGHT);
    } else if (scanning) {
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 20, "搜网中", th->warn, 245, ALIGN_RIGHT);
    } else if (is_manual) {
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 20, "手动驻网", th->warn, 245, ALIGN_RIGHT);
    } else if (show_plmns) {
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 20, "请选择运营商", RGB(147, 197, 253), 245, ALIGN_RIGHT);
    } else {
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 20, "自动驻网", th->ok, 245, ALIGN_RIGHT);
    }

    /* Pill A: 自动选网 | Pill B: 手动搜索 */
    gfx_round_rect(g, 20, y + 36, 134, 28, 9,
                   auto_sel ? RGB(59, 130, 246) : RGB(255, 255, 255), auto_sel ? 230 : 22,
                   RGB(255, 255, 255), auto_sel ? 45 : 30);
    gfx_text_vcenter(g, FONT_UI, 12, 87, y + 50, "自动选网",
                     auto_sel ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
    gfx_hit_add(g, 18, y + 34, 138, 32, ACT_PLMN_AUTO, 0);

    gfx_round_rect(g, 164, y + 36, 136, 28, 9,
                   scanning ? RGB(245, 158, 11) : (manual_view ? RGB(59, 130, 246) : RGB(255, 255, 255)),
                   scanning ? 120 : (manual_view ? 230 : 24),
                   RGB(255, 255, 255), manual_view ? 45 : 32);
    if (scanning) {
        gfx_spinner(g, 186.0f, (float)(y + 50), 5.0f, 1.55f, now_ms, RGB(255, 255, 255));
        gfx_text_vcenter(g, FONT_UI, 11, 240, y + 50, "正在搜网...", RGB(255, 255, 255), 255, ALIGN_CENTER);
    } else {
        gfx_text_vcenter(g, FONT_UI, 12, 232, y + 50, "手动搜索",
                         manual_view ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, 162, y + 34, 140, 32, ACT_PLMN_SCAN, 0);
    }

    int py = y + 72;
    if (scanning) {
        gfx_text_vcenter(g, FONT_UI, 11, 160, py + 10,
                         "正在扫描周边 5G / 4G 运营商 (约 18 秒)...",
                         th->warn, 245, ALIGN_CENTER);
        gfx_text_vcenter(g, FONT_UI, 10, 160, py + 28,
                         "扫描期间数据连接短暂挂起，完成后将自动恢复",
                         th->txt_muted, 225, ALIGN_CENTER);
    } else if (show_plmns) {
        for (int i = 0; i < s->plmn_n; i++) {
            const u60_plmn_t *it = &s->plmns[i];
            int ry = py + i * 48;
            int is_cur = it->current ||
                         (s->registered && s->mcc[0] && !strcmp(s->mcc, it->mcc) &&
                          atoi(s->mnc) == atoi(it->mnc));
            int armed = (nv->plmn_arm_idx == i && ms_before(now_ms, nv->plmn_arm_until));

            gfx_round_rect(g, 18, ry, 284, 42, 10,
                           RGB(255, 255, 255), (is_cur || armed) ? 30 : 14,
                           armed ? th->warn : RGB(255, 255, 255), armed ? 120 : 22);

            const char *nm = it->name[0] ? it->name : it->plmn;
            utf8_fit_px(buf, sizeof(buf), nm, FONT_UI, 13, 142);
            gfx_text_vcenter(g, FONT_UI, 13, 28, ry + 14, buf,
                             it->forbidden ? th->txt_muted : th->txt_main, 255, ALIGN_LEFT);

            snprintf(buf, sizeof(buf), "%s · %s%s",
                     it->plmn[0] ? it->plmn : "--",
                     it->rat[0] ? it->rat : "5G/4G",
                     it->forbidden ? " · 禁止接入" : (is_cur ? " · 当前驻留" : ""));
            gfx_text_vcenter(g, FONT_UI, 10, 28, ry + 31, buf,
                             is_cur ? th->ok : th->txt_muted, 235, ALIGN_LEFT);

            gfx_col_t bcol = armed ? th->warn :
                             (is_cur ? th->ok : (it->forbidden ? RGB(100, 116, 139) : RGB(59, 130, 246)));
            int ba = armed ? 235 : (is_cur ? 175 : (it->forbidden ? 55 : 195));
            const char *btxt = armed ? "确认驻留" : (is_cur ? (is_manual ? "已锁驻留" : "锁定驻留") : "手动驻留");
            gfx_round_rect(g, 224, ry + 8, 70, 26, 13, bcol, ba, RGB(255, 255, 255), 32);
            gfx_text_vcenter(g, FONT_UI, 11, 259, ry + 21, btxt, RGB(255, 255, 255), 255, ALIGN_CENTER);
            gfx_hit_add(g, 18, ry, 284, 42, ACT_PLMN_SELECT, i);
        }
    } else {
        gfx_text_vcenter(g, FONT_UI, 11, 160, py + 8,
                         manual_view ? "点击上方「手动搜索」重新扫描周边运营商"
                                     : "点击「手动搜索」可扫描周边网络并指定运营商",
                         th->txt_muted, 230, ALIGN_CENTER);
    }
    y += card2_h + 8;

    /* 3. APN Access Point Settings Card (h=190) */
    int apn_manual = (!strcmp(s->apn_mode, "manual") && s->cfg_apn[0]);
    gfx_glass_card(g, 10, y, 300, 190, 16, apn_busy);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 20, "APN 接入点设置", th->txt_main, 255, ALIGN_LEFT);
    if (apn_busy) {
        gfx_spinner(g, 290.0f, (float)(y + 20), 5.2f, 1.6f, now_ms, RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_UI, 11, 278, y + 20, "重拨生效中", RGB(118, 182, 255), 245, ALIGN_RIGHT);
    } else {
        char raw_apn[96];
        snprintf(raw_apn, sizeof(raw_apn), "当前生效：%s", s->dnn[0] ? s->dnn : "自动默认");
        utf8_fit_px(buf, sizeof(buf), raw_apn, FONT_UI, 11, 152);
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 20, buf, th->txt_muted, 235, ALIGN_RIGHT);
    }

    /* Configured APN Display Box + Custom Input Button */
    gfx_round_rect(g, 20, y + 36, 194, 30, 9, RGB(255, 255, 255), 20, RGB(255, 255, 255), 32);
    {
        char raw_mode[96];
        if (apn_manual)
            snprintf(raw_mode, sizeof(raw_mode), "手动：%s", s->cfg_apn);
        else
            snprintf(raw_mode, sizeof(raw_mode), "模式：自动默认 (随卡匹配)");
        utf8_fit_px(buf, sizeof(buf), raw_mode, FONT_UI, 11, 176);
    }
    gfx_text_vcenter(g, FONT_UI, 11, 30, y + 51, buf,
                     apn_manual ? RGB(147, 197, 253) : th->txt_sub, 250, ALIGN_LEFT);
    gfx_hit_add(g, 20, y + 34, 194, 34, ACT_APN_OPEN_KB, 0);

    gfx_round_rect(g, 220, y + 36, 80, 30, 9, RGB(59, 130, 246), 195, RGB(255, 255, 255), 38);
    gfx_text_vcenter(g, FONT_UI, 11, 260, y + 51, "自定义 ›", RGB(255, 255, 255), 255, ALIGN_CENTER);
    gfx_hit_add(g, 218, y + 34, 84, 34, ACT_APN_OPEN_KB, 0);

    /* 6 One-Tap Carrier & IoT APN Presets (2x3) */
    static const char *const apn_lbls[6] = {
        "自动默认", "移动 cmnet", "联通 3gnet",
        "电信 ctnet", "广电 cbnet", "物联 cmiot"
    };
    static const char *const apn_vals[6] = {
        "", "cmnet", "3gnet", "ctnet", "cbnet", "cmiot"
    };
    for (int i = 0; i < 6; i++) {
        int col = i % 3, row = i / 3;
        int bx = 20 + col * 95, by = y + 74 + row * 32;
        int on = (i == 0) ? (!apn_manual) : (apn_manual && !strcasecmp(s->cfg_apn, apn_vals[i]));
        gfx_round_rect(g, bx, by, 88, 26, 8,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255), on ? 230 : 20,
                       RGB(255, 255, 255), on ? 42 : 28);
        gfx_text_vcenter(g, FONT_UI, 11, bx + 44, by + 13, apn_lbls[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, by - 1, 88, 28, ACT_APN_PRESET, i);
    }

    /* PDP / PDU Protocol Row (IPV4V6 | IP | IPV6 | Ethernet) */
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 163, "承载协议", th->txt_muted, 240, ALIGN_LEFT);
    static const char *const pdp_codes[4] = { "IPV4V6", "IP", "IPV6", "Ethernet" };
    static const char *const pdp_lbls[4]  = { "双栈", "IPv4", "IPv6", "Eth" };
    const char *cur_pdp = s->cfg_pdp[0] ? s->cfg_pdp : "IPV4V6";
    for (int i = 0; i < 4; i++) {
        int bx = 78 + i * 57;
        int on = !strcasecmp(cur_pdp, pdp_codes[i]);
        gfx_round_rect(g, bx, y + 150, 53, 26, 8,
                       on ? RGB(45, 212, 191) : RGB(255, 255, 255), on ? 195 : 20,
                       RGB(255, 255, 255), 30);
        gfx_text_vcenter(g, FONT_UI, 11, bx + 26, y + 163, pdp_lbls[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, y + 148, 53, 30, ACT_APN_PDP, i);
    }

    return y + 202;
}

static int draw_sub_netctl(gfx_ctx_t *g, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[96], fit[96];
    int y = 70;
    int sim_busy  = ms_before(now_ms, s->sim_pend_until);
    int data_on   = (s->data_enabled && !s->airplane_mode);
    int data_busy = ms_before(now_ms, s->data_pend_until);
    int rec_busy  = ms_before(now_ms, s->reconn_pend_until);
    int air_busy  = ms_before(now_ms, s->air_pend_until);
    int has_v4    = (s->wan_ipv4[0] && strcmp(s->wan_ipv4, "--") != 0);
    int has_v6    = (s->wan_ipv6[0] && strcmp(s->wan_ipv6, "--") != 0);

    /* 0. Live Cellular Session Overview Banner (h=64) */
    gfx_glass_card(g, 10, y, 300, 64, 16, s->wan_up && data_on);
    gfx_col_t b_col = s->airplane_mode ? RGB(245, 158, 11) :
                      (!s->data_enabled ? RGB(71, 85, 105) :
                      (s->wan_up ? RGB(16, 185, 129) : RGB(59, 130, 246)));
    gfx_icon_badge(g, 22, y + 15, 34, b_col, s->airplane_mode ? ICON_AIRPLANE : ICON_DATA);

    const char *st_pill = "搜索中";
    gfx_col_t   st_pcol = th->warn;
    if (sim_busy) {
        snprintf(buf, sizeof(buf), "正在切换数据卡...");
        st_pill = "切换中"; st_pcol = RGB(96, 165, 250);
    } else if (s->airplane_mode) {
        snprintf(buf, sizeof(buf), "飞行模式已开启");
        st_pill = "射频关闭"; st_pcol = RGB(245, 158, 11);
    } else if (!s->registered && (!strcmp(s->sim_state, "absent") || !s->iccid[0])) {
        snprintf(buf, sizeof(buf), "未检测到可用 SIM 卡");
        st_pill = "无卡"; st_pcol = th->bad;
    } else if (!s->data_enabled) {
        snprintf(buf, sizeof(buf), "%s · %s", clean_carrier(s), norm_rat_label(s));
        st_pill = "数据暂停"; st_pcol = th->txt_muted;
    } else if (s->registered) {
        snprintf(buf, sizeof(buf), "%s · %s", clean_carrier(s), norm_rat_label(s));
        st_pill = s->wan_up ? "已连接" : "拨号中";
        st_pcol = s->wan_up ? th->ok : RGB(96, 165, 250);
    } else {
        snprintf(buf, sizeof(buf), "正在搜索蜂窝网络...");
    }

    int pw = gfx_text_width(FONT_UI, 10, st_pill) + 18;
    gfx_round_rect(g, 298 - pw, y + 12, pw, 18, 9, st_pcol, 42, st_pcol, 70);
    gfx_text_vcenter(g, FONT_UI, 10, 298 - pw / 2, y + 21, st_pill, st_pcol, 255, ALIGN_CENTER);

    utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 14, 224 - pw);
    gfx_text_vcenter(g, FONT_UI, 14, 66, y + 21, fit, th->txt_main, 255, ALIGN_LEFT);

    if (s->airplane_mode) {
        snprintf(buf, sizeof(buf), "蜂窝射频已关闭 · Wi-Fi 正常供电运行");
    } else if (has_v4) {
        if (s->has_internal_sim) {
            snprintf(buf, sizeof(buf), "%s · %s%s",
                     !strcmp(s->current_sim, "internal") ? "内置卡" :
                     !strcmp(s->current_sim, "external") ? "外插卡" : "数据卡未知",
                     s->wan_ipv4, has_v6 ? " · 双栈" : "");
        } else {
            snprintf(buf, sizeof(buf), "WAN %s%s", s->wan_ipv4, has_v6 ? " · IPv4/IPv6 双栈" : "");
        }
    } else if (!s->data_enabled) {
        snprintf(buf, sizeof(buf), "开启下方「移动数据」即可恢复联网");
    } else {
        snprintf(buf, sizeof(buf), s->dnn[0] ? "APN %s · 等待分配网络地址" : "管理蜂窝数据连接、重拨与射频状态", s->dnn);
    }
    utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 11, 232);
    gfx_text_vcenter(g, FONT_UI, 11, 66, y + 44, fit, th->txt_muted, 240, ALIGN_LEFT);
    y += 72;

    /* 1. Conditional Dual-SIM Slot Selector (Strictly shown ONLY when built-in SIM is present!) */
    if (s->has_internal_sim) {
        gfx_glass_card(g, 10, y, 300, 94, 16, sim_busy);
        gfx_text_vcenter(g, FONT_UI, 14, 22, y + 20, "数据卡切换", th->txt_main, 255, ALIGN_LEFT);
        if (sim_busy) {
            gfx_spinner(g, 290.0f, (float)(y + 20), 4.8f, 1.5f, now_ms, RGB(96, 165, 250));
            gfx_text_vcenter(g, FONT_UI, 11, 278, y + 20, "正在切卡重拨...", RGB(118, 182, 255), 245, ALIGN_RIGHT);
        } else {
            gfx_text_vcenter(g, FONT_UI, 11, 298, y + 20, "切换后自动重连", th->txt_muted, 230, ALIGN_RIGHT);
        }

        for (int i = 0; i < 2; i++) {
            int bx = (i == 0) ? 20 : 166;
            int bw = 134;
            int act = !strcmp(s->current_sim, i == 0 ? "external" : "internal");
            int avail = (i == 0) ? s->has_external_sim : s->has_internal_sim;
            gfx_col_t fc = act ? RGB(37, 99, 235) : RGB(255, 255, 255);
            gfx_col_t bc = act ? RGB(96, 165, 250) : RGB(255, 255, 255);
            gfx_round_rect(g, bx, y + 36, bw, 46, 12, fc, act ? 232 : 22, bc, act ? 95 : 32);

            const char *t_lbl = (i == 0) ? "外插实体卡" : "内置贴片卡";
            const char *s_lbl = !avail ? "未插实体卡" : (act ? "当前使用" : "点击切换");
            gfx_text_vcenter(g, FONT_UI, 13, bx + bw / 2, y + 51, t_lbl,
                             act ? RGB(255, 255, 255) : (avail ? th->txt_main : th->txt_muted), 255, ALIGN_CENTER);
            gfx_text_vcenter(g, FONT_UI, 10, bx + bw / 2, y + 69, s_lbl,
                             act ? RGB(219, 234, 254) : th->txt_muted, 240, ALIGN_CENTER);
            gfx_hit_add(g, bx - 2, y + 34, bw + 4, 50, ACT_SIM_SET, i + 1);
        }
        y += 102;
    }

    /* 2. Mobile Data Switch Card (h=62) */
    gfx_glass_card(g, 10, y, 300, 62, 16, data_on);
    gfx_icon_badge(g, 22, y + 15, 32, data_on ? RGB(37, 99, 235) : RGB(71, 85, 105), ICON_DATA);
    gfx_text_vcenter(g, FONT_UI, 15, 64, y + 21, "移动数据", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 64, y + 42,
                     s->airplane_mode ? "飞行模式下不可用" :
                     (data_busy ? "正在切换数据连接..." :
                     (data_on ? "允许通过蜂窝网络拨号上网" : "蜂窝数据连接已暂停")),
                     data_busy ? RGB(118, 182, 255) : th->txt_muted, 240, ALIGN_LEFT);
    gfx_ios_switch_busy(g, 256, y + 20, 40, 22, data_on, data_busy, now_ms);
    gfx_hit_add(g, 10, y, 300, 62, ACT_DATA_TOGGLE, 0);
    y += 70;

    /* 3. Redial / Reconnect Session Card (h=62) */
    gfx_glass_card(g, 10, y, 300, 62, 16, rec_busy);
    gfx_icon_badge(g, 22, y + 15, 32,
                   s->airplane_mode ? RGB(71, 85, 105) : RGB(16, 185, 129), ICON_REPEATER);
    gfx_text_vcenter(g, FONT_UI, 15, 64, y + 21, "重新拨号", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 64, y + 42,
                     s->airplane_mode ? "请先关闭飞行模式" :
                     (rec_busy ? "正在断开并重建 5G/4G 会话..." : "重连基带数据并刷新运营商 IP"),
                     rec_busy ? RGB(118, 182, 255) : th->txt_muted, 240, ALIGN_LEFT);
    if (rec_busy) {
        gfx_round_rect(g, 228, y + 17, 68, 28, 14, RGB(59, 130, 246), 55, RGB(96, 165, 250), 90);
        gfx_spinner(g, 244.0f, (float)(y + 31), 5.2f, 1.6f, now_ms, RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_UI, 11, 273, y + 31, "重连", RGB(147, 197, 253), 255, ALIGN_CENTER);
    } else {
        gfx_col_t rbtn_c = s->airplane_mode ? RGB(100, 116, 139) : RGB(16, 185, 129);
        gfx_round_rect(g, 228, y + 17, 68, 28, 14, rbtn_c, s->airplane_mode ? 32 : 215, RGB(255, 255, 255), 36);
        gfx_text_vcenter(g, FONT_UI, 11, 262, y + 31, "立即重拨",
                         s->airplane_mode ? th->txt_muted : RGB(255, 255, 255), 255, ALIGN_CENTER);
    }
    gfx_hit_add(g, 10, y, 300, 62, ACT_MOB_RECONNECT, 0);
    y += 70;

    /* 4. Airplane Mode Switch Card (h=62) */
    gfx_glass_card(g, 10, y, 300, 62, 16, s->airplane_mode);
    gfx_icon_badge(g, 22, y + 15, 32,
                   s->airplane_mode ? RGB(245, 158, 11) : RGB(71, 85, 105), ICON_AIRPLANE);
    gfx_text_vcenter(g, FONT_UI, 15, 64, y + 21, "飞行模式", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 64, y + 42,
                     air_busy ? "正在切换基带射频状态..." :
                     (s->airplane_mode ? "蜂窝射频已关闭 · Wi-Fi 保持可用" : "关闭全部 5G/4G 射频收发以省电"),
                     air_busy ? RGB(251, 191, 36) : th->txt_muted, 240, ALIGN_LEFT);
    gfx_ios_switch_busy(g, 256, y + 20, 40, 22, s->airplane_mode, air_busy, now_ms);
    gfx_hit_add(g, 10, y, 300, 62, ACT_AIRPLANE_TOGGLE, 0);
    y += 70;

    return y + 8;
}

static int draw_sub_wifi_cfg(gfx_ctx_t *g, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    int y = 72;
    int txp = s->wf_txp[1] > 0 ? s->wf_txp[1] : (s->wf_txp[0] > 0 ? s->wf_txp[0] : 30);
    int cfg_busy = ms_before(now_ms, s->wf_cfg_pend_until);

    gfx_glass_card(g, 10, y, 300, 122, 16, cfg_busy);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 22, "无线发射功率", th->txt_main, 255, ALIGN_LEFT);
    if (cfg_busy) {
        gfx_spinner(g, 290.0f, (float)(y + 22), 5.2f, 1.6f, now_ms, RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_UI, 11, 278, y + 22, "配置中", RGB(118, 182, 255), 245, ALIGN_RIGHT);
    } else {
        char cur_s[24];
        snprintf(cur_s, sizeof(cur_s), "当前 %d dB", txp);
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 22, cur_s, th->txt_muted, 240, ALIGN_RIGHT);
    }
    static const int p_dbm[6] = { 14, 18, 21, 24, 27, 30 };
    static const char *const p_lbl[6] = { "节能 14", "标准 18", "均衡 21", "增强 24", "强劲 27", "高功率 30" };
    for (int i = 0; i < 6; i++) {
        int col = i % 3, row = i / 3;
        int bx = 20 + col * 95, by = y + 42 + row * 36;
        int on = (abs(txp - p_dbm[i]) <= 1);
        gfx_round_rect(g, bx, by, 88, 28, 10,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255), on ? 230 : 22,
                       RGB(255, 255, 255), 32);
        gfx_text_vcenter(g, FONT_UI, 11, bx + 44, by + 14, p_lbl[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, by, 88, 28, ACT_WIFI_TXP, p_dbm[i]);
    }
    y += 132;

    gfx_glass_card(g, 10, y, 300, 128, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 12, 22, y + 22, "国家与地区代码（US / HK 支持 6GHz 320MHz）", th->txt_main, 255, ALIGN_LEFT);
    static const char *const ccs[6] = { "US", "HK", "JP", "TW", "SG", "CN" };
    static const char *const ccl[6] = { "US 美国", "HK 香港", "JP 日本", "TW 台湾", "SG 新加坡", "CN 中国" };
    for (int i = 0; i < 6; i++) {
        int col = i % 3, row = i / 3;
        int bx = 20 + col * 95, by = y + 42 + row * 36;
        int on = !strcmp(s->wifi_country, ccs[i]);
        gfx_round_rect(g, bx, by, 88, 28, 10,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255), on ? 230 : 22,
                       RGB(255, 255, 255), 32);
        gfx_text_vcenter(g, FONT_UI, 11, bx + 44, by + 14, ccl[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, by, 88, 28, ACT_WIFI_CC, i);
    }
    return y + 142;
}

static int draw_sub_wifi_chan(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv,
                              uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[96];
    int y = 70;
    int scanning = s->chprobe_scanning || ms_before(now_ms, s->chprobe_pend_until);
    int cfg_busy = ms_before(now_ms, s->wf_cfg_pend_until);
    int show_6g  = (s->wf_en[2] || (s->wifi_country[0] && strcmp(s->wifi_country, "CN") != 0));
    int tab_cnt  = show_6g ? 3 : 2;
    int bt       = nv->chprobe_band_tab;
    if (bt < 0 || bt >= tab_cnt) bt = s->wf_en[1] ? 1 : 0;

    static const char *const b_lbls[3] = { "2.4G 频段", "5G 频段", "6G 频段" };
    static const char *const b_short[3] = { "2.4G", "5G", "6G" };
    int cur_ch  = s->wf_ch[bt] > 0 ? s->wf_ch[bt] : (bt == 0 ? 11 : (bt == 1 ? 36 : 37));
    int best_ch = s->chprobe_best[bt] > 0 ? s->chprobe_best[bt] : cur_ch;
    int bss_cnt = s->chprobe_bss[bt];

    /* Card 1: Band Selector + Optimal Channel Recommendation (h=112) */
    gfx_glass_card(g, 10, y, 300, 112, 16, scanning || cfg_busy);
    for (int i = 0; i < tab_cnt; i++) {
        int tw = (tab_cnt == 3) ? 88 : 136;
        int tx = 20 + i * ((tab_cnt == 3) ? 96 : 144);
        int on = (bt == i);
        gfx_round_rect(g, tx, y + 12, tw, 28, 9,
                       on ? RGB(37, 99, 235) : RGB(255, 255, 255), on ? 232 : 20,
                       on ? RGB(96, 165, 250) : RGB(255, 255, 255), on ? 85 : 28);
        gfx_text_vcenter(g, FONT_UI, 12, tx + tw / 2, y + 26,
                         (tab_cnt == 3) ? b_short[i] : b_lbls[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, tx - 2, y + 10, tw + 4, 32, ACT_CHPROBE_TAB, i);
    }

    if (scanning && s->chprobe_n == 0) {
        gfx_spinner(g, 34.0f, (float)(y + 74), 6.2f, 1.8f, now_ms, RGB(96, 165, 250));
        gfx_text_vcenter(g, FONT_UI, 13, 52, y + 66, "正在探测周边频谱与底噪...", th->txt_main, 255, ALIGN_LEFT);
        gfx_text_vcenter(g, FONT_UI, 11, 52, y + 86, "分析同频/邻频干扰及信道占空比 (约 3 秒)", th->txt_muted, 235, ALIGN_LEFT);
    } else if (s->chprobe_n == 0) {
        gfx_text_vcenter(g, FONT_UI, 13, 160, y + 66, "点击右上角「重扫」开始信道探测", th->txt_sub, 245, ALIGN_CENTER);
        gfx_text_vcenter(g, FONT_UI, 11, 160, y + 86, "自动评估周边热点干扰并推荐最优空闲信道", th->txt_muted, 225, ALIGN_CENTER);
    } else {
        int lw = gfx_text_base(g, FONT_UI, 12, 22, y + 71, "推荐最优 ", th->txt_sub, 245, ALIGN_LEFT);
        snprintf(buf, sizeof(buf), "CH %d", best_ch);
        gfx_text_base(g, FONT_NUM, 20, 22 + lw, y + 73, buf, th->ok, 255, ALIGN_LEFT);

        if (scanning) {
            snprintf(buf, sizeof(buf), "正在刷新频谱数据...");
        } else {
            snprintf(buf, sizeof(buf), "当前 CH %d · 周边 %d 个 %s 信号", cur_ch, bss_cnt, b_short[bt]);
        }
        gfx_text_vcenter(g, FONT_UI, 11, 22, y + 92, buf,
                         scanning ? RGB(118, 182, 255) : th->txt_muted, 240, ALIGN_LEFT);

        int is_opt = (cur_ch == best_ch);
        if (cfg_busy) {
            gfx_round_rect(g, 214, y + 58, 82, 32, 16, RGB(59, 130, 246), 55, RGB(96, 165, 250), 90);
            gfx_spinner(g, 231.0f, (float)(y + 74), 5.0f, 1.6f, now_ms, RGB(96, 165, 250));
            gfx_text_vcenter(g, FONT_UI, 11, 265, y + 74, "切换中", RGB(147, 197, 253), 255, ALIGN_CENTER);
        } else if (is_opt) {
            gfx_round_rect(g, 218, y + 58, 78, 32, 16, th->ok, 38, th->ok, 75);
            gfx_text_vcenter(g, FONT_UI, 11, 257, y + 74, "已是最优", th->ok, 255, ALIGN_CENTER);
        } else {
            gfx_round_rect(g, 214, y + 58, 82, 32, 16, RGB(37, 99, 235), 235, RGB(147, 197, 253), 85);
            gfx_text_vcenter(g, FONT_UI, 12, 255, y + 74, "一键优化", RGB(255, 255, 255), 255, ALIGN_CENTER);
            gfx_hit_add(g, 210, y + 54, 90, 40, ACT_CHPROBE_APPLY_BEST, bt);
        }
    }
    y += 120;

    /* Card 2: Per-Channel Congestion Bar List */
    int band_rows = 0;
    for (int i = 0; i < s->chprobe_n; i++) {
        if (s->chprobe_items[i].band == bt) band_rows++;
    }
    if (band_rows > 0) {
        int list_h = 40 + band_rows * 40;
        gfx_glass_card(g, 10, y, 300, list_h, 16, 0);
        gfx_text_vcenter(g, FONT_UI, 11, 22, y + 19, "各信道拥堵度（点击任一信道可直接切换）", th->txt_muted, 240, ALIGN_LEFT);

        int r_idx = 0;
        for (int i = 0; i < s->chprobe_n; i++) {
            const u60_chan_item_t *it = &s->chprobe_items[i];
            if (it->band != bt) continue;
            int ry = y + 34 + r_idx * 40;
            int is_cur  = (it->ch == cur_ch);
            int is_best = (it->ch == best_ch);
            int sc = it->score < 0 ? 0 : (it->score > 100 ? 100 : it->score);

            gfx_col_t r_bg = is_cur ? RGB(37, 99, 235) : (is_best ? th->ok : RGB(255, 255, 255));
            int r_ba = is_cur ? 48 : (is_best ? 26 : 16);
            int r_sa = is_cur ? 95 : (is_best ? 60 : 24);
            gfx_round_rect(g, 18, ry, 284, 34, 10, r_bg, r_ba, r_bg, r_sa);

            snprintf(buf, sizeof(buf), "CH %d", it->ch);
            gfx_text_vcenter(g, FONT_UI, 12, 26, ry + 17, buf,
                             is_cur ? RGB(147, 197, 253) : th->txt_main, 255, ALIGN_LEFT);

            /* Spectrum Congestion Progress Bar (x=74..166, w=92) */
            gfx_round_rect(g, 74, ry + 13, 92, 8, 4, RGB(255, 255, 255), 26, 0, 0);
            int fw = (92 * sc + 50) / 100;
            if (fw < 5) fw = 5;
            if (fw > 92) fw = 92;
            gfx_col_t bar_c = (sc <= 25) ? th->ok : ((sc <= 55) ? th->warn : th->bad);
            gfx_round_rect(g, 74, ry + 13, fw, 8, 4, bar_c, 235, 0, 0);

            snprintf(buf, sizeof(buf), "%d邻 · %d%%", it->aps, sc);
            gfx_text_vcenter(g, FONT_UI, 11, 174, ry + 17, buf, th->txt_sub, 240, ALIGN_LEFT);

            const char *r_tag = is_cur ? "当前" : (is_best ? "推荐" : "切换");
            gfx_col_t t_col   = is_cur ? RGB(118, 182, 255) : (is_best ? th->ok : th->txt_muted);
            gfx_text_vcenter(g, FONT_UI, 11, 294, ry + 17, r_tag, t_col, 245, ALIGN_RIGHT);

            if (!cfg_busy)
                gfx_hit_add(g, 18, ry, 284, 36, ACT_CHPROBE_SELECT_CH, (bt << 16) | it->ch);
            r_idx++;
        }
        y += list_h + 12;
    }

    return y + 6;
}

static int draw_sub_battery(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    int y = 68;
    int pkind = power_mode_kind(s);
    int rcm = (s->rev_chg_mode >= 0 && s->rev_chg_mode <= 2) ? s->rev_chg_mode : 0;
    int cpol = (s->chg_policy >= 0 && s->chg_policy <= 2) ? s->chg_policy : (s->chg_suspend ? 2 : 0);

    /* 1. 3-Mode Charging Policy Card (100% 满充 / 80% 保护 / 旁路直供) */
    gfx_glass_card(g, 10, y, 300, 92, 16, cpol > 0);
    gfx_text_vcenter(g, FONT_UI, 14, 22, y + 18, "充电保护策略", th->txt_main, 255, ALIGN_LEFT);
    const char *cp_tag = (cpol == 2) ? "旁路直供" : ((cpol == 1) ? "80% 保护" : "100% 满充");
    gfx_col_t cp_tcol  = (cpol == 2) ? RGB(251, 191, 36) : ((cpol == 1) ? RGB(52, 211, 153) : RGB(96, 165, 250));
    gfx_text_vcenter(g, FONT_UI, 11, 298, y + 18, cp_tag, cp_tcol, 245, ALIGN_RIGHT);

    static const char *const cp_lbls[3] = { "100% 满充", "80% 保护", "旁路直供" };
    for (int i = 0; i < 3; i++) {
        int bx = 20 + i * 95;
        int sel = (cpol == i);
        gfx_col_t fcol = (i == 2) ? RGB(245, 158, 11) : ((i == 1) ? RGB(16, 185, 129) : RGB(59, 130, 246));
        gfx_round_rect(g, bx, y + 34, 90, 28, 10,
                       sel ? fcol : RGB(255, 255, 255),
                       sel ? 225 : 22,
                       RGB(255, 255, 255), sel ? 55 : 28);
        gfx_text_vcenter(g, FONT_UI, 12, bx + 45, y + 48, cp_lbls[i],
                         sel ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, y + 32, 90, 32, ACT_CHG_POLICY_SET, i);
    }
    const char *cp_desc = (cpol == 2) ? "启用硬件级旁路直供，立即停止电池充电并由 USB 供电" :
                          ((cpol == 1) ? "充至或回落至 80% 后转旁路直供，兼顾续航与寿命" :
                                         "充至 100% 满电并维持直供（关闭 16h 自动降电）");
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 76, cp_desc, th->txt_muted, 235, ALIGN_LEFT);
    y += 98;

    /* 2. 3-Mode Reverse Power Supply Card (关闭 / 供电+供网 / 18W 快充) */
    gfx_glass_card(g, 10, y, 300, 92, 16, rcm > 0);
    gfx_text_vcenter(g, FONT_UI, 14, 22, y + 18, "反向供电模式", th->txt_main, 255, ALIGN_LEFT);
    const char *rc_tag = (rcm == 2) ? "18W 快充" : ((rcm == 1) ? "供电与供网" : "已关闭");
    gfx_col_t rc_tcol  = (rcm == 2) ? RGB(251, 191, 36) : ((rcm == 1) ? RGB(52, 211, 153) : th->txt_muted);
    gfx_text_vcenter(g, FONT_UI, 11, 298, y + 18, rc_tag, rc_tcol, 245, ALIGN_RIGHT);

    static const char *const rc_lbls[3] = { "关闭", "供电+供网", "18W 快充" };
    for (int i = 0; i < 3; i++) {
        int bx = 20 + i * 95;
        int sel = (rcm == i);
        gfx_col_t fcol = (i == 2) ? RGB(245, 158, 11) : ((i == 1) ? RGB(16, 185, 129) : RGB(59, 130, 246));
        gfx_round_rect(g, bx, y + 34, 90, 28, 10,
                       sel ? fcol : RGB(255, 255, 255),
                       sel ? 225 : 22,
                       RGB(255, 255, 255), sel ? 55 : 28);
        gfx_text_vcenter(g, FONT_UI, 12, bx + 45, y + 48, rc_lbls[i],
                         sel ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, y + 32, 90, 32, ACT_REV_CHG_SET, i);
    }
    const char *rc_desc = (rcm == 2) ? "启用 18W 快充芯片供电（仅充电，暂停 USB 网络）" :
                          ((rcm == 1) ? "为连接设备供电，同时提供 USB 有线网络共享" :
                                        "仅受电并提供 USB 有线网络，不对外供电");
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 76, rc_desc, th->txt_muted, 235, ALIGN_LEFT);
    y += 98;

    /* 3. Top-bar Battery Percentage Toggle Row */
    gfx_glass_card(g, 10, y, 300, 44, 14, s->show_bat_pct);
    gfx_text_vcenter(g, FONT_UI, 14, 22, y + 22, "状态栏显示电量百分比", th->txt_main, 255, ALIGN_LEFT);
    gfx_ios_switch(g, 260, y + 11, 38, 22, s->show_bat_pct);
    gfx_hit_add(g, 10, y, 300, 44, ACT_BATPCT_TOGGLE, 0);
    y += 50;

    gfx_glass_card(g, 10, y, 300, 156, 16, 0);
    const char *labels[5] = {
        "当前电量 / 供电状态",
        "实时输入 / 输出功率",
        "电池端电压",
        "电池健康度 / 循环",
        "电池温度"
    };
    char vals[5][56];
    const char *direct_zh = (cpol == 2) ? "旁路直供" :
                            ((cpol == 1) ? "旁路直供 (80%)" :
                            ((s->bat_pct >= 100) ? "满电直供" : "旁路直供"));
    const char *st_zh = (pkind == 3) ? ((rcm == 2) ? "18W 快充供电" : "反向供电 (OTG)") :
                        ((pkind == 2) ? direct_zh :
                        ((pkind == 1) ? "正在充电" : "电池供电"));
    snprintf(vals[0], sizeof(vals[0]), "%d%% · %s", s->bat_pct, st_zh);

    if (pkind == 3) {
        double pw = (s->otg_power_w > 0.01) ? s->otg_power_w : s->power_w;
        snprintf(vals[1], sizeof(vals[1]), "反向输出 %.2f W", pw);
    } else if (pkind == 1 || pkind == 2) {
        double pw = (s->usb_power_w > 0.01) ? s->usb_power_w : s->power_w;
        if (s->usb_voltage_mv > 0) {
            snprintf(vals[1], sizeof(vals[1]), "%.2f W (%.1fV / %dmA)",
                     pw, s->usb_voltage_mv / 1000.0, abs(s->usb_current_ma));
        } else {
            snprintf(vals[1], sizeof(vals[1]), "外部输入 %.2f W", pw);
        }
    } else {
        double pw = (s->bat_power_w > 0.01) ? s->bat_power_w : s->power_w;
        snprintf(vals[1], sizeof(vals[1]), "电池功耗 %.2f W", pw);
    }

    snprintf(vals[2], sizeof(vals[2]), "%.3f V", s->voltage_mv / 1000.0);
    snprintf(vals[3], sizeof(vals[3]), "%d%% · %d 次", s->bat_health_pct, s->bat_cycles);
    snprintf(vals[4], sizeof(vals[4]), "%d °C", s->temp_bat);

    for (int i = 0; i < 5; i++) {
        int ry = y + 20 + i * 29;
        gfx_col_t vc = (i == 1 && (pkind == 1 || pkind == 2)) ? th->ok :
                       ((i == 1 && pkind == 3) ? RGB(96, 165, 250) : th->txt_main);
        gfx_text_vcenter(g, FONT_UI, 12, 22, ry, labels[i], th->txt_muted, 235, ALIGN_LEFT);
        gfx_text_vcenter(g, FONT_UI, 13, 296, ry, vals[i], vc, 255, ALIGN_RIGHT);
    }
    y += 162;

    gfx_glass_card(g, 10, y, 300, 50, 14, 0);
    gfx_text_vcenter(g, FONT_UI, 12, 22, y + 17, "USB 有线网络共享", th->txt_main, 250, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 35, "自动适配 macOS / Windows / iOS / Android 终端",
                     th->txt_muted, 230, ALIGN_LEFT);
    return y + 58;
}

static int draw_sub_carriers(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char buf[96], op_detail[96], ambr_detail[64];
    int y = 72;

    if (s->airplane_mode)
        snprintf(op_detail, sizeof(op_detail), "飞行模式 · 射频已关");
    else if (s->roaming)
        snprintf(op_detail, sizeof(op_detail), "%.72s · R", clean_carrier(s));
    else
        snprintf(op_detail, sizeof(op_detail), "%.80s", clean_carrier(s));

    if (s->airplane_mode)
        snprintf(ambr_detail, sizeof(ambr_detail), "--");
    else if (s->qci > 0 && s->ambr_dl > 0)
        snprintf(ambr_detail, sizeof(ambr_detail), "QCI %d · %d / %d Mbps", s->qci, s->ambr_dl, s->ambr_ul);
    else if (s->ambr_dl > 0)
        snprintf(ambr_detail, sizeof(ambr_detail), "%d / %d Mbps", s->ambr_dl, s->ambr_ul);
    else if (s->qci > 0)
        snprintf(ambr_detail, sizeof(ambr_detail), "QCI %d", s->qci);
    else
        snprintf(ambr_detail, sizeof(ambr_detail), "--");

    gfx_glass_card(g, 10, y, 300, 207, 16, 0);
    const char *k[7] = { "运营商标识", "WAN IPv4", "设备 IMEI", "SIM ICCID", "TAC / CellID", "接入点 (APN)", "签约速率 (AMBR)" };
    const char *v[7] = {
        op_detail,
        s->wan_ipv4[0] ? s->wan_ipv4 : "--",
        s->imei[0] ? s->imei : "--",
        s->iccid[0] ? s->iccid : "--",
        s->cell_id[0] ? s->cell_id : "--",
        s->dnn[0] ? s->dnn : "--",
        ambr_detail
    };
    for (int i = 0; i < 7; i++) {
        int ry = y + 22 + i * 27;
        int vf = (i == 0 || i == 5 || i == 6) ? FONT_UI : FONT_NUM;
        gfx_text_vcenter(g, FONT_UI, 12, 22, ry, k[i], th->txt_muted, 235, ALIGN_LEFT);
        utf8_fit_px(buf, sizeof(buf), v[i], vf, 13, 186);
        gfx_text_vcenter(g, vf, 13, 296, ry, buf, (i == 0) ? RGB(125, 188, 255) : th->txt_main, 255, ALIGN_RIGHT);
    }
    y += 217;

    for (int i = 0; i < s->carrier_n; i++) {
        const u60_carrier_t *c = &s->carriers[i];
        const char *c_rat = strstr(c->rat, "5g") ? "5G NR" : (strstr(c->rat, "lte") ? "4G LTE" : c->rat);
        gfx_glass_card(g, 10, y, 300, 46, 14, i == 0);
        if (i == 0) snprintf(buf, sizeof(buf), "PCC 主载波 · %s %s", c_rat, c->band);
        else snprintf(buf, sizeof(buf), "SCC%d 辅载波 · %s %s", i, c_rat, c->band);
        gfx_text_vcenter(g, FONT_UI, 13, 22, y + 23, buf, th->txt_main, 255, ALIGN_LEFT);
        if (c->pci > 0) snprintf(buf, sizeof(buf), "PCI %d · %d MHz", c->pci, c->bw_mhz);
        else snprintf(buf, sizeof(buf), "频点 %d · %d MHz", c->arfcn, c->bw_mhz);
        gfx_text_vcenter(g, FONT_UI, 12, 296, y + 23, buf, th->txt_sub, 240, ALIGN_RIGHT);
        y += 54;
    }
    return y + 12;
}

static int draw_sub_clients(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char buf[96], hfit[48];
    int y = 72;
    if (s->client_n == 0) {
        gfx_glass_card(g, 10, y, 300, 74, 16, 0);
        gfx_text_vcenter(g, FONT_UI, 13, 160, y + 37, "当前暂无有线或无线终端接入", th->txt_sub, 240, ALIGN_CENTER);
        return y + 86;
    }
    for (int i = 0; i < s->client_n; i++) {
        const u60_client_t *cl = &s->clients[i];
        gfx_glass_card(g, 10, y, 300, 64, 14, cl->wired);

        if (cl->wired) {
            gfx_icon_badge(g, 18, y + 18, 28, RGB(37, 99, 235), ICON_CHIP);
        } else {
            gfx_round_rect(g, 18, y + 18, 28, 28, 8, RGB(59, 130, 246), 45, RGB(96, 165, 250), 65);
            gfx_icon_phone(g, 32, y + 32, RGB(147, 197, 253));
        }

        const char *ub = (cl->band[0] && strcmp(cl->band, "有线") != 0) ? cl->band : "USB-CDC-NCM";
        const char *hn = cl->hostname[0] ? cl->hostname : (cl->wired ? ub : "无线终端");
        utf8_fit_px(hfit, sizeof(hfit), hn, FONT_UI, 13, 138);
        gfx_text_vcenter(g, FONT_UI, 13, 54, y + 21, hfit, th->txt_main, 255, ALIGN_LEFT);

        snprintf(buf, sizeof(buf), "%s · %s",
                 cl->ip[0] ? cl->ip : "--",
                 cl->wired ? ub : (cl->band[0] ? cl->band : "Wi-Fi"));
        gfx_text_vcenter(g, FONT_UI, 11, 54, y + 43, buf, th->txt_muted, 235, ALIGN_LEFT);

        /* Right Top: Signal Strength (Wireless dBm / Wired 直连) */
        if (cl->wired) {
            gfx_text_vcenter(g, FONT_UI, 11, 296, y + 21, "有线连接", RGB(96, 165, 250), 250, ALIGN_RIGHT);
        } else {
            gfx_col_t scol = (cl->signal_dbm >= -68) ? th->ok :
                             ((cl->signal_dbm >= -78) ? th->warn : th->bad);
            snprintf(buf, sizeof(buf), "信号 %d dBm", cl->signal_dbm);
            gfx_text_vcenter(g, FONT_UI, 11, 296, y + 21, buf, scol, 250, ALIGN_RIGHT);
        }

        /* Right Bottom: Client Downlink Negotiated Rate (AP TX -> Client RX) */
        int dl_mbps = (cl->tx_mbps > 0) ? cl->tx_mbps : cl->rate_mbps;
        if (cl->wired) {
            if (dl_mbps >= 1000) {
                if (dl_mbps % 1000 == 0)
                    snprintf(buf, sizeof(buf), "↓ %d Gbps", dl_mbps / 1000);
                else
                    snprintf(buf, sizeof(buf), "↓ %.1f Gbps", dl_mbps / 1000.0);
            } else if (dl_mbps > 0)
                snprintf(buf, sizeof(buf), "↓ %d Mbps", dl_mbps);
            else
                snprintf(buf, sizeof(buf), "USB 以太网");
        } else if (dl_mbps > 0) {
            snprintf(buf, sizeof(buf), "↓ %d Mbps", dl_mbps);
        } else {
            snprintf(buf, sizeof(buf), "速率同步中");
        }
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 43, buf, th->txt_sub, 240, ALIGN_RIGHT);
        y += 72;
    }
    return y + 12;
}

static int draw_sub_speedtest(gfx_ctx_t *g, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    static const char *const src_lbl[4]  = { "全球网测", "自动", "Ookla", "CDN" };
    static const char *const src_full[4] = { "全球网测", "自动择优", "Ookla", "多源 CDN" };
    static const char *const mode_lbl[3] = { "上下行", "仅下载", "仅上传" };
    char v1[24], u1[20], buf[128], fit[128];
    int y = 68;
    int src_i  = (s->st_src >= 0 && s->st_src < 4) ? s->st_src : 0;
    int mode_i = (s->st_mode >= 0 && s->st_mode < 3) ? s->st_mode : 0;
    int dur_s  = (s->st_dur == 5 || s->st_dur == 10 || s->st_dur == 15 || s->st_dur == 30) ? s->st_dur : 10;
    double scale = s->unit_mb_s ? 0.125 : 1.0;
    const char *base_u = s->unit_mb_s ? "MB/s" : "Mbps";

    gfx_col_t mint_c = RGB(45, 212, 191);
    gfx_col_t sky_c  = RGB(96, 165, 250);
    gfx_col_t hero_c = (s->st_phase == 3) ? sky_c : mint_c;

    /* Card 1: Better-Speedtest Live Dashboard (y=68, h=238) */
    gfx_glass_card(g, 10, y, 300, 238, 16, s->st_running);

    if (s->st_running && s->st_phase <= 1) {
        gfx_spinner(g, 27.0f, (float)(y + 20), 4.8f, 1.6f, now_ms, mint_c);
        snprintf(buf, sizeof(buf), "%s", s->st_meta[0] ? s->st_meta : "正在定位就近测速节点…");
        utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 12, 196);
        gfx_text_vcenter(g, FONT_UI, 12, 38, y + 20, fit, mint_c, 255, ALIGN_LEFT);
    } else if (s->st_running && s->st_phase == 2) {
        snprintf(buf, sizeof(buf), "下载测速 · %s", s->st_node[0] ? s->st_node : src_full[src_i]);
        utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 12, 212);
        gfx_text_vcenter(g, FONT_UI, 12, 22, y + 20, fit, mint_c, 255, ALIGN_LEFT);
    } else if (s->st_running && s->st_phase == 3) {
        snprintf(buf, sizeof(buf), "上传测速 · %s", s->st_node[0] ? s->st_node : src_full[src_i]);
        utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 12, 212);
        gfx_text_vcenter(g, FONT_UI, 12, 22, y + 20, fit, sky_c, 255, ALIGN_LEFT);
    } else if (s->st_phase == 4) {
        snprintf(buf, sizeof(buf), "测速完成 · %s", s->st_node[0] ? s->st_node : src_full[src_i]);
        utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 12, 212);
        gfx_text_vcenter(g, FONT_UI, 12, 22, y + 20, fit, mint_c, 255, ALIGN_LEFT);
    } else if (s->st_phase == 5) {
        snprintf(buf, sizeof(buf), "%s", s->st_meta[0] ? s->st_meta : "测速异常，请稍后重试");
        utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 12, 212);
        gfx_text_vcenter(g, FONT_UI, 12, 22, y + 20, fit, th->bad, 255, ALIGN_LEFT);
    } else {
        snprintf(buf, sizeof(buf), "Better-Speedtest · %s", src_full[src_i]);
        utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 12, 212);
        gfx_text_vcenter(g, FONT_UI, 12, 22, y + 20, fit, th->txt_sub, 240, ALIGN_LEFT);
    }

    /* Right source pill badge */
    gfx_round_rect(g, 240, y + 10, 58, 20, 10, hero_c, 34, hero_c, 90);
    gfx_text_vcenter(g, FONT_UI, 10, 269, y + 20, src_lbl[src_i], hero_c, 250, ALIGN_CENTER);

    /* Hero Value + Unit + Peak */
    double hero_v = s->st_cur_mbps * scale;
    double peak_v = s->st_peak_mbps * scale;
    snprintf(v1, sizeof(v1), "%.1f", hero_v);
    if (s->st_phase == 3 || (s->st_phase == 4 && s->st_dl_mbps <= 0.0 && s->st_ul_mbps > 0.0))
        snprintf(u1, sizeof(u1), "%s ↑", base_u);
    else
        snprintf(u1, sizeof(u1), "%s ↓", base_u);
    gfx_val_unit(g, 22, y + 66, v1, 38, th->txt_main, 6, u1, 13, hero_c, ALIGN_LEFT);

    snprintf(buf, sizeof(buf), "峰值 %.1f", peak_v);
    gfx_text_vcenter(g, FONT_UI, 11, 296, y + 48, buf, th->txt_muted, 230, ALIGN_RIGHT);
    if (s->st_meta[0] && (s->st_phase == 4 || s->st_phase == 2 || s->st_phase == 3)) {
        utf8_fit_px(fit, sizeof(fit), s->st_meta, FONT_UI, 10, 116);
        gfx_text_vcenter(g, FONT_UI, 10, 296, y + 64, fit, th->txt_sub, 215, ALIGN_RIGHT);
    }

    /* Live Throughput Sparkline */
    gfx_sparkline(g, 22, y + 76, 276, 40, s->st_hist, 32, 0, hero_c, 72, 1);

    /* 4-Column Better-Speedtest Metrics Strip (下载 | 上传 | 延迟 | 抖动) */
    static const char *const mk[4] = { "下载", "上传", "延迟", "抖动" };
    for (int i = 0; i < 4; i++) {
        int mx = 18 + i * 71;
        gfx_round_rect(g, mx, y + 124, 68, 48, 10, RGB(255, 255, 255), 16, RGB(255, 255, 255), 24);
        gfx_text_vcenter(g, FONT_UI, 10, mx + 8, y + 137, mk[i], th->txt_muted, 230, ALIGN_LEFT);
        gfx_col_t vc = th->txt_main;
        if (i == 0) {
            if (s->st_dl_mbps > 0.0) {
                snprintf(buf, sizeof(buf), "%.1f", s->st_dl_mbps * scale);
                vc = mint_c;
            } else {
                snprintf(buf, sizeof(buf), "--");
            }
        } else if (i == 1) {
            if (s->st_ul_na) {
                snprintf(buf, sizeof(buf), "N/A");
                vc = th->txt_muted;
            } else if (s->st_ul_mbps > 0.0) {
                snprintf(buf, sizeof(buf), "%.1f", s->st_ul_mbps * scale);
                vc = sky_c;
            } else {
                snprintf(buf, sizeof(buf), "--");
            }
        } else if (i == 2) {
            if (s->st_ping_ms > 0.0)
                snprintf(buf, sizeof(buf), "%d ms", (int)(s->st_ping_ms + 0.5));
            else
                snprintf(buf, sizeof(buf), "--");
        } else {
            if (s->st_jitter_ms > 0.0)
                snprintf(buf, sizeof(buf), "%.1f", s->st_jitter_ms);
            else
                snprintf(buf, sizeof(buf), "--");
        }
        gfx_text_vcenter(g, (buf[0] >= '0' && buf[0] <= '9') ? FONT_NUM : FONT_UI, 14,
                         mx + 8, y + 157, buf, vc, 255, ALIGN_LEFT);
    }

    /* Primary Start / Stop Button */
    gfx_round_rect(g, 74, y + 186, 172, 36, 18,
                   s->st_running ? th->bad : RGB(59, 130, 246), 242, RGB(255, 255, 255), 42);
    gfx_text_vcenter(g, FONT_UI, 13, 160, y + 204, s->st_running ? "停止测速" : "开始测速",
                     RGB(255, 255, 255), 255, ALIGN_CENTER);
    gfx_hit_add(g, 68, y + 182, 184, 44, ACT_SPEEDTEST_TOGGLE, 0);
    y += 246;

    /* Card 2: Source, Direction & Duration Selector (y=314, h=146) */
    gfx_glass_card(g, 10, y, 300, 146, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 11, 20, y + 18, "测速源选择（测速核心按需启动）", th->txt_muted, 235, ALIGN_LEFT);
    for (int i = 0; i < 4; i++) {
        int bx = 18 + i * 72;
        int on = (src_i == i);
        gfx_round_rect(g, bx, y + 32, 68, 32, 10,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255),
                       on ? 225 : (s->st_running ? 10 : 22),
                       RGB(255, 255, 255), on ? 48 : 26);
        gfx_text_vcenter(g, FONT_UI, 12, bx + 34, y + 48, src_lbl[i],
                         on ? RGB(255, 255, 255) : (s->st_running ? th->txt_muted : th->txt_main),
                         255, ALIGN_CENTER);
        if (!s->st_running)
            gfx_hit_add(g, bx, y + 30, 68, 36, ACT_SPEEDTEST_SELECT, i);
    }

    gfx_text_vcenter(g, FONT_UI, 11, 20, y + 82, "测速方向与单向时长", th->txt_muted, 235, ALIGN_LEFT);
    for (int i = 0; i < 3; i++) {
        int bx = 18 + i * 72;
        int on = (mode_i == i);
        gfx_round_rect(g, bx, y + 96, 68, 32, 10,
                       on ? mint_c : RGB(255, 255, 255),
                       on ? 195 : (s->st_running ? 10 : 22),
                       RGB(255, 255, 255), on ? 52 : 26);
        gfx_text_vcenter(g, FONT_UI, 12, bx + 34, y + 112, mode_lbl[i],
                         on ? RGB(4, 24, 20) : (s->st_running ? th->txt_muted : th->txt_main),
                         255, ALIGN_CENTER);
        if (!s->st_running)
            gfx_hit_add(g, bx, y + 94, 68, 36, ACT_SPEEDTEST_MODE, i);
    }
    {
        int bx = 18 + 3 * 72;
        snprintf(buf, sizeof(buf), "%d秒", dur_s);
        gfx_round_rect(g, bx, y + 96, 68, 32, 10,
                       RGB(255, 255, 255), s->st_running ? 10 : 28,
                       RGB(255, 255, 255), 36);
        gfx_text_vcenter(g, FONT_UI, 12, bx + 34, y + 112, buf,
                         s->st_running ? th->txt_muted : th->txt_sub, 255, ALIGN_CENTER);
        if (!s->st_running)
            gfx_hit_add(g, bx, y + 94, 68, 36, ACT_SPEEDTEST_DUR, 0);
    }

    return y + 154;
}

static int draw_sub_traffic(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char buf[96], mv[24], mu[12];
    int y = 72;
    int warn_red = is_traffic_warn(s);
    int rday = (s->reset_day >= 1 && s->reset_day <= 31) ? s->reset_day : 1;
    int wpct = (s->warn_pct >= 10 && s->warn_pct <= 100) ? s->warn_pct : 80;

    /* 1. Current Billing-Cycle Usage Summary */
    gfx_glass_card(g, 10, y, 300, 96, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 12, 22, y + 20, "本周期已用流量", th->txt_muted, 240, ALIGN_LEFT);
    fmt_bytes_parts(s->month_bytes, mv, sizeof(mv), mu, sizeof(mu));
    gfx_val_unit(g, 22, y + 60, mv, 30, warn_red ? th->bad : th->txt_main, 4,
                 mu, 12, warn_red ? th->bad : th->txt_muted, ALIGN_LEFT);

    gfx_round_rect(g, 214, y + 14, 84, 26, 13, RGB(255, 255, 255), 26, RGB(255, 255, 255), 36);
    gfx_text_vcenter(g, FONT_UI, 11, 256, y + 27, "清零统计", th->txt_sub, 250, ALIGN_CENTER);
    gfx_hit_add(g, 208, y + 10, 96, 34, ACT_TRAF_RESET_USED, 0);

    int bar_pct = (s->quota_gb > 0) ? traffic_used_pct(s) : 15;
    if (bar_pct > 100) bar_pct = 100;
    gfx_bar(g, 22, y + 74, 276, 7, bar_pct,
            warn_red ? th->bad : RGB(96, 165, 250), RGB(255, 255, 255), 32);
    y += 106;

    /* 2. Monthly Quota GB Setting */
    gfx_glass_card(g, 10, y, 300, 108, 16, 0);
    if (s->quota_gb > 0) snprintf(buf, sizeof(buf), "月度流量限额：%d GB", s->quota_gb);
    else snprintf(buf, sizeof(buf), "月度流量限额：不限额");
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 22, buf, th->txt_main, 255, ALIGN_LEFT);

    gfx_round_rect(g, 206, y + 9, 42, 26, 9, RGB(255, 255, 255), 26, RGB(255, 255, 255), 35);
    gfx_text_vcenter(g, FONT_NUM, 14, 227, y + 22, "-10G", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 202, y + 6, 48, 32, ACT_TRAF_QUOTA_STEP, -10);

    gfx_round_rect(g, 256, y + 9, 42, 26, 9, RGB(255, 255, 255), 26, RGB(255, 255, 255), 35);
    gfx_text_vcenter(g, FONT_NUM, 14, 277, y + 22, "+10G", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 252, y + 6, 48, 32, ACT_TRAF_QUOTA_STEP, 10);

    static const int q_pre[5] = { 0, 100, 200, 300, 500 };
    static const char *const q_lbl[5] = { "不限", "100G", "200G", "300G", "500G" };
    for (int i = 0; i < 5; i++) {
        int bx = 20 + i * 57;
        int on = (s->quota_gb == q_pre[i]);
        gfx_round_rect(g, bx, y + 54, 52, 30, 10,
                       on ? RGB(59, 130, 246) : RGB(255, 255, 255), on ? 230 : 22,
                       RGB(255, 255, 255), 32);
        gfx_text_vcenter(g, FONT_UI, 11, bx + 26, y + 69, q_lbl[i],
                         on ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
        gfx_hit_add(g, bx, y + 50, 52, 38, ACT_TRAF_QUOTA_PRESET, q_pre[i]);
    }
    y += 118;

    /* 3. Monthly Reset Day (1..31) & Warning Threshold % (Default 80%) */
    gfx_glass_card(g, 10, y, 300, 112, 16, 0);
    snprintf(buf, sizeof(buf), "月度结算日：每月 %d 日", rday);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 28, buf, th->txt_main, 255, ALIGN_LEFT);
    gfx_round_rect(g, 206, y + 14, 42, 28, 9, RGB(255, 255, 255), 26, RGB(255, 255, 255), 35);
    gfx_text_vcenter(g, FONT_NUM, 16, 227, y + 28, "-", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 202, y + 10, 48, 36, ACT_TRAF_DAY_STEP, -1);
    gfx_round_rect(g, 256, y + 14, 42, 28, 9, RGB(255, 255, 255), 26, RGB(255, 255, 255), 35);
    gfx_text_vcenter(g, FONT_NUM, 16, 277, y + 28, "+", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 252, y + 10, 48, 36, ACT_TRAF_DAY_STEP, 1);

    snprintf(buf, sizeof(buf), "预警阈值：%d%%", wpct);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 78, buf, warn_red ? th->bad : th->txt_main, 255, ALIGN_LEFT);
    gfx_round_rect(g, 206, y + 64, 42, 28, 9, RGB(255, 255, 255), 26, RGB(255, 255, 255), 35);
    gfx_text_vcenter(g, FONT_NUM, 14, 227, y + 78, "-5%", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 202, y + 60, 48, 36, ACT_TRAF_WARN_STEP, -5);
    gfx_round_rect(g, 256, y + 64, 42, 28, 9, RGB(255, 255, 255), 26, RGB(255, 255, 255), 35);
    gfx_text_vcenter(g, FONT_NUM, 14, 277, y + 78, "+5%", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 252, y + 60, 48, 36, ACT_TRAF_WARN_STEP, 5);

    return y + 126;
}

static int draw_sub_ipcheck(gfx_ctx_t *g, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    char buf[128];
    int y = 68;
    int busy = s->ipchk_loading && ms_before(now_ms, s->ipchk_pend_until);
    int dv4_busy = busy && !s->dv4_done;
    int dv6_busy = busy && !s->dv6_done;
    int direct_busy = dv4_busy || dv6_busy;

    /* Card 1: Direct Cellular WAN (Domestic myip.ipip.net Priority + ip.sb Fallback) */
    gfx_glass_card(g, 10, y, 300, 144, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 21, "蜂窝直连出口", RGB(52, 211, 153), 255, ALIGN_LEFT);
    if (direct_busy) {
        gfx_spinner(g, 248.0f, (float)(y + 21), 4.6f, 1.6f, now_ms, RGB(52, 211, 153));
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 21, "查询中", RGB(52, 211, 153), 235, ALIGN_RIGHT);
    }
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 48, "IPv4 地址", th->txt_muted, 235, ALIGN_LEFT);
    if (dv4_busy) {
        gfx_text_vcenter(g, FONT_UI, 13, 296, y + 48, "正在获取...", th->txt_sub, 240, ALIGN_RIGHT);
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 68, "正在检测蜂窝直连出口与归属地", th->txt_muted, 215, ALIGN_RIGHT);
    } else {
        gfx_text_vcenter(g, s->direct_v4[0] ? FONT_NUM : FONT_UI, s->direct_v4[0] ? 14 : 13, 296, y + 48,
                         s->direct_v4[0] ? s->direct_v4 : "未获取",
                         th->txt_main, 255, ALIGN_RIGHT);
        utf8_fit_px(buf, sizeof(buf), s->direct_v4_loc[0] ? s->direct_v4_loc : "运营商网络归属地", FONT_UI, 11, 274);
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 68, buf, th->txt_sub, 230, ALIGN_RIGHT);
    }

    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 98, "IPv6 地址", th->txt_muted, 235, ALIGN_LEFT);
    if (dv6_busy) {
        gfx_text_vcenter(g, FONT_UI, 13, 296, y + 98, "正在获取...", th->txt_sub, 240, ALIGN_RIGHT);
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 118, "正在检测 IPv6 直连状态", th->txt_muted, 215, ALIGN_RIGHT);
    } else {
        utf8_fit_px(buf, sizeof(buf), s->direct_v6[0] ? s->direct_v6 : "无 IPv6", s->direct_v6[0] ? FONT_NUM : FONT_UI, 12, 212);
        gfx_text_vcenter(g, s->direct_v6[0] ? FONT_NUM : FONT_UI, 12, 296, y + 98, buf, th->txt_main, 255, ALIGN_RIGHT);
        utf8_fit_px(buf, sizeof(buf), s->direct_v6_loc[0] ? s->direct_v6_loc : "--", FONT_UI, 11, 274);
        gfx_text_vcenter(g, FONT_UI, 11, 296, y + 118, buf, th->txt_sub, 230, ALIGN_RIGHT);
    }
    y += 152;

    /* Card 2: Local LAN Gateway & Baseband Interface Addresses */
    gfx_glass_card(g, 10, y, 300, 144, 16, 0);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 21, "本机网关与蜂窝接口", RGB(96, 165, 250), 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 48, "管理域名", th->txt_muted, 235, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_NUM, 14, 296, y + 48, "mwrt.me (192.168.0.1)", th->txt_main, 255, ALIGN_RIGHT);
    gfx_text_vcenter(g, FONT_UI, 11, 296, y + 68, "局域网 DNS 默认指向本机后台", th->txt_sub, 230, ALIGN_RIGHT);
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 98, "接口 IPv4", th->txt_muted, 235, ALIGN_LEFT);
    gfx_text_vcenter(g, s->wan_ipv4[0] ? FONT_NUM : FONT_UI, 13, 296, y + 98,
                     s->wan_ipv4[0] ? s->wan_ipv4 : "未分配", th->txt_main, 255, ALIGN_RIGHT);
    utf8_fit_px(buf, sizeof(buf), s->wan_ipv6[0] ? s->wan_ipv6 : "IPv6 未分配", FONT_NUM, 11, 274);
    gfx_text_vcenter(g, FONT_NUM, 11, 296, y + 118, buf, th->txt_sub, 230, ALIGN_RIGHT);
    y += 156;

    /* Prominent Full-Width Bottom Refresh Button (y=376, h=48) */
    gfx_round_rect(g, 10, y, 300, 48, 15,
                   busy ? RGB(51, 65, 85) : RGB(37, 99, 235),
                   busy ? 228 : 238,
                   busy ? RGB(96, 165, 250) : RGB(147, 197, 253),
                   busy ? 75 : 85);
    if (busy) {
        gfx_spinner(g, 100.0f, (float)(y + 24), 6.0f, 1.8f, now_ms, RGB(147, 197, 253));
        gfx_text_vcenter(g, FONT_UI, 14, 170, y + 24, "正在刷新出口 IP...", RGB(241, 245, 249), 255, ALIGN_CENTER);
    } else {
        gfx_text_vcenter(g, FONT_UI, 15, 160, y + 24, "刷新出口 IP", RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 8, y - 3, 304, 54, ACT_IPCHK_REFRESH, 0);
    }
    return y + 60;
}

static int draw_sub_latency(gfx_ctx_t *g, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    static const char *const names[LATENCY_ITEM_CNT] = {
        "小红书", "B站", "王者荣耀", "和平精英", "淘宝", "Apple"
    };
    static const gfx_col_t brand_cols[LATENCY_ITEM_CNT] = {
        RGB(251, 113, 133), /* 小红书 */
        RGB(56, 189, 248),  /* B站 */
        RGB(251, 191, 36),  /* 王者荣耀 */
        RGB(52, 211, 153),  /* 和平精英 */
        RGB(251, 146, 60),  /* 淘宝 */
        RGB(96, 165, 250),  /* Apple */
    };

    char buf[96], fit[96];
    int busy = s->lat_loading && ms_before(now_ms, s->lat_pend_until);
    int done_cnt = 0, ok_cnt = 0, sum_ms = 0;
    for (int i = 0; i < LATENCY_ITEM_CNT; i++) {
        if (s->lat_done[i]) {
            done_cnt++;
            if (s->lat_ms[i] > 0) {
                ok_cnt++;
                sum_ms += s->lat_ms[i];
            }
        }
    }
    int avg_ms = (ok_cnt > 0) ? ((sum_ms + ok_cnt / 2) / ok_cnt) : 0;

    /* 1. Top Overview Summary Banner (y=68, h=54) */
    int y = 68;
    gfx_glass_card(g, 10, y, 300, 54, 15, busy || ok_cnt == LATENCY_ITEM_CNT);

    const char *pill_txt = "待测";
    gfx_col_t   pill_col = th->txt_muted;
    if (busy) {
        snprintf(buf, sizeof(buf), "正在并发检测 (%d/6)...", done_cnt);
        pill_txt = "检测中";
        pill_col = RGB(96, 165, 250);
    } else if (ok_cnt > 0) {
        snprintf(buf, sizeof(buf), "连通 %d/6 · 平均 %d ms", ok_cnt, avg_ms);
        if (ok_cnt == LATENCY_ITEM_CNT && avg_ms <= 90) {
            pill_txt = "极佳";
            pill_col = th->ok;
        } else if (ok_cnt >= 4 && avg_ms <= 180) {
            pill_txt = "良好";
            pill_col = th->ok;
        } else {
            pill_txt = (ok_cnt == LATENCY_ITEM_CNT) ? "一般" : "部分连通";
            pill_col = th->warn;
        }
    } else if (done_cnt > 0) {
        snprintf(buf, sizeof(buf), "全部目标连接超时");
        pill_txt = "异常";
        pill_col = th->bad;
    } else {
        snprintf(buf, sizeof(buf), "点击下方按钮检测实时延迟");
    }

    int pw = gfx_text_width(FONT_UI, 10, pill_txt) + 18;
    gfx_round_rect(g, 298 - pw, y + 10, pw, 18, 9, pill_col, 42, pill_col, 72);
    gfx_text_vcenter(g, FONT_UI, 10, 298 - pw / 2, y + 19, pill_txt, pill_col, 255, ALIGN_CENTER);

    utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 13, 268 - pw);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 19, fit, th->txt_main, 255, ALIGN_LEFT);

    {
        if (s->airplane_mode && !s->rep_connected) {
            snprintf(buf, sizeof(buf), "飞行模式已开启 · 蜂窝网络已断开");
        } else if (s->rep_enabled && s->rep_connected) {
            snprintf(buf, sizeof(buf), "路径：无线中继直连 · 零流量 1-RTT");
        } else {
            snprintf(buf, sizeof(buf), "路径：蜂窝网络直连 · 零流量 1-RTT");
        }
        utf8_fit_px(fit, sizeof(fit), buf, FONT_UI, 11, 276);
        gfx_text_vcenter(g, FONT_UI, 11, 22, y + 39, fit, th->txt_muted, 235, ALIGN_LEFT);
    }
    y += 60;

    /* 2. 2x3 Bento Grid: Social/Video | Mobile Games | Overseas Services */
    for (int i = 0; i < LATENCY_ITEM_CNT; i++) {
        int col = i % 2;
        int row = i / 2;
        int cx = (col == 0) ? 10 : 164;
        int cy = y + row * 90;
        int cw = 146, ch = 84;
        int is_game = (i == 2 || i == 3);
        int item_done = s->lat_done[i];
        int item_busy = busy && !item_done;
        int ms = s->lat_ms[i];

        gfx_glass_card(g, cx, cy, cw, ch, 14, item_busy);
        gfx_disc(g, (float)(cx + 15), (float)(cy + 19), 3.6f, brand_cols[i], 245);
        gfx_text_vcenter(g, FONT_UI, 13, cx + 24, cy + 19, names[i], th->txt_main, 255, ALIGN_LEFT);

        gfx_col_t q_col = th->txt_muted;
        const char *q_lbl = "待测";
        int bar_pct = 0;

        if (item_busy) {
            gfx_spinner(g, (float)(cx + cw - 16), (float)(cy + 19), 4.6f, 1.5f, now_ms, RGB(96, 165, 250));
            gfx_text_vcenter(g, FONT_UI, 12, cx + 12, cy + 49, "检测中...", RGB(118, 182, 255), 240, ALIGN_LEFT);
        } else if (item_done && ms > 0) {
            int fast_th = is_game ? 50 : 80;
            int good_th = is_game ? 95 : 160;
            int warn_th = is_game ? 160 : 280;
            if (ms <= fast_th) {
                q_col = th->ok;
                q_lbl = "极速";
            } else if (ms <= good_th) {
                q_col = th->is_light ? RGB(5, 150, 105) : RGB(52, 211, 153);
                q_lbl = "流畅";
            } else if (ms <= warn_th) {
                q_col = th->warn;
                q_lbl = "一般";
            } else {
                q_col = th->bad;
                q_lbl = is_game ? "跳ping" : "较慢";
            }
            gfx_text_vcenter(g, FONT_UI, 10, cx + cw - 12, cy + 19, q_lbl, q_col, 245, ALIGN_RIGHT);

            char ms_s[16];
            snprintf(ms_s, sizeof(ms_s), "%d", ms);
            gfx_val_unit(g, cx + 12, cy + 57, ms_s, 22, q_col, 3, "ms", 11, th->txt_muted, ALIGN_LEFT);

            if (ms <= 25) bar_pct = 100;
            else if (ms >= 320) bar_pct = 16;
            else bar_pct = 100 - ((ms - 25) * 84) / 295;
        } else if (item_done) {
            q_col = th->bad;
            gfx_text_vcenter(g, FONT_UI, 10, cx + cw - 12, cy + 19, "不可达", th->bad, 245, ALIGN_RIGHT);
            gfx_text_vcenter(g, FONT_UI, 14, cx + 12, cy + 49, "连接超时", th->bad, 245, ALIGN_LEFT);
            bar_pct = 100;
        } else {
            gfx_text_vcenter(g, FONT_UI, 10, cx + cw - 12, cy + 19, q_lbl, th->txt_muted, 210, ALIGN_RIGHT);
            gfx_text_vcenter(g, FONT_NUM, 20, cx + 12, cy + 49, "--", th->txt_muted, 195, ALIGN_LEFT);
        }

        gfx_bar(g, cx + 12, cy + 71, cw - 24, 4, bar_pct,
                (item_done && ms <= 0) ? th->bad : q_col,
                th->is_light ? RGB(15, 23, 42) : RGB(255, 255, 255),
                th->is_light ? 20 : 26);

        if (!busy)
            gfx_hit_add(g, cx, cy, cw, ch, ACT_LATENCY_REFRESH, 0);
    }
    y += 274;

    /* 3. Bottom Full-Width Re-Test Action Button (y=402, h=46) */
    gfx_round_rect(g, 10, y, 300, 46, 15,
                   busy ? RGB(51, 65, 85) : RGB(37, 99, 235),
                   busy ? 228 : 238,
                   busy ? RGB(96, 165, 250) : RGB(147, 197, 253),
                   busy ? 75 : 85);
    if (busy) {
        gfx_spinner(g, 100.0f, (float)(y + 23), 5.8f, 1.8f, now_ms, RGB(147, 197, 253));
        gfx_text_vcenter(g, FONT_UI, 14, 170, y + 23, "正在检测网络延迟...", RGB(241, 245, 249), 255, ALIGN_CENTER);
    } else {
        gfx_text_vcenter(g, FONT_UI, 15, 160, y + 23, "重新检测延迟", RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 8, y - 3, 304, 52, ACT_LATENCY_REFRESH, 0);
    }
    return y + 56;
}

static int draw_sub_bark(gfx_ctx_t *g, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    int y = 68;
    int testing = ms_before(now_ms, s->bark_test_pend_until);

    gfx_glass_card(g, 10, y, 300, 158, 16, s->bark_enabled);
    const char *k[5] = {
        "推送服务状态",
        "启用推送通道",
        "通知分组标识",
        "最近推送时间",
        "最近推送结果"
    };
    char v[5][48];
    snprintf(v[0], sizeof(v[0]), "%s", s->bark_enabled ? "已启用" : "未启用");
    snprintf(v[1], sizeof(v[1]), "%s",
             s->bark_configured ? (s->bark_channels[0] ? s->bark_channels : "已配置") : "未配置（请在网页后台设置）");
    snprintf(v[2], sizeof(v[2]), "%s", s->bark_group[0] ? s->bark_group : "U60Pro");
    snprintf(v[3], sizeof(v[3]), "%s", s->bark_last_time[0] ? s->bark_last_time : "暂无记录");
    if (!s->bark_last_time[0])
        snprintf(v[4], sizeof(v[4]), "等待新消息或测试通知");
    else if (s->bark_last_ok)
        snprintf(v[4], sizeof(v[4]), "发送成功 (%s)", s->bark_last_sender[0] ? s->bark_last_sender : "推送");
    else
        snprintf(v[4], sizeof(v[4]), "发送失败");

    for (int i = 0; i < 5; i++) {
        int ry = y + 21 + i * 29;
        gfx_col_t vc = th->txt_main;
        if (i == 0) vc = s->bark_enabled ? th->ok : th->txt_muted;
        else if (i == 4 && s->bark_last_time[0]) vc = s->bark_last_ok ? th->ok : th->bad;
        gfx_text_vcenter(g, FONT_UI, 12, 22, ry, k[i], th->txt_muted, 235, ALIGN_LEFT);
        gfx_text_vcenter(g, (i == 3 && s->bark_last_time[0]) ? FONT_NUM : FONT_UI,
                         12, 296, ry, v[i], vc, 255, ALIGN_RIGHT);
    }
    y += 168;

    /* Grouped Unread Auto-Clear Switches Card (h=128) */
    gfx_glass_card(g, 10, y, 300, 128, 16, 0);

    gfx_text_vcenter(g, FONT_UI, 14, 22, y + 22, "短信转发后自动已读", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 44, "消息推送成功后本机不再显示未读", th->txt_muted, 235, ALIGN_LEFT);
    gfx_ios_switch(g, 258, y + 21, 38, 22, s->bark_auto_read_sms);
    gfx_hit_add(g, 10, y, 300, 64, ACT_BARK_TOGGLE_SMS_READ, 0);

    gfx_fill_rect(g, 22, y + 64, 276, 1,
                  th->is_light ? RGB(15, 23, 42) : RGB(255, 255, 255),
                  th->is_light ? 16 : 22);

    gfx_text_vcenter(g, FONT_UI, 14, 22, y + 86, "未接来电转发后自动已读", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 108, "消息推送成功后本机不再提示未读", th->txt_muted, 235, ALIGN_LEFT);
    gfx_ios_switch(g, 258, y + 85, 38, 22, s->bark_auto_read_mc);
    gfx_hit_add(g, 10, y + 64, 300, 64, ACT_BARK_TOGGLE_MC_READ, 0);

    y += 142;

    gfx_round_rect(g, 20, y, 280, 40, 14,
                   testing ? RGB(71, 85, 105) : RGB(59, 130, 246), 230, RGB(255, 255, 255), 40);
    gfx_text_vcenter(g, FONT_UI, 13, 160, y + 20,
                     testing ? "正在发送测试通知..." : "发送测试通知",
                     RGB(255, 255, 255), 255, ALIGN_CENTER);
    if (!testing)
        gfx_hit_add(g, 18, y - 2, 284, 44, ACT_BARK_TEST, 0);
    return y + 54;
}

static int get_sms_items_view(const u60_state_t *s, u60_sms_t *fallback_out, const u60_sms_t **list_out)
{
    if (s->sms_n > 0) {
        *list_out = s->sms;
        return s->sms_n;
    }
    if (s->sms_total > 0 && s->sms_latest_text[0]) {
        memset(fallback_out, 0, sizeof(*fallback_out));
        snprintf(fallback_out->id, sizeof(fallback_out->id), "0");
        snprintf(fallback_out->sender, sizeof(fallback_out->sender), "%s",
                 s->sms_latest_sender[0] ? s->sms_latest_sender : "收件箱");
        snprintf(fallback_out->time, sizeof(fallback_out->time), "%s", s->sms_latest_time);
        snprintf(fallback_out->text, sizeof(fallback_out->text), "%s", s->sms_latest_text);
        *list_out = fallback_out;
        return 1;
    }
    *list_out = s->sms;
    return 0;
}

static int draw_sub_sms(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv, const gfx_theme_t *th)
{
    int y = 72;
    u60_sms_t fallback_sms;
    const u60_sms_t *list = NULL;
    int count = get_sms_items_view(s, &fallback_sms, &list);

    if (count == 0) {
        gfx_glass_card(g, 10, y, 300, 74, 16, 0);
        gfx_text_vcenter(g, FONT_UI, 13, 160, y + 37, "收件箱暂无短信", th->txt_sub, 240, ALIGN_CENTER);
        return y + 86;
    }

    for (int i = 0; i < count; i++) {
        const u60_sms_t *m = &list[i];
        int unread = !is_sms_read(nv, m);
        int card_h = 68;

        gfx_glass_card(g, 10, y, 300, card_h, 14, unread);
        gfx_hit_add(g, 10, y, 300, card_h, ACT_SMS_OPEN, i);

        int lx = 22;
        if (unread) {
            gfx_disc(g, 20.0f, (float)(y + 21), 4.0f, RGB(10, 132, 255), 255);
            lx = 31;
        }

        char tbuf[24];
        fmt_notif_time(tbuf, sizeof(tbuf), m->time, NULL);
        int tw_t = gfx_text_vcenter(g, FONT_UI, 11, 282, y + 21, tbuf, th->txt_muted, 230, ALIGN_RIGHT);
        gfx_chevron_right(g, 293.0f, (float)(y + 34), 3.4f, th->txt_muted, 205);

        char sdr[40];
        int max_sdr_px = 268 - lx - tw_t - 8;
        if (max_sdr_px < 64) max_sdr_px = 64;
        utf8_fit_px(sdr, sizeof(sdr), m->sender[0] ? m->sender : "未知号码", FONT_UI, 13, max_sdr_px);
        gfx_text_vcenter(g, FONT_UI, 13, lx, y + 21, sdr,
                         unread ? th->txt_main : th->txt_sub, 255, ALIGN_LEFT);

        char flat[196], snip[140];
        const char *raw = m->text[0] ? m->text : "(空短信)";
        size_t fi = 0;
        for (size_t k = 0; raw[k] && fi + 1 < sizeof(flat); k++) {
            char ch = raw[k];
            if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
            if (ch == ' ' && fi > 0 && flat[fi - 1] == ' ') continue;
            flat[fi++] = ch;
        }
        flat[fi] = '\0';
        utf8_fit_px(snip, sizeof(snip), flat[0] ? flat : "(空短信)", FONT_UI, 12, 278 - lx);
        gfx_text_vcenter(g, FONT_UI, 12, lx, y + 46, snip,
                         unread ? th->txt_main : th->txt_muted, unread ? 248 : 225, ALIGN_LEFT);

        y += card_h + 8;
    }
    return y + 12;
}

static int draw_sub_sms_detail(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv, const gfx_theme_t *th)
{
    int y = 72;
    u60_sms_t fallback_sms;
    const u60_sms_t *list = NULL;
    int count = get_sms_items_view(s, &fallback_sms, &list);

    if (count == 0) {
        gfx_glass_card(g, 10, y, 300, 74, 16, 0);
        gfx_text_vcenter(g, FONT_UI, 13, 160, y + 37, "未找到该条短信", th->txt_sub, 240, ALIGN_CENTER);
        return y + 86;
    }

    int idx = nv->sms_sel_idx;
    if (idx < 0 || idx >= count) idx = 0;
    const u60_sms_t *m = &list[idx];

    /* Sender & Timestamp Header Card */
    int hdr_h = m->code[0] ? 86 : 58;
    gfx_glass_card(g, 10, y, 300, hdr_h, 16, m->code[0] != 0);
    gfx_icon_badge(g, 22, y + 15, 28, RGB(139, 92, 246), ICON_BELL);

    char sdr[48];
    utf8_fit_px(sdr, sizeof(sdr), m->sender[0] ? m->sender : "未知号码", FONT_UI, 15, 232);
    gfx_text_vcenter(g, FONT_UI, 15, 58, y + 20, sdr, th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_NUM, 11, 58, y + 40,
                     m->time[0] ? m->time : "--", th->txt_muted, 235, ALIGN_LEFT);

    if (m->code[0]) {
        char cb[40];
        snprintf(cb, sizeof(cb), "验证码  %s", m->code);
        gfx_pill(g, 22, y + 54, cb, RGB(191, 219, 254), RGB(59, 130, 246), 85);
    }
    y += hdr_h + 10;

    /* Full Un-Truncated Multi-Line Body Card (supports up to 96 wrapped lines with touch scrolling) */
    static char wlines[96][128];
    int nl = utf8_wrap_lines(m->text[0] ? m->text : "(空短信)", FONT_UI, 13, 274, wlines, 96);
    if (nl < 1) {
        snprintf(wlines[0], sizeof(wlines[0]), "(空短信)");
        nl = 1;
    }

    int body_h = 26 + nl * 21;
    if (body_h < 68) body_h = 68;
    gfx_glass_card(g, 10, y, 300, body_h, 16, 0);
    for (int ln = 0; ln < nl; ln++) {
        gfx_text_vcenter(g, FONT_UI, 13, 22, y + 22 + ln * 21, wlines[ln], th->txt_main, 252, ALIGN_LEFT);
    }
    return y + body_h + 18;
}

static int draw_sub_charts(gfx_ctx_t *g, const u60_state_t *s, const gfx_theme_t *th)
{
    char buf[96];
    int y = 72;
    gfx_glass_card(g, 10, y, 300, 112, 16, 0);
    snprintf(buf, sizeof(buf), "CPU 负载  %d%%", s->cpu_pct);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 22, buf, th->txt_main, 255, ALIGN_LEFT);
    gfx_sparkline(g, 22, y + 40, 276, 56, s->cpu_hist, HIST_LEN, 100, RGB(96, 165, 250), 65, 1);
    y += 122;

    gfx_glass_card(g, 10, y, 300, 112, 16, 0);
    snprintf(buf, sizeof(buf), "温度监控  CPU %d°C · 基带 %d°C · 电池 %d°C", s->temp_cpu, s->temp_mdm, s->temp_bat);
    gfx_text_vcenter(g, FONT_UI, 12, 22, y + 22, buf, th->txt_main, 255, ALIGN_LEFT);
    gfx_sparkline(g, 22, y + 40, 276, 56, s->temp_hist, HIST_LEN, 90, RGB(245, 184, 65), 65, 1);
    y += 122;

    gfx_glass_card(g, 10, y, 300, 68, 16, 0);
    snprintf(buf, sizeof(buf), "可用内存 %d MB / 总计 %d MB", s->mem_avail_mb, s->mem_total_mb);
    gfx_text_vcenter(g, FONT_UI, 13, 22, y + 24, buf, th->txt_main, 255, ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "Mwrt 25.12.7 · 内核 %s", s->kernel[0] ? s->kernel : "5.15.194");
    gfx_text_vcenter(g, FONT_UI, 11, 22, y + 46, buf, th->txt_muted, 230, ALIGN_LEFT);
    return y + 80;
}

static int draw_sub_voice_log(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv, const gfx_theme_t *th)
{
    char hm[16], buf[96], rtag[24], nfit[44], kbuf[NOTIF_KEY_CAP];
    fmt_clock(hm, sizeof(hm), NULL, 0);
    int y = 72;

    /* Section 1: Voicemail Recordings */
    snprintf(buf, sizeof(buf), s->voice_vm_unread > 0
             ? "语音留言 · 未读 %d / 共 %d 条" : "语音留言 · 共 %d 条",
             s->voice_vm_unread > 0 ? s->voice_vm_unread : s->vm_n, s->vm_n);
    gfx_text_vcenter(g, FONT_UI, 12, 16, y + 8, buf, th->txt_muted, 240, ALIGN_LEFT);
    y += 22;

    if (s->vm_n == 0) {
        gfx_glass_card(g, 10, y, 300, 58, 14, 0);
        gfx_text_vcenter(g, FONT_UI, 13, 160, y + 21, "暂无语音留言录音", th->txt_sub, 240, ALIGN_CENTER);
        gfx_text_vcenter(g, FONT_UI, 11, 160, y + 41, "来电未接或手动转留言的录音将显示在此处", th->txt_muted, 220, ALIGN_CENTER);
        y += 68;
    } else {
        for (int i = 0; i < s->vm_n; i++) {
            const u60_voicemail_t *vm = &s->vms[i];
            int unread = !vm->read;
            gfx_glass_card(g, 10, y, 300, 66, 14, unread);
            gfx_icon_badge(g, 18, y + 18, 30,
                           unread ? RGB(124, 58, 237) : RGB(71, 85, 105), ICON_VOICEMAIL);
            if (unread)
                gfx_disc(g, 48.0f, (float)(y + 19), 3.6f, RGB(239, 68, 68), 255);

            fmt_notif_time(rtag, sizeof(rtag), vm->time, hm);
            int tw_r = gfx_text_vcenter(g, FONT_UI, 11, 296, y + 21, rtag, th->txt_muted, 240, ALIGN_RIGHT);
            utf8_fit_px(nfit, sizeof(nfit), vm->number[0] ? vm->number : "未知号码", FONT_UI, 14, 224 - tw_r);
            gfx_text_vcenter(g, FONT_UI, 14, 56, y + 21, nfit, th->txt_main, 255, ALIGN_LEFT);

            int dur = vm->duration_sec > 0 ? vm->duration_sec : 1;
            if (dur >= 60)
                snprintf(buf, sizeof(buf), "时长 %02d:%02d · 请前往网页端收听", dur / 60, dur % 60);
            else
                snprintf(buf, sizeof(buf), "时长 %d 秒 · 请前往网页端收听", dur);

            if (unread) {
                int bw = gfx_text_vcenter(g, FONT_UI, 11, 296, y + 45, "标为已读", RGB(167, 139, 250), 255, ALIGN_RIGHT);
                utf8_fit_px(nfit, sizeof(nfit), buf, FONT_UI, 11, 228 - bw);
                gfx_text_vcenter(g, FONT_UI, 11, 56, y + 45, nfit, th->txt_sub, 242, ALIGN_LEFT);
                gfx_hit_add(g, 10, y, 300, 66, ACT_VOICE_VM_READ, i);
            } else {
                int bw = gfx_text_vcenter(g, FONT_UI, 11, 296, y + 45, "已读", th->txt_muted, 200, ALIGN_RIGHT);
                utf8_fit_px(nfit, sizeof(nfit), buf, FONT_UI, 11, 228 - bw);
                gfx_text_vcenter(g, FONT_UI, 11, 56, y + 45, nfit, th->txt_muted, 225, ALIGN_LEFT);
            }
            y += 74;
        }
        y += 4;
    }

    /* Section 2: Recent Call History */
    snprintf(buf, sizeof(buf), "最近通话记录 · 共 %d 条", s->call_hist_n);
    gfx_text_vcenter(g, FONT_UI, 12, 16, y + 8, buf, th->txt_muted, 240, ALIGN_LEFT);
    y += 22;

    if (s->call_hist_n == 0) {
        gfx_glass_card(g, 10, y, 300, 52, 14, 0);
        gfx_text_vcenter(g, FONT_UI, 13, 160, y + 26, "暂无通话记录", th->txt_sub, 235, ALIGN_CENTER);
        y += 64;
    } else {
        for (int i = 0; i < s->call_hist_n; i++) {
            const u60_call_hist_t *ch = &s->call_hist[i];
            int is_mc = (ch->missed && !ch->voicemail);
            int is_vm = ch->voicemail ? 1 : 0;
            int is_out = (!strcmp(ch->dir, "out"));
            int mc_unread = 0;
            if (is_mc) {
                make_mcall_key(ch, kbuf, sizeof(kbuf));
                mc_unread = !(i == 0 && is_mc_bark_inflight(s)) && !is_notif_dismissed(nv, kbuf);
            }

            gfx_glass_card(g, 10, y, 300, 58, 14, mc_unread);
            if (is_mc) {
                gfx_icon_badge(g, 18, y + 15, 28, RGB(239, 68, 68), ICON_MISSED_CALL);
            } else if (is_vm) {
                gfx_icon_badge(g, 18, y + 15, 28, RGB(124, 58, 237), ICON_VOICEMAIL);
            } else {
                gfx_round_rect(g, 18, y + 15, 28, 28, 8,
                               is_out ? RGB(59, 130, 246) : RGB(16, 185, 129), 215, 0, 0);
                gfx_icon_phone(g, 32, y + 29, RGB(255, 255, 255));
            }

            fmt_notif_time(rtag, sizeof(rtag), ch->time, hm);
            int tw_r = gfx_text_vcenter(g, FONT_UI, 11, 296, y + 19, rtag, th->txt_muted, 235, ALIGN_RIGHT);
            utf8_fit_px(nfit, sizeof(nfit), ch->number[0] ? ch->number : "未知号码", FONT_UI, 13, 226 - tw_r);
            gfx_text_vcenter(g, FONT_UI, 13, 54, y + 19, nfit,
                             is_mc ? RGB(248, 113, 113) : th->txt_main, 255, ALIGN_LEFT);

            const char *rat_lbl = ch->rat[0] ? ch->rat : "语音";
            int dur = ch->duration_sec >= 0 ? ch->duration_sec : 0;
            if (is_mc) {
                snprintf(buf, sizeof(buf), "%s · 未接来电", rat_lbl);
            } else if (is_vm) {
                snprintf(buf, sizeof(buf), "%s · 已转语音留言 (%02d:%02d)", rat_lbl, dur / 60, dur % 60);
            } else if (is_out) {
                if (dur > 0)
                    snprintf(buf, sizeof(buf), "%s · 呼出通话 %02d:%02d", rat_lbl, dur / 60, dur % 60);
                else
                    snprintf(buf, sizeof(buf), "%s · 呼出未接通", rat_lbl);
            } else {
                snprintf(buf, sizeof(buf), "%s · 呼入通话 %02d:%02d", rat_lbl, dur / 60, dur % 60);
            }
            gfx_text_vcenter(g, FONT_UI, 11, 54, y + 40, buf, th->txt_muted, 235, ALIGN_LEFT);
            y += 66;
        }
    }
    return y + 10;
}

static void draw_subpage(gfx_ctx_t *g, ui_nav_t *nv, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    const char *title = "详情";
    const char *rtag = NULL;
    int ract = 0;

    switch (nv->subpage) {
    case SUB_SCREEN:    title = "屏幕与外观"; break;
    case SUB_NBR:       title = "邻区信号监测"; break;
    case SUB_BANDLOCK:  title = "频段锁定"; break;
    case SUB_NETMODE:   title = "网络设置"; break;
    case SUB_NETCTL:    title = "网络控制"; break;
    case SUB_WIFI_CFG:  title = "功率与国家地区"; break;
    case SUB_WIFI_CHAN:
        title = "信道探测";
        if (!s->chprobe_scanning && !ms_before(now_ms, s->chprobe_pend_until)) {
            rtag = "重扫";
            ract = ACT_CHPROBE_SCAN;
        }
        break;
    case SUB_BATTERY:   title = "电池与供电管理"; break;
    case SUB_CARRIERS:  title = "基带与载波信息"; break;
    case SUB_CLIENTS:   title = "接入终端列表"; break;
    case SUB_SPEEDTEST: title = "网速测速"; break;
    case SUB_SMS:
        title = "短信收件箱";
        if (count_unread_sms(s, nv) > 0) {
            rtag = "全部已读";
            ract = ACT_SMS_READ_ALL;
        }
        break;
    case SUB_SMS_DETAIL: {
        title = "短信详情";
        u60_sms_t fb_sms;
        const u60_sms_t *slist = NULL;
        int scnt = get_sms_items_view(s, &fb_sms, &slist);
        if (scnt > 0) {
            int sidx = (nv->sms_sel_idx >= 0 && nv->sms_sel_idx < scnt) ? nv->sms_sel_idx : 0;
            rtag = is_sms_read(nv, &slist[sidx]) ? "标为未读" : "标为已读";
            ract = ACT_SMS_TOGGLE_READ;
        }
        break;
    }
    case SUB_CHARTS:    title = "系统状态监控"; break;
    case SUB_TRAFFIC:   title = "流量统计与限额"; break;
    case SUB_IPCHECK:   title = "出口 IP 查询"; break;
    case SUB_LATENCY:
        title = "网络延迟检测";
        if (!(s->lat_loading && ms_before(now_ms, s->lat_pend_until))) {
            rtag = "重测";
            ract = ACT_LATENCY_REFRESH;
        }
        break;
    case SUB_BARK:      title = "消息推送"; break;
    case SUB_TOOLS:     title = "应用"; break;
    case SUB_SETTINGS:  title = "设置"; break;
    case SUB_VOICE_LOG:
        title = "通话与留言";
        if (s->voice_vm_unread > 0 || count_active_missed_calls(s, nv) > 0) {
            rtag = "全部已读";
            ract = ACT_VOICE_CLEAR_BADGES;
        }
        break;
    }

    gfx_set_clip(g, 0, 66, GFX_W, GFX_H - 66);
    gfx_set_offset(g, 0, -nv->scroll_y);

    int end_y = 72;
    switch (nv->subpage) {
    case SUB_SCREEN:    end_y = draw_sub_screen(g, s, th); break;
    case SUB_NBR:       end_y = draw_sub_nbr(g, s, nv, now_ms, th); break;
    case SUB_BANDLOCK:  end_y = draw_sub_bandlock(g, s, nv, now_ms, th); break;
    case SUB_NETMODE:   end_y = draw_sub_netmode(g, s, nv, now_ms, th); break;
    case SUB_NETCTL:    end_y = draw_sub_netctl(g, s, now_ms, th); break;
    case SUB_WIFI_CFG:  end_y = draw_sub_wifi_cfg(g, s, now_ms, th); break;
    case SUB_WIFI_CHAN: end_y = draw_sub_wifi_chan(g, s, nv, now_ms, th); break;
    case SUB_BATTERY:   end_y = draw_sub_battery(g, s, th); break;
    case SUB_CARRIERS:  end_y = draw_sub_carriers(g, s, th); break;
    case SUB_CLIENTS:   end_y = draw_sub_clients(g, s, th); break;
    case SUB_SPEEDTEST: end_y = draw_sub_speedtest(g, s, now_ms, th); break;
    case SUB_SMS:        end_y = draw_sub_sms(g, s, nv, th); break;
    case SUB_SMS_DETAIL: end_y = draw_sub_sms_detail(g, s, nv, th); break;
    case SUB_CHARTS:     end_y = draw_sub_charts(g, s, th); break;
    case SUB_TRAFFIC:    end_y = draw_sub_traffic(g, s, th); break;
    case SUB_IPCHECK:    end_y = draw_sub_ipcheck(g, s, now_ms, th); break;
    case SUB_LATENCY:    end_y = draw_sub_latency(g, s, now_ms, th); break;
    case SUB_BARK:       end_y = draw_sub_bark(g, s, now_ms, th); break;
    case SUB_TOOLS:      end_y = draw_sub_tools(g, s, nv, now_ms, th); break;
    case SUB_SETTINGS:   end_y = draw_sub_settings(g, s, th); break;
    case SUB_VOICE_LOG:  end_y = draw_sub_voice_log(g, s, nv, th); break;
    }

    int max_sc = end_y - (GFX_H - 8);
    if (max_sc < 0) max_sc = 0;
    nv->max_scroll_y = max_sc;
    if (nv->scroll_y > max_sc) nv->scroll_y = max_sc;

    gfx_set_offset(g, 0, 0);
    gfx_reset_clip(g);
    draw_sub_header(g, title, rtag, ract, th);
}

/* ============================================================================
 * PIN LOCKSCREEN, FULL-SCREEN QR MODAL & POWER SHEET
 * ============================================================================ */
static void draw_lock_screen(gfx_ctx_t *g, const ui_nav_t *nv, const gfx_theme_t *th)
{
    const char *hdr = nv->pin_edit ? "输入新的 4 位锁屏密码" :
                      (nv->pin_err ? "密码错误，请重试" :
                      (nv->has_cover_target ? "输入密码以打开通知" : "输入 4 位锁屏密码"));
    gfx_text_vcenter(g, FONT_UI, 17, 160, 64, hdr,
                     (!nv->pin_edit && nv->pin_err) ? th->bad : th->txt_main, 255, ALIGN_CENTER);

    int plen = (int)strlen(nv->pin_buf);
    for (int i = 0; i < 4; i++) {
        float cx = 115.0f + (float)i * 30.0f;
        if (i < plen) gfx_disc(g, cx, 102.0f, 6.0f, th->txt_main, 255);
        else gfx_ring_arc(g, cx, 102.0f, 6.5f, 1.5f, 0.0f, 360.0f, th->txt_sub, 160);
    }

    for (int idx = 0; idx < 12; idx++) {
        if (idx == 9 && !nv->pin_edit) continue;
        int col = idx % 3, row = idx / 3;
        int bx = 42 + col * 84, by = 140 + row * 74;
        gfx_glass_card(g, bx, by, 68, 58, 29, 0);
        if (idx == 9) {
            gfx_text_vcenter(g, FONT_UI, 13, bx + 34, by + 29, "取消", th->txt_sub, 255, ALIGN_CENTER);
            gfx_hit_add(g, bx, by, 68, 58, ACT_PIN_CANCEL, 0);
        } else if (idx == 11) {
            gfx_icon_backspace(g, (float)(bx + 34), (float)(by + 29),
                               plen > 0 ? th->txt_main : th->txt_sub, plen > 0 ? 250 : 195);
            gfx_hit_add(g, bx, by, 68, 58, ACT_PIN_DEL, 0);
        } else {
            int d = (idx == 10) ? 0 : (idx + 1);
            char ds[4];
            snprintf(ds, sizeof(ds), "%d", d);
            gfx_text_vcenter(g, FONT_NUM, 24, bx + 34, by + 29, ds, th->txt_main, 255, ALIGN_CENTER);
            gfx_hit_add(g, bx, by, 68, 58, ACT_PIN_DIGIT, d);
        }
    }
}

static void draw_qr_modal(gfx_ctx_t *g, const u60_state_t *s, const ui_nav_t *nv, const gfx_theme_t *th)
{
    char qr_str[160];
    int btab = nv->wifi_band_tab;
    int eb[3];
    get_enabled_wifi_bands(s, eb, &btab);
    state_wifi_band_qr(s, btab, qr_str, sizeof(qr_str));

    gfx_set_offset(g, 0, 0);
    gfx_reset_clip(g);
    gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(4, 6, 12), 215);
    gfx_glass_card(g, 20, 68, 280, 344, 22, 1);
    const char *ssid = s->wf_ssid[btab][0] ? s->wf_ssid[btab] : s->primary_ssid;
    gfx_text_vcenter(g, FONT_UI, 17, 160, 100, ssid, th->txt_main, 255, ALIGN_CENTER);
    gfx_qr(g, 52, 124, 216, qr_str);
    gfx_text_vcenter(g, FONT_UI, 12, 160, 368, "使用相机扫码连接 · 点击空白处关闭", th->txt_sub, 240, ALIGN_CENTER);
    gfx_hit_clear(g);
    gfx_hit_add(g, 0, 0, GFX_W, GFX_H, ACT_CLOSE_MODAL, 0);
}

static void draw_apn_kb_modal(gfx_ctx_t *g, const ui_nav_t *nv, uint32_t now_ms, const gfx_theme_t *th)
{
    gfx_set_offset(g, 0, 0);
    gfx_reset_clip(g);
    gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(4, 6, 14), 225);
    gfx_hit_clear(g);
    gfx_hit_add(g, 0, 0, GFX_W, GFX_H, ACT_APN_KB_CANCEL, 0);

    gfx_glass_card(g, 4, 34, 312, 412, 20, 0);
    gfx_hit_add(g, 4, 34, 312, 412, ACT_NONE, 0);

    gfx_text_vcenter(g, FONT_UI, 15, 16, 54, "自定义 APN 接入点", th->txt_main, 255, ALIGN_LEFT);
    gfx_text_vcenter(g, FONT_UI, 11, 304, 54, "留空保存即自动默认", th->txt_muted, 225, ALIGN_RIGHT);

    /* Input Display Box */
    gfx_round_rect(g, 12, 70, 296, 36, 10, RGB(8, 12, 22), th->is_light ? 32 : 175, RGB(96, 165, 250), 125);
    if (nv->apn_edit_buf[0]) {
        char fit[64];
        utf8_fit_px(fit, sizeof(fit), nv->apn_edit_buf, FONT_UI, 15, 232);
        int tw = gfx_text_vcenter(g, FONT_UI, 15, 22, 88, fit, th->txt_main, 255, ALIGN_LEFT);
        if (((now_ms / 500u) & 1u) == 0u)
            gfx_fill_rect(g, 24 + tw, 79, 2, 18, RGB(96, 165, 250), 245);
        gfx_round_rect(g, 260, 76, 40, 24, 8, RGB(255, 255, 255), 28, 0, 0);
        gfx_text_vcenter(g, FONT_UI, 11, 280, 88, "清空", th->txt_sub, 245, ALIGN_CENTER);
        gfx_hit_add(g, 256, 72, 48, 32, ACT_APN_KB_CLR, 0);
    } else {
        gfx_text_vcenter(g, FONT_UI, 13, 22, 88, "请输入 APN（如 cmnet / internet）", th->txt_muted, 210, ALIGN_LEFT);
        if (((now_ms / 500u) & 1u) == 0u)
            gfx_fill_rect(g, 20, 79, 2, 18, RGB(96, 165, 250), 245);
    }

    /* Quick Suffix / Token Bar */
    static const char *const q_toks[5] = { ".net", ".com", "internet", "iot", "_" };
    for (int i = 0; i < 5; i++) {
        int qx = 10 + i * 61;
        gfx_round_rect(g, qx, 114, 57, 24, 8, RGB(59, 130, 246), 45, RGB(96, 165, 250), 65);
        gfx_text_vcenter(g, FONT_UI, 11, qx + 28, 126, q_toks[i], RGB(147, 197, 253), 255, ALIGN_CENTER);
        gfx_hit_add(g, qx, 112, 57, 28, ACT_APN_KB_QUICK, i);
    }

    /* 4 Keyboard Rows (10 keys per row on rows 0..2, Shift + 7 keys + '-' + Backspace on row 3) */
    static const char *const rows_lo[3] = { "1234567890", "qwertyuiop", "asdfghjkl." };
    static const char *const rows_hi[3] = { "1234567890", "QWERTYUIOP", "ASDFGHJKL." };
    const char *const *rk = nv->apn_kb_upper ? rows_hi : rows_lo;

    for (int r = 0; r < 3; r++) {
        int ky = 146 + r * 44;
        for (int c = 0; c < 10; c++) {
            int kx = 7 + c * 31;
            char ch = rk[r][c];
            char ks[4] = { ch, 0, 0, 0 };
            gfx_round_rect(g, kx, ky, 28, 38, 8, RGB(255, 255, 255), 30, RGB(255, 255, 255), 38);
            gfx_text_vcenter(g, (r == 0) ? FONT_NUM : FONT_UI, 15, kx + 14, ky + 19, ks, th->txt_main, 255, ALIGN_CENTER);
            gfx_hit_add(g, kx - 1, ky - 2, 30, 42, ACT_APN_KB_CHAR, (unsigned char)ch);
        }
    }

    /* Row 3: [Aa] + z x c v b n m - + [⌫] */
    int r3y = 278;
    gfx_round_rect(g, 7, r3y, 36, 38, 8,
                   nv->apn_kb_upper ? RGB(59, 130, 246) : RGB(255, 255, 255),
                   nv->apn_kb_upper ? 220 : 30, RGB(255, 255, 255), 38);
    gfx_text_vcenter(g, FONT_UI, 12, 25, r3y + 19, "Aa",
                     nv->apn_kb_upper ? RGB(255, 255, 255) : th->txt_sub, 255, ALIGN_CENTER);
    gfx_hit_add(g, 6, r3y - 2, 38, 42, ACT_APN_KB_CASE, 0);

    const char *r3_chars = nv->apn_kb_upper ? "ZXCVBNM-" : "zxcvbnm-";
    for (int c = 0; c < 8; c++) {
        int kx = 46 + c * 28;
        char ch = r3_chars[c];
        char ks[4] = { ch, 0, 0, 0 };
        gfx_round_rect(g, kx, r3y, 25, 38, 8, RGB(255, 255, 255), 30, RGB(255, 255, 255), 38);
        gfx_text_vcenter(g, FONT_UI, 15, kx + 12, r3y + 19, ks, th->txt_main, 255, ALIGN_CENTER);
        gfx_hit_add(g, kx - 1, r3y - 2, 27, 42, ACT_APN_KB_CHAR, (unsigned char)ch);
    }

    gfx_round_rect(g, 272, r3y, 41, 38, 8, RGB(255, 255, 255), 34, RGB(255, 255, 255), 40);
    gfx_icon_backspace(g, 292.5f, (float)(r3y + 19), th->txt_main, 250);
    gfx_hit_add(g, 270, r3y - 2, 44, 42, ACT_APN_KB_DEL, 0);

    /* Bottom Action Buttons: [取消] | [保存并重拨] */
    gfx_round_rect(g, 12, 328, 142, 40, 12, RGB(255, 255, 255), 28, RGB(255, 255, 255), 38);
    gfx_text_vcenter(g, FONT_UI, 14, 83, 348, "取消", th->txt_main, 255, ALIGN_CENTER);
    gfx_hit_add(g, 10, 326, 146, 44, ACT_APN_KB_CANCEL, 0);

    gfx_round_rect(g, 166, 328, 142, 40, 12, RGB(59, 130, 246), 240, RGB(255, 255, 255), 45);
    gfx_text_vcenter(g, FONT_UI, 14, 237, 348,
                     nv->apn_edit_buf[0] ? "保存并应用" : "恢复自动默认",
                     RGB(255, 255, 255), 255, ALIGN_CENTER);
    gfx_hit_add(g, 164, 326, 146, 44, ACT_APN_KB_SAVE, 0);

    gfx_text_vcenter(g, FONT_UI, 10, 160, 392,
                     "若专网卡需配置 PAP/CHAP 账号密码，可在网页后台进一步设置",
                     th->txt_muted, 215, ALIGN_CENTER);
}

static void draw_power_sheet(gfx_ctx_t *g, const ui_nav_t *nv, uint32_t now_ms, const gfx_theme_t *th)
{
    gfx_set_offset(g, 0, 0);
    gfx_reset_clip(g);
    gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(4, 6, 12), 205);
    gfx_hit_clear(g);
    gfx_hit_add(g, 0, 0, GFX_W, GFX_H, ACT_CLOSE_MODAL, 0);

    gfx_glass_card(g, 14, 104, 292, 272, 22, 0);
    gfx_hit_add(g, 14, 104, 292, 272, 0, 0);
    gfx_text_vcenter(g, FONT_UI, 16, 160, 134, "电源管理", th->txt_main, 255, ALIGN_CENTER);

    static const int acts[3] = { ACT_PWR_REBOOT, ACT_PWR_STOCK, ACT_PWR_OFF };
    static const char *const lbls[3] = { "重启 Mwrt 系统", "切换至原厂系统", "关闭电源" };
    for (int i = 0; i < 3; i++) {
        int by = 162 + i * 66;
        int armed = (nv->pwr_arm_act == acts[i] && ms_before(now_ms, nv->pwr_arm_until));
        gfx_col_t bg = armed ? th->bad : (i == 2 ? RGB(185, 48, 58) : RGB(255, 255, 255));
        int ba = armed ? 235 : (i == 2 ? 135 : 26);
        gfx_round_rect(g, 28, by, 264, 54, 14, bg, ba, RGB(255, 255, 255), 35);
        gfx_text_vcenter(g, FONT_UI, 14, 160, by + 27,
                         armed ? "再次点击确认操作" : lbls[i],
                         RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 28, by, 264, 54, acts[i], 0);
    }
}

static void draw_power_transition_modal(gfx_ctx_t *g, const ui_nav_t *nv, uint32_t now_ms, const gfx_theme_t *th)
{
    (void)th;
    gfx_set_offset(g, 0, 0);
    gfx_reset_clip(g);
    gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(4, 6, 12), 224);
    gfx_hit_clear(g);
    gfx_hit_add(g, 0, 0, GFX_W, GFX_H, 0, 0);

    gfx_glass_card(g, 22, 148, 276, 184, 22, 1);

    uint32_t el = now_ms - nv->pwr_exec_since;
    gfx_col_t spin_col = RGB(77, 163, 255);
    const char *title = "正在切换至原厂系统";
    const char *sub   = "正在恢复原厂基带参数...";

    if (nv->pwr_exec_act == ACT_PWR_STOCK) {
        spin_col = RGB(77, 163, 255);
        title = "正在切换至原厂系统";
        if (el < 2600u)
            sub = "正在恢复原厂基带参数...";
        else if (el < 5200u)
            sub = "正在写入 A 槽引导标记...";
        else
            sub = "切换已提交，即将重启引导...";
    } else if (nv->pwr_exec_act == ACT_PWR_REBOOT) {
        spin_col = RGB(96, 165, 250);
        title = "正在重启 Mwrt 系统";
        sub = (el < 2400u) ? "正在保存状态并停止服务..." : "即将重新引导 B 槽系统...";
    } else if (nv->pwr_exec_act == ACT_PWR_OFF) {
        spin_col = RGB(248, 113, 113);
        title = "正在关闭设备电源";
        sub = (el < 2400u) ? "正在安全同步数据..." : "即将切断设备电源...";
    }

    gfx_disc(g, 160.0f, 198.0f, 27.0f, spin_col, 28);
    gfx_spinner(g, 160.0f, 198.0f, 19.0f, 3.2f, now_ms, spin_col);

    gfx_text_vcenter(g, FONT_UI_BOLD, 16, 160, 248, title, RGB(248, 250, 255), 255, ALIGN_CENTER);
    gfx_text_vcenter(g, FONT_UI, 12, 160, 278, sub, RGB(172, 190, 218), 245, ALIGN_CENTER);

    int pct = (int)((el * 88u) / 7500u) + 8;
    if (pct > 96) pct = 96;
    gfx_bar(g, 52, 306, 216, 5, pct, spin_col, RGB(255, 255, 255), 34);
}

static int is_voice_call_active(const u60_state_t *s)
{
    if (!s || !s->voice_enabled || !s->voice_state[0]) return 0;
    return (!strcmp(s->voice_state, "incoming") ||
            !strcmp(s->voice_state, "dialing")  ||
            !strcmp(s->voice_state, "alerting") ||
            !strcmp(s->voice_state, "active")   ||
            !strcmp(s->voice_state, "holding"));
}

static void draw_call_modal(gfx_ctx_t *g, const u60_state_t *s, uint32_t now_ms, const gfx_theme_t *th)
{
    int vm_act   = s->voice_vm_active ? 1 : 0;
    int incoming = !vm_act && !strcmp(s->voice_state, "incoming");
    int active   = !strcmp(s->voice_state, "active");
    int dialing  = !vm_act && (!strcmp(s->voice_state, "dialing") || !strcmp(s->voice_state, "alerting"));

    gfx_set_offset(g, 0, 0);
    gfx_reset_clip(g);
    gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(4, 7, 15), 218);
    gfx_hit_clear(g);

    gfx_glass_card(g, 16, 74, 288, 330, 24, 1);

    /* Animated pulse ring + circular phone badge */
    gfx_col_t acc = vm_act ? RGB(139, 92, 246)
                           : (incoming ? RGB(245, 158, 11)
                                       : (active ? RGB(16, 185, 129) : RGB(56, 189, 248)));
    float pulse = (float)((now_ms / 18) % 100) / 100.0f;
    if (incoming || dialing || vm_act) {
        gfx_ring_arc(g, 160.0f, 130.0f, 28.0f + pulse * 10.0f, 2.0f, 0.0f, 360.0f, acc, (int)(160.0f * (1.0f - pulse)));
    }
    gfx_disc(g, 160.0f, 130.0f, 26.0f, acc, 225);
    gfx_icon_phone(g, 160, 130, RGB(255, 255, 255));

    /* RAT badge + Call state */
    char tag[56];
    const char *st_zh = vm_act ? "正在录制留言"
                               : (incoming ? "来电振铃"
                                           : (active ? "正在通话"
                                                     : (!strcmp(s->voice_state, "alerting") ? "对方振铃中" : "正在呼叫")));
    snprintf(tag, sizeof(tag), "%s · %s",
             s->voice_rat[0] ? s->voice_rat : (s->voice_ims ? "VoNR/VoLTE" : "蜂窝语音"),
             st_zh);
    int pw = gfx_text_width(FONT_UI, 11, tag) + 22;
    gfx_round_rect(g, (GFX_W - pw) / 2, 168, pw, 22, 11, acc, 55, acc, 120);
    gfx_text_vcenter(g, FONT_UI, 11, 160, 179, tag, RGB(240, 249, 255), 255, ALIGN_CENTER);

    /* Caller / Callee Number */
    char num_fit[40];
    utf8_fit_px(num_fit, sizeof(num_fit), s->voice_number[0] ? s->voice_number : "未知号码", FONT_NUM, 22, 256);
    gfx_text_vcenter(g, s->voice_number[0] ? FONT_NUM : FONT_UI, 22, 160, 218, num_fit, th->txt_main, 255, ALIGN_CENTER);

    /* Live timer or audio hint */
    if (active || vm_act) {
        char dur_s[24];
        int d = s->voice_duration >= 0 ? s->voice_duration : 0;
        snprintf(dur_s, sizeof(dur_s), "%02d:%02d", d / 60, d % 60);
        gfx_text_vcenter(g, FONT_NUM, 18, 160, 252, dur_s,
                         vm_act ? RGB(196, 181, 253) : RGB(52, 211, 153), 255, ALIGN_CENTER);
    } else {
        gfx_text_vcenter(g, FONT_UI, 12, 160, 252,
                         incoming ? "请前往网页端或 SIP 话机接听" : "等待对方接听...",
                         th->txt_sub, 235, ALIGN_CENTER);
    }

    const char *sub_hint;
    if (vm_act) {
        sub_hint = "可在网页端中途接起转为真人通话";
    } else if (incoming) {
        if (s->voice_ws_clients > 0)
            sub_hint = "网页语音已就绪 · 可直接在网页接听";
        else if (s->voice_sip_reg)
            sub_hint = "SIP 话机在线 · 可在话机或网页接听";
        else
            sub_hint = "本机无听筒，超时未接自动转留言";
    } else {
        sub_hint = s->voice_sip_reg ? "SIP 软电话分机在线 · 音频自动双向桥接" : "已通过网页语音通道实时通话";
    }
    gfx_text_vcenter(g, FONT_UI, 11, 160, 286, sub_hint, th->txt_muted, 220, ALIGN_CENTER);

    /* Action Buttons */
    if (incoming) {
        gfx_round_rect(g, 32, 330, 120, 46, 23, RGB(220, 38, 38), 238, RGB(255, 255, 255), 45);
        gfx_text_vcenter(g, FONT_UI, 15, 92, 353, "挂断", RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 28, 326, 128, 54, ACT_VOICE_HANGUP, 0);

        gfx_round_rect(g, 168, 330, 120, 46, 23, RGB(139, 92, 246), 238, RGB(255, 255, 255), 45);
        gfx_text_vcenter(g, FONT_UI, 15, 228, 353, "转留言", RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 164, 326, 128, 54, ACT_VOICE_DIVERT_VM, 0);
    } else if (vm_act) {
        gfx_round_rect(g, 66, 330, 188, 46, 23, RGB(220, 38, 38), 238, RGB(255, 255, 255), 45);
        gfx_text_vcenter(g, FONT_UI, 15, 160, 353, "结束留言", RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 60, 326, 200, 54, ACT_VOICE_HANGUP, 0);
    } else {
        gfx_round_rect(g, 32, 330, 120, 46, 23,
                       s->voice_muted ? RGB(245, 158, 11) : RGB(255, 255, 255),
                       s->voice_muted ? 230 : 32, RGB(255, 255, 255), 45);
        gfx_text_vcenter(g, FONT_UI, 14, 92, 353,
                         s->voice_muted ? "取消静音" : "静音",
                         RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 28, 326, 128, 54, ACT_VOICE_MUTE, 0);

        gfx_round_rect(g, 168, 330, 120, 46, 23, RGB(220, 38, 38), 238, RGB(255, 255, 255), 45);
        gfx_text_vcenter(g, FONT_UI, 15, 228, 353, "挂断", RGB(255, 255, 255), 255, ALIGN_CENTER);
        gfx_hit_add(g, 164, 326, 128, 54, ACT_VOICE_HANGUP, 0);
    }
}

/* ============================================================================
 * COMPLETE FRAME COMPOSITOR & ACTION DISPATCHER
 * ============================================================================ */
static int calc_shade_brightness(int tx)
{
    int pct = 5 + ((tx - 46) * 95 + 105) / 210;
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    return pct;
}

static void navigate_packed_target(ui_nav_t *nv, u60_state_t *s, int param, uint32_t now_ms)
{
    if (param >= 100) {
        int sub = param - 100;
        if (sub == SUB_SMS_DETAIL) {
            nv->sms_return_parent = SUB_NONE;
            nv->sms_list_scroll_y = 0;
            nv->parent_sub = SUB_SMS;
        } else {
            nv->parent_sub = SUB_NONE;
        }
        nv->subpage = sub;
        nv->scroll_y = 0;
        if (sub == SUB_SMS || sub == SUB_SMS_DETAIL) {
            s->sms_pend_until = ms_deadline(now_ms, 1800);
            state_request_sms_refresh();
        } else if (sub == SUB_IPCHECK && !s->ipchk_loading &&
                   (!s->direct_v4[0] && !s->direct_v6[0])) {
            state_act_ip_check(s, now_ms);
        } else if (sub == SUB_LATENCY && !(s->lat_loading && ms_before(now_ms, s->lat_pend_until))) {
            state_act_latency_check(s, now_ms);
        }
    } else if (param >= 0 && param < NUM_PAGES) {
        nv->page = param;
        nv->subpage = SUB_NONE;
        nv->parent_sub = SUB_NONE;
    }
}

static void consume_tapped_notif(ui_nav_t *nv, const u60_state_t *s, const char *key, int sms_idx)
{
    if (key && key[0])
        dismiss_notif(nv, key);
    if (sms_idx >= 0) {
        u60_sms_t fallback_sms;
        const u60_sms_t *list = NULL;
        int count = get_sms_items_view(s, &fallback_sms, &list);
        int idx = (sms_idx < count) ? sms_idx : 0;
        if (count > 0)
            mark_sms_read(nv, &list[idx]);
        nv->sms_sel_idx = idx;
    }
}

static void apply_cover_target(ui_nav_t *nv, u60_state_t *s, uint32_t now_ms)
{
    if (!nv->has_cover_target) return;
    int param = nv->cover_unlock_target;
    nv->has_cover_target = 0;
    consume_tapped_notif(nv, s, nv->cover_tapped_key, nv->cover_tapped_sms_idx);
    nv->cover_tapped_key[0] = '\0';
    nv->cover_tapped_sms_idx = -1;
    navigate_packed_target(nv, s, param, now_ms);
}

static void finish_cover_unlock(ui_nav_t *nv, u60_state_t *s, uint32_t now_ms)
{
    nv->in_cover = 0;
    nv->cover_y = 0.0f;
    nv->cover_anim = 0;
    nv->locked = s->lock_enabled ? 1 : 0;
    if (state_wake_idle_wifi(s, now_ms)) {
        show_toast(nv, "已自动恢复 Wi-Fi 热点", now_ms);
    }
    if (!nv->locked) {
        apply_cover_target(nv, s, now_ms);
    }
    /* When PIN lock is enabled (nv->locked == 1), keep nv->has_cover_target = 1
     * so entering the 4-digit PIN immediately jumps to the tapped notification! */
}

static void handle_cover_notif_swipe(ui_nav_t *nv, const u60_state_t *s, int dx, uint32_t now_ms)
{
    char hm[16];
    fmt_clock(hm, sizeof(hm), NULL, 0);
    cover_notif_t notifs[MAX_NOTIFS];
    int n = build_cover_notifs(s, nv, hm, notifs, MAX_NOTIFS);
    if (n <= 0) return;
    int idx = (nv->cover_notif_idx >= 0 && nv->cover_notif_idx < n) ? nv->cover_notif_idx : 0;

    if (dx < -34) {
        /* Swipe LEFT -> Delete current notification */
        dismiss_notif(nv, notifs[idx].key);
        if (idx >= n - 1 && idx > 0) nv->cover_notif_idx = idx - 1;
        show_toast(nv, "已删除该条通知", now_ms);
    } else if (dx > 34) {
        /* Swipe RIGHT -> Switch to next notification */
        if (n > 1) nv->cover_notif_idx = (idx + 1) % n;
    }
}

static void draw_under_cover_content(gfx_ctx_t *g, ui_nav_t *nv, const u60_state_t *s,
                                     int drag_dx, uint32_t now_ms, const gfx_theme_t *th)
{
    if ((nv->in_cover && s->lock_enabled) || nv->locked || nv->pin_edit) {
        draw_main_statusbar(g, s, th);
        draw_lock_screen(g, nv, th);
    } else if (nv->subpage != SUB_NONE) {
        draw_main_statusbar(g, s, th);
        draw_subpage(g, nv, s, now_ms, th);
    } else {
        draw_main_statusbar(g, s, th);
        gfx_set_clip(g, 0, 28, GFX_W, 434);
        if (drag_dx == 0) {
            draw_main_page(g, nv->page, s, nv, now_ms, th);
        } else {
            gfx_set_offset(g, drag_dx, 0);
            draw_main_page(g, nv->page, s, nv, now_ms, th);
            int adj = (drag_dx < 0)
                ? ((nv->page + 1) % NUM_PAGES)
                : ((nv->page + NUM_PAGES - 1) % NUM_PAGES);
            gfx_set_offset(g, drag_dx + ((drag_dx < 0) ? GFX_W : -GFX_W), 0);
            draw_main_page(g, adj, s, nv, now_ms, th);
            gfx_set_offset(g, 0, 0);
            gfx_hit_clear(g);
        }
        gfx_reset_clip(g);
        draw_page_dots(g, nv->page, th);
    }
}

static void render_frame(gfx_ctx_t *g, ui_nav_t *nv, const u60_state_t *s, int drag_dx, uint32_t now_ms)
{
    const gfx_theme_t *th = gfx_get_theme(s->theme_idx);
    gfx_begin(g);
    gfx_draw_wallpaper(g, s->theme_idx);

    if (nv->in_cover) {
        int cy_off = (int)nv->cover_y;
        if (cy_off < -GFX_H) cy_off = -GFX_H;
        if (cy_off > 0) cy_off = 0;

        if (cy_off < 0) {
            /* Render home/PIN underneath first, then progressive scrim, then sliding cover sheet */
            draw_under_cover_content(g, nv, s, 0, now_ms, th);
            int scrim_a = (int)(165.0f * (1.0f + (float)cy_off / (float)GFX_H));
            if (scrim_a > 0)
                gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(4, 6, 12), scrim_a);
            gfx_hit_clear(g);

            int vis_h = GFX_H + cy_off;
            if (vis_h > 2) {
                gfx_set_clip(g, 0, 0, GFX_W, vis_h);
                gfx_draw_mini_wallpaper(g, 0, cy_off, GFX_W, GFX_H, 20, s->theme_idx);
                gfx_set_offset(g, 0, cy_off);
                draw_cover_screen(g, nv, s, drag_dx, th);
                gfx_set_offset(g, 0, 0);
                gfx_reset_clip(g);
            }
        } else {
            draw_cover_screen(g, nv, s, drag_dx, th);
        }
    } else {
        draw_under_cover_content(g, nv, s, drag_dx, now_ms, th);

        /* Pull-Down Status Bar & Notification Center (Strictly disabled on Lockscreen) */
        if (!nv->locked && !nv->pin_edit &&
            (nv->in_shade || nv->shade_anim != 0 || nv->shade_y > -(float)(GFX_H - 2))) {
            int sy_off = (int)nv->shade_y;
            if (sy_off < -GFX_H) sy_off = -GFX_H;
            if (sy_off > 0) sy_off = 0;
            int vis_h = GFX_H + sy_off;
            if (vis_h > 2) {
                int scrim_a = (188 * vis_h) / GFX_H;
                if (scrim_a > 0)
                    gfx_fill_rect(g, 0, 0, GFX_W, GFX_H, RGB(4, 6, 12), scrim_a);
                gfx_hit_clear(g);

                gfx_set_clip(g, 0, 0, GFX_W, vis_h);
                gfx_draw_mini_wallpaper(g, 0, sy_off, GFX_W, GFX_H, 20, s->theme_idx);
                gfx_round_rect(g, 0, sy_off, GFX_W, GFX_H, 20,
                               th->is_light ? RGB(236, 242, 250) : RGB(8, 13, 24),
                               th->is_light ? 145 : 138,
                               RGB(255, 255, 255), 34);
                gfx_set_offset(g, 0, sy_off);
                draw_pull_shade(g, nv, s, now_ms, th);
                gfx_set_offset(g, 0, 0);
                gfx_reset_clip(g);
            }
        }
    }

    if (nv->qr_modal) draw_qr_modal(g, s, nv, th);
    if (nv->apn_kb_open) draw_apn_kb_modal(g, nv, now_ms, th);
    if (nv->pwr_sheet) draw_power_sheet(g, nv, now_ms, th);
    if (is_voice_call_active(s)) draw_call_modal(g, s, now_ms, th);

    if (nv->toast[0] && ms_before(now_ms, nv->toast_until)) {
        int tw = gfx_text_width(FONT_UI, 12, nv->toast) + 28;
        if (tw > 296) tw = 296;
        int tx = (GFX_W - tw) / 2;
        gfx_round_rect(g, tx, 424, tw, 30, 15, RGB(15, 23, 42), 238, RGB(96, 165, 250), 120);
        gfx_text_vcenter(g, FONT_UI, 12, 160, 439, nv->toast, RGB(248, 250, 255), 255, ALIGN_CENTER);
    }

    if (nv->pwr_exec_act) draw_power_transition_modal(g, nv, now_ms, th);
}

static void handle_action(int act, int param, int tap_x, ui_nav_t *nv, u60_state_t *s,
                          int *screen_on, uint32_t now_ms)
{
    switch (act) {
    case ACT_EXIT_COVER:
        nv->has_cover_target = 0;
        nv->cover_tapped_key[0] = '\0';
        nv->cover_tapped_sms_idx = -1;
        nv->cover_anim = 1;
        if (nv->cover_y > -8.0f) nv->cover_y = -8.0f;
        break;
    case ACT_COVER_NOTIF_TAP: {
        char hm[16];
        fmt_clock(hm, sizeof(hm), NULL, 0);
        cover_notif_t notifs[MAX_NOTIFS];
        int n = build_cover_notifs(s, nv, hm, notifs, MAX_NOTIFS);
        if (n > 0) {
            int idx = (param >= 0 && param < n) ? param : 0;
            const cover_notif_t *cn = &notifs[idx];
            int packed_target = (cn->target_sub != SUB_NONE) ? (100 + cn->target_sub) : cn->target_page;
            nv->has_cover_target = 1;
            nv->cover_unlock_target = packed_target;
            snprintf(nv->cover_tapped_key, sizeof(nv->cover_tapped_key), "%s", cn->key);
            nv->cover_tapped_sms_idx = cn->sms_idx;
            if (idx >= n - 1 && idx > 0)
                nv->cover_notif_idx = idx - 1;
            if (!s->lock_enabled) {
                apply_cover_target(nv, s, now_ms);
            }
        } else {
            nv->has_cover_target = 0;
        }
        nv->cover_anim = 1;
        if (nv->cover_y > -8.0f) nv->cover_y = -8.0f;
        break;
    }
    case ACT_GOTO_PAGE:
        if (param >= 0 && param < NUM_PAGES) {
            nv->page = param;
            nv->subpage = SUB_NONE;
            nv->parent_sub = SUB_NONE;
        }
        break;
    case ACT_OPEN_SUB:
        if ((nv->subpage == SUB_TOOLS || nv->subpage == SUB_SETTINGS) &&
            param != SUB_TOOLS && param != SUB_SETTINGS) {
            nv->parent_sub = nv->subpage;
        } else if (nv->subpage == SUB_NONE) {
            nv->parent_sub = SUB_NONE;
        }
        nv->subpage = param;
        nv->scroll_y = 0;
        nv->plmn_arm_idx = -1;
        nv->plmn_arm_until = 0;
        if (param == SUB_BANDLOCK) seed_band_masks(nv, s);
        else if (param == SUB_NETMODE)
            nv->plmn_manual_tab = (!strcmp(s->net_sel_mode, "manual") || s->plmn_scanning ||
                                   ms_before(now_ms, s->plmn_scan_pend_until) || s->plmn_n > 0) ? 1 : 0;
        if (param == SUB_SMS || param == SUB_TOOLS) state_request_sms_refresh();
        if (param == SUB_IPCHECK && !s->ipchk_loading &&
            (!s->direct_v4[0] && !s->direct_v6[0]))
            state_act_ip_check(s, now_ms);
        if (param == SUB_LATENCY && !(s->lat_loading && ms_before(now_ms, s->lat_pend_until)))
            state_act_latency_check(s, now_ms);
        if (param == SUB_WIFI_CHAN) {
            int btab = nv->wifi_band_tab;
            int en_bands[3];
            (void)get_enabled_wifi_bands(s, en_bands, &btab);
            nv->chprobe_band_tab = btab;
            if (s->chprobe_n == 0 && !s->chprobe_scanning && !ms_before(now_ms, s->chprobe_pend_until))
                state_act_wifi_chan_probe(s, now_ms);
        }
        break;
    case ACT_BACK_MAIN:
        if (nv->subpage == SUB_SMS_DETAIL) {
            nv->subpage = SUB_SMS;
            nv->parent_sub = nv->sms_return_parent;
            nv->scroll_y = nv->sms_list_scroll_y;
        } else if (nv->parent_sub != SUB_NONE && nv->subpage != nv->parent_sub) {
            nv->subpage = nv->parent_sub;
            nv->parent_sub = SUB_NONE;
            nv->scroll_y = 0;
        } else {
            nv->subpage = SUB_NONE;
            nv->parent_sub = SUB_NONE;
            nv->scroll_y = 0;
        }
        break;
    case ACT_DATA_TOGGLE: {
        if (s->airplane_mode) {
            show_toast(nv, "请先关闭飞行模式", now_ms);
            break;
        }
        int next = !s->data_enabled;
        state_act_data_toggle(s, next, now_ms);
        show_toast(nv, next ? "已开启移动数据" : "已关闭移动数据", now_ms);
        break;
    }
    case ACT_AIRPLANE_TOGGLE: {
        int next = !s->airplane_mode;
        state_act_airplane_toggle(s, next, now_ms);
        show_toast(nv, next ? "已开启飞行模式" : "已关闭飞行模式，正在恢复网络...", now_ms);
        break;
    }
    case ACT_REV_CHG_CYCLE:
    case ACT_REV_CHG_SET: {
        int cur = (s->rev_chg_mode >= 0 && s->rev_chg_mode <= 2) ? s->rev_chg_mode : 0;
        int target = (act == ACT_REV_CHG_CYCLE) ? ((cur + 1) % 3) : param;
        if (target < 0 || target > 2) target = 0;
        /* If cycling 1->2 at 11..15% battery, wrap cleanly to 0 instead of getting stuck */
        if (act == ACT_REV_CHG_CYCLE && target == 2 && s->bat_pct <= 15)
            target = 0;
        int rc_err = state_act_rev_chg_set(s, target, now_ms);
        if (rc_err == -1) {
            show_toast(nv, "电量过低，无法开启反向供电", now_ms);
        } else if (rc_err == -2) {
            show_toast(nv, "电池温度过高，无法开启反向供电", now_ms);
        } else if (target == 2) {
            show_toast(nv, "反向供电：18W 快充模式", now_ms);
        } else if (target == 1) {
            show_toast(nv, "反向供电：供电与 USB 网络", now_ms);
        } else {
            show_toast(nv, "反向供电：已关闭", now_ms);
        }
        break;
    }
    case ACT_SHADE_OPEN_TOOLS:
        nv->parent_sub = SUB_NONE;
        nv->subpage = SUB_TOOLS;
        nv->scroll_y = 0;
        state_request_sms_refresh();
        nv->shade_anim = -1;
        break;
    case ACT_SHADE_OPEN_SETTINGS:
        nv->parent_sub = SUB_NONE;
        nv->subpage = SUB_SETTINGS;
        nv->scroll_y = 0;
        nv->shade_anim = -1;
        break;
    case ACT_SHADE_BRIGHT: {
        int pct = calc_shade_brightness(tap_x);
        s->brightness = pct;
        backlight_set(s->brightness);
        state_save_prefs(s);
        break;
    }
    case ACT_NOTIF_CLEAR_ALL: {
        char hm[16];
        fmt_clock(hm, sizeof(hm), NULL, 0);
        cover_notif_t notifs[MAX_NOTIFS];
        int n = build_cover_notifs(s, nv, hm, notifs, MAX_NOTIFS);
        for (int i = 0; i < n; i++)
            dismiss_notif(nv, notifs[i].key);
        nv->cover_notif_idx = 0;
        nv->shade_scroll_y = 0;
        nv->shade_swipe_idx = -1;
        nv->shade_notif_dx = 0;
        show_toast(nv, "已清除全部通知", now_ms);
        break;
    }
    case ACT_SHADE_NOTIF_TAP: {
        char hm[16];
        fmt_clock(hm, sizeof(hm), NULL, 0);
        cover_notif_t notifs[MAX_NOTIFS];
        int n = build_cover_notifs(s, nv, hm, notifs, MAX_NOTIFS);
        if (n > 0) {
            int idx = (param >= 0 && param < n) ? param : 0;
            const cover_notif_t *cn = &notifs[idx];
            int packed_target = (cn->target_sub != SUB_NONE) ? (100 + cn->target_sub) : cn->target_page;
            consume_tapped_notif(nv, s, cn->key, cn->sms_idx);
            if (nv->cover_notif_idx >= n - 1 && nv->cover_notif_idx > 0)
                nv->cover_notif_idx--;
            navigate_packed_target(nv, s, packed_target, now_ms);
        }
        nv->shade_anim = -1;
        break;
    }
    case ACT_CLOSE_SHADE:
        nv->shade_anim = -1;
        break;
    case ACT_QR_MODAL:
        nv->qr_modal = 1;
        break;
    case ACT_CLOSE_MODAL:
        nv->qr_modal = 0;
        nv->pwr_sheet = 0;
        nv->pwr_arm_act = 0;
        nv->apn_kb_open = 0;
        break;
    case ACT_REVEAL_KEY:
        nv->reveal_key = !nv->reveal_key;
        break;
    case ACT_WIFI_TAB_PREV:
    case ACT_WIFI_TAB_NEXT: {
        int eb[3];
        int cur = nv->wifi_band_tab;
        int ec = get_enabled_wifi_bands(s, eb, &cur);
        if (ec > 1) {
            int pos = 0;
            for (int i = 0; i < ec; i++) {
                if (eb[i] == cur) { pos = i; break; }
            }
            pos = (act == ACT_WIFI_TAB_PREV) ? ((pos + ec - 1) % ec) : ((pos + 1) % ec);
            nv->wifi_band_tab = eb[pos];
        }
        break;
    }
    case ACT_WIFI_MASTER: {
        int any = (s->wf_en[0] || s->wf_en[1] || s->wf_en[2]);
        state_act_wifi_master(s, !any, now_ms);
        show_toast(nv, !any ? (s->rep_enabled ? "中继模式：正在开启单频热点..." : "正在开启双频 Wi-Fi...")
                            : "正在关闭全部 Wi-Fi...", now_ms);
        break;
    }
    case ACT_WIFI_BAND:
        if (param >= 0 && param < 3) {
            int next = !s->wf_en[param];
            nv->wifi_band_tab = param;
            int cf = state_act_wifi_toggle(s, param, next, now_ms);
            if (cf == 1) {
                show_toast(nv, "无线中继运行中，已切换为单频热点", now_ms);
            } else if (cf == 2) {
                show_toast(nv, "双频并发：已切换为 2.4G + 6G", now_ms);
            } else if (cf == 3) {
                show_toast(nv, "双频并发：已切换为 2.4G + 5G", now_ms);
            } else {
                show_toast(nv, next ? "正在开启无线频段..." : "正在关闭无线频段...", now_ms);
            }
        }
        break;
    case ACT_NFC_TOGGLE: {
        int next = !s->nfc_enabled;
        state_act_nfc_toggle(s, next, now_ms);
        show_toast(nv, next ? "NFC 触碰连接已启用" : "NFC 触碰连接已关闭", now_ms);
        break;
    }
    case ACT_WIFI_TXP:
        state_act_wifi_txpower(s, param, now_ms);
        show_toast(nv, "正在应用无线发射功率...", now_ms);
        break;
    case ACT_WIFI_CC: {
        static const char *const ccs[6] = { "US", "HK", "JP", "TW", "SG", "CN" };
        if (param >= 0 && param < 6) {
            state_act_wifi_country(s, ccs[param], now_ms);
            show_toast(nv, !strcmp(ccs[param], "CN") ? "已切换至 CN 国家码（6 GHz 关闭）" : "正在切换国家与地区代码...", now_ms);
        }
        break;
    }
    case ACT_REFRESH_AMBR:
        state_act_refresh_ambr(s, now_ms);
        show_toast(nv, "正在同步签约速率与 QCI...", now_ms);
        break;
    case ACT_NBR_LOCK:
        if (param >= 0 && param < s->nbr_n) {
            const u60_nbr_t *c = &s->nbrs[param];
            if (ms_before(now_ms, nv->nbr_arm_until) &&
                nv->nbr_arm_nr == c->nr &&
                nv->nbr_arm_pci == c->pci &&
                nv->nbr_arm_arfcn == c->arfcn) {
                int scs = (c->band == 1 || c->band == 2 || c->band == 3 || c->band == 5 ||
                           c->band == 7 || c->band == 8 || c->band == 20 || c->band == 26 ||
                           c->band == 28 || c->band == 66 || c->band == 71 ||
                           (c->arfcn > 0 && c->arfcn < 460000)) ? 15 : 30;
                state_act_lock_cell(s, c->nr, c->pci, c->arfcn, scs, c->band, now_ms);
                nv->nbr_arm_until = 0;
                nv->nbr_arm_pci = -1;
                show_toast(nv, "正在锁定物理小区并重搜驻留 (约3秒)...", now_ms);
            } else {
                nv->nbr_arm_nr = c->nr;
                nv->nbr_arm_pci = c->pci;
                nv->nbr_arm_arfcn = c->arfcn;
                nv->nbr_arm_until = ms_deadline(now_ms, 3500);
            }
        }
        break;
    case ACT_NBR_SWEEP:
        state_act_nbr_sweep(s, now_ms);
        show_toast(nv, "已启动全频段扫描（约 12 秒自动恢复）", now_ms);
        break;
    case ACT_NBR_FILTER:
        if (param >= 0 && param <= 2) {
            nv->nbr_filter = param;
            nv->scroll_y = 0;
            nv->nbr_arm_until = 0;
        }
        break;
    case ACT_CELL_UNLOCK:
        state_act_unlock_cell(s, now_ms);
        show_toast(nv, "正在解除小区锁定并恢复原制式...", now_ms);
        break;
    case ACT_MODEM_MODE: {
        static const char *const m_codes[3] = { "5g_4g", "nr_only", "lte_only" };
        if (param >= 0 && param < 3) {
            state_act_modem_mode(s, m_codes[param], now_ms);
            show_toast(nv, "正在切换网络制式...", now_ms);
        }
        break;
    }
    case ACT_BAND_TOGGLE_NR:
        nv->nr_mask ^= (1u << param);
        break;
    case ACT_BAND_TOGGLE_LTE:
        nv->lte_mask ^= (1u << param);
        break;
    case ACT_BAND_ALL_NR: {
        uint32_t all_nr = (1u << NR_BAND_CNT) - 1u;
        nv->nr_mask = ((nv->nr_mask & all_nr) == all_nr) ? 0u : all_nr;
        break;
    }
    case ACT_BAND_ALL_LTE: {
        uint32_t all_lte = (1u << LTE_BAND_CNT) - 1u;
        nv->lte_mask = ((nv->lte_mask & all_lte) == all_lte) ? 0u : all_lte;
        break;
    }
    case ACT_BAND_APPLY: {
        if (!nv->nr_mask) {
            show_toast(nv, "请至少勾选 1 个 5G NR 频段", now_ms);
            break;
        }
        if (!nv->lte_mask) {
            show_toast(nv, "请至少勾选 1 个 4G LTE 频段", now_ms);
            break;
        }
        char nr_csv[128] = "", lte_csv[128] = "";
        int no = 0, lo = 0;
        for (int i = 0; i < NR_BAND_CNT; i++)
            if (nv->nr_mask & (1u << i))
                no += snprintf(nr_csv + no, sizeof(nr_csv) - (size_t)no, "%s%d", no ? "," : "", NR_BAND_LIST[i]);
        for (int i = 0; i < LTE_BAND_CNT; i++)
            if (nv->lte_mask & (1u << i))
                lo += snprintf(lte_csv + lo, sizeof(lte_csv) - (size_t)lo, "%s%d", lo ? "," : "", LTE_BAND_LIST[i]);
        state_act_set_bands(s, lte_csv, nr_csv, now_ms);
        show_toast(nv, "正在应用频段配置...", now_ms);
        break;
    }
    case ACT_BAND_RESET:
        state_act_reset_bands(s, now_ms);
        seed_band_masks(nv, s);
        show_toast(nv, "正在恢复默认全频段...", now_ms);
        break;
    case ACT_PLMN_AUTO: {
        if (s->airplane_mode) {
            show_toast(nv, "请先关闭飞行模式", now_ms);
            break;
        }
        if (s->plmn_scanning || ms_before(now_ms, s->plmn_scan_pend_until)) {
            show_toast(nv, "正在搜索网络中，请等待扫描完成", now_ms);
            break;
        }
        int was_manual = (!strcmp(s->net_sel_mode, "manual")) || ms_before(now_ms, s->plmn_reg_pend_until);
        nv->plmn_manual_tab = 0;
        nv->plmn_arm_idx = -1;
        nv->plmn_arm_until = 0;
        state_clear_plmn_scan(s);
        if (was_manual) {
            state_act_plmn_select(s, 0, NULL, NULL, now_ms);
            show_toast(nv, "已切换为自动选网...", now_ms);
        } else {
            show_toast(nv, "当前已为自动选网", now_ms);
        }
        break;
    }
    case ACT_PLMN_SCAN:
        if (s->airplane_mode) {
            show_toast(nv, "请先关闭飞行模式", now_ms);
            break;
        }
        nv->plmn_manual_tab = 1;
        nv->plmn_arm_idx = -1;
        nv->plmn_arm_until = 0;
        state_act_plmn_scan(s, now_ms);
        show_toast(nv, "正在搜索周边运营商网络 (约 18 秒)...", now_ms);
        break;
    case ACT_PLMN_SELECT:
        if (s->airplane_mode) {
            show_toast(nv, "请先关闭飞行模式", now_ms);
            break;
        }
        if (param >= 0 && param < s->plmn_n) {
            const u60_plmn_t *it = &s->plmns[param];
            if (nv->plmn_arm_idx == param && ms_before(now_ms, nv->plmn_arm_until)) {
                nv->plmn_manual_tab = 1;
                nv->plmn_arm_idx = -1;
                nv->plmn_arm_until = 0;
                state_act_plmn_select(s, 1, it->mcc, it->mnc, now_ms);
                show_toast(nv, "正在手动锁定运营商并重连数据...", now_ms);
            } else {
                nv->plmn_arm_idx = param;
                nv->plmn_arm_until = ms_deadline(now_ms, 3500);
            }
        }
        break;
    case ACT_APN_PRESET: {
        static const char *const apn_vals[6] = { "", "cmnet", "3gnet", "ctnet", "cbnet", "cmiot" };
        if (param >= 0 && param < 6) {
            const char *pdp = s->cfg_pdp[0] ? s->cfg_pdp : "IPV4V6";
            if (param == 0) {
                state_act_apn_set(s, "auto", "", pdp, now_ms);
                show_toast(nv, "APN 已设为自动默认，正在重拨生效...", now_ms);
            } else {
                state_act_apn_set(s, "manual", apn_vals[param], pdp, now_ms);
                char tmsg[64];
                snprintf(tmsg, sizeof(tmsg), "APN 已设为 %s，正在重拨生效...", apn_vals[param]);
                show_toast(nv, tmsg, now_ms);
            }
        }
        break;
    }
    case ACT_APN_PDP: {
        static const char *const pdp_codes[4] = { "IPV4V6", "IP", "IPV6", "Ethernet" };
        static const char *const pdp_names[4] = { "IPv4/IPv6 双栈", "仅 IPv4", "仅 IPv6", "Ethernet 二层承载" };
        if (param >= 0 && param < 4) {
            const char *m = (!strcmp(s->apn_mode, "manual") && s->cfg_apn[0]) ? "manual" : "auto";
            state_act_apn_set(s, m, s->cfg_apn, pdp_codes[param], now_ms);
            char tmsg[80];
            snprintf(tmsg, sizeof(tmsg), "承载协议已设为 %s，正在重拨...", pdp_names[param]);
            show_toast(nv, tmsg, now_ms);
        }
        break;
    }
    case ACT_APN_OPEN_KB:
        nv->apn_kb_open = 1;
        nv->apn_kb_upper = 0;
        if (!strcmp(s->apn_mode, "manual") && s->cfg_apn[0])
            snprintf(nv->apn_edit_buf, sizeof(nv->apn_edit_buf), "%s", s->cfg_apn);
        else
            nv->apn_edit_buf[0] = '\0';
        break;
    case ACT_APN_KB_CANCEL:
        nv->apn_kb_open = 0;
        break;
    case ACT_CHPROBE_SCAN:
        state_act_wifi_chan_probe(s, now_ms);
        show_toast(nv, "正在重新扫描周边信道干扰...", now_ms);
        break;
    case ACT_CHPROBE_TAB:
        if (param >= 0 && param <= 2) {
            nv->chprobe_band_tab = param;
            nv->scroll_y = 0;
        }
        break;
    case ACT_CHPROBE_APPLY_BEST:
        if (param >= 0 && param <= 2 && s->chprobe_best[param] > 0) {
            int bch = s->chprobe_best[param];
            state_act_wifi_set_channel(s, param, bch, now_ms);
            char msg[64];
            snprintf(msg, sizeof(msg), s->wf_en[param] ? "正在优化切换至 CH %d..." : "已预设最优信道 CH %d", bch);
            show_toast(nv, msg, now_ms);
        }
        break;
    case ACT_CHPROBE_SELECT_CH: {
        int bt = (param >> 16) & 0x03;
        int ch = param & 0xFFFF;
        if (bt >= 0 && bt <= 2 && ch > 0) {
            if (s->wf_ch[bt] == ch && (!s->wf_en[bt] || !s->wf_pend_ch[bt])) {
                show_toast(nv, "当前已处于该信道", now_ms);
            } else {
                state_act_wifi_set_channel(s, bt, ch, now_ms);
                char msg[64];
                snprintf(msg, sizeof(msg), s->wf_en[bt] ? "正在切换至 CH %d..." : "已预设信道为 CH %d", ch);
                show_toast(nv, msg, now_ms);
            }
        }
        break;
    }
    case ACT_APN_KB_CASE:
        nv->apn_kb_upper = !nv->apn_kb_upper;
        break;
    case ACT_APN_KB_CLR:
        nv->apn_edit_buf[0] = '\0';
        break;
    case ACT_APN_KB_DEL: {
        size_t l = strlen(nv->apn_edit_buf);
        if (l > 0) nv->apn_edit_buf[l - 1] = '\0';
        break;
    }
    case ACT_APN_KB_CHAR: {
        size_t l = strlen(nv->apn_edit_buf);
        if (l + 1 < sizeof(nv->apn_edit_buf) && l < 48 && param > 0x20 && param < 0x7F) {
            nv->apn_edit_buf[l] = (char)param;
            nv->apn_edit_buf[l + 1] = '\0';
        }
        break;
    }
    case ACT_APN_KB_QUICK: {
        static const char *const q_toks[5] = { ".net", ".com", "internet", "iot", "_" };
        if (param >= 0 && param < 5) {
            size_t l = strlen(nv->apn_edit_buf);
            size_t tl = strlen(q_toks[param]);
            if (l + tl < sizeof(nv->apn_edit_buf) && l + tl <= 48) {
                memcpy(nv->apn_edit_buf + l, q_toks[param], tl + 1);
            }
        }
        break;
    }
    case ACT_APN_KB_SAVE: {
        const char *pdp = s->cfg_pdp[0] ? s->cfg_pdp : "IPV4V6";
        nv->apn_kb_open = 0;
        if (nv->apn_edit_buf[0]) {
            state_act_apn_set(s, "manual", nv->apn_edit_buf, pdp, now_ms);
            char tmsg[80];
            snprintf(tmsg, sizeof(tmsg), "APN 已设为 %.28s，正在重拨...", nv->apn_edit_buf);
            show_toast(nv, tmsg, now_ms);
        } else {
            state_act_apn_set(s, "auto", "", pdp, now_ms);
            show_toast(nv, "APN 已恢复自动默认，正在重拨...", now_ms);
        }
        break;
    }
    /* Proxy actions omitted in Mwrt clean release */
    case ACT_SPEEDTEST_TOGGLE:
        state_act_speedtest_toggle(s, now_ms);
        break;
    case ACT_SPEEDTEST_SELECT:
        if (state_act_speedtest_select(s, param, now_ms))
            show_toast(nv, "已切换测速源", now_ms);
        break;
    case ACT_SPEEDTEST_MODE:
        if (state_act_speedtest_mode(s, param, now_ms))
            show_toast(nv, "已切换测速方向", now_ms);
        break;
    case ACT_SPEEDTEST_DUR:
        if (state_act_speedtest_dur_cycle(s, now_ms)) {
            char dbuf[48];
            snprintf(dbuf, sizeof(dbuf), "测速时长：%d 秒", s->st_dur);
            show_toast(nv, dbuf, now_ms);
        }
        break;
    case ACT_TRAF_QUOTA_STEP: {
        int q = s->quota_gb + param;
        if (q < 0) q = 0;
        if (q > 5000) q = 5000;
        state_act_traffic_cfg(s, q, s->reset_day, s->warn_pct, 0, now_ms);
        break;
    }
    case ACT_TRAF_QUOTA_PRESET:
        state_act_traffic_cfg(s, param, s->reset_day, s->warn_pct, 0, now_ms);
        break;
    case ACT_TRAF_DAY_STEP: {
        int d = ((s->reset_day >= 1 && s->reset_day <= 31) ? s->reset_day : 1) + param;
        if (d < 1) d = 31;
        if (d > 31) d = 1;
        state_act_traffic_cfg(s, s->quota_gb, d, s->warn_pct, 0, now_ms);
        break;
    }
    case ACT_TRAF_WARN_STEP: {
        int w = ((s->warn_pct >= 10 && s->warn_pct <= 100) ? s->warn_pct : 80) + param;
        if (w < 10) w = 10;
        if (w > 100) w = 100;
        state_act_traffic_cfg(s, s->quota_gb, s->reset_day, w, 0, now_ms);
        break;
    }
    case ACT_TRAF_RESET_USED:
        state_act_traffic_cfg(s, s->quota_gb, s->reset_day, s->warn_pct, 1, now_ms);
        show_toast(nv, "已清零本周期流量统计", now_ms);
        break;
    case ACT_IPCHK_REFRESH:
        state_act_ip_check(s, now_ms);
        break;
    case ACT_LATENCY_REFRESH:
        state_act_latency_check(s, now_ms);
        break;
    case ACT_BARK_TEST:
        state_act_bark_test(s, now_ms);
        show_toast(nv, "正在发送测试通知...", now_ms);
        break;
    case ACT_BARK_TOGGLE_SMS_READ:
        state_act_bark_set_opt(s, 0, !s->bark_auto_read_sms, now_ms);
        show_toast(nv, s->bark_auto_read_sms ? "已开启短信转发自动已读" : "已关闭短信转发自动已读", now_ms);
        break;
    case ACT_BARK_TOGGLE_MC_READ:
        state_act_bark_set_opt(s, 1, !s->bark_auto_read_mc, now_ms);
        show_toast(nv, s->bark_auto_read_mc ? "已开启未接来电自动已读" : "已关闭未接来电自动已读", now_ms);
        break;
    case ACT_SMS_OPEN: {
        u60_sms_t fallback_sms;
        const u60_sms_t *list = NULL;
        int count = get_sms_items_view(s, &fallback_sms, &list);
        if (count > 0) {
            int idx = (param >= 0 && param < count) ? param : 0;
            mark_sms_read(nv, &list[idx]);
            nv->sms_sel_idx = idx;
            nv->sms_list_scroll_y = nv->scroll_y;
            nv->sms_return_parent = nv->parent_sub;
            nv->parent_sub = SUB_SMS;
            nv->subpage = SUB_SMS_DETAIL;
            nv->scroll_y = 0;
        }
        break;
    }
    case ACT_SMS_READ_ALL:
        mark_all_sms_read(nv, s);
        show_toast(nv, "已将全部短信标为已读", now_ms);
        break;
    case ACT_SMS_TOGGLE_READ: {
        u60_sms_t fallback_sms;
        const u60_sms_t *list = NULL;
        int count = get_sms_items_view(s, &fallback_sms, &list);
        if (count > 0) {
            int idx = (nv->sms_sel_idx >= 0 && nv->sms_sel_idx < count) ? nv->sms_sel_idx : 0;
            if (is_sms_read(nv, &list[idx])) {
                mark_sms_unread(nv, &list[idx]);
                show_toast(nv, "已将该条短信标为未读", now_ms);
            } else {
                mark_sms_read(nv, &list[idx]);
                show_toast(nv, "已将该条短信标为已读", now_ms);
            }
        }
        break;
    }
    case ACT_CHG_SUSPEND:
        state_act_chg_suspend_toggle(s);
        show_toast(nv, s->chg_suspend ? "已开启硬件旁路直供（停止电池充电）" : "已切换至 100% 标准满充", now_ms);
        break;
    case ACT_CHG_POLICY_SET:
        state_act_chg_policy_set(s, param, now_ms);
        show_toast(nv, (param == 2) ? "已开启硬件旁路直供（停止电池充电）" :
                       ((param == 1) ? "已启用 80% 充电保护" : "已切换至 100% 标准满充"), now_ms);
        break;
    case ACT_MOB_RECONNECT:
        if (s->airplane_mode) {
            show_toast(nv, "请先关闭飞行模式", now_ms);
            break;
        }
        state_act_mobile_reconnect(s, now_ms);
        show_toast(nv, "正在重连蜂窝数据网络...", now_ms);
        break;
    case ACT_SIM_SET: {
        if (s->airplane_mode) {
            show_toast(nv, "请先关闭飞行模式再切换数据卡", now_ms);
            break;
        }
        if (ms_before(now_ms, s->sim_pend_until)) {
            show_toast(nv, "正在切换数据卡，请稍候...", now_ms);
            break;
        }
        const char *want = (param == 2) ? "internal" : "external";
        if (param == 1 && !s->has_external_sim) {
            show_toast(nv, "卡槽未检测到外插实体卡", now_ms);
            break;
        }
        if (param == 2 && !s->has_internal_sim) {
            show_toast(nv, "本机未检测到内置贴片卡", now_ms);
            break;
        }
        if (!strcmp(s->current_sim, want)) {
            show_toast(nv, param == 2 ? "当前已在使用内置贴片卡" : "当前已在使用外插实体卡", now_ms);
            break;
        }
        state_act_sim_switch(s, want, now_ms);
        show_toast(nv, param == 2 ? "正在切换至内置卡并自动重拨..." : "正在切换至外插卡并自动重拨...", now_ms);
        break;
    }
    case ACT_COVER_TOGGLE:
        s->cover_enabled = !s->cover_enabled;
        state_save_prefs(s);
        break;
    case ACT_LOCK_TOGGLE:
        s->lock_enabled = !s->lock_enabled;
        state_save_prefs(s);
        show_toast(nv, s->lock_enabled ? "锁屏密码已启用（默认 0000）" : "锁屏密码已关闭", now_ms);
        break;
    case ACT_BATPCT_TOGGLE:
        s->show_bat_pct = !s->show_bat_pct;
        state_save_prefs(s);
        break;
    case ACT_DT2W_TOGGLE:
        s->dt2w = !s->dt2w;
        state_save_prefs(s);
        show_toast(nv, s->dt2w ? "双击唤醒已启用" : "双击唤醒已关闭", now_ms);
        break;
    case ACT_UNIT_TOGGLE:
        s->unit_mb_s = !s->unit_mb_s;
        state_save_prefs(s);
        break;
    case ACT_CLEAN_MEM:
        state_act_drop_caches();
        show_toast(nv, "已释放系统缓存内存", now_ms);
        break;
    case ACT_VOICE_TOGGLE: {
        int next = !s->voice_enabled;
        state_act_voice_toggle(s, next, now_ms);
        show_toast(nv, next ? "正在启用 VoNR/VoLTE 语音..." : "正在关闭语音模块 (纯数据模式)...", now_ms);
        break;
    }
    case ACT_VOICE_ANSWER:
        state_act_voice_answer(s);
        show_toast(nv, "正在接听通话...", now_ms);
        break;
    case ACT_VOICE_DIVERT_VM:
        state_act_voice_divert_vm(s);
        show_toast(nv, "已转入语音留言答录", now_ms);
        break;
    case ACT_VOICE_HANGUP:
        state_act_voice_hangup(s);
        show_toast(nv, "已挂断通话", now_ms);
        break;
    case ACT_VOICE_MUTE:
        state_act_voice_mute(s);
        show_toast(nv, s->voice_muted ? "已静音上行麦克风" : "已恢复麦克风声音", now_ms);
        break;
    case ACT_VOICE_VM_READ:
        if (param >= 0 && param < s->vm_n) {
            char kbuf[NOTIF_KEY_CAP];
            make_vm_key(&s->vms[param], kbuf, sizeof(kbuf));
            dismiss_notif(nv, kbuf);
            state_act_voice_vm_read(s, s->vms[param].id);
            show_toast(nv, "已将留言标为已读（网页已同步）", now_ms);
        }
        break;
    case ACT_VOICE_CLEAR_BADGES: {
        char kbuf[NOTIF_KEY_CAP];
        for (int i = 0; i < s->vm_n; i++) {
            if (!s->vms[i].read) {
                make_vm_key(&s->vms[i], kbuf, sizeof(kbuf));
                dismiss_notif(nv, kbuf);
            }
        }
        for (int i = 0; i < s->call_hist_n; i++) {
            if (s->call_hist[i].missed && !s->call_hist[i].voicemail) {
                make_mcall_key(&s->call_hist[i], kbuf, sizeof(kbuf));
                dismiss_notif(nv, kbuf);
            }
        }
        if (s->voice_vm_unread > 0)
            state_act_voice_vm_read(s, "all");
        show_toast(nv, "已清除未读留言与未接来电提醒", now_ms);
        break;
    }
    case ACT_THEME_CYCLE:
        s->theme_idx = (s->theme_idx + 1) % gfx_theme_count();
        state_save_prefs(s);
        break;
    case ACT_THEME_SET:
        s->theme_idx = param;
        state_save_prefs(s);
        break;
    case ACT_BRIGHT_STEP:
        s->brightness += param;
        if (s->brightness < 5) s->brightness = 5;
        if (s->brightness > 100) s->brightness = 100;
        backlight_set(s->brightness);
        state_save_prefs(s);
        break;
    case ACT_BRIGHT_BAR: {
        int pct = ((tap_x - 68) * 100) / 184;
        if (pct < 5) pct = 5;
        if (pct > 100) pct = 100;
        s->brightness = pct;
        backlight_set(s->brightness);
        state_save_prefs(s);
        break;
    }
    case ACT_TIMEOUT_SET:
        s->timeout_sec = param;
        state_save_prefs(s);
        break;
    case ACT_POWER_MENU:
        nv->pwr_sheet = 1;
        nv->pwr_arm_act = 0;
        break;
    case ACT_PWR_SLEEP:
        nv->pwr_sheet = 0;
        nv->sleep_req = 1;
        (void)screen_on;
        break;
    case ACT_PWR_REBOOT:
    case ACT_PWR_STOCK:
    case ACT_PWR_OFF:
        if (nv->pwr_exec_act)
            break;
        if (nv->pwr_arm_act == act && ms_before(now_ms, nv->pwr_arm_until)) {
            nv->pwr_sheet = 0;
            nv->pwr_arm_act = 0;
            nv->pwr_exec_act = act;
            nv->pwr_exec_since = now_ms;
            if (act == ACT_PWR_REBOOT) {
                if (system("nohup sh -c 'sync; sleep 0.2; /sbin/reboot' >/dev/null 2>&1 </dev/null &") < 0) {}
            } else if (act == ACT_PWR_STOCK) {
                if (system("nohup sh -c '/usr/bin/u60-bootctl stock && sync && /sbin/reboot' >/dev/null 2>&1 </dev/null &") < 0) {}
            } else if (act == ACT_PWR_OFF) {
                if (system("nohup sh -c 'sync; sleep 0.2; /sbin/poweroff' >/dev/null 2>&1 </dev/null &") < 0) {}
            }
        } else {
            nv->pwr_arm_act = act;
            nv->pwr_arm_until = ms_deadline(now_ms, 3000);
        }
        break;
    case ACT_PIN_EDIT:
        nv->pin_edit = 1;
        nv->pin_err = 0;
        nv->pin_buf[0] = 0;
        break;
    case ACT_PIN_CANCEL:
        nv->pin_edit = 0;
        nv->pin_err = 0;
        nv->pin_buf[0] = 0;
        break;
    case ACT_PIN_DIGIT: {
        size_t l = strlen(nv->pin_buf);
        nv->pin_err = 0;
        if (l < 4) {
            nv->pin_buf[l] = (char)('0' + param);
            nv->pin_buf[l + 1] = 0;
            if (l + 1 == 4) {
                if (nv->pin_edit) {
                    snprintf(s->pin_code, sizeof(s->pin_code), "%s", nv->pin_buf);
                    state_save_prefs(s);
                    nv->pin_edit = 0;
                    nv->pin_buf[0] = 0;
                    show_toast(nv, "4 位锁屏密码已保存生效", now_ms);
                } else if (!strcmp(nv->pin_buf, s->pin_code)) {
                    nv->locked = 0;
                    nv->pin_buf[0] = 0;
                    apply_cover_target(nv, s, now_ms);
                } else {
                    nv->pin_err = 1;
                    nv->pin_buf[0] = 0;
                }
            }
        }
        break;
    }
    case ACT_PIN_DEL: {
        size_t l = strlen(nv->pin_buf);
        if (l > 0) nv->pin_buf[l - 1] = 0;
        break;
    }
    default:
        break;
    }
}

static void reset_shade_state(ui_nav_t *nv)
{
    nv->in_shade = 0;
    nv->shade_y = -(float)GFX_H;
    nv->shade_anim = 0;
    nv->shade_swipe_idx = -1;
    nv->shade_notif_dx = 0;
}

static void delete_shade_notif_at(ui_nav_t *nv, const u60_state_t *s, int idx, uint32_t now_ms)
{
    if (idx < 0) return;
    char hm[16];
    fmt_clock(hm, sizeof(hm), NULL, 0);
    cover_notif_t notifs[MAX_NOTIFS];
    int n = build_cover_notifs(s, nv, hm, notifs, MAX_NOTIFS);
    if (idx >= n) return;
    dismiss_notif(nv, notifs[idx].key);
    if (nv->cover_notif_idx >= n - 1 && nv->cover_notif_idx > 0)
        nv->cover_notif_idx--;
    show_toast(nv, "已删除该条通知", now_ms);
}

static void enter_sleep_screen(gfx_ctx_t *g, drm_disp_t *disp, ui_nav_t *nv, u60_state_t *st,
                               int *screen_on, uint32_t now_ms)
{
    nv->sleep_req = 0;
    nv->pwr_sheet = 0;
    nv->qr_modal = 0;
    nv->apn_kb_open = 0;
    nv->pwr_arm_act = 0;
    nv->pin_edit = 0;
    nv->pin_buf[0] = 0;
    nv->has_cover_target = 0;
    nv->cover_tapped_key[0] = '\0';
    nv->cover_tapped_sms_idx = -1;
    g_woken_sms_ts[0] = '\0';
    reset_shade_state(nv);

    if (*screen_on && (st->cover_enabled || st->lock_enabled)) {
        sync_external_sms_state(nv);
        int need_switch = st->cover_enabled ? (!nv->in_cover || nv->cover_y != 0.0f) : (!nv->locked);
        nv->in_cover = st->cover_enabled ? 1 : 0;
        nv->cover_y = 0.0f;
        nv->cover_anim = 0;
        nv->locked = (!nv->in_cover && st->lock_enabled) ? 1 : 0;
        render_frame(g, nv, st, 0, now_ms);
        gfx_present(g, disp);
        if (need_switch)
            usleep(180000);
    }

    *screen_on = 0;
    backlight_off();
    /* Stage 1 (Shallow Sleep): Blank GRAM to pure black & pause 5s Sitronix ESD kthread
     * while keeping QPIC CRTC & tp-pwr-gpio (gpio89) ON so DT2W works 100% and wake takes
     * <25ms with 0 snow. Stage 2 (Deep Sleep via SIGUSR2 after 10min idle) shuts down QPIC/TP. */
    drm_disp_blank(disp);
    sysfs_write_fast(SITRONIX_STMT, "0\n");
    state_nbr_tick(st, 0, 0, now_ms);
    set_screen_power_vote(0);
}

static void wake_screen_now(gfx_ctx_t *g, drm_disp_t *disp, ui_nav_t *nv, u60_state_t *st,
                            int *screen_on, uint32_t *last_input_ms, uint32_t now_ms,
                            int for_pwr_sheet, int wake_wifi)
{
    int was_off = !(*screen_on);
    int was_deep = (was_off && ((disp && !disp->crtc_active) || g_in_deep_sleep));
    *screen_on = 1;
    *last_input_ms = now_ms;
    if (was_deep)
        backlight_off();
    set_screen_power_vote(1);
    reset_shade_state(nv);
    sync_external_sms_state(nv);
    state_force_poll(st, now_ms);
    if (was_off) {
        g_screen_wake_ms = now_ms ? now_ms : 1u;
        nv->in_cover = st->cover_enabled ? 1 : 0;
        nv->cover_y = 0.0f;
        nv->cover_anim = 0;
        nv->locked = (!nv->in_cover && st->lock_enabled) ? 1 : 0;
    }
    if (for_pwr_sheet) {
        /* Never clear nv->in_cover or nv->locked when opening power sheet — closing it must preserve lock! */
        nv->cover_y = 0.0f;
        nv->cover_anim = 0;
        nv->pwr_sheet = 1;
        nv->pwr_arm_act = 0;
    } else if (!was_off) {
        nv->in_cover = st->cover_enabled ? 1 : 0;
        nv->cover_y = 0.0f;
        nv->cover_anim = 0;
        nv->locked = (!nv->in_cover && st->lock_enabled) ? 1 : 0;
    }
    if (wake_wifi && state_wake_idle_wifi(st, now_ms)) {
        show_toast(nv, "已自动恢复 Wi-Fi 热点", now_ms);
    }
    if (was_off && g && disp) {
        render_frame(g, nv, st, 0, now_ms);
        gfx_present(g, disp);
        if (was_deep) {
            /* Cold-waking from 10-min Deep Sleep (panel GRAM lost power -> random SRAM snow):
             * disp->fb already holds our fresh UI frame; enable QPIC + flush DIRTYFB twice
             * + wait 2 VSYNC frames (35ms) while backlight=0 so 0 snow frames ever show! */
            drm_disp_resume(disp);
            sysfs_write_fast(SITRONIX_TS_DIR "/ts_suspend", "0\n");
            drm_disp_dirty(disp, 0, 0, disp->width - 1, disp->height - 1);
            usleep(35000);
        }
    }
    backlight_set(st->brightness);
    sysfs_write_fast(SITRONIX_TS_DIR "/gesture", st->dt2w ? "1\n" : "0\n");
    if (was_off)
        sysfs_write_fast(SITRONIX_STMT, "1\n");
}

int main(int argc, char **argv)
{
    const char *dump_bmp = NULL;
    int dump_page = 1;
    int dump_theme = -1;
    int dump_scroll = 0;
    int demo_mode = 0;
    int demo_rep = -1;
    int demo_data = -1;
    int demo_pkind = -1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dump-bmp") && i + 1 < argc) dump_bmp = argv[++i];
        else if (!strcmp(argv[i], "--page") && i + 1 < argc) dump_page = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--theme") && i + 1 < argc) dump_theme = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scroll") && i + 1 < argc) dump_scroll = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--demo")) demo_mode = 1;
        else if (!strcmp(argv[i], "--demo-rep") && i + 1 < argc) demo_rep = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--demo-data") && i + 1 < argc) demo_data = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--demo-pkind") && i + 1 < argc) demo_pkind = atoi(argv[++i]);
    }

    if (gfx_fonts_init() != 0) {
        fprintf(stderr, "u60-screen-ui: failed to initialize FreeType fonts\n");
        return 1;
    }

    static gfx_ctx_t g;
    static u60_state_t st;
    static ui_nav_t nv;

    if (!demo_mode) {
        /* Silence routine stock battery cycles KERN_INFO spam before initial sysfs poll */
        sysfs_write_fast("/sys/module/zte_power_class/parameters/debug_level", "4\n");
    }
    gfx_sync_custom_themes();
    state_init(&st);
    state_poll(&st, mono_ms());
    if (demo_mode) state_load_demo(&st);
    if (dump_bmp) {
        if (demo_rep >= 0 && demo_rep <= 2) {
            st.rep_state = demo_rep;
            st.rep_enabled = (demo_rep > 0) ? 1 : 0;
            st.rep_connected = (demo_rep == 1) ? 1 : 0;
            st.rep_internet_ready = (demo_rep == 1) ? 1 : 0;
            if (demo_rep > 0) {
                snprintf(st.rep_ssid, sizeof(st.rep_ssid), "Xiaomi_5G");
                snprintf(st.rep_band, sizeof(st.rep_band), "5G");
                st.rep_channel = 149;
                st.rep_has_sig = (demo_rep == 1) ? 1 : 0;
                st.rep_sig_dbm = -51;
                st.rep_rx_mbps = (demo_rep == 1) ? 1201 : 0;
                st.rep_tx_mbps = (demo_rep == 1) ? 1201 : 0;
                snprintf(st.rep_ipv4, sizeof(st.rep_ipv4), (demo_rep == 1) ? "192.168.31.86" : "");
            }
        }
        if (demo_data == 0) {
            st.data_enabled = 0; st.wan_up = 0; st.rx_bps = 0; st.tx_bps = 0;
        } else if (demo_data == 1) {
            st.data_enabled = 1; st.wan_up = 0; st.rx_bps = 0; st.tx_bps = 0;
        } else if (demo_data == 2) {
            st.data_enabled = 1; st.wan_up = 1; st.rx_bps = 0; st.tx_bps = 0;
        } else if (demo_data == 3) {
            st.data_enabled = 1; st.wan_up = 1; st.rx_bps = 15000000; st.tx_bps = 0;
        } else if (demo_data == 4) {
            st.data_enabled = 1; st.wan_up = 1; st.rx_bps = 15000000; st.tx_bps = 3500000;
        }
        if (demo_pkind == 0) {
            st.otg_out = 0; st.plugged = 0; st.charging = 0; st.chg_suspend = 0;
            snprintf(st.power_mode, sizeof(st.power_mode), "battery");
            st.bat_pct = 82; st.bat_power_w = 2.1; st.power_w = 2.1; st.usb_power_w = 0.0;
        } else if (demo_pkind == 1) {
            st.otg_out = 0; st.plugged = 1; st.charging = 1; st.chg_suspend = 0;
            snprintf(st.power_mode, sizeof(st.power_mode), "charging");
            st.bat_pct = 64; st.bat_power_w = 13.5; st.usb_power_w = 16.2; st.power_w = 16.2;
        } else if (demo_pkind == 2) {
            st.otg_out = 0; st.plugged = 1; st.charging = 0; st.chg_suspend = 1;
            snprintf(st.power_mode, sizeof(st.power_mode), "direct");
            st.bat_pct = 100; st.usb_voltage_mv = 5070; st.usb_power_w = 1.8; st.power_w = 1.8;
        } else if (demo_pkind == 3) {
            st.otg_out = 1; st.plugged = 0; st.charging = 0; st.rev_chg_mode = 2;
            snprintf(st.power_mode, sizeof(st.power_mode), "otg");
            st.bat_pct = 78; st.bat_power_w = 14.8; st.power_w = 14.8;
        }
    }
    if (dump_theme >= 0 && dump_theme < gfx_theme_count())
        st.theme_idx = dump_theme;

    memset(&nv, 0, sizeof(nv));
    nv.page = 1; /* Default center page = 首页 (1=网络 · 2=首页 · 3=WiFi) */
    nv.net_traf_scroll_x = NET_TRAF_MAX_SCROLL;
    nv.nbr_arm_pci = -1;
    nv.plmn_arm_idx = -1;
    nv.cover_tapped_sms_idx = -1;
    nv.shade_y = -(float)GFX_H;
    nv.shade_swipe_idx = -1;
    nv.wifi_band_tab = st.wf_en[1] ? 1 : (st.wf_en[0] ? 0 : 2);
    nv.in_cover = st.cover_enabled ? 1 : 0;
    nv.locked = (!nv.in_cover && st.lock_enabled) ? 1 : 0;
    if (!dump_bmp && !demo_mode) {
        g_persist_dismissed = 1;
        load_dismissed_notifs(&nv);
        load_read_sms(&nv);
        load_seen_notifs();
    } else if (demo_mode && st.sms_n >= 3) {
        /* Demo: mark oldest SMS read so 2 of 3 remain unread for badge & lockscreen verification */
        mark_sms_read(&nv, &st.sms[2]);
    }

    if (dump_bmp) {
        if (dump_page == -1) {
            nv.in_cover = 1;
        } else if (dump_page == -5) {
            nv.in_cover = 0;
            nv.locked = 1;
            snprintf(nv.pin_buf, sizeof(nv.pin_buf), "17");
        } else if (dump_page == -2 || dump_page == -3 || dump_page == -4) {
            nv.in_cover = 0; nv.locked = 0;
            nv.in_shade = 1; nv.shade_y = 0.0f;
            nv.shade_scroll_y = dump_scroll > 0 ? dump_scroll : 0;
            if (dump_page == -4) {
                st.airplane_mode = 1;
                st.registered = 0;
            }
            if (dump_page == -3) {
                char hm[16];
                fmt_clock(hm, sizeof(hm), NULL, 0);
                cover_notif_t notifs[MAX_NOTIFS];
                int n = build_cover_notifs(&st, &nv, hm, notifs, MAX_NOTIFS);
                for (int i = 0; i < n; i++) dismiss_notif(&nv, notifs[i].key);
            }
        } else if (dump_page >= 10) {
            nv.in_cover = 0; nv.locked = 0;
            if (dump_page == 129) {
                nv.subpage = SUB_NETMODE;
                snprintf(st.apn_mode, sizeof(st.apn_mode), "manual");
                snprintf(nv.apn_edit_buf, sizeof(nv.apn_edit_buf), "cmnet");
                nv.apn_kb_open = 1;
            } else if (dump_page == 130) {
                nv.subpage = SUB_NETMODE;
                nv.plmn_manual_tab = 1;
            } else {
                nv.subpage = dump_page - 10;
            }
            nv.scroll_y = dump_scroll > 0 ? dump_scroll : 0;
            if (nv.subpage == SUB_BANDLOCK) seed_band_masks(&nv, &st);
            if (dump_page == 29) {
                st.plmn_n = 0;
                nv.plmn_manual_tab = 0;
            } else if (dump_page == 130 && demo_mode && st.plmn_n == 0) {
                st.plmn_n = 3;
                snprintf(st.plmns[0].mcc, 8, "460"); snprintf(st.plmns[0].mnc, 8, "00");
                snprintf(st.plmns[0].plmn, 16, "460-00"); snprintf(st.plmns[0].name, 48, "中国移动");
                snprintf(st.plmns[0].rat, 16, "5G/4G"); st.plmns[0].current = 1; st.plmns[0].home = 1;
                snprintf(st.plmns[1].mcc, 8, "460"); snprintf(st.plmns[1].mnc, 8, "15");
                snprintf(st.plmns[1].plmn, 16, "460-15"); snprintf(st.plmns[1].name, 48, "中国广电");
                snprintf(st.plmns[1].rat, 16, "5G/4G"); st.plmns[1].home = 1;
                snprintf(st.plmns[2].mcc, 8, "460"); snprintf(st.plmns[2].mnc, 8, "11");
                snprintf(st.plmns[2].plmn, 16, "460-11"); snprintf(st.plmns[2].name, 48, "中国电信");
                snprintf(st.plmns[2].rat, 16, "5G/4G"); st.plmns[2].forbidden = 1;
            }
        } else {
            nv.in_cover = 0; nv.locked = 0;
            nv.page = dump_page;
        }
        render_frame(&g, &nv, &st, 0, mono_ms());
        int rc = gfx_dump_bmp(&g, dump_bmp);
        gfx_fonts_close();
        return rc == 0 ? 0 : 1;
    }

    if (pipe(g_wake_pipe) == 0) {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(g_wake_pipe[i], F_GETFL, 0);
            if (fl >= 0) fcntl(g_wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
            int fdfl = fcntl(g_wake_pipe[i], F_GETFD, 0);
            if (fdfl >= 0) fcntl(g_wake_pipe[i], F_SETFD, fdfl | FD_CLOEXEC);
        }
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGUSR1, on_wake_sig);
    signal(SIGUSR2, on_deepsleep_sig);
    unlink("/tmp/u60-wake-sms");
    unlink("/tmp/u60-wake-usb");
    unlink("/tmp/u60-screen.deep");

#ifdef __linux__
    int wms_fd = wms_qrtr_open();
    uint32_t wms_node = 0, wms_port = 0;
    uint16_t wms_txn = 1;
    int uev_fd = uevent_open();
    int pm_genl_fd = zte_pm_genl_open();
    int prev_usb_attached = probe_usb_hw_attached();
#else
    int wms_fd = -1;
    int uev_fd = -1;
    int pm_genl_fd = -1;
    int prev_usb_attached = 0;
#endif
    int usb_plug_wake_ev = 0;

    drm_disp_t disp;
    if (drm_disp_open_alloc(&disp) != 0) {
        fprintf(stderr, "u60-screen-ui: drm_disp_open_alloc failed\n");
        if (pm_genl_fd >= 0) close(pm_genl_fd);
        if (uev_fd >= 0) close(uev_fd);
        if (wms_fd >= 0) close(wms_fd);
        if (g_wake_pipe[0] >= 0) close(g_wake_pipe[0]);
        if (g_wake_pipe[1] >= 0) close(g_wake_pipe[1]);
        gfx_fonts_close();
        return 1;
    }

    touch_input_t touch;
    key_input_t   pkey;
    int has_touch = (touch_input_init(&touch, GFX_W, GFX_H) == 0);
    int has_key   = (key_input_init(&pkey) == 0);

    backlight_init();
    set_touch_hw_suspend(0, st.dt2w);
    set_screen_power_vote(1);
    g_screen_wake_ms = mono_ms();
    if (!g_screen_wake_ms) g_screen_wake_ms = 1u;

    /* Pre-render first Home/Cover frame into disp.fb BEFORE SETCRTC:
     * - When disp.was_active == 1 (live handoff from u60-bootsplash via DROP_MASTER),
     *   SETCRTC flips QPIC directly from bootsplash fb -> Home fb in 1 TE VSYNC without
     *   cutting vdd_vreg/avdd_vreg or re-running ili9341_on() (0 snow, 0 black flash!).
     * - When disp.was_active == 0 (cold panel bringup), mask backlight=0 until GRAM DMA
     *   settles for 2 VSYNC frames (35ms) so uninitialized SRAM snow is never visible! */
    render_frame(&g, &nv, &st, 0, mono_ms());
    gfx_stage_fb(&g, &disp);
    if (!disp.was_active)
        backlight_off();
    if (drm_disp_activate(&disp) != 0) {
        fprintf(stderr, "u60-screen-ui: drm_disp_activate failed\n");
        drm_disp_close(&disp);
        if (pm_genl_fd >= 0) close(pm_genl_fd);
        if (uev_fd >= 0) close(uev_fd);
        if (wms_fd >= 0) close(wms_fd);
        if (g_wake_pipe[0] >= 0) close(g_wake_pipe[0]);
        if (g_wake_pipe[1] >= 0) close(g_wake_pipe[1]);
        gfx_fonts_close();
        return 1;
    }
    if (!disp.was_active) {
        drm_disp_dirty(&disp, 0, 0, disp.width - 1, disp.height - 1);
        usleep(35000);
    }
    backlight_set(st.brightness);
    drm_disp_finish_handoff();

    int screen_on = 1;
    int passive_wake = 0;
    int dirty = 1;
    uint32_t last_input_ms = mono_ms();

    /* Reliable DT2W state */
    int sleep_was_pressed = 0;
    uint32_t last_sleep_down_ms = 0;
    int last_sleep_x = 0, last_sleep_y = 0;
    int swallow_until_release = 0;

    /* drag_mode: 0=undecided, 1=horiz, 2=vert, 3=noop, 4=cover_notif,
     * 5=shade_bright, 6=shade_open, 7=shade_notif_left, 8=shade_close, 9=shade_scroll */
    int t_active = 0, drag_mode = 0;
    int down_x = 0, down_y = 0, cur_x = 0, cur_y = 0, start_scroll = 0;
    uint32_t down_ms = 0;
    uint32_t last_anim_ms = mono_ms();

    /* Track top unread voicemail, missed call & woken SMS token so brand-new arrivals toast at most once */
    char prev_top_vm_id[48] = "";
    char prev_top_mc_key[NOTIF_KEY_CAP] = "";
    char last_wake_sms_tok[96] = "";
    if (st.sms_latest_time[0])
        snprintf(last_wake_sms_tok, sizeof(last_wake_sms_tok), "ts:%s", st.sms_latest_time);
    for (int i = 0; i < st.vm_n; i++) {
        if (!st.vms[i].read && st.vms[i].id[0]) {
            snprintf(prev_top_vm_id, sizeof(prev_top_vm_id), "%s", st.vms[i].id);
            break;
        }
    }
    for (int i = 0; i < st.call_hist_n; i++) {
        if (st.call_hist[i].missed && !st.call_hist[i].voicemail) {
            make_mcall_key(&st.call_hist[i], prev_top_mc_key, sizeof(prev_top_mc_key));
            break;
        }
    }

    while (!g_quit) {
        uint32_t now = mono_ms();
        uint32_t dt_anim = now - last_anim_ms;
        if (dt_anim < 4) dt_anim = 4;
        if (dt_anim > 34) dt_anim = 34;
        last_anim_ms = now;

        /* Wake screen immediately when USB is plugged in, or when a new SMS / Voice Call arrives */
        int wake_call = (access("/tmp/u60-wake-call", F_OK) == 0);
        int wake_sms  = (access("/tmp/u60-wake-sms", F_OK) == 0);
        int wake_usb  = usb_plug_wake_ev || (access("/tmp/u60-wake-usb", F_OK) == 0);
        usb_plug_wake_ev = 0;
        if (g_wake_sig || wake_sms || wake_call || wake_usb) {
            char wake_sms_tok[96] = "";
            g_wake_sig = 0;
            if (wake_usb) unlink("/tmp/u60-wake-usb");
            if (wake_sms) {
                FILE *wsf = fopen("/tmp/u60-wake-sms", "r");
                if (wsf) {
                    size_t rn = fread(wake_sms_tok, 1, sizeof(wake_sms_tok) - 1, wsf);
                    wake_sms_tok[rn] = '\0';
                    while (rn > 0 && (wake_sms_tok[rn - 1] == '\n' || wake_sms_tok[rn - 1] == '\r'))
                        wake_sms_tok[--rn] = '\0';
                    fclose(wsf);
                }
                unlink("/tmp/u60-wake-sms");
            }
            if (wake_call) unlink("/tmp/u60-wake-call");

            int is_dup_sms_wake = (wake_sms && !wake_call && !wake_usb && wake_sms_tok[0] &&
                                   strcmp(wake_sms_tok, last_wake_sms_tok) == 0);
            if (wake_sms_tok[0])
                snprintf(last_wake_sms_tok, sizeof(last_wake_sms_tok), "%s", wake_sms_tok);

            if (!is_dup_sms_wake) {
                if (wake_sms) {
                    if (!strncmp(wake_sms_tok, "ts:", 3) && wake_sms_tok[3])
                        snprintf(g_woken_sms_ts, sizeof(g_woken_sms_ts), "%s", wake_sms_tok + 3);
                    else if (st.sms_latest_time[0])
                        snprintf(g_woken_sms_ts, sizeof(g_woken_sms_ts), "%s", st.sms_latest_time);
                }
                nv.cover_notif_idx = 0;
                if (!screen_on) {
                    sleep_was_pressed = 0;
                    last_sleep_down_ms = 0;
                    swallow_until_release = 0;
                    t_active = 0;
                    drag_mode = 0;
                    passive_wake = 1;
                    if (has_touch) touch_input_clear_taps(&touch);
                    /* Wake idle Wi-Fi on Voice Call or USB plug-in; keep Wi-Fi asleep on passive SMS wake! */
                    wake_screen_now(&g, &disp, &nv, &st, &screen_on, &last_input_ms, now, 0,
                                    (wake_call || wake_usb) ? 1 : 0);
                } else {
                    last_input_ms = now;
                    sync_external_sms_state(&nv);
                    state_force_poll(&st, now);
                    if (wake_usb)
                        (void)state_wake_idle_wifi(&st, now);
                    if (wake_sms && !wake_call && !nv.in_cover && !nv.in_shade &&
                        nv.subpage != SUB_SMS && nv.subpage != SUB_SMS_DETAIL)
                        show_toast(&nv, "收到新短信", now);
                }
                if (wake_sms) {
                    st.sms_pend_until = ms_deadline(now, 1800);
                    state_request_sms_refresh();
                }
                dirty = 1;
            }
        }

        if (nv.sleep_req && screen_on) {
            t_active = 0;
            drag_mode = 0;
            sleep_was_pressed = 0;
            last_sleep_down_ms = 0;
            swallow_until_release = 0;
            enter_sleep_screen(&g, &disp, &nv, &st, &screen_on, now);
            dirty = 0;
        }

        int busy_anim = 0;
        if (screen_on) {
            int in_sheet_motion = !is_voice_call_active(&st) &&
                                  ((nv.in_cover && (nv.cover_anim != 0 || t_active)) ||
                                   (nv.shade_anim != 0));
            if (!in_sheet_motion) {
                int prev_reg = st.registered;
                if (sync_external_sms_state(&nv)) dirty = 1;
                if (state_poll(&st, now)) dirty = 1;
#ifdef __linux__
                if (!prev_reg && st.registered && wms_fd >= 0 && wms_port != 0)
                    wms_qrtr_arm(wms_fd, wms_node, wms_port, &wms_txn);
#endif
                {
                    char cur_vm_id[48] = "";
                    char cur_mc_key[NOTIF_KEY_CAP] = "";
                    int mc_inflight = is_mc_bark_inflight(&st);
                    for (int i = 0; i < st.vm_n; i++) {
                        if (!st.vms[i].read && st.vms[i].id[0]) {
                            snprintf(cur_vm_id, sizeof(cur_vm_id), "%s", st.vms[i].id);
                            break;
                        }
                    }
                    if (!mc_inflight) {
                        for (int i = 0; i < st.call_hist_n; i++) {
                            if (st.call_hist[i].missed && !st.call_hist[i].voicemail) {
                                make_mcall_key(&st.call_hist[i], cur_mc_key, sizeof(cur_mc_key));
                                break;
                            }
                        }
                    } else {
                        busy_anim = 1;
                    }
                    if (cur_vm_id[0] && strcmp(cur_vm_id, prev_top_vm_id) != 0) {
                        nv.cover_notif_idx = 0;
                        dirty = 1;
                        if (!nv.in_cover && !nv.in_shade && nv.subpage != SUB_VOICE_LOG)
                            show_toast(&nv, "收到新语音留言", now);
                    } else if (!mc_inflight && cur_mc_key[0] && strcmp(cur_mc_key, prev_top_mc_key) != 0 &&
                               !is_notif_dismissed(&nv, cur_mc_key)) {
                        nv.cover_notif_idx = 0;
                        dirty = 1;
                        if (!nv.in_cover && !nv.in_shade && nv.subpage != SUB_VOICE_LOG)
                            show_toast(&nv, "有新的未接来电", now);
                    }
                    snprintf(prev_top_vm_id, sizeof(prev_top_vm_id), "%s", cur_vm_id);
                    if (!mc_inflight)
                        snprintf(prev_top_mc_key, sizeof(prev_top_mc_key), "%s", cur_mc_key);
                }
                busy_anim = state_has_pending(&st, now);
                if (busy_anim) dirty = 1;
                state_nbr_tick(&st, nv.subpage == SUB_NBR, 1, now);
            }
            if (nv.toast[0] && !ms_before(now, nv.toast_until)) {
                nv.toast[0] = 0;
                nv.toast_until = 0;
                dirty = 1;
            }

            /* Snappy ~110ms 60 FPS cover slide-up with brisk exit acceleration */
            if (nv.in_cover && nv.cover_anim != 0) {
                float fscale = (float)dt_anim / 16.0f;
                if (nv.cover_anim == 1) {
                    float prog = -nv.cover_y / (float)GFX_H;
                    if (prog < 0.0f) prog = 0.0f;
                    float step = -(68.0f + prog * 34.0f);
                    nv.cover_y += step * fscale;
                    if (nv.cover_y <= -(float)(GFX_H - 12)) {
                        finish_cover_unlock(&nv, &st, now);
                    }
                } else {
                    float step = (0.0f - nv.cover_y) * 0.42f;
                    if (step < 22.0f) step = 22.0f;
                    nv.cover_y += step * fscale;
                    if (nv.cover_y >= -2.0f) {
                        nv.cover_y = 0.0f;
                        nv.cover_anim = 0;
                    }
                }
                dirty = 1;
            }

            /* Snappy ~110ms 60 FPS pull-down status bar open / close animation */
            if (!nv.in_cover && nv.shade_anim != 0) {
                float fscale = (float)dt_anim / 16.0f;
                if (nv.shade_anim == 1) {
                    float prog = (nv.shade_y + (float)GFX_H) / (float)GFX_H;
                    if (prog < 0.0f) prog = 0.0f;
                    nv.shade_y += (68.0f + prog * 34.0f) * fscale;
                    if (nv.shade_y >= -2.0f) {
                        nv.shade_y = 0.0f;
                        nv.in_shade = 1;
                        nv.shade_anim = 0;
                    }
                } else {
                    float prog = -nv.shade_y / (float)GFX_H;
                    if (prog < 0.0f) prog = 0.0f;
                    nv.shade_y -= (68.0f + prog * 34.0f) * fscale;
                    if (nv.shade_y <= -(float)(GFX_H - 8)) {
                        reset_shade_state(&nv);
                    }
                }
                dirty = 1;
            }

            int call_ui_live = is_voice_call_active(&st);
            if (call_ui_live) {
                last_input_ms = now;
                if (st.voice_vm_active || !strcmp(st.voice_state, "incoming") || !strcmp(st.voice_state, "dialing") || !strcmp(st.voice_state, "alerting"))
                    busy_anim = 1;
            }
            if (nv.pwr_exec_act) {
                last_input_ms = now;
                busy_anim = 1;
                dirty = 1;
            }

            int eff_timeout_sec = (st.timeout_sec > 0) ? st.timeout_sec : (passive_wake ? 30 : 0);
            if (eff_timeout_sec > 0 && !t_active && !st.st_running && !busy_anim && !call_ui_live &&
                nv.cover_anim == 0 && nv.shade_anim == 0 &&
                (now - last_input_ms) >= (uint32_t)eff_timeout_sec * 1000u) {
                t_active = 0;
                drag_mode = 0;
                passive_wake = 0;
                sleep_was_pressed = 0;
                last_sleep_down_ms = 0;
                swallow_until_release = 0;
                enter_sleep_screen(&g, &disp, &nv, &st, &screen_on, now);
                dirty = 0;
            }
        }

        if (screen_on && dirty && !nv.sleep_req) {
            int dx = 0;
            if (t_active && drag_mode == 1) {
                dx = cur_x - down_x;
            } else if (t_active && drag_mode == 4 && nv.in_cover) {
                dx = cur_x - down_x;
            }
            render_frame(&g, &nv, &st, dx, now);
            gfx_present(&g, &disp);
            dirty = 0;
        }

        struct pollfd pfds[6];
        int nfds = 0, idx_t = -1, idx_wp = -1, idx_wms = -1, idx_uev = -1, idx_pmg = -1;
        if (has_touch) { idx_t = nfds; pfds[nfds].fd = touch.fd; pfds[nfds].events = POLLIN; nfds++; }
        if (has_key)   { pfds[nfds].fd = pkey.fd;  pfds[nfds].events = POLLIN; nfds++; }
        if (g_wake_pipe[0] >= 0) { idx_wp  = nfds; pfds[nfds].fd = g_wake_pipe[0]; pfds[nfds].events = POLLIN; nfds++; }
        if (wms_fd >= 0)         { idx_wms = nfds; pfds[nfds].fd = wms_fd;         pfds[nfds].events = POLLIN; nfds++; }
        if (uev_fd >= 0)         { idx_uev = nfds; pfds[nfds].fd = uev_fd;         pfds[nfds].events = POLLIN; nfds++; }
        if (screen_on && pm_genl_fd >= 0) { idx_pmg = nfds; pfds[nfds].fd = pm_genl_fd; pfds[nfds].events = POLLIN; nfds++; }

        int anim_60fps = t_active || (nv.in_cover && nv.cover_anim != 0) || (nv.shade_anim != 0) || (nv.pwr_exec_act != 0);
        uint32_t render_elapsed = mono_ms() - now;
        int anim_wait = (render_elapsed >= 15) ? 1 : (int)(16 - render_elapsed);
        /* Pure event-driven blocking (-1 = 0 wakeups/hour!) when screen is off:
         * wakes solely on Power Key, DT2W touch, SIGUSR1, QRTR WMS SMS, or kernel USB uevent! */
        int timeout_ms = !screen_on ? -1 :
                         (nv.sleep_req ? 1 :
                         (anim_60fps ? anim_wait :
                         ((has_key && pkey.pressed) || busy_anim ? 33 :
                         (st.st_running ? 200 : 1000))));
        int pr = poll(pfds, (nfds_t)nfds, timeout_ms);
        now = mono_ms();

        if (pr > 0 && idx_wp >= 0 && (pfds[idx_wp].revents & POLLIN)) {
            char dbuf[32];
            while (read(g_wake_pipe[0], dbuf, sizeof(dbuf)) > 0) {}
        }
        if (g_deepsleep_sig) {
            g_deepsleep_sig = 0;
            if (!screen_on)
                enter_deep_sleep_hw(&disp, st.dt2w);
        }
#ifdef __linux__
        zte_pm_genl_drain(pm_genl_fd);
        (void)idx_pmg;
        if (pr > 0 && idx_wms >= 0 && (pfds[idx_wms].revents & POLLIN)) {
            wms_qrtr_on_readable(wms_fd, &wms_node, &wms_port, &wms_txn);
        }
        if (pr > 0 && idx_uev >= 0 && (pfds[idx_uev].revents & POLLIN)) {
            int uev_edge = uevent_on_readable(uev_fd, &prev_usb_attached);
            if (uev_edge > 0) {
                usb_plug_wake_ev = 1;
            } else if (uev_edge < 0 && screen_on) {
                state_force_poll(&st, now);
                dirty = 1;
            }
        }
#else
        (void)prev_usb_attached;
        (void)idx_uev;
        (void)idx_wms;
        (void)idx_pmg;
#endif

        if (has_key) {
            int kev = key_input_poll(&pkey, now);
            if (kev != KEY_EV_NONE && !nv.pwr_exec_act) {
                last_input_ms = now;
                passive_wake = 0;
                if (kev == KEY_EV_LONG) {
                    if (!screen_on && has_touch) {
                        swallow_until_release = touch.pressed ? 1 : 0;
                        touch_input_clear_taps(&touch);
                    }
                    wake_screen_now(&g, &disp, &nv, &st, &screen_on, &last_input_ms, now, 1, 1);
                    dirty = 1;
                } else if (kev == KEY_EV_SHORT) {
                    if (!screen_on) {
                        if (has_touch) {
                            swallow_until_release = touch.pressed ? 1 : 0;
                            touch_input_clear_taps(&touch);
                        }
                        wake_screen_now(&g, &disp, &nv, &st, &screen_on, &last_input_ms, now, 0, 1);
                        dirty = 1;
                    } else if (nv.pwr_sheet || nv.qr_modal || nv.apn_kb_open) {
                        nv.pwr_sheet = 0; nv.qr_modal = 0; nv.apn_kb_open = 0; dirty = 1;
                    } else {
                        t_active = 0;
                        drag_mode = 0;
                        sleep_was_pressed = 0;
                        last_sleep_down_ms = 0;
                        enter_sleep_screen(&g, &disp, &nv, &st, &screen_on, now);
                        dirty = 0;
                    }
                }
            }
        }

        if (pr > 0 && idx_t >= 0 && (pfds[idx_t].revents & POLLIN)) {
            int tx = 0, ty = 0, pressed = 0;
            touch_input_read(&touch, &tx, &ty, &pressed);

            if (!screen_on) {
                if (g_in_deep_sleep) {
                    /* In Stage 2 Deep Sleep (>=10min idle), ignore touch/DT2W even if s2idle
                     * briefly resumed on a background 5G packet; wake strictly via Power Key! */
                    last_sleep_down_ms = 0;
                    sleep_was_pressed = 0;
                    touch_input_clear_taps(&touch);
                    continue;
                }
                if (touch_input_take_swu_wake(&touch)) {
                    if (st.dt2w) {
                        last_sleep_down_ms = 0;
                        sleep_was_pressed = 0;
                        passive_wake = 0;
                        swallow_until_release = pressed ? 1 : 0;
                        touch_input_clear_taps(&touch);
                        wake_screen_now(&g, &disp, &nv, &st, &screen_on, &last_input_ms, now, 0, 1);
                        dirty = 0;
                    }
                    continue;
                }
                int qx = tx, qy = ty;
                int got_tap_down = 0;
                if (pressed && !sleep_was_pressed) {
                    got_tap_down = 1;
                } else if (!pressed && !sleep_was_pressed && touch_input_take_latest_tap(&touch, &qx, &qy)) {
                    got_tap_down = 1;
                }
                sleep_was_pressed = pressed;

                if (got_tap_down && st.dt2w) {
                    uint32_t dt_tap = now - last_sleep_down_ms;
                    int sdx = qx - last_sleep_x;
                    int sdy = qy - last_sleep_y;
                    if (last_sleep_down_ms != 0 && dt_tap >= 45 && dt_tap <= 650 &&
                        (sdx * sdx + sdy * sdy) <= (95 * 95)) {
                        last_sleep_down_ms = 0;
                        sleep_was_pressed = 0;
                        passive_wake = 0;
                        swallow_until_release = pressed ? 1 : 0;
                        touch_input_clear_taps(&touch);
                        wake_screen_now(&g, &disp, &nv, &st, &screen_on, &last_input_ms, now, 0, 1);
                        dirty = 0;
                        continue;
                    }
                    last_sleep_down_ms = now;
                    last_sleep_x = qx;
                    last_sleep_y = qy;
                }
                if (!pressed)
                    touch_input_clear_taps(&touch);
                continue;
            }

            if (swallow_until_release) {
                if (!pressed) {
                    swallow_until_release = 0;
                    touch_input_clear_taps(&touch);
                }
                continue;
            }

            int modal_top = is_voice_call_active(&st) || nv.qr_modal || nv.pwr_sheet || nv.apn_kb_open || (nv.pwr_exec_act != 0);
            int can_pull_shade = (!modal_top && !nv.in_cover && !nv.locked && !nv.pin_edit);

            last_input_ms = now;
            passive_wake = 0;
            if (pressed && !t_active) {
                t_active = 1;
                drag_mode = 0;
                down_x = cur_x = tx;
                down_y = cur_y = ty;
                down_ms = now;
                start_scroll = nv.in_shade ? nv.shade_scroll_y :
                               ((!nv.in_cover && nv.subpage == SUB_NONE && nv.page == 0 && ty >= 364 && ty <= 458)
                                ? nv.net_traf_scroll_x : nv.scroll_y);
                nv.shade_swipe_idx = -1;
                nv.shade_notif_dx = 0;
                if (!modal_top && nv.in_cover && nv.cover_anim != 0)
                    nv.cover_anim = 0;
                if (!modal_top && nv.in_shade && nv.shade_anim == 0 &&
                    ty >= 96 && ty <= 148 && tx >= 14 && tx <= 306) {
                    drag_mode = 5;
                    int nb = calc_shade_brightness(tx);
                    if (nb != st.brightness) {
                        st.brightness = nb;
                        backlight_set(st.brightness);
                        dirty = 1;
                    }
                }
            } else if (pressed && t_active) {
                cur_x = tx;
                cur_y = ty;
                int dx = cur_x - down_x;
                int dy = cur_y - down_y;

                if (drag_mode == 5) {
                    int nb = calc_shade_brightness(cur_x);
                    if (nb != st.brightness) {
                        st.brightness = nb;
                        backlight_set(st.brightness);
                        dirty = 1;
                    }
                    continue;
                }

                if (drag_mode == 0 && (abs(dx) > 10 || abs(dy) > 10)) {
                    if (nv.qr_modal || nv.pwr_sheet || nv.pwr_exec_act || nv.locked || nv.pin_edit || is_voice_call_active(&st)) {
                        drag_mode = 3;
                    } else if (nv.in_cover) {
                        drag_mode = (down_y >= 285 && down_y <= 398 && abs(dx) > abs(dy)) ? 4 : 2;
                    } else if (nv.in_shade) {
                        if (down_y >= 182 && down_y <= 448 && abs(dx) > abs(dy)) {
                            drag_mode = 7;
                            int rel_y = down_y - 184 + nv.shade_scroll_y;
                            int r_idx = (rel_y >= 0 && (rel_y % 82) <= 78) ? (rel_y / 82) : -1;
                            nv.shade_swipe_idx = (r_idx >= 0 && r_idx < nv.cover_notif_cnt) ? r_idx : -1;
                        } else if (down_y >= 444 && dy < -8) {
                            drag_mode = 8;
                        } else if ((down_y < 182 || nv.shade_max_scroll == 0 ||
                                    (start_scroll >= nv.shade_max_scroll && dy < 0)) &&
                                   dy < -12 && abs(dy) >= abs(dx)) {
                            drag_mode = 8;
                        } else if (down_y >= 182 && down_y < 444 && nv.shade_max_scroll > 0) {
                            drag_mode = 9;
                        } else {
                            drag_mode = 3;
                        }
                    } else if (can_pull_shade &&
                               (down_y <= 38 || (nv.subpage == SUB_NONE && down_y <= 56)) &&
                               dy > 10 && dy > abs(dx)) {
                        drag_mode = 6;
                        nv.shade_anim = 0;
                    } else if (nv.subpage != SUB_NONE) {
                        drag_mode = (down_x < 32 && dx > abs(dy)) ? 1 : 2;
                    } else if (nv.page == 0 && down_y >= 364 && down_y <= 458 && abs(dx) >= abs(dy)) {
                        drag_mode = 10;
                    } else {
                        drag_mode = (abs(dx) >= abs(dy)) ? 1 : 3;
                    }
                }

                if ((drag_mode == 1 && nv.subpage == SUB_NONE) || (drag_mode == 4 && nv.in_cover)) {
                    dirty = 1;
                } else if (drag_mode == 2 && nv.in_cover) {
                    float ny = (dy < 0) ? (float)dy : 0.0f;
                    if (ny < -(float)GFX_H) ny = -(float)GFX_H;
                    if (fabsf(ny - nv.cover_y) > 0.5f) {
                        nv.cover_y = ny;
                        dirty = 1;
                    }
                } else if (drag_mode == 2 && nv.subpage != SUB_NONE) {
                    int ns = start_scroll - dy;
                    if (ns < 0) ns = 0;
                    if (ns > nv.max_scroll_y) ns = nv.max_scroll_y;
                    if (ns != nv.scroll_y) { nv.scroll_y = ns; dirty = 1; }
                } else if (drag_mode == 6) {
                    float ny = (float)(cur_y - GFX_H);
                    if (ny < -(float)(GFX_H - 24)) ny = -(float)(GFX_H - 24);
                    if (ny > 0.0f) ny = 0.0f;
                    if (fabsf(ny - nv.shade_y) > 0.5f) {
                        nv.shade_y = ny;
                        dirty = 1;
                    }
                } else if (drag_mode == 7 && nv.in_shade) {
                    /* Swipe LEFT (< 0) tracks deletion; Swipe RIGHT (>= 0) is strictly 0px no-op */
                    int ndx = (dx < 0 && nv.shade_swipe_idx >= 0) ? dx : 0;
                    if (ndx != nv.shade_notif_dx) {
                        nv.shade_notif_dx = ndx;
                        dirty = 1;
                    }
                } else if (drag_mode == 8 && nv.in_shade) {
                    float ny = (down_y >= 444) ? (float)(cur_y - GFX_H) : (float)dy;
                    if (ny > 0.0f) ny = 0.0f;
                    if (ny < -(float)GFX_H) ny = -(float)GFX_H;
                    if (fabsf(ny - nv.shade_y) > 0.5f) {
                        nv.shade_y = ny;
                        dirty = 1;
                    }
                } else if (drag_mode == 9 && nv.in_shade) {
                    int ns = start_scroll - dy;
                    if (ns < 0) ns = 0;
                    if (ns > nv.shade_max_scroll) ns = nv.shade_max_scroll;
                    if (ns != nv.shade_scroll_y) { nv.shade_scroll_y = ns; dirty = 1; }
                } else if (drag_mode == 10 && nv.subpage == SUB_NONE && nv.page == 0) {
                    int ns = start_scroll - dx;
                    if (ns < 0) ns = 0;
                    if (ns > NET_TRAF_MAX_SCROLL) ns = NET_TRAF_MAX_SCROLL;
                    if (ns != nv.net_traf_scroll_x) { nv.net_traf_scroll_x = ns; dirty = 1; }
                }
            } else if (!pressed && t_active) {
                int dx = cur_x - down_x;
                int dy = cur_y - down_y;
                uint32_t dt = now - down_ms;
                t_active = 0;
                touch_input_clear_taps(&touch);

                if (modal_top) {
                    /* Top-priority modal (Incoming Call / Power Sheet / QR):
                     * Always route taps directly to modal hit-boxes regardless of nv.in_cover / nv.locked,
                     * and tolerate natural thumb roll across wide pill buttons! */
                    int prm = 0, prm2 = 0;
                    int act_dn = gfx_hit_test(&g, down_x, down_y, &prm);
                    int act_up = gfx_hit_test(&g, cur_x, cur_y, &prm2);
                    int act = ACT_NONE;
                    if (act_dn != ACT_NONE && (act_dn == act_up || (abs(dx) < 34 && abs(dy) < 34))) {
                        act = act_dn;
                    } else if (act_up != ACT_NONE && abs(dx) < 34 && abs(dy) < 34) {
                        act = act_up;
                        prm = prm2;
                    }
                    if (act != ACT_NONE) {
                        handle_action(act, prm, cur_x, &nv, &st, &screen_on, now);
                        if (!screen_on) {
                            sleep_was_pressed = 0;
                            last_sleep_down_ms = 0;
                            swallow_until_release = 0;
                        }
                    }
                    nv.shade_swipe_idx = -1;
                    nv.shade_notif_dx = 0;
                    drag_mode = 0;
                    dirty = 1;
                    continue;
                }

                if (nv.in_cover && (drag_mode == 2 || drag_mode == 4) &&
                    abs(dx) < 20 && abs(dy) < 20 && dt < 360) {
                    /* Slight finger roll during tap on Cover Screen -> treat as tap! */
                    nv.cover_y = 0.0f;
                    drag_mode = 0;
                } else if (nv.in_shade && (drag_mode == 7 || drag_mode == 8 || drag_mode == 9) &&
                           abs(dx) < 16 && abs(dy) < 16 && dt < 280) {
                    nv.shade_y = 0.0f;
                    nv.shade_swipe_idx = -1;
                    nv.shade_notif_dx = 0;
                    drag_mode = 0;
                }

                if (drag_mode == 5) {
                    state_save_prefs(&st);
                } else if (drag_mode == 6) {
                    int fast_down = (dt < 280 && dy > 22);
                    nv.shade_anim = (cur_y > 110 || fast_down) ? 1 : -1;
                } else if (drag_mode == 7 && nv.in_shade) {
                    if (nv.shade_swipe_idx >= 0 && (dx < -40 || (dt < 260 && dx < -24))) {
                        delete_shade_notif_at(&nv, &st, nv.shade_swipe_idx, now);
                    }
                    /* Note: dx > 0 (swipe right) intentionally performs NO operation */
                    nv.shade_swipe_idx = -1;
                    nv.shade_notif_dx = 0;
                } else if (drag_mode == 8 && nv.in_shade) {
                    int fast_up = (dt < 260 && dy < -22);
                    nv.shade_anim = (dy < -52 || fast_up) ? -1 : 1;
                } else if (drag_mode == 9 && nv.in_shade) {
                    /* Vertical scroll completed */
                } else if (drag_mode == 10 && nv.subpage == SUB_NONE && nv.page == 0) {
                    if (abs(dx) < 16 && abs(dy) < 16 && dt < 280) {
                        int prm = 0;
                        int act = gfx_hit_test(&g, cur_x, cur_y, &prm);
                        if (act != ACT_NONE) handle_action(act, prm, cur_x, &nv, &st, &screen_on, now);
                    } else if (dt < 240 && abs(dx) > 22) {
                        int ns = nv.net_traf_scroll_x - dx;
                        if (ns < 0) ns = 0;
                        if (ns > NET_TRAF_MAX_SCROLL) ns = NET_TRAF_MAX_SCROLL;
                        nv.net_traf_scroll_x = ns;
                    }
                } else if (nv.in_cover && drag_mode == 4) {
                    handle_cover_notif_swipe(&nv, &st, dx, now);
                } else if (nv.in_cover && drag_mode == 2) {
                    int fast_up = (dt < 260 && dy < -24);
                    if (dy < -58 || fast_up) {
                        nv.has_cover_target = 0;
                        nv.cover_anim = 1;
                    } else if (nv.cover_y < 0.0f) {
                        nv.cover_anim = -1;
                    }
                } else if (drag_mode == 1 && nv.subpage != SUB_NONE && dx > 55) {
                    handle_action(ACT_BACK_MAIN, 0, cur_x, &nv, &st, &screen_on, now);
                } else if (drag_mode == 1 && nv.subpage == SUB_NONE) {
                    int fast = (dt < 260 && abs(dx) > 26);
                    if (dx < -58 || (fast && dx < 0))
                        nv.page = (nv.page + 1) % NUM_PAGES;
                    else if (dx > 58 || (fast && dx > 0))
                        nv.page = (nv.page + NUM_PAGES - 1) % NUM_PAGES;
                } else if (abs(dx) < 20 && abs(dy) < 20) {
                    if (nv.in_cover && nv.cover_y < -6.0f) {
                        nv.cover_anim = -1;
                    } else {
                        int prm = 0;
                        int hit_x = (nv.in_cover || nv.in_shade) ? down_x : cur_x;
                        int hit_y = (nv.in_cover || nv.in_shade) ? down_y : cur_y;
                        int act = gfx_hit_test(&g, hit_x, hit_y, &prm);
                        if (act != ACT_NONE) {
                            handle_action(act, prm, hit_x, &nv, &st, &screen_on, now);
                            if (!screen_on) {
                                sleep_was_pressed = 0;
                                last_sleep_down_ms = 0;
                            }
                        }
                    }
                }
                nv.shade_swipe_idx = -1;
                nv.shade_notif_dx = 0;
                drag_mode = 0;
                dirty = 1;
            } else if (!pressed && !t_active) {
                /* Fast press+release within single poll cycle */
                int qx = 0, qy = 0, sx0, sy0, sx1, sy1;
                if (touch_input_take_latest_tap(&touch, &qx, &qy)) {
                    int prm = 0;
                    int act = gfx_hit_test(&g, qx, qy, &prm);
                    if (act != ACT_NONE) {
                        handle_action(act, prm, qx, &nv, &st, &screen_on, now);
                        if (!screen_on) {
                            sleep_was_pressed = 0;
                            last_sleep_down_ms = 0;
                        }
                        dirty = 1;
                    }
                } else if (touch_input_take_latest_stroke(&touch, &sx0, &sy0, &sx1, &sy1)) {
                    int sdx = sx1 - sx0, sdy = sy1 - sy0;
                    if (modal_top) {
                        int prm = 0, prm2 = 0;
                        int act0 = gfx_hit_test(&g, sx0, sy0, &prm);
                        int act1 = gfx_hit_test(&g, sx1, sy1, &prm2);
                        int act  = (act0 != ACT_NONE && (act0 == act1 || (abs(sdx) < 36 && abs(sdy) < 36))) ? act0
                                 : ((act1 != ACT_NONE && abs(sdx) < 36 && abs(sdy) < 36) ? (prm = prm2, act1) : ACT_NONE);
                        if (act != ACT_NONE) {
                            handle_action(act, prm, sx1, &nv, &st, &screen_on, now);
                            if (!screen_on) {
                                sleep_was_pressed = 0;
                                last_sleep_down_ms = 0;
                                swallow_until_release = 0;
                            }
                            dirty = 1;
                        }
                    } else if (abs(sdx) < 22 && abs(sdy) < 22) {
                        int prm = 0;
                        int act = gfx_hit_test(&g, sx0, sy0, &prm);
                        if (act != ACT_NONE) {
                            handle_action(act, prm, sx0, &nv, &st, &screen_on, now);
                            if (!screen_on) {
                                sleep_was_pressed = 0;
                                last_sleep_down_ms = 0;
                                swallow_until_release = 0;
                            }
                            dirty = 1;
                        }
                    } else if (nv.in_cover && sy0 >= 285 && sy0 <= 398 && abs(sdx) > abs(sdy) && abs(sdx) > 34) {
                        handle_cover_notif_swipe(&nv, &st, sdx, now);
                        dirty = 1;
                    } else if (nv.in_cover && sdy < -36) {
                        handle_action(ACT_EXIT_COVER, 0, sx1, &nv, &st, &screen_on, now);
                        dirty = 1;
                    } else if (nv.in_shade) {
                        if (sy0 >= 182 && sy0 <= 448 && abs(sdx) > abs(sdy)) {
                            if (sdx < -34) {
                                int rel_y = sy0 - 184 + nv.shade_scroll_y;
                                int r_idx = (rel_y >= 0 && (rel_y % 82) <= 78) ? (rel_y / 82) : -1;
                                delete_shade_notif_at(&nv, &st, r_idx, now);
                                dirty = 1;
                            }
                            /* sdx > 0 is strictly a no-op */
                        } else if (sdy < -34 && (sy0 >= 440 || sy0 < 182 || nv.shade_max_scroll == 0)) {
                            nv.shade_anim = -1;
                            dirty = 1;
                        }
                    } else if (can_pull_shade &&
                               (sy0 <= 42 || (nv.subpage == SUB_NONE && sy0 <= 56)) &&
                               sdy > 28 && sdy > abs(sdx)) {
                        if (nv.shade_y < -(float)(GFX_H - 28))
                            nv.shade_y = -(float)(GFX_H - 28);
                        nv.shade_anim = 1;
                        dirty = 1;
                    } else if (nv.subpage != SUB_NONE && nv.max_scroll_y > 0 &&
                               abs(sdy) > abs(sdx) && abs(sdy) > 20) {
                        int ns = nv.scroll_y - sdy * 2;
                        if (ns < 0) ns = 0;
                        if (ns > nv.max_scroll_y) ns = nv.max_scroll_y;
                        nv.scroll_y = ns;
                        dirty = 1;
                    } else if (nv.subpage == SUB_NONE && nv.page == 0 && sy0 >= 364 && sy0 <= 458 &&
                               abs(sdx) > abs(sdy) && abs(sdx) > 24) {
                        int ns = nv.net_traf_scroll_x - sdx * 2;
                        if (ns < 0) ns = 0;
                        if (ns > NET_TRAF_MAX_SCROLL) ns = NET_TRAF_MAX_SCROLL;
                        nv.net_traf_scroll_x = ns;
                        dirty = 1;
                    } else if (nv.subpage == SUB_NONE && abs(sdx) > abs(sdy) && abs(sdx) > 40) {
                        if (sdx < 0) nv.page = (nv.page + 1) % NUM_PAGES;
                        else if (sdx > 0) nv.page = (nv.page + NUM_PAGES - 1) % NUM_PAGES;
                        dirty = 1;
                    }
                }
                touch_input_clear_taps(&touch);
            }
        }
    }

    if (screen_on)
        set_touch_hw_suspend(0, st.dt2w);
    set_screen_power_vote(0);
    if (pm_genl_fd >= 0) close(pm_genl_fd);
    if (uev_fd >= 0) close(uev_fd);
    if (wms_fd >= 0) close(wms_fd);
    if (g_wake_pipe[0] >= 0) close(g_wake_pipe[0]);
    if (g_wake_pipe[1] >= 0) close(g_wake_pipe[1]);
    drm_disp_close(&disp);
    if (has_touch) touch_input_close(&touch);
    if (has_key)   key_input_close(&pkey);
    gfx_fonts_close();
    return 0;
}
