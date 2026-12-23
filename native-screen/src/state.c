/*
 * state.c - Non-blocking OpenWrt 25.12.6 Native Telemetry & Action Controller
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "state.h"
#include "gfx.h"
#include "json.h"
#include "backlight.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#define st_mtim st_mtimespec
#endif

#define STATE_PATH      "/tmp/u60-state.json"
#define VOICE_PATH      "/tmp/u60-voice-state.json"
#define VM_INDEX_PATH   "/data/openwrt-custom/state/voicemail/index.json"
#define VOICE_HIST_PATH "/data/openwrt-custom/state/voice-history.json"
#define NBR_PATH        "/tmp/u60-neighbors.json"
#define NBR_LEASE    "/tmp/u60-nbr-active"
#define SMS_CACHE    "/tmp/u60-scr-sms.json"
#define IPCHK_PATH   "/tmp/u60-ipcheck.json"
#define IPCHK_DONE   "/tmp/u60-ipcheck-done"
#define LATENCY_PATH "/tmp/u60-latency.json"
#define LATENCY_DONE "/tmp/u60-latency-done"
#define PLMN_PATH    "/tmp/u60-plmn-scan.json"
#define PLMN_DONE    "/tmp/u60-plmn-scan-done"
#define CHPROBE_PATH "/tmp/u60-chan-probe.json"
#define CHPROBE_DONE "/tmp/u60-chan-probe-done"
#define PREFS_PATH   "/data/openwrt-custom/state/screen.conf"
#define TRAFFIC_PATH "/data/openwrt-custom/state/traffic.dat"
#define BARK_CFG_PATH "/data/openwrt-custom/state/bark.json"
#define BS_PID_PATH   "/var/run/luci-speedtest/worker.pid"
#define BS_RUN_PATH   "/var/run/luci-speedtest/running.json"
#define BS_EVT_PATH   "/var/run/luci-speedtest/events.ndjson"
#define BS_RUNNER     "/usr/libexec/luci-speedtest/runner"
#define GESTURE_SYSFS "/sys/devices/platform/soc/9c0000.qcom,qupv3_0_geni_se/994000.i2c/i2c-1/1-0055/sitronix_ts_i2c.0/gesture"

static void sync_hw_dt2w(int dt2w)
{
    if (access("/tmp/u60-screen.awake", F_OK) != 0)
        return;
    FILE *fp = fopen(GESTURE_SYSFS, "w");
    if (fp) {
        fprintf(fp, "%d\n", dt2w ? 1 : 0);
        fclose(fp);
    }
}

static uint32_t g_last_poll_ms = 0;
static uint32_t g_last_hist_ms = 0;
static time_t   g_vc_sec = 0;
static long     g_vc_nsec = -1;
static off_t    g_vc_size = -1;
static time_t   g_bk_sec = 0;
static long     g_bk_nsec = -1;
static off_t    g_bk_size = -1;
static int      g_bk_has_cfg = 0;
static int      g_bk_auto_sms = 0;
static int      g_bk_auto_mc = 0;
static int      g_saved_wf_mask = 2; /* bit0=2.4G, bit1=5G, bit2=6G; default 5G */
static uint32_t g_last_nbr_poll_ms = 0;
static uint32_t g_last_nbr_lease_ms = 0;
static uint32_t g_nbr_left_ms = 0;
static int      g_nbr_requested = 0;
static uint32_t g_bs_launch_until = 0;
static uint32_t g_bs_stop_until = 0;
static int      g_bs_user_stopped = 0;
static ino_t    g_bs_ino = 0;
static off_t    g_bs_off = 0;
static int      g_bs_dl_cnt = 0;
static double   g_bs_dl_sum = 0.0;
static int      g_bs_ul_cnt = 0;
static double   g_bs_ul_sum = 0.0;
static ino_t    g_ip_ino = 0;
static time_t   g_ip_sec = 0;
static long     g_ip_nsec = -1;
static ino_t    g_lat_ino = 0;
static time_t   g_lat_sec = 0;
static long     g_lat_nsec = -1;
static time_t   g_plmn_sec = 0;
static long     g_plmn_nsec = -1;
static ino_t    g_chp_ino = 0;
static time_t   g_chp_sec = 0;
static long     g_chp_nsec = -1;

static void shell_sq_escape(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    size_t o = 0;
    if (o + 1 < cap) dst[o++] = '\'';
    if (src) {
        for (size_t i = 0; src[i]; i++) {
            if (src[i] == '\'') {
                if (o + 4 >= cap) break;
                memcpy(dst + o, "'\\''", 4);
                o += 4;
            } else {
                if (o + 2 >= cap) break;
                dst[o++] = src[i];
            }
        }
    }
    if (o + 1 < cap) dst[o++] = '\'';
    dst[o] = '\0';
}

static void run_bg(const char *cmd)
{
    char full[1024];
    snprintf(full, sizeof(full), "(%s) </dev/null >/dev/null 2>&1 &", cmd);
    if (system(full) < 0) {}
}

static int read_file_buf(const char *path, char *buf, size_t cap)
{
    FILE *fp = fopen(path, "r");
    if (!fp) { buf[0] = 0; return 0; }
    size_t n = fread(buf, 1, cap - 1, fp);
    fclose(fp);
    buf[n] = 0;
    return (int)n;
}

static long read_sysfs_long(const char *path, long def)
{
    char b[64];
    if (!read_file_buf(path, b, sizeof(b))) return def;
    char *e = NULL;
    long v = strtol(b, &e, 10);
    return (e != b) ? v : def;
}

static void push_hist(int *arr, int len, int val)
{
    memmove(arr, arr + 1, (size_t)(len - 1) * sizeof(int));
    arr[len - 1] = val;
}

static int sample_proc_cpu_pct(int fallback_pct)
{
    static uint64_t prev_total = 0;
    static uint64_t prev_idle  = 0;
    char buf[256];
    if (read_file_buf("/proc/stat", buf, sizeof(buf)) <= 8)
        return fallback_pct;
    unsigned long long u = 0, n = 0, sy = 0, id = 0, io = 0, irq = 0, sirq = 0, st = 0;
    if (sscanf(buf, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &u, &n, &sy, &id, &io, &irq, &sirq, &st) < 4)
        return fallback_pct;
    uint64_t total = (uint64_t)(u + n + sy + id + io + irq + sirq + st);
    uint64_t idle  = (uint64_t)(id + io);
    if (prev_total == 0 || total <= prev_total) {
        prev_total = total;
        prev_idle  = idle;
        return fallback_pct;
    }
    uint64_t dt = total - prev_total;
    uint64_t di = (idle >= prev_idle) ? (idle - prev_idle) : 0;
    prev_total = total;
    prev_idle  = idle;
    if (di > dt) di = dt;
    int pct = (int)(((dt - di) * 100ULL + dt / 2ULL) / dt);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

/* Locate matching '}' for an object starting at '{' */
static const char *find_obj_end(const char *p)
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

static const char *next_obj(const char *p, const char *limit)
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

static void escape_wifi_qr_field(const char *src, char *dst, size_t cap)
{
    if (!cap) return;
    size_t o = 0;
    for (const char *p = src ? src : ""; *p && o + 1 < cap; p++) {
        if ((*p == '\\' || *p == ';' || *p == ',' || *p == ':' || *p == '"') && o + 2 < cap)
            dst[o++] = '\\';
        dst[o++] = *p;
    }
    dst[o] = '\0';
}

void state_wifi_band_qr(const u60_state_t *s, int band_idx, char *out, size_t cap)
{
    if (band_idx < 0 || band_idx > 2) band_idx = 0;
    const char *ssid = s->wf_ssid[band_idx][0] ? s->wf_ssid[band_idx] :
                       (s->primary_ssid[0] ? s->primary_ssid : "Mwrt_U60Pro");
    const char *key  = s->wf_key[band_idx][0] ? s->wf_key[band_idx] : s->primary_key;
    const char *enc  = s->wf_enc[band_idx];
    const char *t = (!strcmp(enc, "none")) ? "nopass" : ((!strcmp(enc, "sae")) ? "SAE" : "WPA");
    char esc_ssid[128], esc_key[160];
    escape_wifi_qr_field(ssid, esc_ssid, sizeof(esc_ssid));
    escape_wifi_qr_field(key, esc_key, sizeof(esc_key));
    if (!strcmp(t, "nopass")) {
        snprintf(out, cap, "WIFI:T:nopass;S:%s;;", esc_ssid);
    } else {
        snprintf(out, cap, "WIFI:T:%s;S:%s;P:%s;;", t, esc_ssid, esc_key);
    }
}

static void build_wifi_qr_payload(u60_state_t *s)
{
    int idx = s->wf_en[1] ? 1 : (s->wf_en[2] ? 2 : 0);
    snprintf(s->primary_ssid, sizeof(s->primary_ssid), "%s",
             s->wf_ssid[idx][0] ? s->wf_ssid[idx] : "Mwrt_U60Pro");
    snprintf(s->primary_key, sizeof(s->primary_key), "%s", s->wf_key[idx]);
    state_wifi_band_qr(s, idx, s->qr_payload, sizeof(s->qr_payload));
}

static time_t g_prefs_sec = 0;
static long   g_prefs_nsec = -1;

static void load_prefs_file(u60_state_t *s)
{
    struct stat pst;
    if (stat(PREFS_PATH, &pst) == 0) {
        g_prefs_sec  = pst.st_mtim.tv_sec;
        g_prefs_nsec = pst.st_mtim.tv_nsec;
    }

    char buf[512];
    if (read_file_buf(PREFS_PATH, buf, sizeof(buf)) > 0) {
        char *line = strtok(buf, "\r\n");
        while (line) {
            int v;
            char sv[16];
            if (sscanf(line, "brightness=%d", &v) == 1 && v >= 5 && v <= 100) s->brightness = v;
            else if (sscanf(line, "timeout=%d", &v) == 1 && v >= 0) s->timeout_sec = v;
            else if (sscanf(line, "lock=%d", &v) == 1) s->lock_enabled = (v != 0);
            else if (sscanf(line, "dt2w=%d", &v) == 1) s->dt2w = (v != 0);
            else if (sscanf(line, "theme=%d", &v) == 1) s->theme_idx = v;
            else if (sscanf(line, "cover=%d", &v) == 1) s->cover_enabled = (v != 0);
            else if (sscanf(line, "unit=%d", &v) == 1) s->unit_mb_s = (v != 0);
            else if (sscanf(line, "batpct=%d", &v) == 1) s->show_bat_pct = (v != 0);
            else if (sscanf(line, "pin=%7s", sv) == 1 && strlen(sv) == 4) snprintf(s->pin_code, sizeof(s->pin_code), "%s", sv);
            line = strtok(NULL, "\r\n");
        }
    }
}

static void seed_recent_day_labels(u60_state_t *s)
{
    time_t now = time(NULL);
    for (int i = 0; i < RECENT_DAYS_CNT; i++) {
        int days_ago = (RECENT_DAYS_CNT - 1) - i;
        if (days_ago == 0) {
            snprintf(s->recent_day_labels[i], sizeof(s->recent_day_labels[i]), "今天");
        } else if (days_ago == 1) {
            snprintf(s->recent_day_labels[i], sizeof(s->recent_day_labels[i]), "昨天");
        } else if (now > 1700000000) {
            time_t ep = now - (time_t)days_ago * 86400;
            struct tm tmv;
            localtime_r(&ep, &tmv);
            snprintf(s->recent_day_labels[i], sizeof(s->recent_day_labels[i]),
                     "%02d/%02d", tmv.tm_mon + 1, tmv.tm_mday);
        } else {
            snprintf(s->recent_day_labels[i], sizeof(s->recent_day_labels[i]),
                     "%d天前", days_ago);
        }
    }
}

void state_init(u60_state_t *s)
{
    memset(s, 0, sizeof(*s));
    snprintf(s->operator_zh, sizeof(s->operator_zh), "中国移动");
    snprintf(s->operator_short, sizeof(s->operator_short), "移动");
    snprintf(s->sim_state, sizeof(s->sim_state), "ready");
    snprintf(s->sim_session, sizeof(s->sim_session), "external");
    snprintf(s->current_sim, sizeof(s->current_sim), "external");
    s->has_external_sim = 1;
    s->has_internal_sim = 0;
    snprintf(s->rat, sizeof(s->rat), "5G SA");
    snprintf(s->band, sizeof(s->band), "n28");
    snprintf(s->mode_pref, sizeof(s->mode_pref), "auto");
    snprintf(s->net_sel_mode, sizeof(s->net_sel_mode), "auto");
    snprintf(s->apn_mode, sizeof(s->apn_mode), "auto");
    snprintf(s->cfg_pdp, sizeof(s->cfg_pdp), "IPV4V6");
    snprintf(s->wan_ipv4, sizeof(s->wan_ipv4), "--");
    snprintf(s->power_mode, sizeof(s->power_mode), "battery");
    snprintf(s->wifi_country, sizeof(s->wifi_country), "US");
    snprintf(s->primary_ssid, sizeof(s->primary_ssid), "Mwrt_U60Pro");
    snprintf(s->pin_code, sizeof(s->pin_code), "0000");
    s->quota_gb = 200;
    s->reset_day = 1;
    s->warn_pct = 80;
    s->data_enabled = (access("/data/openwrt-custom/state/mobile-data.disabled", F_OK) != 0);
    s->voice_enabled = 1;
    snprintf(s->voice_state, sizeof(s->voice_state), "idle");
    s->st_src = 0;   /* cnspeed (全球网测) */
    s->st_mode = 0;  /* both (上下行) */
    s->st_dur = 10;  /* 10s */
    s->st_phase = 0;
    s->rsrp = -80;
    s->rsrq = -11;
    s->rssi = -65;
    s->bars = 4;
    s->bat_pct = 100;
    s->bat_cap_mah = 10000;
    s->bat_health_pct = 100;
    seed_recent_day_labels(s);
    s->theme_idx = 0;
    s->brightness = 65;
    s->timeout_sec = 120;
    s->cover_enabled = 1;
    s->lock_enabled = 0;
    s->dt2w = 1;
    s->unit_mb_s = 0;
    s->show_bat_pct = 1;

    load_prefs_file(s);
    sync_hw_dt2w(s->dt2w);
    build_wifi_qr_payload(s);
}

void state_save_prefs(const u60_state_t *s)
{
    mkdir("/data/openwrt-custom/state", 0755);
    FILE *fp = fopen(PREFS_PATH ".tmp", "w");
    if (!fp) return;
    fprintf(fp,
            "brightness=%d\ntimeout=%d\nlock=%d\ndt2w=%d\ntheme=%d\ncover=%d\nunit=%d\nbatpct=%d\npin=%s\n",
            s->brightness, s->timeout_sec, s->lock_enabled ? 1 : 0, s->dt2w ? 1 : 0,
            s->theme_idx, s->cover_enabled ? 1 : 0, s->unit_mb_s ? 1 : 0,
            s->show_bat_pct ? 1 : 0, s->pin_code);
    fclose(fp);
    rename(PREFS_PATH ".tmp", PREFS_PATH);
    sync_hw_dt2w(s->dt2w);
    struct stat pst;
    if (stat(PREFS_PATH, &pst) == 0) {
        g_prefs_sec  = pst.st_mtim.tv_sec;
        g_prefs_nsec = pst.st_mtim.tv_nsec;
    }
}

int state_has_pending(const u60_state_t *s, uint32_t now_ms)
{
    for (int i = 0; i < 3; i++) {
        if (ms_before(now_ms, s->wf_pend_until[i])) return 1;
    }
    if (ms_before(now_ms, s->wf_cfg_pend_until)) return 1;
    if (ms_before(now_ms, s->nfc_pend_until)) return 1;
    if (ms_before(now_ms, s->data_pend_until)) return 1;
    if (ms_before(now_ms, s->air_pend_until)) return 1;
    if (ms_before(now_ms, s->rev_chg_pend_until)) return 1;
    if (ms_before(now_ms, s->st_cfg_pend_until)) return 1;
    if (s->st_running && s->st_phase <= 1) return 1;
    if (ms_before(now_ms, s->traf_pend_until)) return 1;
    if (ms_before(now_ms, s->cell_lock_pend_until)) return 1;
    if (ms_before(now_ms, s->sim_pend_until)) return 1;
    if (ms_before(now_ms, s->mdm_pend_until)) return 1;
    if (ms_before(now_ms, s->band_pend_until)) return 1;
    if (ms_before(now_ms, s->plmn_reg_pend_until)) return 1;
    if (ms_before(now_ms, s->apn_pend_until)) return 1;
    if (s->plmn_scanning || ms_before(now_ms, s->plmn_scan_pend_until)) return 1;
    if (s->chprobe_scanning || ms_before(now_ms, s->chprobe_pend_until)) return 1;
    if (ms_before(now_ms, s->reconn_pend_until)) return 1;
    if (ms_before(now_ms, s->ambr_pend_until)) return 1;
    if (s->ipchk_loading && ms_before(now_ms, s->ipchk_pend_until)) return 1;
    if (s->lat_loading && ms_before(now_ms, s->lat_pend_until)) return 1;
    if (ms_before(now_ms, s->bark_test_pend_until)) return 1;
    if (ms_before(now_ms, s->sms_pend_until)) return 1;
    if (ms_before(now_ms, s->voice_pend_until)) return 1;
    if (s->nbr_sweeping || ms_before(now_ms, s->nbr_sweep_pend_until)) return 1;
    return 0;
}

static int mode_pref_code(const char *m)
{
    if (!m) return 0;
    if (!strcmp(m, "nr_only") || !strcmp(m, "5g_sa")) return 1;
    if (!strcmp(m, "lte_only") || !strcmp(m, "4g_only") || !strcmp(m, "lte")) return 2;
    if (!strcmp(m, "5g_4g") || !strcmp(m, "5g_nsa")) return 3;
    return 0;
}

static int same_mode_pref(const char *a, const char *b)
{
    return mode_pref_code(a) == mode_pref_code(b);
}

static void parse_wifi_radio(const char *radios_js, const char *key, u60_state_t *s, int idx, uint32_t now_ms)
{
    char rbuf[1024], lbuf[512], v[32];
    if (!json_get(radios_js, key, rbuf, sizeof(rbuf))) return;
    int live_en = s->wf_en[idx];
    int live_up = s->wf_up[idx];
    if (json_get(rbuf, "enabled", v, sizeof(v))) live_en = (!strcmp(v, "true") || !strcmp(v, "1"));
    if (json_get(rbuf, "active", v, sizeof(v)))  live_up = (!strcmp(v, "true") || !strcmp(v, "1"));

    json_get(rbuf, "ssid", s->wf_ssid[idx], sizeof(s->wf_ssid[idx]));
    json_get(rbuf, "key",  s->wf_key[idx],  sizeof(s->wf_key[idx]));
    json_get(rbuf, "encryption", s->wf_enc[idx], sizeof(s->wf_enc[idx]));
    int live_ch = (int)json_get_int(rbuf, "channel", idx == 0 ? 11 : (idx == 1 ? 36 : 37));
    int live_txp  = (int)json_get_int(rbuf, "txpower", 20);
    if (ms_before(now_ms, s->wf_cfg_pend_until) && s->wf_pend_txp > 0) {
        if ((now_ms - s->wf_cfg_cmd_ms) >= 3200 && live_txp == s->wf_pend_txp) {
            s->wf_pend_txp = 0;
            s->wf_txp[idx] = live_txp;
        } else {
            s->wf_txp[idx] = s->wf_pend_txp;
        }
    } else {
        s->wf_txp[idx] = live_txp;
    }

    if (json_get(rbuf, "htmode", v, sizeof(v))) {
        if (strstr(v, "320")) s->wf_bw[idx] = 320;
        else if (strstr(v, "160")) s->wf_bw[idx] = 160;
        else if (strstr(v, "80"))  s->wf_bw[idx] = 80;
        else if (strstr(v, "40"))  s->wf_bw[idx] = 40;
        else s->wf_bw[idx] = 20;
    }
    if (json_get(rbuf, "live", lbuf, sizeof(lbuf)) && strcmp(lbuf, "null") != 0) {
        live_ch = (int)json_get_int(lbuf, "channel", live_ch);
        s->wf_bw[idx] = (int)json_get_int(lbuf, "width_mhz", s->wf_bw[idx]);
    }
    if (ms_before(now_ms, s->wf_cfg_pend_until) && s->wf_pend_ch[idx] > 0) {
        if ((now_ms - s->wf_cfg_cmd_ms) >= 2000 && live_ch == s->wf_pend_ch[idx]) {
            s->wf_pend_ch[idx] = 0;
            s->wf_ch[idx] = live_ch;
        } else {
            s->wf_ch[idx] = s->wf_pend_ch[idx];
        }
    } else {
        s->wf_pend_ch[idx] = 0;
        s->wf_ch[idx] = live_ch;
    }

    if (ms_before(now_ms, s->wf_pend_until[idx])) {
        if ((now_ms - s->wf_cmd_ms) >= 2500 &&
            live_en == s->wf_pend_val[idx] && live_up == s->wf_pend_val[idx]) {
            s->wf_pend_until[idx] = 0;
            s->wf_en[idx] = live_en;
            s->wf_up[idx] = live_up;
        } else {
            s->wf_en[idx] = s->wf_pend_val[idx];
            s->wf_up[idx] = s->wf_pend_val[idx];
        }
    } else {
        s->wf_pend_until[idx] = 0;
        s->wf_en[idx] = live_en;
        s->wf_up[idx] = live_up;
    }
}

static void parse_sms_cache(u60_state_t *s)
{
    static char buf[65536];
    if (read_file_buf(SMS_CACHE, buf, sizeof(buf)) <= 10) return;
    static char arr[61440];
    if (!json_get(buf, "messages", arr, sizeof(arr))) return;
    s->sms_n = 0;
    const char *p = arr;
    const char *lim = arr + strlen(arr);
    while (s->sms_n < MAX_SMS_ITEMS && (p = next_obj(p, lim)) != NULL) {
        const char *e = find_obj_end(p);
        if (!e) break;
        char item[4096];
        size_t l = (size_t)(e - p + 1);
        if (l >= sizeof(item)) l = sizeof(item) - 1;
        memcpy(item, p, l);
        item[l] = 0;
        u60_sms_t *m = &s->sms[s->sms_n++];
        memset(m, 0, sizeof(*m));
        json_get(item, "id", m->id, sizeof(m->id));
        json_get(item, "sender", m->sender, sizeof(m->sender));
        json_get(item, "time", m->time, sizeof(m->time));
        json_get(item, "code", m->code, sizeof(m->code));
        json_get(item, "text", m->text, sizeof(m->text));
        p = e + 1;
    }
}

static void parse_voicemail_index(u60_state_t *s)
{
    static char buf[32768];
    s->vm_n = 0;
    s->voice_vm_unread = 0;
    if (read_file_buf(VM_INDEX_PATH, buf, sizeof(buf)) <= 2) return;
    const char *p = buf;
    const char *lim = buf + strlen(buf);
    char v[32];
    while (s->vm_n < MAX_VM_ITEMS_UI && (p = next_obj(p, lim)) != NULL) {
        const char *e = find_obj_end(p);
        if (!e) break;
        char item[512];
        size_t l = (size_t)(e - p + 1);
        if (l >= sizeof(item)) l = sizeof(item) - 1;
        memcpy(item, p, l);
        item[l] = 0;
        u60_voicemail_t vm;
        memset(&vm, 0, sizeof(vm));
        json_get(item, "id", vm.id, sizeof(vm.id));
        json_get(item, "number", vm.number, sizeof(vm.number));
        json_get(item, "time", vm.time, sizeof(vm.time));
        vm.duration_sec = (int)json_get_int(item, "duration_sec", 0);
        if (json_get(item, "read", v, sizeof(v)))
            vm.read = (!strcmp(v, "true") || !strcmp(v, "1"));
        if (vm.id[0]) {
            if (!vm.read) s->voice_vm_unread++;
            s->vms[s->vm_n++] = vm;
        }
        p = e + 1;
    }
}

static void parse_voice_history(u60_state_t *s)
{
    static char buf[32768];
    s->call_hist_n = 0;
    if (read_file_buf(VOICE_HIST_PATH, buf, sizeof(buf)) <= 2) return;
    const char *p = buf;
    const char *lim = buf + strlen(buf);
    char v[32];
    while (s->call_hist_n < MAX_CALL_HIST_UI && (p = next_obj(p, lim)) != NULL) {
        const char *e = find_obj_end(p);
        if (!e) break;
        char item[512];
        size_t l = (size_t)(e - p + 1);
        if (l >= sizeof(item)) l = sizeof(item) - 1;
        memcpy(item, p, l);
        item[l] = 0;
        u60_call_hist_t ch;
        memset(&ch, 0, sizeof(ch));
        json_get(item, "dir", ch.dir, sizeof(ch.dir));
        json_get(item, "number", ch.number, sizeof(ch.number));
        json_get(item, "time", ch.time, sizeof(ch.time));
        json_get(item, "rat", ch.rat, sizeof(ch.rat));
        ch.duration_sec = (int)json_get_int(item, "duration_sec", 0);
        if (json_get(item, "missed", v, sizeof(v)))
            ch.missed = (!strcmp(v, "true") || !strcmp(v, "1"));
        if (json_get(item, "voicemail", v, sizeof(v)))
            ch.voicemail = (!strcmp(v, "true") || !strcmp(v, "1"));
        if (ch.number[0] || ch.time[0])
            s->call_hist[s->call_hist_n++] = ch;
        p = e + 1;
    }
}

static const char *bs_src_code(int idx)
{
    static const char *const codes[4] = { "cnspeed", "auto", "ookla", "cdn" };
    return (idx >= 0 && idx < 4) ? codes[idx] : "cnspeed";
}

static const char *bs_src_label(const char *code)
{
    if (!code || !code[0]) return "";
    if (!strcmp(code, "cnspeed")) return "全球网测";
    if (!strcmp(code, "auto"))    return "自动择优";
    if (!strcmp(code, "ookla"))   return "Ookla";
    if (!strcmp(code, "cdn"))     return "CDN";
    return code;
}

static int bs_src_to_idx(const char *code)
{
    if (!code) return 0;
    if (!strcmp(code, "cnspeed")) return 0;
    if (!strcmp(code, "auto"))    return 1;
    if (!strcmp(code, "ookla"))   return 2;
    if (!strcmp(code, "cdn"))     return 3;
    return 0;
}

static const char *bs_mode_code(int idx)
{
    static const char *const codes[3] = { "both", "down", "up" };
    return (idx >= 0 && idx < 3) ? codes[idx] : "both";
}

static int is_bs_worker_alive(void)
{
    char pbuf[32], ep[64], lnk[192];
    if (read_file_buf(BS_PID_PATH, pbuf, sizeof(pbuf)) <= 0)
        return 0;
    int pid = atoi(pbuf);
    if (pid <= 1)
        return 0;
    snprintf(ep, sizeof(ep), "/proc/%d/exe", pid);
    ssize_t r = readlink(ep, lnk, sizeof(lnk) - 1);
    if (r <= 0)
        return 0;
    lnk[r] = '\0';
    return (strstr(lnk, "better-speedtest") != NULL);
}

static void extract_bs_node_title(const char *msg, char *out, size_t cap)
{
    if (!out || !cap) return;
    out[0] = '\0';
    if (!msg || !msg[0]) return;
    const char *cut = strstr(msg, " ping=");
    const char *c2  = strstr(msg, " 下载中");
    const char *c3  = strstr(msg, " 上传中");
    if (c2 && (!cut || c2 < cut)) cut = c2;
    if (c3 && (!cut || c3 < cut)) cut = c3;
    /* Also trim trailing " IP:port" token if present */
    for (const char *p = msg; p && *p && (!cut || p < cut); p++) {
        if (*p == ' ' && p[1] >= '0' && p[1] <= '9') {
            const char *q = p + 1;
            int dots = 0, colons = 0;
            while (*q && *q != ' ') {
                if (*q == '.') dots++;
                else if (*q == ':') colons++;
                q++;
            }
            if ((dots >= 3 && colons == 1) || colons >= 2) {
                cut = p;
                break;
            }
        }
    }
    size_t len = cut ? (size_t)(cut - msg) : strlen(msg);
    while (len > 0 && msg[len - 1] == ' ') len--;
    if (len >= cap) len = cap - 1;
    memcpy(out, msg, len);
    out[len] = '\0';
}

static void parse_bs_event_line(u60_state_t *s, const char *line)
{
    char ph[24] = "", msg[160] = "", v[48] = "";
    if (!json_get(line, "phase", ph, sizeof(ph)))
        return;

    if (!strcmp(ph, "start") || !strcmp(ph, "geo")) {
        if (s->st_phase < 2) s->st_phase = 1;
        if (json_get(line, "msg", msg, sizeof(msg)) && msg[0]) {
            if (!strncmp(msg, "iface=", 6))
                snprintf(s->st_meta, sizeof(s->st_meta), "正在定位运营商与就近节点…");
            else
                snprintf(s->st_meta, sizeof(s->st_meta), "%s", msg);
        }
        return;
    }

    if (!strcmp(ph, "node")) {
        if (json_get(line, "msg", msg, sizeof(msg)) && msg[0]) {
            const char *pp = strstr(msg, "ping=");
            if (pp) {
                double pms = atof(pp + 5);
                if (pms > 0.0) s->st_ping_ms = pms;
            }
            char nd[64];
            extract_bs_node_title(msg, nd, sizeof(nd));
            if (nd[0]) snprintf(s->st_node, sizeof(s->st_node), "%s", nd);
            if (strstr(msg, "下载中") && s->st_phase < 2) {
                s->st_phase = 2;
                s->st_cur_mbps = 0.0;
                s->st_peak_mbps = 0.0;
                memset(s->st_hist, 0, sizeof(s->st_hist));
            } else if (strstr(msg, "上传中") && s->st_phase < 3) {
                s->st_phase = 3;
                s->st_cur_mbps = 0.0;
                s->st_peak_mbps = 0.0;
                memset(s->st_hist, 0, sizeof(s->st_hist));
            }
        }
        return;
    }

    if (!strcmp(ph, "download")) {
        if (s->st_phase != 2) {
            s->st_phase = 2;
            s->st_peak_mbps = 0.0;
            memset(s->st_hist, 0, sizeof(s->st_hist));
        }
        double mbps = json_get(line, "mbps", v, sizeof(v)) ? atof(v) : 0.0;
        double pk   = json_get(line, "peak", v, sizeof(v)) ? atof(v) : 0.0;
        if (mbps < 0.0) mbps = 0.0;
        if (pk < mbps) pk = mbps;
        s->st_cur_mbps = mbps;
        g_bs_dl_sum += mbps;
        g_bs_dl_cnt++;
        s->st_dl_mbps = g_bs_dl_sum / (double)g_bs_dl_cnt;
        if (pk > s->st_dl_peak) s->st_dl_peak = pk;
        s->st_peak_mbps = s->st_dl_peak;
        push_hist(s->st_hist, 32, (int)(mbps * 10.0 + 0.5));
        return;
    }

    if (!strcmp(ph, "upload")) {
        if (s->st_phase != 3) {
            s->st_phase = 3;
            s->st_peak_mbps = 0.0;
            memset(s->st_hist, 0, sizeof(s->st_hist));
        }
        double mbps = json_get(line, "mbps", v, sizeof(v)) ? atof(v) : 0.0;
        double pk   = json_get(line, "peak", v, sizeof(v)) ? atof(v) : 0.0;
        if (mbps < 0.0) mbps = 0.0;
        if (pk < mbps) pk = mbps;
        s->st_cur_mbps = mbps;
        g_bs_ul_sum += mbps;
        g_bs_ul_cnt++;
        s->st_ul_mbps = g_bs_ul_sum / (double)g_bs_ul_cnt;
        if (pk > s->st_ul_peak) s->st_ul_peak = pk;
        s->st_peak_mbps = s->st_ul_peak;
        push_hist(s->st_hist, 32, (int)(mbps * 10.0 + 0.5));
        return;
    }

    if (!strcmp(ph, "result")) {
        s->st_phase = 4;
        if (json_get(line, "dl_avg", v, sizeof(v)))  s->st_dl_mbps   = atof(v);
        if (json_get(line, "dl_peak", v, sizeof(v))) s->st_dl_peak   = atof(v);
        if (json_get(line, "ul_avg", v, sizeof(v)))  s->st_ul_mbps   = atof(v);
        if (json_get(line, "ul_peak", v, sizeof(v))) s->st_ul_peak   = atof(v);
        if (json_get(line, "ping", v, sizeof(v)))    s->st_ping_ms   = atof(v);
        if (json_get(line, "jitter", v, sizeof(v)))  s->st_jitter_ms = atof(v);
        if (json_get(line, "node", msg, sizeof(msg)) && msg[0])
            snprintf(s->st_node, sizeof(s->st_node), "%s", msg);
        char ulm[64] = "";
        s->st_ul_na = (json_get(line, "ul_msg", ulm, sizeof(ulm)) && ulm[0] != '\0');
        char src_s[24] = "", car_s[32] = "", city_s[32] = "";
        json_get(line, "source", src_s, sizeof(src_s));
        json_get(line, "carrier", car_s, sizeof(car_s));
        json_get(line, "city", city_s, sizeof(city_s));
        const char *sl = bs_src_label(src_s);
        if (sl[0] && car_s[0] && city_s[0])
            snprintf(s->st_meta, sizeof(s->st_meta), "%s · %s · %s", sl, car_s, city_s);
        else if (sl[0] && car_s[0])
            snprintf(s->st_meta, sizeof(s->st_meta), "%s · %s", sl, car_s);
        else if (sl[0])
            snprintf(s->st_meta, sizeof(s->st_meta), "%s", sl);
        if (s->st_dl_mbps > 0.0) {
            s->st_cur_mbps  = s->st_dl_mbps;
            s->st_peak_mbps = s->st_dl_peak;
        } else {
            s->st_cur_mbps  = s->st_ul_mbps;
            s->st_peak_mbps = s->st_ul_peak;
        }
        return;
    }

    if (!strcmp(ph, "error")) {
        s->st_phase = 5;
        if (json_get(line, "msg", msg, sizeof(msg)) && msg[0])
            snprintf(s->st_meta, sizeof(s->st_meta), "%s", msg);
        return;
    }
}

static int poll_better_speedtest(u60_state_t *s, uint32_t now_ms)
{
    int changed = 0;
    int alive = is_bs_worker_alive();
    if (alive) {
        g_bs_launch_until = 0;
        if (!ms_before(now_ms, g_bs_stop_until) && !s->st_running) {
            s->st_running = 1;
            s->st_start_ms = now_ms;
            if (s->st_phase == 0 || s->st_phase >= 4) s->st_phase = 1;
            changed = 1;
        }
    } else if (!ms_before(now_ms, g_bs_launch_until)) {
        g_bs_stop_until = 0;
    }

    struct stat est;
    if (stat(BS_EVT_PATH, &est) == 0) {
        if (est.st_ino != g_bs_ino || est.st_size < g_bs_off) {
            g_bs_ino = est.st_ino;
            g_bs_off = 0;
            g_bs_dl_cnt = 0;
            g_bs_dl_sum = 0.0;
            g_bs_ul_cnt = 0;
            g_bs_ul_sum = 0.0;
            if (alive || ms_before(now_ms, g_bs_launch_until)) {
                s->st_cur_mbps = 0.0;
                s->st_peak_mbps = 0.0;
                s->st_dl_mbps = 0.0;
                s->st_dl_peak = 0.0;
                s->st_ul_mbps = 0.0;
                s->st_ul_peak = 0.0;
                s->st_ping_ms = 0.0;
                s->st_jitter_ms = 0.0;
                s->st_ul_na = 0;
                s->st_node[0] = '\0';
                s->st_meta[0] = '\0';
                memset(s->st_hist, 0, sizeof(s->st_hist));
                s->st_phase = 1;
                char rbuf[256], rv[32];
                if (read_file_buf(BS_RUN_PATH, rbuf, sizeof(rbuf)) > 4) {
                    if (json_get(rbuf, "src", rv, sizeof(rv)) && !ms_before(now_ms, s->st_cfg_pend_until))
                        s->st_src = bs_src_to_idx(rv);
                    int rdur = (int)json_get_int(rbuf, "dur", 0);
                    if ((rdur == 5 || rdur == 10 || rdur == 15 || rdur == 30) && !ms_before(now_ms, s->st_cfg_pend_until))
                        s->st_dur = rdur;
                }
            }
            changed = 1;
        }
        if (est.st_size > g_bs_off) {
            FILE *fp = fopen(BS_EVT_PATH, "r");
            if (fp) {
                if (fseek(fp, (long)g_bs_off, SEEK_SET) == 0) {
                    static char ebuf[16384];
                    size_t n = fread(ebuf, 1, sizeof(ebuf) - 1, fp);
                    ebuf[n] = '\0';
                    char *last_nl = strrchr(ebuf, '\n');
                    if (last_nl) {
                        size_t consumed = (size_t)(last_nl - ebuf + 1);
                        ebuf[consumed] = '\0';
                        g_bs_off += (off_t)consumed;
                        char *cur = ebuf;
                        while (cur && *cur) {
                            char *nl = strchr(cur, '\n');
                            if (nl) *nl = '\0';
                            if (*cur == '{')
                                parse_bs_event_line(s, cur);
                            cur = nl ? (nl + 1) : NULL;
                        }
                        changed = 1;
                    }
                }
                fclose(fp);
            }
        }
    }

    if (!alive && !ms_before(now_ms, g_bs_launch_until) && s->st_running) {
        s->st_running = 0;
        if (g_bs_user_stopped) {
            g_bs_user_stopped = 0;
            if (s->st_phase < 4) {
                s->st_phase = 0;
                snprintf(s->st_meta, sizeof(s->st_meta), "已停止测速");
            }
        } else if (s->st_phase < 4) {
            s->st_phase = 5;
            if (!s->st_meta[0])
                snprintf(s->st_meta, sizeof(s->st_meta), "测速核心未返回结果");
        }
        changed = 1;
    }
    return changed;
}

int state_poll(u60_state_t *s, uint32_t now_ms)
{
    int changed = poll_better_speedtest(s, now_ms);

    static time_t g_sms_sec = 0;
    static long   g_sms_nsec = -1;
    static off_t  g_sms_size = -1;
    struct stat sst;
    if (stat(SMS_CACHE, &sst) == 0 &&
        (sst.st_mtim.tv_sec != g_sms_sec || sst.st_mtim.tv_nsec != g_sms_nsec || sst.st_size != g_sms_size)) {
        g_sms_sec  = sst.st_mtim.tv_sec;
        g_sms_nsec = sst.st_mtim.tv_nsec;
        g_sms_size = sst.st_size;
        parse_sms_cache(s);
        s->sms_pend_until = 0;
        changed = 1;
    }

    /* Fast mtime-gated voice call state poll (< 5 us when idle, instant on incoming/active call) */
    struct stat vst;
    if (stat(VOICE_PATH, &vst) == 0 &&
        (vst.st_mtim.tv_sec != g_vc_sec || vst.st_mtim.tv_nsec != g_vc_nsec || vst.st_size != g_vc_size)) {
        g_vc_sec  = vst.st_mtim.tv_sec;
        g_vc_nsec = vst.st_mtim.tv_nsec;
        g_vc_size = vst.st_size;
        char vbuf[2048], vv[48];
        if (read_file_buf(VOICE_PATH, vbuf, sizeof(vbuf)) > 10) {
            if (json_get(vbuf, "enabled", vv, sizeof(vv))) {
                int ven = (!strcmp(vv, "true") || !strcmp(vv, "1"));
                if (ms_before(now_ms, s->voice_pend_until)) {
                    if (ven == s->voice_pend_val) s->voice_pend_until = 0;
                } else {
                    s->voice_enabled = ven;
                }
            }
            if (json_get(vbuf, "ims_voice_full", vv, sizeof(vv)))
                s->voice_ims = (!strcmp(vv, "true") || !strcmp(vv, "1"));
            if (json_get(vbuf, "sip_registered", vv, sizeof(vv)))
                s->voice_sip_reg = (!strcmp(vv, "true") || !strcmp(vv, "1"));
            if (json_get(vbuf, "muted", vv, sizeof(vv)))
                s->voice_muted = (!strcmp(vv, "true") || !strcmp(vv, "1"));
            if (json_get(vbuf, "vm_active", vv, sizeof(vv)))
                s->voice_vm_active = (!strcmp(vv, "true") || !strcmp(vv, "1"));
            s->voice_ws_clients = (int)json_get_int(vbuf, "ws_clients", 0);
            json_get(vbuf, "call_state", s->voice_state, sizeof(s->voice_state));
            json_get(vbuf, "call_dir", s->voice_dir, sizeof(s->voice_dir));
            json_get(vbuf, "remote_number", s->voice_number, sizeof(s->voice_number));
            json_get(vbuf, "call_rat", s->voice_rat, sizeof(s->voice_rat));
            json_get(vbuf, "own_number", s->voice_own_num, sizeof(s->voice_own_num));
            s->voice_duration = (int)json_get_int(vbuf, "call_duration", 0);
            changed = 1;
        }
    }

    /* Fast mtime-gated voicemail index & call history poll (instant notification sync with Web UI) */
    {
        static time_t g_vmi_sec = 0;
        static long   g_vmi_nsec = -1;
        static off_t  g_vmi_size = -1;
        struct stat vmist;
        if (stat(VM_INDEX_PATH, &vmist) == 0) {
            if (vmist.st_mtim.tv_sec != g_vmi_sec || vmist.st_mtim.tv_nsec != g_vmi_nsec || vmist.st_size != g_vmi_size) {
                g_vmi_sec  = vmist.st_mtim.tv_sec;
                g_vmi_nsec = vmist.st_mtim.tv_nsec;
                g_vmi_size = vmist.st_size;
                parse_voicemail_index(s);
                changed = 1;
            }
        } else if (g_vmi_nsec != -2) {
            g_vmi_sec  = 0;
            g_vmi_nsec = -2;
            g_vmi_size = -2;
            s->vm_n = 0;
            s->voice_vm_unread = 0;
            changed = 1;
        }

        static time_t g_vh_sec = 0;
        static long   g_vh_nsec = -1;
        static off_t  g_vh_size = -1;
        struct stat vhst;
        if (stat(VOICE_HIST_PATH, &vhst) == 0) {
            if (vhst.st_mtim.tv_sec != g_vh_sec || vhst.st_mtim.tv_nsec != g_vh_nsec || vhst.st_size != g_vh_size) {
                g_vh_sec  = vhst.st_mtim.tv_sec;
                g_vh_nsec = vhst.st_mtim.tv_nsec;
                g_vh_size = vhst.st_size;
                parse_voice_history(s);
                changed = 1;
            }
        } else if (g_vh_nsec != -2) {
            g_vh_sec  = 0;
            g_vh_nsec = -2;
            g_vh_size = -2;
            s->call_hist_n = 0;
            changed = 1;
        }
        s->voice_hist_ready = 1;
    }

    /* Fast mtime-gated custom theme library & screen.conf sync (instant <33ms live theme preview/switch) */
    if (gfx_sync_custom_themes()) {
        int tc = gfx_theme_count();
        if (s->theme_idx < 0 || s->theme_idx >= tc)
            s->theme_idx = 0;
        changed = 1;
    }
    {
        struct stat pst;
        if (stat(PREFS_PATH, &pst) == 0 &&
            (pst.st_mtim.tv_sec != g_prefs_sec || pst.st_mtim.tv_nsec != g_prefs_nsec)) {
            load_prefs_file(s);
            sync_hw_dt2w(s->dt2w);
            int tc = gfx_theme_count();
            if (s->theme_idx < 0 || s->theme_idx >= tc)
                s->theme_idx = 0;
            changed = 1;
        }
    }

    /* Fast inode/mtime-gated progressive IP check sync (<33ms per-slot update) */
    {
        struct stat ist;
        if (stat(IPCHK_PATH, &ist) == 0 &&
            (ist.st_ino != g_ip_ino || ist.st_mtim.tv_sec != g_ip_sec || ist.st_mtim.tv_nsec != g_ip_nsec)) {
            g_ip_ino  = ist.st_ino;
            g_ip_sec  = ist.st_mtim.tv_sec;
            g_ip_nsec = ist.st_mtim.tv_nsec;
            char ibuf[2560];
            if (read_file_buf(IPCHK_PATH, ibuf, sizeof(ibuf)) > 10) {
                s->dv4_done = (int)json_get_int(ibuf, "dv4_done", 1);
                s->dv6_done = (int)json_get_int(ibuf, "dv6_done", 1);
                s->direct_v4[0] = s->direct_v4_loc[0] = '\0';
                s->direct_v6[0] = s->direct_v6_loc[0] = '\0';
                json_get(ibuf, "direct_v4", s->direct_v4, sizeof(s->direct_v4));
                json_get(ibuf, "direct_v4_loc", s->direct_v4_loc, sizeof(s->direct_v4_loc));
                json_get(ibuf, "direct_v6", s->direct_v6, sizeof(s->direct_v6));
                json_get(ibuf, "direct_v6_loc", s->direct_v6_loc, sizeof(s->direct_v6_loc));
                if (s->ipchk_loading && json_get_int(ibuf, "all_done", 0) == 1) {
                    s->ipchk_loading = 0;
                    s->ipchk_pend_until = 0;
                    unlink(IPCHK_DONE);
                }
                changed = 1;
            }
        }
        if (s->ipchk_loading && (access(IPCHK_DONE, F_OK) == 0 || !ms_before(now_ms, s->ipchk_pend_until))) {
            s->ipchk_loading = 0;
            s->ipchk_pend_until = 0;
            s->dv4_done = s->dv6_done = 1;
            unlink(IPCHK_DONE);
            changed = 1;
        } else if (!s->ipchk_loading && access(IPCHK_DONE, F_OK) == 0) {
            unlink(IPCHK_DONE);
        }
    }

    /* Fast inode/mtime-gated progressive latency probe sync (<33ms per-item live update) */
    {
        struct stat lst;
        if (stat(LATENCY_PATH, &lst) == 0 &&
            (lst.st_ino != g_lat_ino || lst.st_mtim.tv_sec != g_lat_sec || lst.st_mtim.tv_nsec != g_lat_nsec)) {
            g_lat_ino  = lst.st_ino;
            g_lat_sec  = lst.st_mtim.tv_sec;
            g_lat_nsec = lst.st_mtim.tv_nsec;
            char lbuf[1024];
            if (read_file_buf(LATENCY_PATH, lbuf, sizeof(lbuf)) > 10) {
                for (int i = 0; i < LATENCY_ITEM_CNT; i++) {
                    char dk[8], mk[8];
                    snprintf(dk, sizeof(dk), "d%d", i);
                    snprintf(mk, sizeof(mk), "ms%d", i);
                    s->lat_done[i] = (int)json_get_int(lbuf, dk, 0);
                    s->lat_ms[i]   = (int)json_get_int(lbuf, mk, 0);
                }
                if (s->lat_loading && json_get_int(lbuf, "all_done", 0) == 1) {
                    s->lat_loading = 0;
                    s->lat_pend_until = 0;
                    unlink(LATENCY_DONE);
                }
                changed = 1;
            }
        }
        if (s->lat_loading && (access(LATENCY_DONE, F_OK) == 0 || !ms_before(now_ms, s->lat_pend_until))) {
            s->lat_loading = 0;
            s->lat_pend_until = 0;
            for (int i = 0; i < LATENCY_ITEM_CNT; i++) {
                if (!s->lat_done[i]) {
                    s->lat_done[i] = 1;
                    s->lat_ms[i] = -1;
                }
            }
            unlink(LATENCY_DONE);
            changed = 1;
        } else if (!s->lat_loading && access(LATENCY_DONE, F_OK) == 0) {
            unlink(LATENCY_DONE);
        }
    }

    /* Fast mtime-gated PLMN scan result sync (<33ms instant completion once u60-ctl plmn-scan-worker finishes) */
    {
        struct stat plst;
        if (stat(PLMN_PATH, &plst) == 0 &&
            (plst.st_mtim.tv_sec != g_plmn_sec || plst.st_mtim.tv_nsec != g_plmn_nsec)) {
            g_plmn_sec  = plst.st_mtim.tv_sec;
            g_plmn_nsec = plst.st_mtim.tv_nsec;
            static char pbuf[16384];
            if (read_file_buf(PLMN_PATH, pbuf, sizeof(pbuf)) > 10) {
                char pv[32], parr[14336];
                if (json_get(pbuf, "scanning", pv, sizeof(pv)))
                    s->plmn_scanning = (!strcmp(pv, "true") || !strcmp(pv, "1"));
                if (json_get(pbuf, "items", parr, sizeof(parr))) {
                    s->plmn_n = 0;
                    const char *p = parr, *lim = parr + strlen(parr);
                    while (s->plmn_n < MAX_PLMN_ITEMS && (p = next_obj(p, lim)) != NULL) {
                        const char *e = find_obj_end(p);
                        if (!e) break;
                        char item[512];
                        size_t l = (size_t)(e - p + 1);
                        if (l >= sizeof(item)) l = sizeof(item) - 1;
                        memcpy(item, p, l);
                        item[l] = 0;
                        u60_plmn_t *it = &s->plmns[s->plmn_n];
                        memset(it, 0, sizeof(*it));
                        json_get(item, "mcc", it->mcc, sizeof(it->mcc));
                        json_get(item, "mnc", it->mnc, sizeof(it->mnc));
                        json_get(item, "plmn", it->plmn, sizeof(it->plmn));
                        json_get(item, "name", it->name, sizeof(it->name));
                        json_get(item, "rat", it->rat, sizeof(it->rat));
                        if (json_get(item, "current", pv, sizeof(pv)))
                            it->current = (!strcmp(pv, "true") || !strcmp(pv, "1"));
                        if (json_get(item, "home", pv, sizeof(pv)))
                            it->home = (!strcmp(pv, "true") || !strcmp(pv, "1"));
                        if (json_get(item, "forbidden", pv, sizeof(pv)))
                            it->forbidden = (!strcmp(pv, "true") || !strcmp(pv, "1"));
                        if (it->mcc[0] && it->mnc[0])
                            s->plmn_n++;
                        p = e + 1;
                    }
                }
                changed = 1;
            }
        }
        if ((s->plmn_scanning || ms_before(now_ms, s->plmn_scan_pend_until)) &&
            (access(PLMN_DONE, F_OK) == 0 ||
             (s->plmn_scan_pend_until && !ms_before(now_ms, s->plmn_scan_pend_until)))) {
            s->plmn_scanning = 0;
            s->plmn_scan_pend_until = 0;
            unlink(PLMN_DONE);
            changed = 1;
        }
    }

    /* Fast inode/mtime-gated Wi-Fi channel spectrum probe sync (<33ms instant completion) */
    {
        struct stat cst;
        if (stat(CHPROBE_PATH, &cst) == 0 &&
            (cst.st_ino != g_chp_ino || cst.st_mtim.tv_sec != g_chp_sec || cst.st_mtim.tv_nsec != g_chp_nsec)) {
            g_chp_ino  = cst.st_ino;
            g_chp_sec  = cst.st_mtim.tv_sec;
            g_chp_nsec = cst.st_mtim.tv_nsec;
            static char cbuf[8192];
            if (read_file_buf(CHPROBE_PATH, cbuf, sizeof(cbuf)) > 10) {
                char carr[7168];
                s->chprobe_best[0] = (int)json_get_int(cbuf, "best_2g", 11);
                s->chprobe_best[1] = (int)json_get_int(cbuf, "best_5g", 36);
                s->chprobe_best[2] = (int)json_get_int(cbuf, "best_6g", 37);
                s->chprobe_bss[0]  = (int)json_get_int(cbuf, "bss_2g", 0);
                s->chprobe_bss[1]  = (int)json_get_int(cbuf, "bss_5g", 0);
                s->chprobe_bss[2]  = (int)json_get_int(cbuf, "bss_6g", 0);
                if (json_get(cbuf, "items", carr, sizeof(carr))) {
                    s->chprobe_n = 0;
                    const char *p = carr, *lim = carr + strlen(carr);
                    while (s->chprobe_n < MAX_CHPROBE_ITEMS && (p = next_obj(p, lim)) != NULL) {
                        const char *e = find_obj_end(p);
                        if (!e) break;
                        char item[256];
                        size_t l = (size_t)(e - p + 1);
                        if (l >= sizeof(item)) l = sizeof(item) - 1;
                        memcpy(item, p, l);
                        item[l] = 0;
                        u60_chan_item_t *it = &s->chprobe_items[s->chprobe_n];
                        it->band  = (int)json_get_int(item, "band", 0);
                        it->ch    = (int)json_get_int(item, "ch", 0);
                        it->aps   = (int)json_get_int(item, "aps", 0);
                        it->busy  = (int)json_get_int(item, "busy", 0);
                        it->score = (int)json_get_int(item, "score", 2);
                        it->noise = (int)json_get_int(item, "noise", -95);
                        if (it->ch > 0 && it->band >= 0 && it->band <= 2)
                            s->chprobe_n++;
                        p = e + 1;
                    }
                }
                changed = 1;
            }
        }
        if ((s->chprobe_scanning || ms_before(now_ms, s->chprobe_pend_until)) &&
            (access(CHPROBE_DONE, F_OK) == 0 || !ms_before(now_ms, s->chprobe_pend_until))) {
            s->chprobe_scanning = 0;
            s->chprobe_pend_until = 0;
            unlink(CHPROBE_DONE);
            changed = 1;
        } else if (!s->chprobe_scanning && access(CHPROBE_DONE, F_OK) == 0) {
            unlink(CHPROBE_DONE);
        }
    }

    if (g_last_poll_ms != 0 && (now_ms - g_last_poll_ms) < 1000)
        return changed;
    g_last_poll_ms = now_ms;

    static char js[49152];
    if (read_file_buf(STATE_PATH, js, sizeof(js)) > 20) {
        s->state_ready = 1;
        char sec[16384], sub[4096], v[64];

        json_get(js, "operator_zh", s->operator_zh, sizeof(s->operator_zh));
        json_get(js, "operator_short", s->operator_short, sizeof(s->operator_short));
        json_get(js, "spn", s->spn, sizeof(s->spn));
        json_get(js, "plmn_name", s->plmn_name, sizeof(s->plmn_name));
        json_get(js, "sim_state", s->sim_state, sizeof(s->sim_state));
        json_get(js, "sim_session", s->sim_session, sizeof(s->sim_session));
        if (json_get(js, "has_external_sim", v, sizeof(v)))
            s->has_external_sim = (!strcmp(v, "true") || !strcmp(v, "1"));
        if (json_get(js, "has_internal_sim", v, sizeof(v)))
            s->has_internal_sim = (!strcmp(v, "true") || !strcmp(v, "1"));
        {
            char live_cs[16] = "";
            json_get(js, "current_sim", live_cs, sizeof(live_cs));
            if (ms_before(now_ms, s->sim_pend_until)) {
                if ((now_ms - s->sim_cmd_ms) >= 2200 && live_cs[0] && !strcmp(live_cs, s->sim_pend_slot)) {
                    s->sim_pend_until = 0;
                    snprintf(s->current_sim, sizeof(s->current_sim), "%s", live_cs);
                } else if (s->sim_pend_slot[0]) {
                    snprintf(s->current_sim, sizeof(s->current_sim), "%s", s->sim_pend_slot);
                }
            } else {
                s->sim_pend_until = 0;
                if (live_cs[0])
                    snprintf(s->current_sim, sizeof(s->current_sim), "%s", live_cs);
            }
        }
        if (json_get(js, "roaming", v, sizeof(v))) s->roaming = !strcmp(v, "true");
        if (json_get(js, "hst_mode", v, sizeof(v))) s->hst_mode = !strcmp(v, "true");
        json_get(js, "rat", s->rat, sizeof(s->rat));
        json_get(js, "band", s->band, sizeof(s->band));
        s->bw_mhz = (int)json_get_int(js, "bandwidth_mhz", 0);
        s->pci    = (int)json_get_int(js, "pci", 0);
        s->arfcn  = json_get_int(js, "arfcn", 0);
        s->rsrp   = (int)json_get_int(js, "rsrp", -95);
        s->rsrq   = (int)json_get_int(js, "rsrq", -12);
        s->bars   = (int)json_get_int(js, "signal_bars", 0);
        if (json_get(js, "sinr", v, sizeof(v))) s->sinr = atof(v);
        s->qci     = (int)json_get_int(js, "qci", 0);
        s->ambr_dl = (int)json_get_int(js, "ambr_dl_mbps", 0);
        s->ambr_ul = (int)json_get_int(js, "ambr_ul_mbps", 0);
        if (json_get(js, "ambr_syncing", v, sizeof(v))) s->ambr_syncing = !strcmp(v, "true");
        if (json_get(js, "mode_pref", v, sizeof(v))) {
            if (ms_before(now_ms, s->mdm_pend_until)) {
                if ((now_ms - s->mdm_cmd_ms) >= 2200 && same_mode_pref(v, s->mdm_pend_mode)) {
                    s->mdm_pend_until = 0;
                    snprintf(s->mode_pref, sizeof(s->mode_pref), "%.*s", (int)(sizeof(s->mode_pref) - 1), v);
                } else {
                    snprintf(s->mode_pref, sizeof(s->mode_pref), "%s", s->mdm_pend_mode);
                }
            } else {
                s->mdm_pend_until = 0;
                snprintf(s->mode_pref, sizeof(s->mode_pref), "%.*s", (int)(sizeof(s->mode_pref) - 1), v);
            }
        }
        if (s->band_pend_until && !ms_before(now_ms, s->band_pend_until))
            s->band_pend_until = 0;
        if (json_get(js, "net_sel_mode", v, sizeof(v)) && v[0]) {
            if (ms_before(now_ms, s->plmn_reg_pend_until)) {
                if ((now_ms - s->plmn_reg_cmd_ms) >= 3000 && !strcmp(v, s->plmn_pend_mode)) {
                    s->plmn_reg_pend_until = 0;
                    snprintf(s->net_sel_mode, sizeof(s->net_sel_mode), "%.*s", (int)(sizeof(s->net_sel_mode) - 1), v);
                } else {
                    snprintf(s->net_sel_mode, sizeof(s->net_sel_mode), "%s", s->plmn_pend_mode);
                }
            } else {
                s->plmn_reg_pend_until = 0;
                snprintf(s->net_sel_mode, sizeof(s->net_sel_mode), "%.*s", (int)(sizeof(s->net_sel_mode) - 1), v);
            }
        }
        {
            char live_am[16] = "auto", live_apn[64] = "", live_pdp[16] = "IPV4V6";
            json_get(js, "apn_mode", live_am, sizeof(live_am));
            json_get(js, "cfg_apn", live_apn, sizeof(live_apn));
            json_get(js, "cfg_pdp", live_pdp, sizeof(live_pdp));
            if (ms_before(now_ms, s->apn_pend_until)) {
                if ((now_ms - s->apn_cmd_ms) >= 3500 &&
                    !strcmp(live_am, s->apn_pend_mode) &&
                    !strcmp(live_apn, s->apn_pend_val) &&
                    !strcasecmp(live_pdp, s->apn_pend_pdp)) {
                    s->apn_pend_until = 0;
                }
                snprintf(s->apn_mode, sizeof(s->apn_mode), "%s", s->apn_pend_mode);
                snprintf(s->cfg_apn, sizeof(s->cfg_apn), "%s", s->apn_pend_val);
                snprintf(s->cfg_pdp, sizeof(s->cfg_pdp), "%s", s->apn_pend_pdp);
            } else {
                s->apn_pend_until = 0;
                snprintf(s->apn_mode, sizeof(s->apn_mode), "%s", live_am[0] ? live_am : "auto");
                snprintf(s->cfg_apn, sizeof(s->cfg_apn), "%s", live_apn);
                snprintf(s->cfg_pdp, sizeof(s->cfg_pdp), "%s", live_pdp[0] ? live_pdp : "IPV4V6");
            }
        }
        if (s->reconn_pend_until && !ms_before(now_ms, s->reconn_pend_until))
            s->reconn_pend_until = 0;
        if (s->ambr_pend_until && !ms_before(now_ms, s->ambr_pend_until))
            s->ambr_pend_until = 0;
        json_get(js, "imei", s->imei, sizeof(s->imei));
        json_get(js, "wan_ipv4", s->wan_ipv4, sizeof(s->wan_ipv4));
        s->rx_bps   = json_get_int(js, "rx_bps", 0);
        s->tx_bps   = json_get_int(js, "tx_bps", 0);
        s->rx_bytes = (uint64_t)json_get_int(js, "rx_bytes", 0);
        s->tx_bytes = (uint64_t)json_get_int(js, "tx_bytes", 0);
        if (ms_before(now_ms, s->traf_pend_until)) {
            if (!s->traf_reset_pend) {
                if (json_get(js, "today_bytes", v, sizeof(v))) s->today_bytes = (uint64_t)strtoull(v, NULL, 10);
                if (json_get(js, "month_bytes", v, sizeof(v))) s->month_bytes = (uint64_t)strtoull(v, NULL, 10);
            }
        } else {
            s->traf_pend_until = 0;
            s->traf_reset_pend = 0;
            if (json_get(js, "today_bytes", v, sizeof(v))) s->today_bytes = (uint64_t)strtoull(v, NULL, 10);
            if (json_get(js, "month_bytes", v, sizeof(v))) s->month_bytes = (uint64_t)strtoull(v, NULL, 10);
            s->quota_gb  = (int)json_get_int(js, "quota_gb", s->quota_gb);
            s->reset_day = (int)json_get_int(js, "reset_day", s->reset_day > 0 ? s->reset_day : 1);
            s->warn_pct  = (int)json_get_int(js, "warn_pct", s->warn_pct > 0 ? s->warn_pct : 80);
        }
        s->today_wday = (int)json_get_int(js, "today_wday", s->today_wday);
        seed_recent_day_labels(s);
        if (!s->traf_reset_pend && json_get(js, "traffic", sec, sizeof(sec))) {
            if (json_get(sec, "week_bytes", sub, sizeof(sub))) {
                const char *wp = sub;
                for (int wi = 0; wi < 7 && *wp; wi++) {
                    while (*wp && !isdigit((unsigned char)*wp)) wp++;
                    if (!*wp) break;
                    char *wend = NULL;
                    s->week_bytes[wi] = (uint64_t)strtoull(wp, &wend, 10);
                    wp = wend ? wend : (wp + 1);
                }
            }
            if (json_get(sec, "recent_bytes", sub, sizeof(sub))) {
                const char *rp = sub;
                for (int ri = 0; ri < RECENT_DAYS_CNT && *rp; ri++) {
                    while (*rp && !isdigit((unsigned char)*rp)) rp++;
                    if (!*rp) break;
                    char *rend = NULL;
                    s->recent_day_bytes[ri] = (uint64_t)strtoull(rp, &rend, 10);
                    rp = rend ? rend : (rp + 1);
                }
            } else {
                s->recent_day_bytes[RECENT_DAYS_CNT - 1] = s->today_bytes;
            }
            if (json_get(sec, "recent_labels", sub, sizeof(sub))) {
                const char *lp = sub;
                for (int li = 0; li < RECENT_DAYS_CNT && *lp; li++) {
                    const char *q1 = strchr(lp, '"');
                    if (!q1) break;
                    const char *q2 = strchr(q1 + 1, '"');
                    if (!q2) break;
                    size_t ll = (size_t)(q2 - (q1 + 1));
                    if (ll > 0 && ll < sizeof(s->recent_day_labels[0])) {
                        memcpy(s->recent_day_labels[li], q1 + 1, ll);
                        s->recent_day_labels[li][ll] = '\0';
                    }
                    lp = q2 + 1;
                }
            }
        } else {
            s->recent_day_bytes[RECENT_DAYS_CNT - 1] = s->today_bytes;
        }
        s->bat_pct  = (int)json_get_int(js, "battery_pct", 100);
        if (json_get(js, "charging", v, sizeof(v))) s->charging = !strcmp(v, "true");
        if (json_get(js, "otg_out", v, sizeof(v))) s->otg_out = !strcmp(v, "true");
        {
            int live_rc = (int)read_sysfs_long("/tmp/u60-rev-chg.mode", 0);
            live_rc = (int)json_get_int(js, "rev_chg_mode", live_rc);
            if (live_rc < 0 || live_rc > 2) live_rc = 0;
            if (ms_before(now_ms, s->rev_chg_pend_until)) {
                if ((now_ms - s->rev_chg_cmd_ms) >= 1200 && live_rc == s->rev_chg_pend_val) {
                    s->rev_chg_pend_until = 0;
                    s->rev_chg_mode = live_rc;
                } else {
                    s->rev_chg_mode = s->rev_chg_pend_val;
                }
            } else {
                s->rev_chg_pend_until = 0;
                s->rev_chg_mode = live_rc;
            }
        }
        {
            int live_cp = (int)read_sysfs_long("/data/openwrt-custom/state/charge_policy", 0);
            live_cp = (int)json_get_int(js, "chg_policy", live_cp);
            if (live_cp < 0 || live_cp > 2) live_cp = 0;
            if (ms_before(now_ms, s->chg_pol_pend_until)) {
                if ((now_ms - s->chg_pol_cmd_ms) >= 1200 && live_cp == s->chg_pol_pend_val) {
                    s->chg_pol_pend_until = 0;
                    s->chg_policy = live_cp;
                } else {
                    s->chg_policy = s->chg_pol_pend_val;
                }
            } else {
                s->chg_pol_pend_until = 0;
                s->chg_policy = live_cp;
            }
            s->chg_suspend = (s->chg_policy == 2);
        }
        json_get(js, "power_mode", s->power_mode, sizeof(s->power_mode));
        if (ms_before(now_ms, s->chg_pol_pend_until) && s->chg_policy == 2 && s->plugged && !s->otg_out) {
            s->charging = 0;
            snprintf(s->power_mode, sizeof(s->power_mode), "direct");
        }
        if (json_get(js, "wifi_idle_sleeping", v, sizeof(v)))
            s->wifi_idle_sleeping = !strcmp(v, "true");
        else
            s->wifi_idle_sleeping = (access("/tmp/u60-wifi-idle-sleep", F_OK) == 0);
        if (json_get(js, "nfc_enabled", v, sizeof(v))) {
            int live_nfc = !strcmp(v, "true");
            if (ms_before(now_ms, s->nfc_pend_until)) {
                if ((now_ms - s->nfc_cmd_ms) >= 1800 && live_nfc == s->nfc_pend_val) {
                    s->nfc_pend_until = 0;
                    s->nfc_enabled = live_nfc;
                } else {
                    s->nfc_enabled = s->nfc_pend_val;
                }
            } else {
                s->nfc_pend_until = 0;
                s->nfc_enabled = live_nfc;
            }
        }
        s->voltage_mv = (int)json_get_int(js, "voltage_mv", 4200);
        if (json_get(js, "power_w", v, sizeof(v))) s->power_w = atof(v);
        s->temp_cpu = (int)json_get_int(js, "temp_cpu_c", 38);
        s->temp_mdm = (int)json_get_int(js, "temp_mdm_c", 35);
        s->temp_bat = (int)json_get_int(js, "temp_bat_c", 28);
        {
            int live_data = (access("/data/openwrt-custom/state/mobile-data.disabled", F_OK) != 0);
            if (json_get(js, "data_enabled", v, sizeof(v))) live_data = !strcmp(v, "true");
            if (ms_before(now_ms, s->data_pend_until)) {
                if ((now_ms - s->data_cmd_ms) >= 1500 && live_data == s->data_pend_val) {
                    s->data_pend_until = 0;
                    s->data_enabled = live_data;
                } else {
                    s->data_enabled = s->data_pend_val;
                }
            } else {
                s->data_pend_until = 0;
                s->data_enabled = live_data;
            }
        }
        {
            int live_air = (access("/data/openwrt-custom/state/airplane-mode.enabled", F_OK) == 0);
            if (json_get(js, "airplane_mode", v, sizeof(v))) live_air = !strcmp(v, "true");
            if (ms_before(now_ms, s->air_pend_until)) {
                if ((now_ms - s->air_cmd_ms) >= 2200 && live_air == s->air_pend_val) {
                    s->air_pend_until = 0;
                    s->airplane_mode = live_air;
                } else {
                    s->airplane_mode = s->air_pend_val;
                }
            } else {
                s->air_pend_until = 0;
                s->airplane_mode = live_air;
            }
        }
        s->mem_avail_mb = (int)json_get_int(js, "mem_avail_mb", 1200);
        s->cpu_pct      = (int)json_get_int(js, "cpu_pct", 0);
        json_get(js, "sms_latest_sender", s->sms_latest_sender, sizeof(s->sms_latest_sender));
        json_get(js, "sms_latest_text", s->sms_latest_text, sizeof(s->sms_latest_text));
        json_get(js, "sms_latest_time", s->sms_latest_time, sizeof(s->sms_latest_time));
        if (json_get(js, "bark_enabled", v, sizeof(v))) s->bark_enabled = !strcmp(v, "true");
        if (json_get(js, "bark_configured", v, sizeof(v))) s->bark_configured = !strcmp(v, "true");
        json_get(js, "bark_channels", s->bark_channels, sizeof(s->bark_channels));
        json_get(js, "bark_group", s->bark_group, sizeof(s->bark_group));
        json_get(js, "bark_last_time", s->bark_last_time, sizeof(s->bark_last_time));
        if (json_get(js, "bark_last_ok", v, sizeof(v))) s->bark_last_ok = !strcmp(v, "true");
        json_get(js, "bark_last_sender", s->bark_last_sender, sizeof(s->bark_last_sender));
        if (!ms_before(now_ms, s->bark_opt_pend_until)) {
            s->bark_opt_pend_until = 0;
            struct stat bst;
            if (stat(BARK_CFG_PATH, &bst) == 0) {
                if (bst.st_mtim.tv_sec != g_bk_sec || bst.st_mtim.tv_nsec != g_bk_nsec || bst.st_size != g_bk_size) {
                    char bjs[1024];
                    if (read_file_buf(BARK_CFG_PATH, bjs, sizeof(bjs)) > 2) {
                        g_bk_auto_sms = (json_get(bjs, "auto_read_sms", v, sizeof(v)) && !strcmp(v, "true")) ? 1 : 0;
                        g_bk_auto_mc  = (json_get(bjs, "auto_read_missed_call", v, sizeof(v)) && !strcmp(v, "true")) ? 1 : 0;
                        g_bk_has_cfg  = 1;
                    }
                    g_bk_sec  = bst.st_mtim.tv_sec;
                    g_bk_nsec = bst.st_mtim.tv_nsec;
                    g_bk_size = bst.st_size;
                }
                if (g_bk_has_cfg) {
                    s->bark_auto_read_sms = g_bk_auto_sms;
                    s->bark_auto_read_mc  = g_bk_auto_mc;
                }
            } else {
                g_bk_has_cfg = 0;
                if (json_get(js, "bark_auto_read_sms", v, sizeof(v))) s->bark_auto_read_sms = !strcmp(v, "true");
                if (json_get(js, "bark_auto_read_mc", v, sizeof(v))) s->bark_auto_read_mc = !strcmp(v, "true");
            }
        }
        if (s->bark_test_pend_until && !ms_before(now_ms, s->bark_test_pend_until))
            s->bark_test_pend_until = 0;
        {
            int live_src  = (int)json_get_int(js, "st_src", s->st_src);
            int live_mode = (int)json_get_int(js, "st_mode", s->st_mode);
            int live_dur  = (int)json_get_int(js, "st_dur", s->st_dur);
            if (live_src < 0 || live_src > 3) live_src = 0;
            if (live_mode < 0 || live_mode > 2) live_mode = 0;
            if (live_dur != 5 && live_dur != 10 && live_dur != 15 && live_dur != 30) live_dur = 10;
            if (ms_before(now_ms, s->st_cfg_pend_until)) {
                if ((now_ms - s->st_cfg_cmd_ms) >= 1200 &&
                    live_src == s->st_src_pend_val &&
                    live_mode == s->st_mode_pend_val &&
                    live_dur == s->st_dur_pend_val) {
                    s->st_cfg_pend_until = 0;
                } else {
                    s->st_src  = s->st_src_pend_val;
                    s->st_mode = s->st_mode_pend_val;
                    s->st_dur  = s->st_dur_pend_val;
                }
            } else if (!s->st_running) {
                s->st_cfg_pend_until = 0;
                s->st_src  = live_src;
                s->st_mode = live_mode;
                s->st_dur  = live_dur;
            }
        }

        if (json_get(js, "modem", sec, sizeof(sec))) {
            if (json_get(sec, "registered", v, sizeof(v))) s->registered = !strcmp(v, "true");
            s->rssi = (int)json_get_int(sec, "rssi", -75);
            json_get(sec, "tac", s->tac, sizeof(s->tac));
            json_get(sec, "cell_id", s->cell_id, sizeof(s->cell_id));
            if (!ms_before(now_ms, s->apn_pend_until)) {
                s->dnn[0] = '\0';
                json_get(sec, "dnn", s->dnn, sizeof(s->dnn));
                if (!strcmp(s->dnn, "null") || !strcmp(s->dnn, "--"))
                    s->dnn[0] = '\0';
            }
            json_get(sec, "iccid", s->iccid, sizeof(s->iccid));
            json_get(sec, "imsi", s->imsi, sizeof(s->imsi));
            json_get(sec, "mcc", s->mcc, sizeof(s->mcc));
            json_get(sec, "mnc", s->mnc, sizeof(s->mnc));
            json_get(sec, "lte_bands", s->lte_bands, sizeof(s->lte_bands));
            json_get(sec, "nr_sa_bands", s->nr_sa_bands, sizeof(s->nr_sa_bands));
            s->sms_total = (int)json_get_int(sec, "sms_count", 0);

            if (json_get(sec, "cell_lock", sub, sizeof(sub))) {
                if (!ms_before(now_ms, s->cell_lock_pend_until)) {
                    s->cell_lock_pend_until = 0;
                    if (json_get(sub, "nr_locked", v, sizeof(v))) s->nr_locked = !strcmp(v, "true");
                    s->nr_lock_pci   = (int)json_get_int(sub, "nr_pci", 0);
                    s->nr_lock_arfcn = json_get_int(sub, "nr_arfcn", 0);
                    if (json_get(sub, "lte_locked", v, sizeof(v))) s->lte_locked = !strcmp(v, "true");
                    s->lte_lock_pci   = (int)json_get_int(sub, "lte_pci", 0);
                    s->lte_lock_arfcn = json_get_int(sub, "lte_earfcn", 0);
                }
            }

            if (json_get(sec, "carriers", sub, sizeof(sub))) {
                s->carrier_n = 0;
                const char *p = sub, *lim = sub + strlen(sub);
                while (s->carrier_n < MAX_CARRIERS && (p = next_obj(p, lim)) != NULL) {
                    const char *e = find_obj_end(p);
                    if (!e) break;
                    char item[256];
                    size_t l = (size_t)(e - p + 1);
                    if (l >= sizeof(item)) l = sizeof(item) - 1;
                    memcpy(item, p, l); item[l] = 0;
                    u60_carrier_t *c = &s->carriers[s->carrier_n++];
                    memset(c, 0, sizeof(*c));
                    json_get(item, "rat", c->rat, sizeof(c->rat));
                    json_get(item, "band", c->band, sizeof(c->band));
                    c->arfcn  = (int)json_get_int(item, "arfcn", 0);
                    c->pci    = (int)json_get_int(item, "pci", 0);
                    c->bw_mhz = (int)json_get_int(item, "bandwidth_mhz", 0);
                    p = e + 1;
                }
            }
        }

        s->wan_up = (s->wan_ipv4[0] != 0 && strcmp(s->wan_ipv4, "--") != 0) ? 1 : 0;
        if (json_get(js, "wan", sec, sizeof(sec))) {
            json_get(sec, "ipv6", s->wan_ipv6, sizeof(s->wan_ipv6));
            if (json_get(sec, "up", v, sizeof(v)))
                s->wan_up = (!strcmp(v, "true") || !strcmp(v, "1"));
            else if (s->wan_ipv6[0] != 0 && strcmp(s->wan_ipv6, "--") != 0)
                s->wan_up = 1;
        }
        if (!s->data_enabled || s->airplane_mode)
            s->wan_up = 0;

        if (json_get(js, "power", sec, sizeof(sec))) {
            json_get(sec, "status", s->bat_status, sizeof(s->bat_status));
            s->current_ma     = (int)json_get_int(sec, "current_ma", 0);
            s->usb_voltage_mv = (int)json_get_int(sec, "usb_voltage_mv", 0);
            s->usb_current_ma = (int)json_get_int(sec, "usb_current_ma", 0);
            int j_soh = (int)json_get_int(sec, "soh_pct", -1);
            if (j_soh > 0 && j_soh <= 100) s->bat_health_pct = j_soh;
            int j_cyc = (int)json_get_int(sec, "cycle_count", -1);
            if (j_cyc >= 0) s->bat_cycles = j_cyc;
            if (json_get(sec, "usb_power_w", v, sizeof(v))) s->usb_power_w = atof(v);
            if (json_get(sec, "bat_power_w", v, sizeof(v))) s->bat_power_w = atof(v);
            if (json_get(sec, "otg_power_w", v, sizeof(v))) s->otg_power_w = atof(v);
        }

        if (json_get(js, "wifi", sec, sizeof(sec))) {
            char live_cc[8] = "";
            json_get(sec, "country_code", live_cc, sizeof(live_cc));
            if (ms_before(now_ms, s->wf_cfg_pend_until)) {
                if (s->wf_pend_cc[0]) {
                    if ((now_ms - s->wf_cfg_cmd_ms) >= 3200 && !strcmp(live_cc, s->wf_pend_cc)) {
                        s->wf_pend_cc[0] = '\0';
                        if (live_cc[0]) snprintf(s->wifi_country, sizeof(s->wifi_country), "%s", live_cc);
                    } else {
                        snprintf(s->wifi_country, sizeof(s->wifi_country), "%s", s->wf_pend_cc);
                    }
                } else {
                    if (live_cc[0]) snprintf(s->wifi_country, sizeof(s->wifi_country), "%s", live_cc);
                }
            } else {
                s->wf_cfg_pend_until = 0;
                s->wf_pend_cc[0] = '\0';
                s->wf_pend_txp = 0;
                s->wf_pend_ch[0] = s->wf_pend_ch[1] = s->wf_pend_ch[2] = 0;
                if (live_cc[0]) snprintf(s->wifi_country, sizeof(s->wifi_country), "%s", live_cc);
            }

            if (json_get(sec, "hw_6g_320mhz_supported", v, sizeof(v)))
                s->hw_6g_unlocked = !strcmp(v, "true");

            if (json_get(sec, "repeater", sub, sizeof(sub))) {
                int rep_en = 0, rep_conn = 0, rep_ready = 0, rep_conf = 0;
                if (json_get(sub, "enabled", v, sizeof(v))) rep_en = (!strcmp(v, "true") || !strcmp(v, "1"));
                if (json_get(sub, "connected", v, sizeof(v))) rep_conn = (!strcmp(v, "true") || !strcmp(v, "1"));
                if (json_get(sub, "internet_ready", v, sizeof(v))) rep_ready = (!strcmp(v, "true") || !strcmp(v, "1"));
                if (json_get(sub, "subnet_conflict", v, sizeof(v))) rep_conf = (!strcmp(v, "true") || !strcmp(v, "1"));
                s->rep_ssid[0] = 0;
                json_get(sub, "ssid", s->rep_ssid, sizeof(s->rep_ssid));
                if (!s->rep_ssid[0])
                    json_get(sub, "cfg_ssid", s->rep_ssid, sizeof(s->rep_ssid));
                json_get(sub, "ap_band", s->rep_ap_band, sizeof(s->rep_ap_band));
                s->rep_band[0] = 0;
                json_get(sub, "band", s->rep_band, sizeof(s->rep_band));
                s->rep_ipv4[0] = 0;
                json_get(sub, "ipv4", s->rep_ipv4, sizeof(s->rep_ipv4));
                s->rep_wpa_state[0] = 0;
                json_get(sub, "wpa_state", s->rep_wpa_state, sizeof(s->rep_wpa_state));
                s->rep_channel = (int)json_get_int(sub, "channel", 0);
                if (json_get(sub, "signal_dbm", v, sizeof(v)) && v[0] && strcmp(v, "null") != 0) {
                    s->rep_has_sig = 1;
                    s->rep_sig_dbm = atoi(v);
                } else {
                    s->rep_has_sig = 0;
                    s->rep_sig_dbm = -60;
                }
                s->rep_rx_mbps = json_get(sub, "rx_mbps", v, sizeof(v)) ? (int)(atof(v) + 0.5) : 0;
                s->rep_tx_mbps = json_get(sub, "tx_mbps", v, sizeof(v)) ? (int)(atof(v) + 0.5) : 0;
                s->rep_enabled = (rep_en && s->rep_ssid[0] != 0) ? 1 : 0;
                s->rep_connected = rep_conn;
                s->rep_internet_ready = rep_ready;
                s->rep_subnet_conflict = rep_conf;
                if (!rep_en)
                    s->rep_state = 0;
                else if (rep_conn && rep_ready && !rep_conf)
                    s->rep_state = 1;
                else
                    s->rep_state = 2;
            }

            if (json_get(sec, "radios", sub, sizeof(sub))) {
                parse_wifi_radio(sub, "2g", s, 0, now_ms);
                parse_wifi_radio(sub, "5g", s, 1, now_ms);
                parse_wifi_radio(sub, "6g", s, 2, now_ms);
                if (!ms_before(now_ms, s->wf_cfg_pend_until) ||
                    (s->wf_pend_cc[0] == '\0' && s->wf_pend_txp == 0 &&
                     s->wf_pend_ch[0] == 0 && s->wf_pend_ch[1] == 0 && s->wf_pend_ch[2] == 0)) {
                    s->wf_cfg_pend_until = 0;
                }
                if (!s->rep_enabled) {
                    int msk = (s->wf_en[0] ? 1 : 0) | (s->wf_en[1] ? 2 : 0) | (s->wf_en[2] ? 4 : 0);
                    if (msk != 0) g_saved_wf_mask = msk;
                }
                /* Reflect WCN7851 hardware 160MHz vs 320MHz concurrency width immediately */
                if (s->wf_en[2]) {
                    int dual = (s->wf_en[0] || s->wf_en[1] || s->rep_enabled);
                    if (dual && s->wf_bw[2] == 320) s->wf_bw[2] = 160;
                }
                build_wifi_qr_payload(s);
            }
            if (json_get(sec, "clients", sub, sizeof(sub))) {
                s->client_n = 0;
                const char *p = sub, *lim = sub + strlen(sub);
                while (s->client_n < MAX_CLIENTS && (p = next_obj(p, lim)) != NULL) {
                    const char *e = find_obj_end(p);
                    if (!e) break;
                    char item[384];
                    size_t l = (size_t)(e - p + 1);
                    if (l >= sizeof(item)) l = sizeof(item) - 1;
                    memcpy(item, p, l); item[l] = 0;
                    u60_client_t *cl = &s->clients[s->client_n++];
                    memset(cl, 0, sizeof(*cl));
                    json_get(item, "hostname", cl->hostname, sizeof(cl->hostname));
                    json_get(item, "ip", cl->ip, sizeof(cl->ip));
                    json_get(item, "mac", cl->mac, sizeof(cl->mac));
                    json_get(item, "band", cl->band, sizeof(cl->band));
                    if (json_get(item, "wired", v, sizeof(v))) cl->wired = !strcmp(v, "true");
                    cl->signal_dbm = (int)json_get_int(item, "signal_dbm", -60);
                    if (json_get(item, "tx_mbps", v, sizeof(v))) cl->tx_mbps = (int)(atof(v) + 0.5);
                    if (json_get(item, "rx_mbps", v, sizeof(v))) cl->rx_mbps = (int)(atof(v) + 0.5);
                    cl->rate_mbps  = (int)json_get_int(item, "rate_mbps", cl->tx_mbps);
                    p = e + 1;
                }
            }
        }

        if (json_get(js, "system", sec, sizeof(sec))) {
            s->uptime_sec   = json_get_int(sec, "uptime_sec", 0);
            s->mem_total_mb = (int)json_get_int(sec, "mem_total_mb", 1590);
            json_get(sec, "kernel", s->kernel, sizeof(s->kernel));
        }
        changed = 1;
    }

    {
        int live_cpu = sample_proc_cpu_pct(s->cpu_pct);
        if (live_cpu != s->cpu_pct) {
            s->cpu_pct = live_cpu;
            changed = 1;
        }
    }

    /* Extra battery health (SOH) & real battery cycle count:
     * Seed once from sysfs at startup; subsequent updates arrive via /tmp/u60-state.json (every 10 min)
     * so zte_battery_show_charging_cycles_record() never spams KERN_INFO into dmesg on 1s UI ticks! */
    static int s_bat_meta_seeded = 0;
    if (!s_bat_meta_seeded) {
        s_bat_meta_seeded = 1;
        long cf = read_sysfs_long("/sys/class/power_supply/battery/charge_full", 0);
        long cd = read_sysfs_long("/sys/class/power_supply/battery/charge_full_design", 0);
        if (cf >= 5000000)
            s->bat_cap_mah = (int)(cf / 1000);
        else if (cd >= 5000000)
            s->bat_cap_mah = (int)(cd / 1000);
        long qcom_soh = read_sysfs_long("/sys/class/qcom-battery/soh", -1);
        if (qcom_soh > 0 && qcom_soh <= 100) {
            s->bat_health_pct = (int)qcom_soh;
        } else if (cf > 0 && cd > 0) {
            int hp = (int)((cf * 100) / cd);
            if (hp > 100) hp = 100;
            if (hp < 1) hp = 1;
            s->bat_health_pct = hp;
        }
        long zte_cyc = read_sysfs_long("/sys/class/power/zte_power/battery_zte/charging_cycles_record", -1);
        if (zte_cyc >= 0)
            s->bat_cycles = (int)zte_cyc;
        else
            s->bat_cycles = (int)read_sysfs_long("/sys/class/power_supply/battery/cycle_count", 0);
    }
    long qcom_rchg = read_sysfs_long("/sys/class/qcom-battery/restrict_chg", 0);
    long qcom_rcur = read_sysfs_long("/sys/class/qcom-battery/restrict_cur", 1000000);
    int  hw_zero_bp = (qcom_rchg > 0 && qcom_rcur <= 0);
    if (!ms_before(now_ms, s->chg_pol_pend_until)) {
        long saved_cp = read_sysfs_long("/data/openwrt-custom/state/charge_policy", -1);
        if (saved_cp >= 0 && saved_cp <= 2)
            s->chg_policy = (int)saved_cp;
        else if (hw_zero_bp || read_sysfs_long("/sys/class/power_supply/battery/charge_control_limit", 0) > 0)
            s->chg_policy = 2;
    }
    s->chg_suspend = (s->chg_policy == 2) ||
                     hw_zero_bp ||
                     (read_sysfs_long("/sys/class/power/zte_power/battery_zte/ui_chg_policy_mode", 0) == 5) ||
                     (read_sysfs_long("/sys/class/power_supply/battery/charge_control_limit", 0) > 0);
#ifdef __linux__
    {
        char bstat[32] = "", prole[64] = "";
        int has_bs = (read_file_buf("/sys/class/power_supply/battery/status", bstat, sizeof(bstat)) > 0);
        int has_pr = (read_file_buf("/sys/class/typec/port0/power_role", prole, sizeof(prole)) > 0);
        int usb_in = (read_sysfs_long("/sys/class/power_supply/usb/online", 0) > 0) ||
                     (read_sysfs_long("/sys/class/power_supply/usb/voltage_now", 0) >= 4000000L);
        long zte_cm = read_sysfs_long("/sys/class/power/zte_power/battery_zte/customer_mode", 1);
        long zte_up = read_sysfs_long("/sys/class/power/zte_power/battery_zte/ui_chg_policy_mode", 0);
        long st_mbb = read_sysfs_long("/sys/class/power/zte_power/battery_zte/status_mbb", 0);
        long ev_chg = read_sysfs_long("/sys/class/power/zte_power/event_charge_status", 0);
        long cur_ma = read_sysfs_long("/sys/class/power_supply/battery/current_now", 0) / 1000L;
        if (has_pr && strstr(prole, "[source]") != NULL)
            s->otg_out = 1;
        if (has_bs) {
            int live_chg = (strncmp(bstat, "Charging", 8) == 0);
            int live_full = (strncmp(bstat, "Full", 4) == 0) || (strncmp(bstat, "Not charging", 12) == 0);
            int hold_bypass = 0;
            if (usb_in && !s->otg_out) {
                if (s->chg_policy == 2 || hw_zero_bp) {
                    if (cur_ma <= 45 || ms_before(now_ms, s->chg_pol_pend_until)) hold_bypass = 1;
                } else if (s->chg_policy == 1 || zte_cm == 2) {
                    if (s->bat_pct >= 80 && (st_mbb == 3 || ev_chg == 4 || cur_ma <= 45)) hold_bypass = 1;
                } else if (s->bat_pct >= 100 && (live_full || st_mbb == 3 || cur_ma <= 45)) {
                    hold_bypass = 1;
                } else if ((zte_up == 5 || s->chg_suspend) && cur_ma <= 45) {
                    hold_bypass = 1;
                }
            }
            if (s->otg_out)
                s->charging = 0;
            else if (usb_in && (hold_bypass || live_full))
                s->charging = 0;
            else if (usb_in)
                s->charging = live_chg || (cur_ma > 45) || (!s->chg_suspend && s->bat_pct < 100);
            else
                s->charging = 0;
        }
        s->plugged = (!s->otg_out) && (s->charging || usb_in);
        if (has_bs || usb_in) {
            if (s->otg_out) snprintf(s->power_mode, sizeof(s->power_mode), "otg");
            else if (s->plugged && !s->charging) snprintf(s->power_mode, sizeof(s->power_mode), "direct");
            else if (s->charging) snprintf(s->power_mode, sizeof(s->power_mode), "charging");
            else snprintf(s->power_mode, sizeof(s->power_mode), "battery");
        }
    }
#else
    {
        int usb_in = (read_sysfs_long("/sys/class/power_supply/usb/online", 0) > 0) ||
                     (read_sysfs_long("/sys/class/power_supply/usb/voltage_now", 0) >= 4000000L);
        s->plugged = (!s->otg_out) && (s->charging || usb_in);
    }
#endif
    if (!s->plugged && !s->otg_out && strcmp(s->power_mode, "direct") == 0)
        snprintf(s->power_mode, sizeof(s->power_mode), "battery");
    if (!s->power_mode[0]) {
        if (s->otg_out) snprintf(s->power_mode, sizeof(s->power_mode), "otg");
        else if (s->plugged && (s->chg_suspend || !s->charging)) snprintf(s->power_mode, sizeof(s->power_mode), "direct");
        else if (s->charging) snprintf(s->power_mode, sizeof(s->power_mode), "charging");
        else snprintf(s->power_mode, sizeof(s->power_mode), "battery");
    }

    /* Auto-refresh SMS cache on startup / state change so Cover & Tools stay live */
    static int      g_prev_sms_total = -1;
    static char     g_prev_sms_time[24] = "";
    if (g_prev_sms_total == -1 || s->sms_total != g_prev_sms_total || strcmp(s->sms_latest_time, g_prev_sms_time) != 0) {
        g_prev_sms_total = s->sms_total;
        snprintf(g_prev_sms_time, sizeof(g_prev_sms_time), "%s", s->sms_latest_time);
        if (s->sms_total > 0) {
            s->sms_pend_until = ms_deadline(now_ms, 1800);
            state_request_sms_refresh();
        } else {
            s->sms_n = 0;
        }
    }

    if (now_ms - g_last_hist_ms >= 2000) {
        g_last_hist_ms = now_ms;
        push_hist(s->rx_hist, HIST_LEN, (int)(s->rx_bps / 1000));
        push_hist(s->tx_hist, HIST_LEN, (int)(s->tx_bps / 1000));
        push_hist(s->cpu_hist, HIST_LEN, s->cpu_pct);
        push_hist(s->temp_hist, HIST_LEN, s->temp_cpu);
    }

    return changed;
}

void state_nbr_tick(u60_state_t *s, int on_nbr_page, int screen_on, uint32_t now_ms)
{
    if (on_nbr_page && screen_on) {
        g_nbr_left_ms = 0;
        if (!g_nbr_requested || (now_ms - g_last_nbr_lease_ms) >= 5000) {
            FILE *fp = fopen(NBR_LEASE, "w");
            if (fp) { fprintf(fp, "%ld\n", (long)time(NULL)); fclose(fp); }
            run_bg("/usr/bin/u60-ctl neighbors >/dev/null");
            g_nbr_requested = 1;
            g_last_nbr_lease_ms = now_ms;
        }
        if (now_ms - g_last_nbr_poll_ms >= 800) {
            g_last_nbr_poll_ms = now_ms;
            static char nbuf[49152];
            if (read_file_buf(NBR_PATH, nbuf, sizeof(nbuf)) > 15) {
                char v[96], arr[42000];
                if (json_get(nbuf, "streaming", v, sizeof(v))) s->nbr_streaming = !strcmp(v, "true");
                if (json_get(nbuf, "sweeping", v, sizeof(v))) {
                    int sw = !strcmp(v, "true");
                    if (sw) {
                        s->nbr_sweeping = 1;
                        s->nbr_sweep_pend_until = 0;
                    } else if (!ms_before(now_ms, s->nbr_sweep_pend_until)) {
                        s->nbr_sweeping = 0;
                        s->nbr_sweep_pend_until = 0;
                    }
                }
                if (json_get(nbuf, "sweep_step", v, sizeof(v)) && v[0]) {
                    snprintf(s->nbr_sweep_step, sizeof(s->nbr_sweep_step), "%s", v);
                } else if (!s->nbr_sweeping) {
                    s->nbr_sweep_step[0] = '\0';
                }
                s->nbr_frames       = json_get_int(nbuf, "qsh_frames", 0);
                s->nbr_inter_n      = (int)json_get_int(nbuf, "inter_count", 0);
                s->nbr_intra_band_n = (int)json_get_int(nbuf, "intra_band_count", 0);
                s->nbr_scc_n        = (int)json_get_int(nbuf, "scc_count", 0);
                s->nbr_intra_n      = (int)json_get_int(nbuf, "intra_count", 0);
                if (json_get(nbuf, "cells", arr, sizeof(arr))) {
                    s->nbr_n = 0;
                    const char *p = arr, *lim = arr + strlen(arr);
                    while (s->nbr_n < MAX_NBR_CELLS && (p = next_obj(p, lim)) != NULL) {
                        const char *e = find_obj_end(p);
                        if (!e) break;
                        char item[512];
                        size_t l = (size_t)(e - p + 1);
                        if (l >= sizeof(item)) l = sizeof(item) - 1;
                        memcpy(item, p, l); item[l] = 0;
                        u60_nbr_t *c = &s->nbrs[s->nbr_n];
                        memset(c, 0, sizeof(*c));
                        if (json_get(item, "rat", v, sizeof(v))) c->nr = (strstr(v, "NR") != NULL);
                        if (json_get(item, "serving", v, sizeof(v))) c->serving = !strcmp(v, "true");
                        if (json_get(item, "scope", v, sizeof(v))) {
                            if (!strcmp(v, "serving")) c->scope = 0;
                            else if (!strcmp(v, "scc")) c->scope = 1;
                            else if (!strcmp(v, "inter")) c->scope = 2;
                            else if (!strcmp(v, "intra_band")) c->scope = 4;
                            else c->scope = 3;
                        } else {
                            c->scope = c->serving ? 0 : 3;
                        }
                        c->pci    = (int)json_get_int(item, "pci", -1);
                        c->arfcn  = json_get_int(item, "arfcn", 0);
                        c->band   = (int)json_get_int(item, "band", 0);
                        c->age_ms = (int)json_get_int(item, "age_ms", 0);
                        if (json_get(item, "rsrp", v, sizeof(v)) && strcmp(v, "null") != 0) {
                            c->rsrp = atof(v);
                            c->has_rsrp = 1;
                        } else {
                            c->rsrp = -125.0;
                            c->has_rsrp = 0;
                        }
                        if (json_get(item, "rsrq", v, sizeof(v)) && strcmp(v, "null") != 0) {
                            c->rsrq = atof(v);
                            c->has_rsrq = 1;
                        }
                        if (c->pci >= 0) s->nbr_n++;
                        p = e + 1;
                    }
                }
            }
        }
        return;
    }

    if (g_nbr_requested && !s->nbr_sweeping && !ms_before(now_ms, s->nbr_sweep_pend_until)) {
        if (!g_nbr_left_ms) g_nbr_left_ms = now_ms ? now_ms : 1u;
        if (!screen_on || (now_ms - g_nbr_left_ms) >= 6000) {
            g_nbr_requested = 0;
            g_nbr_left_ms = 0;
            s->nbr_streaming = 0;
            run_bg("/usr/bin/u60-ctl neighbors stop");
        }
    }
}

int state_force_poll(u60_state_t *s, uint32_t now_ms)
{
    g_last_poll_ms = 0;
    g_vc_nsec = -1;
    return state_poll(s, now_ms);
}

int state_wake_idle_wifi(u60_state_t *s, uint32_t now_ms)
{
    if (!s->wifi_idle_sleeping && access("/tmp/u60-wifi-idle-sleep", F_OK) != 0)
        return 0;
    s->wifi_idle_sleeping = 0;
    s->wf_cmd_ms = now_ms;
    for (int i = 0; i < 3; i++) {
        if (s->wf_en[i]) {
            s->wf_up[i] = 1;
            s->wf_pend_val[i] = 1;
            s->wf_pend_until[i] = ms_deadline(now_ms, 13000);
        }
    }
    run_bg("/usr/sbin/u60-wifi-mgr idle-wake");
    return 1;
}

void state_request_sms_refresh(void)
{
    run_bg("/usr/bin/u60-ctl sms-list > " SMS_CACHE ".tmp && mv " SMS_CACHE ".tmp " SMS_CACHE);
}

int state_act_wifi_toggle(u60_state_t *s, int band_idx, int enable, uint32_t now_ms)
{
    if (band_idx < 0 || band_idx > 2) return 0;
    const char *b = (band_idx == 0) ? "2g" : ((band_idx == 1) ? "5g" : "6g");
    int prev[3] = { s->wf_en[0], s->wf_en[1], s->wf_en[2] };
    int conflict_kind = 0; /* 0=none, 1=WISP single-AP switch, 2=2.4G+6G switch, 3=2.4G+5G switch */

    s->wf_en[band_idx] = enable ? 1 : 0;

    if (enable) {
        if (s->rep_enabled) {
            /* WISP Repeater uses wlan0 as STA; only 1 AP band can run on wlan2 */
            for (int i = 0; i < 3; i++) {
                if (i != band_idx && s->wf_en[i]) {
                    s->wf_en[i] = 0;
                    conflict_kind = 1;
                }
            }
            snprintf(s->rep_ap_band, sizeof(s->rep_ap_band), "%s", b);
        } else if (s->wf_en[0] && s->wf_en[1] && s->wf_en[2]) {
            /* Dual-MAC AP concurrency limit = 2 radios */
            if (band_idx == 2) {
                s->wf_en[1] = 0;
                conflict_kind = 2; /* Switched high band 5G -> 6G (2.4G + 6G) */
            } else {
                s->wf_en[2] = 0;
                conflict_kind = 3; /* Switched 6G off -> 2.4G + 5G */
            }
        }
        if (s->wf_en[2] && (!strcmp(s->wifi_country, "CN") || !strcmp(s->wifi_country, "00"))) {
            snprintf(s->wifi_country, sizeof(s->wifi_country), "US");
        }
    }

    /* Update 6G bandwidth preview immediately based on single vs dual-radio concurrency */
    if (s->wf_en[2]) {
        int dual = (s->wf_en[0] || s->wf_en[1] || s->rep_enabled);
        s->wf_bw[2] = dual ? 160 : 320;
    }

    s->wf_cmd_ms = now_ms;
    for (int i = 0; i < 3; i++) {
        if (s->wf_en[i] != prev[i] || i == band_idx) {
            s->wf_pend_val[i]   = s->wf_en[i];
            s->wf_pend_until[i] = ms_deadline(now_ms, 13000);
        }
    }
    build_wifi_qr_payload(s);

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/sbin/u60-wifi-mgr toggle %s %d", b, enable ? 1 : 0);
    run_bg(cmd);
    return conflict_kind;
}

void state_act_wifi_master(u60_state_t *s, int enable, uint32_t now_ms)
{
    int prev[3] = { s->wf_en[0], s->wf_en[1], s->wf_en[2] };
    if (!enable) {
        int msk = (s->wf_en[0] ? 1 : 0) | (s->wf_en[1] ? 2 : 0) | (s->wf_en[2] ? 4 : 0);
        if (msk != 0) g_saved_wf_mask = msk;
        s->wf_en[0] = s->wf_en[1] = s->wf_en[2] = 0;
        run_bg("uci set u60_wifi.radio_2g.enabled=0; uci set u60_wifi.radio_5g.enabled=0; uci set u60_wifi.radio_6g.enabled=0; uci commit u60_wifi; sync; /usr/sbin/u60-wifi-mgr apply");
    } else if (s->rep_enabled) {
        int pick = (!strcmp(s->rep_ap_band, "2g")) ? 0 : ((!strcmp(s->rep_ap_band, "6g")) ? 2 : 1);
        s->wf_en[0] = (pick == 0);
        s->wf_en[1] = (pick == 1);
        s->wf_en[2] = (pick == 2);
        char cmd[220];
        snprintf(cmd, sizeof(cmd),
                 "uci set u60_wifi.radio_2g.enabled=%d; uci set u60_wifi.radio_5g.enabled=%d; uci set u60_wifi.radio_6g.enabled=%d; uci commit u60_wifi; sync; /usr/sbin/u60-wifi-mgr apply",
                 s->wf_en[0], s->wf_en[1], s->wf_en[2]);
        run_bg(cmd);
    } else {
        int msk = g_saved_wf_mask ? g_saved_wf_mask : 2;
        s->wf_en[0] = (msk & 1) ? 1 : 0;
        s->wf_en[1] = (msk & 2) ? 1 : 0;
        s->wf_en[2] = (msk & 4) ? 1 : 0;
        if (s->wf_en[0] && s->wf_en[1] && s->wf_en[2]) s->wf_en[2] = 0;
        char cmd[240];
        snprintf(cmd, sizeof(cmd),
                 "uci set u60_wifi.radio_2g.enabled=%d; uci set u60_wifi.radio_5g.enabled=%d; uci set u60_wifi.radio_6g.enabled=%d; uci commit u60_wifi; sync; /usr/sbin/u60-wifi-mgr apply",
                 s->wf_en[0], s->wf_en[1], s->wf_en[2]);
        run_bg(cmd);
    }

    s->wf_cmd_ms = now_ms;
    for (int i = 0; i < 3; i++) {
        if (s->wf_en[i] != prev[i]) {
            s->wf_pend_val[i]   = s->wf_en[i];
            s->wf_pend_until[i] = ms_deadline(now_ms, 13000);
        }
    }
    build_wifi_qr_payload(s);
}

void state_act_wifi_txpower(u60_state_t *s, int dbm, uint32_t now_ms)
{
    if (dbm < 10) dbm = 10;
    if (dbm > 25) dbm = 25;
    s->wf_txp[0] = s->wf_txp[1] = s->wf_txp[2] = dbm;
    s->wf_pend_txp = dbm;
    s->wf_pend_cc[0] = '\0';
    memset(s->wf_pend_ch, 0, sizeof(s->wf_pend_ch));
    s->wf_cfg_cmd_ms = now_ms;
    s->wf_cfg_pend_until = ms_deadline(now_ms, 12000);
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "uci set u60_wifi.radio_2g.txpower=%d; uci set u60_wifi.radio_5g.txpower=%d; uci set u60_wifi.radio_6g.txpower=%d; uci commit u60_wifi; /usr/sbin/u60-wifi-mgr apply",
             dbm, dbm, dbm);
    run_bg(cmd);
}

void state_act_wifi_country(u60_state_t *s, const char *cc, uint32_t now_ms)
{
    snprintf(s->wifi_country, sizeof(s->wifi_country), "%s", cc);
    snprintf(s->wf_pend_cc, sizeof(s->wf_pend_cc), "%s", cc);
    s->wf_pend_txp = 0;
    memset(s->wf_pend_ch, 0, sizeof(s->wf_pend_ch));
    s->wf_cfg_cmd_ms = now_ms;
    s->wf_cfg_pend_until = ms_deadline(now_ms, 12000);
    if (!strcmp(cc, "CN") && s->wf_en[2]) {
        /* CN regdb locks 6 GHz */
        s->wf_en[2] = 0;
        s->wf_pend_val[2] = 0;
        s->wf_pend_until[2] = ms_deadline(now_ms, 12000);
        s->wf_cmd_ms = now_ms;
    }
    char sq_cc[32];
    shell_sq_escape(sq_cc, sizeof(sq_cc), cc);
    char cmd[240];
    snprintf(cmd, sizeof(cmd),
             "uci set u60_wifi.global.country_code=%s; %suci commit u60_wifi; /usr/sbin/u60-wifi-mgr apply",
             sq_cc, (!strcmp(cc, "CN")) ? "uci set u60_wifi.radio_6g.enabled=0; " : "");
    run_bg(cmd);
}

void state_act_wifi_chan_probe(u60_state_t *s, uint32_t now_ms)
{
    if (!s || (s->chprobe_scanning && ms_before(now_ms, s->chprobe_pend_until))) return;
    s->chprobe_scanning = 1;
    s->chprobe_pend_until = ms_deadline(now_ms, 10000);
    unlink(CHPROBE_DONE);
    run_bg("/usr/bin/u60-ctl wifi-chan-probe >/dev/null");
}

void state_act_wifi_set_channel(u60_state_t *s, int band_idx, int ch, uint32_t now_ms)
{
    if (!s || band_idx < 0 || band_idx > 2 || ch <= 0) return;
    static const char *const bkeys[3] = { "2g", "5g", "6g" };
    s->wf_ch[band_idx] = ch;
    if (band_idx == 1 && ch >= 149 && s->wf_bw[1] > 80)
        s->wf_bw[1] = 80;
    if (s->wf_en[band_idx]) {
        s->wf_pend_ch[band_idx] = ch;
        s->wf_pend_txp = 0;
        s->wf_pend_cc[0] = '\0';
        s->wf_cfg_cmd_ms = now_ms;
        s->wf_cfg_pend_until = ms_deadline(now_ms, 12000);
    } else {
        s->wf_pend_ch[band_idx] = 0;
    }
    build_wifi_qr_payload(s);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl wifi-set-channel %s %d", bkeys[band_idx], ch);
    run_bg(cmd);
}

void state_act_modem_mode(u60_state_t *s, const char *mode, uint32_t now_ms)
{
    snprintf(s->mode_pref, sizeof(s->mode_pref), "%s", mode);
    snprintf(s->mdm_pend_mode, sizeof(s->mdm_pend_mode), "%s", mode);
    s->mdm_cmd_ms = now_ms;
    s->mdm_pend_until = ms_deadline(now_ms, 9000);
    char sq_m[48];
    shell_sq_escape(sq_m, sizeof(sq_m), mode);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl set-mode %s", sq_m);
    run_bg(cmd);
}

void state_act_set_bands(u60_state_t *s, const char *lte_csv, const char *nr_csv, uint32_t now_ms)
{
    s->band_pend_until = ms_deadline(now_ms, 6500);
    char sq_lte[160], sq_nr[160];
    shell_sq_escape(sq_lte, sizeof(sq_lte), (lte_csv && lte_csv[0]) ? lte_csv : "keep");
    shell_sq_escape(sq_nr, sizeof(sq_nr), (nr_csv && nr_csv[0]) ? nr_csv : "keep");
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl set-bands %s %s %s", sq_lte, sq_nr, sq_nr);
    run_bg(cmd);
}

void state_act_reset_bands(u60_state_t *s, uint32_t now_ms)
{
    s->nr_locked = s->lte_locked = 0;
    s->cell_lock_pend_until = ms_deadline(now_ms, 5500);
    s->band_pend_until = ms_deadline(now_ms, 6500);
    s->nr_sa_bands[0] = '\0';
    s->lte_bands[0] = '\0';
    run_bg("/usr/bin/u60-ctl unlock-cell >/dev/null 2>&1; /usr/bin/u60-ctl set-bands default default default");
}

void state_act_reset_locks(u60_state_t *s, uint32_t now_ms)
{
    s->nr_locked = s->lte_locked = 0;
    s->cell_lock_pend_until = ms_deadline(now_ms, 5500);
    snprintf(s->mode_pref, sizeof(s->mode_pref), "5g_4g");
    snprintf(s->mdm_pend_mode, sizeof(s->mdm_pend_mode), "5g_4g");
    s->mdm_cmd_ms = now_ms;
    s->mdm_pend_until = ms_deadline(now_ms, 8000);
    s->band_pend_until = ms_deadline(now_ms, 8000);
    run_bg("/usr/bin/u60-ctl reset-locks");
}

void state_act_plmn_scan(u60_state_t *s, uint32_t now_ms)
{
    if (!s || s->airplane_mode || s->plmn_scanning || ms_before(now_ms, s->plmn_scan_pend_until))
        return;
    s->plmn_scanning = 1;
    s->plmn_scan_pend_until = ms_deadline(now_ms, 65000);
    g_plmn_sec = 0;
    g_plmn_nsec = -1;
    unlink(PLMN_DONE);
    run_bg("/usr/bin/u60-ctl plmn-scan >/dev/null");
}

void state_clear_plmn_scan(u60_state_t *s)
{
    if (!s) return;
    s->plmn_n = 0;
    s->plmn_scanning = 0;
    s->plmn_scan_pend_until = 0;
    g_plmn_sec = 0;
    g_plmn_nsec = -1;
    unlink(PLMN_PATH);
    unlink(PLMN_DONE);
}

void state_act_plmn_select(u60_state_t *s, int manual, const char *mcc, const char *mnc, uint32_t now_ms)
{
    if (!s || s->airplane_mode) return;
    snprintf(s->net_sel_mode, sizeof(s->net_sel_mode), "%s", manual ? "manual" : "auto");
    snprintf(s->plmn_pend_mode, sizeof(s->plmn_pend_mode), "%s", manual ? "manual" : "auto");
    s->plmn_reg_cmd_ms = now_ms;
    s->plmn_reg_pend_until = ms_deadline(now_ms, 14000);
    for (int i = 0; i < s->plmn_n; i++) {
        if (manual && mcc && mnc && !strcmp(s->plmns[i].mcc, mcc) && !strcmp(s->plmns[i].mnc, mnc))
            s->plmns[i].current = 1;
        else if (manual)
            s->plmns[i].current = 0;
    }
    if (!manual) {
        run_bg("/usr/bin/u60-ctl plmn-select auto >/dev/null");
    } else if (mcc && mnc && mcc[0] && mnc[0]) {
        char sq_mcc[24], sq_mnc[24], cmd[160];
        shell_sq_escape(sq_mcc, sizeof(sq_mcc), mcc);
        shell_sq_escape(sq_mnc, sizeof(sq_mnc), mnc);
        snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl plmn-select manual %s %s >/dev/null", sq_mcc, sq_mnc);
        run_bg(cmd);
    }
}

void state_act_apn_set(u60_state_t *s, const char *mode, const char *apn, const char *pdp_type, uint32_t now_ms)
{
    if (!s) return;
    const char *eff_mode = (mode && !strcmp(mode, "manual") && apn && apn[0]) ? "manual" : "auto";
    const char *eff_apn  = (!strcmp(eff_mode, "manual")) ? apn : "";
    const char *eff_pdp  = "IPV4V6";
    if (pdp_type) {
        if (!strcasecmp(pdp_type, "IP") || !strcasecmp(pdp_type, "IPV4"))
            eff_pdp = "IP";
        else if (!strcasecmp(pdp_type, "IPV6"))
            eff_pdp = "IPV6";
        else if (!strcasecmp(pdp_type, "Ethernet") || !strcasecmp(pdp_type, "ETH"))
            eff_pdp = "Ethernet";
    }

    char clean_apn[64];
    size_t j = 0;
    for (size_t i = 0; eff_apn[i] && j + 1 < sizeof(clean_apn); i++) {
        unsigned char c = (unsigned char)eff_apn[i];
        if (isalnum(c) || c == '.' || c == '_' || c == '-')
            clean_apn[j++] = (char)c;
    }
    clean_apn[j] = '\0';
    if (!strcmp(eff_mode, "manual") && !clean_apn[0])
        eff_mode = "auto";

    snprintf(s->apn_mode, sizeof(s->apn_mode), "%s", eff_mode);
    snprintf(s->cfg_apn, sizeof(s->cfg_apn), "%s", clean_apn);
    snprintf(s->cfg_pdp, sizeof(s->cfg_pdp), "%s", eff_pdp);
    snprintf(s->apn_pend_mode, sizeof(s->apn_pend_mode), "%s", eff_mode);
    snprintf(s->apn_pend_val, sizeof(s->apn_pend_val), "%s", clean_apn);
    snprintf(s->apn_pend_pdp, sizeof(s->apn_pend_pdp), "%s", eff_pdp);
    if (clean_apn[0])
        snprintf(s->dnn, sizeof(s->dnn), "%.23s", clean_apn);
    else
        s->dnn[0] = '\0';
    s->apn_cmd_ms = now_ms;
    s->apn_pend_until = ms_deadline(now_ms, 9500);

    char json_arg[220], sq_arg[280], cmd[340];
    snprintf(json_arg, sizeof(json_arg),
             "{\"mode\":\"%s\",\"apn\":\"%s\",\"pdp_type\":\"%s\"}",
             eff_mode, clean_apn, eff_pdp);
    shell_sq_escape(sq_arg, sizeof(sq_arg), json_arg);
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl apn-set %s >/dev/null", sq_arg);
    run_bg(cmd);
}

void state_act_lock_cell(u60_state_t *s, int is_nr, int pci, long arfcn, int scs, int band, uint32_t now_ms)
{
    s->cell_lock_pend_until = ms_deadline(now_ms, 5500);
    if (is_nr) {
        s->nr_locked = 1; s->nr_lock_pci = pci; s->nr_lock_arfcn = arfcn;
        s->lte_locked = 0;
    } else {
        s->lte_locked = 1; s->lte_lock_pci = pci; s->lte_lock_arfcn = arfcn;
        s->nr_locked = 0;
    }
    char cmd[192];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl lock-cell %s %d %ld %d %d",
             is_nr ? "NR5G" : "LTE", pci, arfcn, scs, band);
    run_bg(cmd);
}

void state_act_unlock_cell(u60_state_t *s, uint32_t now_ms)
{
    s->nr_locked = s->lte_locked = 0;
    s->cell_lock_pend_until = ms_deadline(now_ms, 4500);
    run_bg("/usr/bin/u60-ctl unlock-cell");
}

void state_act_nbr_sweep(u60_state_t *s, uint32_t now_ms)
{
    if (!s || s->nbr_sweeping || ms_before(now_ms, s->nbr_sweep_pend_until))
        return;
    s->nbr_sweeping = 1;
    s->nbr_sweep_pend_until = ms_deadline(now_ms, 3500);
    snprintf(s->nbr_sweep_step, sizeof(s->nbr_sweep_step), "正在启动全频段深度扫频 (约12秒)...");
    run_bg("/usr/bin/u60-ctl neighbors-sweep >/dev/null");
}

void state_act_refresh_ambr(u60_state_t *s, uint32_t now_ms)
{
    if (s) s->ambr_pend_until = ms_deadline(now_ms, 4500);
    run_bg("/usr/bin/u60-ctl refresh-ambr");
}

void state_act_nfc_toggle(u60_state_t *s, int enable, uint32_t now_ms)
{
    if (!s) return;
    s->nfc_enabled = enable ? 1 : 0;
    s->nfc_pend_val = s->nfc_enabled;
    s->nfc_cmd_ms = now_ms;
    s->nfc_pend_until = ms_deadline(now_ms, 4500);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl nfc-toggle %d", s->nfc_enabled);
    run_bg(cmd);
}

void state_act_ip_check(u60_state_t *s, uint32_t now_ms)
{
    if (!s || (s->ipchk_loading && ms_before(now_ms, s->ipchk_pend_until))) return;
    s->ipchk_loading = 1;
    s->ipchk_pend_until = ms_deadline(now_ms, 14000);
    s->dv4_done = 0;
    s->dv6_done = 0;
    /* Clear stale previous results immediately so UI shows active querying state */
    s->direct_v4[0] = '\0';
    s->direct_v4_loc[0] = '\0';
    s->direct_v6[0] = '\0';
    s->direct_v6_loc[0] = '\0';
    g_ip_ino = 0;
    g_ip_sec = 0;
    g_ip_nsec = -1;
    unlink(IPCHK_DONE);
    unlink(IPCHK_PATH);
    run_bg("/usr/bin/u60-ctl ip-check >/dev/null; touch " IPCHK_DONE);
}

void state_act_latency_check(u60_state_t *s, uint32_t now_ms)
{
    if (!s || (s->lat_loading && ms_before(now_ms, s->lat_pend_until))) return;
    s->lat_loading = 1;
    s->lat_pend_until = ms_deadline(now_ms, 8000);
    for (int i = 0; i < LATENCY_ITEM_CNT; i++) {
        s->lat_done[i] = 0;
        s->lat_ms[i]   = 0;
    }
    g_lat_ino = 0;
    g_lat_sec = 0;
    g_lat_nsec = -1;
    unlink(LATENCY_DONE);
    unlink(LATENCY_PATH);
    run_bg("flock -n /tmp/u60-latency.flock /usr/bin/u60-ctl latency-check >/dev/null");
}

void state_act_traffic_cfg(u60_state_t *s, int quota_gb, int reset_day, int warn_pct, int reset_used, uint32_t now_ms)
{
    if (!s) return;
    if (quota_gb < 0) quota_gb = 0;
    if (quota_gb > 9999) quota_gb = 9999;
    if (reset_day < 1) reset_day = 1;
    if (reset_day > 31) reset_day = 31;
    if (warn_pct < 10) warn_pct = 10;
    if (warn_pct > 100) warn_pct = 100;
    s->quota_gb = quota_gb;
    s->reset_day = reset_day;
    s->warn_pct = warn_pct;
    s->traf_pend_until = ms_deadline(now_ms, 4500);
    if (reset_used) {
        s->traf_reset_pend = 1;
        s->month_bytes = 0;
        s->today_bytes = 0;
        memset(s->week_bytes, 0, sizeof(s->week_bytes));
        memset(s->recent_day_bytes, 0, sizeof(s->recent_day_bytes));
    }
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "/usr/bin/u60-ctl traffic-set '{\"quota_gb\":%d,\"reset_day\":%d,\"warn_pct\":%d%s}'",
             quota_gb, reset_day, warn_pct, reset_used ? ",\"reset_used\":true" : "");
    run_bg(cmd);
}

static void sync_speedtest_cfg_bg(u60_state_t *s, uint32_t now_ms)
{
    s->st_src_pend_val  = s->st_src;
    s->st_mode_pend_val = s->st_mode;
    s->st_dur_pend_val  = s->st_dur;
    s->st_cfg_cmd_ms    = now_ms;
    s->st_cfg_pend_until = ms_deadline(now_ms, 5000);
    char cmd[220];
    snprintf(cmd, sizeof(cmd),
             "/usr/bin/u60-ctl speedtest-set '{\"source\":\"%s\",\"mode\":\"%s\",\"duration\":%d}'",
             bs_src_code(s->st_src), bs_mode_code(s->st_mode), s->st_dur);
    run_bg(cmd);
}

int state_act_speedtest_select(u60_state_t *s, int idx, uint32_t now_ms)
{
    if (!s || idx < 0 || idx > 3 || s->st_running) return 0;
    if (s->st_src == idx && !ms_before(now_ms, s->st_cfg_pend_until))
        return 0;
    s->st_src = idx;
    sync_speedtest_cfg_bg(s, now_ms);
    return 1;
}

int state_act_speedtest_mode(u60_state_t *s, int mode_idx, uint32_t now_ms)
{
    if (!s || mode_idx < 0 || mode_idx > 2 || s->st_running) return 0;
    if (s->st_mode == mode_idx && !ms_before(now_ms, s->st_cfg_pend_until))
        return 0;
    s->st_mode = mode_idx;
    sync_speedtest_cfg_bg(s, now_ms);
    return 1;
}

int state_act_speedtest_dur_cycle(u60_state_t *s, uint32_t now_ms)
{
    if (!s || s->st_running) return 0;
    int next = 10;
    if (s->st_dur == 5) next = 10;
    else if (s->st_dur == 10) next = 15;
    else if (s->st_dur == 15) next = 30;
    else next = 5;
    s->st_dur = next;
    sync_speedtest_cfg_bg(s, now_ms);
    return 1;
}

void state_act_bark_test(u60_state_t *s, uint32_t now_ms)
{
    if (!s || ms_before(now_ms, s->bark_test_pend_until)) return;
    s->bark_test_pend_until = ms_deadline(now_ms, 4500);
    run_bg("/usr/sbin/u60-bark test >/dev/null && touch /tmp/.u60-force-slow");
}

void state_act_bark_set_opt(u60_state_t *s, int opt_mc, int enable, uint32_t now_ms)
{
    if (!s) return;
    int en = enable ? 1 : 0;
    if (opt_mc)
        s->bark_auto_read_mc = en;
    else
        s->bark_auto_read_sms = en;
    s->bark_opt_pend_until = ms_deadline(now_ms, 3000);
    g_bk_size = -2;
    char cmd[192];
    snprintf(cmd, sizeof(cmd),
             "/usr/sbin/u60-bark set '{\"%s\":%s}' >/dev/null && touch /tmp/.u60-force-slow",
             opt_mc ? "auto_read_missed_call" : "auto_read_sms",
             en ? "true" : "false");
    run_bg(cmd);
}

void state_act_chg_suspend_toggle(u60_state_t *s)
{
    int next = (s->chg_policy == 2) ? 0 : 2;
    state_act_chg_policy_set(s, next, 0);
}

void state_act_chg_policy_set(u60_state_t *s, int pol, uint32_t now_ms)
{
    if (!s) return;
    if (pol < 0 || pol > 2) pol = 0;
    s->chg_policy = pol;
    s->chg_suspend = (pol == 2);
    if (pol == 2 && s->plugged && !s->otg_out) {
        s->charging = 0;
        snprintf(s->power_mode, sizeof(s->power_mode), "direct");
    }
    if (now_ms > 0) {
        s->chg_pol_pend_val = pol;
        s->chg_pol_cmd_ms = now_ms;
        s->chg_pol_pend_until = ms_deadline(now_ms, 3000);
    }
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl charge-policy %d", pol);
    run_bg(cmd);
}

int state_act_rev_chg_set(u60_state_t *s, int mode, uint32_t now_ms)
{
    if (!s) return 0;
    if (mode < 0 || mode > 2) mode = 0;
    if ((mode == 2 && s->bat_pct <= 15) || (mode == 1 && s->bat_pct <= 10))
        return -1;
    if (mode > 0 && s->temp_bat >= 53)
        return -2;
    s->rev_chg_mode = mode;
    s->rev_chg_pend_val = mode;
    s->rev_chg_cmd_ms = now_ms;
    s->rev_chg_pend_until = ms_deadline(now_ms, 3200);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl reverse-charge %d", mode);
    run_bg(cmd);
    return 0;
}

void state_act_data_toggle(u60_state_t *s, int enable, uint32_t now_ms)
{
    if (!s) return;
    s->data_enabled = enable ? 1 : 0;
    s->data_pend_val = s->data_enabled;
    s->data_cmd_ms = now_ms;
    s->data_pend_until = ms_deadline(now_ms, 4500);
    if (!s->data_enabled) {
        s->rx_bps = 0;
        s->tx_bps = 0;
        s->wan_ipv4[0] = 0;
        s->wan_ipv6[0] = 0;
        s->wan_up = 0;
    }
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl data-toggle %d", s->data_enabled);
    run_bg(cmd);
}

void state_act_airplane_toggle(u60_state_t *s, int enable, uint32_t now_ms)
{
    if (!s) return;
    s->airplane_mode = enable ? 1 : 0;
    s->air_pend_val = s->airplane_mode;
    s->air_cmd_ms = now_ms;
    s->air_pend_until = ms_deadline(now_ms, 5500);
    if (s->airplane_mode) {
        s->registered = 0;
        s->bars = 0;
        s->rx_bps = 0;
        s->tx_bps = 0;
        s->wan_ipv4[0] = 0;
        s->wan_ipv6[0] = 0;
        s->wan_up = 0;
    }
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl airplane-toggle %d", s->airplane_mode);
    run_bg(cmd);
}

void state_act_mobile_reconnect(u60_state_t *s, uint32_t now_ms)
{
    s->data_enabled = 1;
    s->data_pend_val = 1;
    s->data_cmd_ms = now_ms;
    s->reconn_pend_until = ms_deadline(now_ms, 6500);
    run_bg("rm -f /data/openwrt-custom/state/mobile-data.disabled; /etc/init.d/u60-5g restart");
}

void state_act_sim_switch(u60_state_t *s, const char *slot, uint32_t now_ms)
{
    if (!s || !slot) return;
    const char *tgt = (!strcmp(slot, "internal")) ? "internal" : "external";
    snprintf(s->sim_pend_slot, sizeof(s->sim_pend_slot), "%s", tgt);
    snprintf(s->current_sim, sizeof(s->current_sim), "%s", tgt);
    s->sim_cmd_ms = now_ms;
    s->sim_pend_until = ms_deadline(now_ms, 9500);
    s->rx_bps = 0;
    s->tx_bps = 0;
    s->wan_ipv4[0] = '\0';
    s->wan_ipv6[0] = '\0';
    s->wan_up = 0;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl set-sim %s", tgt);
    run_bg(cmd);
}

void state_act_speedtest_toggle(u60_state_t *s, uint32_t now_ms)
{
    if (!s) return;
    if (s->st_running || is_bs_worker_alive()) {
        s->st_running = 0;
        g_bs_launch_until = 0;
        g_bs_stop_until = ms_deadline(now_ms, 2000);
        g_bs_user_stopped = 1;
        if (s->st_phase < 4) {
            s->st_phase = 0;
            snprintf(s->st_meta, sizeof(s->st_meta), "已停止测速");
        }
        run_bg(BS_RUNNER " stop >/dev/null 2>&1");
        return;
    }

    int dur = (s->st_dur == 5 || s->st_dur == 10 || s->st_dur == 15 || s->st_dur == 30) ? s->st_dur : 10;
    const char *src  = bs_src_code(s->st_src);
    const char *mode = bs_mode_code(s->st_mode);

    g_bs_user_stopped = 0;
    g_bs_stop_until = 0;
    g_bs_launch_until = ms_deadline(now_ms, 2500);
    s->st_running = 1;
    s->st_phase = 1;
    s->st_start_ms = now_ms;
    s->st_cur_mbps = 0.0;
    s->st_peak_mbps = 0.0;
    s->st_dl_mbps = 0.0;
    s->st_dl_peak = 0.0;
    s->st_ul_mbps = 0.0;
    s->st_ul_peak = 0.0;
    s->st_ping_ms = 0.0;
    s->st_jitter_ms = 0.0;
    s->st_ul_na = 0;
    s->st_node[0] = '\0';
    snprintf(s->st_meta, sizeof(s->st_meta), "正在连接测速服务…");
    memset(s->st_hist, 0, sizeof(s->st_hist));

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "%s start '%s' '%s' '%d' '1' '' >/dev/null 2>&1",
             BS_RUNNER, src, mode, dur);
    run_bg(cmd);
}

void state_act_drop_caches(void)
{
    run_bg("sync; echo 3 > /proc/sys/vm/drop_caches");
}

void state_act_voice_toggle(u60_state_t *s, int enable, uint32_t now_ms)
{
    if (!s) return;
    s->voice_enabled = enable ? 1 : 0;
    s->voice_pend_val = s->voice_enabled;
    s->voice_pend_until = ms_deadline(now_ms, 9000);
    if (!s->voice_enabled) {
        s->voice_ims = 0;
        snprintf(s->voice_state, sizeof(s->voice_state), "disabled");
    } else {
        snprintf(s->voice_state, sizeof(s->voice_state), "idle");
    }
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl voice-toggle %d", s->voice_enabled);
    run_bg(cmd);
}

void state_act_voice_answer(u60_state_t *s)
{
    if (s) snprintf(s->voice_state, sizeof(s->voice_state), "active");
    run_bg("/usr/bin/u60-ctl voice-answer");
}

void state_act_voice_divert_vm(u60_state_t *s)
{
    if (s) {
        s->voice_vm_active = 1;
        snprintf(s->voice_state, sizeof(s->voice_state), "active");
    }
    run_bg("/usr/bin/u60-ctl voice-divert-vm");
}

void state_act_voice_hangup(u60_state_t *s)
{
    if (s) snprintf(s->voice_state, sizeof(s->voice_state), "ending");
    run_bg("/usr/bin/u60-ctl voice-hangup");
}

void state_act_voice_mute(u60_state_t *s)
{
    if (!s) return;
    s->voice_muted = !s->voice_muted;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl voice-mute %d", s->voice_muted ? 1 : 0);
    run_bg(cmd);
}

void state_act_voice_vm_read(u60_state_t *s, const char *id)
{
    const char *target = (id && *id) ? id : "all";
    if (s) {
        int unread = 0;
        for (int i = 0; i < s->vm_n; i++) {
            if (!strcmp(target, "all") || !strcmp(s->vms[i].id, target))
                s->vms[i].read = 1;
            if (!s->vms[i].read)
                unread++;
        }
        s->voice_vm_unread = unread;
    }
    char esc[128], cmd[256];
    shell_sq_escape(esc, sizeof(esc), target);
    snprintf(cmd, sizeof(cmd), "/usr/bin/u60-ctl voice-vm-read %s", esc);
    run_bg(cmd);
}

void state_load_demo(u60_state_t *s)
{
    s->registered = 1;
    s->data_enabled = 1;
    snprintf(s->operator_zh, sizeof(s->operator_zh), "中国移动");
    snprintf(s->rat, sizeof(s->rat), "5G SA");
    snprintf(s->band, sizeof(s->band), "n41");
    s->bw_mhz = 100;
    s->pci = 282;
    s->arfcn = 504990;
    s->rsrp = -86;
    s->rsrq = -11;
    s->rssi = -62;
    s->sinr = 16.5;
    s->bars = 4;
    s->qci = 6;
    s->ambr_dl = 2147;
    s->ambr_ul = 157;
    snprintf(s->dnn, sizeof(s->dnn), "cmnet");
    snprintf(s->mode_pref, sizeof(s->mode_pref), "5g_4g");
    snprintf(s->net_sel_mode, sizeof(s->net_sel_mode), "auto");
    snprintf(s->apn_mode, sizeof(s->apn_mode), "auto");
    snprintf(s->cfg_pdp, sizeof(s->cfg_pdp), "IPV4V6");
    s->plmn_n = 4;
    snprintf(s->plmns[0].mcc, 8, "460"); snprintf(s->plmns[0].mnc, 8, "00"); snprintf(s->plmns[0].plmn, 16, "460-00");
    snprintf(s->plmns[0].name, 48, "中国移动"); snprintf(s->plmns[0].rat, 16, "5G/4G");
    s->plmns[0].current = 1; s->plmns[0].home = 1; s->plmns[0].forbidden = 0;
    snprintf(s->plmns[1].mcc, 8, "460"); snprintf(s->plmns[1].mnc, 8, "15"); snprintf(s->plmns[1].plmn, 16, "460-15");
    snprintf(s->plmns[1].name, 48, "中国广电"); snprintf(s->plmns[1].rat, 16, "5G/4G");
    s->plmns[1].current = 0; s->plmns[1].home = 0; s->plmns[1].forbidden = 0;
    snprintf(s->plmns[2].mcc, 8, "460"); snprintf(s->plmns[2].mnc, 8, "11"); snprintf(s->plmns[2].plmn, 16, "460-11");
    snprintf(s->plmns[2].name, 48, "中国电信"); snprintf(s->plmns[2].rat, 16, "5G/4G");
    s->plmns[2].current = 0; s->plmns[2].home = 0; s->plmns[2].forbidden = 0;
    snprintf(s->plmns[3].mcc, 8, "460"); snprintf(s->plmns[3].mnc, 8, "01"); snprintf(s->plmns[3].plmn, 16, "460-01");
    snprintf(s->plmns[3].name, 48, "中国联通"); snprintf(s->plmns[3].rat, 16, "5G/4G");
    s->plmns[3].current = 0; s->plmns[3].home = 0; s->plmns[3].forbidden = 1;
    snprintf(s->wan_ipv4, sizeof(s->wan_ipv4), "10.159.134.221");
    s->wan_up = 1;

    s->rx_bps = 12800000;
    s->tx_bps = 2400000;
    s->today_bytes = 651ULL * 1024ULL * 1024ULL;
    s->month_bytes = 91100ULL * 1024ULL * 1024ULL;
    s->today_wday = 4;
    s->week_bytes[0] = 2800ULL * 1024ULL * 1024ULL;
    s->week_bytes[1] = 3500ULL * 1024ULL * 1024ULL;
    s->week_bytes[2] = 1900ULL * 1024ULL * 1024ULL;
    s->week_bytes[3] = 3100ULL * 1024ULL * 1024ULL;
    s->week_bytes[4] = 4100ULL * 1024ULL * 1024ULL;
    s->week_bytes[5] = 0;
    s->week_bytes[6] = 0;
    seed_recent_day_labels(s);
    s->recent_day_bytes[0] = 1850ULL * 1024ULL * 1024ULL;
    s->recent_day_bytes[1] = 2640ULL * 1024ULL * 1024ULL;
    s->recent_day_bytes[2] = 920ULL  * 1024ULL * 1024ULL;
    s->recent_day_bytes[3] = 2800ULL * 1024ULL * 1024ULL;
    s->recent_day_bytes[4] = 3500ULL * 1024ULL * 1024ULL;
    s->recent_day_bytes[5] = 1900ULL * 1024ULL * 1024ULL;
    s->recent_day_bytes[6] = 4310ULL * 1024ULL * 1024ULL;
    s->recent_day_bytes[7] = 651ULL  * 1024ULL * 1024ULL;

    static const int demo_rx[24] = { 12, 18, 10, 48, 22, 55, 62, 60, 58, 52, 18, 95, 24, 38, 15, 32, 14, 28, 16, 42, 18, 36, 40, 26 };
    static const int demo_tx[24] = {  8,  9, 10, 14, 26, 12, 10, 10, 11, 12, 10, 16, 20, 14, 11, 10, 11, 12, 14, 28, 15, 16, 15, 14 };
    for (int i = 0; i < HIST_LEN; i++) {
        s->rx_hist[i] = demo_rx[i % 24] * 120;
        s->tx_hist[i] = demo_tx[i % 24] * 120;
    }

    s->bat_pct = 80;
    s->plugged = 1;
    s->charging = 0;
    s->chg_suspend = 1;
    s->voltage_mv = 4180;
    s->power_w = 1.9;
    s->bat_health_pct = 99;
    s->temp_cpu = 44;
    s->temp_mdm = 42;
    s->temp_bat = 35;

    snprintf(s->wifi_country, sizeof(s->wifi_country), "US");
    s->hw_6g_unlocked = 1;
    s->wf_en[0] = 1; s->wf_up[0] = 1; s->wf_ch[0] = 6;   s->wf_bw[0] = 40;  s->wf_txp[0] = 22;
    s->wf_en[1] = 1; s->wf_up[1] = 1; s->wf_ch[1] = 149; s->wf_bw[1] = 160; s->wf_txp[1] = 22;
    s->wf_en[2] = 0; s->wf_up[2] = 0; s->wf_ch[2] = 37;  s->wf_bw[2] = 320; s->wf_txp[2] = 22;
    for (int i = 0; i < 3; i++) {
        snprintf(s->wf_ssid[i], sizeof(s->wf_ssid[i]), "Mwrt_U60Pro");
        snprintf(s->wf_key[i], sizeof(s->wf_key[i]), "12345678");
        snprintf(s->wf_enc[i], sizeof(s->wf_enc[i]), "sae-mixed");
    }
    build_wifi_qr_payload(s);

    s->client_n = 1;
    snprintf(s->clients[0].hostname, sizeof(s->clients[0].hostname), "iPhone");
    snprintf(s->clients[0].ip, sizeof(s->clients[0].ip), "192.168.0.178");
    snprintf(s->clients[0].band, sizeof(s->clients[0].band), "5G");
    s->clients[0].signal_dbm = -48;

    {
        static const int demo_lat[LATENCY_ITEM_CNT] = { 46, 32, 29, 34, 38, 41 };
        for (int i = 0; i < LATENCY_ITEM_CNT; i++) {
            s->lat_done[i] = 1;
            s->lat_ms[i]   = demo_lat[i];
        }
    }

    s->cpu_pct = 18;
    s->mem_total_mb = 1590;
    s->mem_avail_mb = 1260;
    s->uptime_sec = 8640;
    s->sms_total = 3;
    s->sms_n = 3;
    s->state_ready = 1;
    snprintf(s->sms[0].id, sizeof(s->sms[0].id), "12");
    snprintf(s->sms[0].sender, sizeof(s->sms[0].sender), "10086");
    snprintf(s->sms[0].time, sizeof(s->sms[0].time), "2026-11-25 02:18:22");
    snprintf(s->sms[0].text, sizeof(s->sms[0].text),
             "【中国移动】尊敬的客户您好：截至11月25日02时，您本账期5G畅享套餐国内通用流量已使用91.10GB，剩余通用流量108.90GB；5G SA/VoNR高清语音通话功能已正常开通（剩余通话时长285分钟）。温馨提示：月末流量查询高峰期间也可直接登录中国移动APP或拨打10086查询详细账单明细，祝您用网愉快！");
    snprintf(s->sms[1].id, sizeof(s->sms[1].id), "11");
    snprintf(s->sms[1].sender, sizeof(s->sms[1].sender), "10698000");
    snprintf(s->sms[1].time, sizeof(s->sms[1].time), "2026-11-24 19:05:10");
    snprintf(s->sms[1].code, sizeof(s->sms[1].code), "582914");
    snprintf(s->sms[1].text, sizeof(s->sms[1].text),
             "【OpenWrt云】您的安全登录验证码为 582914，5分钟内有效。请勿将验证码泄露给他人，如非本人操作请忽略本条短信。");
    snprintf(s->sms[2].id, sizeof(s->sms[2].id), "10");
    snprintf(s->sms[2].sender, sizeof(s->sms[2].sender), "10086");
    snprintf(s->sms[2].time, sizeof(s->sms[2].time), "2026-11-22 09:30:00");
    snprintf(s->sms[2].text, sizeof(s->sms[2].text),
             "【中国移动】您已成功接入5G-A三载波聚合高速网络。");
    snprintf(s->sms_latest_sender, sizeof(s->sms_latest_sender), "10086");
    snprintf(s->sms_latest_time, sizeof(s->sms_latest_time), "2026-11-25 02:18:22");
    snprintf(s->sms_latest_text, sizeof(s->sms_latest_text), "%.1023s", s->sms[0].text);

    s->bark_enabled = 1;
    s->bark_configured = 1;
    s->bark_auto_read_sms = 1;
    s->bark_auto_read_mc = 1;
    snprintf(s->bark_channels, sizeof(s->bark_channels), "Bark+邮件");
    snprintf(s->bark_group, sizeof(s->bark_group), "U60Pro");
    snprintf(s->bark_last_time, sizeof(s->bark_last_time), "18:45:12");
    s->bark_last_ok = 1;
    snprintf(s->bark_last_sender, sizeof(s->bark_last_sender), "10086");

    s->voice_enabled = 1;
    s->voice_ims = 1;
    s->voice_hist_ready = 1;
    s->vm_n = 1;
    s->voice_vm_unread = 1;
    snprintf(s->vms[0].id, sizeof(s->vms[0].id), "vm_demo_01");
    snprintf(s->vms[0].number, sizeof(s->vms[0].number), "10086");
    snprintf(s->vms[0].time, sizeof(s->vms[0].time), "2026-11-25 18:56:50");
    s->vms[0].duration_sec = 26;
    s->vms[0].read = 0;

    s->call_hist_n = 2;
    snprintf(s->call_hist[0].dir, sizeof(s->call_hist[0].dir), "in");
    snprintf(s->call_hist[0].number, sizeof(s->call_hist[0].number), "021-50808888");
    snprintf(s->call_hist[0].time, sizeof(s->call_hist[0].time), "2026-11-25 18:42:15");
    snprintf(s->call_hist[0].rat, sizeof(s->call_hist[0].rat), "5G VoNR");
    s->call_hist[0].duration_sec = 0;
    s->call_hist[0].missed = 1;
    s->call_hist[0].voicemail = 0;

    snprintf(s->call_hist[1].dir, sizeof(s->call_hist[1].dir), "in");
    snprintf(s->call_hist[1].number, sizeof(s->call_hist[1].number), "10086");
    snprintf(s->call_hist[1].time, sizeof(s->call_hist[1].time), "2026-11-25 18:56:50");
    snprintf(s->call_hist[1].rat, sizeof(s->call_hist[1].rat), "5G VoNR");
    s->call_hist[1].duration_sec = 26;
    s->call_hist[1].missed = 0;
    s->call_hist[1].voicemail = 1;
}
